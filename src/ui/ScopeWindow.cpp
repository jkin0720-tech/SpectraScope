#include "ui/ScopeWindow.hpp"
#include "core/Log.hpp"

#include <QApplication>
#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QClipboard>
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDoubleSpinBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLinearGradient>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QSplitter>
#include <QTableWidget>
#include <QTextEdit>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include "ui/FileInspectDialog.hpp"
#include "ui/SpectrumView.hpp"
#include "ui/Theme.hpp"
#include "ui/SoftwareWaterfallView.hpp"
#include "ui/WaterfallView.hpp"

#include "core/SampleDecoder.hpp"
#include "io/RawSidecar.hpp"
#include "io/WavWriter.hpp"

#include "nlohmann/json.hpp"

// 全文件扫描的跨线程状态。定义放在文件最前面，析构函数里要能看到完整类型。
// worker 只写 row/rows/elapsedMs/report，UI 每 200 ms 读一次；取消是 UI 写、worker 读。
struct ScopeWindow::ScanJob {
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::atomic<int64_t> row{0};
    std::atomic<int64_t> rows{0};
    std::atomic<double> elapsedMs{0.0};
    std::string path;   // 扫的是哪个文件：换文件后回来的结果要丢掉，不能贴到新文件上
    ss::ScanParams params;
    ss::ScanReport report;
};

// 批量扫描的跨线程状态：一次扫一个目录里的所有可扫文件，一份 CSV 覆盖全部。
// 与 ScanJob 分开是因为语义不同——批量关心"第几个文件"，单文件关心"扫到第几行"。
struct ScopeWindow::BatchJob {
    QStringList files;
    QString out;                  // 汇总 CSV
    ss::ScanParams params;
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::atomic<int> fileIndex{0};   // 正在扫第几个（0 基）
    std::atomic<int> fileCount{0};
    std::atomic<int64_t> row{0};
    std::atomic<int64_t> rows{0};
    std::atomic<int> withDet{0};
    std::atomic<int> totalDet{0};
    std::string error;
};

