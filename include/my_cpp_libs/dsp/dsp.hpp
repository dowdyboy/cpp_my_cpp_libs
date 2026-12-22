#pragma once
// =============================================================================
//  my::dsp —— 信号处理：频谱、滤波、检测、识别、解调
//
//  定位：把"拿到一段采样 -> 看清里面有什么 -> 认出来是什么 -> 把信息解出来"
//  这条链做成和别的组件一样的东西：Status/Result、无异常、板端可编。
//
//  底层用 pocketfft（BSD-3，单头文件，FFT 的参考实现之一，NumPy/SciPy 同源），
//  其余（滤波器、检测、特征、解调）是本库自己的实现 —— 都是"公式固定、
//  对错可测"的东西，用合成信号逐条验证过（见 tests/test_dsp.cpp）。
//
//  设计约定：
//    * 采样率一律用 Hz 显式传入，不搞全局状态；
//    * 接口用 float，复基带用 std::complex<float>；内部累加/相位/频率用 double，
//      避免长 FFT 与大量样本累加时的精度损失；
//    * **不假设有模数转换板**：API 只吃数组，接 ADC / 文件 / 网口由调用方决定；
//    * 解调仍是"批处理"的：一次给一段；滤波/混频/抽取/AGC 已提供流式类（见 stream.hpp）；
//    * **输入必须全部有限**：NaN/Inf 会污染 FFT/滤波器状态，并让分类器给出自信的错误结论。
//      welch/analyze/demod_* 违规时返回 Errc::InvalidArgument（消息带第一个非法样本下标）；
//      detect_bursts 返回裸 vector，没有 Status 通道，违规时返回空表。
//
//  配套头文件：\n//    * stream.hpp   —— 流式对象 / STFT / 滚动 Welch / 突发跟踪 / process_into；\n//    * resample.hpp —— 有理数重采样（48k→44.1k 等）；\n//    * design.hpp   —— Kaiser FIR、Butterworth/Chebyshev 双二阶级联；\n//    * framing.hpp  —— 同步字/差分/CRC 分帧；\n//    * measure.hpp / gen.hpp —— EVM/SNR/CFO/THD 测量与测试信号生成；\n//    * wav.hpp      —— PCM16 WAV 读写。\n//\n//  能力边界（v1，别指望它当 GNU Radio 用）：
//    * 已实现：频谱/PSD、CFAR 检测（CA/OS）、FIR/IIR 滤波、混频、抽取、突发检测、
//      调制识别（规则分类器）、AM/FM/ASK/FSK/BPSK 解调；
//    * **未实现**：QAM/OFDM、信道编码、载波+定时联合恢复的最优实现、
//      多信号分离、盲均衡。需要这些时再引 liquid-dsp（见 docs/08）。
// =============================================================================

#include <complex>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

using Complex = std::complex<float>;
using Samples = std::vector<float>;
using CSamples = std::vector<Complex>;

// =============================================================================
//  窗口 / 变换
// =============================================================================
enum class Window { Rect, Hann, Hamming, Blackman };

/// 生成窗函数（归一化到峰值 1.0）
MYLIB_API std::vector<float> make_window(Window type, std::size_t n);

/// 复数 FFT。nfft = 0 时取输入长度；大于输入长度时补零，小于则截断。
MYLIB_API Result<CSamples> fft(const CSamples& x, std::size_t nfft = 0);

/// 逆变换（不除以 N，保持 FFT/ifft 对称；调用方自己按需缩放）
MYLIB_API Result<CSamples> ifft(const CSamples& x);

// =============================================================================
//  频谱
// =============================================================================
struct Spectrum {
    double             sample_rate = 0.0;
    std::size_t        nfft        = 0;
    std::vector<float> freq_hz;  ///< 单边谱频率轴，0 ~ fs/2
    std::vector<float> db;       ///< dBFS：满幅正弦的峰 = 0 dB

    /// 噪声底（dB）：取全谱中位数，对窄带信号不敏感
    float noise_floor_db = -120.0f;
    /// 最强谱线的位置
    std::size_t peak_bin  = 0;
    double      peak_freq = 0.0;
    float       peak_db   = -120.0f;

    std::size_t size() const noexcept { return db.size(); }
};

