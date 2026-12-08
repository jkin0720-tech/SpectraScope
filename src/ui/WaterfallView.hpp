// 瀑布视图控件：把 WaterfallRenderer 装进 QOpenGLWidget，并对上层只暴露
// 「推一行 / 刷新一帧 / 截图」三件事。上下文生命周期、脏帧合并、fps 计数都在这里。
//
// 帧率以 frameSwapped 为准（文档 9.6：update() 会被合成器跳过，不能拿重绘次数当 fps）。
#pragma once

#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLWidget>

#include <cstdint>
#include <vector>

#include "core/FreqAxis.hpp"
#include "core/ViewRange.hpp"
#include "render/WaterfallRenderer.hpp"
#include "ui/WaterfallApi.hpp"

class WaterfallView;

// 叠在 GL 画布上的透明绘制层。
// 为什么不直接在 paintGL 里用 QPainter 写字：Qt 的 OpenGL paint engine 画字形要用
// 自己的字形缓存纹理，和我们绑在 0/1 号单元上的纹理数组/LUT 打架，实测文字会碎成噪点
// （beginNativePainting/endNativePainting 也救不回来）。独立一个 raster 子控件就干净了。
class WaterfallOverlay : public QWidget {
public:
    explicit WaterfallOverlay(WaterfallView* owner);
    void paintEvent(QPaintEvent* e) override;

private:
    WaterfallView* owner_ = nullptr;
};

class WaterfallView : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core, public WaterfallApi {
    Q_OBJECT
    friend class WaterfallOverlay;
public:
    using Config = WaterfallApi::Config;

    explicit WaterfallView(QWidget* parent = nullptr);
    ~WaterfallView() override;

    // WaterfallApi：把控件本身与重绘交出去（上层不关心后端）
    QWidget* widget() override { return this; }
    void refresh() override { update(); }

    void setConfig(const Config& c);
    const Config& config() const { return cfg_; }
    // 显示/清屏用的历史长度（秒）。纹理容量在 GL 初始化时按 cfg_ 定死（600 s / 176 MB），
    // 这里只改"画多少、攒多久算满"，所以运行期可以随便调，不需要重建纹理。
    void setHistorySeconds(int s);
    int historySeconds() const { return displayHistorySec_; }

    // 推入最新一行（必须在 UI 线程）。内部会 makeCurrent，调用方不需要上下文。
    void pushRow(const uint8_t* row);
    void clearHistory();
    // "满一屏就清掉重来"：历史写满 cfg_.historySeconds 的容量时，把翻页线推到最新一行，
    // 画面立刻从空开始重新积累（不真的清纹理，GPU 成本为零）。关掉就是原来的环形滚动。
    void setTrimAtCapacity(bool on);
    bool trimAtCapacity() const { return trimAtCap_; }
    // 当前翻页线（0 = 没有清过）；状态栏与取证用
    int64_t clearRow() const { return clearRow_; }

    // 回看：向上偏移多少行（0 = 跟到最新）
    void setRowOffset(int64_t rows);
    int64_t rowOffset() const { return rowOffset_; }
    int64_t headRow() const { return headRow_; }

    // 可见频率范围（归一化列）。和频谱共用一份；只影响纹理坐标，不重算历史。
    void setViewRange(const ss::ViewRange& r);
    const ss::ViewRange& viewRange() const override { return range_; }
    void setMinSpan(double s);
    // 频率口径（中心/采样率/实复）：读数与同频竖线都靠它，和频谱同一份 core/FreqAxis
    void setFrequencyAxis(const ss::FreqAxis& ax);
    // 频谱悬停时的同频标记
    void setLinkedCursor(double t, bool active);

    // 时间游标：在瀑布上竖着挑一行（右键），频谱会把那一帧的谱线画成历史迹线。
    // 行号与 pushRow 的累计计数同一套，和 headRow_ 直接可比。
    void setTimeCursor(int64_t row);
    void clearTimeCursor();
    bool timeCursorActive() const { return timeCursorOn_; }

    // 行高缩放（文档 2.7）：0 = 铺满全部历史（老行为）；>0 表示每行占多少逻辑像素。
    // 只改显示的行数，不动历史纹理。
    void setRowHeightPx(double px);
    // 截图水印上的"行/s"：变速播放时真实吞吐是 rowsPerSecond × speed，
    // 但文件时间与一行的时长不变（每行仍推进 hop 个样本），所以只有这个数字跟着变。
    void setDisplayRowsPerSecond(int rps) { displayRps_ = rps > 0 ? rps : 0; }
    double rowHeightPx() const { return rowHeightPx_; }

