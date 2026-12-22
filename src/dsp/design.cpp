// =============================================================================
//  my::dsp 按指标设计滤波器
//
//  与 filter.cpp 的分工：
//    * filter.cpp 是"给定截止频率 + 抽头数 / Q"的轻量接口；
//    * 这里是"按指标设计"：FIR 由通带/阻带边缘与衰减自动定阶、选 Kaiser beta；
//      IIR 用 Butterworth / Chebyshev-I / Chebyshev-II 的模拟原型，频率预畸变后
//      做双线性变换，再拆成双二阶级联，系数用 double 设计、float 存储并复核稳定性。
//
//  数值约定（和 dsp.hpp 一致）：
//    * 对外用 float，内部推导全部用 double；
//    * 双线性变换取 s = (z-1)/(z+1)（即 z = (1+s)/(1-s)，T=2 归一化），
//      频率预畸变必须是 Ω = tan(π f / fs)，否则截止频率会偏；
//    * 不抛异常，失败走 Status；参数非法 InvalidArgument，数值上做不稳 OutOfRange。
//
//  IIR 归一化的两个细节（容易踩）：
//    1) 低通在 DC、高通在 Nyquist 归一化到 1。对偶数阶 Chebyshev-I 低通，
//       原型在 DC 本来就低 10^(-Rp/20)（偶数阶 Chebyshev-I 的 DC 是纹波谷，
//       不是纹波峰），这里按接口约定仍把 DC 拉回 1 —— 于是通带峰值变成
//       +Rp dB、峰峰值纹波仍是 Rp dB。奇数阶没有这个差别。
//    2) Chebyshev-II 的 stop_db 是"阻带边缘衰减"，freq_hz 因此被解释成阻带边缘
//       （不是 -3 dB 点）；原型在 Ω=1 处刚好衰减 stop_db，Ω>1 全程不劣于它。
//       Chebyshev-II 是**完整实现**（逆 Chebyshev 原型 + 虚轴零点，见
//       chebyshev2_prototype），没有降级路径；奇数阶的实极点会单独成为一阶节。
// =============================================================================

#include "my_cpp_libs/dsp/design.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>
#include <string>
#include <vector>

#include "common.hpp"

