#include "ui/SoftwareWaterfallView.hpp"

#include <QFont>
#include <QFontMetrics>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>

#include <algorithm>
#include <cstdio>
#include <cmath>

#include "ui/Theme.hpp"

namespace {

QString fmtHz(double hz) {
    const double a = std::abs(hz);
    if (a >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', 6);
    if (a >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', 3);
    if (a >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', 3);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 1);
}

QFont monoFont(double pt) {
    QFont f;
    f.setFamilies(QStringList{QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"),
                              QStringLiteral("monospace")});
    f.setPointSizeF(pt);
    return f;
}

}  // namespace

SoftwareWaterfallView::SoftwareWaterfallView(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    rebuildLut();
    rebuildRing();
}

void SoftwareWaterfallView::rebuildLut() {
    // 与 WaterfallRenderer::buildLut 同一组停靠点（Turbo 近似），否则同一个信号在
    // 两套后端上颜色不一样，截图对比时会以为数据变了。
    struct Stop {
        float t, r, g, b;
    };
    static const Stop stops[] = {
        {0.00f, 0.19f, 0.07f, 0.23f}, {0.25f, 0.10f, 0.55f, 0.85f}, {0.50f, 0.15f, 0.83f, 0.45f},
        {0.75f, 0.98f, 0.82f, 0.15f}, {1.00f, 0.95f, 0.25f, 0.10f},
    };
    lut_.resize(256);
    for (int i = 0; i < 256; ++i) {
        const float t = float(i) / 255.0f;
        int s = 0;
        while (s + 2 < int(sizeof(stops) / sizeof(stops[0])) && t > stops[s + 1].t) ++s;
        const Stop& a = stops[s];
        const Stop& b = stops[s + 1];
        const float k = (t - a.t) / std::max(1e-6f, b.t - a.t);
        lut_[i] = qRgb(int(std::lround(255 * (a.r + (b.r - a.r) * k))),
                       int(std::lround(255 * (a.g + (b.g - a.g) * k))),
                       int(std::lround(255 * (a.b + (b.b - a.b) * k))));
    }
}

void SoftwareWaterfallView::rebuildRing() {
    columns_ = std::clamp(cfg_.columns, 64, 8192);
    const int64_t want = int64_t(displayHistorySec_) * std::max(1, cfg_.rowsPerSecond);
    capacity_ = int(std::clamp<int64_t>(want, 1, 36000));   // 36000 行 ≈ 73 MB（2048 列）
    ring_.assign(size_t(capacity_) * size_t(columns_), 0);
    tmpRow_.assign(size_t(columns_), 0);
    tmpSum_.assign(size_t(columns_), 0);
    headRow_ = 0;
    rowOffset_ = 0;
    clearRow_ = 0;
    nextTrimRow_ = 0;
}

void SoftwareWaterfallView::setConfig(const Config& c) {
    const bool sizeChanged = c.columns != cfg_.columns || c.rowsPerSecond != cfg_.rowsPerSecond;
    cfg_ = c;
    if (displayHistorySec_ <= 0 || displayHistorySec_ > cfg_.historySeconds)
        displayHistorySec_ = std::min(60, cfg_.historySeconds);
    if (sizeChanged || ring_.empty()) rebuildRing();
    update();
}

void SoftwareWaterfallView::setHistorySeconds(int s) {
    const int cap = std::max(1, cfg_.historySeconds);
    const int want = std::clamp(s, 1, cap);
    if (want == displayHistorySec_) return;
    displayHistorySec_ = want;
    // 容量变了要重开环形缓冲（GL 版是预分配 600 s，只改显示窗口；这边为了省内存按需分配）
    rebuildRing();
}

void SoftwareWaterfallView::pushRow(const uint8_t* row) {
    if (!row || ring_.empty()) return;
    const size_t idx = size_t(headRow_ % capacity_);
    std::memcpy(&ring_[idx * size_t(columns_)], row, size_t(columns_));
    ++headRow_;

    if (trimAtCap_) {
        if (nextTrimRow_ <= 0) nextTrimRow_ = capacity_;
        if (headRow_ >= nextTrimRow_) {
            clearRow_ = headRow_;
            nextTrimRow_ = headRow_ + capacity_;
        }
    }
    if (rowOffset_ > 0) {
        ++rowOffset_;   // 回看时保持视野不动
        if (rowOffset_ > capacity_) rowOffset_ = capacity_;
    }
    update();
}

void SoftwareWaterfallView::clearHistory() {
    std::fill(ring_.begin(), ring_.end(), uint8_t(0));
    headRow_ = 0;
    rowOffset_ = 0;
    clearRow_ = 0;
    nextTrimRow_ = 0;
    update();
}

void SoftwareWaterfallView::setTrimAtCapacity(bool on) {
    if (trimAtCap_ == on) return;
    trimAtCap_ = on;
    clearRow_ = on ? headRow_ : 0;
    nextTrimRow_ = on ? headRow_ + capacity_ : 0;
    update();
}

void SoftwareWaterfallView::setRowOffset(int64_t rows) {
    rowOffset_ = std::clamp<int64_t>(rows, 0, std::max<int64_t>(0, capacity_ - 1));
    update();
}

void SoftwareWaterfallView::setViewRange(const ss::ViewRange& r) {
    if (r == range_) return;
    range_ = r;
    update();
}

void SoftwareWaterfallView::setFrequencyAxis(const ss::FreqAxis& ax) {
    axis_ = ax;
    update();
}

void SoftwareWaterfallView::setLinkedCursor(double t, bool active) {
    linkedT_ = t;
    linkedActive_ = active;
    update();
}

void SoftwareWaterfallView::setTimeCursor(int64_t row) {
    if (row < 0) {
        clearTimeCursor();
        return;
    }
    timeCursorOn_ = true;
    timeCursorRow_ = row;
    timeCursorBack_ = int(headRow_ - rowOffset_ - row);
    if (onTimeCursorMoved) onTimeCursorMoved(timeCursorBack_, true);
    update();
}

void SoftwareWaterfallView::clearTimeCursor() {
    if (!timeCursorOn_) return;
    timeCursorOn_ = false;
    timeCursorRow_ = -1;
    timeCursorBack_ = 0;
    if (onTimeCursorMoved) onTimeCursorMoved(0, false);
    update();
}

void SoftwareWaterfallView::setRowHeightPx(double px) {
    px = std::clamp(px, 0.0, 8.0);
    if (std::abs(px - rowHeightPx_) < 1e-9) return;
    rowHeightPx_ = px;
    update();
}

void SoftwareWaterfallView::setColorScale(float dbMin, float dbMax) {
    dbMin_ = dbMin;
    dbMax_ = dbMax;
    if (colorBar_) update();
}

void SoftwareWaterfallView::setColorBarVisible(bool on) {
    if (colorBar_ == on) return;
    colorBar_ = on;
    update();
}

double SoftwareWaterfallView::historySecondsShown() const {
    const double rps = std::max(1, displayRps_ > 0 ? displayRps_ : cfg_.rowsPerSecond);
    return double(visibleRows_) / rps;
}

int SoftwareWaterfallView::takeSwappedFrames() {
    const int n = swapped_;
    swapped_ = 0;
    return n;
}

bool SoftwareWaterfallView::saveSnapshot(const QString& path, QString* err) {
    const QPixmap pix = grab();
    if (!pix.save(path)) {
        if (err) *err = QStringLiteral("写不了 %1").arg(path);
        return false;
    }
    return true;
}

double SoftwareWaterfallView::tAtX(double x) const {
    const double w = std::max(1, width());
    return range_.lo + std::clamp(x / w, 0.0, 1.0) * range_.span();
}

int64_t SoftwareWaterfallView::rowAtY(int y) const {
    if (visibleRows_ <= 0.f || headRow_ <= 0) return -1;
    const double rowPx = double(height()) / std::max(1.0, double(visibleRows_));
    const int64_t idx = int64_t(std::clamp(y, 0, std::max(0, height() - 1)) / std::max(1e-6, rowPx));
    return headRow_ - rowOffset_ - idx;
}

void SoftwareWaterfallView::paintEvent(QPaintEvent*) {
    QPainter pt(this);
    pt.setRenderHint(QPainter::Antialiasing, false);
    pt.fillRect(rect(), ss::theme::plotBg());

    const int w = std::max(1, width());
    const int h = std::max(1, height());
    if (ring_.empty() || headRow_ <= 0) {
        visibleRows_ = 0.f;
        pt.setPen(ss::theme::textTertiary());
        pt.setFont(monoFont(8.0));
        pt.drawText(rect(), Qt::AlignCenter, QStringLiteral("等待数据…"));
        drawColorBar(pt);
        return;
    }

    // 可见行数：与 GL 版的 drawParams 同一套口径（历史没满时按实际行数、行高缩放优先）
    const int64_t avail = std::max<int64_t>(headRow_ - rowOffset_, 1);
    double want = double(capacity_);
    if (rowHeightPx_ > 0.5) want = double(h) / rowHeightPx_;
    const int64_t rows = std::clamp<int64_t>(int64_t(std::min<double>(double(avail), want)), 1, capacity_);
    visibleRows_ = float(rows);

    // 输出画布（复用）：Indexed8 + 色表，QPainter 只负责把 8 bit 索引映射成颜色
    if (frame_.width() != w || frame_.height() != h || frame_.format() != QImage::Format_Indexed8) {
        frame_ = QImage(w, h, QImage::Format_Indexed8);
        frame_.setColorTable(lut_);
    } else {
        frame_.setColorTable(lut_);
    }

    const double colLo = range_.lo * double(columns_);
    const double colSpan = std::max(1e-6, range_.span() * double(columns_));
    const double colsPerPx = colSpan / double(w);
    const double rowsPerPx = double(rows) / double(h);

    // 每像素最多合并 4 行：软件版没有金字塔，再多了帧时间撑不住（见文件头说明）。
    // 覆盖完整（rowsPerPx <= 4）时取平均，和 GL 版金字塔平均的观感一致；
    // 更密时只能稀疏采样，取最大，免得窄突发被采空。
    const int rowMerge = std::clamp(int(std::ceil(rowsPerPx)), 1, 4);
    const bool avgMerge = rowsPerPx <= double(rowMerge);
    const int64_t firstAbs = headRow_ - rowOffset_ - 1;   // 顶部是最新一行

    for (int y = 0; y < h; ++y) {
        uint8_t* dst = frame_.scanLine(y);
        const int64_t back0 = int64_t(std::floor(y * rowsPerPx));
        const int64_t back1 = std::max(back0 + 1, int64_t(std::ceil((y + 1) * rowsPerPx)));
        const int64_t step = std::max<int64_t>(1, (back1 - back0) / rowMerge);

        // 先把这几行按列合并成一行
        std::fill(tmpRow_.begin(), tmpRow_.end(), uint8_t(0));
        if (avgMerge) std::fill(tmpSum_.begin(), tmpSum_.end(), 0u);
        int merged = 0;
        for (int64_t b = back0; b < back1; b += step) {
            const int64_t abs = firstAbs - b;
            if (abs < 0 || abs < clearRow_) continue;
            const uint8_t* src = &ring_[size_t(abs % capacity_) * size_t(columns_)];
            ++merged;
            if (avgMerge) {
                for (int c = 0; c < columns_; ++c) tmpSum_[size_t(c)] += src[c];
            } else {
                for (int c = 0; c < columns_; ++c)
                    if (src[c] > tmpRow_[size_t(c)]) tmpRow_[size_t(c)] = src[c];
            }
        }

        if (merged == 0) {
            std::memset(dst, 0, size_t(w));
            continue;
        }
        if (avgMerge) {
            const uint32_t n = uint32_t(merged);
            for (int c = 0; c < columns_; ++c)
                tmpRow_[size_t(c)] = uint8_t((tmpSum_[size_t(c)] + n / 2) / n);
        }

        // 列方向：一列拉成多像素（放大）就直接取，压扁时取平均
        if (colsPerPx <= 1.0) {
            for (int x = 0; x < w; ++x) {
                int c = int(std::lround(colLo + (x + 0.5) * colsPerPx - 0.5));
                c = std::clamp(c, 0, columns_ - 1);
                dst[x] = tmpRow_[size_t(c)];
            }
        } else {
            for (int x = 0; x < w; ++x) {
                int c0 = int(std::floor(colLo + x * colsPerPx));
                int c1 = int(std::ceil(colLo + (x + 1) * colsPerPx));
                c0 = std::clamp(c0, 0, columns_ - 1);
                c1 = std::clamp(std::max(c1, c0 + 1), 1, columns_);
                // 列压缩同样取平均（GL 版这里是纹理线性过滤，等效）
                uint32_t sum = 0;
                for (int c = c0; c < c1; ++c) sum += tmpRow_[size_t(c)];
                dst[x] = uint8_t((sum + uint32_t(c1 - c0) / 2) / uint32_t(c1 - c0));
            }
        }
    }

    pt.drawImage(QPoint(0, 0), frame_);
    ++swapped_;

    // 叠层：同频竖线、时间游标、色条、悬停读数
    if (linkedActive_ && linkedT_ >= range_.lo && linkedT_ <= range_.hi) {
        const double x = (linkedT_ - range_.lo) / std::max(1e-12, range_.span()) * w;
        QPen lp(QColor(226, 238, 248, 180), 1, Qt::DashLine);
        pt.setPen(lp);
        pt.drawLine(QPointF(x, 0), QPointF(x, h));
    }

    if (timeCursorOn_ && visibleRows_ > 0.f) {
        const double y = double(headRow_ - rowOffset_ - timeCursorRow_) / double(visibleRows_) * h;
        if (y >= -1 && y <= h + 1) {
            pt.setPen(QPen(QColor(255, 214, 102, 220), 1));
            pt.drawLine(QPointF(0, y), QPointF(w, y));
        }
    }

    drawColorBar(pt);
    drawReadout(pt);
}

void SoftwareWaterfallView::drawColorBar(QPainter& pt) {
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

    pt.setPen(Qt::NoPen);
    pt.setBrush(QColor(6, 9, 12, 170));
    pt.drawRect(QRectF(x - 34, top - 14, barW + 38, h + 22));
    pt.setBrush(g);
    pt.drawRect(QRectF(x, top, barW, h));
    pt.setBrush(Qt::NoBrush);
    pt.setPen(QColor(255, 255, 255, 45));
    pt.drawRect(QRectF(x, top, barW, h));

    pt.setFont(monoFont(7.0));
    const QFontMetrics fm(pt.font());
    auto label = [&](double y, const QString& s) {
        pt.setPen(QColor(236, 245, 252, 220));
        const QRectF r(x - 4 - fm.horizontalAdvance(s), y - 6, fm.horizontalAdvance(s), 12);
        pt.drawText(r, Qt::AlignRight | Qt::AlignVCenter, s);
    };
    label(top, QStringLiteral("%1 dBFS").arg(dbMax_, 0, 'f', 0));
    label(top + h / 2.0, QStringLiteral("%1").arg((dbMax_ + dbMin_) * 0.5f, 0, 'f', 0));
    label(top + h, QStringLiteral("%1").arg(dbMin_, 0, 'f', 0));
}

void SoftwareWaterfallView::drawReadout(QPainter& pt) {
    if (!hovering_ || !rect().contains(hoverPos_)) return;
    const double t = tAtX(hoverPos_.x());
    const QString freq = axis_.valid() ? fmtHz(axis_.frequencyOfT(t)) : QStringLiteral("—");
    const double rps = std::max(1, displayRps_ > 0 ? displayRps_ : cfg_.rowsPerSecond);
    const double back = (1.0 - double(hoverPos_.y()) / std::max(1, height())) *
                        double(visibleRows_) / rps;
    const QString when = back < 0.05 ? QStringLiteral("现在")
                                     : QStringLiteral("−%1 s").arg(back, 0, 'f', 2);
    const QString text = QStringLiteral("%1   %2").arg(freq, when);

    pt.setFont(monoFont(7.5));
    const QFontMetrics fm(pt.font());
    const int w = fm.horizontalAdvance(text) + 12;
    const int hh = 16;
    double bx = hoverPos_.x() + 12;
    double by = hoverPos_.y() + 12;
    if (bx + w > width() - 2) bx = hoverPos_.x() - 12 - w;
    if (by + hh > height() - 2) by = hoverPos_.y() - 12 - hh;
    const QRectF box(std::max(2.0, bx), std::max(2.0, by), w, hh);
    pt.setPen(Qt::NoPen);
    pt.setBrush(QColor(6, 9, 12, 235));
    pt.drawRect(box);
    pt.setPen(QColor(236, 245, 252));
    pt.drawText(box, Qt::AlignCenter, text);
}

void SoftwareWaterfallView::wheelEvent(QWheelEvent* e) {
    if (e->angleDelta().y() == 0) {
        QWidget::wheelEvent(e);
        return;
    }
    const int64_t span = std::max<int64_t>(1, int64_t(visibleRows_));
    const int64_t stepRows = std::max<int64_t>(1, span / 20);
    const int64_t delta = int64_t(e->angleDelta().y() / 120) * stepRows;
    int64_t next = rowOffset_ + delta;   // 向上滚 = 往更早看（行偏移变大）
    next = std::clamp<int64_t>(next, 0, std::max<int64_t>(0, capacity_ - 1));
    if (next == rowOffset_) return;
    setRowOffset(next);
    if (onHistoryOffsetChanged) onHistoryOffsetChanged(next);
    e->accept();
}

void SoftwareWaterfallView::mousePressEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) {
        const int64_t row = rowAtY(e->pos().y());
        if (row >= 0) {
            // 右键挑行才是时间游标；左键拖动是缩放（见 mouseMoveEvent）
            zoomDrag_ = true;
            pressPos_ = e->pos();
            pressRange_ = range_;
            setCursor(Qt::SizeHorCursor);
        }
    } else if (e->button() == Qt::MiddleButton) {
        panDrag_ = true;
        pressPos_ = e->pos();
        pressRange_ = range_;
        setCursor(Qt::SizeHorCursor);
    } else if (e->button() == Qt::RightButton) {
        const int64_t row = rowAtY(e->pos().y());
        if (row >= 0) setTimeCursor(row);
    }
    QWidget::mousePressEvent(e);
}

void SoftwareWaterfallView::mouseMoveEvent(QMouseEvent* e) {
    hovering_ = true;
    hoverPos_ = e->pos();

    if (zoomDrag_) {
        const double dx = double(e->pos().x() - pressPos_.x());
        if (std::abs(dx) >= 4.0) {
            const double factor = std::pow(2.0, dx / 100.0);
            const double anchor = tAtX(pressPos_.x());
            const ss::ViewRange r = ss::zoomed(pressRange_, anchor, factor, minSpan_);
            if (!(r == range_)) {
                range_ = r;
                if (onViewRangeChanged) onViewRangeChanged(r);
            }
        }
    } else if (panDrag_) {
        const double dx = double(e->pos().x() - pressPos_.x());
        const double dT = -dx / std::max<qreal>(1, width()) * pressRange_.span();
        const ss::ViewRange r = ss::panned(pressRange_, dT);
        if (!(r == range_)) {
            range_ = r;
            if (onViewRangeChanged) onViewRangeChanged(r);
        }
    } else {
        if (onCursorMoved) onCursorMoved(tAtX(e->pos().x()), true);
    }
    update();
    QWidget::mouseMoveEvent(e);
}

void SoftwareWaterfallView::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) zoomDrag_ = false;
    if (e->button() == Qt::MiddleButton) panDrag_ = false;
    setCursor(Qt::CrossCursor);
    QWidget::mouseReleaseEvent(e);
}

void SoftwareWaterfallView::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) {
        zoomDrag_ = false;
        panDrag_ = false;
        range_ = ss::ViewRange{};
        if (onViewRangeChanged) onViewRangeChanged(range_);
        if (onReturnToLiveRequested) onReturnToLiveRequested();
        update();
    }
    QWidget::mouseDoubleClickEvent(e);
}

void SoftwareWaterfallView::leaveEvent(QEvent* e) {
    hovering_ = false;
    if (onCursorMoved) onCursorMoved(0.0, false);
    update();
    QWidget::leaveEvent(e);
}
