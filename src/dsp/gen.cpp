// =============================================================================
//  my::dsp 测试信号生成器
//
//  目标不是"波形看起来像"，而是"生成侧和解调侧共享同一套约定"：
//    * 幅度峰值 = amp（默认 1.0）；
//    * FSK/BPSK/QPSK 相位连续（换符号不重置相位）；
//    * bits 非 0 即 1；
//    * add_awgn 的 snr_db = 信号平均功率 / 噪声平均功率（复噪声按 I/Q 总功率计）。
//
//  相位一律用 double 累加，样本只在最后一步转 float：长序列上直接算
//  2π·f·n/fs 在 float 里会累积明显的相位误差。
// =============================================================================

#include "my_cpp_libs/dsp/gen.hpp"

#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>
#include <random>
#include <string>

namespace my::dsp {
namespace {

constexpr double kTwoPi     = 6.28318530717958647692;
constexpr double kInvSqrt2  = 0.70710678118654752440;

bool valid_sample_rate(double sample_rate) {
    return std::isfinite(sample_rate) && sample_rate > 0.0;
}

/// 符号数 × 每符号采样数；sps 允许是小数（fs/symbol_rate 不要求整除）。
/// 返回 0 表示参数没有产生任何样本，由调用方决定返回空还是错误。
std::size_t total_samples(std::size_t symbols, double samples_per_symbol) {
    const double n = samples_per_symbol * static_cast<double>(symbols);
    if (!(n > 0.0) || !std::isfinite(n)) return 0;
    if (n > static_cast<double>(std::numeric_limits<std::size_t>::max() / 2)) return 0;
    return static_cast<std::size_t>(std::llround(n));
}

Status invalid_bits() {
    return Status(Errc::InvalidArgument, "bits 为空：没有可调制的数据");
}

Status invalid_rate() {
    return Status(Errc::InvalidArgument, "采样率/符号率必须为有限正数");
}

}  // namespace

Samples tone(double freq_hz, double sample_rate, std::size_t n, double amp, double phase) {
    if (n == 0 || !valid_sample_rate(sample_rate) || !std::isfinite(freq_hz) ||
        !std::isfinite(amp) || !std::isfinite(phase)) {
        return {};
    }
    Samples     out(n);
    const double dphi = kTwoPi * freq_hz / sample_rate;
    double       ph   = phase;
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = static_cast<float>(amp * std::sin(ph));
        ph += dphi;
    }
    return out;
}

Samples mod_am(const Samples& message, double carrier_hz, double sample_rate, double depth) {
    if (message.empty() || !valid_sample_rate(sample_rate) || !std::isfinite(carrier_hz) ||
        !std::isfinite(depth)) {
        return {};
    }
    Samples     out(message.size());
    const double dphi = kTwoPi * carrier_hz / sample_rate;
    double       ph   = 0.0;
    for (std::size_t i = 0; i < message.size(); ++i) {
        if (!std::isfinite(message[i])) return {};
        const double env = 1.0 + depth * static_cast<double>(message[i]);
        out[i]           = static_cast<float>(env * std::cos(ph));
        ph += dphi;
    }
    return out;
}

Samples mod_fm(const Samples& message, double carrier_hz, double sample_rate,
               double deviation_hz) {
    if (message.empty() || !valid_sample_rate(sample_rate) || !std::isfinite(carrier_hz) ||
        !std::isfinite(deviation_hz)) {
        return {};
    }
    Samples out(message.size());
    double  ph = 0.0;
    for (std::size_t i = 0; i < message.size(); ++i) {
        if (!std::isfinite(message[i])) return {};
        const double inst = carrier_hz + deviation_hz * static_cast<double>(message[i]);
        out[i]            = static_cast<float>(std::sin(ph));
        ph += kTwoPi * inst / sample_rate;
    }
    return out;
}

Result<Samples> mod_ask(const std::vector<std::uint8_t>& bits, double sample_rate,
                        double symbol_rate, double carrier_hz, double amp) {
    if (bits.empty()) return invalid_bits();
    if (!valid_sample_rate(sample_rate) || !valid_sample_rate(symbol_rate)) {
        return invalid_rate();
    }
    if (!std::isfinite(carrier_hz) || !std::isfinite(amp)) {
        return Status(Errc::InvalidArgument, "载波频率/幅度必须是有限值");
    }
    const double      sps = sample_rate / symbol_rate;
    if (!(sps >= 2.0)) {
        return Status(Errc::InvalidArgument,
                      "每符号采样数不足，至少 2（fs/symbol_rate=" + std::to_string(sps) + "）");
    }

    const std::size_t n = total_samples(bits.size(), sps);
    if (n == 0) return Status(Errc::InvalidArgument, "样本数溢出");

    Samples     out(n);
    const double dphi = kTwoPi * carrier_hz / sample_rate;
    double       ph   = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t k = static_cast<std::size_t>(static_cast<double>(i) / sps);
        if (k >= bits.size()) k = bits.size() - 1;
        // bit=0 时输出静音，但相位仍按载波推进：下一个 1 从连续相位开始，
        // 不会在符号边界出现人为的相位跳变。
        out[i] = (bits[k] != 0) ? static_cast<float>(amp * std::cos(ph)) : 0.0f;
        ph += dphi;
    }
    return out;
}

