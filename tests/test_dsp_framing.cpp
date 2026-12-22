// =============================================================================
//  my::dsp 同步与分帧单元测试（framing.cpp）
//
//  覆盖：
//    * build_frame <-> FrameReader 环回（0/1/100/4096 字节，逐字节比对）
//    * 比特级切分 push（1/3/7/13 比特一块）与 buffered_bits()
//    * CRC 损坏后的坏帧恢复（后面的好帧仍能解析）
//    * 前导垃圾 / 帧间垃圾的同步字搜索
//    * length 超 max_payload 立即判坏（不按 65535 字节等待/分配）
//    * find_sync_word 精确 / 容错 / 最早匹配 / 空 pattern
//    * differential_decode（含 invert 的 π 模糊）
//    * use_crc16=false 的按长度切帧
//    * 非法参数（payload 超长、空 pattern、空指针）
//
//  测试全用合成比特流，随机部分固定 seed，结果确定、总耗时远小于 1 s。
// =============================================================================

#include "my_cpp_libs/dsp/framing.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "my_cpp_libs/core/codec.hpp"
#include "test_framework.hpp"

MYTEST_SUITE("dsp_framing");

namespace {

using my::dsp::FrameOptions;
using my::dsp::FrameReader;

constexpr std::uint16_t kSync = 0x1ACF;

/// 确定性 payload：相邻字节按固定步长变化（大 payload 也只需一次线性填充）。
std::vector<std::uint8_t> payload_bytes(std::size_t n, unsigned seed) {
    std::vector<std::uint8_t> payload(n);
    for (std::size_t i = 0; i < n; ++i) {
        payload[i] = static_cast<std::uint8_t>((i * 37u + seed * 11u + 7u) & 0xFFu);
    }
    return payload;
}

/// 把 ASCII 文本当字节序列用（坏帧恢复用例里最不容易撞上同步字）。
std::vector<std::uint8_t> bytes_of(const char* text) {
    std::vector<std::uint8_t> out;
    for (const char* p = text; *p != '\0'; ++p) {
        out.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(*p)));
    }
    return out;
}

void append(std::vector<std::uint8_t>& dst, const std::vector<std::uint8_t>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

/// 16 位值 -> MSB-first 比特
std::vector<std::uint8_t> u16_bits(std::uint16_t value) {
    std::vector<std::uint8_t> out;
    out.reserve(16);
    for (int i = 15; i >= 0; --i) {
        out.push_back(static_cast<std::uint8_t>((value >> i) & 1u));
    }
    return out;
}

/// 1 字节 -> MSB-first 比特
std::vector<std::uint8_t> byte_bits(std::uint8_t value) {
    std::vector<std::uint8_t> out;
    out.reserve(8);
    for (int i = 7; i >= 0; --i) {
        out.push_back(static_cast<std::uint8_t>((value >> i) & 1u));
    }
    return out;
}

/// 手工构造"没有 CRC 的帧"：sync | length | payload（对应 use_crc16=false 的线路格式）。
/// build_frame 的返回值按 framing.hpp 的约定始终含 CRC，所以这里单独拼比特。
std::vector<std::uint8_t> raw_frame_without_crc(const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> bits = u16_bits(kSync);
    append(bits, u16_bits(static_cast<std::uint16_t>(payload.size())));
    for (std::uint8_t byte : payload) append(bits, byte_bits(byte));
    return bits;
}

std::vector<std::uint8_t> garbage_bits(std::size_t n, std::uint32_t seed) {
    std::mt19937              rng(seed);
    std::bernoulli_distribution coin(0.5);
    std::vector<std::uint8_t> bits(n);
    for (auto& bit : bits) {
        bit = coin(rng) ? static_cast<std::uint8_t>(1u) : static_cast<std::uint8_t>(0u);
    }
    return bits;
}

/// 测试里的组帧只走公开 API；失败直接 abort（在 helper 里用 CHECK 只会 return，
/// 后面的用例代码会继续跑，反而误事）。
std::vector<std::uint8_t> build_or_die(const std::vector<std::uint8_t>& payload,
                                       const FrameOptions& opt = FrameOptions{}) {
    auto built = my::dsp::build_frame(payload, opt);
    if (!built) {
        std::printf("build_frame 失败: %s\n", built.status().to_string().c_str());
        std::abort();
    }
    return built.value();
}

FrameReader reader_or_die(const FrameOptions& opt = FrameOptions{}) {
    auto created = FrameReader::create(opt);
    if (!created) {
        std::printf("FrameReader::create 失败: %s\n", created.status().to_string().c_str());
        std::abort();
    }
    return created.value();
}

}  // namespace

