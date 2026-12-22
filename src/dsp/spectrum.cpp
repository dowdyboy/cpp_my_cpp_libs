#include "my_cpp_libs/dsp/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

// pocketfft 默认不带 plan 缓存（POCKETFFT_CACHE_SIZE=0）：每次 c2c 都新建 plan，
// 于是 analyze(8192) 的 7 段 Welch 会堆出上百次分配。给 8 个长度的缓存
// 足够覆盖 1024/2048/8192 这类常用长度；这个宏只影响本 TU（pocketfft 只在
// spectrum.cpp 里被 include）。构建系统若显式定义则尊重它。
#ifndef POCKETFFT_CACHE_SIZE
#  define POCKETFFT_CACHE_SIZE 8
#endif
#include "pocketfft_hdronly.h"

#include "common.hpp"

namespace my::dsp {
namespace {

using detail::kTwoPi;

/// 单次 FFT 的硬上限（复数点数）。4M 点约 32 MB 输入 + 32 MB 输出，
/// 这条线是「板端不要因为一个坏长度参数 OOM」的兜底，不是性能建议。
constexpr std::size_t kMaxFft = std::size_t(1) << 22;

/// 内部 FFT：调用方给输入/输出缓冲，避免每段 Welch 都分配两块 vector。
/// 注意 in/out 不能是同一块内存（pocketfft 的 c2c 不保证原地安全）。
void fft_into(const Complex* in, Complex* out, std::size_t n, bool forward) {
    // shape/stride 用 thread_local 复用：pocketfft 的 c2c 只读它们，但会在内部
    // 按值拷贝（每调用一次 4 个 vector 分配）。至少别让我们自己再分配两次。
    thread_local pocketfft::shape_t  shape;
    thread_local pocketfft::stride_t stride;
    static const pocketfft::shape_t axes{0};
    shape.assign(1, n);
    stride.assign(1, static_cast<std::ptrdiff_t>(sizeof(Complex)));
    pocketfft::c2c(shape, stride, stride, axes,
                   forward ? pocketfft::FORWARD : pocketfft::BACKWARD, in, out, 1.0f, 1);
}

/// 批量 FFT：rows 个长度 cols 的独立变换（按行连续存放，列方向变换）。
/// 一次 c2c 调用替代 rows 次：pocketfft 每次 c2c 都会在内部按值拷贝 shape/stride
/// 并建 multi_iter，段数多时这些固定开销比 FFT 本身还显眼。
void fft_many_into(const Complex* in, Complex* out, std::size_t rows, std::size_t cols) {
    thread_local pocketfft::shape_t  shape;
    thread_local pocketfft::stride_t stride;
    static const pocketfft::shape_t  axes{1};
    shape.resize(2);
    shape[0] = rows;
    shape[1] = cols;
    stride.resize(2);
    stride[0] = static_cast<std::ptrdiff_t>(cols * sizeof(Complex));
    stride[1] = static_cast<std::ptrdiff_t>(sizeof(Complex));
    pocketfft::c2c(shape, stride, stride, axes, pocketfft::FORWARD, in, out, 1.0f, 1);
}

/// 输入必须全部有限：NaN/Inf 一旦进 FFT，会顺着窗函数/累加把整段谱污染成 NaN，
/// 上层再把它当"没有特征"喂给分类器，就会得到自信的错误结论。O(N) 逐元素检查；
/// 失败消息带第一个非法下标，板端能直接定位坏数据的位置。
Status check_finite(const Samples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!std::isfinite(x[i])) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（第 " + std::to_string(i) + " 个样本）");
        }
    }
    return Ok();
}

Status check_finite(const CSamples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!std::isfinite(x[i].real()) || !std::isfinite(x[i].imag())) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（第 " + std::to_string(i) + " 个复样本）");
        }
    }
    return Ok();
}

Result<CSamples> transform(const CSamples& x, std::size_t nfft, bool forward) {
    if (x.empty() && nfft == 0) {
        return Status(Errc::InvalidArgument, "FFT 输入为空");
    }
    const std::size_t n = (nfft != 0) ? nfft : x.size();
    if (n == 0) return Status(Errc::InvalidArgument, "FFT 长度不能为 0");
    if (n > kMaxFft) {
        return Status(Errc::OutOfRange,
                      "FFT 长度超过上限 " + std::to_string(kMaxFft) + "（收到 " +
                          std::to_string(n) + "）");
    }

    CSamples in(n, Complex(0.0f, 0.0f));
    std::copy_n(x.begin(), std::min(x.size(), n), in.begin());
    CSamples out(n);
    fft_into(in.data(), out.data(), n, forward);
    return out;
}

}  // namespace

