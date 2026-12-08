// SpectraScope 入口。
//
//   spectrascope.exe                          空窗口
//   spectrascope.exe <file>                   打开并播放
//   spectrascope.exe <file> --selftest 3 --shot out.png
//                                             无交互跑 3 s、出图、按结果退出（ctest 用）
//   spectrascope.exe <file> --export-csv out.csv
//                                             跑 2 s 攒够一帧后导出频谱 CSV 并退出
//   spectrascope.exe <file> --scan out.csv    不建窗，整份文件扫一遍出检测表
#include <QApplication>
#include <QDateTime>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QDir>
#include <QFile>
#include <QHeaderView>
#include <QProcess>
#include <QSettings>
#include <QSysInfo>
#include <QSurfaceFormat>
#include <QTableWidget>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <cmath>
#include <mutex>
#include <thread>
#include <cstdio>
#include <sstream>

#include "core/FileProbe.hpp"
#include "core/Log.hpp"
#include "core/FreqAxis.hpp"
#include "dsp/Detector.hpp"
#include "dsp/FileScanner.hpp"
#include "dsp/SpectrumAnalyzer.hpp"
#include "io/FlatFileSource.hpp"
#include "ui/FileInspectDialog.hpp"
#include "ui/ScopeWindow.hpp"
#include "ui/Theme.hpp"

namespace {

// --- GPU / 软件渲染的早绑定 ---
// QOpenGLWidget 用哪套 GL 是 QApplication 构造时定的（加载 opengl32 还是 Qt 自带的
// opengl32sw.dll），运行期改不了，所以这两件事必须在 QApplication 之前做完：
//   1. 扫一遍 --no-gpu / --gpu / --settings（那时 QSettings 还没初始化默认路径）；
//   2. 读记住的 ui/softwareGl，决定 qputenv("QT_OPENGL","software")。
struct EarlySwitches {
    bool noGpu = false;     // --no-gpu：本次强制软件 OpenGL
    bool forceGpu = false;  // --gpu：本次强制硬件，忽略记住的设置
    QString settingsDir;    // --settings <dir>
    QString logDir;         // --log-dir <dir>：日志目录（默认 %LOCALAPPDATA%\SpectraScope\logs）
    QString logLevel;       // --log-level debug|info|warn|error
};

EarlySwitches scanEarlySwitches(int argc, char** argv) {
    EarlySwitches e;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-gpu") e.noGpu = true;
        else if (a == "--gpu") e.forceGpu = true;
        else if (a == "--settings" && i + 1 < argc) e.settingsDir = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--log-dir" && i + 1 < argc) e.logDir = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--log-level" && i + 1 < argc) e.logLevel = QString::fromLocal8Bit(argv[++i]);
    }
    return e;
}

// 记住的"这台机器没有可用 3D 加速"（上一次 GL 初始化失败会自动写它）
bool rememberedSoftwareGl(const QString& settingsDir) {
    QSettings s = settingsDir.isEmpty()
                      ? QSettings(QStringLiteral("SpectraScope"), QStringLiteral("SpectraScope"))
                      // 与后面 setPath(IniFormat, UserScope, settingsDir) 落盘的路径保持一致：
                      // setPath 给的是"组织名目录的父目录"，实际文件在 <dir>/SpectraScope/SpectraScope.ini
                      : QSettings(settingsDir + QStringLiteral("/SpectraScope/SpectraScope.ini"),
                                  QSettings::IniFormat);
    return s.value(QStringLiteral("ui/softwareGl"), false).toBool();
}

// 全文件扫描：不经 UI，按播放同样的行速率（60 行/s）逐行走一遍，
// 把所有帧喂给 Detector，最后落一张检测 CSV。
// 退出码：0 有检出；3 扫完但一条没检出（或写盘失败）；2 打开文件/参数错。
int runScan(const QString& file, const QString& out, double aboveNoiseDb) {
    ss::ScanParams p;
    p.aboveNoiseDb = float(aboveNoiseDb);
    const ss::ScanReport rep = ss::FileScanner::scan(
        file.toStdString(), p, [](int64_t row, int64_t rows, double ms) {
            // 每 5 s 打一行，脚本里能看出"还在动"
            static double last = -1.0;
            if (ms - last >= 5000.0 || row >= rows) {
                last = ms;
                std::printf("  扫描 %lld / %lld 行（%.1f%%）%.1f s\n", (long long)row,
                            (long long)rows, rows > 0 ? 100.0 * double(row) / double(rows) : 0.0,
                            ms / 1000.0);
            }
            return true;
        });
    if (!rep.ok && !rep.cancelled) {
        std::printf("扫描失败: %s\n", rep.error.c_str());
        SS_LOGE("扫描失败 %s: %s", file.toUtf8().constData(), rep.error.c_str());
        return 2;
    }

    const auto& items = rep.items;
    std::printf("扫描: %lld 行 / %lld 样本 / fft %d / %.1f s 用时 %.0f ms / %d 条检出\n",
                (long long)rep.rows, (long long)rep.samples, rep.fftN, rep.elapsedMs / 1000.0,
                rep.elapsedMs, int(items.size()));

    QFile f(out);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        std::printf("扫描失败: 写不了 %s\n", qPrintable(out));
        return 3;
    }
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(3);
    os << "# SpectraScope full-file scan\n";
    os << "# file=" << file.toStdString() << '\n';
    os << "# center_hz=" << rep.centerHz << '\n';
    os << "# sample_rate_hz=" << rep.sampleRateHz << '\n';
    os.precision(1);
    os << "# span_hz=" << (rep.hiHz - rep.loHz) << '\n';
    os << "# above_noise_db=" << aboveNoiseDb << '\n';
    os << "# rows=" << (long long)rep.rows << '\n';
    os << "peak_hz,bandwidth_hz,peak_dbfs,snr_db,first_s,last_s,frames,obw_hz,duty,drift_hz\n";
    ss::writeDetectionRows(os, items, p.rowsPerSec);
    f.write(os.str().c_str(), qint64(os.str().size()));
    f.close();
    std::printf("检测 CSV: %d 条 → %s\n", int(items.size()), qPrintable(out));
    return items.empty() ? 3 : 0;
}

