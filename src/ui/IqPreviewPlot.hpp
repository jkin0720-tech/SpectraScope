// 前 1024 个样本的 I/Q 波形（导入检查对话框里的那张图）。
//
// 为什么值得单独画一张：样点类型是靠猜的时候（raw 无元数据），只看"峰值/RMS 两个数"
// 很难判断猜得对不对——真实 IQ 的 I 与 Q 幅度相近、围绕 0 对称；把 ci16 当 cf32 读，
// 波形会变成贴顶的方波；把 cf32 当 ci16 读，几乎是平线。这些形状用眼睛一秒就认出来了。
//
// 两种视角共用一份数据：时域（I 与 Q 两条折线）与复平面散点（看是否退化成一条直线，
// 即"实信号被当复信号读"的典型症状）。
#pragma once

#include <QWidget>

#include <cstdint>
#include <vector>

class IqPreviewPlot : public QWidget {
    Q_OBJECT
public:
    explicit IqPreviewPlot(QWidget* parent = nullptr);

    // complex = I/Q 交错（2 float/样本）；real = 单路
    void setData(std::vector<float> iq, int64_t samples, bool complex);
    void clear();
    void setScatterMode(bool on);
    bool scatterMode() const { return scatter_; }
    bool hasData() const { return !data_.empty(); }

    QSize sizeHint() const override { return QSize(420, 240); }

protected:
    void paintEvent(QPaintEvent* e) override;

private:
    void paintTrace(QPainter& p, const QRectF& r);
    void paintScatter(QPainter& p, const QRectF& r);

    std::vector<float> data_;
    int64_t samples_ = 0;
    bool complex_ = false;
    bool scatter_ = false;
};
