// Túnel TLS local para RTMPS cuando el FFmpeg del sistema no trae TLS
// ("Protocol not found" con rtmps://, p. ej. Facebook o Kick).
//
//   FFmpeg --rtmp://127.0.0.1:PUERTO--> TlsProxy --TLS (OpenSSL)--> servidor:443
//
// OpenSSL se carga con dlopen (libssl.so.3 / 1.1): no hace falta compilar
// nada más. Se verifica el certificado del servidor y su nombre (SNI incluido).
// Se incluye desde gamestreamd.cpp después de definir LOG.
#pragma once
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

class TlsProxy {
public:
    ~TlsProxy() { stop(); }

    // Escucha en 127.0.0.1 (puerto libre) y, al recibir la conexión de FFmpeg,
    // abre TLS hacia host:port. Devuelve el puerto local o 0 si falla.
    int start(const std::string& host, int port, std::string& err) {
        if (!loadSsl(err)) return 0;
        host_ = host;
        port_ = port;
        lfd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        socklen_t al = sizeof a;
        if (lfd_ < 0 || bind(lfd_, (sockaddr*)&a, sizeof a) != 0 || listen(lfd_, 1) != 0 ||
            getsockname(lfd_, (sockaddr*)&a, &al) != 0) {
            err = std::string("no se pudo abrir el puerto local: ") + strerror(errno);
            return 0;
        }
        thr_ = std::thread(&TlsProxy::run, this);
        return ntohs(a.sin_port);
    }

    void stop() {
        quit_ = true;
        if (thr_.joinable()) thr_.join();
        if (lfd_ >= 0) ::close(lfd_);
        lfd_ = -1;
    }

private:
    // --- OpenSSL por dlopen (sólo lo necesario) ---
    struct Ssl {
        void* lib = nullptr;
        int (*init)(uint64_t, const void*) = nullptr;
        const void* (*client_method)() = nullptr;
        void* (*ctx_new)(const void*) = nullptr;
        void (*ctx_free)(void*) = nullptr;
        int (*ctx_default_paths)(void*) = nullptr;
        int (*ctx_load_locations)(void*, const char*, const char*) = nullptr;
        void (*ctx_set_verify)(void*, int, void*) = nullptr;
        void* (*ssl_new)(void*) = nullptr;
        void (*ssl_free)(void*) = nullptr;
        int (*set_fd)(void*, int) = nullptr;
        long (*ctrl)(void*, int, long, void*) = nullptr;
        int (*set1_host)(void*, const char*) = nullptr;
        int (*connect)(void*) = nullptr;
        int (*read)(void*, void*, int) = nullptr;
        int (*write)(void*, const void*, int) = nullptr;
        int (*pending)(const void*) = nullptr;
        int (*get_error)(const void*, int) = nullptr;
        int (*shutdown)(void*) = nullptr;
        long (*verify_result)(const void*) = nullptr;
    };
    static Ssl& ssl() { static Ssl s; return s; }

    static bool loadSsl(std::string& err) {
        Ssl& s = ssl();
        if (s.lib) return true;
        for (const char* n : {"libssl.so.3", "libssl.so.1.1", "libssl.so"})
            if ((s.lib = dlopen(n, RTLD_NOW | RTLD_GLOBAL))) break;
        if (!s.lib) { err = "no se encuentra libssl (paquete libssl3)"; return false; }
        bool ok = true;
        auto sym = [&](auto& fn, const char* name) {
            fn = (std::remove_reference_t<decltype(fn)>)dlsym(s.lib, name);
            if (!fn) { err = std::string("libssl sin ") + name; ok = false; }
        };
        sym(s.init, "OPENSSL_init_ssl");
        sym(s.client_method, "TLS_client_method");
        sym(s.ctx_new, "SSL_CTX_new");
        sym(s.ctx_free, "SSL_CTX_free");
        sym(s.ctx_default_paths, "SSL_CTX_set_default_verify_paths");
        sym(s.ctx_load_locations, "SSL_CTX_load_verify_locations");
        sym(s.ctx_set_verify, "SSL_CTX_set_verify");
        sym(s.ssl_new, "SSL_new");
        sym(s.ssl_free, "SSL_free");
        sym(s.set_fd, "SSL_set_fd");
        sym(s.ctrl, "SSL_ctrl");
        sym(s.set1_host, "SSL_set1_host");
        sym(s.connect, "SSL_connect");
        sym(s.read, "SSL_read");
        sym(s.write, "SSL_write");
        sym(s.pending, "SSL_pending");
        sym(s.get_error, "SSL_get_error");
        sym(s.shutdown, "SSL_shutdown");
        sym(s.verify_result, "SSL_get_verify_result");
        if (!ok) { dlclose(s.lib); s.lib = nullptr; return false; }
        s.init(0, nullptr);
        return true;
    }