// 批量扫描：把一个目录里的 wav / sigmf 挨个扫一遍，出"一份表覆盖多个文件"的 CSV。
// 每行带 file 列，所以一个信号的多个检出还是挨在一起；空检出也要留一行（0 条也是结论）。
// 退出码：0 有检出；3 全都没检出；2 目录里一个可扫文件都没有
int runScanBatch(const QString& dir, const QString& out, double aboveNoiseDb, int jobs) {
    QDir d(dir);
    if (!d.exists()) {
        std::printf("批量扫描失败: 目录不存在 %s\n", qPrintable(dir));
        return 2;
    }
    QStringList names = d.entryList({QStringLiteral("*.sigmf-meta"), QStringLiteral("*.wav")},
                                    QDir::Files, QDir::Name);
    if (names.isEmpty()) {
        std::printf("批量扫描失败: %s 里没有 .sigmf-meta / .wav\n", qPrintable(dir));
        return 2;
    }

    ss::ScanParams p;
    p.aboveNoiseDb = float(aboveNoiseDb);

    const int n = int(names.size());
    const int nthreads = std::max(1, std::min(jobs, n));
    std::vector<ss::ScanReport> reps;
    reps.resize(static_cast<size_t>(n));
    std::printf("批量扫描: %d 个文件，%d 个并发\n", n, nthreads);

    // 每个文件一份报告，最后按文件名顺序合并：并发只影响快慢，不影响 CSV 的字节序，
    // 这样同一批数据扫两遍能直接 diff（回归和"多卡比对"都靠这一点）。
    if (nthreads <= 1) {
        for (int i = 0; i < n; ++i) {
            const QString full = d.filePath(names[i]);
            reps[size_t(i)] = ss::FileScanner::scan(
                full.toStdString(), p, [name = names[i]](int64_t row, int64_t rows, double) {
                    if (rows > 0 && row % 300 < 30 && row > 0)
                        std::printf("  %s: %lld / %lld 行\n", qPrintable(name), (long long)row,
                                    (long long)rows);
                    return true;
                });
            const ss::ScanReport& rep = reps[size_t(i)];
            if (rep.ok)
                std::printf("  %s: %lld 行 / %.2f s / %d 条\n", qPrintable(names[i]),
                            (long long)rep.rows, rep.elapsedMs / 1000.0, int(rep.items.size()));
        }
    } else {
        std::atomic<int> next{0};
        std::mutex logMu;
        std::vector<std::thread> pool;
        pool.reserve(size_t(nthreads));
        for (int t = 0; t < nthreads; ++t) {
            pool.emplace_back([&] {
                for (;;) {
                    const int i = next.fetch_add(1);
                    if (i >= n) break;
                    reps[size_t(i)] = ss::FileScanner::scan(
                        d.filePath(names[i]).toStdString(), p,
                        [](int64_t, int64_t, double) { return true; });
                    const ss::ScanReport& rep = reps[size_t(i)];
                    std::lock_guard<std::mutex> lk(logMu);
                    if (rep.ok)
                        std::printf("  %s: %lld 行 / %.2f s / %d 条\n", qPrintable(names[i]),
                                    (long long)rep.rows, rep.elapsedMs / 1000.0,
                                    int(rep.items.size()));
                }
            });
        }
        for (auto& th : pool) th.join();
    }

    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(3);
    os << "# SpectraScope batch scan\n";
    os << "# dir=" << dir.toStdString() << '\n';
    os << "# files=" << n << '\n';
    os << "# above_noise_db=" << aboveNoiseDb << '\n';
    os << "# jobs=" << nthreads << '\n';
    os << ss::kBatchCsvHeader;

    int withDet = 0;
    int totalDet = 0;
    for (int i = 0; i < n; ++i) {
        const ss::ScanReport& rep = reps[size_t(i)];
        if (!rep.ok) {
            std::printf("  %s: 跳过（%s）\n", qPrintable(names[i]), rep.error.c_str());
            SS_LOGE("批量扫描跳过 %s: %s", names[i].toUtf8().constData(), rep.error.c_str());
            continue;
        }
        if (!rep.items.empty()) ++withDet;
        totalDet += int(rep.items.size());
        ss::writeBatchRows(os, names[i].toStdString(), rep, p.rowsPerSec);
    }

    QFile f(out);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        std::printf("批量扫描失败: 写不了 %s\n", qPrintable(out));
        return 3;
    }
    f.write(os.str().c_str(), qint64(os.str().size()));
    f.close();
    std::printf("批量扫描: %d 个文件（%d 个有检出）/ %d 条 → %s\n", n, withDet, totalDet,
                qPrintable(out));
    SS_LOGI("批量扫描完成: %d 文件 / %d 有检出 / %d 条 / jobs=%d → %s", n, withDet, totalDet,
            nthreads, out.toUtf8().constData());
    return withDet > 0 ? 0 : 3;
}

