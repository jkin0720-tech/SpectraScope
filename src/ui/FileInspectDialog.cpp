#include "ui/FileInspectDialog.hpp"

#include <QAbstractSpinBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <cmath>

#include "ui/IqPreviewPlot.hpp"
#include "ui/Theme.hpp"

namespace {

QString typeName(ss::SampleType t) {
    const auto s = ss::SampleFormat::typeToSigMf(t);
    return s.empty() ? QStringLiteral("ri24") : QString::fromStdString(std::string(s));
}

QString fmtBytes(qint64 b) {
    if (b >= (qint64(1) << 30)) return QStringLiteral("%1 GB").arg(double(b) / (1 << 30), 0, 'f', 2);
    if (b >= (qint64(1) << 20)) return QStringLiteral("%1 MB").arg(double(b) / (1 << 20), 0, 'f', 1);
    if (b >= 1024) return QStringLiteral("%1 KB").arg(double(b) / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(b);
}

QString fmtHz(double hz) {
    if (hz >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', 6);
    if (hz >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', 3);
    if (hz >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', 3);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 0);
}

QString fmtDur(double s) {
    if (s >= 60.0) return QStringLiteral("%1 min").arg(s / 60.0, 0, 'f', 2);
    if (s >= 1.0) return QStringLiteral("%1 s").arg(s, 0, 'f', 3);
    return QStringLiteral("%1 ms").arg(s * 1000.0, 0, 'f', 1);
}

const ss::SampleType kTypes[] = {
    ss::SampleType::CI8,  ss::SampleType::CI16,   ss::SampleType::CI32,  ss::SampleType::CU8,
    ss::SampleType::CU16, ss::SampleType::CU32,   ss::SampleType::CF32,  ss::SampleType::CF64,
    ss::SampleType::RI8,  ss::SampleType::RU8,    ss::SampleType::RI16,  ss::SampleType::RU16,
    ss::SampleType::RI32, ss::SampleType::RU32,   ss::SampleType::RF32,  ss::SampleType::RF64,
    ss::SampleType::RI24,
};

}  // namespace

FileInspectDialog::FileInspectDialog(QWidget* parent) : QDialog(parent) {
    setWindowTitle(QStringLiteral("检查文件参数"));
    resize(860, 460);
    setObjectName(QStringLiteral("inspectDlg"));
    setStyleSheet(ss::theme::styleSheet());   // 与主窗口同一份：深色主题下不再是浅灰底白字

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(10);

    lblVerdict_ = new QLabel(this);
    lblVerdict_->setObjectName(QStringLiteral("inspectVerdict"));
    QFont vf = lblVerdict_->font();
    vf.setPointSizeF(vf.pointSizeF() + 1.2);
    vf.setBold(true);
    lblVerdict_->setFont(vf);
    lblVerdict_->setWordWrap(true);
    root->addWidget(lblVerdict_);

    auto* mid = new QHBoxLayout;
    mid->setSpacing(12);
    plot_ = new IqPreviewPlot(this);
    mid->addWidget(plot_, 1);

    auto* side = new QVBoxLayout;
    side->setSpacing(8);
    auto* typeRow = new QHBoxLayout;
    typeRow->setSpacing(6);
    auto* typeLbl = new QLabel(QStringLiteral("样点类型"), this);
    typeLbl->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::textSecondary().name()));
    typeRow->addWidget(typeLbl);
    cbType_ = new QComboBox(this);
    cbType_->setObjectName(QStringLiteral("inspectType"));
    for (ss::SampleType t : kTypes) cbType_->addItem(typeName(t), int(t));
    typeRow->addWidget(cbType_, 1);
    side->addLayout(typeRow);

    // 采样率 / 中心频率：raw 文件这两项没有出处，只能手填。填了就以它为准（时间轴、RBW、
    // 导出头都跟着走），不填就沿用文件里的值。单位固定 MHz——填 433.92 比 433920000 好敲。
    auto addParam = [this, side](const QString& text, const QString& obj, QDoubleSpinBox*& spin,
                                 double maxMhz, double step) {
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        auto* lb = new QLabel(text, this);
        lb->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::textSecondary().name()));
        lb->setFixedWidth(56);
        row->addWidget(lb);
        spin = new QDoubleSpinBox(this);
        spin->setObjectName(obj);
        spin->setDecimals(6);
        spin->setRange(0.0, maxMhz);
        spin->setSingleStep(step);
        spin->setSuffix(QStringLiteral(" MHz"));
        spin->setKeyboardTracking(false);
        // 不画上下箭头：深色 QSS 给 QSpinBox 设了背景/边框后，箭头对会退化成两个小点
        // （v3.4 踩过一次），这里直接去掉——填参数是敲数字，滚轮与键盘都还在
        spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        row->addWidget(spin, 1);
        side->addLayout(row);
    };
    addParam(QStringLiteral("采样率"), QStringLiteral("inspectRate"), spinRate_, 10000.0, 0.1);
    addParam(QStringLiteral("中心频率"), QStringLiteral("inspectCenter"), spinCenter_, 100000.0, 1.0);

