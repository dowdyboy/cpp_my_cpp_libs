// =============================================================================
//  my::dsp::design 单元测试
//
//  覆盖：Kaiser 窗（对称/边界/峰值）、Kaiser 窗 FIR 设计（-60 dB 指标）、
//        参数校验、Butterworth 低通/高通、Chebyshev-I、Chebyshev-II、
//        全类型稳定性（长脉冲响应）、BiquadFilter 流式一致性、奇数阶一阶节。
//
//  幅度响应一律用**直接 DFT/传递函数求值**（不用 FFT）：设计频率点不必落在
//  某个 bin 上，误差只有 double 舍入，判断 -0.5 dB / -50 dB 这类门限才可信。
// =============================================================================

#include "my_cpp_libs/dsp/design.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <vector>

#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/dsp/stream.hpp"
#include "test_framework.hpp"

MYTEST_SUITE("dsp_design");

namespace {

constexpr double kPi = 3.14159265358979323846;

/// FIR 幅度响应（dB，相对直流增益 1）。直接对抽头做 DTFT，任意频率可求。
double fir_mag_db(const my::dsp::Fir& fir, double freq_hz, double sample_rate) {
    double       re = 0.0;
    double       im = 0.0;
    const double w  = 2.0 * kPi * freq_hz / sample_rate;
    for (std::size_t i = 0; i < fir.taps.size(); ++i) {
        const double ph = w * static_cast<double>(i);
        re += static_cast<double>(fir.taps[i]) * std::cos(ph);
        im -= static_cast<double>(fir.taps[i]) * std::sin(ph);
    }
    return 20.0 * std::log10(std::max(std::hypot(re, im), 1e-300));
}

/// 双二阶级联的幅度响应（dB）。按 H(z) = Π (b0 + b1 z^-1 + b2 z^-2)/(1 + a1 z^-1 + a2 z^-2) 求值。
double cascade_mag_db(const std::vector<my::dsp::Biquad>& stages, double freq_hz,
                      double sample_rate) {
    const double              w  = 2.0 * kPi * freq_hz / sample_rate;
    const std::complex<double> zi = std::polar(1.0, -w);
    const std::complex<double> zi2 = zi * zi;
    std::complex<double>       h(1.0, 0.0);
    for (const auto& bq : stages) {
        const double b0 = bq.b0, b1 = bq.b1, b2 = bq.b2;
        const double a1 = bq.a1, a2 = bq.a2;
        const std::complex<double> num = b0 + b1 * zi + b2 * zi2;
        const std::complex<double> den = 1.0 + a1 * zi + a2 * zi2;
        h *= num / den;
    }
    return 20.0 * std::log10(std::max(std::abs(h), 1e-300));
}

/// Chebyshev-I 原型的理论衰减（dB）：10log10(1 + ε² T_N²(ratio))，
/// ratio 是 analog 频率比 Ω/Ωc = tan(πf/fs)/tan(πfc/fs)（预畸变后精确成立）。
double cheb1_atten_db(std::size_t order, double ripple_db, double ratio) {
    const double eps2 = std::pow(10.0, ripple_db / 10.0) - 1.0;
    double       tn   = 0.0;
    if (ratio <= 1.0) {
        const double x = std::min(1.0, std::max(-1.0, ratio));
        tn = std::cos(static_cast<double>(order) * std::acos(x));
    } else {
        tn = std::cosh(static_cast<double>(order) * std::acosh(ratio));
    }
    return 10.0 * std::log10(1.0 + eps2 * tn * tn);
}

my::dsp::IirSpec make_iir(my::dsp::IirType type, my::dsp::IirBand band, double freq,
                          double fs, std::size_t order) {
    my::dsp::IirSpec s;
    s.type        = type;
    s.band        = band;
    s.freq_hz     = freq;
    s.sample_rate = fs;
    s.order       = order;
    s.ripple_db   = 1.0;
    s.stop_db     = 40.0;
    return s;
}

}  // namespace

