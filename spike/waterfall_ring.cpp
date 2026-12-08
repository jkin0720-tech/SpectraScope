// M0-4 / M0-6 spike：瀑布纹理环 + 行压缩金字塔的验收壳。
//
// GL 侧（纹理环、金字塔上传、着色器、PBO/fence、回读）已经抽到
// src/render/WaterfallRenderer.*，这里只剩三件事：造数据、驱动渲染器、出报告。
//
// 运行模式：
//   waterfall_ring.exe --seconds 8                合成数据，跑 8 s 出统计
//   waterfall_ring.exe --file xxx.sigmf-meta      文件模式（真实/仿真 IQ）
//   waterfall_ring.exe --compress-test            金字塔 A/B 定量对比（自动退出）
//
// M0-6 判据：同一份历史，金字塔关（着色器 8 采样上限）vs 金字塔开，
// 统计「每 40 行才出现一次的窄带突发」在 600 s 全历史视图里的可见比例。

#include <QApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QOpenGLWidget>
#include <QStringList>
#include <QSurfaceFormat>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "core/SampleFormat.hpp"
#include "io/FlatFileSource.hpp"
#include "render/WaterfallRenderer.hpp"

extern "C" {
#include "pocketfft.h"
}

using namespace ss;

namespace {

constexpr int kColumns = 2048;
constexpr int kRowsPerSec = 60;
constexpr int kHistorySec = 600;
constexpr int kHtile = 4096;
constexpr int kHistoryRows = kHistorySec * kRowsPerSec;   // 36000
constexpr int kLevels = 7;
constexpr float kDbMin = -120.f;
constexpr float kDbMax = -20.f;

struct Sample {
    double p50 = 0, p99 = 0, max = 0, mean = 0;
};

Sample summarize(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto at = [&](double q) { return v[std::min(v.size() - 1, size_t(q * (v.size() - 1) + 0.5))]; };
    return {at(0.50), at(0.99), v.back(), sum / double(v.size())};
}

std::string toUtf8Std(const QString& s) {
    const QByteArray b = s.toUtf8();
    return std::string(b.constData(), size_t(b.size()));
}

}  // namespace

class WaterfallSpike : public QOpenGLWidget {
public:
    WaterfallSpike(int seconds, QString shot, QWidget* parent = nullptr)
        : QOpenGLWidget(parent), seconds_(seconds), shot_(std::move(shot)), gl_(makeConfig()) {
        setWindowTitle("SpectraScope · M0-4/M0-6 瀑布 spike");
        resize(1280, 760);
    }

    int exitCode() const { return exitCode_; }

public:
    bool prefill_ = true;
    QString filePath_;
    QString fileFormat_;
    bool fileMode_ = false;
    bool compressTest_ = false;

