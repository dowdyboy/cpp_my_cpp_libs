#include "my_cpp_libs/dsp/framing.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "my_cpp_libs/core/codec.hpp"

// =============================================================================
//  my::dsp 同步与分帧实现
//
//  线路格式（MSB-first，固定不变）：
//    sync_word(16) | length(16, payload 字节数, big-endian) | payload | crc16(16, big-endian)
//  CRC 覆盖 length 的两个字节 + payload 的全部字节，算法复用
//  my::codec::crc16_ccitt（poly 0x1021 / init 0xFFFF / refin=refout=false），
//  所以 CRC 在比特流里也是高字节先发。
//
//  FrameReader 的三条关键规则：
//    1. 只有 CRC 通过的帧才写进 frames；CRC/长度失败的帧只让 bad_frames_ 加一。
//    2. 失败后不丢缓冲：从"找到的同步字起点 + 1 比特"重新扫描。这样即使前面
//       那个"同步字"是垃圾里的假匹配，真正的下一帧（可能就藏在它的长度字段
//       后面）也不会被跳过；坏帧后面的好帧仍能解析。
//    3. 没凑齐时只保留有用的尾巴：正在等的帧从同步字开始整段保留；连同步字都
//       没找到时最多保留 sync_bits-1 个比特，避免无限缓存垃圾。
// =============================================================================

