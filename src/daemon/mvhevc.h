// gamestream - codificador MV-HEVC (vídeo 3D de dos vistas, el formato del "vídeo
// espacial" de Apple que también admite YouTube) con NVENC.
//
// Va en su propio .cpp (mvhevc.cpp) porque necesita la API 13.1 de NVENC
// (third_party/nvenc13) y el resto del daemon usa la 12.0 para funcionar con
// drivers antiguos: las dos cabeceras no pueden estar en el mismo archivo.
//
// Recibe el fotograma lado a lado completo de la capa 3D Vision (cada ojo a su
// resolución), le pone las superposiciones (cámara en los dos ojos) y codifica
// el ojo izquierdo como vista 0 (la capa base, la que ve un reproductor normal)
// y el derecho como vista 1.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Funciones de CUDA del daemon (contexto ya activo cuando se llaman; el
// codificador hace push/pop por su cuenta)
struct MvHevcCuda {
    void* ctx = nullptr;   // CUcontext
    std::function<void()> push, pop;
    std::function<bool(uint64_t* ptr, size_t* pitch, size_t widthBytes, size_t height)> alloc;
    std::function<void(uint64_t ptr)> free;
    // copia 2D asíncrona en el stream por defecto
    std::function<void(uint64_t dst, size_t dstPitch, uint64_t src, size_t srcPitch, size_t widthBytes, size_t height)> copy;
    std::function<void(const char*)> log;
};

class MvHevcEnc {
public:
    MvHevcEnc();
    ~MvHevcEnc();
    // eyeW x h: tamaño de cada ojo (el fotograma lado a lado mide 2*eyeW x h)
    bool open(const MvHevcCuda& cu, int eyeW, int h, uint32_t fps, int bitrateKbps, int keyintSec,
              const std::string& preset);
    // Copia el fotograma lado a lado (BGRA en VRAM) y le aplica overlay(frame, pitch, w, h)
    // con el tamaño completo (2*eyeW x h). Asíncrono: quien llama sincroniza.
    void upload(uint64_t sbs, size_t pitch, const std::function<void(uint64_t, size_t, int, int)>& overlay);
    // Codifica las dos vistas; out = la unidad de acceso completa (Annex B, capa 0 y luego capa 1).
    bool encode(int64_t ptsUs, std::vector<uint8_t>& out, bool& key);
    void close();
    const std::string& error() const { return err_; }

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
    std::string err_;
};
