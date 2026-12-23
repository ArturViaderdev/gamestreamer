// Recorte de la persona de la webcam (camera_background = remove) y filtros
// de cara (camera_filter: piel verde, ojos grandes, alien, Doom).
//
// Las redes neuronales (Robust Video Matting y el detector de caras YuNet)
// corren en un proceso aparte, gamestream-matting, que vive en el venv de
// Python de gamestream: gamestreamd le pasa cada fotograma RGB por un pipe y
// recibe la máscara alfa (0-255 por píxel) y/o la imagen con el filtro. Si el
// proceso falla o tarda demasiado, la cámara vuelve a salir como siempre y
// el directo sigue.
//
// Se incluye desde camera.h (necesita LOG).
#pragma once
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <thread>
#include <vector>

class Matting {
public:
    ~Matting() { stop(); }

    bool start(const std::string& model, int w, int h, const std::string& faceModel = "") {
        stop();
        int in[2], out[2], err[2];
        if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) return false;
        // todo preparado antes del fork (el daemon tiene más hilos)
        const std::string ws = std::to_string(w), hs = std::to_string(h);
        const char* prog = getenv("GS_MATTING_BIN") ? getenv("GS_MATTING_BIN") : "gamestream-matting";
        char* const argv[] = {(char*)prog, (char*)model.c_str(), (char*)ws.c_str(), (char*)hs.c_str(),
                              (char*)faceModel.c_str(), nullptr};
        static const char kErr[] = "no se puede ejecutar gamestream-matting (¿está instalado?)\n";
        pid_ = fork();
        if (pid_ < 0) return false;
        if (pid_ == 0) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            dup2(err[1], 2);
            // prioridad mínima (nice 19): la red sólo usa la CPU que el juego deja libre; los
            // juegos que van justos de CPU (MotorStorm, RPCS3) perdían fotogramas al emitir
            if (setpriority(PRIO_PROCESS, 0, 19) != 0) {}
            execvp(prog, argv);
            if (write(2, kErr, sizeof kErr - 1) < 0) {}
            _exit(127);
        }
        ::close(in[0]);
        ::close(out[1]);
        ::close(err[1]);
        toChild_ = in[1];
        fromChild_ = out[0];
        errFd_ = err[0];
        w_ = w;
        h_ = h;
        // lo que el proceso escribe en stderr va al log de gamestreamd
        errThr_ = std::thread([fd = errFd_] {
            std::string line;
            char c;
            while (read(fd, &c, 1) == 1) {
                if (c == '\n') {
                    LOG("cámara: %s", line.c_str());
                    line.clear();
                } else if (line.size() < 500) {
                    line += c;
                }
            }
        });
        return true;
    }

    void stop() {
        if (toChild_ >= 0) ::close(toChild_);
        toChild_ = -1;
        if (pid_ > 0) {
            for (int i = 0; i < 20 && waitpid(pid_, nullptr, WNOHANG) == 0; i++) usleep(50000);
            if (waitpid(pid_, nullptr, WNOHANG) == 0) {
                kill(pid_, SIGKILL);
                waitpid(pid_, nullptr, 0);
            }
        }
        pid_ = -1;
        if (fromChild_ >= 0) ::close(fromChild_);
        fromChild_ = -1;
        if (errThr_.joinable()) errThr_.join();
        if (errFd_ >= 0) ::close(errFd_);
        errFd_ = -1;
    }

    bool running() const { return pid_ > 0; }

    // filter: 0 ninguno, 1 piel verde, 2 ojos grandes, 3 alien, 4 Doom.
    // wantAlpha: se quiere el recorte. rgb: w*h*3 bytes (entrada).
    // Devuelve el estado (bit 0: alpha válido, w*h bytes; bit 1: rgbOut con el
    // filtro, w*h*3 bytes) o -1 si el proceso ha muerto o no contesta. Al
    // cargar un modelo nuevo (el primer fotograma, o al cambiar de filtro) se
    // le da más margen.
    int run(int filter, bool wantAlpha, const uint8_t* rgb, uint8_t* alpha, uint8_t* rgbOut) {
        if (pid_ <= 0) return -1;
        const size_t n = (size_t)w_ * h_ * 3, m = (size_t)w_ * h_;
        const uint8_t hdr[2] = {(uint8_t)filter, (uint8_t)(wantAlpha ? 1 : 0)};
        if (!writeAll(hdr, 2) || !writeAll(rgb, n)) return -1;
        const bool slow = first_ || filter != lastFilter_ || wantAlpha != lastAlpha_;
        const int timeoutMs = slow ? 30000 : 2000;
        first_ = false;
        lastFilter_ = filter;
        lastAlpha_ = wantAlpha;
        uint8_t st = 0;
        if (!readAll(&st, 1, timeoutMs)) return -1;
        if ((st & 1) && !readAll(alpha, m, 2000)) return -1;
        if ((st & 2) && !readAll(rgbOut, n, 2000)) return -1;
        return st;
    }

