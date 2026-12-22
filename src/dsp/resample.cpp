// =============================================================================
//  my::dsp 有理数重采样：Kaiser 窗 sinc 插值
//
//  批处理 resample() 与流式 Resampler 共用同一套抽头计算（make_taps/evaluate），
//  所以 process()+flush() 与整段 resample() 是同一组系数、同一累加顺序，
//  逐点结果一致（远好于 1e-5 的容差要求）。
//
//  约定：
//    * 输入/输出是 float，权重与累加用 double；
//    * 边界按零延拓：插值窗口越过 0 或 n 的样本按 0 计；
//    * 每个输出都除以自己的权重和（DC 归一化），消除有限长核的幅度纹波；
//    * 无异常、无全局可变状态；每个 Resampler 实例互相独立（线程安全）。
// =============================================================================

#include "my_cpp_libs/dsp/resample.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "common.hpp"

namespace my::dsp {
namespace {

using detail::kPi;

/// Kaiser 窗 sinc 的半宽：每个输出用到 t 两侧各 K 个输入样本（共 2K 个抽头）。
constexpr int kHalfWidth = 32;
constexpr int kTapCount  = 2 * kHalfWidth;

/// Kaiser 窗形状参数。beta=8 对应约 80 dB 阻带衰减，与 resample.hpp 的质量目标一致。
constexpr double kKaiserBeta = 8.0;

/// up/down 上限：更大的有理数比没有实际意义，而且输出长度会迅速变得不可控。
constexpr int kMaxFactor = 4096;

/// 第一类零阶修正贝塞尔函数 I0(x)，幂级数展开：
///   I0(x) = sum_{k>=0} (x^2/4)^k / (k!)^2
/// 全部正项，收敛快；beta=8 时约 40 项就到 double 精度（相对误差 << 1e-12）。
double bessel_i0(double x) {
    const double y    = 0.25 * x * x;
    double       sum  = 1.0;
    double       term = 1.0;
    for (int k = 1; k <= 200; ++k) {
        const double kd = static_cast<double>(k);
        term *= y / (kd * kd);
        sum += term;
        if (term <= sum * 1e-17) break;
    }
    return sum;
}

/// 窗函数 w(u) = I0(beta * sqrt(1-(u/K)^2)) / I0(beta)，支撑为 |u| <= K。
double kaiser_window(double u, double inv_i0_beta) {
    if (std::fabs(u) > static_cast<double>(kHalfWidth)) return 0.0;
    const double r   = u / static_cast<double>(kHalfWidth);
    const double arg = kKaiserBeta * std::sqrt(std::max(0.0, 1.0 - r * r));
    return bessel_i0(arg) * inv_i0_beta;
}

/// 单个插值抽头 h(u) = 2*fc*sinc(2*fc*u)*w(u)，其中 scale = 2*fc = min(1, up/down)。
/// u==0 时取极限值 scale（sinc 定义）。
double kernel_tap(double u, double scale, double inv_i0_beta) {
    const double au = std::fabs(u);
    if (au > static_cast<double>(kHalfWidth)) return 0.0;
    const double z = scale * u;
    const double sinc_value = (std::fabs(z) < 1e-12) ? 1.0 : std::sin(kPi * z) / (kPi * z);
    return scale * sinc_value * kaiser_window(u, inv_i0_beta);
}

/// 一个输出样本对应的 2K 个权重。抽头 k = -K+1..K 的权重是 h(frac-k)，
/// 对应输入下标 base + k（base = floor(m*down/up)）。
struct Taps {
    double      weight[kTapCount] = {};
    double      sum               = 0.0;
    std::size_t base              = 0;
};

/// 有理数比（已约分）的公共参数。scale = min(1, up/down) = 2*fc（cycles/输入样本）。
struct Ratio {
    int    up     = 1;
    int    down   = 1;
    double scale  = 1.0;
    double inv_i0 = 1.0;
};

Ratio make_ratio(int up, int down) {
    Ratio r;
    r.up     = up;
    r.down   = down;
    r.scale  = std::min(1.0, static_cast<double>(up) / static_cast<double>(down));
    r.inv_i0 = 1.0 / bessel_i0(kKaiserBeta);
    return r;
}

/// 第 m 个输出：t = m*down/up，base = floor(t)，frac = t - base。
Taps make_taps(std::size_t m, std::size_t up, std::size_t down, const Ratio& ratio) {
    Taps tw;
    const std::size_t num = m * down;
    tw.base               = num / up;
    const double frac = static_cast<double>(num % up) / static_cast<double>(up);

    double sum = 0.0;
    for (int k = -kHalfWidth + 1; k <= kHalfWidth; ++k) {
        const double w = kernel_tap(frac - static_cast<double>(k), ratio.scale, ratio.inv_i0);
        // 抽头 k 存放在 [k + K - 1]，即 k=-K+1 -> 0，k=K -> 2K-1。
        tw.weight[k + kHalfWidth - 1] = w;
        sum += w;
    }
    tw.sum = sum;
    return tw;
}

/// 输出长度 ceil(n*up/down)，全程整数运算。
std::size_t output_length(std::size_t n, std::size_t up, std::size_t down) {
    return (n * up + down - 1) / down;
}

Status check_ratio(int up, int down) {
    if (up <= 0 || down <= 0) {
        return Status(Errc::InvalidArgument, "up/down 必须为正");
    }
    if (up > kMaxFactor || down > kMaxFactor) {
        return Status(Errc::OutOfRange,
                      "up/down 不能超过 " + std::to_string(kMaxFactor) + "（收到 up=" +
                          std::to_string(up) + ", down=" + std::to_string(down) + "）");
    }
    return Ok();
}

int gcd_int(int a, int b) {
    while (b != 0) {
        const int t = a % b;
        a           = b;
        b           = t;
    }
    return a;
}

Status require_finite(const Samples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!std::isfinite(x[i])) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（首个非法下标 " + std::to_string(i) + "）");
        }
    }
    return Ok();
}

