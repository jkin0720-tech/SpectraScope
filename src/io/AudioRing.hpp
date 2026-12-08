// 声卡采集 → DSP 线程之间的环形缓冲（单声道 float，SPSC）。
//
// 生产者是 winmm 的采集回调（驱动线程），消费者是 DspWorker。容量按秒给：
// 文档 4.8 要求「至少 2 s 缓冲」，因为 UI 阻塞、GC 式分配抖动都可能让消费者
// 停个几百毫秒；写满之后覆盖最旧的并计数——实时场景里旧样本没有保留价值，
// 但丢了多少必须能看见（状态栏「丢 N 行」同源）。
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace ss {

class AudioRing {
public:
    // capacityFrames：环形缓冲能装多少样本（48 kHz 下 2 s = 96000）
    void reset(int64_t capacityFrames) {
        std::lock_guard<std::mutex> lk(m_);
        const int64_t cap = std::max<int64_t>(1, capacityFrames);
        buf_.assign(size_t(cap), 0.f);
        cap_ = cap;
        w_ = 0;
        written_ = 0;
    }

    // 生产者：追加 n 个样本；超过容量的部分覆盖最旧的
    void write(const float* pcm, int64_t n) {
        if (!pcm || n <= 0) return;
        std::lock_guard<std::mutex> lk(m_);
        if (buf_.empty()) return;
        if (n >= cap_) {
            // 一次写超过整圈：前面 n-cap_ 个从未进环，但要计入写入总量
            // （丢样本数 = written_ - cap_）。w_ 必须跟着前进，才能保持
            // 「绝对样本号 k 落在 buf[k % cap_]」这条不变式。
            const int64_t skip = n - cap_;
            written_ += skip;
            w_ = (w_ + skip) % cap_;
            pcm += skip;
            n = cap_;
        }
        const int64_t first = std::min(n, cap_ - w_);
        std::memcpy(buf_.data() + w_, pcm, size_t(first) * sizeof(float));
        if (n > first) std::memcpy(buf_.data(), pcm + first, size_t(n - first) * sizeof(float));
        written_ += n;
        w_ = (w_ + n) % cap_;
    }

    // 消费者：从绝对样本号 first 起读 n 个；返回实际读到几个（被覆盖的部分读不到）
    int64_t read(int64_t first, int64_t n, float* out, int64_t capOut) const {
        if (!out || n <= 0) return 0;
        std::lock_guard<std::mutex> lk(m_);
        if (buf_.empty()) return 0;
        const int64_t oldest = std::max<int64_t>(0, written_ - cap_);
        int64_t begin = std::max(first, oldest);
        const int64_t end = std::min(first + n, written_);
        if (begin >= end) return 0;
        const int64_t want = std::min(end - begin, capOut);
        int64_t done = 0;
        while (done < want) {
            const int64_t idx = (begin + done) % cap_;
            const int64_t run = std::min(want - done, cap_ - idx);
            std::memcpy(out + done, buf_.data() + idx, size_t(run) * sizeof(float));
            done += run;
        }
        return done;
    }

    int64_t framesWritten() const {
        std::lock_guard<std::mutex> lk(m_);
        return written_;
    }
    int64_t framesDropped() const {
        std::lock_guard<std::mutex> lk(m_);
        // 被覆盖的样本数就是「写过的总量 - 还留得下的部分」，不用另外累加
        return std::max<int64_t>(0, written_ - cap_);
    }
    int64_t capacity() const {
        std::lock_guard<std::mutex> lk(m_);
        return cap_;
    }
    int64_t available() const {   // 现在能读多少（不清空，只是写入总量与容量的较小者）
        std::lock_guard<std::mutex> lk(m_);
        return std::min<int64_t>(written_, cap_);
    }

private:
    mutable std::mutex m_;
    std::vector<float> buf_;
    int64_t cap_ = 0;
    int64_t w_ = 0;
    int64_t written_ = 0;
};

}  // namespace ss
