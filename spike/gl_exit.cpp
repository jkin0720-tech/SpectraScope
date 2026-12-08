// M0-7 / M0-8 探针：QOpenGLWidget 的正常销毁路径 + framebuffer 回读。
//
// 背景：M0-4 的 spike 用 std::_Exit 绕过退出阶段，正式程序不能这样做。
// 早前在混用工具链（Qt mingw 包 vs WinLibs UCRT）时，QString::toStdString()、
// QImage 析构、glReadPixels 之后都会 RtlFreeHeap 非法释放。统一到 Qt 自带
// MinGW 13.1 之后需要重新验证：正常销毁到底还会不会崩。
//
// 本探针跑完整生命周期：
//   建立纹理 / LUT / PBO / fence / 着色器 / VAO → 画若干帧 → 回读一帧像素
//   → 关窗 → 析构 widget（在有上下文的情况下删 GL 对象）→ app 正常返回。
// 退出码 0 即通过；任何崩溃/非 0 退出都说明退出路径还没解决。
//
// 用法：gl_exit.exe [--frames N] [--shot path.ppm] [--keep-context]

#include <QApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QTimer>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr int kColumns = 512;
constexpr int kHtile = 64;
constexpr int kLayers = 3;

const char* kVertex = R"(#version 330 core
layout(location = 0) in vec2 aPos;
out vec2 vUv;
void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }
)";

const char* kFragment = R"(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2DArray uIntensity;
void main() { fragColor = vec4(texture(uIntensity, vec3(vUv, 1.0)).rrr, 1.0); }
)";

}  // namespace

class ExitProbe : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core {
public:
    explicit ExitProbe(QString shot, int frames) : shot_(std::move(shot)), frames_(frames) {
        setWindowTitle("SpectraScope · M0-7 退出路径探针");
        resize(800, 480);
    }

    ~ExitProbe() override {
        // 关键：GL 对象必须在上下文仍然有效时删除。这里刻意不用任何 parent，
        // 让销毁顺序完全可控 —— 正式程序也应该这样。
        if (context() && context()->isValid()) {
            makeCurrent();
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
            delete program_;        // 不挂 parent，避免在无上下文时析构
            program_ = nullptr;
            vao_.destroy();         // QOpenGLVertexArrayObject 需要当前上下文
            doneCurrent();
        }
        std::printf("dtor 完成（GL 对象已删除）\n");
        std::fflush(stdout);
    }

    int exitCode() const { return exitCode_; }
    int framesDrawn() const { return drawn_; }
    bool shotOk() const { return shotOk_; }

