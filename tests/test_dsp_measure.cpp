// =============================================================================
//  my::dsp 测量函数单元测试（suite: dsp_measure）
//
//  每条用例都拿"能手算/能推导"的合成信号做基准：
//    * 满幅单音 -> RMS/峰均比是常数，与实现无关；
//    * EVM -> 人为加已知误差向量，按定义手算；
//    * M2M4 -> QPSK + 已知功率的高斯噪声，估计值必须贴住设定 SNR；
//    * 频偏 -> 已知 CFO 的复单音；
//    * 占用带宽 -> 单音 + 噪声的真实 Welch 谱，外加一条手工谱锁住"由近到远"的扩边规则；
//    * THD/SINAD -> 矩形窗 DFT 在给定频点的解析结果，含非 bin 中心频率。
// =============================================================================

#include "my_cpp_libs/dsp/measure.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "my_cpp_libs/dsp/gen.hpp"
#include "test_framework.hpp"

MYTEST_SUITE("dsp_measure");

namespace {

constexpr double kPi = 3.14159265358979323846;

using my::dsp::Complex;
using my::dsp::CSamples;
using my::dsp::Samples;

Samples sine(double freq_hz, double fs, std::size_t n, double amp = 1.0, double phase = 0.0) {
    Samples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<float>(amp * std::sin(2.0 * kPi * freq_hz *
                                                     static_cast<double>(i) / fs +
                                                 phase));
    }
    return x;
}

CSamples complex_tone(double freq_hz, double fs, std::size_t n, double phase = 0.0) {
    CSamples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double ph = 2.0 * kPi * freq_hz * static_cast<double>(i) / fs;
        x[i] = Complex(static_cast<float>(std::cos(ph + phase)),
                       static_cast<float>(std::sin(ph + phase)));
    }
    return x;
}

std::vector<std::uint8_t> random_bits(std::size_t n, std::uint32_t seed) {
    std::mt19937              rng(seed);
    std::bernoulli_distribution coin(0.5);
    std::vector<std::uint8_t> bits(n);
    for (auto& b : bits) b = coin(rng) ? 1u : 0u;
    return bits;
}

}  // namespace

// 满幅正弦：RMS = A/√2，峰均比 = √2。空输入/全零返回 0。
MYTEST_CASE(dsp_measure_rms_crest) {
    const double fs = 8000.0;
    const Samples x = sine(1000.0, fs, 8000, 1.0, 0.0);

    CHECK_NEAR(my::dsp::rms(x), 0.70710678, 1e-5);
    CHECK_NEAR(my::dsp::crest_factor(x), 1.41421356, 1e-4);

    // 幅度减半 -> RMS 减半，峰均比不变
    const Samples half = sine(250.0, fs, 8000, 0.5, 0.0);
    CHECK_NEAR(my::dsp::rms(half), 0.5 / std::sqrt(2.0), 1e-5);
    CHECK_NEAR(my::dsp::crest_factor(half), 1.41421356, 1e-4);

    const Samples empty;
    CHECK_EQ(my::dsp::rms(empty), 0.0);
    CHECK_EQ(my::dsp::crest_factor(empty), 0.0);
    CHECK_EQ(my::dsp::rms(Samples(32, 0.0f)), 0.0);
    CHECK_EQ(my::dsp::crest_factor(Samples(32, 0.0f)), 0.0);
}