// -----------------------------------------------------------------------------
//  Kaiser 窗
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_kaiser_window) {
    using my::dsp::make_kaiser_window;

    // n=0：空窗；n=1：单个 1.0（0/0 的极限，取峰值 1）
    CHECK(make_kaiser_window(0, 8.0).empty());
    const auto single = make_kaiser_window(1, 8.0);
    CHECK_EQ(single.size(), std::size_t{1});
    CHECK_NEAR(single[0], 1.0, 1e-6);

    // n=2：两个端点权重相同，按本库"峰值 1"约定都归一化为 1
    const auto pair = make_kaiser_window(2, 8.0);
    CHECK_EQ(pair.size(), std::size_t{2});
    CHECK_NEAR(pair[0], pair[1], 1e-6);
    CHECK_NEAR(pair[0], 1.0, 1e-6);

    // 常规长度：对称、峰值 1、中心为峰、向两端单调下降
    const std::size_t n = 65;
    const auto        w = make_kaiser_window(n, 8.0);
    CHECK_EQ(w.size(), n);
    double peak = 0.0;
    for (float v : w) {
        EXPECT(std::isfinite(v));
        peak = std::max(peak, static_cast<double>(v));
    }
    EXPECT_NEAR(peak, 1.0, 1e-6);
    CHECK_NEAR(w[n / 2], 1.0, 1e-6);
    for (std::size_t i = 0; i < n; ++i) EXPECT_NEAR(w[i], w[n - 1 - i], 1e-6);
    for (std::size_t i = 0; i + 1 < n; ++i) {
        if (i < n / 2) {
            EXPECT(w[i] <= w[i + 1] + 1e-7);  // 中心左侧单调上升
        } else {
            EXPECT(w[i] >= w[i + 1] - 1e-7);  // 中心右侧单调下降
        }
    }

    // beta=0 退化为矩形窗
    for (float v : make_kaiser_window(17, 0.0)) CHECK_NEAR(v, 1.0, 1e-7);

    // beta 越大旁瓣越低：端点权重更小
    const auto small_beta = make_kaiser_window(33, 4.0);
    const auto large_beta = make_kaiser_window(33, 12.0);
    CHECK(small_beta[0] > large_beta[0]);
    CHECK_NEAR(small_beta[16], 1.0, 1e-6);
    CHECK_NEAR(large_beta[16], 1.0, 1e-6);

    // I0 是偶函数：负 beta 视作 |beta|
    const auto neg = make_kaiser_window(9, -6.0);
    const auto pos = make_kaiser_window(9, 6.0);
    for (std::size_t i = 0; i < neg.size(); ++i) CHECK_NEAR(neg[i], pos[i], 1e-6);
}

// -----------------------------------------------------------------------------
//  FIR Kaiser 窗设计
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_fir_kaiser_lowpass) {
    const double fs   = 48000.0;
    const double pass = 4000.0;
    const double stop = 6000.0;

    my::dsp::FirSpec spec;
    spec.pass_hz        = pass;
    spec.stop_hz        = stop;
    spec.sample_rate    = fs;
    spec.attenuation_db = 60.0;
    spec.ripple_db      = 0.1;

    CHECK_OK_VALUE(fir, my::dsp::fir_design(spec));

    const std::size_t m = fir.taps.size();
    CHECK(m >= 3);
    CHECK_EQ(m % 2, std::size_t{1});  // 线性相位 type I
    for (float h : fir.taps) EXPECT(std::isfinite(h));
    // 偶对称 = 线性相位
    for (std::size_t i = 0; i < m; ++i) EXPECT_NEAR(fir.taps[i], fir.taps[m - 1 - i], 1e-7);

    // 直流增益归一化为 1
    EXPECT_NEAR(fir_mag_db(fir, 0.0, fs), 0.0, 1e-3);

    // 通带：0.1*pass ~ 0.9*pass 全程 ±0.5 dB
    for (double f = 0.1 * pass; f <= 0.9 * pass; f += 25.0) {
        const double db = fir_mag_db(fir, f, fs);
        EXPECT(std::fabs(db) <= 0.5);
    }
    // 阻带：1.1*stop 以外 < -50 dB（设计指标 60 dB，留 10 dB 余量）
    for (double f = 1.1 * stop; f <= 0.98 * (0.5 * fs); f += 137.0) {
        EXPECT(fir_mag_db(fir, f, fs) < -50.0);
    }
    // 过渡带中心幅度有限（既不是 NaN 也不该是 0 dB）
    const double mid = fir_mag_db(fir, 0.5 * (pass + stop), fs);
    EXPECT(std::isfinite(mid));
    EXPECT(mid < 0.0);
    EXPECT(mid > -60.0);
}