    ~WaterfallSpike() override {
        if (context() && context()->isValid()) {
            makeCurrent();
            gl_.release();
            if (plan_) {
                destroy_cfft_plan(plan_);
                plan_ = nullptr;
            }
            doneCurrent();
        }
    }

protected:
    void initializeGL() override {
        QString err;
        if (!gl_.initialize(&err)) {
            std::printf("FATAL: %s\n", qPrintable(err));
            exitCode_ = 1;
            QTimer::singleShot(0, this, [this] { close(); });
            return;
        }
        std::printf("GL  : %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));

        row_.resize(kColumns);

        if (fileMode_) {
            if (!openFile(true)) {
                exitCode_ = 1;
                QTimer::singleShot(0, this, [this] { close(); });
                return;
            }
        } else if (prefill_) {
            QElapsedTimer pt;
            pt.start();
            for (int64_t r = 0; r < kHistoryRows; ++r) {
                if (compressTest_)
                    generateNeedleRow(r);
                else
                    generateRow(r);
                gl_.pushRow(row_.data(), r, false);   // 预填不设 fence
            }
            glFinish();
            headRow_ = kHistoryRows;
            std::printf("预填历史: %lld 行，纹理共 %d 层瓦片，耗时 %.0f ms\n", (long long)kHistoryRows,
                        gl_.totalTiles(), double(pt.nsecsElapsed()) / 1e6);
            std::fflush(stdout);
        }
        gen_.seed(20261205);
        clock_.start();

        if (compressTest_) {
            QTimer::singleShot(0, this, [this] { runCompressTest(); });
            return;
        }

        auto* tick = new QTimer(this);
        connect(tick, &QTimer::timeout, this, [this] { onTick(); });
        tick->start(1000 / kRowsPerSec);
        QTimer::singleShot(seconds_ * 1000, this, [this] { finish(); });
    }

    void resizeGL(int w, int h) override { viewport_ = QSize(w, h); }

    void paintGL() override {
        if (exitCode_ != 0) return;
        QElapsedTimer t;
        t.start();
        glClearColor(0.02f, 0.03f, 0.04f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        gl_.draw(drawParams());
        frameUs_.push_back(double(t.nsecsElapsed()) / 1000.0);
        ++frames_;
    }

private:
    static WaterfallConfig makeConfig() {
        WaterfallConfig c;
        c.columns = kColumns;
        c.rowsPerSecond = kRowsPerSec;
        c.historySeconds = kHistorySec;
        c.tileRows = kHtile;
        c.levels = kLevels;
        return c;
    }

    WaterfallDrawParams drawParams() const {
        WaterfallDrawParams p;
        p.widthPx = int(viewport_.width() * devicePixelRatio());
        p.heightPx = int(viewport_.height() * devicePixelRatio());
        p.headRow = headRow_;
        const float cap = fileMode_ ? std::min(float(kHistoryRows), float(headRow_))
                                    : float(kHistoryRows);
        p.rowsVisible = std::max(1.f, cap);
        p.maxRowsPerPixel = 64.f;
        return p;
    }

    void onTick() {
        if (exitCode_ != 0) return;
        if (!context() || !context()->isValid()) return;
        if (fileMode_) {
            if (!rowFromFile()) return;
        } else {
            generateRow(headRow_);
        }
        makeCurrent();
        QElapsedTimer ut;
        ut.start();
        gl_.pushRow(row_.data(), headRow_);
        uploadUs_.push_back(double(ut.nsecsElapsed()) / 1000.0);
        doneCurrent();

        ++headRow_;
        ++rowsWritten_;
        if (headRow_ > kHistoryRows && headRow_ % kHtile == 0) ++wraps_;
        update();
    }

    // ---- 文件模式：文件 → 每行一次 FFT ----
    bool openFile(bool verbose) {
        fileMode_ = true;
        src_ = std::make_unique<FlatFileSource>();
        std::string err;
        if (!src_->open(toUtf8Std(filePath_), err)) {
            std::printf("打开文件失败: %s\n", err.c_str());
            return false;
        }
        if (!src_->isWav() && !src_->isSigMf()) {
            const auto t = SampleFormat::typeFromSigMf(toUtf8Std(fileFormat_));
            if (!t) {
                std::printf("raw 文件需要 --format（如 --format ci16）\n");
                return false;
            }
            SampleFormat f;
            f.type = *t;
            if (!src_->setFormat(f, err) && src_->sampleCount() == 0) {
                std::printf("参数不适用: %s\n", err.c_str());
                return false;
            }
        }

        const double sr = src_->sampleRateHz();
        hop_ = sr > 0 ? int64_t(sr / kRowsPerSec) : int64_t(src_->sampleCount() / 600);
        if (hop_ <= 0) hop_ = 1;
        fftN_ = 32768;
        while (fftN_ > 1024 && fftN_ > hop_ * 2) fftN_ >>= 1;
        while ((fftN_ / 2) % kColumns != 0 && fftN_ < 65536) fftN_ <<= 1;

        plan_ = make_cfft_plan(fftN_);
        fftBuf_.assign(size_t(2) * fftN_, 0.0);
        fftWin_.resize(fftN_);
        {
            const double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
            for (int i = 0; i < fftN_; ++i) {
                const double t = 2.0 * M_PI * i / (fftN_ - 1);
                fftWin_[size_t(i)] = a0 - a1 * std::cos(t) + a2 * std::cos(2 * t) - a3 * std::cos(3 * t);
            }
        }
        iq_.assign(size_t(hop_ + fftN_) * 2, 0.0f);
        filePos_ = 0;

        if (verbose) {
            std::printf("文件模式: %s | %s | fs=%.0f Hz | 样本 %lld | hop=%lld | FFT=%d（%d bin/列）\n",
                        src_->path().c_str(),
                        src_->isSigMf() ? "SigMF" : (src_->isWav() ? "WAV" : "raw"), sr,
                        (long long)src_->sampleCount(), (long long)hop_, fftN_,
                        (fftN_ / 2) / kColumns);
            std::fflush(stdout);
        }
        return true;
    }

    bool rowFromFile() {
        if (!src_ || !plan_) return false;
        int64_t got = src_->readSamples(filePos_, hop_ + fftN_, iq_.data(), iq_.size());
        if (got < fftN_) {
            filePos_ = 0;
            got = src_->readSamples(0, hop_ + fftN_, iq_.data(), iq_.size());
            if (got < fftN_) return false;
        }

        const int64_t base = std::max<int64_t>(0, got - fftN_);
        const bool isComplex = src_->format().isComplex();
        const int comps = isComplex ? 2 : 1;
        for (int i = 0; i < fftN_; ++i) {
            const int64_t srcIdx = (base + i) * comps;
            const double w = fftWin_[size_t(i)];
            fftBuf_[size_t(2 * i)] = double(iq_[size_t(srcIdx)]) * w;
            fftBuf_[size_t(2 * i + 1)] = isComplex ? double(iq_[size_t(srcIdx + 1)]) * w : 0.0;
        }
        cfft_forward(plan_, fftBuf_.data(), 1.0);

        const int perCol = std::max(1, fftN_ / kColumns);
        const double norm = 1.0 / (double(fftN_) * 0.35875);
        colDb_.resize(size_t(kColumns));
        for (int c = 0; c < kColumns; ++c) {
            float best = -300.f;
            for (int b = 0; b < perCol; ++b) {
                int k = c * perCol + b - fftN_ / 2;
                if (k < 0) k += fftN_;
                const double re = fftBuf_[size_t(2 * k)], im = fftBuf_[size_t(2 * k + 1)];
                const float db =
                    float(20.0 * std::log10(std::sqrt(re * re + im * im) * norm + 1e-20));
                if (db > best) best = db;
            }
            colDb_[size_t(c)] = best;
        }

        // 自动量程：1%/99% 分位 + 200 ms 指数平滑
        {
            std::vector<float> tmp = colDb_;
            const size_t lo = size_t(0.01 * double(tmp.size()));
            const size_t hi = size_t(0.99 * double(tmp.size()));
            std::nth_element(tmp.begin(), tmp.begin() + long(lo), tmp.end());
            const float p1 = tmp[lo];
            std::nth_element(tmp.begin(), tmp.begin() + long(hi), tmp.end());
            const float p99 = tmp[hi];
            if (!autoRangeInit_) {
                autoMin_ = p1;
                autoMax_ = p99;
                autoRangeInit_ = true;
            } else {
                const float k = 0.2f;
                autoMin_ = autoMin_ * (1 - k) + p1 * k;
                autoMax_ = autoMax_ * (1 - k) + p99 * k;
            }
            if (autoMax_ - autoMin_ < 10.f) autoMax_ = autoMin_ + 10.f;
        }
        for (int c = 0; c < kColumns; ++c) {
            const float tt = (colDb_[size_t(c)] - autoMin_) / (autoMax_ - autoMin_);
            row_[size_t(c)] = uint8_t(std::lround(255.f * std::clamp(tt, 0.f, 1.f)));
        }

        filePos_ += hop_;
        return true;
    }

    // 合成一行：噪声底 + 漂移单音 + 周期性宽带突发
    void generateRow(int64_t rowIndex) {
        const double tSec = double(rowIndex) / kRowsPerSec;
        const int tone = int(kColumns / 2 + 300 * std::sin(tSec * 0.7));
        const int wide = int(kColumns / 4 + 200 * std::sin(tSec * 0.23));
        const bool burst = std::fmod(tSec, 7.0) < 0.35;

        std::uniform_real_distribution<float> noise(0.f, 1.f);
        for (int c = 0; c < kColumns; ++c) {
            float db = -95.f - 12.f * noise(gen_);
            const int d = std::abs(c - tone);
            if (d < 3) db = -32.f - 2.f * float(d);
            else if (d < 12) db = -60.f - 2.f * float(d);
            if (burst && std::abs(c - wide) < 90) db += 22.f;
            const float tt = (db - kDbMin) / (kDbMax - kDbMin);
            row_[size_t(c)] = uint8_t(std::lround(255.f * std::clamp(tt, 0.f, 1.f)));
        }
    }

    // M0-6 测试数据：噪声底 + 每 40 行出现一次的强窄带突发（列 900）。
    // 40 与 2 的幂不对齐，正好暴露「只在着色器里合并 8 行」会漏掉突发。
    void generateNeedleRow(int64_t rowIndex) {
        const bool needle = (rowIndex % 40) == 0;
        std::uniform_real_distribution<float> noise(0.f, 1.f);
        for (int c = 0; c < kColumns; ++c) {
            float db = -100.f - 8.f * noise(gen_);
            if (needle && std::abs(c - 900) < 4) db = -30.f;
            const float tt = (db + 110.f) / 80.f;
            row_[size_t(c)] = uint8_t(std::lround(255.f * std::clamp(tt, 0.f, 1.f)));
        }
    }

    // ---- M0-6 A/B ----
    struct AbResult {
        double visibleRatio = 0;
        double frameMs = 0;
    };

    AbResult measure(int level, int maxTaps) {
        AbResult r;
        makeCurrent();
        QElapsedTimer t;
        t.start();
        glClearColor(0.02f, 0.03f, 0.04f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        WaterfallDrawParams p = drawParams();
        p.forceLevel = level;
        p.forceMaxTaps = maxTaps;
        gl_.draw(p);
        glFinish();
        r.frameMs = double(t.nsecsElapsed()) / 1e6;

        const int w = p.widthPx, h = p.heightPx;
        std::vector<uint8_t> px;
        if (!gl_.readPixels(w, h, px)) {
            doneCurrent();
            return r;
        }

        const int cx = int(900.0 / kColumns * w);
        int hit = 0, total = 0;
        for (int y = 0; y < h; ++y) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int x = std::clamp(cx + dx, 0, w - 1);
                const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 4;
                ++total;
                if (px[i] > 150) ++hit;   // LUT 顶端的红通道；噪声底约 30
            }
        }
        r.visibleRatio = double(hit) / std::max(1, total);
        doneCurrent();
        return r;
    }

    void runCompressTest() {
        std::printf("\n-- M0-6 行压缩 A/B（600 s 全历史）--\n");
        const float px = float(viewport_.height()) * float(devicePixelRatio());
        const float rpp = float(kHistoryRows) / std::max(1.f, px);
        std::printf("视口 %d px @DPR %.2f -> %.1f 行/像素（历史 %d 行）\n", viewport_.height(),
                    double(devicePixelRatio()), double(rpp), kHistoryRows);

        AbResult a = measure(0, 8);    // 旧方案：只在着色器里取 8 个采样
        AbResult b = measure(-1, 0);   // 新方案：行金字塔自动选层

        std::printf("旧方案（仅着色器 8 采样）: 突发可见行 %.1f%%，帧 %.2f ms\n",
                    a.visibleRatio * 100, a.frameMs);
        std::printf("新方案（行金字塔 第 %d 层）  : 突发可见行 %.1f%%，帧 %.2f ms\n", gl_.chosenLevel(),
                    b.visibleRatio * 100, b.frameMs);
        std::printf("金字塔显存               : %.1f MB（%d 层瓦片，单层时 %.1f MB）\n",
                    double(gl_.textureBytes()) / 1048576.0, gl_.totalTiles(),
                    double(gl_.textureBytes()) / 1048576.0 / double(gl_.totalTiles()) *
                        double(gl_.pyramid().tilesAtLevel(0)));

        const bool pass = b.visibleRatio > 0.9 && a.visibleRatio < 0.5;
        std::printf("判定                     : %s（新方案 ≥90%% 且旧方案 <50%%）\n",
                    pass ? "PASS" : "FAIL");
        exitCode_ = pass ? 0 : 3;
        std::fflush(stdout);

        if (!shot_.isEmpty()) {
            makeCurrent();
            glClear(GL_COLOR_BUFFER_BIT);
            gl_.draw(drawParams());
            glFinish();
            std::vector<uint8_t> px2;
            if (gl_.readPixels(drawParams().widthPx, drawParams().heightPx, px2))
                savePng(shot_, px2, drawParams().widthPx, drawParams().heightPx);
            doneCurrent();
        }
        close();
    }

    void savePng(const QString& path, const std::vector<uint8_t>& rgba, int w, int h) {
        if (w <= 0 || h <= 0 || rgba.empty()) return;
        QImage img(w, h, QImage::Format_RGBA8888);
        for (int y = 0; y < h; ++y)
            std::memcpy(img.scanLine(y), rgba.data() + size_t(y) * size_t(w) * 4, size_t(w) * 4);
        std::printf("截图                     : %s（%s）\n", qPrintable(path),
                    img.save(path, "PNG") ? "OK" : "失败");
        std::fflush(stdout);
    }

    void finish() {
        if (finished_) return;
        finished_ = true;

        // 冻结快照：判定必须用这一刻的计数，收尾前的空转不能算进来
        const double seconds = double(clock_.elapsed()) / 1000.0;
        const int64_t judgeRows = rowsWritten_;
        const auto fs = summarize(frameUs_);
        const double upP99 = uploadP99();
        const int64_t stalls = gl_.stats().pboStalls;
        const auto& st = gl_.stats();
        const float spanRows = fileMode_ ? std::min(float(kHistoryRows), float(headRow_))
                                         : float(kHistoryRows);

        std::printf("\n-- 配置 --\n");
        std::printf("列数 x 瓦片高             : %d x %d\n", kColumns, kHtile);
        std::printf("金字塔层数 / 总瓦片       : %d / %d\n", gl_.pyramid().levels(), gl_.totalTiles());
        std::printf("强度纹理显存            : %.1f MB（R8；仅 L0 时 %.1f MB）\n",
                    double(gl_.textureBytes()) / 1048576.0,
                    double(gl_.textureBytes()) / 1048576.0 / double(gl_.totalTiles()) *
                        double(gl_.pyramid().tilesAtLevel(0)));
        std::printf("当前视口可见跨度        : %.0f 行 ≈ %.1f s（历史容量 %.0f s，最近一帧选层 L%d）\n",
                    spanRows, spanRows / kRowsPerSec, double(kHistoryRows) / kRowsPerSec,
                    gl_.chosenLevel());

        std::printf("\n-- 运行 --\n");
        std::printf("时长 %.1f s，帧数 %lld，写入行数 %lld，上传 %lld 次，环形回绕 %lld 次\n", seconds,
                    (long long)frames_, (long long)judgeRows, (long long)st.uploads,
                    (long long)wraps_);
        std::printf("实际行速率              : %.1f 行/s（目标 %d）\n",
                    double(judgeRows) / std::max(1e-9, seconds), kRowsPerSec);
        std::printf("帧耗时  P50 %.2f ms  P99 %.2f ms  max %.2f ms  mean %.2f ms\n", fs.p50 / 1000,
                    fs.p99 / 1000, fs.max / 1000, fs.mean / 1000);
        std::printf("行上传  P99 %.1f us（每行摊到各层）\n", upP99);
        if (fileMode_)
            std::printf("自动量程                : %.1f … %.1f dB（1%%/99%% 分位 + 200 ms 平滑）\n",
                        autoMin_, autoMax_);
        std::printf("PBO 同步等待次数        : %lld（%.3f 次/秒）\n", (long long)stalls,
                    double(stalls) / std::max(1e-9, seconds));

        if (!shot_.isEmpty()) {
            makeCurrent();
            glClearColor(0.02f, 0.03f, 0.04f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
            gl_.draw(drawParams());
            glFinish();
            std::vector<uint8_t> px;
            const auto p = drawParams();
            if (gl_.readPixels(p.widthPx, p.heightPx, px)) savePng(shot_, px, p.widthPx, p.heightPx);
            doneCurrent();
        }

        const bool fpsOk = fs.p99 < 20.0 * 1000.0;
        const bool uploadOk = upP99 < 500.0;
        const bool rowsOk = std::abs(double(judgeRows) / std::max(1e-9, seconds) - double(kRowsPerSec)) < 3.0;

        std::printf("\n-- 判定 --\n");
        std::printf("帧率 P99 < 20 ms        : %s（%.2f ms）\n", fpsOk ? "PASS" : "FAIL", fs.p99 / 1000);
        std::printf("行上传 P99 < 500 us     : %s（%.1f us）\n", uploadOk ? "PASS" : "FAIL", upP99);
        std::printf("行速率达标              : %s（%.1f 行/s，%lld 行 / %.1f s）\n",
                    rowsOk ? "PASS" : "FAIL", double(judgeRows) / std::max(1e-9, seconds),
                    (long long)judgeRows, seconds);
        std::printf("结论                    : %s\n",
                    (fpsOk && uploadOk && rowsOk) ? "M0-4 通过，纹理环方案可行"
                                                  : "M0-4 未达标，见上");
        exitCode_ = (fpsOk && uploadOk && rowsOk) ? 0 : 3;
        std::fflush(stdout);
        close();
    }

    double uploadP99() const {
        // 只有一行的样本不够算 P99：渲染器按行给的是平均值，这里用帧内采样近似
        std::vector<double> v = uploadUs_;
        if (v.empty()) return gl_.stats().lastUploadUs;
        return summarize(v).p99;
    }

    int seconds_ = 8;
    QString shot_;
    int exitCode_ = 0;
    bool finished_ = false;
    int64_t rowsWritten_ = 0;
    int64_t wraps_ = 0;
    int64_t frames_ = 0;
    QSize viewport_{1280, 760};
    std::vector<double> frameUs_;
    std::vector<double> uploadUs_;

    ss::WaterfallRenderer gl_;
    std::vector<uint8_t> row_;
    std::mt19937 gen_;

    std::unique_ptr<FlatFileSource> src_;
    std::vector<float> iq_;
    std::vector<double> fftBuf_;
    std::vector<double> fftWin_;
    cfft_plan plan_ = nullptr;
    int64_t filePos_ = 0;
    int64_t hop_ = 33333;
    int fftN_ = 32768;
    std::vector<float> colDb_;
    bool autoRangeInit_ = false;
    float autoMin_ = -120.f;
    float autoMax_ = -20.f;
    QElapsedTimer clock_;
    int64_t headRow_ = 0;

public:
    void setViewport(QSize s) { viewport_ = s; }
};

int main(int argc, char** argv) {
    QSurfaceFormat fmt;
    fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(fmt);

    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);

    int seconds = 8;
    QString shot;
    bool prefill = true;
    bool compressTest = false;
    QString file, fileFormat;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--no-prefill") prefill = false;
        else if (args[i] == "--file" && i + 1 < args.size()) file = args[++i];
        else if (args[i] == "--format" && i + 1 < args.size()) fileFormat = args[++i];
        else if (args[i] == "--seconds" && i + 1 < args.size()) seconds = args[++i].toInt();
        else if (args[i] == "--shot" && i + 1 < args.size()) shot = args[++i];
        else if (args[i] == "--compress-test") compressTest = true;
    }

    WaterfallSpike w(seconds, shot);
    w.prefill_ = prefill;
    w.filePath_ = file;
    w.fileFormat_ = fileFormat;
    w.fileMode_ = !file.isEmpty();
    w.compressTest_ = compressTest;
    w.setWindowFlag(Qt::WindowStaysOnTopHint, true);
    w.show();
    w.raise();
    w.activateWindow();
    app.exec();
    return w.exitCode();
}
