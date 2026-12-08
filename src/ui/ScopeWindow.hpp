// 主窗口：三栏 + 顶栏 + 状态栏（文档 3.2）。
//
// M1 第一版只装瀑布视图（频谱视图是下一步），但左右栏、状态栏里显示的每个
// 数字都是真算出来的：采样率/RBW 来自文件与 FFT 参数，峰值/噪声底来自
// SpectrumAnalyzer，fps 来自 frameSwapped，显存与选层来自渲染器。
#pragma once

#include <QMainWindow>
#include <QElapsedTimer>
#include <QHash>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "core/SampleFormat.hpp"
#include "core/ViewRange.hpp"
#include "dsp/Detector.hpp"
#include "dsp/DspWorker.hpp"
#include "dsp/FileScanner.hpp"
#include "dsp/FrameStats.hpp"
#include "dsp/SpectrumAnalyzer.hpp"
#include "io/AudioSource.hpp"
#include "io/FlatFileSource.hpp"
#include "ui/HealthHistogram.hpp"

class QCheckBox;
class QDoubleSpinBox;
class QComboBox;
class QMenu;
class QSplitter;
class QLabel;
class QProgressBar;
class QPushButton;
class QAction;
class QTableWidget;
class QScrollArea;
class QSlider;
class QTimer;
class QDragEnterEvent;
class QDragMoveEvent;
class QDropEvent;
class SpectrumView;
class WaterfallApi;
class TimeAxisStrip;

class ScopeWindow : public QMainWindow {
    Q_OBJECT
public:
    // softwareGl：后端在构造时就要定（瀑布控件这时就建出来了），不能等构造完再设
    explicit ScopeWindow(QWidget* parent = nullptr, bool softwareGl = false);
    ~ScopeWindow() override;

    // 打开文件并开始播放；失败时把原因写进 err
    bool openFile(const QString& path, QString* err);
    // 打开声卡（实时输入）：设备号按 AudioSource::devices() 的顺序，-1 = 第一个；
    // rateHz<=0 用默认 48000。失败写 err。声卡没有"文件尾/入出点/循环"。
    bool openAudio(int deviceIndex, int rateHz, QString* err);
    static QStringList audioDeviceNames();
    bool audioMode() const { return audioMode_; }
    // 当前声卡的一句话描述（设备名 + 采样率 + 通道），没开声卡时为空
    QString audioDescription() const;

    void setRawFormat(const QString& sigmfType, double sampleRateHz);
    // 命令行用：设瀑布行高（0 = 铺满历史），走与右栏 spinbox 同一条路径
    void setRowHeightPx(double px);
    // 命令行用：把右栏滚到某个纵向偏移（取证截图要看下半截的卡片时用）
    void scrollRightPanelTo(int y);
    // 窄屏折叠右栏 / 全屏
    void setRightPanelCollapsed(bool on);
    bool rightPanelCollapsed() const { return rightCollapsed_; }
    void toggleFullscreen();
    void toggleRightPanel();

    // 主题：深色（默认）/ 浅色。切成浅色后所有自绘与 QSS 一起换，立即生效。
    void setLightTheme(bool on);
    bool lightTheme() const;

    // 中央三块面板（频谱 / 瀑布 / 信号列表）的显隐与分栏比例，右键菜单、视图菜单、
    // 命令行（截图取证）三条路共用这一套入口
    void showPane(int which, bool on);
    bool isPaneShown(int which) const;
    // 三块高度按权重分配（-1 = 不动那一块）；返回实际落地的高度
    QList<int> setPaneSizes(int spectrumH, int waterfallH, int listH);
    QList<int> paneSizes() const;
    // 三块面板的 Qt 对象名，用于截图/断言里定位
    QString paneObjectName(int which) const;
    // 面板实际占的高度（隐藏时为 0）——QSplitter 的 sizes() 会保留隐藏块的原尺寸，
    // 断言"藏起来后真的不占地方"要看这个
    int paneHeight(int which) const;
    int paneAreaHeight() const;