namespace {

// 色板统一从 ui/Theme.hpp 取（文档 3.3.1）
using namespace ss::theme;

// 检测表列数：峰值频率 / 峰值 / 带宽 / 次数 / OBW 99% / 占空比 / 漂移。
// 表头、默认列宽、行填充、排序四处都引用它，加列时不会漏掉一处。
constexpr int kDetCols = 8;   // 峰值频率/峰值/SNR/带宽/次数/OBW/占空比/漂移

QString monoFontFamily() {
    static const QString fam = [] {
        const QStringList candidates = {"Cascadia Mono", "Consolas", "JetBrains Mono", "monospace"};
        const QStringList have = QFontDatabase::families();
        for (const auto& c : candidates)
            if (have.contains(c)) return c;
        return QStringLiteral("monospace");
    }();
    return fam;
}

QString uiFontFamily() {
    static const QString fam = [] {
        const QStringList candidates = {"Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI"};
        const QStringList have = QFontDatabase::families();
        for (const auto& c : candidates)
            if (have.contains(c)) return c;
        return QStringLiteral("sans-serif");
    }();
    return fam;
}

QString fmtBytes(int64_t n) {
    const double v = double(n);
    if (n >= int64_t(1) << 30) return QStringLiteral("%1 GB").arg(v / 1073741824.0, 0, 'f', 2);
    if (n >= int64_t(1) << 20) return QStringLiteral("%1 MB").arg(v / 1048576.0, 0, 'f', 1);
    if (n >= 1024) return QStringLiteral("%1 KB").arg(v / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(n);
}

QString fmtDuration(double sec) {
    if (!(sec > 0)) return QStringLiteral("—");
    if (sec < 1) return QStringLiteral("%1 ms").arg(sec * 1000, 0, 'f', 0);
    if (sec < 60) return QStringLiteral("%1 s").arg(sec, 0, 'f', 2);
    const int m = int(sec) / 60;
    return QStringLiteral("%1:%2").arg(m).arg(int(sec) % 60, 2, 10, QLatin1Char('0'));
}

QString fmtHz(double hz) {
    if (!(hz > 0)) return QStringLiteral("—");
    if (hz >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', 6);
    if (hz >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', 3);
    if (hz >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', 3);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 0);
}

// 检测表列窄，用单位后缀版的紧凑写法（1.626046G / 44.000k），不占两行
QString fmtHzCompact(double hz, int decimals = 3) {
    if (!(hz > 0)) return QStringLiteral("—");
    if (hz >= 1e9) return QStringLiteral("%1G").arg(hz / 1e9, 0, 'f', decimals);
    if (hz >= 1e6) return QStringLiteral("%1M").arg(hz / 1e6, 0, 'f', decimals);
    if (hz >= 1e3) return QStringLiteral("%1k").arg(hz / 1e3, 0, 'f', decimals);
    return QStringLiteral("%1").arg(hz, 0, 'f', 0);
}

QString fmtDb(double db) {
    if (db < -399) return QStringLiteral("—");
    return QStringLiteral("%1 dBFS").arg(db, 0, 'f', 1);
}

// ---- 随主题重算的控件样式 ----
// 模板里的 %1..%n 按「角色函数」填当前色：注册一次，换肤时重放一遍。
// 注册表放文件级而不是类成员，是因为 makeValue()/makeCaption() 这些自由工厂
// 也在建控件——走同一个入口才能一起跟着换色。
using ColorFn = QColor (*)();

struct StyleEntry {
    QString tmpl;
    QList<ColorFn> roles;
};

QHash<QWidget*, StyleEntry>& widgetStyles() {
    static QHash<QWidget*, StyleEntry> m;
    return m;
}

void applyWidgetStyle(QWidget* w, const StyleEntry& e) {
    QString s = e.tmpl;
    for (int i = int(e.roles.size()); i >= 1; --i)
        s.replace(QStringLiteral("%%1").arg(i), e.roles[size_t(i) - 1]().name());
    w->setStyleSheet(s);
}

void styleWidget(QWidget* w, const QString& tmpl, const QList<ColorFn>& roles) {
    if (!w) return;
    auto& m = widgetStyles();
    if (!m.contains(w))
        QObject::connect(w, &QObject::destroyed, [w] { widgetStyles().remove(w); });
    m.insert(w, StyleEntry{tmpl, roles});
    applyWidgetStyle(w, m.value(w));
}

void refreshWidgetStyles() {
    const auto& m = widgetStyles();
    for (auto it = m.cbegin(); it != m.cend(); ++it) applyWidgetStyle(it.key(), it.value());
}

QLabel* makeValue(const QString& text = QStringLiteral("—")) {
    auto* l = new QLabel(text);
    QFont f(monoFontFamily());
    f.setPointSizeF(9.5);
    l->setFont(f);
    styleWidget(l, QStringLiteral("color:%1;"), {&textPrimary});
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}

QLabel* makeCaption(const QString& text) {
    auto* l = new QLabel(text);
    QFont f(uiFontFamily());
    f.setPointSizeF(8.5);
    l->setFont(f);
    styleWidget(l, QStringLiteral("color:%1;"), {&textTertiary});
    return l;
}

// 一个「标签在上、数值在下」的字段块，左栏/右栏都用它
QWidget* fieldBlock(const QString& caption, QLabel** out, bool wrapValue = false) {
    auto* w = new QWidget;
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(2);
    v->addWidget(makeCaption(caption));
    QLabel* val = makeValue();
    if (wrapValue) val->setWordWrap(true);
    v->addWidget(val);
    *out = val;
    return w;
}

QFrame* hRule() {
    auto* f = new QFrame;
    f->setFrameShape(QFrame::HLine);
    f->setFixedHeight(1);
    styleWidget(f, QStringLiteral("background:%1;border:none;"), {&lineSubtle});
    return f;
}

QLabel* sectionTitle(const QString& text) {
    auto* l = new QLabel(text);
    QFont f(uiFontFamily());
    f.setPointSizeF(9.0);
    f.setWeight(QFont::DemiBold);
    l->setFont(f);
    styleWidget(l, QStringLiteral("color:%1;"), {&textSecondary});
    return l;
}

}  // namespace

// ---------------------------------------------------------------- 时间轴
// 一条 26 px 的横条，画刻度和跨度标签。与瀑布同宽，不参与 GL。
class TimeAxisStrip : public QWidget {
public:
    explicit TimeAxisStrip(QWidget* parent = nullptr) : QWidget(parent) {
        setFixedHeight(26);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
    void setSpan(double seconds) {
        if (std::abs(seconds - span_) < 1e-6) return;
        span_ = seconds;
        update();
    }
    // 回看偏移（秒）：左端不再是"现在"，而是"这么久以前"
    void setHistoryOffset(double seconds) {
        if (std::abs(seconds - offset_) < 1e-6) return;
        offset_ = seconds;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(rect(), bgBase().name());
        p.setRenderHint(QPainter::Antialiasing, false);

        QFont f(monoFontFamily());
        f.setPointSizeF(8.0);
        p.setFont(f);

        const int w = width();
        const int ticks = 5;
        for (int i = 0; i <= ticks; ++i) {
            const double t = double(i) / ticks;
            const int x = std::min(w - 1, int(t * (w - 1)));
            p.setPen(lineSubtle().name());
            p.drawLine(x, 0, x, 4);

            const double sec = offset_ + span_ * t;   // 右端是最旧
            QString label;
            if (sec < 0.0005)
                label = QStringLiteral("现在");
            else
                label = QStringLiteral("-%1").arg(fmtDuration(sec));
            p.setPen(textTertiary().name());
            const int tw = p.fontMetrics().horizontalAdvance(label);
            int tx = x - tw / 2;
            if (i == 0) tx = 2;
            if (i == ticks) tx = w - tw - 2;
            p.drawText(tx, 17, label);
        }
    }

private:
    double span_ = 0;
    double offset_ = 0;
};

// ---------------------------------------------------------------- 主窗口
ScopeWindow::ScopeWindow(QWidget* parent, bool softwareGl) : QMainWindow(parent), softwareGl_(softwareGl) {
    setWindowTitle(QStringLiteral("SpectraScope"));
    setMinimumSize(1280, 800);
    resize(1600, 950);
    // 主题跟着人走（命令行 --theme 会在这之后覆盖），要在 buildUi() 建菜单之前定下来，
    // 否则「视图 → 浅色主题」的初始勾选会和实际画面不一致
    {
        ss::theme::Mode m = ss::theme::Mode::Dark;
        if (ss::theme::parseMode(QSettings().value(QStringLiteral("ui/theme")).toString(), &m))
            ss::theme::setMode(m);
    }
    buildUi();
    applyTheme();

    tick_ = new QTimer(this);
    tick_->setTimerType(Qt::PreciseTimer);
    tick_->setInterval(16);
    connect(tick_, &QTimer::timeout, this, &ScopeWindow::onTick);

    stats_ = new QTimer(this);
    stats_->setInterval(250);
    connect(stats_, &QTimer::timeout, this, &ScopeWindow::onStats);
    stats_->start();

    // 拖文件进来就打开：试用时最顺手的入口，不用先点"打开文件"。
    // 子控件（GL 视图、表格）都不接 drops，事件会落到窗口这一层。
    setAcceptDrops(true);

    // 三栏布局是"个人习惯"，跟着人走（QSettings），工程文件里另有一份（跟着工程走）
    restorePaneLayout();

    // 空状态提示：没文件时中央两张图是空的，给一句"拖文件进来"比留一片黑屏有用
    emptyHint_ = new QLabel(centralWidget());
    emptyHint_->setObjectName("emptyHint");
    emptyHint_->setAlignment(Qt::AlignCenter);
    emptyHint_->setWordWrap(true);
    emptyHint_->setAttribute(Qt::WA_TransparentForMouseEvents);
    emptyHint_->setText(QStringLiteral(
        "把信号文件拖到这里\n\n"
        "SigMF（.sigmf-meta）· raw（.ci16/.cf32/.cu8…，可带 .json 边车）· WAV\n\n"
        "或点右上角「打开文件」；按 F1 看键盘与鼠标手势"));
    styleWidget(emptyHint_,
                QStringLiteral("QLabel#emptyHint{color:%1;font-size:12px;line-height:170%;"
                               "background:transparent;border:1px dashed %2;border-radius:10px;}"),
                {&textTertiary, &lineStrong});
    emptyHint_->hide();

    // 全局键盘手势：见 eventFilter 的注释
    qApp->installEventFilter(this);
    updateEmptyHint();
}

// 有文件就收起提示；没文件就摆到中央区中间
void ScopeWindow::updateEmptyHint() {
    if (!emptyHint_) return;
    const bool empty = path_.isEmpty();
    emptyHint_->setVisible(empty);
    if (empty) {
        if (QWidget* c = centralWidget()) {
            // 宽度跟着窗口走但有上下限，否则窄窗里那句提示会折成五六行
            const int w = std::clamp(c->width() - 160, 320, 520);
            emptyHint_->setFixedSize(w, 132);
            emptyHint_->move(std::max(0, (c->width() - w) / 2),
                             std::max(0, (c->height() - 132) / 2));
            emptyHint_->raise();
        }
    }
}

ScopeWindow::~ScopeWindow() {
    // DSP 线程先停：它持有 src_ 并且在读文件，必须比任何与文件相关的成员先走
    if (dsp_) dsp_->stop();
    // 后台扫描可能还在跑：先让它停，再等它自己收尾，否则扫到一半的线程会踩到已销毁的成员
    if (scanJob_) scanJob_->cancel.store(true, std::memory_order_relaxed);
    if (scanThread_.joinable()) scanThread_.join();
    if (batchJob_) batchJob_->cancel.store(true, std::memory_order_relaxed);
    if (batchThread_.joinable()) batchThread_.join();
    savePaneLayout();
    qApp->removeEventFilter(this);
}

// 拖放：只认后缀像数据文件的单个路径；多个文件时打开第一个并提示共几个
static bool looksLikeScopeFile(const QString& path) {
    const QString n = path.toLower();
    return n.endsWith(".sigmf-meta") || n.endsWith(".sigmf") || n.endsWith(".raw") ||
           n.endsWith(".wav") || n.endsWith(".ci16") || n.endsWith(".cf32") ||
           n.endsWith(".cu8") || n.endsWith(".ci8") || n.endsWith(".ci32") ||
           n.endsWith(".cf64") || n.endsWith(".ri16") || n.endsWith(".ri8") ||
           n.endsWith(".ri24");
}

void ScopeWindow::dragEnterEvent(QDragEnterEvent* e) {
    if (!e->mimeData()->hasUrls()) return;
    for (const QUrl& u : e->mimeData()->urls()) {
        if (u.isLocalFile() && looksLikeScopeFile(u.toLocalFile())) {
            e->acceptProposedAction();
            return;
        }
    }
}

void ScopeWindow::dragMoveEvent(QDragMoveEvent* e) {
    if (e->mimeData()->hasUrls()) e->acceptProposedAction();
}

void ScopeWindow::dropEvent(QDropEvent* e) {
    const QList<QUrl> urls = e->mimeData()->urls();
    QString first;
    for (const QUrl& u : urls) {
        if (!u.isLocalFile() || !looksLikeScopeFile(u.toLocalFile())) continue;
        if (first.isEmpty()) first = u.toLocalFile();
    }
    if (first.isEmpty()) return;
    e->acceptProposedAction();
    QString err;
    if (!openFile(first, &err)) {
        lblWarning_->setText(QStringLiteral("拖入的文件打不开：%1").arg(err));
        return;
    }
    play();
    if (urls.size() > 1)
        lblWarning_->setText(QStringLiteral("已打开 %1（拖进 %2 个文件，一次只认第一个）")
                                 .arg(QFileInfo(first).fileName())
                                 .arg(urls.size()));
    rememberRecentFile(first);
}

void ScopeWindow::savePaneLayout() {
    if (!signalPane_ || !persistLayout_) return;
    QSettings st;
    st.beginGroup(QStringLiteral("layout"));
    const QList<int> s = paneSizes();
    st.setValue(QStringLiteral("heights"),
                QVariantList{s.value(0), s.value(1), s.value(2)});
    st.setValue(QStringLiteral("shown"), QVariantList{paneVisible(PaneSpectrum),
                                                      paneVisible(PaneWaterfall),
                                                      paneVisible(PaneSignalList)});
    st.endGroup();
}

void ScopeWindow::restorePaneLayout() {
    if (!signalPane_) return;
    QSettings st;
    st.beginGroup(QStringLiteral("layout"));
    const QVariantList shown = st.value(QStringLiteral("shown")).toList();
    // 显隐先落地，再定高度（顺序反了隐藏块会抢一份高度）
    for (int i = 0; i < 3 && i < shown.size(); ++i) setPaneVisible(i, shown[i].toBool());
    const QVariantList hs = st.value(QStringLiteral("heights")).toList();
    if (hs.size() == 3) setPaneSizes(hs[0].toInt(), hs[1].toInt(), hs[2].toInt());
    st.endGroup();
}

void ScopeWindow::rememberRecentFile(const QString& path) {
    QSettings st;
    QStringList list = st.value(QStringLiteral("recent/files")).toStringList();
    list.removeAll(path);
    list.prepend(path);
    while (list.size() > 8) list.removeLast();
    st.setValue(QStringLiteral("recent/files"), list);
}

QStringList ScopeWindow::recentFiles() const {
    QSettings st;
    return st.value(QStringLiteral("recent/files")).toStringList();
}

// 监视目录：采集脚本往一个目录里丢文件时，不用每次回来点"打开文件"。
// 只认"这次监视开始之后新出现的文件"，启动时目录里已有的先记进 seen，免得一开就乱跳。
void ScopeWindow::setWatchDir(const QString& dir) {
    if (dir.isEmpty()) {
        watchDir_.clear();
        watchSeen_.clear();
        if (watchTimer_) watchTimer_->stop();
        if (actWatch_) actWatch_->setChecked(false);
        lblWarning_->setText(QStringLiteral("已停止监视目录"));
        return;
    }
    QDir d(dir);
    if (!d.exists()) {
        lblWarning_->setText(QStringLiteral("目录不存在：%1").arg(dir));
        if (actWatch_) actWatch_->setChecked(false);
        return;
    }
    watchDir_ = dir;
    watchSeen_.clear();
    watchStartMs_ = QDateTime::currentMSecsSinceEpoch();
    for (const QString& f : d.entryList(QDir::Files)) {
        const QString full = d.absoluteFilePath(f);
        if (looksLikeScopeFile(full)) watchSeen_.insert(full);
    }
    if (!watchTimer_) {
        watchTimer_ = new QTimer(this);
        watchTimer_->setInterval(2000);
        connect(watchTimer_, &QTimer::timeout, this, &ScopeWindow::pollWatchDir);
    }
    watchTimer_->start();
    if (actWatch_) actWatch_->setChecked(true);
    lblWarning_->setText(QStringLiteral("监视中：%1（新文件自动打开）").arg(QFileInfo(dir).fileName()));
    std::printf("监视目录: %s\n", qPrintable(dir));
}

void ScopeWindow::pollWatchDir() {
    if (watchDir_.isEmpty()) return;
    QDir d(watchDir_);
    if (!d.exists()) {
        setWatchDir(QString());   // 目录被拔了/改名了：停掉并说一声
        lblWarning_->setText(QStringLiteral("监视目录已消失，已停止监视"));
        return;
    }
    QString newest;
    qint64 newestMs = 0;
    for (const QFileInfo& fi : d.entryInfoList(QDir::Files)) {
        const QString full = fi.absoluteFilePath();
        if (!looksLikeScopeFile(full)) continue;
        if (watchSeen_.contains(full)) continue;
        watchSeen_.insert(full);
        // 一次冒出来好几个时只开最新的那个，剩下的记下来不重开
        const qint64 ms = fi.lastModified().toMSecsSinceEpoch();
        if (ms >= newestMs) {
            newestMs = ms;
            newest = full;
        }
    }
    if (newest.isEmpty()) return;
    QString err;
    if (!openFile(newest, &err)) {
        lblWarning_->setText(QStringLiteral("监视到新文件但打不开：%1").arg(err));
        return;
    }
    play();
    rememberRecentFile(newest);
    lblWarning_->setText(QStringLiteral("监视目录：已自动打开 %1").arg(QFileInfo(newest).fileName()));
    std::printf("监视目录: 已自动打开 %s\n", qPrintable(newest));
}

// 主样式表单独抽出来：换主题时只重算这一段 + 重放零散控件样式。
void ScopeWindow::applyMainStyleSheet() { setStyleSheet(ss::theme::styleSheet()); }

// 切主题：改当前模式 → 重设调色板/主样式表 → 重放零散样式 → 让自绘控件重画。
void ScopeWindow::setLightTheme(bool on) {
    ss::theme::setMode(on ? ss::theme::Mode::Light : ss::theme::Mode::Dark);
    applyTheme();
    if (spectrum_) spectrum_->update();
    if (wf_) wf_->refresh();
}

bool ScopeWindow::lightTheme() const { return ss::theme::mode() == ss::theme::Mode::Light; }

void ScopeWindow::setSoftwareRendering(bool on) {
    softwareGl_ = on;
    if (softGlAct_) softGlAct_->setChecked(on);
    if (!on || !lblWarning_) return;
    lblWarning_->setText(QStringLiteral(
        "软件渲染（QPainter 路径）：不用 OpenGL，帧率与行速率会下降，"
        "建议把刷新率降到 10–20 帧/s"));
    lblWarning_->setVisible(true);
}

bool ScopeWindow::waterfallReady() const { return wf_ && wf_->ready(); }


void ScopeWindow::applyTheme() {
    QFont base(uiFontFamily());
    base.setPointSizeF(9.0);
    setFont(base);

    // 从 Fusion 的标准调色板起步：QPalette 默认构造是全黑，未覆盖的 role
    // （Mid/Dark/Shadow/BrightText…）会留下黑块——第一版浅色主题里 spinbox 就是黑的。
    QPalette pal = style() ? style()->standardPalette() : QPalette();
    pal.setColor(QPalette::Window, bgBase());
    pal.setColor(QPalette::WindowText, textPrimary());
    pal.setColor(QPalette::Base, bgPanel());
    pal.setColor(QPalette::AlternateBase, bgElevated());
    pal.setColor(QPalette::Text, textPrimary());
    pal.setColor(QPalette::Button, bgElevated());
    pal.setColor(QPalette::ButtonText, textPrimary());
    pal.setColor(QPalette::BrightText, danger());
    pal.setColor(QPalette::Highlight, accent());
    pal.setColor(QPalette::HighlightedText, ss::theme::mode() == ss::theme::Mode::Light
                                               ? bgPanel()
                                               : bgBase());
    pal.setColor(QPalette::ToolTipBase, bgElevated());
    pal.setColor(QPalette::ToolTipText, textPrimary());
    pal.setColor(QPalette::PlaceholderText, textTertiary());
    pal.setColor(QPalette::Mid, lineStrong());
    pal.setColor(QPalette::Midlight, bgElevated());
    pal.setColor(QPalette::Dark, lineSubtle());
    pal.setColor(QPalette::Light, bgPanel());
    pal.setColor(QPalette::Shadow, lineSubtle());
    setPalette(pal);
    applyMainStyleSheet();

    // 零散控件：模板里的 %1..%n 按「角色函数」重算，切主题后再放一遍
    refreshWidgetStyles();

    if (spectrum_) spectrum_->update();
    if (wf_) wf_->refresh();
    if (detTable_) detTable_->viewport()->update();
    // 状态栏「实时/历史」与跨度标注的颜色是随状态算的，换肤后按当前状态重画一遍
    if (stMode_) updateViewMode();
    if (stFreqSpan_) updateFreqSpanLabel();
    if (btnPlay_) btnPlay_->setText(playing_ ? QStringLiteral("暂停") : QStringLiteral("播放"));
}

void ScopeWindow::buildUi() {
    auto* root = new QWidget(this);
    root->setObjectName("body");
    auto* outer = new QVBoxLayout(root);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    outer->addWidget(buildTopBar());

    auto* body = new QWidget;
    body->setObjectName("body");
    auto* bodyLay = new QHBoxLayout(body);
    bodyLay->setContentsMargins(0, 0, 0, 0);
    bodyLay->setSpacing(0);
    bodyLay->addWidget(buildLeftPanel());
    bodyLay->addWidget(buildCenter(), 1);
    rightPanel_ = buildRightPanel();
    bodyLay->addWidget(rightPanel_);
    outer->addWidget(body, 1);

    buildStatusBar();
    auto* sb = new QWidget;
    sb->setObjectName("statusBar");
    sb->setFixedHeight(28);
    auto* sbl = new QHBoxLayout(sb);
    sbl->setContentsMargins(12, 0, 12, 0);
    sbl->setSpacing(18);
    auto addField = [&](const QString& cap, QLabel* val) {
        auto* w = new QWidget;
        auto* h = new QHBoxLayout(w);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(6);
        auto* c = makeCaption(cap);
        styleWidget(c, QStringLiteral("color:%1;"), {&textTertiary});
        h->addWidget(c);
        h->addWidget(val);
        sbl->addWidget(w);
    };
    addField(QStringLiteral("采样率"), stRate_);
    addField(QStringLiteral("FFT"), stFft_);
    addField(QStringLiteral("RBW"), stRbw_);
    addField(QStringLiteral("FPS"), stFps_);
    addField(QStringLiteral("跨度"), stSpan_);
    addField(QStringLiteral("频率跨度"), stFreqSpan_);
    addField(QStringLiteral("视图"), stMode_);
    sbl->addStretch(1);
    // 测量提示单独占一格：左栏那行黄字是"打开告警"的位置，长句子会把左栏撑高、把播放区挤出屏幕
    lblMeasure_ = makeCaption(QString());
    styleWidget(lblMeasure_, QStringLiteral("color:%1;"), {&accent});
    lblMeasure_->setVisible(false);
    sbl->addWidget(lblMeasure_);
    addField(QStringLiteral("位置"), stPos_);
    outer->addWidget(sb);

    setCentralWidget(root);
}

QWidget* ScopeWindow::buildTopBar() {
    auto* bar = new QWidget;
    bar->setObjectName("topBar");
    bar->setFixedHeight(56);
    auto* h = new QHBoxLayout(bar);
    h->setContentsMargins(16, 0, 16, 0);
    h->setSpacing(12);

    auto* logo = new QLabel(QStringLiteral("SpectraScope"));
    logo->setObjectName("product");
    QFont lf(uiFontFamily());
    lf.setPointSizeF(12.0);
    lf.setWeight(QFont::DemiBold);
    logo->setFont(lf);
    h->addWidget(logo);

    auto* sub = makeCaption(QStringLiteral("频谱瀑布分析仪"));
    h->addWidget(sub);

    auto* sep = new QFrame;
    sep->setFrameShape(QFrame::VLine);
    sep->setFixedWidth(1);
    sep->setFixedHeight(24);
    styleWidget(sep, QStringLiteral("background:%1;border:none;"), {&lineSubtle});
    h->addWidget(sep);

    h->addWidget(makeCaption(QStringLiteral("当前文件")));
    topFile_ = makeValue(QStringLiteral("未打开文件"));
    styleWidget(topFile_, QStringLiteral("color:%1;"), {&textSecondary});
    topFile_->setTextInteractionFlags(Qt::NoTextInteraction);
    h->addWidget(topFile_, 1);

    auto* btnOpen = new QPushButton(QStringLiteral("打开文件"));
    btnOpen->setObjectName("primary");
    connect(btnOpen, &QPushButton::clicked, this, &ScopeWindow::onOpenDialog);
    h->addWidget(btnOpen);

    btnPlay_ = new QPushButton(QStringLiteral("▶ 播放"));
    btnPlay_->setEnabled(false);
    connect(btnPlay_, &QPushButton::clicked, this, &ScopeWindow::onTogglePlay);
    h->addWidget(btnPlay_);

    auto* btnShot = new QPushButton(QStringLiteral("截图"));
    btnShot->setEnabled(false);
    btnShot->setObjectName("ghostBtn");   // 次级操作：留下来但别和"打开文件"抢视线
    connect(btnShot, &QPushButton::clicked, this, &ScopeWindow::onSnapshot);
    h->addWidget(btnShot);

    auto* btnCsv = new QPushButton(QStringLiteral("导出 CSV"));
    btnCsv->setEnabled(false);
    btnCsv->setObjectName("ghostBtn");
    connect(btnCsv, &QPushButton::clicked, this, &ScopeWindow::onExportCsv);
    h->addWidget(btnCsv);

    // 工程：一个按钮挂两项，顶栏在 1300 px 宽度下已经放不下第二个按钮了
    auto* btnProject = new QPushButton(QStringLiteral("工程"));
    btnProject->setObjectName("ghostBtn");
    btnProject->setCursor(Qt::PointingHandCursor);
    auto* projectMenu = new QMenu(btnProject);
    projectMenu->addAction(QStringLiteral("保存工程…"), this, &ScopeWindow::onSaveProject);
    projectMenu->addAction(QStringLiteral("打开工程…"), this, &ScopeWindow::onOpenProject);
    projectMenu->addAction(QStringLiteral("检查文件参数…"), this, &ScopeWindow::onInspectFile);
    // 最近打开：每次弹出时重建（文件可能已被删/改名，用 QMenu::aboutToShow 过滤掉）
    recentMenu_ = projectMenu->addMenu(QStringLiteral("最近打开"));
    connect(recentMenu_, &QMenu::aboutToShow, this, [this] {
        recentMenu_->clear();
        const QStringList list = recentFiles();
        if (list.isEmpty()) {
            auto* none = recentMenu_->addAction(QStringLiteral("（还没有记录）"));
            none->setEnabled(false);
            return;
        }
        for (const QString& f : list) {
            const bool exists = QFileInfo::exists(f);
            auto* a = recentMenu_->addAction(QFileInfo(f).fileName());
            a->setToolTip(f);
            a->setEnabled(exists);
            connect(a, &QAction::triggered, this, [this, f] {
                QString err;
                if (!openFile(f, &err)) {
                    lblWarning_->setText(QStringLiteral("打开失败：%1").arg(err));
                    return;
                }
                lblWarning_->setText(QStringLiteral("已打开 %1").arg(QFileInfo(f).fileName()));
                rememberRecentFile(f);
            });
        }
        recentMenu_->addSeparator();
        recentMenu_->addAction(QStringLiteral("清空记录"), this, [] {
            QSettings().remove(QStringLiteral("recent/files"));
        });
    });
    projectMenu->addSeparator();
    projectMenu->addAction(QStringLiteral("导出片段（SigMF）…"), this, &ScopeWindow::onExportClip);
    projectMenu->addAction(QStringLiteral("全文件扫描（后台）…"), this, &ScopeWindow::onScanFile);
    projectMenu->addAction(QStringLiteral("批量扫描目录…"), this, &ScopeWindow::onScanDir);
    // 预设：把"怎么看"存成具名档，一键切换（工程文件是一次性的，预设是反复用的）
    presetMenu_ = projectMenu->addMenu(QStringLiteral("预设"));
    connect(presetMenu_, &QMenu::aboutToShow, this, &ScopeWindow::rebuildPresetMenu);
    rebuildPresetMenu();
    projectMenu->addAction(QStringLiteral("打开声卡（实时输入）…"), this, [this] {
        const QStringList names = audioDeviceNames();
        if (names.isEmpty()) {
            lblWarning_->setText(QStringLiteral("系统里没有可用的录音设备"));
            lblWarning_->setVisible(true);
            return;
        }
        bool ok = false;
        const QString pick = QInputDialog::getItem(this, QStringLiteral("选择输入设备"),
                                                   QStringLiteral("录音设备（waveIn 口径）"), names,
                                                   0, false, &ok);
        if (!ok) return;
        QString err;
        if (!openAudio(names.indexOf(pick), audioRate_, &err)) {
            lblWarning_->setText(QStringLiteral("打开声卡失败：%1").arg(err));
            lblWarning_->setVisible(true);
        }
    });

    // 监视目录：勾上就盯，再点取消。采集时最常用的"盯着目录等文件"。
    actWatch_ = projectMenu->addAction(QStringLiteral("监视目录（新文件自动打开）"));
    actWatch_->setCheckable(true);
    connect(actWatch_, &QAction::triggered, this, [this](bool on) {
        if (!on) {
            setWatchDir(QString());
            return;
        }
        const QString dir = QFileDialog::getExistingDirectory(
            this, QStringLiteral("选择要监视的目录"),
            path_.isEmpty() ? QString() : QFileInfo(path_).absolutePath());
        if (dir.isEmpty()) {
            actWatch_->setChecked(false);
            return;
        }
        setWatchDir(dir);
    });
    btnProject->setMenu(projectMenu);
    h->addWidget(btnProject);

    // 视图：三块中央面板的显隐（与右键菜单同源）。藏起来的面板只能从这里/右键菜单放回来，
    // 所以这个入口必须一直在顶栏上，不能做成会跟着面板一起消失的浮动控件。
    auto* btnView = new QPushButton(QStringLiteral("视图"));
    btnView->setObjectName("ghostBtn");
    btnView->setCursor(Qt::PointingHandCursor);
    auto* viewMenu = new QMenu(btnView);
    const char* paneNames[PaneCount] = {"频谱", "瀑布", "信号列表"};
    for (int i = 0; i < PaneCount; ++i) {
        auto* a = viewMenu->addAction(QString::fromUtf8(paneNames[i]));
        a->setCheckable(true);
        a->setChecked(true);
        connect(a, &QAction::triggered, this, [this, i](bool on) { setPaneVisible(i, on); });
        viewActs_[i] = a;
    }
    viewMenu->addSeparator();
    viewMenu->addAction(QStringLiteral("全部显示"), this, [this] {
        for (int i = 0; i < PaneCount; ++i) setPaneVisible(i, true);
    });
    viewMenu->addSeparator();
    // 浅色主题：会议室投影/截图印报告用；勾选状态跟着人走（QSettings）
    auto* aLight = viewMenu->addAction(QStringLiteral("浅色主题"));
    aLight->setCheckable(true);
    aLight->setChecked(ss::theme::mode() == ss::theme::Mode::Light);
    connect(aLight, &QAction::triggered, this, [this, aLight](bool on) {
        setLightTheme(on);
        aLight->setChecked(lightTheme());
        if (persistLayout_) {
            QSettings().setValue(QStringLiteral("ui/theme"),
                                 lightTheme() ? QStringLiteral("light") : QStringLiteral("dark"));
        }
    });
    lightThemeAct_ = aLight;
    viewMenu->addSeparator();
    // 软件渲染（无 GPU）：机器没有 3D 加速、远程桌面、虚拟机里 GL 3.3 起不来时用。
    // 换的是瀑布后端的实现（QOpenGLWidget → QPainter），后端在构造 ScopeWindow 时
    // 就定了，勾选只能"下次启动生效"——这一点必须写在提示里，否则用户会以为没生效。
    auto* aSoft = viewMenu->addAction(QStringLiteral("软件渲染（无 GPU，重启生效）"));
    aSoft->setCheckable(true);
    aSoft->setChecked(softwareGl_);
    connect(aSoft, &QAction::triggered, this, [this, aSoft](bool on) {
        softwareGl_ = on;
        if (persistLayout_) QSettings().setValue(QStringLiteral("ui/softwareGl"), on);
        aSoft->setChecked(on);
        if (lblWarning_) {
            lblWarning_->setText(on ? QStringLiteral("已记录：下次启动用软件渲染（重启生效）")
                                    : QStringLiteral("已记录：下次启动优先用显卡加速（重启生效）"));
            lblWarning_->setVisible(true);
        }
    });
    softGlAct_ = aSoft;
    viewMenu->addSeparator();
    // 瀑布"满一屏就清空"。默认开：默认历史是 600 s，一路播下去底部永远压着十分钟前
    // 的内容，看着像在堆积；关掉就是原来的环形滚动（旧行自己滚出去，不整屏清）。
    auto* aTrim = viewMenu->addAction(QStringLiteral("瀑布满一屏清空（不堆积）"));
    aTrim->setCheckable(true);
    const bool trimOn = !QSettings().contains(QStringLiteral("ui/wfTrim"))
                            ? true
                            : QSettings().value(QStringLiteral("ui/wfTrim")).toBool();
    aTrim->setChecked(trimOn);
    trimWfAct_ = aTrim;
    connect(aTrim, &QAction::triggered, this, [this](bool on) {
        if (wf_) wf_->setTrimAtCapacity(on);
        if (persistLayout_) QSettings().setValue(QStringLiteral("ui/wfTrim"), on);
        if (lblWarning_) {
            lblWarning_->setText(on ? QStringLiteral("瀑布：写满当前历史长度就清屏重来")
                                    : QStringLiteral("瀑布：环形滚动，旧行自己滚出去"));
            lblWarning_->setVisible(true);
        }
    });
    viewMenu->addSeparator();
    viewMenu->addAction(QStringLiteral("日志与版本…"), this, [this] {
        const QString lp = QString::fromStdString(ss::logFilePath());
        QMessageBox mb(this);
        mb.setWindowTitle(QStringLiteral("关于 SpectraScope"));
        mb.setTextFormat(Qt::PlainText);
        mb.setText(QStringLiteral("SpectraScope %1\n频谱瀑布分析仪\n\nQt %2 · %3\n日志文件：%4")
                       .arg(QString::fromUtf8(ss::kAppVersion), qVersion(),
                            softwareGl_ ? QStringLiteral("软件渲染（无 GPU）") : QStringLiteral("显卡加速"),
                            lp.isEmpty() ? QStringLiteral("（本次未启用日志）") : lp));
        QPushButton* openBtn = mb.addButton(QStringLiteral("打开日志文件夹"), QMessageBox::ActionRole);
        if (!lp.isEmpty()) openBtn->setEnabled(true);
        mb.addButton(QMessageBox::Close);
        mb.exec();
        if (mb.clickedButton() == openBtn && !lp.isEmpty())
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(lp).absolutePath()));
    });
    btnView->setMenu(viewMenu);
    h->addWidget(btnView);

    // 右栏折叠（窄屏自动折叠，见 resizeEvent）
    btnRight_ = new QPushButton(QStringLiteral("隐藏右栏"));
    btnRight_->setObjectName("ghostBtn");
    btnRight_->setCursor(Qt::PointingHandCursor);
    connect(btnRight_, &QPushButton::clicked, this, &ScopeWindow::toggleRightPanel);
    h->addWidget(btnRight_);

    btnFull_ = new QPushButton(QStringLiteral("全屏"));
    btnFull_->setObjectName("ghostBtn");
    btnFull_->setCursor(Qt::PointingHandCursor);
    btnFull_->setToolTip(QStringLiteral("F11 切换，Esc 退出"));
    connect(btnFull_, &QPushButton::clicked, this, &ScopeWindow::toggleFullscreen);
    h->addWidget(btnFull_);

    return bar;
}

void ScopeWindow::toggleFullscreen() {
    if (isFullScreen()) {
        showNormal();
        if (btnFull_) btnFull_->setText(QStringLiteral("全屏"));
    } else {
        showFullScreen();
        if (btnFull_) btnFull_->setText(QStringLiteral("退出全屏"));
    }
}

void ScopeWindow::setRightPanelCollapsed(bool on) {
    if (!rightPanel_ || rightCollapsed_ == on) return;
    rightCollapsed_ = on;
    rightPanel_->setVisible(!on);
    if (btnRight_) btnRight_->setText(on ? QStringLiteral("显示右栏") : QStringLiteral("隐藏右栏"));
}

void ScopeWindow::toggleRightPanel() { setRightPanelCollapsed(!rightCollapsed_); }

// 窄屏（笔记本 1366×768 这类）自动把右栏收起来，否则中央两张图会被压到 900 px 以下。
// 用两个阈值做滞回，避免在临界宽度上拖窗口时右栏反复闪。
void ScopeWindow::resizeEvent(QResizeEvent* e) {
    QMainWindow::resizeEvent(e);
    if (helpOverlay_ && helpOverlay_->isVisible()) {
        if (QWidget* c = centralWidget())
            helpOverlay_->move(std::max(0, (c->width() - helpOverlay_->width()) / 2),
                               std::max(0, (c->height() - helpOverlay_->height()) / 2));
    }
    if (emptyHint_) updateEmptyHint();   // 里面自己判断该不该显示
    if (!rightPanel_) return;
    const int w = width();
    if (!rightCollapsed_ && w < 1340) setRightPanelCollapsed(true);
    else if (rightCollapsed_ && w > 1420) setRightPanelCollapsed(false);
}

bool ScopeWindow::eventFilter(QObject* watched, QEvent* event) {
    // 检测表视口变宽/变窄（拖分栏、窗口最大化）时把七列等比例铺满，别留一条空白
    if (event->type() == QEvent::Resize && detTable_ && watched == detTable_->viewport()) {
        fitDetectionColumns();
        return QMainWindow::eventFilter(watched, event);
    }
    if (event->type() != QEvent::KeyPress) return QMainWindow::eventFilter(watched, event);
    auto* k = static_cast<QKeyEvent*>(event);
    // 只在主窗口自己的控件树上拦；对话框、弹出菜单里的键盘照常
    if (!isAncestorOf(qobject_cast<QWidget*>(watched)) && watched != this)
        return QMainWindow::eventFilter(watched, event);
    // 文本输入框里的空格是空格，不是播放；数字框里的 1/2/3 同理是数字
    if (qobject_cast<QLineEdit*>(watched) || qobject_cast<QTextEdit*>(watched) ||
        qobject_cast<QPlainTextEdit*>(watched) || qobject_cast<QAbstractSpinBox*>(watched))
        return QMainWindow::eventFilter(watched, event);

    // 速查浮层开着时，任何键先关它（空格不该在浮层盖着的时候把播放点了）
    if (helpOverlay_ && helpOverlay_->isVisible() && k->key() != Qt::Key_F1) {
        showHelpOverlay(false);
        k->accept();
        return true;
    }

    if (k->key() == Qt::Key_F1 && k->modifiers() == Qt::NoModifier) {
        showHelpOverlay(!(helpOverlay_ && helpOverlay_->isVisible()));
        k->accept();
        return true;
    }
    if (k->key() == Qt::Key_O && (k->modifiers() & Qt::ControlModifier)) {
        onOpenDialog();
        k->accept();
        return true;
    }
    if (k->key() == Qt::Key_G && (k->modifiers() & Qt::ControlModifier)) {
        onGotoFrequency();
        k->accept();
        return true;
    }
    if (k->modifiers() == Qt::NoModifier) {
        switch (k->key()) {
            // 1/2/3 直接开关三块面板：隐藏只靠右键菜单太隐蔽，给个键位
            case Qt::Key_1: setPaneVisible(PaneSpectrum, !paneVisible(PaneSpectrum)); k->accept(); return true;
            case Qt::Key_2: setPaneVisible(PaneWaterfall, !paneVisible(PaneWaterfall)); k->accept(); return true;
            case Qt::Key_3: setPaneVisible(PaneSignalList, !paneVisible(PaneSignalList)); k->accept(); return true;
            case Qt::Key_H: toggleRightPanel(); k->accept(); return true;
            case Qt::Key_S: onSnapshot(); k->accept(); return true;
            case Qt::Key_D:
                if (cbDetect_) cbDetect_->setChecked(!cbDetect_->isChecked());
                k->accept();
                return true;
            default: break;
        }
    }
    if (k->key() == Qt::Key_Space && !(k->modifiers() & Qt::ControlModifier)) {
        if (playing_) pause();
        else play();
        k->accept();
        return true;
    }
    if ((k->modifiers() & Qt::AltModifier) &&
        (k->key() == Qt::Key_Left || k->key() == Qt::Key_Right)) {
        const int bins = std::max(1, fftN_);
        const double step = 1.0 / bins * (k->key() == Qt::Key_Left ? -1.0 : 1.0);
        const ss::ViewRange r = ss::panned(range_, step);
        if (!(r == range_)) onViewRangeChanged(r);
        k->accept();
        return true;
    }
    return QMainWindow::eventFilter(watched, event);
}

// 速查浮层：盖在中央区上的一块半透明面板，任意键 / F1 / Esc 关掉。
// 不做成独立对话框，是因为它要能跟着窗口截图（对，就是为了能取证）。
void ScopeWindow::showHelpOverlay(bool on) {
    if (!helpOverlay_) {
        auto* box = new QFrame(centralWidget());
        box->setObjectName("helpOverlay");
        box->setFrameShape(QFrame::NoFrame);
        auto* v = new QVBoxLayout(box);
        v->setContentsMargins(22, 18, 22, 18);
        v->setSpacing(6);
        auto* title = new QLabel(QStringLiteral("键盘与鼠标"));
        styleWidget(title, QStringLiteral("color:%1;font-size:15px;font-weight:600;"), {&textPrimary});
        v->addWidget(title);

        const char* rows[][2] = {
            {"空格", "播放 / 暂停"},
            {"Alt + ← →", "平移频率（1 bin）"},
            {"1 / 2 / 3", "显示 / 隐藏 频谱 / 瀑布 / 信号列表"},
            {"H", "收起 / 展开右栏"},
            {"S", "截图存盘"},
            {"Ctrl + O", "打开文件"},
            {"Ctrl + G", "跳到某个频率（1626.271M 这种写法也认）"},
            {"D", "检测开关（阈值线 + 表）"},
            {"F11 / Esc", "全屏 / 退出全屏"},
            {"F1", "打开 / 关闭这份速查"},
            {"", ""},
            {"滚轮（瀑布）", "回看历史"},
            {"双击（瀑布）", "回到实时"},
            {"左键拖（图内）", "按框选缩放频率"},
            {"中键拖（图内）", "平移频率"},
            {"点表行", "缩放到该信号"},
            {"点表头", "按该列排序（再点反向）"},
        };
        auto* grid = new QGridLayout;
        grid->setContentsMargins(0, 4, 0, 0);
        grid->setHorizontalSpacing(14);
        grid->setVerticalSpacing(3);
        grid->setColumnMinimumWidth(0, 96);
        grid->setColumnStretch(1, 1);   // 描述列吃掉剩余宽度，整块才不会缩在右半边
        int r = 0;
        for (const auto& row : rows) {
            if (row[0][0] == '\0') { ++r; continue; }
            auto* kk = new QLabel(QString::fromUtf8(row[0]));
            styleWidget(kk, QStringLiteral("color:%1;font-weight:600;"), {&accent});
            auto* dd = new QLabel(QString::fromUtf8(row[1]));
            styleWidget(dd, QStringLiteral("color:%1;"), {&textSecondary});
            grid->addWidget(kk, r, 0, Qt::AlignRight | Qt::AlignVCenter);
            grid->addWidget(dd, r, 1, Qt::AlignLeft | Qt::AlignVCenter);
            ++r;
        }
        v->addLayout(grid);
        v->addStretch(1);
        auto* hint = new QLabel(QStringLiteral("按任意键关闭"));
        styleWidget(hint, QStringLiteral("color:%1;"), {&textTertiary});
        v->addWidget(hint);

        styleWidget(box,
                    QStringLiteral("QFrame#helpOverlay{background:%1;border:1px solid %2;border-radius:10px;}"),
                    {&bgElevated, &lineStrong});
        // 高度交给布局自己算（SetFixedSize）：省得多出半屏空白或把最后一行切掉
        v->setSizeConstraint(QLayout::SetFixedSize);
        box->setMinimumWidth(470);
        helpOverlay_ = box;
    }
    if (on) {
        // 居中盖住中央区；跟着窗口大小走（resizeEvent 里也会重摆）
        if (QWidget* c = centralWidget()) {
            helpOverlay_->move(std::max(0, (c->width() - helpOverlay_->width()) / 2),
                               std::max(0, (c->height() - helpOverlay_->height()) / 2));
        }
        helpOverlay_->raise();
        helpOverlay_->show();
    } else {
        helpOverlay_->hide();
    }
}

void ScopeWindow::keyPressEvent(QKeyEvent* e) {    if (e->key() == Qt::Key_F11) {
        toggleFullscreen();
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_Escape && isFullScreen()) {
        toggleFullscreen();
        e->accept();
        return;
    }
    // 空格 / Alt+←→ 走 eventFilter（子控件有焦点时也要生效），这里不再重复处理
    QMainWindow::keyPressEvent(e);
}

QWidget* ScopeWindow::buildLeftPanel() {
    auto* panel = new QWidget;
    panel->setObjectName("panel");
    panel->setFixedWidth(272);

    auto* scroll = new QScrollArea(panel);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* inner = new QWidget;
    inner->setObjectName("panel");
    auto* v = new QVBoxLayout(inner);
    v->setContentsMargins(16, 16, 16, 16);
    v->setSpacing(12);

    v->addWidget(sectionTitle(QStringLiteral("文件源")));
    v->addWidget(fieldBlock(QStringLiteral("文件名"), &lblFileName_, true));
    v->addWidget(fieldBlock(QStringLiteral("格式 / 样点类型"), &lblFileFormat_));
    v->addWidget(fieldBlock(QStringLiteral("字节序 / 排布"), &lblSampleType_));
    v->addWidget(fieldBlock(QStringLiteral("数据大小"), &lblSize_));
    v->addWidget(fieldBlock(QStringLiteral("时长"), &lblDuration_));
    lblWarning_ = makeCaption(QString());
    lblWarning_->setWordWrap(true);
    styleWidget(lblWarning_, QStringLiteral("color:%1;"), {&warning});
    v->addWidget(lblWarning_);

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("频率与采样")));
    v->addWidget(fieldBlock(QStringLiteral("采样率"), &lblRate_));
    v->addWidget(fieldBlock(QStringLiteral("中心频率"), &lblCenter_));

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("频谱参数")));
    v->addWidget(fieldBlock(QStringLiteral("FFT 点数"), &lblFft_));
    v->addWidget(fieldBlock(QStringLiteral("每列 bin 数"), &lblBins_));
    v->addWidget(fieldBlock(QStringLiteral("行间步进"), &lblHop_));
    // 历史长度不再单占一行：下拉本身就写着当前值，行数放进 tooltip。
    // 左栏 272 px、窗口 950 高时本来就贴底，v3.7 加了进度条，这行得让位。
    fieldBlock(QStringLiteral("历史长度"), &lblHistory_);
    // 可配置参数：FFT 点数（改完按当前文件重开，DSP 缓冲要按新点数重建）
    {
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeCaption(QStringLiteral("FFT 设定")));
        auto* cb = new QComboBox;
        cb->setObjectName("spin");
        cb->setCursor(Qt::PointingHandCursor);
        for (int n : {4096, 8192, 16384, 32768, 65536, 131072, 262144})
            cb->addItem(QString::number(n), n);
        cb->setToolTip(QStringLiteral("改了就按当前文件重开一次：点数决定频率分辨率与单行成本"));
        cbFft_ = cb;
        connect(cb, &QComboBox::activated, this, [this](int idx) {
            const int n = cbFft_->itemData(idx).toInt();
            fftOverride_ = n;
            if (path_.isEmpty()) {
                lblWarning_->setText(QStringLiteral("FFT 点数已设为 %1，打开文件时生效").arg(n));
                lblWarning_->setVisible(true);
                return;
            }
            const QString keep = path_;
            QString err;
            if (!openFile(keep, &err)) {
                lblWarning_->setText(QStringLiteral("按 FFT %1 重开失败：%2").arg(n).arg(err));
                lblWarning_->setVisible(true);
            }
        });
        row->addWidget(cb, 1);
        v->addLayout(row);
    }
    // 瀑布历史长度：只改"画多少 / 攒多久算满"，纹理容量在开机时就定死，所以立即生效
    {
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeCaption(QStringLiteral("瀑布历史")));
        auto* cb = new QComboBox;
        cb->setObjectName("spin");
        cb->setCursor(Qt::PointingHandCursor);
        const int opts[] = {1, 5, 10, 30, 60};
        for (int s : opts) cb->addItem(QStringLiteral("%1 s").arg(s), s);
        cb->setToolTip(QStringLiteral("瀑布显示多久的历史；开「满一屏清空」时也就是多久翻一页"));
        cbHistory_ = cb;
        connect(cb, &QComboBox::activated, this, [this](int idx) {
            historySec_ = cbHistory_->itemData(idx).toInt();
            if (wf_) wf_->setHistorySeconds(historySec_);
            if (lblHistory_) {
                lblHistory_->setText(QStringLiteral("%1 s（%2 行）")
                                         .arg(historySec_)
                                         .arg(historySec_ * rowsPerSec_));
            }
            lblWarning_->setText(QStringLiteral("瀑布历史改为 %1 s").arg(historySec_));
            lblWarning_->setVisible(true);
        });
        row->addWidget(cb, 1);
        v->addLayout(row);
    }
    // 刷新率：每秒出几帧（也就是瀑布每秒几行）。改完按当前文件重开——
    // hop = fs / 行速率、DSP 的行节拍都按它算，运行期改会撕裂时间轴，重开最干净。
    {
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeCaption(QStringLiteral("刷新率")));
        auto* cb = new QComboBox;
        cb->setObjectName("spin");
        cb->setCursor(Qt::PointingHandCursor);
        for (int r : {5, 10, 20, 30, 60, 120}) cb->addItem(QStringLiteral("%1 帧/s").arg(r), r);
        cb->setToolTip(QStringLiteral("每秒抽几帧刷新：越高越流畅、越吃 CPU；改完按当前文件重开"));
        if (persistLayout_)
            rowsPerSec_ = std::clamp(QSettings().value(QStringLiteral("ui/rowsPerSec"), rowsPerSec_).toInt(), 1, 200);
        for (int i = 0; i < cb->count(); ++i)
            if (cb->itemData(i).toInt() == rowsPerSec_) cb->setCurrentIndex(i);
        cbRate_ = cb;
        connect(cb, &QComboBox::activated, this, [this](int idx) {
            const int r = cbRate_->itemData(idx).toInt();
            rowsPerSec_ = std::clamp(r, 1, 200);
            QSettings st;
            st.setValue(QStringLiteral("ui/rowsPerSec"), rowsPerSec_);
            if (path_.isEmpty()) {
                lblWarning_->setText(QStringLiteral("刷新率已设为 %1 帧/s，打开文件时生效").arg(rowsPerSec_));
                lblWarning_->setVisible(true);
                return;
            }
            const QString keep = path_;
            QString err;
            if (!openFile(keep, &err)) {
                lblWarning_->setText(QStringLiteral("按 %1 帧/s 重开失败：%2").arg(r).arg(err));
                lblWarning_->setVisible(true);
            }
        });
        row->addWidget(cb, 1);
        v->addLayout(row);
    }

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("播放")));
    {
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeCaption(QStringLiteral("速度")));
        spSpeed_ = new QDoubleSpinBox;
        spSpeed_->setObjectName("spin");
        spSpeed_->setRange(0.25, 4.0);
        spSpeed_->setSingleStep(0.25);
        spSpeed_->setDecimals(2);
        spSpeed_->setValue(speed_);
        spSpeed_->setSuffix(QStringLiteral(" ×"));
        // 速度只改"每秒出多少行"，不改 FFT/列数：时间轴跨度跟着变，读数仍按行号算
        connect(spSpeed_, &QDoubleSpinBox::valueChanged, this,
                [this](double v) { speed_ = std::clamp(v, 0.25, 4.0); });
        row->addWidget(spSpeed_, 1);
        v->addLayout(row);

        auto* row2 = new QHBoxLayout;
        row2->setSpacing(6);
        auto* bIn = new QPushButton(QStringLiteral("设入点"));
        bIn->setObjectName("ghostBtn");
        btnIn_ = bIn;
        connect(bIn, &QPushButton::clicked, this, [this] {
            if (!src_) return;
            inSample_ = posSample_;
            if (outSample_ > 0 && outSample_ <= inSample_) outSample_ = -1;
            lblInOut_->setText(inOutText());
        });
        auto* bOut = new QPushButton(QStringLiteral("设出点"));
        bOut->setObjectName("ghostBtn");
        btnOut_ = bOut;
        connect(bOut, &QPushButton::clicked, this, [this] {
            if (!src_) return;
            outSample_ = posSample_;
            if (inSample_ >= 0 && outSample_ <= inSample_) inSample_ = -1;
            lblInOut_->setText(inOutText());
        });
        row2->addWidget(bIn);
        row2->addWidget(bOut);
        v->addLayout(row2);

        // 进度：文件有多长、播到哪，靠这一条。拖动中只动滑块不动数据，
        // 松手才 seek——每移动 1 px 就 resetHistory + seek 会把播放拖成幻灯片。
        lblPos_ = makeCaption(QStringLiteral("—"));
        lblPos_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        slProg_ = new QSlider(Qt::Horizontal);
        slProg_->setObjectName(QStringLiteral("posSlider"));
        slProg_->setRange(0, 1000);
        slProg_->setSingleStep(10);
        slProg_->setPageStep(100);
        slProg_->setCursor(Qt::PointingHandCursor);
        slProg_->setToolTip(QStringLiteral("拖动跳到任意位置；跳转会清空瀑布历史与检测表，"
                                          "与「从这一刻重新看」的预期一致"));
        connect(slProg_, &QSlider::sliderReleased, this, [this] {
            if (!slProg_) return;
            seekToSeconds(double(slProg_->value()) / 1000.0 * durationSeconds());
            syncProgressUi();
        });
        auto* rowProg = new QHBoxLayout;
        rowProg->setSpacing(6);
        rowProg->addWidget(slProg_, 1);
        rowProg->addWidget(lblPos_);
        v->addLayout(rowProg);

        auto* row3 = new QHBoxLayout;
        row3->setSpacing(6);
        auto* cbLoop = new QCheckBox(QStringLiteral("循环"));
        // 循环默认关：播放器的基本语义是"播完就停在末尾"，想连续跑再手动勾。
        if (persistLayout_) loop_ = QSettings().value(QStringLiteral("ui/loop"), false).toBool();
        cbLoop->setChecked(loop_);
        cbLoop_ = cbLoop;
        cbLoop->setCursor(Qt::PointingHandCursor);
        connect(cbLoop, &QCheckBox::toggled, this, [this](bool on) {
            loop_ = on;
            if (dsp_) dsp_->setLoop(on);
            if (persistLayout_) QSettings().setValue(QStringLiteral("ui/loop"), on);
        });
        row3->addWidget(cbLoop);
        auto* bClear = new QPushButton(QStringLiteral("清除"));
        bClear->setObjectName("ghostBtn");
        connect(bClear, &QPushButton::clicked, this, [this] {
            inSample_ = outSample_ = -1;
            lblInOut_->setText(inOutText());
        });
        row3->addStretch(1);
        row3->addWidget(bClear);
        v->addLayout(row3);

        lblInOut_ = makeCaption(inOutText());
        v->addWidget(lblInOut_);
    }

    v->addStretch(1);
    scroll->setWidget(inner);

    auto* lay = new QVBoxLayout(panel);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->addWidget(scroll);
    auto* right = new QFrame;
    right->setFixedWidth(1);
    styleWidget(right, QStringLiteral("background:%1;border:none;"), {&lineSubtle});
    lay->addWidget(right, 0, Qt::AlignRight);
    return panel;
}

