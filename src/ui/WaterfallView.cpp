#include "ui/WaterfallView.hpp"

#include <QImage>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>

#include <QKeyEvent>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace ss;

namespace {

// 与 SpectrumView 的读数格式保持一致的短频率串
QString fmtHz(double hz) {
    if (!(hz > 0)) return QStringLiteral("—");
    if (hz >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', 3);
    if (hz >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', 3);
    if (hz >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', 2);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 0);
}

}  // namespace

WaterfallOverlay::WaterfallOverlay(WaterfallView* owner) : QWidget(owner), owner_(owner) {
    setAttribute(Qt::WA_TransparentForMouseEvents);   // 鼠标事件必须穿透给 GL 画布
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_TranslucentBackground);
    setFocusPolicy(Qt::NoFocus);
    hide();
}

void WaterfallOverlay::paintEvent(QPaintEvent*) {
    if (!owner_) return;
    QPainter pt(this);
    pt.setRenderHint(QPainter::Antialiasing, true);
    owner_->drawOverlay(pt);
}

WaterfallView::WaterfallView(QWidget* parent) : QOpenGLWidget(parent) {
    setMinimumSize(320, 240);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);   // 十字游标要跟鼠标，不按键也要收 move
    // fps 不接 frameSwapped：叠加层（色条/游标）显示时一次刷新会合成出两次 swap，
    // 状态栏立刻虚报 120 fps。改成在 paintGL 里按"有没有新行"计数，见 paintGL。
    overlay_ = new WaterfallOverlay(this);
    overlay_->setGeometry(rect());
}

WaterfallView::~WaterfallView() {
    if (!gl_) return;
    if (context() && context()->isValid()) {
        makeCurrent();
        gl_->release();
        doneCurrent();
    }
    delete gl_;
    gl_ = nullptr;
}

void WaterfallView::setConfig(const Config& c) {
    if (c.columns == cfg_.columns && c.rowsPerSecond == cfg_.rowsPerSecond &&
        c.historySeconds == cfg_.historySeconds)
        return;
    cfg_ = c;
    // 纹理尺寸在 initializeGL 里定下来；运行期改配置走「重建控件」这条路，
    // 避免半途替换纹理带来的竞态（M1 只支持启动时指定）。
    if (glReady_) {
        std::printf("警告: WaterfallView 配置在 GL 初始化后变更，需重建控件才生效\n");
    }
}

void WaterfallView::initializeGL() {
    if (!initializeOpenGLFunctions()) {
        // 把"实际拿到了什么上下文"打出来：没有 3D 加速的机器上 GL 可能只有 2.1，
        // 或者 Qt 退回了 ANGLE/软件实现，光看"无法初始化"没法判断下一步该干什么。
        const QSurfaceFormat f = format();
        std::printf("FATAL: WaterfallView 无法初始化 GL 3.3 core（当前上下文 %d.%d，profile=%d）\n",
                    f.majorVersion(), f.minorVersion(), int(f.profile()));
        std::printf("提示: 加 --no-gpu 用软件渲染（QPainter 路径），或在「视图 → 软件渲染」里勾上后重启\n");
        glFailed_ = true;   // 连 GL 函数都没拿到：paintGL 里不能再调 gl*，否则空指针崩
        return;
    }
    WaterfallConfig wc;
    wc.columns = cfg_.columns;
    wc.rowsPerSecond = cfg_.rowsPerSecond;
    wc.historySeconds = cfg_.historySeconds;
    wc.tileRows = 4096;
    wc.levels = 7;

    gl_ = new WaterfallRenderer(wc);
    QString err;
    if (!gl_->initialize(&err)) {
        std::printf("FATAL: 瀑布渲染器初始化失败: %s\n", qPrintable(err));
        delete gl_;
        gl_ = nullptr;
        glFailed_ = true;
        return;
    }
    texBytes_ = gl_->textureBytes();
    glReady_ = true;

    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    glInfo_ = QStringLiteral("%1").arg(renderer ? renderer : "unknown");
    pendingRow_.assign(size_t(cfg_.columns), 0);
}

void WaterfallView::resizeGL(int w, int h) {
    Q_UNUSED(w);
    Q_UNUSED(h);
}

WaterfallDrawParams WaterfallView::drawParams() const {
    WaterfallDrawParams p;
    p.widthPx = std::max(1, int(width() * devicePixelRatio()));
    p.heightPx = std::max(1, int(height() * devicePixelRatio()));
    p.headRow = headRow_;
    p.rowOffset = rowOffset_;
    // 历史没攒满时按「已写入的行」铺满整个高度：时间轴标的跨度和画面里真正
    // 画出来的范围必须是同一个数，否则轴会撒谎（1 行/像素那种写法就会出现
    // 「轴说 14 s、内容只占顶部 1/3」）。
    const float capacity = float(displayHistorySec_ * cfg_.rowsPerSecond);
    // 回看时可用行数要扣掉偏移，否则画面底部会缺一块（采样落到还没写入的行上），
    // 而且时间轴会继续标着满跨度 —— 又变成「轴在撒谎」。
    const float avail = float(std::max<int64_t>(headRow_ - rowOffset_, 1));
    // 行高缩放：每行占 rowHeightPx_ 个逻辑像素时，可见行数 = 物理高 / (行高 × DPR)。
    // rowHeightPx_=0 时不限，退回"把可用行铺满整个高度"（600 s 全视图那种用法）。
    float want = capacity;
    if (rowHeightPx_ > 0.5) {
        const float dpr = std::max(1.0f, float(devicePixelRatioF()));
        want = float(p.heightPx) / float(rowHeightPx_ * dpr);
    }
    p.rowsVisible = std::clamp(std::min(avail, want), 1.f, capacity);
    p.maxRowsPerPixel = 64.f;
    p.colLo = float(range_.lo);
    p.colHi = float(range_.hi);
    p.clearRow = clearRow_;
    p.blockRows = 1;   // 金字塔 level 0 一块一行；翻页线按块对齐后误差 < 1 行
    return p;
}

void WaterfallView::pushRow(const uint8_t* row) {
    if (!row) return;
    if (!glReady_) {
        if (!warned_) {
            std::printf("提示: GL 未就绪，丢弃行数据（上下文还没建起来）\n");
            warned_ = true;
        }
        return;
    }
    makeCurrent();
    gl_->pushRow(row, headRow_);
    doneCurrent();
    ++headRow_;
    // 满屏清空：每写满一屏就把翻页线推到当前行，画面立刻从空开始积累。
    // 真正的"github 清纹理会重建 176 MB 纹理、卡几十毫秒；这里只挪一条线（着色器一个比较）。
    if (trimAtCap_) {
        const int64_t cap = int64_t(displayHistorySec_) * cfg_.rowsPerSecond;
        if (cap > 0) {
            if (nextTrimRow_ <= 0) nextTrimRow_ = cap;
            if (headRow_ >= nextTrimRow_) {
                clearRow_ = headRow_;
                nextTrimRow_ = headRow_ + cap;
            }
        }
    }
    if (rowOffset_ > 0) {
        // 回看状态下新数据进来，保持视野不动（相当于暂停在旧位置）
        ++rowOffset_;
        const int64_t cap = int64_t(displayHistorySec_) * cfg_.rowsPerSecond;
        if (rowOffset_ > cap) rowOffset_ = cap;
    }
}

void WaterfallView::clearHistory() {
    if (!glReady_) return;
    makeCurrent();
    gl_->release();
    glReady_ = false;
    QString err;
    gl_->initialize(&err);
    glReady_ = gl_->isReady();
    doneCurrent();
    headRow_ = 0;
    rowOffset_ = 0;
    clearRow_ = 0;
    nextTrimRow_ = 0;
    update();
}

void WaterfallView::setHistorySeconds(int s) {
    const int cap = std::max(1, cfg_.historySeconds);
    displayHistorySec_ = std::clamp(s, 1, cap);
    // 判满游标跟着重算：从当前行起按新容量数满一屏
    nextTrimRow_ = headRow_ + int64_t(displayHistorySec_) * cfg_.rowsPerSecond;
    update();
}

void WaterfallView::setTrimAtCapacity(bool on) {
    if (trimAtCap_ == on) return;
    trimAtCap_ = on;
    // 切换模式时把翻页线落回当前位置：开着清空时立刻从这一刻开始积累，
    // 关掉时把旧内容放回来（数据其实一直在纹理里，只是之前被挡住了）。
    clearRow_ = on ? headRow_ : 0;
    nextTrimRow_ = on ? headRow_ + int64_t(displayHistorySec_) * cfg_.rowsPerSecond : 0;
    update();
}

void WaterfallView::setRowOffset(int64_t rows) {
    const int64_t cap = int64_t(cfg_.historySeconds) * cfg_.rowsPerSecond;
    rowOffset_ = std::clamp<int64_t>(rows, 0, std::max<int64_t>(0, cap - 1));
    update();
}

// 瀑布上的滚轮 = 时间回看（文档 2.7 / 3.x 交互表：频谱上才是频率缩放）。
// 一档滚轮走当前可见跨度的 1/20，最少 1 行；向上滚往更早看。
// 频率范围：与频谱共用同一份，窗口负责广播。这里只置位 + 重绘。
void WaterfallView::setViewRange(const ss::ViewRange& r) {
    if (r == range_) return;
    range_ = r;
    update();
}

void WaterfallView::setMinSpan(double s) { minSpan_ = std::clamp(s, 1e-6, 1.0); }

void WaterfallView::setFrequencyAxis(const ss::FreqAxis& ax) {
    axis_ = ax;
    update();
}

void WaterfallView::setLinkedCursor(double t, bool active) {
    if (linkedActive_ == active && (!active || std::abs(linkedT_ - t) < 1e-12)) return;
    linkedActive_ = active;
    linkedT_ = t;
    update();
    if (overlay_ && overlay_->isVisible()) overlay_->update();
}

double WaterfallView::tAtX(double x) const {
    const double w = std::max(1, width());
    return range_.lo + std::clamp(x / w, 0.0, 1.0) * range_.span();
}

double WaterfallView::xOfT(double t) const {
    return (t - range_.lo) / std::max(1e-12, range_.span()) * std::max(1, width());
}

void WaterfallView::setColorScale(float dbMin, float dbMax) {
    if (dbMin == dbMin_ && dbMax == dbMax_) return;
    dbMin_ = dbMin;
    dbMax_ = dbMax;
    if (colorBar_ && overlay_) overlay_->update();
}

void WaterfallView::setColorBarVisible(bool on) {
    if (colorBar_ == on) return;
    colorBar_ = on;
    if (overlay_) {
        if (colorBar_) { overlay_->show(); overlay_->raise(); overlay_->update(); }
        else if (!hovering_ && !linkedActive_) overlay_->hide();
    }
    update();
}

void WaterfallView::setRowHeightPx(double px) {
    px = std::clamp(px, 0.0, 8.0);
    if (std::abs(px - rowHeightPx_) < 1e-9) return;
    rowHeightPx_ = px;
    update();
}

// 色条：和渲染器 LUT 同一组色标（0.19/0.07/0.23 → 0.10/0.55/0.85 → 0.15/0.83/0.45 →
// 0.98/0.82/0.15 → 0.95/0.25/0.10），顺序从下（暗）到上（亮）。标签用当前自动量程，
// 因为行是 8 bit 归一化存的、量程就是写行时的那一份，标别的数字都是假精度。
void WaterfallView::drawColorBar(QPainter& pt) {
    if (!colorBar_) return;
    const int barW = 10;
    const int h = std::min(150, std::max(60, height() / 3));
    const int x = width() - 20;
    const int top = 10;
    if (x < 40 || height() < h + 20) return;

    QLinearGradient g(0, top + h, 0, top);
    g.setColorAt(0.00, QColor::fromRgbF(0.19f, 0.07f, 0.23f));
    g.setColorAt(0.25, QColor::fromRgbF(0.10f, 0.55f, 0.85f));
    g.setColorAt(0.50, QColor::fromRgbF(0.15f, 0.83f, 0.45f));
    g.setColorAt(0.75, QColor::fromRgbF(0.98f, 0.82f, 0.15f));
    g.setColorAt(1.00, QColor::fromRgbF(0.95f, 0.25f, 0.10f));

    // 底衬：色条压在水面上会看不清边，垫一层半透明暗底
    QRectF back(x - 34, top - 14, barW + 38, h + 22);
    pt.setPen(Qt::NoPen);
    pt.setBrush(QColor(6, 9, 12, 170));
    pt.drawRect(back);

    pt.setPen(Qt::NoPen);
    pt.setBrush(g);
    pt.drawRect(QRectF(x, top, barW, h));

    pt.setBrush(Qt::NoBrush);
    pt.setPen(QColor(255, 255, 255, 45));
    pt.drawRect(QRectF(x, top, barW, h));

    QFont f = pt.font();
    f.setFamilies(QStringList{QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"),
                              QStringLiteral("monospace")});
    f.setPointSizeF(7.0);
    pt.setFont(f);
    const QFontMetrics fm(pt.font());
    auto label = [&](double v, double y, const QString& s) {
        pt.setPen(QColor(236, 245, 252, 220));
        const QRectF r(x - 4 - fm.horizontalAdvance(s), y - 6, fm.horizontalAdvance(s), 12);
        pt.drawText(r, Qt::AlignRight | Qt::AlignVCenter, s);
        Q_UNUSED(v);
    };
    label(1.0, top, QStringLiteral("%1 dBFS").arg(dbMax_, 0, 'f', 0));
    label(0.5, top + h / 2.0, QStringLiteral("%1").arg((dbMax_ + dbMin_) * 0.5f, 0, 'f', 0));
    label(0.0, top + h, QStringLiteral("%1").arg(dbMin_, 0, 'f', 0));
}

void WaterfallView::drawOverlay(QPainter& pt) {
    const QRect plot(0, 0, width(), height());
    if (plot.width() < 20 || plot.height() < 20) return;

    drawColorBar(pt);

    // 同频标记：频谱那边鼠标在哪，这里就是哪一列。
    // 颜色用近白而不是青：瀑布本身是青绿噪声底，青色虚线铺上去等于隐身。
    if (linkedActive_ && linkedT_ >= range_.lo && linkedT_ <= range_.hi) {
        QPen lp(QColor(226, 238, 248), 1, Qt::DashLine);
        QVector<qreal> pat{2, 4};
        lp.setDashPattern(pat);
        QColor c(226, 238, 248);
        c.setAlphaF(0.7f);
        lp.setColor(c);
        pt.setPen(lp);
        const double x = xOfT(linkedT_);
        pt.drawLine(QPointF(x, 0), QPointF(x, height()));
    }

    // 时间游标：整行亮线 + 左上角读数。挑中那一行的谱会同步画到频谱里（历史迹线）。
    if (timeCursorOn_ && timeCursorRow_ >= 0 && visibleRows_ > 0.f) {
        const double rowPx = double(height()) / std::max(1.0, double(visibleRows_));
        const double y = double(headRow_ - rowOffset_ - timeCursorRow_) * rowPx;
        if (y >= -1 && y <= height() + 1) {
            QPen tp(QColor(255, 214, 102), 1, Qt::SolidLine);
            QColor tc(255, 214, 102);
            tc.setAlphaF(0.85f);
            tp.setColor(tc);
            pt.setPen(tp);
            pt.drawLine(QPointF(0, y), QPointF(width(), y));

            if (axis_.valid()) {
                const double rowsPerSec = std::max(1, cfg_.rowsPerSecond);
                const double back = double(timeCursorBack_) / rowsPerSec;
                const QString s = QStringLiteral("回看 −%1 s").arg(back, 0, 'f', 2);
                QFont f = pt.font();
                f.setFamilies(QStringList{QStringLiteral("Cascadia Mono"),
                                          QStringLiteral("Consolas"),
                                          QStringLiteral("monospace")});
                f.setPointSizeF(7.5);
                pt.setFont(f);
                const QFontMetrics fm(pt.font());
                const QRectF box(6, std::clamp(y - 18.0, 2.0, double(height()) - 18),
                                 fm.horizontalAdvance(s) + 12, 16);
                pt.setPen(Qt::NoPen);
                pt.setBrush(QColor(6, 9, 12, 235));
                pt.drawRect(box);
                pt.setPen(QColor(255, 214, 102));
                pt.drawText(box, Qt::AlignCenter, s);
            }
        }
    }

    if (!hovering_ || !plot.contains(hoverPos_)) return;

    // 本地十字：竖线 + 横线，比同频标记更亮
    QPen hp(QColor(255, 255, 255), 1, Qt::DashLine);
    QVector<qreal> pat2{5, 3};
    hp.setDashPattern(pat2);
    QColor hc(255, 255, 255);
    hc.setAlphaF(0.8f);
    hp.setColor(hc);
    pt.setPen(hp);
    pt.drawLine(QPointF(hoverPos_.x(), 0), QPointF(hoverPos_.x(), height()));
    pt.drawLine(QPointF(0, hoverPos_.y()), QPointF(width(), hoverPos_.y()));

    // 读数：频率 + 相对现在的时间。时间口径与时间轴同源（可见行数 / 行速率），
    // 否则会出现"轴说 8 s、读数说 6 s"。
    const double t = tAtX(hoverPos_.x());
    const QString freq = axis_.valid() ? fmtHz(axis_.frequencyOfT(t)) : QStringLiteral("—");
    const double rowsPerSec = std::max(1, cfg_.rowsPerSecond);
    const double back = (1.0 - double(hoverPos_.y()) / std::max(1, height())) *
                        double(visibleRows_) / rowsPerSec;
    const QString when = back < 0.05 ? QStringLiteral("现在")
                                     : QStringLiteral("−%1 s").arg(back, 0, 'f', 2);
    const QString text = QStringLiteral("%1   %2").arg(freq, when);

    QFont f = pt.font();
    f.setFamilies(QStringList{QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"),
                              QStringLiteral("monospace")});
    f.setPointSizeF(7.5);
    pt.setFont(f);
    const QFontMetrics fm(pt.font());
    const int w = fm.horizontalAdvance(text) + 12;
    const int h = 16;
    double bx = hoverPos_.x() + 12;
    double by = hoverPos_.y() + 12;
    if (bx + w > width() - 2) bx = hoverPos_.x() - 12 - w;
    if (by + h > height() - 2) by = hoverPos_.y() - 12 - h;
    bx = std::max(2.0, bx);
    by = std::max(2.0, by);
    const QRectF box(bx, by, w, h);
    pt.setPen(Qt::NoPen);
    pt.setBrush(QColor(6, 9, 12, 235));
    pt.drawRect(box);
    pt.setPen(QColor(236, 245, 252));
    pt.drawText(box, Qt::AlignCenter, text);
}

// 屏幕 y → 绝对行号：顶部是最新（headRow_ - rowOffset_），每行占 height/visibleRows 像素。
// visibleRows_ 为 0（还没出过行）时返回 -1，调用方据此忽略手势。
int64_t WaterfallView::rowAtY(int y) const {
    if (visibleRows_ <= 0.f || headRow_ <= 0) return -1;
    const double rowPx = double(height()) / std::max(1.0, double(visibleRows_));
    const int64_t idx = int64_t(std::clamp(y, 0, std::max(0, height() - 1)) / std::max(1e-6, rowPx));
    return headRow_ - rowOffset_ - idx;
}

void WaterfallView::setTimeCursor(int64_t row) {
    if (row < 0) {
        clearTimeCursor();
        return;
    }
    timeCursorOn_ = true;
    timeCursorRow_ = row;
    timeCursorBack_ = int(headRow_ - rowOffset_ - row);
    // 只往上报"往回多少行"：绝对行号在两个控件里各算各的（渲染器 head 与窗口 rowsEmitted_
    // 不必逐行相等），差个十几行就会让瀑布说 −3.43 s、频谱说 −3.15 s。
    emit timeCursorMoved(timeCursorBack_, true);
    if (onTimeCursorMoved) onTimeCursorMoved(timeCursorBack_, true);
    update();
    if (overlay_) {
        overlay_->show();
        overlay_->raise();
        overlay_->update();
    }
}

void WaterfallView::clearTimeCursor() {
    if (!timeCursorOn_) return;
    timeCursorOn_ = false;
    timeCursorRow_ = -1;
    emit timeCursorMoved(0, false);
    if (onTimeCursorMoved) onTimeCursorMoved(0, false);
    update();
    if (overlay_ && !hovering_ && !linkedActive_ && !colorBar_) overlay_->hide();
    else if (overlay_) overlay_->update();
}

// 瀑布上的频率手势：左键横拖缩放、中键横拖平移、Esc 撤销。
// 滚轮已经被时间回看占住（文档 3.x），所以缩放只能走拖动，别在这里抢 wheel。
// 右键留给时间游标：挑一行看它当时的谱。
void WaterfallView::mousePressEvent(QMouseEvent* e) {
    pressPos_ = e->pos();
    pressRange_ = range_;
    if (e->button() == Qt::LeftButton) {
        zoomDrag_ = true;
        emit userGestureBegan();
    } else if (e->button() == Qt::MiddleButton) {
        panDrag_ = true;
        setCursor(Qt::SizeHorCursor);
        emit userGestureBegan();
    } else if (e->button() == Qt::RightButton) {
        timeDrag_ = true;
        setTimeCursor(rowAtY(e->pos().y()));
    }
    QOpenGLWidget::mousePressEvent(e);
}

void WaterfallView::mouseMoveEvent(QMouseEvent* e) {
    hovering_ = true;
    hoverPos_ = e->pos();
    if (timeDrag_) {
        setTimeCursor(rowAtY(e->pos().y()));
        return;
    }
    // 拖动时不发同频标记：那会把频谱的竖线甩得到处跑
    if (!zoomDrag_ && !panDrag_) {
        emit cursorMoved(tAtX(e->pos().x()), true);
        if (onCursorMoved) onCursorMoved(tAtX(e->pos().x()), true);
    }
    update();
    if (overlay_ && overlay_->isVisible()) overlay_->update();

    const double w = std::max(1, width());
    const double dx = double(e->pos().x() - pressPos_.x());
    if (zoomDrag_ && std::abs(dx) >= 4.0) {
        const double anchor = pressRange_.lo +
                              std::clamp(pressPos_.x() / w, 0.0, 1.0) * pressRange_.span();
        const ss::ViewRange r =
            ss::zoomed(pressRange_, anchor, std::pow(2.0, dx / 100.0), minSpan_);
        if (!(r == range_)) {
            range_ = r;
            emit viewRangeChanged(r);
        if (onViewRangeChanged) onViewRangeChanged(r);
            update();
        }
        setCursor(Qt::SizeHorCursor);
    } else if (panDrag_) {
        const ss::ViewRange r = ss::panned(pressRange_, -dx / w * pressRange_.span());
        if (!(r == range_)) {
            range_ = r;
            emit viewRangeChanged(r);
        if (onViewRangeChanged) onViewRangeChanged(r);
            update();
        }
    }
    QOpenGLWidget::mouseMoveEvent(e);
}

void WaterfallView::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) zoomDrag_ = false;
    if (e->button() == Qt::MiddleButton) panDrag_ = false;
    if (e->button() == Qt::RightButton) timeDrag_ = false;
    unsetCursor();
    QOpenGLWidget::mouseReleaseEvent(e);
}

