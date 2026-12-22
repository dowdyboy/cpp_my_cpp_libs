// =============================================================================
//  my::dsp 测量：RMS / 峰均比 / EVM / SNR / 频偏 / 占用带宽 / THD / SINAD
//
//  这些函数都只读输入、不改变任何状态，返回的是"能写进报告的数字"。
//  约定见 measure.hpp：线性功率域、dB 用 10*log10(功率)，频率一律 Hz。
//
//  为什么 THD/SINAD 不用 FFT 峰值：
//    真实信号（尤其单音测试信号）未必落在 bin 中心，拿 FFT 最大 bin 当幅度会
//    引入扇贝损失（最多 -3.92 dB），谐波也未必正好在 2f0 的 bin 上。这里按
//    **给定频点**直接做矩形窗 DFT（Σ x[n]·e^{-j2πfn/fs}），测的是"这个频率上
//    到底有多少能量"，与信号是否落在 bin 中心无关。
// =============================================================================

#include "my_cpp_libs/dsp/measure.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <vector>

namespace my::dsp {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;

bool all_finite(const Samples& x) {
    for (float v : x) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}

bool valid_sample_rate(double sample_rate) {
    return std::isfinite(sample_rate) && sample_rate > 0.0;
}

/// 矩形窗单频点 DFT：X(f) = Σ x[n]·e^{-j2πfn/fs}。
/// 用旋转因子递推而不是每个样本调 cos/sin：同样精确（double 递推的相位误差
/// 在 1e5 点内远小于 1e-9），但少掉两次三角函数调用。
std::complex<double> dft_at(const Samples& x, double sample_rate, double freq_hz) {
    const double               dphi = -kTwoPi * freq_hz / sample_rate;
    const std::complex<double> step(std::cos(dphi), std::sin(dphi));
    std::complex<double>       rot(1.0, 0.0);
    std::complex<double>       sum(0.0, 0.0);
    for (float v : x) {
        sum += static_cast<double>(v) * rot;
        rot *= step;
    }
    return sum;
}

}  // namespace

double rms(const Samples& x) {
    if (x.empty()) return 0.0;
    double sum = 0.0;
    for (float v : x) {
        if (!std::isfinite(v)) return 0.0;  // 无 Status 通道：非法输入按 0 处理
        sum += static_cast<double>(v) * static_cast<double>(v);
    }
    return std::sqrt(sum / static_cast<double>(x.size()));
}

double crest_factor(const Samples& x) {
    const double r = rms(x);
    if (!(r > 0.0)) return 0.0;  // 空输入 / 全零 / 非法样本
    double peak = 0.0;
    for (float v : x) peak = std::max(peak, std::fabs(static_cast<double>(v)));
    return peak / r;
}

double evm_percent(const CSamples& rx, const CSamples& ref) {
    const std::size_t n = std::min(rx.size(), ref.size());
    if (n == 0) return 0.0;

    double err_energy = 0.0;
    double ref_energy = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isfinite(rx[i].real()) || !std::isfinite(rx[i].imag()) ||
            !std::isfinite(ref[i].real()) || !std::isfinite(ref[i].imag())) {
            return 0.0;
        }
        const std::complex<double> e =
            std::complex<double>(rx[i]) - std::complex<double>(ref[i]);
        err_energy += std::norm(e);
        ref_energy += std::norm(std::complex<double>(ref[i]));
    }
    if (!(ref_energy > 0.0) || !std::isfinite(ref_energy)) return 0.0;
    return std::sqrt(err_energy / ref_energy) * 100.0;
}

// M2M4：对复基带 x，M2 = E|x|²，M4 = E|x|⁴。
// 恒包络信号（PSK）加复高斯噪声时 E|x|⁴ = S² + 4S·N + 2N²，M2 = S + N，
// 于是 S = sqrt(2M2² - M4)，N = M2 - S。QAM 等非恒包络信号会低估 SNR，
// 这是矩估计本身的适用边界（见 measure.hpp 注释）。
double snr_estimate_db(const CSamples& x) {
    constexpr std::size_t kMinSamples = 8;
    if (x.size() < kMinSamples) return 0.0;

    double m2 = 0.0;
    double m4 = 0.0;
    for (const Complex& c : x) {
        if (!std::isfinite(c.real()) || !std::isfinite(c.imag())) return 0.0;
        const double p = std::norm(c);
        m2 += p;
        m4 += p * p;
    }
    const double n = static_cast<double>(x.size());
    m2 /= n;
    m4 /= n;

    const double signal = std::sqrt(std::max(0.0, 2.0 * m2 * m2 - m4));
    const double noise  = std::max(m2 - signal, 1e-20);
    if (!(signal > 0.0)) return 0.0;  // 纯噪声 / 全零：没有可估计的信号
    const double db = 10.0 * std::log10(signal / noise);
    if (!std::isfinite(db)) return 0.0;
    return std::clamp(db, 0.0, 120.0);  // 与头文件约定一致：0 ~ 120 dB
}

double frequency_offset_hz(const CSamples& x, double sample_rate) {
    if (x.size() < 2 || !valid_sample_rate(sample_rate)) return 0.0;

    double sum = 0.0;
    for (std::size_t i = 1; i < x.size(); ++i) {
        if (!std::isfinite(x[i].real()) || !std::isfinite(x[i].imag()) ||
            !std::isfinite(x[i - 1].real()) || !std::isfinite(x[i - 1].imag())) {
            return 0.0;
        }
        sum += std::arg(std::complex<double>(x[i]) * std::conj(std::complex<double>(x[i - 1])));
    }
    const double count = static_cast<double>(x.size() - 1);
    double       hz    = sum / (kTwoPi * count) * sample_rate;

    // 平均相位差落在 [-π, π]，对应的频率范围本来就是 [-fs/2, fs/2]；
    // 这里仍显式折回 (-fs/2, fs/2]，把 -fs/2 归到 +fs/2，并挡住浮点越界。
    while (hz <= -sample_rate / 2.0) hz += sample_rate;
    while (hz > sample_rate / 2.0) hz -= sample_rate;
    return hz;
}