// -----------------------------------------------------------------------------
//  1. 环回：0 / 1 / 100 / 4096 字节 payload 逐字节一致
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_roundtrip_sizes) {
    const std::size_t sizes[] = {0, 1, 100, 4096};
    for (std::size_t n : sizes) {
        const auto payload = payload_bytes(n, static_cast<unsigned>(n + 1));
        const auto bits    = build_or_die(payload);

        // sync(16) + length(16) + payload + crc(16)
        CHECK_EQ(bits.size(), 48u + n * 8u);
        for (std::uint8_t bit : bits) CHECK(bit == 0 || bit == 1);

        auto reader = reader_or_die();
        std::vector<std::vector<std::uint8_t>> frames;
        CHECK_OK(reader.push(bits.data(), bits.size(), frames));
        CHECK_EQ(frames.size(), std::size_t{1});
        CHECK(frames[0] == payload);
        CHECK_EQ(reader.bad_frames(), std::size_t{0});
        CHECK_EQ(reader.buffered_bits(), std::size_t{0});
    }
}

// -----------------------------------------------------------------------------
//  1b. 线路格式逐比特核对：sync | length(BE) | payload(MSB-first) | crc16(BE)，
//      CRC 独立用 core::codec 再算一遍（防止组帧/解析共用同一个错误实现自洽通过）
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_wire_format) {
    const std::vector<std::uint8_t> payload = {0x01, 0xA5, 0xFF};
    const auto bits = build_or_die(payload);
    CHECK_EQ(bits.size(), 48u + payload.size() * 8u);

    const auto sync_bits = u16_bits(kSync);
    CHECK(std::equal(sync_bits.begin(), sync_bits.end(), bits.begin()));

    const auto length_bits = u16_bits(static_cast<std::uint16_t>(payload.size()));
    CHECK(std::equal(length_bits.begin(), length_bits.end(), bits.begin() + 16));

    for (std::size_t i = 0; i < payload.size(); ++i) {
        const auto one_byte = byte_bits(payload[i]);
        CHECK(std::equal(one_byte.begin(), one_byte.end(),
                         bits.begin() + 32 + static_cast<std::ptrdiff_t>(i * 8)));
    }

    // CRC 覆盖 length 的两个字节（big-endian 顺序）+ payload 全部字节
    const std::uint8_t covered[5] = {0x00, 0x03, 0x01, 0xA5, 0xFF};
    const std::uint16_t crc       = my::codec::crc16_ccitt(covered, sizeof(covered));
    const auto          crc_bits  = u16_bits(crc);
    CHECK(std::equal(crc_bits.begin(), crc_bits.end(), bits.end() - 16));
}