void WaterfallView::leaveEvent(QEvent* e) {
    hovering_ = false;
    if (overlay_) overlay_->hide();
    update();
    emit cursorMoved(0.0, false);
    if (onCursorMoved) onCursorMoved(0.0, false);
    QOpenGLWidget::leaveEvent(e);
}

void WaterfallView::resizeEvent(QResizeEvent* e) {
    QOpenGLWidget::resizeEvent(e);
    if (overlay_) {
        overlay_->setGeometry(rect());
        overlay_->raise();
    }
}

void WaterfallView::keyPressEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Escape && timeCursorOn_) {
        clearTimeCursor();
        return;
    }
    if (e->key() == Qt::Key_Escape && (zoomDrag_ || panDrag_)) {
        zoomDrag_ = false;
        panDrag_ = false;
        range_ = pressRange_;
        unsetCursor();
        emit viewRangeChanged(range_);
    if (onViewRangeChanged) onViewRangeChanged(range_);
        update();
        return;
    }
    QOpenGLWidget::keyPressEvent(e);
}

void WaterfallView::wheelEvent(QWheelEvent* e) {
    const int notches = e->angleDelta().y() / 120;
    if (notches == 0 || headRow_ <= 0) {
        e->ignore();
        return;
    }
    const int64_t step = std::max<int64_t>(1, int64_t(visibleRows_ / 20.0));
    setRowOffset(rowOffset_ + int64_t(notches) * step);
    emit historyOffsetChanged(rowOffset_);
    if (onHistoryOffsetChanged) onHistoryOffsetChanged(rowOffset_);
    e->accept();
}

