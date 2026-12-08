// SpectraScopeScan：批量扫描的命令行版，刻意一个 Qt 符号都不链接。
//
// 为什么单独出一个 exe：Qt 6.8 的 Qt6Core.dll 用到 SetThreadDescription 这类
// Windows 10 才有的 API，在 Server 2012 R2 / 2008 R2 这类机器上会在加载器阶段
// 直接报「无法定位程序输入点」，界面版根本起不来。而实验室那台多卡服务器需要
// 的只是「把一个目录扫一遍、出一份 CSV」，不需要界面。
//
// spectrascope_core 与 spectrascope_dsp 本来就没有 Qt 依赖（见 CMakeLists），
// 所以这个入口只链接它们，能编译成单文件、静态运行时的 exe，拷过去就能跑；
// 将来接 CUDA 也是接在这条线上，界面不受影响。
//
// 扫描口径与界面版 `--scan-batch` 完全一致：同一份 FileScanner、同一个
// kBatchCsvHeader、同一个 writeBatchRows，所以两边的 CSV 可以直接 diff。

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/Log.hpp"
#include "dsp/FileScanner.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

// 日志是 UTF-8，而 std::filesystem::path::string() 在 Windows 下是本地代码页（GBK）。
// 不转就会和 v4.2 修掉的那个坑一样：日志里中文全是乱码。
std::string toUtf8(const std::string& local) {
#ifdef _WIN32
    if (local.empty()) return local;
    const int wn = MultiByteToWideChar(CP_ACP, 0, local.c_str(), -1, nullptr, 0);
    if (wn <= 0) return local;
    std::wstring w(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_ACP, 0, local.c_str(), -1, w.data(), wn);
    const int un = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return local;
    std::string u(static_cast<size_t>(un), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, u.data(), un, nullptr, nullptr);
    if (!u.empty() && u.back() == '\0') u.pop_back();
    return u;
#else
    return local;
#endif
}

bool hasExt(const fs::path& p, const char* want) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e == want;
}

void usage() {
    std::printf(
        "SpectraScopeScan %s —— 批量扫描（无 Qt，老 Windows 也能跑）\n\n"
        "用法:\n"
        "  SpectraScopeScan --scan-batch <目录> [--scan <out.csv>] [--jobs N]\n"
        "                   [--above-noise dB] [--rows N]\n\n"
        "参数:\n"
        "  --scan-batch <目录>   扫这个目录下的 *.sigmf-meta / *.wav\n"
        "  --scan <csv>          输出 CSV（默认 scan.csv）\n"
        "  --jobs N              并发线程数，默认 1；N 可取这个目录里的文件数\n"
        "  --above-noise dB      检测阈值 = 噪声底 + N dB，默认 8\n"
        "  --rows N              行速率（每秒多少帧），默认 60，与界面一致\n"
        "  --log-dir <目录>      日志落点（默认 %%LOCALAPPDATA%%\\SpectraScope\\logs）\n"
        "  --log-level L         debug|info|warn|error，默认 info\n"
        "  --version             只打印版本\n"
        "  -h, --help            这份帮助\n\n"
        "退出码: 0=有检出  3=扫完但没检出或写不出  2=参数/目录错误\n",
        ss::kAppVersion);
}

}  // namespace

