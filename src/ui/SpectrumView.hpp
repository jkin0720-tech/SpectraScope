// 频谱视图：功率谱 + 四条迹线 + 网格 + 频率轴 + 噪声底 + 峰值读数卡（文档 2.4 / 3.3.4）。
//
// 这里用 QPainter 而不是 QOpenGLWidget，与文档 4.6「频谱/瀑布用 GL 自绘」有偏差，
// 是有意的取舍：需要的是渐变填充、虚线、轴刻度文字和读数卡，QPainter 上都是一等公民，
// 而 GL 要自己糊文字和渐变。2048 列降到像素宽度再画（每桶取最大，保住窄带尖峰），
// 实测 60 fps 下绘制 < 2 ms。真到 4K/多窗口撑不住时再换 GL 路径（4.12 已规划降级）。
#pragma once

#include <QElapsedTimer>
#include <QPoint>
#include <QWidget>

#include <cstdint>
#include <vector>

#include "core/FreqAxis.hpp"
#include "core/MarkerModel.hpp"
#include "core/ViewRange.hpp"
#include "dsp/Detector.hpp"
#include "dsp/TraceBank.hpp"

class SpectrumView : public QWidget {
    Q_OBJECT
public:
    struct Params {
        int columns = 2048;
        double sampleRateHz = 0.0;
        double centerHz = 0.0;
        bool complexInput = true;
        int fftBins = 32768;   // 满带宽对应的 bin 数（复=fftN，实=fftN/2），用于 16 bin 下限
    };

    explicit SpectrumView(QWidget* parent = nullptr);

    // 采样率 / 列数 / 实复变化时重建（会清空迹线，符合文档 2.4 的保持语义）
    void setParams(const Params& p);
    const Params& params() const { return params_; }

    // 送入一帧（dBFS 列数组）。dbMin/dbMax 是当前显示量程。
    void setFrame(const float* db, float dbMin, float dbMax, float noiseDb);

    // 清空最大/最小/平均（参数变更、换文件时）
    void clearTraces();

    void setTraceVisible(bool live, bool maxHold, bool minHold, bool avg);
    void setShowNoiseFloor(bool on);

    // 可见频率范围（归一化列）。两视图共用同一份，setViewRange 不相等才重绘
    void setViewRange(const ss::ViewRange& r);
    const ss::ViewRange& viewRange() const { return range_; }
    double minSpan() const { return ss::minSpanForBins(params_.fftBins); }

    // 列索引 → 频率（Hz）；列 0 的左边界是 f0()
    double frequencyOfColumn(double col) const;
    double frequencyLow() const;
    double frequencyHigh() const;
    // 相对中心频率的偏移（Hz），t 是归一化列位置
    double offsetOfT(double t) const;
    double visibleSpanHz() const;

    // 另一视图（瀑布）悬停时的同频标记：画一条竖线加一个小频率标签，
    // 让"两边看的是不是一个东西"一眼可见。不动本视图自己的十字游标。
    void setLinkedCursor(double t, bool active);
    double linkedT() const { return linkedT_; }
    bool linkedActive() const { return linkedActive_; }

    // 历史帧：瀑布上挑中一行时，把那一帧的谱线也画出来（暗色虚线 + 左上角标签），
    // 用来和"现在"直接对比。传空 / nullptr 表示清除。
    void setHistoryFrame(const float* db, int columns, float noiseDb, const QString& label);
    void clearHistoryFrame();

    // 标记（M1/M2）：单击空白处按 nextSlot() 落点，拖标记改频率，右键删
    const ss::MarkerModel& markers() const { return markers_; }
    void clearMarkers();
    // 工程载入用：直接设某个标记的位置（不经过"下一个空位"逻辑）
    void setMarker(int slot, double t);
    double markerT(int slot) const;
    // 频段标记宽度（归一化全带宽）；工程载入与探针用
    void setMarkerWidth(int slot, double width);
    // 当前帧的列数据（导出 CSV 用）；还没送过帧时为空
    const std::vector<float>& currentFrame() const { return latest_; }
    // 某列位置的当前帧功率（dBFS）；没有数据时返回 −400
    double dbAtT(double t) const;

    // 检测：阈值线 + 本帧各检出频段的底部括线。on=false 时两者都不画。
    // 只影响显示，检测本身由 dsp/Detector 在窗口里算（跨帧合并也那边做）。
    void setDetections(const std::vector<ss::Detection>& frameDetections, float thresholdDb,
                       bool on);

    // 检测表点选：把这一个信号的占用带宽画成半透明色块（不改变可见范围，也不缩放）。
    // 与"双击定位"分开：单击看位置，双击才拉近。fLo/fHi 单位 Hz，label 画在块顶。
    void setBandHighlight(double fLoHz, double fHiHz, const QString& label);
    void clearBandHighlight();
    bool hasBandHighlight() const { return bandOn_; }

