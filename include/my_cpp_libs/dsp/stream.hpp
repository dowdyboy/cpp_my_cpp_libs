#pragma once
// =============================================================================
//  my::dsp 流式（分块）处理
//
//  批处理 API（dsp.hpp）一次吃一整段；板端按帧到达时，帧与帧之间的状态
//  （FIR 延迟线、IIR 状态、NCO 相位、抽取相位、AGC 增益）必须由调用方自己接。
//  这里把这些最容易接错的状态封装成对象：所有类都**跨块保持状态**，
//  块长任意（包括 0 长度、大于内部缓冲、不规则的块长）。
//
//  设计约定：
//    * 只用 Status/Result，不抛异常（可在 -fno-exceptions 下编译）；
//    * 数值上与批量实现逐点一致，**语义以批量版为准**；
//    * 0 长度块是合法输入：返回空、状态不变；
//    * 一类对象只做一类状态，不共享全局状态，可同时开多个实例。
//
//  与批量版的边界语义（最容易出分歧的地方，明确写在这里）：
//    * FirFilter：process() 输出"抽头窗口已完整"的样本，相对输入滞后
//      delay() 个样本。喂 N 个样本后共输出 max(0, N-delay()) 个；
//      流结束时调 flush()，它按零延拓补出尾部 delay() 个并复位对象。
//      process()+flush() 合起来与 fir_apply() 整段结果逐点一致
//      （批量版对整段两端都做零延拓）。
//    * Decimator：内部抗混叠 FIR 的群延迟是 8*factor 个输入样本（与批量版
//      decimate() 用的 16*factor+1 抽头 Hamming 低通完全一致）。process()
//      只输出新到达的完整符号，因此比批量结果"晚" 8 个符号；流结束时调
//      flush() 补零，输出剩余尾部。process()+flush() 的符号数和数值与
//      decimate() 整段结果完全一致（ceil(N/factor) 个）。
//    * ComplexMixer：相位累加器跨块连续，分块结果与 mix_down() 整段结果一致；
//      每块都从 0 相位重新开始会引入周期性相位跳变，这是流式混频最常见的错。
//    * BiquadFilter：每级各自保存转置直接 II 型的 z1/z2，与逐级调用
//      biquad_apply() 的批量结果一致。
//    * Agc：逐样本更新（功率估计 -> 目标增益 -> attack/release 平滑），
//      增益跨块保持。target_rms 指输出 RMS。
// =============================================================================

#include <cstddef>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

// =============================================================================
//  状态化 FIR
// =============================================================================
/// 把样本一块一块喂进来，输出与"整段一次性 fir_apply"逐点一致。
/// process() 有 delay() 个样本的延迟（见文件头的边界语义）；flush() 补尾部。
class MYLIB_API FirFilter {
public:
    /// 前置条件：fir.taps 非空（否则 process()/flush() 返回 InvalidArgument）。
    /// 需要参数校验时用 create()。
    explicit FirFilter(Fir fir);

    /// 校验抽头非空且都是有限值。
    static Result<FirFilter> create(const Fir& fir);

    /// 处理一块。长度任意（含 0）；返回本块新完整的那部分输出。
    /// 第 1 块输出 max(0, in.size()-delay()) 个，之后每块输出 in.size() 个。
    /// 非有限输入返回 Errc::InvalidArgument，且**不推进任何状态**（可恢复）。
    Result<Samples> process(const Samples& in);

    /// 调用方给输出缓冲的版本：不分配输出（内部延迟线缓冲在第一次调用时分配，
    /// 之后复用），适合板端实时路径。cap 不够返回 OutOfRange 且状态不变。
    /// 成功后 out[0..written) 是本块输出。
    Status process_into(const Samples& in, float* out, std::size_t cap,
                        std::size_t& written);

    /// 流结束：按零延拓补出尾部 delay() 个输出，然后把对象复位到初始状态
    /// （可接着处理下一段信号）。返回值为空时表示没有待补的尾部。
    Result<Samples> flush();

    /// 清空延迟线，回到初始状态（与构造后一致）。
    void reset() noexcept;

    std::size_t taps() const noexcept;   ///< 抽头个数
    std::size_t delay() const noexcept;  ///< 群延迟 = Fir::delay()（样本）

private:
    Fir                fir_;
    std::vector<float> history_;  ///< 最近 taps-1 个输入，初始全零
    std::vector<float> scratch_;  ///< process_into 的组合缓冲（复用）
    std::size_t        total_in_ = 0;  ///< 已喂入的样本总数（不含 flush 补零）
};

