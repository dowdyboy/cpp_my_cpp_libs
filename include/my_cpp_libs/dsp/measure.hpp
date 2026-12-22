#pragma once
// =============================================================================
//  my::dsp 测量：把"看起来对"变成"有数字可比较"
//
//  这些函数都不改变输入，只做统计。单位约定：
//    * 功率/RMS 全是线性幅度域，输入样本按满幅 1.0 计；
//    * dB 一律 20*log10(幅度) 或 10*log10(功率)，与 dsp::Spectrum 的 dBFS 一致；
//    * 频率全部 Hz，采样率显式传入。
// =============================================================================

#include <cstddef>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

/// 均方根（空输入返回 0）
MYLIB_API double rms(const Samples& x);

/// 峰值因数 = max|x| / rms（rms=0 时返回 0）
MYLIB_API double crest_factor(const Samples& x);

/// 误差向量幅度（%）：||rx-ref|| / ||ref|| * 100。两段长度不等时取 min。
/// 相位/幅度都计入；ref 能量为 0 时返回 0。
MYLIB_API double evm_percent(const CSamples& rx, const CSamples& ref);

/// 用 M2M4 矩估计复基带 SNR（dB）。适用于 PSK/QAM 这类恒包络或近恒包络信号；
/// 纯噪声返回 0，样本太少返回 0。
MYLIB_API double snr_estimate_db(const CSamples& x);

/// 载波频偏估计（Hz）：相邻符号相位差的平均。x 应是复基带，
/// 返回值在 (-fs/2, fs/2]；样本太少返回 0。
MYLIB_API double frequency_offset_hz(const CSamples& x, double sample_rate);

/// 占用带宽（Hz）：从最强 bin 往两边扩展到累计功率达到 fraction（默认 0.99）。
/// Spectrum 的 freq_hz 必须是升序单边谱；空谱返回 0。
MYLIB_API double occupied_bandwidth_hz(const Spectrum& s, double fraction = 0.99);

/// 总谐波失真（dB）：fundamental_hz 的 2~5 次谐波功率 / 基波功率。
/// 用矩形窗 DFT 在给定频点直接算（不是 FFT 峰值），fs 必须 > 2*5*fundamental。
MYLIB_API double thd_db(const Samples& x, double sample_rate, double fundamental_hz);

/// SINAD（dB）：基波功率 /（其余所有 bin 的功率 + 噪声）。
/// 与 thd_db 使用同一套频点计算；没有信号时返回 0。
MYLIB_API double sinad_db(const Samples& x, double sample_rate, double fundamental_hz);

}  // namespace my::dsp
