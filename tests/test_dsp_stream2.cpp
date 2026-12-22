// =============================================================================
//  my::dsp 流式前端测试：STFT / 滚动 Welch / 突发跟踪 / process_into
// =============================================================================

#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/dsp/stream.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "test_framework.hpp"

MYTEST_SUITE("dsp_stream2");

namespace {

constexpr double kPi = 3.14159265358979323846;

using my::dsp::Complex;
using my::dsp::CSamples;
using my::dsp::Samples;

Samples sine(double freq_hz, double fs, std::size_t n, double amp = 1.0) {
    Samples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<float>(
            amp * std::sin(2.0 * kPi * freq_hz * static_cast<double>(i) / fs));
    }
    return x;
}

Samples three_bursts(double fs) {
    Samples x(4800, 0.0f);
    for (int b = 0; b < 3; ++b) {
        const std::size_t off = 400 + static_cast<std::size_t>(b) * 1400;
        const auto        s   = sine(1000.0, fs, 600, 0.5);
        std::copy(s.begin(), s.end(), x.begin() + static_cast<std::ptrdiff_t>(off));
    }
    return x;
}

std::size_t peak_bin(const std::vector<float>& db) {
    return static_cast<std::size_t>(std::max_element(db.begin(), db.end()) - db.begin());
}

}  // namespace

// STFT：帧数、帧起点、峰值频率；分块不影响结果。
MYTEST_CASE(dsp_stft_frames_and_blocks) {
    const double fs = 48000.0;
    auto         x  = sine(1000.0, fs, 8192, 1.0);
    CHECK_OK_VALUE(stft, my::dsp::Stft::create(fs, {512, 0.5f, my::dsp::Window::Hann}));
    CHECK_EQ(stft.nfft(), std::size_t(512));
    CHECK_EQ(stft.hop(), std::size_t(256));

    CHECK_OK_VALUE(all, stft.process(x));
    CHECK_EQ(all.size(), (x.size() - 512) / 256 + 1);
    if (!all.empty()) {
        CHECK_NEAR(all.front().time_s, 0.0, 0.0);
        CHECK_EQ(all.front().db.size(), std::size_t(257));
        const std::size_t pb = peak_bin(all.front().db);
        CHECK_NEAR(all.front().freq_hz[pb], 1000.0, 100.0);
    }

    // 随机块长：帧数与逐帧时间戳应与整段一致
    CHECK_OK_VALUE(stft2, my::dsp::Stft::create(fs, {512, 0.5f, my::dsp::Window::Hann}));
    std::vector<my::dsp::StftFrame> chunked;
    std::size_t pos = 0, bi = 0;
    const std::size_t pattern[] = {1, 17, 333, 1000};
    while (pos < x.size()) {
        std::size_t len = pattern[bi++ % 4];
        len             = std::min(len, x.size() - pos);
        Samples blk(x.begin() + static_cast<std::ptrdiff_t>(pos),
                    x.begin() + static_cast<std::ptrdiff_t>(pos + len));
        CHECK_OK_VALUE(fr, stft2.process(blk));
        chunked.insert(chunked.end(), fr.begin(), fr.end());
        pos += len;
    }
    CHECK_EQ(chunked.size(), all.size());
}