MYTEST_CASE(dsp_design_fir_rejects_invalid) {
    my::dsp::FirSpec base;
    base.pass_hz        = 4000.0;
    base.stop_hz        = 6000.0;
    base.sample_rate    = 48000.0;
    base.attenuation_db = 60.0;
    base.ripple_db      = 0.1;

    // 返回错误码（成功返回 0，便于 EXPECT_EQ）
    const auto code_of = [](const my::dsp::FirSpec& s) {
        const auto r = my::dsp::fir_design(s);
        return r.ok() ? 0 : static_cast<int>(r.status().code());
    };
    const int kInvalid = static_cast<int>(my::Errc::InvalidArgument);
    const int kRange   = static_cast<int>(my::Errc::OutOfRange);

    {
        auto s = base;
        s.pass_hz = s.stop_hz;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.pass_hz = 9000.0;  // > stop
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.sample_rate = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.sample_rate = -48000.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.attenuation_db = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.attenuation_db = 180.5;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.ripple_db = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.ripple_db = 3.5;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.pass_hz = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.stop_hz = 0.5 * s.sample_rate;  // fs/2 不在 (0, fs/2) 内
        CHECK_EQ(code_of(s), kInvalid);
    }

    // max_taps：先拿到实际抽头数，再卡边界
    const auto good = my::dsp::fir_design(base);
    CHECK(good.ok());
    const std::size_t taps = good.value().taps.size();
    {
        auto s = base;
        s.max_taps = 10;  // 明显小于所需
        CHECK_EQ(code_of(s), kRange);
    }
    {
        auto s = base;
        s.max_taps = taps - 2;  // 差一个奇数长度
        CHECK_EQ(code_of(s), kRange);
    }
    {
        auto s = base;
        s.max_taps = taps;  // 正好够，应当成功
        CHECK(my::dsp::fir_design(s).ok());
    }
    {
        auto s = base;
        s.max_taps = 0;  // 0 = 不设上限
        CHECK(my::dsp::fir_design(s).ok());
    }
}

// -----------------------------------------------------------------------------
//  IIR：Butterworth
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_butterworth_lowpass) {
    const double fs = 48000.0;
    const double fc = 1000.0;

    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(make_iir(my::dsp::IirType::Butterworth,
                                                             my::dsp::IirBand::Lowpass, fc, fs,
                                                             4)));
    CHECK_EQ(cascade.size(), std::size_t{2});

    // 直流增益 1
    EXPECT_NEAR(cascade_mag_db(cascade, 0.0, fs), 0.0, 0.01);
    // Butterworth 在预畸变后的截止点恰好 -3.0103 dB
    EXPECT_NEAR(cascade_mag_db(cascade, fc, fs), -3.0103, 0.05);
    // -3 dB 点落在 cutoff ±10% 内
    EXPECT(cascade_mag_db(cascade, 0.9 * fc, fs) > -3.0);
    EXPECT(cascade_mag_db(cascade, 1.1 * fc, fs) < -3.0);
    // 2*cutoff 处 4 阶 Butterworth 衰减约 24 dB
    EXPECT(cascade_mag_db(cascade, 2.0 * fc, fs) < -20.0);
    // 继续升高只会更小
    EXPECT(cascade_mag_db(cascade, 4.0 * fc, fs) < cascade_mag_db(cascade, 2.0 * fc, fs));

    // 单级也都是稳定的
    for (const auto& bq : cascade) {
        EXPECT(std::fabs(bq.a2) < 1.0);
        EXPECT(1.0 + bq.a1 + bq.a2 > 0.0);
        EXPECT(1.0 - bq.a1 + bq.a2 > 0.0);
    }
}

