#include "remotepicture.h"

#include <QMatrix4x4>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGRenderNode>
#include <QSGRendererInterface>
#include <rhi/qrhi.h>

#include <array>
#include <optional>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext_drm.h>
}

#include "picturesurface.h"

namespace {

constexpr int kPlanes = 3;

// YUV as the textures give it, 0 to 1, into RGB.
QMatrix4x4 toRgb(const AVFrame *frame) {
    float red = 0.2126f, blue = 0.0722f;
    switch (frame->colorspace) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: red = 0.299f, blue = 0.114f; break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: red = 0.2627f, blue = 0.0593f; break;
    default: break;
    }
    const float green = 1 - red - blue;
    const bool full = frame->color_range == AVCOL_RANGE_JPEG;
    const float black = full ? 0.f : 16 / 255.f;
    const float luma = full ? 1.f : 255 / 219.f;
    const float chroma = full ? 1.f : 255 / 224.f;
    constexpr float middle = 128 / 255.f;
    const QMatrix4x4 matrix(luma, 0, 2 * (1 - red) * chroma, 0,
                            luma, -2 * blue * (1 - blue) / green * chroma, -2 * red * (1 - red) / green * chroma, 0,
                            luma, 2 * (1 - blue) * chroma, 0, 0,
                            0, 0, 0, 1);
    QMatrix4x4 offset;
    offset.translate(-black, -middle, -middle);
    return matrix * offset;
}

struct EglImages {
    PFNEGLCREATEIMAGEKHRPROC create = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroy = nullptr;
    void (*target)(GLenum, void *) = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;

    static std::optional<EglImages> current() {
        EglImages egl;
        egl.display = eglGetCurrentDisplay();
        const char *names = egl.display == EGL_NO_DISPLAY ? nullptr : eglQueryString(egl.display, EGL_EXTENSIONS);
        const QByteArrayList extensions = QByteArray(names).split(' ');
        if (!extensions.contains("EGL_EXT_image_dma_buf_import")
            || !extensions.contains("EGL_EXT_image_dma_buf_import_modifiers"))
            return {};
        egl.create = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        egl.destroy = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        egl.target = reinterpret_cast<void (*)(GLenum, void *)>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (!egl.create || !egl.destroy || !egl.target)
            return {};
        return egl;
    }
};

// Draws one picture's planes over the item, with the window's own OpenGL.
// Everything here runs on the scene graph's thread, with its context current.
class PictureNode : public QSGRenderNode {
public:
    ~PictureNode() override { release(); }

    void setRect(const QRectF &rect) { m_rect = rect; }

    // The planes stay where the decoder put them.
    bool takeDmabuf(const PicturePointer &picture) {
        if (picture == m_picture)
            return true;
        const AVFrame *frame = picture->dmabuf();
        const auto *buffers = reinterpret_cast<const AVDRMFrameDescriptor *>(frame->data[0]);
        // NV12, the one format a host sends: brightness, and color at half
        // the size.
        if (!m_egl)
            m_egl = EglImages::current();
        if (!m_egl || buffers->nb_layers != 2 || buffers->layers[0].format != DRM_FORMAT_R8
            || (buffers->layers[1].format != DRM_FORMAT_GR88 && buffers->layers[1].format != DRM_FORMAT_RG88))
            return false;
        QOpenGLExtraFunctions *gl = QOpenGLContext::currentContext()->extraFunctions();
        std::array<GLuint, kPlanes> textures{};
        clearErrors(gl);
        bool ok = true;
        for (int i = 0; ok && i < 2; ++i) {
            const QSize size = i == 0 ? picture->size() : halfOf(picture->size());
            textures[i] = makeTexture(gl);
            ok = importLayer(*buffers, i, size);
        }
        ok = ok && gl->glGetError() == GL_NO_ERROR;
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        if (!ok) {
            gl->glDeleteTextures(kPlanes, textures.data());
            return false;
        }
        gl->glDeleteTextures(kPlanes, m_textures.data());
        m_textures = textures;
        m_uploaded = {};
        // The GPU may still be drawing the one before.
        m_before = std::move(m_picture);
        m_picture = picture;
        m_planar = false;
        m_toRgb = toRgb(frame);
        return true;
    }

