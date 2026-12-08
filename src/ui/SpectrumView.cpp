#include "ui/SpectrumView.hpp"

#include <QFontDatabase>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

#include "ui/Theme.hpp"

using namespace ss::theme;

namespace {

QString monoFamily() {
    static const QString fam = [] {
        const QStringList cand = {"Cascadia Mono", "Consolas", "JetBrains Mono"};
        const QStringList have = QFontDatabase::families();
        for (const auto& c : cand)
            if (have.contains(c)) return c;
        return QStringLiteral("monospace");
    }();
    return fam;
}

QString fmtHzShort(double hz, int decimals = 3) {
    if (!(hz > 0)) return QStringLiteral("—");
    if (hz >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', decimals);
    if (hz >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', decimals);
    if (hz >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', decimals);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 0);
}

// 记录一次重绘花了多少纳秒，构造时起表、析构时落账，早退路径也能覆盖到
struct PaintTimer {
    QElapsedTimer t;
    qint64* acc;
    int* cnt;
    PaintTimer(qint64* a, int* c) : acc(a), cnt(c) { t.start(); }
    ~PaintTimer() {
        *acc += t.nsecsElapsed();
        ++*cnt;
    }
};

}  // namespace

SpectrumView::SpectrumView(QWidget* parent) : QWidget(parent) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);   // Esc 取消拖动要能收到按键
    setMinimumHeight(160);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setAutoFillBackground(false);
    traces_.reset(params_.columns);
    latest_.assign(size_t(params_.columns), -300.f);
}

void SpectrumView::setParams(const Params& p) {
    const bool columnsChanged = p.columns != params_.columns;
    params_ = p;
    if (columnsChanged) {
        latest_.assign(size_t(std::max(1, params_.columns)), -300.f);
        traces_.reset(params_.columns);
        hasFrame_ = false;
    }
    update();
}

void SpectrumView::setFrame(const float* db, float dbMin, float dbMax, float noiseDb) {
    if (!db) return;
    if (int(latest_.size()) != params_.columns)
        latest_.assign(size_t(std::max(1, params_.columns)), -300.f);
    std::copy(db, db + params_.columns, latest_.begin());
    traces_.update(db, params_.columns);
    dbMin_ = dbMin;
    dbMax_ = dbMax;
    noiseDb_ = noiseDb;
    hasFrame_ = true;
    update();
}

void SpectrumView::clearTraces() {
    traces_.clear();
    update();
}

void SpectrumView::setTraceVisible(bool live, bool maxHold, bool minHold, bool avg) {
    showLive_ = live;
    showMax_ = maxHold;
    showMin_ = minHold;
    showAvg_ = avg;
    update();
}

void SpectrumView::setShowNoiseFloor(bool on) {
    showNoise_ = on;
    update();
}

// 取走并清零重绘统计；ms 拿到总毫秒，n 拿到帧数
void SpectrumView::takePaintStats(double* ms, int* n) {
    if (ms) *ms = double(paintNs_) / 1e6;
    if (n) *n = paintCount_;
    paintNs_ = 0;
    paintCount_ = 0;
}

// ---------------------------------------------------------------- 频率映射
// 复信号：列覆盖 -fs/2…+fs/2（DC 在正中）；实信号：0…fs/2（单边谱）。
double SpectrumView::frequencyLow() const {
    if (!(params_.sampleRateHz > 0)) return 0.0;
    return params_.centerHz + (params_.complexInput ? -0.5 * params_.sampleRateHz : 0.0);
}

double SpectrumView::frequencyHigh() const {
    if (!(params_.sampleRateHz > 0)) return 0.0;
    return params_.centerHz + 0.5 * params_.sampleRateHz;
}

double SpectrumView::frequencyOfColumn(double col) const {
    const double n = double(std::max(1, params_.columns));
    const double t = std::clamp(col / n, 0.0, 1.0);
    return params_.centerHz + offsetOfT(t);
}

// 相对中心频率的偏移。复信号整带宽 = fs（DC 在中间），实信号单边谱 = fs/2。
// 公式本体在 core/FreqAxis.hpp，这里只是把它接到本视图的参数上（全项目唯一口径）。
double SpectrumView::offsetOfT(double t) const {
    ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    return ax.offsetOfT(t);
}

double SpectrumView::visibleSpanHz() const {
    if (!(params_.sampleRateHz > 0)) return 0.0;
    return range_.span() * params_.sampleRateHz * (params_.complexInput ? 1.0 : 0.5);
}

void SpectrumView::setLinkedCursor(double t, bool active) {
    if (linkedActive_ == active && (!active || std::abs(linkedT_ - t) < 1e-12)) return;
    linkedActive_ = active;
    linkedT_ = t;
    update();
}

void SpectrumView::setViewRange(const ss::ViewRange& r) {
    if (r == range_) return;
    range_ = r;
    update();
}

// ---------------------------------------------------------------- 检索线
// 手势都是让"屏幕上的那个点"保持不动：先把 x 换成归一化列位置，再交给纯数学。
// 只允许 16 bin 下限，否则会放大到"一个 bin 铺满屏幕"这种假精度。
double SpectrumView::colTAtX(const QRectF& plot, double x) const {
    const double w = std::max<qreal>(1, plot.width());
    const double u = std::clamp((x - plot.left()) / w, 0.0, 1.0);
    return range_.lo + u * range_.span();
}

double SpectrumView::xOfColT(const QRectF& plot, double colT) const {
    const double s = std::max(1e-12, range_.span());
    return plot.left() + (colT - range_.lo) / s * plot.width();
}

// ---------------------------------------------------------------- 几何
QRectF SpectrumView::plotRect() const {
    const qreal left = kPlotInsetLeft;
    const qreal right = kPlotInsetRight;
    const qreal top = 22;     // 顶部留给 dBFS 单位
    const qreal bottom = 44;  // 底部两行：刻度一行、中心频率/单位一行
    return QRectF(left, top, std::max<qreal>(10, width() - left - right),
                  std::max<qreal>(10, height() - top - bottom));
}

double SpectrumView::yOfDb(const QRectF& plot, double db) const {
    const double span = std::max(1e-3, double(dbMax_) - double(dbMin_));
    const double t = std::clamp((db - dbMin_) / span, 0.0, 1.0);
    return plot.bottom() - t * plot.height();
}

QPolygonF SpectrumView::buildPolyline(const QRectF& plot, const std::vector<float>& db,
                                     int buckets) const {
    QPolygonF poly;
    if (db.empty()) return poly;
    const int n = int(db.size());
    const int px = buckets > 0 ? std::min(buckets, int(plot.width()))
                               : std::max(1, int(plot.width()));
    // 横轴一律是"当前可见区间"：把 [range_.lo, range_.hi] 切成 px 个桶，
    // 每桶在该区间内取最大。缩到比列还细时多桶会落回同一列（阶梯），这正是不做
    // 插值的意思：放大不该凭空变出细节，也不该把窄带尖峰连同噪声一起抹平。
    const double lo = range_.lo;
    const double s = std::max(1e-12, range_.span());
    poly.reserve(px + 2);
    for (int x = 0; x < px; ++x) {
        const double t0 = lo + s * double(x) / px;
        const double t1 = lo + s * double(x + 1) / px;
        int a = int(t0 * n);
        int b = int(t1 * n);
        a = std::clamp(a, 0, n - 1);
        b = std::clamp(std::max(b, a + 1), a + 1, n);
        float m = db[size_t(a)];
        for (int i = a + 1; i < b; ++i) m = std::max(m, db[size_t(i)]);
        poly.append(QPointF(plot.left() + (double(x) + 0.5) * plot.width() / px,
                            yOfDb(plot, m)));
    }
    return poly;
}

// ---------------------------------------------------------------- 绘制
void SpectrumView::paintEvent(QPaintEvent*) {
    PaintTimer guard(&paintNs_, &paintCount_);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.fillRect(rect(), plotBg());

    const QRectF plot = plotRect();
    if (plot.width() < 20 || plot.height() < 20) return;

    drawGrid(p, plot);
    if (!hasFrame_) {
        drawEmpty(p);
        return;
    }

    if (showMin_ && traces_.started())
        drawTrace(p, plot, traces_.minDb(), traceMin(), 1.0, Qt::SolidLine);
    if (showMax_ && traces_.started())
        drawTrace(p, plot, traces_.maxDb(), traceMax(), 1.0, Qt::SolidLine);
    if (showAvg_ && traces_.started())
        drawTrace(p, plot, traces_.avgDb(), traceAvg(), 1.0, Qt::DashLine);
    if (showLive_) {
        drawFill(p, plot);
        drawTrace(p, plot, latest_, accent(), 1.0, Qt::SolidLine);
    }
    if (showNoise_) drawNoiseFloor(p, plot);
    drawDetections(p, plot);
    drawBandHighlight(p, plot);
    drawHistoryFrame(p, plot);
    drawMeasureBand(p, plot);

    drawAxes(p, plot);
    drawMarkers(p, plot);
    drawPeakCard(p, plot);
    drawLinkedCursor(p, plot);
    drawCursor(p, plot);
}

// 某列位置的功率：取最近的一列。不做插值——放大看时相邻列差 10 dB 是常事，
// 插值出来的读数会让人以为"那里就有个 −50 dB 的信号"。
double SpectrumView::dbAtT(double t) const {
    if (latest_.empty()) return -400.0;
    const int n = int(latest_.size());
    const int col = std::clamp(int(t * n), 0, n - 1);
    return double(latest_[size_t(col)]);
}

void SpectrumView::clearMarkers() {
    markers_.clearAll();
    emit markersChanged();
    update();
}

void SpectrumView::setMarker(int slot, double t) {
    if (slot < 0 || slot >= ss::MarkerModel::kCount) return;
    markers_.set(slot, t);
    emit markersChanged();
    update();
}

double SpectrumView::markerT(int slot) const {
    if (slot < 0 || slot >= ss::MarkerModel::kCount) return -1.0;
    return markers_.active(slot) ? markers_.at(slot).t : -1.0;
}

void SpectrumView::setMarkerWidth(int slot, double width) {
    if (slot < 0 || slot >= ss::MarkerModel::kCount) return;
    markers_.setWidth(slot, width);
    emit markersChanged();
    update();
}

// 历史帧：瀑布上挑中某一行时画它的谱。用暖灰虚线，和"当前"（青色实线）区分；
// 噪声底也一并画出来，否则没法判断那帧是不是本来就安静。
// ---------------------------------------------------------------- 频段色块与测量
// 检测表点选：把该信号的占用带宽画成一个半透明色块。只标记、不缩放——单击是"它在这儿"，
// 双击才是"拉近看"（两个手势分开，避免点一下就丢掉当前视野）。
void SpectrumView::setBandHighlight(double fLoHz, double fHiHz, const QString& label) {
    if (fHiHz < fLoHz) std::swap(fLoHz, fHiHz);
    bandOn_ = true;
    bandLo_ = fLoHz;
    bandHi_ = fHiHz;
    bandLabel_ = label;
    update();
}

void SpectrumView::clearBandHighlight() {
    if (!bandOn_) return;
    bandOn_ = false;
    update();
}

void SpectrumView::drawBandHighlight(QPainter& p, const QRectF& plot) {
    if (!bandOn_ || !hasFrame_) return;
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    if (!ax.valid()) return;
    double t0 = ax.tOfFrequency(bandLo_);
    double t1 = ax.tOfFrequency(bandHi_);
    if (t1 < t0) std::swap(t0, t1);
    t0 = std::clamp(t0, 0.0, 1.0);
    t1 = std::clamp(t1, 0.0, 1.0);
    if (t1 < range_.lo || t0 > range_.hi) return;   // 完全在视野外：不画假块

    const double c0 = std::clamp(t0, range_.lo, range_.hi);
    const double c1 = std::clamp(t1, range_.lo, range_.hi);
    const double x0 = xOfColT(plot, c0);
    const double x1 = xOfColT(plot, c1);
    const QRectF band(x0, plot.top(), std::max<qreal>(4.0, x1 - x0), plot.height());

    QColor fill(255, 176, 60);         // 琥珀色：与检测括线同一支暖色，"这是检测给的"
    fill.setAlphaF(0.26f);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRect(band);

    // 左右边界用实线描出来：窄带信号只有十几像素宽，光靠淡填充在噪声底上看不出来
    QColor edge(255, 186, 84);
    edge.setAlphaF(0.95f);
    p.setPen(QPen(edge, 2));
    p.drawLine(QPointF(x0, plot.top()), QPointF(x0, plot.bottom()));
    p.drawLine(QPointF(x1, plot.top()), QPointF(x1, plot.bottom()));
    p.setPen(QPen(edge, 1));
    p.drawLine(QPointF(x0, plot.top()), QPointF(x1, plot.top()));

    if (bandLabel_.isEmpty()) return;
    p.setFont(QFont(monoFamily(), 8));
    const QFontMetrics fm(p.font());
    const int tw = fm.horizontalAdvance(bandLabel_) + 12;
    // 标签贴在色块正上方居中；块太窄就贴右侧展开（否则字会盖住自己标的东西）
    double bx = (x0 + x1) * 0.5 - tw / 2.0;
    if (x1 - x0 < tw) bx = x1 + 4;
    if (bx + tw > plot.right() - 2) bx = std::min<double>(x0 - tw - 4, plot.right() - 2 - tw);
    bx = std::max<double>(bx, plot.left() + 2);
    const QRectF card(bx, plot.top() + 3, tw, 16);
    p.setPen(Qt::NoPen);
    p.setBrush(overlay(235));
    p.drawRoundedRect(card, 4, 4);
    p.setPen(textPrimary());
    p.drawText(card, Qt::AlignCenter, bandLabel_);
}

double SpectrumView::measureLoHz() const {
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    return ax.frequencyOfT(std::min(measureLo_, measureHi_));
}

void SpectrumView::setMeasureBand(double fLoHz, double fHiHz) {
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    if (!ax.valid()) return;
    measureLo_ = std::clamp(ax.tOfFrequency(fLoHz), 0.0, 1.0);
    measureHi_ = std::clamp(ax.tOfFrequency(fHiHz), 0.0, 1.0);
    measureOn_ = true;
    emit measureBandChanged(measureLoHz(), measureHiHz(), true);
    update();
}

void SpectrumView::clearMeasureBand() {
    if (!measureOn_) return;
    measureOn_ = false;
    emit measureBandChanged(0.0, 0.0, false);
    update();
}

double SpectrumView::measureHiHz() const {
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    return ax.frequencyOfT(std::max(measureLo_, measureHi_));
}

// 测量区间：青色半透明块 + 顶部一张读数卡（带宽 / 峰值 / 均值 / 相对噪声底）。
// 统计直接在当前帧上算，不再绕回窗口——省一次跨对象调用，也不会和屏幕上的迹线不一致。
void SpectrumView::drawMeasureBand(QPainter& p, const QRectF& plot) {
    if (!measureOn_ || !hasFrame_) return;
    double t0 = std::min(measureLo_, measureHi_);
    double t1 = std::max(measureLo_, measureHi_);
    t0 = std::clamp(t0, range_.lo, range_.hi);
    t1 = std::clamp(t1, range_.lo, range_.hi);
    const double x0 = xOfColT(plot, t0);
    const double x1 = xOfColT(plot, t1);
    if (x1 - x0 < 2.0) return;

    QColor fill(accent());
    fill.setAlphaF(0.14f);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRect(QRectF(x0, plot.top(), x1 - x0, plot.height()));
    p.setPen(QPen(accent(), 1));
    p.drawLine(QPointF(x0, plot.top()), QPointF(x0, plot.bottom()));
    p.drawLine(QPointF(x1, plot.top()), QPointF(x1, plot.bottom()));

    // 区间统计：列下标按中心频率映射，不插值
    const int n = int(latest_.size());
    int c0 = int(std::floor(t0 * n)), c1 = int(std::ceil(t1 * n));
    c0 = std::clamp(c0, 0, n - 1);
    c1 = std::clamp(c1, c0, n - 1);
    double peak = -400.0, sum = 0.0;
    int cnt = 0;
    for (int c = c0; c <= c1; ++c) {
        const double v = double(latest_[size_t(c)]);
        peak = std::max(peak, v);
        sum += v;
        ++cnt;
    }
    const double mean = cnt > 0 ? sum / cnt : 0.0;
    // 起止频率用测量区间本身（精确值），不用列边界：列对齐会差出几十 kHz
    const double fl = measureLoHz(), fh = measureHiHz();

    p.setFont(QFont(monoFamily(), 8));
    const QString l1 = QStringLiteral("带宽 %1").arg(fmtHzShort(fh - fl, 3));
    const QString l2 = QStringLiteral("%1 … %2").arg(fmtHzShort(fl, 6), fmtHzShort(fh, 6));
    const QString l3 = QStringLiteral("峰 %1 / 均 %2 dBFS").arg(peak, 0, 'f', 1).arg(mean, 0, 'f', 1);
    const QString l4 = QStringLiteral("峰−噪声底 %1 dB").arg(peak - double(noiseDb_), 0, 'f', 1);
    const QFontMetrics fm(p.font());
    const int w = std::max(std::max(fm.horizontalAdvance(l1), fm.horizontalAdvance(l2)),
                           std::max(fm.horizontalAdvance(l3), fm.horizontalAdvance(l4))) + 18;
    const int h = 62;
    double bx = x0 + 8;
    if (bx + w > plot.right() - 2) bx = plot.right() - 2 - w;
    bx = std::max<double>(bx, plot.left() + 2);
    double by = plot.bottom() - h - 8;   // 贴底：避开峰值读数卡与迹线
    by = std::max<double>(by, plot.top() + 2);
    const QRectF card(bx, by, w, h);
    p.setPen(QPen(accent(), 1));
    p.setBrush(overlay(235));
    p.drawRoundedRect(card, 6, 6);
    p.setPen(textPrimary());
    p.drawText(card.adjusted(9, 4, -9, -h + 18), Qt::AlignLeft | Qt::AlignVCenter, l1);
    p.setPen(textSecondary());
    p.drawText(card.adjusted(9, 18, -9, -h + 32), Qt::AlignLeft | Qt::AlignVCenter, l2);
    p.drawText(card.adjusted(9, 31, -9, -h + 45), Qt::AlignLeft | Qt::AlignVCenter, l3);
    p.drawText(card.adjusted(9, 44, -9, -4), Qt::AlignLeft | Qt::AlignVCenter, l4);
}

void SpectrumView::drawHistoryFrame(QPainter& p, const QRectF& plot) {
    if (historyDb_.size() < 2) return;
    const QColor c(255, 214, 102);
    drawTrace(p, plot, historyDb_, c, 1.0, Qt::DashLine);

    if (historyNoiseDb_ > -399.f) {
        QPen np(c, 1, Qt::DotLine);
        QColor nc = c;
        nc.setAlphaF(0.45f);
        np.setColor(nc);
        p.setPen(np);
        const qreal y = yOfDb(plot, historyNoiseDb_);
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
    }
    if (historyLabel_.isEmpty()) return;

    p.setFont(QFont(monoFamily(), 7));
    const QFontMetrics fm(p.font());
    const int w = fm.horizontalAdvance(historyLabel_) + 12;
    const QRectF box(plot.left() + 6, plot.bottom() - 20, w, 15);
    p.setPen(Qt::NoPen);
    p.setBrush(overlay(235));
    p.drawRect(box);
    p.setPen(c);
    p.drawText(box, Qt::AlignCenter, historyLabel_);
}

void SpectrumView::setHistoryFrame(const float* db, int columns, float noiseDb,
                                   const QString& label) {
    if (!db || columns <= 0) {
        clearHistoryFrame();
        return;
    }
    historyDb_.assign(db, db + columns);
    historyNoiseDb_ = noiseDb;
    historyLabel_ = label;
    update();
}

void SpectrumView::clearHistoryFrame() {
    if (historyDb_.empty() && historyLabel_.isEmpty()) return;
    historyDb_.clear();
    historyNoiseDb_ = -400.f;
    historyLabel_.clear();
    update();
}

// 标记画法：竖实线 + 顶部小标签。M1 用强调色、M2 用琥珀，两个都在时中间给 Δ。
void SpectrumView::drawMarkers(QPainter& p, const QRectF& plot) {
    if (markers_.activeCount() == 0) return;
    const QColor colors[2] = {accent(), traceAvg()};
    const QString names[2] = {QStringLiteral("M1"), QStringLiteral("M2")};

    for (int i = 0; i < ss::MarkerModel::kCount; ++i) {
        if (!markers_.active(i)) continue;
        const double t = markers_.at(i).t;
        if (t < range_.lo || t > range_.hi) continue;   // 缩放到视野外的标记不画（读数仍在右栏）
        const double x = xOfColT(plot, t);
        const QColor c = colors[i];

        // 频段标记：先铺带内底色、再画两条边界，中心线保持实线（拖动的还是中心）
        if (markers_.hasWidth(i)) {
            const double xa = xOfColT(plot, markers_.bandLo(i));
            const double xb = xOfColT(plot, markers_.bandHi(i));
            QColor fill = c;
            fill.setAlphaF(0.14f);
            p.fillRect(QRectF(xa, plot.top() + 14, std::max<qreal>(1.0, xb - xa),
                              plot.bottom() - plot.top() - 14),
                       fill);
            QPen edge(c, 1, Qt::DashLine);
            p.setPen(edge);
            p.drawLine(QPointF(xa, plot.top() + 14), QPointF(xa, plot.bottom()));
            p.drawLine(QPointF(xb, plot.top() + 14), QPointF(xb, plot.bottom()));
        }

        QPen pen(c, 1, Qt::SolidLine);
        p.setPen(pen);
        p.drawLine(QPointF(x, plot.top() + 14), QPointF(x, plot.bottom()));

        p.setFont(QFont(monoFamily(), 7));
        QString s = QStringLiteral("%1 %2").arg(
            names[i], fmtHzShort(frequencyOfColumn(t * double(std::max(1, params_.columns))), 4));
        if (markers_.hasWidth(i)) {
            // 带内带宽用 FreqAxis 算，别自己拿列数乘——复/实信号的口径不一样
            const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
            const double bw = std::abs(ax.offsetOfT(markers_.bandHi(i)) -
                                       ax.offsetOfT(markers_.bandLo(i)));
            s += QStringLiteral(" · %1").arg(fmtHzShort(bw, 4));
        }
        const QFontMetrics fm(p.font());
        const int w = fm.horizontalAdvance(s) + 10;
        double bx = x + 4;
        if (bx + w > plot.right() - 2) bx = x - 4 - w;
        // 顶部从上往下依次是：同频标签（来自另一视图）、标记标签、Δ。排开画，别叠在一起。
        const QRectF tag(bx, plot.top() + 16, w, 13);
        p.setPen(Qt::NoPen);
        QColor bg = c;
        bg.setAlphaF(0.16f);
        p.setBrush(bg);
        p.drawRect(tag);
        p.setPen(c);
        p.drawText(tag, Qt::AlignCenter, s);
    }

    // Δ：两个标记都在视野里才画，放在两者中间靠上的位置
    if (markers_.hasDelta()) {
        const double ta = markers_.at(0).t, tb = markers_.at(1).t;
        if (ta >= range_.lo && ta <= range_.hi && tb >= range_.lo && tb <= range_.hi) {
            const double xa = xOfColT(plot, ta), xb = xOfColT(plot, tb);
            const double xm = 0.5 * (xa + xb);
            const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
            const double df = std::abs(ax.offsetOfT(tb) - ax.offsetOfT(ta));
            const QString s = QStringLiteral("Δ %1").arg(fmtHzShort(df, 6));

            p.setFont(QFont(monoFamily(), 7));
            const QFontMetrics fm(p.font());
            const int w = fm.horizontalAdvance(s) + 12;
            const QRectF box(xm - w / 2.0, plot.top() + 32, w, 14);
            // 两端各画一小段横线，把 Δ 和两个标记连起来
            QPen link(textTertiary(), 1, Qt::SolidLine);
            p.setPen(link);
            p.drawLine(QPointF(xa, box.center().y()), QPointF(box.left(), box.center().y()));
            p.drawLine(QPointF(box.right(), box.center().y()), QPointF(xb, box.center().y()));

            p.setPen(Qt::NoPen);
            p.setBrush(overlay(230));
            p.drawRect(box);
            p.setPen(textPrimary());
            p.drawText(box, Qt::AlignCenter, s);
        }
    }
}

// 检测：一条横阈值线 + 每个检出频段底部的括线。阈值线用琥珀，和"噪声底参考线"（灰）区分开；
// 括线画在绘图区底边上方 2 px，宽度小于 3 px 时至少给 3 px，否则窄带信号根本看不见。
void SpectrumView::setDetections(const std::vector<ss::Detection>& frameDetections,
                                 float thresholdDb, bool on) {
    if (showDetections_ == on && detThresholdDb_ == thresholdDb &&
        detFrame_.size() == frameDetections.size()) {
        // 内容没变就别重绘：这条路径每帧都会走
        bool same = true;
        for (size_t i = 0; i < detFrame_.size(); ++i) {
            if (detFrame_[i].loHz != frameDetections[i].loHz ||
                detFrame_[i].hiHz != frameDetections[i].hiHz ||
                detFrame_[i].peakDb != frameDetections[i].peakDb) { same = false; break; }
        }
        if (same) return;
    }
    detFrame_ = frameDetections;
    detThresholdDb_ = thresholdDb;
    showDetections_ = on;
    update();
}

void SpectrumView::drawDetections(QPainter& p, const QRectF& plot) {
    if (!showDetections_ || !hasFrame_) return;
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    if (!ax.valid()) return;

    // 阈值线：只在本视图的量程内才画（超出上下限就不该出现一条假线）
    if (detThresholdDb_ >= dbMin_ && detThresholdDb_ <= dbMax_) {
        const double y = yOfDb(plot, detThresholdDb_);
        QColor c(traceAvg());
        c.setAlphaF(0.75f);
        QPen pen(c, 1, Qt::DashLine);
        QVector<qreal> pattern{5, 4};
        pen.setDashPattern(pattern);
        p.setPen(pen);
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));