MYTEST_CASE(dsp_design_butterworth_highpass) {
    const double fs = 48000.0;
    const double fc = 1000.0;

    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(make_iir(my::dsp::IirType::Butterworth,
                                                             my::dsp::IirBand::Highpass, fc, fs,
                                                             4)));
    CHECK_EQ(cascade.size(), std::size_t{2});

    // Nyquist 归一化到 1
    EXPECT_NEAR(cascade_mag_db(cascade, 0.5 * fs, fs), 0.0, 0.01);
    // -3 dB 在 cutoff 附近
    EXPECT_NEAR(cascade_mag_db(cascade, fc, fs), -3.0103, 0.05);
    EXPECT(cascade_mag_db(cascade, 0.9 * fc, fs) < -3.0);
    EXPECT(cascade_mag_db(cascade, 1.1 * fc, fs) > -3.0);
    // 低频必须被压下去（4 阶，250 Hz 处约 -48 dB）
    EXPECT(cascade_mag_db(cascade, 0.25 * fc, fs) < -30.0);
    // 直流处应有零点（理论上 -inf）
    EXPECT(cascade_mag_db(cascade, 1.0, fs) < -80.0);
}

// -----------------------------------------------------------------------------
//  IIR：Chebyshev-I
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_chebyshev1_lowpass) {
    const double fs  = 48000.0;
    const double fc  = 1000.0;
    const double rip = 1.0;

    my::dsp::IirSpec spec = make_iir(my::dsp::IirType::Chebyshev1, my::dsp::IirBand::Lowpass, fc,
                                     fs, 4);
    spec.ripple_db        = rip;
    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(spec));
    CHECK_EQ(cascade.size(), std::size_t{2});

    // 约定：低通在 DC 归一化到 1。偶数阶 Chebyshev-I 原型在 DC 是纹波谷
    // （比峰值低 Rp），所以这里的通带是 [0, +Rp] dB，峰峰值纹波仍是 Rp dB。
    EXPECT_NEAR(cascade_mag_db(cascade, 0.0, fs), 0.0, 0.02);
    double lo = 1e9;
    double hi = -1e9;
    for (double f = 0.0; f <= fc; f += 10.0) {
        const double db = cascade_mag_db(cascade, f, fs);
        lo              = std::min(lo, db);
        hi              = std::max(hi, db);
    }
    EXPECT(lo >= -0.05);                 // 通带低点就是 DC
    EXPECT(hi <= rip + 0.2);             // 不越过"纹波"上限
    EXPECT(hi - lo <= rip + 0.2);        // 峰峰值纹波 <= ripple + 0.2 dB

    // 截止点（预畸变后精确）落在纹波谷：相对 DC 正好 0 dB
    EXPECT_NEAR(cascade_mag_db(cascade, fc, fs), 0.0, 0.05);

    // 阻带形状与解析式一致（bilinear 的 ω -> tan(ω/2) 映射已算进 ratio）
    const double t = std::tan(kPi * fc / fs);
    for (double f : {2000.0, 3000.0, 6000.0, 12000.0}) {
        const double ratio    = std::tan(kPi * f / fs) / t;
        const double expected = cheb1_atten_db(4, rip, ratio) - rip;  // DC 归一化带来的 Rp 偏移
        const double actual   = -cascade_mag_db(cascade, f, fs);
        EXPECT_NEAR(actual, expected, 0.3);
    }
}