QWidget* ScopeWindow::buildCenter() {
    auto* center = new QWidget;
    auto* v = new QVBoxLayout(center);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);

    // 文档 3.2 + v3.0：中央区三块可拖动分栏 —— 频谱 / 瀑布 / 信号列表。
    // 信号列表从右栏搬过来是因为它才是"看数据"的主对象，右栏留给参数与读数；
    // 三块都能右键隐藏（「视图」菜单或右键菜单再放出来），隐藏后分栏自动让位。
    auto* split = new QSplitter(Qt::Vertical);
    split->setObjectName("centerSplit");
    split->setHandleWidth(3);
    split->setChildrenCollapsible(false);

    spectrum_ = new SpectrumView;
    connect(spectrum_, &SpectrumView::viewRangeChanged, this, &ScopeWindow::onViewRangeChanged);
    // 跨视图十字游标：谁动谁报，另一个只画线，不回环
    connect(spectrum_, &SpectrumView::cursorMoved, this, [this](double t, bool active) {
        if (wf_) wf_->setLinkedCursor(t, active);
    });
    spectrumPane_ = spectrum_;
    spectrumPane_->setObjectName(QStringLiteral("paneSpectrum"));
    split->addWidget(spectrumPane_);

    auto* wfWrap = new QWidget;
    auto* wv = new QVBoxLayout(wfWrap);
    // 左右留白与频谱的坐标轴区同宽，两图共用一条频率轴（见 Theme.hpp 的 kPlotInset*）
    wv->setContentsMargins(kPlotInsetLeft, 0, kPlotInsetRight, 0);
    wv->setSpacing(0);

    // 后端选择：没有 3D 加速（或用户勾了「软件渲染」）时走纯 QPainter 的软件版。
    // 两版都实现 WaterfallApi，上层调用一字不改。
    if (softwareGl_) wf_ = new SoftwareWaterfallView;
    else wf_ = new WaterfallView;
    WaterfallApi::Config vc;
    vc.columns = columns_;
    vc.rowsPerSecond = rowsPerSec_;
    // GL 版按 600 s 预分配纹理，显示多久由 setHistorySeconds 决定；软件版按显示长度分配内存
    vc.historySeconds = 600;
    wf_->setConfig(vc);
    wf_->setHistorySeconds(historySec_);
    // 初始"满屏清空"状态：跟「视图」菜单里那个勾一致（默认开，见 buildTopBar）
    {
        const bool trimOn = !QSettings().contains(QStringLiteral("ui/wfTrim"))
                                ? true
                                : QSettings().value(QStringLiteral("ui/wfTrim")).toBool();
        wf_->setTrimAtCapacity(trimOn);
    }
    wf_->setMinSpan(ss::minSpanForBins(std::max(1, fftN_)));
    // 回看手势：滚轮改 offset（要暂停），双击回实时（按需恢复播放）
    wf_->onHistoryOffsetChanged = [this](int64_t v) { onHistoryOffsetChanged(v); };
    wf_->onReturnToLiveRequested = [this] { onReturnToLive(); };
    // 频率手势：左键拖动缩放、中键拖动平移。两个视图各发一次，窗口统一落地再广播，
    // 保证频谱和瀑布永远看同一段频率（对不齐就会变成"两套口径"）。
    wf_->onViewRangeChanged = [this](const ss::ViewRange& r) { onViewRangeChanged(r); };
    wf_->onCursorMoved = [this](double t, bool active) {
        if (spectrum_) spectrum_->setLinkedCursor(t, active);
    };
    wf_->onTimeCursorMoved = [this](int back, bool active) { onTimeCursorMoved(back, active); };
    connect(spectrum_, &SpectrumView::markersChanged, this, &ScopeWindow::refreshMarkers);
    // 测量区间（Shift + 拖）：起止频率与带宽写进提示行，图上另有读数卡
    connect(spectrum_, &SpectrumView::measureBandChanged, this,
            [this](double fLo, double fHi, bool active) {
                if (!active) {
                    if (lblMeasure_) {
                        lblMeasure_->setText(QStringLiteral("测量已清除"));
                        lblMeasure_->setVisible(true);
                    }
                    return;
                }
                if (lblMeasure_) {
                    // 状态栏这一格塞不下六位小数+带宽，取 GHz 四位足够分辨
                    lblMeasure_->setText(QStringLiteral("测量 %1 – %2 GHz · %3 kHz")
                                             .arg(fLo / 1e9, 0, 'f', 4)
                                             .arg(fHi / 1e9, 0, 'f', 4)
                                             .arg((fHi - fLo) / 1e3, 0, 'f', 1));
                    lblMeasure_->setVisible(true);
                }
            });
    wv->addWidget(wf_->widget(), 1);

    axis_ = new TimeAxisStrip;
    wv->addWidget(axis_);
    waterfallPane_ = wfWrap;
    waterfallPane_->setObjectName(QStringLiteral("paneWaterfall"));
    split->addWidget(waterfallPane_);

    signalPane_ = buildSignalList();
    signalPane_->setObjectName(QStringLiteral("paneSignalList"));
    split->addWidget(signalPane_);

    centerSplit_ = split;
    split->setStretchFactor(0, 42);
    split->setStretchFactor(1, 44);
    split->setStretchFactor(2, 14);
    split->setSizes({350, 370, 215});

    // 三个面板都能右键出「隐藏/显示」菜单（视图本体也装了，鼠标点在画布上也算）
    installPaneMenu(spectrumPane_, QStringLiteral("频谱"));
    installPaneMenu(waterfallPane_, QStringLiteral("瀑布"));
    installPaneMenu(signalPane_, QStringLiteral("信号列表"));
    // 表格自己有更专门的右键菜单（缩放 / 设为 M1 M2 / 复制），见 onDetectionContextMenu；
    // 里面也带一条"隐藏信号列表"，所以不要再给它挂通用的面板菜单，否则一次右键弹两个。

    v->addWidget(split, 1);
    return center;
}

// 信号列表：标题行（启用 / 阈值 / 导出 / 取消扫描）+ 进度条 + 表格 + 摘要。
// 表格现在占据整块面板的高度，行数多了直接滚，不再像右栏那样固定 150 px 只露 6 行。
QWidget* ScopeWindow::buildSignalList() {
    auto* pane = new QWidget;
    pane->setObjectName("panel");
    auto* v = new QVBoxLayout(pane);
    v->setContentsMargins(12, 6, 12, 6);
    v->setSpacing(6);

    auto* head = new QHBoxLayout;
    head->setContentsMargins(0, 0, 0, 0);
    head->setSpacing(10);

    auto* title = sectionTitle(QStringLiteral("信号列表"));
    head->addWidget(title);
    head->addSpacing(4);

    cbDetect_ = new QCheckBox(QStringLiteral("启用"));
    cbDetect_->setChecked(true);
    cbDetect_->setCursor(Qt::PointingHandCursor);
    cbDetect_->setToolTip(QStringLiteral("阈值线 + 检测表；关掉后表清空、频谱上的括线也撤掉"));
    connect(cbDetect_, &QCheckBox::toggled, this, [this](bool) { onDetectionConfigChanged(); });
    head->addWidget(cbDetect_);

    auto* thrLabel = makeCaption(QStringLiteral("阈值 = 噪声底 +"));
    styleWidget(thrLabel, QStringLiteral("color:%1;"), {&textSecondary});
    head->addWidget(thrLabel);

    spThreshold_ = new QDoubleSpinBox;
    spThreshold_->setRange(0.0, 40.0);
    spThreshold_->setSingleStep(1.0);
    spThreshold_->setDecimals(1);
    spThreshold_->setSuffix(QStringLiteral(" dB"));
    spThreshold_->setValue(ss::DetectorConfig{}.aboveNoiseDb);
    spThreshold_->setFixedWidth(78);
    connect(spThreshold_, &QDoubleSpinBox::valueChanged, this,
            [this](double) { onDetectionConfigChanged(); });
    head->addWidget(spThreshold_);

    head->addStretch(1);

    lblScanState_ = makeCaption(QStringLiteral("—"));
    lblScanState_->setVisible(false);
    styleWidget(lblScanState_, QStringLiteral("color:%1;"), {&textTertiary});
    head->addWidget(lblScanState_);

    // 后台扫描：细进度条 + 取消（默认隐藏，扫完自动收起）
    scanBar_ = new QProgressBar;
    scanBar_->setObjectName("scanBar");
    scanBar_->setRange(0, 100);
    scanBar_->setValue(0);
    scanBar_->setTextVisible(false);
    scanBar_->setFixedHeight(6);
    scanBar_->setFixedWidth(120);
    scanBar_->setVisible(false);
    head->addWidget(scanBar_);

    btnScanCancel_ = new QPushButton(QStringLiteral("取消扫描"));
    btnScanCancel_->setObjectName("ghostBtn");
    btnScanCancel_->setCursor(Qt::PointingHandCursor);
    btnScanCancel_->setVisible(false);
    connect(btnScanCancel_, &QPushButton::clicked, this, [this] {
        if (scanJob_) scanJob_->cancel.store(true, std::memory_order_relaxed);
        if (batchJob_) batchJob_->cancel.store(true, std::memory_order_relaxed);
    });
    head->addWidget(btnScanCancel_);

    auto* btnDetCsv = new QPushButton(QStringLiteral("导出 CSV"));
    btnDetCsv->setObjectName("ghostBtn");
    btnDetCsv->setCursor(Qt::PointingHandCursor);
    connect(btnDetCsv, &QPushButton::clicked, this, &ScopeWindow::onExportDetections);
    head->addWidget(btnDetCsv);

    v->addLayout(head);

    detTable_ = new QTableWidget(0, kDetCols);
    detTable_->setObjectName("detTable");
    detTable_->setHorizontalHeaderLabels(
        {QStringLiteral("峰值频率"), QStringLiteral("峰值"), QStringLiteral("SNR"),
         QStringLiteral("带宽"), QStringLiteral("次数"), QStringLiteral("OBW 99%"),
         QStringLiteral("占空比"), QStringLiteral("漂移")});
    detTable_->verticalHeader()->setVisible(false);
    detTable_->setShowGrid(false);
    detTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    detTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    detTable_->setCursor(Qt::PointingHandCursor);
    connect(detTable_, &QTableWidget::cellClicked, this, &ScopeWindow::onDetectionActivated);
    connect(detTable_, &QTableWidget::cellDoubleClicked, this, &ScopeWindow::onDetectionZoom);
    detTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    detTable_->setFocusPolicy(Qt::NoFocus);
    // 最后一段不抢宽度：七列都给定宽后右侧留空，这样每一列都能拖、
    // 也不会出现"只剩漂移列 700 px 宽、值贴在屏外"的怪样子
    detTable_->horizontalHeader()->setStretchLastSection(false);
    // 列宽必须能拖：之前 0 号 Stretch、1..3 号 Fixed，等于整张表都拖不动，
    // 用户只能看固定布局。现在 7 列全 Interactive。
    connect(detTable_->horizontalHeader(), &QHeaderView::sectionClicked, this,
            &ScopeWindow::onDetectionHeaderClicked);
    detTable_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(detTable_, &QTableWidget::customContextMenuRequested, this,
            &ScopeWindow::onDetectionContextMenu);
    for (int c = 0; c < kDetCols; ++c)
        detTable_->horizontalHeader()->setSectionResizeMode(c, QHeaderView::Interactive);
    // 列序也放开：频率列被拖到右边时排序仍按 sectionClicked 的列号走
    detTable_->horizontalHeader()->setSectionsMovable(true);
    // 7 列默认宽合计 ~516 px（按 8pt 等宽字体最宽表头/最宽数值量出来的，不裁字）
    // 数值格式是 "1.999M" / "164.063k" / "+843.7k"，漂移列带头字符，要比带宽列宽一档。
    const int kDefaultWidths[kDetCols] = {118, 50, 50, 74, 46, 84, 52, 66};
    for (int c = 0; c < kDetCols; ++c) detTable_->setColumnWidth(c, kDefaultWidths[c]);
    detTable_->setMinimumHeight(64);
    // 中间栏是"读表"的地方：行高压到 18 px，一屏能多看两倍条目；频率列左对齐、数字列居中
    detTable_->verticalHeader()->setDefaultSectionSize(18);
    detTable_->horizontalHeader()->setFixedHeight(24);
    detTable_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    if (auto* h0 = detTable_->horizontalHeaderItem(0))
        h0->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    for (int c = 1; c < kDetCols; ++c)
        if (auto* hi = detTable_->horizontalHeaderItem(c))
            hi->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    styleWidget(detTable_,
                QStringLiteral("QTableWidget#detTable{background:%1;border:1px solid %2;color:%3;}"
                               "QHeaderView::section{background:%4;color:%5;border:none;padding:2px 6px;}"
                               "QTableWidget#detTable::item{padding:1px 4px;}"),
                {&bgBase, &lineSubtle, &textPrimary, &bgElevated, &textTertiary});
    v->addWidget(detTable_, 1);

    lblDetSummary_ = makeCaption(QStringLiteral("—"));
    lblDetSummary_->setWordWrap(false);
    styleWidget(lblDetSummary_, QStringLiteral("color:%1;"), {&textTertiary});
    v->addWidget(lblDetSummary_);
    // 初始化就铺满：布局还没算完时视口宽度是 0，等一拍再量
    detTable_->viewport()->installEventFilter(this);
    QTimer::singleShot(0, this, [this] { fitDetectionColumns(); });
    return pane;
}

// 七列等比例铺满可视宽度。缩放"当前"列宽而不是重置成默认值，所以用户手调过的相对比例
// （比如把漂移列拉宽）在窗口变大变小后仍然保留。每列给 28 px 下限，否则窄窗口会把表头压没。
void ScopeWindow::setFftOverride(int n) {
    fftOverride_ = (n >= 4096 && n <= 262144) ? n : 0;
}

void ScopeWindow::setWaterfallTrim(bool on) {
    if (wf_) wf_->setTrimAtCapacity(on);
    if (trimWfAct_) {
        QSignalBlocker blk(trimWfAct_);
        trimWfAct_->setChecked(on);
    }
    if (persistLayout_) QSettings().setValue(QStringLiteral("ui/wfTrim"), on);
}

bool ScopeWindow::waterfallTrim() const { return wf_ && wf_->trimAtCapacity(); }

void ScopeWindow::setWaterfallHistorySeconds(int s) {
    historySec_ = std::clamp(s, 1, 600);
    if (wf_) wf_->setHistorySeconds(historySec_);
    if (cbHistory_) {
        cbHistory_->setToolTip(QStringLiteral("纹理里保留 %1 s = %2 行；满一屏就清空时按这个行数翻页")
                                   .arg(historySec_)
                                   .arg(historySec_ * rowsPerSec_));
    }
    syncParamCombos();
}

int ScopeWindow::waterfallHistorySeconds() const { return wf_ ? wf_->historySeconds() : historySec_; }

int64_t ScopeWindow::waterfallClearRow() const { return wf_ ? wf_->clearRow() : 0; }

void ScopeWindow::fitDetectionColumns() {
    if (!detTable_ || !detTable_->viewport() || detTable_->columnCount() != kDetCols) return;
    const int avail = detTable_->viewport()->width();
    if (avail <= kDetCols * 28) return;
    int total = 0;
    for (int c = 0; c < kDetCols; ++c) total += detTable_->columnWidth(c);
    if (total <= 0) return;
    // 差 2 px 以内不动，避免 resize 抖动里反复改列宽触发又一次 resize
    if (std::abs(avail - total) <= 2) return;
    int used = 0;
    for (int c = 0; c < kDetCols - 1; ++c) {
        const int w = std::max(28, int(std::llround(double(detTable_->columnWidth(c)) * avail / total)));
        detTable_->setColumnWidth(c, w);
        used += w;
    }
    detTable_->setColumnWidth(kDetCols - 1, std::max(28, avail - used));
}

// 右键菜单：三块面板的显隐都在这里，切完立刻生效；至少保留一块，否则中间只剩一片空白
void ScopeWindow::installPaneMenu(QWidget* target, const QString& title) {
    if (!target) return;
    target->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(target, &QWidget::customContextMenuRequested, this, [this, title](const QPoint&) {
        QMenu m(this);
        auto* head = m.addAction(title);
        head->setEnabled(false);
        m.addSeparator();
        const char* names[PaneCount] = {"频谱", "瀑布", "信号列表"};
        for (int i = 0; i < PaneCount; ++i) {
            auto* a = m.addAction(QString::fromUtf8(names[i]));
            a->setCheckable(true);
            a->setChecked(paneVisible(i));
            connect(a, &QAction::triggered, this, [this, i](bool on) { setPaneVisible(i, on); });
        }
        m.addSeparator();
        m.addAction(QStringLiteral("全部显示"), this, [this] {
            for (int i = 0; i < PaneCount; ++i) setPaneVisible(i, true);
        });
        m.exec(QCursor::pos());
    });
}

QWidget* ScopeWindow::paneWidget(int which) const {
    switch (which) {
        case PaneSpectrum: return spectrumPane_;
        case PaneWaterfall: return waterfallPane_;
        case PaneSignalList: return signalPane_;
        default: return nullptr;
    }
}

bool ScopeWindow::paneVisible(int which) const {
    QWidget* w = paneWidget(which);
    return w && !w->isHidden();
}

void ScopeWindow::setPaneVisible(int which, bool on) {
    QWidget* w = paneWidget(which);
    if (!w) return;
    if (!on) {
        // 别让用户把三块全藏了——最后一块拒绝隐藏，并提示一声
        int shown = 0;
        for (int i = 0; i < PaneCount; ++i)
            if (i != which && paneVisible(i)) ++shown;
        if (shown == 0) {
            if (lblWarning_) lblWarning_->setText(QStringLiteral("至少保留一块面板（频谱 / 瀑布 / 信号列表）"));
            return;
        }
    }
    w->setVisible(on);
    if (which >= 0 && which < PaneCount && viewActs_[which])
        viewActs_[which]->setChecked(on);
    if (auto* split = qobject_cast<QSplitter*>(w->parentWidget())) {
        // 恢复显示时给一个合理高度，否则 Qt 会按 sizeHint 把面板压成一条缝
        if (on) {
            QList<int> sizes = split->sizes();
            if (which < sizes.size() && sizes[which] < 80) {
                sizes[which] = (which == PaneSignalList) ? 190 : 340;
                split->setSizes(sizes);
            }
        }
    }
}

// ---- 中央三块面板的公开入口（命令行 / ctest 与交互共用） ----
void ScopeWindow::showPane(int which, bool on) { setPaneVisible(which, on); }

bool ScopeWindow::isPaneShown(int which) const { return paneVisible(which); }

QList<int> ScopeWindow::setPaneSizes(int spectrumH, int waterfallH, int listH) {
    QWidget* w = spectrumPane_;
    auto* split = w ? qobject_cast<QSplitter*>(w->parentWidget()) : nullptr;
    if (!split) return {};
    QList<int> sizes = split->sizes();
    const int want[3] = {spectrumH, waterfallH, listH};
    for (int i = 0; i < 3 && i < sizes.size(); ++i)
        if (want[i] >= 0) sizes[i] = want[i];
    split->setSizes(sizes);
    return split->sizes();
}

QList<int> ScopeWindow::paneSizes() const {
    QWidget* w = spectrumPane_;
    auto* split = w ? qobject_cast<QSplitter*>(w->parentWidget()) : nullptr;
    return split ? split->sizes() : QList<int>{};
}

QString ScopeWindow::paneObjectName(int which) const {
    QWidget* w = paneWidget(which);
    return w ? w->objectName() : QString();
}

int ScopeWindow::paneHeight(int which) const {
    QWidget* w = paneWidget(which);
    return (w && w->isVisible()) ? w->height() : 0;
}

int ScopeWindow::paneAreaHeight() const {
    QWidget* w = spectrumPane_;
    QWidget* split = w ? w->parentWidget() : nullptr;
    return split ? split->height() : 0;
}