std::vector<float> make_window(Window type, std::size_t n) {
    std::vector<float> w(n, 1.0f);
    if (n < 2 || type == Window::Rect) return w;

    const double denom = static_cast<double>(n - 1);
    for (std::size_t i = 0; i < n; ++i) {
        const double x = kTwoPi * static_cast<double>(i) / denom;
        switch (type) {
            case Window::Hann:
                w[i] = static_cast<float>(0.5 - 0.5 * std::cos(x));
                break;
            case Window::Hamming:
                w[i] = static_cast<float>(0.54 - 0.46 * std::cos(x));
                break;
            case Window::Blackman:
                w[i] = static_cast<float>(0.42 - 0.5 * std::cos(x) + 0.08 * std::cos(2.0 * x));
                break;
            case Window::Rect:
            default:
                break;
        }
    }
    return w;
}

Result<CSamples> fft(const CSamples& x, std::size_t nfft) {
    return transform(x, nfft, /*forward=*/true);
}

Result<CSamples> ifft(const CSamples& x) {
    return transform(x, 0, /*forward=*/false);
}

// -----------------------------------------------------------------------------
//  Welch PSD
// -----------------------------------------------------------------------------
Result<Spectrum> welch(const Samples& x, double sample_rate, std::size_t nfft, float overlap,
                       Window window) {
    if (auto st = check_finite(x); !st) return st;
    if (x.empty()) return Status(Errc::InvalidArgument, "输入信号为空");
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");
    if (nfft < 16) return Status(Errc::InvalidArgument, "nfft 至少 16");
    if (nfft > kMaxFft) {
        return Status(Errc::OutOfRange,
                      "nfft 超过上限 " + std::to_string(kMaxFft) + "（收到 " +
                          std::to_string(nfft) + "）");
    }
    // 奇数 nfft 的最后一个 bin 不是 Nyquist，单边谱的顶 bin 同时混着负频率镜像，
    // 2 倍幅度定标在数学上不成立（实测满幅单音会少 6.02 dB）。这里直接拒绝：
    // 比"悄悄给出差 6 dB 的谱"诚实；需要奇数长度时先补零到偶数。
    if ((nfft % 2) != 0) {
        return Status(Errc::InvalidArgument,
                      "nfft 必须为偶数（奇数 nfft 的顶 bin 不是 Nyquist，幅度定标不成立）");
    }
    if (x.size() < nfft) {
        return Status(Errc::InvalidArgument,
                      "信号长度 " + std::to_string(x.size()) + " 小于 nfft " + std::to_string(nfft));
    }
    if (overlap < 0.0f || overlap >= 1.0f) {
        return Status(Errc::InvalidArgument, "overlap 必须在 [0,1) 内");
    }

    const std::vector<float> win = make_window(window, nfft);
    const double             wsum = std::accumulate(win.begin(), win.end(), 0.0);
    if (wsum <= 0.0) return Status(Errc::RuntimeError, "窗函数和为零");

    std::size_t hop = static_cast<std::size_t>(
        std::lround(static_cast<double>(nfft) * (1.0 - static_cast<double>(overlap))));
    hop = std::max<std::size_t>(1, hop);

    const std::size_t bins    = nfft / 2 + 1;
    const std::size_t nseg    = (x.size() - nfft) / hop + 1;
    if (nseg == 0) return Status(Errc::RuntimeError, "没有完整的分析窗");
    // 批量 FFT：一次 c2c 处理多段。逐段 fft() 会让固定开销（shape/stride/multi_iter）
    // 随段数线性增长（此前 analyze(8192) 162 次分配 / 869 KB）；批量后固定开销只付一次。
    // 但批量缓冲按 128 KiB 封顶：段数很多时按块处理，避免 1M 点采集一次分配 16 MB。
    const std::size_t kBatchBytes = std::size_t(128) * 1024;
    const std::size_t bytes_per_seg = 2 * sizeof(Complex) * nfft;  // in + out
    std::size_t       chunk = (bytes_per_seg > 0) ? (kBatchBytes / bytes_per_seg) : nseg;
    chunk = std::max<std::size_t>(1, std::min(chunk, nseg));

    std::vector<double> acc(bins, 0.0);
    CSamples            batch_in(chunk * nfft);
    CSamples            batch_out(chunk * nfft);

    for (std::size_t offset = 0; offset < nseg; offset += chunk) {
        const std::size_t rows = std::min(chunk, nseg - offset);
        for (std::size_t r = 0; r < rows; ++r) {
            const std::size_t start = (offset + r) * hop;
            // 去均值：直流不参与 PSD（否则噪声底被直流泄漏抬高）
            double mean = 0.0;
            for (std::size_t i = 0; i < nfft; ++i) mean += x[start + i];
            mean /= static_cast<double>(nfft);
            Complex* dst = batch_in.data() + r * nfft;
            for (std::size_t i = 0; i < nfft; ++i) {
                dst[i] = Complex(static_cast<float>((x[start + i] - mean) * win[i]), 0.0f);
            }
        }
        fft_many_into(batch_in.data(), batch_out.data(), rows, nfft);
        for (std::size_t r = 0; r < rows; ++r) {
            const Complex* row = batch_out.data() + r * nfft;
            for (std::size_t k = 0; k < bins; ++k) {
                const double re = row[k].real();
                const double im = row[k].imag();
                acc[k] += re * re + im * im;
            }
        }
    }
    const std::size_t segments = nseg;

    Spectrum s;
    s.sample_rate = sample_rate;
    s.nfft        = nfft;
    s.freq_hz.resize(bins);
    s.db.resize(bins);

    // 幅度归一化：满幅（幅度 1.0）正弦在峰值 bin 上 = 0 dB。
    // 窗后 DFT 在峰值 bin 上 |X| = A * Wsum / 2（Wsum = Σw），
    // 所以幅度估计 A = 2|X| / Wsum。（注意这里**没有** N：DFT 的求和里
    // 已经含了 N 个样本，再乘 N 会把满幅正弦算成 -60 dB。）
    const double denom = wsum;
    for (std::size_t k = 0; k < bins; ++k) {
        const double mean_power = acc[k] / static_cast<double>(segments);
        const double amp_scale  = (k == 0 || k == bins - 1) ? 1.0 : 2.0;
        const double amp        = amp_scale * std::sqrt(mean_power) / denom;
        s.freq_hz[k] = static_cast<float>(static_cast<double>(k) * sample_rate /
                                         static_cast<double>(nfft));
        s.db[k]      = detail::amp_to_db(static_cast<float>(amp));
    }

    std::vector<float> sorted_db = s.db;
    s.noise_floor_db = detail::median(std::move(sorted_db));

    const auto it = std::max_element(s.db.begin(), s.db.end());
    s.peak_bin  = static_cast<std::size_t>(it - s.db.begin());
    s.peak_db   = *it;
    s.peak_freq = s.freq_hz[s.peak_bin];
    return s;
}

