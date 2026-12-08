// 幅度直方图（数据健康卡片里的那张小图）。
//
// 只负责把 DataHealth 给的 64 个占比画成柱：横轴 |x| ∈ [0,1]（0 dBFS 在最右），
// 纵轴按最大桶归一。为什么不做成 dB 横轴：这张图的用处是"一眼看出有没有贴顶、
// 有没有堆在中间"，线性幅度最直观——贴顶的会在最右侧长出一根柱子。
#pragma once

#include <QWidget>

#include "dsp/DataHealth.hpp"

class HealthHistogram : public QWidget {
    Q_OBJECT
public:
    explicit HealthHistogram(QWidget* parent = nullptr);

    void setSnapshot(const ss::HealthSnapshot& s);
    void clear();
    bool hasData() const { return has_; }
    QSize sizeHint() const override { return QSize(280, 56); }

protected:
    void paintEvent(QPaintEvent* e) override;

private:
    ss::HealthSnapshot snap_;
    bool has_ = false;
};