QWidget* ScopeWindow::buildRightPanel() {
    auto* panel = new QWidget;
    panel->setObjectName("panel");
    panel->setFixedWidth(312);

    auto* scroll = new QScrollArea(panel);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    rightScroll_ = scroll;
    auto* inner = new QWidget;
    inner->setObjectName("panel");
    auto* v = new QVBoxLayout(inner);
    v->setContentsMargins(16, 16, 16, 16);
    v->setSpacing(12);

    v->addWidget(sectionTitle(QStringLiteral("测量（本帧）")));
    v->addWidget(fieldBlock(QStringLiteral("峰值功率"), &lblPeak_));
    v->addWidget(fieldBlock(QStringLiteral("峰值频率"), &lblPeakFreq_));
    v->addWidget(fieldBlock(QStringLiteral("噪声底（20% 分位）"), &lblNoise_));
    v->addWidget(fieldBlock(QStringLiteral("峰值 SNR"), &lblSnr_));
    v->addWidget(fieldBlock(QStringLiteral("信号 SNR"), &lblSnrInt_));
    v->addWidget(fieldBlock(QStringLiteral("3 dB 带宽"), &lblBw3_));
    v->addWidget(fieldBlock(QStringLiteral("CNR（3 dB 带内）"), &lblCnr_));
    v->addWidget(fieldBlock(QStringLiteral("占用带宽 OBW 99%"), &lblObw_));
    v->addWidget(fieldBlock(QStringLiteral("信道功率（M1→M2）"), &lblChanPow_));

    v->addWidget(hRule());
    lblStatTitle_ = sectionTitle(QStringLiteral("统计（最近 60 帧）"));
    v->addWidget(lblStatTitle_);
    v->addWidget(fieldBlock(QStringLiteral("峰值 均值 / 最大 / 最小"), &lblStatMean_));
    v->addWidget(fieldBlock(QStringLiteral("波动 / 超阈占空比"), &lblStatSpread_));

    // ---- 数据健康（2.11 V1）----
    // 四个指标 + 一张幅度直方图。这里数的样本是 worker 真正送进 FFT 的那批，
    // 所以卡片结论与瀑布/频谱永远指向同一段数据（抽取、跳转、声卡都不例外）。
    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("数据健康")));
    lblHealthNote_ = makeValue(QStringLiteral("—"));
    lblHealthNote_->setWordWrap(true);
    styleWidget(lblHealthNote_, QStringLiteral("color:%1;"), {&textTertiary});
    v->addWidget(lblHealthNote_);
    v->addWidget(fieldBlock(QStringLiteral("峰值 / RMS"), &lblHealthPeak_));
    v->addWidget(fieldBlock(QStringLiteral("直流（I / Q）"), &lblHealthDc_));
    v->addWidget(fieldBlock(QStringLiteral("削波（|x| ≥ −0.01 dB）"), &lblHealthClip_));
    v->addWidget(fieldBlock(QStringLiteral("IQ 幅度不平衡"), &lblHealthIq_));
    healthHist_ = new HealthHistogram;
    healthHist_->setObjectName("healthHist");
    healthHist_->setFixedHeight(48);
    healthHist_->setToolTip(
        QStringLiteral("横轴 |x| 线性幅度（最右为 0 dBFS），纵轴为出现占比；贴顶长柱 = 削波"));
    v->addWidget(healthHist_);

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("迹线")));

    auto addTrace = [&](const QString& text, bool on) {
        auto* cb = new QCheckBox(text);
        cb->setChecked(on);
        cb->setCursor(Qt::PointingHandCursor);
        connect(cb, &QCheckBox::toggled, this, [this](bool) { applyTraceFlags(); });
        v->addWidget(cb);
        return cb;
    };
    cbLive_ = addTrace(QStringLiteral("当前迹线"), true);
    cbMax_ = addTrace(QStringLiteral("最大值保持"), true);
    cbMin_ = addTrace(QStringLiteral("最小值保持"), false);
    cbAvg_ = addTrace(QStringLiteral("平均迹线（功率域 α=0.125）"), false);
    cbNoise_ = addTrace(QStringLiteral("噪声底参考线"), true);

    auto* btnClear = new QPushButton(QStringLiteral("清空保持值"));
    btnClear->setObjectName("ghostBtn");
    btnClear->setCursor(Qt::PointingHandCursor);
    connect(btnClear, &QPushButton::clicked, this, [this] {
        if (spectrum_) spectrum_->clearTraces();
    });
    v->addWidget(btnClear);

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("标记")));
    v->addWidget(fieldBlock(QStringLiteral("M1 频率 / 功率"), &lblM1_));
    v->addWidget(fieldBlock(QStringLiteral("M2 频率 / 功率"), &lblM2_));
    v->addWidget(fieldBlock(QStringLiteral("Δ 频率"), &lblMDelta_));
    auto* tip = makeCaption(QStringLiteral("单击频谱放 M1、再点放 M2；拖标记改频率；右键删"));
    tip->setWordWrap(true);
    styleWidget(tip, QStringLiteral("color:%1;"), {&textTertiary});
    v->addWidget(tip);
    auto* btnMarkers = new QPushButton(QStringLiteral("清除标记"));
    btnMarkers->setObjectName("ghostBtn");
    btnMarkers->setCursor(Qt::PointingHandCursor);
    connect(btnMarkers, &QPushButton::clicked, this, [this] {
        if (spectrum_) spectrum_->clearMarkers();
    });
    v->addWidget(btnMarkers);


    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("瀑布")));
    v->addWidget(fieldBlock(QStringLiteral("金字塔选层 / 块高"), &lblLevel_));
    v->addWidget(fieldBlock(QStringLiteral("每像素行数"), &lblRowsPerPx_));
    v->addWidget(fieldBlock(QStringLiteral("强度纹理显存"), &lblTexMem_));

    // 行高缩放：0 = 把整段历史铺满（老行为），>0 = 每行多少逻辑像素
    auto* rowH = new QHBoxLayout;
    rowH->setContentsMargins(0, 0, 0, 0);
    rowH->setSpacing(6);
    auto* rowHLabel = makeCaption(QStringLiteral("行高（0 = 铺满）"));
    styleWidget(rowHLabel, QStringLiteral("color:%1;"), {&textSecondary});
    rowH->addWidget(rowHLabel);
    rowH->addStretch(1);
    spRowHeight_ = new QDoubleSpinBox;
    spRowHeight_->setRange(0.0, 8.0);
    spRowHeight_->setSingleStep(0.5);
    spRowHeight_->setDecimals(1);
    spRowHeight_->setSuffix(QStringLiteral(" px"));
    spRowHeight_->setValue(0.0);
    spRowHeight_->setFixedWidth(78);
    connect(spRowHeight_, &QDoubleSpinBox::valueChanged, this, [this](double v) {
        if (wf_) wf_->setRowHeightPx(v);
    });
    rowH->addWidget(spRowHeight_);
    v->addLayout(rowH);

    auto* cbColorBar = new QCheckBox(QStringLiteral("色条（dBFS 色标）"));
    cbColorBar->setChecked(true);
    cbColorBar->setCursor(Qt::PointingHandCursor);
    connect(cbColorBar, &QCheckBox::toggled, this, [this](bool on) {
        if (wf_) wf_->setColorBarVisible(on);
    });
    v->addWidget(cbColorBar);

    v->addWidget(hRule());
    v->addWidget(sectionTitle(QStringLiteral("渲染")));
    v->addWidget(fieldBlock(QStringLiteral("GL 渲染器"), &lblGl_, true));

    v->addStretch(1);
    scroll->setWidget(inner);

    auto* lay = new QHBoxLayout(panel);
    lay->setContentsMargins(0, 0, 0, 0);
    auto* left = new QFrame;
    left->setFixedWidth(1);
    styleWidget(left, QStringLiteral("background:%1;border:none;"), {&lineSubtle});
    lay->addWidget(left);
    lay->addWidget(scroll);

    // 勾选框建好后立刻同步一次，否则空窗口状态下勾选与频谱内部默认值不一致
    applyTraceFlags();
    return panel;
}

void ScopeWindow::buildStatusBar() {
    stRate_ = makeValue();
    stFft_ = makeValue();
    stRbw_ = makeValue();
    stFps_ = makeValue();
    stSpan_ = makeValue();
    stFreqSpan_ = makeValue();
    stPos_ = makeValue();
    stMode_ = makeValue();
    for (QLabel* l : {stRate_, stFft_, stRbw_, stFps_, stSpan_, stFreqSpan_, stPos_})
        styleWidget(l, QStringLiteral("color:%1;"), {&textSecondary});
}

// ---------------------------------------------------------------- 打开文件
void ScopeWindow::setRawFormat(const QString& sigmfType, double sampleRateHz) {
    Q_UNUSED(sigmfType);
    Q_UNUSED(sampleRateHz);
}

void ScopeWindow::setNextFileParams(double rateHz, double centerHz) {
    rateOverride_ = rateHz > 0 ? rateHz : 0.0;
    centerOverride_ = centerHz >= 0 ? centerHz : -1.0;
}

void ScopeWindow::setRowHeightPx(double px) {
    if (spRowHeight_) spRowHeight_->setValue(px);   // 由信号把值推给瀑布
}

void ScopeWindow::scrollRightPanelTo(int y) {
    if (rightScroll_) rightScroll_->verticalScrollBar()->setValue(std::max(0, y));
}

bool ScopeWindow::openFile(const QString& path, QString* err) {
    pause();
    // 换文件前先停掉还在跑的后台扫描（取消标志一置，worker 最多再扫 30 行就返回）
    if (scanJob_) scanJob_->cancel.store(true, std::memory_order_relaxed);
    if (scanThread_.joinable()) scanThread_.join();
    // 换文件后上一份扫描结果不再属于当前文件，表必须回到实时检测
    scanView_ = false;
    scanItems_.clear();
    auto src = std::make_shared<ss::FlatFileSource>();
    std::string e;
    const std::string p = path.toUtf8().toStdString();
    if (!src->open(p, e)) {
        if (err) *err = QString::fromStdString(e);
        return false;
    }
    openWarning_ = QString::fromStdString(e);

    if (!src->isWav() && !src->isSigMf() && !src->hasSidecar()) {
        // raw：默认 ci16 试一下；若用户刚在"检查文件参数"里选了类型，就用他选的
        ss::SampleFormat guess;
        guess.type = typeOverride_ >= 0 ? ss::SampleType(typeOverride_) : ss::SampleType::CI16;
        typeOverride_ = -1;   // 一次性：不影响下一次打开
        std::string ge;
        if (!src->setFormat(guess, ge)) {
            if (err) *err = QStringLiteral("raw 文件需要指定样点类型：%1").arg(QString::fromStdString(ge));
            return false;
        }
        if (!ge.empty()) openWarning_ = QString::fromStdString(ge);
        if (openWarning_.isEmpty())
            openWarning_ = QStringLiteral("raw 文件按 ci16 猜测解析，请在文档第 2.3 节口径下核对");

        // 试读：拿前 8192 个样本算峰值/RMS/直流/削波，用户一眼能看出"猜得对不对"。
        // 猜错的典型症状是 RMS 贴着 0 dBFS（当 float 读了整数）或几乎为 0（当整数读了 float）。
        const int64_t probe = std::min<int64_t>(8192, src->sampleCount());
        const int64_t bytes = ss::requiredBytes(guess, probe);
        if (probe > 0 && bytes > 0 && bytes <= (int64_t(1) << 26)) {
            std::vector<uint8_t> raw(static_cast<size_t>(bytes));
            std::vector<float> f(static_cast<size_t>(probe) * (guess.isComplex() ? 2 : 1));
            // readSamples 只出解码后的 float，这里要原始字节，所以按算术偏移自己读一次
            std::ifstream in(src->dataFilePath(), std::ios::binary);
            const int64_t off = src->byteOffsetOfSample(0);
            if (in && off >= 0) {
                in.seekg(std::streamoff(off));
                in.read(reinterpret_cast<char*>(raw.data()), std::streamsize(bytes));
                const auto dr = ss::decodeToFloat(raw.data(), size_t(std::max<std::streamsize>(
                                                                in.gcount(), 0)),
                                                  guess, probe, f.data(), f.size());
                double sum = 0.0, sumSq = 0.0, peak = 0.0;
                int64_t clipped = 0;
                for (int64_t i = 0; i < dr.floats; ++i) {
                    const double v = double(f[size_t(i)]);
                    sum += v;
                    sumSq += v * v;
                    peak = std::max(peak, std::abs(v));
                    if (std::abs(v) >= 0.9999) ++clipped;
                }
                if (dr.floats > 0) {
                    const double n = double(dr.floats);
                    const double rms = std::sqrt(sumSq / n);
                    auto db = [](double x) { return 20.0 * std::log10(std::max(1e-9, x)); };
                    openWarning_ += QStringLiteral("；试读 %1 样本：峰值 %2 dBFS / RMS %3 dBFS / 直流 %4 / 削波 %5%")
                                        .arg(dr.floats)
                                        .arg(db(peak), 0, 'f', 1)
                                        .arg(db(rms), 0, 'f', 1)
                                        .arg(sum / n, 0, 'f', 4)
                                        .arg(100.0 * double(clipped) / n, 0, 'f', 1);
                }
            }
        }
    }

    // 从声卡切回文件：先把采集关掉（waveIn 句柄要立刻释放，别让它在后台继续录）
    if (audio_) {
        audio_->close();
        audio_.reset();
    }
    audioMode_ = false;
    if (btnIn_) btnIn_->setEnabled(true);
    if (btnOut_) btnOut_->setEnabled(true);
    if (cbLoop_) {
        cbLoop_->setEnabled(true);
        cbLoop_->setChecked(loop_);
    }

    src_ = std::move(src);
    // 手填标定：open() 已把 hint 清空，所以这里设的只对这一份文件有效；
    // 用完立即复位，下一个文件不会继承（与 typeOverride_ 一个套路）
    if (rateOverride_ > 0 || centerOverride_ >= 0) {
        src_->setRateHint(rateOverride_, centerOverride_, centerOverride_ >= 0);
        const QString note = QStringLiteral("采样率/中心频率为手填值");
        openWarning_ = openWarning_.isEmpty() ? note : note + QStringLiteral("；") + openWarning_;
    }
    rateOverride_ = 0.0;
    centerOverride_ = -1.0;
    fmt_ = src_->format();
    SS_LOGI("打开文件: %s | fs=%.6g Hz | fc=%.6g Hz | 样本=%lld | 时长=%.3f s",
            path.toUtf8().constData(), src_->sampleRateHz(), src_->centerHz(),
            static_cast<long long>(src_->sampleCount()),
            src_->sampleRateHz() > 0 ? double(src_->sampleCount()) / src_->sampleRateHz() : 0.0);
    path_ = path;
    updateEmptyHint();
    if (src_->hasSidecar()) {
        const QString note = QStringLiteral("按边车 %1 解析（%2），不用再猜样点类型")
                                 .arg(QFileInfo(QString::fromStdString(src_->sidecar().path)).fileName(),
                                      QString::fromStdString(std::string(
                                          ss::SampleFormat::typeToSigMf(fmt_.type))));
        openWarning_ = openWarning_.isEmpty() ? note : note + QStringLiteral("；") + openWarning_;
    }
    fsHz_ = src_->sampleRateHz();
    if (!(fsHz_ > 0)) {
        fsHz_ = 1e6;
        // 追加而不是覆盖：raw 的猜测提示与试读统计不能因为缺采样率被吞掉
        const QString extra = QStringLiteral("文件未带采样率，按 1 MS/s 显示（时间轴不可信）");
        openWarning_ = openWarning_.isEmpty() ? extra : openWarning_ + QStringLiteral("；") + extra;
    }

    hop_ = std::max<int64_t>(1, int64_t(std::llround(fsHz_ / double(rowsPerSec_))));
    // 20 MS/s 时 hop = 333333 超过 FFT 上限 262144：先多相抽取，让"每行覆盖的样本数"
    // 回到上限以内（20 MS/s → 2× → hop 166666）。代价是可见带宽减半，下面明示。
    decim_ = 1;
    while (hop_ / decim_ > 262144) decim_ *= 2;
    const int64_t hopEff = hop_ / decim_;
    // FFT 点数至少覆盖 hop（抽取后），行与行之间才不漏样本。
    // 上限 262144：比它再大，单行成本（≈1.3 ms）就开始吃满 60 行/s 的预算。
    fftN_ = 4096;
    while (fftN_ < hopEff && fftN_ < 262144) fftN_ <<= 1;
    // 工程/预设/下拉给的 FFT 点数优先，范围放宽到 4k–262k（v3.7 左栏下拉有 7 档）。
    // 上限仍是 262144：再大单行成本就吃满 60 行/s 的预算。选了比 hopEff 小的点数为
    // 用户自选，会被下面的"每行只覆盖 X%"警告点出来，不静默漏样本。
    if (fftOverride_ >= 4096 && fftOverride_ <= 262144) fftN_ = fftOverride_;
    // 抽取分支里的"2048 倍数 + 只含 2/3 因子"只在用户没指定点数时才覆盖，
    // 否则 20 MS/s 选 65536 会被强行改回 196608，下拉等于白点。
    const bool fftUserPicked = fftOverride_ >= 4096 && fftOverride_ <= 262144;
    // 抽取后的 hop 是 166666：2 的幂只能跳到 262144（单行 10.4 ms，20 MS/s 压不住
    // 60 行/s）。这里改取「2048 的倍数，且只含 2/3 因子」——pocketfft 对 2/3 混合
    // 基最快；82×2048=167936 含因子 41（会走 Bluestein，实测反而比 96×2048 慢），
    // 所以往上找到 96×2048=196608。SpectrumAnalyzer 允许列宽取整、多余 bin 归末列。
    if (!fftUserPicked && decim_ > 1 && hopEff < 262144) {
        for (int64_t k = (hopEff + 2047) / 2048; k <= 128; ++k) {
            int64_t m = k;
            while (m % 2 == 0) m /= 2;
            while (m % 3 == 0) m /= 3;
            if (m == 1) { fftN_ = int(k * 2048); break; }
        }
    }
    fsEff_ = fsHz_ / double(decim_);
    if (hopEff > int64_t(fftN_)) {
        const double cover = 100.0 * double(fftN_) / double(hopEff);
        const QString extra =
            QStringLiteral("采样率较高：每行只覆盖 %1% 的样本（hop %2 / FFT %3）")
                .arg(cover, 0, 'f', 0)
                .arg(hopEff)
                .arg(fftN_);
        openWarning_ = openWarning_.isEmpty() ? extra : openWarning_ + QStringLiteral("；") + extra;
    } else if (decim_ > 1) {
        const QString extra =
            QStringLiteral("%1 MS/s：%2× 多相抽取到 %3 MS/s，每行覆盖 100%，可见带宽 ±%4")
                .arg(fsHz_ / 1e6, 0, 'f', 1)
                .arg(decim_)
                .arg(fsEff_ / 1e6, 0, 'f', 1)
                .arg((fmt_.isComplex() ? fsEff_ : fsEff_ * 0.5) / 2e6, 0, 'f', 2);
        openWarning_ = openWarning_.isEmpty() ? extra : openWarning_ + QStringLiteral("；") + extra;
    }

    analyzer_ = std::make_unique<ss::SpectrumAnalyzer>(fftN_, columns_,
                                                       ss::WindowType::BlackmanHarris);
    frameSnap_ = ss::FrameSnapshot{};
    posSample_ = 0;
    rowsEmitted_ = 0;

    // DSP 线程接手：解码、加窗、FFT、自动量程都不再发生在 UI 线程里
    if (!dsp_) dsp_ = std::make_unique<ss::DspWorker>();
    dsp_->start(src_, fmt_, fftN_, columns_, hop_, rowsPerSec_, decim_);
    dsp_->setBounds(inSample_, outSample_);
    dsp_->setLoop(loop_);
    dsp_->setSpeed(speed_);

    wf_->clearHistory();
    peakStats_.reset();          // 换文件从零开始统计，别把上一份的帧混进来
    range_ = ss::ViewRange{};   // 换文件就回到全带宽，别把上一份数据的缩放带过来

    // 频谱视图的参数与前缀一致：列数与频率映射必须同源，否则两图的峰不在一条竖线上
    if (spectrum_) {
        SpectrumView::Params sp;
        sp.columns = columns_;
        sp.sampleRateHz = fsEff_;   // 抽取之后的有效采样率：横轴与 RBW 都按它算
        sp.centerHz = src_->centerHz();
        sp.complexInput = fmt_.isComplex();
        sp.fftBins = fmt_.isComplex() ? fftN_ : fftN_ / 2;
        spectrum_->setParams(sp);
        spectrum_->setViewRange(range_);
        wf_->setFrequencyAxis(ss::FreqAxis{sp.centerHz, fsEff_, fmt_.isComplex()});
        wf_->setMinSpan(ss::minSpanForBins(std::max(1, sp.fftBins)));
        wf_->setViewRange(range_);
        applyTraceFlags();
    }
    updateFreqSpanLabel();

    // 换文件：旧的检出属于上一个信号环境，不能留在表里
    detector_.clear();
    if (spectrum_) spectrum_->setDetections({}, 0.f, false);
    refreshDetections();

    refreshFileCard();

    // 打开文件后默认停在第一帧：先把采样率/中心频率/时长看清楚，按播放才开始走。
    // 暂停也要有一帧：primeOne() 让 worker 在暂停态产一行（频谱 + 一行瀑布），否则是白纸。
    // 命令行批处理（--selftest / --play-seconds / 导出…）由 main 打开 autoPlayOnOpen_。
    playing_ = autoPlayOnOpen_;
    if (dsp_) {
        dsp_->setPlaying(playing_);
        if (!playing_) dsp_->primeOne();
    }
    btnPlay_->setText(playing_ ? QStringLiteral("暂停") : QStringLiteral("▶ 播放"));
    btnPlay_->setEnabled(true);
    if (auto* b = findChild<QPushButton*>("shotButton")) b->setEnabled(true);
    if (auto* b = findChild<QPushButton*>("csvButton")) b->setEnabled(true);
    tick_->start();
    return true;
}

// ---------------------------------------------------------------- 声卡（实时输入）
QString ScopeWindow::audioDescription() const {
    if (!audio_ || !audio_->ok()) return {};
    return QStringLiteral("%1 @ %2 Hz（%3 ch）")
        .arg(QString::fromStdString(audio_->deviceName()))
        .arg(audio_->sampleRateHz())
        .arg(audio_->channels());
}

QStringList ScopeWindow::audioDeviceNames() {
    QStringList out;
    for (const auto& d : ss::AudioSource::devices())
        out << QStringLiteral("[%1] %2（%3 ch）")
                   .arg(d.index)
                   .arg(QString::fromStdString(d.name))
                   .arg(d.channels);
    return out;
}

// 与 openFile 共用后半条流水线（analyzer → DSP worker → 视图参数 → 检出表），
// 前半段没有：没有格式要猜、没有边车、没有入/出点，也不需要记住"最近打开"。
bool ScopeWindow::openAudio(int deviceIndex, int rateHz, QString* err) {
    auto a = std::make_shared<ss::AudioSource>();
    std::string e;
    if (!a->open(deviceIndex, rateHz, e)) {
        if (err) *err = QString::fromStdString(e);
        return false;
    }
    if (dsp_) dsp_->stop();
    if (src_) src_.reset();

    audio_ = a;
    audioMode_ = true;
    audioRate_ = a->sampleRateHz();
    fmt_ = ss::SampleFormat{};
    fmt_.type = ss::SampleType::RF32;   // 已归一化到满幅 1.0，dBFS 口径与文件一致
    fsHz_ = double(a->sampleRateHz());
    decim_ = 1;
    fsEff_ = fsHz_;                     // 声卡 48 kHz 不需要抽取
    path_ = QStringLiteral("audio://%1").arg(QString::fromStdString(a->deviceName()));
    openWarning_ = a->channels() == 2 ? QStringLiteral("设备只给双声道，已下混成单声道")
                                      : QString();

    hop_ = std::max<int64_t>(1, int64_t(std::llround(fsHz_ / double(rowsPerSec_))));
    fftN_ = 4096;
    while (fftN_ < hop_ && fftN_ < 262144) fftN_ <<= 1;
    if (fftOverride_ >= 4096 && fftOverride_ <= 262144) fftN_ = fftOverride_;

    analyzer_ = std::make_unique<ss::SpectrumAnalyzer>(fftN_, columns_,
                                                       ss::WindowType::BlackmanHarris);
    frameSnap_ = ss::FrameSnapshot{};
    posSample_ = 0;
    rowsEmitted_ = 0;
    inSample_ = outSample_ = -1;
    loop_ = false;
    if (cbLoop_) {
        cbLoop_->setChecked(false);
        cbLoop_->setEnabled(false);
    }
    if (btnIn_) btnIn_->setEnabled(false);
    if (btnOut_) btnOut_->setEnabled(false);
    if (lblInOut_) lblInOut_->setText(QStringLiteral("实时输入，无入/出点"));
    speed_ = 1.0;
    if (spSpeed_) spSpeed_->setValue(1.0);

    if (!dsp_) dsp_ = std::make_unique<ss::DspWorker>();
    dsp_->start(audio_, fmt_, fftN_, columns_, hop_, rowsPerSec_);
    dsp_->setBounds(-1, -1);
    dsp_->setLoop(false);
    dsp_->setSpeed(1.0);

    wf_->clearHistory();
    peakStats_.reset();
    range_ = ss::ViewRange{};

    if (spectrum_) {
        SpectrumView::Params sp;
        sp.columns = columns_;
        sp.sampleRateHz = fsHz_;
        sp.centerHz = 0.0;   // 基带：加窗后谱线落在 0 … fs/2
        sp.complexInput = false;
        sp.fftBins = fftN_ / 2;
        spectrum_->setParams(sp);
        spectrum_->setViewRange(range_);
        wf_->setFrequencyAxis(ss::FreqAxis{0.0, fsHz_, false});
        wf_->setMinSpan(ss::minSpanForBins(std::max(1, sp.fftBins)));
        wf_->setViewRange(range_);
        applyTraceFlags();
    }
    updateFreqSpanLabel();

    detector_.clear();
    if (spectrum_) spectrum_->setDetections({}, 0.f, false);
    refreshDetections();
    refreshFileCard();
    updateEmptyHint();

    playing_ = true;
    dsp_->setPlaying(true);
    btnPlay_->setText(QStringLiteral("暂停"));
    btnPlay_->setEnabled(true);
    if (auto* b = findChild<QPushButton*>("shotButton")) b->setEnabled(true);
    if (auto* b = findChild<QPushButton*>("csvButton")) b->setEnabled(true);
    tick_->start();
    updateViewMode();
    return true;
}

// 两个参数下拉跟着实际生效值走：FFT 点数可能被 hop/抽取机制抬高（比如 20 MS/s 会自动
// 跳到 196608），下拉里没有这个值也不该显示个假的。
void ScopeWindow::syncParamCombos() {
    if (cbFft_) {
        int best = -1;
        for (int i = 0; i < cbFft_->count(); ++i) {
            if (cbFft_->itemData(i).toInt() == fftN_) { best = i; break; }
        }
        if (best < 0) {
            // 不匹配就补一项"实际生效值"，让显示永远是真话
            cbFft_->addItem(QStringLiteral("%1（实际）").arg(fftN_), fftN_);
            best = cbFft_->count() - 1;
        }
        cbFft_->setCurrentIndex(best);
    }
    if (cbHistory_) {
        int best = -1;
        for (int i = 0; i < cbHistory_->count(); ++i) {
            if (cbHistory_->itemData(i).toInt() == historySec_) { best = i; break; }
        }
        if (best < 0) {
            cbHistory_->addItem(QStringLiteral("%1 s（实际）").arg(historySec_), historySec_);
            best = cbHistory_->count() - 1;
        }
        cbHistory_->setCurrentIndex(best);
    }
    if (cbRate_) {
        int best = -1;
        for (int i = 0; i < cbRate_->count(); ++i) {
            if (cbRate_->itemData(i).toInt() == rowsPerSec_) { best = i; break; }
        }
        if (best < 0) {
            cbRate_->addItem(QStringLiteral("%1 帧/s（实际）").arg(rowsPerSec_), rowsPerSec_);
            best = cbRate_->count() - 1;
        }
        cbRate_->setCurrentIndex(best);
    }
}