// EVM 定义：sqrt(Σ|rx-ref|² / Σ|ref|²) × 100%（%）。
MYTEST_CASE(dsp_measure_evm_percent) {
    // 单位圆上 64 个参考点；rx == ref 时 EVM 必须严格为 0
    CSamples ref(64);
    for (std::size_t i = 0; i < ref.size(); ++i) {
        const double ph = 2.0 * kPi * static_cast<double>(i) / 16.0;
        ref[i]          = Complex(static_cast<float>(std::cos(ph)),
                                  static_cast<float>(std::sin(ph)));
    }
    CHECK_NEAR(my::dsp::evm_percent(ref, ref), 0.0, 1e-12);

    // 每个样本加同一个已知小误差，按定义手算期望值（用实际 float 参考值算，避免
    // 把 cos/sin 的 float 舍入误差算到实现头上）。
    const Complex err(1e-3f, -2e-3f);
    CSamples    rx(ref.size());
    for (std::size_t i = 0; i < ref.size(); ++i) rx[i] = ref[i] + err;

    double err_energy = 0.0;
    double ref_energy = 0.0;
    for (std::size_t i = 0; i < ref.size(); ++i) {
        const std::complex<double> e = std::complex<double>(rx[i]) - std::complex<double>(ref[i]);
        err_energy += std::norm(e);
        ref_energy += std::norm(std::complex<double>(ref[i]));
    }
    const double expected = std::sqrt(err_energy / ref_energy) * 100.0;
    CHECK_NEAR(my::dsp::evm_percent(rx, ref), expected, 1e-6);
    // 误差幅度 = sqrt(1e-3² + 2e-3²)，参考幅度 1 -> EVM ≈ 0.2236%
    CHECK_NEAR(expected, 0.2236068, 1e-5);

    // 长度不等取 min：只比较前 60 个点，EVM 与全长版本一致
    CSamples shorter(rx.begin(), rx.begin() + 60);
    CHECK_NEAR(my::dsp::evm_percent(shorter, ref), expected, 1e-6);
    CHECK_EQ(my::dsp::evm_percent(CSamples{}, ref), 0.0);
    CHECK_EQ(my::dsp::evm_percent(ref, CSamples(ref.size(), Complex(0.0f, 0.0f))), 0.0);
}

// M2M4 矩估计：QPSK + 复高斯噪声，20 dB 设定值附近误差应 < 2 dB。
// 适用于近恒包络信号；QAM 的 M4 不同，会低估 SNR（实现注释里写明了边界）。
MYTEST_CASE(dsp_measure_snr_m2m4_qpsk) {
    const auto bits = random_bits(4000, 11);
    CHECK_OK_VALUE(qpsk, my::dsp::mod_qpsk(bits, 4000.0, 1000.0, 0.0, 0.0));
    CHECK(qpsk.size() >= 8000u);

    CSamples x = qpsk;
    my::dsp::add_awgn(x, 20.0, 42);
    CHECK_NEAR(my::dsp::snr_estimate_db(x), 20.0, 2.0);

    CSamples lower = qpsk;
    my::dsp::add_awgn(lower, 10.0, 42);
    CHECK_NEAR(my::dsp::snr_estimate_db(lower), 10.0, 2.0);

    // 样本不足 8 个 / 全零 -> 0
    CHECK_EQ(my::dsp::snr_estimate_db(CSamples(7, Complex(1.0f, 0.0f))), 0.0);
    CHECK_EQ(my::dsp::snr_estimate_db(CSamples(64, Complex(0.0f, 0.0f))), 0.0);
    CHECK_EQ(my::dsp::snr_estimate_db(CSamples{}), 0.0);
}

// 相邻样本相位差平均 -> CFO。复单音下这是精确的（float 舍入之外）。
MYTEST_CASE(dsp_measure_frequency_offset) {
    const double fs = 8000.0;

    const CSamples pos = complex_tone(123.4, fs, 4096, 0.7);
    CHECK_NEAR(my::dsp::frequency_offset_hz(pos, fs), 123.4, 1e-6);

    const CSamples neg = complex_tone(-500.5, 4000.0, 2048, 0.0);
    CHECK_NEAR(my::dsp::frequency_offset_hz(neg, 4000.0), -500.5, 1e-6);

    // 每样本相位差超过 π 会折回：0.6*fs 与 -0.4*fs 不可区分，但返回值必须落在
    // (-fs/2, fs/2]；这里锁住折回方向（-fs/2 归到 +fs/2）。
    const CSamples alias = complex_tone(0.6 * fs, fs, 2048, 0.0);
    CHECK_NEAR(my::dsp::frequency_offset_hz(alias, fs), -0.4 * fs, 1e-3);

    // 样本太少 / 采样率非法 -> 0
    CHECK_EQ(my::dsp::frequency_offset_hz(CSamples(1, Complex(1.0f, 0.0f)), fs), 0.0);
    CHECK_EQ(my::dsp::frequency_offset_hz(CSamples{}, fs), 0.0);
    CHECK_EQ(my::dsp::frequency_offset_hz(pos, 0.0), 0.0);
}