// -----------------------------------------------------------------------------
//  2. 比特级切分：1/3/7/13 比特一块 push，结果与整帧 push 一致
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_bit_chunked_push) {
    const auto payload = payload_bytes(16, 3);
    const auto bits    = build_or_die(payload);

    const std::size_t chunks[] = {1, 3, 7, 13};
    for (std::size_t chunk : chunks) {
        auto reader = reader_or_die();
        std::vector<std::vector<std::uint8_t>> frames;

        std::size_t pushed = 0;
        bool        all_ok = true;
        while (pushed < bits.size()) {
            const std::size_t take = std::min(chunk, bits.size() - pushed);
            const auto        st   = reader.push(bits.data() + pushed, take, frames);
            if (!st) {
                all_ok = false;
                break;
            }
            pushed += take;
            if (pushed < bits.size()) {
                // 还没有凑齐完整帧：缓存里就是已推入的全部比特（同步字在 0 处）
                CHECK_EQ(reader.buffered_bits(), pushed);
            }
        }

        CHECK(all_ok);
        CHECK_EQ(frames.size(), std::size_t{1});
        CHECK(frames[0] == payload);
        CHECK_EQ(reader.buffered_bits(), std::size_t{0});
        CHECK_EQ(reader.bad_frames(), std::size_t{0});
    }

    // push(nullptr, 0) 是合法 no-op
    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;
    CHECK_OK(reader.push(nullptr, 0, frames));
    CHECK(frames.empty());
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});
}

// -----------------------------------------------------------------------------
//  3. CRC 损坏：翻 payload 一个比特 -> 坏帧计数 +1、本次 push 返回 ParseError、
//     紧跟着的好帧仍然解析出来
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_crc_corruption_recovers) {
    const auto bad_payload  = bytes_of("framing-crc-test");  // 16 字节
    const auto good_payload = bytes_of("after-bad-frame!");  // 16 字节

    auto bad_bits = build_or_die(bad_payload);
    CHECK(bad_bits.size() > 40u);
    bad_bits[32 + 5] ^= 1u;  // 翻 payload 第 5 个比特（length 字段不动，CRC 必然失配）

    const auto good_bits = build_or_die(good_payload);

    auto stream = bad_bits;
    append(stream, good_bits);

    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;
    const auto st = reader.push(stream.data(), stream.size(), frames);

    CHECK(!st);
    CHECK_EQ(st.code(), my::Errc::ParseError);
    CHECK_EQ(frames.size(), std::size_t{1});  // 坏帧被丢，好帧进 frames
    CHECK(frames[0] == good_payload);
    CHECK_EQ(reader.bad_frames(), std::size_t{1});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // 只推坏帧：没有 payload 进 frames，坏帧计数照样增加
    auto reader2 = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK(!reader2.push(bad_bits.data(), bad_bits.size(), frames2));
    CHECK(frames2.empty());
    CHECK_EQ(reader2.bad_frames(), std::size_t{1});
}

// -----------------------------------------------------------------------------
//  4. 前面加随机垃圾比特：跳过垃圾找到同步字
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_skips_garbage_prefix) {
    const auto payload = payload_bytes(12, 21);
    const auto frame   = build_or_die(payload);
    const auto sync    = u16_bits(kSync);

    auto garbage = garbage_bits(33, 99);
    // 构造前提：垃圾里不能整段出现同步字（否则这个用例就不是"跳过垃圾"了）
    CHECK(!my::dsp::find_sync_word(garbage, sync).found);

    auto stream = garbage;
    append(stream, frame);

    // 分两次 push：第一次只有垃圾（只保留 15 比特可能的同步字前缀），第二次是完整帧
    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;
    CHECK_OK(reader.push(garbage.data(), garbage.size(), frames));
    CHECK(frames.empty());
    CHECK_EQ(reader.buffered_bits(), std::size_t{15});
    CHECK_OK(reader.push(frame.data(), frame.size(), frames));
    CHECK_EQ(frames.size(), std::size_t{1});
    CHECK(frames[0] == payload);
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // 一次 push 全部：同样能跳过垃圾
    auto reader2 = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK_OK(reader2.push(stream.data(), stream.size(), frames2));
    CHECK_EQ(frames2.size(), std::size_t{1});
    CHECK(frames2[0] == payload);
    CHECK_EQ(reader2.bad_frames(), std::size_t{0});
    CHECK_EQ(reader2.buffered_bits(), std::size_t{0});
}