        p.setFont(QFont(monoFamily(), 7));
        const QString s = QStringLiteral("阈值 %1 dBFS").arg(detThresholdDb_, 0, 'f', 1);
        const QFontMetrics fm(p.font());
        const int w = fm.horizontalAdvance(s) + 8;
        const QRectF tag(plot.right() - w - 2, y - 13, w, 12);
        p.setPen(Qt::NoPen);
        p.setBrush(overlay(200));
        p.drawRect(tag);
        p.setPen(c);
        p.drawText(tag, Qt::AlignCenter, s);
    }

    // 频段括线：只画与可见区间有交集的那些
    for (const ss::Detection& d : detFrame_) {
        double ta = ax.tOfFrequency(d.loHz), tb = ax.tOfFrequency(d.hiHz);
        if (ta > tb) std::swap(ta, tb);
        if (tb < range_.lo || ta > range_.hi) continue;
        ta = std::clamp(ta, range_.lo, range_.hi);
        tb = std::clamp(tb, range_.lo, range_.hi);
        double xa = xOfColT(plot, ta), xb = xOfColT(plot, tb);
        if (xb - xa < 3.0) {
            const double mid = 0.5 * (xa + xb);
            xa = mid - 1.5;
            xb = mid + 1.5;
        }
        const double y = plot.bottom() - 3.0;
        QColor c(detect());
        QPen pen(c, 3, Qt::SolidLine, Qt::FlatCap);
        p.setPen(pen);
        p.drawLine(QPointF(xa, y), QPointF(xb, y));
    }
}

