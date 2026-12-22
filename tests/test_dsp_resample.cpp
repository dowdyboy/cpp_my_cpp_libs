// =============================================================================
//  my::dsp 有理数重采样单元测试
//
//  覆盖：
//    1. 48k -> 8k（1/6）单音：长度、波形相关、SNR > 80 dB；
//    2. 48k -> 44.1k（147/160）单音：非整数比，长度/相关/SNR；
//    3. 复数重采样：幅度保持 + 相邻相位差 = 2*pi*f/fs_out；
//    4. 流式随机分块（1..97）process()+flush() 与批处理逐点一致；
//    5. 非法参数 / 非有限输入（状态不变、后续可恢复）；
//    6. 空输入、up==down 直通、0 长度块、输出确定条件；
//    7. up/down 自动约分后与等价比结果相同。
//
//  全部确定性（固定随机种子），不依赖时钟；信号规模控制在毫秒级。
// =============================================================================

#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/dsp/resample.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

#include "test_framework.hpp"

/// CHECK_OK_VALUE 绑定的是 const 引用；Resampler 要在后续调用里改状态，
/// 这里给一个可写版本（只在 void 测试函数里用）。
#define CHECK_OK_MUTABLE(name, expr)                                          \
    auto name##_result = (expr);                                              \
    if (!name##_result) {                                                     \
        std::printf("         实际错误: %s\n",                               \
                    name##_result.status().to_string().c_str());              \
        ::mytest::fail(#expr " 应当返回结果", __FILE__, __LINE__);            \
        return;                                                               \
    }                                                                         \
    auto& name = name##_result.value()

MYTEST_SUITE("dsp_resample");

namespace {

constexpr double kPi = 3.14159265358979323846;

using my::dsp::Complex;
using my::dsp::CSamples;
using my::dsp::Resampler;
using my::dsp::Samples;

Samples sine(double freq_hz, double fs, std::size_t n, double amp = 1.0, double phase = 0.0) {
    Samples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<float>(
            amp * std::sin(2.0 * kPi * freq_hz * static_cast<double>(i) / fs + phase));
    }
    return x;
}

CSamples complex_exp(double freq_hz, double fs, std::size_t n, double amp = 1.0) {
    CSamples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double ph = 2.0 * kPi * freq_hz * static_cast<double>(i) / fs;
        x[i] = Complex(static_cast<float>(amp * std::cos(ph)),
                       static_cast<float>(amp * std::sin(ph)));
    }
    return x;
}

Samples random_signal(std::size_t n, std::uint32_t seed) {
    std::mt19937                          rng(seed);
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    Samples                               x(n);
    for (auto& v : x) v = dist(rng);
    return x;
}

/// 归一化相关系数；任一侧能量为 0 时返回 0（避免 0/0）。
double correlation(const std::vector<double>& a, const std::vector<double>& b) {
    if (a.size() != b.size() || a.empty()) return 0.0;
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        dot += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    if (na <= 0.0 || nb <= 0.0) return 0.0;
    return dot / std::sqrt(na * nb);
}

/// SNR（dB）= 10*log10(参考信号功率 / 误差功率)。
double snr_db(const std::vector<double>& reference, const std::vector<double>& actual) {
    double sig = 0.0, err = 0.0;
    for (std::size_t i = 0; i < reference.size(); ++i) {
        sig += reference[i] * reference[i];
        const double d = actual[i] - reference[i];
        err += d * d;
    }
    if (err <= 0.0) return 300.0;
    return 10.0 * std::log10(sig / err);
}

template <class T>
void append_all(std::vector<T>& dst, const std::vector<T>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

/// 用循环块长把 x 喂给流式 Resampler，返回拼接后的输出（不含 flush）。
bool feed_blocks(Resampler& rs, const Samples& x, const std::vector<std::size_t>& pattern,
                 Samples& out) {
    if (pattern.empty()) return false;
    std::size_t pos = 0;
    std::size_t bi  = 0;
    while (pos < x.size()) {
        std::size_t want = pattern[bi % pattern.size()];
        ++bi;
        if (want > x.size() - pos) want = x.size() - pos;
        Samples block(x.begin() + static_cast<std::ptrdiff_t>(pos),
                      x.begin() + static_cast<std::ptrdiff_t>(pos + want));
        auto r = rs.process(block);
        if (!r) return false;
        append_all(out, r.value());
        pos += want;
    }
    return true;
}

}  // namespace

// -----------------------------------------------------------------------------
//  1. 48k -> 8k（1/6）1 kHz 单音
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_48k_to_8k_sine) {
    const std::size_t n  = 4800;  // 0.1 s
    const double      fs_in  = 48000.0;
    const double      fs_out = 8000.0;
    const double      f      = 1000.0;
    const Samples     x      = sine(f, fs_in, n);

    CHECK_OK_VALUE(y, my::dsp::resample(x, 1, 6));
    CHECK_EQ(y.size(), (n + 5) / 6);
    CHECK_EQ(y.size(), 800u);

    // 跳过两端零延拓的过渡区（K=32 个输入样本 ~ 6 个输出样本；取 64 很宽裕）
    const std::size_t   skip = 64;
    std::vector<double> ideal, got;
    ideal.reserve(y.size());
    got.reserve(y.size());
    for (std::size_t m = skip; m + skip < y.size(); ++m) {
        ideal.push_back(std::sin(2.0 * kPi * f * static_cast<double>(m) / fs_out));
        got.push_back(static_cast<double>(y[m]));
    }
    CHECK(got.size() > 100);

    CHECK(correlation(got, ideal) > 0.999);
    const double snr = snr_db(ideal, got);
    std::printf("          [48k->8k, 1 kHz] SNR = %.1f dB\n", snr);
    CHECK(snr > 80.0);

    double peak = 0.0;
    for (double v : got) peak = std::max(peak, std::fabs(v));
    CHECK_NEAR(peak, 1.0, 1e-3);
}

