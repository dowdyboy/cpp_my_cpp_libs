// =============================================================================
//  my::dsp 测试信号生成器单元测试（suite: dsp_gen）
//
//  生成器的验收标准不是"波形好看"，而是"解调器能原样解回来"：
//    * tone -> 频率/幅度可量；
//    * AM/FM -> 包络/瞬时频率与 message 相关 > 0.95；
//    * ASK/FSK/BPSK -> 无噪声下 BER 为 0（BPSK 允许固有 π 相位模糊取反）；
//    * QPSK -> 符号数、Gray 映射、单位幅度；
//    * add_awgn -> 实测 SNR 与设定值一致，同 seed 完全可复现。
// =============================================================================

#include "my_cpp_libs/dsp/gen.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <random>
#include <vector>

#include "my_cpp_libs/dsp/dsp.hpp"
#include "test_framework.hpp"

MYTEST_SUITE("dsp_gen");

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

/// 归一化互相关，跳过两端 skip 个样本（解调滤波器的边缘响应不计入）。
double correlation(const Samples& a, const Samples& b, std::size_t skip = 0) {
    if (a.size() <= 2 * skip || b.size() <= 2 * skip) return 0.0;
    const std::size_t n = std::min(a.size(), b.size()) - 2 * skip;
    double            ma = 0.0;
    double            mb = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        ma += a[i + skip];
        mb += b[i + skip];
    }
    ma /= static_cast<double>(n);
    mb /= static_cast<double>(n);

    double num = 0.0;
    double da  = 0.0;
    double db  = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double va = static_cast<double>(a[i + skip]) - ma;
        const double vb = static_cast<double>(b[i + skip]) - mb;
        num += va * vb;
        da += va * va;
        db += vb * vb;
    }
    if (da <= 0.0 || db <= 0.0) return 0.0;
    return num / std::sqrt(da * db);
}

double ber(const std::vector<std::uint8_t>& got, const std::vector<std::uint8_t>& want,
           bool allow_invert = false) {
    const std::size_t n = std::min(got.size(), want.size());
    if (n == 0) return 1.0;
    std::size_t err = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if ((got[i] != 0) != (want[i] != 0)) ++err;
    }
    double rate = static_cast<double>(err) / static_cast<double>(n);
    if (allow_invert) rate = std::min(rate, 1.0 - rate);
    return rate;
}

std::vector<std::uint8_t> random_bits(std::size_t n, std::uint32_t seed) {
    std::mt19937              rng(seed);
    std::bernoulli_distribution coin(0.5);
    std::vector<std::uint8_t> bits(n);
    for (auto& b : bits) b = coin(rng) ? 1u : 0u;
    return bits;
}

}  // namespace

// tone：amp*sin(2πfn/fs+phase)。用 RMS、峰值、过零计数三条独立证据互相印证。
MYTEST_CASE(dsp_gen_tone) {
    const double fs = 8000.0;
    const double f0 = 1000.0;
    const auto   t  = my::dsp::tone(f0, fs, 8000, 0.5, 0.0);

    CHECK_EQ(t.size(), std::size_t{8000});
    double peak = 0.0;
    double sum  = 0.0;
    for (float v : t) {
        peak = std::max(peak, std::fabs(static_cast<double>(v)));
        sum += static_cast<double>(v) * static_cast<double>(v);
    }
    CHECK_NEAR(peak, 0.5, 1e-6);                                   // 相位 0 时采样到波峰
    CHECK_NEAR(std::sqrt(sum / static_cast<double>(t.size())), 0.5 / std::sqrt(2.0), 1e-5);

    // 正斜率过零：8000 点里 1000 Hz 应出现 999 次（起点 0 不计）
    std::size_t rising = 0;
    for (std::size_t i = 1; i < t.size(); ++i) {
        if (t[i - 1] < 0.0f && t[i] >= 0.0f) ++rising;
    }
    CHECK(rising >= 998u);
    CHECK(rising <= 1000u);

    // 与同频参考正弦高度相关，且与初相 0.5π 的余弦几乎不相关
    const Samples ref = sine(f0, fs, 8000);
    CHECK(correlation(t, ref) > 0.9999);

    const auto shifted = my::dsp::tone(250.0, fs, 256, 1.0, 0.5 * kPi);
    CHECK_EQ(shifted.size(), std::size_t{256});
    CHECK_NEAR(shifted[0], std::sin(0.5 * kPi), 1e-6);
    CHECK_NEAR(shifted[1], std::sin(0.5 * kPi + 2.0 * kPi * 250.0 / fs), 1e-6);

    CHECK(my::dsp::tone(1000.0, 0.0, 128).empty());
    CHECK(my::dsp::tone(1000.0, fs, 0).empty());
}