// -----------------------------------------------------------------------------
//  IIR：Chebyshev-II（逆 Chebyshev）
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_chebyshev2_lowpass) {
    const double fs  = 48000.0;
    const double fst = 2000.0;  // 阻带边缘（Chebyshev-II 的 freq_hz 按阻带边缘解释）
    const double rs  = 40.0;

    my::dsp::IirSpec spec = make_iir(my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Lowpass, fst,
                                     fs, 4);
    spec.stop_db          = rs;
    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(spec));
    CHECK_EQ(cascade.size(), std::size_t{2});

    // 低通在 DC 归一化到 1
    EXPECT_NEAR(cascade_mag_db(cascade, 0.0, fs), 0.0, 0.05);

    // 阻带（f >= 阻带边缘）全程不劣于 -Rs，留 3 dB 余量
    double worst = -1e9;
    for (double f = fst; f < 0.5 * fs; f += 50.0) {
        worst = std::max(worst, cascade_mag_db(cascade, f, fs));
    }
    EXPECT(worst <= -rs + 3.0);
    // 阻带边缘处约等于 -Rs
    EXPECT_NEAR(cascade_mag_db(cascade, fst, fs), -rs, 1.0);

    // 阻带里有真正的传输零点（逆 Chebyshev 的标志），扫细一点找最深点
    double deepest = 0.0;
    for (double f = fst; f < 0.5 * fs; f += 1.0) {
        deepest = std::min(deepest, cascade_mag_db(cascade, f, fs));
    }
    EXPECT(deepest < -60.0);

    // 远低于阻带边缘的通带接近 1（Chebyshev-II 通带是单调平坦的）
    for (double f = 0.0; f <= 0.3 * fst; f += 50.0) {
        EXPECT(std::fabs(cascade_mag_db(cascade, f, fs)) <= 0.5);
    }
}

MYTEST_CASE(dsp_design_chebyshev2_highpass) {
    const double fs  = 48000.0;
    const double fst = 2000.0;  // 阻带边缘：f <= fst 属于阻带

    my::dsp::IirSpec spec = make_iir(my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Highpass, fst,
                                     fs, 4);
    spec.stop_db          = 40.0;
    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(spec));
    CHECK_EQ(cascade.size(), std::size_t{2});

    // 高通在 Nyquist 归一化到 1
    EXPECT_NEAR(cascade_mag_db(cascade, 0.5 * fs, fs), 0.0, 0.05);
    // 低频阻带不劣于 -40 dB（留 3 dB）
    double worst = -1e9;
    for (double f = 1.0; f <= fst; f += 25.0) {
        worst = std::max(worst, cascade_mag_db(cascade, f, fs));
    }
    EXPECT(worst <= -40.0 + 3.0);
    // 高频通带（>= 3*fst，已越过 Chebyshev-II 的过渡带）接近 1
    for (double f = 3.0 * fst; f < 0.5 * fs; f += 250.0) {
        EXPECT(std::fabs(cascade_mag_db(cascade, f, fs)) <= 0.5);
    }
}