// 占用带宽：真实 Welch 谱上，单音 + 40 dB 噪声的 99% 带宽应当是窄带；
// 再用手工谱精确锁住"每次取左右功率较大者"的扩边规则。
MYTEST_CASE(dsp_measure_occupied_bandwidth) {
    const double fs = 8000.0;
    Samples      x  = sine(1000.0, fs, 32768);
    my::dsp::add_awgn(x, 40.0, 42);

    CHECK_OK_VALUE(sp, my::dsp::welch(x, fs, 1024, 0.5f, my::dsp::Window::Hann));
    const double bw99 = my::dsp::occupied_bandwidth_hz(sp, 0.99);
    CHECK(bw99 > 1.0);     // 不是一个 bin 的退化值
    CHECK(bw99 < 100.0);   // 单音占绝对主导：99% 能量集中在主瓣附近

    // 手工谱：峰值功率 1.0 @ bin5，左右依次 0.2/0.1 与 0.3/0.05。
    // 0.8 的总功率目标 = 1.32；从峰值出发：
    //   right(0.3) > left(0.2) -> acc=1.3；
    //   再比较 left(0.2) 与 right_next(0.05) -> 取 left，acc=1.5 达标。
    // 区间 [bin4, bin6]，带宽 = 200 Hz。
    my::dsp::Spectrum manual;
    manual.sample_rate = 2000.0;
    manual.nfft        = 21;
    manual.freq_hz.resize(11);
    manual.db.assign(11, -300.0f);
    for (std::size_t k = 0; k < 11; ++k) {
        manual.freq_hz[k] = static_cast<float>(100.0 * static_cast<double>(k));
    }
    manual.db[5] = 0.0f;                          // 1.0
    manual.db[4] = -6.98970004336f;               // 0.2
    manual.db[6] = -5.22878745280f;               // 0.3
    manual.db[3] = -10.0f;                        // 0.1
    manual.db[7] = -13.01029995664f;              // 0.05

    CHECK_NEAR(my::dsp::occupied_bandwidth_hz(manual, 0.80), 200.0, 1e-6);

    // fraction 必须在 (0,1)；非法值 / 空谱 / freq 与 db 长度不一致 -> 0
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(manual, 0.0), 0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(manual, 1.0), 0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(manual, -0.2), 0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(manual, 1.5), 0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(manual, std::numeric_limits<double>::quiet_NaN()),
             0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(my::dsp::Spectrum{}), 0.0);

    my::dsp::Spectrum mismatch = manual;
    mismatch.freq_hz.pop_back();
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(mismatch, 0.99), 0.0);
}

// THD：按给定频点做矩形窗 DFT，不用 FFT 峰值。
// 纯正弦（整数周期）的 DFT 在谐波处几乎为零；加 -30 dB 三次谐波后 THD ≈ -30 dB。
MYTEST_CASE(dsp_measure_thd) {
    const double fs = 48000.0;  // 必须 > 2*5*f0，5 次谐波才在 Nyquist 内
    const double f0 = 1000.0;
    const std::size_t n = 48000;  // 1000 个整周期

    const Samples pure = sine(f0, fs, n);
    CHECK(my::dsp::thd_db(pure, fs, f0) < -80.0);

    const double a3     = std::pow(10.0, -30.0 / 20.0);  // -30 dBc
    Samples      with3  = pure;
    for (std::size_t i = 0; i < n; ++i) {
        with3[i] += static_cast<float>(a3 * std::sin(2.0 * kPi * 3.0 * f0 *
                                                     static_cast<double>(i) / fs));
    }
    CHECK_NEAR(my::dsp::thd_db(with3, fs, f0), -30.0, 1.0);

    // 非 bin 中心频率：仍按指定频点算，结果不应被扇贝损失带偏。
    const double f1 = 997.3;
    Samples      nb = sine(f1, fs, n);
    for (std::size_t i = 0; i < n; ++i) {
        nb[i] += static_cast<float>(a3 * std::sin(2.0 * kPi * 3.0 * f1 *
                                                  static_cast<double>(i) / fs));
    }
    CHECK_NEAR(my::dsp::thd_db(nb, fs, f1), -30.0, 1.0);

    // 5 次谐波越过 Nyquist（fs <= 10*f0）/ f0 非法 / 空输入 -> 0
    CHECK_EQ(my::dsp::thd_db(pure, 8000.0, 1000.0), 0.0);
    CHECK_EQ(my::dsp::thd_db(pure, fs, 0.0), 0.0);
    CHECK_EQ(my::dsp::thd_db(pure, fs, -1000.0), 0.0);
    CHECK_EQ(my::dsp::thd_db(Samples{}, fs, f0), 0.0);
    CHECK_EQ(my::dsp::thd_db(pure, 0.0, f0), 0.0);
}

