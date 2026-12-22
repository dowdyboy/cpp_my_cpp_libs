#include "my_cpp_libs/dsp/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

#include "common.hpp"

namespace my::dsp {
namespace {

using detail::kPi;

/// 输入必须全部有限：NaN/Inf 会污染 FFT/瞬时频率，分类器随后会把 NaN 当成
/// "没有特征"并给出高置信度的错误结论。O(N) 逐元素检查，消息带第一个非法下标。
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

struct Stats {
    double mean = 0.0;
    double std  = 0.0;
    double max  = 0.0;
    double min  = 0.0;
};

/// 去掉两端各 10% 再统计：解析信号在两端有边缘效应，
/// 不裁会把"干净的单音"也算出 10% 的包络起伏。
Stats trimmed_stats(const std::vector<float>& v) {
    Stats s;
    if (v.empty()) return s;
    const std::size_t margin = v.size() / 10;
    const std::size_t begin  = margin;
    const std::size_t end    = v.size() - margin;
    if (end <= begin) return s;

    double sum = 0.0;
    s.max      = v[begin];
    s.min      = v[begin];
    for (std::size_t i = begin; i < end; ++i) {
        sum += v[i];
        s.max = std::max(s.max, static_cast<double>(v[i]));
        s.min = std::min(s.min, static_cast<double>(v[i]));
    }
    s.mean = sum / static_cast<double>(end - begin);

    double var = 0.0;
    for (std::size_t i = begin; i < end; ++i) {
        const double d = static_cast<double>(v[i]) - s.mean;
        var += d * d;
    }
    s.std = std::sqrt(var / static_cast<double>(end - begin));
    return s;
}

}  // namespace

// -----------------------------------------------------------------------------
//  突发检测
// -----------------------------------------------------------------------------
std::vector<Burst> detect_bursts(const Samples& x, std::size_t window, float threshold_db,
                                 std::size_t min_len) {
    std::vector<Burst> out;
    // 裸 vector 返回类型没有 Status 通道（改签名会破坏 API）：非有限输入直接返回空表，
    // 避免 NaN 参与前缀和/分位数后产出成百上千个假突发。头文件已写明该前置条件。
    if (!check_finite(x)) return out;
    // 前缀和 + 滑窗 RMS + 边界细化各一块 O(N) 缓冲；8M 点约 100 MB 量级，
    // 再大请先分帧（流式版 BurstTracker 就是为这个场景准备的）。
    constexpr std::size_t kMaxBurstSamples = std::size_t(1) << 23;
    if (x.size() > kMaxBurstSamples) return out;
    if (x.empty() || window == 0 || x.size() < window) return out;

    // 前缀和 -> 滑窗 RMS，O(N)
    std::vector<double> prefix(x.size() + 1, 0.0);
    for (std::size_t i = 0; i < x.size(); ++i) {
        prefix[i + 1] = prefix[i] + static_cast<double>(x[i]) * x[i];
    }
    const std::size_t nwin = x.size() - window + 1;
    std::vector<float> rms(nwin);
    for (std::size_t j = 0; j < nwin; ++j) {
        const double p = (prefix[j + window] - prefix[j]) / static_cast<double>(window);
        rms[j]         = static_cast<float>(std::sqrt(p));
    }

    // 噪声底：RMS 的 10% 分位数。
    // 用中位数在多突发、占空比高的采集里会失效（中位数落在信号电平上，
    // 门限被抬到信号之上，一个突发都检不出来）。10% 分位数的假设是
    // "至少有 10% 的时间是纯噪声"，这对突发通信是合理的；连续信号不适合用突发检测。
    // 全零区间会让它变成 0，这里夹一个极小值，语义变成"任何非零片段都算信号"。
    std::vector<float> sorted_rms = rms;
    std::nth_element(sorted_rms.begin(),
                     sorted_rms.begin() + static_cast<std::ptrdiff_t>(sorted_rms.size() / 10),
                     sorted_rms.end());
    float ref = sorted_rms[sorted_rms.size() / 10];
    if (ref < 1e-9f) ref = 1e-9f;
    const float thr = ref * std::pow(10.0f, threshold_db / 20.0f);

    if (min_len == 0) min_len = std::max<std::size_t>(1, window / 2);

    std::size_t i = 0;
    while (i < nwin) {
        if (rms[i] < thr) {
            ++i;
            continue;
        }
        std::size_t j    = i;
        float       peak = rms[i];
        while (j + 1 < nwin && rms[j + 1] >= thr) {
            ++j;
            peak = std::max(peak, rms[j]);
        }
        const std::size_t begin = i;
        const std::size_t end   = j + window;
        // min_len 必须在**边界细化之后**按真实样本数比较：这里的 end-begin 包含
        // 窗口拖尾（约 L + 2*window - 2），用它判长度会让默认 min_len 永远通过。
        Burst b;
        b.begin   = begin;
        b.end     = end;
        b.peak_db = detail::amp_to_db(peak / ref);
        out.push_back(b);
        i = j + 1;
    }

    // ---- 边界细化 ----
    // 粗边界是按窗口算的，最多会早/晚一个窗口（上面 window 个样本）。
    // 这里用 16 点滑窗幅度往回收，收到"超过突发峰值 10%"的位置为止。
    // 不细化的话，下游拿到的段会带一截静音，ASK/FSK 的符号定时会被带偏。
    if (!out.empty()) {
        constexpr int     kHalf   = 8;
        std::vector<float> prefix_abs(x.size() + 1, 0.0f);
        for (std::size_t k = 0; k < x.size(); ++k) {
            prefix_abs[k + 1] = prefix_abs[k] + std::fabs(x[k]);
        }
        auto env_at = [&](std::size_t idx) {
            const std::size_t lo = (idx > static_cast<std::size_t>(kHalf)) ? idx - kHalf : 0;
            const std::size_t hi = std::min(x.size(), idx + static_cast<std::size_t>(kHalf));
            if (hi <= lo) return 0.0f;
            return (prefix_abs[hi] - prefix_abs[lo]) / static_cast<float>(hi - lo);
        };

        for (auto& b : out) {
            float peak_env = 0.0f;
            for (std::size_t k = b.begin; k < b.end; ++k) peak_env = std::max(peak_env, env_at(k));
            const float edge = 0.1f * peak_env;
            std::size_t lo = b.begin;
            std::size_t hi = b.end;
            while (lo + 1 < hi && env_at(lo) < edge) ++lo;
            while (hi > lo + 1 && env_at(hi - 1) < edge) --hi;
            b.begin = lo;
            b.end   = hi;
        }

        // 细化后的真实长度才是 min_len 的判据
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [min_len](const Burst& b) {
                                     return b.end - b.begin < min_len;
                                 }),
                  out.end());
    }

    return out;
}

