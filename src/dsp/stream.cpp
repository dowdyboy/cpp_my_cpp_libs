#include "my_cpp_libs/dsp/stream.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "common.hpp"

namespace my::dsp {

namespace {

using detail::kTwoPi;

/// 有限正数校验：不合法时回退到默认值（AGC 构造函数没有 Status 返回值）。
double positive_finite_or(double value, double fallback) {
    return (std::isfinite(value) && value > 0.0) ? value : fallback;
}

/// 流式对象的前置条件：输入必须全部有限。NaN/Inf 会进入 FIR 延迟线 / IIR 状态，
/// 之后即使喂干净样本也永远恢复不了（实测一个 NaN 污染后续 100 点）。
bool all_finite(const Samples& x) {
    for (float v : x) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}

bool all_finite(const CSamples& x) {
    for (const Complex& v : x) {
        if (!std::isfinite(v.real()) || !std::isfinite(v.imag())) return false;
    }
    return true;
}

/// 一阶平滑系数：时间常数 tau 秒、采样率 fs Hz -> 每样本的 alpha。
double one_pole_alpha(double tau_sec, double sample_rate) {
    return 1.0 - std::exp(-1.0 / (tau_sec * sample_rate));
}

}  // namespace

// =============================================================================
//  FIR
// =============================================================================
FirFilter::FirFilter(Fir fir)
    : fir_(std::move(fir)),
      history_(fir_.taps.size() > 1 ? fir_.taps.size() - 1 : 0, 0.0f) {}

Result<FirFilter> FirFilter::create(const Fir& fir) {
    if (fir.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    for (float tap : fir.taps) {
        if (!std::isfinite(tap)) return Status(Errc::InvalidArgument, "FIR 抽头包含非有限值");
    }
    return FirFilter(fir);
}

Result<Samples> FirFilter::process(const Samples& in) {
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "FIR 流式输入包含 NaN/Inf（状态未改变）");
    }
    if (in.empty()) return Samples{};

    const std::size_t m      = fir_.taps.size();
    const std::size_t d      = fir_.delay();
    const std::size_t n_prev = total_in_;
    const std::size_t n_new  = n_prev + in.size();

    // combined = 历史（最近 m-1 个输入，初始为零）+ 本块。
    // 全局下标 j 对应 combined[j - n_prev + (m-1)]。
    std::vector<float> combined;
    combined.reserve(m - 1 + in.size());
    combined.insert(combined.end(), history_.begin(), history_.end());
    combined.insert(combined.end(), in.begin(), in.end());

    // 批量 fir_apply 的 y[i] = z[i+delay]，其中 z 是因果卷积（两端零延拓）。
    // 本次块能给出的最新下标是 n_new-1，最老下标是 max(delay, n_prev)：
    // 延迟线未填满前不输出（下标 < delay 对应批量版的负下标）。
    Samples           out;
    const std::size_t start = (n_prev < d) ? d : n_prev;
    if (n_new > start) {
        out.resize(n_new - start);
        for (std::size_t k = start; k < n_new; ++k) {
            double acc = 0.0;
            for (std::size_t j = 0; j < m; ++j) {
                const std::size_t idx = k - j + (m - 1) - n_prev;
                acc += static_cast<double>(fir_.taps[j]) * static_cast<double>(combined[idx]);
            }
            out[k - start] = static_cast<float>(acc);
        }
    }

    if (m > 1) {
        std::copy(combined.end() - static_cast<std::ptrdiff_t>(m - 1), combined.end(),
                  history_.begin());
    }
    total_in_ = n_new;
    return out;
}

Status FirFilter::process_into(const Samples& in, float* out, std::size_t cap,
                               std::size_t& written) {
    written = 0;
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    if (!all_finite(in)) return Status(Errc::InvalidArgument, "FIR 流式输入包含 NaN/Inf");
    if (in.empty()) return Ok();

    const std::size_t m      = fir_.taps.size();
    const std::size_t d      = fir_.delay();
    const std::size_t n_prev = total_in_;
    const std::size_t n_new  = n_prev + in.size();
    const std::size_t start  = (n_prev < d) ? d : n_prev;
    const std::size_t need   = (n_new > start) ? (n_new - start) : 0;
    if (need > cap) return Status(Errc::OutOfRange, "process_into 输出缓冲不足");
    if (need > 0 && out == nullptr) return Status(Errc::InvalidArgument, "输出缓冲为空");

    scratch_.assign(history_.begin(), history_.end());
    scratch_.insert(scratch_.end(), in.begin(), in.end());
    for (std::size_t k = start; k < n_new; ++k) {
        double acc = 0.0;
        for (std::size_t j = 0; j < m; ++j) {
            const std::size_t idx = k - j + (m - 1) - n_prev;
            acc += static_cast<double>(fir_.taps[j]) * static_cast<double>(scratch_[idx]);
        }
        out[k - start] = static_cast<float>(acc);
    }
    if (m > 1) {
        std::copy(scratch_.end() - static_cast<std::ptrdiff_t>(m - 1), scratch_.end(),
                  history_.begin());
    }
    total_in_ = n_new;
    written   = need;
    return Ok();
}

