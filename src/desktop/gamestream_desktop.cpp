// gamestream-desktop - emite el escritorio entero con gamestreamd, sin cargar nada
// dentro del juego. Para juegos con antitrampas (Fortnite, EAC/BattlEye...) en los
// que no se puede usar la capa Vulkan.
//
// Para el daemon es un "juego" más (rol GS_ROLE_DESKTOP): recibe GS_START, comparte
// buffers de VRAM exportados con Vulkan (como la capa) y envía GS_FRAME. Así se
// reutiliza todo lo demás: NVENC, destinos, cámara (con la persona recortada),
// micrófono, audio del escritorio, Facebook...
//
// Captura:
//   * Wayland (KDE Plasma): portal xdg-desktop-portal ScreenCast + PipeWire. La
//     primera vez KDE pregunta qué pantalla compartir; la elección se guarda
//     (restore token) y las siguientes veces no pregunta.
//   * X11: XShm de la ventana raíz, con el cursor (XFixes).
//
// Uso:  gamestream-desktop                 empieza a emitir el escritorio
//       gamestream-desktop                 (otra vez) lo para y termina
//       gamestream-desktop --stop          lo mismo
//       gamestream-desktop --name Fortnite nombre para los títulos ({juego})
//       gamestream-desktop --wait          conectar sin empezar (usa la tecla)
//       gamestream-desktop --choose        volver a elegir la pantalla
//       gamestream-desktop --source x11|portal

#include "../common/config.h"
#include "../common/protocol.h"

#include <vulkan/vulkan.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include <pipewire/pipewire.h>
#include <spa/debug/types.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

static void LOG(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[gamestream-desktop] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static uint64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static std::atomic<bool> g_quit{false};

static std::string stateDir() {
    const char* x = getenv("XDG_STATE_HOME");
    std::string d = x && *x ? std::string(x) : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.local/state";
    d += "/gamestream";
    std::string cur;
    for (size_t i = 1; i <= d.size(); i++)
        if (i == d.size() || d[i] == '/') { cur = d.substr(0, i); mkdir(cur.c_str(), 0700); }
    return d;
}

// ---------------------------------------------------------------------------
// Última imagen capturada (la deja la fuente, la recoge el bucle de envío)
// ---------------------------------------------------------------------------
enum PixFmt { PF_BGRX = 0, PF_RGBX = 1 };

struct FrameStore {
    std::mutex m;
    std::vector<uint8_t> px;   // filas seguidas, w*4 bytes por fila
    int w = 0, h = 0;
    int fmt = PF_BGRX;
    uint64_t seq = 0;          // sube con cada imagen nueva

    // copia desde la fuente (stride cualquiera)
    void put(const uint8_t* src, int sw, int sh, int stride, int f) {
        std::lock_guard<std::mutex> l(m);
        if (sw != w || sh != h) px.assign((size_t)sw * sh * 4, 0);
        w = sw; h = sh; fmt = f;
        const size_t row = (size_t)sw * 4;
        if ((size_t)stride == row) memcpy(px.data(), src, row * sh);
        else
            for (int y = 0; y < sh; y++) memcpy(px.data() + row * y, src + (size_t)stride * y, row);
        seq++;
    }
};

class Source {
public:
    virtual ~Source() = default;
    virtual bool start(FrameStore* fs) = 0;
    virtual void setActive(bool on) = 0;   // sin emitir no hace falta capturar
    virtual const char* name() const = 0;
};

// ---------------------------------------------------------------------------
// Portal ScreenCast (Wayland: KDE, GNOME...) + PipeWire
// ---------------------------------------------------------------------------
class PortalSource : public Source {
public:
    explicit PortalSource(bool forget) : forget_(forget) {}
    ~PortalSource() override {
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) pw_stream_destroy(stream_);
        if (core_) pw_core_disconnect(core_);
        if (ctx_) pw_context_destroy(ctx_);
        if (loop_) pw_thread_loop_destroy(loop_);
        if (bus_ && !session_.empty())
            g_dbus_connection_call_sync(bus_, "org.freedesktop.portal.Desktop", session_.c_str(),
                                        "org.freedesktop.portal.Session", "Close", nullptr, nullptr,
                                        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
        if (bus_) g_object_unref(bus_);
    }
    const char* name() const override { return "portal de escritorio (PipeWire)"; }

    bool start(FrameStore* fs) override {
        fs_ = fs;
        // Pruebas: GS_DESKTOP_PW_NODE=<id> se conecta a ese nodo de PipeWire sin el portal
        if (const char* n = getenv("GS_DESKTOP_PW_NODE")) return startPipewire(-1, (uint32_t)atoi(n));
        GError* err = nullptr;
        bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!bus_) { LOG("sin D-Bus de sesión: %s", err ? err->message : "?"); g_clear_error(&err); return false; }
        std::string sender = g_dbus_connection_get_unique_name(bus_) + 1;   // sin ':'
        for (auto& c : sender) if (c == '.') c = '_';
        sender_ = sender;

        const uint32_t version = propU("version");
        if (!version) { LOG("no hay portal ScreenCast (xdg-desktop-portal-kde)"); return false; }
        const uint32_t cursors = propU("AvailableCursorModes");

        // 1) CreateSession
        GVariant* res = nullptr;
        {
            GVariantBuilder o;
            g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
            const std::string tok = token(), stok = token();
            g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(tok.c_str()));
            g_variant_builder_add(&o, "{sv}", "session_handle_token", g_variant_new_string(stok.c_str()));
            if (!request("CreateSession", g_variant_new("(a{sv})", &o), tok, &res)) return false;
            const char* sh = nullptr;
            if (!g_variant_lookup(res, "session_handle", "&s", &sh) || !sh) { LOG("el portal no devolvió la sesión"); g_variant_unref(res); return false; }
            session_ = sh;
            g_variant_unref(res);
        }
        // 2) SelectSources: una pantalla, con el cursor dentro de la imagen, recordando la elección
        const std::string tokFile = stateDir() + "/desktop-restore-token";
        std::string restore;
        if (!forget_)
            if (FILE* f = fopen(tokFile.c_str(), "r")) {
                char b[512] = {0};
                if (fgets(b, sizeof b, f)) restore = gs::trim(b);
                fclose(f);
            }
        {
            GVariantBuilder o;
            g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
            const std::string tok = token();
            g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(tok.c_str()));
            g_variant_builder_add(&o, "{sv}", "types", g_variant_new_uint32(1));   // MONITOR
            g_variant_builder_add(&o, "{sv}", "multiple", g_variant_new_boolean(FALSE));
            if (cursors & 2) g_variant_builder_add(&o, "{sv}", "cursor_mode", g_variant_new_uint32(2));   // embebido
            if (version >= 4) {
                g_variant_builder_add(&o, "{sv}", "persist_mode", g_variant_new_uint32(2));   // hasta que se revoque
                if (!restore.empty()) g_variant_builder_add(&o, "{sv}", "restore_token", g_variant_new_string(restore.c_str()));
            }
            if (!request("SelectSources", g_variant_new("(oa{sv})", session_.c_str(), &o), tok, &res)) return false;
            g_variant_unref(res);
        }
        // 3) Start (aquí KDE pregunta qué pantalla, si no hay elección guardada)
        if (restore.empty()) LOG("elige en la ventana de KDE la pantalla que quieres emitir (se recordará)");
        uint32_t node = 0;
        {
            GVariantBuilder o;
            g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
            const std::string tok = token();
            g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(tok.c_str()));
            if (!request("Start", g_variant_new("(osa{sv})", session_.c_str(), "", &o), tok, &res)) return false;
            GVariant* streams = g_variant_lookup_value(res, "streams", G_VARIANT_TYPE("a(ua{sv})"));
            if (streams && g_variant_n_children(streams) > 0) {
                GVariant* props = nullptr;
                g_variant_get_child(streams, 0, "(u@a{sv})", &node, &props);
                int32_t sw = 0, sh = 0;
                if (props && g_variant_lookup(props, "size", "(ii)", &sw, &sh)) LOG("pantalla: %dx%d", sw, sh);
                if (props) g_variant_unref(props);
            }
            if (streams) g_variant_unref(streams);
            const char* rt = nullptr;
            if (g_variant_lookup(res, "restore_token", "&s", &rt) && rt && *rt)
                if (FILE* f = fopen(tokFile.c_str(), "w")) { fprintf(f, "%s\n", rt); fclose(f); chmod(tokFile.c_str(), 0600); }
            g_variant_unref(res);
            if (!node) { LOG("el portal no ha dado ninguna pantalla"); return false; }
        }
        // 4) OpenPipeWireRemote
        int pwfd = -1;
        {
            GVariantBuilder o;
            g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
            GUnixFDList* out = nullptr;
            GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
                bus_, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
                g_variant_new("(oa{sv})", session_.c_str(), &o), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000,
                nullptr, &out, nullptr, &err);
            if (!r) { LOG("OpenPipeWireRemote: %s", err ? err->message : "?"); g_clear_error(&err); return false; }
            int32_t idx = 0;
            g_variant_get(r, "(h)", &idx);
            pwfd = g_unix_fd_list_get(out, idx, &err);
            g_variant_unref(r);
            g_object_unref(out);
            if (pwfd < 0) { LOG("sin descriptor de PipeWire"); g_clear_error(&err); return false; }
        }
        return startPipewire(pwfd, node);
    }

    void setActive(bool on) override {
        if (!loop_ || !stream_) return;
        pw_thread_loop_lock(loop_);
        pw_stream_set_active(stream_, on);
        pw_thread_loop_unlock(loop_);
    }

