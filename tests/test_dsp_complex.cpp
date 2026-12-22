// =============================================================================
//  my::dsp 复数基带（IQ）测试
//
//  覆盖：复 Welch 双边谱、复特征/识别、复数 FIR/抽取、ComplexFirFilter、
//        复数 AGC、负频率混频、复基带突发检测、复 CFAR。
// =============================================================================

#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/dsp/gen.hpp"
#include "my_cpp_libs/dsp/stream.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "test_framework.hpp"

MYTEST_SUITE("dsp_complex");

namespace {

constexpr double kPi = 3.14159265358979323846;

using my::dsp::Complex;
using my::dsp::CSamples;
using my::dsp::Samples;

CSamples complex_tone(double freq_hz, double fs, std::size_t n, double amp = 1.0) {
    CSamples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double ph = 2.0 * kPi * freq_hz * static_cast<double>(i) / fs;
        x[i] = Complex(static_cast<float>(amp * std::cos(ph)),
                       static_cast<float>(amp * std::sin(ph)));
    }
    return x;
}

}  // namespace

// 复指数在 bin 中心时应为 0 dB；正/负频率轴都要对。
MYTEST_CASE(dsp_complex_welch_two_sided) {
    const double fs = 48000.0;
    auto         pos = complex_tone(937.5, fs, 8192);   // 1024 点 FFT 的 bin 20
    auto         neg = complex_tone(-937.5, fs, 8192);

    CHECK_OK_VALUE(sp, my::dsp::welch(pos, fs, 1024, 0.5f, my::dsp::Window::Hann));
    CHECK_NEAR(sp.peak_db, 0.0, 0.2);
    CHECK_NEAR(sp.peak_freq, 937.5, 0.1);
    CHECK_EQ(sp.freq_hz.size(), std::size_t(1024));

    CHECK_OK_VALUE(sn, my::dsp::welch(neg, fs, 1024, 0.5f, my::dsp::Window::Hann));
    CHECK_NEAR(sn.peak_db, 0.0, 0.2);
    CHECK_NEAR(sn.peak_freq, -937.5, 0.1);

    const auto peaks = my::dsp::find_peaks(sp, 6.0f, 100.0, 8);
    CHECK(!peaks.empty());
    bool near_tone = false;
    for (const auto& p : peaks) {
        if (std::fabs(p.freq - 937.5) < 50.0) near_tone = true;
    }
    CHECK(near_tone);
    CHECK(my::dsp::estimate_snr_db(sp) > 60.0f);
}

// 复基带 CW 的特征/识别应与实数路径一致（不取实部、不再做 Hilbert）。
MYTEST_CASE(dsp_complex_analyze_cw) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 8192, 0.5);
    CHECK_OK_VALUE(f, my::dsp::analyze(x, fs));
    CHECK_NEAR(f.center_freq_hz, 1000.0, 5.0);
    CHECK(f.envelope_cv < 0.05);
    CHECK(f.spectral_concentration > 0.45);
    const auto c = my::dsp::classify(f);
    CHECK_EQ(static_cast<int>(c.modulation), static_cast<int>(my::dsp::Modulation::CW));
}

// 复数 FIR 应该等于"分别对 I/Q 用同一个实数 FIR"。
MYTEST_CASE(dsp_complex_fir_matches_iq) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 4096, 0.5);
    CHECK_OK_VALUE(lp, my::dsp::fir_lowpass(1500.0, fs, 33));

    Samples re(x.size()), im(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        re[i] = x[i].real();
        im[i] = x[i].imag();
    }
    CHECK_OK_VALUE(yr, my::dsp::fir_apply(lp, re));
    CHECK_OK_VALUE(yi, my::dsp::fir_apply(lp, im));
    CHECK_OK_VALUE(y, my::dsp::fir_apply(lp, x));
    CHECK_EQ(y.size(), x.size());
    for (std::size_t i = 0; i < y.size(); ++i) {
        CHECK_NEAR(y[i].real(), yr[i], 1e-6);
        CHECK_NEAR(y[i].imag(), yi[i], 1e-6);
    }
}