namespace my::dsp {

namespace {

constexpr std::size_t kSyncBits    = 16;
constexpr std::size_t kLengthBits  = 16;
constexpr std::size_t kCrcBits     = 16;
constexpr std::size_t kHeaderBits  = kSyncBits + kLengthBits;  // 32
constexpr std::size_t kNotFound    = static_cast<std::size_t>(-1);
/// 16 位长度字段能表达的 payload 字节数上限
constexpr std::size_t kMaxLengthField = 0xFFFFu;

/// 把 value 的低 nbits 位按 MSB-first 追加到 out（value 的 bit(nbits-1) 先出）。
void append_bits_msb(std::vector<std::uint8_t>& out, std::uint32_t value, unsigned nbits) {
    for (unsigned i = 0; i < nbits; ++i) {
        out.push_back(static_cast<std::uint8_t>((value >> (nbits - 1u - i)) & 1u));
    }
}

/// 比较 p[0..15] 与 sync_word（MSB-first）。p 里的非 0 一律当 1。
bool sync_matches(const std::uint8_t* p, std::uint16_t sync) noexcept {
    for (std::size_t i = 0; i < kSyncBits; ++i) {
        const std::uint8_t want =
            static_cast<std::uint8_t>((sync >> (kSyncBits - 1u - i)) & 1u);
        if ((p[i] != 0) != (want != 0)) return false;
    }
    return true;
}

/// 从 p 起读 16 个 MSB-first 比特（p 里的非 0 当 1）。
std::uint16_t read_u16_msb(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0;
    for (std::size_t i = 0; i < kLengthBits; ++i) {
        v = static_cast<std::uint16_t>((v << 1) | (p[i] != 0 ? 1u : 0u));
    }
    return v;
}

}  // namespace

// -----------------------------------------------------------------------------
//  同步字搜索
// -----------------------------------------------------------------------------
SyncWordResult find_sync_word(const std::vector<std::uint8_t>& bits,
                              const std::vector<std::uint8_t>& pattern,
                              std::size_t max_errors) {
    SyncWordResult result;
    if (pattern.empty() || pattern.size() > bits.size()) return result;

    const std::size_t span = pattern.size();
    for (std::size_t offset = 0; offset + span <= bits.size(); ++offset) {
        std::size_t errors = 0;
        for (std::size_t j = 0; j < span; ++j) {
            if ((bits[offset + j] != 0) != (pattern[j] != 0)) {
                if (++errors > max_errors) break;  // 超限就没必要继续数
            }
        }
        if (errors <= max_errors) {
            // 第一个够格的匹配就是"最早"的匹配；即使后面有更干净的也不换。
            result.found  = true;
            result.offset = offset;
            result.errors = errors;
            return result;
        }
    }
    return result;
}

// -----------------------------------------------------------------------------
//  差分译码（BPSK π 模糊）
// -----------------------------------------------------------------------------
std::vector<std::uint8_t> differential_decode(const std::vector<std::uint8_t>& bits,
                                              bool invert) {
    std::vector<std::uint8_t> out;
    if (bits.size() < 2) return out;  // 只有参考比特时没有可输出的东西

    out.reserve(bits.size() - 1);
    // invert 是"先对输入整体取反"：相邻两比特同时取反时 XOR 不变，所以这个参数
    // 在数学上不会改变输出 —— 差分译码本身就能消除 π 模糊，参数只是把
    // "先取反再差分"的调用方式写成显式语义，避免调用方自己再翻一遍比特。
    const auto normalize = [invert](std::uint8_t b) -> std::uint8_t {
        const bool value = (b != 0) != invert;
        return value ? static_cast<std::uint8_t>(1u) : static_cast<std::uint8_t>(0u);
    };

    std::uint8_t prev = normalize(bits[0]);
    for (std::size_t i = 1; i < bits.size(); ++i) {
        const std::uint8_t cur = normalize(bits[i]);
        out.push_back(static_cast<std::uint8_t>(cur ^ prev));
        prev = cur;
    }
    return out;
}

// -----------------------------------------------------------------------------
//  组帧
// -----------------------------------------------------------------------------
Result<std::vector<std::uint8_t>> build_frame(const std::vector<std::uint8_t>& payload,
                                              const FrameOptions& opt) {
    if (payload.size() > opt.max_payload) {
        return Status(Errc::OutOfRange, "build_frame: payload 超过 max_payload");
    }
    if (payload.size() > kMaxLengthField) {
        // 长度字段只有 16 位，再大就只能截断；宁可在入口拒绝，也不发一个
        // "长度字段回绕"的帧出去（接收端会按错误长度切，CRC 必然报错）。
        return Status(Errc::OutOfRange, "build_frame: payload 超过 16 位长度字段上限");
    }

    const std::size_t length = payload.size();
    const std::uint8_t length_bytes[2] = {
        static_cast<std::uint8_t>((length >> 8) & 0xFFu),
        static_cast<std::uint8_t>(length & 0xFFu),
    };

    // 说明：use_crc16 只影响 FrameReader 的切帧方式；组帧按 framing.hpp 的约定
    // 始终输出"含同步字/长度/CRC"的完整帧（调试模式下多出的 CRC 比特会被读取端
    // 当垃圾跳过），所以这里不看 opt.use_crc16。
    //
    // CRC 覆盖 length 的两个字节 + payload：用增量接口，省一次拼接分配。
    codec::Crc16Ccitt crc;
    crc.update(length_bytes, sizeof(length_bytes));
    if (length != 0) crc.update(payload.data(), payload.size());
    const std::uint16_t crc_value = crc.value();

    std::vector<std::uint8_t> bits;
    bits.reserve(kHeaderBits + length * 8u + kCrcBits);
    append_bits_msb(bits, opt.sync_word, 16);
    append_bits_msb(bits, static_cast<std::uint32_t>(length), 16);
    for (std::uint8_t byte : payload) append_bits_msb(bits, byte, 8);
    append_bits_msb(bits, crc_value, 16);
    return bits;
}

// -----------------------------------------------------------------------------
//  流式帧解析器
// -----------------------------------------------------------------------------
FrameReader::FrameReader(FrameOptions opt) : opt_(opt) {}

Result<FrameReader> FrameReader::create(const FrameOptions& opt) {
    // 同步字/长度/CRC 的位宽都是格式固定的，没有可校验的参数组合：
    // max_payload 只是上限（0 表示只收空 payload 帧，是合法配置），
    // 真正的越界长度在 push 里和这个上限比较，不会先按 65535 分配。
    return FrameReader(opt);
}

Status FrameReader::push(const std::uint8_t* bits, std::size_t n,
                         std::vector<std::vector<std::uint8_t>>& frames) {
    if (bits == nullptr && n > 0) {
        return Status(Errc::InvalidArgument, "FrameReader::push: bits 为空但 n > 0");
    }

    if (n > 0) {
        bits_.reserve(bits_.size() + n);
        for (std::size_t i = 0; i < n; ++i) {
            bits_.push_back(bits[i] != 0 ? static_cast<std::uint8_t>(1u)
                                         : static_cast<std::uint8_t>(0u));
        }
    }

    bool        bad_this_push = false;
    std::size_t scan          = 0;  // 本次扫描的起点（bits_ 的下标）

    for (;;) {
        const std::size_t end = bits_.size();

        // 1. 从 scan 开始找同步字（精确匹配）。
        std::size_t sync_pos = kNotFound;
        if (end >= scan + kSyncBits) {
            for (std::size_t i = scan; i + kSyncBits <= end; ++i) {
                if (sync_matches(bits_.data() + i, opt_.sync_word)) {
                    sync_pos = i;
                    break;
                }
            }
        }

        if (sync_pos == kNotFound) {
            // 没有同步字：只有最后 kSyncBits-1 个比特可能和下一次 push 拼成一个
            // 完整同步字，其余全部丢弃（否则纯噪声流会把缓存撑爆）。
            // 注意不能把扫描游标往回退：已经消费掉的帧/垃圾不能被"留尾巴"留下。
            std::size_t keep_from =
                (end > kSyncBits - 1u) ? end - (kSyncBits - 1u) : 0;
            if (keep_from < scan) keep_from = scan;
            scan = keep_from;
            break;
        }

        // 2. 长度字段还没到齐：从同步字起点整段留住，等下一次 push。
        if (end - sync_pos < kHeaderBits) {
            scan = sync_pos;
            break;
        }

        const std::uint16_t length = read_u16_msb(bits_.data() + sync_pos + kSyncBits);

        // 3. 先比 max_payload 再算帧长/分配：length=0xFFFF 而 max_payload=64 时
        //    必须立刻判坏帧，绝不能按 65535 字节预留缓冲。
        if (static_cast<std::size_t>(length) > opt_.max_payload) {
            ++bad_frames_;
            bad_this_push = true;
            scan          = sync_pos + 1;  // 假同步字也不能把后面的好帧吞掉
            continue;
        }

        const std::size_t frame_bits =
            kHeaderBits + static_cast<std::size_t>(length) * 8u +
            (opt_.use_crc16 ? kCrcBits : 0u);

        // 4. 帧体没到齐：从同步字起点留住（这里 length 已经证明 <= max_payload，
        //    所以等待中的缓存有上界：32 + 8*max_payload + 16 比特）。
        if (end - sync_pos < frame_bits) {
            scan = sync_pos;
            break;
        }

        // 5. 取出 payload（MSB-first 每 8 比特一个字节）。
        const std::uint8_t* body = bits_.data() + sync_pos + kHeaderBits;
        std::vector<std::uint8_t> payload(length);
        for (std::size_t k = 0; k < length; ++k) {
            std::uint8_t value = 0;
            for (std::size_t b = 0; b < 8; ++b) {
                value = static_cast<std::uint8_t>((value << 1) | (body[k * 8u + b] != 0 ? 1u : 0u));
            }
            payload[k] = value;
        }

        bool ok = true;
        if (opt_.use_crc16) {
            // 收到的 CRC 覆盖"比特流里的 length 两字节 + payload"，与组帧端一致
            // （长度是 big-endian，所以先喂高字节）。
            const std::uint8_t length_bytes[2] = {
                static_cast<std::uint8_t>((length >> 8) & 0xFFu),
                static_cast<std::uint8_t>(length & 0xFFu),
            };
            codec::Crc16Ccitt crc;
            crc.update(length_bytes, sizeof(length_bytes));
            if (length != 0) crc.update(payload.data(), payload.size());

            const std::uint16_t received = read_u16_msb(body + length * 8u);
            ok = (crc.value() == received);
        }

        if (!ok) {
            ++bad_frames_;
            bad_this_push = true;
            scan          = sync_pos + 1;
            continue;
        }

        frames.push_back(std::move(payload));
        scan = sync_pos + frame_bits;  // 整帧消费掉，继续找下一帧
    }

    if (scan > 0) {
        bits_.erase(bits_.begin(),
                    bits_.begin() + static_cast<std::ptrdiff_t>(scan));
    }

    if (bad_this_push) {
        return Status(Errc::ParseError,
                      "FrameReader::push: 本次跳过了坏帧（CRC 或长度非法），"
                      "通过校验的帧已放进 frames");
    }
    return Status::success();
}

std::size_t FrameReader::buffered_bits() const noexcept { return bits_.size(); }

// 累计计数（每遇到一个 CRC/长度非法帧就 ++），reset() 清零；
// 与头文件里的 `bad_frames_++` / "错误计数"一致，不是"最近一次 push"的瞬时值。
std::size_t FrameReader::bad_frames() const noexcept { return bad_frames_; }

void FrameReader::reset() noexcept {
    bits_.clear();
    bad_frames_ = 0;
}

}  // namespace my::dsp