int main(int argc, char** argv) {
    std::string dir, out = "scan.csv", logDir, logLevel = "info";
    int jobs = 1;
    int rowsPerSec = 60;
    double aboveNoise = 8.0;

    std::string cmdline;
    for (int i = 0; i < argc; ++i) {
        if (i) cmdline += ' ';
        cmdline += argv[i];
    }

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](std::string& dst) {
            if (i + 1 < argc) dst = argv[++i];
        };
        if (a == "--version") {
            std::printf("SpectraScopeScan %s\n", ss::kAppVersion);
            return 0;
        }
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        }
        if (a == "--scan-batch") need(dir);
        else if (a == "--scan") need(out);
        else if (a == "--log-dir") need(logDir);
        else if (a == "--log-level") need(logLevel);
        else if (a == "--jobs") {
            std::string v;
            need(v);
            jobs = v.empty() ? 1 : std::max(1, std::atoi(v.c_str()));
        } else if (a == "--rows") {
            std::string v;
            need(v);
            rowsPerSec = v.empty() ? 60 : std::max(1, std::atoi(v.c_str()));
        } else if (a == "--above-noise") {
            std::string v;
            need(v);
            aboveNoise = v.empty() ? 8.0 : std::atof(v.c_str());
        } else if (!a.empty() && a[0] != '-') {
            dir = a;   // 只给一个路径时当目录
        }
    }

    if (dir.empty()) {
        usage();
        return 2;
    }

    ss::logInit(logDir, logLevel);
    ss::logLine(ss::LogLevel::Info,
                std::string("启动 SpectraScopeScan ") + ss::kAppVersion + " | qt=none");
    ss::logLine(ss::LogLevel::Info, "命令行: " + toUtf8(cmdline));

    std::error_code ec;
    if (!fs::is_directory(fs::u8path(dir), ec)) {
        std::printf("批量扫描失败: 目录不存在 %s\n", dir.c_str());
        SS_LOGE("批量扫描失败: 目录不存在 %s", toUtf8(dir).c_str());
        return 2;
    }

    std::vector<std::string> names;   // 只用文件名，和界面版 CSV 的 file 列一致
    for (const auto& e : fs::directory_iterator(fs::u8path(dir), ec)) {
        if (!e.is_regular_file()) continue;
        if (hasExt(e.path(), ".sigmf-meta") || hasExt(e.path(), ".wav"))
            names.push_back(e.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    if (names.empty()) {
        std::printf("批量扫描失败: %s 里没有 .sigmf-meta / .wav\n", dir.c_str());
        SS_LOGE("批量扫描失败: %s 里没有可扫文件", toUtf8(dir).c_str());
        return 2;
    }

    ss::ScanParams p;
    p.aboveNoiseDb = float(aboveNoise);
    p.rowsPerSec = rowsPerSec;

    const int n = static_cast<int>(names.size());
    const int nthreads = std::max(1, std::min(jobs, n));
    std::vector<ss::ScanReport> reps;
    reps.resize(static_cast<size_t>(n));
    std::printf("批量扫描: %d 个文件，%d 个并发\n", n, nthreads);
    SS_LOGI("批量扫描开始: %d 文件 / jobs=%d / 阈值=噪声底+%.1f dB", n, nthreads, aboveNoise);

    if (nthreads <= 1) {
        for (int i = 0; i < n; ++i) {
            const std::string full = (fs::u8path(dir) / names[size_t(i)]).string();
            reps[size_t(i)] = ss::FileScanner::scan(
                full, p, [name = names[size_t(i)]](int64_t row, int64_t rows, double) {
                    if (rows > 0 && row > 0 && row % 300 < 30)
                        std::printf("  %s: %lld / %lld 行\n", name.c_str(), (long long)row,
                                    (long long)rows);
                    return true;
                });
            const ss::ScanReport& rep = reps[size_t(i)];
            if (rep.ok)
                std::printf("  %s: %lld 行 / %.2f s / %d 条\n", names[size_t(i)].c_str(),
                            (long long)rep.rows, rep.elapsedMs / 1000.0, int(rep.items.size()));
        }
    } else {
        std::atomic<int> next{0};
        std::mutex logMu;
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads));
        for (int t = 0; t < nthreads; ++t) {
            pool.emplace_back([&] {
                for (;;) {
                    const int i = next.fetch_add(1);
                    if (i >= n) break;
                    const std::string full = (fs::u8path(dir) / names[size_t(i)]).string();
                    reps[size_t(i)] = ss::FileScanner::scan(
                        full, p, [](int64_t, int64_t, double) { return true; });
                    const ss::ScanReport& rep = reps[size_t(i)];
                    std::lock_guard<std::mutex> lk(logMu);
                    if (rep.ok)
                        std::printf("  %s: %lld 行 / %.2f s / %d 条\n", names[size_t(i)].c_str(),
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
    os << "# tool=SpectraScopeScan " << ss::kAppVersion << '\n';
    os << "# dir=" << dir << '\n';
    os << "# files=" << n << '\n';
    os << "# above_noise_db=" << aboveNoise << '\n';
    os << "# jobs=" << nthreads << '\n';
    os << ss::kBatchCsvHeader;

    int withDet = 0;
    int totalDet = 0;
    int skipped = 0;
    for (int i = 0; i < n; ++i) {
        const ss::ScanReport& rep = reps[size_t(i)];
        if (!rep.ok) {
            ++skipped;
            std::printf("  %s: 跳过（%s）\n", names[size_t(i)].c_str(), rep.error.c_str());
            SS_LOGE("批量扫描跳过 %s: %s", toUtf8(names[size_t(i)]).c_str(), rep.error.c_str());
            continue;
        }
        if (!rep.items.empty()) ++withDet;
        totalDet += int(rep.items.size());
        ss::writeBatchRows(os, names[size_t(i)], rep, p.rowsPerSec);
    }

    std::ofstream f(out, std::ios::binary);
    if (!f) {
        std::printf("批量扫描失败: 写不了 %s\n", out.c_str());
        SS_LOGE("批量扫描失败: 写不了 %s", toUtf8(out).c_str());
        return 3;
    }
    f << os.str();
    f.close();

    std::printf("批量扫描: %d 个文件（%d 个有检出）/ %d 条 → %s\n", n, withDet, totalDet,
                out.c_str());
    SS_LOGI("批量扫描完成: %d 文件 / %d 有检出 / %d 条 / 跳过 %d / jobs=%d → %s", n, withDet,
            totalDet, skipped, nthreads, toUtf8(out).c_str());
    return withDet > 0 ? 0 : 3;
}