// -----------------------------------------------------------------------------
//  稳定性：所有类型 / 频带 / 阶数
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_iir_stability_all_types) {
    struct Combo {
        my::dsp::IirType type;
        my::dsp::IirBand band;
        const char*      name;
    };
    const Combo combos[] = {
        {my::dsp::IirType::Butterworth, my::dsp::IirBand::Lowpass, "butter-lp"},
        {my::dsp::IirType::Butterworth, my::dsp::IirBand::Highpass, "butter-hp"},
        {my::dsp::IirType::Chebyshev1, my::dsp::IirBand::Lowpass, "cheb1-lp"},
        {my::dsp::IirType::Chebyshev1, my::dsp::IirBand::Highpass, "cheb1-hp"},
        {my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Lowpass, "cheb2-lp"},
        {my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Highpass, "cheb2-hp"},
    };

    for (const auto& c : combos) {
        for (std::size_t order = 1; order <= 8; ++order) {
            const auto r = my::dsp::biquad_cascade(
                make_iir(c.type, c.band, 1000.0, 48000.0, order));
            EXPECT(r.ok());
            if (!r.ok()) {
                std::printf("         %s order=%zu 设计失败: %s\n", c.name, order,
                            r.status().to_string().c_str());
                continue;
            }
            const auto& stages = r.value();
            EXPECT_EQ(stages.size(), (order + 1) / 2);
            for (const auto& bq : stages) {
                EXPECT(std::isfinite(bq.b0) && std::isfinite(bq.b1) &&
                       std::isfinite(bq.b2) && std::isfinite(bq.a1) && std::isfinite(bq.a2));
                EXPECT(std::fabs(bq.a2) < 1.0);
                EXPECT(1.0 + bq.a1 + bq.a2 > 0.0);
                EXPECT(1.0 - bq.a1 + bq.a2 > 0.0);
            }

            // 长脉冲响应：20000 点内不发散/NaN，尾部已经衰减掉
            if (order == 1 || order == 4 || order == 8) {
                my::dsp::Samples x(20000, 0.0f);
                x[0] = 1.0f;
                for (const auto& bq : stages) my::dsp::biquad_apply(bq, x);

                bool   finite = true;
                double peak   = 0.0;
                double tail   = 0.0;
                for (std::size_t i = 0; i < x.size(); ++i) {
                    if (!std::isfinite(x[i])) finite = false;
                    peak = std::max(peak, std::fabs(static_cast<double>(x[i])));
                    if (i + 200 >= x.size()) {
                        tail = std::max(tail, std::fabs(static_cast<double>(x[i])));
                    }
                }
                EXPECT(finite);
                EXPECT(peak < 1.0e4);   // 没有中间级爆掉
                EXPECT(tail < 1.0e-3);  // 20000 点后已经衰减
            }
        }
    }
}

// -----------------------------------------------------------------------------
//  与 BiquadFilter 的流式处理对接
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_cascade_streams_through_biquad_filter) {
    const double fs = 48000.0;
    CHECK_OK_VALUE(cascade, my::dsp::biquad_cascade(make_iir(my::dsp::IirType::Butterworth,
                                                             my::dsp::IirBand::Lowpass, 1000.0,
                                                             fs, 4)));
    CHECK_OK_VALUE(stream, my::dsp::BiquadFilter::create(cascade));
    CHECK_EQ(stream.stages(), cascade.size());

    my::dsp::Samples x(4096);
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double t = static_cast<double>(i) / fs;
        x[i] = static_cast<float>(std::sin(2.0 * kPi * 500.0 * t) +
                                  0.4 * std::sin(2.0 * kPi * 6000.0 * t));
    }

    // 不规则块长（最后一截更短）：流式结果必须与"整段逐级 biquad_apply"逐点一致
    my::dsp::Samples streamed;
    streamed.reserve(x.size());
    const std::size_t block = 333;
    for (std::size_t off = 0; off < x.size(); off += block) {
        const std::size_t   len = std::min(block, x.size() - off);
        my::dsp::Samples    chunk(x.begin() + static_cast<std::ptrdiff_t>(off),
                               x.begin() + static_cast<std::ptrdiff_t>(off + len));
        const auto          out = stream.process(chunk);
        CHECK(out.ok());
        streamed.insert(streamed.end(), out->begin(), out->end());
    }
    CHECK_EQ(streamed.size(), x.size());

    my::dsp::Samples batch = x;
    for (const auto& bq : cascade) my::dsp::biquad_apply(bq, batch);
    for (std::size_t i = 0; i < batch.size(); ++i) {
        EXPECT_NEAR(streamed[i], batch[i], 1e-6);
    }

    // 级联本身对 500 Hz 几乎无衰减、对 6000 Hz 有明显压制
    EXPECT(std::fabs(cascade_mag_db(cascade, 500.0, fs)) <= 0.1);
    EXPECT(cascade_mag_db(cascade, 6000.0, fs) < -20.0);
}