Result<Samples> FirFilter::flush() {
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    const std::size_t d = delay();
    if (d == 0) return Samples{};

    // 批量版在整段末尾按零延拓；这里显式喂 d 个零，正好补齐最后 d 个输出。
    Samples zeros(d, 0.0f);
    auto    tail = process(zeros);
    reset();
    return tail;
}

void FirFilter::reset() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0f);
    total_in_ = 0;
}

std::size_t FirFilter::taps() const noexcept { return fir_.taps.size(); }

std::size_t FirFilter::delay() const noexcept { return fir_.delay(); }

// =============================================================================
//  复数 FIR
// =============================================================================
ComplexFirFilter::ComplexFirFilter(Fir fir)
    : fir_(std::move(fir)),
      history_(fir_.taps.size() > 1 ? fir_.taps.size() - 1 : 0, Complex(0.0f, 0.0f)) {}

Result<ComplexFirFilter> ComplexFirFilter::create(const Fir& fir) {
    if (fir.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    for (float tap : fir.taps) {
        if (!std::isfinite(tap)) return Status(Errc::InvalidArgument, "FIR 抽头包含非有限值");
    }
    return ComplexFirFilter(fir);
}

Result<CSamples> ComplexFirFilter::process(const CSamples& in) {
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "复数 FIR 流式输入包含 NaN/Inf（状态未改变）");
    }
    if (in.empty()) return CSamples{};

    const std::size_t m      = fir_.taps.size();
    const std::size_t d      = fir_.delay();
    const std::size_t n_prev = total_in_;
    const std::size_t n_new  = n_prev + in.size();

    std::vector<Complex> combined;
    combined.reserve(m - 1 + in.size());
    combined.insert(combined.end(), history_.begin(), history_.end());
    combined.insert(combined.end(), in.begin(), in.end());

    CSamples          out;
    const std::size_t start = (n_prev < d) ? d : n_prev;
    if (n_new > start) {
        out.resize(n_new - start);
        for (std::size_t k = start; k < n_new; ++k) {
            double acc_re = 0.0, acc_im = 0.0;
            for (std::size_t j = 0; j < m; ++j) {
                const std::size_t idx = k - j + (m - 1) - n_prev;
                const Complex     v   = combined[idx];
                acc_re += static_cast<double>(fir_.taps[j]) * v.real();
                acc_im += static_cast<double>(fir_.taps[j]) * v.imag();
            }
            out[k - start] = Complex(static_cast<float>(acc_re), static_cast<float>(acc_im));
        }
    }

    if (m > 1) {
        std::copy(combined.end() - static_cast<std::ptrdiff_t>(m - 1), combined.end(),
                  history_.begin());
    }
    total_in_ = n_new;
    return out;
}

Status ComplexFirFilter::process_into(const CSamples& in, Complex* out, std::size_t cap,
                                      std::size_t& written) {
    written = 0;
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "复数 FIR 流式输入包含 NaN/Inf");
    }
    if (in.empty()) return Ok();

    const std::size_t m      = fir_.taps.size();
    const std::size_t d      = fir_.delay();
    const std::size_t n_prev = total_in_;
    const std::size_t n_new  = n_prev + in.size();
    const std::size_t start  = (n_prev < d) ? d : n_prev;
    const std::size_t need   = (n_new > start) ? (n_new - start) : 0;
    if (need > cap) return Status(Errc::OutOfRange, "process_into 输出缓冲不足");
    if (need > 0 && out == nullptr) return Status(Errc::InvalidArgument, "输出缓冲为空");

    scratch_.assign(history_.begin(), history_.end());
    scratch_.insert(scratch_.end(), in.begin(), in.end());
    for (std::size_t k = start; k < n_new; ++k) {
        double acc_re = 0.0, acc_im = 0.0;
        for (std::size_t j = 0; j < m; ++j) {
            const std::size_t idx = k - j + (m - 1) - n_prev;
            const Complex     v   = scratch_[idx];
            acc_re += static_cast<double>(fir_.taps[j]) * v.real();
            acc_im += static_cast<double>(fir_.taps[j]) * v.imag();
        }
        out[k - start] = Complex(static_cast<float>(acc_re), static_cast<float>(acc_im));
    }
    if (m > 1) {
        std::copy(scratch_.end() - static_cast<std::ptrdiff_t>(m - 1), scratch_.end(),
                  history_.begin());
    }
    total_in_ = n_new;
    written   = need;
    return Ok();
}

