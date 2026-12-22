#include "my_cpp_libs/dsp/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "common.hpp"

namespace my::dsp {
namespace {

using detail::kPi;
using detail::kTwoPi;

/// 输入必须全部有限：NaN/Inf 会顺着解析信号/滤波器状态污染整段输出，
/// 且滤波器状态一旦变 NaN 就不会自行恢复。O(N) 逐元素检查，消息带第一个非法下标。
Status check_finite(const Samples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!std::isfinite(x[i])) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（第 " + std::to_string(i) + " 个样本）");
        }
    }
    return Ok();
}

/// 复基带版本：实部/虚部任一非有限都算非法。
Status check_finite(const CSamples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        const bool re_ok = std::isfinite(x[i].real());
        const bool im_ok = std::isfinite(x[i].imag());
        if (!re_ok || !im_ok) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（第 " + std::to_string(i) + " 个样本的" +
                              (re_ok ? "虚部" : "实部") + "）");
        }
    }
    return Ok();
}

/// 低通（二阶），cutoff <= 0 时用 min(fs/8, 4 kHz) 作为"音频/基带"默认。
///
/// 旧默认是 fs/200：在 fs=4kHz 时等于 20 Hz，50 Hz 的调制信号会被移相到反相
/// （实测默认路径与调制信号相关 -0.824，显式 200 Hz 时 +0.937）。音频/基带
/// 默认应该"足够宽"，让调用方按自己的符号率再收窄，而不是替用户做一个 20 Hz 的低通。
/// 设计失败不能静默跳过：返回 Status，由 demod_am/fm 透传给调用方。
Status lowpass_inplace(Samples& x, double cutoff_hz, double sample_rate) {
    if (cutoff_hz < 0.0) {
        return Status(Errc::InvalidArgument,
                      "解调低通截止频率不能为负: " + std::to_string(cutoff_hz));
    }
    const double fc =
        (cutoff_hz > 0.0) ? cutoff_hz : std::min(sample_rate / 8.0, 4000.0);
    if (fc <= 0.0 || fc >= sample_rate / 2.0) {
        return Status(Errc::InvalidArgument,
                      "解调低通截止频率必须在 (0, fs/2) 内: " + std::to_string(fc));
    }
    auto bq = biquad_design(BiquadType::Lowpass, fc, sample_rate, 0.70710678);
    if (!bq) return bq.status();
    biquad_apply(bq.value(), x);
    return Ok();
}

void remove_mean(Samples& x) {
    if (x.empty()) return;
    const double mean = std::accumulate(x.begin(), x.end(), 0.0) / static_cast<double>(x.size());
    for (auto& v : x) v = static_cast<float>(static_cast<double>(v) - mean);
}

/// 单音/基带信号的包络
Result<Samples> envelope_of(const Samples& x) {
    auto a = detail::analytic(x);
    if (!a) return a.status();
    Samples env(a.value().size());
    for (std::size_t i = 0; i < env.size(); ++i) env[i] = std::abs(a.value()[i]);
    return env;
}

/// 瞬时频率（Hz）。absolute=true 时保留载波中心频率 —— 解调 FSK 这种
/// 用绝对 mark/space 的场合必须这样，否则频率都被搬到了 0 附近。
Result<Samples> inst_freq_hz(const Samples& x, double sample_rate, bool absolute = false) {
    auto a = detail::analytic(x);
    if (!a) return a.status();
    auto df = detail::instantaneous_frequency(a.value(), /*remove_mean=*/!absolute);
    if (!df) return df.status();
    const double scale = sample_rate / kTwoPi;
    Samples      out(df.value().size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<float>(df.value()[i] * scale);
    }
    return out;
}

/// 按给定定时偏移做复信号的积分清零
std::vector<Complex> integrate_dump_complex(const CSamples& x, double sps, double offset) {
    std::vector<Complex> out;
    if (sps <= 1.0 || offset < 0.0) return out;
    // offset 允许大于信号长度（sps 很大时定时搜索范围会超出信号），必须先挡住：
    // 否则 (x.size() - offset) 为负，static_cast<size_t> 是未定义行为，
    // 紧接着 reserve(巨大值) 会抛 length_error 穿透 Result 边界。
    if (offset >= static_cast<double>(x.size())) return out;
    const std::size_t nsym = static_cast<std::size_t>(
        (static_cast<double>(x.size()) - offset) / sps);
    out.reserve(nsym);
    for (std::size_t k = 0; k < nsym; ++k) {
        const auto begin = static_cast<std::size_t>(
            std::llround(offset + static_cast<double>(k) * sps));
        const auto end = std::min<std::size_t>(
            x.size(),
            static_cast<std::size_t>(std::llround(offset + static_cast<double>(k + 1) * sps)));
        if (end <= begin) continue;
        Complex sum(0.0f, 0.0f);
        for (std::size_t i = begin; i < end; ++i) sum += x[i];
        out.push_back(sum / static_cast<float>(end - begin));
    }
    return out;
}