/// Welch 平均周期图。overlap ∈ [0,1)，nfft 建议取 2 的幂（pocketfft 会处理任意长度，
/// 但非 2 幂明显慢）。
/// **nfft 必须是偶数**：奇数 nfft 的顶 bin 不是 Nyquist，单边谱的 2 倍幅度定标
/// 不成立（实测满幅单音少 6.02 dB），0.1.10 起直接返回 Errc::InvalidArgument。
/// 输入 x 必须全部有限，否则返回 Errc::InvalidArgument（消息带第一个非法样本下标）。
MYLIB_API Result<Spectrum> welch(const Samples& x, double sample_rate, std::size_t nfft,
                                 float overlap = 0.5f, Window window = Window::Hann);

/// 复基带（IQ）的双边频谱：频率轴覆盖 -fs/2 ~ +fs/2，幅度仍按
/// "满幅复指数 = 0 dB"标定（复信号没有实信号的负频率镜像，所以不乘 2）。
struct ComplexSpectrum {
    double             sample_rate = 0.0;
    std::size_t        nfft        = 0;
    std::vector<float> freq_hz;  ///< 双边频率轴，-fs/2 ~ +fs/2
    std::vector<float> db;       ///< dBFS：满幅复指数 = 0 dB
    float              noise_floor_db = -120.0f;
    std::size_t        peak_bin  = 0;
    double             peak_freq = 0.0;
    float              peak_db   = -120.0f;

    std::size_t size() const noexcept { return db.size(); }
};

/// 复基带 Welch 双边周期图。nfft 至少 16，建议偶数（不是硬性要求）。
/// 输入 x 必须全部有限，否则返回 Errc::InvalidArgument。
MYLIB_API Result<ComplexSpectrum> welch(const CSamples& x, double sample_rate, std::size_t nfft,
                                        float overlap = 0.5f, Window window = Window::Hann);

/// 一个谱峰。
struct Peak {
    std::size_t bin  = 0;
    double      freq = 0.0;   ///< Hz
    float       db   = 0.0f;  ///< dBFS（该 bin 的幅度）
    /// **真·prominence**（dB）：峰顶相对"两侧最近的更高点之间、较浅那个谷底"的落差。
    /// 这是地形学/光谱学的标准定义，也是 min_prominence_db 判据用的量。
    float prominence_db = 0.0f;
};

/// 在频谱上找峰。
///
/// 判据（三个条件同时满足）：
///   1. 局部极大（左邻更小、右邻不大于它）；
///   2. 高于噪声底 `min_prominence_db`：`db[k] >= noise_floor_db + min_prominence_db`
///      （便宜的粗筛，挡住"整段贴在噪声底"的情况）；
///   3. **真·prominence** `>= min_prominence_db`：峰顶相对两侧谷底（各自到"最近的更高 bin"
///      为止）中较浅那个的落差。
///
/// 为什么第 3 条必不可少：只有第 2 条时，"单音 + 平坦噪声底"的谱会把几十个噪声起伏
/// 判成峰（它们的幅度整体都在噪声底估计值之上），`peaks.front()` 甚至不是真峰。
/// 真·prominence 只看峰与自身两侧谷底的关系，噪声起伏（1~2 dB）天然过不了 6 dB。
/// 0.1.4 起以此为准，见 docs/08 §9。
///
/// 输出顺序：**按频率升序**（与 scipy.signal.find_peaks 按 index 升序一致）。
/// 想要"最强的那个峰"，用 `Spectrum::peak_bin/peak_freq/peak_db`；
/// `max_peaks` 截断保留的是**最强的**几个，不是频率最低的几个。
MYLIB_API std::vector<Peak> find_peaks(const Spectrum& s, float min_prominence_db = 6.0f,
                                       double min_sep_hz = 0.0, std::size_t max_peaks = 8);

/// 复基带双边谱版本：频率轴带符号，其余语义与实数版一致。
MYLIB_API std::vector<Peak> find_peaks(const ComplexSpectrum& s, float min_prominence_db = 6.0f,
                                       double min_sep_hz = 0.0, std::size_t max_peaks = 8);

/// 信噪比粗估（dB）：最强峰功率 - 噪声底。信号本身弱于噪声底时返回 0。
MYLIB_API float estimate_snr_db(const Spectrum& s);
MYLIB_API float estimate_snr_db(const ComplexSpectrum& s);

// -----------------------------------------------------------------------------
//  CFAR 检测
// -----------------------------------------------------------------------------
/// CFAR（恒虚警率）检测：门限随局部噪声自适应，不需要人为给"高出噪声底多少"。
enum class CfarKind { CellAveraging, OrderedStatistic };

