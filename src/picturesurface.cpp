#include "picturesurface.h"

#include <QFile>
#include <QGuiApplication>
#include <QPlatformSurfaceEvent>
#include <private/qhighdpiscaling_p.h>
#include <qpa/qplatformnativeinterface.h>

#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <set>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext_drm.h>
}

#include "color-representation-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "videodecoder.h"
#include "viewporter-client-protocol.h"

// What the desktop offers, asked for once and kept.
struct PictureSurface::Desktop {
    wl_display *display = nullptr;
    wl_compositor *compositor = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wp_viewporter *viewporter = nullptr;
    zwp_linux_dmabuf_v1 *dmabuf = nullptr;
    wp_color_representation_manager_v1 *colors = nullptr;
    wl_shm *shm = nullptr;
    // It copies what windows draw into memory of its own (Trial).
    bool copies = false;
    // The layouts it takes NV12 in, and the ways it makes YUV into RGB.
    std::set<uint64_t> layouts;
    std::set<std::pair<uint32_t, uint32_t>> spaces;

    bool complete() const { return compositor && subcompositor && viewporter && dmabuf && colors && !layouts.empty(); }

    static std::pair<uint32_t, uint32_t> spaceOf(const AVFrame *frame) {
        uint32_t space = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709;
        switch (frame->colorspace) {
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M: space = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601; break;
        case AVCOL_SPC_BT2020_NCL: space = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020; break;
        case AVCOL_SPC_BT2020_CL: space = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020_CL; break;
        default: break;
        }
        return {space, frame->color_range == AVCOL_RANGE_JPEG ? WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL
                                                              : WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED};
    }

    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
        auto *self = static_cast<Desktop *>(data);
        const auto bind = [&](auto *&object, const wl_interface &wanted, uint32_t from, uint32_t to) {
            if (!object && version >= from && std::strcmp(interface, wanted.name) == 0)
                object = static_cast<std::remove_reference_t<decltype(object)>>(
                    wl_registry_bind(registry, name, &wanted, std::min(version, to)));
        };
        bind(self->compositor, wl_compositor_interface, 4, 4);
        bind(self->subcompositor, wl_subcompositor_interface, 1, 1);
        bind(self->viewporter, wp_viewporter_interface, 1, 1);
        // The last version that lists its layouts without being asked per surface.
        bind(self->dmabuf, zwp_linux_dmabuf_v1_interface, 3, 3);
        bind(self->colors, wp_color_representation_manager_v1_interface, 1, 1);
        bind(self->shm, wl_shm_interface, 1, 1);
    }
    static void globalRemove(void *, wl_registry *, uint32_t) {}

    static void format(void *, zwp_linux_dmabuf_v1 *, uint32_t) {}
    static void modifier(void *data, zwp_linux_dmabuf_v1 *, uint32_t format, uint32_t high, uint32_t low) {
        if (format == DRM_FORMAT_NV12)
            static_cast<Desktop *>(data)->layouts.insert(uint64_t(high) << 32 | low);
    }

    static void alphaMode(void *, wp_color_representation_manager_v1 *, uint32_t) {}
    static void space(void *data, wp_color_representation_manager_v1 *, uint32_t space, uint32_t range) {
        static_cast<Desktop *>(data)->spaces.insert({space, range});
    }
    static void done(void *, wp_color_representation_manager_v1 *) {}

    void ask() {
        auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!wayland || !wayland->display())
            return;
        display = wayland->display();
        // A queue of its own, so the round trips here never dispatch Qt's
        // events out of turn.
        wl_event_queue *queue = wl_display_create_queue(display);
        auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue);
        wl_registry *registry = wl_display_get_registry(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        static const wl_registry_listener globals = {global, globalRemove};
        wl_registry_add_listener(registry, &globals, this);
        wl_display_roundtrip_queue(display, queue);
        static const zwp_linux_dmabuf_v1_listener formats = {format, modifier};
        if (dmabuf)
            zwp_linux_dmabuf_v1_add_listener(dmabuf, &formats, this);
        static const wp_color_representation_manager_v1_listener ways = {alphaMode, space, done};
        if (colors)
            wp_color_representation_manager_v1_add_listener(colors, &ways, this);
        wl_display_roundtrip_queue(display, queue);
        wl_registry_destroy(registry);
        // From here on Qt dispatches for them, on the window's thread: a
        // buffer the desktop is done with is known at once.
        for (void *object : {static_cast<void *>(compositor), static_cast<void *>(subcompositor),
                             static_cast<void *>(viewporter), static_cast<void *>(dmabuf), static_cast<void *>(colors),
                             static_cast<void *>(shm)})
            if (object)
                wl_proxy_set_queue(static_cast<wl_proxy *>(object), nullptr);
        wl_event_queue_destroy(queue);
    }
};

