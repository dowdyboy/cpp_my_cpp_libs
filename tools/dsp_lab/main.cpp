// =============================================================================
//  dsp_lab —— 给一个采集文件，打印一份可复制的信号报告
//
//  用法：
//    dsp_lab capture.wav                 # PCM16 WAV（自动读采样率）
//    dsp_lab capture.f32 --fs=48000      # 裸 float32（交错 I/Q 时可 --iq）
//    dsp_lab capture.f32 --fs=48000 --iq # 裸 float32 交错 I/Q：先合成复数
//
//  输出是单行 JSON（方便 jq / 日志 / 现场记录），不依赖 json 组件。
//  只做"看清楚"：频谱、峰、信噪比、突发、每段的调制识别；解调参数因信号而异，
//  留给 examples/08 或调用方。
// =============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "my_cpp_libs/dsp/dsp.hpp"

namespace {

struct WavData {
    double             sample_rate = 0.0;
    my::dsp::Samples   samples;
};

bool read_file(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    if (n < 0) return false;
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(n));
    if (n > 0) f.read(reinterpret_cast<char*>(out.data()), n);
    return f.good() || f.eof();
}

std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

/// 只支持 PCM16 单/双声道 WAV：现场录制的默认格式。
bool parse_wav(const std::vector<std::uint8_t>& b, WavData& out) {
    if (b.size() < 44) return false;
    if (std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0) {
        return false;
    }
    std::uint16_t channels = 0, bits = 0, format = 0;
    std::uint32_t rate = 0;
    std::size_t   pos  = 12;
    const std::uint8_t* data = nullptr;
    std::uint32_t       data_bytes = 0;

    while (pos + 8 <= b.size()) {
        const std::uint8_t* id  = b.data() + pos;
        const std::uint32_t sz  = le32(b.data() + pos + 4);
        const std::size_t   body = pos + 8;
        if (std::memcmp(id, "fmt ", 4) == 0 && sz >= 16 && body + 16 <= b.size()) {
            format   = le16(b.data() + body);
            channels = le16(b.data() + body + 2);
            rate     = le32(b.data() + body + 4);
            bits     = le16(b.data() + body + 14);
        } else if (std::memcmp(id, "data", 4) == 0) {
            data       = b.data() + body;
            data_bytes = static_cast<std::uint32_t>(
                std::min<std::size_t>(sz, b.size() - body));
        }
        pos = body + sz + (sz % 2);
    }
    if (data == nullptr || format != 1 || bits != 16 || channels == 0 || rate == 0) return false;

    const std::size_t frames = data_bytes / (2u * channels);
    out.sample_rate          = static_cast<double>(rate);
    out.samples.resize(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        const std::int16_t v = static_cast<std::int16_t>(
            le16(data + i * 2u * channels));  // 多声道取第一通道
        out.samples[i] = static_cast<float>(v) / 32768.0f;
    }
    return true;
}

bool read_raw_f32(const std::vector<std::uint8_t>& b, bool iq, my::dsp::Samples& out) {
    if (b.size() % 4 != 0) return false;
    const std::size_t n = b.size() / 4;
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        float v = 0.0f;
        std::memcpy(&v, b.data() + i * 4, 4);
        out[i] = v;
    }
    if (iq) {
        // 交错 I/Q -> 复基带幅度（报告用；精确定相分析请直接用 CSamples API）
        const std::size_t m = n / 2;
        for (std::size_t i = 0; i < m; ++i) {
            out[i] = std::sqrt(out[2 * i] * out[2 * i] + out[2 * i + 1] * out[2 * i + 1]);
        }
        out.resize(m);
    }
    return true;
}

const char* name(my::dsp::Modulation m) { return my::dsp::modulation_name(m); }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("用法: dsp_lab <file.wav|file.f32> [--fs=48000] [--iq]\n");
        return 2;
    }
    std::string path = argv[1];
    double      fs   = 0.0;
    bool        iq   = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strncmp(argv[i], "--fs=", 5) == 0) fs = std::atof(argv[i] + 5);
        else if (std::strcmp(argv[i], "--iq") == 0) iq = true;
    }

    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) {
        std::fprintf(stderr, "读文件失败: %s\n", path.c_str());
        return 1;
    }

    my::dsp::Samples x;
    const bool       is_wav =
        bytes.size() >= 4 && std::memcmp(bytes.data(), "RIFF", 4) == 0;
    if (is_wav) {
        WavData w;
        if (!parse_wav(bytes, w)) {
            std::fprintf(stderr, "只支持 PCM16 WAV（首通道）\n");
            return 1;
        }
        x  = std::move(w.samples);
        fs = w.sample_rate;
    } else {
        if (!(fs > 0.0)) {
            std::fprintf(stderr, "裸 float32 必须给 --fs\n");
            return 1;
        }
        if (!read_raw_f32(bytes, iq, x)) {
            std::fprintf(stderr, "裸文件长度必须是 4 的倍数\n");
            return 1;
        }
    }
    if (x.size() < 64) {
        std::fprintf(stderr, "样本太少（%zu）\n", x.size());
        return 1;
    }

    std::size_t nfft = 1024;
    while (nfft > 16 && nfft > x.size()) nfft /= 2;
    auto spec = my::dsp::welch(x, fs, nfft, 0.5f, my::dsp::Window::Hann);
    if (!spec) {
        std::fprintf(stderr, "welch 失败: %s\n", spec.status().to_string().c_str());
        return 1;
    }
    const auto peaks  = my::dsp::find_peaks(spec.value(), 8.0f, 50.0, 8);
    const auto bursts = my::dsp::detect_bursts(x, 128, 10.0f, 0);

    std::printf("{");
    std::string jpath;
    for (char c : path) {
        if (c == '\\') jpath += "\\\\";
        else jpath += c;
    }
    std::printf("\"file\":\"%s\",", jpath.c_str());
    std::printf("\"samples\":%zu,\"fs\":%.1f,\"duration_s\":%.3f,", x.size(), fs,
                static_cast<double>(x.size()) / fs);
    std::printf("\"noise_floor_db\":%.2f,\"peak_hz\":%.1f,\"peak_db\":%.2f,\"snr_db\":%.1f,",
                spec.value().noise_floor_db, spec.value().peak_freq, spec.value().peak_db,
                my::dsp::estimate_snr_db(spec.value()));
    std::printf("\"peaks\":[");
    for (std::size_t i = 0; i < peaks.size(); ++i) {
        if (i) std::printf(",");
        std::printf("{\"hz\":%.1f,\"db\":%.2f,\"prom\":%.1f}", peaks[i].freq, peaks[i].db,
                    peaks[i].prominence_db);
    }
    std::printf("],\"bursts\":[");
    for (std::size_t i = 0; i < bursts.size(); ++i) {
        const auto& b = bursts[i];
        my::dsp::Samples seg(x.begin() + static_cast<std::ptrdiff_t>(b.begin),
                             x.begin() + static_cast<std::ptrdiff_t>(b.end));
        auto f = my::dsp::analyze(seg, fs);
        if (i) std::printf(",");
        std::printf("{\"begin\":%zu,\"end\":%zu,\"peak_db\":%.1f", b.begin, b.end, b.peak_db);
        if (f) {
            const auto c = my::dsp::classify(f.value());
            std::printf(",\"mod\":\"%s\",\"conf\":%.2f,\"center_hz\":%.1f,\"snr_db\":%.1f",
                        name(c.modulation), c.confidence, f.value().center_freq_hz,
                        f.value().snr_db);
        }
        std::printf("}");
    }
    std::printf("]}\n");
    return 0;
}