struct CfarOptions {
    std::size_t guard_cells = 2;   ///< 被测单元两侧各留多少保护单元（不计入噪声估计）
    std::size_t train_cells = 8;   ///< 每侧的参考单元数（总参考单元 N = 2*train_cells）
    double      pfa         = 1e-4;///< 期望虚警概率（CA 用；OS 复用同一 alpha，见文档说明）
    std::size_t os_rank     = 0;   ///< OS-CFAR 取第几小的参考单元（0 = 自动取 ceil(3N/4)）
    float       min_snr_db  = 0.0f;///< 额外的绝对余量（dB），叠加在 CFAR 门限上
};

struct Detection {
    std::size_t bin          = 0;
    double      freq         = 0.0;   ///< Hz
    float       db           = 0.0f;  ///< 该 bin 的 dBFS
    float       threshold_db = 0.0f;  ///< 本次判决用的门限（dBFS）
    float       snr_db       = 0.0f;  ///< db - 局部噪声估计（dB）
};

/// CA-CFAR：用两侧参考单元的**平均功率**估计背景。
/// 返回的是"超门限的局部极大"（相邻超门限 bin 合并为一个，取其中最强的 bin），
/// 而不是逐 bin 输出 —— 谱峰通常跨 2~3 个 bin，逐 bin 输出对使用者没有意义。
///
/// 约定：
///   * 谱两端各 `guard_cells + train_cells` 个 bin 没有完整参考窗，直接不参与检测；
///   * 参数非法（`train_cells == 0`、`pfa` 不在 (0,1)、参考窗放不下）返回空表，不抛异常。
MYLIB_API std::vector<Detection> ca_cfar(const Spectrum& s, const CfarOptions& opt = {});

/// OS-CFAR：用第 rank 小的参考单元做背景估计。
/// 强干扰落在参考窗里时比 CA 稳（经典场景：弱目标紧邻强干扰）。
/// `os_rank` 是 1-based 的"第几小"；0 表示自动取 ceil(3N/4)。超范围时夹到 [1, N]。
/// 输出与 CA 相同：相邻超门限 bin 合并，取其中最强的 bin。
MYLIB_API std::vector<Detection> os_cfar(const Spectrum& s, const CfarOptions& opt = {});

/// 复基带双边谱的 CA/OS-CFAR（参考窗跨负频率与正频率，语义相同）。
MYLIB_API std::vector<Detection> ca_cfar(const ComplexSpectrum& s,
                                         const CfarOptions& opt = {});
MYLIB_API std::vector<Detection> os_cfar(const ComplexSpectrum& s,
                                         const CfarOptions& opt = {});

/// CA-CFAR 的门限系数（线性域）：alpha = N * (pfa^(-1/N) - 1)，N = 2*train_cells。
/// 暴露出来是为了让调用方/测试能直接核这条公式。参数非法时返回 0。
MYLIB_API double cfar_ca_alpha(std::size_t train_cells, double pfa);

// =============================================================================
//  滤波器
// =============================================================================
/// 对称 FIR（线性相位），taps 个数必须是奇数，中心抽头在中间
struct Fir {
    std::vector<float> taps;
    std::size_t        order() const noexcept { return taps.empty() ? 0 : taps.size() - 1; }
    std::size_t        delay() const noexcept { return order() / 2; }  ///< 群延迟（样本）
};

MYLIB_API Result<Fir> fir_lowpass(double cutoff_hz, double sample_rate, std::size_t num_taps,
                                  Window window = Window::Hamming);
MYLIB_API Result<Fir> fir_highpass(double cutoff_hz, double sample_rate, std::size_t num_taps,
                                   Window window = Window::Hamming);
MYLIB_API Result<Fir> fir_bandpass(double low_hz, double high_hz, double sample_rate,
                                   std::size_t num_taps, Window window = Window::Hamming);

/// 卷积并按群延迟对齐（输出与输入等长、时间轴不偏）
MYLIB_API Result<Samples> fir_apply(const Fir& fir, const Samples& x);

/// 复数版本：同一个实数抽头分别作用于 I/Q，相位与群延迟保持一致。
/// 这是 IQ 接收链（mix_down 之后）最常用的形态。
MYLIB_API Result<CSamples> fir_apply(const Fir& fir, const CSamples& x);

