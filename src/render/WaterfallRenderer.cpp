#include "render/WaterfallRenderer.hpp"

#include <QOpenGLShaderProgram>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ss {

namespace {

const char* kVertex = R"(#version 330 core
layout(location = 0) in vec2 aPos;
out vec2 vUv;
void main() {
    vUv = aPos * 0.5 + 0.5;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

// 行金字塔取块。uLvlBase / uLvlTiles 由 CPU 端按选中的层传入，
// 避免在着色器里动态索引 uniform 数组（部分驱动不保证可用）。
const char* kFragment = R"(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2DArray uIntensity;
uniform sampler2D uLut;
uniform float uHeadRow;
uniform float uRowsVisible;
uniform float uRowOffset;
uniform float uRpp;          // 每像素多少行
uniform float uBlockRows;    // 选中层的块高 = 2^L
uniform int   uHtile;
uniform int   uLvlBase;
uniform int   uLvlTiles;
uniform int   uMaxTaps;
uniform float uClearBlock;   // 早于这个块号的都当空（"满屏清空"模式，见 WaterfallDrawParams）
uniform float uColLo;        // 可见列区间（归一化）
uniform float uColHi;
uniform float uColPerPixel;  // 每像素跨过几列；>1 时按整数 tap 取最大

float blockAt(float s, float blk) {
    if (blk < 0.0) return -1.0;
    if (blk < uClearBlock) return -1.0;   // 翻页线之前的内容不画
    int tile = int(mod(floor(blk / float(uHtile)), float(uLvlTiles)));
    int layer = uLvlBase + tile;
    float ty = (mod(blk, float(uHtile)) + 0.5) / float(uHtile);
    return texture(uIntensity, vec3(s, ty, float(layer))).r;
}

void main() {
    float rowsFromTop = (1.0 - vUv.y) * uRowsVisible;
    float base = uHeadRow - uRowOffset - rowsFromTop;   // 该像素最新的行
    float lowest = base - uRpp;                         // 该像素最旧的行

    // 列方向：先把 [0,1] 的屏幕横坐标映射到可见列区间，
    // 再在该像素覆盖的列宽里等距取 taps 个点、取最大值。
    // 2048 列挤进 950 px 时每像素跨 2.15 列，最近邻会把整列突发整列跳过去；
    // 取最大之后每个突发至少有一个像素能中。
    float cols = float(textureSize(uIntensity, 0).x);
    float s0 = uColLo + clamp(vUv.x, 0.0, 1.0) * (uColHi - uColLo);
    int taps = int(clamp(floor(uColPerPixel + 0.5), 1.0, 4.0));

    float acc = -1.0;
    if (base > 0.0) {
        float bBot = floor(max(0.0, base - 0.0001) / uBlockRows);
        float bTop = floor(max(0.0, lowest) / uBlockRows);
        float span = bBot - bTop + 1.0;
        float stride = max(1.0, ceil(span / float(uMaxTaps)));
        for (int j = 0; j < 4; ++j) {
            if (j >= taps) break;
            // 列偏移以列宽为单位：taps 个采样点铺满这个像素的列宽
            float s = clamp(s0 + (float(j) - 0.5 * float(taps - 1)) / cols, 0.0, 1.0);
            for (int k = 0; k < 32; ++k) {
                float b = bTop + float(k) * stride;
                if (b > bBot) break;
                acc = max(acc, blockAt(s, b));
            }
            if (acc >= 0.995) break;   // 已经亮到顶，剩下的列不用看了
        }
    }
    if (acc < 0.0) { fragColor = vec4(0.043, 0.059, 0.078, 1.0); return; }
    fragColor = vec4(texture(uLut, vec2(clamp(acc, 0.0, 1.0), 0.5)).rgb, 1.0);
}
)";

}  // namespace

WaterfallRenderer::WaterfallRenderer(WaterfallConfig cfg)
    : cfg_(cfg),
      pyramid_(cfg.columns, cfg.rowsPerSecond * cfg.historySeconds, cfg.tileRows, cfg.levels) {}

WaterfallRenderer::~WaterfallRenderer() {
    // 上下文归调用方管理；这里只在显然还没 release 时给出提示，不盲目调 GL。
    if (ready_) {
        std::printf("警告: WaterfallRenderer 未 release 就析构（应在上下文内调用 release）\n");
    }
}

