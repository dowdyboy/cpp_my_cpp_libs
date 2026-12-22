// =============================================================================
//  example_dsp_selftest —— 板上/本机都能跑的 DSP 自检
//
//  只用合成信号，不接硬件：生成 -> 加噪/频偏 -> 解调/识别 -> BER/相关，
//  任何一步不达标就返回非零。适合烧到板子上第一次验证 FPU/编译选项。
// =============================================================================

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/dsp/framing.hpp"
#include "my_cpp_libs/dsp/gen.hpp"
#include "my_cpp_libs/dsp/stream.hpp"

namespace {

constexpr double kPi = 3.14159265358979323846;

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) ++g_fail;
}

double correlation(const my::dsp::Samples& a, const my::dsp::Samples& b) {
    const std::size_t n = std::min(a.size(), b.size());
    if (n < 2) return 0.0;
    double ma = 0.0, mb = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        ma += a[i];
        mb += b[i];
    }
    ma /= static_cast<double>(n);
    mb /= static_cast<double>(n);
    double num = 0.0, da = 0.0, db = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double va = a[i] - ma;
        const double vb = b[i] - mb;
        num += va * vb;
        da += va * va;
        db += vb * vb;
    }
    if (da <= 0.0 || db <= 0.0) return 0.0;
    return num / std::sqrt(da * db);
}

double ber(const std::vector<std::uint8_t>& got, const std::vector<std::uint8_t>& want,
           bool invert = false) {
    const std::size_t n = std::min(got.size(), want.size());
    if (n == 0) return 1.0;
    std::size_t err = 0;
    for (std::size_t i = 0; i < n; ++i) err += ((got[i] != 0) != (want[i] != 0));
    double r = static_cast<double>(err) / static_cast<double>(n);
    if (invert) r = std::min(r, 1.0 - r);
    return r;
}

std::vector<std::uint8_t> random_bits(std::size_t n, std::uint32_t seed) {
    std::mt19937              rng(seed);
    std::bernoulli_distribution coin(0.5);
    std::vector<std::uint8_t> b(n);
    for (auto& v : b) v = coin(rng) ? 1u : 0u;
    return b;
}

}  // namespace

int main() {
    const double fs = 48000.0;

    // 1) CW 识别（实数 + 复数）
    {
        my::dsp::Samples cw(8192);
        for (std::size_t i = 0; i < cw.size(); ++i)
            cw[i] = static_cast<float>(0.5 * std::sin(2.0 * kPi * 1000.0 * i / fs));
        auto f = my::dsp::analyze(cw, fs);
        check(f.ok(), "analyze(CW)");
        if (f) {
            const auto c = my::dsp::classify(f.value());
            check(c.modulation == my::dsp::Modulation::CW, "classify(CW)");
        }
    }

    // 2) AM / FM：调制 -> 解调，相关 >0.95
    {
        const std::size_t n = 48000;
        my::dsp::Samples   msg(n);
        for (std::size_t i = 0; i < n; ++i)
            msg[i] = static_cast<float>(std::sin(2.0 * kPi * 500.0 * i / fs));
        auto am = my::dsp::mod_am(msg, 8000.0, fs, 0.6);
        auto fm = my::dsp::mod_fm(msg, 8000.0, fs, 2000.0);
        auto am_d = my::dsp::demod_am(am, fs, 4000.0);
        auto fm_d = my::dsp::demod_fm(fm, fs, 4000.0);
        check(am_d.ok() && correlation(am_d.value(), msg) > 0.95, "AM mod/demod");
        check(fm_d.ok() && correlation(fm_d.value(), msg) > 0.95, "FM mod/demod");
    }

    // 3) 2-FSK：BER=0
    {
        const auto bits = random_bits(200, 7u);
        auto       sig  = my::dsp::mod_fsk(bits, fs, 400.0, 6400.0, 5600.0, 0.5);
        check(sig.ok(), "mod_fsk");
        if (sig) {
            auto got = my::dsp::demod_fsk(sig.value(), fs, 400.0, 6400.0, 5600.0);
            check(got.ok() && ber(got.value(), bits) < 1e-3, "2-FSK BER");
        }
    }

    // 4) BPSK + 300 Hz CFO：BER<1e-2
    {
        const auto bits = random_bits(400, 9u);
        auto       sig  = my::dsp::mod_bpsk(bits, fs, 200.0, 300.0);
        check(sig.ok(), "mod_bpsk");
        if (sig) {
            auto got = my::dsp::demod_bpsk(sig.value(), fs, 200.0);
            check(got.ok() && ber(got.value(), bits, true) < 1e-2, "BPSK CFO BER");
        }
    }

    // 5) 流式 FIR：process+flush 与批量一致
    {
        my::dsp::Samples x(4800);
        for (std::size_t i = 0; i < x.size(); ++i)
            x[i] = static_cast<float>(std::sin(2.0 * kPi * 1000.0 * i / fs));
        auto lp = my::dsp::fir_lowpass(4000.0, fs, 65);
        auto batch = my::dsp::fir_apply(lp.value(), x);
        my::dsp::FirFilter ff(lp.value());
        my::dsp::Samples   streamed;
        for (std::size_t pos = 0; pos < x.size(); pos += 137) {
            const std::size_t len = std::min<std::size_t>(137, x.size() - pos);
            my::dsp::Samples blk(x.begin() + static_cast<std::ptrdiff_t>(pos),
                                 x.begin() + static_cast<std::ptrdiff_t>(pos + len));
            auto y = ff.process(blk);
            if (!y) break;
            streamed.insert(streamed.end(), y.value().begin(), y.value().end());
        }
        auto tail = ff.flush();
        if (tail) streamed.insert(streamed.end(), tail.value().begin(), tail.value().end());
        double maxdiff = 0.0;
        for (std::size_t i = 0; i < std::min(streamed.size(), batch.value().size()); ++i)
            maxdiff = std::max(maxdiff, std::fabs(double(streamed[i]) - batch.value()[i]));
        check(maxdiff < 1e-6, "stream FIR == batch");
    }

    // 6) 分帧：payload -> 比特 -> FrameReader -> payload
    {
        const std::vector<std::uint8_t> payload{0x01, 0xA5, 0xFF, 0x00, 0x42};
        auto bits = my::dsp::build_frame(payload);
        check(bits.ok(), "build_frame");
        if (bits) {
            auto fr = my::dsp::FrameReader::create({});
            check(fr.ok(), "FrameReader::create");
            if (fr) {
                std::vector<std::vector<std::uint8_t>> frames;
                const auto st = fr.value().push(bits.value().data(), bits.value().size(), frames);
                check(st.ok() && frames.size() == 1 && frames[0] == payload, "frame loopback");
            }
        }
    }

    std::printf("\n%s（失败 %d 项）\n", g_fail == 0 ? "DSP 自检通过" : "DSP 自检失败", g_fail);
    return g_fail == 0 ? 0 : 1;
}
