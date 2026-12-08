// 软件瀑布视图：纯 QPainter / QImage 实现，不需要 GL，专门给"没有 3D 加速"的机器用
// （远程桌面、虚拟机、老核显、只装了基本显示驱动的服务器）。
//
// 为什么不是"用软件 OpenGL 兜底"：Qt 自带的 opengl32sw.dll 是 Mesa llvmpipe 的老版本
// （Gallium 0.4 / LLVM 3.6），只报 GL 3.0 + NoProfile，拿不到本程序要的 3.3 core，
// QOpenGLFunctions_3_3_Core 初始化必然失败（2026-12-07 实测）。所以必须有一条真光栅路径。
//
// 与 GL 版的差别（都写进了文档 9.6）：
//   * 没有行金字塔：可见行远多于屏幕像素时，每个像素最多合并 4 行取最大值（GL 版是 7 层金字塔，
//     48 行/像素也能 100% 看见窄带突发）。软件版在"600 s 全历史"这种极端视图下会漏掉更短的突发。
//   * 每一行都留在内存里（columns × 行数，60 s 时约 7 MB），不像 GL 版常驻 176 MB 纹理。
//   * 帧率靠 QWidget 的合成刷新，60 行/s 时 CPU 占用明显；建议把刷新率降到 10–20 帧/s。
#include <QImage>
#include <QWidget>

#include <cstdint>
#include <vector>

#include "core/FreqAxis.hpp"
#include "core/ViewRange.hpp"
#include "ui/WaterfallApi.hpp"

class QMouseEvent;
class QWheelEvent;

class SoftwareWaterfallView : public QWidget, public WaterfallApi {
public:
    explicit SoftwareWaterfallView(QWidget* parent = nullptr);

    // ---- WaterfallApi ----
    QWidget* widget() override { return this; }
    void refresh() override { update(); }

    void setConfig(const Config& c) override;
    void setHistorySeconds(int s) override;
    int historySeconds() const override { return displayHistorySec_; }
    void pushRow(const uint8_t* row) override;
    void clearHistory() override;
    void setTrimAtCapacity(bool on) override;
    bool trimAtCapacity() const override { return trimAtCap_; }
    int64_t clearRow() const override { return clearRow_; }

    void setRowOffset(int64_t rows) override;
    int64_t rowOffset() const override { return rowOffset_; }
    int64_t headRow() const override { return headRow_; }

    void setViewRange(const ss::ViewRange& r) override;
    const ss::ViewRange& viewRange() const override { return range_; }
    void setMinSpan(double s) override { minSpan_ = s; }
    void setFrequencyAxis(const ss::FreqAxis& ax) override;
    void setLinkedCursor(double t, bool active) override;

    void setTimeCursor(int64_t row) override;
    void clearTimeCursor() override;
    bool timeCursorActive() const override { return timeCursorOn_; }

    void setRowHeightPx(double px) override;
    double rowHeightPx() const override { return rowHeightPx_; }
    void setDisplayRowsPerSecond(int rps) override { displayRps_ = rps; }

    void setColorScale(float dbMin, float dbMax) override;
    void setColorBarVisible(bool on) override;

    float visibleRows() const override { return visibleRows_; }
    int chosenLevel() const override { return 0; }
    double historySecondsShown() const override;
    bool saveSnapshot(const QString& path, QString* err) override;
    bool ready() const override { return true; }
    QString glInfo() const override { return QStringLiteral("software (QPainter)"); }
    int64_t textureBytes() const override { return int64_t(ring_.capacity()); }
    int takeSwappedFrames() override;

protected:
    void paintEvent(QPaintEvent* e) override;
    void wheelEvent(QWheelEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void mouseReleaseEvent(QMouseEvent* e) override;
    void mouseDoubleClickEvent(QMouseEvent* e) override;
    void leaveEvent(QEvent* e) override;

private:
    void rebuildRing();
    void rebuildLut();
    void drawColorBar(QPainter& pt);
    void drawReadout(QPainter& pt);
    int64_t rowAtY(int y) const;
    double tAtX(double x) const;

    Config cfg_;
    std::vector<uint8_t> ring_;    // capacity_ × columns_，环形，8 bit 归一化强度
    int capacity_ = 0;             // 环形容量（行）
    int columns_ = 2048;

    int64_t headRow_ = 0;
    int64_t rowOffset_ = 0;
    int64_t clearRow_ = 0;
    int64_t nextTrimRow_ = 0;
    bool trimAtCap_ = false;
    int displayHistorySec_ = 60;
    float visibleRows_ = 0.f;
    int displayRps_ = 0;

    ss::ViewRange range_;
    double minSpan_ = 16.0 / 32768.0;
    ss::FreqAxis axis_;
    double rowHeightPx_ = 0.0;
    float dbMin_ = -120.f;
    float dbMax_ = -20.f;
    bool colorBar_ = true;

    bool zoomDrag_ = false;
    bool panDrag_ = false;
    QPoint pressPos_;
    ss::ViewRange pressRange_;

    bool hovering_ = false;
    QPoint hoverPos_;
    double linkedT_ = 0.0;
    bool linkedActive_ = false;

    bool timeCursorOn_ = false;
    int64_t timeCursorRow_ = -1;
    int timeCursorBack_ = 0;

    QImage frame_;              // 复用的输出画布（Logical 像素，Indexed8 + LUT）
    QVector<QRgb> lut_;         // 256 项色表
    std::vector<uint8_t> tmpRow_;
    std::vector<uint32_t> tmpSum_;   // 行合并取平均时的累加器
    int swapped_ = 0;
};