// -----------------------------------------------------------------------------
//  复基带 Welch（双边谱）
// -----------------------------------------------------------------------------
Result<ComplexSpectrum> welch(const CSamples& x, double sample_rate, std::size_t nfft,
                              float overlap, Window window) {
    if (auto st = check_finite(x); !st) return st;
    if (x.empty()) return Status(Errc::InvalidArgument, "输入信号为空");
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");
    if (nfft < 16) return Status(Errc::InvalidArgument, "nfft 至少 16");
    if (nfft > kMaxFft) {
        return Status(Errc::OutOfRange,
                      "nfft 超过上限 " + std::to_string(kMaxFft) + "（收到 " +
                          std::to_string(nfft) + "）");
    }
    if (x.size() < nfft) {
        return Status(Errc::InvalidArgument,
                      "信号长度 " + std::to_string(x.size()) + " 小于 nfft " +
                          std::to_string(nfft));
    }
    if (overlap < 0.0f || overlap >= 1.0f) {
        return Status(Errc::InvalidArgument, "overlap 必须在 [0,1) 内");
    }

    const std::vector<float> win = make_window(window, nfft);
    const double             wsum = std::accumulate(win.begin(), win.end(), 0.0);
    if (wsum <= 0.0) return Status(Errc::RuntimeError, "窗函数和为零");

    std::size_t hop = static_cast<std::size_t>(
        std::lround(static_cast<double>(nfft) * (1.0 - static_cast<double>(overlap))));
    hop = std::max<std::size_t>(1, hop);

    const std::size_t nseg = (x.size() - nfft) / hop + 1;

    const std::size_t kBatchBytes   = std::size_t(128) * 1024;
    const std::size_t bytes_per_seg  = 2 * sizeof(Complex) * nfft;
    std::size_t       chunk = (bytes_per_seg > 0) ? (kBatchBytes / bytes_per_seg) : nseg;
    chunk                   = std::max<std::size_t>(1, std::min(chunk, nseg));

    std::vector<double> acc(nfft, 0.0);
    CSamples            batch_in(chunk * nfft);
    CSamples            batch_out(chunk * nfft);

    for (std::size_t offset = 0; offset < nseg; offset += chunk) {
        const std::size_t rows = std::min(chunk, nseg - offset);
        for (std::size_t r = 0; r < rows; ++r) {
            const std::size_t start = (offset + r) * hop;
            Complex           mean(0.0f, 0.0f);
            for (std::size_t i = 0; i < nfft; ++i) mean += x[start + i];
            mean /= static_cast<float>(nfft);
            Complex* dst = batch_in.data() + r * nfft;
            for (std::size_t i = 0; i < nfft; ++i) {
                dst[i] = (x[start + i] - mean) * win[i];
            }
        }
        fft_many_into(batch_in.data(), batch_out.data(), rows, nfft);
        for (std::size_t r = 0; r < rows; ++r) {
            const Complex* row = batch_out.data() + r * nfft;
            for (std::size_t k = 0; k < nfft; ++k) {
                acc[k] += std::norm(row[k]);
            }
        }
    }

    ComplexSpectrum s;
    s.sample_rate = sample_rate;
    s.nfft        = nfft;
    s.freq_hz.resize(nfft);
    s.db.resize(nfft);

    // 复信号没有负频率镜像：满幅复指数在峰值 bin 上 |X| = A*Wsum，
    // 所以 amp = |X|/Wsum（不乘 2，也没有 Nyquist 特例）。
    for (std::size_t k = 0; k < nfft; ++k) {
        const double mean_power = acc[k] / static_cast<double>(nseg);
        const double amp        = std::sqrt(mean_power) / wsum;
        const double bin        = (k <= nfft / 2) ? static_cast<double>(k)
                                                  : static_cast<double>(k) - static_cast<double>(nfft);
        s.freq_hz[k] = static_cast<float>(bin * sample_rate / static_cast<double>(nfft));
        s.db[k]      = detail::amp_to_db(static_cast<float>(amp));
    }

    std::vector<float> sorted_db = s.db;
    s.noise_floor_db             = detail::median(std::move(sorted_db));
    const auto it = std::max_element(s.db.begin(), s.db.end());
    s.peak_bin    = static_cast<std::size_t>(it - s.db.begin());
    s.peak_db     = *it;
    s.peak_freq   = s.freq_hz[s.peak_bin];
    return s;
}