private:
    uint32_t propU(const char* prop) {
        GVariant* r = g_dbus_connection_call_sync(
            bus_, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.DBus.Properties",
            "Get", g_variant_new("(ss)", "org.freedesktop.portal.ScreenCast", prop), G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
        if (!r) return 0;
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        uint32_t u = g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(v) : 0;
        g_variant_unref(v);
        g_variant_unref(r);
        return u;
    }

    std::string token() { return "gamestream" + std::to_string(getpid()) + "_" + std::to_string(++tokN_); }

    struct Wait {
        GMainLoop* loop;
        uint32_t code = 2;
        GVariant* results = nullptr;
    };
    static void onResponse(GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* params, gpointer ud) {
        Wait* w = (Wait*)ud;
        g_variant_get(params, "(u@a{sv})", &w->code, &w->results);
        g_main_loop_quit(w->loop);
    }
    static gboolean onTimeout(gpointer ud) {
        g_main_loop_quit(((Wait*)ud)->loop);
        return G_SOURCE_REMOVE;
    }

    // Llamada al portal que responde con la señal Response en un objeto Request
    bool request(const char* method, GVariant* params, const std::string& tok, GVariant** results) {
        const std::string path = "/org/freedesktop/portal/desktop/request/" + sender_ + "/" + tok;
        GMainContext* ctx = g_main_context_new();
        g_main_context_push_thread_default(ctx);
        Wait w{g_main_loop_new(ctx, FALSE)};
        guint sub = g_dbus_connection_signal_subscribe(bus_, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
                                                       "Response", path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
                                                       onResponse, &w, nullptr);
        GError* err = nullptr;
        GVariant* r = g_dbus_connection_call_sync(bus_, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                                  "org.freedesktop.portal.ScreenCast", method, params, nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, &err);
        bool ok = r != nullptr;
        if (r) g_variant_unref(r);
        if (!ok) LOG("portal %s: %s", method, err ? err->message : "?");
        g_clear_error(&err);
        if (ok) {
            GSource* to = g_timeout_source_new_seconds(180);   // la ventana de elegir pantalla
            g_source_set_callback(to, onTimeout, &w, nullptr);
            g_source_attach(to, ctx);
            g_main_loop_run(w.loop);
            g_source_destroy(to);
            g_source_unref(to);
        }
        g_dbus_connection_signal_unsubscribe(bus_, sub);
        g_main_loop_unref(w.loop);
        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
        if (!ok) return false;
        if (w.code != 0) {
            LOG("portal %s: %s", method, w.code == 1 ? "cancelado" : "falló");
            if (w.results) g_variant_unref(w.results);
            return false;
        }
        *results = w.results;
        return true;
    }

    // ---- PipeWire ----
    bool startPipewire(int fd, uint32_t node) {
        pw_init(nullptr, nullptr);
        loop_ = pw_thread_loop_new("gs-desktop", nullptr);
        ctx_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (pw_thread_loop_start(loop_) < 0) return false;
        pw_thread_loop_lock(loop_);
        core_ = fd >= 0 ? pw_context_connect_fd(ctx_, fd, nullptr, 0) : pw_context_connect(ctx_, nullptr, 0);
        if (!core_) { pw_thread_loop_unlock(loop_); LOG("no se pudo conectar con PipeWire"); return false; }
        stream_ = pw_stream_new(core_, "gamestream-desktop",
                                pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                  PW_KEY_MEDIA_ROLE, "Screen", nullptr));
        static const pw_stream_events ev = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.param_changed = onParam;
            e.process = onProcess;
            e.state_changed = onState;
            return e;
        }();
        pw_stream_add_listener(stream_, &listener_, &ev, this);

        uint8_t buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        const spa_rectangle defSize = SPA_RECTANGLE(1920, 1080), minSize = SPA_RECTANGLE(1, 1), maxSize = SPA_RECTANGLE(8192, 8192);
        const spa_fraction defRate = SPA_FRACTION(60, 1), minRate = SPA_FRACTION(0, 1), maxRate = SPA_FRACTION(360, 1);
        // Sin "modifier": KWin manda memoria compartida (la copia a VRAM la hacemos nosotros)
        const spa_pod* params[1];
        params[0] = (const spa_pod*)spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format,
            SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                                   SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defSize, &minSize, &maxSize),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defRate, &minRate, &maxRate));
        int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, node,
                                  (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        pw_thread_loop_unlock(loop_);
        if (r < 0) { LOG("pw_stream_connect: %s", strerror(-r)); return false; }
        return true;
    }

    static void onState(void* d, pw_stream_state, pw_stream_state st, const char* error) {
        if (st == PW_STREAM_STATE_ERROR) LOG("PipeWire: %s", error ? error : "error");
        if (st == PW_STREAM_STATE_UNCONNECTED) { LOG("la captura de pantalla se ha cerrado"); g_quit = true; }
        (void)d;
    }

    static void onParam(void* d, uint32_t id, const spa_pod* param) {
        auto* self = (PortalSource*)d;
        if (!param || id != SPA_PARAM_Format) return;
        spa_video_info_raw info{};
        if (spa_format_video_raw_parse(param, &info) < 0) return;
        self->w_ = (int)info.size.width;
        self->h_ = (int)info.size.height;
        self->fmt_ = (info.format == SPA_VIDEO_FORMAT_RGBx || info.format == SPA_VIDEO_FORMAT_RGBA) ? PF_RGBX : PF_BGRX;
        LOG("PipeWire: %dx%d %s", self->w_, self->h_, spa_debug_type_find_short_name(spa_type_video_format, info.format));
        uint8_t buf[512];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        const spa_pod* params[2];
        params[0] = (const spa_pod*)spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
        params[1] = (const spa_pod*)spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
                                                              SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size,
                                                              SPA_POD_Int(sizeof(spa_meta_header)));
        pw_stream_update_params(self->stream_, params, 2);
    }

    static void onProcess(void* d) {
        auto* self = (PortalSource*)d;
        pw_buffer* b = nullptr;
        // quedarse con la más reciente
        while (pw_buffer* n = pw_stream_dequeue_buffer(self->stream_)) {
            if (b) pw_stream_queue_buffer(self->stream_, b);
            b = n;
        }
        if (!b) return;
        spa_buffer* sb = b->buffer;
        auto* h = (spa_meta_header*)spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(spa_meta_header));
        const bool corrupt = h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED);
        spa_data& dd = sb->datas[0];
        // chunk vacío = sólo se ha movido el cursor (u otra metadata): nada nuevo
        if (!corrupt && dd.data && dd.chunk && dd.chunk->size > 0 && self->w_ > 0 && self->h_ > 0) {
            const int stride = dd.chunk->stride > 0 ? dd.chunk->stride : self->w_ * 4;
            if ((size_t)stride * self->h_ <= dd.maxsize)
                self->fs_->put((const uint8_t*)dd.data + dd.chunk->offset, self->w_, self->h_, stride, self->fmt_);
        }
        pw_stream_queue_buffer(self->stream_, b);
    }

    bool forget_;
    FrameStore* fs_ = nullptr;
    GDBusConnection* bus_ = nullptr;
    std::string sender_, session_;
    int tokN_ = 0;
    pw_thread_loop* loop_ = nullptr;
    pw_context* ctx_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook listener_{};
    int w_ = 0, h_ = 0, fmt_ = PF_BGRX;
};