// 图形能力诊断：不建窗口，直接问 Qt「这台机器到底能拿到什么上下文」，
// 再把 nvidia-smi 的设备表列出来。专门回答「这张卡/这堆卡能不能用」：
// Tesla K80 这类计算卡默认 TCC，而 TCC 不提供 OpenGL（官方：no OpenGL/D3D interop），
// 且 K80 是双芯卡——一张卡在 CUDA 里是两个设备，多卡时要按 device 编号而不是按卡数。
int runGpuInfo(bool softwareGl) {
    std::printf("=== 图形能力诊断 ===\n");
    std::printf("启动模式         : %s\n",
                softwareGl ? "软件渲染（--no-gpu 或已记住 ui/softwareGl）" : "优先显卡");

    QSurfaceFormat want = QSurfaceFormat::defaultFormat();
    QOpenGLContext ctx;
    ctx.setFormat(want);
    const bool created = ctx.create();
    QString renderer;
    bool coreOk = false;
    if (!created) {
        std::printf("Qt 上下文        : create() 失败（连一个 GL 上下文都没有）\n");
    } else {
        QOffscreenSurface surf;
        surf.setFormat(ctx.format());
        surf.create();
        const QSurfaceFormat got = ctx.format();
        std::printf("Qt 上下文        : %d.%d profile=%s\n", got.majorVersion(), got.minorVersion(),
                    got.profile() == QSurfaceFormat::CoreProfile ? "core"
                    : got.profile() == QSurfaceFormat::CompatibilityProfile ? "compat" : "none");
        if (surf.isValid() && ctx.makeCurrent(&surf)) {
            QOpenGLFunctions* f = ctx.functions();
            auto str = [&](GLenum e) {
                const char* v = reinterpret_cast<const char*>(f->glGetString(e));
                return v ? QString::fromLatin1(v) : QStringLiteral("?");
            };
            renderer = str(GL_RENDERER);
            std::printf("GL_VENDOR        : %s\n", qPrintable(str(GL_VENDOR)));
            std::printf("GL_RENDERER      : %s\n", qPrintable(renderer));
            std::printf("GL_VERSION       : %s\n", qPrintable(str(GL_VERSION)));
            std::printf("GLSL             : %s\n", qPrintable(str(GL_SHADING_LANGUAGE_VERSION)));
            GLint v = 0;
            f->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
            std::printf("最大纹理边长     : %d\n", v);
            f->glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &v);
            std::printf("纹理数组层数上限 : %d（瀑布要 22 层）\n", v);
            coreOk = got.majorVersion() > 3 || (got.majorVersion() == 3 && got.minorVersion() >= 3);
            coreOk = coreOk && got.profile() == QSurfaceFormat::CoreProfile;
            ctx.doneCurrent();
        } else {
            std::printf("Qt 上下文        : 建起来了，但 makeCurrent 失败\n");
        }
    }

    // 设备表：多卡机器上先看清"几个设备"，再谈并行
    auto smiQuery = [](const QStringList& fields, QString* out) {
        QProcess q;
        q.start(QStringLiteral("nvidia-smi"),
                {QStringLiteral("--query-gpu=") + fields.join(QLatin1Char(',')),
                 QStringLiteral("--format=csv,noheader")});
        if (!q.waitForFinished(6000) || q.exitCode() != 0) return false;
        *out = QString::fromLocal8Bit(q.readAllStandardOutput()).trimmed();
        return q.exitCode() == 0;
    };

    QString perDev;
    const bool okDev = smiQuery({QStringLiteral("index"), QStringLiteral("name"),
                                 QStringLiteral("memory.total"), QStringLiteral("compute_cap")}, &perDev)
                       && !perDev.isEmpty();
    QString list = perDev;
    if (!okDev) {
        list.clear();
        smiQuery({QStringLiteral("index"), QStringLiteral("name"), QStringLiteral("memory.total")}, &list);
    }
    if (!list.isEmpty()) {
        const QStringList lines = list.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        std::printf("设备表           : %d 个 CUDA 设备（K80 是双芯卡，一张卡占两个设备号）\n",
                    int(lines.size()));
        for (const QString& line : lines) std::printf("  [%s]\n", qPrintable(line.trimmed()));
        if (!okDev)
            std::printf("  （驱动不认 compute_cap 字段；K80 应是 3.7，即 SM 3.7 / Kepler）\n");
    }

    // TCC / WDDM：Tesla 卡跑不了 OpenGL 多半卡在这里
    QProcess q;
    q.start(QStringLiteral("nvidia-smi"), {QStringLiteral("-q")});
    if (q.waitForFinished(8000)) {
        const QString detail = QString::fromLocal8Bit(q.readAllStandardOutput());
        bool found = false;
        for (const QString& line : detail.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            if (line.contains(QStringLiteral("Display Mode"), Qt::CaseInsensitive)
                || line.contains(QStringLiteral("Display Active"), Qt::CaseInsensitive)) {
                std::printf("  %s\n", qPrintable(line.trimmed()));
                found = true;
            }
        }
        if (!found)
            std::printf("  （这个驱动的 nvidia-smi -q 不报 Display Mode；Tesla 卡可用\n"
                        "    nvidia-smi --query-gpu=display_mode 或 NVIDIA 控制面板确认 TCC/WDDM）\n");
        std::printf("                   TCC 的卡不提供 OpenGL（官方：no OpenGL/D3D interop）；\n"
                    "                    切 WDDM：nvidia-smi -g <id> -dm 0，且必须有另一块卡负责显示\n");
    } else {
        std::printf("nvidia-smi       : 不可用（没装 NVIDIA 驱动，或不在 PATH）\n");
    }

    const bool softRaster = renderer.contains(QStringLiteral("llvmpipe"), Qt::CaseInsensitive)
                            || renderer.contains(QStringLiteral("Gallium"), Qt::CaseInsensitive)
                            || renderer.contains(QStringLiteral("Microsoft"), Qt::CaseInsensitive)
                            || renderer.contains(QStringLiteral("GDI"), Qt::CaseInsensitive);
    if (!created || !coreOk) {
        std::printf("结论（界面）     : 拿不到 GL 3.3 core → 这台机器只能用软件后端（--no-gpu）\n");
    } else if (softRaster) {
        std::printf("结论（界面）     : 拿到的是软件光栅化（%s）→ 建议 --no-gpu，速度更稳\n",
                    qPrintable(renderer));
    } else {
        std::printf("结论（界面）     : 显卡模式可用（%s）→ 不加 --no-gpu 就走 GL 后端\n",
                    qPrintable(renderer));
    }
    std::printf("结论（算力）     : 批量扫描用 --jobs N 吃满并发（N 可按上面的设备数给），"
                "界面不需要也不使用多卡\n");
    ss::logWrite(ss::LogLevel::Info, "[gpu-info] renderer=%s created=%d core33=%d soft=%d",
                 renderer.toUtf8().constData(), int(created), int(coreOk), int(softRaster));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // 软件渲染的判定必须早于 QApplication：它决定加载哪个 opengl32。
    const EarlySwitches early = scanEarlySwitches(argc, argv);
    bool softwareGl = early.noGpu;
    if (!softwareGl && !early.forceGpu) softwareGl = rememberedSoftwareGl(early.settingsDir);
    if (softwareGl) {
        // 双保险：环境变量走 Qt 平台插件，attribute 走 QOpenGLWidget 的默认路径。
        // opengl32sw.dll 就在 exe 旁边（windeployqt 带的 Mesa llvmpipe），不需要装驱动。
        qputenv("QT_OPENGL", "software");
        QCoreApplication::setAttribute(Qt::AA_UseSoftwareOpenGL, true);
    }

    QSurfaceFormat fmt;
    fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setSwapInterval(softwareGl ? 0 : 1);   // 软件光栅化等垂直同步只会更卡
    fmt.setDepthBufferSize(0);
    fmt.setStencilBufferSize(0);
    QSurfaceFormat::setDefaultFormat(fmt);

    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("SpectraScope"));
    app.setOrganizationName(QStringLiteral("SpectraScope"));
    if (softwareGl) std::printf("render: software OpenGL（无 GPU 环境，Mesa llvmpipe）\n");

    // --version 最先处理：查个版本不该在用户目录里建日志
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--version") {
            std::printf("SpectraScope %s\n", ss::kAppVersion);
            return 0;
        }
    }

    // 落盘日志：默认 %LOCALAPPDATA%\SpectraScope\logs，--log-dir 可覆盖。
    // 放在 QApplication 之后：这时才有 org/app 名，也才可能拿到用户目录。
    ss::logInit(early.logDir.toStdString(), early.logLevel.toStdString());
    ss::logInstallCrashHandlers();
    qInstallMessageHandler([](QtMsgType t, const QMessageLogContext&, const QString& msg) {
        ss::LogLevel lv = ss::LogLevel::Info;
        if (t == QtDebugMsg) lv = ss::LogLevel::Debug;
        else if (t == QtWarningMsg) lv = ss::LogLevel::Warn;
        else if (t == QtCriticalMsg || t == QtFatalMsg) lv = ss::LogLevel::Error;
        ss::logWrite(lv, "[qt] %s", msg.toLocal8Bit().constData());
    });
    {
        const std::string head = std::string("启动 SpectraScope ") + ss::kAppVersion + " | render=" +
                                 (softwareGl ? "software" : "gpu") + " | qt=" + qVersion() +
                                 " | os=" + QSysInfo::prettyProductName().toStdString();
        ss::logLine(ss::LogLevel::Info, head);
        ss::logLine(ss::LogLevel::Info,
                    "命令行: " + app.arguments().join(QLatin1Char(' ')).toStdString());
        if (!ss::logFilePath().empty()) std::printf("log: %s\n", ss::logFilePath().c_str());
    }

    // --gpu-info：只诊断不开窗（诊断内容同时进日志）
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--gpu-info") return runGpuInfo(softwareGl);
    }

    QString file;
    QString shot;
    QString csv;
    QString detCsv;
    QString project;
    QString saveProjectPath;
    QString scanCsv;
    QString scanBatchDir;
    int scanJobs = 1;   // --jobs N：批量扫描的并发数（多核 / 将来多卡都走这一个旋钮）
    int crashProbe = 0; // --crash-probe 1|2：验日志的崩溃记录（1=未捕获异常，2=空指针），仅取证
    QString clipMeta;
    double clipSeconds = 2.0;
    double speed = 0.0;
    double inSeconds = -1.0;
    double outSeconds = -1.0;
    double aboveNoise = 8.0;
    bool scanUi = false;
    double seconds = 0;
    int hidePane = -1;
    int paneHeights[3] = {-1, -1, -1};
    bool layoutCheck = false;
    bool helpOverlay = false;
    QString gotoHz;
    QString watchDir;
    int stallUi = 0;
    int dumpStateMs = 0;
    QString shotWindow;
    int shotAfterMs = 0;
    QString themeName;
    bool audioWanted = false;
    bool listAudio = false;
    int audioDev = -1;
    int audioRateHz = 48000;
    double rowHeight = 0.0;
    int rightScroll = -1;
    bool presetSelfTest = false;
    QString settingsDir;
    QString scanDirUi;
    QString inspectPath;   // --inspect：只体检不开窗
    QString inspectUiPath; // --inspect-ui：直接弹出检查对话框（截图/手工核对用）
    QString inspectShotPath; // --inspect-shot：对话框自绘截图后退出（不依赖屏幕，不打扰桌面）
    bool inspectScatter = false;  // --inspect-scatter：截图时切到 I-Q 散点
    // 手填的采样率/中心频率（MHz）：raw 没有元数据时用它们标定，0 / <0 表示不填
    double inspectRateMhz = 0.0;
    double inspectCenterMhz = -1.0;
    bool noAutoPlay = false;      // --no-autoplay：取证"打开即暂停"的首帧
    int clickRow = -1;            // --click-row：模拟点检测表第 n 行（验色块标记）
    double measureLoGhz = -1.0;   // --measure lo hi：直接给测量区间（GHz，取证用）
    double measureHiGhz = -1.0;
    int fpsPick = 0;              // --fps：刷新率（帧/秒）
    int measureDragX1 = -1;       // --measure-drag：真的投 Shift+左键事件（控件内 x）
    int measureDragX2 = -1;
    QString scanOutUi;
    int colDragCol = -1;
    int colDragDelta = 0;
    int colMoveCol = -1;
    double seekSec = -1.0;        // 打开后跳到第几秒（验进度条/跳转清历史）
    int fftPick = 0;             // FFT 点数覆盖（4096–262144，0 = 自动）
    int wfHistory = -1;          // 瀑布历史（秒），-1 = 不动
    int wfTrim = -1;             // 瀑布满屏清空：1 开 / 0 关 / -1 不动
    double playSeconds = -1.0;   // >0 时按这个时长播完就退出（验证"播完暂停"）
    int replayAfterMs = -1;      // >0 时在这么多毫秒后点一次播放（验证重播清历史）
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString& a = args[i];
        if (a == "--selftest" && i + 1 < args.size()) seconds = args[++i].toDouble();
        else if (a == "--shot" && i + 1 < args.size()) shot = args[++i];
        else if (a == "--export-csv" && i + 1 < args.size()) csv = args[++i];
        else if (a == "--export-detections" && i + 1 < args.size()) detCsv = args[++i];
        else if (a == "--row-height" && i + 1 < args.size()) rowHeight = args[++i].toDouble();
        else if (a == "--right-scroll" && i + 1 < args.size()) rightScroll = args[++i].toInt();
        else if (a == "--preset-selftest") presetSelfTest = true;
        else if (a == "--settings" && i + 1 < args.size()) settingsDir = args[++i];
        else if (a == "--scan-dir-ui" && i + 1 < args.size()) scanDirUi = args[++i];
        else if (a == "--scan-out" && i + 1 < args.size()) scanOutUi = args[++i];
        else if (a == "--project" && i + 1 < args.size()) project = args[++i];
        else if (a == "--save-project" && i + 1 < args.size()) saveProjectPath = args[++i];
        else if (a == "--scan" && i + 1 < args.size()) scanCsv = args[++i];
        else if (a == "--scan-batch" && i + 1 < args.size()) scanBatchDir = args[++i];
        else if (a == "--jobs" && i + 1 < args.size()) scanJobs = std::max(1, args[++i].toInt());
        else if (a == "--crash-probe" && i + 1 < args.size()) crashProbe = args[++i].toInt();
        else if (a == "--export-clip" && i + 1 < args.size()) clipMeta = args[++i];
        else if (a == "--clip-seconds" && i + 1 < args.size()) clipSeconds = args[++i].toDouble();
        else if (a == "--speed" && i + 1 < args.size()) speed = args[++i].toDouble();
        else if (a == "--in" && i + 1 < args.size()) inSeconds = args[++i].toDouble();
        else if (a == "--out" && i + 1 < args.size()) outSeconds = args[++i].toDouble();
        else if (a == "--above-noise" && i + 1 < args.size()) aboveNoise = args[++i].toDouble();
        else if (a == "--scan-ui") scanUi = true;
        else if (a == "--check-layout") layoutCheck = true;
        else if (a == "--col-drag" && i + 2 < args.size()) {
            colDragCol = args[++i].toInt();
            colDragDelta = args[++i].toInt();
        }
        else if (a == "--col-move" && i + 1 < args.size()) colMoveCol = args[++i].toInt();
        else if (a == "--fft" && i + 1 < args.size()) fftPick = args[++i].toInt();
        else if (a == "--seek" && i + 1 < args.size()) seekSec = args[++i].toDouble();
        else if (a == "--wf-history" && i + 1 < args.size()) wfHistory = args[++i].toInt();
        else if (a == "--wf-trim" && i + 1 < args.size()) wfTrim = args[++i].toInt();
        else if (a == "--play-seconds" && i + 1 < args.size()) playSeconds = args[++i].toDouble();
        else if (a == "--replay" && i + 1 < args.size()) replayAfterMs = args[++i].toInt();
        else if (a == "--help-overlay") helpOverlay = true;
        else if (a == "--goto" && i + 1 < args.size()) gotoHz = args[++i];
        else if (a == "--watch" && i + 1 < args.size()) watchDir = args[++i];
        else if (a == "--stall-ui" && i + 1 < args.size()) stallUi = args[++i].toInt();
        else if (a == "--shot-window" && i + 1 < args.size()) shotWindow = args[++i];
        else if (a == "--shot-after" && i + 1 < args.size()) shotAfterMs = args[++i].toInt();
        else if (a == "--theme" && i + 1 < args.size()) themeName = args[++i];
        else if (a == "--dump-state" && i + 1 < args.size()) dumpStateMs = args[++i].toInt();
        else if (a == "--audio") {
            // 允许 --audio 不带参数（用第一个设备）
            audioWanted = true;
            if (i + 1 < args.size() && !args[i + 1].startsWith("--")) audioDev = args[++i].toInt();
        }
        else if (a == "--audio-rate" && i + 1 < args.size()) audioRateHz = args[++i].toInt();
        else if (a == "--list-audio") listAudio = true;
        else if (a == "--inspect" && i + 1 < args.size()) inspectPath = args[++i];
        else if (a == "--inspect-ui" && i + 1 < args.size()) inspectUiPath = args[++i];
        else if (a == "--inspect-shot" && i + 1 < args.size()) inspectShotPath = args[++i];
        else if (a == "--inspect-scatter") inspectScatter = true;
        else if (a == "--inspect-rate" && i + 1 < args.size()) inspectRateMhz = args[++i].toDouble();
        else if (a == "--inspect-center" && i + 1 < args.size()) inspectCenterMhz = args[++i].toDouble();
        else if (a == "--rate" && i + 1 < args.size()) inspectRateMhz = args[++i].toDouble();
        else if (a == "--center" && i + 1 < args.size()) inspectCenterMhz = args[++i].toDouble();
        else if (a == "--no-autoplay") noAutoPlay = true;
        else if (a == "--no-gpu" || a == "--gpu") { /* 已在 QApplication 之前处理，这里只是别当成文件名 */ }
        else if (a == "--click-row" && i + 1 < args.size()) clickRow = args[++i].toInt();
        else if (a == "--fps" && i + 1 < args.size()) fpsPick = args[++i].toInt();
        else if (a == "--measure-drag" && i + 2 < args.size()) {
            measureDragX1 = args[++i].toInt();
            measureDragX2 = args[++i].toInt();
        }
        else if (a == "--measure" && i + 2 < args.size()) {
            measureLoGhz = args[++i].toDouble();
            measureHiGhz = args[++i].toDouble();
        }
        else if (a == "--hide-pane" && i + 1 < args.size()) hidePane = args[++i].toInt();
        else if (a == "--pane-sizes" && i + 1 < args.size()) {
            const QStringList parts = args[++i].split(QLatin1Char(','));
            for (int k = 0; k < 3 && k < parts.size(); ++k) paneHeights[k] = parts[k].toInt();
        }
        else if (a == "--log-dir" && i + 1 < args.size()) ++i;          // 日志目录已在早扫描里生效
        else if (a == "--log-level" && i + 1 < args.size()) ++i;
        else if (!a.startsWith("--")) file = a;
    }

    // --crash-probe：故意崩一次，验证"崩之前日志已经落盘"这件事真的成立
    if (crashProbe == 1) {
        SS_LOGE("crash-probe: 即将抛出未捕获异常");
        throw std::runtime_error("crash-probe-1");
    }
    if (crashProbe == 2) {
        SS_LOGE("crash-probe: 即将解引用空指针");
        volatile int* p = nullptr;
        *p = 1;
    }


    // 配置隔离（ctest 用）：把 QSettings 指到 INI 目录，别动用户注册表里的窗口布局与预设。
    // 必须在构造 ScopeWindow 之前设，它一建出来就读 ui/theme、分栏高度这些。
    if (!settingsDir.isEmpty()) {
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    }

    // 声卡设备枚举：纯命令行活，不需要窗口
    if (listAudio) {
        const auto devs = ss::AudioSource::devices();
        if (devs.empty()) {
            std::printf("没有可用的录音设备（waveIn 枚举为 0）\n");
            return 3;
        }
        for (const auto& d : devs)
            std::printf("[%d] %s（%d ch）\n", d.index, d.name.c_str(), d.channels);
        return 0;
    }

    // 文件体检（--inspect）：不开窗，只读前几千个样本把"参数对不对"说清楚。
    // 与导入对话框共用 ss::probeFile，所以命令行看到的结论和界面里那条黄字不会分叉。
    if (!inspectPath.isEmpty()) {
        ss::FileProbeResult r;
        std::string perr;
        if (!ss::probeFile(inspectPath.toStdString(), ss::SampleType::CI16, false, r, perr)) {
            std::printf("体检失败: %s\n", perr.c_str());
            return 2;
        }
        auto fmtBytes = [](long long b) {
            char t[64];
            if (b >= (1LL << 20)) std::snprintf(t, sizeof t, "%.1f MB", double(b) / (1 << 20));
            else if (b >= 1024) std::snprintf(t, sizeof t, "%.1f KB", double(b) / 1024.0);
            else std::snprintf(t, sizeof t, "%lld B", b);
            return std::string(t);
        };
        const auto& st = r.stats;
        // 手填参数优先：raw 没有元数据时这是唯一出处，也用来纠正写错的元数据
        if (inspectRateMhz > 0) {
            r.sampleRateHz = inspectRateMhz * 1e6;
            r.durationSec = r.sampleRateHz > 0 ? double(r.sampleCount) / r.sampleRateHz : 0.0;
        }
        if (inspectCenterMhz >= 0) r.centerHz = inspectCenterMhz * 1e6;
        const char* mark = (inspectRateMhz > 0 || inspectCenterMhz >= 0) ? "（手填）" : "";
        std::printf("文件      %s\n", inspectPath.toUtf8().constData());
        std::printf("类型      %s · %s · %s%s\n",
                    std::string(ss::SampleFormat::typeToSigMf(r.fmt.type)).c_str(),
                    r.fmt.isComplex() ? "复" : "实", r.fmt.bigEndian ? "大端" : "小端",
                    r.formatFromMeta ? "（来自元数据）" : "（按 ci16 猜测）");
        std::printf("样本      %lld（数据区 %s）\n", (long long)r.sampleCount,
                    fmtBytes((long long)r.dataBytes).c_str());
        std::printf("时长      %.3f s @ %.3f MHz%s\n", r.durationSec, r.sampleRateHz / 1e6, mark);
        std::printf("中心      %.6f MHz%s\n", r.centerHz / 1e6, mark);
        std::printf("统计      峰值 %.1f dBFS / RMS %.1f dBFS / 直流 I %+.4f Q %+.4f / "
                    "削波 %.2f%% / IQ 不平衡 %.2f dB\n",
                    st.peakDb(), st.rmsDb(), st.dcI, st.dcQ, st.clipPct, st.iqImbalanceDb);
        std::printf("结论      %s\n", ss::probeVerdict(r).c_str());
        for (const auto& w : r.warnings) std::printf("告警      %s\n", w.c_str());
        return 0;
    }

    // 批量扫描：--scan-batch <dir> [--scan out.csv]，默认落在 <dir>/scan_batch.csv
    if (!scanBatchDir.isEmpty()) {
        const QString out = scanCsv.isEmpty() ? QDir(scanBatchDir).filePath("scan_batch.csv")
                                             : scanCsv;
        return runScanBatch(scanBatchDir, out, aboveNoise, scanJobs);
    }

    // 扫描是纯命令行活，不建窗、不要 GL 上下文
    if (!scanCsv.isEmpty()) {
        if (file.isEmpty()) {
            std::printf("用法: spectrascope.exe <file> --scan out.csv [--above-noise dB]\n");
            return 2;
        }
        return runScan(file, scanCsv, aboveNoise);
    }

    // 主题：命令行覆盖 QSettings。必须在建窗口之前设——构造里要按它建菜单、铺色板
    if (!themeName.isEmpty()) {
        ss::theme::Mode m = ss::theme::Mode::Dark;
        if (ss::theme::parseMode(themeName, &m)) ss::theme::setMode(m);
        else std::printf("未知主题: %s（可选 dark / light）\n", qPrintable(themeName));
    }

    ScopeWindow w(nullptr, softwareGl);
    // GUI 里打开文件默认停在第一帧（先看清采样率/中心频率/时长）；
    // 带参数跑（自检、截图、导出、回放取证…）要的是"打开就走"，保持旧行为。
    if (args.size() > 1) w.setAutoPlayOnOpen(!noAutoPlay);
    if (fftPick > 0) w.setFftOverride(fftPick);
    if (fpsPick > 0) w.setRowsPerSec(fpsPick);
    w.setSoftwareRendering(softwareGl);
    w.show();

    // 没有 3D 加速的机器第一次跑（GL 3.3 core 建不起来）：把结论记住，然后用软件渲染
    // 重启自己。只重启一次——软件模式下再失败就直接报错，不来回弹窗。
    QTimer::singleShot(3500, &w, [&w, softwareGl] {
        if (w.waterfallReady()) return;
        if (softwareGl) {
            std::printf("FATAL: 软件渲染（opengl32sw）也没能初始化瀑布，检查 App 目录下是否有 opengl32sw.dll\n");
            SS_LOGE("软件渲染也未能初始化瀑布（opengl32sw.dll 缺失或被拦？），放弃");
            return;
        }
        QSettings().setValue(QStringLiteral("ui/softwareGl"), true);
        std::printf("GL 初始化失败：已记录 ui/softwareGl=true，正在用软件渲染重启\n");
        SS_LOGW("GL 3.3 core 初始化失败：已写 ui/softwareGl=true，带 --no-gpu 重启一次");
        const QStringList all = QCoreApplication::arguments();
        QStringList pass;
        for (int i = 1; i < all.size(); ++i) {
            if (all[i] == QStringLiteral("--gpu") || all[i] == QStringLiteral("--no-gpu")) continue;
            pass << all[i];
        }
        pass << QStringLiteral("--no-gpu");
        QProcess::startDetached(all.value(0), pass);
        QCoreApplication::quit();
    });

    if (!file.isEmpty()) {
        // 手填标定（--rate/--center，单位 MHz）：必须在 openFile 之前交给窗口，
        // 时间轴、RBW、频率轴与导出头都由它算
        if (inspectRateMhz > 0 || inspectCenterMhz >= 0)
            w.setNextFileParams(inspectRateMhz > 0 ? inspectRateMhz * 1e6 : 0.0,
                                inspectCenterMhz >= 0 ? inspectCenterMhz * 1e6 : -1.0);
        QString err;
        if (!w.openFile(file, &err)) {
            std::printf("打开文件失败: %s\n", qPrintable(err));
            SS_LOGE("打开文件失败: %s", err.toUtf8().constData());
            if (seconds > 0) return 2;
        }
    }

    // 声卡是"可选实时输入"：给了 --audio 就走实时分支（文件与声卡同时给时以声卡为准）
    if (audioWanted) {
        QString err;
        if (!w.openAudio(audioDev, audioRateHz, &err)) {
            std::printf("打开声卡失败: %s\n", qPrintable(err));
            if (seconds > 0) return 2;
        } else {
            std::printf("声卡已打开: %s\n", qPrintable(w.audioDescription()));
        }
    }

    if (!project.isEmpty()) {
        QString err;
        if (!w.loadProject(project, &err)) {
            std::printf("载入工程失败: %s\n", qPrintable(err));
            return 2;
        }
        std::printf("工程已载入: %s\n", qPrintable(project));
    }

    // 批量扫描（UI 编排路径）：命令行给目录与输出，走与菜单完全相同的那条后台队列。
    // 退出码 0 = 整批跑完；2 = 没启动（目录/CSV 问题）；3 = 中途被取消
    if (!scanDirUi.isEmpty()) {
        QObject::connect(&w, &ScopeWindow::batchScanFinished, &app, [&app](int files, int dets) {
            std::printf("批量扫描完成: %d 个文件 / %d 条检出\n", files, dets);
            app.exit(0);
        });
        QTimer::singleShot(700, &w, [&w, scanDirUi, scanOutUi] {
            QString err;
            const int n = w.scanDirInBackground(scanDirUi, scanOutUi, &err);
            if (n <= 0) {
                std::printf("批量扫描没启动: %s\n", qPrintable(err));
                QCoreApplication::exit(2);
                return;
            }
            std::printf("批量扫描队列: %d 个文件 → %s\n", n, qPrintable(scanOutUi));
        });
    }

    // 预设自检：走菜单里那两条路径做一次往返（存 → 改乱 → 套回来 → 比对 → 还原）
    if (presetSelfTest) {
        QTimer::singleShot(600, &w, [&w] {
            QString err;
            const bool ok = w.presetSelfTest(&err);
            std::printf("预设自检: %s%s\n", ok ? "PASS" : "FAIL",
                        ok ? "" : qPrintable(QStringLiteral("（%1）").arg(err)));
            QCoreApplication::exit(ok ? 0 : 3);
        });
    }

    if (!saveProjectPath.isEmpty()) {
        // 无交互存盘：让 UI 跑起来攒出标记/范围再写，退出码 3 = 写失败
        QObject::connect(&w, &ScopeWindow::selftestFinished, &app, &QApplication::exit);
        w.play();
        QTimer::singleShot(2000, &w, [&w, saveProjectPath] {
            QString err;
            const bool ok = w.saveProject(saveProjectPath, &err);
            if (ok) std::printf("工程已保存 → %s\n", qPrintable(saveProjectPath));
            else std::printf("保存工程失败: %s\n", qPrintable(err));
            QCoreApplication::exit(ok ? 0 : 3);
        });
    }

    if (seconds > 0) {
        QObject::connect(&w, &ScopeWindow::selftestFinished, &app, &QApplication::exit);
        w.setUiStallMs(stallUi);
        // 等窗口真正映射、GL 上下文建好再开始计时
        QTimer::singleShot(300, &w, [&w, seconds, shot] { w.runSelftest(seconds, shot); });
    }

    if (dumpStateMs > 0) w.dumpStateAfter(dumpStateMs);

    // 三栏布局自检：等布局算完（窗口映射后 ~400 ms）再断言，退出码 0/3
    if (layoutCheck) {
        QTimer::singleShot(500, &w, [&w, shot] {
            int checks = 0, fails = 0;
            auto expect = [&](bool ok, const char* what) {
                ++checks;
                if (!ok) {
                    ++fails;
                    std::printf("  FAIL  %s\n", what);
                }
            };
            // 显隐之后几何要等一轮 layout 事件才落地：断言前先把事件队列抽干
            auto settle = [] {
                for (int k = 0; k < 3; ++k)
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            };
            const QString names[3] = {w.paneObjectName(0), w.paneObjectName(1), w.paneObjectName(2)};
            // 上次关窗时的布局会被恢复，这里先摆回"全显示"再断言
            for (int i = 0; i < 3; ++i) w.showPane(i, true);
            settle();
            expect(names[0] == QStringLiteral("paneSpectrum"), "频谱面板 objectName");
            expect(names[1] == QStringLiteral("paneWaterfall"), "瀑布面板 objectName");
            expect(names[2] == QStringLiteral("paneSignalList"), "信号列表面板 objectName");
            expect(w.isPaneShown(0) && w.isPaneShown(1) && w.isPaneShown(2), "三块都能显示");

            // 拖分隔条等价操作：直接给三块定高，返回的必须是夹过边界的真实值
            const QList<int> s = w.setPaneSizes(400, 320, 200);
            expect(s.size() == 3, "分栏有 3 段");
            const int64_t sum = int64_t(s.value(0)) + s.value(1) + s.value(2);
            std::printf("  分栏高度 %d / %d / %d（合计 %lld）\n", s.value(0), s.value(1), s.value(2),
                        static_cast<long long>(sum));
            expect(s.value(0) >= 150 && s.value(1) >= 150 && s.value(2) >= 100, "三块都拿到合理高度");

            // 隐藏一块：别人占位，藏起来那块真的不占高度（QSplitter 的 sizes() 会留旧值，
            // 所以这里看控件的实际高度）
            w.showPane(1, false);
            settle();
            expect(!w.isPaneShown(1), "隐藏瀑布生效");
            expect(w.paneHeight(1) == 0, "隐藏后面板不占高度");
            const int usedAfterHide = w.paneHeight(0) + w.paneHeight(2);
            std::printf("  隐藏后 频谱 %d + 列表 %d = %d / 区域 %d\n", w.paneHeight(0),
                        w.paneHeight(2), usedAfterHide, w.paneAreaHeight());
            expect(usedAfterHide >= w.paneAreaHeight() - 3 * 8, "隐藏后空间让给剩下两块");

            // 再放出来：要恢复成看得见的高度，不能压成一条缝
            w.showPane(1, true);
            settle();
            expect(w.isPaneShown(1), "瀑布恢复显示");
            expect(w.paneHeight(1) >= 100, "恢复后高度够看");
            std::printf("  恢复后 %d / %d / %d\n", w.paneHeight(0), w.paneHeight(1), w.paneHeight(2));

            // 三块全想藏：最后一块必须拒绝，界面不能变成一块空白
            w.showPane(0, false);
            w.showPane(1, false);
            w.showPane(2, false);
            settle();
            expect(w.isPaneShown(0) || w.isPaneShown(1) || w.isPaneShown(2), "至少保留一块面板");
            for (int i = 0; i < 3; ++i) w.showPane(i, true);
            settle();
            expect(w.isPaneShown(0) && w.isPaneShown(1) && w.isPaneShown(2), "全部显示可用");

            // 检测表：八列且每一列都能拖宽（"下面的列表至少也要能左右拖动列"）
            if (auto* dt = w.findChild<QTableWidget*>(QStringLiteral("detTable"))) {
                expect(dt->columnCount() == 8, "检测表 8 列（含 SNR/OBW/占空比/漂移）");
                bool allInteractive = true;
                for (int c = 0; c < dt->columnCount(); ++c)
                    allInteractive =
                        allInteractive &&
                        dt->horizontalHeader()->sectionResizeMode(c) == QHeaderView::Interactive;
                expect(allInteractive, "检测表每一列都能左右拖");
                expect(dt->horizontalHeader()->sectionsMovable(), "检测表列序可拖动");
                std::printf("  检测表列宽 ");
                int sumW = 0;
                for (int c = 0; c < dt->columnCount(); ++c) {
                    std::printf("%d ", dt->columnWidth(c));
                    sumW += dt->columnWidth(c);
                }
                std::printf("= %d px / 视口 %d px\n", sumW, dt->viewport()->width());
                // 用户的原话是"列表初始化应该是填满整个列，不应该有空的"：
                // 所以八列宽度之和必须贴着视口，留 6 px 容差（滚动条/边框取整）。
                expect(qAbs(sumW - dt->viewport()->width()) <= 6,
                       "八列合计正好铺满视口，右侧不留空");
                // 光看 resizeMode 不够：真投一遍拖动事件，确认分隔线真的会改列宽
                const int d1 = w.probeDetectionColumnDrag(0, 80);
                std::printf("  拖动第 1 列 +80 px → 实际 %+d px，列宽 ", d1);
                for (int c = 0; c < dt->columnCount(); ++c) std::printf("%d ", dt->columnWidth(c));
                std::printf("\n");
                expect(d1 >= 60, "拖第 1 列分隔线真的变宽");
                const int d2 = w.probeDetectionColumnDrag(7, -24);
                expect(d2 <= -12, "拖最后一列分隔线真的变窄");
                expect(w.probeDetectionColumnMove(7), "把末列拖到最前，列序真的变了");
                std::printf("  现在第 1 列是：%s\n",
                            dt->horizontalHeaderItem(0)->text().toUtf8().constData());
            } else {
                expect(false, "找得到检测表");
            }

            // 瀑布：满屏清空开关与历史长度都得能在运行期改（纹理容量固定 600 s，
            // 显示窗口是另一层参数，所以这里改完不用重建控件）。
            const int histBefore = w.waterfallHistorySeconds();
            w.setWaterfallHistorySeconds(5);
            expect(w.waterfallHistorySeconds() == 5, "瀑布历史可以运行期改成 5 s");
            w.setWaterfallHistorySeconds(histBefore);
            const bool trimBefore = w.waterfallTrim();
            w.setWaterfallTrim(false);
            expect(!w.waterfallTrim(), "瀑布清空可以关（改回堆积）");
            w.setWaterfallTrim(true);
            expect(w.waterfallTrim(), "瀑布清空可以开");
            w.setWaterfallTrim(trimBefore);
            std::printf("  瀑布翻页线 %lld（历史 %d s，%s）\n", (long long)w.waterfallClearRow(),
                        w.waterfallHistorySeconds(), w.waterfallTrim() ? "满屏清空" : "堆积");

            // 表格在中间栏是"主表格"：要能撑高，不再是右栏那 150 px
            if (!shot.isEmpty()) w.grab().save(shot);
            std::printf("布局自检: %d 项断言, %d 项失败\n", checks, fails);
            QCoreApplication::exit(fails == 0 ? 0 : 3);
        });
    }

    // 列宽/列序探针：不靠 resizeMode 断言，直接往表头投真实鼠标事件，退出码 0/3
    if (colDragCol >= 0 || colMoveCol >= 0) {
        QTimer::singleShot(600, &w, [&w, colDragCol, colDragDelta, colMoveCol] {
            int fails = 0;
            if (colDragCol >= 0) {
                const int d = w.probeDetectionColumnDrag(colDragCol, colDragDelta);
                if (d == INT_MIN) {
                    std::printf("列宽探针: 列号 %d 无效\n", colDragCol);
                    ++fails;
                } else {
                    std::printf("列宽探针: 第 %d 列 拖动 %+d px → 实际 %+d px\n", colDragCol + 1,
                                colDragDelta, d);
                    if (std::abs(d - colDragDelta) > 6) ++fails;
                }
            }
            if (colMoveCol >= 0) {
                const bool moved = w.probeDetectionColumnMove(colMoveCol);
                std::printf("列序探针: 第 %d 列搬到最前 = %s\n", colMoveCol + 1,
                            moved ? "成功" : "没动");
                if (!moved) ++fails;
            }
            std::printf("列宽探针: %s\n", fails == 0 ? "PASS" : "FAIL");
            QCoreApplication::exit(fails == 0 ? 0 : 3);
        });
    }

    if (!csv.isEmpty()) {
        // 无交互导出：先让它自己跑起来攒几帧，再走与菜单完全相同的那条写盘路径，
        // 这样 CSV 的内容在 ctest / 脚本里都能复核，不用手点对话框。
        QObject::connect(&w, &ScopeWindow::selftestFinished, &app, &QApplication::exit);
        w.play();
        QTimer::singleShot(2500, &w, [&w, csv] {
            QString err;
            const int rows = w.saveSpectrumCsv(csv, &err);
            if (rows > 0)
                std::printf("CSV: %d 行 → %s\n", rows, qPrintable(csv));
            else
                std::printf("CSV 导出失败: %s\n", qPrintable(err));
            QCoreApplication::exit(rows > 0 ? 0 : 3);
        });
    }

    if (!detCsv.isEmpty()) {
        // 检测要攒几条命中才有意义：跑 8 s（约 480 行）再写，退出码 3 = 一条都没检出
        QObject::connect(&w, &ScopeWindow::selftestFinished, &app, &QApplication::exit);
        w.play();
        QTimer::singleShot(8000, &w, [&w, detCsv] {
            QString err;
            const int n = w.saveDetectionsCsv(detCsv, &err);
            if (n > 0)
                std::printf("检测 CSV: %d 条 → %s\n", n, qPrintable(detCsv));
            else
                std::printf("检测导出失败: %s\n", qPrintable(err));
            QCoreApplication::exit(n > 0 ? 0 : 3);
        });
    }

    if (rowHeight > 0) w.setRowHeightPx(rowHeight);
    // 取证：滚到右栏下半截。等布局算完再滚，否则 scrollbar 的 range 还是 0
    if (rightScroll >= 0)
        QTimer::singleShot(700, &w, [&w, rightScroll] { w.scrollRightPanelTo(rightScroll); });

    // 三栏布局取证：--hide-pane 藏一块（0 频谱 / 1 瀑布 / 2 信号列表），
    // --pane-sizes 直接定三块高度，等价于用户拖完分隔条松手
    if (hidePane >= 0 || layoutCheck)
        w.setPersistLayout(false);   // 取证/自检用的布局别写进用户习惯里
    if (hidePane >= 0) w.showPane(hidePane, false);
    if (paneHeights[0] >= 0 || paneHeights[1] >= 0 || paneHeights[2] >= 0) {
        const QList<int> got = w.setPaneSizes(paneHeights[0], paneHeights[1], paneHeights[2]);
        std::printf("分栏高度: %d / %d / %d\n", got.value(0), got.value(1), got.value(2));
    }

    // 后台扫描取证：等窗口稳下来再触发，好让截图脚本抓到进度对话框或结果表
    if (!file.isEmpty() && scanUi) {
        QTimer::singleShot(1200, &w, [&w] { w.scanInBackground(); });
    }

    if (helpOverlay) QTimer::singleShot(900, &w, [&w] { w.showShortcuts(); });
    // 取证：等检测表攒出几行后，等价于点一下第 n 行，看频谱上的带宽色块
    if (clickRow >= 0) {
        // 检测表要攒出第一行才有得点：每 300 ms 试一次，成功即停（最多 6 s）
        auto* retry = new QTimer(&w);
        retry->setInterval(300);
        auto tries = std::make_shared<int>(0);
        QObject::connect(retry, &QTimer::timeout, &w, [&w, retry, clickRow, tries] {
            if (w.selectDetectionRow(clickRow) || ++*tries > 20) {
                retry->stop();
                std::printf("click-row: %s\n", *tries > 20 ? "timeout" : "ok");
            }
        });
        retry->start();
    }

    if (measureLoGhz > 0 && measureHiGhz > measureLoGhz) {
        QTimer::singleShot(1500, &w, [&w, measureLoGhz, measureHiGhz] {
            w.setMeasureBandHz(measureLoGhz * 1e9, measureHiGhz * 1e9);
        });
    }

    // 取证：不绕过手势，直接往频谱控件投 Shift+左键 按下/移动/松开
    if (measureDragX1 >= 0 && measureDragX2 > measureDragX1) {
        QTimer::singleShot(1500, &w, [&w, measureDragX1, measureDragX2] {
            const bool ok = w.simulateMeasureDrag(measureDragX1, measureDragX2);
            std::printf("measure-drag: %s\n", ok ? "ok" : "no-band");
        });
    }

    // 导入检查对话框的"无交互"版本：跳过文件选择框，直接按给定文件弹出来，
    // 用来截图核对与手工挑样点类型。对话框不删：--shot-window 抓完主窗口就退出。
    if (!inspectUiPath.isEmpty() || !inspectShotPath.isEmpty()) {
        const QString target = inspectUiPath.isEmpty() ? file : inspectUiPath;
        QTimer::singleShot(600, &w, [&w, target, inspectShotPath, inspectScatter, inspectRateMhz,
                                     inspectCenterMhz] {
            auto* dlg = new FileInspectDialog(&w);
            if (!dlg->loadFile(target)) std::printf("体检失败：%s\n", qPrintable(target));
            // 手填采样率/中心频率：截图与手工核对都走这条，验证"填了就按填的算"
            if (inspectRateMhz > 0 || inspectCenterMhz >= 0) {
                dlg->setParams(inspectRateMhz > 0 ? inspectRateMhz * 1e6 : 0.0,
                               inspectCenterMhz >= 0 ? inspectCenterMhz * 1e6 : -1.0);
                std::printf("inspect params: rate=%.6f MHz center=%.6f MHz\n", dlg->chosenRateHz() / 1e6,
                            dlg->chosenCenterHz() / 1e6);
            }
            dlg->show();
            dlg->raise();
            dlg->activateWindow();
            if (inspectScatter) dlg->setScatterMode(true);
            if (!inspectShotPath.isEmpty()) {
                // 用控件自绘抓图：不截屏、不依赖窗口是否被别的窗口盖住
                QTimer::singleShot(500, dlg, [dlg, inspectShotPath] {
                    const bool ok = dlg->grab().save(inspectShotPath);
                    std::printf("inspect shot: %s (%s)\n", qPrintable(inspectShotPath), ok ? "ok" : "fail");
                    QCoreApplication::quit();
                });
            }
        });
    }

    // 瀑布参数与播放语义的取证开关。三种事都能单独验：
    //   --wf-history 1 --wf-trim 1   看"写满一屏就清屏"（翻页线往前推，画面从空重新积累）
    //   --play-seconds 0.5           播到这个时长后自动退出，用 --dump-state 读出"停在末尾且已暂停"
    //   --replay 800                 800 ms 后点一次播放，验证"从头重播 + 历史清空"
    if (wfHistory > 0) w.setWaterfallHistorySeconds(wfHistory);
    if (wfTrim >= 0) w.setWaterfallTrim(wfTrim != 0);
    if (replayAfterMs > 0) {
        QTimer::singleShot(replayAfterMs, &w, [&w] {
            std::printf("重播前: atEnd=%d clearRow=%lld rows=%lld\n", int(w.atPlaybackEnd()),
                        (long long)w.waterfallClearRow(), (long long)w.waterfallHistorySeconds());
            w.play();   // 播在末尾 → 走 restartFromHead：清历史 + 从头
            std::printf("重播后: atEnd=%d clearRow=%lld\n", int(w.atPlaybackEnd()),
                        (long long)w.waterfallClearRow());
        });
    }
    if (seekSec >= 0) {
        QTimer::singleShot(700, &w, [&w, seekSec] {
            const int64_t before = w.positionSamples();
            w.seekToSeconds(seekSec);
            std::printf("跳转: %lld → %lld 样本（%.3f s），历史已清\n", (long long)before,
                        (long long)w.positionSamples(), seekSec);
        });
    }
    if (playSeconds > 0) {
        // 播到这个时间点再判：文件早就播完了，正确状态是"停在末尾 + 已暂停"。
        // 退出码 0 = 播完确实停了，3 = 还在播（说明到头没停，正是用户报的那个问题）。
        QTimer::singleShot(int(playSeconds * 1000), &w, [&w] {
            const bool ended = w.atPlaybackEnd();
            const bool stopped = !w.isPlaying();
            std::printf("播完判定: atEnd=%d 已暂停=%d → %s\n", int(ended), int(stopped),
                        (ended && stopped) ? "PASS（播完停下，按钮该显示重播）" : "FAIL");
            QCoreApplication::exit((ended && stopped) ? 0 : 3);
        });
    }

    // Ctrl+G 的无交互版本：跳完立刻截图，用来核对视图中心真的挪过去了
    if (!gotoHz.isEmpty()) {
        QTimer::singleShot(400, &w, [&w, gotoHz] {
            QString err;
            if (w.gotoFrequencyPublic(gotoHz.toDouble(), &err))
                std::printf("已跳到 %s Hz\n", qPrintable(gotoHz));
            else
                std::printf("跳转失败: %s\n", qPrintable(err));
        });
    }

    // 监视目录（与「工程 → 监视目录」同一条路径）：起窗后开始盯，新文件自动打开
    if (!watchDir.isEmpty()) QTimer::singleShot(600, &w, [&w, watchDir] { w.setWatchDir(watchDir); });

    // 整窗取证：DWM 下 PrintWindow 在锁屏/无桌面会话里常常只抓到标题栏，
    // 这里用 Qt 自己的 grab（走 GL 帧缓冲读回、不依赖桌面合成），能稳定拿完整界面。
    if (!shotWindow.isEmpty()) {
        const int delay = shotAfterMs > 0 ? shotAfterMs : 500;
        QTimer::singleShot(delay, &w, [&w, shotWindow] {
            if (w.grab().save(shotWindow)) std::printf("整窗截图: %s\n", qPrintable(shotWindow));
            else std::printf("整窗截图失败: %s\n", qPrintable(shotWindow));
        });
    }

    // 播放控制必须等文件打开（入/出点按采样率换算），所以放在 openFile 之后
    if (speed > 0) w.setSpeed(speed);
    if (inSeconds >= 0) w.setInSeconds(inSeconds);
    if (outSeconds >= 0) w.setOutSeconds(outSeconds);

    if (!clipMeta.isEmpty()) {
        // 片段导出：先跑 3 s 让播放头真的往前走，再抠"最近 N 秒"
        QObject::connect(&w, &ScopeWindow::selftestFinished, &app, &QApplication::exit);
        w.setClipSeconds(clipSeconds);
        w.play();
        QTimer::singleShot(3000, &w, [&w, clipMeta, clipSeconds] {
            QString err;
            const bool ok = w.saveClip(clipMeta, clipSeconds, &err);
            if (ok) std::printf("片段已导出（%g s）→ %s\n", clipSeconds, qPrintable(clipMeta));
            else std::printf("片段导出失败: %s\n", qPrintable(err));
            QCoreApplication::exit(ok ? 0 : 3);
        });
    }

    return app.exec();
}