bool WaterfallRenderer::initialize(QString* error) {
    if (!initializeOpenGLFunctions()) {
        if (error) *error = QStringLiteral("无法初始化 OpenGL 3.3 core 函数");
        return false;
    }
    const int totalTiles = pyramid_.totalTiles();

    glGenTextures(1, &texArray_);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R8, cfg_.columns, cfg_.tileRows, totalTiles, 0,
                 GL_RED, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    textureBytes_ = int64_t(cfg_.columns) * cfg_.tileRows * totalTiles;

    // glTexImage3D 的内容按规范是未定义的：不显式清零的话，刚打开还没写到的
    // 区域在截图里就是随机花纹。整块瓦片清一次（约 176 MB，一次性 <100 ms）。
    {
        std::vector<uint8_t> zeros(size_t(cfg_.columns) * size_t(cfg_.tileRows), 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (int layer = 0; layer < totalTiles; ++layer) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer, cfg_.columns, cfg_.tileRows, 1,
                            GL_RED, GL_UNSIGNED_BYTE, zeros.data());
        }
    }

    std::vector<uint8_t> lut;
    buildLut(lut);
    glGenTextures(1, &texLut_);
    glBindTexture(GL_TEXTURE_2D, texLut_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1024, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);

    glGenBuffers(2, pbo_);
    for (int i = 0; i < 2; ++i) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[i]);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, cfg_.columns, nullptr, GL_STREAM_DRAW);
        fences_[i] = nullptr;
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    program_ = new QOpenGLShaderProgram();   // 不挂 parent，释放时机由 release 决定
    const bool ok = program_->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertex) &&
                    program_->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragment) &&
                    program_->link();
    if (!ok) {
        if (error) *error = QStringLiteral("着色器编译/链接失败: %1").arg(program_->log());
        delete program_;
        program_ = nullptr;
        return false;
    }

    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    static const float quad[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    glGenBuffers(1, &vbo_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glBindVertexArray(0);

    ready_ = true;
    return true;
}

void WaterfallRenderer::release() {
    if (!ready_) return;
    for (auto& f : fences_) {
        if (f) {
            glDeleteSync(f);
            f = nullptr;
        }
    }
    if (texArray_) glDeleteTextures(1, &texArray_);
    if (texLut_) glDeleteTextures(1, &texLut_);
    if (pbo_[0] || pbo_[1]) glDeleteBuffers(2, pbo_);
    if (vbo_) glDeleteBuffers(1, &vbo_);
    if (vao_) glDeleteVertexArrays(1, &vao_);
    delete program_;
    program_ = nullptr;
    texArray_ = texLut_ = vbo_ = vao_ = 0;
    pbo_[0] = pbo_[1] = 0;
    ready_ = false;
}

void WaterfallRenderer::uploadRow(int level, int64_t blockRow, const void* data) {
    const int tile = pyramid_.tileIndexOf(level, blockRow);
    const int layer = pyramid_.layerBase(level) + tile;
    const int y = pyramid_.rowInTile(level, blockRow);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, y, layer, cfg_.columns, 1, 1, GL_RED,
                    GL_UNSIGNED_BYTE, data);
}

void WaterfallRenderer::pushRow(const uint8_t* row, int64_t rowIndex, bool pace) {
    if (!ready_) return;

    const int idx = uploadParity_;
    if (fences_[idx]) {
        // 同一上下文内 glBufferSubData 与之前的 glTexSubImage3D 是有序的，fence 只用于
        // 判断「这一帧是不是等过 GPU」，偏差只影响统计，不影响正确性。
        const GLenum st = glClientWaitSync(fences_[idx], GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (st == GL_TIMEOUT_EXPIRED) {
            ++stats_.pboStalls;
            glClientWaitSync(fences_[idx], GL_SYNC_FLUSH_COMMANDS_BIT, 2'000'000);  // 最多 2 ms
        }
        glDeleteSync(fences_[idx]);
        fences_[idx] = nullptr;
    }

    const auto t0 = std::chrono::steady_clock::now();
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[idx]);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
    int uploads = 0;
    pyramid_.push(row, rowIndex, [&](int level, int64_t blockRow, const uint8_t* d) {
        glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, cfg_.columns, d);
        uploadRow(level, blockRow, reinterpret_cast<const void*>(0));
        ++uploads;
    });
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    if (pace) fences_[idx] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const double us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    uploadParity_ ^= 1;

    stats_.lastUploadUs = us / double(std::max(1, uploads));
    stats_.uploads += uploads;
    ++stats_.pushes;
}

