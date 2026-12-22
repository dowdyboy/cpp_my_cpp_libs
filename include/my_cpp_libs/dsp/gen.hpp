#pragma once
// =============================================================================
//  my::dsp 测试信号生成器
//
//  以前每个用例自己写 sine/fsk_signal/ask_signal；信号一多，生成器和解调器的
//  约定就各写各的（相位连不连续、幅度归一化、bit->频率映射）。
//  这里把"生成"收敛成一套公开 API，测试、示例、板上自检都复用同一份。
//
//  约定：
//    * 所有生成函数的输出幅度峰值为 amp（默认 1.0）；
//    * FSK/BPSK 相位连续（不因换符号重置相位）；
//    * bits 里非 0 即 1；
//    * add_awgn 的 snr_db 按信号功率 / 噪声功率定义。
// =============================================================================

#include <cstdint>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

/// 单音：amp * sin(2*pi*f*n/fs + phase)
MYLIB_API Samples tone(double freq_hz, double sample_rate, std::size_t n, double amp = 1.0,
                       double phase = 0.0);

/// AM：message 是归一化调制信号（[-1,1]），输出 (1 + depth*message)*cos(carrier)。
/// message 为空或 sample_rate <= 0 返回空。
MYLIB_API Samples mod_am(const Samples& message, double carrier_hz, double sample_rate,
                         double depth = 0.5);

/// FM：message 是归一化调制信号（[-1,1]），瞬时频率 = carrier + deviation*message。
MYLIB_API Samples mod_fm(const Samples& message, double carrier_hz, double sample_rate,
                         double deviation_hz);

/// ASK/OOK：bit=1 发 carrier，bit=0 静音；每符号 sps = fs/symbol_rate。
MYLIB_API Result<Samples> mod_ask(const std::vector<std::uint8_t>& bits, double sample_rate,
                                  double symbol_rate, double carrier_hz, double amp = 1.0);

/// 2-FSK：bit=1 -> mark_hz，bit=0 -> space_hz，相位连续。
MYLIB_API Result<Samples> mod_fsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                                  double symbol_rate, double mark_hz, double space_hz,
                                  double amp = 1.0);

/// BPSK 复基带：bit -> ±1，可带载波频偏 cfo_hz 与初相。
MYLIB_API Result<CSamples> mod_bpsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                                    double symbol_rate, double cfo_hz = 0.0,
                                    double phase0 = 0.0);

/// QPSK 复基带：每两个比特一个符号（Gray：00->+1+j, 01->-1+j, 11->-1-j, 10->+1-j），
/// bits 长度为奇数时最后一个比特忽略。可带 CFO。
MYLIB_API Result<CSamples> mod_qpsk(const std::vector<std::uint8_t>& bits, double sample_rate,
                                    double symbol_rate, double cfo_hz = 0.0,
                                    double phase0 = 0.0);

/// 加高斯白噪声（就地）。空输入/负 SNR 都按 0 dB 处理。
MYLIB_API void add_awgn(Samples& x, double snr_db, std::uint32_t seed = 1u);
MYLIB_API void add_awgn(CSamples& x, double snr_db, std::uint32_t seed = 1u);

/// 复基带频偏：x[n] *= exp(j*(2*pi*cfo*n/fs + phase0))
MYLIB_API CSamples apply_cfo(const CSamples& x, double cfo_hz, double sample_rate,
                             double phase0 = 0.0);

}  // namespace my::dsp
