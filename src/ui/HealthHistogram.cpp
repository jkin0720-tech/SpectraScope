#include "ui/HealthHistogram.hpp"

#include <QPainter>
#include <QPaintEvent>

#include <algorithm>
#include <cmath>

#include "ui/Theme.hpp"

namespace {
using namespace ss::theme;
}  // namespace

HealthHistogram::HealthHistogram(QWidget* parent) : QWidget(parent) {
    setMinimumHeight(56);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void HealthHistogram::setSnapshot(const ss::HealthSnapshot& s) {
    snap_ = s;
    has_ = s.samples > 0;
    update();
}

void HealthHistogram::clear() {
    snap_ = ss::HealthSnapshot{};
    has_ = false;
    update();
}

void HealthHistogram::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);
    const QRectF r = rect().adjusted(0.5, 0.5, -0.5, -0.5);
    p.fillRect(r, plotBg());
    p.setPen(QPen(lineSubtle(), 1));
    p.drawRect(r);

    if (!has_) {
        p.setPen(textTertiary());
        p.drawText(r, Qt::AlignCenter, QStringLiteral("等数据…"));
        return;
    }

    // 一个柱子都不许超过最大桶：低电平信号的分布往往差几十倍，
    // 不归一就只剩最左边一根针，看不出形状。
    double maxV = 0.0;
    for (int k = 0; k < ss::kHealthBuckets; ++k) maxV = std::max(maxV, snap_.hist[k]);
    if (maxV <= 0.0) return;

    const double w = r.width();
    const double h = r.height() - 12.0;   // 底下留 12 px 画刻度
    const double bw = w / double(ss::kHealthBuckets);
    for (int k = 0; k < ss::kHealthBuckets; ++k) {
        const double frac = snap_.hist[k] / maxV;
        if (frac <= 0.0) continue;
        // 开方压缩：小桶也留得下眼睛能看见的高度，否则弱分布全是 1 px 的刺
        const double bh = h * std::sqrt(frac);
        // 最后一桶 = 贴顶（|x| ≥ 63/64），削波时涂红，其余用强调色
        const bool top = (k == ss::kHealthBuckets - 1);
        p.fillRect(QRectF(r.left() + k * bw, r.top() + (h - bh), std::max(1.0, bw - 0.5), bh),
                   top && snap_.clipping ? danger() : accent());
    }

    p.setPen(textTertiary());
    QFont f = p.font();
    f.setPointSizeF(std::max(6.0, f.pointSizeF() - 1.5));
    p.setFont(f);
    const double ty = r.top() + h + 1;
    p.drawText(QRectF(r.left() + 2, ty, 40, 11), Qt::AlignLeft, QStringLiteral("−∞"));
    p.drawText(QRectF(r.left() + w * 0.5 - 20, ty, 40, 11), Qt::AlignCenter,
               QStringLiteral("-6 dB"));
    p.drawText(QRectF(r.right() - 42, ty, 40, 11), Qt::AlignRight, QStringLiteral("0"));
}
