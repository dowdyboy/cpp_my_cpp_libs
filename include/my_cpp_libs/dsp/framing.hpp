#pragma once
// =============================================================================
//  my::dsp 同步与分帧：把"解调出来的比特"变成"带校验的帧"
//
//  典型链路：
//    demod_* -> bits -> [同步字] -> [长度] -> [payload] -> [CRC16]
//
//  这里只做比特层，不碰调制：调用方从 demod_* 拿 0/1，交给 FrameReader；
//  帧格式固定为 MSB-first：
//    sync(16 bit) | length(16 bit, payload 字节数) | payload | crc16(16 bit)
//  CRC 覆盖 length + payload（CRC-16/CCITT-FALSE，复用 core::codec）。
//
//  差分编解码用于解 BPSK 的 π 相位模糊：differential_decode(bits) 把
//  "相邻比特是否变化"还原成绝对比特（第一个比特作为参考，不输出）。
// =============================================================================

#include <cstddef>
#include <cstdint>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

/// 同步字搜索结果。
struct SyncWordResult {
    bool        found   = false;
    std::size_t offset  = 0;  ///< 同步字第一个比特在输入中的下标
    std::size_t errors  = 0;  ///< 汉明距离
};

/// 在 bits 里找 pattern（MSB-first），允许最多 max_errors 个比特不同。
/// 返回**最早**的匹配；max_errors=0 表示精确匹配。pattern 为空返回 found=false。
MYLIB_API SyncWordResult find_sync_word(const std::vector<std::uint8_t>& bits,
                                        const std::vector<std::uint8_t>& pattern,
                                        std::size_t max_errors = 0);

/// 差分译码：out[i] = bits[i] XOR bits[i-1]（首比特作参考，不输出）。
/// invert=true 时先对输入取反，用于 BPSK 的 π 模糊。
MYLIB_API std::vector<std::uint8_t> differential_decode(const std::vector<std::uint8_t>& bits,
                                                        bool invert = false);

/// 帧格式选项。sync_bits 固定为 16；length_bits 固定为 16；CRC 固定 16 位。
struct FrameOptions {
    std::uint16_t sync_word   = 0x1ACF;
    std::size_t   max_payload = 4096;  ///< 单帧 payload 上限（防止坏长度导致巨量分配）
    /// false 时只按长度切帧（调试/已知无 CRC 的旧协议）。注意 build_frame 始终写 CRC；
    /// 无 CRC 帧需要调用方自己拼 sync|length|payload。
    bool          use_crc16   = true;
};

/// 按 FrameOptions 组一帧，返回 MSB-first 的比特流（含同步字/长度/CRC）。
/// payload.size() 必须 <= max_payload（否则返回 OutOfRange）。
MYLIB_API Result<std::vector<std::uint8_t>> build_frame(const std::vector<std::uint8_t>& payload,
                                                        const FrameOptions& opt = {});

/// 流式帧解析器：push() 喂任意长度的比特，返回本次凑齐的完整 payload。
/// 内部保留未消费的比特；遇到 CRC 错误不会丢帧，而是跳过同步字继续找下一帧
/// （通过 last_error() 能区分"还没凑齐"和"校验失败"）。
class MYLIB_API FrameReader {
public:
    static Result<FrameReader> create(const FrameOptions& opt = {});

    /// 追加比特（非 0 即 1），把凑齐且 CRC 通过的 payload 追加到 frames。
    /// 返回 Ok：没有格式错误；返回 ParseError：本次至少有一帧 CRC/长度非法
    /// （frames 里仍然只放通过校验的帧）。参数非法返回 InvalidArgument。
    Status push(const std::uint8_t* bits, std::size_t n,
                std::vector<std::vector<std::uint8_t>>& frames);

    /// 当前缓存里还没消费的比特数（调试/流控用）。
    std::size_t buffered_bits() const noexcept;

    /// 累计跳过的坏帧数（CRC/长度失败；reset() 清零）。
    std::size_t bad_frames() const noexcept;

    /// 清空缓存与错误计数。
    void reset() noexcept;

private:
    explicit FrameReader(FrameOptions opt);

    FrameOptions             opt_;
    std::vector<std::uint8_t> bits_;
    std::size_t              bad_frames_ = 0;
};

}  // namespace my::dsp