    void requestStop() { running_ = false; }

protected:
    void initializeGL() override {
        if (!initializeOpenGLFunctions()) {
            std::printf("FATAL: OpenGL 3.3 core 不可用\n");
            exitCode_ = 1;
            return;
        }
        std::printf("GL  : %s / %s\n", reinterpret_cast<const char*>(glGetString(GL_VERSION)),
                    reinterpret_cast<const char*>(glGetString(GL_RENDERER)));

        glGenTextures(1, &texArray_);
        glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R8, kColumns, kHtile, kLayers, 0, GL_RED,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        std::vector<uint8_t> lut(size_t(256) * 4, 0);
        for (int i = 0; i < 256; ++i) {
            lut[size_t(i) * 4 + 0] = uint8_t(i);
            lut[size_t(i) * 4 + 1] = uint8_t(255 - i);
            lut[size_t(i) * 4 + 2] = uint8_t(i / 2);
            lut[size_t(i) * 4 + 3] = 255;
        }
        glGenTextures(1, &texLut_);
        glBindTexture(GL_TEXTURE_2D, texLut_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, lut.data());

        glGenBuffers(2, pbo_);
        for (int i = 0; i < 2; ++i) {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[i]);
            glBufferData(GL_PIXEL_UNPACK_BUFFER, kColumns, nullptr, GL_STREAM_DRAW);
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

        program_ = new QOpenGLShaderProgram();
        if (!(program_->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertex) &&
              program_->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragment) &&
              program_->link())) {
            std::printf("FATAL: 着色器失败: %s\n", qPrintable(program_->log()));
            exitCode_ = 1;
            return;
        }

        vao_.create();
        {
            QOpenGLVertexArrayObject::Binder bind(&vao_);
            static const float quad[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
            glGenBuffers(1, &vbo_);
            glBindBuffer(GL_ARRAY_BUFFER, vbo_);
            glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        }

        // 填一批行，保证画面有内容可回读
        std::vector<uint8_t> row(kColumns);
        glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
        for (int r = 0; r < kHtile * kLayers; ++r) {
            for (int c = 0; c < kColumns; ++c)
                row[size_t(c)] = uint8_t((c * 3 + r * 5) & 0xff);
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, r % kHtile, (r / kHtile) % kLayers, kColumns,
                            1, 1, GL_RED, GL_UNSIGNED_BYTE, row.data());
        }
        std::printf("资源就绪：纹理 %d×%d×%d，PBO×2，fence×2，shader，VAO\n", kColumns, kHtile,
                    kLayers);
        std::fflush(stdout);

        // 重绘节拍：没有它 paintGL 只会在首次显示时跑一次，帧永远到不了目标值
        auto* tick = new QTimer(this);
        connect(tick, &QTimer::timeout, this, [this] { update(); });
        tick->start(16);

        // 看门狗：没按预期退出就自己关掉并给非 0 码，免得 ctest 卡死
        QTimer::singleShot(20000, this, [this] {
            if (!closing_) {
                std::printf("WATCHDOG: 20 s 内未达到 %d 帧（已画 %d）\n", frames_, drawn_);
                std::fflush(stdout);
                exitCode_ = 4;
                closing_ = true;
                close();
            }
        });
    }

    void paintGL() override {
        if (exitCode_ != 0) return;
        glClearColor(0.05f, 0.06f, 0.08f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);

        QOpenGLVertexArrayObject::Binder bind(&vao_);
        program_->bind();
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
        program_->setUniformValue("uIntensity", 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        program_->release();

        // 每帧来一次 PBO 上传 + fence，覆盖 M0-4 的同步路径
        const int idx = int(parity_);
        if (fences_[idx]) {
            glClientWaitSync(fences_[idx], 0, 0);
            glDeleteSync(fences_[idx]);
            fences_[idx] = nullptr;
        }
        std::vector<uint8_t> row(kColumns, uint8_t(drawn_ & 0xff));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[idx]);
        glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, kColumns, row.data());
        glBindTexture(GL_TEXTURE_2D_ARRAY, texArray_);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, drawn_ % kHtile, 0, kColumns, 1, 1, GL_RED,
                        GL_UNSIGNED_BYTE, reinterpret_cast<const void*>(0));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        fences_[idx] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        parity_ ^= 1;

        ++drawn_;
        if (drawn_ >= frames_ && !shotDone_) {
            shotDone_ = true;
            if (!shot_.isEmpty()) readback();   // 只回读一次，避免把耗时混进帧统计
        }
        if (drawn_ >= frames_ && !closing_) {
            closing_ = true;
            std::printf("帧数达到 %d，请求关闭\n", frames_);
            std::fflush(stdout);
            QTimer::singleShot(0, this, [this] { close(); });
        }
    }

    void readback() {
        const int w = int(width() * devicePixelRatioF());
        const int h = int(height() * devicePixelRatioF());
        if (w <= 0 || h <= 0) return;
        std::vector<uint8_t> px(size_t(w) * size_t(h) * 4);
        QElapsedTimer t;
        t.start();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        const long long glErr = static_cast<long long>(glGetError());
        const double us = double(t.nsecsElapsed()) / 1000.0;

        // 统计有多少像素不是清屏色 —— 用来证明回读拿到的是真实画面而不是全黑
        size_t nonClear = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            if (px[i] != 13 || px[i + 1] != 15 || px[i + 2] != 20) ++nonClear;
        }
        const double ratio = double(nonClear) / double(size_t(w) * size_t(h));

        std::printf("回读 : %dx%d，%.2f ms，glGetError=0x%llx，非清屏像素 %.1f%%\n", w, h, us / 1000.0,
                    glErr, ratio * 100.0);

        if (glErr == 0 && ratio > 0.05) {
            std::string ppm(shot_.size(), '\0');
            // 路径转向量：QString -> UTF-8 显式构造，绕开跨模块 std::string ABI
            const QByteArray b = shot_.toUtf8();
            ppm.assign(b.constData(), size_t(b.size()));
            const auto dot = ppm.find_last_of('.');
            if (dot != std::string::npos) ppm = ppm.substr(0, dot) + ".ppm";
            if (FILE* fp = std::fopen(ppm.c_str(), "wb")) {
                std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
                for (int y = h - 1; y >= 0; --y) {
                    const uint8_t* grow = px.data() + size_t(y) * size_t(w) * 4;
                    for (int x = 0; x < w; ++x)
                        std::fwrite(grow + size_t(x) * 4, 1, 3, fp);
                }
                std::fclose(fp);
                shotOk_ = true;
                std::printf("截图 : %s\n", ppm.c_str());
            }

            // 第二条路：glReadPixels -> QImage -> PNG 插件。
            // 文档记录这条在混用工具链时会崩，现在必须确认它也能走通 ——
            // 正式版的 PNG 导出（需求 2.7 的 S 键）依赖它。
            {
                QImage img(w, h, QImage::Format_RGBA8888);
                for (int y = 0; y < h; ++y) {
                    std::memcpy(img.scanLine(h - 1 - y), px.data() + size_t(y) * size_t(w) * 4,
                                size_t(w) * 4);
                }
                QString pngPath = shot_;
                const int dot2 = pngPath.lastIndexOf('.');
                if (dot2 > 0) pngPath = pngPath.left(dot2) + ".png";
                const bool ok = img.save(pngPath, "PNG");
                std::printf("QImage->PNG : %s（%s）\n", ok ? "OK" : "失败",
                            ok ? "插件路径可用" : "插件缺失或写入失败");
                qimageOk_ = ok;
            }
        }
        std::fflush(stdout);
    }