// -----------------------------------------------------------------------------
//  奇数阶：最后一个一阶节
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_iir_odd_orders) {
    struct Combo {
        my::dsp::IirType type;
        my::dsp::IirBand band;
    };
    const Combo combos[] = {
        {my::dsp::IirType::Butterworth, my::dsp::IirBand::Lowpass},
        {my::dsp::IirType::Butterworth, my::dsp::IirBand::Highpass},
        {my::dsp::IirType::Chebyshev1, my::dsp::IirBand::Lowpass},
        {my::dsp::IirType::Chebyshev1, my::dsp::IirBand::Highpass},
        {my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Lowpass},
        {my::dsp::IirType::Chebyshev2, my::dsp::IirBand::Highpass},
    };

    for (const auto& c : combos) {
        for (std::size_t order : {std::size_t{1}, std::size_t{3}}) {
            const auto r = my::dsp::biquad_cascade(
                make_iir(c.type, c.band, 1000.0, 48000.0, order));
            EXPECT(r.ok());
            if (!r.ok()) continue;
            const auto& stages = r.value();
            EXPECT_EQ(stages.size(), (order + 1) / 2);

            // 奇数阶必有一阶节（a2 == 0）
            bool has_first_order = false;
            for (const auto& bq : stages) {
                if (bq.a2 == 0.0f) has_first_order = true;
                EXPECT(std::isfinite(bq.b0) && std::isfinite(bq.b1) &&
                       std::isfinite(bq.b2) && std::isfinite(bq.a1));
                EXPECT(std::fabs(bq.a2) < 1.0);
                EXPECT(1.0 + bq.a1 + bq.a2 > 0.0);
                EXPECT(1.0 - bq.a1 + bq.a2 > 0.0);
            }
            EXPECT(has_first_order);

            // 低通 DC / 高通 Nyquist 归一化为 1
            const double ref = (c.band == my::dsp::IirBand::Lowpass) ? 0.0 : 0.5 * 48000.0;
            EXPECT_NEAR(cascade_mag_db(stages, ref, 48000.0), 0.0, 0.05);
        }
    }
}

// -----------------------------------------------------------------------------
//  IIR 参数校验
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_design_iir_rejects_invalid) {
    const auto code_of = [](const my::dsp::IirSpec& s) {
        const auto r = my::dsp::biquad_cascade(s);
        return r.ok() ? 0 : static_cast<int>(r.status().code());
    };
    const int kInvalid = static_cast<int>(my::Errc::InvalidArgument);

    const auto base = make_iir(my::dsp::IirType::Butterworth, my::dsp::IirBand::Lowpass, 1000.0,
                               48000.0, 4);

    {
        auto s = base;
        s.freq_hz = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.freq_hz = -100.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.freq_hz = 24000.0;  // == fs/2
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.sample_rate = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.order = 0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.order = 9;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.type = my::dsp::IirType::Chebyshev1;
        s.ripple_db = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.type = my::dsp::IirType::Chebyshev2;
        s.stop_db = 0.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.type = my::dsp::IirType::Chebyshev2;
        s.stop_db = 200.0;
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.type = static_cast<my::dsp::IirType>(99);  // 非法枚举值
        CHECK_EQ(code_of(s), kInvalid);
    }
    {
        auto s = base;
        s.band = static_cast<my::dsp::IirBand>(7);
        CHECK_EQ(code_of(s), kInvalid);
    }
    // 合法边界值应当成功
    {
        auto s = base;
        s.order = 1;
        CHECK(my::dsp::biquad_cascade(s).ok());
    }
    {
        auto s = base;
        s.order = 8;
        CHECK(my::dsp::biquad_cascade(s).ok());
    }
}