// AM：长度与 message 一致；包络解调回来与 message 相关 > 0.95。
MYTEST_CASE(dsp_gen_am) {
    const double fs = 4000.0;
    const double fm = 50.0;
    Samples      message(16384);
    for (std::size_t i = 0; i < message.size(); ++i) {
        message[i] = static_cast<float>(std::sin(2.0 * kPi * fm *
                                                 static_cast<double>(i) / fs));
    }

    const auto x = my::dsp::mod_am(message, 800.0, fs, 0.5);
    CHECK_EQ(x.size(), message.size());
    CHECK_NEAR(x[0], 1.0, 1e-6);                       // (1+depth*0)*cos(0)
    double peak = 0.0;
    for (float v : x) peak = std::max(peak, std::fabs(static_cast<double>(v)));
    CHECK(peak <= 1.5 + 1e-5);                         // 1+depth 的包络上限

    CHECK_OK_VALUE(demod, my::dsp::demod_am(x, fs));   // 默认截止 min(fs/8,4k)=500 Hz
    CHECK_EQ(demod.size(), message.size());
    CHECK(correlation(demod, message, 512) > 0.95);

    CHECK(my::dsp::mod_am(Samples{}, 800.0, fs, 0.5).empty());
    CHECK(my::dsp::mod_am(message, 800.0, 0.0, 0.5).empty());
}

// FM：长度与 message 一致；瞬时频率 = carrier + deviation*message，
// 鉴频结果与 message 相关 > 0.95（相位累加对应 message 的积分，鉴频又把它变回来）。
MYTEST_CASE(dsp_gen_fm) {
    const double fs = 8000.0;
    const double fm = 100.0;
    Samples      message(32768);
    for (std::size_t i = 0; i < message.size(); ++i) {
        message[i] = static_cast<float>(std::sin(2.0 * kPi * fm *
                                                 static_cast<double>(i) / fs));
    }

    const auto x = my::dsp::mod_fm(message, 1000.0, fs, 200.0);
    CHECK_EQ(x.size(), message.size());

    // 逐样本核对相位累加器的第一段：x[n]=sin(φ_n)，φ_{n+1}-φ_n=2πf_inst/fs
    const double f_inst0 = 1000.0 + 200.0 * static_cast<double>(message[0]);
    CHECK_NEAR(x[0], 0.0, 1e-6);
    CHECK_NEAR(x[1], std::sin(2.0 * kPi * f_inst0 / fs), 1e-6);

    CHECK_OK_VALUE(demod, my::dsp::demod_fm(x, fs));  // 默认截止 min(fs/8,4k)=1000 Hz
    CHECK(correlation(demod, message, 1024) > 0.95);

    CHECK(my::dsp::mod_fm(Samples{}, 1000.0, fs, 200.0).empty());
    CHECK(my::dsp::mod_fm(message, 1000.0, 0.0, 200.0).empty());
}

