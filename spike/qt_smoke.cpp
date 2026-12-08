// M0-2 spike (minimal): prove that Qt 6.8 + OpenGL 3.3 core + GL_TEXTURE_2D_ARRAY
// work on this machine, and print the GPU/driver identity that the doc's 7.3 risk
// register asks us to log ("记录 GPU 信息").
//
// Runs a real QOpenGLWidget (per ADR-001/002: QOpenGLWidget self-drawn, no Qt Charts),
// queries what the waterfall renderer needs, then exits itself.

#include <QApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QSurfaceFormat>
#include <QTimer>
#include <cstdio>

class GlProbe : public QOpenGLWidget {
public:
    bool ok = false;

protected:
    void initializeGL() override {
        QOpenGLFunctions* f = context()->functions();
        const auto* v = reinterpret_cast<const char*>(f->glGetString(GL_VERSION));
        const auto* r = reinterpret_cast<const char*>(f->glGetString(GL_RENDERER));
        const auto* ver = reinterpret_cast<const char*>(f->glGetString(GL_SHADING_LANGUAGE_VERSION));
        printf("GL_VERSION   : %s\n", v ? v : "(null)");
        printf("GL_RENDERER  : %s\n", r ? r : "(null)");
        printf("GL_SL_VERSION: %s\n", ver ? ver : "(null)");

        const QSurfaceFormat fmt = context()->format();
        printf("context      : %d.%d %s\n", fmt.majorVersion(), fmt.minorVersion(),
               fmt.profile() == QSurfaceFormat::CoreProfile ? "core" : "compat");

        // waterfall ring texture requirements (doc 4.6.2)
        GLint maxTex = 0, maxLayers = 0;
        f->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
        f->glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &maxLayers);
        printf("GL_MAX_TEXTURE_SIZE       : %d\n", maxTex);
        printf("GL_MAX_ARRAY_TEXTURE_LAYERS: %d\n", maxLayers);

        const bool coreOk = fmt.majorVersion() > 3 ||
                            (fmt.majorVersion() == 3 && fmt.minorVersion() >= 3);
        const bool ringOk = maxLayers >= 9;  // 10 min @ 4096 rows/tile => 9 layers
        ok = coreOk && ringOk;
        printf("VERDICT      : %s\n", ok ? "OK (OpenGL 3.3+ and array textures usable)"
                                        : "DEGRADED (fall back to QPainter path)");
        fflush(stdout);
    }
};

int main(int argc, char** argv) {
    QSurfaceFormat fmt;
    fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setDepthBufferSize(0);
    fmt.setStencilBufferSize(0);
    fmt.setSwapInterval(0);
    QSurfaceFormat::setDefaultFormat(fmt);

    QApplication app(argc, argv);
    GlProbe probe;
    probe.resize(320, 200);
    probe.show();
    QTimer::singleShot(600, &app, &QCoreApplication::quit);
    app.exec();
    printf("qt_smoke      : %s\n", probe.ok ? "PASS" : "FAIL");
    return probe.ok ? 0 : 1;
}
