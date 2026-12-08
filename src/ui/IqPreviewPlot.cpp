#include "ui/IqPreviewPlot.hpp"

#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>

#include <algorithm>
#include <cmath>

#include "ui/Theme.hpp"

namespace {
using namespace ss::theme;
constexpr int kPadL = 46;   // 左边留给幅度刻度
constexpr int kPadR = 10;
constexpr int kPadT = 10;
constexpr int kPadB = 22;   // 底下留样本序号
}  // namespace

IqPreviewPlot::IqPreviewPlot(QWidget* parent) : QWidget(parent) {
    setMinimumHeight(200);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void IqPreviewPlot::setData(std::vector<float> iq, int64_t samples, bool complex) {
    data_ = std::move(iq);
    samples_ = samples;
    complex_ = complex;
    update();
}

void IqPreviewPlot::clear() {
    data_.clear();
    samples_ = 0;
    update();
}

void IqPreviewPlot::setScatterMode(bool on) {
    scatter_ = on;
    update();
}

void IqPreviewPlot::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF all = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.fillRect(all, plotBg());
    p.setPen(QPen(lineSubtle(), 1));
    p.drawRect(all);

    const QRectF r(all.left() + kPadL, all.top() + kPadT, all.width() - kPadL - kPadR,
                   all.height() - kPadT - kPadB);

    if (data_.empty() || samples_ <= 0) {
        p.setPen(textTertiary());
        p.drawText(all, Qt::AlignCenter, QStringLiteral("没有样本可看"));
        return;
    }
    if (scatter_) {
        paintScatter(p, r);
    } else {
        paintTrace(p, r);
    }
}

void IqPreviewPlot::paintTrace(QPainter& p, const QRectF& r) {
    const int64_t per = complex_ ? 2 : 1;
    const int64_t n = std::min<int64_t>(samples_, int64_t(data_.size()) / per);
    if (n <= 1) return;

    // 峰值决定纵轴：真实 IQ 多半在 ±0.3 上下，猜错时会顶到 ±1
    double m = 1e-6;
    for (int64_t k = 0; k < n; ++k) m = std::max(m, std::abs(double(data_[size_t(k * per)])));

    p.setPen(QPen(gridMajor(), 1, Qt::DotLine));
    for (int i = 1; i < 4; ++i) {
        const double y = r.top() + r.height() * i / 4.0;
        p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
    }
    const double y0 = r.center().y();
    p.setPen(QPen(lineStrong(), 1));
    p.drawLine(QPointF(r.left(), y0), QPointF(r.right(), y0));

    auto yOf = [&](double v) { return y0 - v / m * (r.height() * 0.46); };

    const double dx = r.width() / double(n - 1);
    QPainterPath pi, pq;
    for (int64_t k = 0; k < n; ++k) {
        const double x = r.left() + dx * double(k);
        const double iv = double(data_[size_t(k * per)]);
        if (k == 0) pi.moveTo(x, yOf(iv));
        else pi.lineTo(x, yOf(iv));
    }
    p.setPen(QPen(accent(), 1.2));
    p.drawPath(pi);

    if (complex_) {
        for (int64_t k = 0; k < n; ++k) {
            const double v = double(data_[size_t(k * per + 1)]);
            m = std::max(m, std::abs(v));   // 只影响 Q 的极点，量程以 I 为准更稳
        }
        for (int64_t k = 0; k < n; ++k) {
            const double x = r.left() + dx * double(k);
            const double v = double(data_[size_t(k * per + 1)]);
            if (k == 0) pq.moveTo(x, yOf(v));
            else pq.lineTo(x, yOf(v));
        }
        p.setPen(QPen(accentTeal(), 1.2));
        p.drawPath(pq);
    }

    // 刻度与图例
    QFont f = p.font();
    f.setPointSizeF(std::max(6.5, f.pointSizeF() - 1.5));
    p.setFont(f);
    p.setPen(textTertiary());
    p.drawText(QRectF(2, yOf(m) - 6, kPadL - 6, 12), Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1").arg(+m, 0, 'f', 2));
    p.drawText(QRectF(2, yOf(-m) - 6, kPadL - 6, 12), Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1").arg(-m, 0, 'f', 2));
    p.drawText(QRectF(2, y0 - 6, kPadL - 6, 12), Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("0"));
    p.drawText(QRectF(r.left(), r.bottom() + 3, r.width(), 12), Qt::AlignLeft,
               QStringLiteral("0"));
    p.drawText(QRectF(r.left(), r.bottom() + 3, r.width(), 12), Qt::AlignRight,
               QStringLiteral("%1 样本").arg(n));

    p.setPen(accent());
    p.drawText(QRectF(r.left() + 6, r.top() + 2, 40, 12), Qt::AlignLeft,
               complex_ ? QStringLiteral("I") : QStringLiteral("x"));
    if (complex_) {
        p.setPen(accentTeal());
        p.drawText(QRectF(r.left() + 24, r.top() + 2, 40, 12), Qt::AlignLeft,
                   QStringLiteral("Q"));
    }
}

void IqPreviewPlot::paintScatter(QPainter& p, const QRectF& r) {
    const int64_t per = complex_ ? 2 : 1;
    const int64_t n = std::min<int64_t>(samples_, int64_t(data_.size()) / per);
    if (n <= 0) return;

    double m = 1e-6;
    for (float v : data_) m = std::max(m, std::abs(double(v)));
    m *= 1.1;

    const double side = std::min(r.width(), r.height());
    const QRectF sq(r.center().x() - side / 2, r.center().y() - side / 2, side, side);
    p.setPen(QPen(gridMajor(), 1, Qt::DotLine));
    p.drawLine(QPointF(sq.left(), sq.center().y()), QPointF(sq.right(), sq.center().y()));
    p.drawLine(QPointF(sq.center().x(), sq.top()), QPointF(sq.center().x(), sq.bottom()));
    p.setPen(QPen(lineSubtle(), 1));
    p.drawRect(sq);

    auto mapX = [&](double v) { return sq.center().x() + v / m * (side * 0.5); };
    auto mapY = [&](double v) { return sq.center().y() - v / m * (side * 0.5); };

    p.setPen(Qt::NoPen);
    p.setBrush(accent());
    for (int64_t k = 0; k < n; ++k) {
        const double iv = double(data_[size_t(k * per)]);
        const double qv = per == 2 ? double(data_[size_t(k * 2 + 1)]) : 0.0;
        p.drawEllipse(QPointF(mapX(iv), mapY(qv)), 1.2, 1.2);
    }
    p.setBrush(Qt::NoBrush);

    QFont f = p.font();
    f.setPointSizeF(std::max(6.5, f.pointSizeF() - 1.5));
    p.setFont(f);
    p.setPen(textTertiary());
    p.drawText(QRectF(r.left(), r.bottom() + 3, r.width(), 12), Qt::AlignLeft,
               QStringLiteral("横轴 I / 纵轴 Q（±%1）").arg(m, 0, 'f', 2));
}