void ScopeWindow::refreshFileCard() {
    if (audioMode_ && audio_) {
        // 声卡：没有文件大小/时长，能说的只有设备、格式、采样率与"正在采"
        lblFileName_->setText(QString::fromStdString(audio_->deviceName()));
        lblFileFormat_->setText(QStringLiteral("声卡 · PCM 16-bit"));
        lblSampleType_->setText(audio_->channels() == 2 ? QStringLiteral("实 / 双声道下混")
                                                        : QStringLiteral("实 / 单声道"));
        lblSize_->setText(QStringLiteral("实时流"));
        lblDuration_->setText(QStringLiteral("持续采集"));
        lblRate_->setText(fmtHz(fsHz_));
        lblCenter_->setText(QStringLiteral("基带 0 … %1").arg(fmtHz(fsHz_ / 2.0)));
        lblFft_->setText(QStringLiteral("%1 点").arg(fftN_));
        lblBins_->setText(QStringLiteral("%1 bin / %2 列").arg(fftN_ / columns_).arg(columns_));
        lblHop_->setText(QStringLiteral("%1 样本").arg(hop_));
        lblHistory_->setText(
            QStringLiteral("%1 s（%2 行）").arg(historySec_).arg(historySec_ * rowsPerSec_));
        lblWarning_->setText(openWarning_);
        lblWarning_->setVisible(!openWarning_.isEmpty());
        topFile_->setText(QStringLiteral("声卡 · %1 · %2")
                              .arg(QString::fromStdString(audio_->deviceName()), fmtHz(fsHz_)));
        topFile_->setToolTip(QStringLiteral("实时输入（无文件）：暂停后恢复会直接跳到最新，不追旧数据"));
        setWindowTitle(QStringLiteral("SpectraScope — 声卡 %1")
                           .arg(QString::fromStdString(audio_->deviceName())));
        syncParamCombos();
        return;
    }
    if (!src_) return;
    const QFileInfo fi(path_);
    lblFileName_->setText(fi.fileName());

    const QString kind = src_->isSigMf() ? QStringLiteral("SigMF")
                                         : (src_->isWav() ? QStringLiteral("WAV") : QStringLiteral("raw"));
    QString typeName = QString::fromStdString(std::string(ss::SampleFormat::typeToSigMf(fmt_.type)));
    if (typeName.isEmpty()) typeName = QStringLiteral("ri24");
    lblFileFormat_->setText(QStringLiteral("%1 · %2").arg(kind, typeName));

    QString layout = fmt_.isComplex() ? QStringLiteral("复") : QStringLiteral("实");
    if (fmt_.isComplex()) layout += fmt_.planar ? QStringLiteral(" / planar") : QStringLiteral(" / 交错");
    layout += fmt_.bigEndian ? QStringLiteral(" / 大端") : QStringLiteral(" / 小端");
    lblSampleType_->setText(layout);

    lblSize_->setText(fmtBytes(src_->dataBytes()));
    lblDuration_->setText(fmtDuration(double(src_->sampleCount()) / fsHz_));
    lblRate_->setText(fmtHz(fsHz_));

    const double center = src_->centerHz();
    lblCenter_->setText(center > 0 ? fmtHz(center) : QStringLiteral("未提供"));

    lblFft_->setText(QStringLiteral("%1 点").arg(fftN_));
    lblBins_->setText(QStringLiteral("%1 bin / %2 列").arg(fftN_ / columns_).arg(columns_));
    lblHop_->setText(QStringLiteral("%1 样本").arg(hop_));
    lblHistory_->setText(QStringLiteral("%1 s（%2 行）").arg(historySec_).arg(historySec_ * rowsPerSec_));

    lblWarning_->setText(openWarning_);
    lblWarning_->setVisible(!openWarning_.isEmpty());

    topFile_->setText(path_);
    topFile_->setToolTip(path_);
    setWindowTitle(QStringLiteral("SpectraScope — %1").arg(fi.fileName()));
    syncParamCombos();
}

// ---------------------------------------------------------------- 播放
// 播到文件尾（没开循环）时，worker 已经停了、atEnd 置位。此时"播放"这个动作的语义
// 只能是重播：先清历史再从头来。否则用户点下去只会看到它瞬间又停住。
bool ScopeWindow::atPlaybackEnd() const {
    if (!src_ || !dsp_) return false;
    if (dsp_->atEnd()) return true;
    const int64_t total = src_->sampleCount();
    if (total <= 0) return false;
    const int64_t endAt = outSample_ > 0 ? outSample_ : total;
    return posSample_ >= endAt - 1 && endAt > (inSample_ > 0 ? inSample_ : 0);
}

double ScopeWindow::durationSeconds() const {
    if (!src_ || fsHz_ <= 0) return 0.0;
    return double(src_->sampleCount()) / fsHz_;
}

double ScopeWindow::positionSeconds() const {
    return fsHz_ > 0 ? double(posSample_) / fsHz_ : 0.0;
}

void ScopeWindow::syncProgressUi() {
    if (!slProg_ || !lblPos_) return;
    const double dur = durationSeconds();
    const double pos = positionSeconds();
    if (!slProg_->isSliderDown()) {
        const int v = dur > 0 ? int(std::lround(1000.0 * std::clamp(pos, 0.0, dur) / dur)) : 0;
        QSignalBlocker blk(slProg_);
        slProg_->setValue(std::clamp(v, 0, 1000));
    }
    if (dur <= 0) {
        lblPos_->setText(QStringLiteral("—"));
    } else {
        // 短文件用 ms，长文件用 s：125 ms 的样本显示 "0.13 s" 比 "0.0 s" 有用
        lblPos_->setText(dur < 1.0
                             ? QStringLiteral("%1 / %2 ms").arg(pos * 1000.0, 0, 'f', 0)
                                   .arg(dur * 1000.0, 0, 'f', 0)
                             : QStringLiteral("%1 / %2 s").arg(pos, 0, 'f', 2).arg(dur, 0, 'f', 2));
    }
}

// 历史清理的唯一入口。三处必须调：换文件、重播、任意位置跳转。
// 不清的后果很具体——瀑布会把两段不相邻的时间拼成一张图（用户看到的"堆积"就是它），
// 检测表会把上一个位置的突发和这个位置的算成同一个信号（次数虚高、漂移离谱）。
void ScopeWindow::resetHistory() {
    if (wf_) wf_->clearHistory();
    if (spectrum_) {
        spectrum_->clearHistoryFrame();
        spectrum_->clearTraces();
        spectrum_->setDetections({}, 0.f, false);
    }
    detector_.clear();
    peakStats_.reset();
    histRing_.clear();          // 时间游标的环形缓存：rememberFrame 会按 columns_ 重新分配
    rowsEmitted_ = 0;
    if (dsp_) dsp_->clearRows();
    refreshDetections();
    if (lblStatMean_) lblStatMean_->setText(QStringLiteral("—"));
    if (lblStatSpread_) lblStatSpread_->setText(QStringLiteral("—"));
}

void ScopeWindow::restartFromHead() {
    if (!src_ || !dsp_) return;
    resetHistory();
    const int64_t start = inSample_ > 0 ? inSample_ : 0;
    dsp_->seek(start);
    posSample_ = start;
    playing_ = true;
    dsp_->setPlaying(true);
    btnPlay_->setText(QStringLiteral("暂停"));
    tick_->start();
    // 视图回到实时，别停在上一轮的回看位置
    if (wf_) wf_->setRowOffset(0);
    updateViewMode();
    if (lblWarning_) {
        lblWarning_->setText(QStringLiteral("已从头重播（历史清空）"));
        lblWarning_->setVisible(true);
    }
}

void ScopeWindow::seekToSeconds(double s) {
    if (!src_ || !dsp_ || fsHz_ <= 0) return;
    int64_t want = int64_t(std::llround(s * fsHz_));
    const int64_t total = src_->sampleCount();
    const int64_t lo = inSample_ > 0 ? inSample_ : 0;
    const int64_t hi = outSample_ > 0 ? outSample_ : total;
    want = std::clamp<int64_t>(want, lo, std::max(lo, hi));
    resetHistory();                 // 跳位置 = 换一段数据，旧瀑布/旧检出都不再有效
    dsp_->seek(want);
    posSample_ = want;
    if (wf_) wf_->setRowOffset(0);
}

void ScopeWindow::play() {
    if (!src_ && !audio_) return;
    // 播完了再点播放 = 重播。不清历史的话，新一轮的行会接在上一轮的瀑布下面，
    // 检测次数也会累加，看着像同一段数据被放了两遍。
    if (!audio_ && atPlaybackEnd()) {
        restartFromHead();
        return;
    }
    // 在历史里按播放 = 先跳回实时，否则新行进来视野也不动，看着像卡住
    if (wf_ && wf_->rowOffset() > 0) wf_->setRowOffset(0);
    resumeAfterLookback_ = false;
    playing_ = true;
    if (dsp_) dsp_->setPlaying(true);
    btnPlay_->setText(QStringLiteral("暂停"));
    tick_->start();
    updateViewMode();
}

void ScopeWindow::finishAtEnd() {
    playing_ = false;
    if (btnPlay_) btnPlay_->setText(QStringLiteral("↻ 重播"));
    if (dsp_) dsp_->setPlaying(false);
    updateViewMode();
}

void ScopeWindow::pause() {
    playing_ = false;
    // 播到尾巴上就是"重播"，不是"继续播放"——两个动作在用户眼里完全不是一回事
    if (btnPlay_) {
        btnPlay_->setText(atPlaybackEnd() ? QStringLiteral("↻ 重播")
                                          : QStringLiteral("▶ 播放"));
    }
    if (tick_) tick_->stop();
    if (dsp_) dsp_->setPlaying(false);
    updateViewMode();
}

// 滚轮进了历史：必须停住播放，否则"历史"只是视觉假象——新行会一直盖上来
void ScopeWindow::onHistoryOffsetChanged(int64_t rows) {
    if (rows > 0 && playing_) {
        resumeAfterLookback_ = true;
        pause();
    }
    updateViewMode();
}

void ScopeWindow::onReturnToLive() {
    if (wf_) wf_->setRowOffset(0);
    if (resumeAfterLookback_) {
        resumeAfterLookback_ = false;
        play();
    }
    updateViewMode();
}

// 频率范围的唯一落地处：谁改都到这里，再由这里推给两个视图，避免互相回环。
void ScopeWindow::onViewRangeChanged(const ss::ViewRange& r) {
    range_ = r;
    if (spectrum_ && !(spectrum_->viewRange() == r)) spectrum_->setViewRange(r);
    if (wf_ && !(wf_->viewRange() == r)) wf_->setViewRange(r);
    updateFreqSpanLabel();
}

// 标记读数：频率走 core/FreqAxis（与视图同一口径），功率取当前帧该列的值。
// 标记只在"有帧"时有功率可读，没数据就画「—」，不编数字。
void ScopeWindow::refreshMarkers() {
    if (!spectrum_ || !lblM1_ || !lblM2_ || !lblMDelta_) return;
    const auto& mm = spectrum_->markers();
    const SpectrumView::Params& p = spectrum_->params();
    const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};

    auto text = [&](int i) -> QString {
        if (!mm.active(i)) return QStringLiteral("—");
        const double t = mm.at(i).t;
        const double hz = ax.frequencyOfT(t);
        const double db = spectrum_->dbAtT(t);
        QString s = QStringLiteral("%1   %2 dBFS")
                        .arg(fmtHz(hz))
                        .arg(db, 0, 'f', 1);
        if (db < -399.0) s = QStringLiteral("%1   —").arg(fmtHz(hz));
        // 频段标记多给一行带宽：这是"占用带宽"的直接读数，不用再去点 3 dB 带宽那栏
        if (mm.hasWidth(i)) {
            const double bw = std::abs(ax.offsetOfT(mm.bandHi(i)) - ax.offsetOfT(mm.bandLo(i)));
            s += QStringLiteral("   带宽 %1").arg(fmtHz(bw));
        }
        return s;
    };
    lblM1_->setText(text(0));
    lblM2_->setText(text(1));

    if (mm.hasDelta()) {
        const double df = std::abs(ax.offsetOfT(mm.at(1).t) - ax.offsetOfT(mm.at(0).t));
        lblMDelta_->setText(QStringLiteral("%1").arg(fmtHz(df)));
        styleWidget(lblMDelta_, QStringLiteral("color:%1;"), {&accent});
    } else {
        lblMDelta_->setText(QStringLiteral("—"));
        styleWidget(lblMDelta_, QStringLiteral("color:%1;"), {&textSecondary});
    }
}

void ScopeWindow::updateFreqSpanLabel() {    if (!stFreqSpan_) return;
    if (!(fsHz_ > 0)) {
        stFreqSpan_->setText(QStringLiteral("—"));
        return;
    }
    if (range_.full()) {
        stFreqSpan_->setText(QStringLiteral("全带宽"));
        styleWidget(stFreqSpan_, QStringLiteral("color:%1;"), {&textSecondary});
        return;
    }
    const double span = range_.span() * fsEff_ * (fmt_.isComplex() ? 1.0 : 0.5);
    // 同时给出缩放倍数：看窄带时"×12"比"1.6 MHz"更能说明当前处在哪一档
    const double zoom = 1.0 / std::max(1e-9, range_.span());
    stFreqSpan_->setText(zoom >= 1.05 ? QStringLiteral("%1 ×%2").arg(fmtHz(span)).arg(zoom, 0, 'f', 1)
                                      : fmtHz(span));
    styleWidget(stFreqSpan_, QStringLiteral("color:%1;"), {&accent});
}

void ScopeWindow::updateViewMode() {
    if (!stMode_) return;
    const int64_t rows = wf_ ? wf_->rowOffset() : 0;
    if (rows > 0) {
        const double back = double(rows) / std::max(1, rowsPerSec_);
        stMode_->setText(QStringLiteral("历史 −%1").arg(fmtDuration(back)));
        styleWidget(stMode_, QStringLiteral("color:%1;"), {&warning});
        if (axis_) axis_->setHistoryOffset(back);
    } else {
        stMode_->setText(playing_ ? QStringLiteral("实时") : QStringLiteral("已暂停"));
        stMode_->setStyleSheet(
            QStringLiteral("color:%1;").arg(playing_ ? success().name() : textSecondary().name()));
        if (axis_) axis_->setHistoryOffset(0);
    }
}

void ScopeWindow::onTogglePlay() {
    if (playing_)
        pause();
    else
        play();
}

// pumpRow（读样本 + FFT）已经整段搬到 ss::DspWorker：UI 线程不再碰文件与 FFT。
// 这条注释留着是为了让人 grep 到旧实现去了哪，而不是以为它被删掉了。



void ScopeWindow::setSpeed(double x) {
    speed_ = std::clamp(x, 0.25, 4.0);
    if (spSpeed_) spSpeed_->setValue(speed_);
    // 只改"每秒出多少行"；每行推进的样本数不变，所以文件时间、时间轴都不用动，
    // 唯一要改的是截图水印上的吞吐数字
    if (wf_) wf_->setDisplayRowsPerSecond(int(std::lround(rowsPerSec_ * speed_)));
    if (dsp_) dsp_->setSpeed(speed_);
}

void ScopeWindow::setInSeconds(double s) {
    if (!src_) return;
    const double fs = src_->sampleRateHz() > 0 ? src_->sampleRateHz() : fsHz_;
    inSample_ = s < 0 ? -1 : int64_t(std::llround(std::max(0.0, s) * fs));
    if (inSample_ >= 0 && outSample_ > 0 && outSample_ <= inSample_) outSample_ = -1;
    if (lblInOut_) lblInOut_->setText(inOutText());
    if (dsp_) dsp_->setBounds(inSample_, outSample_);
}

void ScopeWindow::setOutSeconds(double s) {
    if (!src_) return;
    const double fs = src_->sampleRateHz() > 0 ? src_->sampleRateHz() : fsHz_;
    outSample_ = s < 0 ? -1 : int64_t(std::llround(std::max(0.0, s) * fs));
    if (outSample_ > 0 && inSample_ >= 0 && outSample_ <= inSample_) inSample_ = -1;
    if (lblInOut_) lblInOut_->setText(inOutText());
    if (dsp_) dsp_->setBounds(inSample_, outSample_);
}

QString ScopeWindow::inOutText() const {    const double fs = src_ && src_->sampleRateHz() > 0 ? src_->sampleRateHz() : fsHz_;
    auto sec = [&](int64_t s) { return fs > 0 ? double(s) / fs : 0.0; };
    if (inSample_ < 0 && outSample_ < 0) return QStringLiteral("入/出点未设");
    const QString a = inSample_ >= 0 ? QStringLiteral("%1 s").arg(sec(inSample_), 0, 'f', 2)
                                     : QStringLiteral("头");
    const QString b = outSample_ > 0 ? QStringLiteral("%1 s").arg(sec(outSample_), 0, 'f', 2)
                                     : QStringLiteral("尾");
    return QStringLiteral("入 %1 → 出 %2").arg(a, b);
}

void ScopeWindow::onTick() {
    // 文件源与声卡源二选一：只要有一路在跑就继续消费（声卡模式下 src_ 是空的）
    if ((!src_ && !audio_) || !dsp_) return;
    if (!pace_.isValid()) pace_.start();
    const qint64 now = pace_.restart();
    ++ticks_;
    pacedMs_ += double(now);

    // 1) 把 DSP 线程攒下的行推给瀑布。一拍最多 8 行：每行一次纹理上传，
    //    一口气塞几百行只会让这一拍变长（那几个毫秒本来可以拿去重绘）。
    int pumped = 0;
    while (pumped < 8 && dsp_->popRow(&rowSlice_)) {
        if (wf_ && !rowSlice_.data.empty()) wf_->pushRow(rowSlice_.data.data());
        rowsEmitted_ = rowSlice_.rowIndex;
        ++pumped;
    }

    // 2) 取最新一帧。latest-wins：这一拍没取到的那帧不会补，频谱曲线不需要完整历史。
    //    一拍只刷一次频谱（多行时用最后一行的结果），避免同一帧重复拷贝 2048 列。
    if (dsp_->takeFrame(&frameSnap_) && analyzer_ && spectrum_) {
        analyzer_->loadFrame(frameSnap_);
        posSample_ = frameSnap_.posSample;
        peakStats_.push(double(analyzer_->framePeakDb()));
        if (frameSnap_.rowIndex > 0) {
            spectrum_->setFrame(analyzer_->columnDb().data(), analyzer_->dbMin(),
                                analyzer_->dbMax(), analyzer_->noiseFloorDb());
            rememberFrame();
            wf_->setColorScale(analyzer_->dbMin(), analyzer_->dbMax());
            // 检测始终按"全带宽的 2048 列"算，与当前缩放无关——否则一放大结果就变，表就没意义了
            const bool on = cbDetect_ && cbDetect_->isChecked();
            if (on) {
                detector_.pushFrame(analyzer_->columnDb().data(), int(analyzer_->columnDb().size()),
                                    spectrum_->frequencyLow(), spectrum_->frequencyHigh(),
                                    analyzer_->noiseFloorDb(), frameSnap_.rowIndex);
                // 画的是合并后的条目，不是本帧瞬时检出：突发是断续的，用瞬时帧画括线会一闪一闪
                spectrum_->setDetections(detector_.items(), detector_.lastThresholdDb(), true);
            } else {
                spectrum_->setDetections({}, 0.f, false);
            }
        }
    } else if (dsp_->posSample() > 0) {
        // 没新帧也要让"播放头 / 进度"跟着走，否则暂停前后状态栏会停在旧位置
        posSample_ = dsp_->posSample();
    }

    // 3) 到头（没开循环）就收尾。判据要多一个"队列空了"：125 ms 的样本播完时
    //    worker 已经把 39 行全产出来，若这一拍就 pause()（会 stop tick），剩下
    //    三十多行永远上不了屏——实测瀑布只画了 6 行、检测表空着。等到抽干再停。
    if (playing_ && dsp_->atEnd() && dsp_->pendingRows() == 0) {
        finishAtEnd();
    } else if (!playing_ && dsp_->pendingRows() == 0 && tick_ && tick_->isActive()) {
        tick_->stop();
    }

    // 4) 数据健康：worker 每 15 行才更新一次，所以这里大多数拍都取不到，不必每拍都试
    ss::HealthSnapshot health;
    if (dsp_->takeHealth(&health)) refreshHealthCard(health);

    rowsSinceFps_ += pumped;
    wf_->refresh();
}

void ScopeWindow::applyTraceFlags() {    if (!spectrum_ || !cbLive_) return;
    spectrum_->setTraceVisible(cbLive_->isChecked(), cbMax_->isChecked(), cbMin_->isChecked(),
                               cbAvg_->isChecked());
    spectrum_->setShowNoiseFloor(cbNoise_->isChecked());
}

void ScopeWindow::onStats() {
    refreshStats();
    refreshDetections();
}

// 检测表刷新频率跟 stats 定时器走（4 Hz）：60 行/s 全刷会让表控件成为最忙的那个。
// 排序按"最近命中"倒序，用户看到的第一行永远是刚冒出来的信号。
// Ctrl+G：跳到某个绝对频率。手工换算"第几列"太费劲，直接输频率最贴近使用方式。
// 只改视图中心、保持当前跨度；频率落在信号带宽之外就明确拒绝，不偷偷夹到边上。
bool ScopeWindow::gotoFrequency(double hz, QString* err) {
    if (!spectrum_) {
        if (err) *err = QStringLiteral("没有打开的视图");
        return false;
    }
    const SpectrumView::Params& p = spectrum_->params();
    const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};
    const double total = ax.spanHz();
    if (!(total > 0)) {
        if (err) *err = QStringLiteral("还没有打开文件");
        return false;
    }
    const double loHz = ax.centerHz - total / 2.0;
    const double hiHz = ax.centerHz + total / 2.0;
    if (hz < loHz || hz > hiHz) {
        if (err)
            *err = QStringLiteral("%1 不在信号带宽内（%2 … %3）")
                       .arg(fmtHzCompact(hz, 6), fmtHzCompact(loHz, 6), fmtHzCompact(hiHz, 6));
        return false;
    }
    double curSpan = (range_.hi - range_.lo) * total;
    // 全带宽时跳转等于没跳（中心永远在中间），顺带缩到 1/4 带宽，才看得出"跳过去了"
    if (curSpan >= total * 0.95) curSpan = total / 4.0;
    const double half = std::clamp(curSpan / total / 2.0, 1e-9, 0.5);
    const double c = ax.tOfFrequency(hz);
    ss::ViewRange r;
    r.lo = c - half;
    r.hi = c + half;
    if (r.lo < 0.0) { r.hi -= r.lo; r.lo = 0.0; }
    if (r.hi > 1.0) { r.lo -= (r.hi - 1.0); r.hi = 1.0; }
    r.lo = std::max(0.0, r.lo);
    if (!(r.hi > r.lo)) {
        if (err) *err = QStringLiteral("跨度无效");
        return false;
    }
    onViewRangeChanged(r);
    return true;
}

// "1626.271M" / "1.626271G" / "1626271000" / "1626.271 MHz" 都能解析
static bool parseHzLoose(const QString& text, double* out) {
    QString t = text.trimmed();
    t.remove(QLatin1Char(' '));
    t.remove(QLatin1Char('_'));
    if (t.isEmpty()) return false;
    double mul = 1.0;
    const QChar last = t.back().toUpper();
    if (last == QLatin1Char('K')) { mul = 1e3; t.chop(1); }
    else if (last == QLatin1Char('M')) { mul = 1e6; t.chop(1); }
    else if (last == QLatin1Char('G')) { mul = 1e9; t.chop(1); }
    else if (last == QLatin1Char('T')) { mul = 1e12; t.chop(1); }
    else if (t.endsWith(QStringLiteral("HZ"), Qt::CaseInsensitive)) { t.chop(2); }
    bool ok = false;
    const double v = t.toDouble(&ok);
    if (!ok || v < 0) return false;
    *out = v * mul;
    return true;
}

void ScopeWindow::onGotoFrequency() {
    if (path_.isEmpty()) {
        lblWarning_->setText(QStringLiteral("先打开一个文件再跳转"));
        return;
    }
    bool ok = false;
    const double baseHz = src_ ? src_->centerHz() : 0.0;
    const QString def = spectrum_ && fsHz_ > 0
                            ? fmtHzCompact(baseHz + (range_.lo + range_.hi - 1.0) / 2.0 * fsHz_, 6)
                            : QString();
    const QString text = QInputDialog::getText(
        this, QStringLiteral("跳到频率"),
        QStringLiteral("中心频率（可写 1626.271M / 1.626271G / 1626271000）："),
        QLineEdit::Normal, def, &ok);
    if (!ok || text.trimmed().isEmpty()) return;
    double hz = 0;
    if (!parseHzLoose(text, &hz)) {
        lblWarning_->setText(QStringLiteral("看不懂这个频率：%1").arg(text));
        return;
    }
    QString err;
    if (!gotoFrequency(hz, &err)) {
        lblWarning_->setText(err);
        return;
    }
    lblWarning_->setText(QStringLiteral("已跳到 %1（跨度 %2）")
                             .arg(fmtHzCompact(hz, 6), fmtHzCompact((range_.hi - range_.lo) * fsHz_, 3)));
}