std::vector<Burst> detect_bursts(const CSamples& x, std::size_t window, float threshold_db,
                                 std::size_t min_len) {
    Samples mag(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) mag[i] = std::abs(x[i]);
    return detect_bursts(mag, window, threshold_db, min_len);
}

// -----------------------------------------------------------------------------
//  CFAR 检测
// -----------------------------------------------------------------------------
double cfar_ca_alpha(std::size_t train_cells, double pfa) {
    if (train_cells == 0 || !(pfa > 0.0 && pfa < 1.0)) return 0.0;
    const double n = 2.0 * static_cast<double>(train_cells);
    return n * (std::pow(pfa, -1.0 / n) - 1.0);
}

namespace {

/// dBFS -> 线性功率。Spectrum::db 的 0 dB 是"满幅正弦"，功率域用 10^(db/10)
/// 就得到相对满幅的功率；CFAR 只用相对量，归一化常数会同时出现在门限里。
double db_to_power(float db) {
    return std::pow(10.0, static_cast<double>(db) / 10.0);
}

/// CA / OS 共用的扫描骨架。ordered=false 取参考窗的平均功率，true 取第 rank 小。
///
/// 两端各 half = guard_cells + train_cells 个 bin 没有完整参考窗，直接不参与检测
/// （docs/08 §11 写明了这条约定）。参考窗最多 2*train_cells 个 float，
/// 整帧复用同一块，不在循环里分配。
template <class Spec>
std::vector<Detection> cfar_scan(const Spec& s, const CfarOptions& opt, bool ordered) {
    std::vector<Detection> out;
    const std::size_t      n = s.db.size();
    if (n == 0 || n != s.freq_hz.size()) return out;
    if (opt.train_cells == 0) return out;
    if (!(opt.pfa > 0.0 && opt.pfa < 1.0)) return out;
    // 先保证 train <= n，后面的 n - train 才不会回绕。
    if (opt.train_cells > n) return out;
    if (opt.guard_cells > n - opt.train_cells) return out;

    const std::size_t half = opt.guard_cells + opt.train_cells;  // <= n，不会溢出
    if (half > (n - 1) / 2) return out;  // 连一个完整参考窗都放不下

    const std::size_t nref  = 2 * opt.train_cells;
    const double      alpha = cfar_ca_alpha(opt.train_cells, opt.pfa);
    if (!(alpha > 0.0)) return out;

    // OS 的 rank 是 1-based（0 = 自动 ceil(3N/4)）。超范围时夹到 [1, N]：
    // 一个可夹的 rank 不值得把整帧判成非法。
    std::size_t rank = opt.os_rank;
    if (rank == 0) rank = nref - nref / 4;  // ceil(3N/4)，避免 3*N 溢出
    if (rank > nref) rank = nref;

    // min_snr_db 是功率 dB，线性域余量 = 10^(x/10)；<= 0 时不额外抬高。
    const double margin = (opt.min_snr_db > 0.0f)
                              ? std::pow(10.0, static_cast<double>(opt.min_snr_db) / 10.0)
                              : 1.0;

    std::vector<float> ref(nref);
    bool               in_run = false;
    Detection          best;

    for (std::size_t k = half; k + half < n; ++k) {
        // 参考窗：左侧 [k-half, k-guard)，右侧 (k+guard, k+half]，保护单元留在中间。
        std::size_t m = 0;
        for (std::size_t i = k - half; i < k - opt.guard_cells; ++i) {
            ref[m++] = static_cast<float>(db_to_power(s.db[i]));
        }
        for (std::size_t i = k + opt.guard_cells + 1; i <= k + half; ++i) {
            ref[m++] = static_cast<float>(db_to_power(s.db[i]));
        }

        double noise_power = 0.0;
        if (ordered) {
            const std::size_t idx = rank - 1;  // 第 rank 小 -> 0-based 下标
            std::nth_element(ref.begin(),
                             ref.begin() + static_cast<std::ptrdiff_t>(idx), ref.end());
            noise_power = static_cast<double>(ref[idx]);
        } else {
            double sum = 0.0;
            for (float p : ref) sum += static_cast<double>(p);
            noise_power = sum / static_cast<double>(nref);
        }

        const double threshold = alpha * noise_power * margin;
        const float  thr_db    = detail::power_to_db(static_cast<float>(threshold));
        if (s.db[k] > thr_db) {
            // 连续超门限的 bin 归成一个检测，保留其中最强（db 最大）的那个。
            if (!in_run || s.db[k] > best.db) {
                const float snr_db =
                    s.db[k] - detail::power_to_db(static_cast<float>(noise_power));
                best = Detection{k, s.freq_hz[k], s.db[k], thr_db, snr_db};
            }
            in_run = true;
        } else if (in_run) {
            out.push_back(best);
            in_run = false;
        }
    }
    if (in_run) out.push_back(best);
    return out;
}

}  // namespace