Result<CSamples> ComplexFirFilter::flush() {
    if (fir_.taps.empty()) return Status(Errc::InvalidArgument, "FIR 抽头为空");
    const std::size_t d = delay();
    if (d == 0) return CSamples{};
    CSamples zeros(d, Complex(0.0f, 0.0f));
    auto     tail = process(zeros);
    reset();
    return tail;
}

void ComplexFirFilter::reset() noexcept {
    std::fill(history_.begin(), history_.end(), Complex(0.0f, 0.0f));
    total_in_ = 0;
}

std::size_t ComplexFirFilter::taps() const noexcept { return fir_.taps.size(); }
std::size_t ComplexFirFilter::delay() const noexcept { return fir_.delay(); }

// =============================================================================
//  级联双二阶
// =============================================================================
BiquadFilter::BiquadFilter(std::vector<Biquad> stages)
    : stages_(std::move(stages)), z1_(stages_.size(), 0.0f), z2_(stages_.size(), 0.0f) {}

Result<BiquadFilter> BiquadFilter::create(std::vector<Biquad> stages) {
    if (stages.empty()) return Status(Errc::InvalidArgument, "级联至少需要一级 biquad");
    for (const auto& bq : stages) {
        if (!std::isfinite(bq.b0) || !std::isfinite(bq.b1) || !std::isfinite(bq.b2) ||
            !std::isfinite(bq.a1) || !std::isfinite(bq.a2)) {
            return Status(Errc::InvalidArgument, "biquad 系数包含非有限值");
        }
    }
    return BiquadFilter(std::move(stages));
}

Result<Samples> BiquadFilter::process(const Samples& in) {
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "IIR 流式输入包含 NaN/Inf（状态未改变）");
    }
    Samples out = in;
    process_inplace(out);
    return out;
}

void BiquadFilter::process_inplace(Samples& x) {
    if (x.empty()) return;

    // 正常路径（输入全有限）与旧实现逐位一致：级联按"级"外层、样本内层，
    // 状态跨块保留。
    //
    // 遇到非有限样本时走慢路径：该样本输出 0、复位所有级的状态，然后从下一个
    // 样本重新开始。process_inplace 没有 Status 通道，这是唯一确定性的恢复策略；
    // 一个 NaN 永久留在 z1/z2 里会让后续 100 个干净样本全是 NaN。
    std::size_t i = 0;
    while (i < x.size()) {
        if (!std::isfinite(x[i])) {
            x[i] = 0.0f;
            reset();
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < x.size() && std::isfinite(x[j])) ++j;

        for (std::size_t s = 0; s < stages_.size(); ++s) {
            const Biquad& bq = stages_[s];
            float         z1 = z1_[s];
            float         z2 = z2_[s];
            for (std::size_t k = i; k < j; ++k) {
                const float in  = x[k];
                const float out = bq.b0 * in + z1;
                z1              = bq.b1 * in - bq.a1 * out + z2;
                z2              = bq.b2 * in - bq.a2 * out;
                x[k]            = out;
            }
            z1_[s] = z1;
            z2_[s] = z2;
        }
        i = j;
    }
}

void BiquadFilter::reset() noexcept {
    std::fill(z1_.begin(), z1_.end(), 0.0f);
    std::fill(z2_.begin(), z2_.end(), 0.0f);
}

std::size_t BiquadFilter::stages() const noexcept { return stages_.size(); }

// =============================================================================
//  复本振 / 混频
// =============================================================================
ComplexMixer::ComplexMixer(double dphi, double initial_phase) noexcept
    : dphi_(dphi), phase_(initial_phase), initial_phase_(initial_phase) {}

Result<ComplexMixer> ComplexMixer::create(double freq_hz, double sample_rate,
                                          double initial_phase) {
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率必须为正");
    }
    if (!std::isfinite(freq_hz)) {
        return Status(Errc::InvalidArgument, "混频频率必须是有限值");
    }
    if (std::fabs(freq_hz) >= sample_rate / 2.0) {
        return Status(Errc::InvalidArgument, "混频频率必须在 (-fs/2, fs/2) 内");
    }
    if (!std::isfinite(initial_phase)) {
        return Status(Errc::InvalidArgument, "初始相位必须是有限值");
    }
    return ComplexMixer(-kTwoPi * freq_hz / sample_rate, initial_phase);
}

Result<CSamples> ComplexMixer::process(const Samples& in) {
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "混频输入包含 NaN/Inf（相位未推进）");
    }
    if (in.empty()) return CSamples{};

    CSamples          out(in.size());
    double            phase = phase_;
    for (std::size_t i = 0; i < in.size(); ++i) {
        const double v = static_cast<double>(in[i]);
        out[i]         = Complex(static_cast<float>(v * std::cos(phase)),
                                 static_cast<float>(v * std::sin(phase)));
        phase += dphi_;
    }
    phase_ = phase;
    return out;
}