Result<Samples> mod_fsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                        double symbol_rate, double mark_hz, double space_hz, double amp) {
    if (bits.empty()) return invalid_bits();
    if (!valid_sample_rate(sample_rate) || !valid_sample_rate(symbol_rate)) {
        return invalid_rate();
    }
    if (!std::isfinite(mark_hz) || !std::isfinite(space_hz) || !std::isfinite(amp)) {
        return Status(Errc::InvalidArgument, "mark/space/幅度必须是有限值");
    }
    // 与 demod_fsk 的前置条件保持一致：0 < space < mark < fs/2。
    if (!(space_hz > 0.0) || !(space_hz < mark_hz) || !(mark_hz < sample_rate / 2.0)) {
        return Status(Errc::InvalidArgument,
                      "2-FSK 要求 0 < space < mark < fs/2（收到 space=" +
                          std::to_string(space_hz) + ", mark=" + std::to_string(mark_hz) +
                          ", fs=" + std::to_string(sample_rate) + "）");
    }
    const double sps = sample_rate / symbol_rate;
    if (!(sps >= 2.0)) {
        return Status(Errc::InvalidArgument,
                      "每符号采样数不足，至少 2（fs/symbol_rate=" + std::to_string(sps) + "）");
    }

    const std::size_t n = total_samples(bits.size(), sps);
    if (n == 0) return Status(Errc::InvalidArgument, "样本数溢出");

    Samples out(n);
    double  ph = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t k = static_cast<std::size_t>(static_cast<double>(i) / sps);
        if (k >= bits.size()) k = bits.size() - 1;
        const double freq = (bits[k] != 0) ? mark_hz : space_hz;
        out[i]            = static_cast<float>(amp * std::sin(ph));
        ph += kTwoPi * freq / sample_rate;
    }
    return out;
}

Result<CSamples> mod_bpsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                          double symbol_rate, double cfo_hz, double phase0) {
    if (bits.empty()) return invalid_bits();
    if (!valid_sample_rate(sample_rate) || !valid_sample_rate(symbol_rate)) {
        return invalid_rate();
    }
    if (!std::isfinite(cfo_hz) || !std::isfinite(phase0)) {
        return Status(Errc::InvalidArgument, "cfo/初相必须是有限值");
    }
    const double sps = sample_rate / symbol_rate;
    if (!(sps >= 2.0)) {
        return Status(Errc::InvalidArgument,
                      "每符号采样数不足，至少 2（fs/symbol_rate=" + std::to_string(sps) + "）");
    }

    const std::size_t n = total_samples(bits.size(), sps);
    if (n == 0) return Status(Errc::InvalidArgument, "样本数溢出");

    CSamples out(n);
    double   ph   = phase0;
    const double dphi = kTwoPi * cfo_hz / sample_rate;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t k = static_cast<std::size_t>(static_cast<double>(i) / sps);
        if (k >= bits.size()) k = bits.size() - 1;
        const double s = (bits[k] != 0) ? 1.0 : -1.0;
        out[i] = Complex(static_cast<float>(s * std::cos(ph)),
                         static_cast<float>(s * std::sin(ph)));
        ph += dphi;
    }
    return out;
}