// -----------------------------------------------------------------------------
//  2. 48k -> 44.1k（147/160）1 kHz 单音
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_48k_to_44k1_sine) {
    const std::size_t n      = 8820;  // 0.2 s
    const double      fs_in  = 48000.0;
    const double      fs_out = 44100.0;
    const double      f      = 1000.0;
    const Samples     x      = sine(f, fs_in, n);

    CHECK_OK_VALUE(y, my::dsp::resample(x, 147, 160));
    CHECK_EQ(y.size(), 8104u);  // ceil(8820*147/160) = ceil(8103.375)

    const std::size_t   skip = 64;
    std::vector<double> ideal, got;
    ideal.reserve(y.size());
    got.reserve(y.size());
    for (std::size_t m = skip; m + skip < y.size(); ++m) {
        ideal.push_back(std::sin(2.0 * kPi * f * static_cast<double>(m) / fs_out));
        got.push_back(static_cast<double>(y[m]));
    }
    CHECK(got.size() > 100);

    CHECK(correlation(got, ideal) > 0.999);
    const double snr = snr_db(ideal, got);
    std::printf("          [48k->44.1k, 1 kHz] SNR = %.1f dB\n", snr);
    CHECK(snr > 80.0);

    double peak = 0.0;
    for (double v : got) peak = std::max(peak, std::fabs(v));
    CHECK_NEAR(peak, 1.0, 1e-3);
}