/// RBJ 双二阶（IIR）。q 越大越窄；Notch 用 q 控制陷波宽度。
enum class BiquadType { Lowpass, Highpass, Bandpass, Notch };
struct Biquad {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
};
MYLIB_API Result<Biquad> biquad_design(BiquadType type, double freq_hz, double sample_rate,
                                       double q = 0.70710678);
/// 就地把 IIR 应用到整个信号（内部用转置直接 II 型状态）
MYLIB_API void biquad_apply(const Biquad& bq, Samples& x);

// =============================================================================
//  混频 / 抽取
// =============================================================================
/// 下变频：x[n] * exp(-j2π f n / fs)，把 f 处的信号搬到 0 Hz
MYLIB_API Result<CSamples> mix_down(const Samples& x, double freq_hz, double sample_rate);

/// 复信号混频（推荐）：对已经下变频的复基带再搬一次，或对解析信号混频。
/// 注意实信号版本会留下 -2f 的镜像，需要"干净搬移"时先取解析信号再走这个重载。
MYLIB_API Result<CSamples> mix_down(const CSamples& x, double freq_hz, double sample_rate);

/// 整数倍抽取（先低通防混叠）。factor = 1 时原样返回。
MYLIB_API Result<Samples> decimate(const Samples& x, int factor, double sample_rate);

/// 复数版本：低通同时作用于 I/Q，再按整数倍抽取。
MYLIB_API Result<CSamples> decimate(const CSamples& x, int factor, double sample_rate);

// =============================================================================
//  检测
// =============================================================================
struct Burst {
    std::size_t begin = 0;  ///< 起始样本
    std::size_t end   = 0;  ///< 结束样本（不含）
    float       peak_db = 0.0f;
};

/// 突发检测：滑窗 RMS -> 相对噪声底的 dB -> 门限 -> 膨胀合并 -> 最短长度过滤。
/// @param window      滑窗长度（样本），建议 >= 1 个符号周期
/// @param threshold_db 高出噪声底多少 dB 算"有信号"
/// @param min_len     短于它的段丢弃（**边界细化后的真实样本数**）；0 表示按 window 的一半
///
/// 输入必须全部有限。本函数返回裸 vector、没有 Status 通道：遇到非有限输入时返回空表
/// （而不是让 NaN 参与前缀和/分位数算出成百上千个假突发）；正常参数错误也返回空表。
MYLIB_API std::vector<Burst> detect_bursts(const Samples& x, std::size_t window,
                                           float threshold_db = 10.0f, std::size_t min_len = 0);

/// 复基带版本：按 |x[n]| 做检测，返回的下标是复样本下标。
MYLIB_API std::vector<Burst> detect_bursts(const CSamples& x, std::size_t window,
                                           float threshold_db = 10.0f,
                                           std::size_t min_len = 0);

// =============================================================================
//  特征 / 识别
// =============================================================================
/// 单段信号的调制特征。全部是"可解释、可单独验证"的量，不做黑盒。
struct Features {
    /// analyze() 填入的采样率（Hz）。手工构造 Features 调 classify() 时若为 0，
    /// 按 8 kHz 解释（兼容旧行为）；瞬时频率类阈值统一换算成 Hz 再比较，
    /// 否则同一 FM 信号在 8k/48k 下会得到不同判决。
    double sample_rate_hz = 0.0;

    double center_freq_hz = 0.0;  ///< 频谱重心（相对 0 Hz 的偏移）
    double bandwidth_hz   = 0.0;  ///< -3 dB 带宽（只对单载波有意义）
    double snr_db         = 0.0;

    double envelope_cv       = 0.0;  ///< 包络变异系数 std/mean：AM/ASK 大，CW/FM/PSK 小
    double envelope_low_frac = 0.0;  ///< 包络低于 25% 峰值的样本比例：ASK 高，AM 低
    double inst_freq_std     = 0.0;  ///< 瞬时频率标准差（rad/sample，已去均值）
    double inst_freq_two_level = 0.0;///< 瞬时频率落在两个主电平附近的比例：FSK 高，FM 低
    double inst_freq_quiet   = 0.0;  ///< 瞬时频率接近 0 的样本比例：PSK 高（多数时间相位不变），FM 低
    double spectral_flatness = 0.0;  ///< 谱平坦度：噪声接近 1，单音接近 0
    double spectral_symmetry = 0.0;  ///< 谱关于峰对称性 [0,1]
    /// 峰值功率 / 单边谱总功率 [0,1]：CW 约 0.55~0.70，FM/FSK/PSK 明显更低。
    /// 这个量与采样率无关（功率比值），用来替代"瞬时频率固定 Hz 门限"判 CW/FM
    /// —— 固定 Hz 门限会让同一 CW 在 48k/192k 被判成 FM（见 docs/08 §4）。
    double spectral_concentration = 0.0;
};

