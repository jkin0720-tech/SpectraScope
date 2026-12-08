// 界面色板：文档 3.3.1 的 token 落成运行时色板（v3.4 起支持深/浅两套）。
// 之前这些值是 constexpr 常量，改一次要改三处、也没法运行时换肤；现在统一走
// theme::xxx() 取当前主题的颜色——**只能在 paint / setStyleSheet 时调用，别缓存进成员**。
// 着色器里的背景色仍是字面量（GLSL 没法 include C++ 头），瀑布是色图数据本身、不受主题影响。
#pragma once

#include <QColor>
#include <QString>

namespace ss::theme {

enum class Mode { Dark, Light };

struct Palette {
    const char* name;      // "dark" / "light"
    QColor bgBase;         // 窗口底
    QColor bgPanel;        // 面板
    QColor bgElevated;     // 浮层/输入框
    QColor plotBg;         // 绘图区底（频谱画布）
    QColor lineSubtle;     // 分隔线
    QColor lineStrong;     // 边框/轴
    QColor textPrimary;
    QColor textSecondary;
    QColor textTertiary;
    QColor accent;         // 主强调（当前迹线、链接）
    QColor accentTeal;
    QColor success;
    QColor warning;
    QColor danger;
    QColor gridMajor;
    QColor gridMinor;
    QColor axisLabel;
    QColor traceMax;
    QColor traceMin;
    QColor traceAvg;
    QColor detect;
};

Mode mode();
void setMode(Mode m);
const Palette& palette();
QString modeLabel(Mode m);            // "深色" / "浅色"
bool parseMode(const QString& s, Mode* out);   // "dark"/"light"/"深色"/"浅色"

// 整套控件样式表（主窗口与模态对话框共用一份，避免两个窗口两种长相）
QString styleSheet();

inline QColor bgBase() { return palette().bgBase; }
inline QColor bgPanel() { return palette().bgPanel; }
inline QColor bgElevated() { return palette().bgElevated; }
inline QColor plotBg() { return palette().plotBg; }
inline QColor lineSubtle() { return palette().lineSubtle; }
inline QColor lineStrong() { return palette().lineStrong; }
inline QColor textPrimary() { return palette().textPrimary; }
inline QColor textSecondary() { return palette().textSecondary; }
inline QColor textTertiary() { return palette().textTertiary; }
inline QColor accent() { return palette().accent; }
inline QColor accentTeal() { return palette().accentTeal; }
inline QColor success() { return palette().success; }
inline QColor warning() { return palette().warning; }
inline QColor danger() { return palette().danger; }
inline QColor gridMajor() { return palette().gridMajor; }
inline QColor gridMinor() { return palette().gridMinor; }
inline QColor axisLabel() { return palette().axisLabel; }
inline QColor traceMax() { return palette().traceMax; }
inline QColor traceMin() { return palette().traceMin; }
inline QColor traceAvg() { return palette().traceAvg; }
inline QColor detect() { return palette().detect; }

// 绘图区上的半透明浮层（读数卡、提示条）：底色随主题走，alpha 由调用方给
inline QColor overlay(int alpha) {
    QColor c = palette().bgElevated;
    c.setAlpha(alpha);
    return c;
}

// 绘图区左右内边距：频谱的坐标轴区宽度必须和瀑布的左右留白一致，
// 否则两图同一个频率不在一条竖线上（"共享频率轴"就只是句口号）。
inline constexpr int kPlotInsetLeft = 52;
inline constexpr int kPlotInsetRight = 14;

}  // namespace ss::theme