Result<CSamples> ComplexMixer::process(const CSamples& in) {
    if (!all_finite(in)) {
        return Status(Errc::InvalidArgument, "混频输入包含 NaN/Inf（相位未推进）");
    }
    if (in.empty()) return CSamples{};

    CSamples          out(in.size());
    double            phase = phase_;
    for (std::size_t i = 0; i < in.size(); ++i) {
        out[i] = in[i] * Complex(static_cast<float>(std::cos(phase)),
                                 static_cast<float>(std::sin(phase)));
        phase += dphi_;
    }
    phase_ = phase;
    return out;
}

void ComplexMixer::reset() noexcept { phase_ = initial_phase_; }

double ComplexMixer::phase() const noexcept { return phase_; }

// =============================================================================
//  抗混叠 FIR + 抽取
// =============================================================================
Decimator::Decimator(int factor, Fir anti_alias)
    : factor_(factor), fir_(std::move(anti_alias)) {}

Result<Decimator> Decimator::create(int factor, double sample_rate) {
    if (factor < 1) return Status(Errc::InvalidArgument, "factor 必须 >= 1");
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率必须为正");
    }

    // 与批量 decimate() 的 factor == 1 分支一致：直通，不做任何滤波。
    if (factor == 1) return Decimator(1, Fir{{1.0f}});

    // 批量 decimate() 的滤波器设计逐参数照搬：截止 0.9*新奈奎斯特，
    // 抽头数 16*factor+1，Hamming 窗（见 src/dsp/filter.cpp）。
    const double new_nyquist = sample_rate / (2.0 * static_cast<double>(factor));
    const std::size_t num_taps =
        static_cast<std::size_t>(16) * static_cast<std::size_t>(factor) + 1;
    auto lp = fir_lowpass(0.9 * new_nyquist, sample_rate, num_taps, Window::Hamming);
    if (!lp) return lp.status();
    return Decimator(factor, lp.value());
}

void Decimator::collect(std::size_t begin, std::size_t end, std::size_t limit,
                        const Samples& filtered, Samples& out) const {
    if (begin >= end) return;
    const std::size_t f = static_cast<std::size_t>(factor_);
    std::size_t       k = begin;
    const std::size_t rem = k % f;
    if (rem != 0) k += f - rem;
    for (; k < end && k < limit; k += f) {
        out.push_back(filtered[k - begin]);
    }
}

Result<Samples> Decimator::process(const Samples& in) {
    if (in.empty()) return Samples{};

    auto filtered = fir_.process(in);
    if (!filtered) return filtered.status();

    const std::size_t begin = filtered_count_;
    filtered_count_ += filtered.value().size();
    input_count_ += in.size();

    Samples out;
    collect(begin, filtered_count_, input_count_, filtered.value(), out);
    return out;
}

Status Decimator::process_into(const Samples& in, float* out, std::size_t cap,
                               std::size_t& written) {
    written = 0;
    if (in.empty()) return Ok();
    if (factor_ < 1) return Status(Errc::InvalidArgument, "factor 必须 >= 1");

    const std::size_t f      = static_cast<std::size_t>(factor_);
    const std::size_t n_prev = input_count_;
    const std::size_t n_new  = n_prev + in.size();
    const std::size_t d      = fir_.delay();
    const std::size_t start  = (n_prev < d) ? d : n_prev;
    const std::size_t fir_out = (n_new > start) ? (n_new - start) : 0;

    const std::size_t old_filtered = filtered_count_;
    const std::size_t limit        = n_new;
    const std::size_t end          = std::min(old_filtered + fir_out, limit);
    const std::size_t k0           = ((old_filtered + f - 1) / f) * f;
    std::size_t       count        = 0;
    if (end > k0) count = (end - 1) / f - k0 / f + 1;

    // 先按"本块会新增多少完整符号"检查容量，再动任何状态。
    if (count > cap) return Status(Errc::OutOfRange, "process_into 输出缓冲不足");
    if (count > 0 && out == nullptr) return Status(Errc::InvalidArgument, "输出缓冲为空");

    scratch_.resize(in.size());
    std::size_t filtered_written = 0;
    auto        st = fir_.process_into(in, scratch_.data(), scratch_.size(), filtered_written);
    if (!st) return st;

    filtered_count_ = old_filtered + filtered_written;
    input_count_    = n_new;
    std::size_t n   = 0;
    for (std::size_t k = k0; k < end && n < count; k += f) {
        out[n++] = scratch_[k - old_filtered];
    }
    written = n;
    return Ok();
}