// -----------------------------------------------------------------------------
//  3. 复数重采样：幅度保持 + 相位连续
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_complex_amplitude_phase) {
    const std::size_t n = 4410;
    const double      f = 1000.0;
    const CSamples    x = complex_exp(f, 48000.0, n);

    CHECK_OK_VALUE(y, my::dsp::resample(x, 147, 160));
    CHECK_EQ(y.size(), 4052u);  // ceil(4410*147/160)

    const double fs_out    = 44100.0;
    const double dphi      = 2.0 * kPi * f / fs_out;
    const std::size_t skip = 64;

    double max_amp_err    = 0.0;
    double max_phase_err  = 0.0;
    for (std::size_t m = skip; m + skip + 1 < y.size(); ++m) {
        max_amp_err = std::max(max_amp_err, std::fabs(static_cast<double>(std::abs(y[m])) - 1.0));
        const Complex step = y[m + 1] * std::conj(y[m]);
        const double  d    = std::arg(step);
        max_phase_err = std::max(max_phase_err, std::fabs(d - dphi));
    }
    std::printf("          复数: max|amp-1| = %.2e, max|dphi-error| = %.2e rad\n",
                max_amp_err, max_phase_err);
    CHECK(max_amp_err < 1e-3);
    CHECK(max_phase_err < 1e-3);
}

// -----------------------------------------------------------------------------
//  4. 流式随机分块 process()+flush() == 批处理（逐点）
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_stream_matches_batch) {
    const std::size_t n = 3000;
    const Samples     x = random_signal(n, 20250101u);

    // --- 147/160：典型的 48k -> 44.1k 非整数比 ---
    CHECK_OK_VALUE(batch, my::dsp::resample(x, 147, 160));
    CHECK_EQ(batch.size(), 2757u);  // ceil(3000*147/160)

    CHECK_OK_MUTABLE(rs, Resampler::create(147, 160));
    CHECK_EQ(static_cast<int>(rs.up()), 147);
    CHECK_EQ(static_cast<int>(rs.down()), 160);

    // 随机块长 1..97（固定种子，确定性）
    std::mt19937                          rng(987654321u);
    std::uniform_int_distribution<int>    len_dist(1, 97);
    Samples                               streamed;
    std::size_t                           pos = 0;
    while (pos < x.size()) {
        std::size_t want = static_cast<std::size_t>(len_dist(rng));
        if (want > x.size() - pos) want = x.size() - pos;
        auto r = rs.process(Samples(x.begin() + static_cast<std::ptrdiff_t>(pos),
                                    x.begin() + static_cast<std::ptrdiff_t>(pos + want)));
        CHECK(r.ok());
        append_all(streamed, r.value());
        pos += want;
    }

    // process() 不输出"右侧抽头还没到"的样本：必然比批处理短
    CHECK(streamed.size() < batch.size());

    CHECK_OK_VALUE(tail, rs.flush());
    append_all(streamed, tail);

    CHECK_EQ(streamed.size(), batch.size());
    double diff = 0.0;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        diff = std::max(diff, std::fabs(static_cast<double>(streamed[i]) -
                                        static_cast<double>(batch[i])));
    }
    std::printf("          [147/160] process+flush vs batch: max diff = %.3e\n", diff);
    CHECK(diff < 1e-5);

    // flush 后已复位：同一段再跑一遍必须逐位相同
    Samples again;
    CHECK(feed_blocks(rs, x, {97, 1, 33, 64, 2}, again));
    CHECK_OK_VALUE(tail2, rs.flush());
    append_all(again, tail2);
    CHECK_EQ(again.size(), batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i) {
        CHECK_NEAR(again[i], streamed[i], 0.0);
    }

    // --- 6 倍整数抽取（1/6）也走同一条路径 ---
    const std::size_t n2 = 1200;
    const Samples     x2 = random_signal(n2, 424242u);
    CHECK_OK_VALUE(batch2, my::dsp::resample(x2, 1, 6));
    CHECK_EQ(batch2.size(), 200u);
    CHECK_OK_MUTABLE(rs2, Resampler::create(1, 6));
    Samples streamed2;
    CHECK(feed_blocks(rs2, x2, {1, 7, 31, 2, 96}, streamed2));
    CHECK_OK_VALUE(tail3, rs2.flush());
    append_all(streamed2, tail3);
    CHECK_EQ(streamed2.size(), batch2.size());
    for (std::size_t i = 0; i < batch2.size(); ++i) {
        CHECK_NEAR(streamed2[i], batch2[i], 1e-5);
    }
}