namespace {

/// 真·prominence（dB）：峰顶相对"两侧最近的更高点之间、较浅那个谷底"的落差。
///
/// 这是地形学与光谱学共用的标准定义：prominence = h[k] - max(left_valley, right_valley)，
/// 其中 left_valley / right_valley 分别是"从峰顶往左/右走，直到遇到比它更高的 bin（或边界）
/// 这一路上的最小值"。
///
/// 为什么必须用真·prominence 而不是"高出噪声底多少"：
/// 单音 + 平坦噪声底的谱里，噪声 bin 的起伏幅度虽然只有 1~2 dB，但它们**整体**都远高于
/// 噪声底的估计值（median），于是"高出噪声底 6 dB"这类绝对门限会把几十个噪声 bin 判成峰。
/// 真·prominence 只看峰与它自己两侧谷底的落差，噪声起伏天然过不了 6 dB。
///
/// 代价与"到最近更高 bin 的距离"成正比；频谱通常只有几百到几千 bin，候选又少，
/// 实测可以忽略（见 docs/08 §9）。
float prominence_db(const std::vector<float>& db, std::size_t k) {
    const float top = db[k];

    float left_valley = top;
    for (std::size_t i = k; i-- > 0;) {
        if (db[i] > top) break;
        if (db[i] < left_valley) left_valley = db[i];
    }

    float right_valley = top;
    for (std::size_t i = k + 1; i < db.size(); ++i) {
        if (db[i] > top) break;
        if (db[i] < right_valley) right_valley = db[i];
    }

    const float valley = left_valley > right_valley ? left_valley : right_valley;
    return top - valley;
}

}  // namespace