double occupied_bandwidth_hz(const Spectrum& s, double fraction) {
    const std::size_t n = s.db.size();
    if (n == 0 || s.freq_hz.size() != n) return 0.0;
    if (!std::isfinite(fraction) || !(fraction > 0.0) || !(fraction < 1.0)) return 0.0;

    // dBFS -> 线性功率。功率为正，所以"总功率"可以直接用来算 fraction。
    std::vector<double> power(n);
    double              total = 0.0;
    std::size_t         peak  = 0;
    for (std::size_t k = 0; k < n; ++k) {
        // -inf dB 代表严格为零的 bin，按 0 功率处理；NaN/+inf 无法参与归一化。
        if (std::isnan(s.db[k]) || s.db[k] == std::numeric_limits<float>::infinity()) {
            return 0.0;
        }
        power[k] = std::pow(10.0, static_cast<double>(s.db[k]) / 10.0);
        total += power[k];
        if (power[k] > power[peak]) peak = k;
    }
    if (!(total > 0.0) || !std::isfinite(total)) return 0.0;

    const double target = fraction * total;
    std::size_t  left   = peak;
    std::size_t  right  = peak;
    double       acc    = power[peak];

    // 从峰值向两边扩：每次只加入"左右下一个 bin 里功率更大的那个"，
    // 这样累计区域始终是包含峰值的连续区间，且按能量由近到远生长。
    while (acc < target && (left > 0 || right + 1 < n)) {
        const double lp = (left > 0) ? power[left - 1] : -1.0;
        const double rp = (right + 1 < n) ? power[right + 1] : -1.0;
        if (rp >= lp) {
            ++right;
            acc += rp;
        } else {
            --left;
            acc += lp;
        }
    }
    return static_cast<double>(s.freq_hz[right]) - static_cast<double>(s.freq_hz[left]);
}

double thd_db(const Samples& x, double sample_rate, double fundamental_hz) {
    if (x.empty() || !valid_sample_rate(sample_rate)) return 0.0;
    if (!std::isfinite(fundamental_hz) || !(fundamental_hz > 0.0)) return 0.0;
    // 5 次谐波必须仍在 Nyquist 以下，否则"谐波功率"没有物理意义。
    if (!(sample_rate > 2.0 * 5.0 * fundamental_hz)) return 0.0;
    if (!all_finite(x)) return 0.0;

    const double fund_power = std::norm(dft_at(x, sample_rate, fundamental_hz));
    if (!(fund_power > 0.0) || !std::isfinite(fund_power)) return 0.0;

    double harmonic_power = 0.0;
    for (int h = 2; h <= 5; ++h) {
        const double p = std::norm(
            dft_at(x, sample_rate, static_cast<double>(h) * fundamental_hz));
        harmonic_power += p;
    }

    // 谐波严格为 0 时返回 -300 dB（log10(0) 是 -inf，写进报告/JSON 会出事）。
    const double ratio = harmonic_power / fund_power;
    if (!(ratio > 0.0)) return -300.0;
    return std::max(-300.0, 10.0 * std::log10(ratio));
}

double sinad_db(const Samples& x, double sample_rate, double fundamental_hz) {
    if (x.empty() || !valid_sample_rate(sample_rate)) return 0.0;
    if (!std::isfinite(fundamental_hz) || !(fundamental_hz > 0.0)) return 0.0;
    if (!(sample_rate > 2.0 * fundamental_hz)) return 0.0;
    if (!all_finite(x)) return 0.0;

    const std::size_t n = x.size();
    double            sum      = 0.0;
    double            sum_sq   = 0.0;
    for (float v : x) {
        const double d = static_cast<double>(v);
        sum += d;
        sum_sq += d * d;
    }
    const double total_power = sum_sq / static_cast<double>(n);
    if (!(total_power > 0.0)) return 0.0;  // 全零 / 无信号

    const double mean = sum / static_cast<double>(n);
    const double dc_power = mean * mean;
    const double ac_power = total_power - dc_power;
    if (!(ac_power > 0.0)) return 0.0;  // 只有直流 = 没有交流信号

    // 实信号：正频率 bin 只占一半能量，双边合并后与总功率同一尺度。
    const double fund_power = 2.0 * std::norm(dft_at(x, sample_rate, fundamental_hz)) /
                              (static_cast<double>(n) * static_cast<double>(n));
    // 纯直流在 DFT 里的残余只有浮点舍入量级（相对功率 ~1e-33），按"没有信号"处理。
    if (!(fund_power > 1e-20 * total_power) || !std::isfinite(fund_power)) return 0.0;

    const double noise_power = ac_power - fund_power;

    // 纯单音（矩形窗、整数周期）时噪声只剩舍入误差，SINAD 在数学上无穷大；
    // 给一个有限上界，避免 inf 继续传播。
    if (!(noise_power > 0.0)) return 200.0;

    const double ratio = fund_power / noise_power;
    if (!(ratio > 0.0)) return 0.0;
    return std::max(-300.0, 10.0 * std::log10(ratio));
}

}  // namespace my::dsp