// 瀑布那边的悬停位置：同一条频率在本视图里也标出来。样式比本地十字游标更轻（灰、更密的虚线），
// 免得两个游标同时出现时分不清哪个是"手里的鼠标"。
void SpectrumView::drawLinkedCursor(QPainter& p, const QRectF& plot) {
    if (!linkedActive_ || !hasFrame_) return;
    if (linkedT_ < range_.lo || linkedT_ > range_.hi) return;
    const double x = xOfColT(plot, linkedT_);

    QPen pen(textSecondary(), 1, Qt::DashLine);
    QVector<qreal> pattern{2, 4};
    pen.setDashPattern(pattern);
    QColor c(textSecondary());
    c.setAlphaF(0.55f);
    pen.setColor(c);
    p.setPen(pen);
    p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));

    // 顶部的小频率标签：告诉用户这条线对应哪个频率（在瀑布上悬停时最有用）
    const QString s = fmtHzShort(frequencyOfColumn(linkedT_ * double(std::max(1, params_.columns))));
    p.setFont(QFont(monoFamily(), 7));
    const QFontMetrics fm(p.font());
    const int w = fm.horizontalAdvance(s) + 10;
    double bx = x - w / 2.0;
    bx = std::clamp(bx, double(plot.left()) + 1, double(plot.right()) - w - 1);
    const QRectF chip(bx, plot.top() + 2, w, 13);
    p.setPen(Qt::NoPen);
    p.setBrush(overlay(200));
    p.drawRect(chip);
    p.setPen(textSecondary());
    p.drawText(chip, Qt::AlignCenter, s);
}