namespace {

std::vector<Peak> find_peaks_impl(const std::vector<float>& db,
                                  const std::vector<float>& freq_hz, float noise_floor_db,
                                  float min_prominence_db, double min_sep_hz,
                                  std::size_t max_peaks) {
    std::vector<Peak> out;
    if (db.size() < 3 || max_peaks == 0 || db.size() != freq_hz.size()) return out;

    // 前置粗筛：噪声底附近整段跳过。它便宜，而且能挡住"整段谱都贴在噪声底"的情况；
    // 真正的判据是下面的真·prominence。两者都叫 min_prominence_db，语义是 AND。
    const float floor_db = noise_floor_db + min_prominence_db;

    struct Cand {
        std::size_t bin;
        float       db;
        float       prom;
    };
    std::vector<Cand> cands;
    for (std::size_t k = 1; k + 1 < db.size(); ++k) {
        if (db[k] < floor_db) continue;
        if (!(db[k] > db[k - 1] && db[k] >= db[k + 1])) continue;  // 局部极大
        const float prom = prominence_db(db, k);
        if (prom < min_prominence_db) continue;  // 真·prominence 门限
        cands.push_back({k, db[k], prom});
    }

    // 先按强度排序：max_peaks 截断要保留**最强的**几个，而不是恰好落在低频的那几个。
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.db > b.db; });

    for (const auto& c : cands) {
        if (out.size() >= max_peaks) break;
        bool too_close = false;
        for (const auto& p : out) {
            if (std::fabs(freq_hz[c.bin] - p.freq) < min_sep_hz) {
                too_close = true;
                break;
            }
        }
        if (!too_close) out.push_back(Peak{c.bin, freq_hz[c.bin], c.db, c.prom});
    }

    // 输出统一按频率升序（与 scipy.signal.find_peaks 的"按 index 升序"一致）。
    // 想要"最强的峰"请用 Spectrum::peak_freq / peak_db，或自己对 Peak::db 排序。
    std::sort(out.begin(), out.end(), [](const Peak& a, const Peak& b) { return a.freq < b.freq; });
    return out;
}

}  // namespace

std::vector<Peak> find_peaks(const Spectrum& s, float min_prominence_db, double min_sep_hz,
                             std::size_t max_peaks) {
    return find_peaks_impl(s.db, s.freq_hz, s.noise_floor_db, min_prominence_db, min_sep_hz,
                           max_peaks);
}

std::vector<Peak> find_peaks(const ComplexSpectrum& s, float min_prominence_db,
                             double min_sep_hz, std::size_t max_peaks) {
    return find_peaks_impl(s.db, s.freq_hz, s.noise_floor_db, min_prominence_db, min_sep_hz,
                           max_peaks);
}

float estimate_snr_db(const Spectrum& s) {
    const float snr = s.peak_db - s.noise_floor_db;
    return snr > 0.0f ? snr : 0.0f;
}

float estimate_snr_db(const ComplexSpectrum& s) {
    const float snr = s.peak_db - s.noise_floor_db;
    return snr > 0.0f ? snr : 0.0f;
}