std::vector<Detection> ca_cfar(const Spectrum& s, const CfarOptions& opt) {
    return cfar_scan(s, opt, /*ordered=*/false);
}

std::vector<Detection> os_cfar(const Spectrum& s, const CfarOptions& opt) {
    return cfar_scan(s, opt, /*ordered=*/true);
}

std::vector<Detection> ca_cfar(const ComplexSpectrum& s, const CfarOptions& opt) {
    return cfar_scan(s, opt, /*ordered=*/false);
}

std::vector<Detection> os_cfar(const ComplexSpectrum& s, const CfarOptions& opt) {
    return cfar_scan(s, opt, /*ordered=*/true);
}

// -----------------------------------------------------------------------------
//  特征
// -----------------------------------------------------------------------------
Result<Features> analyze(const Samples& x, double sample_rate) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 64) return Status(Errc::InvalidArgument, "至少需要 64 个样本");
    // 解析信号走 next_pow2(n) 的 FFT；4M 点已经 ~32 MB/块，再大就不是"板端
    // 特征分析"而是离线批处理了。显式拒绝比 bad_alloc 穿出 Result 好定位。
    constexpr std::size_t kMaxAnalyzeSamples = std::size_t(1) << 22;
    if (x.size() > kMaxAnalyzeSamples) {
        return Status(Errc::OutOfRange,
                      "analyze 输入过长（上限 " + std::to_string(kMaxAnalyzeSamples) + " 个样本）");
    }
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");

    std::size_t nfft = detail::next_pow2(x.size() / 4);
    nfft             = std::clamp<std::size_t>(nfft, 64, 2048);
    if (nfft > x.size()) nfft = detail::next_pow2(x.size());
    if (nfft > x.size()) return Status(Errc::InvalidArgument, "信号太短");

    auto spec = welch(x, sample_rate, nfft, 0.5f, Window::Hann);
    if (!spec) return spec.status();
    const Spectrum& s = spec.value();

    Features f;
    f.sample_rate_hz = sample_rate;
    f.snr_db     = estimate_snr_db(s);
    f.center_freq_hz = 0.0;
    f.bandwidth_hz   = 0.0;

    // 线性功率 + 总功率
    std::vector<double> power(s.db.size());
    double              total = 0.0;
    for (std::size_t k = 0; k < s.db.size(); ++k) {
        power[k] = std::pow(10.0, static_cast<double>(s.db[k]) / 10.0);
        total += power[k];
    }

    if (total > 0.0) {
        double centroid = 0.0;
        for (std::size_t k = 0; k < s.db.size(); ++k) centroid += s.freq_hz[k] * power[k];
        f.center_freq_hz = centroid / total;

        // 峰值功率占总功率的比例：CW 的能量几乎全在一个 bin 里；FM/FSK/PSK
        // 把能量摊到旁瓣，比例明显低。它是功率比值，不随 fs 漂移。
        f.spectral_concentration =
            std::clamp(power[s.peak_bin] / total, 0.0, 1.0);
    }

    // -3 dB 带宽：从峰往两边走
    {
        const float target = s.peak_db - 3.0f;
        std::size_t lo     = s.peak_bin;
        std::size_t hi     = s.peak_bin;
        while (lo > 0 && s.db[lo] > target) --lo;
        while (hi + 1 < s.db.size() && s.db[hi] > target) ++hi;
        f.bandwidth_hz = static_cast<double>(s.freq_hz[hi] - s.freq_hz[lo]);
    }

    // 谱平坦度：几何平均 / 算术平均
    {
        double log_sum = 0.0;
        double sum     = 0.0;
        std::size_t n  = 0;
        for (std::size_t k = 1; k + 1 < power.size(); ++k) {
            const double p = std::max(power[k], 1e-20);
            log_sum += std::log(p);
            sum += p;
            ++n;
        }
        if (n > 0 && sum > 0.0) {
            f.spectral_flatness = std::exp(log_sum / static_cast<double>(n)) /
                                  (sum / static_cast<double>(n));
        }
    }

    // 关于峰的对称性：min/max 比
    {
        const std::size_t pk   = s.peak_bin;
        const std::size_t span = std::min(pk, s.db.size() - 1 - pk);
        double            num = 0.0, den = 0.0;
        for (std::size_t k = 1; k <= span; ++k) {
            const double a = std::max(power[pk - k], 1e-20);
            const double b = std::max(power[pk + k], 1e-20);
            num += std::min(a, b);
            den += std::max(a, b);
        }
        f.spectral_symmetry = (den > 0.0) ? num / den : 0.0;
    }

    // 解析信号：包络 + 瞬时频率
    auto analytic = detail::analytic(x);
    if (!analytic) return analytic.status();
    const CSamples& a = analytic.value();

    std::vector<float> envelope(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) envelope[i] = std::abs(a[i]);

    const Stats env = trimmed_stats(envelope);
    if (env.mean > 1e-9) f.envelope_cv = env.std / env.mean;

    // 低于 25% 峰值的比例（用裁剪后的区间）
    {
        const std::size_t margin = envelope.size() / 10;
        const std::size_t begin  = margin;
        const std::size_t end    = envelope.size() - margin;
        const double      thr    = 0.25 * env.max;
        if (end > begin && thr > 0.0) {
            std::size_t low = 0;
            for (std::size_t i = begin; i < end; ++i) {
                if (envelope[i] < thr) ++low;
            }
            f.envelope_low_frac = static_cast<double>(low) / static_cast<double>(end - begin);
        }
    }

    auto df = detail::instantaneous_frequency(a);
    if (!df) return df.status();
    {
        // 瞬时频率对噪声非常敏感（相位求导会放大白噪声），
        // 先做 5 点滑动平均再统计，否则 40 dB SNR 的纯 CW 都会被算成"有频率调制"。
        // 用 move 而不是拷贝：这里已经把瞬时频率的所有权接过来，后面不再需要 df。
        Samples v = std::move(df.value());
        if (v.size() > 16) {
            Samples sm(v.size());
            constexpr int kHalf = 2;
            for (std::size_t i = 0; i < v.size(); ++i) {
                const std::size_t lo = (i >= static_cast<std::size_t>(kHalf)) ? i - kHalf : 0;
                const std::size_t hi =
                    std::min(v.size() - 1, i + static_cast<std::size_t>(kHalf));
                double acc = 0.0;
                for (std::size_t j = lo; j <= hi; ++j) acc += v[j];
                sm[i] = static_cast<float>(acc / static_cast<double>(hi - lo + 1));
            }
            v.swap(sm);
        }

        const std::size_t margin = v.size() / 10;
        const std::size_t begin  = margin;
        const std::size_t end    = v.size() - margin;
        if (end > begin + 1) {
            double mean = 0.0, var = 0.0;
            for (std::size_t i = begin; i < end; ++i) mean += v[i];
            mean /= static_cast<double>(end - begin);
            for (std::size_t i = begin; i < end; ++i) {
                const double d = static_cast<double>(v[i]) - mean;
                var += d * d;
            }
            f.inst_freq_std = std::sqrt(var / static_cast<double>(end - begin));

            // "接近 0" 的判据用 std 而不是 max：瞬时频率的重尾让 max 被噪声尖峰
            // 支配，PSK（多数时间相位不变 + 少数跳变）才能和 FM（连续调制）分开。
            // 偏差直接写回 v 的 [begin,end)，不再为它分配一块 dev。
            const float quiet_thr = static_cast<float>(0.25 * f.inst_freq_std);
            std::size_t quiet     = 0;
            for (std::size_t i = begin; i < end; ++i) {
                const float d = static_cast<float>(static_cast<double>(v[i]) - mean);
                v[i]          = d;
                if (std::fabs(d) < quiet_thr) ++quiet;
            }
            f.inst_freq_quiet = static_cast<double>(quiet) / static_cast<double>(end - begin);
            f.inst_freq_two_level = detail::two_level_ratio(v.data() + begin, end - begin);
        }
    }

    return f;
}