void ScopeWindow::refreshDetections() {
    if (!detTable_) return;
    // 扫描结果在表里"顶班"：它覆盖的是整份文件，实时检测只覆盖最近几十秒，
    // 两者混在一张表里会让人误以为常驻信号突然消失（现象见 9.6）。
    const bool useScan = scanView_ && !scanItems_.empty();
    const std::vector<ss::Detection>& items = useScan ? scanItems_ : detector_.items();
    if (!useScan && (!cbDetect_ || !cbDetect_->isChecked())) {
        detTable_->setRowCount(0);
        lblDetSummary_->setText(QStringLiteral("检测已关闭"));
        return;
    }

    std::vector<const ss::Detection*> rows;
    rows.reserve(items.size());
    for (const auto& d : items) rows.push_back(&d);
    std::sort(rows.begin(), rows.end(), [this](const ss::Detection* a, const ss::Detection* b) {
        // 表头点了某一列就按那一列排（再点一次反过来）；没点过就按下面的默认序
        if (detSortColumn_ >= 0) {
            double ka = 0, kb = 0;
            switch (detSortColumn_) {
                case 0: ka = a->peakHz; kb = b->peakHz; break;
                case 1: ka = a->peakDb; kb = b->peakDb; break;
                case 2: ka = a->snrDb; kb = b->snrDb; break;
                case 3: ka = a->bandwidthHz(); kb = b->bandwidthHz(); break;
                case 4: ka = double(a->frames); kb = double(b->frames); break;
                case 5: ka = a->obwHz; kb = b->obwHz; break;
                case 6: ka = a->dutyCycle(); kb = b->dutyCycle(); break;
                default: ka = a->driftHz(); kb = b->driftHz(); break;
            }
            if (ka != kb) return detSortDesc_ ? ka > kb : ka < kb;
            return a->peakDb > b->peakDb;
        }
        // 只出现一帧的窄尖峰基本都是噪声毛刺：留着（可能真是突发）但排到最后，
        // 免得刚冒出来的毛刺把真正的常驻信号挤出前 12 行。
        const bool sa = a->frames >= 2, sb = b->frames >= 2;
        if (sa != sb) return sa;
        if (a->lastRow != b->lastRow) return a->lastRow > b->lastRow;
        return a->peakDb > b->peakDb;
    });

    const int shown = std::min<int>(int(rows.size()), 12);
    detTable_->setRowCount(shown);
    const double rps = std::max(1.0, double(rowsPerSec_));
    for (int i = 0; i < shown; ++i) {
        const ss::Detection& d = *rows[size_t(i)];
        const double t0 = double(d.firstRow) / rps;
        const double t1 = double(d.lastRow) / rps;
        const QString cells[kDetCols] = {
            fmtHzCompact(d.peakHz, 6),
            QStringLiteral("%1").arg(d.peakDb, 0, 'f', 1),
            QStringLiteral("%1").arg(d.snrDb, 0, 'f', 1),
            d.columns > 0 ? fmtHzCompact(d.bandwidthHz(), 3) : QStringLiteral("—"),
            QStringLiteral("%1").arg(d.frames),
            d.obwHz > 0 ? fmtHzCompact(d.obwHz, 3) : QStringLiteral("—"),
            QStringLiteral("%1%").arg(d.dutyCycle() * 100.0, 0, 'f', 0),
            // 漂移是相对首帧的有符号量，不能用 fmtHzCompact（它对 0 返回破折号）
            d.frames <= 1
                ? QStringLiteral("—")
                : (std::fabs(d.driftHz()) < 0.5
                       ? QStringLiteral("0")
                       : QStringLiteral("%1%2")
                             .arg(d.driftHz() > 0 ? QStringLiteral("+") : QStringLiteral("-"))
                             .arg(fmtHzCompact(std::fabs(d.driftHz()), 2))),
        };
        for (int c = 0; c < kDetCols; ++c) {
            auto* it = detTable_->item(i, c);
            if (!it) {
                it = new QTableWidgetItem;
                it->setFont(QFont(monoFontFamily(), 8));
                it->setTextAlignment(c == 0 ? Qt::AlignLeft | Qt::AlignVCenter
                                            : Qt::AlignRight | Qt::AlignVCenter);
                detTable_->setItem(i, c, it);
            }
            it->setText(cells[c]);
            if (c == 0) {
                it->setData(Qt::UserRole, d.peakHz);
                it->setData(Qt::UserRole + 1, d.bandwidthHz());
            }
            it->setToolTip(QStringLiteral("SNR %1 dB · 命中 %2 帧 · %3 → %4 s（单击跳转）")
                               .arg(d.snrDb, 0, 'f', 1)
                               .arg(d.frames)
                               .arg(t0, 0, 'f', 2)
                               .arg(t1, 0, 'f', 2));
        }
    }

    if (useScan) {
        lblDetSummary_->setText(QStringLiteral("%1 条 · 全文件扫描结果（阈值 = 噪声底 + %2 dB，点行跳转）")
                                    .arg(items.size())
                                    .arg(spThreshold_ ? spThreshold_->value() : 0.0, 0, 'f', 1));
    } else if (items.empty()) {
        lblDetSummary_->setText(QStringLiteral("暂无检出（阈值 %1 dBFS）")
                                    .arg(detector_.lastThresholdDb(), 0, 'f', 1));
    } else {
        lblDetSummary_->setText(QStringLiteral("%1 条 · 阈值 %2 dBFS = 噪声底 + %3 dB")
                                    .arg(items.size())
                                    .arg(detector_.lastThresholdDb(), 0, 'f', 1)
                                    .arg(spThreshold_ ? spThreshold_->value() : 0.0, 0, 'f', 1));
    }

    // 空表不该白占 200 px：没有检出时把「信号列表」压到表头 + 一行摘要，空间还给瀑布；
    // 第一次出现检出就恢复原高度，之后不再自动动它（用户拖动优先）。
    if (centerSplit_ && detAutoState_ != 2) {
        const bool empty = detTable_->rowCount() == 0;
        const QList<int> sz = centerSplit_->sizes();
        if (sz.size() == 3 && empty && detAutoState_ == 0) {
            if (sz[2] > 120) {
                detSavedH_ = sz[2];
                detTable_->setMinimumHeight(30);
                centerSplit_->setSizes({sz[0] + (sz[2] - 88), sz[1], 88});
            }
            detAutoState_ = 1;
        } else if (!empty && detAutoState_ == 1) {
            const int want = detSavedH_ > 120 ? detSavedH_ : 215;
            if (sz.size() == 3) {
                const int give = want - sz[2];
                detTable_->setMinimumHeight(64);
                centerSplit_->setSizes({std::max(60, sz[0] - give), sz[1], want});
            }
            detAutoState_ = 2;
        }
    }
}

void ScopeWindow::onDetectionHeaderClicked(int column) {
    // 三态轮转：最近命中优先 → 该列降序 → 该列升序 → 回到默认
    if (detSortColumn_ != column) {
        detSortColumn_ = column;
        detSortDesc_ = true;
    } else if (detSortDesc_) {
        detSortDesc_ = false;
    } else {
        detSortColumn_ = -1;
        detSortDesc_ = true;
    }
    const char* names[kDetCols] = {"峰值频率", "峰值",   "SNR",    "带宽",
                                   "次数",     "OBW 99%", "占空比", "漂移"};
    if (detSortColumn_ < 0)
        lblDetSummary_->setToolTip(QStringLiteral("排序：最近命中优先"));
    else
        lblDetSummary_->setToolTip(QStringLiteral("排序：%1 %2")
                                       .arg(QString::fromUtf8(names[detSortColumn_]),
                                            detSortDesc_ ? QStringLiteral("降序")
                                                         : QStringLiteral("升序")));
    refreshDetections();
}

void ScopeWindow::onDetectionContextMenu(const QPoint& pos) {
    if (!detTable_ || !spectrum_) return;
    const int row = detTable_->rowAt(pos.y());
    auto* it = row >= 0 ? detTable_->item(row, 0) : nullptr;
    if (!it) return;
    detTable_->selectRow(row);
    const double peakHz = it->data(Qt::UserRole).toDouble();

    QMenu m(this);
    m.addAction(QStringLiteral("缩放到该信号"), this, [this, row] { onDetectionActivated(row, 0); });
    m.addAction(QStringLiteral("设为 M1"), this, [this, peakHz] {
        const SpectrumView::Params& p = spectrum_->params();
        const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};
        if (ax.spanHz() > 0) {
            spectrum_->setMarker(0, ax.tOfFrequency(peakHz));
            refreshMarkers();
        }
    });
    m.addAction(QStringLiteral("设为 M2"), this, [this, peakHz] {
        const SpectrumView::Params& p = spectrum_->params();
        const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};
        if (ax.spanHz() > 0) {
            spectrum_->setMarker(1, ax.tOfFrequency(peakHz));
            refreshMarkers();
        }
    });
    m.addSeparator();
    m.addAction(QStringLiteral("复制频率"), this, [peakHz] {
        QApplication::clipboard()->setText(QString::number(peakHz, 'f', 0));
    });
    m.addAction(QStringLiteral("复制整行"), this, [it] {
        QStringList cells;
        for (int c = 0; c < 4; ++c)
            if (auto* ci = it->tableWidget()->item(it->row(), c)) cells << ci->text();
        QApplication::clipboard()->setText(cells.join(QLatin1Char('\t')));
    });
    m.addSeparator();
    m.addAction(QStringLiteral("隐藏信号列表"), this, [this] { setPaneVisible(PaneSignalList, false); });
    m.exec(detTable_->viewport()->mapToGlobal(pos));
}

bool ScopeWindow::selectDetectionRow(int row) {
    if (!detTable_ || row < 0 || row >= detTable_->rowCount()) return false;
    if (!detTable_->item(row, 0)) return false;
    onDetectionActivated(row, 0);
    return spectrum_ && spectrum_->hasBandHighlight();
}

void ScopeWindow::setMeasureBandHz(double loHz, double hiHz) {
    if (!spectrum_) return;
    spectrum_->setMeasureBand(loHz, hiHz);
}

bool ScopeWindow::simulateMeasureDrag(int x1, int x2) {
    if (!spectrum_) return false;
    // y 取绘图区中部：底部几 px 是刻度区，落在那里会被判成"没拖出区间"
    const int y = std::max(24, spectrum_->height() / 2);
    auto send = [this, y](QEvent::Type t, int x, Qt::MouseButtons btns) {
        const QPointF local(x, y);
        const QPointF global = spectrum_->mapToGlobal(QPoint(x, y));
        QMouseEvent ev(t, local, global, Qt::LeftButton, btns, Qt::ShiftModifier);
        QApplication::sendEvent(spectrum_, &ev);
    };
    send(QEvent::MouseButtonPress, x1, Qt::LeftButton);
    const int steps = 6;
    for (int k = 1; k <= steps; ++k) {
        send(QEvent::MouseMove, x1 + (x2 - x1) * k / steps, Qt::LeftButton);
    }
    send(QEvent::MouseButtonRelease, x2, Qt::NoButton);
    return spectrum_->measureHiHz() - spectrum_->measureLoHz() > 0.0;
}

void ScopeWindow::onDetectionActivated(int row, int) {
    if (!detTable_ || !spectrum_) return;
    auto* it = detTable_->item(row, 0);
    if (!it) return;
    const double peakHz = it->data(Qt::UserRole).toDouble();
    const double bwHz = it->data(Qt::UserRole + 1).toDouble();

    // 单击 = 在频谱上标出这条信号的占用带宽（半透明色块），不动视野。
    // 之前单击就缩放，点一下就把当前看的带宽丢了；缩放改到双击。
    const double half = std::max(bwHz, 1.0) / 2.0;
    QString label = QStringLiteral("%1 kHz").arg(bwHz / 1e3, 0, 'f', bwHz >= 1e6 ? 0 : 1);
    if (bwHz >= 1e6) label = QStringLiteral("%1 MHz").arg(bwHz / 1e6, 0, 'f', 3);
    spectrum_->setBandHighlight(peakHz - half, peakHz + half, label);
    detTable_->selectRow(row);

    // 状态栏把绝对频率区间写清楚，省得去对着刻度数格子
    lblWarning_->setText(QStringLiteral("已标记 %1 kHz … %2 kHz（带宽 %3，双击行可放大）")
                             .arg((peakHz - half) / 1e3, 0, 'f', 3)
                             .arg((peakHz + half) / 1e3, 0, 'f', 3)
                             .arg(label));
}

void ScopeWindow::onDetectionZoom(int row, int) {
    if (!detTable_ || !spectrum_) return;
    auto* it = detTable_->item(row, 0);
    if (!it) return;
    const double peakHz = it->data(Qt::UserRole).toDouble();
    const double bwHz = it->data(Qt::UserRole + 1).toDouble();

    const SpectrumView::Params& p = spectrum_->params();
    const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};
    const double total = ax.spanHz();
    if (total <= 0) return;

    // 视野给足 4 倍占用带宽：既能看清裙边，又不至于把旁边信道一起拉进来
    double span = std::max(bwHz * 4.0, total / std::max(1, p.fftBins) * 32.0);
    span = std::min(span, total);
    const double half = span / total / 2.0;
    const double center = ax.tOfFrequency(peakHz);
    ss::ViewRange r;
    r.lo = center - half;
    r.hi = center + half;
    if (r.lo < 0.0) { r.hi -= r.lo; r.lo = 0.0; }
    if (r.hi > 1.0) { r.lo -= (r.hi - 1.0); r.hi = 1.0; }
    r.lo = std::max(0.0, r.lo);
    if (r.hi - r.lo > 0.0) onViewRangeChanged(r);
    detTable_->selectRow(row);
}

void ScopeWindow::rememberFrame() {
    if (!analyzer_) return;
    const auto& cols = analyzer_->columnDb();
    const size_t need = size_t(kHistFrames) * size_t(columns_);
    if (histRing_.size() != need) histRing_.assign(need, -400.f);
    const int64_t row = rowsEmitted_;
    if (row <= 0) return;
    const int64_t slot = (row % kHistFrames);
    std::memcpy(histRing_.data() + size_t(slot) * size_t(columns_), cols.data(),
                sizeof(float) * size_t(columns_));
}

// 瀑布时间游标：把挑中那一行的谱线送到频谱里画成历史迹线（虚线 + "历史 −x.xx s"标签）。
// 超出环形缓存就直接说"已滚出缓存"，不要拿最近一帧冒充那一帧。
void ScopeWindow::onTimeCursorMoved(int backRows, bool active) {
    if (!spectrum_) return;
    if (!active) {
        spectrum_->clearHistoryFrame();
        // 挑完行要看"当时"，那就得停住；清掉游标后按需恢复播放
        if (resumeAfterLookback_) {
            resumeAfterLookback_ = false;
            play();
        }
        return;
    }
    // 同一行在不同时刻代表的秒数会变（播放头在走），所以先停住，读数才对得上
    if (playing_) {
        resumeAfterLookback_ = true;
        pause();
    }
    const int64_t r = rowsEmitted_ - int64_t(backRows);
    if (backRows < 0 || r <= 0 || backRows >= kHistFrames) {
        spectrum_->clearHistoryFrame();
        lblWarning_->setText(QStringLiteral("该行已滚出历史缓存（只留最近 %1 行 / %2 s）")
                                 .arg(kHistFrames)
                                 .arg(double(kHistFrames) / std::max(1, rowsPerSec_)));
        return;
    }
    if (histRing_.size() != size_t(kHistFrames) * size_t(columns_)) return;
    const int64_t slot = r % kHistFrames;
    const float* p = histRing_.data() + size_t(slot) * size_t(columns_);
    const double back = double(backRows) / std::max(1, rowsPerSec_);
    spectrum_->setHistoryFrame(p, columns_, analyzer_ ? analyzer_->noiseFloorDb() : -400.f,
                               QStringLiteral("历史 −%1 s   #%2").arg(back, 0, 'f', 2).arg(backRows));
}

void ScopeWindow::onDetectionConfigChanged() {
    ss::DetectorConfig c = detector_.config();
    if (spThreshold_) c.aboveNoiseDb = float(spThreshold_->value());
    detector_.configure(c);
    detector_.clear();
    // 改阈值等于换了一次口径，之前那份扫描结果不再对应当前阈值，让表回到实时检测
    scanView_ = false;
    scanItems_.clear();
    if (spectrum_) spectrum_->setDetections({}, 0.f, cbDetect_ && cbDetect_->isChecked());
    refreshDetections();
}

// ---------------------------------------------------------------- 工程
// 只存"看什么、怎么看"，不存数据：文件路径 + 频率范围 + 标记 + 检测阈值 + 行高。
// 存的都是归一化量（t / 列区间），换个显示尺寸、换台机器打开仍然对得上。
// 视图参数的唯一一份序列化：工程文件与预设都用它，字段不会两处分叉。
// 刻意不含文件路径与窗口尺寸——那两项属于"工程"，不属于"怎么看"。
std::string ScopeWindow::viewJsonDump() const {
    using nlohmann::json;
    json j;
    j["fft"] = fftN_;
    j["columns"] = columns_;
    j["rows_per_second"] = rowsPerSec_;
    j["history_seconds"] = historySec_;
    j["view"] = {{"lo", range_.lo}, {"hi", range_.hi}};
    json mk = json::array();
    if (spectrum_) {
        for (int i = 0; i < ss::MarkerModel::kCount; ++i) {
            if (!spectrum_->markers().active(i)) continue;
            mk.push_back({{"slot", i},
                          {"t", spectrum_->markers().at(i).t},
                          {"width", spectrum_->markers().at(i).width}});
        }
    }
    j["markers"] = mk;
    j["detection"] = {{"above_noise_db", spThreshold_ ? spThreshold_->value() : 8.0}};
    j["waterfall"] = {{"row_height_px", spRowHeight_ ? spRowHeight_->value() : 0.0}};
    // 三栏布局：三块高度 + 谁被藏起来了。存下来是因为"频谱挤一点、表格摊大点"是个人习惯，
    // 每次开工程重摆一遍很烦；缺这几项的老工程按默认布局载入。
    const QList<int> ps = paneSizes();
    j["panes"] = {{"sizes", {ps.value(0), ps.value(1), ps.value(2)}},
                  {"shown", {paneVisible(PaneSpectrum), paneVisible(PaneWaterfall),
                             paneVisible(PaneSignalList)}}};
    return j.dump(-1);
}

void ScopeWindow::applyViewJson(const std::string& text) {
    using nlohmann::json;
    json j;
    try {
        j = json::parse(text);
    } catch (const std::exception&) {
        return;   // 坏预设不该把界面搞坏：静默忽略，调用方自己决定提示什么
    }
    if (j.contains("view")) {
        ss::ViewRange r;
        r.lo = j["view"].value("lo", 0.0);
        r.hi = j["view"].value("hi", 1.0);
        if (r.hi > r.lo) {
            range_ = r;
            if (spectrum_) spectrum_->setViewRange(r);
            if (wf_) wf_->setViewRange(r);
            updateFreqSpanLabel();
        }
    }
    if (spectrum_) spectrum_->clearMarkers();
    if (j.contains("markers") && spectrum_) {
        for (const auto& m : j["markers"]) {
            spectrum_->setMarker(m.value("slot", 0), m.value("t", 0.0));
            const double w = m.value("width", 0.0);
            if (w > 0.0) spectrum_->setMarkerWidth(m.value("slot", 0), w);
        }
    }
    if (j.contains("detection") && spThreshold_)
        spThreshold_->setValue(j["detection"].value("above_noise_db", 8.0));
    if (j.contains("waterfall") && spRowHeight_)
        spRowHeight_->setValue(j["waterfall"].value("row_height_px", 0.0));

    // 三栏布局：先恢复显隐再定高度，顺序反了会让隐藏块抢到一份高度（QSplitter 按可见块分配）
    if (j.contains("panes")) {
        const auto& pj = j["panes"];
        if (pj.contains("shown") && pj["shown"].is_array()) {
            const auto& sh = pj["shown"];
            for (int i = 0; i < 3 && i < int(sh.size()); ++i)
                setPaneVisible(i, sh[size_t(i)].get<bool>());
        }
        if (pj.contains("sizes") && pj["sizes"].is_array()) {
            const auto& sz = pj["sizes"];
            if (sz.size() == 3)
                setPaneSizes(sz[0].get<int>(), sz[1].get<int>(), sz[2].get<int>());
        }
    }
}

bool ScopeWindow::saveProject(const QString& path, QString* err) {
    using nlohmann::json;
    json j = json::parse(viewJsonDump());
    j["app"] = "SpectraScope";
    j["version"] = 1;
    j["file"] = QFileInfo(path_).absoluteFilePath().toStdString();
    j["window"] = {{"w", width()}, {"h", height()}};

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (err) *err = f.errorString();
        return false;
    }
    const std::string s = j.dump(2);
    f.write(s.data(), qint64(s.size()));
    f.close();
    return true;
}

bool ScopeWindow::loadProject(const QString& path, QString* err) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err) *err = f.errorString();
        return false;
    }
    const QByteArray raw = f.readAll();
    f.close();

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(raw.constData(), raw.constData() + raw.size());
    } catch (const std::exception& e) {
        if (err) *err = QStringLiteral("工程 JSON 解析失败: %1").arg(e.what());
        return false;
    }
    if (j.value("app", std::string()) != "SpectraScope") {
        if (err) *err = QStringLiteral("不是 SpectraScope 工程文件");
        return false;
    }

    const QString file = QString::fromStdString(j.value("file", std::string()));
    if (file.isEmpty() || !QFileInfo::exists(file)) {
        if (err) *err = QStringLiteral("工程里记的文件不存在: %1").arg(file);
        return false;
    }

    fftOverride_ = j.value("fft", 0);
    if (!openFile(file, err)) return false;

    // 视图部分与预设共用一套反序列化（含列数/行速率之外的标记、阈值、布局、窗口）
    applyViewJson(j.dump());
    if (j.contains("window")) {
        const int w = j["window"].value("w", 0), h = j["window"].value("h", 0);
        if (w > 320 && h > 200) resize(w, h);
    }

    refreshMarkers();
    return true;
}

// ---- 预设（视图参数的具名档） ------------------------------------------------
// 工程文件是"这一份数据 + 怎么看"，预设是"以后都这么看"。存 QSettings，不落到文件，
// 所以换工程也能用；不带文件路径与窗口尺寸，避免"切个预设把窗口也挪了"。
QStringList ScopeWindow::presetNames() const {
    QSettings s;
    s.beginGroup(QStringLiteral("presets"));
    QStringList names = s.childKeys();
    s.endGroup();
    names.sort(Qt::CaseInsensitive);
    return names;
}

bool ScopeWindow::savePreset(const QString& name, QString* err) {
    const QString n = name.trimmed();
    if (n.isEmpty()) {
        if (err) *err = QStringLiteral("预设名不能为空");
        return false;
    }
    if (n.contains(QLatin1Char('/'))) {
        if (err) *err = QStringLiteral("预设名里不能有斜杠（QSettings 用它分层）");
        return false;
    }
    QSettings s;
    s.setValue(QStringLiteral("presets/%1").arg(n),
               QString::fromStdString(viewJsonDump()));
    s.sync();
    if (s.status() != QSettings::NoError) {
        if (err) *err = QStringLiteral("写 QSettings 失败（注册表/配置目录不可写）");
        return false;
    }
    rebuildPresetMenu();
    return true;
}

bool ScopeWindow::applyPreset(const QString& name, QString* err) {
    QSettings s;
    const QString raw = s.value(QStringLiteral("presets/%1").arg(name)).toString();
    if (raw.isEmpty()) {
        if (err) *err = QStringLiteral("预设「%1」不存在").arg(name);
        return false;
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(raw.toStdString());
    } catch (const std::exception& e) {
        if (err) *err = QStringLiteral("预设解析失败：%1").arg(e.what());
        return false;
    }

    // FFT 点数/列数/行速率只能靠重开文件生效（DSP 线程按这些参数建好了缓冲）。
    // 重开是现成路径，代价是历史与检测表清空——用户切"看窄带"预设时本来就预期重来。
    const int fft = j.value("fft", 0);
    const int cols = j.value("columns", 0);
    const int rps = j.value("rows_per_second", 0);
    const bool needReopen =
        !path_.isEmpty() && ((fft >= 4096 && fft != fftN_) || (cols > 0 && cols != columns_) ||
                             (rps > 0 && rps != rowsPerSec_));
    if (needReopen) {
        fftOverride_ = fft;
        if (cols > 0) columns_ = cols;
        if (rps > 0) rowsPerSec_ = rps;
        if (!openFile(path_, err)) return false;
    }
    applyViewJson(raw.toStdString());
    refreshMarkers();
    return true;
}

bool ScopeWindow::deletePreset(const QString& name) {
    QSettings s;
    s.remove(QStringLiteral("presets/%1").arg(name));
    s.sync();
    rebuildPresetMenu();
    return true;
}

void ScopeWindow::rebuildPresetMenu() {
    if (!presetMenu_) return;
    presetMenu_->clear();
    const QStringList names = presetNames();
    for (const QString& n : names) {
        auto* a = presetMenu_->addAction(n);
        connect(a, &QAction::triggered, this, [this, n] {
            QString err;
            if (applyPreset(n, &err)) {
                lblWarning_->setText(QStringLiteral("已应用预设「%1」").arg(n));
                lblWarning_->setVisible(true);
            } else {
                lblWarning_->setText(QStringLiteral("应用预设失败：%1").arg(err));
                lblWarning_->setVisible(true);
            }
        });
    }
    if (!names.isEmpty()) presetMenu_->addSeparator();
    presetMenu_->addAction(QStringLiteral("保存当前为预设…"), this, &ScopeWindow::onSavePreset);
    if (!names.isEmpty()) {
        auto* del = presetMenu_->addMenu(QStringLiteral("删除预设"));
        for (const QString& n : names) {
            connect(del->addAction(n), &QAction::triggered, this, [this, n] {
                deletePreset(n);
                lblWarning_->setText(QStringLiteral("已删除预设「%1」").arg(n));
                lblWarning_->setVisible(true);
            });
        }
    }
}

int ScopeWindow::probeDetectionColumnDrag(int col, int deltaPx) {
    if (!detTable_ || col < 0 || col >= detTable_->columnCount()) return INT_MIN;
    QHeaderView* h = detTable_->horizontalHeader();
    const int w0 = h->sectionSize(col);
    // 分隔线在 section 右边界：往里 3 px 落点，QHeaderView 用 PM_HeaderGripMargin 判定命中
    const int x = h->sectionViewportPosition(col) + w0 - 3;
    const int y = h->height() / 2;
    QWidget* vp = h->viewport();
    const auto send = [vp, y](QEvent::Type t, int px, Qt::MouseButton btn, Qt::MouseButtons held) {
        const QPoint p(px, y);
        QMouseEvent ev(t, QPointF(p), QPointF(vp->mapToGlobal(p)), btn, held, Qt::NoModifier);
        QCoreApplication::sendEvent(vp, &ev);
    };
    send(QEvent::MouseButtonPress, x, Qt::LeftButton, Qt::LeftButton);
    const int steps = 6;
    for (int i = 1; i <= steps; ++i) send(QEvent::MouseMove, x + deltaPx * i / steps, Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, x + deltaPx, Qt::LeftButton, Qt::NoButton);
    const int w1 = h->sectionSize(col);
    return w1 - w0;
}

bool ScopeWindow::probeDetectionColumnMove(int col) {
    if (!detTable_ || col <= 0 || col >= detTable_->columnCount()) return false;
    QHeaderView* h = detTable_->horizontalHeader();
    const int logical0 = h->logicalIndex(0);
    const int x = h->sectionViewportPosition(col) + 8;   // 落在 section 内部而不是分隔线上
    const int y = h->height() / 2;
    QWidget* vp = h->viewport();
    const auto send = [vp, y](QEvent::Type t, int px, Qt::MouseButton btn, Qt::MouseButtons held) {
        const QPoint p(px, y);
        QMouseEvent ev(t, QPointF(p), QPointF(vp->mapToGlobal(p)), btn, held, Qt::NoModifier);
        QCoreApplication::sendEvent(vp, &ev);
    };
    send(QEvent::MouseButtonPress, x, Qt::LeftButton, Qt::LeftButton);
    // 越过第一列左边界才算"搬到最前"；Qt 按鼠标位置算目标视觉序号
    for (int i = 1; i <= 8; ++i) send(QEvent::MouseMove, x - x * i / 8, Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, 0, Qt::LeftButton, Qt::NoButton);
    return h->logicalIndex(0) != logical0;
}