// =============================================================================
//  状态化复数 FIR（IQ 链路）
// =============================================================================
/// 与 FirFilter 同一套边界语义，只是 I/Q 共用一组实数抽头、状态分 I/Q 保存。
/// mix_down() 之后的信道滤波/抽取前滤波用这个，不要自己把 I/Q 拆成两路手动对齐。
class MYLIB_API ComplexFirFilter {
public:
    explicit ComplexFirFilter(Fir fir);

    static Result<ComplexFirFilter> create(const Fir& fir);

    /// 非有限输入返回 InvalidArgument，状态不推进。
    Result<CSamples> process(const CSamples& in);

    /// 调用方给输出缓冲的版本（不分配输出；内部组合缓冲复用）。
    Status process_into(const CSamples& in, Complex* out, std::size_t cap,
                        std::size_t& written);

    /// 零延拓补出尾部 delay() 个输出，然后复位。
    Result<CSamples> flush();

    void reset() noexcept;

    std::size_t taps() const noexcept;
    std::size_t delay() const noexcept;

private:
    Fir                   fir_;
    std::vector<Complex>  history_;
    std::vector<Complex>  scratch_;
    std::size_t           total_in_ = 0;
};

// =============================================================================
//  级联双二阶（IIR）
// =============================================================================
/// 状态连续的多级 biquad。语义 = 逐级对整个信号调用 biquad_apply()。
class MYLIB_API BiquadFilter {
public:
    /// 级联至少一级；系数必须是有限值。
    static Result<BiquadFilter> create(std::vector<Biquad> stages);

    /// 返回处理后的新块（不改入参）。非有限输入返回 InvalidArgument，状态不变。
    Result<Samples> process(const Samples& in);

    /// 就地处理，便于和 batch 的 biquad_apply() 写法对齐。
    /// 非有限样本会被替换为 0，并复位所有级的状态（后续干净样本正常处理）；
    /// 这是 void 接口下唯一可诊断的恢复策略，不能把 NaN 永久留在 z1/z2 里。
    void process_inplace(Samples& x);

    /// 每级状态清零，回到初始状态。
    void reset() noexcept;

    std::size_t stages() const noexcept;  ///< 级联级数

private:
    explicit BiquadFilter(std::vector<Biquad> stages);

    std::vector<Biquad> stages_;
    std::vector<float>  z1_;  ///< 每级转置直接 II 型的状态 1
    std::vector<float>  z2_;  ///< 每级转置直接 II 型的状态 2
};

// =============================================================================
//  复本振（NCO）+ 混频
// =============================================================================
/// 相位累加器跨块连续：把任意分块的样本乘上 exp(j*phi[n])，
/// phi[n] = initial_phase + n*dphi，dphi = -2*pi*freq_hz/sample_rate。
/// 与 mix_down() 在整段上逐点一致（freq_hz 相同时）。
class MYLIB_API ComplexMixer {
public:
    /// freq_hz 可以在 (-fs/2, fs/2) 内：负频率表示上变频/反方向搬移
    /// （0.1.10 起放开；旧版本只允许非负，导致发生器/上变频场景要自己取共轭）。
    /// sample_rate 必须为正，initial_phase 必须是有限值。
    static Result<ComplexMixer> create(double freq_hz, double sample_rate,
                                       double initial_phase = 0.0);

    /// 实输入：x[n] * exp(j*phi[n])。0 长度块返回空且不动相位；
    /// 非有限输入返回 InvalidArgument，相位不推进。
    Result<CSamples> process(const Samples& in);

    /// 复输入：x[n] * exp(j*phi[n])。0 长度块返回空且不动相位；
    /// 非有限输入返回 InvalidArgument，相位不推进。
    Result<CSamples> process(const CSamples& in);

    /// 相位回到 initial_phase。
    void reset() noexcept;

    /// 当前相位（弧度，未折叠，与批量 mix_down() 的累加器同口径）。
    double phase() const noexcept;

private:
    ComplexMixer(double dphi, double initial_phase) noexcept;

    double dphi_     = 0.0;
    double phase_    = 0.0;
    double initial_phase_ = 0.0;
};

// =============================================================================
//  抗混叠 FIR + 整数倍抽取
// =============================================================================
/// 与批量 decimate() 完全相同的抗混叠滤波器（16*factor+1 抽头 Hamming，
/// 截止 0.9*新奈奎斯特），跨块连续。factor == 1 时与批量版一样是直通。
class MYLIB_API Decimator {
public:
    /// factor 必须 >= 1，sample_rate 必须为正的有限值。
    static Result<Decimator> create(int factor, double sample_rate);

    /// 喂一块：只返回本块"新增的完整符号"。内部 FIR 群延迟 8*factor 个输入
    /// 样本，所以相对批量结果滞后 8 个符号左右；0 长度块返回空且不改状态。
    Result<Samples> process(const Samples& in);

