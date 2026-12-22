#pragma once
// =============================================================================
//  my::dsp 有理数重采样
//
//  现有 decimate() 只能做整数倍抽取，48k -> 8k 可以，48k -> 44.1k（147/160）
//  这类必须做有理数重采样。这里用 Kaiser 窗 sinc 插值实现：
//    * 批处理 resample()：一次给整段，输出长度 = ceil(n * up / down)；
//    * 流式 Resampler：跨块保持输入历史与输出相位，process()+flush() 与
//      批处理逐点一致（容差 1e-5）。
//
//  质量目标：通带边缘 0.45*min(fs_in, fs_out)、Kaiser beta=8、
//  阻带 >= 80 dB（单音测试用 1 kHz @ 48k -> 44.1k 验证 SNR > 80 dB）。
// =============================================================================

#include <cstddef>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/dsp/dsp.hpp"
#include "my_cpp_libs/export.hpp"

namespace my::dsp {

/// 有理数重采样：输出采样率 = 输入采样率 * up / down。
/// up/down 必须 > 0 且 <= 4096；会自动约分。内部使用 Kaiser 窗 sinc。
MYLIB_API Result<Samples> resample(const Samples& x, int up, int down);

/// 复数版本：I/Q 用同一组实数系数，相位关系保持不变。
MYLIB_API Result<CSamples> resample(const CSamples& x, int up, int down);

/// 流式有理数重采样。块长任意（含 0），process() 只输出"输入历史已足够"的输出。
/// flush() 按零延拓补出尾部并复位。process()+flush() 与 resample() 整段结果一致。
class MYLIB_API Resampler {
public:
    /// up/down 必须 > 0 且 <= 4096；会自动约分。
    static Result<Resampler> create(int up, int down);

    /// 喂一块，返回本块能确定的输出（可能为空）。非有限输入返回 InvalidArgument。
    Result<Samples> process(const Samples& in);

    /// 流结束：补零并输出剩余样本，然后复位。
    Result<Samples> flush();

    /// 清空输入历史与输出相位，回到初始状态。
    void reset() noexcept;

    int up() const noexcept;    ///< 约分后的 up
    int down() const noexcept;  ///< 约分后的 down

private:
    Resampler(int up, int down);

    int                up_   = 1;
    int                down_ = 1;
    std::vector<float> history_;      ///< 尚未消费的输入（含插值所需的左侧样本）
    std::size_t        consumed_ = 0; ///< 已从 history_ 头部丢弃的输入样本数
    std::size_t        input_count_ = 0;  ///< 已接收的真实输入样本数（不含 flush 补零）
    std::size_t        output_index_ = 0; ///< 下一个待计算的输出下标
};

}  // namespace my::dsp