// 滚动 Welch：指数平均后峰值仍在 1 kHz；分块不影响结果。
MYTEST_CASE(dsp_rolling_welch_peak) {
    const double fs = 48000.0;
    auto         x  = sine(937.5, fs, 16384, 1.0);  // 1024 点 FFT 的 bin 20
    CHECK_OK_VALUE(rw, my::dsp::RollingWelch::create(fs, 1024, 0.2f, my::dsp::Window::Hann));
    CHECK(!rw.ready());
    CHECK_OK_VALUE(s, rw.process(x));
    CHECK(rw.ready());
    CHECK_NEAR(s.peak_freq, 937.5, 50.0);
    CHECK(s.peak_db > -1.0f);
    CHECK_EQ(s.db.size(), std::size_t(513));

    CHECK_OK_VALUE(rw2, my::dsp::RollingWelch::create(fs, 1024, 0.2f, my::dsp::Window::Hann));
    my::dsp::Spectrum last;
    for (std::size_t pos = 0; pos < x.size(); pos += 777) {
        const std::size_t len = std::min<std::size_t>(777, x.size() - pos);
        Samples blk(x.begin() + static_cast<std::ptrdiff_t>(pos),
                    x.begin() + static_cast<std::ptrdiff_t>(pos + len));
        auto r = rw2.process(blk);
        if (r) last = r.value();
    }
    CHECK(!last.db.empty());
    CHECK_NEAR(last.peak_freq, s.peak_freq, 1.0);
    CHECK_NEAR(last.peak_db, s.peak_db, 0.5);
}

// 突发跟踪：3 个突发、边界大致正确、分块不影响数量。
MYTEST_CASE(dsp_burst_tracker_three_bursts) {
    const double fs = 48000.0;
    auto         x  = three_bursts(fs);

    my::dsp::BurstTrackerOptions opt;
    opt.window       = 64;
    opt.threshold_db = 10.0f;
    opt.min_len      = 64;
    opt.noise_init   = 256;
    CHECK_OK_VALUE(bt, my::dsp::BurstTracker::create(opt));

    CHECK_OK_VALUE(segs, bt.process(x));
    CHECK_EQ(segs.size(), std::size_t(3));
    if (segs.size() == 3) {
        CHECK(segs[0].begin <= 410);
        CHECK(segs[0].end >= 1000);
        CHECK(segs[1].begin <= 1810);
        CHECK(segs[2].begin <= 3210);
        for (const auto& s : segs) {
            CHECK(s.samples.size() >= 500);
            CHECK(s.peak_db > 20.0f);
        }
    }
    CHECK_OK_VALUE(tail, bt.flush());
    CHECK(tail.empty());

    // 分块喂：同样 3 段
    CHECK_OK_VALUE(bt2, my::dsp::BurstTracker::create(opt));
    std::vector<my::dsp::BurstSegment> chunked;
    for (std::size_t pos = 0; pos < x.size(); pos += 111) {
        const std::size_t len = std::min<std::size_t>(111, x.size() - pos);
        Samples blk(x.begin() + static_cast<std::ptrdiff_t>(pos),
                    x.begin() + static_cast<std::ptrdiff_t>(pos + len));
        CHECK_OK_VALUE(fr, bt2.process(blk));
        chunked.insert(chunked.end(), fr.begin(), fr.end());
    }
    CHECK_EQ(chunked.size(), segs.size());
}

// 流结束时仍在突发里：flush 要把最后一段交出来。
MYTEST_CASE(dsp_burst_tracker_flush_active) {
    const double fs = 48000.0;
    Samples      x(500, 0.0f);
    const auto   burst = sine(1000.0, fs, 1200, 0.5);
    x.insert(x.end(), burst.begin(), burst.end());
    my::dsp::BurstTrackerOptions opt;
    opt.window = 64;
    opt.threshold_db = 6.0f;
    opt.min_len = 32;
    opt.noise_init = 256;
    CHECK_OK_VALUE(bt, my::dsp::BurstTracker::create(opt));
    CHECK_OK_VALUE(segs, bt.process(x));
    CHECK(segs.empty());  // 还没结束
    CHECK_OK_VALUE(tail, bt.flush());
    CHECK_EQ(tail.size(), std::size_t(1));
    if (!tail.empty()) {
        CHECK(tail[0].samples.size() > 1000);
        CHECK(tail[0].end >= 1600);
    }
}