// 复抽取：保留带内单音、长度 = ceil(N/factor)。
MYTEST_CASE(dsp_complex_decimate_keeps_inband_tone) {
    const double fs = 48000.0;
    auto         x  = complex_tone(500.0, fs, 6000, 0.5);
    CHECK_OK_VALUE(y, my::dsp::decimate(x, 6, fs));
    CHECK_EQ(y.size(), (x.size() + 5) / 6);
    CHECK_OK_VALUE(s, my::dsp::welch(y, fs / 6.0, 256, 0.5f, my::dsp::Window::Hann));
    CHECK_NEAR(s.peak_freq, 500.0, 20.0);
    CHECK(s.peak_db > -7.0f);
}

// ComplexFirFilter 分块 + flush 与批量逐点一致。
MYTEST_CASE(dsp_complex_fir_filter_matches_batch) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 3000, 0.5);
    CHECK_OK_VALUE(lp, my::dsp::fir_lowpass(1500.0, fs, 65));
    CHECK_OK_VALUE(filter, my::dsp::ComplexFirFilter::create(lp));
    CHECK_OK_VALUE(batch, my::dsp::fir_apply(lp, x));

    CSamples out;
    std::size_t pos = 0;
    const std::size_t pattern[] = {1, 7, 33, 100, 500};
    std::size_t       pi = 0;
    while (pos < x.size()) {
        std::size_t len = pattern[pi++ % 5];
        len             = std::min(len, x.size() - pos);
        CSamples block(x.begin() + static_cast<std::ptrdiff_t>(pos),
                       x.begin() + static_cast<std::ptrdiff_t>(pos + len));
        CHECK_OK_VALUE(y, filter.process(block));
        out.insert(out.end(), y.begin(), y.end());
        pos += len;
    }
    CHECK_OK_VALUE(tail, filter.flush());
    out.insert(out.end(), tail.begin(), tail.end());

    CHECK_EQ(out.size(), batch.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        CHECK_NEAR(out[i].real(), batch[i].real(), 1e-6);
        CHECK_NEAR(out[i].imag(), batch[i].imag(), 1e-6);
    }
}

// 复数 AGC：增益是实数，只改幅度不改相位；稳态幅度收敛到 target。
MYTEST_CASE(dsp_complex_agc_preserves_phase) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 48000, 0.5);
    my::dsp::Agc agc;
    CSamples     y = x;
    agc.process_inplace(y);

    for (std::size_t i = 1000; i < y.size(); ++i) {
        const double ph_x = std::arg(x[i]);
        const double ph_y = std::arg(y[i]);
        double       d    = std::fabs(ph_x - ph_y);
        if (d > kPi) d = 2.0 * kPi - d;
        CHECK(d < 1e-3);
    }
    double mag = 0.0;
    for (std::size_t i = y.size() / 2; i < y.size(); ++i) mag += std::abs(y[i]);
    mag /= static_cast<double>(y.size() / 2);
    CHECK_NEAR(mag, 0.2, 0.02);
}

// 负频率混频（上变频/反方向搬移）应把 +1 kHz 搬到 DC。
MYTEST_CASE(dsp_complex_mixer_negative_freq) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 4096, 0.5);
    CHECK_OK_VALUE(mx, my::dsp::ComplexMixer::create(1000.0, fs));
    CHECK_OK_VALUE(y, mx.process(x));
    CHECK_EQ(y.size(), x.size());

    double mean_re = 0.0, mean_im = 0.0;
    for (std::size_t i = 100; i < y.size() - 100; ++i) {
        mean_re += y[i].real();
        mean_im += y[i].imag();
    }
    const double n = static_cast<double>(y.size() - 200);
    CHECK(std::fabs(mean_re / n) > 0.15);
    CHECK(std::fabs(mean_im / n) < 0.05);
    CHECK_ERR(my::dsp::ComplexMixer::create(24000.0, fs));  // Nyquist 仍拒绝
    CHECK(my::dsp::ComplexMixer::create(-1000.0, fs).ok());  // 负频率（上变频）现在允许
}