Result<Samples> Decimator::flush() {
    Samples out;
    if (input_count_ == 0) {
        reset();
        return out;
    }

    // 内部 FIR 的群延迟 = 8*factor 个输入样本；喂同样多的零即可补出批量版
    // 末尾的那几个完整符号。collect 的 limit 用真实输入数，避免把"补零区"
    // 当成新的符号输出（批量版只对 [0, N) 抽取）。
    const std::size_t d = fir_.delay();
    if (d > 0) {
        Samples zeros(d, 0.0f);
        auto    filtered = fir_.process(zeros);
        if (!filtered) return filtered.status();

        const std::size_t begin = filtered_count_;
        filtered_count_ += filtered.value().size();
        collect(begin, filtered_count_, input_count_, filtered.value(), out);
    }
    reset();
    return out;
}

void Decimator::reset() noexcept {
    fir_.reset();
    input_count_    = 0;
    filtered_count_ = 0;
}

int Decimator::factor() const noexcept { return factor_; }

// =============================================================================
//  流式 STFT
// =============================================================================
Stft::Stft(double sample_rate, StftOptions opt) : fs_(sample_rate), opt_(opt) {
    hop_ = static_cast<std::size_t>(
        std::lround(static_cast<double>(opt_.nfft) * (1.0 - static_cast<double>(opt_.overlap))));
    hop_ = std::max<std::size_t>(1, hop_);
}

Result<Stft> Stft::create(double sample_rate, StftOptions opt) {
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率必须为正");
    }
    if (opt.nfft < 16) return Status(Errc::InvalidArgument, "nfft 至少 16");
    if (opt.overlap < 0.0f || opt.overlap >= 1.0f) {
        return Status(Errc::InvalidArgument, "overlap 必须在 [0,1) 内");
    }
    return Stft(sample_rate, opt);
}

Result<std::vector<StftFrame>> Stft::process(const Samples& in) {
    std::vector<StftFrame> out;
    if (!all_finite(in)) return Status(Errc::InvalidArgument, "STFT 输入包含 NaN/Inf");
    if (in.empty()) return out;

    buffer_.insert(buffer_.end(), in.begin(), in.end());
    while (buffer_.size() >= opt_.nfft) {
        Samples frame(buffer_.begin(),
                      buffer_.begin() + static_cast<std::ptrdiff_t>(opt_.nfft));
        auto s = welch(frame, fs_, opt_.nfft, 0.0f, opt_.window);
        if (!s) return s.status();
        StftFrame f;
        f.time_s = static_cast<double>(frames_ * hop_) / fs_;
        f.freq_hz = s.value().freq_hz;
        f.db      = s.value().db;
        out.push_back(std::move(f));
        ++frames_;
        buffer_.erase(buffer_.begin(),
                      buffer_.begin() + static_cast<std::ptrdiff_t>(hop_));
    }
    return out;
}

Result<std::vector<StftFrame>> Stft::flush() {
    // STFT 通常只要整帧；不在这里补零（补零会产生一个假的"尾部帧"）。
    return std::vector<StftFrame>{};
}

void Stft::reset() noexcept {
    buffer_.clear();
    frames_ = 0;
}

std::size_t Stft::nfft() const noexcept { return opt_.nfft; }
std::size_t Stft::hop() const noexcept { return hop_; }

// =============================================================================
//  滚动 Welch（指数平均）
// =============================================================================
RollingWelch::RollingWelch(double sample_rate, std::size_t nfft, float alpha, Window window)
    : fs_(sample_rate), nfft_(nfft), alpha_(alpha), window_(window) {}

Result<RollingWelch> RollingWelch::create(double sample_rate, std::size_t nfft, float alpha,
                                          Window window) {
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率必须为正");
    }
    if (nfft < 16) return Status(Errc::InvalidArgument, "nfft 至少 16");
    if (!(alpha > 0.0f && alpha <= 1.0f)) {
        return Status(Errc::InvalidArgument, "alpha 必须在 (0,1] 内");
    }
    return RollingWelch(sample_rate, nfft, alpha, window);
}