/// 符号间方差：定时对齐时最大（ASK 在 0/A 之间跳，FSK 在两个频率之间跳）
double symbol_variance(const Samples& sym) {
    if (sym.size() < 4) return -1.0;
    double mean = 0.0;
    for (float v : sym) mean += v;
    mean /= static_cast<double>(sym.size());
    double var = 0.0;
    for (float v : sym) var += (static_cast<double>(v) - mean) * (static_cast<double>(v) - mean);
    return var / static_cast<double>(sym.size());
}

/// 在 [0, sps) 内搜最佳符号定时。
///
/// 为什么需要它：突发检测给出的起点是按窗口算的，可能比真正的符号边界早
/// 半个符号；ASK/FSK 的解调是积分清零，定时偏了会同时吃到相邻符号。
Result<Samples> integrate_dump_best(const Samples& x, double sps) {
    Samples best;
    double  best_var = -1.0;
    for (int q = 0; q < 4; ++q) {
        auto sym = detail::integrate_dump(x, sps, static_cast<double>(q) * sps / 4.0);
        if (!sym) continue;
        const double var = symbol_variance(sym.value());
        if (var > best_var) {
            best_var = var;
            best     = sym.value();
        }
    }
    if (best.empty()) return Status(Errc::RuntimeError, "符号数不足（检查符号率）");
    return best;
}

/// 相位相干度：BPSK 的符号平方后应当同相，用 |Σs²|/Σ|s|² 衡量
double coherence(const std::vector<Complex>& syms) {
    if (syms.empty()) return 0.0;
    Complex sq_sum(0.0f, 0.0f);
    double  energy = 0.0;
    for (const auto& s : syms) {
        sq_sum += s * s;
        energy += std::norm(s);
    }
    if (energy <= 0.0) return 0.0;
    return std::abs(sq_sum) / energy;
}

/// 平均符号功率：用来挑定时。**不能只靠 coherence** —— BPSK 的符号只要落
/// 在实轴上（哪怕一半取自相邻符号），coherence 都是 1，定时错一个符号也看不出来。
double mean_power(const std::vector<Complex>& syms) {
    if (syms.empty()) return 0.0;
    double e = 0.0;
    for (const auto& s : syms) e += std::norm(s);
    return e / static_cast<double>(syms.size());
}

}  // namespace

// -----------------------------------------------------------------------------
//  模拟调制
// -----------------------------------------------------------------------------
Result<Samples> demod_am(const Samples& x, double sample_rate, double audio_cutoff_hz) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 32) return Status(Errc::InvalidArgument, "样本太少");
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");

    auto env = envelope_of(x);
    if (!env) return env.status();
    Samples out = env.value();
    remove_mean(out);
    if (auto st = lowpass_inplace(out, audio_cutoff_hz, sample_rate); !st) return st;
    return out;
}

Result<Samples> demod_fm(const Samples& x, double sample_rate, double audio_cutoff_hz) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 32) return Status(Errc::InvalidArgument, "样本太少");
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");

    auto f = inst_freq_hz(x, sample_rate);
    if (!f) return f.status();
    Samples out = f.value();
    remove_mean(out);
    if (auto st = lowpass_inplace(out, audio_cutoff_hz, sample_rate); !st) return st;
    return out;
}