private:
    bool writeAll(const uint8_t* p, size_t n) {
        while (n) {
            ssize_t r = write(toChild_, p, n);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            p += r;
            n -= (size_t)r;
        }
        return true;
    }
    bool readAll(uint8_t* p, size_t n, int timeoutMs) {
        while (n) {
            pollfd pf{fromChild_, POLLIN, 0};
            int r = poll(&pf, 1, timeoutMs);
            if (r <= 0) return false;
            ssize_t k = read(fromChild_, p, n);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) return false;
            p += k;
            n -= (size_t)k;
        }
        return true;
    }

    pid_t pid_ = -1;
    int toChild_ = -1, fromChild_ = -1, errFd_ = -1;
    int w_ = 0, h_ = 0;
    bool first_ = true;
    int lastFilter_ = 0;
    bool lastAlpha_ = false;
    std::thread errThr_;
};

// Escala la máscara (mw x mh) a ow x oh (bilineal) y la pone en el canal alfa
// de una imagen BGRA.
inline void applyMatte(const uint8_t* matte, int mw, int mh, uint8_t* bgra, int ow, int oh) {
    for (int y = 0; y < oh; y++) {
        const float sy = std::max(0.f, (y + 0.5f) * mh / oh - 0.5f);
        const int y0 = std::min((int)sy, mh - 1), y1 = std::min(y0 + 1, mh - 1);
        const float fy = sy - y0;
        uint8_t* row = bgra + (size_t)y * ow * 4;
        for (int x = 0; x < ow; x++) {
            const float sx = std::max(0.f, (x + 0.5f) * mw / ow - 0.5f);
            const int x0 = std::min((int)sx, mw - 1), x1 = std::min(x0 + 1, mw - 1);
            const float fx = sx - x0;
            const float a = matte[y0 * mw + x0] * (1 - fx) * (1 - fy) + matte[y0 * mw + x1] * fx * (1 - fy) +
                            matte[y1 * mw + x0] * (1 - fx) * fy + matte[y1 * mw + x1] * fx * fy;
            row[x * 4 + 3] = (uint8_t)(a + 0.5f);
        }
    }
}

// RGB (sw x sh) -> BGRA (ow x oh), bilineal, con borde blanco opcional
inline void rgbToBgraScaled(const uint8_t* rgb, int sw, int sh, uint8_t* out, int ow, int oh, int border) {
    for (int y = 0; y < oh; y++) {
        const float fy = std::max(0.f, (y + 0.5f) * sh / oh - 0.5f);
        const int y0 = std::min((int)fy, sh - 1), y1 = std::min(y0 + 1, sh - 1);
        const float wy = fy - y0;
        uint8_t* row = out + (size_t)y * ow * 4;
        for (int x = 0; x < ow; x++) {
            uint8_t* px = row + x * 4;
            if (border > 0 && (x < border || y < border || x >= ow - border || y >= oh - border)) {
                px[0] = px[1] = px[2] = px[3] = 255;
                continue;
            }
            const float fx = std::max(0.f, (x + 0.5f) * sw / ow - 0.5f);
            const int x0 = std::min((int)fx, sw - 1), x1 = std::min(x0 + 1, sw - 1);
            const float wx = fx - x0;
            const uint8_t* a = rgb + ((size_t)y0 * sw + x0) * 3;
            const uint8_t* b = rgb + ((size_t)y0 * sw + x1) * 3;
            const uint8_t* c = rgb + ((size_t)y1 * sw + x0) * 3;
            const uint8_t* d = rgb + ((size_t)y1 * sw + x1) * 3;
            for (int k = 0; k < 3; k++) {
                const float v = (a[k] * (1 - wx) + b[k] * wx) * (1 - wy) + (c[k] * (1 - wx) + d[k] * wx) * wy;
                px[2 - k] = (uint8_t)(v + 0.5f);   // RGB -> BGR
            }
            px[3] = 255;
        }
    }
}

// dst (BGRA, del juego) = src (BGRA con alfa) encima de dst
inline void blendOver(uint8_t* dst, size_t dstPitch, const uint8_t* src, int w, int h) {
    for (int y = 0; y < h; y++) {
        uint8_t* d = dst + (size_t)y * dstPitch;
        const uint8_t* s = src + (size_t)y * w * 4;
        for (int x = 0; x < w; x++, d += 4, s += 4) {
            const uint32_t a = s[3];
            if (a == 0) continue;
            if (a == 255) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                continue;
            }
            for (int c = 0; c < 3; c++) d[c] = (uint8_t)((s[c] * a + d[c] * (255 - a) + 127) / 255);
        }
    }
}