Result<Spectrum> RollingWelch::process(const Samples& in) {
    if (!all_finite(in)) return Status(Errc::InvalidArgument, "滚动 Welch 输入包含 NaN/Inf");
    buffer_.insert(buffer_.end(), in.begin(), in.end());

    const std::size_t hop = std::max<std::size_t>(1, nfft_ / 2);
    while (buffer_.size() >= nfft_) {
        Samples frame(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(nfft_));
        auto s = welch(frame, fs_, nfft_, 0.0f, window_);
        if (!s) return s.status();

        if (!ready_) {
            acc_   = s.value();
            ready_ = true;
        } else {
            for (std::size_t k = 0; k < acc_.db.size(); ++k) {
                const double old_p = std::pow(10.0, static_cast<double>(acc_.db[k]) / 10.0);
                const double new_p = std::pow(10.0, static_cast<double>(s.value().db[k]) / 10.0);
                acc_.db[k] = detail::power_to_db(
                    static_cast<float>((1.0 - alpha_) * old_p + alpha_ * new_p));
            }
            std::vector<float> sorted = acc_.db;
            acc_.noise_floor_db       = detail::median(std::move(sorted));
            const auto it = std::max_element(acc_.db.begin(), acc_.db.end());
            acc_.peak_bin  = static_cast<std::size_t>(it - acc_.db.begin());
            acc_.peak_db   = *it;
            acc_.peak_freq = acc_.freq_hz[acc_.peak_bin];
        }
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(hop));
    }
    if (!ready_) return Status(Errc::RuntimeError, "还没有凑齐一帧");
    return acc_;
}

void RollingWelch::reset() noexcept {
    buffer_.clear();
    acc_   = Spectrum{};
    ready_ = false;
}

const Spectrum& RollingWelch::spectrum() const noexcept { return acc_; }
bool            RollingWelch::ready() const noexcept { return ready_; }

// =============================================================================
//  流式突发跟踪
// =============================================================================
namespace {

/// 按"峰值 10%"细化边界，并按 min_len 过滤；返回 false 表示丢弃。
bool refine_segment(BurstSegment& seg, std::size_t min_len) {
    if (seg.samples.empty()) return false;
    float peak = 0.0f;
    for (float v : seg.samples) peak = std::max(peak, std::fabs(v));
    const float edge = 0.1f * peak;
    std::size_t lo = 0, hi = seg.samples.size();
    while (lo + 1 < hi && std::fabs(seg.samples[lo]) < edge) ++lo;
    while (hi > lo + 1 && std::fabs(seg.samples[hi - 1]) < edge) --hi;
    if (hi <= lo) return false;
    seg.begin += lo;
    seg.end = seg.begin + (hi - lo);
    if (hi - lo < min_len) return false;
    seg.samples = Samples(seg.samples.begin() + static_cast<std::ptrdiff_t>(lo),
                          seg.samples.begin() + static_cast<std::ptrdiff_t>(hi));
    return true;
}

}  // namespace

BurstTracker::BurstTracker(BurstTrackerOptions opt) : opt_(opt) {
    hop_ = std::max<std::size_t>(1, opt_.window);
    if (opt_.max_gap == 0) opt_.max_gap = std::max<std::size_t>(1, opt_.window / 2);
    history_.reserve(opt_.window);
}

Result<BurstTracker> BurstTracker::create(BurstTrackerOptions opt) {
    if (opt.window < 8) return Status(Errc::InvalidArgument, "window 至少 8");
    if (!std::isfinite(opt.threshold_db) || opt.threshold_db < 0.0f) {
        return Status(Errc::InvalidArgument, "threshold_db 必须是非负有限值");
    }
    if (opt.min_len == 0) opt.min_len = std::max<std::size_t>(1, opt.window / 2);
    if (opt.noise_init < opt.window) opt.noise_init = opt.window;
    return BurstTracker(opt);
}