int WaterfallRenderer::draw(const WaterfallDrawParams& p) {
    if (!ready_) return 0;

    const float px = float(std::max(1, p.heightPx));
    float rowsVisible = p.rowsVisible;
    if (rowsVisible <= 0.f) {
        rowsVisible = float(pyramid_.historyRows());
    }
    rowsVisible = std::min(rowsVisible, px * p.maxRowsPerPixel);
    visibleRows_ = rowsVisible;
    const float rpp = rowsVisible / px;

    int lvl = p.forceLevel;
    if (lvl < 0) {
        lvl = 0;
        while (lvl + 1 < pyramid_.levels() && rpp >= float(1 << (lvl + 1))) ++lvl;
    }
    chosenLevel_ = lvl;
    const float blockRows = float(1 << lvl);
    const int taps = p.forceMaxTaps > 0 ? p.forceMaxTaps : int(std::ceil(rpp / blockRows));

    glBindVertexArray(vao_);
    program_->bind();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, texLut_);
    program_->setUniformValue("uIntensity", 0);
    program_->setUniformValue("uLut", 1);
    program_->setUniformValue("uHeadRow", float(p.headRow));
    program_->setUniformValue("uRowsVisible", rowsVisible);
    program_->setUniformValue("uRowOffset", float(p.rowOffset));
    program_->setUniformValue("uRpp", rpp);
    program_->setUniformValue("uBlockRows", blockRows);
    program_->setUniformValue("uHtile", cfg_.tileRows);
    program_->setUniformValue("uLvlBase", pyramid_.layerBase(lvl));
    program_->setUniformValue("uLvlTiles", pyramid_.tilesAtLevel(lvl));
    program_->setUniformValue("uMaxTaps", std::clamp(taps, 1, 8));
    // 翻页线换算成"块号"：金字塔里一行一块起步，聚合后一块多行，所以按块对齐向下取整，
    // 最多残留不到一块的旧内容（视觉上就是一条细边，比清纹理便宜三个数量级）。
    program_->setUniformValue("uClearBlock",
                              float(p.clearRow > 0 ? (p.clearRow / std::max(1, p.blockRows)) : 0));
    // 列区间：缩放的唯一入口。列数越少（放大状态）每像素跨的列就 < 1，taps 自动退回 1。
    const float lo = std::clamp(p.colLo, 0.f, 1.f);
    const float hi = std::clamp(p.colHi, 0.f, 1.f);
    const float colHi = std::max(lo + 1e-6f, hi);
    program_->setUniformValue("uColLo", lo);
    program_->setUniformValue("uColHi", colHi);
    const float perPx = colHi > lo
                            ? float(cfg_.columns) * (colHi - lo) / float(std::max(1, p.widthPx))
                            : 1.f;
    program_->setUniformValue("uColPerPixel", perPx);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    program_->release();
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glActiveTexture(GL_TEXTURE0);
    return lvl;
}

bool WaterfallRenderer::readPixels(int width, int height, std::vector<uint8_t>& out) {
    if (!ready_ || width <= 0 || height <= 0) return false;
    out.assign(size_t(width) * size_t(height) * 4, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
    if (glGetError() != GL_NO_ERROR) return false;

    // GL 原点在左下：翻成自上而下，调用方直接按行访问
    std::vector<uint8_t> flipped(out.size());
    for (int y = 0; y < height; ++y) {
        std::memcpy(flipped.data() + size_t(y) * size_t(width) * 4,
                    out.data() + size_t(height - 1 - y) * size_t(width) * 4,
                    size_t(width) * 4);
    }
    out.swap(flipped);
    return true;
}

void WaterfallRenderer::buildLut(std::vector<uint8_t>& out) const {
    // Turbo 近似：5 段线性插值，够用且不依赖外部资源
    struct Stop {
        float t, r, g, b;
    };
    static const Stop stops[] = {
        {0.00f, 0.19f, 0.07f, 0.23f}, {0.25f, 0.10f, 0.55f, 0.85f}, {0.50f, 0.15f, 0.83f, 0.45f},
        {0.75f, 0.98f, 0.82f, 0.15f}, {1.00f, 0.95f, 0.25f, 0.10f},
    };
    constexpr int n = 1024;
    out.assign(size_t(n) * 4, 0);
    for (int i = 0; i < n; ++i) {
        const float t = float(i) / float(n - 1);
        size_t s = 0;
        while (s + 2 < sizeof(stops) / sizeof(stops[0]) && t > stops[s + 1].t) ++s;
        const auto& a = stops[s];
        const auto& b = stops[s + 1];
        const float k = (t - a.t) / std::max(1e-6f, b.t - a.t);
        out[size_t(i) * 4 + 0] = uint8_t(std::lround(255 * (a.r + (b.r - a.r) * k)));
        out[size_t(i) * 4 + 1] = uint8_t(std::lround(255 * (a.g + (b.g - a.g) * k)));
        out[size_t(i) * 4 + 2] = uint8_t(std::lround(255 * (a.b + (b.b - a.b) * k)));
        out[size_t(i) * 4 + 3] = 255;
    }
}

}  // namespace ss