// -----------------------------------------------------------------------------
//  数字调制
// -----------------------------------------------------------------------------
Result<std::vector<std::uint8_t>> demod_ask(const Samples& x, double sample_rate,
                                            double symbol_rate, float threshold) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 32) return Status(Errc::InvalidArgument, "样本太少");
    if (sample_rate <= 0.0 || symbol_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率/符号率必须为正");
    }
    const double sps = sample_rate / symbol_rate;
    if (sps < 2.0) return Status(Errc::InvalidArgument, "每符号采样数不足，至少 2");

    auto env = envelope_of(x);
    if (!env) return env.status();
    auto sym = integrate_dump_best(env.value(), sps);
    if (!sym) return sym.status();

    const auto [lo_it, hi_it] = std::minmax_element(sym.value().begin(), sym.value().end());
    const float lo = *lo_it;
    const float hi = *hi_it;
    if (threshold < 0.0f) threshold = 0.5f * (lo + hi);

    std::vector<std::uint8_t> bits(sym.value().size());
    for (std::size_t k = 0; k < bits.size(); ++k) {
        bits[k] = (sym.value()[k] > threshold) ? 1u : 0u;
    }
    return bits;
}

Result<std::vector<std::uint8_t>> demod_fsk(const Samples& x, double sample_rate,
                                            double symbol_rate, double mark_hz, double space_hz) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 32) return Status(Errc::InvalidArgument, "样本太少");
    if (sample_rate <= 0.0 || symbol_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率/符号率必须为正");
    }
    const double sps = sample_rate / symbol_rate;
    if (sps < 2.0) return Status(Errc::InvalidArgument, "每符号采样数不足，至少 2");

    // 旧实现不校验 mark/space：mark=3400 > fs/2、mark==space、space<0 都返回 Ok，
    // 再用垃圾参数判决出 BER≈0.5 的比特。2-FSK 的参考频率必须在 (0, fs/2)，
    // 且 mark 高于 space（接口约定 bit=1 对应 mark）。
    if (!std::isfinite(mark_hz) || !std::isfinite(space_hz)) {
        return Status(Errc::InvalidArgument, "mark/space 必须是有限值");
    }
    if (!(space_hz > 0.0) || !(mark_hz < sample_rate / 2.0) || !(space_hz < mark_hz)) {
        return Status(Errc::InvalidArgument,
                      "2-FSK 要求 0 < space < mark < fs/2（收到 space=" +
                          std::to_string(space_hz) + ", mark=" + std::to_string(mark_hz) +
                          ", fs=" + std::to_string(sample_rate) + "）");
    }

    auto f = inst_freq_hz(x, sample_rate, /*absolute=*/true);
    if (!f) return f.status();
    auto sym = integrate_dump_best(f.value(), sps);
    if (!sym) return sym.status();

    std::vector<std::uint8_t> bits(sym.value().size());
    for (std::size_t k = 0; k < bits.size(); ++k) {
        const double d_mark  = std::fabs(static_cast<double>(sym.value()[k]) - mark_hz);
        const double d_space = std::fabs(static_cast<double>(sym.value()[k]) - space_hz);
        bits[k]              = (d_mark < d_space) ? 1u : 0u;
    }
    return bits;
}