    bool isPlaying() const { return playing_; }
    void play();
    void pause();
    // 到头收尾：只改状态、不关 tick——先把队列里剩余的行抽干再停（短文件必踩）
    void finishAtEnd();
    // 播到文件尾且没开循环：按钮变成"↻ 重播"，再点就从头来（并把历史清干净）。
    bool atPlaybackEnd() const;
    // 把"这一段时间攒下来的东西"全部丢掉：瀑布行、检测表、保持迹线、时间游标历史、滚动统计。
    // 重播、换文件、跳转都要经过这里——否则新一段数据会接在旧瀑布下面，看着像"堆积"。
    // 进度滑块：拖动松手才 seek（跳转要清历史，不能每移动一像素就清一次）
    int64_t positionSamples() const { return posSample_; }
    void syncProgressUi();
    void resetHistory();
    // 从头重播：resetHistory + seek 到入点（没设入点就是 0）+ 继续播。
    void restartFromHead();
    // 播放位置跳转（秒，会被夹到 [入点, 出点] 内）：走 DspWorker 的 seek，并清历史。
    void seekToSeconds(double s);
    double positionSeconds() const;
    double durationSeconds() const;
    // 检测表八列等比例铺满可视宽度：初始化与面板宽度变化时调，用户拖过也不丢相对比例。
    void fitDetectionColumns();
    // 瀑布"满一屏清空"与历史长度：命令行取证与 ctest 用（UI 里是「视图」菜单 + 左栏下拉）
    // FFT 点数（命令行 --fft 与预设用；打开文件时生效，范围 4096–262144，0 = 自动）
    void setFftOverride(int n);
    // 下一次 openFile 用的采样率/中心频率（0 / <0 = 不填）。命令行 --rate/--center
    // 与导入检查对话框共用这条通道，用完即清，不会影响之后打开的文件。
    void setNextFileParams(double rateHz, double centerHz);
    // 命令行批处理需要"打开就跑"；GUI 默认打开即暂停（先看参数）
    void setAutoPlayOnOpen(bool on) { autoPlayOnOpen_ = on; }
    // 本次进程是否跑在 opengl32sw（软件光栅化）上。由 main 在 QApplication 之前决定，
    // 这里只负责把菜单勾选与提示对齐。
    void setSoftwareRendering(bool on);
    bool softwareRendering() const { return softwareGl_; }
    // 瀑布的 GL 是否真的初始化成功（没成功时 main 会自动记录并改用软件渲染重启）
    bool waterfallReady() const;
    // 取证/自动化：等价于用鼠标单击检测表第 row 行（触发频谱上的带宽色块）。
    // 表里还没有这一行时返回 false（检测器可能还没攒出结果，调用方可以稍后重试）。
    bool selectDetectionRow(int row);
    // 取证/联动：直接给一个测量区间（Hz），等价于 Shift + 左键拖完松手
    void setMeasureBandHz(double loHz, double hiHz);
    // 取证：真的往频谱控件投一串 Shift+左键事件（按下→移动→松开），
    // 用来验证手势路径本身，而不是绕过去直接设区间。x 为控件内像素坐标。
    bool simulateMeasureDrag(int x1, int x2);
    // 刷新率（每秒几帧，也就是瀑布每秒几行）；打开文件时按它重算 hop 与节拍
    void setRowsPerSec(int rps) { rowsPerSec_ = std::clamp(rps, 1, 200); }
    void setWaterfallTrim(bool on);
    bool waterfallTrim() const;
    void setWaterfallHistorySeconds(int s);
    int waterfallHistorySeconds() const;
    // 当前翻页线（0 = 从没清过屏）。清了屏但行号继续涨，所以它也是"这段画面从第几行开始"。
    int64_t waterfallClearRow() const;
    // 播放控制（无交互路径与 UI 共用）：速度倍率、入/出点（秒，负数 = 清除）
    void setSpeed(double x);
    void setInSeconds(double s);
    void setOutSeconds(double s);