private:
    QString shot_;
    int frames_;
    int exitCode_ = 0;
    int drawn_ = 0;
    bool shotOk_ = false;
    bool shotDone_ = false;
    bool closing_ = false;
    bool qimageOk_ = false;
    bool running_ = true;
    int parity_ = 0;

    GLuint texArray_ = 0;
    GLuint texLut_ = 0;
    GLuint pbo_[2] = {0, 0};
    GLuint vbo_ = 0;
    GLsync fences_[2] = {nullptr, nullptr};
    QOpenGLShaderProgram* program_ = nullptr;
    QOpenGLVertexArrayObject vao_;
};

int main(int argc, char** argv) {
    QSurfaceFormat fmt;
    fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    fmt.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(fmt);

    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);

    int frames = 30;
    QString shot;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--frames" && i + 1 < args.size()) frames = args[++i].toInt();
        else if (args[i] == "--shot" && i + 1 < args.size()) shot = args[++i];
    }

    // 刻意放在堆上并由我们显式 delete：销毁时机可控，能区分
    // "widget 析构崩" 与 "QApplication 清理崩" 两种情况。
    auto* w = new ExitProbe(shot, frames);
    QObject::connect(w, &QWidget::destroyed, [] { std::printf("窗口已销毁\n"); std::fflush(stdout); });
    w->show();
    const int rc = app.exec();
    const int code = w->exitCode();
    std::printf("app.exec 返回 %d（探针退出码 %d），准备 delete widget\n", rc, code);
    std::fflush(stdout);
    delete w;
    std::printf("delete widget 完成，正常退出\n");
    std::fflush(stdout);
    return code;
}