Result<std::vector<BurstSegment>> BurstTracker::process(const Samples& in) {
    std::vector<BurstSegment> out;
    if (!all_finite(in)) return Status(Errc::InvalidArgument, "BurstTracker 输入包含 NaN/Inf");
    if (in.empty()) return out;

    const double thr_factor =
        std::pow(10.0, static_cast<double>(opt_.threshold_db) / 20.0);
    const double up_alpha   = 1.0 - std::exp(-1.0 / static_cast<double>(opt_.window));
    const double down_alpha = 0.25;

    for (float v : in) {
        const std::size_t idx = total_in_;
        ++total_in_;

        // 滑动 RMS（O(1) 更新）
        if (history_.size() < opt_.window) {
            history_.push_back(v);
            sum_sq_ += static_cast<double>(v) * v;
        } else {
            sum_sq_ -= static_cast<double>(history_[since_window_]) *
                       static_cast<double>(history_[since_window_]);
            history_[since_window_] = v;
            sum_sq_ += static_cast<double>(v) * v;
            since_window_ = (since_window_ + 1) % opt_.window;
        }
        if (history_.size() < opt_.window) continue;

        const double rms = std::sqrt(std::max(sum_sq_ / static_cast<double>(opt_.window), 0.0));
        const double thr = noise_rms_ * thr_factor;
        bool         above = rms > thr;
        const float  db    = static_cast<float>(20.0 * std::log10(std::max(rms, 1e-12) /
                                                                  std::max(noise_rms_, 1e-12)));

        // 初始噪声估计：前 noise_init 个样本只统计窗口 RMS，不判突发；
        // 统计完成后再开门限。这样既尊重 options.noise_init，又不会把突发本身
        // 当成噪声底（代价是流开始后的 noise_init 个样本内不报突发）。
        if (!noise_ready_) {
            if (total_in_ <= opt_.noise_init) {
                noise_sum_ += rms;
                ++noise_count_;
                above = false;
                if (total_in_ >= opt_.noise_init) {
                    noise_rms_   = std::max(noise_sum_ / static_cast<double>(noise_count_), 1e-6);
                    noise_ready_ = true;
                }
            } else {
                noise_rms_   = std::max(noise_rms_, 1e-6);
                noise_ready_ = true;
            }
        }

        // 噪声底自适应：下降快、上升慢；只在"明显低于门限"时更新，避免把突发本身当噪声。
        if (!active_ && !above) {
            if (rms < noise_rms_) {
                noise_rms_ += down_alpha * (rms - noise_rms_);
            } else if (rms < thr * 0.5) {
                noise_rms_ += up_alpha * (rms - noise_rms_);
            }
            noise_rms_ = std::max(noise_rms_, 1e-6);
        }

        if (!active_) {
            if (!above) continue;
            // 突发起点：把当前窗口（最近 window 个样本）按时间顺序回填进 active_。
            // history_ 是环形缓冲，since_window_ 指向最老的样本。
            active_samples_.resize(opt_.window);
            for (std::size_t i = 0; i < opt_.window; ++i) {
                active_samples_[i] = history_[(since_window_ + i) % opt_.window];
            }
            active_begin_ = (idx + 1 >= opt_.window) ? (idx + 1 - opt_.window) : 0;
            active_peak_db_ = db;
            active_ = true;
            gap_    = 0;
            continue;
        }

        active_samples_.push_back(v);
        active_peak_db_ = std::max(active_peak_db_, db);
        if (above) {
            gap_ = 0;
        } else {
            ++gap_;
            if (gap_ > opt_.max_gap) {
                BurstSegment seg;
                seg.begin   = active_begin_;
                seg.end     = total_in_ - gap_;
                seg.peak_db = active_peak_db_;
                const std::size_t keep =
                    (seg.end > seg.begin) ? (seg.end - seg.begin) : 0;
                if (keep < active_samples_.size()) active_samples_.resize(keep);
                seg.samples = std::move(active_samples_);
                if (refine_segment(seg, opt_.min_len)) out.push_back(std::move(seg));
                active_samples_.clear();
                active_ = false;
                gap_    = 0;
                active_peak_db_ = 0.0f;
            }
        }
    }
    return out;
}

Result<std::vector<BurstSegment>> BurstTracker::flush() {
    std::vector<BurstSegment> out;
    if (!active_) return out;
    BurstSegment seg;
    seg.begin   = active_begin_;
    seg.end     = total_in_;
    seg.peak_db = active_peak_db_;
    if (gap_ > 0 && gap_ < active_samples_.size()) active_samples_.resize(active_samples_.size() - gap_);
    seg.samples = std::move(active_samples_);
    if (refine_segment(seg, opt_.min_len)) out.push_back(std::move(seg));
    active_samples_.clear();
    active_ = false;
    gap_    = 0;
    return out;
}

void BurstTracker::reset() noexcept {
    history_.clear();
    sum_sq_       = 0.0;
    noise_rms_    = 1e-6;
    noise_sum_    = 0.0;
    noise_count_  = 0;
    noise_ready_  = false;
    total_in_     = 0;
    since_window_ = 0;
    active_       = false;
    active_samples_.clear();
    active_begin_   = 0;
    active_peak_db_ = 0.0f;
    gap_            = 0;
}

double BurstTracker::noise_rms() const noexcept { return noise_rms_; }

// =============================================================================
//  AGC
// =============================================================================
Agc::Agc(Options o) : opt_(o) {
    opt_.target_rms  = positive_finite_or(opt_.target_rms, 0.2);
    opt_.attack      = positive_finite_or(opt_.attack, 0.01);
    opt_.release     = positive_finite_or(opt_.release, 0.20);
    opt_.max_gain    = positive_finite_or(opt_.max_gain, 64.0);
    opt_.min_gain    = positive_finite_or(opt_.min_gain, 1e-4);
    // max_output <= 0 是"关闭限幅器"；只有非有限/负数才回退默认 1.0。
    if (!std::isfinite(opt_.max_output) || opt_.max_output < 0.0) opt_.max_output = 1.0;
    opt_.sample_rate = positive_finite_or(opt_.sample_rate, 48000.0);
    if (opt_.min_gain > opt_.max_gain) std::swap(opt_.min_gain, opt_.max_gain);

    // 标准语义：信号变强 -> 增益下降（attack）；信号变弱 -> 增益上升（release）。
    alpha_down_ = one_pole_alpha(opt_.attack, opt_.sample_rate);
    alpha_up_   = one_pole_alpha(opt_.release, opt_.sample_rate);

    // RMS 估计本身用一个固定的 10 ms 时间常数：它决定"多快看清当前功率"，
    // 而 attack/release 决定"增益多快跟过去"，两者职责不同。
    constexpr double kPowerTauSec = 0.01;
    beta_power_ = one_pole_alpha(kPowerTauSec, opt_.sample_rate);

    reset();
}