// -----------------------------------------------------------------------------
//  5. 非法参数 / 非有限输入
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_invalid_args) {
    const Samples x = sine(1000.0, 48000.0, 240);

    // up/down 为 0、负数、上限之外
    CHECK_ERR(my::dsp::resample(x, 0, 1));
    CHECK_ERR(my::dsp::resample(x, 1, 0));
    CHECK_ERR(my::dsp::resample(x, -2, 1));
    CHECK_ERR(my::dsp::resample(x, 1, -6));
    CHECK_ERR(my::dsp::resample(x, 1, 4097));
    CHECK_ERR(my::dsp::resample(x, 4097, 1));
    CHECK_ERR(my::dsp::resample(CSamples{}, 0, 1));  // 空输入也不能放过非法参数

    CHECK_ERR(Resampler::create(0, 1));
    CHECK_ERR(Resampler::create(1, 0));
    CHECK_ERR(Resampler::create(-3, 2));
    CHECK_ERR(Resampler::create(2, -3));
    CHECK_ERR(Resampler::create(1, 5000));
    CHECK_ERR(Resampler::create(5000, 1));

    // 非有限输入：批处理报 InvalidArgument
    Samples nan_batch = x;
    nan_batch[37]     = std::numeric_limits<float>::quiet_NaN();
    auto bad_batch    = my::dsp::resample(nan_batch, 6, 1);
    CHECK(!bad_batch.ok());
    CHECK_EQ(bad_batch.status().code(), my::Errc::InvalidArgument);

    CSamples inf_batch(10);
    for (auto& v : inf_batch) v = Complex(1.0f, 0.0f);
    inf_batch[4] = Complex(std::numeric_limits<float>::infinity(), 0.0f);
    auto bad_complex = my::dsp::resample(inf_batch, 3, 2);
    CHECK(!bad_complex.ok());
    CHECK_EQ(bad_complex.status().code(), my::Errc::InvalidArgument);

    // 流式：坏块报错且状态不变 —— 和一个从没收过坏块的孪生实例比较后续输出
    const Samples first(x.begin(), x.begin() + 80);
    const Samples rest(x.begin() + 80, x.end());

    CHECK_OK_MUTABLE(rs, Resampler::create(6, 1));
    CHECK_OK_MUTABLE(twin, Resampler::create(6, 1));

    CHECK_OK_VALUE(a1, rs.process(first));
    CHECK_OK_VALUE(a2, twin.process(first));
    CHECK_EQ(a1.size(), a2.size());

    Samples bad = sine(1000.0, 48000.0, 80);
    bad[17]     = std::numeric_limits<float>::quiet_NaN();
    auto bad_res = rs.process(bad);
    CHECK(!bad_res.ok());
    CHECK_EQ(bad_res.status().code(), my::Errc::InvalidArgument);

    // 状态未推进：后续干净输入与孪生实例逐位一致
    CHECK_OK_VALUE(b1, rs.process(rest));
    CHECK_OK_VALUE(b2, twin.process(rest));
    CHECK_EQ(b1.size(), b2.size());
    for (std::size_t i = 0; i < b1.size(); ++i) CHECK_NEAR(b1[i], b2[i], 0.0);

    CHECK_OK_VALUE(f1, rs.flush());
    CHECK_OK_VALUE(f2, twin.flush());
    CHECK_EQ(f1.size(), f2.size());
    for (std::size_t i = 0; i < f1.size(); ++i) CHECK_NEAR(f1[i], f2[i], 0.0);

    // Inf 同样拒绝
    Samples inf_block = first;
    inf_block[3]      = std::numeric_limits<float>::infinity();
    auto inf_res      = rs.process(inf_block);
    CHECK(!inf_res.ok());
    CHECK_EQ(inf_res.status().code(), my::Errc::InvalidArgument);
}