Result<std::vector<std::uint8_t>> demod_bpsk(const CSamples& x, double sample_rate,
                                             double symbol_rate) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 64) return Status(Errc::InvalidArgument, "样本太少");
    if (sample_rate <= 0.0 || symbol_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率/符号率必须为正");
    }
    const double sps = sample_rate / symbol_rate;
    if (sps < 4.0) return Status(Errc::InvalidArgument, "每符号采样数不足，BPSK 至少 4");

    // ---- 1) 平方环粗估载波频偏：x² 是一个纯音，频率 = 2×频偏 ----
    //
    // 旧实现固定补零到 4*n：1M 复样本 → 96 MB，10M 点 → ~1 GB，bad_alloc 会穿出
    // Result。补零并不能变出信息，峰值位置用抛物线插值细化即可；上限 1M 点
    // （sq + 一维 FFT 约 24 MB）先挡住内存炸弹。
    constexpr std::size_t kMaxBpskSamples = std::size_t(1) << 20;
    const std::size_t     n               = x.size();
    if (n > kMaxBpskSamples) {
        return Status(Errc::OutOfRange,
                      "BPSK 输入过长（上限 " + std::to_string(kMaxBpskSamples) + " 个复样本）");
    }
    CSamples sq(n);
    for (std::size_t i = 0; i < n; ++i) sq[i] = x[i] * x[i];

    const std::size_t nfft = detail::next_pow2(n);
    auto              spec = fft(sq, nfft);
    if (!spec) return spec.status();
    std::size_t peak_bin = 0;
    double      peak_mag = 0.0;
    for (std::size_t k = 0; k < spec.value().size(); ++k) {
        const double mag = std::abs(spec.value()[k]);
        if (mag > peak_mag) {
            peak_mag = mag;
            peak_bin = k;
        }
    }
    const double bin_hz = sample_rate / static_cast<double>(nfft);
    double       f2     = (peak_bin <= spec.value().size() / 2)
                              ? static_cast<double>(peak_bin) * bin_hz
                              : (static_cast<double>(peak_bin) - static_cast<double>(nfft)) * bin_hz;
    // 抛物线插值：把频偏估计从"一个 bin"细化到"0.1 个 bin"量级，代价只有三次 abs。
    if (peak_bin > 0 && peak_bin + 1 < spec.value().size()) {
        const double y0    = std::abs(spec.value()[peak_bin - 1]);
        const double y1    = std::abs(spec.value()[peak_bin]);
        const double y2    = std::abs(spec.value()[peak_bin + 1]);
        const double denom = y0 - 2.0 * y1 + y2;
        if (std::fabs(denom) > 1e-20) {
            const double delta = 0.5 * (y0 - y2) / denom;
            if (delta > -0.5 && delta < 0.5) {
                f2 = (static_cast<double>(peak_bin) + delta) * bin_hz;
                if (f2 > sample_rate / 2.0) f2 -= sample_rate;
            }
        }
    }

    // 平方环只能测到 |2*CFO|；当它接近 fs/2 时已经折回，测出的 CFO 幅度不再可信
    // （实测 CFO=1010 Hz @ fs=4k 时 BER≈0.46，但旧实现仍返回 Ok）。这里把
    // |CFO| ≈ fs/4 的模糊区明确标出来，而不是静默给错比特。
    if (std::fabs(f2) >= 0.9 * sample_rate / 2.0) {
        return Status(Errc::OutOfRange,
                      "BPSK 载波频偏超过平方环可测范围（|CFO| 需 < ~0.45*fs）");
    }
    const double cfo_mag = std::fabs(f2) / 2.0;

    // ---- 2) 频偏符号 + 符号定时：两个候选各试一遍，用相干度×功率挑 ----
    //
    // 平方环只能得到 |cfo|，符号（正负）丢了；符号挑错会让符号相位逐符号旋转，
    // 相干度 |Σs²|/Σ|s|² 会明显下降。定时则靠平均功率（对齐时每个符号窗
    // 都刚好覆盖一个符号，功率最大）。
    std::vector<Complex> best_syms;
    double               best_metric = -1.0;

    for (int sign = -1; sign <= 1; sign += 2) {
        const double cfo  = (sign < 0) ? -cfo_mag : cfo_mag;
        const double dphi = -kTwoPi * cfo / sample_rate;
        CSamples     derot(n);
        double       phase = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            derot[i] = x[i] * Complex(static_cast<float>(std::cos(phase)),
                                      static_cast<float>(std::sin(phase)));
            phase += dphi;
        }

        for (int q = 0; q < 4; ++q) {
            const double offset = static_cast<double>(q) * sps / 4.0;
            auto         syms   = integrate_dump_complex(derot, sps, offset);
            if (syms.size() < 8) continue;
            const double metric = coherence(syms) * mean_power(syms);
            if (metric > best_metric) {
                best_metric = metric;
                best_syms   = std::move(syms);
            }
        }
    }

    if (best_syms.size() < 8) return Status(Errc::RuntimeError, "符号数不足（检查符号率）");

    // ---- 3) 残余公共相位：BPSK 的 s_k = ±A e^{jθ}，s_k² 与比特无关 ----
    Complex sq_sum(0.0f, 0.0f);
    for (const auto& s : best_syms) sq_sum += s * s;
    const double  theta = 0.5 * std::arg(sq_sum);
    const Complex rot(std::cos(static_cast<float>(-theta)), std::sin(static_cast<float>(-theta)));

    std::vector<std::uint8_t> bits(best_syms.size());
    for (std::size_t k = 0; k < best_syms.size(); ++k) {
        const Complex s = best_syms[k] * rot;
        bits[k]         = (s.real() > 0.0f) ? 1u : 0u;
    }
    return bits;
}

std::vector<std::uint8_t> slice_bits(const Samples& soft) {
    std::vector<std::uint8_t> bits(soft.size());
    for (std::size_t i = 0; i < soft.size(); ++i) {
        bits[i] = (soft[i] > 0.5f) ? 1u : 0u;
    }
    return bits;
}

}  // namespace my::dsp