// 十字光标：只在鼠标进入绘图区时出现，显示该列频率与该点功率（文档 3.3.4）。
void SpectrumView::drawCursor(QPainter& p, const QRectF& plot) {
    if (!hovering_ || !plot.contains(hoverPos_) || latest_.empty()) return;

    const double t = colTAtX(plot, hoverPos_.x());
    const int col = std::clamp(int(t * double(latest_.size())), 0, int(latest_.size()) - 1);
    const double db = latest_[size_t(col)];
    const double freq = frequencyOfColumn(double(col) + 0.5);

    QPen pen(textSecondary(), 1, Qt::DashLine);
    QVector<qreal> pattern{3, 3};
    pen.setDashPattern(pattern);
    QColor c(textSecondary());
    c.setAlphaF(0.45f);
    pen.setColor(c);
    p.setPen(pen);
    p.drawLine(QPointF(hoverPos_.x(), plot.top()), QPointF(hoverPos_.x(), plot.bottom()));
    p.drawLine(QPointF(plot.left(), hoverPos_.y()), QPointF(plot.right(), hoverPos_.y()));

    // 右上角一行读数，比浮卡更轻，不挡曲线；带「游标」前缀，别和峰值卡混淆
    p.setFont(QFont(monoFamily(), 8));
    const QString s = QStringLiteral("游标 %1  %2 dBFS").arg(fmtHzShort(freq)).arg(db, 0, 'f', 1);
    const QFontMetrics fm(p.font());
    const int w = fm.horizontalAdvance(s) + 12;
    const QRectF box(plot.right() - w - 4, plot.top() + 4, w, 18);
    p.setPen(Qt::NoPen);
    p.setBrush(overlay(200));
    p.drawRoundedRect(box, 4, 4);
    p.setPen(textSecondary());
    p.drawText(box, Qt::AlignCenter, s);
}