    // The planes go from the computer's memory into textures.
    bool takeMemory(const PicturePointer &picture) {
        if (picture == m_picture)
            return true;
        AVFrame *frame = picture->inMemory();
        const bool planar = frame && (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P);
        if (!frame || (!planar && frame->format != AV_PIX_FMT_NV12)) {
            av_frame_free(&frame);
            return false;
        }
        QOpenGLExtraFunctions *gl = QOpenGLContext::currentContext()->extraFunctions();
        clearErrors(gl);
        const QSize size = picture->size();
        const bool fresh = m_uploaded != size || m_planar != planar;
        if (fresh) {
            gl->glDeleteTextures(kPlanes, m_textures.data());
            m_textures = {};
        }
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (int i = 0; i < (planar ? 3 : 2); ++i) {
            const bool pairs = !planar && i == 1;
            const QSize plane = i == 0 ? size : halfOf(size);
            const GLenum format = pairs ? GL_RG : GL_RED;
            if (fresh) {
                m_textures[i] = makeTexture(gl);
                gl->glTexImage2D(GL_TEXTURE_2D, 0, pairs ? GL_RG8 : GL_R8, plane.width(), plane.height(), 0, format,
                                 GL_UNSIGNED_BYTE, nullptr);
            } else {
                gl->glBindTexture(GL_TEXTURE_2D, m_textures[i]);
            }
            gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, frame->linesize[i] / (pairs ? 2 : 1));
            gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, plane.width(), plane.height(), format, GL_UNSIGNED_BYTE,
                                frame->data[i]);
        }
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        m_toRgb = toRgb(frame);
        av_frame_free(&frame);
        m_uploaded = size;
        m_planar = planar;
        m_before.reset();
        m_picture = picture;
        return gl->glGetError() == GL_NO_ERROR;
    }

    void render(const RenderState *state) override {
        QOpenGLExtraFunctions *gl = QOpenGLContext::currentContext()->extraFunctions();
        if (!m_picture || (!m_program && !build(gl)))
            return;
        const QSize target = renderTarget()->pixelSize();
        gl->glViewport(0, 0, target.width(), target.height());
        if (state->scissorEnabled()) {
            const QRect clip = state->scissorRect();
            gl->glEnable(GL_SCISSOR_TEST);
            gl->glScissor(clip.x(), clip.y(), clip.width(), clip.height());
        } else {
            gl->glDisable(GL_SCISSOR_TEST);
        }
        gl->glDisable(GL_BLEND);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDisable(GL_STENCIL_TEST);
        gl->glDisable(GL_CULL_FACE);
        gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        QMatrix4x4 place = *state->projectionMatrix() * *matrix();
        place.translate(float(m_rect.x()), float(m_rect.y()));
        place.scale(float(m_rect.width()), float(m_rect.height()));
        gl->glUseProgram(m_program);
        gl->glUniformMatrix4fv(m_placeAt, 1, GL_FALSE, place.constData());
        gl->glUniformMatrix4fv(m_toRgbAt, 1, GL_FALSE, m_toRgb.constData());
        gl->glUniform1i(m_planarAt, m_planar);
        for (int i = kPlanes - 1; i >= 0; --i) {
            gl->glActiveTexture(GL_TEXTURE0 + i);
            gl->glBindTexture(GL_TEXTURE_2D, m_textures[i]);
        }
        if (m_array)
            gl->glBindVertexArray(m_array);
        gl->glBindBuffer(GL_ARRAY_BUFFER, m_corners);
        gl->glEnableVertexAttribArray(0);
        gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl->glDisableVertexAttribArray(0);
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        if (m_array)
            gl->glBindVertexArray(0);
        for (int i = kPlanes - 1; i >= 0; --i) {
            gl->glActiveTexture(GL_TEXTURE0 + i);
            gl->glBindTexture(GL_TEXTURE_2D, 0);
        }
        gl->glUseProgram(0);
    }

    void releaseResources() override { release(); }
    StateFlags changedStates() const override {
        return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState | ViewportState;
    }
    RenderingFlags flags() const override { return BoundedRectRendering | OpaqueRendering; }
    QRectF rect() const override { return m_rect; }

