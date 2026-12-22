#pragma once
// =============================================================================
//  my::dsp 滤波器设计：按指标设计，而不是只给"截止频率 + 抽头数"
//
//  * fir_design()：Kaiser 窗法。给通带/阻带边缘与衰减，自动估阶数、选 beta；
//  * biquad_cascade()：Butterworth / Chebyshev-I / Chebyshev-II 双二阶级联
//    （低通/高通，阶数 1~8）。系数用双精度设计、float 存储，并复核稳定性。
//
//  与现有 fir_lowpass()/biquad_design() 的关系：
//    - 它们是"单级、固定窗、给定抽头数"的轻量接口，保留；
//    - 这里是对"按指标设计"的补充，适合需要 60/80 dB 阻带或 4 阶以上 IIR 的场合。
// =============================================================================

#include <cstddef>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

/// Kaiser 窗（beta 越大主瓣越宽、旁瓣越低；beta=8 约 -80 dB）
MYLIB_API std::vector<float> make_kaiser_window(std::size_t n, double beta);

/// FIR 指标。通带边缘 < 阻带边缘，二者都在 (0, fs/2)。
struct FirSpec {
    double      pass_hz        = 0.0;   ///< 通带边缘（该频率以内纹波 <= ripple_db）
    double      stop_hz        = 0.0;   ///< 阻带边缘（该频率以外衰减 >= attenuation_db）
    double      sample_rate    = 0.0;
    double      attenuation_db = 60.0;  ///< 阻带衰减（dB）
    double      ripple_db      = 0.1;   ///< 通带纹波（dB，Kaiser 近似用）
    std::size_t max_taps       = 8191;  ///< 抽头数上限（0 表示不设上限）
};

/// 按指标设计线性相位低通 FIR（Kaiser 窗法）。
/// attenuation_db 必须在 (0, 180]，ripple_db 在 (0, 3)。
MYLIB_API Result<Fir> fir_design(const FirSpec& spec);

enum class IirType { Butterworth, Chebyshev1, Chebyshev2 };
enum class IirBand { Lowpass, Highpass };

/// IIR 指标。order 是滤波器阶数（1~8，内部会变成 ceil(order/2) 级双二阶）。
struct IirSpec {
    IirType     type        = IirType::Butterworth;
    IirBand     band        = IirBand::Lowpass;
    double      freq_hz     = 0.0;  ///< 低通/高通的截止频率
    double      sample_rate = 0.0;
    std::size_t order       = 4;    ///< 1~8
    double      ripple_db   = 1.0;  ///< Chebyshev-I 通带纹波（dB）
    double      stop_db     = 40.0; ///< Chebyshev-II 阻带衰减（dB）
};

/// 设计双二阶级联。返回的每个 Biquad 都是稳定的（极点严格在单位圆内）。
/// 可直接交给 BiquadFilter::create() 做流式处理。
MYLIB_API Result<std::vector<Biquad>> biquad_cascade(const IirSpec& spec);

}  // namespace my::dsp
