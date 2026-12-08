// 瀑布渲染器：环形强度纹理 + 行金字塔 + GPU 色图 LUT + PBO 上传。
//
// 实现在 spike 里验证通过（M0-4 / M0-6），这里把它固化成可复用模块：
//   * 外部只管 pushRow(行数据) 和 draw(视口参数)；
//   * 纹理层布局、金字塔合并、选层、PBO 双缓冲、fence 同步都在内部；
//   * 所有 GL 调用都要求调用方已经 makeCurrent（QOpenGLWidget 的 initializeGL /
//     paintGL / 定时器回调里各自负责），渲染器不接管上下文生命周期。
//
// 设计约束见文档 4.6 与 ADR-004 / ADR-005。
#pragma once

#include <QOpenGLFunctions_3_3_Core>

#include <QString>
#include <cstdint>
#include <vector>

#include "core/RowPyramid.hpp"

class QOpenGLShaderProgram;

namespace ss {

struct WaterfallConfig {
    int columns = 2048;       // 瀑布宽度（列数）
    int rowsPerSecond = 60;   // 行速率
    int historySeconds = 600; // 历史长度
    int tileRows = 4096;      // 每层瓦片高度
    int levels = 7;           // 1/2/4/…/64 行合一
};

struct WaterfallDrawParams {
    int widthPx = 1;
    int heightPx = 1;
    int64_t headRow = 0;     // 最新一行的全局行号
    int64_t rowOffset = 0;   // 回看偏移（0 = 跟到底部）
    float rowsVisible = 0.f;  // <=0 表示「显示全部历史」（按 maxRowsPerPixel 截断）
    float maxRowsPerPixel = 64.f;
    int forceLevel = -1;     // >=0 时强制指定金字塔层（A/B 测试用）
    int forceMaxTaps = 0;    // >0 时强制每像素最多取几块（A/B 测试用）
    // 翻页起点：早于这一行的内容一律当空（不画）。
    // "瀑布满一屏就清掉重来"用不着真的去清 176 MB 纹理——只要把这条线往前推一行，
    // 着色器那侧立刻看不到旧内容，GPU 成本是零（文档 2.5 的"不堆积"模式）。
    int64_t clearRow = 0;
    int blockRows = 1;       // 每块多少行（金字塔 level 0 的聚合行数），clearRow 要按块对齐
    // 水平方向的可见列区间（归一化 0..1）。缩放只改纹理坐标，历史一列都不重算。
    // 每像素跨过几列由 draw() 按列数和目标宽度算，> 1 时着色器取整数 tap 的最大值，
    // 避免 2048 列挤在 950 px 里时整列突发被最近邻采样跳过（文档 2.6）。
    float colLo = 0.f;
    float colHi = 1.f;
};

class WaterfallRenderer : protected QOpenGLFunctions_3_3_Core {
public:
    explicit WaterfallRenderer(WaterfallConfig cfg = {});
    ~WaterfallRenderer();

    // 以下三个必须在当前 GL 上下文内调用
    bool initialize(QString* error);
    void release();
    // pace=false 用于开机预填：不建 fence（同上下文内 PBO 写入本身有序），省掉每行一次同步开销
    void pushRow(const uint8_t* row, int64_t rowIndex, bool pace = true);

    // 画一帧，返回本帧选中的金字塔层
    int draw(const WaterfallDrawParams& params);

    // 回读当前帧（RGBA8，已按 GL 原点翻成自上而下）。需在 draw 之后调用。
    bool readPixels(int width, int height, std::vector<uint8_t>& out);

    bool isReady() const { return ready_; }
    int64_t textureBytes() const { return textureBytes_; }
    int totalTiles() const { return pyramid_.totalTiles(); }
    int chosenLevel() const { return chosenLevel_; }
    float visibleRows() const { return visibleRows_; }
    const RowPyramid& pyramid() const { return pyramid_; }

    struct Stats {
        int64_t uploads = 0;      // 累计上传次数（含金字塔各层）
        int64_t pboStalls = 0;    // 上一轮上传尚未完成而等待的次数
        double lastUploadUs = 0;  // 最近一次 pushRow 的 GL 调用耗时
        int64_t pushes = 0;       // 累计行数
    };
    const Stats& stats() const { return stats_; }

private:
    void uploadRow(int level, int64_t blockRow, const void* data);
    void buildLut(std::vector<uint8_t>& out) const;

    WaterfallConfig cfg_;
    RowPyramid pyramid_;

    bool ready_ = false;
    int chosenLevel_ = 0;
    float visibleRows_ = 0;
    int64_t textureBytes_ = 0;
    int uploadParity_ = 0;

    GLuint texArray_ = 0;
    GLuint texLut_ = 0;
    GLuint pbo_[2] = {0, 0};
    GLuint vbo_ = 0;
    GLuint vao_ = 0;
    QOpenGLShaderProgram* program_ = nullptr;
    GLsync fences_[2] = {nullptr, nullptr};
    Stats stats_;
};

}  // namespace ss
