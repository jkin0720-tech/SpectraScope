#include "dsp/DspWorker.hpp"

#include <algorithm>
#include <chrono>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace ss {

namespace {
// 待显示行队列上限：1 s 的量。UI 被模态框/文件对话框挡住时按这个上限丢最旧，
// 回到主循环时画面是"最新的一段"，而不是从 30 s 前开始追。
constexpr int kMaxQueuedRows = 60;
using Clock = std::chrono::steady_clock;

double secondsOf(Clock::duration d) {
    return std::chrono::duration<double>(d).count();
}
}  // namespace

DspWorker::~DspWorker() { stop(); }

bool DspWorker::start(std::shared_ptr<SampleReader> src, const SampleFormat& fmt, int fftN,
                      int columns, int64_t hop, int rowsPerSec, int decimFactor) {
    stop();
    if (!src) return false;
    if (!src->streaming() && src->sampleCount() <= 0) return false;
    {
        std::lock_guard<std::mutex> lk(m_);
        src_ = std::move(src);
        fmt_ = fmt;
        complex_ = fmt.isComplex();
        streaming_ = src_->streaming();
        fftN_ = std::max(16, fftN);
        columns_ = std::max(1, columns);
        hop_ = std::max<int64_t>(1, hop);
        rowsPerSec_ = std::clamp(rowsPerSec, 1, 240);
        decim_ = std::max(1, decimFactor);
        decimator_.configure(decim_, complex_);
        total_ = streaming_ ? 0 : src_->sampleCount();
        // 实时流落后 2 s 以上就没必要追了：观众要看的是"现在"
        streamMaxLag_ = hop_ * int64_t(rowsPerSec_) * 2;
        ana_ = std::make_unique<SpectrumAnalyzer>(fftN_, columns_);
        const int64_t needOut = std::max<int64_t>(hop_, int64_t(fftN_));
        chunk_.assign(size_t(needOut) * size_t(complex_ ? 2 : 1) + 16, 0.f);
        if (decim_ > 1)
            raw_.assign(size_t(decimator_.inputFor(needOut)) * size_t(complex_ ? 2 : 1) + 16, 0.f);
        else
            raw_.clear();
        row_.assign(size_t(columns_), 0);
        rowsQ_.clear();
        latest_ = FrameSnapshot{};
        haveFrame_ = false;
        pos_ = 0;
        rows_ = 0;
        seq_ = 0;
        costMsSum_ = 0.0;
        costCount_ = 0;
        health_.reset(complex_);
        healthTick_ = 0;
        healthOut_ = HealthSnapshot{};
        healthDirty_ = false;
        dropped_.store(0);
        behind_.store(0.0);
        rowsOut_.store(0);
        posOut_.store(0);
        atEnd_.store(false);
        ioError_.store(false);
        pendingSeek_.store(-1);
        inSample_.store(-1);
        outSample_.store(-1);
        speed_.store(1.0);
        rateT0_ = 0.0;
        rateRows0_ = 0;
        measured_ = 0.0;
    }
    running_.store(true);
    playing_.store(false);
    th_ = std::thread([this] { loop(); });
    return true;
}

