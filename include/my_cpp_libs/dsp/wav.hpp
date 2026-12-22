#pragma once
// =============================================================================
//  my::dsp WAV（PCM16）读写
//
//  现场录制的默认格式就是 PCM16 WAV；把"读 WAV -> Samples"和"Samples -> WAV"
//  收在这里，避免每个工程各写一份 RIFF 解析。只支持 PCM16（单/双声道）：
//    * 读：多声道取平均（保持幅度），采样率通过 out 参数返回；
//    * 写：float 夹到 [-1,1] 再量化，单/双声道（双声道复制同一路）。
//
//  头文件实现，不新增 target/源文件；不抛异常，路径用 UTF-8（Windows 走
//  std::filesystem::u8path）。大文件/流式录制请用 io 组件 + 自己的分帧。
// =============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

namespace wav_detail {

inline std::uint16_t rd16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}
inline std::uint32_t rd32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline void wr16(std::ofstream& f, std::uint16_t v) {
    const std::uint8_t b[2] = {static_cast<std::uint8_t>(v & 0xFF),
                               static_cast<std::uint8_t>((v >> 8) & 0xFF)};
    f.write(reinterpret_cast<const char*>(b), 2);
}
inline void wr32(std::ofstream& f, std::uint32_t v) {
    const std::uint8_t b[4] = {static_cast<std::uint8_t>(v & 0xFF),
                               static_cast<std::uint8_t>((v >> 8) & 0xFF),
                               static_cast<std::uint8_t>((v >> 16) & 0xFF),
                               static_cast<std::uint8_t>((v >> 24) & 0xFF)};
    f.write(reinterpret_cast<const char*>(b), 4);
}

}  // namespace wav_detail

/// 读 PCM16 WAV；多声道取平均。sample_rate 非空时写回文件采样率。
inline Result<Samples> read_wav_pcm16(const std::string& path, double* sample_rate = nullptr) {
    std::error_code ec;
    const auto      p = std::filesystem::u8path(path);
    if (!std::filesystem::exists(p, ec) || ec) {
        return Status(Errc::NotFound, "WAV 文件不存在: " + path);
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) return Status(Errc::IoError, "打开 WAV 失败: " + path);

    f.seekg(0, std::ios::end);
    const std::streamoff total = f.tellg();
    f.seekg(0, std::ios::beg);
    if (total < 44) return Status(Errc::ParseError, "WAV 太短");
    std::vector<std::uint8_t> b(static_cast<std::size_t>(total));
    f.read(reinterpret_cast<char*>(b.data()), total);
    if (!f) return Status(Errc::IoError, "读 WAV 失败: " + path);

    if (std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0) {
        return Status(Errc::ParseError, "不是 RIFF/WAVE");
    }
    std::uint16_t channels = 0, bits = 0, format = 0;
    std::uint32_t rate = 0;
    const std::uint8_t* data = nullptr;
    std::uint32_t       data_bytes = 0;
    std::size_t         pos = 12;
    while (pos + 8 <= b.size()) {
        const std::uint8_t* id   = b.data() + pos;
        const std::uint32_t sz   = wav_detail::rd32(b.data() + pos + 4);
        const std::size_t   body = pos + 8;
        if (std::memcmp(id, "fmt ", 4) == 0 && sz >= 16 && body + 16 <= b.size()) {
            format   = wav_detail::rd16(b.data() + body);
            channels = wav_detail::rd16(b.data() + body + 2);
            rate     = wav_detail::rd32(b.data() + body + 4);
            bits     = wav_detail::rd16(b.data() + body + 14);
        } else if (std::memcmp(id, "data", 4) == 0) {
            data       = b.data() + body;
            data_bytes = static_cast<std::uint32_t>(std::min<std::size_t>(sz, b.size() - body));
        }
        pos = body + sz + (sz % 2);
    }
    if (data == nullptr || format != 1 || bits != 16 || channels == 0 || channels > 8 || rate == 0) {
        return Status(Errc::Unsupported, "只支持 PCM16、1~8 声道、非零采样率");
    }

    const std::size_t frames = data_bytes / (2u * channels);
    Samples           out(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        double sum = 0.0;
        for (std::size_t c = 0; c < channels; ++c) {
            const std::int16_t v = static_cast<std::int16_t>(
                wav_detail::rd16(data + (i * channels + c) * 2));
            sum += static_cast<double>(v) / 32768.0;
        }
        out[i] = static_cast<float>(sum / static_cast<double>(channels));
    }
    if (sample_rate != nullptr) *sample_rate = static_cast<double>(rate);
    return out;
}

/// 写 PCM16 WAV；channels 只支持 1 或 2（双声道复制同一路）。
/// 文件先写 `<path>.tmp` 再 rename，失败不会留下半个目标文件。
inline Status write_wav_pcm16(const std::string& path, const Samples& x, double sample_rate,
                              int channels = 1) {
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return Status(Errc::InvalidArgument, "采样率必须为正");
    }
    if (channels < 1 || channels > 2) {
        return Status(Errc::InvalidArgument, "channels 只支持 1 或 2");
    }
    if (x.size() > 0xFFFFFFFFu / (2u * static_cast<std::size_t>(channels))) {
        return Status(Errc::OutOfRange, "WAV 数据超过 4 GB");
    }

    std::error_code ec;
    const auto      p   = std::filesystem::u8path(path);
    auto            tmp = p;
    tmp += ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return Status(Errc::IoError, "创建临时 WAV 失败: " + path);

    const std::uint32_t bytes_per_sample = 2;
    const std::uint32_t data_bytes =
        static_cast<std::uint32_t>(x.size() * channels * bytes_per_sample);
    const std::uint32_t byte_rate =
        static_cast<std::uint32_t>(sample_rate) * channels * bytes_per_sample;
    f.write("RIFF", 4);
    wav_detail::wr32(f, 36u + data_bytes);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    wav_detail::wr32(f, 16);
    wav_detail::wr16(f, 1);
    wav_detail::wr16(f, static_cast<std::uint16_t>(channels));
    wav_detail::wr32(f, static_cast<std::uint32_t>(sample_rate));
    wav_detail::wr32(f, byte_rate);
    wav_detail::wr16(f, static_cast<std::uint16_t>(channels * bytes_per_sample));
    wav_detail::wr16(f, 16);
    f.write("data", 4);
    wav_detail::wr32(f, data_bytes);

    for (float v : x) {
        const double c = std::max(-1.0, std::min(1.0, static_cast<double>(v)));
        const auto   s = static_cast<std::int16_t>(std::lround(c * 32767.0));
        for (int ch = 0; ch < channels; ++ch) {
            wav_detail::wr16(f, static_cast<std::uint16_t>(s));
        }
    }
    f.flush();
    const bool ok = static_cast<bool>(f);
    f.close();
    if (!ok) {
        std::filesystem::remove(tmp, ec);
        return Status(Errc::IoError, "写 WAV 失败: " + path);
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        // Windows 上 rename 不覆盖已存在的目标：先删目标再重试（非原子，但只影响覆盖写）。
        std::error_code ignored;
        std::filesystem::remove(p, ignored);
        ec.clear();
        std::filesystem::rename(tmp, p, ec);
    }
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
        return Status(Errc::IoError, "WAV rename 失败: " + path);
    }
    return Ok();
}

}  // namespace my::dsp