bool ScopeWindow::presetSelfTest(QString* err) {
    const QString name = QStringLiteral("__selftest_view__");
    // 原始状态：测完无论成败都要摆回去，别把用户正在看的东西改掉
    const double thr0 = spThreshold_ ? spThreshold_->value() : 8.0;
    const double rh0 = spRowHeight_ ? spRowHeight_->value() : 0.0;
    const ss::ViewRange r0 = range_;
    const QList<int> panes0 = paneSizes();

    auto setRange = [this](double lo, double hi) {
        ss::ViewRange r;
        r.lo = lo;
        r.hi = hi;
        range_ = r;
        if (spectrum_) spectrum_->setViewRange(r);
        if (wf_) wf_->setViewRange(r);
        updateFreqSpanLabel();
    };

    QString e;
    bool ok = true;
    // 1) 摆一组"一眼能认出来"的参数
    setRange(0.25, 0.50);
    if (spThreshold_) spThreshold_->setValue(13.5);
    if (spRowHeight_) spRowHeight_->setValue(2.5);
    setPaneSizes(300, 260, 240);

    // 2) 存预设
    if (!savePreset(name, &e)) {
        if (err) *err = QStringLiteral("保存预设失败：%1").arg(e);
        ok = false;
    }

    // 3) 全部改乱
    setRange(0.0, 1.0);
    if (spThreshold_) spThreshold_->setValue(0.5);
    if (spRowHeight_) spRowHeight_->setValue(0.0);
    setPaneSizes(100, 100, 100);

    // 4) 套回来
    if (ok && !applyPreset(name, &e)) {
        if (err) *err = QStringLiteral("应用预设失败：%1").arg(e);
        ok = false;
    }

    // 5) 比对（容差按界面精度给：spinbox 一位小数）
    if (ok) {
        const double lo = range_.lo, hi = range_.hi;
        const bool rangeOk = std::fabs(lo - 0.25) < 1e-6 && std::fabs(hi - 0.50) < 1e-6;
        const bool thrOk = !spThreshold_ || std::fabs(spThreshold_->value() - 13.5) < 1e-6;
        const bool rhOk = !spRowHeight_ || std::fabs(spRowHeight_->value() - 2.5) < 1e-6;
        const QList<int> ps = paneSizes();
        const bool paneOk = ps.size() == 3 && ps.value(0) > 200 && ps.value(2) > 150;
        std::printf("  预设往返：view %.3f–%.3f / 阈值 %s / 行高 %s / 分栏 %d-%d-%d\n", lo, hi,
                    thrOk ? "ok" : "FAIL", rhOk ? "ok" : "FAIL", ps.value(0), ps.value(1),
                    ps.value(2));
        ok = rangeOk && thrOk && rhOk && paneOk;
        if (!ok && err) *err = QStringLiteral("预设往返不一致");
    }

    // 6) 还原 + 清理，不留下测试键
    setRange(r0.lo, r0.hi);
    if (spThreshold_) spThreshold_->setValue(thr0);
    if (spRowHeight_) spRowHeight_->setValue(rh0);
    if (panes0.size() == 3) setPaneSizes(panes0.value(0), panes0.value(1), panes0.value(2));
    deletePreset(name);
    return ok;
}

void ScopeWindow::onSavePreset() {    bool ok = false;
    const QString name = QInputDialog::getText(
        this, QStringLiteral("保存预设"), QStringLiteral("名称（例如「铱星突发」「20 MHz 全带」）"),
        QLineEdit::Normal, QStringLiteral("我的视图"), &ok);
    if (!ok) return;
    QString err;
    if (savePreset(name, &err))
        lblWarning_->setText(QStringLiteral("预设「%1」已保存（含 FFT/列数/视野/标记/阈值/布局）")
                                 .arg(name.trimmed()));
    else
        lblWarning_->setText(QStringLiteral("保存预设失败：%1").arg(err));
    lblWarning_->setVisible(true);
}

void ScopeWindow::onSaveProject() {
    QString base = path_.isEmpty() ? QStringLiteral("spectrascope")
                                   : QFileInfo(path_).completeBaseName();
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存工程"), base + QStringLiteral(".spectrascope.json"),
        QStringLiteral("SpectraScope 工程 (*.json)"));
    if (path.isEmpty()) return;
    QString err;
    const bool ok = saveProject(path, &err);
    lblWarning_->setText(ok ? QStringLiteral("工程已保存：%1").arg(path)
                            : QStringLiteral("保存失败：%1").arg(err));
}

void ScopeWindow::onInspectFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("检查文件参数"), QFileInfo(path_).absolutePath(),
        QStringLiteral("可分析的数据 (*.sigmf-meta *.sigmf-data *.wav *.ci8 *.ci16 *.ci32 *.cu8 *.cu16 "
                       "*.cu32 *.cf32 *.cf64 *.ri16 *.ru16 *.rf32 *.rf64 *.raw);;所有文件 (*)"));
    if (path.isEmpty()) return;

    FileInspectDialog dlg(this);
    dlg.loadFile(path);
    if (dlg.exec() != QDialog::Accepted) return;

    if (dlg.typeWasChangedByUser()) typeOverride_ = int(dlg.chosenType());
    // 手填的采样率/中心频率优先于文件里的值：raw 没有元数据时这是唯一出处，
    // 元数据写错时这也是唯一的纠正入口
    if (dlg.paramsChangedByUser()) {
        rateOverride_ = dlg.chosenRateHz();
        centerOverride_ = dlg.chosenCenterHz();
    }
    QString err;
    if (!openFile(path, &err)) {
        lblWarning_->setText(QStringLiteral("打开失败：%1").arg(err));
        return;
    }
    lblWarning_->setText(QStringLiteral("已按 %1 打开").arg(path));
}

void ScopeWindow::onOpenProject() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("打开工程"), QString(),
        QStringLiteral("SpectraScope 工程 (*.json);;所有文件 (*)"));
    if (path.isEmpty()) return;
    QString err;
    if (loadProject(path, &err))
        lblWarning_->setText(QStringLiteral("工程已载入：%1").arg(path));
    else
        lblWarning_->setText(QStringLiteral("载入失败：%1").arg(err));
}

// ---- 全文件扫描（后台线程） -------------------------------------------------
// 扫描要在整份文件上跑几秒到几十秒，不能占 UI 线程：worker 自己开一份 FlatFileSource，
// 只把进度写进原子变量；UI 每 200 ms 读一次，取消就是置一个原子标志。
// 进度长在右栏检测区里（进度条 + 取消），不弹模态框——扫描期间还能继续缩放/回看。
void ScopeWindow::onScanFile() {
    if (!src_ || path_.isEmpty()) {
        lblWarning_->setText(QStringLiteral("先打开一个文件再扫描"));
        return;
    }
    if (scanThread_.joinable()) {
        lblWarning_->setText(QStringLiteral("上一次扫描还在跑，先等它结束或取消"));
        return;
    }
    auto job = std::make_shared<ScanJob>();
    job->params.aboveNoiseDb = float(spThreshold_ ? spThreshold_->value() : 8.0);
    job->path = path_.toStdString();
    const std::string path = job->path;
    scanJob_ = job;

    if (scanBar_) {
        scanBar_->setRange(0, 100);
        scanBar_->setValue(0);
        scanBar_->setVisible(true);
    }
    if (btnScanCancel_) btnScanCancel_->setVisible(true);
    if (lblScanState_) {
        lblScanState_->setText(QStringLiteral("扫描整份文件：0 / 0 行"));
        lblScanState_->setVisible(true);
    }
    if (lblWarning_) lblWarning_->setText(QStringLiteral("后台扫描已启动（可继续缩放/回看）"));

    scanThread_ = std::thread([job, path] {
        job->report = ss::FileScanner::scan(
            path, job->params, [job](int64_t row, int64_t rows, double ms) {
                job->row.store(row, std::memory_order_relaxed);
                job->rows.store(rows, std::memory_order_relaxed);
                job->elapsedMs.store(ms, std::memory_order_relaxed);
                return !job->cancel.load(std::memory_order_relaxed);
            });
        job->done.store(true, std::memory_order_release);
    });

    scanPoll_ = new QTimer(this);
    scanPoll_->setInterval(200);
    connect(scanPoll_, &QTimer::timeout, this, &ScopeWindow::pollScanProgress);
    scanPoll_->start();
}

// ---- 批量扫描目录（编排） ----------------------------------------------------
// "把一晚上的采集都过一遍"是野外作业里最常见的用法：选目录 → 选一份汇总 CSV →
// 后台按文件排队扫，进度条按"第几个文件"走。结果只在 CSV 里，不进检测表——
// 表是"当前文件"的视图，塞进几十个文件的检出会互相打脸。
void ScopeWindow::onScanDir() {
    if (batchThread_.joinable()) {
        lblWarning_->setText(QStringLiteral("上一次批量扫描还在跑，先等它结束或取消"));
        lblWarning_->setVisible(true);
        return;
    }
    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择要批量扫描的目录"),
        path_.isEmpty() ? QString() : QFileInfo(path_).absolutePath());
    if (dir.isEmpty()) return;

    QDir d(dir);
    const QStringList names = d.entryList(
        {QStringLiteral("*.sigmf-meta"), QStringLiteral("*.wav")}, QDir::Files, QDir::Name);
    if (names.isEmpty()) {
        lblWarning_->setText(QStringLiteral("%1 里没有 .sigmf-meta / .wav").arg(dir));
        lblWarning_->setVisible(true);
        return;
    }

    const QString out = QFileDialog::getSaveFileName(
        this, QStringLiteral("批量扫描汇总 CSV"),
        QDir(dir).filePath(QStringLiteral("batch_scan.csv")),
        QStringLiteral("CSV (*.csv)"));
    if (out.isEmpty()) return;
    QString err;
    if (scanDirInBackground(dir, out, &err) <= 0)
        lblWarning_->setText(QStringLiteral("批量扫描没能启动：%1").arg(err));
    else
        lblWarning_->setText(QStringLiteral("批量扫描已启动：%1 个文件 → %2")
                                 .arg(names.size())
                                 .arg(QFileInfo(out).fileName()));
    lblWarning_->setVisible(true);
}

int ScopeWindow::scanDirInBackground(const QString& dir, const QString& out, QString* err) {
    QDir d(dir);
    if (!d.exists()) {
        if (err) *err = QStringLiteral("目录不存在: %1").arg(dir);
        return 0;
    }
    const QStringList names = d.entryList(
        {QStringLiteral("*.sigmf-meta"), QStringLiteral("*.wav")}, QDir::Files, QDir::Name);
    if (names.isEmpty()) {
        if (err) *err = QStringLiteral("目录里没有 .sigmf-meta / .wav");
        return 0;
    }

    auto job = std::make_shared<BatchJob>();
    for (const QString& n : names) job->files << d.filePath(n);
    job->out = out;
    job->params.aboveNoiseDb = float(spThreshold_ ? spThreshold_->value() : 8.0);
    job->fileCount.store(int(job->files.size()));
    batchJob_ = job;

    if (scanBar_) {
        scanBar_->setRange(0, 100);
        scanBar_->setValue(0);
        scanBar_->setVisible(true);
    }
    if (btnScanCancel_) btnScanCancel_->setVisible(true);
    if (lblScanState_) {
        lblScanState_->setText(QStringLiteral("批量扫描 0 / %1").arg(job->files.size()));
        lblScanState_->setVisible(true);
    }

    batchThread_ = std::thread([job] {
        QFile f(job->out);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            job->error = "写不了汇总 CSV";
            job->done.store(true);
            return;
        }
        QTextStream ts(&f);
        ts.setEncoding(QStringConverter::Utf8);
        ts << "# SpectraScope batch scan\n";
        ts << "# files=" << job->files.size() << '\n';
        ts << "# above_noise_db=" << job->params.aboveNoiseDb << '\n';
        ts << ss::kBatchCsvHeader;
        std::ostringstream rows;
        rows.setf(std::ios::fixed);
        rows.precision(3);
        for (int i = 0; i < job->files.size(); ++i) {
            if (job->cancel.load(std::memory_order_relaxed)) break;
            job->fileIndex.store(i);
            job->row.store(0);
            job->rows.store(0);
            const ss::ScanReport rep = ss::FileScanner::scan(
                job->files[i].toStdString(), job->params,
                [job](int64_t row, int64_t rows, double) {
                    job->row.store(row, std::memory_order_relaxed);
                    job->rows.store(rows, std::memory_order_relaxed);
                    return !job->cancel.load(std::memory_order_relaxed);
                });
            if (!rep.ok) continue;   // 打不开/扫不了的文件跳过，不中断整批
            if (!rep.items.empty()) job->withDet.fetch_add(1);
            job->totalDet.fetch_add(int(rep.items.size()));
            rows.str(std::string());
            ss::writeBatchRows(rows, QFileInfo(job->files[i]).fileName().toStdString(), rep,
                               job->params.rowsPerSec);
            ts << QString::fromStdString(rows.str());
            ts.flush();   // 任务中途崩了也留得下已扫的部分
        }
        f.close();
        job->done.store(true, std::memory_order_release);
    });

    scanPoll_ = new QTimer(this);
    scanPoll_->setInterval(200);
    connect(scanPoll_, &QTimer::timeout, this, &ScopeWindow::pollBatchProgress);
    scanPoll_->start();
    return int(names.size());
}

void ScopeWindow::pollBatchProgress() {
    const auto job = batchJob_;
    if (!job) return;
    const int idx = job->fileIndex.load(std::memory_order_relaxed);
    const int total = std::max(1, job->fileCount.load(std::memory_order_relaxed));
    const int64_t row = job->row.load(std::memory_order_relaxed);
    const int64_t rows = job->rows.load(std::memory_order_relaxed);
    // 进度按"文件 + 当前文件内比例"合成，长文件不会让进度条卡在那里不动
    const double frac = rows > 0 ? double(row) / double(rows) : 0.0;
    const int pct = int(std::clamp((idx + frac) * 100.0 / double(total), 0.0, 100.0));
    if (scanBar_) scanBar_->setValue(pct);
    if (lblScanState_)
        lblScanState_->setText(QStringLiteral("%1 批量扫描 %2 / %3 · %4 / %5 行（%6%）")
                                   .arg(job->cancel.load() ? QStringLiteral("正在取消…")
                                                           : QStringLiteral("进行中："))
                                   .arg(idx + 1)
                                   .arg(total)
                                   .arg(row)
                                   .arg(rows)
                                   .arg(pct));
    if (!job->done.load(std::memory_order_acquire)) return;

    if (scanPoll_) {
        scanPoll_->stop();
        scanPoll_->deleteLater();
        scanPoll_ = nullptr;
    }
    if (batchThread_.joinable()) batchThread_.join();
    if (scanBar_) scanBar_->setVisible(false);
    if (btnScanCancel_) btnScanCancel_->setVisible(false);
    if (lblScanState_) lblScanState_->setVisible(false);

    const int withDet = job->withDet.load();
    const int dets = job->totalDet.load();
    const int files = job->fileCount.load();
    batchJob_.reset();
    if (!job->error.empty())
        lblWarning_->setText(QStringLiteral("批量扫描失败：%1")
                                 .arg(QString::fromStdString(job->error)));
    else if (job->cancel.load())
        lblWarning_->setText(QStringLiteral("批量扫描已取消（%1 个文件里已扫出 %2 条）")
                                 .arg(files)
                                 .arg(dets));
    else
        lblWarning_->setText(QStringLiteral("批量扫描完成：%1 个文件（%2 个有检出）/ 共 %3 条 → %4")
                                 .arg(files)
                                 .arg(withDet)
                                 .arg(dets)
                                 .arg(job->out));
    lblWarning_->setVisible(true);
    emit batchScanFinished(files, dets);
}

void ScopeWindow::pollScanProgress() {
    const auto job = scanJob_;
    if (!job) return;
    const int64_t row = job->row.load(std::memory_order_relaxed);
    const int64_t rows = job->rows.load(std::memory_order_relaxed);
    const double ms = job->elapsedMs.load(std::memory_order_relaxed);
    const int pct = rows > 0 ? int(std::clamp<int64_t>(100 * row / rows, 0, 100)) : 0;
    if (scanBar_) scanBar_->setValue(pct);
    if (lblScanState_)
        lblScanState_->setText(QStringLiteral("%1 %2 / %3 行（%4%）· %5 s")
                                   .arg(job->cancel.load() ? QStringLiteral("正在取消…")
                                                           : QStringLiteral("扫描整份文件："))
                                   .arg(row)
                                   .arg(rows)
                                   .arg(pct)
                                   .arg(ms / 1000.0, 0, 'f', 1));
    if (!job->done.load(std::memory_order_acquire)) return;

    if (scanPoll_) {
        scanPoll_->stop();
        scanPoll_->deleteLater();
        scanPoll_ = nullptr;
    }
    if (scanThread_.joinable()) scanThread_.join();
    if (scanBar_) scanBar_->setVisible(false);
    if (btnScanCancel_) btnScanCancel_->setVisible(false);
    if (lblScanState_) lblScanState_->setVisible(false);
    applyScanReport();
}

void ScopeWindow::applyScanReport() {
    const auto job = scanJob_;
    scanJob_.reset();
    if (!job) return;
    const ss::ScanReport& rep = job->report;

    // 扫到一半换了文件：这份结果属于上一个文件，直接丢掉（否则表会被旧数据"污染"）
    if (job->path != path_.toStdString()) {
        lblWarning_->setText(QStringLiteral("上一个文件的扫描结果已丢弃（文件已切换）"));
        return;
    }

    if (!rep.ok && !rep.cancelled) {
        lblWarning_->setText(QStringLiteral("扫描失败：%1").arg(QString::fromStdString(rep.error)));
        return;
    }
    scanItems_ = rep.items;
    scanView_ = !scanItems_.empty();
    refreshDetections();
    if (rep.cancelled)
        lblWarning_->setText(QStringLiteral("扫描已取消（扫了 %1 行，留下 %2 条）")
                                 .arg(rep.rows)
                                 .arg(scanItems_.size()));
    else
        lblWarning_->setText(QStringLiteral("全文件扫描完成：%1 条 / %2 行 / %3 s（点检测表可跳转）")
                                 .arg(scanItems_.size())
                                 .arg(rep.rows)
                                 .arg(rep.elapsedMs / 1000.0, 0, 'f', 1));
}

void ScopeWindow::onExportClip() {
    if (!src_) {
        lblWarning_->setText(QStringLiteral("没有打开文件"));
        return;
    }
    const QString base = QFileInfo(path_).completeBaseName().isEmpty()
                             ? QStringLiteral("clip")
                             : QStringLiteral("%1-clip-%2")
                                   .arg(QFileInfo(path_).completeBaseName(),
                                        QDateTime::currentDateTime().toString("hhmmss"));
    const QString out = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出片段"), base,
        QStringLiteral("SigMF 元数据 (*.sigmf-meta);;WAV（PCM16）(*.wav);;raw 切片 (*.raw *.bin)"));
    if (out.isEmpty()) return;
    QString err;
    const double secs = clipSeconds_ > 0 ? clipSeconds_ : 2.0;
    if (saveClip(out, secs, &err)) {
        if (out.endsWith(QStringLiteral(".wav"), Qt::CaseInsensitive))
            lblWarning_->setText(
                QStringLiteral("片段已导出（最近 %1 s，PCM16 %2 声道）→ %3")
                    .arg(secs)
                    .arg(fmt_.isComplex() ? QStringLiteral("双（I/Q，L=I R=Q）") : QStringLiteral("单"))
                    .arg(out));
        else
            lblWarning_->setText(QStringLiteral("片段已导出（最近 %1 s）→ %2").arg(secs).arg(out));
    } else {
        lblWarning_->setText(QStringLiteral("片段导出失败：%1").arg(err));
    }
}

// 片段导出：把播放头往前 N 秒那段原始字节原样抠出来，配一份 SigMF 元数据。
// 刻意不做采样率转换/重排（那是"导出成品"的活）：数据字节 = 原文件字节，
// 用别的工具打开时 datatype 一对就完全等价，不会被我们二次量化。
bool ScopeWindow::saveClip(const QString& metaPath, double seconds, QString* err) {
    if (!src_) {
        if (err) *err = QStringLiteral("没有打开文件");
        return false;
    }
    // planar / stride>1 的排布不是连续字节，按字节拷贝会错位，直接说清楚
    if (fmt_.stepBytes() != fmt_.sampleBytes()) {
        if (err) *err = QStringLiteral("该文件样本排布不连续（planar/多通道），暂不支持片段导出");
        return false;
    }
    const double fs = src_->sampleRateHz() > 0 ? src_->sampleRateHz() : fsHz_;
    if (!(fs > 0)) {
        if (err) *err = QStringLiteral("采样率未知，无法换算片段长度");
        return false;
    }
    const int64_t total = src_->sampleCount();
    const int64_t want = int64_t(std::llround(seconds * fs));
    const int64_t end = std::clamp<int64_t>(posSample_ > 0 ? posSample_ : std::min(total, want),
                                            0, total);
    const int64_t start = std::max<int64_t>(0, end - want);
    const int64_t count = end - start;
    if (count <= 0) {
        if (err) *err = QStringLiteral("可导出的样本为 0（文件还没开始读？）");
        return false;
    }

    // WAV 片段：要重编码（PCM16），所以走自己的分支，不再按字节拷。
    // 实信号单声道、复信号双声道 L=I/R=Q（SDR# / HDSDR 的 IQ WAV 约定）。
    if (metaPath.endsWith(QStringLiteral(".wav"), Qt::CaseInsensitive)) {
        ss::WavWriter w;
        std::string werr;
        const int channels = fmt_.isComplex() ? 2 : 1;
        if (!w.open(metaPath.toUtf8().toStdString(), channels, fs, fmt_.isComplex(), &werr)) {
            if (err) *err = QString::fromStdString(werr);
            return false;
        }
        std::ifstream in(src_->dataFilePath(), std::ios::binary);
        if (!in) {
            if (err) *err = QStringLiteral("打不开源文件");
            return false;
        }
        constexpr int64_t kFrames = 1 << 15;
        const int64_t bytesPerFrame = fmt_.sampleBytes();
        std::vector<uint8_t> raw(size_t(std::min(kFrames, count) * bytesPerFrame));
        std::vector<float> f(size_t(std::min(kFrames, count)) * size_t(channels));
        int64_t done = 0;
        bool ok = true;
        while (done < count) {
            const int64_t n = std::min(kFrames, count - done);
            const int64_t off = src_->byteOffsetOfSample(start + done);
            if (off < 0 || !in.seekg(std::streamoff(off))) {
                if (err) *err = QStringLiteral("定位样本偏移失败");
                ok = false;
                break;
            }
            const int64_t want = n * bytesPerFrame;
            in.read(reinterpret_cast<char*>(raw.data()), std::streamsize(want));
            const auto dr = ss::decodeToFloat(raw.data(),
                                              size_t(std::max<std::streamsize>(in.gcount(), 0)),
                                              fmt_, n, f.data(), f.size());
            if (dr.samples <= 0) {
                if (err) *err = QStringLiteral("读取源文件时提前结束");
                ok = false;
                break;
            }
            if (!w.append(f.data(), dr.samples, &werr)) {
                if (err) *err = QString::fromStdString(werr);
                ok = false;
                break;
            }
            done += dr.samples;
        }
        if (ok && !w.close(&werr)) {
            if (err) *err = QString::fromStdString(werr);
            ok = false;
        } else if (!ok) {
            w.close(nullptr);
        }
        return ok;
    }

    // 数据文件：.sigmf-meta → 同名 .sigmf-data；.raw → 就是它本身（再配一条 .json 边车）
    const bool rawSlice = metaPath.endsWith(QStringLiteral(".raw"), Qt::CaseInsensitive) ||
                          metaPath.endsWith(QStringLiteral(".bin"), Qt::CaseInsensitive);
    QString dataPath = metaPath;
    if (!rawSlice) {
        if (dataPath.endsWith(QStringLiteral(".sigmf-meta")))
            dataPath.chop(int(std::strlen(".sigmf-meta")));
        dataPath += QStringLiteral(".sigmf-data");
    }

    const int64_t byteStart = src_->byteOffsetOfSample(start);
    if (byteStart < 0) {
        if (err) *err = QStringLiteral("起始样本偏移无效");
        return false;
    }
    const int64_t bytes = count * fmt_.sampleBytes();
    std::ifstream in(src_->dataFilePath(), std::ios::binary);
    if (!in) {
        if (err) *err = QStringLiteral("打不开源文件");
        return false;
    }
    in.seekg(std::streamoff(byteStart));
    QFile out(dataPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (err) *err = out.errorString();
        return false;
    }
    constexpr int64_t kBlock = 1 << 20;
    std::vector<char> buf(size_t(std::min(kBlock, bytes)));
    int64_t left = bytes;
    bool ok = true;
    while (left > 0) {
        const int64_t n = std::min<int64_t>(left, kBlock);
        in.read(buf.data(), std::streamsize(n));
        const int64_t got = in.gcount();
        if (got <= 0) { ok = false; break; }
        out.write(buf.data(), got);
        left -= got;
    }
    out.close();
    if (!ok) {
        if (err) *err = QStringLiteral("读取源文件时提前结束");
        return false;
    }

    if (rawSlice) {
        // raw 切片：数据就是这堆字节，元数据放旁边的 .json 边车，下次打开直接认
        std::string serr;
        ss::SampleFormat f = fmt_;
        f.byteOffset = 0;   // 切片从样本 0 开始，源文件的偏移不该带过来
        f.channels = 1;
        f.channelIndex = 0;
        f.stride = 1;
        f.planar = false;
        const QString sidecarPath = dataPath + QStringLiteral(".json");
        if (!ss::writeRawSidecar(sidecarPath.toUtf8().toStdString(), f, fs, src_->centerHz(),
                                 "SpectraScope raw slice: last " +
                                     std::to_string(int(std::lround(seconds))) + " s",
                                 serr)) {
            if (err) *err = QString::fromStdString(serr);
            return false;
        }
        return true;
    }

    using nlohmann::json;
    json j;
    j["global"] = {
        {"core:datatype", std::string(ss::SampleFormat::typeToSigMf(fmt_.type))},
        {"core:sample_rate", fs},
        {"core:version", "1.0.0"},
        {"core:description",
         "SpectraScope clip: last " + std::to_string(int(std::lround(seconds))) + " s"},
        {"core:recorder", "SpectraScope"},
    };
    j["captures"] = json::array({{{"core:sample_start", 0}, {"core:frequency", src_->centerHz()}}});
    j["annotations"] = json::array();
    // 片段在源文件里的起点：拿来做"这个片段对应原文件哪一段"的追溯
    j["spectrascope:source"] = {{"sample_start", start}, {"samples", count}};

    QFile mf(metaPath);
    if (!mf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (err) *err = mf.errorString();
        return false;
    }
    const std::string s = j.dump(2);
    mf.write(s.data(), qint64(s.size()));
    mf.close();
    return true;
}