// 双击回到当前播放位置（文档 3.x：复位视图 / 回到当前时间）
void WaterfallView::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) {
        QOpenGLWidget::mouseDoubleClickEvent(e);
        return;
    }
    setRowOffset(0);
    emit historyOffsetChanged(0);
    emit returnToLiveRequested();
    if (onHistoryOffsetChanged) onHistoryOffsetChanged(0);
    if (onReturnToLiveRequested) onReturnToLiveRequested();
    e->accept();
}

double WaterfallView::historySecondsShown() const {
    return double(visibleRows_) / std::max(1, cfg_.rowsPerSecond);
}

int WaterfallView::takeSwappedFrames() {
    const int n = swapped_;
    swapped_ = 0;
    return n;
}

void WaterfallView::paintGL() {
    if (glFailed_) return;   // 上下文都没建起来，Qt 会给这块涂背景色
    if (!glReady_) {
        glClearColor(0.043f, 0.059f, 0.078f, 1.f);   // #0B0F14
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }
    const auto p = drawParams();

    // 混用原生 GL 与 QPainter 的官方姿势：先把原生那段包在 begin/endNativePainting 里，
    // Qt 负责存取自己需要的 GL 状态。少了这一对，QPainter 的文字会画成一团黑块
    // （字形缓存纹理撞上我们绑在 0 号单元上的纹理数组）。
    QPainter pt(this);
    pt.beginNativePainting();
    glViewport(0, 0, p.widthPx, p.heightPx);
    glClearColor(0.043f, 0.059f, 0.078f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    const int lvl = gl_->draw(p);
    pt.endNativePainting();

    // fps 口径：只有真的推进了新行才算一帧。叠加层可见时 Qt 会为合成多触发一次
    // 绘制（frameSwapped 也跟着多一次），直接按 swap 计数会虚报成 120 fps。
    if (headRow_ != countedRow_) {
        countedRow_ = headRow_;
        ++swapped_;
    }

    const float vr = gl_->visibleRows();
    const bool levelMoved = (lvl != chosenLevel_);
    chosenLevel_ = lvl;
    visibleRows_ = vr;
    if (levelMoved) emit levelChanged();

    // 叠在 GL 画面之上的绘制交给独立的透明子控件（见 WaterfallOverlay 的注释：
    // 直接在 GL 上用 QPainter 写字，字形会碎成噪点）。
    const bool wantOverlay = hovering_ || linkedActive_ || colorBar_ || timeCursorOn_;
    if (overlay_) {
        if (wantOverlay) {
            if (!overlay_->isVisible()) overlay_->show();
            overlay_->raise();
            overlay_->update();
        } else if (overlay_->isVisible()) {
            overlay_->hide();
        }
    }
}

bool WaterfallView::saveSnapshot(const QString& path, QString* err) {
    if (!glReady_) {
        if (err) *err = QStringLiteral("GL 未就绪");
        return false;
    }
    makeCurrent();
    const auto p = drawParams();
    glViewport(0, 0, p.widthPx, p.heightPx);
    glClearColor(0.043f, 0.059f, 0.078f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    gl_->draw(p);
    glFinish();

    std::vector<uint8_t> px;
    const bool ok = gl_->readPixels(p.widthPx, p.heightPx, px);
    doneCurrent();
    if (!ok) {
        if (err) *err = QStringLiteral("glReadPixels 失败");
        return false;
    }

    QImage img(p.widthPx, p.heightPx, QImage::Format_RGBA8888);
    for (int y = 0; y < p.heightPx; ++y)
        std::memcpy(img.scanLine(y), px.data() + size_t(y) * size_t(p.widthPx) * 4,
                    size_t(p.widthPx) * 4);

    // 右下角落款：截图脱离窗口后仍能看出是什么、什么时间、什么参数
    {
        QPainter pt(&img);
        pt.setRenderHint(QPainter::Antialiasing, true);
        const int pad = int(10 * devicePixelRatio());
        QFont f = pt.font();
        f.setPointSizeF(8.5 * devicePixelRatio());
        pt.setFont(f);
        const QString stamp = QStringLiteral("SpectraScope  ·  %1 列  ·  %2 行/s  ·  跨度 %3 s")
                                  .arg(cfg_.columns)
                                  .arg(displayRps_ > 0 ? displayRps_ : cfg_.rowsPerSecond)
                                  .arg(historySecondsShown(), 0, 'f', 1);
        const QRect box = pt.fontMetrics().boundingRect(stamp).adjusted(-6, -3, 6, 3);
        const QPoint at(p.widthPx - pad - box.width(), p.heightPx - pad - box.height());
        pt.fillRect(box.translated(at), QColor(11, 15, 20, 190));
        pt.setPen(QColor(159, 178, 196));
        pt.drawText(box.translated(at), Qt::AlignCenter, stamp);
    }

    if (!img.save(path, "PNG")) {
        if (err) *err = QStringLiteral("PNG 写盘失败: %1").arg(path);
        return false;
    }
    return true;
}