private:
    static QSize halfOf(const QSize &size) { return {(size.width() + 1) / 2, (size.height() + 1) / 2}; }

    static void clearErrors(QOpenGLFunctions *gl) {
        // A lost context answers with an error every time.
        for (int i = 0; i < 16 && gl->glGetError() != GL_NO_ERROR; ++i) {
        }
    }

    static GLuint makeTexture(QOpenGLFunctions *gl) {
        GLuint texture = 0;
        gl->glGenTextures(1, &texture);
        gl->glBindTexture(GL_TEXTURE_2D, texture);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return texture;
    }

    // Puts one layer of the frame behind the bound texture.
    bool importLayer(const AVDRMFrameDescriptor &buffers, int index, const QSize &size) const {
        static constexpr EGLint names[4][5] = {
            {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
             EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
             EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
             EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
             EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
        };
        const AVDRMLayerDescriptor &layer = buffers.layers[index];
        QVarLengthArray<EGLint, 64> attributes{EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(),
                                               EGL_LINUX_DRM_FOURCC_EXT, EGLint(layer.format)};
        for (int i = 0; i < layer.nb_planes; ++i) {
            const AVDRMPlaneDescriptor &plane = layer.planes[i];
            const AVDRMObjectDescriptor &object = buffers.objects[plane.object_index];
            attributes << names[i][0] << object.fd << names[i][1] << EGLint(plane.offset) << names[i][2]
                       << EGLint(plane.pitch);
            if (object.format_modifier != DRM_FORMAT_MOD_INVALID)
                attributes << names[i][3] << EGLint(object.format_modifier & 0xffffffff) << names[i][4]
                           << EGLint(object.format_modifier >> 32);
        }
        attributes << EGL_NONE;
        const EGLImageKHR image =
            m_egl->create(m_egl->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.constData());
        if (image == EGL_NO_IMAGE_KHR)
            return false;
        m_egl->target(GL_TEXTURE_2D, image);
        // The texture holds on to what is behind it.
        m_egl->destroy(m_egl->display, image);
        return true;
    }

    bool build(QOpenGLExtraFunctions *gl) {
        QOpenGLContext *context = QOpenGLContext::currentContext();
        const bool core = !context->isOpenGLES() && context->format().profile() == QSurfaceFormat::CoreProfile;
        const QByteArray vertex = QByteArray(core ? "#version 150\n#define attribute in\n#define varying out\n" : "")
            + "attribute vec2 corner;\n"
              "varying vec2 at;\n"
              "uniform mat4 place;\n"
              "void main() {\n"
              "    at = corner;\n"
              "    gl_Position = place * vec4(corner, 0.0, 1.0);\n"
              "}\n";
        const QByteArray fragment =
            QByteArray(core ? "#version 150\n#define varying in\n#define texture2D texture\n"
                              "out vec4 color;\n#define gl_FragColor color\n"
                            : "")
            + (context->isOpenGLES() ? "precision highp float;\n" : "")
            + "varying vec2 at;\n"
              "uniform sampler2D plane0;\n"
              "uniform sampler2D plane1;\n"
              "uniform sampler2D plane2;\n"
              "uniform bool planar;\n"
              "uniform mat4 toRgb;\n"
              "void main() {\n"
              "    vec2 chroma = planar ? vec2(texture2D(plane1, at).r, texture2D(plane2, at).r)\n"
              "                         : texture2D(plane1, at).rg;\n"
              "    vec4 rgb = toRgb * vec4(texture2D(plane0, at).r, chroma, 1.0);\n"
              "    gl_FragColor = vec4(clamp(rgb.rgb, 0.0, 1.0), 1.0);\n"
              "}\n";
        const auto compile = [gl](GLenum type, const QByteArray &source) {
            const GLuint shader = gl->glCreateShader(type);
            const char *text = source.constData();
            gl->glShaderSource(shader, 1, &text, nullptr);
            gl->glCompileShader(shader);
            return shader;
        };
        const GLuint vertexShader = compile(GL_VERTEX_SHADER, vertex);
        const GLuint fragmentShader = compile(GL_FRAGMENT_SHADER, fragment);
        const GLuint program = gl->glCreateProgram();
        gl->glAttachShader(program, vertexShader);
        gl->glAttachShader(program, fragmentShader);
        gl->glBindAttribLocation(program, 0, "corner");
        gl->glLinkProgram(program);
        gl->glDeleteShader(vertexShader);
        gl->glDeleteShader(fragmentShader);
        GLint linked = 0;
        gl->glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            char why[512] = {};
            gl->glGetProgramInfoLog(program, sizeof why, nullptr, why);
            qWarning("tailview: can't draw pictures: %s", why);
            gl->glDeleteProgram(program);
            return false;
        }
        m_program = program;
        m_placeAt = gl->glGetUniformLocation(program, "place");
        m_toRgbAt = gl->glGetUniformLocation(program, "toRgb");
        m_planarAt = gl->glGetUniformLocation(program, "planar");
        gl->glUseProgram(program);
        gl->glUniform1i(gl->glGetUniformLocation(program, "plane0"), 0);
        gl->glUniform1i(gl->glGetUniformLocation(program, "plane1"), 1);
        gl->glUniform1i(gl->glGetUniformLocation(program, "plane2"), 2);
        static constexpr GLfloat corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
        gl->glGenBuffers(1, &m_corners);
        gl->glBindBuffer(GL_ARRAY_BUFFER, m_corners);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
        if (core)
            gl->glGenVertexArrays(1, &m_array);
        return true;
    }

    void release() {
        if (QOpenGLContext *context = QOpenGLContext::currentContext()) {
            QOpenGLExtraFunctions *gl = context->extraFunctions();
            gl->glDeleteTextures(kPlanes, m_textures.data());
            if (m_program)
                gl->glDeleteProgram(m_program);
            if (m_corners)
                gl->glDeleteBuffers(1, &m_corners);
            if (m_array)
                gl->glDeleteVertexArrays(1, &m_array);
        }
        m_textures = {};
        m_program = m_corners = m_array = 0;
        m_uploaded = {};
        m_picture.reset();
        m_before.reset();
    }

    QRectF m_rect;
    std::optional<EglImages> m_egl;
    PicturePointer m_picture;
    PicturePointer m_before;
    std::array<GLuint, kPlanes> m_textures{};
    // The size of the textures there are to copy into.
    QSize m_uploaded;
    bool m_planar = false;
    QMatrix4x4 m_toRgb;
    GLuint m_program = 0;
    GLuint m_corners = 0;
    GLuint m_array = 0;
    GLint m_placeAt = -1;
    GLint m_toRgbAt = -1;
    GLint m_planarAt = -1;
};

} // namespace