    /// 调用方给输出缓冲的版本（不分配输出；内部 FIR 的延迟线/组合缓冲复用）。
    /// 容量按"本块新增的完整符号数"检查，不够返回 OutOfRange 且状态不变。
    Status process_into(const Samples& in, float* out, std::size_t cap,
                        std::size_t& written);

    /// 流结束：按零延拓补齐尾部，返回剩余符号并把对象复位。
    /// process()+flush() 与 decimate() 整段的符号数和数值一致。
    Result<Samples> flush();

    /// 清零内部 FIR 与抽取计数器，回到初始状态。
    void reset() noexcept;

    int factor() const noexcept;  ///< 抽取倍数

private:
    Decimator(int factor, Fir anti_alias);

    /// 从 [begin, end) 中挑出 factor 的整数倍下标（且 < limit）追加到 out。
    void collect(std::size_t begin, std::size_t end, std::size_t limit,
                 const Samples& filtered, Samples& out) const;

    int         factor_ = 1;
    FirFilter   fir_;
    std::size_t input_count_    = 0;  ///< 真实输入样本数（不含 flush 补零）
    std::size_t filtered_count_ = 0;  ///< 已经过的 FIR 输出数（批量下标口径）
    std::vector<float> scratch_;      ///< process_into 的 FIR 输出缓冲（复用）
};

// =============================================================================
//  流式 STFT / 滚动 Welch
// =============================================================================
struct StftOptions {
    std::size_t nfft    = 1024;
    float       overlap = 0.5f;
    Window      window  = Window::Hann;
};

struct StftFrame {
    double             time_s = 0.0;  ///< 帧起点（秒）
    std::vector<float> freq_hz;
    std::vector<float> db;
};

/// 滑窗 STFT：跨块保留 overlap 的那一截，块长任意（含 0）。
/// 每个 process() 返回本次凑齐的完整帧；flush() 不补零（STFT 通常只要整帧）。
class MYLIB_API Stft {
public:
    static Result<Stft> create(double sample_rate, StftOptions opt = {});

    Result<std::vector<StftFrame>> process(const Samples& in);
    Result<std::vector<StftFrame>> flush();
    void reset() noexcept;

    std::size_t nfft() const noexcept;
    std::size_t hop() const noexcept;

private:
    Stft(double sample_rate, StftOptions opt);

    double      fs_   = 0.0;
    StftOptions opt_;
    std::size_t hop_  = 0;
    Samples     buffer_;
    std::size_t frames_ = 0;
};

/// 指数平均的滚动 Welch：每来一帧，acc = (1-alpha)*acc + alpha*frame（功率域）。
/// alpha 越大越跟手、越小越平滑。第一次凑齐整帧后 process() 才返回结果。
class MYLIB_API RollingWelch {
public:
    static Result<RollingWelch> create(double sample_rate, std::size_t nfft,
                                       float alpha = 0.2f, Window window = Window::Hann);

    /// 返回当前平均谱；还没凑齐一帧时返回 RuntimeError。
    Result<Spectrum> process(const Samples& in);

    /// 清空缓冲与平均谱（alpha/nfft 不变）。
    void reset() noexcept;

    const Spectrum& spectrum() const noexcept;  ///< 最近一次平均谱（可能为空）
    bool            ready() const noexcept;     ///< 是否已有一帧以上

private:
    RollingWelch(double sample_rate, std::size_t nfft, float alpha, Window window);

    double      fs_    = 0.0;
    std::size_t nfft_  = 0;
    float       alpha_ = 0.2f;
    Window      window_ = Window::Hann;
    Samples     buffer_;
    Spectrum    acc_;
    bool        ready_ = false;
};

// =============================================================================
//  流式突发跟踪
// =============================================================================
struct BurstTrackerOptions {
    std::size_t window       = 128;   ///< RMS 窗长（样本）
    float       threshold_db = 10.0f; ///< 高出噪声底多少 dB 算突发
    std::size_t min_len      = 64;    ///< 细化后的最短长度
    std::size_t max_gap      = 0;     ///< 允许的静音间隙（0 = window/2）
    std::size_t noise_init   = 2048;  ///< 初始噪声估计用的样本数
};

struct BurstSegment {
    std::size_t begin    = 0;
    std::size_t end      = 0;
    float       peak_db  = 0.0f;  ///< 段内峰值 RMS 高出噪声底多少 dB
    Samples     samples;         ///< 段内的原始样本（已按幅度细化边界）
};