void SpectrumView::drawEmpty(QPainter& p) {
    QFont f = p.font();
    f.setPointSizeF(9.5);
    p.setFont(f);
    p.setPen(textTertiary());
    p.drawText(rect(), Qt::AlignCenter, QStringLiteral("打开文件后显示功率谱"));
}

void SpectrumView::drawGrid(QPainter& p, const QRectF& plot) {
    // 横向：dB 主刻度 5 段
    p.setPen(QPen(gridMajor(), 1));
    for (int i = 0; i <= 4; ++i) {
        const double y = plot.top() + plot.height() * i / 4.0;
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
    }
    // 纵向：频率 8 段，次线在中间
    p.setPen(QPen(gridMinor(), 1));
    for (int i = 0; i <= 16; ++i) {
        if (i % 2 == 0) continue;
        const double x = plot.left() + plot.width() * i / 16.0;
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
    }
    p.setPen(QPen(gridMajor(), 1));
    for (int i = 0; i <= 8; ++i) {
        const double x = plot.left() + plot.width() * i / 8.0;
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
    }
    // 绘图区边界：只画底边，其余留给刻度
    p.setPen(QPen(lineStrong(), 1));
    p.drawLine(QPointF(plot.left(), plot.bottom()), QPointF(plot.right(), plot.bottom()));
}