// ---------------------------------------------------------------------------
// X11: XShm de la ventana raíz + cursor (XFixes)
// ---------------------------------------------------------------------------
class X11Source : public Source {
public:
    ~X11Source() override {
        quit_ = true;
        if (thr_.joinable()) thr_.join();
    }
    const char* name() const override { return "X11 (XShm)"; }
    bool start(FrameStore* fs) override {
        fs_ = fs;
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) { LOG("no hay DISPLAY X11"); return false; }
        if (!XShmQueryExtension(dpy_)) { LOG("X11 sin MIT-SHM"); return false; }
        int ev, er;
        fixes_ = XFixesQueryExtension(dpy_, &ev, &er);
        thr_ = std::thread(&X11Source::loop, this);
        return true;
    }
    void setActive(bool on) override { active_ = on; }

private:
    void loop() {
        Window root = DefaultRootWindow(dpy_);
        XImage* img = nullptr;
        XShmSegmentInfo shm{};
        int cw = 0, ch = 0;
        uint64_t next = nowNs();
        while (!quit_ && !g_quit) {
            const uint64_t iv = 1000000000ull / 60;
            uint64_t now = nowNs();
            if (now < next) { usleep((useconds_t)((next - now) / 1000)); continue; }
            next = std::max(next + iv, now);
            if (!active_) { next = now + 100000000ull; continue; }
            XWindowAttributes wa;
            XGetWindowAttributes(dpy_, root, &wa);
            if (wa.width != cw || wa.height != ch || !img) {
                if (img) { XShmDetach(dpy_, &shm); XDestroyImage(img); shmdt(shm.shmaddr); img = nullptr; }
                cw = wa.width; ch = wa.height;
                img = XShmCreateImage(dpy_, DefaultVisual(dpy_, DefaultScreen(dpy_)), DefaultDepth(dpy_, DefaultScreen(dpy_)),
                                      ZPixmap, nullptr, &shm, cw, ch);
                if (!img || img->bits_per_pixel != 32) { LOG("X11: profundidad de color no soportada"); g_quit = true; break; }
                shm.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * ch, IPC_CREAT | 0600);
                shm.shmaddr = img->data = (char*)shmat(shm.shmid, nullptr, 0);
                shm.readOnly = False;
                XShmAttach(dpy_, &shm);
                XSync(dpy_, False);
                shmctl(shm.shmid, IPC_RMID, nullptr);
                LOG("X11: %dx%d", cw, ch);
            }
            if (!XShmGetImage(dpy_, root, img, 0, 0, AllPlanes)) continue;
            if (fixes_) drawCursor(img);
            fs_->put((const uint8_t*)img->data, cw, ch, img->bytes_per_line, PF_BGRX);
        }
        if (img) { XShmDetach(dpy_, &shm); XDestroyImage(img); shmdt(shm.shmaddr); }
    }
    void drawCursor(XImage* img) {
        XFixesCursorImage* c = XFixesGetCursorImage(dpy_);
        if (!c) return;
        const int x0 = c->x - c->xhot, y0 = c->y - c->yhot;
        for (int y = 0; y < c->height; y++) {
            const int iy = y0 + y;
            if (iy < 0 || iy >= img->height) continue;
            uint32_t* row = (uint32_t*)(img->data + (size_t)img->bytes_per_line * iy);
            for (int x = 0; x < c->width; x++) {
                const int ix = x0 + x;
                if (ix < 0 || ix >= img->width) continue;
                const uint32_t p = (uint32_t)c->pixels[(size_t)y * c->width + x];   // ARGB premultiplicado
                const uint32_t a = p >> 24;
                if (!a) continue;
                const uint32_t d = row[ix], ia = 255 - a;
                auto ch = [&](int s) { return std::min<uint32_t>(255, ((p >> s) & 255) + (((d >> s) & 255) * ia) / 255) << s; };
                row[ix] = ch(16) | ch(8) | ch(0) | 0xff000000u;
            }
        }
        XFree(c);
    }

    FrameStore* fs_ = nullptr;
    Display* dpy_ = nullptr;
    bool fixes_ = false;
    std::thread thr_;
    std::atomic<bool> quit_{false}, active_{false};
};