void RemotePicture::chooseDrawing() {
    // Whoever says how Qt Quick should draw is asking for that.
    if (qEnvironmentVariableIsSet("QT_QUICK_BACKEND") || qEnvironmentVariableIsSet("QSG_RHI_BACKEND"))
        return;
    if (PictureSurface::possible())
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
}

RemotePicture::RemotePicture(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
}

RemotePicture::~RemotePicture() = default;

void RemotePicture::show(PicturePointer picture) {
    const QSize before = sourceSize();
    m_picture = std::move(picture);
    // The item takes the picture's shape before the picture is placed in it.
    if (sourceSize() != before) {
        m_reshaping = true;
        emit sourceSizeChanged();
        m_reshaping = false;
    }
    present();
}

void RemotePicture::geometryChange(const QRectF &now, const QRectF &before) {
    QQuickItem::geometryChange(now, before);
    if (!m_reshaping)
        present();
}

void RemotePicture::itemChange(ItemChange change, const ItemChangeData &data) {
    QQuickItem::itemChange(change, data);
    if (change == ItemSceneChange) {
        m_surface.reset();
        if (data.window && QQuickWindow::sceneGraphBackend() == QLatin1String("software")
            && PictureSurface::possible())
            m_surface = std::make_unique<PictureSurface>(data.window);
    }
    if (change == ItemSceneChange || change == ItemVisibleHasChanged)
        present();
}