void SpectrumView::drawFill(QPainter& p, const QRectF& plot) {
    // 填充是柔和渐变，不需要 1 像素的精度：按 1/4 像素分桶，
    // 顶点数降到 1/4，扫描线填充的代价也跟着降（实测 12 ms → 3 ms）。
    const int buckets = std::max(48, int(plot.width()) / 4);
    const QPolygonF line = buildPolyline(plot, latest_, buckets);
    if (line.size() < 2) return;

    // 用多边形而不是 QPainterPath：路径要过一次「转填充路径」的预处理，
    // 1400 个顶点要多花 ~10 ms；QPolygonF 直接走扫描线。
    QPolygonF band;
    band.reserve(line.size() + 2);
    band << QPointF(plot.left(), plot.bottom());
    for (const QPointF& pt : line) band << pt;
    band << QPointF(plot.right(), plot.bottom());

    QLinearGradient g(0, plot.top(), 0, plot.bottom());
    QColor top(accent());
    top.setAlphaF(0.13f);
    QColor bot(accent());
    bot.setAlphaF(0.0f);
    g.setColorAt(0.0, top);
    g.setColorAt(1.0, bot);
    p.setPen(Qt::NoPen);
    p.setBrush(g);
    // 填充不抗锯齿：顶边会被上层的迹线盖住，抗锯齿只会让渐变填充多花一倍时间
    p.setRenderHint(QPainter::Antialiasing, false);
    p.drawPolygon(band);
    p.setRenderHint(QPainter::Antialiasing, true);
}

void SpectrumView::drawTrace(QPainter& p, const QRectF& plot, const std::vector<float>& db,
                             const QColor& color, qreal width, Qt::PenStyle style) {
    const QPolygonF poly = buildPolyline(plot, db);
    if (poly.size() < 2) return;
    p.setBrush(Qt::NoBrush);

    QPen pen(color, width);
    pen.setStyle(style);
    if (style == Qt::DashLine) {
        QVector<qreal> pattern{4, 3};
        pen.setDashPattern(pattern);
    }
    // 必须是 1px 的 cosmetic pen：raster 引擎对它走线段快速路径，一次 0.4 ms；
    // 一旦宽度 >1 就进 stroker 把 1400 段折线扩成填充路径，实测 100 ms（40 倍）。
    // 想要"更粗"的观感只能靠填充和颜色，不能靠加宽画笔。
    pen.setWidthF(1.0);
    pen.setCosmetic(true);
    p.setPen(pen);
    p.drawPolyline(poly);
}

void SpectrumView::drawNoiseFloor(QPainter& p, const QRectF& plot) {
    if (!(noiseDb_ > -399) || noiseDb_ < dbMin_ || noiseDb_ > dbMax_) return;
    const double y = yOfDb(plot, noiseDb_);
    QPen pen(textTertiary(), 1, Qt::DashLine);
    QVector<qreal> pattern{3, 4};
    pen.setDashPattern(pattern);
    p.setPen(pen);
    p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));

    // 标签放右端并垫一层底色，别和左边的 dB 刻度和曲线挤在一起
    p.setFont(QFont(monoFamily(), 7));
    const QString s = QStringLiteral("噪声底 %1 dB").arg(noiseDb_, 0, 'f', 1);
    const QFontMetrics fm(p.font());
    const int w = fm.horizontalAdvance(s) + 10;
    const QRectF chip(plot.right() - w - 4, y - 15, w, 13);
    p.setPen(Qt::NoPen);
    p.setBrush(overlay(210));
    p.drawRect(chip);
    p.setPen(textTertiary());
    p.drawText(chip, Qt::AlignCenter, s);
}

void SpectrumView::drawAxes(QPainter& p, const QRectF& plot) {
    QFont f(monoFamily());
    f.setPointSizeF(7.5);
    p.setFont(f);

    // 幅度轴（左）
    p.setPen(axisLabel());
    for (int i = 0; i <= 4; ++i) {
        const double db = dbMax_ - (dbMax_ - dbMin_) * i / 4.0;
        const double y = plot.top() + plot.height() * i / 4.0;
        const QString s = QStringLiteral("%1").arg(db, 0, 'f', 0);
        p.drawText(QRectF(0, y - 7, plot.left() - 6, 14), Qt::AlignRight | Qt::AlignVCenter, s);
    }
    // 单位单独标注（文档 3.3.4）：放在顶部刻度之上，别压在第一个刻度上
    p.setPen(textTertiary());
    p.drawText(QRectF(0, 3, plot.left() - 6, 12), Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("dBFS"));

    // 频率轴（下）：**绝对频率**刻度。中心频率是 1.626 GHz 时，中轴就该写 1.626 GHz，
    // 而不是 0——"0 在中间"只是相对偏移的记法，看图的人拿不到绝对位置，还得自己加。
    // 第二行给中心与跨度，单位单独标在右侧（刻度数字本身不带单位，才排得下）。
    if (!(params_.sampleRateHz > 0)) return;
    const ss::FreqAxis ax{params_.centerHz, params_.sampleRateHz, params_.complexInput};
    const double visSpan = visibleSpanHz();
    const double fLo = ax.frequencyOfT(range_.lo);
    const double fHi = ax.frequencyOfT(range_.hi);
    const double fMaxAbs = std::max(std::abs(fLo), std::abs(fHi));
    QString unit;
    double scale = 1.0;
    int decimals = 0;
    if (fMaxAbs >= 1e9) {
        unit = QStringLiteral("GHz"); scale = 1e9;
        decimals = visSpan < 2e7 ? 6 : (visSpan < 2e8 ? 4 : 3);
    } else if (fMaxAbs >= 1e6) {
        unit = QStringLiteral("MHz"); scale = 1e6;
        decimals = visSpan < 2e4 ? 4 : (visSpan < 2e7 ? 3 : 1);
    } else if (fMaxAbs >= 1e3) {
        unit = QStringLiteral("kHz"); scale = 1e3;
        decimals = visSpan < 20.0 ? 3 : 1;
    } else {
        unit = QStringLiteral("Hz"); scale = 1.0;
    }

    const double row1 = plot.bottom() + 14;
    const double row2 = plot.bottom() + 28;

    p.setPen(axisLabel());
    // 5 个刻度（原来 8 个）：绝对频率的数比相对偏移长一倍，8 个必然叠在一起
    const int ticks = 4;
    int lastRight = -1000;
    for (int i = 0; i <= ticks; ++i) {
        const double u = double(i) / double(ticks);
        const double x = plot.left() + plot.width() * u;
        const double t = range_.lo + range_.span() * u;
        const double freq = ax.frequencyOfT(t);
        const QString s = QStringLiteral("%1").arg(freq / scale, 0, 'f', decimals);
        const int tw = p.fontMetrics().horizontalAdvance(s);
        int tx = int(x - tw / 2);
        tx = std::clamp(tx, 0, width() - tw - 1);
        // 放不下就不画（宁可少一个刻度，也不要两串数字压在一起）
        if (tx < lastRight + 8) continue;
        lastRight = tx + tw;
        p.drawText(QPointF(tx, row1), s);
    }

    p.setPen(textTertiary());
    if (params_.centerHz > 0) {
        p.drawText(QPointF(plot.left(), row2),
                   QStringLiteral("中心 %1　跨度 %2").arg(fmtHzShort(params_.centerHz, 6),
                                                        fmtHzShort(visSpan, 3)));
    } else {
        p.drawText(QPointF(plot.left(), row2), QStringLiteral("中心 0（基带）　跨度 %1").arg(
            fmtHzShort(visSpan, 3)));
    }
    p.drawText(QRectF(plot.right() - 60, row2 - 10, 60, 12), Qt::AlignRight | Qt::AlignVCenter,
               unit);
}