// -----------------------------------------------------------------------------
//  5. 两个连续帧 + 中间夹垃圾
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_two_frames_with_gap) {
    const auto p1 = payload_bytes(5, 41);
    const auto p2 = payload_bytes(9, 43);
    const auto f1 = build_or_die(p1);
    const auto f2 = build_or_die(p2);

    auto gap = garbage_bits(19, 1234);
    CHECK(!my::dsp::find_sync_word(gap, u16_bits(kSync)).found);

    auto stream = f1;
    append(stream, gap);
    append(stream, f2);

    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;
    CHECK_OK(reader.push(stream.data(), stream.size(), frames));
    CHECK_EQ(frames.size(), std::size_t{2});
    CHECK(frames[0] == p1);
    CHECK(frames[1] == p2);
    CHECK_EQ(reader.bad_frames(), std::size_t{0});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // 再补一段纯垃圾：Ok（垃圾不是坏帧），只留 15 比特尾巴
    auto tail = garbage_bits(23, 4321);
    CHECK(!my::dsp::find_sync_word(tail, u16_bits(kSync)).found);
    CHECK_OK(reader.push(tail.data(), tail.size(), frames));
    CHECK_EQ(frames.size(), std::size_t{2});
    CHECK_EQ(reader.bad_frames(), std::size_t{0});
    CHECK_EQ(reader.buffered_bits(), std::size_t{15});
}

// -----------------------------------------------------------------------------
//  6. length 超 max_payload：看到长度就判坏（不 OOM、不傻等），后续好帧照收
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_length_over_max_payload) {
    FrameOptions opt;
    opt.max_payload = 64;
    const auto sync = u16_bits(kSync);

    // length=0xFFFF，但只给了长度字段。必须先和 max_payload 比较再决定是否等待，
    // 否则会按 65535 字节去凑比特/分配内存。
    auto header = sync;
    append(header, u16_bits(0xFFFF));

    auto reader = reader_or_die(opt);
    std::vector<std::vector<std::uint8_t>> frames;
    const auto st = reader.push(header.data(), header.size(), frames);
    CHECK(!st);
    CHECK_EQ(st.code(), my::Errc::ParseError);
    CHECK(frames.empty());
    CHECK_EQ(reader.bad_frames(), std::size_t{1});
    CHECK_EQ(reader.buffered_bits(), std::size_t{15});  // 只留可能的同步字前缀

    // 坏帧之后的好帧仍要能解析（前面残留的 15 个比特只是垃圾前缀）
    const auto payload = payload_bytes(8, 51);
    const auto frame   = build_or_die(payload, opt);
    CHECK_OK(reader.push(frame.data(), frame.size(), frames));
    CHECK_EQ(frames.size(), std::size_t{1});
    CHECK(frames[0] == payload);
    CHECK_EQ(reader.bad_frames(), std::size_t{1});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // 另一种形态：length=100 (>64) 的坏头后面直接跟一个完整好帧，一次 push
    auto stream = sync;
    append(stream, u16_bits(100));
    append(stream, frame);

    auto reader2 = reader_or_die(opt);
    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK(!reader2.push(stream.data(), stream.size(), frames2));
    CHECK_EQ(frames2.size(), std::size_t{1});
    CHECK(frames2[0] == payload);
    CHECK_EQ(reader2.bad_frames(), std::size_t{1});
    CHECK_EQ(reader2.buffered_bits(), std::size_t{0});
}