// To the desktop where it takes the picture, to the scene graph otherwise.
void RemotePicture::present() {
    if (m_surface) {
        const bool there = m_picture && isVisible() && width() > 0 && height() > 0;
        if (there && m_surface->show(m_picture, mapRectToScene(boundingRect()))) {
            if (m_way != Way::Surface)
                update();
            setWay(Way::Surface);
            return;
        }
        m_surface->hide();
        if (m_way == Way::Surface)
            setWay(Way::None);
    }
    update();
}

void RemotePicture::setWay(Way way) {
    if (way == m_way)
        return;
    const bool wasLifted = lifted();
    m_way = way;
    if (way != Way::None) {
        const QString where = way == Way::Surface ? QStringLiteral("where the GPU decoded them, by the desktop")
            : way == Way::Dmabuf                  ? QStringLiteral("where the GPU decoded them")
            : way == Way::Upload                  ? QStringLiteral("copies in the GPU's memory")
                                                  : QStringLiteral("copies in RGB");
        // This may be the scene graph's thread.
        QMetaObject::invokeMethod(this, [this, where] { emit drawnFrom(where); }, Qt::QueuedConnection);
    }
    if (lifted() != wasLifted)
        emit liftedChanged();
}

// The GUI thread waits while this runs on the scene graph's.
QSGNode *RemotePicture::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    if (m_way == Way::Surface) {
        delete old;
        return nullptr;
    }
    if (!m_picture || width() <= 0 || height() <= 0) {
        delete old;
        m_way = Way::None;
        return nullptr;
    }
    Way way = Way::Image;
    if (window()->rendererInterface()->graphicsApi() == QSGRendererInterface::OpenGL) {
        auto *node = dynamic_cast<PictureNode *>(old);
        if (!node)
            node = new PictureNode;
        if (m_dmabufs && m_picture->dmabuf()) {
            m_dmabufs = node->takeDmabuf(m_picture);
            if (m_dmabufs)
                way = Way::Dmabuf;
        }
        if (way == Way::Image && m_uploads) {
            m_uploads = node->takeMemory(m_picture);
            if (m_uploads)
                way = Way::Upload;
        }
        if (way == Way::Image) {
            if (node != old)
                delete node;
        } else {
            if (node != old)
                delete old;
            old = node;
            node->setRect(boundingRect());
            node->markDirty(QSGNode::DirtyMaterial | QSGNode::DirtyGeometry);
        }
    }
    if (way == Way::Image) {
        auto *image = dynamic_cast<QSGImageNode *>(old);
        if (!image) {
            delete old;
            old = image = window()->createImageNode();
            image->setOwnsTexture(true);
            image->setFiltering(QSGTexture::Linear);
        }
        image->setTexture(window()->createTextureFromImage(m_picture->toImage(), QQuickWindow::TextureIsOpaque));
        image->setRect(boundingRect());
    }
    setWay(way);
    return old;
}

#include "moc_remotepicture.cpp"