Result<CSamples> mod_qpsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                          double symbol_rate, double cfo_hz, double phase0) {
    if (bits.empty()) return invalid_bits();
    if (bits.size() < 2) {
        return Status(Errc::InvalidArgument, "QPSK 至少需要 2 个比特（每符号 2 bit）");
    }
    if (!valid_sample_rate(sample_rate) || !valid_sample_rate(symbol_rate)) {
        return invalid_rate();
    }
    if (!std::isfinite(cfo_hz) || !std::isfinite(phase0)) {
        return Status(Errc::InvalidArgument, "cfo/初相必须是有限值");
    }
    const double sps = sample_rate / symbol_rate;
    if (!(sps >= 2.0)) {
        return Status(Errc::InvalidArgument,
                      "每符号采样数不足，至少 2（fs/symbol_rate=" + std::to_string(sps) + "）");
    }

    const std::size_t nsym = bits.size() / 2;  // 奇数个比特时忽略最后一个
    const std::size_t n    = total_samples(nsym, sps);
    if (n == 0) return Status(Errc::InvalidArgument, "样本数溢出");

    CSamples out(n);
    double   ph   = phase0;
    const double dphi = kTwoPi * cfo_hz / sample_rate;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t k = static_cast<std::size_t>(static_cast<double>(i) / sps);
        if (k >= nsym) k = nsym - 1;
        const std::uint8_t code =
            static_cast<std::uint8_t>(((bits[2 * k] != 0) ? 2u : 0u) |
                                      ((bits[2 * k + 1] != 0) ? 1u : 0u));
        // Gray 映射：00->+1+j, 01->-1+j, 11->-1-j, 10->+1-j；归一化到幅度 1。
        double re = 1.0, im = 1.0;
        switch (code) {
            case 0: re = 1.0;  im = 1.0;  break;  // 00
            case 1: re = -1.0; im = 1.0;  break;  // 01
            case 3: re = -1.0; im = -1.0; break;  // 11
            default: re = 1.0; im = -1.0; break;  // 10
        }
        re *= kInvSqrt2;
        im *= kInvSqrt2;
        out[i] = Complex(static_cast<float>(re * std::cos(ph) - im * std::sin(ph)),
                         static_cast<float>(re * std::sin(ph) + im * std::cos(ph)));
        ph += dphi;
    }
    return out;
}

void add_awgn(Samples& x, double snr_db, std::uint32_t seed) {
    if (x.empty()) return;
    if (std::isnan(snr_db) || snr_db < 0.0) snr_db = 0.0;  // 头文件约定：负 SNR 按 0 dB

    double power = 0.0;
    for (float v : x) {
        if (!std::isfinite(v)) return;
        power += static_cast<double>(v) * static_cast<double>(v);
    }
    power /= static_cast<double>(x.size());
    if (!(power > 0.0) || !std::isfinite(power)) return;  // 静音信号没有可定义的 SNR

    const double snr_lin = std::pow(10.0, snr_db / 10.0);
    if (!std::isfinite(snr_lin)) return;  // +inf dB：不添加噪声
    const double sigma = std::sqrt(power / snr_lin);
    if (!(sigma > 0.0) || !std::isfinite(sigma)) return;

    std::mt19937                     rng(seed);
    std::normal_distribution<double> dist(0.0, sigma);
    for (auto& v : x) {
        v = static_cast<float>(static_cast<double>(v) + dist(rng));
    }
}

void add_awgn(CSamples& x, double snr_db, std::uint32_t seed) {
    if (x.empty()) return;
    if (std::isnan(snr_db) || snr_db < 0.0) snr_db = 0.0;

    double power = 0.0;
    for (const Complex& c : x) {
        if (!std::isfinite(c.real()) || !std::isfinite(c.imag())) return;
        power += std::norm(c);
    }
    power /= static_cast<double>(x.size());
    if (!(power > 0.0) || !std::isfinite(power)) return;

    const double snr_lin = std::pow(10.0, snr_db / 10.0);
    if (!std::isfinite(snr_lin)) return;
    // snr_db 定义的是**总**噪声功率（I²+Q²），所以每个分量的标准差是 σ/√2。
    const double sigma = std::sqrt(power / snr_lin / 2.0);
    if (!(sigma > 0.0) || !std::isfinite(sigma)) return;

    std::mt19937                     rng(seed);
    std::normal_distribution<double> dist(0.0, sigma);
    for (auto& c : x) {
        // 分两行取值，保证 I/Q 的抽取顺序在不同编译器上一致（可复现）。
        const double re = dist(rng);
        const double im = dist(rng);
        c = Complex(static_cast<float>(static_cast<double>(c.real()) + re),
                    static_cast<float>(static_cast<double>(c.imag()) + im));
    }
}

CSamples apply_cfo(const CSamples& x, double cfo_hz, double sample_rate, double phase0) {
    if (x.empty()) return {};
    if (!valid_sample_rate(sample_rate) || !std::isfinite(cfo_hz) || !std::isfinite(phase0)) {
        return {};
    }
    CSamples     out(x.size());
    const double dphi = kTwoPi * cfo_hz / sample_rate;
    double       ph   = phase0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        out[i] = x[i] * Complex(static_cast<float>(std::cos(ph)),
                                static_cast<float>(std::sin(ph)));
        ph += dphi;
    }
    return out;
}

}  // namespace my::dsp
