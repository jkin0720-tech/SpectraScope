// 频率轴映射：把「归一化列位置 t∈[0,1]」换成「相对中心频率的偏移」。
//
// 这是全项目唯一一处口径。频谱（QPainter）、瀑布（着色器与读数）、标记、导出 CSV
// 都必须走这里，否则同一列在两个视图里会显示成两个频率 —— 之前的坑就是两处各写一份。
//
// 复信号：t=0 是 -fs/2，t=1 是 +fs/2（DC 在正中）。
// 实信号：t=0 是 0，t=1 是 +fs/2（单边谱）。
#pragma once

namespace ss {

struct FreqAxis {
    double centerHz = 0.0;
    double sampleRateHz = 0.0;
    bool complexInput = true;

    bool valid() const { return sampleRateHz > 0.0; }
    // 整条轴的宽度：复 = fs，实 = fs/2
    double spanHz() const { return sampleRateHz * (complexInput ? 1.0 : 0.5); }
    // 相对中心频率的偏移（Hz）
    double offsetOfT(double t) const {
        if (!valid()) return 0.0;
        if (complexInput) return (t - 0.5) * sampleRateHz;
        return t * 0.5 * sampleRateHz;
    }
    double frequencyOfT(double t) const { return centerHz + offsetOfT(t); }
    // 反解：给一个绝对频率，落在第几个归一化列位置
    double tOfFrequency(double hz) const {
        if (!valid()) return 0.0;
        const double off = hz - centerHz;
        return complexInput ? off / sampleRateHz + 0.5 : off / (0.5 * sampleRateHz);
    }
};

}  // namespace ss