// ASK/FSK：无噪声下解调 BER 必须为 0（不是"接近 0"）。
MYTEST_CASE(dsp_gen_ask_fsk_noiseless) {
    const double fs = 4000.0;
    const double rs = 200.0;  // sps = 20
    const auto   bits = random_bits(60, 23);

    CHECK_OK_VALUE(ask, my::dsp::mod_ask(bits, fs, rs, 800.0));
    CHECK_EQ(ask.size(), bits.size() * 20);
    CHECK_OK_VALUE(ask_bits, my::dsp::demod_ask(ask, fs, rs));
    CHECK_EQ(ber(ask_bits, bits), 0.0);

    // bit=0 时静音：用 1,0 两个符号直接看第二段是否全零
    const std::vector<std::uint8_t> one_zero = {1, 0};
    CHECK_OK_VALUE(ook, my::dsp::mod_ask(one_zero, fs, rs, 800.0));
    CHECK_EQ(ook.size(), std::size_t{40});
    bool silent = true;
    for (std::size_t i = 20; i < 40; ++i) silent = silent && (ook[i] == 0.0f);
    CHECK(silent);

    CHECK_OK_VALUE(fsk, my::dsp::mod_fsk(bits, fs, rs, 850.0, 750.0));
    CHECK_EQ(fsk.size(), bits.size() * 20);
    CHECK_OK_VALUE(fsk_bits, my::dsp::demod_fsk(fsk, fs, rs, 850.0, 750.0));
    CHECK_EQ(ber(fsk_bits, bits), 0.0);
}

// BPSK：复基带 + CFO。CFO=0 与 300 Hz 都必须解对；
// BER 允许整体取反（BPSK 的 π 相位模糊是固有性质，解调器文档已说明）。
MYTEST_CASE(dsp_gen_bpsk) {
    const double fs = 4000.0;
    const double rs = 200.0;  // sps = 20
    const auto   bits = random_bits(80, 25);

    for (double cfo : {0.0, 300.0}) {
        CHECK_OK_VALUE(x, my::dsp::mod_bpsk(bits, fs, rs, cfo, 0.7));
        CHECK_EQ(x.size(), bits.size() * 20);

        double max_mag_error = 0.0;
        for (const auto& c : x) max_mag_error = std::max(max_mag_error, std::fabs(std::abs(c) - 1.0));
        CHECK(max_mag_error < 1e-6);

        CHECK_OK_VALUE(got, my::dsp::demod_bpsk(x, fs, rs));
        CHECK(got.size() >= bits.size() - 1);
        CHECK(ber(got, bits, /*allow_invert=*/true) < 1e-3);
    }

    // 无 CFO/初相、首比特为 1 -> 第一个符号在实轴正方向（+1），相位 0
    const std::vector<std::uint8_t> one_zero = {1, 0};
    CHECK_OK_VALUE(base, my::dsp::mod_bpsk(one_zero, fs, rs));
    CHECK_NEAR(std::arg(base[0]), 0.0, 1e-6);
}

// QPSK：Gray 映射 00->+1+j, 01->-1+j, 11->-1-j, 10->+1-j；
// 每符号幅度 1（乘 1/√2），CFO 只旋转相位、不改变幅度。
MYTEST_CASE(dsp_gen_qpsk) {
    const double fs  = 4000.0;
    const double rs  = 200.0;
    const double k   = 0.70710678118654752440;

    const std::vector<std::uint8_t> bits = {0, 0, 0, 1, 1, 1, 1, 0};  // 4 个符号
    CHECK_OK_VALUE(x, my::dsp::mod_qpsk(bits, fs, rs));
    CHECK_EQ(x.size(), std::size_t{80});

    const double want_re[4] = {k, -k, -k, k};
    const double want_im[4] = {k, k, -k, -k};
    for (std::size_t sym = 0; sym < 4; ++sym) {
        for (std::size_t off = 0; off < 20; ++off) {
            const auto& c = x[sym * 20 + off];
            CHECK_NEAR(c.real(), want_re[sym], 1e-6);
            CHECK_NEAR(c.imag(), want_im[sym], 1e-6);
            CHECK_NEAR(std::abs(c), 1.0, 1e-6);
        }
    }

    // 带 CFO：每个符号内相邻样本的相位差 = 2π·cfo/fs，幅度保持 1
    const double cfo = 250.0;
    CHECK_OK_VALUE(y, my::dsp::mod_qpsk(bits, fs, rs, cfo, 0.4));
    CHECK_EQ(y.size(), x.size());
    const double dphi = std::arg(y[1] * std::conj(y[0]));
    CHECK_NEAR(dphi, 2.0 * kPi * cfo / fs, 1e-6);
    for (const auto& c : y) CHECK_NEAR(std::abs(c), 1.0, 1e-6);

    // 奇数比特忽略最后一个：5 bit -> 2 个符号
    const std::vector<std::uint8_t> odd = {0, 0, 0, 1, 1};
    CHECK_OK_VALUE(z, my::dsp::mod_qpsk(odd, fs, rs));
    CHECK_EQ(z.size(), std::size_t{40});
    CHECK_NEAR(z[20].real(), -k, 1e-6);  // 第二个符号 01 -> -1+j
    CHECK_NEAR(z[20].imag(), k, 1e-6);
}

