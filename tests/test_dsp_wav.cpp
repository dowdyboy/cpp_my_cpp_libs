// =============================================================================
//  my::dsp WAV PCM16 读写测试
// =============================================================================

#include "my_cpp_libs/dsp/wav.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

#include "test_framework.hpp"

MYTEST_SUITE("dsp_wav");

namespace {

constexpr double kPi = 3.14159265358979323846;

my::dsp::Samples sine(double f, double fs, std::size_t n, double amp = 0.5) {
    my::dsp::Samples x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<float>(amp * std::sin(2.0 * kPi * f * static_cast<double>(i) / fs));
    }
    return x;
}

std::string tmp_path(const char* name) {
    return (std::filesystem::current_path() / name).string();
}

}  // namespace

MYTEST_CASE(dsp_wav_roundtrip_mono) {
    const std::string path = tmp_path("dsp_wav_roundtrip.wav");
    const double      fs   = 8000.0;
    const auto        x    = sine(1000.0, fs, 2000, 0.5);

    CHECK_OK(my::dsp::write_wav_pcm16(path, x, fs, 1));

    double            got_fs = 0.0;
    CHECK_OK_VALUE(y, my::dsp::read_wav_pcm16(path, &got_fs));
    CHECK_NEAR(got_fs, fs, 0.0);
    CHECK_EQ(y.size(), x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        CHECK_NEAR(y[i], x[i], 1.0 / 32768.0 + 1e-6);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

MYTEST_CASE(dsp_wav_roundtrip_stereo) {
    const std::string path = tmp_path("dsp_wav_stereo.wav");
    const double      fs   = 16000.0;
    const auto        x    = sine(500.0, fs, 1000, 0.25);

    CHECK_OK(my::dsp::write_wav_pcm16(path, x, fs, 2));

    double got_fs = 0.0;
    CHECK_OK_VALUE(y, my::dsp::read_wav_pcm16(path, &got_fs));
    CHECK_NEAR(got_fs, fs, 0.0);
    CHECK_EQ(y.size(), x.size());
    // 双声道写的是同一路，读回平均后仍应等于原信号
    for (std::size_t i = 0; i < x.size(); ++i) {
        CHECK_NEAR(y[i], x[i], 1.0 / 32768.0 + 1e-6);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

MYTEST_CASE(dsp_wav_clips_out_of_range) {
    const std::string path = tmp_path("dsp_wav_clip.wav");
    my::dsp::Samples  x(4);
    x[0] = 2.0f;
    x[1] = -2.0f;
    x[2] = 0.0f;
    x[3] = 0.5f;
    CHECK_OK(my::dsp::write_wav_pcm16(path, x, 8000.0, 1));

    CHECK_OK_VALUE(y, my::dsp::read_wav_pcm16(path, nullptr));
    CHECK_EQ(y.size(), x.size());
    CHECK_NEAR(y[0], 1.0, 1.0 / 32768.0);
    CHECK_NEAR(y[1], -1.0, 1.0 / 32768.0);
    CHECK_NEAR(y[2], 0.0, 1.0 / 32768.0);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

MYTEST_CASE(dsp_wav_rejects_bad_input) {
    CHECK_ERR(my::dsp::write_wav_pcm16(tmp_path("bad.wav"), sine(100.0, 8000.0, 10), 0.0));
    CHECK_ERR(my::dsp::write_wav_pcm16(tmp_path("bad.wav"), sine(100.0, 8000.0, 10), 8000.0, 3));

    // 不存在的文件
    CHECK_ERR(my::dsp::read_wav_pcm16(tmp_path("definitely_missing_12345.wav")));

    // 不是 RIFF 的文件
    const std::string path = tmp_path("dsp_wav_not_riff.bin");
    {
        std::ofstream f(path, std::ios::binary);
        f.write("not a wav file", 14);
    }
    CHECK_ERR(my::dsp::read_wav_pcm16(path));
    std::error_code ec;
    std::filesystem::remove(path, ec);
}