void DspWorker::stop() {
    if (!running_.exchange(false)) {
        if (th_.joinable()) th_.join();
        return;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
}

void DspWorker::setPlaying(bool on) {
    playing_.store(on);
    wake_.store(true);
    cv_.notify_all();
}

void DspWorker::primeOne() {
    primeLeft_.store(1);
    cv_.notify_all();   // 唤醒在暂停里等的那条线程
}

void DspWorker::setSpeed(double x) {
    speed_.store(std::clamp(x, 0.25, 4.0));
    wake_.store(true);
    cv_.notify_all();
}

void DspWorker::setBounds(int64_t inSample, int64_t outSample) {
    inSample_.store(inSample);
    outSample_.store(outSample);
    wake_.store(true);
    cv_.notify_all();
}

void DspWorker::seek(int64_t sample) {
    pendingSeek_.store(std::max<int64_t>(0, sample));
    atEnd_.store(false);
    wake_.store(true);
    cv_.notify_all();
}

void DspWorker::clearRows() {
    std::lock_guard<std::mutex> lk(m_);
    rowsQ_.clear();
}

bool DspWorker::takeFrame(FrameSnapshot* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(m_);
    if (!haveFrame_) return false;
    latest_.colDb.swap(out->colDb);
    latest_.colPow.swap(out->colPow);
    out->seq = latest_.seq;
    out->rowIndex = latest_.rowIndex;
    out->posSample = latest_.posSample;
    out->fftN = latest_.fftN;
    out->columns = latest_.columns;
    out->binsPerCol = latest_.binsPerCol;
    out->dbMin = latest_.dbMin;
    out->dbMax = latest_.dbMax;
    out->noiseDb = latest_.noiseDb;
    out->peakDb = latest_.peakDb;
    out->peakCol = latest_.peakCol;
    out->valid = latest_.valid;
    haveFrame_ = false;
    return true;
}

bool DspWorker::takeHealth(HealthSnapshot* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(m_);
    if (!healthDirty_) return false;
    *out = healthOut_;
    healthDirty_ = false;
    return true;
}

bool DspWorker::popRow(RowSlice* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(m_);
    if (rowsQ_.empty()) return false;
    *out = std::move(rowsQ_.front());
    rowsQ_.pop_front();
    return true;
}

int DspWorker::pendingRows() const {
    std::lock_guard<std::mutex> lk(m_);
    return int(rowsQ_.size());
}

double DspWorker::measuredRate() const {
    std::lock_guard<std::mutex> lk(m_);
    return measured_;
}

double DspWorker::avgRowCostMs() const {
    std::lock_guard<std::mutex> lk(m_);
    return costCount_ > 0 ? costMsSum_ / double(costCount_) : 0.0;
}

DspWorker::Step DspWorker::produceOnce() {
    // seek 请求优先于一切：换位置、丢掉旧行、从新位置重新计节奏
    const int64_t seekTo = pendingSeek_.exchange(-1);
    if (seekTo >= 0) {
        pos_ = seekTo;
        atEnd_.store(false);
        // 换位置了：健康统计不能把两段数据混在一起算（seek 前是文件头、seek 后是尾段）
        health_.clear();
        healthTick_ = 0;
        std::lock_guard<std::mutex> lk(m_);
        rowsQ_.clear();
    }

    const int64_t in = inSample_.load();
    const int64_t out = outSample_.load();
    const int64_t start = in >= 0 ? std::min(in, total_) : 0;
    const int64_t stop = out > 0 ? std::min(out, total_) : total_;
    const int64_t chunkLen = std::max<int64_t>(hop_, int64_t(fftN_));
    const size_t comps = complex_ ? 2 : 1;
    // 抽取后要 chunkLen 个样本，就得读 decim 倍的原始样本（外加滤波器余量）。
    // 所有边界判断都按这个原始跨度算，否则 20 MS/s 会在最后几行读越界。
    const int64_t rawNeed = decim_ > 1 ? decimator_.inputFor(chunkLen) : chunkLen;

    if (streaming_) {
        // 实时源没有"总长"，只有"采集端写到哪了"。起播贴着最新，落后超过 2 s
        // 也直接跳过去——追旧数据的画面只会比现实越来越晚（文档 4.8 实时流）。
        const int64_t avail = src_->availableSamples();
        if (pos_ == 0 || avail - pos_ > streamMaxLag_)
            pos_ = std::max<int64_t>(0, avail - rawNeed);
        if (pos_ + rawNeed > avail) return Step::NoData;
    } else {
        if (pos_ < start) pos_ = start;
        // 入/出点：播放只在 [in, out) 里走，出了区间按循环与否决定绕回入点还是停住
        if (pos_ + rawNeed > stop) {
            if (!loop_.load()) return Step::End;
            pos_ = start;
            if (pos_ + rawNeed > stop) return Step::End;   // 区间里装不下一帧
        }
    }

    if (size_t(chunkLen) * comps + 16 > chunk_.size())
        chunk_.assign(size_t(chunkLen) * comps + 16, 0.f);
    // 读进来 →（可选）多相抽取 → 取最后 fftN 个点做窗/FFT
    int64_t have = 0;
    if (decim_ > 1) {
        if (size_t(rawNeed) * comps + 16 > raw_.size())
            raw_.assign(size_t(rawNeed) * comps + 16, 0.f);
        const int64_t rawGot = src_->readSamples(pos_, rawNeed, raw_.data(), raw_.size());
        have = decimator_.process(raw_.data(), rawGot, chunk_.data(), chunkLen);
    } else {
        have = src_->readSamples(pos_, chunkLen, chunk_.data(), chunk_.size());
    }
    if (have < int64_t(fftN_)) {
        if (streaming_) return Step::NoData;   // 采集端还没攒够一帧，下一拍再来
        // 尾部不足一帧：回到入点再试一次；下一轮如果还是不够就按"到头"收尾
        if (have <= 0 && pos_ < total_) ioError_.store(true);
        pos_ = start;
        return Step::End;
    }
    const float* at = chunk_.data() + size_t(have - int64_t(fftN_)) * comps;
    if (!ana_->process(at, fftN_, complex_, row_.data())) return Step::End;

    const int64_t rowIdx = rows_ + 1;
    // 行推进按原始采样率算：抽取只改"用多少样本做一帧"，不改时间轴
    pos_ += hop_ * decim_;
    ++rows_;
    {
        std::lock_guard<std::mutex> lk(m_);
        RowSlice rs;
        rs.rowIndex = rowIdx;
        rs.data = row_;   // 2048 B/行，60 行/s 也就 120 KB/s
        rowsQ_.push_back(std::move(rs));
        while (int(rowsQ_.size()) > kMaxQueuedRows) {
            rowsQ_.pop_front();
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }

        // latest-wins：UI 没取走就覆盖，不排队
        latest_.seq = ++seq_;
        latest_.rowIndex = rowIdx;
        latest_.posSample = pos_;
        latest_.fftN = fftN_;
        latest_.columns = columns_;
        latest_.binsPerCol = ana_->binsPerColumn();
        latest_.colDb = ana_->columnDb();
        latest_.colPow = ana_->columnPower();
        latest_.dbMin = ana_->dbMin();
        latest_.dbMax = ana_->dbMax();
        latest_.noiseDb = ana_->noiseFloorDb();
        latest_.peakDb = ana_->framePeakDb();
        latest_.peakCol = ana_->peakColumn();
        latest_.valid = true;
        haveFrame_ = true;
    }

    posOut_.store(pos_);
    rowsOut_.store(rows_);

    // 数据健康：每 15 行（60 行/s 下 0.25 s）把这一帧的样本过一遍统计。
    // 不每行都算有两个理由：一是省（196608 样本 × 5 次乘加），二是抖动更小；
    // 0.25 s 一次的刷新率，人眼看卡片已经足够跟手。
    // 第一行必产一次：打开即暂停时只 primeOne 一帧，若还按"每 15 行"等，
    // 右栏健康卡会一直停在"—／等数据…"——那是暂停态最常见的一屏。
    if (++healthTick_ >= 15 || rows_ == 1) {
        healthTick_ = 0;
        health_.feed(at, int64_t(fftN_) * int64_t(comps));
        {
            std::lock_guard<std::mutex> lk(m_);
            healthOut_ = health_.snapshot();
            healthDirty_ = true;
        }
    }

    // 实测行速率：0.5 s 一个滑窗（第一行就起算，窗口没满时沿用上次值）。
    // 用「rows_ 除以自上次重置以来的秒数」而不是除以启动至今，否则跑久了会被
    // 早期几秒的低速拖住，读数看着像"掉速"。
    const double now = secondsOf(Clock::now().time_since_epoch());
    std::lock_guard<std::mutex> lk(m_);
    if (rateT0_ <= 0.0) rateT0_ = now;
    if (now - rateT0_ >= 0.5) {
        measured_ = double(rows_ - rateRows0_) / (now - rateT0_);
        rateT0_ = now;
        rateRows0_ = rows_;
    }
    return Step::Produced;
}

void DspWorker::loop() {
    // Windows 默认系统定时器精度 15.6 ms，60 行/s 的 16.67 ms 周期会被量化成
    // 16/31 ms 两种跳法，长跑平均掉到 58 行/s。这里把本线程的等待精度提到 1 ms。
#ifdef _WIN32
    timeBeginPeriod(1);
    struct PeriodGuard {
        ~PeriodGuard() { timeEndPeriod(1); }
    } periodGuard;
#endif
    auto next = Clock::now();
    while (running_.load(std::memory_order_relaxed)) {
        {
            std::unique_lock<std::mutex> lk(m_);
            const bool prime = !playing_.load() && primeLeft_.load() > 0;
            if (!playing_.load() && !prime) {
                cv_.wait(lk, [this] {
                    return !running_.load() || playing_.load() || primeLeft_.load() > 0;
                });
                next = Clock::now();
                continue;
            }
            if (prime) {
                // 首帧：不进节拍等待，直接产一行下去；primeLeft_ 在锁里减，避免重复消费
                primeLeft_.fetch_sub(1);
                lk.unlock();
                if (!running_.load()) break;
                produceOnce();
                next = Clock::now();
                continue;
            }
            if (atEnd_.load()) {
                cv_.wait(lk, [this] {
                    return !running_.load() || !atEnd_.load() || wake_.load();
                });
                wake_.store(false);
                next = Clock::now();
                continue;
            }
            // 到点再产一行；seek/pause/变速会 notify 打断这一等
            if (cv_.wait_until(lk, next, [this] {
                    return !running_.load() || wake_.load() || !playing_.load();
                })) {
                if (!running_.load()) break;
                wake_.store(false);
                next = Clock::now();
                continue;
            }
            if (!running_.load()) break;
        }

        const auto t0 = Clock::now();
        const Step st = produceOnce();
        const double costMs = secondsOf(Clock::now() - t0) * 1000.0;
        {
            std::lock_guard<std::mutex> lk(m_);
            costMsSum_ += costMs;
            if (++costCount_ > 60) {
                costMsSum_ *= 0.5;
                costCount_ /= 2;
            }
        }

        if (st == Step::NoData) {
            // 实时源还没攒够一帧：不置 atEnd、不记欠账，短睡一下再看
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            next = Clock::now();
            continue;
        }
        if (st == Step::End) {
            if (!loop_.load()) {
                atEnd_.store(true);
                playing_.store(false);
            }
            next = Clock::now();
            continue;
        }

        const double rate = std::max(1.0, double(rowsPerSec_) * speed_.load());
        const auto period = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / rate));
        // Windows 的 wait_until 精度是 1 ms（timeBeginPeriod(1) 后最小），16.67 ms
        // 会被向上取整成 17 ms，长跑就恒等于 58.8 行/s——单行成本再降也上不去。
        // 这里提前 0.4 ms 抵消取整损失，长期平均回到 60。
        next += period - std::chrono::microseconds(400);
        const auto now = Clock::now();
        if (next < now) {
            // 落后就不补：把欠账记在状态栏（文档 4.4「不补帧」），节奏对齐到当下
            const double lagRows = secondsOf(now - next) * rate;
            behind_.store(behind_.load() + lagRows);
            next = now;
        }
    }
}

}  // namespace ss