Status require_finite(const CSamples& x) {
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!std::isfinite(x[i].real()) || !std::isfinite(x[i].imag())) {
            return Status(Errc::InvalidArgument,
                          "输入包含 NaN/Inf（首个非法下标 " + std::to_string(i) + "）");
        }
    }
    return Ok();
}

/// 用一组抽头做加权和；at(index) 负责边界零延拓。
template <class SampleAt>
float evaluate(const Taps& taps, SampleAt&& at) {
    double acc = 0.0;
    for (int i = 0; i < kTapCount; ++i) {
        const int k = i - kHalfWidth + 1;
        acc += taps.weight[i] * at(static_cast<std::ptrdiff_t>(taps.base) + k);
    }
    if (std::fabs(taps.sum) < 1e-12) return 0.0f;
    return static_cast<float>(acc / taps.sum);
}

/// 流式核心：从 output_index_ 开始，把当前已确定的输出全部算出来。
///
/// 确定条件（与 resample.hpp 一致）：n0 + K < 已接收样本数 —— 右侧所有抽头都真实
/// 存在；左侧越界部分在流开始时就是已知零延拓。
/// flushing=true 时改为按"总输出数"算完（调用方已向 history 补了 K 个零）。
///
/// history 中下标 i 对应全局输入下标 consumed + i；计算完成后丢弃后续输出不再
/// 需要的左侧历史（插值窗口左侧 K-1 个样本）。
Samples drain_ready(std::vector<float>& history, std::size_t& consumed, std::size_t& output_index,
                    std::size_t input_count, const Ratio& ratio, bool flushing,
                    std::size_t total_outputs) {
    Samples out;
    const std::size_t up   = static_cast<std::size_t>(ratio.up);
    const std::size_t down = static_cast<std::size_t>(ratio.down);
    const std::size_t half = static_cast<std::size_t>(kHalfWidth);

    auto sample_at = [&history, &consumed](std::ptrdiff_t idx) -> double {
        if (idx < 0) return 0.0;
        const std::size_t global = static_cast<std::size_t>(idx);
        // 左侧被裁掉的历史样本只可能是已经用不到的（见下方裁剪逻辑）。
        if (global < consumed) return 0.0;
        const std::size_t local = global - consumed;
        if (local >= history.size()) return 0.0;  // flush 补零之外的右边界
        return static_cast<double>(history[local]);
    };

    for (;;) {
        const std::size_t m = output_index;
        if (flushing && m >= total_outputs) break;

        const std::size_t base = (m * down) / up;
        if (!flushing && base + half >= input_count) break;

        const Taps taps = make_taps(m, up, down, ratio);
        out.push_back(evaluate(taps, sample_at));
        ++output_index;
    }

    // 后续输出至少需要输入下标 floor(output_index*down/up) - (K-1)。
    if (!flushing) {
        const std::size_t next_base = (output_index * down) / up;
        const std::size_t need_left =
            (next_base > half - 1) ? next_base - (half - 1) : std::size_t(0);
        const std::size_t keep_from = std::min(need_left, input_count);
        if (keep_from > consumed) {
            const std::size_t drop = std::min(keep_from - consumed, history.size());
            history.erase(history.begin(), history.begin() + static_cast<std::ptrdiff_t>(drop));
            consumed += drop;
        }
    }
    return out;
}

}  // namespace