// -----------------------------------------------------------------------------
//  7. find_sync_word：精确 / 允许 1 个错误 / 找不到 / 最早匹配 / 空 pattern
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_find_sync_word) {
    const auto sync = u16_bits(kSync);  // 0x1ACF -> 0001101011001111

    std::vector<std::uint8_t> bits = {1, 1, 0, 0, 1};  // 5 比特垃圾前缀
    append(bits, sync);
    append(bits, {0, 1, 0, 1});

    const auto exact = my::dsp::find_sync_word(bits, sync);
    CHECK(exact.found);
    CHECK_EQ(exact.offset, std::size_t{5});
    CHECK_EQ(exact.errors, std::size_t{0});

    // 1 个比特损坏：默认精确匹配找不到；max_errors=1 能定位且报 errors=1
    auto damaged = bits;
    damaged[5 + 2] ^= 1u;
    CHECK(!my::dsp::find_sync_word(damaged, sync).found);
    const auto one_error = my::dsp::find_sync_word(damaged, sync, 1);
    CHECK(one_error.found);
    CHECK_EQ(one_error.offset, std::size_t{5});
    CHECK_EQ(one_error.errors, std::size_t{1});

    // 最早匹配优先：先出现的 1 错误匹配比后面完全正确的匹配更早返回
    auto bad_sync = sync;
    bad_sync[7] ^= 1u;
    std::vector<std::uint8_t> two = {0, 1, 1};
    append(two, bad_sync);
    append(two, {1, 0, 1, 1, 0});
    append(two, sync);

    const auto earliest = my::dsp::find_sync_word(two, sync, 1);
    CHECK(earliest.found);
    CHECK_EQ(earliest.offset, std::size_t{3});
    CHECK_EQ(earliest.errors, std::size_t{1});

    const auto later_exact = my::dsp::find_sync_word(two, sync);  // max_errors=0
    CHECK(later_exact.found);
    CHECK_EQ(later_exact.offset, std::size_t{3 + 16 + 5});
    CHECK_EQ(later_exact.errors, std::size_t{0});

    // 空 pattern / pattern 比输入长
    CHECK(!my::dsp::find_sync_word(bits, {}).found);
    CHECK(!my::dsp::find_sync_word(std::vector<std::uint8_t>{1, 0, 1, 1, 1}, sync).found);

    // 全错（16 个比特都不同）：15 个容错还不够，16 个才够
    std::vector<std::uint8_t> inverted = sync;
    for (std::uint8_t& bit : inverted) bit = static_cast<std::uint8_t>(bit ^ 1u);
    CHECK(!my::dsp::find_sync_word(inverted, sync).found);
    CHECK(!my::dsp::find_sync_word(inverted, sync, 15).found);
    const auto all_wrong = my::dsp::find_sync_word(inverted, sync, 16);
    CHECK(all_wrong.found);
    CHECK_EQ(all_wrong.offset, std::size_t{0});
    CHECK_EQ(all_wrong.errors, std::size_t{16});

    // 非 0 一律按 1 处理
    std::vector<std::uint8_t> noisy = sync;
    for (std::uint8_t& bit : noisy) {
        bit = bit != 0 ? static_cast<std::uint8_t>(0x7F) : static_cast<std::uint8_t>(0);
    }
    const auto normalized = my::dsp::find_sync_word(noisy, sync);
    CHECK(normalized.found);
    CHECK_EQ(normalized.offset, std::size_t{0});
    CHECK_EQ(normalized.errors, std::size_t{0});
}