void Agc::process_inplace(Samples& x) {
    if (x.empty()) return;

    for (auto& sample : x) {
        const double v = static_cast<double>(sample);

        // 非有限样本不能污染功率估计：否则 mean_sq_ 永久 NaN，desired 回退到
        // max_gain，整路被放大 max_gain 倍且永不恢复。
        if (!std::isfinite(v)) {
            sample = 0.0f;
            mean_sq_ = opt_.target_rms * opt_.target_rms;
            continue;
        }
        if (!std::isfinite(mean_sq_)) mean_sq_ = opt_.target_rms * opt_.target_rms;

        // 1) 滑动均方（RMS 的平方），初始为 target_rms^2，避免冷启动时
        //    把"还没估计出功率"误当成极弱信号而先把增益冲到 max。
        mean_sq_ += beta_power_ * (v * v - mean_sq_);
        if (!std::isfinite(mean_sq_)) mean_sq_ = opt_.target_rms * opt_.target_rms;
        const double rms = std::sqrt(std::max(mean_sq_, 1e-20));

        // 2) 目标增益：输出 RMS 要达到 target_rms；夹在 [min_gain, max_gain]。
        double desired = opt_.target_rms / rms;
        // 计算异常时保持当前增益（不要回退到 max_gain）
        if (!std::isfinite(desired)) desired = gain_;
        desired = std::min(std::max(desired, opt_.min_gain), opt_.max_gain);

        // 3) 一阶平滑：增益下降用 attack（快），上升用 release（慢）。
        const double alpha = (desired > gain_) ? alpha_up_ : alpha_down_;
        gain_ += alpha * (desired - gain_);

        // 3.5) 逐样本限幅：静音后增益可能已经冲到 max_gain，强突发到来的第一个
        //      样本仍会放大 64 倍；这里直接按 max_output 把当前增益压到允许值，
        //      后续由 release 慢慢恢复。它不改变稳态 target_rms。
        if (opt_.max_output > 0.0) {
            const double mag = std::max(std::fabs(v), 1e-20);
            const double cap = opt_.max_output / mag;
            if (gain_ > cap) gain_ = cap;
        }
        gain_ = std::min(std::max(gain_, opt_.min_gain), opt_.max_gain);

        sample = static_cast<float>(v * gain_);
    }
}

void Agc::process_inplace(CSamples& x) {
    if (x.empty()) return;

    for (auto& sample : x) {
        const double re = static_cast<double>(sample.real());
        const double im = static_cast<double>(sample.imag());

        if (!std::isfinite(re) || !std::isfinite(im)) {
            sample   = Complex(0.0f, 0.0f);
            mean_sq_ = opt_.target_rms * opt_.target_rms;
            continue;
        }
        if (!std::isfinite(mean_sq_)) mean_sq_ = opt_.target_rms * opt_.target_rms;

        const double power = re * re + im * im;
        mean_sq_ += beta_power_ * (power - mean_sq_);
        if (!std::isfinite(mean_sq_)) mean_sq_ = opt_.target_rms * opt_.target_rms;
        const double rms = std::sqrt(std::max(mean_sq_, 1e-20));

        double desired = opt_.target_rms / rms;
        if (!std::isfinite(desired)) desired = gain_;
        desired = std::min(std::max(desired, opt_.min_gain), opt_.max_gain);

        const double alpha = (desired > gain_) ? alpha_up_ : alpha_down_;
        gain_ += alpha * (desired - gain_);
        if (opt_.max_output > 0.0) {
            const double mag = std::sqrt(std::max(power, 1e-40));
            const double cap = opt_.max_output / mag;
            if (gain_ > cap) gain_ = cap;
        }
        gain_ = std::min(std::max(gain_, opt_.min_gain), opt_.max_gain);
        sample = Complex(static_cast<float>(re * gain_), static_cast<float>(im * gain_));
    }
}

double Agc::gain() const noexcept { return gain_; }

void Agc::reset() noexcept {
    gain_    = 1.0;
    mean_sq_ = opt_.target_rms * opt_.target_rms;
}

}  // namespace my::dsp