// SINAD：基波功率 /（总功率 - 基波 - 直流）。
// 纯正弦远高于 80 dB；加噪声后应回落到理论 SNR 附近并明显下降。
MYTEST_CASE(dsp_measure_sinad) {
    const double fs = 8000.0;
    const double f0 = 1000.0;
    const std::size_t n = 8192;

    const Samples pure = sine(f0, fs, n);
    const double  pure_sinad = my::dsp::sinad_db(pure, fs, f0);
    CHECK(pure_sinad > 80.0);

    Samples noisy = pure;
    my::dsp::add_awgn(noisy, 30.0, 7);  // 信号功率 0.5，噪声功率 5e-4 -> ~30 dB
    const double noisy_sinad = my::dsp::sinad_db(noisy, fs, f0);
    CHECK_NEAR(noisy_sinad, 30.0, 1.0);
    CHECK(noisy_sinad < pure_sinad - 20.0);

    // 空输入 / 全零 / 纯直流 / 非法参数 -> 0（没有交流信号可测）
    CHECK_EQ(my::dsp::sinad_db(Samples{}, fs, f0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(Samples(1024, 0.0f), fs, f0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(Samples(1024, 0.5f), fs, f0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(pure, 0.0, f0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(pure, fs, 0.0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(pure, fs, fs / 2.0), 0.0);
}

// 空输入 / NaN / 非法参数：所有测量函数都必须返回 0 且不崩。
MYTEST_CASE(dsp_measure_edge_cases) {
    const Samples empty;
    CHECK_EQ(my::dsp::rms(empty), 0.0);
    CHECK_EQ(my::dsp::crest_factor(empty), 0.0);
    CHECK_EQ(my::dsp::evm_percent(CSamples{}, CSamples{}), 0.0);
    CHECK_EQ(my::dsp::snr_estimate_db(CSamples{}), 0.0);
    CHECK_EQ(my::dsp::frequency_offset_hz(CSamples{}, 8000.0), 0.0);
    CHECK_EQ(my::dsp::occupied_bandwidth_hz(my::dsp::Spectrum{}), 0.0);
    CHECK_EQ(my::dsp::thd_db(empty, 48000.0, 1000.0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(empty, 8000.0, 1000.0), 0.0);

    Samples bad = sine(1000.0, 8000.0, 1024);
    bad[17]     = std::numeric_limits<float>::quiet_NaN();
    CHECK_EQ(my::dsp::rms(bad), 0.0);
    CHECK_EQ(my::dsp::crest_factor(bad), 0.0);
    CHECK_EQ(my::dsp::thd_db(bad, 48000.0, 1000.0), 0.0);
    CHECK_EQ(my::dsp::sinad_db(bad, 8000.0, 1000.0), 0.0);

    CSamples cbad = complex_tone(100.0, 8000.0, 1024);
    cbad[3]       = Complex(std::numeric_limits<float>::infinity(), 0.0f);
    CHECK_EQ(my::dsp::snr_estimate_db(cbad), 0.0);
    CHECK_EQ(my::dsp::frequency_offset_hz(cbad, 8000.0), 0.0);
    CHECK_EQ(my::dsp::evm_percent(cbad, cbad), 0.0);
}