void SpectrumView::drawPeakCard(QPainter& p, const QRectF& plot) {
    if (latest_.empty()) return;
    int peakCol = 0;
    float peak = -400.f;
    for (int c = 0; c < int(latest_.size()); ++c) {
        if (latest_[size_t(c)] > peak) {
            peak = latest_[size_t(c)];
            peakCol = c;
        }
    }
    if (peak < dbMin_) return;

    // 全带宽的峰值可能已经缩到视野之外：这时不该画一张贴着边缘的假卡片，
    // 干脆不画（读数留在状态栏），也不把虚线拽到屏幕边上误导。
    const double n = double(latest_.size());
    const double peakT = (double(peakCol) + 0.5) / n;
    if (peakT < range_.lo || peakT > range_.hi) return;

    const double x = xOfColT(plot, peakT);
    const double y = yOfDb(plot, peak);
    const double freq = frequencyOfColumn(double(peakCol) + 0.5);

    // 峰值点：小圆点 + 到底的细虚线
    QPen dash(accent(), 1, Qt::DashLine);
    QVector<qreal> pattern{2, 4};
    dash.setDashPattern(pattern);
    QColor dashColor(accent());
    dashColor.setAlphaF(0.35f);
    dash.setColor(dashColor);
    p.setPen(dash);
    p.drawLine(QPointF(x, y), QPointF(x, plot.bottom()));

    p.setPen(QPen(bgBase(), 2));
    p.setBrush(accent());
    p.drawEllipse(QPointF(x, y), 3.0, 3.0);

    // 读数卡：默认在峰右上，贴近右/上边界时翻到另一侧（不遮挡峰值）
    p.setFont(QFont(monoFamily(), 8));
    const QString line1 = fmtHzShort(freq);
    const QString line2 = QStringLiteral("%1 dBFS").arg(peak, 0, 'f', 1);
    const QFontMetrics fm(p.font());
    const int w = std::max(fm.horizontalAdvance(line1), fm.horizontalAdvance(line2)) + 16;
    const int h = 34;

    double bx = x + 12;
    double by = y - h - 10;
    if (bx + w > plot.right() - 2) bx = x - 12 - w;
    if (by < plot.top() + 2) by = y + 12;
    if (bx < plot.left() + 2) bx = plot.left() + 2;

    const QRectF box(bx, by, w, h);
    p.setPen(QPen(lineStrong(), 1));
    p.setBrush(overlay(235));
    p.drawRoundedRect(box, 6, 6);

    p.setPen(textPrimary());
    p.drawText(box.adjusted(8, 4, -8, -h / 2), Qt::AlignLeft | Qt::AlignVCenter, line1);
    p.setPen(textSecondary());
    p.drawText(box.adjusted(8, h / 2 - 3, -8, -3), Qt::AlignLeft | Qt::AlignVCenter, line2);
}

// ---------------------------------------------------------------- 手势
// 拖动缩放：左键在绘图区横向拖，向右放大，100 px ≈ 2 倍；锚点是按下的那个频率点。
// 平移：中键横向拖；或者按 Esc 放弃这次拖动。
// 双击：复位到全带宽。
void SpectrumView::mousePressEvent(QMouseEvent* e) {
    const QRectF plot = plotRect();
    if (plot.contains(e->pos())) {
        pressPos_ = e->pos();
        pressRange_ = range_;

        // 命中已有的标记就进入"拖标记"，优先于缩放：标记线只有 6 px 宽，
        // 想拖它的人不该被当成在拖缩放。
        const int hit = markerAt(e->pos(), plot);
        if (e->button() == Qt::RightButton) {
            if (hit >= 0) {
                markers_.clear(hit);
                emit markersChanged();
            } else if (measureOn_) {
                measureOn_ = false;   // 空白处右键：先清测量区间（不删标记）
                emit measureBandChanged(0.0, 0.0, false);
            }
            update();
            e->accept();
            return;
        }
        if (e->button() == Qt::LeftButton) {
            if (hit >= 0) {
                dragMarker_ = hit;
                setCursor(Qt::SizeHorCursor);
            } else if (e->modifiers() & Qt::ShiftModifier) {
                // Shift + 拖 = 测量区间。避开"左键拖即缩放"，两者手势不打架
                measureDrag_ = true;
                measureOn_ = true;
                measureLo_ = colTAtX(plot, e->pos().x());
                measureHi_ = measureLo_;
                emit measureBandChanged(measureLoHz(), measureHiHz(), true);
                setCursor(Qt::SizeHorCursor);
            } else {
                zoomDrag_ = true;
                emit userGestureBegan();
            }
        } else if (e->button() == Qt::MiddleButton) {
            panDrag_ = true;
            setCursor(Qt::SizeHorCursor);
            emit userGestureBegan();
        }
    }
    QWidget::mousePressEvent(e);
}

