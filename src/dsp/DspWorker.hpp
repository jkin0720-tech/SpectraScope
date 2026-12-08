// DSP 线程（文档 4.4 的「UI 线程绝不 FFT、绝不读文件」）。
//
// 一个线程就够：M0-1 实测整帧 P99 65.7 µs，60 行/s 只占 0.4% 核，瓶颈从来不在 FFT，
// 而在「UI 线程既要跑 FFT 又要重绘」这件事本身。线程化把这两件事拆开后：
//   · 行速率由 worker 自己的单调时钟驱动，不再受 UI 定时器抖动/重绘卡顿影响；
//   · UI 只取「最新一帧」与「待显示的行」，慢一帧就丢一帧（latest-wins），不补不算账。
// 输出两条有界通道，满了就丢最旧的并计数（状态栏可见，见文档 4.4 背压策略）。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include "core/SampleFormat.hpp"
#include "dsp/DataHealth.hpp"
#include "dsp/Decimator.hpp"
#include "dsp/FrameSnapshot.hpp"
#include "dsp/SpectrumAnalyzer.hpp"
#include "io/FlatFileSource.hpp"
#include "io/SampleReader.hpp"

namespace ss {

class DspWorker {
public:
    DspWorker() = default;
    ~DspWorker();
    DspWorker(const DspWorker&) = delete;
    DspWorker& operator=(const DspWorker&) = delete;

    // 启动：src 由调用方共享持有（readSamples 内部加锁）；hop = 每行推进的样本数（原始采样率）。
    // 文件源与声卡源同一条入口：streaming() 的源自动走实时分支（不循环、不 seek）。
    // decimFactor > 1 时先多相抽取再 FFT（20 MS/s 让 hop 超 FFT 上限时用，见 Decimator.hpp）。
    bool start(std::shared_ptr<SampleReader> src, const SampleFormat& fmt, int fftN,
               int columns, int64_t hop, int rowsPerSec, int decimFactor = 1);
    // 停止并 join；可重复调用。析构里也会调。
    void stop();
    bool running() const { return running_.load(std::memory_order_relaxed); }

    // ---- 控制（线程安全，随时可调）----
    void setPlaying(bool on);
    bool playing() const { return playing_.load(std::memory_order_relaxed); }
    // 暂停状态下也要能"出一帧"：打开文件后默认不播，但屏幕上不能是一张白纸。
    // 只产一行（一帧谱 + 一行瀑布）就停，不动播放状态。
    void primeOne();
    void setLoop(bool on) { loop_.store(on, std::memory_order_relaxed); }
    // 只改"每秒出多少行"；每行推进的样本数不变（与 setSpeed 的语义一致）
    void setSpeed(double x);
    void setBounds(int64_t inSample, int64_t outSample);
    void seek(int64_t sample);   // 下一行从该样本开始；旧画面行会被丢掉
    void clearRows();            // 丢掉还没上屏的旧行（seek 之后不要画上一段的位置）

    // ---- 取结果（只在 UI 线程调）----
    bool takeFrame(FrameSnapshot* out);   // 有新帧才 true，取走即清标记
    bool popRow(RowSlice* out);           // 取一行；没有返回 false
    int pendingRows() const;
    int64_t rowsProduced() const { return rowsOut_.load(std::memory_order_relaxed); }
    int64_t posSample() const { return posOut_.load(std::memory_order_relaxed); }
    uint64_t droppedRows() const { return dropped_.load(std::memory_order_relaxed); }
    double behindRows() const { return behind_.load(std::memory_order_relaxed); }
    double measuredRate() const;          // 最近约 1 s 的实测行/s
    bool atEnd() const { return atEnd_.load(std::memory_order_relaxed); }
    bool ioError() const { return ioError_.load(std::memory_order_relaxed); }
    // 流式源（声卡）：没有"文件尾"，也不接受 seek/入出点
    bool streaming() const { return streaming_; }
    // 单行 DSP 耗时（最近 60 行均值，ms）——UI 线程预算之外，但仍值得看见
    double avgRowCostMs() const;

    // 数据健康快照（削波/直流/IQ 不平衡/直方图）。worker 每 15 行更新一次，
    // 有新版才返回 true；启动与 seek 后计数清零，不会把两段数据混着算。
    bool takeHealth(HealthSnapshot* out);

private:
    // 一拍的三种结果：出一行 / 数据还没到（流式源）/ 到头（文件源且不循环）
    enum class Step { Produced, NoData, End };

    void loop();
    Step produceOnce();

    mutable std::mutex m_;
    std::condition_variable cv_;
    std::thread th_;
    std::atomic<bool> running_{false};
    std::atomic<bool> playing_{false};
    std::atomic<int> primeLeft_{0};   // >0：暂停中也产这么多行（打开文件时的首帧）
    std::atomic<bool> loop_{true};
    std::atomic<bool> atEnd_{false};
    std::atomic<bool> ioError_{false};
    std::atomic<bool> wake_{false};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<double> behind_{0.0};
    std::atomic<int64_t> rowsOut_{0};
    std::atomic<int64_t> posOut_{0};
    std::atomic<int64_t> pendingSeek_{-1};
    std::atomic<int64_t> inSample_{-1};
    std::atomic<int64_t> outSample_{-1};
    std::atomic<double> speed_{1.0};

    // 以下只在 start 之前定、之后只读（除 pos_ 由 worker 独占写）
    std::shared_ptr<SampleReader> src_;
    SampleFormat fmt_;
    bool complex_ = true;
    bool streaming_ = false;
    int fftN_ = 32768;
    int columns_ = 2048;
    int64_t hop_ = 1;
    int rowsPerSec_ = 60;
    int64_t total_ = 0;
    int64_t streamMaxLag_ = 0;   // 流式源落后超过这么多样本就直接贴到最新（≈2 s）
    int decim_ = 1;              // 多相抽取因子（1 = 不抽）
    Decimator decimator_;

    // worker 线程私有
    int64_t pos_ = 0;
    int64_t rows_ = 0;
    uint64_t seq_ = 0;
    std::unique_ptr<SpectrumAnalyzer> ana_;
    std::vector<float> chunk_;
    std::vector<float> raw_;     // 抽取前的原始样本（只在 decim_ > 1 时用）
    std::vector<uint8_t> row_;
    double costMsSum_ = 0.0;
    int costCount_ = 0;
    DataHealth health_;          // worker 线程私有：只在 produceOnce 里动
    int healthTick_ = 0;

    // 输出缓冲（m_ 保护）
    std::deque<RowSlice> rowsQ_;
    FrameSnapshot latest_;
    bool haveFrame_ = false;
    HealthSnapshot healthOut_;
    bool healthDirty_ = false;

    // 实测行速率窗口
    double rateT0_ = 0.0;
    int64_t rateRows0_ = 0;
    double measured_ = 0.0;
    double rateStampMs_ = 0.0;
};

}  // namespace ss