// -----------------------------------------------------------------------------
//  8. differential_decode：已知序列 + invert（BPSK π 模糊）+ 空输入
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_differential_decode) {
    const std::vector<std::uint8_t> raw    = {1, 0, 1, 1, 0, 0, 1};
    const std::vector<std::uint8_t> expect = {1, 1, 0, 1, 0, 1};

    CHECK(my::dsp::differential_decode(raw) == expect);

    // π 模糊：输入整体取反，差分结果不变（(¬a)⊕(¬b) == a⊕b）
    std::vector<std::uint8_t> inverted = raw;
    for (std::uint8_t& bit : inverted) bit = static_cast<std::uint8_t>(bit ^ 1u);
    CHECK(my::dsp::differential_decode(inverted, true) == expect);
    CHECK(my::dsp::differential_decode(raw, true) == expect);  // 与不取反结果相同

    // 非 0 值按 1 处理
    const std::vector<std::uint8_t> soft  = {7, 0, 3};
    const std::vector<std::uint8_t> want2 = {1, 1};
    CHECK(my::dsp::differential_decode(soft) == want2);

    // 空输入 / 只有参考比特 -> 空输出
    CHECK(my::dsp::differential_decode(std::vector<std::uint8_t>{}).empty());
    CHECK(my::dsp::differential_decode(std::vector<std::uint8_t>{1}).empty());
    CHECK(my::dsp::differential_decode(std::vector<std::uint8_t>{1}, true).empty());
}

// -----------------------------------------------------------------------------
//  9. use_crc16=false：只按长度切帧；build_frame 的返回值仍始终含 CRC
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_use_crc16_false) {
    FrameOptions opt;
    opt.max_payload = 64;
    opt.use_crc16   = false;

    const auto p1 = payload_bytes(3, 61);
    const auto p2 = payload_bytes(7, 63);

    // 手拼的无 CRC 帧：sync | length | payload
    auto stream = raw_frame_without_crc(p1);
    append(stream, raw_frame_without_crc(p2));

    auto reader = reader_or_die(opt);
    std::vector<std::vector<std::uint8_t>> frames;
    CHECK_OK(reader.push(stream.data(), stream.size(), frames));
    CHECK_EQ(frames.size(), std::size_t{2});
    CHECK(frames[0] == p1);
    CHECK(frames[1] == p2);
    CHECK_EQ(reader.bad_frames(), std::size_t{0});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // build_frame 的约定是"返回值含同步字/长度/CRC"（framing.hpp），
    // use_crc16=false 只改变 FrameReader 的切帧方式，不改变组帧输出。
    const auto built = build_or_die(p2, opt);
    CHECK_EQ(built.size(), 48u + p2.size() * 8u);

    // 用不校验 CRC 的 reader 读"含 CRC"的帧：每帧末尾 16 个 CRC 比特当垃圾跳过。
    auto built_stream = build_or_die(p1, opt);
    append(built_stream, built);

    auto reader2 = reader_or_die(opt);
    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK_OK(reader2.push(built_stream.data(), built_stream.size(), frames2));
    CHECK_EQ(frames2.size(), std::size_t{2});
    CHECK(frames2[0] == p1);
    CHECK(frames2[1] == p2);
    CHECK_EQ(reader2.bad_frames(), std::size_t{0});
    // 最后 16 个 CRC 比特按"可能的同步字前缀"留下 15 个
    CHECK_EQ(reader2.buffered_bits(), std::size_t{15});
}