    static int tcpConnect(const std::string& host, int port) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return -1;
        int fd = -1;
        for (addrinfo* p = res; p; p = p->ai_next) {
            fd = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
            if (fd < 0) continue;
            if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
            ::close(fd);
            fd = -1;
        }
        freeaddrinfo(res);
        if (fd >= 0) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        }
        return fd;
    }

    static bool writeAll(int fd, const uint8_t* p, size_t n) {
        while (n) {
            ssize_t w = ::write(fd, p, n);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            p += w;
            n -= (size_t)w;
        }
        return true;
    }

    void run() {
        // 1) esperar a FFmpeg
        int cfd = -1;
        while (!quit_ && cfd < 0) {
            pollfd p{lfd_, POLLIN, 0};
            if (poll(&p, 1, 200) > 0) cfd = accept4(lfd_, nullptr, nullptr, SOCK_CLOEXEC);
        }
        if (cfd < 0) return;
        // 2) TLS hacia el servidor real, verificando certificado y nombre
        Ssl& S = ssl();
        void* ctx = S.ctx_new(S.client_method());
        if (const char* ca = getenv("GS_TLS_CAFILE")) S.ctx_load_locations(ctx, ca, nullptr);   // pruebas
        else S.ctx_default_paths(ctx);
        S.ctx_set_verify(ctx, 1 /* SSL_VERIFY_PEER */, nullptr);
        void* s = S.ssl_new(ctx);
        int sfd = tcpConnect(host_, port_);
        bool ok = sfd >= 0;
        if (!ok) LOG("túnel TLS: no se pudo conectar con %s:%d", host_.c_str(), port_);
        if (ok) {
            S.set_fd(s, sfd);
            S.ctrl(s, 55 /* SSL_CTRL_SET_TLSEXT_HOSTNAME */, 0 /* host_name */, (void*)host_.c_str());   // SNI
            S.set1_host(s, host_.c_str());   // el certificado tiene que ser de ese host
            if (S.connect(s) != 1) {
                LOG("túnel TLS: falló la conexión segura con %s (certificado %ld)", host_.c_str(), S.verify_result(s));
                ok = false;
            }
        }
        // 3) bombear datos en los dos sentidos (socket del servidor no bloqueante)
        const char* why = "parada";
        if (ok) {
            fcntl(sfd, F_SETFL, fcntl(sfd, F_GETFL) | O_NONBLOCK);
            LOG("túnel TLS: conexión segura con %s establecida", host_.c_str());
            std::vector<uint8_t> up;   // de FFmpeg hacia el servidor, pendiente de enviar
            uint8_t buf[65536];
            bool wantWrite = false;
            while (!quit_) {
                pollfd p[2] = {{cfd, (short)(up.empty() ? POLLIN : 0), 0},
                               {sfd, (short)(POLLIN | (wantWrite ? POLLOUT : 0)), 0}};
                int r = S.pending(s) > 0 ? 1 : poll(p, 2, 200);
                if (r < 0 && errno != EINTR) break;
                if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                    ssize_t n = ::read(cfd, buf, sizeof buf);
                    if (n <= 0) { why = "fin de la emisión"; break; }
                    up.assign(buf, buf + n);
                }
                if (!up.empty()) {
                    int w = S.write(s, up.data(), (int)up.size());
                    if (w > 0) { sent_ += (uint64_t)w; up.clear(); wantWrite = false; }
                    else {
                        int e = S.get_error(s, w);
                        if (e == 3 /* WANT_WRITE */) wantWrite = true;
                        else if (e != 2 /* WANT_READ */) { why = "error enviando al servidor"; break; }
                    }
                }
                if (S.pending(s) > 0 || (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                    bool closed = false;
                    for (;;) {
                        int n = S.read(s, buf, sizeof buf);
                        if (n > 0) {
                            recv_ += (uint64_t)n;
                            if (!writeAll(cfd, buf, (size_t)n)) { closed = true; break; }
                            continue;
                        }
                        int e = S.get_error(s, n);
                        if (e != 2 /* WANT_READ */ && e != 3 /* WANT_WRITE */) { closed = true; why = "el servidor cerró la conexión"; }
                        break;
                    }
                    if (closed) break;
                }
            }
            S.shutdown(s);
            LOG("túnel TLS con %s cerrado (%s): enviados %.0f KB, recibidos %.1f KB", host_.c_str(), why,
                sent_ / 1e3, recv_ / 1e3);
        }
        S.ssl_free(s);
        S.ctx_free(ctx);
        if (sfd >= 0) ::close(sfd);
        ::close(cfd);
    }

    std::string host_;
    int port_ = 443;
    int lfd_ = -1;
    std::thread thr_;
    std::atomic<bool> quit_{false};
    uint64_t sent_ = 0, recv_ = 0;
};