    // 无交互导出：把当前可见频谱写成 CSV，返回写了几行（0 = 失败）
    int saveSpectrumCsv(const QString& path, QString* err);    // 同上，写检测表（跨帧合并后的条目）
    int saveDetectionsCsv(const QString& path, QString* err);
    // 工程：文件 + FFT/列数 + 可见频率范围 + 标记 + 检测阈值 + 行高（JSON，文档 2.9/4.8）
    bool saveProject(const QString& path, QString* err);
    bool loadProject(const QString& path, QString* err);
    // 预设：与工程同构的"视图参数"具名档，存在 QSettings 里，可一键切换。
    // 与工程的区别：不带文件路径、不带窗口尺寸——预设是"怎么看"，工程是"看这个"。
    QStringList presetNames() const;
    bool savePreset(const QString& name, QString* err);
    bool applyPreset(const QString& name, QString* err);
    bool deletePreset(const QString& name);
    // 自检：摆一组可辨识的视图参数 → 存预设 → 改乱 → 套预设 → 比对 → 还原并删掉测试预设。
    // 走的是用户在菜单里点的那两条路径（savePreset/applyPreset），不是另写一份逻辑。
    bool presetSelfTest(QString* err);
    // 自检：往检测表表头投一串真实的按下-移动-松开事件，走 QHeaderView 自己的分隔线拖动分支，
    // 证明"七列能左右拖"不是靠 resizeMode 断言的表面结论。delta>0 变宽，<0 变窄。
    // 返回实际列宽变化量（px），失败返回 INT_MIN。
    int probeDetectionColumnDrag(int col, int deltaPx);
    // 自检：把某列整体搬到最左，验证列序可拖动（setSectionsMovable 之后 QHeaderView 另有搬列分支）。
    bool probeDetectionColumnMove(int col);
    // 批量扫描目录：把 onScanDir 里"选目录/选 CSV"之外的部分拆出来，命令行也能直接调。
    // 返回排进队列的文件数（0 = 目录里没有可扫文件）；空实现失败时 *err 有原因。
    int scanDirInBackground(const QString& dir, const QString& out, QString* err);
    // 片段导出：播放头往前 seconds 秒的原始字节 + SigMF 元数据（metaPath 决定数据文件名）
    bool saveClip(const QString& metaPath, double seconds, QString* err);
    void setClipSeconds(double s) { clipSeconds_ = s; }
    void setFftSize(int n) { fftOverride_ = n; }
    // 后台扫整份文件（与「工程 → 全文件扫描」菜单同一条路径；无交互脚本用它取证）
    void scanInBackground() { onScanFile(); }
    // 无交互自检：跑 N 秒、截图、按判定退出（ctest 用）
    void runSelftest(double seconds, const QString& shotPath);
    // 自检期间故意把 UI 线程堵住 N ms：用来证明「UI 卡住时 DSP 仍按 60 行/s 产行」
    void setUiStallMs(int ms) { stallMs_ = ms; }
    // 无交互诊断：等 ms 之后打一行内部状态并退出（排查"画面停了"这类现象用）
    void dumpStateAfter(int ms);
    // 速查浮层（F1 同一条路径，命令行截图取证用）
    void showShortcuts() { showHelpOverlay(true); }
    // 程序化跳转（没有交互也能验），hz 为绝对频率
    bool gotoFrequencyPublic(double hz, QString* err) { return gotoFrequency(hz, err); }