// -----------------------------------------------------------------------------
//  10. 非法参数：payload 超长、空 pattern、空指针、max_payload=0 边界
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_invalid_arguments) {
    // payload 超过 max_payload
    FrameOptions small;
    small.max_payload = 3;
    const auto too_long = my::dsp::build_frame(payload_bytes(4, 71), small);
    CHECK(!too_long);
    CHECK_EQ(too_long.status().code(), my::Errc::OutOfRange);

    // 默认 max_payload=4096：4096 可以，4097 不行
    const auto at_limit = my::dsp::build_frame(payload_bytes(4096, 75));
    CHECK_RESULT(at_limit);
    CHECK_EQ(at_limit.value().size(), 48u + 4096u * 8u);

    const auto over_default = my::dsp::build_frame(payload_bytes(4097, 73));
    CHECK(!over_default);
    CHECK_EQ(over_default.status().code(), my::Errc::OutOfRange);

    // 16 位长度字段放不下：即使 max_payload 足够大也必须拒绝（否则长度字段回绕）
    FrameOptions huge;
    huge.max_payload = 100000;
    const auto over_field = my::dsp::build_frame(payload_bytes(70000, 77), huge);
    CHECK(!over_field);
    CHECK_EQ(over_field.status().code(), my::Errc::OutOfRange);

    // find_sync_word：空 pattern / 输入比 pattern 短
    const auto sync = u16_bits(kSync);
    CHECK(!my::dsp::find_sync_word(sync, {}).found);
    CHECK(!my::dsp::find_sync_word(std::vector<std::uint8_t>{1, 0, 1}, sync).found);

    // push 空指针：n>0 是 InvalidArgument，n==0 是合法 no-op
    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;
    const auto null_status = reader.push(nullptr, 4, frames);
    CHECK(!null_status);
    CHECK_EQ(null_status.code(), my::Errc::InvalidArgument);
    CHECK_OK(reader.push(nullptr, 0, frames));
    CHECK(frames.empty());
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // max_payload=0：只允许空 payload 帧
    FrameOptions zero;
    zero.max_payload = 0;
    const std::vector<std::uint8_t> empty_payload;
    const auto empty_frame = build_or_die(empty_payload, zero);

    auto reader2 = reader_or_die(zero);
    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK_OK(reader2.push(empty_frame.data(), empty_frame.size(), frames2));
    CHECK_EQ(frames2.size(), std::size_t{1});
    CHECK(frames2[0].empty());
    CHECK_EQ(reader2.bad_frames(), std::size_t{0});
    CHECK_EQ(reader2.buffered_bits(), std::size_t{0});

    const auto nonempty = my::dsp::build_frame(payload_bytes(1, 79), zero);
    CHECK(!nonempty);
    CHECK_EQ(nonempty.status().code(), my::Errc::OutOfRange);
}

// -----------------------------------------------------------------------------
//  11. buffered_bits / reset：分块推入残留、坏帧累计、reset 清零
// -----------------------------------------------------------------------------
MYTEST_CASE(dsp_framing_buffered_bits_and_reset) {
    const auto payload = bytes_of("buffered-bits");
    const auto frame   = build_or_die(payload);

    auto reader = reader_or_die();
    std::vector<std::vector<std::uint8_t>> frames;

    // 只推前半段：Ok（还没凑齐），缓存里就是已推入的比特
    const std::size_t half = frame.size() / 2;
    CHECK_OK(reader.push(frame.data(), half, frames));
    CHECK(frames.empty());
    CHECK_EQ(reader.buffered_bits(), half);
    CHECK_EQ(reader.bad_frames(), std::size_t{0});

    // 补完后半段：帧通过，缓存清空
    CHECK_OK(reader.push(frame.data() + half, frame.size() - half, frames));
    CHECK_EQ(frames.size(), std::size_t{1});
    CHECK(frames[0] == payload);
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // 坏帧（翻 CRC 最后一个比特）让 bad_frames 累加；后续好帧不会把它清零
    auto bad = frame;
    bad.back() ^= 1u;
    const auto good = build_or_die(payload);

    auto stream = bad;
    append(stream, good);

    const auto st = reader.push(stream.data(), stream.size(), frames);
    CHECK(!st);
    CHECK_EQ(st.code(), my::Errc::ParseError);
    CHECK_EQ(frames.size(), std::size_t{2});  // 新加的一帧
    CHECK_EQ(reader.bad_frames(), std::size_t{1});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});

    // reset() 清空缓存与错误计数
    reader.reset();
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});
    CHECK_EQ(reader.bad_frames(), std::size_t{0});

    std::vector<std::vector<std::uint8_t>> frames2;
    CHECK_OK(reader.push(good.data(), good.size(), frames2));
    CHECK_EQ(frames2.size(), std::size_t{1});
    CHECK(frames2[0] == payload);
    CHECK_EQ(reader.bad_frames(), std::size_t{0});
    CHECK_EQ(reader.buffered_bits(), std::size_t{0});
}