void ScopeWindow::onExportDetections() {
    if (detector_.items().empty()) {
        lblWarning_->setText(QStringLiteral("检测表为空，先让文件跑几秒再导出"));
        return;
    }
    QString base = path_.isEmpty() ? QStringLiteral("spectrascope")
                                   : QFileInfo(path_).completeBaseName();
    const QString name = QStringLiteral("%1-detections-%2.csv")
                             .arg(base, QDateTime::currentDateTime().toString("hhmmss"));
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出检测 CSV"), name,
                                                     QStringLiteral("CSV (*.csv)"));
    if (path.isEmpty()) return;
    QString err;
    const int n = saveDetectionsCsv(path, &err);
    lblWarning_->setText(n > 0 ? QStringLiteral("检测导出：%1 条 → %2").arg(n).arg(path)
                               : QStringLiteral("检测导出失败：%1").arg(err));
}

int ScopeWindow::saveDetectionsCsv(const QString& path, QString* err) {
    const auto& items = detector_.items();
    if (items.empty()) {
        if (err) *err = QStringLiteral("检测表为空");
        return 0;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (err) *err = f.errorString();
        return 0;
    }
    QTextStream ts(&f);
    ts.setEncoding(QStringConverter::Utf8);
    ts << "# SpectraScope detection export\n";
    ts << "# file=" << (path_.isEmpty() ? QStringLiteral("(none)") : path_) << "\n";
    ts << "# threshold_dbfs=" << QString::number(double(detector_.lastThresholdDb()), 'f', 2) << "\n";
    ts << "# above_noise_db=" << QString::number(spThreshold_ ? spThreshold_->value() : 0.0, 'f', 1)
       << "\n";
    ts << "# rows_per_second=" << rowsPerSec_ << "\n";
    ts << "peak_hz,bandwidth_hz,peak_dbfs,snr_db,first_s,last_s,frames,obw_hz,duty,drift_hz\n";
    // 数据行交给 core 的共用格式化，全文件扫描写出来的列序与这里完全一致
    std::ostringstream rows;
    ss::writeDetectionRows(rows, items, rowsPerSec_);
    ts << QString::fromStdString(rows.str());
    ts.flush();
    f.close();
    return int(items.size());
}

void ScopeWindow::refreshHealthCard(const ss::HealthSnapshot& s) {
    if (!lblHealthNote_ || !healthHist_) return;
    healthHist_->setSnapshot(s);
    if (s.samples <= 0) return;

    auto dbOf = [](double x) { return 20.0 * std::log10(std::max(1e-9, x)); };
    lblHealthPeak_->setText(QStringLiteral("%1 / %2 dBFS")
                                .arg(dbOf(s.peak), 0, 'f', 1)
                                .arg(dbOf(s.rms), 0, 'f', 1));
    lblHealthDc_->setText(s.complex ? QStringLiteral("%1 / %2")
                                          .arg(s.dcI, 0, 'f', 4)
                                          .arg(s.dcQ, 0, 'f', 4)
                                    : QStringLiteral("%1").arg(s.dcI, 0, 'f', 4));
    lblHealthClip_->setText(QStringLiteral("%1%").arg(s.clipFraction * 100.0, 0, 'f', 2));
    lblHealthIq_->setText(s.hasIqStats ? QStringLiteral("%1 dB").arg(s.iqImbalanceDb, 0, 'f', 2)
                                       : QStringLiteral("—（实信号）"));

    // 一句话结论：先说最该动手的那件事，都正常才说"正常"。
    // 颜色跟等级走——绿/黄/红三种，比在字里行间找"注意"快。
    const ss::HealthLevel lv = s.level();
    QString note;
    if (s.quietOrFlat)
        note = QStringLiteral("样本几乎全零：多半是样点类型猜错，或这段区间本身是空的");
    else if (s.clipping)
        note = QStringLiteral("削波 %1%：ADC 已贴顶，先降增益/衰减，否则频谱会糊成一片")
                   .arg(s.clipFraction * 100.0, 0, 'f', 2);
    else if (s.dcOffset)
        note = QStringLiteral("直流偏置偏大（I %1 / Q %2）：频谱中间那根尖刺是它，不是信号")
                   .arg(s.dcI, 0, 'f', 3)
                   .arg(s.complex ? s.dcQ : 0.0, 0, 'f', 3);
    else if (s.iqImbalance)
        note = QStringLiteral("IQ 不平衡 %1 dB：镜像抑制会变差，检查前端两路增益")
                   .arg(s.iqImbalanceDb, 0, 'f', 2);
    else
        note = QStringLiteral("正常：峰值离满刻度 %1 dB，未见削波/直流/不平衡")
                   .arg(dbOf(s.peak), 0, 'f', 1);
    lblHealthNote_->setText(note);
    if (lv == ss::HealthLevel::Bad)
        styleWidget(lblHealthNote_, QStringLiteral("color:%1;"), {&danger});
    else if (lv == ss::HealthLevel::Warn)
        styleWidget(lblHealthNote_, QStringLiteral("color:%1;"), {&warning});
    else
        styleWidget(lblHealthNote_, QStringLiteral("color:%1;"), {&success});
}

void ScopeWindow::refreshStats() {
    if (analyzer_) {
        lblPeak_->setText(fmtDb(analyzer_->framePeakDb()));
        lblNoise_->setText(fmtDb(analyzer_->noiseFloorDb()));
        // 两个口径并存，标签里写清楚：
        //   峰值 SNR = 峰值 bin − 噪声底（单 bin 峰均比，快但随 FFT 点数漂）
        //   信号 SNR = 带内积分（检出段总功率 / 同列数噪声功率，表里 SNR 列就是这个）
        const float snrPeak = analyzer_->framePeakDb() - analyzer_->noiseFloorDb();
        lblSnr_->setText(QStringLiteral("%1 dB（每 bin）").arg(snrPeak, 0, 'f', 1));
        float snrBest = -400.f;
        for (const ss::Detection& d : detector_.items()) snrBest = std::max(snrBest, d.snrDb);
        lblSnrInt_->setText(snrBest > -399.f ? QStringLiteral("%1 dB（带内）").arg(snrBest, 0, 'f', 1)
                                             : QStringLiteral("—"));
        lblPeakFreq_->setText((src_ || audio_) ? fmtHz(peakFrequencyHz()) : QStringLiteral("—"));

        // 3 dB 带宽：列数 × 每列带宽。整帧都在 3 dB 内（没有明显峰）时显示"—"，
        // 不拿满带宽冒充测量结果。
        const double colSpanHz = fsHz_ * (fmt_.isComplex() ? 1.0 : 0.5) /
                                 std::max(1, columns_);
        const double bwBins = double(analyzer_->bandwidth3dBBins());
        lblBw3_->setText(bwBins > 0.05 ? fmtHz(bwBins * colSpanHz) : QStringLiteral("—"));
        const double cnr = double(analyzer_->cnrDb());
        lblCnr_->setText(cnr > -399.0 ? QStringLiteral("%1 dB").arg(cnr, 0, 'f', 1)
                                      : QStringLiteral("—"));

        // OBW 99%：按列累计功率找最短 99% 区间，再乘列宽。只统计当前可见列——
        // 放大到某个信道时，读数必须跟着视野走，否则永远是整条带的数字。
        const int visLo = int(std::floor(range_.lo * columns_));
        const int visHi = int(std::ceil(range_.hi * columns_)) - 1;
        const double obw = analyzer_->obwBins(0.99, visLo, visHi);
        lblObw_->setText(obw > 0.0 ? fmtHz(obw * colSpanHz) : QStringLiteral("—"));

        // 信道功率：两个标记都落下来才算（M1→M2），只落了带宽度就用那条带子。
        // 标记存的是归一化 t，列号 = t*columns（列中心在 (c+0.5)/columns）。
        double chanDb = -400.0;
        QString chanHint;
        if (spectrum_) {
            const auto& mm = spectrum_->markers();
            if (mm.active(0) && mm.active(1)) {
                const double t0 = std::min(mm.at(0).t, mm.at(1).t);
                const double t1 = std::max(mm.at(0).t, mm.at(1).t);
                const int c0 = int(std::floor(t0 * columns_));
                const int c1 = int(std::ceil(t1 * columns_)) - 1;
                chanDb = analyzer_->channelPowerDb(c0, c1);
                chanHint = QStringLiteral("M1→M2");
            } else if (mm.active(0) && mm.hasWidth(0)) {
                const int c0 = int(std::floor(mm.bandLo(0) * columns_));
                const int c1 = int(std::ceil(mm.bandHi(0) * columns_)) - 1;
                chanDb = analyzer_->channelPowerDb(c0, c1);
                chanHint = QStringLiteral("M1 带内");
            }
        }
        lblChanPow_->setText(chanDb > -399.0
                                 ? QStringLiteral("%1 dBFS · %2").arg(chanDb, 0, 'f', 1).arg(chanHint)
                                 : QStringLiteral("—"));

        // 滚动统计：最近 60 帧（1 s）的峰值。占空比用"噪声底 + 检测阈值"，
        // 跟检测表同口径，看突发信号有多"常驻"。
        if (peakStats_.empty()) {
            for (QLabel* l : {lblStatMean_, lblStatSpread_})
                if (l) l->setText(QStringLiteral("—"));
        } else {
            lblStatMean_->setText(QStringLiteral("%1 · %2 … %3 dBFS")
                                      .arg(peakStats_.mean(), 0, 'f', 1)
                                      .arg(peakStats_.minDb(), 0, 'f', 1)
                                      .arg(peakStats_.maxDb(), 0, 'f', 1));
            const double thr = double(analyzer_->noiseFloorDb()) +
                               (spThreshold_ ? spThreshold_->value() : 8.0);
            lblStatSpread_->setText(QStringLiteral("%1 dB · %2%")
                                        .arg(peakStats_.spreadDb(), 0, 'f', 1)
                                        .arg(100.0 * peakStats_.percentAbove(thr), 0, 'f', 0));
        }
        if (lblStatTitle_) {
            const int n = peakStats_.count();
            lblStatTitle_->setText(n >= peakStats_.window()
                                       ? QStringLiteral("统计（最近 %1 帧滚动）").arg(n)
                                       : QStringLiteral("统计（最近 %1 帧，还在攒）").arg(n));
        }
    }
    if (wf_ && wf_->ready()) {
        const int lvl = wf_->chosenLevel();
        lblLevel_->setText(QStringLiteral("L%1 / %2 行一块").arg(lvl).arg(1 << lvl));
        const double rpp = double(wf_->visibleRows()) /
                           std::max(1.0, double(wf_->widget()->height() * wf_->widget()->devicePixelRatio()));
        lblRowsPerPx_->setText(QStringLiteral("%1 行 / 像素").arg(rpp, 0, 'f', 1));
        lblTexMem_->setText(fmtBytes(wf_->textureBytes()));
        lblGl_->setText(wf_->glInfo());
    }

    syncProgressUi();   // 位置/时长每拍都对一次，暂停时也走这里（不靠 tick 计数）

    stRate_->setText(fsHz_ > 0 ? fmtHz(fsHz_) : QStringLiteral("—"));
    stFft_->setText(QStringLiteral("%1").arg(fftN_));
    stRbw_->setText(fmtHz(resolutionBandwidthHz()));
    const int frames = wf_ ? wf_->takeSwappedFrames() : 0;
    // 瀑布被藏起来时不再有渲染帧可数，但数据仍在推进——退回数"这 250 ms 出了几行"，
    // 否则状态栏会显示 0 fps，看着像卡死了。两者都按同一口径（次/秒）平滑。
    const int rowsForFps = rowsSinceFps_;
    rowsSinceFps_ = 0;
    const int basis = std::max(frames, rowsForFps);
    fpsSmooth_ = fpsSmooth_ * 0.6 + (double(basis) / 0.25) * 0.4;
    // DSP 在自己那条线程上跑，UI 偶尔追不上时会丢最旧的行（latest-wins）。丢了就说，
    // 别让"画面少了半秒"变成一个无人知晓的静默行为（文档 4.4 背压策略）。
    QString fpsText = QStringLiteral("%1 fps").arg(fpsSmooth_, 0, 'f', 0);
    if (dsp_ && dsp_->droppedRows() > 0)
        fpsText += QStringLiteral(" ·丢 %1 行").arg(qulonglong(dsp_->droppedRows()));
    stFps_->setText(fpsText);
    if (wf_) {
        const double span = wf_->historySecondsShown();
        stSpan_->setText(span > 0 ? fmtDuration(span) : QStringLiteral("—"));
        axis_->setSpan(span);
    }
    updateViewMode();
    if (src_) {
        const double frac = double(posSample_) / std::max<int64_t>(1, src_->sampleCount());
        const double t = double(posSample_) / fsHz_;
        stPos_->setText(QStringLiteral("%1 / %2  (%3%)")
                            .arg(fmtDuration(t), fmtDuration(double(src_->sampleCount()) / fsHz_))
                            .arg(frac * 100, 0, 'f', 1));
    } else if (audio_) {
        // 声卡没有"总长"，读数是「从打开到现在采了多久」加丢了多少
        const double t = double(posSample_) / std::max(1.0, fsHz_);
        stPos_->setText(QStringLiteral("实时 %1 / 已采 %2")
                            .arg(fmtDuration(t),
                                 fmtDuration(double(audio_->sampleCount()) / std::max(1.0, fsHz_))));
        // 断连提示：采集端 2 s 没长过就说明它停了（waveIn 不会为"拔掉"发事件）
        const int64_t n = audio_->sampleCount();
        if (n != audioLastCount_) {
            audioLastCount_ = n;
            audioStallTicks_ = 0;
            if (lblWarning_ && lblWarning_->isVisible() && !openWarning_.isEmpty())
                lblWarning_->setText(openWarning_);
        } else if (++audioStallTicks_ == 8) {
            if (lblWarning_) {
                lblWarning_->setText(QStringLiteral("声卡 2 s 没有新数据：设备可能被占用、拔掉或休眠"));
                lblWarning_->setVisible(true);
            }
        }
    }
}

double ScopeWindow::resolutionBandwidthHz() const {
    if (!(fsEff_ > 0) || fftN_ <= 0) return 0.0;
    return fsEff_ / double(fftN_);
}

double ScopeWindow::peakFrequencyHz() const {
    if (!analyzer_) return 0.0;
    if (!src_ && !audio_) return 0.0;
    const int col = analyzer_->peakColumn();
    const double binHz = resolutionBandwidthHz();
    double offset;
    if (fmt_.isComplex()) {
        // 列 c 覆盖 [c*per - N/2, ...)，取列中心
        const int per = analyzer_->binsPerColumn();
        offset = (double(col) * per + per * 0.5 - fftN_ * 0.5) * binHz;
    } else {
        // 单边谱每列是 realBinsPerColumn() 个 bin（不是复信号那套 per*2 的老写法）
        const int per = analyzer_->realBinsPerColumn();
        offset = (double(col) * per + per * 0.5) * binHz;
    }
    // 声卡是基带输入：中心频率就是 0，峰频落在 0 … fs/2
    return (src_ ? src_->centerHz() : 0.0) + offset;
}

void ScopeWindow::onOpenDialog() {
    const QString start = path_.isEmpty() ? QString() : QFileInfo(path_).absolutePath();
    const QString f = QFileDialog::getOpenFileName(
        this, QStringLiteral("打开信号文件"), start,
        QStringLiteral("信号文件 (*.sigmf-meta *.sigmf-data *.wav *.bin *.ci16 *.cf32);;所有文件 (*)"));
    if (f.isEmpty()) return;
    QString err;
    if (!openFile(f, &err))
        lblWarning_->setText(QStringLiteral("打开失败：%1").arg(err));
    else
        rememberRecentFile(f);
}

// 频谱 CSV（文档 2.8）：只导出"当前看得见的那段频率"，而不是全带宽 2048 列。
// 头部的 # 行是元数据——脱离窗口后别人拿到这张表还得知道中心频率、跨度、RBW 才用得上。
// 拆成 save 与对话框两层：`--export-csv` 要能在没有交互的情况下走同一条路径。
int ScopeWindow::saveSpectrumCsv(const QString& f, QString* err) {
    if (!spectrum_) {
        if (err) *err = QStringLiteral("没有频谱视图");
        return 0;
    }
    const auto& db = spectrum_->currentFrame();
    if (db.empty()) {
        if (err) *err = QStringLiteral("还没有频谱数据");
        return 0;
    }

    QFile out(f);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (err) *err = out.errorString();
        return 0;
    }
    QTextStream ts(&out);
    ts.setEncoding(QStringConverter::Utf8);

    const SpectrumView::Params& p = spectrum_->params();
    const ss::ViewRange r = spectrum_->viewRange();
    const ss::FreqAxis ax{p.centerHz, p.sampleRateHz, p.complexInput};
    const double rbw = p.sampleRateHz / std::max(1, p.fftBins);
    const int n = int(db.size());

    ts << "# SpectraScope spectrum export\n";
    ts << "# file=" << (path_.isEmpty() ? QStringLiteral("-") : path_) << "\n";
    ts << "# center_hz=" << QString::number(p.centerHz, 'f', 3) << "\n";
    ts << "# sample_rate_hz=" << QString::number(p.sampleRateHz, 'f', 3) << "\n";
    ts << "# wf_span_hz=" << QString::number(r.span() * ax.spanHz(), 'f', 3) << "\n";
    ts << "# rbw_hz=" << QString::number(rbw, 'f', 3) << "\n";
    ts << "# columns=" << n << "\n";
    ts << "# unit=dbfs\n";

    // 标记：有了标记才写这两行，没标记就不留空行占位
    const auto& mm = spectrum_->markers();
    for (int i = 0; i < ss::MarkerModel::kCount; ++i) {
        if (!mm.active(i)) continue;
        const double hz = ax.frequencyOfT(mm.at(i).t);
        ts << "# marker_M" << (i + 1) << "_hz=" << QString::number(hz, 'f', 3) << "\n";
        if (mm.hasWidth(i)) {
            const double bw = std::abs(ax.offsetOfT(mm.bandHi(i)) - ax.offsetOfT(mm.bandLo(i)));
            ts << "# marker_M" << (i + 1) << "_band_hz=" << QString::number(bw, 'f', 3) << "\n";
        }
    }

    ts << "frequency_hz,dbfs\n";
    // 只导出可见区间里那些列的列中心频率：跨度外的东西用户看不见，导出去反而是噪声
    const int c0 = std::clamp(int(r.lo * n), 0, n - 1);
    const int c1 = std::clamp(int(std::ceil(r.hi * n)), c0 + 1, n);
    for (int c = c0; c < c1; ++c) {
        const double hz = ax.frequencyOfT((double(c) + 0.5) / n);
        ts << QString::number(hz, 'f', 3) << ',' << QString::number(db[size_t(c)], 'f', 2)
           << "\n";
    }
    out.close();
    return c1 - c0;
}

void ScopeWindow::onExportCsv() {
    if (!spectrum_) return;
    const QString def = QFileInfo(path_).completeBaseName().isEmpty()
                            ? QStringLiteral("spectrum.csv")
                            : QStringLiteral("%1-%2.csv")
                                  .arg(QFileInfo(path_).completeBaseName(),
                                       QDateTime::currentDateTime().toString("hhmmss"));
    const QString f = QFileDialog::getSaveFileName(this, QStringLiteral("导出频谱 CSV"), def,
                                                   QStringLiteral("CSV (*.csv)"));
    if (f.isEmpty()) return;
    QString err;
    const int rows = saveSpectrumCsv(f, &err);
    if (rows <= 0)
        lblWarning_->setText(QStringLiteral("导出失败：%1").arg(err));
    else
        lblWarning_->setText(QStringLiteral("已导出 %1 行：%2").arg(rows).arg(QFileInfo(f).fileName()));
}

void ScopeWindow::onSnapshot() {
    if (!wf_ || !wf_->ready()) return;
    const QString def = QFileInfo(path_).completeBaseName().isEmpty()
                            ? QStringLiteral("spectrascope.png")
                            : QStringLiteral("%1-%2.png")
                                  .arg(QFileInfo(path_).completeBaseName(),
                                       QDateTime::currentDateTime().toString("hhmmss"));
    const QString f = QFileDialog::getSaveFileName(this, QStringLiteral("导出瀑布截图"), def,
                                                   QStringLiteral("PNG (*.png)"));
    if (f.isEmpty()) return;
    QString err;
    if (!wf_->saveSnapshot(f, &err))
        lblWarning_->setText(QStringLiteral("截图失败：%1").arg(err));
}

// 诊断入口：跑 N 毫秒后把"到底谁停了"打出来。现象（画面不动、按钮变播放）与
// 原因（worker 停了 / UI tick 停了 / 到了文件尾）在界面上看起来是一样的，所以留一个口子。
void ScopeWindow::dumpStateAfter(int ms) {
    QTimer::singleShot(ms, this, [this] {
        std::printf(
            "state: playing=%d atEnd=%d tickActive=%d rows=%lld pos=%lld emitted=%lld "
            "pending=%d dropped=%llu rate=%.1f fft=%d decim=%d\n",
            int(playing_), int(dsp_ && dsp_->atEnd()), int(tick_ && tick_->isActive()),
            (long long)(dsp_ ? dsp_->rowsProduced() : -1), (long long)posSample_,
            (long long)rowsEmitted_, dsp_ ? dsp_->pendingRows() : -1,
            (unsigned long long)(dsp_ ? dsp_->droppedRows() : 0),
            dsp_ ? dsp_->measuredRate() : 0.0, int(fftN_), int(decim_));
        std::printf("state2: wfHist=%d wfTrim=%d clearRow=%lld headRow=%lld detRows=%d\n",
                    waterfallHistorySeconds(), int(waterfallTrim()), (long long)waterfallClearRow(),
                    (long long)(wf_ ? wf_->headRow() : -1), detTable_ ? detTable_->rowCount() : -1);
        std::fflush(stdout);
        QCoreApplication::exit(0);
    });
}

// ---------------------------------------------------------------- 自检
void ScopeWindow::runSelftest(double seconds, const QString& shotPath) {
    selftest_ = true;
    selftestSeconds_ = seconds;
    selftestShot_ = shotPath;
    // 线程化后"出了几行"有两个口径：worker 产出（DSP 吞吐）与 UI 上屏（显示吞吐）。
    // 自检要测的是 DSP 节奏，所以数 worker 的产出，并且用一支独立的秒表——分母
    // 若还借用 UI tick 的累计时间，两者起点差半拍就能把 60 算成 63（clip_reopen 抓到过）。
    selftestRows_ = dsp_ ? dsp_->rowsProduced() : rowsEmitted_;
    selftestTicks_ = ticks_;
    selftestClock_.start();
    selftestPacedMs_ = pacedMs_;
    // 自检测的是 DSP 行速率，不是播放器语义：截取片段往往只有一两百毫秒，
    // 播完就停会把 60 行/s 摊成个位数（clip_reopen 抓到过 9.8）。所以自检期间
    // 强制连播，结束后再按用户勾选恢复。
    if (dsp_) dsp_->setLoop(true);
    play();

    // 线程化取证：在自检中段把 UI 线程堵住几百毫秒。旧实现（FFT 在 UI 线程）这一段
    // 会整块掉行；现在行由 DSP 线程按自己的时钟产出，只是上屏晚了一点。
    if (stallMs_ > 0) {
        QTimer::singleShot(int(seconds * 1000 * 0.4), this, [this] {
            QThread::msleep(unsigned(stallMs_));
            std::printf("UI 停顿                  : %d ms（期间行仍由 DSP 线程产出）\n", stallMs_);
        });
    }

    QTimer::singleShot(int(seconds * 1000), this, [this] {
        QString err;
        bool shotOk = true;
        if (!selftestShot_.isEmpty()) shotOk = wf_->saveSnapshot(selftestShot_, &err);

        const int64_t produced = dsp_ ? dsp_->rowsProduced() : rowsEmitted_;
        const int64_t rows = produced - selftestRows_;
        const double elapsed = std::max(1e-3, double(selftestClock_.elapsed()) / 1000.0);
        const double actualRate = double(rows) / elapsed;
        const double tickRate = double(ticks_ - selftestTicks_) / elapsed;
        const bool rowsOk = std::abs(actualRate - double(rowsPerSec_) * speed_) < 3.0;
        const bool hasContent = rows > 0 && wf_->headRow() > 0;
        const bool glOk = wf_->ready();

        std::printf("\n-- 自检 --\n");
        std::printf("文件                    : %s\n", qPrintable(path_));
        std::printf("GL                      : %s\n", qPrintable(wf_->glInfo()));
        std::printf("行速率                  : %.1f 行/s（目标 %d × %.2f = %.1f，定时器 %.1f 拍/s）\n",
                    actualRate, rowsPerSec_, speed_, double(rowsPerSec_) * speed_, tickRate);
        std::printf("计时                    : %.0f ms，欠账 %.2f 行（DSP 线程自驱）\n",
                    elapsed * 1000, dsp_ ? dsp_->behindRows() : 0.0);
        if (dsp_) {
            std::printf("DSP 线程                : 单行 %.2f ms，实测 %.1f 行/s，丢行 %llu\n",
                        dsp_->avgRowCostMs(), dsp_->measuredRate(),
                        (unsigned long long)dsp_->droppedRows());
        }
        std::printf("写入行数                : %lld（headRow=%lld）\n", (long long)rows,
                    (long long)wf_->headRow());
        std::printf("瀑布选层                : L%d，可见跨度 %.1f s\n", wf_->chosenLevel(),
                    wf_->historySecondsShown());
        std::printf("自动量程                : %.1f … %.1f dB，噪声底 %.1f dB\n", analyzer_->dbMin(),
                    analyzer_->dbMax(), analyzer_->noiseFloorDb());
        std::printf("峰值                    : %.1f dBFS @ %s\n", analyzer_->framePeakDb(),
                    qPrintable(fmtHz(peakFrequencyHz())));
        {
            const double colHz = fsEff_ * (fmt_.isComplex() ? 1.0 : 0.5) / std::max(1, columns_);
            std::printf("OBW 99%%                 : %.1f kHz（列宽 %.1f Hz）\n",
                        analyzer_->obwBins() * colHz / 1e3, colHz);
        }
        if (!selftestShot_.isEmpty())
            std::printf("截图                    : %s（%s）\n", qPrintable(selftestShot_),
                        shotOk ? "OK" : qPrintable(err));
        if (spectrum_) {
            double pms = 0;
            int pn = 0;
            spectrum_->takePaintStats(&pms, &pn);
            std::printf("频谱重绘                : %d 帧，共 %.1f ms（平均 %.2f ms/帧）\n", pn, pms,
                        pn > 0 ? pms / pn : 0.0);
        }

        const bool pass = glOk && hasContent && rowsOk && shotOk;
        std::printf("判定                    : %s\n", pass ? "PASS" : "FAIL");
        std::fflush(stdout);
        if (dsp_) dsp_->setLoop(loop_);   // 还原用户设置（自检期间被临时打开）
        emit selftestFinished(pass ? 0 : 4);
    });
}