// -----------------------------------------------------------------------------
//  复基带特征
// -----------------------------------------------------------------------------
Result<Features> analyze(const CSamples& x, double sample_rate) {
    if (auto st = check_finite(x); !st) return st;
    if (x.size() < 64) return Status(Errc::InvalidArgument, "至少需要 64 个样本");
    constexpr std::size_t kMaxAnalyzeSamples = std::size_t(1) << 22;
    if (x.size() > kMaxAnalyzeSamples) {
        return Status(Errc::OutOfRange,
                      "analyze 输入过长（上限 " + std::to_string(kMaxAnalyzeSamples) +
                          " 个复样本）");
    }
    if (sample_rate <= 0.0) return Status(Errc::InvalidArgument, "采样率必须为正");

    std::size_t nfft = detail::next_pow2(x.size() / 4);
    nfft             = std::clamp<std::size_t>(nfft, 64, 2048);
    if (nfft > x.size()) nfft = detail::next_pow2(x.size());
    if (nfft > x.size()) return Status(Errc::InvalidArgument, "信号太短");

    auto spec = welch(x, sample_rate, nfft, 0.5f, Window::Hann);
    if (!spec) return spec.status();
    const ComplexSpectrum& s = spec.value();

    Features f;
    f.sample_rate_hz = sample_rate;
    f.snr_db         = estimate_snr_db(s);

    std::vector<double> power(s.db.size());
    double              total = 0.0;
    for (std::size_t k = 0; k < s.db.size(); ++k) {
        power[k] = std::pow(10.0, static_cast<double>(s.db[k]) / 10.0);
        total += power[k];
    }
    if (total > 0.0) {
        double centroid = 0.0;
        for (std::size_t k = 0; k < s.db.size(); ++k) centroid += s.freq_hz[k] * power[k];
        f.center_freq_hz = centroid / total;
        f.spectral_concentration = std::clamp(power[s.peak_bin] / total, 0.0, 1.0);
    }

    {
        const float target = s.peak_db - 3.0f;
        std::size_t lo     = s.peak_bin;
        std::size_t hi     = s.peak_bin;
        while (lo > 0 && s.db[lo] > target) --lo;
        while (hi + 1 < s.db.size() && s.db[hi] > target) ++hi;
        f.bandwidth_hz = static_cast<double>(s.freq_hz[hi] - s.freq_hz[lo]);
    }

    {
        double      log_sum = 0.0;
        double      sum     = 0.0;
        std::size_t n       = 0;
        for (std::size_t k = 1; k + 1 < power.size(); ++k) {
            const double p = std::max(power[k], 1e-20);
            log_sum += std::log(p);
            sum += p;
            ++n;
        }
        if (n > 0 && sum > 0.0) {
            f.spectral_flatness = std::exp(log_sum / static_cast<double>(n)) /
                                  (sum / static_cast<double>(n));
        }
    }

    {
        const std::size_t pk   = s.peak_bin;
        const std::size_t span = std::min(pk, s.db.size() - 1 - pk);
        double            num = 0.0, den = 0.0;
        for (std::size_t k = 1; k <= span; ++k) {
            const double a = std::max(power[pk - k], 1e-20);
            const double b = std::max(power[pk + k], 1e-20);
            num += std::min(a, b);
            den += std::max(a, b);
        }
        f.spectral_symmetry = (den > 0.0) ? num / den : 0.0;
    }

    std::vector<float> envelope(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) envelope[i] = std::abs(x[i]);
    const Stats env = trimmed_stats(envelope);
    if (env.mean > 1e-9) f.envelope_cv = env.std / env.mean;
    {
        const std::size_t margin = envelope.size() / 10;
        const std::size_t begin  = margin;
        const std::size_t end    = envelope.size() - margin;
        const double      thr    = 0.25 * env.max;
        if (end > begin && thr > 0.0) {
            std::size_t low = 0;
            for (std::size_t i = begin; i < end; ++i) {
                if (envelope[i] < thr) ++low;
            }
            f.envelope_low_frac = static_cast<double>(low) / static_cast<double>(end - begin);
        }
    }

    // 复基带已经是解析信号：相位差分直接就是瞬时频率，不需要再做 Hilbert。
    Samples phase(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) phase[i] = std::arg(x[i]);
    detail::unwrap_phase(phase);
    Samples df(phase.size() - 1);
    double  mean = 0.0;
    for (std::size_t i = 1; i < phase.size(); ++i) {
        df[i - 1] = phase[i] - phase[i - 1];
        mean += df[i - 1];
    }
    if (!df.empty()) {
        mean /= static_cast<double>(df.size());
        for (auto& v : df) v -= static_cast<float>(mean);
    }
    if (df.size() > 16) {
        Samples sm(df.size());
        constexpr int kHalf = 2;
        for (std::size_t i = 0; i < df.size(); ++i) {
            const std::size_t lo =
                (i >= static_cast<std::size_t>(kHalf)) ? i - kHalf : 0;
            const std::size_t hi =
                std::min(df.size() - 1, i + static_cast<std::size_t>(kHalf));
            double acc = 0.0;
            for (std::size_t j = lo; j <= hi; ++j) acc += df[j];
            sm[i] = static_cast<float>(acc / static_cast<double>(hi - lo + 1));
        }
        df.swap(sm);
    }
    {
        const std::size_t margin = df.size() / 10;
        const std::size_t begin  = margin;
        const std::size_t end    = df.size() - margin;
        if (end > begin + 1) {
            double m = 0.0, var = 0.0;
            for (std::size_t i = begin; i < end; ++i) m += df[i];
            m /= static_cast<double>(end - begin);
            for (std::size_t i = begin; i < end; ++i) {
                const double d = static_cast<double>(df[i]) - m;
                var += d * d;
            }
            f.inst_freq_std = std::sqrt(var / static_cast<double>(end - begin));
            const float quiet_thr = static_cast<float>(0.25 * f.inst_freq_std);
            std::size_t quiet     = 0;
            for (std::size_t i = begin; i < end; ++i) {
                const float d = static_cast<float>(static_cast<double>(df[i]) - m);
                df[i]         = d;
                if (std::fabs(d) < quiet_thr) ++quiet;
            }
            f.inst_freq_quiet = static_cast<double>(quiet) / static_cast<double>(end - begin);
            f.inst_freq_two_level = detail::two_level_ratio(df.data() + begin, end - begin);
        }
    }

    return f;
}