/// 输入 x 必须全部有限，否则返回 Errc::InvalidArgument（消息带第一个非法样本下标）。
MYLIB_API Result<Features> analyze(const Samples& x, double sample_rate);

/// 复基带版本：直接对 IQ 算包络/瞬时频率/双边谱特征，不需要先取实部。
/// 中心频率是相对 0 Hz 的带符号偏移；其余语义与实数版一致。
MYLIB_API Result<Features> analyze(const CSamples& x, double sample_rate);

enum class Modulation { Unknown, Noise, CW, AM, ASK, FM, FSK, PSK };
MYLIB_API const char* modulation_name(Modulation m) noexcept;

struct Classification {
    Modulation modulation = Modulation::Unknown;
    float      confidence = 0.0f;  ///< [0,1]，规则边界的裕量，不是概率
    Features   features;
};

/// 规则分类器：按文档里的判决树走，输入是 Features。
/// **不是机器学习模型**：干净的单信号准；多信号/强多径/低 SNR 时会给出 Unknown，
/// 这比"猜一个错的"更有用。
MYLIB_API Classification classify(const Features& f);

// =============================================================================
//  解调
// =============================================================================
/// 共同前置条件：输入样本必须全部有限，否则返回 Errc::InvalidArgument
/// （消息带第一个非法样本下标）。NaN/Inf 会污染滤波器状态，且不会自行恢复。
///
/// AM：包络检波 + 去直流 + 低通（audio_cutoff_hz 必须 < fs/2；0 表示 min(fs/8, 4 kHz)，
/// 负数报错）。0.1.10 起默认值从 fs/200 改成 min(fs/8, 4 kHz)：fs/200 在 4 kHz 采样下
/// 只有 20 Hz，会把 50 Hz 调制移相到反相（实测相关 -0.824）。
MYLIB_API Result<Samples> demod_am(const Samples& x, double sample_rate,
                                   double audio_cutoff_hz = 0.0);

/// FM：正交鉴频（瞬时频率）+ 去直流 + 低通（audio_cutoff_hz 必须 < fs/2；
/// 0 表示 min(fs/8, 4 kHz)）
MYLIB_API Result<Samples> demod_fm(const Samples& x, double sample_rate,
                                   double audio_cutoff_hz = 0.0);

/// ASK/OOK：包络 -> 符号周期积分 -> 门限判决。threshold < 0 时用 (max+min)/2。
MYLIB_API Result<std::vector<std::uint8_t>> demod_ask(const Samples& x, double sample_rate,
                                                      double symbol_rate,
                                                      float  threshold = -1.0f);

/// 2-FSK：鉴频 -> 符号周期积分 -> 判 mark（1）/ space（0）。
/// 前置条件：`0 < space_hz < mark_hz < fs/2` 且都是有限值；不满足返回
/// Errc::InvalidArgument（旧实现会静默输出 BER≈0.5 的比特）。
MYLIB_API Result<std::vector<std::uint8_t>> demod_fsk(const Samples& x, double sample_rate,
                                                      double symbol_rate, double mark_hz,
                                                      double space_hz);

/// BPSK：平方环估载波频偏 -> 去旋转 -> 符号定时搜索 -> 判决。
/// 输入是**复基带**（已下变频到 0 附近，允许有频偏，但不能还是射频采样）。
/// 平方环只能测 |2*CFO|，**适用前提是 |CFO| 明显小于 fs/4**（0.1.10 起在
/// |CFO| ≈ fs/4 的模糊区返回 Errc::OutOfRange，而不是静默给错比特）。
/// 存在 π 的相位模糊（BPSK 的固有性质），需要前导码/差分编码来定相。
MYLIB_API Result<std::vector<std::uint8_t>> demod_bpsk(const CSamples& x, double sample_rate,
                                                       double symbol_rate);

/// 把 [0,1) 软符号按 0.5 判决成比特（测试/后处理常用）
MYLIB_API std::vector<std::uint8_t> slice_bits(const Samples& soft);

}  // namespace my::dsp