// -----------------------------------------------------------------------------
//  6. 空输入 / up==down 直通 / 0 长度块 / 输出确定条件
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_degenerate_inputs) {
    // --- 空输入 ---
    CHECK_OK_VALUE(empty_real, my::dsp::resample(Samples{}, 3, 2));
    CHECK(empty_real.empty());
    CHECK_OK_VALUE(empty_complex, my::dsp::resample(CSamples{}, 147, 160));
    CHECK(empty_complex.empty());

    // --- up == down：直通（约分后 5/5 -> 1/1）---
    const Samples x = sine(440.0, 1000.0, 50);
    CHECK_OK_VALUE(same, my::dsp::resample(x, 5, 5));
    CHECK_EQ(same.size(), x.size());
    for (std::size_t i = 0; i < x.size(); ++i) CHECK_NEAR(same[i], x[i], 0.0);

    CHECK_OK_MUTABLE(pass, Resampler::create(9, 9));
    CHECK_EQ(static_cast<int>(pass.up()), 1);
    CHECK_EQ(static_cast<int>(pass.down()), 1);
    CHECK_OK_VALUE(p1, pass.process(x));
    CHECK_EQ(p1.size(), x.size());
    for (std::size_t i = 0; i < x.size(); ++i) CHECK_NEAR(p1[i], x[i], 0.0);
    CHECK_OK_VALUE(p_tail, pass.flush());
    CHECK(p_tail.empty());

    // --- 0 长度块不改变流式状态 ---
    const std::size_t n = 500;
    const Samples     y = random_signal(n, 777001u);
    CHECK_OK_VALUE(batch, my::dsp::resample(y, 147, 160));

    CHECK_OK_MUTABLE(rs, Resampler::create(147, 160));
    Samples streamed;
    CHECK(feed_blocks(rs, Samples(y.begin(), y.begin() + 120), {120}, streamed));
    for (int i = 0; i < 3; ++i) {
        auto e = rs.process(Samples{});
        CHECK(e.ok());
        CHECK(e.value().empty());
    }
    CHECK(feed_blocks(rs, Samples(y.begin() + 120, y.end()), {37, 200}, streamed));
    CHECK_OK_VALUE(zero_tail, rs.flush());
    append_all(streamed, zero_tail);
    CHECK_EQ(streamed.size(), batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i) {
        CHECK_NEAR(streamed[i], batch[i], 1e-5);
    }

    // --- 输出确定条件：n0 + K < 已接收数 ---
    // 1:6 抽取时 m=0 需要输入下标 0..32；收到 32 个还不该输出，第 33 个才输出。
    CHECK_OK_MUTABLE(probe, Resampler::create(1, 6));
    CHECK_OK_VALUE(none_yet, probe.process(Samples(32, 0.0f)));
    CHECK(none_yet.empty());
    CHECK_OK_VALUE(first_out, probe.process(Samples(1, 1.0f)));
    CHECK_EQ(first_out.size(), 1u);
    CHECK_OK_VALUE(probe_tail, probe.flush());
    CHECK_EQ(probe_tail.size(), 5u);  // 共 ceil(33/6) = 6 个输出
}

// -----------------------------------------------------------------------------
//  7. up/down 自动约分：等价比结果必须相同
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_resample_ratio_reduction) {
    const std::size_t n = 400;
    const Samples     x = random_signal(n, 13579u);

    CHECK_OK_VALUE(a, my::dsp::resample(x, 12, 8));  // -> 3/2
    CHECK_OK_VALUE(b, my::dsp::resample(x, 3, 2));
    CHECK_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) CHECK_NEAR(a[i], b[i], 0.0);

    CHECK_OK_MUTABLE(rs, Resampler::create(24, 16));  // -> 3/2
    CHECK_EQ(static_cast<int>(rs.up()), 3);
    CHECK_EQ(static_cast<int>(rs.down()), 2);

    Samples streamed;
    CHECK(feed_blocks(rs, x, {1, 2, 5, 8, 13, 21}, streamed));
    CHECK_OK_VALUE(tail, rs.flush());
    append_all(streamed, tail);
    CHECK_EQ(streamed.size(), b.size());
    for (std::size_t i = 0; i < b.size(); ++i) CHECK_NEAR(streamed[i], b[i], 1e-5);
}