namespace my::dsp {
namespace {

using detail::kPi;
using detail::kTwoPi;

// -----------------------------------------------------------------------------
//  数值工具
// -----------------------------------------------------------------------------
/// 抽头数安全上限（与 filter.cpp 的 kMaxTaps 一致）：1M 抽头约 4 MB 系数，
/// 已经远超本库场景；超过它宁可返回 OutOfRange，也不让一个手滑的指标
/// 变成几 GB 的分配。
constexpr std::size_t kMaxKaiserTaps = std::size_t(1) << 20;

/// sin(πx)/(πx)，x -> 0 时取极限 1
double sinc(double x) {
    if (std::fabs(x) < 1e-12) return 1.0;
    const double pix = kPi * x;
    return std::sin(pix) / pix;
}

/// I0(x) 的幂级数：I0(x) = Σ ((x/2)^(2k) / (k!)^2)。
/// x <= 200 时 I0 不会溢出（I0(200) ≈ 2.4e85），级数收敛也够快。
double bessel_i0_series(double x) {
    const double y    = 0.25 * x * x;
    double       sum  = 1.0;
    double       term = 1.0;
    for (int k = 1; k <= 1000; ++k) {
        const double kk = static_cast<double>(k);
        term *= y / (kk * kk);
        sum += term;
        if (term <= sum * 1e-17) break;
    }
    return sum;
}

/// log(I0(x))，x >= 0。x > 200 时 I0 本身会溢出（beta 也能被用户传到任意大），
/// 改用渐近展开：I0(x) ~ e^x/√(2πx) (1 + 1/(8x) + 9/(128x²) + 225/(3072x³) + ...)，
/// x>200 处相对误差 ~1e-11，对窗系数（最终存 float）远远够用。
/// 先取对数还有一个好处：窗系数是 I0(arg)/I0(beta) 的比值，arg <= beta，
/// 在对数域相减永远不会得到 inf/inf。
double log_bessel_i0(double x) {
    if (!(x > 0.0)) return 0.0;
    if (x <= 200.0) return std::log(bessel_i0_series(x));
    const double inv  = 1.0 / x;
    const double poly = 1.0 + inv * (0.125 + inv * (9.0 / 128.0 +
                                              inv * (225.0 / 3072.0 +
                                                     inv * (11025.0 / 98304.0))));
    return x - 0.5 * std::log(kTwoPi * x) + std::log(poly);
}

/// Kaiser 窗权值（double，已归一化到峰值 1）。
/// 标准定义 w[i] = I0(beta·√(1-q²))/I0(beta)，q = (2i/(n-1) - 1)。
/// n 为偶数时中心落在两样本之间，按本库"窗函数归一化到峰值 1"的约定
/// （见 dsp.hpp 的 make_window）再整体除以峰值；n 为奇数时与标准 Kaiser 完全一致。
std::vector<double> kaiser_weights(std::size_t n, double beta) {
    std::vector<double> w(n, 1.0);
    if (n <= 1) return w;

    if (std::isnan(beta)) beta = 0.0;  // 没有错误通道：NaN 当成矩形窗最不意外
    beta = std::fabs(beta);             // I0 是偶函数，负 beta 等价于 |beta|
    if (beta > 1000.0) beta = 1000.0;   // 再大只剩中心抽头非零，没有实际意义
    if (beta <= 0.0) return w;          // 矩形窗

    const double denom = log_bessel_i0(beta);
    const double half  = 0.5 * static_cast<double>(n - 1);
    double       peak  = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        double q = (static_cast<double>(i) - half) / half;
        q        = std::min(1.0, std::max(-1.0, q));
        const double arg = beta * std::sqrt(std::max(0.0, 1.0 - q * q));
        double       v   = std::exp(log_bessel_i0(arg) - denom);
        if (!std::isfinite(v)) v = 0.0;
        w[i]  = v;
        peak  = std::max(peak, v);
    }
    if (peak > 0.0) {
        for (auto& v : w) v /= peak;
    }
    return w;
}

// -----------------------------------------------------------------------------
//  IIR 设计：模拟原型 -> 频带变换 -> 双线性变换 -> 双二阶级联
// -----------------------------------------------------------------------------
using Cplx = std::complex<double>;

/// 归一化模拟低通原型（截止/阻带边缘在 Ω=1）。
/// zeros_at_infinity 是"无穷远处的零点个数"——低通的分子常数项就是它。
struct AnalogProto {
    std::vector<Cplx> poles;
    std::vector<Cplx> zeros;                ///< 有限零点（虚轴上的共轭对）
    std::size_t       zeros_at_infinity = 0;
};

/// Butterworth：p_k = exp(jπ(2k+N+1)/(2N))，全在单位圆上、左半平面。
AnalogProto butterworth_prototype(std::size_t order) {
    AnalogProto proto;
    proto.poles.reserve(order);
    const double n = static_cast<double>(order);
    for (std::size_t k = 0; k < order; ++k) {
        const double ang = kPi * (2.0 * static_cast<double>(k) + n + 1.0) / (2.0 * n);
        proto.poles.emplace_back(std::cos(ang), std::sin(ang));
    }
    proto.zeros_at_infinity = order;
    return proto;
}

/// Chebyshev-I：ε=√(10^(Rp/10)-1)，μ=asinh(1/ε)/N，
/// p_k = -sinh(μ)sinθ_k + j cosh(μ)cosθ_k，θ_k = π(2k+1)/(2N)。
AnalogProto chebyshev1_prototype(std::size_t order, double ripple_db) {
    AnalogProto proto;
    proto.poles.reserve(order);
    const double eps = std::sqrt(std::pow(10.0, ripple_db / 10.0) - 1.0);
    const double n   = static_cast<double>(order);
    const double mu  = std::asinh(1.0 / eps) / n;
    for (std::size_t k = 0; k < order; ++k) {
        const double theta = kPi * (2.0 * static_cast<double>(k) + 1.0) / (2.0 * n);
        proto.poles.emplace_back(-std::sinh(mu) * std::sin(theta),
                                 std::cosh(mu) * std::cos(theta));
    }
    proto.zeros_at_infinity = order;
    return proto;
}

/// Chebyshev-II（逆 Chebyshev）：ε_s=√(10^(Rs/10)-1)，μ=asinh(ε_s)/N。
/// 极点 = 1/q_k，q_k 是"把 ε 换成 1/ε_s 的 Chebyshev-I 极点"；
/// 零点在 ±j/cosθ_k（cosθ_k=0 时是无穷远零点，对应奇数阶的实极点）。
/// 该原型的 |H(jΩ)|² = 1/(1+ε_s²/T_N²(1/Ω))：Ω=1 处恰好衰减 Rs，
/// Ω>1 全程不劣于 Rs，Ω→0 增益 1。
AnalogProto chebyshev2_prototype(std::size_t order, double stop_db) {
    AnalogProto proto;
    proto.poles.reserve(order);
    proto.zeros.reserve(order);
    const double eps_s = std::sqrt(std::pow(10.0, stop_db / 10.0) - 1.0);
    const double n     = static_cast<double>(order);
    const double mu    = std::asinh(eps_s) / n;
    for (std::size_t k = 0; k < order; ++k) {
        const double theta = kPi * (2.0 * static_cast<double>(k) + 1.0) / (2.0 * n);
        const Cplx   q(-std::sinh(mu) * std::sin(theta), std::cosh(mu) * std::cos(theta));
        proto.poles.push_back(1.0 / q);  // Re(q) < 0 => Re(1/q) < 0，仍在左半平面

        const double c = std::cos(theta);
        if (std::fabs(c) > 1e-12) {
            proto.zeros.emplace_back(0.0, 1.0 / c);
        } else {
            ++proto.zeros_at_infinity;  // 奇数阶中间那个实极点：零点在无穷远
        }
    }
    return proto;
}

/// 把根分成"复共轭对（取 Im>=0 的代表）"和"实根"。
/// 复对做对称化（a = (p + conj(q))/2，q 是与 p 配对的共轭根），
/// 保证下游 biquad 系数的虚部严格抵消。
struct GroupedRoots {
    std::vector<Cplx>  pairs;   ///< 每个元素代表一对 p / conj(p)
    std::vector<double> reals;
    bool                ok = true;
};

GroupedRoots group_roots(const std::vector<Cplx>& roots) {
    GroupedRoots      g;
    std::vector<bool> used(roots.size(), false);
    for (std::size_t i = 0; i < roots.size(); ++i) {
        if (used[i]) continue;
        if (std::fabs(roots[i].imag()) <= 1e-12) {
            used[i] = true;
            g.reals.push_back(roots[i].real());
            continue;
        }
        std::size_t best   = roots.size();
        double      best_d = std::numeric_limits<double>::infinity();
        for (std::size_t j = 0; j < roots.size(); ++j) {
            if (used[j] || j == i) continue;
            const double d = std::abs(roots[j] - std::conj(roots[i]));
            if (d < best_d) {
                best_d = d;
                best   = j;
            }
        }
        if (best == roots.size() || best_d > 1e-6 * std::max(1.0, std::abs(roots[i]))) {
            g.ok = false;
            return g;
        }
        used[i]    = true;
        used[best] = true;
        const Cplx avg = 0.5 * (roots[i] + std::conj(roots[best]));
        g.pairs.emplace_back(avg.real(), std::fabs(avg.imag()));
    }
    return g;
}

/// 一个二阶（或奇数阶时的一阶）节：1~2 个极点 + 0~2 个零点。
struct Section {
    std::vector<Cplx> poles;
    std::vector<Cplx> zeros;
};

/// 把极点/零点配成级联。总零点数 = 总极点数，配对规则：
///   * 复极点对优先配复零点对（Chebyshev-II 的零点对刚好一一对应）；
///   * 没有复零点了就配两个实零点（Butterworth/Chebyshev-I 的 ±1 零点）；
///   * 剩下一个实极点做一阶节，配一个实零点；实在只剩复零点对也允许
///     （一阶分母 + 二阶分子，仍是实系数、仍稳定）。
std::vector<Section> pair_into_sections(const std::vector<Cplx>& poles,
                                        const std::vector<Cplx>& zeros, bool& ok) {
    ok = true;
    std::vector<Section> out;
    const GroupedRoots gp = group_roots(poles);
    const GroupedRoots gz = group_roots(zeros);
    if (!gp.ok || !gz.ok) {
        ok = false;
        return out;
    }

    std::vector<Cplx>   zpairs = gz.pairs;
    std::vector<double> zreals = gz.reals;
    std::size_t         next_pair = 0;
    std::size_t         next_real = 0;

    auto take_two_reals = [&](Section& s) {
        if (next_real + 1 >= zreals.size()) return false;  // 剩余实零点不足两个
        s.zeros.emplace_back(zreals[next_real], 0.0);
        s.zeros.emplace_back(zreals[next_real + 1], 0.0);
        next_real += 2;
        return true;
    };

    for (const auto& pair : gp.pairs) {
        Section s;
        s.poles.push_back(pair);
        s.poles.push_back(std::conj(pair));
        if (next_pair < zpairs.size()) {
            s.zeros.push_back(zpairs[next_pair]);
            s.zeros.push_back(std::conj(zpairs[next_pair]));
            ++next_pair;
        } else {
            (void)take_two_reals(s);
        }
        out.push_back(std::move(s));
    }
    for (double rp : gp.reals) {
        Section s;
        s.poles.emplace_back(rp, 0.0);
        if (next_real < zreals.size()) {
            s.zeros.emplace_back(zreals[next_real], 0.0);
            ++next_real;
        } else if (next_pair < zpairs.size()) {
            s.zeros.push_back(zpairs[next_pair]);
            s.zeros.push_back(std::conj(zpairs[next_pair]));
            ++next_pair;
        }
        out.push_back(std::move(s));
    }
    if (next_pair != zpairs.size() || next_real != zreals.size()) ok = false;
    return out;
}

/// 极点半径（用于排序：阻尼大的放前面，贴近单位圆的放后面，减少中间级溢出）
double section_radius(const Section& s) {
    double r = 0.0;
    for (const auto& p : s.poles) r = std::max(r, std::abs(p));
    return r;
}

/// Section -> Biquad。系数用 double 算，最后按 float 复核极点稳定性。
/// lowpass_ref=true 时在 z=1（DC）归一化，否则在 z=-1（Nyquist）归一化；
/// 每一节都归一化到 1，级联在参考频率的增益就正好是 1。
Result<Biquad> section_to_biquad(const Section& sec, bool lowpass_ref) {
    if (sec.poles.empty() || sec.poles.size() > 2 || sec.zeros.size() > 2) {
        return Status(Errc::RuntimeError, "IIR 内部错误：节的阶数越界");
    }

    double a1 = 0.0;
    double a2 = 0.0;
    if (sec.poles.size() == 2) {
        a1 = -2.0 * sec.poles[0].real();  // (1 - p z^-1)(1 - conj(p) z^-1)
        a2 = std::norm(sec.poles[0]);
    } else {
        a1 = -sec.poles[0].real();
        a2 = 0.0;
    }

    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    if (sec.zeros.size() == 2) {
        // 两个零点不论实/共轭都适用：b1 = -(z1+z2)，b2 = z1*z2（实系数）
        b1 = -(sec.zeros[0] + sec.zeros[1]).real();
        b2 = (sec.zeros[0] * sec.zeros[1]).real();
    } else if (sec.zeros.size() == 1) {
        b1 = -sec.zeros[0].real();
    }

    const double num_ref = lowpass_ref ? (b0 + b1 + b2) : (b0 - b1 + b2);
    const double den_ref = lowpass_ref ? (1.0 + a1 + a2) : (1.0 - a1 + a2);
    if (!(std::fabs(num_ref) > 1e-12)) {
        return Status(Errc::OutOfRange,
                      "IIR 归一化参考频率落在零点上（freq_hz 太靠近 0 或 fs/2）");
    }
    if (!(std::fabs(den_ref) > 1e-300)) {
        return Status(Errc::OutOfRange, "IIR 极点落在归一化参考频率上");
    }
    // 整节增益 = scale *（分子多项式）：必须把 b0/b1/b2 一起缩放，
    // 只缩放 b0 会把分子另外两个系数留在原来的量级上（级联增益直接错几十 dB）。
    const double scale = den_ref / num_ref;
    b0 *= scale;
    b1 *= scale;
    b2 *= scale;

    Biquad bq;
    bq.b0 = static_cast<float>(b0);
    bq.b1 = static_cast<float>(b1);
    bq.b2 = static_cast<float>(b2);
    bq.a1 = static_cast<float>(a1);
    bq.a2 = static_cast<float>(a2);

    // 用**舍入后的 float 系数**复核二阶极点稳定性（和 filter.cpp 的 biquad_design 同口径）：
    //   |a2| < 1，1+a1+a2 > 0，1-a1+a2 > 0
    // 不检查的话极低/极高截止频率会静默输出发散的级联。
    const double fa1 = bq.a1;
    const double fa2 = bq.a2;
    if (!std::isfinite(bq.b0) || !std::isfinite(bq.b1) || !std::isfinite(bq.b2) ||
        !std::isfinite(fa1) || !std::isfinite(fa2) || !(std::fabs(fa2) < 1.0) ||
        !(1.0 + fa1 + fa2 > 0.0) || !(1.0 - fa1 + fa2 > 0.0)) {
        return Status(Errc::OutOfRange,
                      "IIR 级在 float 系数下不稳定（freq_hz 太靠近 0 或 fs/2，或阶数过高）");
    }
    return bq;
}

}  // namespace