    // 色条：强度纹理是 8 bit 归一化，这里的 dB 区间就是当前自动量程，标签照实写。
    void setColorScale(float dbMin, float dbMax);
    void setColorBarVisible(bool on);

    // 当前显示跨度（行）；history 未满时会小于容量
    float visibleRows() const { return visibleRows_; }
    int chosenLevel() const { return chosenLevel_; }
    double historySecondsShown() const;

    bool saveSnapshot(const QString& path, QString* err);
    bool ready() const { return glReady_; }
    QString glInfo() const { return glInfo_; }
    int64_t textureBytes() const { return texBytes_; }

    // 自上次调用以来的实际换帧数（用于状态栏 fps）
    int takeSwappedFrames();

signals:
    void firstFrameReady();
    void levelChanged();
    // 用户用滚轮改了回看位置（rows=0 表示回到实时）
    void historyOffsetChanged(int64_t rows);
    // 双击请求回到当前时间
    void returnToLiveRequested();
    // 用户手势改了可见频率范围（左键拖动缩放 / 中键拖动平移）
    void viewRangeChanged(const ss::ViewRange& r);
    void userGestureBegan();
    // 本视图的鼠标位置（归一化列 + 是否在画面内），供频谱画同频竖线
    void cursorMoved(double t, bool active);
    // 时间游标动了（back = 距最新一行多少行，active=false 表示清除）
    void timeCursorMoved(int back, bool active);

protected:
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;
    void wheelEvent(QWheelEvent* e) override;
    void mouseDoubleClickEvent(QMouseEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void mouseReleaseEvent(QMouseEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;
    void leaveEvent(QEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;

private:
    ss::WaterfallDrawParams drawParams() const;
    // 叠在 GL 画面上的 QPainter 层：十字游标 + 读数 + 同频标记
    void drawOverlay(QPainter& pt);
    void drawColorBar(QPainter& pt);
    double tAtX(double x) const;
    double xOfT(double t) const;

    Config cfg_;
    ss::WaterfallRenderer* gl_ = nullptr;
    bool glReady_ = false;
    bool glFailed_ = false;   // 初始化失败过：绘制/上传一律跳过，等上层兜底重启
    bool warned_ = false;
    QString glInfo_;

    int64_t headRow_ = 0;
    int64_t rowOffset_ = 0;
    // 翻页线：早于它的行不画。满屏清空模式下每写满一屏推进一次。
    int64_t clearRow_ = 0;
    int64_t nextTrimRow_ = 0;   // 下一次该翻页的行号（= 上次翻页 + 容量）
    bool trimAtCap_ = false;
    int displayHistorySec_ = 60;   // 实际显示/判满的秒数（<= cfg_.historySeconds）
    float visibleRows_ = 0.f;
    int chosenLevel_ = 0;
    int64_t texBytes_ = 0;
    int swapped_ = 0;
    int64_t countedRow_ = -1;   // 上一次计入 fps 的行号（见 paintGL 里的注释）

    std::vector<uint8_t> pendingRow_;
    bool hasPending_ = false;

    ss::ViewRange range_;
    double minSpan_ = 16.0 / 32768.0;
    bool zoomDrag_ = false;
    bool panDrag_ = false;
    QPoint pressPos_;
    ss::ViewRange pressRange_;

    ss::FreqAxis axis_;
    double rowHeightPx_ = 0.0;
    float dbMin_ = -120.f;
    float dbMax_ = -20.f;
    int displayRps_ = 0;   // 0 = 用 cfg_.rowsPerSecond
    bool colorBar_ = true;
    WaterfallOverlay* overlay_ = nullptr;
    bool hovering_ = false;
    QPoint hoverPos_;
    double linkedT_ = 0.0;
    bool linkedActive_ = false;

    bool timeCursorOn_ = false;
    int64_t timeCursorRow_ = -1;
    // 选中时算出的"距最新多少行"：读数就用它，别在重绘时再算一遍——两次算出来的
    // headRow_ 可能差几行，于是瀑布说 −2.32 s、频谱说 −2.22 s。
    int timeCursorBack_ = 0;
    bool timeDrag_ = false;
    // 屏幕 y → 绝对行号（0 = 最新一行在顶部）
    int64_t rowAtY(int y) const;
};