// add_awgn：snr_db = 信号平均功率 / 噪声平均功率；复噪声按 I/Q 总功率计。
// 同 seed 必须逐样本一致（确定性测试的前提）。
MYTEST_CASE(dsp_gen_add_awgn) {
    const std::size_t n = 32768;
    const Samples     clean = sine(1000.0, 8000.0, n);

    Samples noisy = clean;
    my::dsp::add_awgn(noisy, 20.0, 7);

    double ps = 0.0;
    double pn = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        ps += static_cast<double>(clean[i]) * static_cast<double>(clean[i]);
        const double d = static_cast<double>(noisy[i]) - static_cast<double>(clean[i]);
        pn += d * d;
    }
    ps /= static_cast<double>(n);
    pn /= static_cast<double>(n);
    CHECK_NEAR(10.0 * std::log10(ps / pn), 20.0, 2.0);

    // 可复现：同 seed 两次调用逐样本相同（这里用 ==，不是近似）
    Samples a = clean;
    Samples b = clean;
    my::dsp::add_awgn(a, 20.0, 7);
    my::dsp::add_awgn(b, 20.0, 7);
    CHECK(a == b);

    // 负 SNR 按 0 dB 处理（头文件约定）
    Samples zero_db = clean;
    my::dsp::add_awgn(zero_db, -10.0, 7);
    double pn0 = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double d = static_cast<double>(zero_db[i]) - static_cast<double>(clean[i]);
        pn0 += d * d;
    }
    pn0 /= static_cast<double>(n);
    CHECK_NEAR(10.0 * std::log10(ps / pn0), 0.0, 2.0);

    // 复基带：总噪声功率（I²+Q²）与信号功率的比值 = 设定 SNR
    const auto bits = random_bits(4000, 9);
    CHECK_OK_VALUE(qpsk, my::dsp::mod_qpsk(bits, 4000.0, 1000.0, 0.0, 0.0));
    CSamples c = qpsk;
    my::dsp::add_awgn(c, 20.0, 7);
    double cs = 0.0;
    double cn = 0.0;
    for (std::size_t i = 0; i < qpsk.size(); ++i) {
        cs += std::norm(qpsk[i]);
        cn += std::norm(c[i] - qpsk[i]);
    }
    cs /= static_cast<double>(qpsk.size());
    cn /= static_cast<double>(qpsk.size());
    CHECK_NEAR(10.0 * std::log10(cs / cn), 20.0, 2.0);

    // 空输入 / 静音信号：原样返回（不产生不可定义 SNR 的噪声）
    Samples empty;
    my::dsp::add_awgn(empty, 20.0, 1);
    CHECK(empty.empty());
    Samples zeros(64, 0.0f);
    my::dsp::add_awgn(zeros, 20.0, 1);
    bool still_zero = true;
    for (float v : zeros) still_zero = still_zero && (v == 0.0f);
    CHECK(still_zero);
}

