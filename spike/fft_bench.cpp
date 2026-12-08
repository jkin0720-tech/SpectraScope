// M0 spike: measure the real per-frame DSP cost against the budget in doc 6.1.
//
// Budget (doc 6.1): 加窗 + FFT 4096  < 80 µs/帧 ; 归一化 + 检波 + 聚合 < 70 µs/帧
// Target (doc 2.12): 10 MS/s 时 < 35% 总 CPU（8 核），单核不长期 100%
//
// Frame rate facts: hop = N*(1-overlap) = 2048 samples
//   10 MS/s -> 4882.8 frames/s ; 20 MS/s -> 9765.6 frames/s
// So "cores needed" = frames_per_sec * frame_time_us / 1e6.
//
// NOTE: this build links the 2019 C version of pocketfft (double precision).
// The shipping build uses the C++ header version with float -> expect 2-3x faster.
// Everything measured here is therefore a *pessimistic* baseline.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

extern "C" {
#include "pocketfft.h"
}

namespace {

using Clock = std::chrono::steady_clock;

struct Stats {
    double p50, p99, p999, mean, max;
    size_t n;
};

Stats summarize(std::vector<double> v) {
    if (v.empty()) return {0, 0, 0, 0, 0, 0};
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto at = [&](double q) {
        size_t i = static_cast<size_t>(q * (v.size() - 1) + 0.5);
        return v[std::min(i, v.size() - 1)];
    };
    return {at(0.50), at(0.99), at(0.999), sum / v.size(), v.back(), v.size()};
}

// Blackman-Harris 4-term, same family as the default window in doc 4.5.3.
void make_blackman_harris_4term(std::vector<double>& w, int n) {
    const double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
    w.resize(n);
    for (int i = 0; i < n; ++i) {
        double t = 2.0 * M_PI * i / (n - 1);
        w[i] = a0 - a1 * cos(t) + a2 * cos(2 * t) - a3 * cos(3 * t);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const int N = 4096;         // FFT size (doc default)
    const int COLS = 2048;      // display columns (doc default)
    int rounds = 20;            // rounds of one "second of 10 MS/s"
    if (argc > 1) rounds = std::max(1, atoi(argv[1]));
    const int frames_per_round = 4883;  // 10 MS/s, FFT 4096, 50% overlap

    std::vector<double> tmpl(2 * N), buf(2 * N), win;
    make_blackman_harris_4term(win, N);

    // Deterministic test signal: noise + two tones + a weak tone.
    std::mt19937 rng(12345);
    std::normal_distribution<double> gauss(0.0, 0.05);
    for (int i = 0; i < N; ++i) {
        double t = 2.0 * M_PI * i / N;
        tmpl[2 * i] = gauss(rng) + 0.5 * cos(37 * t) + 0.2 * cos(311 * t) + 0.002 * cos(1500 * t);
        tmpl[2 * i + 1] = gauss(rng) + 0.5 * sin(37 * t) + 0.2 * sin(311 * t) + 0.002 * sin(1500 * t);
    }

    std::vector<float> columns(COLS);
    std::vector<double> t_win, t_fft, t_post, t_total;
    t_win.reserve(rounds * frames_per_round);
    t_fft.reserve(rounds * frames_per_round);
    t_post.reserve(rounds * frames_per_round);
    t_total.reserve(rounds * frames_per_round);

    cfft_plan plan = make_cfft_plan(N);
    if (!plan) {
        fprintf(stderr, "cfft_plan creation failed\n");
        return 2;
    }

    // Warm up caches / plan tables so the first frames don't skew P99.
    for (int i = 0; i < 200; ++i) {
        memcpy(buf.data(), tmpl.data(), sizeof(double) * 2 * N);
        for (int k = 0; k < N; ++k) {
            buf[2 * k] *= win[k];
            buf[2 * k + 1] *= win[k];
        }
        cfft_forward(plan, buf.data(), 1.0);
    }

    for (int r = 0; r < rounds; ++r) {
        for (int f = 0; f < frames_per_round; ++f) {
            auto t0 = Clock::now();
            memcpy(buf.data(), tmpl.data(), sizeof(double) * 2 * N);
            for (int k = 0; k < N; ++k) {
                buf[2 * k] *= win[k];
                buf[2 * k + 1] *= win[k];
            }
            auto t1 = Clock::now();
            cfft_forward(plan, buf.data(), 1.0);
            auto t2 = Clock::now();
            // 归一化 + 转 dB + 按显示列聚合（每列取 2 个 bin 的峰值）
            std::fill(columns.begin(), columns.end(), -200.0f);
            const double norm = 1.0 / (N * 0.35875);  // N * CG
            for (int k = 0; k < N / 2; ++k) {
                double re = buf[2 * k], im = buf[2 * k + 1];
                double mag = sqrt(re * re + im * im) * norm;
                float db = static_cast<float>(20.0 * log10(mag + 1e-20));
                float& col = columns[std::min(k / 2, COLS - 1)];
                if (db > col) col = db;
            }
            auto t3 = Clock::now();

            t_win.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
            t_fft.push_back(std::chrono::duration<double, std::micro>(t2 - t1).count());
            t_post.push_back(std::chrono::duration<double, std::micro>(t3 - t2).count());
            t_total.push_back(std::chrono::duration<double, std::micro>(t3 - t0).count());
        }
    }

    destroy_cfft_plan(plan);

    auto report = [](const char* name, const Stats& s, double budget) {
        printf("%-14s P50 %7.1f  P99 %7.1f  P99.9 %7.1f  mean %7.1f  max %7.1f   %s\n",
               name, s.p50, s.p99, s.p999, s.mean, s.max,
               budget > 0 ? (s.p99 <= budget ? "PASS" : "OVER") : "");
    };

    Stats sw = summarize(t_win), sf = summarize(t_fft), sp = summarize(t_post), st = summarize(t_total);
    printf("frames measured: %zu  (N=%d, COLS=%d, pocketfft 2019 C / double)\n\n", st.n, N, COLS);
    report("window+copy", sw, 0);
    report("fft", sf, 0);
    report("normalize+agg", sp, 70.0);
    report("frame total", st, 150.0);

    const double budget_fft = sw.p99 + sf.p99;
    printf("\n-- VS doc budget (6.1) --\n");
    printf("加窗+FFT P99 = %.1f us (预算 80) -> %s\n", budget_fft, budget_fft <= 80.0 ? "PASS" : "OVER");
    printf("归一化+检波+聚合 P99 = %.1f us (预算 70) -> %s\n", sp.p99, sp.p99 <= 70.0 ? "PASS" : "OVER");
    printf("整帧 P99 = %.1f us (预算 150) -> %s\n", st.p99, st.p99 <= 150.0 ? "PASS" : "OVER");

    auto cores = [&](double frames_per_sec, double frame_us) { return frames_per_sec * frame_us / 1e6; };
    const double f10 = 1.0e7 / 2048.0, f20 = 2.0e7 / 2048.0;
    printf("\n-- cores needed (single-thread DSP worker) --\n");
    printf("10 MS/s = %.0f frames/s: mean-based %.2f core, P99-based %.2f core\n", f10,
           cores(f10, st.mean), cores(f10, st.p99));
    printf("20 MS/s = %.0f frames/s: mean-based %.2f core, P99-based %.2f core\n", f20,
           cores(f20, st.mean), cores(f20, st.p99));
    printf("\non 8 cores: 10 MS/s mean = %.1f%% total CPU, 20 MS/s mean = %.1f%% total CPU\n",
           cores(f10, st.mean) * 100.0 / 8.0, cores(f20, st.mean) * 100.0 / 8.0);
    return 0;
}