// =============================================================================
//  批处理
// =============================================================================
Result<Samples> resample(const Samples& x, int up, int down) {
    const Status ratio_status = check_ratio(up, down);
    if (!ratio_status) return ratio_status;

    const int g = gcd_int(up, down);
    up /= g;
    down /= g;

    if (x.empty()) return Samples{};
    const Status finite = require_finite(x);
    if (!finite) return finite;
    if (up == down) return x;  // 1:1 直通

    const Ratio       ratio = make_ratio(up, down);
    const std::size_t n     = x.size();
    const std::size_t up_s  = static_cast<std::size_t>(up);
    const std::size_t down_s = static_cast<std::size_t>(down);
    const std::size_t out_n = output_length(n, up_s, down_s);

    auto sample_at = [&x, n](std::ptrdiff_t idx) -> double {
        if (idx < 0 || idx >= static_cast<std::ptrdiff_t>(n)) return 0.0;
        return static_cast<double>(x[static_cast<std::size_t>(idx)]);
    };

    Samples out(out_n);
    for (std::size_t m = 0; m < out_n; ++m) {
        out[m] = evaluate(make_taps(m, up_s, down_s, ratio), sample_at);
    }
    return out;
}

Result<CSamples> resample(const CSamples& x, int up, int down) {
    const Status ratio_status = check_ratio(up, down);
    if (!ratio_status) return ratio_status;

    const int g = gcd_int(up, down);
    up /= g;
    down /= g;

    if (x.empty()) return CSamples{};
    const Status finite = require_finite(x);
    if (!finite) return finite;
    if (up == down) return x;  // 1:1 直通

    const Ratio       ratio  = make_ratio(up, down);
    const std::size_t n      = x.size();
    const std::size_t up_s   = static_cast<std::size_t>(up);
    const std::size_t down_s = static_cast<std::size_t>(down);
    const std::size_t out_n  = output_length(n, up_s, down_s);

    // I/Q 用同一组实数系数：实部/虚部各自累加，相位关系天然保持。
    CSamples out(out_n);
    for (std::size_t m = 0; m < out_n; ++m) {
        const Taps taps = make_taps(m, up_s, down_s, ratio);
        double     re   = 0.0;
        double     im   = 0.0;
        for (int i = 0; i < kTapCount; ++i) {
            const int          k    = i - kHalfWidth + 1;
            const std::ptrdiff_t idx = static_cast<std::ptrdiff_t>(taps.base) + k;
            if (idx < 0 || idx >= static_cast<std::ptrdiff_t>(n)) continue;
            const Complex v = x[static_cast<std::size_t>(idx)];
            re += taps.weight[i] * static_cast<double>(v.real());
            im += taps.weight[i] * static_cast<double>(v.imag());
        }
        if (std::fabs(taps.sum) < 1e-12) {
            out[m] = Complex(0.0f, 0.0f);
        } else {
            out[m] = Complex(static_cast<float>(re / taps.sum),
                             static_cast<float>(im / taps.sum));
        }
    }
    return out;
}

// =============================================================================
//  流式
// =============================================================================
Resampler::Resampler(int up, int down) : up_(up), down_(down) {}

Result<Resampler> Resampler::create(int up, int down) {
    const Status ratio_status = check_ratio(up, down);
    if (!ratio_status) return ratio_status;
    const int g = gcd_int(up, down);
    return Resampler(up / g, down / g);
}

Result<Samples> Resampler::process(const Samples& in) {
    // 先校验再改状态：非法输入必须不推进历史/相位。
    const Status finite = require_finite(in);
    if (!finite) return finite;
    if (in.empty()) return Samples{};

    // 1:1（约分后只可能是 1/1）：与批处理一样直通，不引入 K 个样本的延迟。
    if (up_ == down_) return in;

    history_.insert(history_.end(), in.begin(), in.end());
    input_count_ += in.size();
    return drain_ready(history_, consumed_, output_index_, input_count_, make_ratio(up_, down_),
                       false, 0);
}

Result<Samples> Resampler::flush() {
    if (up_ == down_ || input_count_ == 0) {
        reset();
        return Samples{};
    }

    // 批量版在整段末尾按零延拓；补 K 个零即可覆盖所有剩余输出需要的右边界。
    history_.insert(history_.end(), static_cast<std::size_t>(kHalfWidth), 0.0f);
    const std::size_t total = output_length(input_count_, static_cast<std::size_t>(up_),
                                            static_cast<std::size_t>(down_));
    Samples out = drain_ready(history_, consumed_, output_index_, input_count_,
                              make_ratio(up_, down_), true, total);
    reset();
    return out;
}

void Resampler::reset() noexcept {
    history_.clear();
    consumed_     = 0;
    input_count_  = 0;
    output_index_ = 0;
}

int Resampler::up() const noexcept { return up_; }

int Resampler::down() const noexcept { return down_; }

}  // namespace my::dsp