// ---------------------------------------------------------------------------
// Tecla (XQueryKeymap: funciona en X11 y, en Wayland, con un juego de XWayland
// en primer plano, como Fortnite con Proton). Copia de la de la capa.
// ---------------------------------------------------------------------------
class Hotkey {
public:
    bool init(const char* envVar, const char* cfgKey, const char* def) {
        std::string spec;
        if (const char* e = getenv(envVar)) spec = e;
        else {
            auto cfg = gs::loadConfig(gs::configPath());
            spec = cfg.count(cfgKey) ? cfg[cfgKey] : def;
        }
        if (spec.empty() || spec == "none") return false;
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) return false;
        auto codes = [&](std::initializer_list<const char*> names) {
            std::vector<unsigned char> v;
            for (auto n : names) {
                KeySym ks = XStringToKeysym(n);
                if (ks) if (unsigned char kc = XKeysymToKeycode(dpy_, ks)) v.push_back(kc);
            }
            return v;
        };
        size_t pos = 0;
        std::vector<std::string> parts;
        while (true) {
            size_t p = spec.find('+', pos);
            parts.push_back(gs::trim(spec.substr(pos, p == std::string::npos ? std::string::npos : p - pos)));
            if (p == std::string::npos) break;
            pos = p + 1;
        }
        for (size_t i = 0; i + 1 < parts.size(); i++) {
            std::string m = parts[i];
            for (auto& c : m) c = (char)tolower((unsigned char)c);
            if (m == "ctrl" || m == "control") mods_.push_back(codes({"Control_L", "Control_R"}));
            else if (m == "shift") mods_.push_back(codes({"Shift_L", "Shift_R"}));
            else if (m == "alt") mods_.push_back(codes({"Alt_L", "Alt_R", "Meta_L", "ISO_Level3_Shift"}));
            else if (m == "super" || m == "win") mods_.push_back(codes({"Super_L", "Super_R"}));
        }
        std::string k = parts.back();
        KeySym ks = XStringToKeysym(k.c_str());
        if (!ks && k.size() == 1) { std::string l(1, (char)tolower((unsigned char)k[0])); ks = XStringToKeysym(l.c_str()); }
        key_ = ks ? XKeysymToKeycode(dpy_, ks) : 0;
        if (key_) spec_ = spec;
        return key_ != 0;
    }
    bool poll() {
        if (!dpy_ || !key_) return false;
        char keys[32];
        XQueryKeymap(dpy_, keys);
        auto down = [&](unsigned char kc) { return (keys[kc >> 3] >> (kc & 7)) & 1; };
        bool pressed = down(key_);
        for (auto& g : mods_) {
            bool any = false;
            for (auto kc : g) any |= down(kc);
            pressed &= any;
        }
        bool edge = pressed && !prev_;
        prev_ = pressed;
        return edge;
    }
    const std::string& spec() const { return spec_; }
    ~Hotkey() { if (dpy_) XCloseDisplay(dpy_); }

private:
    Display* dpy_ = nullptr;
    unsigned char key_ = 0;
    std::vector<std::vector<unsigned char>> mods_;
    bool prev_ = false;
    std::string spec_;
};

// ---------------------------------------------------------------------------
// Vulkan: sube la imagen a VRAM, la escala a cada salida y la deja en buffers
// exportados (OPAQUE_FD) que el daemon importa en CUDA. Igual que la capa.
// ---------------------------------------------------------------------------
enum { SLOT_FREE = 0, SLOT_GPU = 1, SLOT_DAEMON = 2 };

class Desktop {
public:
    Desktop(Source* src, FrameStore* fs, std::string name, bool autoStart)
        : src_(src), fs_(fs), name_(std::move(name)), autoStart_(autoStart) {}

    bool initVulkan() {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "gamestream-desktop";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &inst_) != VK_SUCCESS) { LOG("Vulkan: no se pudo crear la instancia"); return false; }
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(inst_, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        vkEnumeratePhysicalDevices(inst_, &n, devs.data());
        int best = -1, bestScore = -1;
        for (uint32_t i = 0; i < n; i++) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(devs[i], &p);
            int score = p.vendorID == 0x10de ? 10 : (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 5 : 1);   // NVENC: NVIDIA
            if (score > bestScore) { bestScore = score; best = (int)i; }
        }
        if (best < 0) { LOG("Vulkan: no hay GPU"); return false; }
        phys_ = devs[best];
        VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
        vkGetPhysicalDeviceProperties2(phys_, &p2);
        memcpy(uuid_, idp.deviceUUID, 16);
        LOG("GPU: %s", p2.properties.deviceName);
        vkGetPhysicalDeviceMemoryProperties(phys_, &memProps_);

        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, nullptr);
        std::vector<VkQueueFamilyProperties> q(n);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, q.data());
        family_ = UINT32_MAX;
        for (uint32_t i = 0; i < n; i++)
            if (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family_ = i; break; }   // el blit necesita gráficos
        if (family_ == UINT32_MAX) return false;

        // ¿la memoria exportable tiene que ser "dedicated"?
        VkPhysicalDeviceExternalBufferInfo ebi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        ebi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        ebi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkExternalBufferProperties ebp{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(phys_, &ebi, &ebp);
        if (!(ebp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
            LOG("Vulkan: la GPU no puede exportar memoria (OPAQUE_FD)");
            return false;
        }
        dedicatedOnly_ = ebp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT;

        float prio = 1.f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family_;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        const char* exts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = exts;
        if (vkCreateDevice(phys_, &dci, nullptr, &dev_) != VK_SUCCESS) { LOG("Vulkan: no se pudo crear el dispositivo"); return false; }
        vkGetDeviceQueue(dev_, family_, 0, &queue_);
        getMemoryFd_ = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev_, "vkGetMemoryFdKHR");
        if (!getMemoryFd_) return false;
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family_;
        return vkCreateCommandPool(dev_, &pci, nullptr, &pool_) == VK_SUCCESS;
    }

    void run() {
        ioThr_ = std::thread(&Desktop::ioLoop, this);
        fenceThr_ = std::thread(&Desktop::fenceLoop, this);
        pumpLoop();
        quit_ = true;
        fcv_.notify_all();
        if (ioThr_.joinable()) ioThr_.join();
        if (fenceThr_.joinable()) fenceThr_.join();
        if (dev_) vkDeviceWaitIdle(dev_);
        destroyAll();
        if (pool_) vkDestroyCommandPool(dev_, pool_, nullptr);
        if (dev_) vkDestroyDevice(dev_, nullptr);
        if (inst_) vkDestroyInstance(inst_, nullptr);
    }