// =============================================================================
//  Kaiser 窗
// =============================================================================
std::vector<float> make_kaiser_window(std::size_t n, double beta) {
    const std::vector<double> w = kaiser_weights(n, beta);
    std::vector<float>        out(w.size());
    for (std::size_t i = 0; i < w.size(); ++i) out[i] = static_cast<float>(w[i]);
    return out;
}

// =============================================================================
//  FIR（Kaiser 窗法）
// =============================================================================
Result<Fir> fir_design(const FirSpec& spec) {
    if (!(std::isfinite(spec.sample_rate) && spec.sample_rate > 0.0)) {
        return Status(Errc::InvalidArgument, "FIR 设计：采样率必须是正的有限值");
    }
    const double nyquist = 0.5 * spec.sample_rate;
    if (!(std::isfinite(spec.pass_hz) && spec.pass_hz > 0.0 && spec.pass_hz < nyquist)) {
        return Status(Errc::InvalidArgument, "FIR 设计：pass_hz 必须在 (0, fs/2) 内");
    }
    if (!(std::isfinite(spec.stop_hz) && spec.stop_hz > 0.0 && spec.stop_hz < nyquist)) {
        return Status(Errc::InvalidArgument, "FIR 设计：stop_hz 必须在 (0, fs/2) 内");
    }
    if (!(spec.pass_hz < spec.stop_hz)) {
        return Status(Errc::InvalidArgument, "FIR 设计：要求 pass_hz < stop_hz");
    }
    if (!(std::isfinite(spec.attenuation_db) && spec.attenuation_db > 0.0 &&
          spec.attenuation_db <= 180.0)) {
        return Status(Errc::InvalidArgument, "FIR 设计：attenuation_db 必须在 (0, 180] 内");
    }
    if (!(std::isfinite(spec.ripple_db) && spec.ripple_db > 0.0 && spec.ripple_db <= 3.0)) {
        return Status(Errc::InvalidArgument, "FIR 设计：ripple_db 必须在 (0, 3] 内");
    }

    // 通带纹波折算成"等效衰减"：δp = (10^(r/20)-1)/(10^(r/20)+1)，A = -20log10(δp)。
    // Kaiser 的阶数/beta 公式按最大偏差设计，取两者中更严的那个；衰减指标占主导时
    // 结果与直接代入 attenuation_db 完全一致（默认 60 dB + 0.1 dB 纹波就属这种）。
    const double amp      = std::pow(10.0, spec.ripple_db / 20.0);
    const double dp       = (amp - 1.0) / (amp + 1.0);
    const double a_ripple = -20.0 * std::log10(dp);
    double       A        = std::max(spec.attenuation_db, a_ripple);
    if (A > 180.0) A = 180.0;  // float 系数的量化底噪约 -140 dB，再算没有意义

    // Kaiser 经验公式：N ≈ (A - 7.95) / (2.285 * Δω)，Δω = 2π(stop-pass)/fs
    const double delta_w = kTwoPi * (spec.stop_hz - spec.pass_hz) / spec.sample_rate;
    const double n_est   = (A - 7.95) / (2.285 * delta_w);
    if (!(n_est <= static_cast<double>(kMaxKaiserTaps))) {
        return Status(Errc::OutOfRange,
                      "FIR 设计：过渡带过窄，估计抽头数超过内部上限 " +
                          std::to_string(kMaxKaiserTaps));
    }
    std::size_t taps = 3;
    if (n_est > 3.0) {
        taps = static_cast<std::size_t>(std::ceil(n_est));
        if ((taps % 2) == 0) ++taps;  // 线性相位奇数长（type I）
    }
    if (spec.max_taps != 0 && taps > spec.max_taps) {
        return Status(Errc::OutOfRange, "FIR 设计：所需抽头数 " + std::to_string(taps) +
                                            " 超过 max_taps " +
                                            std::to_string(spec.max_taps));
    }

    // 标准 Kaiser beta 选择
    double beta = 0.0;
    if (A > 50.0) {
        beta = 0.1102 * (A - 8.7);
    } else if (A >= 21.0) {
        beta = 0.5842 * std::pow(A - 21.0, 0.4) + 0.07886 * (A - 21.0);
    }

    const double fc     = 0.5 * (spec.pass_hz + spec.stop_hz) / spec.sample_rate;  // 归一化
    const double center = 0.5 * static_cast<double>(taps - 1);
    const std::vector<double> w = kaiser_weights(taps, beta);

    std::vector<double> h(taps, 0.0);
    double              sum = 0.0;
    for (std::size_t i = 0; i < taps; ++i) {
        const double t = static_cast<double>(i) - center;
        h[i]           = 2.0 * fc * sinc(2.0 * fc * t) * w[i];
        sum += h[i];
    }
    if (!std::isfinite(sum) || std::fabs(sum) < 1e-12) {
        return Status(Errc::RuntimeError, "FIR 设计：直流归一化失败（系数和为 0）");
    }

    Fir fir;
    fir.taps.resize(taps);
    for (std::size_t i = 0; i < taps; ++i) {
        fir.taps[i] = static_cast<float>(h[i] / sum);  // 直流增益 1
    }
    return fir;
}