/// 逐样本滑窗 RMS + 自适应噪声底 + 迟滞的突发跟踪器。
/// 与批量 detect_bursts() 的差别：
///   * 不用整段的前缀和/分位数，内存 O(window + 当前突发长度)；
///   * 噪声底缓慢自适应，长采集里噪声变化不会让门限失效；
///   * 输出直接带 samples，不需要调用方再维护环形缓冲。
/// process() 只返回**已经结束**的突发；流结束时用 flush() 收尾。
class MYLIB_API BurstTracker {
public:
    static Result<BurstTracker> create(BurstTrackerOptions opt = {});

    /// 非有限输入返回 InvalidArgument，状态不变。
    Result<std::vector<BurstSegment>> process(const Samples& in);
    Result<std::vector<BurstSegment>> flush();
    void reset() noexcept;

    /// 当前噪声底（线性 RMS），调试/门限观察用。
    double noise_rms() const noexcept;

private:
    explicit BurstTracker(BurstTrackerOptions opt);

    BurstTrackerOptions opt_;
    std::size_t         hop_ = 0;  ///< 每次 RMS 判决的步长（= window）
    Samples             history_;  ///< 最近 window 个样本（空闲时用于回填突发起点）
    double              sum_sq_ = 0.0;
    double              noise_rms_ = 1e-6;
    double              noise_sum_ = 0.0;
    std::size_t         noise_count_ = 0;
    bool                noise_ready_ = false;
    std::size_t         total_in_ = 0;
    std::size_t         since_window_ = 0;

    bool    active_ = false;
    Samples active_samples_;       ///< 当前突发样本
    std::size_t active_begin_ = 0;
    float   active_peak_db_ = 0.0f;
    std::size_t gap_ = 0;          ///< 当前连续低于门限的样本数
};

// =============================================================================
//  自动增益控制
// =============================================================================
/// AGC 参数。放在命名空间级而不是嵌套在 Agc 里，是为了让构造函数能写
/// `Options o = Options{}`：C++ 的嵌套类默认成员初始化器要等到外层类结束
/// 才解析，GCC 不接受在同一个类作用域里用它作默认实参。
struct AgcOptions {
    double target_rms = 0.2;   ///< 期望输出 RMS
    /// **增益下降**的时间常数（秒）：信号突然变强时，增益用这个速度压下去。
    /// 0.1.9 及以前语义是反的（增益上升用 attack），静音后的强突发会过冲 35 dB。
    double attack      = 0.001;
    /// **增益上升**的时间常数（秒）：信号变弱时，增益用这个速度抬起来。
    double release     = 0.20;
    double max_gain    = 64.0;
    double min_gain    = 1e-4;
    /// 输出绝对值上限（限幅器）。<= 0 表示关闭；默认 1.0（满幅）。
    /// 它约束的是"当前样本乘完增益之后"的值，和 target_rms 的稳态无关。
    double max_output  = 1.0;
    /// 采样率（Hz）。attack/release 以秒给出，换算成逐样本系数必须知道它；
    /// 原接口没有这个字段，这里补上，默认 48 kHz。非法值回退默认值。
    double sample_rate = 48000.0;
};

/// 逐样本 attack/release 的 RMS AGC，增益跨块保持。
/// 信号 -> 滑动均方估计 -> 目标增益（target_rms/rms，夹在 [min_gain,max_gain]）
///      -> 增益下降用 attack、上升用 release 做一阶平滑
///      -> 逐样本按 max_output 限幅 -> 乘到样本上。
/// 非有限输入样本会被替换成 0，并复位功率估计；不会污染后续增益（见 0.1.9 的 B 级缺陷）。
class MYLIB_API Agc {
public:
    using Options = AgcOptions;  ///< 兼容 Agc::Options 写法

    /// 参数整体兜底：非有限/越界的项回退默认值，不抛异常。
    explicit Agc(Options o = Options{});

    /// 就地处理一块（长度任意，含 0）。增益跨块连续。
    void process_inplace(Samples& x);

    /// 复数版本：按 |x| 估计功率，I/Q 同乘一个实数增益（不改变相位）。
    /// 非有限复样本置 0 并复位功率估计。
    void process_inplace(CSamples& x);

    /// 当前增益（1.0 = 未放大/衰减）。
    double gain() const noexcept;

    /// 增益回到 1.0；功率估计回到 target_rms^2。
    void reset() noexcept;

private:
    Options opt_;
    double  gain_         = 1.0;
    double  mean_sq_      = 0.04;
    double  alpha_up_     = 1.0;  ///< 增益上升（release）
    double  alpha_down_   = 1.0;  ///< 增益下降（attack）
    double  beta_power_   = 1.0;
};

}  // namespace my::dsp