// 标记命中测试（像素距离，不用列距离：缩放级别不同时列距离的可比性很差）
int SpectrumView::markerAt(const QPoint& pos, const QRectF& plot) const {
    if (markers_.activeCount() == 0) return -1;
    int best = -1;
    double bestD = 7.0;
    for (int i = 0; i < ss::MarkerModel::kCount; ++i) {
        if (!markers_.active(i)) continue;
        const double t = markers_.at(i).t;
        if (t < range_.lo || t > range_.hi) continue;
        const double d = std::abs(xOfColT(plot, t) - pos.x());
        if (d < bestD) {
            bestD = d;
            best = i;
        }
    }
    return best;
}

void SpectrumView::mouseMoveEvent(QMouseEvent* e) {
    hovering_ = true;
    hoverPos_ = e->pos();

    const QRectF plot = plotRect();
    if (dragMarker_ >= 0) {
        const double t = colTAtX(plot, e->pos().x());
        // Shift + 拖动 = 调频段宽度（以标记中心对称展开）；不带 Shift 就是搬中心
        if (e->modifiers() & Qt::ShiftModifier) {
            const double center = markers_.at(dragMarker_).t;
            markers_.setWidth(dragMarker_, std::abs(t - center) * 2.0);
        } else {
            markers_.set(dragMarker_, t);
        }
        emit markersChanged();
    } else if (measureDrag_) {
        measureHi_ = colTAtX(plot, e->pos().x());
        emit measureBandChanged(measureLoHz(), measureHiHz(), true);
        setCursor(Qt::SizeHorCursor);
    } else if (zoomDrag_) {
        const double dx = double(e->pos().x() - pressPos_.x());
        // 4 px 死区：轻微的手抖不该让画面跳一下
        if (std::abs(dx) >= 4.0) {
            const double factor = std::pow(2.0, dx / 100.0);
            const double anchor = colTAtX(plot, pressPos_.x());
            const ss::ViewRange r = ss::zoomed(pressRange_, anchor, factor, minSpan());
            if (!(r == range_)) {
                range_ = r;
                emit viewRangeChanged(r);
            }
        }
        setCursor(Qt::SizeHorCursor);
    } else if (panDrag_) {
        const double dx = double(e->pos().x() - pressPos_.x());
        // 往右拖 = 看更低的频率，所以是减；位移按"当前跨度的一屏宽"归一化，
        // 这样缩小状态下拖同样的像素走的频率更少，手感一致
        const double dT = -dx / std::max<qreal>(1, plot.width()) * pressRange_.span();
        const ss::ViewRange r = ss::panned(pressRange_, dT);
        if (!(r == range_)) {
            range_ = r;
            emit viewRangeChanged(r);
        }
    } else {
        setCursor(Qt::CrossCursor);
    }
    update();
    // 把归一化列位置报给窗口，让瀑布画同一条竖线（同频同步）
    if (plot.contains(e->pos())) emit cursorMoved(colTAtX(plot, e->pos().x()), true);
    QWidget::mouseMoveEvent(e);
}

void SpectrumView::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) {
        const bool wasZoomPress = zoomDrag_;
        const bool wasMeasure = measureDrag_;
        zoomDrag_ = false;
        measureDrag_ = false;
        if (dragMarker_ >= 0) {
            dragMarker_ = -1;
        } else if (wasMeasure) {
            // 只点一下不拖：当作取消，不要留下一个 1 px 的假测量块
            const QRectF plot = plotRect();
            if (std::abs(e->pos().x() - pressPos_.x()) < 4 || !plot.contains(e->pos())) {
                measureOn_ = false;
            }
            emit measureBandChanged(measureLoHz(), measureHiHz(), measureOn_);
        } else if (wasZoomPress) {
            // 没移动就松手 = 单击：落一个标记。移动过就是缩放，别顺手放标记。
            const QRectF plot = plotRect();
            if (std::abs(e->pos().x() - pressPos_.x()) < 4 && plot.contains(e->pos())) {
                lastPlaced_ = markers_.nextSlot();
                markers_.set(lastPlaced_, colTAtX(plot, e->pos().x()));
                placeTimer_.restart();
                emit markersChanged();
            }
        }
    }
    if (e->button() == Qt::MiddleButton) panDrag_ = false;
    setCursor(Qt::CrossCursor);
    QWidget::mouseReleaseEvent(e);
}

void SpectrumView::mouseDoubleClickEvent(QMouseEvent* e) {
    // 频谱上的双击是"复位"（瀑布上的双击是回实时，两边语义不同，文档 3.x 交互表）
    if (e->button() == Qt::LeftButton) {
        zoomDrag_ = false;
        panDrag_ = false;
        // 双击的第一下已经落了一个标记（鼠标事件顺序决定，躲不掉），这里撤掉它，
        // 否则"双击复位"总会在画面上留下一个不请自来的 M1。
        if (lastPlaced_ >= 0 && placeTimer_.isValid() && placeTimer_.elapsed() < 500) {
            markers_.clear(lastPlaced_);
            lastPlaced_ = -1;
            emit markersChanged();
        }
        setViewRange(ss::ViewRange{});
        emit viewRangeChanged(range_);
    }
    QWidget::mouseDoubleClickEvent(e);
}

// 滚轮 = 以光标为中心缩放（文档 2.7）。一格 1.25 倍，没有缓动：
// 缓动得靠定时器一帧帧推，和 60 行/s 的刷新抢同一根线程，实测反而更顿。
void SpectrumView::wheelEvent(QWheelEvent* e) {
    const QRectF plot = plotRect();
    const QPoint pos = e->position().toPoint();
    if (!plot.contains(pos)) {
        QWidget::wheelEvent(e);
        return;
    }
    const int dy = e->angleDelta().y();
    if (dy == 0) {
        QWidget::wheelEvent(e);
        return;
    }
    const double factor = std::pow(1.25, dy / 120.0);
    const double anchor = colTAtX(plot, pos.x());
    const ss::ViewRange r = ss::zoomed(range_, anchor, factor, minSpan());
    if (!(r == range_)) {
        range_ = r;
        emit viewRangeChanged(r);
        update();
    }
    e->accept();
}

void SpectrumView::keyPressEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Escape && (zoomDrag_ || panDrag_)) {
        zoomDrag_ = false;
        panDrag_ = false;
        range_ = pressRange_;
        setCursor(Qt::CrossCursor);
        emit viewRangeChanged(range_);
        update();
        return;
    }
    QWidget::keyPressEvent(e);
}

void SpectrumView::leaveEvent(QEvent* e) {
    hovering_ = false;
    update();
    emit cursorMoved(0.0, false);
    QWidget::leaveEvent(e);
}
