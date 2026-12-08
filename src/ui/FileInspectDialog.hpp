// 导入检查对话框：打开文件之前先"看一眼"——波形 + 统计 + 类型下拉。
//
// 解决的是 raw 文件那个老问题：没有元数据时类型只能猜（默认 ci16），猜错了照样能播，
// 只是画出来是垃圾。以前只有文件卡上一行黄字（"峰值 x dBFS / RMS y dBFS"），
// 数字对不对得靠经验；这里把前 1024 个样本画成波形，形状不对一眼就能换类型重看。
//
// 对话框自己重新体检（不回调 ScopeWindow）：换类型 → 重新 probe → 刷新图和统计，
// 逻辑闭环在一处，ScopeWindow 只负责"用户点了打开就用这个类型开"。
#pragma once

#include <QDialog>

#include "core/FileProbe.hpp"

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class IqPreviewPlot;

class FileInspectDialog : public QDialog {
    Q_OBJECT
public:
    explicit FileInspectDialog(QWidget* parent = nullptr);

    // 打开一个文件（内部调 ss::probeFile，失败就弹错误并禁用"打开"按钮）
    bool loadFile(const QString& path);
    // 用户在对话框里选的类型（"打开"时用）
    ss::SampleType chosenType() const;
    bool typeWasChangedByUser() const { return userPicked_ && chosenType() != initialType_; }
    // 采样率 / 中心频率：没手填就沿用文件里的（raw 无元数据时是 1 MS/s 的占位值）
    double chosenRateHz() const;
    double chosenCenterHz() const;
    bool paramsChangedByUser() const { return rateTouched_ || centerTouched_; }
    // 结果给命令行/测试用
    const ss::FileProbeResult& result() const { return res_; }
    // 复平面散点 / 时域波形（--inspect-scatter 截图、测试都用它，按钮互斥状态一起改）
    void setScatterMode(bool on);
    // 命令行/测试直接填参数（模拟用户手填，但控件仍是可编辑状态）
    void setParams(double rateHz, double centerHz);

private:
    void rebuild(bool keepChoice);
    void refreshUi();
    void syncParamInputs();

    QString path_;
    ss::FileProbeResult res_;
    ss::SampleType initialType_ = ss::SampleType::CI16;
    bool userPicked_ = false;
    bool rateTouched_ = false;      // 用户改过采样率（refreshUi 不再用文件里的值覆盖输入框）
    bool centerTouched_ = false;

    IqPreviewPlot* plot_ = nullptr;
    QComboBox* cbType_ = nullptr;
    QDoubleSpinBox* spinRate_ = nullptr;     // 单位 MHz
    QDoubleSpinBox* spinCenter_ = nullptr;   // 单位 MHz
    QLabel* lblVerdict_ = nullptr;
    QLabel* lblMeta_ = nullptr;
    QLabel* lblStats_ = nullptr;
    QLabel* lblWarn_ = nullptr;
    QPushButton* btnOpen_ = nullptr;
    QPushButton* btnScatter_ = nullptr;
};