    // 频谱测量：Shift + 左键在绘图区拖出一个区间（避开标记拖拽与缩放手势），
    // 读出起止频率、带宽、区间峰值/均值与相对噪声底。右键单击清除。
    double measureLoHz() const;
    double measureHiHz() const;
    // 直接设定测量区间（取证/联动用；正常操作是 Shift + 左键拖）
    void setMeasureBand(double fLoHz, double fHiHz);
    void clearMeasureBand();

    QSize minimumSizeHint() const override { return {320, 180}; }

    // 取走并清零重绘统计（总毫秒 / 帧数），用来判断频谱是否拖住了 UI 线程
    void takePaintStats(double* ms, int* n);

signals:
    // 用户手势改了可见范围（拖动/滚轮/中键/双击/Esc）。由窗口统一广播给两个视图，
    // 视图自己不发回显，避免互相回环。
    void viewRangeChanged(const ss::ViewRange& r);
    // 本视图的鼠标位置变了（归一化列位置），供瀑布画同频竖线
    void cursorMoved(double t, bool active);
    // 标记被放置/拖动/删除（右栏读数据此刷新）
    void markersChanged();
    // 刚开始拖动缩放时通知窗口接管（窗口负责在有历史回看时拒绝或允许）
    void userGestureBegan();
    // 测量区间变了（拖动中持续发，松手再发一次）；窗口用来刷新提示行
    void measureBandChanged(double fLoHz, double fHiHz, bool active);

protected:
    void paintEvent(QPaintEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void mouseReleaseEvent(QMouseEvent* e) override;
    void mouseDoubleClickEvent(QMouseEvent* e) override;
    void wheelEvent(QWheelEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;
    void leaveEvent(QEvent* e) override;

private:
    QRectF plotRect() const;
    int markerAt(const QPoint& pos, const QRectF& plot) const;
    // 像素 ↔ 归一化列位置
    double colTAtX(const QRectF& plot, double x) const;
    double xOfColT(const QRectF& plot, double colT) const;
    void drawGrid(QPainter& p, const QRectF& plot);
    void drawBandHighlight(QPainter& p, const QRectF& plot);
    void drawMeasureBand(QPainter& p, const QRectF& plot);
    void drawFill(QPainter& p, const QRectF& plot);
    void drawTrace(QPainter& p, const QRectF& plot, const std::vector<float>& db,
                   const QColor& color, qreal width, Qt::PenStyle style);
    void drawNoiseFloor(QPainter& p, const QRectF& plot);
    void drawPeakCard(QPainter& p, const QRectF& plot);
    void drawHistoryFrame(QPainter& p, const QRectF& plot);
    void drawAxes(QPainter& p, const QRectF& plot);
    void drawCursor(QPainter& p, const QRectF& plot);
    void drawLinkedCursor(QPainter& p, const QRectF& plot);
    void drawMarkers(QPainter& p, const QRectF& plot);
    void drawDetections(QPainter& p, const QRectF& plot);
    void drawEmpty(QPainter& p);

    // 把 columns 个 dB 值降到像素宽度的折线；每桶取最大，保住窄带尖峰
    // buckets <= 0 表示按像素宽度分桶
    QPolygonF buildPolyline(const QRectF& plot, const std::vector<float>& db,
                            int buckets = -1) const;
    double yOfDb(const QRectF& plot, double db) const;

    Params params_;
    std::vector<float> latest_;
    ss::TraceBank traces_;

    float dbMin_ = -120.f;
    float dbMax_ = -20.f;
    float noiseDb_ = -100.f;
    bool hasFrame_ = false;

    bool showLive_ = true;
    bool showMax_ = true;
    bool showMin_ = false;   // 默认只开当前 + 最大保持，和右栏勾选一致
    bool showAvg_ = false;
    bool showNoise_ = true;

    // 鼠标读数
    bool hovering_ = false;
    QPoint hoverPos_;

    ss::ViewRange range_;
    ss::MarkerModel markers_;
    std::vector<ss::Detection> detFrame_;
    float detThresholdDb_ = 0.f;
    bool showDetections_ = false;
    int dragMarker_ = -1;   // >=0 表示正在拖这个标记
    int lastPlaced_ = -1;   // 刚落的标记（双击复位时撤掉它）
    QElapsedTimer placeTimer_;
    double linkedT_ = 0.0;
    bool linkedActive_ = false;
    std::vector<float> historyDb_;
    float historyNoiseDb_ = -400.f;
    QString historyLabel_;
    // 手势状态：拖动缩放（左键）/ 平移（中键）
    bool zoomDrag_ = false;
    bool panDrag_ = false;
    QPoint pressPos_;
    ss::ViewRange pressRange_;

    // 检测表点选的频段色块（Hz，绝对频率）
    bool bandOn_ = false;
    double bandLo_ = 0.0;
    double bandHi_ = 0.0;
    QString bandLabel_;

    // 测量区间（Shift + 左键拖）：存归一化列位置，缩放/平移后仍贴着同一段频率
    bool measureOn_ = false;
    bool measureDrag_ = false;
    double measureLo_ = 0.0;
    double measureHi_ = 0.0;

    // 重绘耗时（纳秒累加），用来判断频谱是不是把 UI 线程拖住了
    qint64 paintNs_ = 0;
    int paintCount_ = 0;
};