    // 最近打开的文件（QSettings 持久化，最新在前）
    QStringList recentFiles() const;
    void rememberRecentFile(const QString& path);
    // 监视目录：目录里冒出新文件就自动打开并播放（采集时常这么用）
    void setWatchDir(const QString& dir);   // 空 = 停止监视
    QString watchDir() const { return watchDir_; }
    void pollWatchDir();
    // 三栏布局的持久化（关掉再开还记得上次怎么摆的）；取证/自检跑的时候要关掉写盘，
    // 否则 --hide-pane 这类命令行会被当成"用户的习惯"存下来
    void savePaneLayout();
    void restorePaneLayout();
    void setPersistLayout(bool on) { persistLayout_ = on; }

protected:
    // 拖文件进来直接打开
    void dragEnterEvent(QDragEnterEvent* e) override;
    void dragMoveEvent(QDragMoveEvent* e) override;
    void dropEvent(QDropEvent* e) override;

signals:
    void selftestFinished(int exitCode);
    // 批量扫描收尾（命令行 `--scan-dir-ui` 靠它退出；主窗口模式没人接，纯通知）
    void batchScanFinished(int files, int detections);

private slots:
    void onTick();
    void onStats();
    void onOpenDialog();
    void onTogglePlay();
    void onSnapshot();
    void onExportCsv();
    void onExportDetections();
    void onExportClip();
    void onSaveProject();
    // 打开前先体检：波形 + 统计 + 类型下拉，确认后再按所选类型打开（v3.7 导入检查）
    void onInspectFile();
    void onOpenProject();
    // 预设：保存当前视图为具名档 / 菜单重建 / 批量扫描目录
    void onSavePreset();
    void rebuildPresetMenu();
    void onScanDir();
    // 阈值 / 开关变了：清表重来，避免新旧口径混在一张表里
    void onDetectionConfigChanged();
    void onDetectionActivated(int row, int column);
    void onDetectionZoom(int row, int column);
    // 表头点击排序（-1 = 默认的"最近命中优先"），条目右键菜单（复制 / 设为 M1 M2 / 缩放过来）
    void onDetectionHeaderClicked(int column);
    void onDetectionContextMenu(const QPoint& pos);
    void onTimeCursorMoved(int backRows, bool active);
    // Ctrl+G：按绝对频率跳转（"1626.271M" / "1626271000" 都认）
    void onGotoFrequency();
    bool gotoFrequency(double hz, QString* err);
    // 速查浮层（F1）：把已有手势一次列清楚，省得去翻文档
    void showHelpOverlay(bool on);
    // 空状态提示（没打开文件时盖在中央区上，告诉人可以把文件拖进来）
    void updateEmptyHint();
    void refreshDetections();
    void onHistoryOffsetChanged(int64_t rows);
    void onReturnToLive();
    // 任一视图改了可见频率范围，统一在这里落地并广播给另一个
    void onViewRangeChanged(const ss::ViewRange& r);
    void refreshMarkers();

protected:
    void keyPressEvent(QKeyEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;
    // 空格 / Alt+←→ 是全局手势：子控件（按钮、表格、视图）拿到焦点时也得生效，
    // 所以在 qApp 上装过滤器，别指望 keyPressEvent 能从焦点控件冒泡上来。
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void applyTheme();
    // 主样式表（随主题重算）
    void applyMainStyleSheet();
    QWidget* buildTopBar();
    QWidget* buildLeftPanel();
    QWidget* buildCenter();
    QWidget* buildRightPanel();
    // 中间栏第三块：信号列表（检测表 + 阈值 + 扫描进度），与频谱/瀑布同处一条可拖动分栏
    QWidget* buildSignalList();
    void buildStatusBar();

    // 三块可拖动的中央面板：右键任意一块能把任意一块藏起来，「视图」菜单能再放出来
    enum Pane { PaneSpectrum = 0, PaneWaterfall = 1, PaneSignalList = 2, PaneCount = 3 };
    QWidget* paneWidget(int which) const;
    void setPaneVisible(int which, bool on);
    bool paneVisible(int which) const;
    void installPaneMenu(QWidget* target, const QString& title);
    QWidget* spectrumPane_ = nullptr;
    QWidget* waterfallPane_ = nullptr;
    QWidget* signalPane_ = nullptr;
    QAction* viewActs_[3] = {nullptr, nullptr, nullptr};   // 「视图」菜单里的三根勾
    QAction* lightThemeAct_ = nullptr;                      // 「视图 → 浅色主题」
    QAction* softGlAct_ = nullptr;                          // 「视图 → 软件渲染（无 GPU）」
    bool softwareGl_ = false;                               // 本次是否跑在 opengl32sw 上
    bool autoFallbackTried_ = false;                        // GL 起不来时只自动重启一次
    QAction* trimWfAct_ = nullptr;                          // 「视图 → 瀑布满一屏清空」
    QMenu* recentMenu_ = nullptr;
    QMenu* presetMenu_ = nullptr;
    QWidget* helpOverlay_ = nullptr;
    QLabel* emptyHint_ = nullptr;
    bool persistLayout_ = true;

    void refreshFileCard();
    void syncParamCombos();
    void refreshStats();
    // 视图参数的序列化/反序列化（工程与预设共用一份，字段不会分叉）
    std::string viewJsonDump() const;
    void applyViewJson(const std::string& text);
    // 数据健康卡片：worker 每 15 行给一份新快照，这里只做格式化与上色
    void refreshHealthCard(const ss::HealthSnapshot& s);
    // 把右栏的迹线勾选推给频谱视图
    void applyTraceFlags();
    // 状态栏「实时 / 历史」徽标 + 时间轴偏移，两者同源
    void updateViewMode();
    void updateFreqSpanLabel();

    // 从文件读一行并推给瀑布；返回 false 表示到了文件尾且没开循环
    // —— 已搬到 ss::DspWorker，UI 线程不再做这件事

    double peakFrequencyHz() const;
    double resolutionBandwidthHz() const;
    double rowRateTarget() const { return 60.0; }

    // 文件源由 UI 与 DSP 线程共享（读样本在 FlatFileSource 内部加锁）
    std::shared_ptr<ss::FlatFileSource> src_;
    // 声卡源（实时输入）：与文件源互斥，audioMode_ 时只有它
    std::shared_ptr<ss::AudioSource> audio_;
    bool audioMode_ = false;
    int audioRate_ = 48000;
    // 断连提示：2 s 没有新样本就认为设备停了（被别的程序抢走/拔掉/休眠）
    int64_t audioLastCount_ = -1;
    int audioStallTicks_ = 0;
    // DSP 线程：解码 + FFT + 自动量程全在它那边跑，UI 只取最新帧与待显示行
    std::unique_ptr<ss::DspWorker> dsp_;
    // UI 侧的帧镜像：worker 每帧 loadFrame 进来，测量函数（3 dB 带宽 / CNR / OBW /
    // 信道功率）仍然调用同一份实现，所以口径不会因为换线程而分叉
    std::unique_ptr<ss::SpectrumAnalyzer> analyzer_;
    ss::FrameSnapshot frameSnap_;   // 复用缓冲，避免每帧分配
    ss::RowSlice rowSlice_;
    ss::SampleFormat fmt_;
    QString path_;
    QString openWarning_;

    int fftN_ = 32768;
    int fftOverride_ = 0;   // 工程里存的 FFT 点数（0 = 按采样率自动选）
    int columns_ = 2048;
    int rowsPerSec_ = 60;
    // 打开文件后是否直接播放。GUI 默认否——先让人看清采样率/中心频率/时长再按播放；
    // 命令行批处理（--selftest/--play-seconds/--export…）由 main 设成 true。
    bool autoPlayOnOpen_ = false;
    int historySec_ = 60;   // 瀑布显示/判满的历史长度（GL 版纹理容量仍是 600 s，软件版按此长度分配内存）
    int64_t hop_ = 1;
    int64_t posSample_ = 0;
    int64_t rowsEmitted_ = 0;
    double fsHz_ = 0.0;
    // 多相抽取：fsEff_ = fsHz_ / decim_，是 FFT 与横轴真正"看到"的采样率
    int decim_ = 1;
    double fsEff_ = 0.0;

    bool playing_ = false;
    bool loop_ = false;
    // 导入检查里用户改过的类型：openFile 的 raw 分支用它替代默认 ci16，用完即清
    int typeOverride_ = -1;
    // 导入检查里用户手填的采样率/中心频率：0 / <0 表示没填，沿用文件里的值（同样用完即清）
    double rateOverride_ = 0.0;
    double centerOverride_ = -1.0;
    // 滚轮进历史时若是播放中被暂停的，双击回实时要自动接着播
    bool resumeAfterLookback_ = false;
    QTimer* tick_ = nullptr;
    QTimer* stats_ = nullptr;
    QElapsedTimer pace_;
    double paceDebt_ = 0.0;
    int64_t ticks_ = 0;
    double pacedMs_ = 0.0;
    // 状态栏 FPS：瀑布可见时数渲染帧，藏起来后数数据行（见 refreshStats 的注释）
    int rowsSinceFps_ = 0;
    double fpsSmooth_ = 0.0;

    WaterfallApi* wf_ = nullptr;   // 瀑布后端：GL 版或软件版，由 softwareGl_ 决定
    TimeAxisStrip* axis_ = nullptr;
    SpectrumView* spectrum_ = nullptr;

    // 顶栏
    QLabel* topFile_ = nullptr;
    QPushButton* btnPlay_ = nullptr;
    // 迹线开关（右栏）
    QCheckBox* cbLive_ = nullptr;
    QCheckBox* cbMax_ = nullptr;
    QCheckBox* cbMin_ = nullptr;
    QCheckBox* cbAvg_ = nullptr;
    QCheckBox* cbNoise_ = nullptr;
    // 左栏
    QLabel* lblFileName_ = nullptr;
    QLabel* lblFileFormat_ = nullptr;
    QLabel* lblSampleType_ = nullptr;
    QLabel* lblSize_ = nullptr;
    QLabel* lblDuration_ = nullptr;
    QLabel* lblRate_ = nullptr;
    QLabel* lblCenter_ = nullptr;
    QLabel* lblFft_ = nullptr;
    QLabel* lblBins_ = nullptr;
    QLabel* lblHop_ = nullptr;
    QLabel* lblHistory_ = nullptr;
    QLabel* lblWarning_ = nullptr;
    QLabel* lblMeasure_ = nullptr;   // 状态栏里的测量读数（跟着 Shift 拖的区间走）
    // 右栏
    QLabel* lblPeak_ = nullptr;
    QLabel* lblPeakFreq_ = nullptr;
    QLabel* lblNoise_ = nullptr;
    QLabel* lblSnr_ = nullptr;
    // 带内积分 SNR（检出段总功率 / 同列数噪声功率），与 lblSnr_ 的单 bin 峰均比并列显示
    QLabel* lblSnrInt_ = nullptr;
    QLabel* lblBw3_ = nullptr;
    QLabel* lblCnr_ = nullptr;
    QLabel* lblObw_ = nullptr;
    QLabel* lblChanPow_ = nullptr;
    QLabel* lblStatMean_ = nullptr;
    QLabel* lblStatSpread_ = nullptr;
    QLabel* lblStatTitle_ = nullptr;   // 标题写实际帧数（刚打开时只有 1 帧）
    ss::FrameStats peakStats_{60};   // 最近 60 帧（1 s @ 60 行/s）的峰值统计
    // 数据健康（2.11 V1）：结论一句话 + 五个读数 + 幅度直方图
    QLabel* lblHealthNote_ = nullptr;
    QLabel* lblHealthPeak_ = nullptr;
    QLabel* lblHealthRms_ = nullptr;
    QLabel* lblHealthDc_ = nullptr;
    QLabel* lblHealthClip_ = nullptr;
    QLabel* lblHealthIq_ = nullptr;
    HealthHistogram* healthHist_ = nullptr;
    QLabel* lblM1_ = nullptr;
    QLabel* lblM2_ = nullptr;
    QLabel* lblMDelta_ = nullptr;
    // 检测（右栏）
    QCheckBox* cbDetect_ = nullptr;
    QDoubleSpinBox* spThreshold_ = nullptr;
    QTableWidget* detTable_ = nullptr;
    // 检测表排序：-1 = 最近命中优先，0..3 = 按该列，desc 决定方向
    int detSortColumn_ = -1;
    bool detSortDesc_ = true;
    QLabel* lblDetSummary_ = nullptr;
    // 空表自动折叠：0=未判定（还没见过检出）, 1=已折叠, 2=已展开，之后交给用户拖
    int detAutoState_ = 0;
    int detSavedH_ = 0;
    QSplitter* centerSplit_ = nullptr;
    QDoubleSpinBox* spRowHeight_ = nullptr;
    QLabel* lblLevel_ = nullptr;
    QLabel* lblRowsPerPx_ = nullptr;
    QLabel* lblTexMem_ = nullptr;
    QLabel* lblGl_ = nullptr;
    // 状态栏
    QLabel* stRate_ = nullptr;
    QLabel* stFft_ = nullptr;
    QLabel* stRbw_ = nullptr;
    QLabel* stFps_ = nullptr;
    QLabel* stSpan_ = nullptr;
    QLabel* stFreqSpan_ = nullptr;   // 可见频率跨度；全带宽时显示"全带宽"
    QLabel* stPos_ = nullptr;
    QLabel* stMode_ = nullptr;

    QWidget* rightPanel_ = nullptr;
    QScrollArea* rightScroll_ = nullptr;
    QPushButton* btnRight_ = nullptr;
    QPushButton* btnFull_ = nullptr;
    bool rightCollapsed_ = false;

    ss::ViewRange range_;
    ss::Detector detector_;
    double clipSeconds_ = 2.0;

    // 全文件扫描（后台线程）：worker 只碰自己的 FlatFileSource + Detector，
    // UI 线程每 200 ms 读一次原子进度；结果落到 scanItems_，检测表临时改看它。
    struct ScanJob;
    struct BatchJob;
    std::shared_ptr<ScanJob> scanJob_;
    std::shared_ptr<BatchJob> batchJob_;
    std::thread scanThread_;
    std::thread batchThread_;
    QProgressBar* scanBar_ = nullptr;
    QPushButton* btnScanCancel_ = nullptr;
    QLabel* lblScanState_ = nullptr;
    QTimer* scanPoll_ = nullptr;
    std::vector<ss::Detection> scanItems_;
    bool scanView_ = false;
    void onScanFile();
    void pollScanProgress();
    void applyScanReport();
    void pollBatchProgress();

    // 监视目录：2 s 轮询比 QFileSystemWatcher 稳（后者在网络盘/大量改名时会漏事件），
    // 目录里通常就几十个文件，代价可以忽略。
    QString watchDir_;
    QSet<QString> watchSeen_;
    QTimer* watchTimer_ = nullptr;
    qint64 watchStartMs_ = 0;
    QAction* actWatch_ = nullptr;

    // 播放控制：速度（只影响每秒出多少行）与入/出点（样本下标，-1 = 未设）
    double speed_ = 1.0;
    int64_t inSample_ = -1;
    int64_t outSample_ = -1;
    QString inOutText() const;
    QDoubleSpinBox* spSpeed_ = nullptr;
    // 可配置参数：FFT 设定（重开文件生效）与瀑布历史长度（立即生效）
    QComboBox* cbFft_ = nullptr;
    QComboBox* cbHistory_ = nullptr;
    QComboBox* cbRate_ = nullptr;      // 刷新率（行/秒，也就是每秒出几帧）
    QLabel* lblInOut_ = nullptr;
    // 入/出点与循环在声卡模式下要置灰（没有可定位的时间轴）
    QPushButton* btnIn_ = nullptr;
    QPushButton* btnOut_ = nullptr;
    QCheckBox* cbLoop_ = nullptr;
    QSlider* slProg_ = nullptr;      // 播放进度（0–1000 归一化，拖动松手才 seek）
    QLabel* lblPos_ = nullptr;

    // 历史帧环：瀑布时间游标挑中某一行时，要能把那一帧的谱线画出来。
    // 20 s × 60 行/s × 2048 列 × 4 B ≈ 9.8 MB，只留最近这段（更久远的谱没有留存价值）。
    static constexpr int kHistFrames = 1200;
    std::vector<float> histRing_;
    void rememberFrame();

    // 自检
    bool selftest_ = false;
    double selftestSeconds_ = 0;
    QString selftestShot_;
    int64_t selftestRows_ = 0;
    int64_t selftestTicks_ = 0;
    double selftestPacedMs_ = 0.0;
    QElapsedTimer selftestClock_;   // 自检自己的秒表（不与 UI tick 共用）
    int stallMs_ = 0;               // >0 时自检中途堵住 UI 线程（线程化取证）
};
