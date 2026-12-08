// 瀑布视图的契约：GL 版（WaterfallView）与软件版（SoftwareWaterfallView）都实现它。
//
// 为什么需要这一层：没有 3D 加速的机器上，Qt 自带的 opengl32sw.dll 是 Mesa llvmpipe
// 的老版本（Gallium 0.4 / LLVM 3.6），只给 GL 3.0 + NoProfile，拿不到本程序要的
// GL 3.3 core，所以"用软件 OpenGL 兜底"这条路根本走不通（实测 2026-12-07）。
// 要真的在没有 GPU 的机器上跑，必须有一条纯 QPainter 的渲染路径。
//
// 接口不带 QObject：GL 版已经是 QOpenGLWidget 的子类，不能再多继承一个 QWidget 基类。
// 事件方向（控件 → 窗口）用 std::function 回调，避免两套信号各自 connect。
#pragma once

#include <cstdint>
#include <functional>

#include <QString>

#include "core/FreqAxis.hpp"
#include "core/ViewRange.hpp"

class QWidget;

class WaterfallApi {
public:
    struct Config {
        int columns = 2048;
        int rowsPerSecond = 60;
        int historySeconds = 600;
    };

    virtual ~WaterfallApi() = default;

    virtual QWidget* widget() = 0;

    virtual void setConfig(const Config& c) = 0;
    virtual void setHistorySeconds(int s) = 0;
    virtual int historySeconds() const = 0;
    virtual void pushRow(const uint8_t* row) = 0;
    virtual void clearHistory() = 0;
    virtual void setTrimAtCapacity(bool on) = 0;
    virtual bool trimAtCapacity() const = 0;
    virtual int64_t clearRow() const = 0;

    virtual void setRowOffset(int64_t rows) = 0;
    virtual int64_t rowOffset() const = 0;
    virtual int64_t headRow() const = 0;

    virtual void setViewRange(const ss::ViewRange& r) = 0;
    virtual const ss::ViewRange& viewRange() const = 0;
    virtual void setMinSpan(double s) = 0;
    virtual void setFrequencyAxis(const ss::FreqAxis& ax) = 0;
    virtual void setLinkedCursor(double t, bool active) = 0;

    virtual void setTimeCursor(int64_t row) = 0;
    virtual void clearTimeCursor() = 0;
    virtual bool timeCursorActive() const = 0;

    virtual void setRowHeightPx(double px) = 0;
    virtual double rowHeightPx() const = 0;
    virtual void setDisplayRowsPerSecond(int rps) = 0;

    virtual void setColorScale(float dbMin, float dbMax) = 0;
    virtual void setColorBarVisible(bool on) = 0;

    virtual float visibleRows() const = 0;
    virtual int chosenLevel() const = 0;
    virtual double historySecondsShown() const = 0;

    virtual bool saveSnapshot(const QString& path, QString* err) = 0;
    virtual bool ready() const = 0;
    virtual QString glInfo() const = 0;
    virtual int64_t textureBytes() const = 0;
    virtual int takeSwappedFrames() = 0;

    // = QWidget::update()：统一成一个名字，免得调用方还要 widget()->update()
    virtual void refresh() = 0;

    // ---- 事件回调：实现方在"本该 emit 信号"的位置调一下 ----
    std::function<void(int64_t)> onHistoryOffsetChanged;              // 回看位置变了
    std::function<void()> onReturnToLiveRequested;                    // 双击回到当前
    std::function<void(const ss::ViewRange&)> onViewRangeChanged;     // 拖动缩放/平移
    std::function<void(double, bool)> onCursorMoved;                  // 悬停列 + 是否在画面内
    std::function<void(int, bool)> onTimeCursorMoved;                 // 时间游标（距最新多少行）
};