// =============================================================================
//  IIR（模拟原型 + 双线性变换）
// =============================================================================
Result<std::vector<Biquad>> biquad_cascade(const IirSpec& spec) {
    if (!(std::isfinite(spec.sample_rate) && spec.sample_rate > 0.0)) {
        return Status(Errc::InvalidArgument, "IIR 设计：采样率必须是正的有限值");
    }
    if (!(std::isfinite(spec.freq_hz) && spec.freq_hz > 0.0 &&
          spec.freq_hz < 0.5 * spec.sample_rate)) {
        return Status(Errc::InvalidArgument, "IIR 设计：freq_hz 必须在 (0, fs/2) 内");
    }
    if (spec.order == 0 || spec.order > 8) {
        return Status(Errc::InvalidArgument, "IIR 设计：order 必须在 1~8 内");
    }
    if (spec.band != IirBand::Lowpass && spec.band != IirBand::Highpass) {
        return Status(Errc::InvalidArgument, "IIR 设计：只支持低通/高通");
    }
    const bool lowpass = (spec.band == IirBand::Lowpass);

    // 1) 模拟低通原型（Ω=1 是边缘）
    AnalogProto proto;
    switch (spec.type) {
        case IirType::Butterworth:
            proto = butterworth_prototype(spec.order);
            break;
        case IirType::Chebyshev1:
            if (!(std::isfinite(spec.ripple_db) && spec.ripple_db > 0.0 &&
                  spec.ripple_db <= 20.0)) {
                return Status(Errc::InvalidArgument,
                              "IIR 设计：Chebyshev-I 的 ripple_db 必须在 (0, 20] 内");
            }
            proto = chebyshev1_prototype(spec.order, spec.ripple_db);
            break;
        case IirType::Chebyshev2:
            if (!(std::isfinite(spec.stop_db) && spec.stop_db > 0.0 &&
                  spec.stop_db <= 180.0)) {
                return Status(Errc::InvalidArgument,
                              "IIR 设计：Chebyshev-II 的 stop_db 必须在 (0, 180] 内");
            }
            proto = chebyshev2_prototype(spec.order, spec.stop_db);
            break;
        default:
            return Status(Errc::InvalidArgument, "IIR 设计：未知的 IirType");
    }

    // 2) 频率预畸变 + 频带变换。
    //    低通：s -> s/Ω0；高通：s -> Ω0/s（原型无穷远零点因此落到原点）。
    const double omega = std::tan(kPi * spec.freq_hz / spec.sample_rate);
    if (!(std::isfinite(omega) && omega > 0.0)) {
        return Status(Errc::InvalidArgument, "IIR 设计：freq_hz 预畸变失败（过于接近 fs/2）");
    }

    std::vector<Cplx> s_poles;
    std::vector<Cplx> s_zeros;
    s_poles.reserve(proto.poles.size());
    s_zeros.reserve(proto.zeros.size());
    for (const auto& p : proto.poles) {
        s_poles.push_back(lowpass ? p * omega : omega / p);
    }
    for (const auto& z : proto.zeros) {
        s_zeros.push_back(lowpass ? z * omega : omega / z);
    }
    std::size_t zeros_at_infinity = proto.zeros_at_infinity;
    std::size_t zeros_at_origin   = 0;
    if (!lowpass) {
        zeros_at_origin   = proto.zeros_at_infinity;  // 低通原型 s=∞ -> 高通 s=0
        zeros_at_infinity = 0;
    }

    // 3) 双线性变换 z = (1+s)/(1-s)：左半平面 -> 单位圆内。
    const auto to_digital = [](const Cplx& s) {
        return (Cplx(1.0, 0.0) + s) / (Cplx(1.0, 0.0) - s);
    };
    std::vector<Cplx> d_poles;
    std::vector<Cplx> d_zeros;
    d_poles.reserve(s_poles.size());
    d_zeros.reserve(s_zeros.size() + zeros_at_infinity + zeros_at_origin);
    for (const auto& p : s_poles) d_poles.push_back(to_digital(p));
    for (const auto& z : s_zeros) d_zeros.push_back(to_digital(z));
    for (std::size_t i = 0; i < zeros_at_origin; ++i) d_zeros.emplace_back(1.0, 0.0);
    for (std::size_t i = 0; i < zeros_at_infinity; ++i) d_zeros.emplace_back(-1.0, 0.0);

    if (d_poles.size() != spec.order || d_zeros.size() != spec.order) {
        return Status(Errc::RuntimeError, "IIR 内部错误：原型极点/零点个数与阶数不符");
    }
    for (const auto& p : d_poles) {
        if (!(std::abs(p) < 1.0)) {
            return Status(Errc::OutOfRange, "IIR 设计：极点未落在单位圆内（数值退化）");
        }
    }

    // 4) 配成双二阶级联；阻尼大的节排前面，贴近单位圆的节排后面。
    bool                     ok = false;
    std::vector<Section>     sections = pair_into_sections(d_poles, d_zeros, ok);
    if (!ok) {
        return Status(Errc::RuntimeError, "IIR 内部错误：极点/零点无法配成实系数级联");
    }
    std::stable_sort(sections.begin(), sections.end(),
                     [](const Section& a, const Section& b) {
                         return section_radius(a) < section_radius(b);
                     });

    std::vector<Biquad> cascade;
    cascade.reserve(sections.size());
    for (const auto& sec : sections) {
        auto bq = section_to_biquad(sec, lowpass);
        if (!bq) return bq.status();
        cascade.push_back(bq.value());
    }
    return cascade;
}

}  // namespace my::dsp