// -----------------------------------------------------------------------------
//  识别
// -----------------------------------------------------------------------------
const char* modulation_name(Modulation m) noexcept {
    switch (m) {
        case Modulation::Noise: return "noise";
        case Modulation::CW: return "CW";
        case Modulation::AM: return "AM";
        case Modulation::ASK: return "ASK";
        case Modulation::FM: return "FM";
        case Modulation::FSK: return "FSK";
        case Modulation::PSK: return "PSK";
        case Modulation::Unknown:
        default: return "unknown";
    }
}

namespace {

float margin_confidence(double value, double threshold, double scale) {
    const double m = std::fabs(value - threshold) / std::max(scale, 1e-9);
    return static_cast<float>(std::clamp(0.5 + 0.5 * m, 0.0, 1.0));
}

}  // namespace

Classification classify(const Features& f) {
    Classification c;
    c.features = f;

    // 瞬时频率特征在 analyze() 里是 rad/sample；绝对门限换算成 Hz 后再比较。
    // 手工构造 Features（测试/外部调用）没填 sample_rate 时按 8 kHz 解释，
    // 兼容 0.1.9 及之前的标定（0.02 rad/sample @ 8k ≈ 25.5 Hz）。
    const double fs = (f.sample_rate_hz > 0.0) ? f.sample_rate_hz : 8000.0;
    const double inst_std_hz = f.inst_freq_std * fs / (2.0 * detail::kPi);
    constexpr double kCwStdHz    = 30.0;  // 手工构造 Features 时的旧判据
    constexpr double kFmScaleHz  = 60.0;
    // CW/FM 的判据用"峰值功率占比"而不是"瞬时频率 Hz 门限"：
    // 同一个 CW 在 20 dB SNR 下，8k 的 inst_std_hz=26、48k=147、192k=605，
    // 固定 30 Hz 会让 48k/192k 判成 FM（实测置信度还是 1.00）。
    // 峰值功率占比是功率比值，不随 fs 漂移（CW≈0.57~0.67，FM≈0.18~0.22）。
    constexpr double kCwConcentration = 0.45;
    // 手工构造 Features（测试/外部调用）不填 concentration 时保持旧行为。
    const bool has_concentration = f.spectral_concentration > 0.0;
    const bool cw_like =
        has_concentration
            ? (f.spectral_concentration >= kCwConcentration && f.inst_freq_quiet < 0.50)
            : (inst_std_hz < kCwStdHz);

    // 判决树（阈值都是在合成信号上标定的，见 tests/test_dsp.cpp）。
    // 顺序有意义：噪声 -> 单音 -> 调幅 -> 调频/FSK -> PSK -> 兜底。
    if (f.snr_db < 6.0 || f.spectral_flatness > 0.55) {
        c.modulation = Modulation::Noise;
        c.confidence = std::clamp(static_cast<float>((6.0 - f.snr_db) / 6.0 + 0.4), 0.0f, 1.0f);
        return c;
    }

    if (f.envelope_cv < 0.15 && cw_like) {
        c.modulation = Modulation::CW;
        c.confidence = has_concentration
                           ? margin_confidence(f.spectral_concentration, kCwConcentration, 0.25)
                           : margin_confidence(inst_std_hz, kCwStdHz, kCwStdHz);
        return c;
    }

    if (f.envelope_cv >= 0.30) {
        if (f.envelope_low_frac >= 0.30) {
            c.modulation = Modulation::ASK;
            c.confidence = margin_confidence(f.envelope_low_frac, 0.30, 0.30);
        } else {
            c.modulation = Modulation::AM;
            c.confidence = margin_confidence(f.envelope_low_frac, 0.30, 0.30);
        }
        return c;
    }

    // PSK 与 FSK 都是恒定包络、瞬时频率呈"两级/跳变"形态，单看 two_level
    // 会把真实 BPSK 判成 FSK（实测 BPSK: two_level≈0.96、quiet≈0.86；
    // FSK: two_level≈0.84、quiet≈0.03）。PSK 的关键是**多数时间相位不变**，
    // 所以 quiet 必须先判。
    if (f.inst_freq_quiet >= 0.50) {
        c.modulation = Modulation::PSK;
        c.confidence = margin_confidence(f.inst_freq_quiet, 0.50, 0.30);
        return c;
    }

    if (f.inst_freq_two_level >= 0.60) {
        c.modulation = Modulation::FSK;
        c.confidence = margin_confidence(f.inst_freq_two_level, 0.60, 0.30);
        return c;
    }

    if (inst_std_hz >= kCwStdHz) {
        c.modulation = Modulation::FM;
        c.confidence = margin_confidence(inst_std_hz, kCwStdHz, kFmScaleHz);
        return c;
    }

    c.modulation = Modulation::Unknown;
    c.confidence = 0.0f;
    return c;
}

}  // namespace my::dsp