namespace detail {

std::size_t next_pow2(std::size_t n) {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

float median(std::vector<float> v) {
    if (v.empty()) return 0.0f;
    const std::size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
    return v[mid];
}

Result<CSamples> analytic(const Samples& x) {
    const std::size_t n = x.size();
    if (n < 8) return Status(Errc::InvalidArgument, "解析信号至少要 8 个样本");

    const std::size_t nfft = next_pow2(n);
    if (nfft > kMaxFft) {
        return Status(Errc::OutOfRange,
                      "解析信号 FFT 长度超过上限 " + std::to_string(kMaxFft) + "（收到 " +
                          std::to_string(nfft) + "）");
    }
    CSamples in(nfft, Complex(0.0f, 0.0f));
    for (std::size_t i = 0; i < n; ++i) in[i] = Complex(x[i], 0.0f);

    CSamples spec(nfft);
    fft_into(in.data(), spec.data(), nfft, /*forward=*/true);

    // 解析信号：DC 与 Nyquist 保持，正频率 ×2，负频率置零
    for (std::size_t k = 1; k < nfft / 2; ++k) spec[k] *= 2.0f;
    for (std::size_t k = nfft / 2 + 1; k < nfft; ++k) spec[k] = Complex(0.0f, 0.0f);

    // 逆变换直接写回复用缓冲 in，再缩放到 [0,n)。
    fft_into(spec.data(), in.data(), nfft, /*forward=*/false);
    const float scale = 1.0f / static_cast<float>(nfft);
    for (std::size_t i = 0; i < n; ++i) in[i] *= scale;
    in.resize(n);
    return in;
}

void unwrap_phase(Samples& phase) {
    if (phase.size() < 2) return;
    // 注意：必须用**原始**相位做相邻差，不能拿"已修正的值"去比 ——
    // 否则一旦修正过一次，后续每一步都会再差一个 2π，越修越离谱。
    float offset   = 0.0f;
    float previous = phase[0];
    for (std::size_t i = 1; i < phase.size(); ++i) {
        const float raw = phase[i];
        const float d   = raw - previous;
        if (d > static_cast<float>(kPi)) {
            offset -= static_cast<float>(kTwoPi);
        } else if (d < -static_cast<float>(kPi)) {
            offset += static_cast<float>(kTwoPi);
        }
        phase[i] = raw + offset;
        previous = raw;
    }
}

Result<Samples> instantaneous_frequency(const CSamples& a, bool remove_mean) {
    if (a.size() < 3) return Status(Errc::InvalidArgument, "样本太少");
    Samples phase(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) phase[i] = std::arg(a[i]);
    unwrap_phase(phase);

    Samples df(phase.size() - 1);
    double  mean = 0.0;
    for (std::size_t i = 1; i < phase.size(); ++i) {
        df[i - 1] = phase[i] - phase[i - 1];
        mean += df[i - 1];
    }
    if (remove_mean) {
        mean /= static_cast<double>(df.size());
        for (auto& v : df) v -= static_cast<float>(mean);
    }
    return df;
}

double two_level_ratio(const float* v, std::size_t n, int bins) {
    if (v == nullptr || n == 0 || bins < 2) return 0.0;
    float lo = v[0], hi = v[0];
    for (std::size_t i = 1; i < n; ++i) {
        lo = std::min(lo, v[i]);
        hi = std::max(hi, v[i]);
    }
    if (!(hi > lo)) return 1.0;  // 常数信号：只在"一个电平"上，按"集中"处理

    std::vector<int> hist(static_cast<std::size_t>(bins), 0);
    const double     scale = static_cast<double>(bins - 1) / static_cast<double>(hi - lo);
    for (std::size_t i = 0; i < n; ++i) {
        int b = static_cast<int>(std::lround((v[i] - lo) * scale));
        b     = std::clamp(b, 0, bins - 1);
        ++hist[static_cast<std::size_t>(b)];
    }

    int first = -1, second = -1;
    for (int b = 0; b < bins; ++b) {
        if (first < 0 || hist[static_cast<std::size_t>(b)] > hist[static_cast<std::size_t>(first)]) {
            second = first;
            first  = b;
        } else if (second < 0 ||
                   hist[static_cast<std::size_t>(b)] > hist[static_cast<std::size_t>(second)]) {
            second = b;
        }
    }
    if (second < 0) return 1.0;

    // 两个主峰各自 ±1 个 bin 都算"落在电平上"
    int covered = 0;
    for (int b = 0; b < bins; ++b) {
        if (std::abs(b - first) <= 1 || std::abs(b - second) <= 1) {
            covered += hist[static_cast<std::size_t>(b)];
        }
    }
    return static_cast<double>(covered) / static_cast<double>(n);
}

Result<Samples> integrate_dump(const Samples& x, double samples_per_symbol, double offset) {
    if (samples_per_symbol <= 1.0) {
        return Status(Errc::InvalidArgument, "每符号采样数必须 > 1");
    }
    if (offset < 0.0 || offset >= samples_per_symbol) {
        return Status(Errc::InvalidArgument, "offset 必须落在 [0, sps) 内");
    }
    // offset 是 double，可能大于 x.size()：先判断再相减，避免负数转 size_t（UB）
    if (offset >= static_cast<double>(x.size())) {
        return Status(Errc::InvalidArgument, "样本数不足一个符号");
    }
    const std::size_t nsym = static_cast<std::size_t>(
        (static_cast<double>(x.size()) - offset) / samples_per_symbol);
    if (nsym == 0) return Status(Errc::InvalidArgument, "样本数不足一个符号");

    Samples out(nsym, 0.0f);
    for (std::size_t k = 0; k < nsym; ++k) {
        const std::size_t begin = static_cast<std::size_t>(
            std::llround(offset + static_cast<double>(k) * samples_per_symbol));
        const std::size_t end = std::min(
            x.size(), static_cast<std::size_t>(
                          std::llround(offset + static_cast<double>(k + 1) * samples_per_symbol)));
        if (end <= begin) continue;
        double sum = 0.0;
        for (std::size_t i = begin; i < end; ++i) sum += x[i];
        out[k] = static_cast<float>(sum / static_cast<double>(end - begin));
    }
    return out;
}

}  // namespace detail
}  // namespace my::dsp