// apply_cfo：x[n] * exp(j(2π·cfo·n/fs + phase0))，逐点与公式对拍。
MYTEST_CASE(dsp_gen_apply_cfo) {
    const double fs  = 4000.0;
    const double cfo = 100.0;
    const double p0  = 0.3;

    CSamples x(256);
    for (std::size_t i = 0; i < x.size(); ++i) {
        x[i] = Complex(static_cast<float>(std::cos(0.01 * static_cast<double>(i))),
                       static_cast<float>(std::sin(0.02 * static_cast<double>(i))));
    }

    const CSamples y = my::dsp::apply_cfo(x, cfo, fs, p0);
    CHECK_EQ(y.size(), x.size());
    for (std::size_t i = 0; i < y.size(); ++i) {
        const double ph = 2.0 * kPi * cfo * static_cast<double>(i) / fs + p0;
        const Complex want = x[i] * Complex(static_cast<float>(std::cos(ph)),
                                            static_cast<float>(std::sin(ph)));
        CHECK_NEAR(y[i].real(), want.real(), 1e-6);
        CHECK_NEAR(y[i].imag(), want.imag(), 1e-6);
    }

    CHECK(my::dsp::apply_cfo(CSamples{}, cfo, fs).empty());
    CHECK(my::dsp::apply_cfo(x, cfo, 0.0).empty());
}

// 非法参数：sps < 2、mark/space 非法、空 bits、QPSK 单比特都必须明确报错。
MYTEST_CASE(dsp_gen_invalid_args) {
    const auto invalid = [](const auto& r) {
        return !r.ok() && r.status().code() == my::Errc::InvalidArgument;
    };
    const std::vector<std::uint8_t> bits  = {1, 0, 1, 1};
    const std::vector<std::uint8_t> empty;
    const Samples                   empty_message;

    // sps = 1000/600 = 1.67 < 2
    CHECK(invalid(my::dsp::mod_ask(bits, 1000.0, 600.0, 100.0)));
    CHECK(invalid(my::dsp::mod_fsk(bits, 1000.0, 600.0, 300.0, 200.0)));
    CHECK(invalid(my::dsp::mod_bpsk(bits, 1000.0, 600.0)));
    CHECK(invalid(my::dsp::mod_qpsk(bits, 1000.0, 600.0)));

    // 空 bits
    CHECK(invalid(my::dsp::mod_ask(empty, 4000.0, 200.0, 800.0)));
    CHECK(invalid(my::dsp::mod_fsk(empty, 4000.0, 200.0, 850.0, 750.0)));
    CHECK(invalid(my::dsp::mod_bpsk(empty, 4000.0, 200.0)));
    CHECK(invalid(my::dsp::mod_qpsk(empty, 4000.0, 200.0)));

    // FSK 频率约束：0 < space < mark < fs/2
    CHECK(invalid(my::dsp::mod_fsk(bits, 4000.0, 200.0, 750.0, 850.0)));  // space > mark
    CHECK(invalid(my::dsp::mod_fsk(bits, 4000.0, 200.0, 2000.0, 750.0))); // mark >= fs/2
    CHECK(invalid(my::dsp::mod_fsk(bits, 4000.0, 200.0, 850.0, 0.0)));    // space <= 0

    // QPSK 单 bit 凑不出一个符号
    CHECK(invalid(my::dsp::mod_qpsk(std::vector<std::uint8_t>{1}, 4000.0, 200.0)));

    // AM/FM/tone 用空返回值而不是 Result：非法参数 -> 空
    CHECK(my::dsp::mod_am(empty_message, 800.0, 4000.0, 0.5).empty());
    CHECK(my::dsp::mod_am(empty_message, 800.0, 0.0, 0.5).empty());
    CHECK(my::dsp::mod_fm(empty_message, 1000.0, 8000.0, 200.0).empty());
    CHECK(my::dsp::mod_fm(empty_message, 1000.0, -1.0, 200.0).empty());
    CHECK(my::dsp::tone(1000.0, -8000.0, 64).empty());
}