    // 改了就记一笔：refreshUi 之后不再拿文件里的值把手填值盖回去
    connect(spinRate_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double) {
        rateTouched_ = true;
        refreshUi();
    });
    connect(spinCenter_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double) {
        centerTouched_ = true;
        refreshUi();
    });

    lblMeta_ = new QLabel(this);
    lblMeta_->setObjectName(QStringLiteral("inspectMeta"));
    // 对话框是临时窗口，主题色在构造时取一次就够（不像主窗口要随时换肤）
    lblMeta_->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::textSecondary().name()));
    lblMeta_->setTextFormat(Qt::PlainText);
    lblMeta_->setWordWrap(true);
    side->addWidget(lblMeta_);

    lblStats_ = new QLabel(this);
    lblStats_->setObjectName(QStringLiteral("inspectStats"));
    lblStats_->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::textPrimary().name()));
    lblStats_->setTextFormat(Qt::PlainText);
    lblStats_->setWordWrap(true);
    side->addWidget(lblStats_);
    side->addStretch(1);
    mid->addLayout(side, 0);
    root->addLayout(mid, 1);

    lblWarn_ = new QLabel(this);
    lblWarn_->setObjectName(QStringLiteral("inspectWarn"));
    lblWarn_->setWordWrap(true);
    lblWarn_->setTextFormat(Qt::PlainText);
    root->addWidget(lblWarn_);

    auto* row = new QHBoxLayout;
    auto* scatter = new QPushButton(QStringLiteral("复平面散点"), this);
    scatter->setCheckable(true);
    scatter->setObjectName(QStringLiteral("ghostBtn"));
    btnScatter_ = scatter;
    connect(scatter, &QPushButton::toggled, this, [this, scatter](bool on) {
        plot_->setScatterMode(on);
        scatter->setText(on ? QStringLiteral("时域波形") : QStringLiteral("复平面散点"));
    });
    row->addWidget(scatter);
    row->addStretch(1);

    auto* box = new QDialogButtonBox(this);
    btnOpen_ = box->addButton(QStringLiteral("用这个参数打开"), QDialogButtonBox::AcceptRole);
    box->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    connect(box, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    row->addWidget(box);
    root->addLayout(row);

    connect(cbType_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (!cbType_) return;
        userPicked_ = true;
        rebuild(true);
    });
}

void FileInspectDialog::setScatterMode(bool on) {
    if (btnScatter_) btnScatter_->setChecked(on);   // 走 toggled：图与按钮文案一起变
}

bool FileInspectDialog::loadFile(const QString& path) {
    path_.clear();
    res_ = ss::FileProbeResult{};
    std::string err;
    if (!ss::probeFile(path.toStdString(), ss::SampleType::CI16, false, res_, err)) {
        lblVerdict_->setText(QStringLiteral("打不开：%1").arg(QString::fromStdString(err)));
        lblVerdict_->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::danger().name()));
        if (btnOpen_) btnOpen_->setEnabled(false);
        if (plot_) plot_->clear();
        return false;
    }
    path_ = path;
    initialType_ = res_.fmt.type;
    userPicked_ = false;
    rateTouched_ = false;     // 换文件：手填值不继承
    centerTouched_ = false;
    {
        const QSignalBlocker blk(cbType_);
        const int idx = cbType_->findData(int(initialType_));
        if (idx >= 0) cbType_->setCurrentIndex(idx);
        // 元数据已经给出类型时不让改：改了只是自欺欺人
        cbType_->setEnabled(!res_.formatFromMeta);
    }
    refreshUi();
    return true;
}

ss::SampleType FileInspectDialog::chosenType() const {
    if (!cbType_) return ss::SampleType::CI16;
    return ss::SampleType(cbType_->currentData().toInt());
}

double FileInspectDialog::chosenRateHz() const {
    if (rateTouched_ && spinRate_) return spinRate_->value() * 1e6;
    return res_.sampleRateHz;
}

double FileInspectDialog::chosenCenterHz() const {
    if (centerTouched_ && spinCenter_) return spinCenter_->value() * 1e6;
    return res_.centerHz;
}

void FileInspectDialog::setParams(double rateHz, double centerHz) {
    if (spinRate_ && rateHz > 0) spinRate_->setValue(rateHz / 1e6);   // 走 valueChanged：touched 一起置上
    if (spinCenter_ && centerHz >= 0) spinCenter_->setValue(centerHz / 1e6);
}