// One of the decoder's buffers as the desktop has it. The picture in it is
// held while the desktop may still read it, so the decoder leaves it alone.
struct PictureSurface::Buffer {
    // The decoder's name for it.
    const uint8_t *surface = nullptr;
    wl_buffer *buffer = nullptr;
    PicturePointer shown;

    ~Buffer() {
        if (buffer)
            wl_buffer_destroy(buffer);
    }

    static void released(void *data, wl_buffer *) { static_cast<Buffer *>(data)->shown.reset(); }
};

// A few black pixels under the window, to see what the desktop does with the
// memory windows draw in. One that lets go of it while it is still showing the
// pixels has copied them. One that shows them from there holds on to it.
struct PictureSurface::Trial {
    static constexpr int kWidth = 64, kHeight = 16, kBytes = kWidth * kHeight * 4;
    wl_surface *surface = nullptr;
    wl_subsurface *role = nullptr;
    wl_buffer *buffer = nullptr;

    explicit Trial(wl_surface *window) {
        const Desktop &with = desktop();
        // As Qt makes its own, so it is treated the same.
        const int memory = memfd_create("tailview-trial", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (memory < 0)
            return;
        if (ftruncate(memory, kBytes) == 0) {
            fcntl(memory, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL);
            wl_shm_pool *pool = wl_shm_create_pool(with.shm, memory, kBytes);
            buffer = wl_shm_pool_create_buffer(pool, 0, kWidth, kHeight, kWidth * 4, WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
            static const wl_buffer_listener listener = {
                [](void *, wl_buffer *) { desktop().copies = true; }};
            wl_buffer_add_listener(buffer, &listener, nullptr);
            surface = wl_compositor_create_surface(with.compositor);
            role = wl_subcompositor_get_subsurface(with.subcompositor, surface, window);
            wl_subsurface_place_below(role, window);
            wl_subsurface_set_desync(role);
            wl_surface_attach(surface, buffer, 0, 0);
            wl_surface_damage_buffer(surface, 0, 0, kWidth, kHeight);
            wl_surface_commit(surface);
        }
        close(memory);
    }
    ~Trial() {
        if (!surface)
            return;
        wl_subsurface_destroy(role);
        wl_surface_destroy(surface);
        wl_buffer_destroy(buffer);
    }
};

PictureSurface::Desktop &PictureSurface::desktop() {
    static Desktop desktop;
    static std::once_flag asked;
    std::call_once(asked, [] { desktop.ask(); });
    return desktop;
}

bool PictureSurface::possible() {
    static const bool possible = [] {
        const Desktop &with = desktop();
        // BT.709 at limited range is what a host sends.
        return with.complete()
            && with.spaces.count({WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
                                  WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED})
            && takes(VideoDecoder::gpuPicture());
    }();
    return possible;
}

// Whether the desktop takes a picture laid out like this one.
bool PictureSurface::takes(const PicturePointer &picture) {
    if (!picture || !picture->dmabuf())
        return false;
    const auto *planes = reinterpret_cast<const AVDRMFrameDescriptor *>(picture->dmabuf()->data[0]);
    // NV12, the one format a host sends: brightness, and color at half the size.
    return planes->nb_layers == 2 && planes->layers[0].format == DRM_FORMAT_R8
        && (planes->layers[1].format == DRM_FORMAT_GR88 || planes->layers[1].format == DRM_FORMAT_RG88)
        && planes->layers[0].nb_planes == 1 && planes->layers[1].nb_planes == 1
        && desktop().layouts.count(planes->objects[planes->layers[0].planes[0].object_index].format_modifier);
}

PictureSurface::PictureSurface(QQuickWindow *window) : m_window(window) {
    window->installEventFilter(this);
    m_drawn.setSingleShot(true);
    m_drawn.setInterval(500);
    connect(&m_drawn, &QTimer::timeout, this, &PictureSurface::giveBackBlack);
    connect(window, &QQuickWindow::frameSwapped, this, [this] {
        if (m_picture)
            m_drawn.start();
    });
}

PictureSurface::~PictureSurface() {
    destroy();
}

wl_surface *PictureSurface::windowSurface() const {
    if (!m_window || !m_window->handle())
        return nullptr;
    return static_cast<wl_surface *>(
        QGuiApplication::platformNativeInterface()->nativeResourceForWindow("surface", m_window));
}

bool PictureSurface::create() {
    if (m_surface)
        return true;
    wl_surface *parent = windowSurface();
    if (!parent)
        return false;
    Desktop &with = desktop();
    m_surface = wl_compositor_create_surface(with.compositor);
    m_role = wl_subcompositor_get_subsurface(with.subcompositor, m_surface, parent);
    // Right over the window, and so under the notices, which Qt puts on top.
    wl_subsurface_place_above(m_role, parent);
    wl_subsurface_set_desync(m_role);
    m_viewport = wp_viewporter_get_viewport(with.viewporter, m_surface);
    m_colors = wp_color_representation_manager_v1_get_surface(with.colors, m_surface);
    wl_region *none = wl_compositor_create_region(with.compositor);
    wl_surface_set_input_region(m_surface, none);
    wl_region_destroy(none);
    wl_region *all = wl_compositor_create_region(with.compositor);
    wl_region_add(all, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_set_opaque_region(m_surface, all);
    wl_region_destroy(all);
    m_place = {};
    m_crop = {};
    m_space = -1;
    if (!with.copies && with.shm)
        m_trial = std::make_unique<Trial>(parent);
    return true;
}

void PictureSurface::destroy() {
    hide();
    m_trial.reset();
    if (!m_surface)
        return;
    wp_color_representation_surface_v1_destroy(m_colors);
    wp_viewport_destroy(m_viewport);
    wl_subsurface_destroy(m_role);
    wl_surface_destroy(m_surface);
    m_colors = nullptr;
    m_viewport = nullptr;
    m_role = nullptr;
    m_surface = nullptr;
    wl_display_flush(desktop().display);
}

bool PictureSurface::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_window && event->type() == QEvent::PlatformSurface
        && static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType()
            == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
        destroy();
    return QObject::eventFilter(watched, event);
}

PictureSurface::Buffer *PictureSurface::bufferOf(const PicturePointer &picture) {
    const AVFrame *decoded = picture->frame();
    if (!decoded->hw_frames_ctx)
        return nullptr;
    // Another size or another session has the decoder start on new buffers.
    // The pool is held along with what is known of its buffers, or a new one
    // could take its place in memory and be mistaken for it.
    if (!m_pool || m_pool->data != decoded->hw_frames_ctx->data) {
        m_buffers.clear();
        av_buffer_replace(&m_pool, decoded->hw_frames_ctx);
    }
    for (const auto &known : m_buffers)
        if (known->surface == decoded->data[3])
            return known.get();

    if (!takes(picture))
        return nullptr;
    const auto *planes = reinterpret_cast<const AVDRMFrameDescriptor *>(picture->dmabuf()->data[0]);
    const uint64_t layout = planes->objects[planes->layers[0].planes[0].object_index].format_modifier;
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(desktop().dmabuf);
    for (int i = 0; i < 2; ++i) {
        const AVDRMPlaneDescriptor &plane = planes->layers[i].planes[0];
        zwp_linux_buffer_params_v1_add(params, planes->objects[plane.object_index].fd, uint32_t(i),
                                       uint32_t(plane.offset), uint32_t(plane.pitch), uint32_t(layout >> 32),
                                       uint32_t(layout));
    }
    auto made = std::make_unique<Buffer>();
    made->surface = decoded->data[3];
    made->buffer = zwp_linux_buffer_params_v1_create_immed(params, picture->size().width(), picture->size().height(),
                                                           DRM_FORMAT_NV12, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    static const wl_buffer_listener listener = {Buffer::released};
    wl_buffer_add_listener(made->buffer, &listener, made.get());
    m_buffers.push_back(std::move(made));
    return m_buffers.back().get();
}

// The surface takes whole units of the desktop's. A picture that is there
// pixel for pixel loses what is over rather than being stretched to fit.
void PictureSurface::place(const QRectF &where) {
    const QMargins frame = m_window->frameMargins();
    const QRectF on(QHighDpi::toNativeLocalPosition(where.topLeft() + QPointF(frame.left(), frame.top()), m_window.data()),
                    QHighDpi::toNativePixels(where.size(), m_window.data()));
    const QSizeF pixels = m_picture->size();
    const double ratio = m_window->devicePixelRatio() * where.width() / std::max(on.width(), 1.0);
    const bool exact = std::abs(on.width() * ratio - pixels.width()) < 0.5
        && std::abs(on.height() * ratio - pixels.height()) < 0.5;
    const auto whole = [exact](double length) { return std::max(1, exact ? int(length + 0.001) : qRound(length)); };
    const QRect place(qRound(on.x()), qRound(on.y()), whole(on.width()), whole(on.height()));
    const QRectF crop(0, 0, exact ? std::min(place.width() * ratio, pixels.width()) : pixels.width(),
                      exact ? std::min(place.height() * ratio, pixels.height()) : pixels.height());
    if (crop != m_crop || place.size() != m_place.size()) {
        wp_viewport_set_source(m_viewport, 0, 0, wl_fixed_from_double(crop.width()), wl_fixed_from_double(crop.height()));
        wp_viewport_set_destination(m_viewport, place.width(), place.height());
        m_crop = crop;
    }
    if (place.topLeft() != m_place.topLeft() || m_place.isEmpty()) {
        wl_subsurface_set_position(m_role, place.x(), place.y());
        // Where a surface is on another is that one's to say.
        if (wl_surface *parent = windowSurface())
            wl_surface_commit(parent);
    }
    m_place = place;
}

bool PictureSurface::show(const PicturePointer &picture, const QRectF &where) {
    if (!m_window || where.isEmpty() || !picture || !picture->dmabuf() || !possible())
        return false;
    const auto space = Desktop::spaceOf(picture->frame());
    if (!desktop().spaces.count(space))
        return false;
    Buffer *buffer = bufferOf(picture);
    if (!buffer || !create())
        return false;
    if (picture != m_picture) {
        if (const int wanted = int(space.first << 8 | space.second); wanted != m_space) {
            wp_color_representation_surface_v1_set_coefficients_and_range(m_colors, space.first, space.second);
            m_space = wanted;
        }
        m_picture = picture;
        buffer->shown = picture;
        wl_surface_attach(m_surface, buffer->buffer, 0, 0);
        wl_surface_damage_buffer(m_surface, 0, 0, INT32_MAX, INT32_MAX);
    }
    place(where);
    wl_surface_commit(m_surface);
    wl_display_flush(desktop().display);
    return true;
}

// Under the picture the window is black, and Qt keeps a buffer or two of its
// size for that, in memory shared with the desktop. Shared memory nobody has
// written to reads as zeros, which is the same black, so what is in them can
// go until the window is drawn again. Only a desktop that copies it allows
// that: one that shows it from there would not see what is written later.
void PictureSurface::giveBackBlack() {
    if (!m_picture || !desktop().copies || !m_window || m_window->color() != QColor(Qt::black)
        || m_window->format().hasAlpha() || !m_window->frameMargins().isNull())
        return;
    m_trial.reset();
    const double ratio = m_window->devicePixelRatio();
    const quint64 least = quint64(m_window->width() * ratio) * quint64(m_window->height() * ratio) * 4;
    QFile maps(QStringLiteral("/proc/self/maps"));
    if (!maps.open(QIODevice::ReadOnly))
        return;
    // Qt makes and drops them on this thread, so they are all still there.
    for (const QByteArray &line : maps.readAll().split('\n')) {
        if (!line.contains("memfd:wayland-shm"))
            continue;
        const qsizetype dash = line.indexOf('-');
        const quint64 from = line.left(dash).toULongLong(nullptr, 16);
        const quint64 to = line.mid(dash + 1, line.indexOf(' ') - dash - 1).toULongLong(nullptr, 16);
        if (to > from && to - from >= least)
            madvise(reinterpret_cast<void *>(from), to - from, MADV_REMOVE);
    }
}

void PictureSurface::hide() {
    if (m_surface && m_picture) {
        wl_surface_attach(m_surface, nullptr, 0, 0);
        wl_surface_commit(m_surface);
        wl_display_flush(desktop().display);
    }
    m_picture.reset();
    m_buffers.clear();
    av_buffer_unref(&m_pool);
}

#include "moc_picturesurface.cpp"