// process_into 与 process 结果一致；容量不足报错且状态不变。
MYTEST_CASE(dsp_fir_process_into_matches_process) {
    const double fs = 1000.0;
    auto         x  = sine(50.0, fs, 2000, 0.5);
    CHECK_OK_VALUE(lp, my::dsp::fir_lowpass(100.0, fs, 33));

    CHECK_OK_VALUE(f1, my::dsp::FirFilter::create(lp));
    CHECK_OK_VALUE(f2, my::dsp::FirFilter::create(lp));

    std::vector<float> buf(4096);
    std::size_t        written = 0;
    CHECK_OK(f1.process_into(x, buf.data(), buf.size(), written));
    CHECK_EQ(written, x.size() - lp.delay());

    CHECK_OK_VALUE(ref, f2.process(x));
    CHECK_EQ(written, ref.size());
    for (std::size_t i = 0; i < written; ++i) CHECK_NEAR(buf[i], ref[i], 0.0);

    // 缓冲不足：用一对**全新**实例验证状态不变（f1 已处理过一块）。
    CHECK_OK_VALUE(e1, my::dsp::FirFilter::create(lp));
    CHECK_OK_VALUE(e2, my::dsp::FirFilter::create(lp));
    CHECK_ERR(e1.process_into(x, buf.data(), 1, written));
    CHECK_OK_VALUE(after, e1.process(x));
    CHECK_OK_VALUE(want, e2.process(x));
    CHECK_EQ(after.size(), want.size());
    for (std::size_t i = 0; i < after.size(); ++i) CHECK_NEAR(after[i], want[i], 0.0);
}

// 非法参数：nfft/overlap/alpha/window 等。
MYTEST_CASE(dsp_stream_frontend_invalid_args) {
    CHECK_ERR(my::dsp::Stft::create(0.0, {}));
    CHECK_ERR(my::dsp::Stft::create(1000.0, {8, 0.5f, my::dsp::Window::Hann}));
    CHECK_ERR(my::dsp::Stft::create(1000.0, {256, 1.5f, my::dsp::Window::Hann}));
    CHECK_ERR(my::dsp::RollingWelch::create(1000.0, 256, 0.0f));
    CHECK_ERR(my::dsp::RollingWelch::create(1000.0, 256, 1.5f));
    CHECK_ERR(my::dsp::BurstTracker::create([] {
        my::dsp::BurstTrackerOptions o;
        o.window = 2;
        return o;
    }()));

    CHECK_OK_VALUE(stft, my::dsp::Stft::create(1000.0, {64, 0.5f, my::dsp::Window::Hann}));
    Samples bad(100, 0.0f);
    bad[10] = std::numeric_limits<float>::quiet_NaN();
    CHECK_ERR(stft.process(bad));

    CHECK_OK_VALUE(bt, my::dsp::BurstTracker::create({}));
    CHECK_ERR(bt.process(bad));
}

// Decimator 的 process_into：结果与 process 一致；容量不足不推进状态。
MYTEST_CASE(dsp_decimator_process_into_matches_process) {
    const double fs = 48000.0;
    auto         x  = sine(1000.0, fs, 4800, 0.5);
    CHECK_OK_VALUE(d1, my::dsp::Decimator::create(6, fs));
    CHECK_OK_VALUE(d2, my::dsp::Decimator::create(6, fs));

    std::vector<float> buf(4096);
    std::size_t        written = 0;
    CHECK_OK(d1.process_into(x, buf.data(), buf.size(), written));

    CHECK_OK_VALUE(ref, d2.process(x));
    CHECK_EQ(written, ref.size());
    for (std::size_t i = 0; i < written; ++i) CHECK_NEAR(buf[i], ref[i], 0.0);

    // 容量不足：全新实例，报错后 process 仍与孪生实例一致
    CHECK_OK_VALUE(e1, my::dsp::Decimator::create(6, fs));
    CHECK_OK_VALUE(e2, my::dsp::Decimator::create(6, fs));
    CHECK_ERR(e1.process_into(x, buf.data(), 1, written));
    CHECK_OK_VALUE(after, e1.process(x));
    CHECK_OK_VALUE(want, e2.process(x));
    CHECK_EQ(after.size(), want.size());
    for (std::size_t i = 0; i < after.size(); ++i) CHECK_NEAR(after[i], want[i], 0.0);
}