// 复基带突发检测按 |x| 工作，返回复样本下标。
MYTEST_CASE(dsp_complex_detect_bursts) {
    const double fs = 48000.0;
    CSamples     x(8000, Complex(0.0f, 0.0f));
    auto         burst = complex_tone(1000.0, fs, 1200, 0.5);
    std::copy(burst.begin(), burst.end(), x.begin() + 2000);
    const auto bursts = my::dsp::detect_bursts(x, 64, 10.0f, 64);
    CHECK_EQ(bursts.size(), std::size_t(1));
    if (!bursts.empty()) {
        CHECK(bursts[0].begin <= 2000);
        CHECK(bursts[0].end >= 3200);
        CHECK(bursts[0].end - bursts[0].begin < 1500);
    }
}

// 复谱 CFAR 能在双边谱上找到单音。
MYTEST_CASE(dsp_complex_cfar_finds_tone) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 16384, 0.5);
    CHECK_OK_VALUE(s, my::dsp::welch(x, fs, 1024, 0.5f, my::dsp::Window::Hann));
    const auto det = my::dsp::ca_cfar(s);
    CHECK(!det.empty());
    bool found = false;
    for (const auto& d : det) {
        if (std::fabs(d.freq - 1000.0) < 100.0) found = true;
    }
    CHECK(found);
}

// process_into 与 process 结果一致，缓冲不足时状态不变。
MYTEST_CASE(dsp_complex_process_into_matches_process) {
    const double fs = 48000.0;
    auto         x  = complex_tone(1000.0, fs, 1000, 0.5);
    auto         lp = my::dsp::fir_lowpass(1500.0, fs, 33);
    CHECK(lp.ok());

    CHECK_OK_VALUE(f1, my::dsp::ComplexFirFilter::create(lp.value()));
    CHECK_OK_VALUE(f2, my::dsp::ComplexFirFilter::create(lp.value()));

    CSamples out;
    std::vector<Complex> buf(2048);
    std::size_t          written = 0;
    CHECK_OK(f1.process_into(x, buf.data(), buf.size(), written));
    out.assign(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(written));

    CHECK_OK_VALUE(ref, f2.process(x));
    CHECK_EQ(out.size(), ref.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        CHECK_NEAR(out[i].real(), ref[i].real(), 0.0);
        CHECK_NEAR(out[i].imag(), ref[i].imag(), 0.0);
    }

    // 缓冲不足：报错且不推进状态。用一对**全新**实例验证（f1 已经处理过一块）。
    CHECK_OK_VALUE(e1, my::dsp::ComplexFirFilter::create(lp.value()));
    CHECK_OK_VALUE(e2, my::dsp::ComplexFirFilter::create(lp.value()));
    CHECK_ERR(e1.process_into(x, buf.data(), 1, written));
    CHECK_OK_VALUE(after, e1.process(x));
    CHECK_OK_VALUE(want, e2.process(x));
    CHECK_EQ(after.size(), want.size());
    for (std::size_t i = 0; i < after.size(); ++i) {
        CHECK_NEAR(after[i].real(), want[i].real(), 0.0);
        CHECK_NEAR(after[i].imag(), want[i].imag(), 0.0);
    }
}

// 复基带 BPSK 端到端：mod_bpsk -> analyze -> classify 应为 PSK。
MYTEST_CASE(dsp_complex_bpsk_analyze) {
    std::vector<std::uint8_t> bits(200);
    for (std::size_t i = 0; i < bits.size(); ++i) bits[i] = static_cast<std::uint8_t>(i & 1u);
    CHECK_OK_VALUE(x, my::dsp::mod_bpsk(bits, 48000.0, 1200.0));
    CHECK_OK_VALUE(f, my::dsp::analyze(x, 48000.0));
    const auto c = my::dsp::classify(f);
    CHECK_EQ(static_cast<int>(c.modulation), static_cast<int>(my::dsp::Modulation::PSK));
    CHECK(f.inst_freq_quiet >= 0.5);
}