private:
    struct Out {
        uint32_t w = 0, h = 0, pitch = 0;
        VkDeviceSize alloc = 0;
        VkImage img = VK_NULL_HANDLE;   // escalada, BGRA
        VkDeviceMemory mem = VK_NULL_HANDLE;
    };
    struct Slot {
        VkBuffer buf[GS_MAX_STREAMS] = {};
        VkDeviceMemory mem[GS_MAX_STREAMS] = {};
        VkBuffer stage = VK_NULL_HANDLE;   // imagen del escritorio (memoria del sistema)
        VkDeviceMemory stageMem = VK_NULL_HANDLE;
        void* stageMap = nullptr;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        std::atomic<int> state{SLOT_FREE};
        uint64_t ts = 0;
    };

    int memType(uint32_t bits, VkMemoryPropertyFlags want) {
        for (uint32_t i = 0; i < memProps_.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & want) == want) return (int)i;
        return -1;
    }

    bool makeImage(VkFormat fmt, uint32_t w, uint32_t h, VkImage& img, VkDeviceMemory& mem) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vkCreateImage(dev_, &ici, nullptr, &img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(dev_, img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        int mt = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) return false;
        mai.memoryTypeIndex = (uint32_t)mt;
        return vkAllocateMemory(dev_, &mai, nullptr, &mem) == VK_SUCCESS && vkBindImageMemory(dev_, img, mem, 0) == VK_SUCCESS;
    }

    bool create(int sw, int sh, int fmt) {
        nstreams_ = std::clamp<uint32_t>(reqStreams_, 1, GS_MAX_STREAMS);
        for (uint32_t k = 0; k < nstreams_; k++) {
            uint32_t w = reqW_[k], h = reqH_[k];
            if (!w || !h) { w = (uint32_t)sw; h = (uint32_t)sh; }   // 0x0 = la del escritorio
            outs_[k].w = w & ~1u;
            outs_[k].h = h & ~1u;
            outs_[k].pitch = (outs_[k].w * 4 + 255) & ~255u;
            if (!makeImage(VK_FORMAT_B8G8R8A8_UNORM, outs_[k].w, outs_[k].h, outs_[k].img, outs_[k].mem)) { destroyAll(); return false; }
        }
        srcW_ = sw; srcH_ = sh; srcFmt_ = fmt;
        srcLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!makeImage(fmt == PF_RGBX ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM, sw, sh, srcImg_, srcMem_)) { destroyAll(); return false; }

        std::vector<int> fds;
        bool ok = true;
        for (uint32_t i = 0; i < nslots_ && ok; i++) {
            Slot& s = slots_[i];
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = pool_;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            ok = vkAllocateCommandBuffers(dev_, &ai, &s.cb) == VK_SUCCESS;
            // memoria del sistema para subir la imagen
            VkBufferCreateInfo sbi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            sbi.size = (VkDeviceSize)sw * sh * 4;
            sbi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            ok = ok && vkCreateBuffer(dev_, &sbi, nullptr, &s.stage) == VK_SUCCESS;
            if (ok) {
                VkMemoryRequirements mr;
                vkGetBufferMemoryRequirements(dev_, s.stage, &mr);
                int mt = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.allocationSize = mr.size;
                mai.memoryTypeIndex = (uint32_t)std::max(mt, 0);
                ok = mt >= 0 && vkAllocateMemory(dev_, &mai, nullptr, &s.stageMem) == VK_SUCCESS &&
                     vkBindBufferMemory(dev_, s.stage, s.stageMem, 0) == VK_SUCCESS &&
                     vkMapMemory(dev_, s.stageMem, 0, VK_WHOLE_SIZE, 0, &s.stageMap) == VK_SUCCESS;
            }
            for (uint32_t k = 0; k < nstreams_ && ok; k++) {
                Out& o = outs_[k];
                VkExternalMemoryBufferCreateInfo ebi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
                ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebi};
                bci.size = (VkDeviceSize)o.pitch * o.h;
                bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                ok = vkCreateBuffer(dev_, &bci, nullptr, &s.buf[k]) == VK_SUCCESS;
                if (!ok) break;
                VkMemoryRequirements mr;
                vkGetBufferMemoryRequirements(dev_, s.buf[k], &mr);
                int mt = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
                ded.buffer = s.buf[k];
                VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, dedicatedOnly_ ? (void*)&ded : nullptr};
                exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exp};
                mai.allocationSize = mr.size;
                mai.memoryTypeIndex = (uint32_t)std::max(mt, 0);
                ok = mt >= 0 && vkAllocateMemory(dev_, &mai, nullptr, &s.mem[k]) == VK_SUCCESS &&
                     vkBindBufferMemory(dev_, s.buf[k], s.mem[k], 0) == VK_SUCCESS;
                if (!ok) break;
                o.alloc = mr.size;
                VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
                gi.memory = s.mem[k];
                gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
                int fd = -1;
                ok = getMemoryFd_(dev_, &gi, &fd) == VK_SUCCESS && fd >= 0;
                if (ok) fds.push_back(fd);
            }
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            ok = ok && vkCreateFence(dev_, &fci, nullptr, &s.fence) == VK_SUCCESS;
            s.state = SLOT_FREE;
        }
        std::string sizes;
        if (ok) {
            GsTextures t{};
            t.type = GS_TEXTURES;
            t.version = GS_PROTO_VERSION;
            t.generation = ++gen_;
            t.nslots = nslots_;
            t.nstreams = nstreams_;
            for (uint32_t k = 0; k < nstreams_; k++) {
                t.width[k] = outs_[k].w;
                t.height[k] = outs_[k].h;
                t.pitch[k] = outs_[k].pitch;
                t.alloc_size[k] = outs_[k].alloc;
                sizes += (sizes.empty() ? "" : " + ") + std::to_string(outs_[k].w) + "x" + std::to_string(outs_[k].h);
            }
            t.dedicated = dedicatedOnly_;
            t.has_uuid = 1;
            memcpy(t.device_uuid, uuid_, 16);
            t.pixfmt = 0;
            t.stereo = 0;
            ok = sendMsg(&t, sizeof t, fds.data(), (int)fds.size());
            if (!ok) LOG("no se pudieron enviar los buffers al daemon");
        }
        for (int fd : fds) close(fd);
        if (!ok) { destroyAll(); return false; }
        valid_ = true;
        LOG("emitiendo el escritorio %dx%d -> %s @ %u fps", sw, sh, sizes.c_str(), fps_.load());
        return true;
    }

    void destroyAll() {
        if (!dev_) return;
        for (uint32_t i = 0; i < GS_MAX_SLOTS; i++) {
            Slot& s = slots_[i];
            for (uint32_t k = 0; k < GS_MAX_STREAMS; k++) {
                if (s.buf[k]) vkDestroyBuffer(dev_, s.buf[k], nullptr);
                if (s.mem[k]) vkFreeMemory(dev_, s.mem[k], nullptr);
                s.buf[k] = VK_NULL_HANDLE; s.mem[k] = VK_NULL_HANDLE;
            }
            if (s.stage) vkDestroyBuffer(dev_, s.stage, nullptr);
            if (s.stageMem) vkFreeMemory(dev_, s.stageMem, nullptr);
            s.stage = VK_NULL_HANDLE; s.stageMem = VK_NULL_HANDLE; s.stageMap = nullptr;
            if (s.fence) vkDestroyFence(dev_, s.fence, nullptr);
            if (s.cb) vkFreeCommandBuffers(dev_, pool_, 1, &s.cb);
            s.fence = VK_NULL_HANDLE; s.cb = VK_NULL_HANDLE;
            s.state = SLOT_FREE;
        }
        for (auto& o : outs_) {
            if (o.img) vkDestroyImage(dev_, o.img, nullptr);
            if (o.mem) vkFreeMemory(dev_, o.mem, nullptr);
            o.img = VK_NULL_HANDLE; o.mem = VK_NULL_HANDLE;
        }
        if (srcImg_) vkDestroyImage(dev_, srcImg_, nullptr);
        if (srcMem_) vkFreeMemory(dev_, srcMem_, nullptr);
        srcImg_ = VK_NULL_HANDLE; srcMem_ = VK_NULL_HANDLE;
        valid_ = false;
    }

    bool anyInFlight() {
        for (uint32_t i = 0; i < nslots_; i++)
            if (slots_[i].state.load() == SLOT_GPU) return true;
        return false;
    }

    void record(Slot& sl, bool upload) {
        vkResetCommandBuffer(sl.cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(sl.cb, &bi);
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = sa; b.dstAccessMask = da;
            b.oldLayout = from; b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img; b.subresourceRange = rng;
            vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        if (upload) {
            barrier(srcImg_, srcLayout_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {(uint32_t)srcW_, (uint32_t)srcH_, 1};
            vkCmdCopyBufferToImage(sl.cb, sl.stage, srcImg_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            barrier(srcImg_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            srcLayout_ = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        for (uint32_t k = 0; k < nstreams_; k++) {
            Out& o = outs_[k];
            barrier(o.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
            // conservar la proporción (bandas negras si hace falta)
            double sc = std::min((double)o.w / srcW_, (double)o.h / srcH_);
            int32_t dw = (int32_t)(srcW_ * sc + 0.5), dh = (int32_t)(srcH_ * sc + 0.5);
            int32_t x0 = ((int32_t)o.w - dw) / 2, y0 = ((int32_t)o.h - dh) / 2;
            if (dw != (int32_t)o.w || dh != (int32_t)o.h) {
                VkClearColorValue black{};
                black.float32[3] = 1.f;
                vkCmdClearColorImage(sl.cb, o.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            }
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {srcW_, srcH_, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[0] = {x0, y0, 0};
            blit.dstOffsets[1] = {x0 + dw, y0 + dh, 1};
            vkCmdBlitImage(sl.cb, srcImg_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_LINEAR);
            barrier(o.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy region{};
            region.bufferRowLength = o.pitch / 4;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {o.w, o.h, 1};
            vkCmdCopyImageToBuffer(sl.cb, o.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl.buf[k], 1, &region);
        }
        vkEndCommandBuffer(sl.cb);
    }

    // Envía una imagen cada 1/fps aunque el escritorio no cambie (KWin sólo manda
    // imágenes cuando algo se mueve; las plataformas quieren un ritmo constante).
    void pumpLoop() {
        uint64_t next = 0, lastSeq = 0;
        bool wasActive = false;
        while (!g_quit) {
            const bool want = wantCapture_.load();
            if (want != wasActive) {
                src_->setActive(want);
                wasActive = want;
                next = 0;
            }
            if (!want || session_ != resSession_) {
                if (valid_ && !anyInFlight()) destroyAll();
                if (!want) { usleep(20000); continue; }
                if (valid_) { usleep(2000); continue; }
                resSession_ = session_;
            }
            const uint64_t iv = 1000000000ull / std::max(1u, fps_.load());
            uint64_t now = nowNs();
            if (next && now < next) {
                const uint64_t w = next - now;
                usleep((useconds_t)std::min<uint64_t>(w / 1000, 20000));
                continue;
            }
            next = next ? std::max(next + iv, now) : now + iv;

            int fw, fh, ff;
            uint64_t seq;
            {
                std::lock_guard<std::mutex> l(fs_->m);
                fw = fs_->w; fh = fs_->h; ff = fs_->fmt; seq = fs_->seq;
            }
            if (!seq || fw < 16 || fh < 16) continue;   // aún no ha llegado ninguna imagen
            if (valid_ && (fw != srcW_ || fh != srcH_ || ff != srcFmt_)) {   // cambio de resolución de la pantalla
                if (anyInFlight()) continue;
                destroyAll();
            }
            if (!valid_) {
                if (!create(fw, fh, ff)) { LOG("no se pudo preparar la captura"); wantCapture_ = false; continue; }
                lastSeq = 0;
            }
            int s = -1;
            for (uint32_t i = 0; i < nslots_; i++)
                if (slots_[i].state.load() == SLOT_FREE) { s = i; break; }
            if (s < 0) continue;   // el daemon va lento: se salta esta
            Slot& sl = slots_[s];
            const bool upload = seq != lastSeq;
            if (upload) {
                std::lock_guard<std::mutex> l(fs_->m);
                if (fs_->w != srcW_ || fs_->h != srcH_) continue;
                memcpy(sl.stageMap, fs_->px.data(), (size_t)srcW_ * srcH_ * 4);
                lastSeq = fs_->seq;
            }
            record(sl, upload);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &sl.cb;
            vkResetFences(dev_, 1, &sl.fence);
            if (vkQueueSubmit(queue_, 1, &si, sl.fence) != VK_SUCCESS) { LOG("vkQueueSubmit falló"); g_quit = true; break; }
            sl.ts = now;
            sl.state = SLOT_GPU;
            {
                std::lock_guard<std::mutex> l(fq_);
                fqueue_.push_back((uint32_t)s);
            }
            fcv_.notify_one();
        }
        if (dev_) vkDeviceWaitIdle(dev_);
    }

    void fenceLoop() {
        while (true) {
            uint32_t s;
            {
                std::unique_lock<std::mutex> l(fq_);
                fcv_.wait(l, [&] { return quit_ || !fqueue_.empty(); });
                if (fqueue_.empty()) return;
                s = fqueue_.front();
                fqueue_.pop_front();
            }
            Slot& sl = slots_[s];
            VkResult r;
            do r = vkWaitForFences(dev_, 1, &sl.fence, VK_TRUE, 500000000ull);
            while (r == VK_TIMEOUT && !quit_);
            bool sent = false;
            if (r == VK_SUCCESS && wantCapture_ && !quit_) {
                GsFrame f{GS_FRAME, gen_.load(), s, 0, sl.ts};
                sl.state = SLOT_DAEMON;
                sent = sendMsg(&f, sizeof f);
            }
            if (!sent) sl.state = SLOT_FREE;
        }
    }

    // ---- comunicación con el daemon (igual que la capa) ----
    bool sendMsg(const void* data, size_t len, const int* fds = nullptr, int nfds = 0) {
        std::lock_guard<std::mutex> l(sockMtx_);
        if (sock_ < 0) return false;
        iovec iov{const_cast<void*>(data), len};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        char cbuf[CMSG_SPACE(sizeof(int) * GS_MAX_SLOTS * GS_MAX_STREAMS)];
        if (nfds > 0) {
            memset(cbuf, 0, sizeof cbuf);
            mh.msg_control = cbuf;
            mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
            cmsghdr* c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
            memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
        }
        return sendmsg(sock_, &mh, MSG_NOSIGNAL) == (ssize_t)len;
    }

    bool tryConnect() {
        int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (s < 0) return false;
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        size_t n = strlen(GS_SOCKET_NAME);
        memcpy(a.sun_path + 1, GS_SOCKET_NAME, n);
        if (connect(s, (sockaddr*)&a, (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + n)) != 0) {
            close(s);
            return false;
        }
        {
            std::lock_guard<std::mutex> l(sockMtx_);
            sock_ = s;
        }
        GsHello h{};
        h.type = GS_HELLO;
        h.version = GS_PROTO_VERSION;
        h.pid = getpid();
        h.role = GS_ROLE_DESKTOP;
        snprintf(h.exe, sizeof h.exe, "%s", name_.c_str());
        sendMsg(&h, sizeof h);
        LOG("conectado con gamestreamd");
        return true;
    }

    void disconnect() {
        {
            std::lock_guard<std::mutex> l(sockMtx_);
            if (sock_ >= 0) close(sock_);
            sock_ = -1;
        }
        wantCapture_ = false;
        for (uint32_t i = 0; i < GS_MAX_SLOTS; i++) {
            int e = SLOT_DAEMON;
            slots_[i].state.compare_exchange_strong(e, SLOT_FREE);
        }
        LOG("desconectado de gamestreamd");
    }

    void handle(const char* buf, ssize_t n) {
        if (n < 4) return;
        uint32_t type;
        memcpy(&type, buf, 4);
        switch (type) {
        case GS_START:
            if (n >= (ssize_t)sizeof(GsStart)) {
                GsStart s;
                memcpy(&s, buf, sizeof s);
                if (s.version != GS_PROTO_VERSION) { LOG("versión de gamestreamd distinta: reinstala gamestream"); break; }
                reqStreams_ = std::clamp<uint32_t>(s.nstreams, 1, GS_MAX_STREAMS);
                for (uint32_t k = 0; k < GS_MAX_STREAMS; k++) { reqW_[k] = s.width[k]; reqH_[k] = s.height[k]; }
                fps_ = s.fps ? s.fps : 60;
                session_++;
                wantCapture_ = true;
                started_ = true;
                LOG("en directo");
            }
            break;
        case GS_STOP:
            wantCapture_ = false;
            LOG("emisión detenida");
            break;
        case GS_RELEASE:
            if (n >= (ssize_t)sizeof(GsRelease)) {
                GsRelease r;
                memcpy(&r, buf, sizeof r);
                if (r.generation == gen_.load() && r.slot < nslots_) {
                    int e = SLOT_DAEMON;
                    slots_[r.slot].state.compare_exchange_strong(e, SLOT_FREE);
                }
            }
            break;
        }
    }

    void ioLoop() {
        Hotkey hk, hkFilter;
        // tecla propia (por defecto Ctrl+Shift+F11) para no chocar con la de los juegos con capa
        if (hk.init("GAMESTREAM_DESKTOP_HOTKEY", "desktop_hotkey", "Ctrl+Shift+F11"))
            LOG("tecla para empezar/parar la emisión del escritorio: %s", hk.spec().c_str());
        else LOG("sin tecla (no hay X11/XWayland): usa 'gamestream-desktop' otra vez para parar");
        bool hkFilterOk = hkFilter.init("GAMESTREAM_FILTER_HOTKEY", "filter_hotkey", "Ctrl+Shift+F10");
        uint64_t lastTry = 0;
        bool warned = false, sentStart = false;
        while (!quit_ && !g_quit) {
            int s;
            {
                std::lock_guard<std::mutex> l(sockMtx_);
                s = sock_;
            }
            if (s < 0) {
                uint64_t now = nowNs();
                if (now - lastTry > 2000000000ull) {
                    lastTry = now;
                    if (tryConnect()) {
                        warned = false;
                        if (autoStart_ && !sentStart) {   // al arrancar: empezar a emitir el escritorio
                            // (START y no TOGGLE: si ya se está emitiendo un juego, no lo para)
                            GsCtl t{GS_CTL, GS_CTL_START};
                            sendMsg(&t, sizeof t);
                            sentStart = true;
                        }
                    } else if (!warned) {
                        LOG("gamestreamd no está en marcha (systemctl --user start gamestreamd): reintentando...");
                        warned = true;
                    }
                }
                usleep(40000);
                continue;
            }
            pollfd p{s, POLLIN, 0};
            int r = ::poll(&p, 1, 40);
            if (r > 0) {
                if (p.revents & POLLIN) {
                    char buf[GS_MAX_MSG];
                    ssize_t n = recv(s, buf, sizeof buf, 0);
                    if (n <= 0) { disconnect(); continue; }
                    handle(buf, n);
                } else if (p.revents & (POLLHUP | POLLERR)) {
                    disconnect();
                    continue;
                }
            }
            if (hk.poll()) {
                GsSimple t{GS_TOGGLE};
                sendMsg(&t, sizeof t);
            }
            if (hkFilterOk && hkFilter.poll()) {
                GsSimple t{GS_FILTER_NEXT};
                sendMsg(&t, sizeof t);
            }
        }
        std::lock_guard<std::mutex> l(sockMtx_);
        if (sock_ >= 0) close(sock_);   // el daemon para la emisión al desconectarnos
        sock_ = -1;
    }

    Source* src_;
    FrameStore* fs_;
    std::string name_;
    bool autoStart_;

    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps_{};
    uint32_t family_ = 0;
    uint8_t uuid_[16] = {};
    bool dedicatedOnly_ = false;
    PFN_vkGetMemoryFdKHR getMemoryFd_ = nullptr;

    std::thread ioThr_, fenceThr_;
    std::atomic<bool> quit_{false};
    std::mutex sockMtx_;
    int sock_ = -1;

    std::atomic<bool> wantCapture_{false}, started_{false};
    std::atomic<uint32_t> reqW_[GS_MAX_STREAMS]{}, reqH_[GS_MAX_STREAMS]{}, reqStreams_{1}, fps_{60};
    std::atomic<uint32_t> session_{0};
    uint32_t resSession_ = 0;

    bool valid_ = false;
    uint32_t nslots_ = 4, nstreams_ = 1;
    Out outs_[GS_MAX_STREAMS];
    Slot slots_[GS_MAX_SLOTS];
    std::atomic<uint32_t> gen_{0};
    VkImage srcImg_ = VK_NULL_HANDLE;
    VkDeviceMemory srcMem_ = VK_NULL_HANDLE;
    VkImageLayout srcLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    int srcW_ = 0, srcH_ = 0, srcFmt_ = PF_BGRX;

    std::mutex fq_;
    std::condition_variable fcv_;
    std::deque<uint32_t> fqueue_;
};

// ---------------------------------------------------------------------------
// Una sola instancia: lanzarlo otra vez la para (útil como icono del menú)
// ---------------------------------------------------------------------------
static std::string pidPath() {
    const char* r = getenv("XDG_RUNTIME_DIR");
    return std::string(r && *r ? r : "/tmp") + "/gamestream-desktop.pid";
}
static pid_t runningPid() {
    FILE* f = fopen(pidPath().c_str(), "r");
    if (!f) return 0;
    int pid = 0;
    if (fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    if (pid <= 0 || kill(pid, 0) != 0) return 0;
    char p[64], comm[64] = {0};
    snprintf(p, sizeof p, "/proc/%d/comm", pid);
    if (FILE* c = fopen(p, "r")) {
        if (!fgets(comm, sizeof comm, c)) comm[0] = 0;
        fclose(c);
    }
    return strncmp(comm, "gamestream-desk", 15) == 0 ? pid : 0;
}

static void usage() {
    printf("gamestream-desktop: emite el escritorio entero (para juegos con antitrampas)\n\n"
           "  gamestream-desktop                 empieza a emitir; otra vez: para y termina\n"
           "  gamestream-desktop --stop          para la emisión del escritorio\n"
           "  gamestream-desktop --name NOMBRE   nombre para los títulos ({juego}), p. ej. Fortnite\n"
           "  gamestream-desktop --wait          conectar sin empezar (empieza con la tecla)\n"
           "  gamestream-desktop --choose        volver a elegir la pantalla (Wayland)\n"
           "  gamestream-desktop --source x11|portal\n\n"
           "Tecla: desktop_hotkey (Ctrl+Shift+F11) empieza/para; filter_hotkey cambia el filtro de la cámara.\n");
}

int main(int argc, char** argv) {
    XInitThreads();
    auto cfg = gs::loadConfig(gs::configPath());
    std::string name = "Escritorio", source = cfg.count("desktop_source") ? cfg["desktop_source"] : "auto";
    bool autoStart = true, forget = false, stop = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--name" && i + 1 < argc) name = argv[++i];
        else if (a == "--source" && i + 1 < argc) source = argv[++i];
        else if (a == "--wait") autoStart = false;
        else if (a == "--choose") forget = true;
        else if (a == "--stop" || a == "stop") stop = true;
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else { usage(); return 2; }
    }

    if (pid_t p = runningPid()) {
        kill(p, SIGTERM);
        printf("gamestream-desktop: emisión del escritorio detenida\n");
        return 0;
    }
    if (stop) { printf("gamestream-desktop no estaba en marcha\n"); return 0; }

    signal(SIGTERM, [](int) { g_quit = true; });
    signal(SIGINT, [](int) { g_quit = true; });
    signal(SIGHUP, [](int) { g_quit = true; });
    signal(SIGPIPE, SIG_IGN);
    if (FILE* f = fopen(pidPath().c_str(), "w")) { fprintf(f, "%d\n", getpid()); fclose(f); }

    const char* st = getenv("XDG_SESSION_TYPE");
    const bool wayland = getenv("WAYLAND_DISPLAY") || (st && !strcmp(st, "wayland"));
    if (source == "auto") source = wayland ? "portal" : "x11";

    FrameStore fs;
    std::unique_ptr<Source> src;
    if (source == "x11") src.reset(new X11Source);
    else src.reset(new PortalSource(forget));
    LOG("captura: %s", src->name());

    int rc = 1;
    {
        Desktop d(src.get(), &fs, name, autoStart);
        if (!d.initVulkan()) LOG("no se pudo iniciar Vulkan");
        else if (!src->start(&fs)) LOG("no se pudo capturar la pantalla");
        else {
            src->setActive(false);
            d.run();
            rc = 0;
        }
    }
    src.reset();
    if (runningPid() == getpid() || runningPid() == 0) unlink(pidPath().c_str());
    LOG("terminado");
    return rc;
}