// 把文件里的值填进输入框（只在用户没改过时填，否则会把刚敲的数字盖掉）
void FileInspectDialog::syncParamInputs() {
    const QSignalBlocker b1(spinRate_);
    const QSignalBlocker b2(spinCenter_);
    if (spinRate_ && !rateTouched_) spinRate_->setValue(res_.sampleRateHz / 1e6);
    if (spinCenter_ && !centerTouched_) spinCenter_->setValue(res_.centerHz / 1e6);
}

void FileInspectDialog::rebuild(bool) {
    if (path_.isEmpty()) return;
    std::string err;
    ss::FileProbeResult r;
    const QString keepPath = path_;
    if (!ss::probeFile(keepPath.toStdString(), chosenType(), true, r, err)) {
        lblVerdict_->setText(QStringLiteral("按 %1 读失败：%2")
                                 .arg(typeName(chosenType()), QString::fromStdString(err)));
        return;
    }
    res_ = std::move(r);
    refreshUi();
}

void FileInspectDialog::refreshUi() {
    if (!plot_) return;
    const bool cx = res_.fmt.isComplex();
    const bool lookingSane = res_.warnings.empty();
    const bool hardBad = !res_.warnings.empty() && res_.stats.samples > 0 &&
                         (res_.stats.rms < 1e-4 || res_.stats.clipPct > 50.0);

    plot_->setData(res_.iq, res_.iqSamples, cx);
    syncParamInputs();   // 第一次进对话框把文件里的值填上；用户改过之后不再覆盖

    QString verdict = QStringLiteral("%1 · %2").arg(
        QFileInfo(path_).fileName(),
        QString::fromStdString(ss::probeVerdict(res_)));
    if (res_.formatFromMeta && lookingSane) {
        verdict = QStringLiteral("%1 · 参数由元数据给出，不需要猜").arg(QFileInfo(path_).fileName());
    }
    lblVerdict_->setText(verdict);
    const QColor c = lookingSane ? ss::theme::success()
                     : hardBad   ? ss::theme::danger()
                                 : ss::theme::warning();
    lblVerdict_->setStyleSheet(QStringLiteral("color:%1;").arg(c.name()));

    // 时长与采样率按"有效值"算：手填之后立即跟着变，用户能看见 200 kS/s → 2 MS/s 时长缩到 1/10
    const double rate = chosenRateHz();
    const double center = chosenCenterHz();
    const double dur = (rate > 0 && res_.sampleCount > 0) ? double(res_.sampleCount) / rate
                                                         : res_.durationSec;
    const QString markR = rateTouched_ ? QStringLiteral("（手填）") : QString();
    const QString markC = centerTouched_ ? QStringLiteral("（手填）") : QString();

    lblMeta_->setText(QStringLiteral("格式　%1 · %2 · %3\n样本　%4（数据区 %5）\n时长　%6 @ %7%8\n中心　%9")
                          .arg(typeName(res_.fmt.type),
                               cx ? QStringLiteral("复") : QStringLiteral("实"),
                               res_.fmt.bigEndian ? QStringLiteral("大端") : QStringLiteral("小端"))
                          .arg(QLocale().toString(qint64(res_.sampleCount)))
                          .arg(fmtBytes(qint64(res_.dataBytes)))
                          .arg(fmtDur(dur))
                          .arg(fmtHz(rate), markR)
                          .arg(center > 0 || centerTouched_ ? fmtHz(center) + markC
                                                            : QStringLiteral("—")));

    const auto& s = res_.stats;
    lblStats_->setText(QStringLiteral("峰值　%1 dBFS\nRMS 　%2 dBFS\n直流　I %3 / Q %4\n削波　%5 %\nIQ 不平衡　%6 dB")
                           .arg(s.peakDb(), 0, 'f', 1)
                           .arg(s.rmsDb(), 0, 'f', 1)
                           .arg(s.dcI, 0, 'f', 4)
                           .arg(s.dcQ, 0, 'f', 4)
                           .arg(s.clipPct, 0, 'f', 2)
                           .arg(s.iqImbalanceDb, 0, 'f', 2));

    if (res_.warnings.empty()) {
        lblWarn_->setText(QStringLiteral("✓ 没有发现可疑参数"));
        lblWarn_->setStyleSheet(QStringLiteral("color:%1;").arg(ss::theme::success().name()));
    } else {
        QStringList lines;
        for (const auto& w : res_.warnings) lines << QStringLiteral("• ") + QString::fromStdString(w);
        lblWarn_->setText(lines.join(QLatin1Char('\n')));
        lblWarn_->setStyleSheet(QStringLiteral("color:%1;").arg(
            (hardBad ? ss::theme::danger() : ss::theme::warning()).name()));
    }
    if (btnOpen_) btnOpen_->setEnabled(!path_.isEmpty());
}

