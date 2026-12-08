#include "ui/Theme.hpp"

#include <atomic>

namespace ss::theme {
namespace {

// 深色是主色板（文档 3.3.1 原始 token），浅色是打印/会议室投影用的第二套。
// 浅色下强调色不能直接用荧光青（白底上几乎看不清），换成可读的深青蓝。
const Palette kDark{
    "dark",
    QColor("#0B0F14"), QColor("#111821"), QColor("#17212C"), QColor("#0B0F14"),
    QColor("#22303D"), QColor("#31465A"),
    QColor("#E8F0F7"), QColor("#9FB2C4"), QColor("#6F8498"),
    QColor("#38D6FF"), QColor("#2DD4BF"), QColor("#5CE1A0"), QColor("#FFB454"), QColor("#FF5D6C"),
    QColor("#1D2A36"), QColor("#141D26"), QColor("#7F93A6"),
    QColor("#7FA6C8"), QColor("#2F7F94"), QColor("#FFB454"), QColor("#5CE1A0"),
};

const Palette kLight{
    "light",
    QColor("#F2F5F8"), QColor("#FFFFFF"), QColor("#E9EEF4"), QColor("#FFFFFF"),
    QColor("#D8E0E9"), QColor("#AFC0D0"),
    QColor("#16202B"), QColor("#4A5D70"), QColor("#77899B"),
    QColor("#095682"), QColor("#0E7A70"), QColor("#12795A"), QColor("#A96400"), QColor("#C22D40"),
    QColor("#DCE4EC"), QColor("#EAEFF5"), QColor("#63758A"),
    QColor("#5A7FA6"), QColor("#1F6E80"), QColor("#A96400"), QColor("#12795A"),
};

std::atomic<int>& modeSlot() {
    static std::atomic<int> m{static_cast<int>(Mode::Dark)};
    return m;
}

}  // namespace

Mode mode() { return static_cast<Mode>(modeSlot().load(std::memory_order_relaxed)); }

void setMode(Mode m) { modeSlot().store(static_cast<int>(m), std::memory_order_relaxed); }

const Palette& palette() { return mode() == Mode::Light ? kLight : kDark; }

QString modeLabel(Mode m) {
    return m == Mode::Light ? QStringLiteral("浅色") : QStringLiteral("深色");
}

bool parseMode(const QString& s, Mode* out) {
    const QString v = s.trimmed().toLower();
    if (v == QLatin1String("light") || v == QStringLiteral("浅色")) {
        if (out) *out = Mode::Light;
        return true;
    }
    if (v == QLatin1String("dark") || v == QStringLiteral("深色")) {
        if (out) *out = Mode::Dark;
        return true;
    }
    return false;
}

QString styleSheet() {
    return QStringLiteral(R"(

        QMainWindow, QDialog, QWidget#body { background: %1; }
        QWidget#panel { background: %2; border: none; }
        QWidget#topBar { background: %2; border-bottom: 1px solid %3; }
        QWidget#statusBar { background: %2; border-top: 1px solid %3; }
        QPushButton {
            background: %4; color: %5; border: 1px solid %6; border-radius: 6px;
            padding: 6px 14px;
        }
        QPushButton:hover { border-color: %7; color: %7; }
        QPushButton:pressed { background: %1; }
        /* 主操作只有"打开文件"一个：实心强调色，其余按钮保持描边。
           文字色用 %1（窗口底色）——深色主题下是近黑压亮青，浅色主题下是近白压深蓝，两边都够对比。 */
        QPushButton#primary {
            background: %7; color: %1; border: 1px solid %7;
            border-radius: 6px; padding: 6px 16px; font-weight: 600;
        }
        QPushButton#primary:hover { background: %7; color: %1; border-color: %5; }
        QPushButton#primary:pressed { background: %7; color: %1; border-color: %6; }
        QPushButton#ghostBtn {
            background: transparent; color: %5; border: 1px solid %6;
            border-radius: 6px; padding: 5px 10px;
        }
        QPushButton#ghostBtn:hover { border-color: %7; color: %7; }
        QLabel#product { color: %5; }
        QCheckBox { color: %5; spacing: 8px; padding: 2px 0; }
        QCheckBox::indicator {
            width: 13px; height: 13px; border: 1px solid %6; border-radius: 3px;
            background: %1;
        }
        QCheckBox::indicator:checked { background: %7; border-color: %7; }
        QSplitter#centerSplit::handle { background: %3; }
        QSplitter#centerSplit::handle:hover { background: %6; }
        QScrollArea { border: none; background: %2; }
        QScrollBar:vertical { background: %2; width: 8px; margin: 0; }
        QScrollBar::handle:vertical { background: %6; border-radius: 4px; min-height: 30px; }
        QScrollBar::add-line, QScrollBar::sub-line { height: 0; }
        /* 输入类控件必须显式给底/字色：QSS 一旦生效，palette 对这些控件就不完全管用了，
           浅色主题第一版里 spinbox 与 combo 还是黑底白字。 */
        QComboBox, QSpinBox, QDoubleSpinBox, QLineEdit, QPlainTextEdit, QTextEdit {
            background: %4; color: %5; border: 1px solid %3; border-radius: 4px;
            padding: 2px 6px; selection-background-color: %7; selection-color: %1;
        }
        /* 上下箭头/下拉箭头不接管：QSS 里一设 background 就不再画 native 箭头，
           最后只剩一条灰竖线（v3.4 浅色主题第一版就是这样）。 */
        QComboBox QAbstractItemView {
            background: %2; color: %5; border: 1px solid %3;
            selection-background-color: %4; selection-color: %7;
        }
        QMenu { background: %2; color: %5; border: 1px solid %3; }
        QMenu::item { padding: 4px 18px; }
        QMenu::item:selected { background: %4; color: %7; }
        QMenu::separator { height: 1px; background: %3; margin: 4px 8px; }
        QToolTip { background: %4; color: %5; border: 1px solid %6; }
        QHeaderView::section { background: %4; color: %5; border: none; padding: 2px 6px; }
    )")
        .arg(bgBase().name(), bgPanel().name(), lineSubtle().name(), bgElevated().name(),
             textPrimary().name(), lineStrong().name(), accent().name());
}

}  // namespace ss::theme
