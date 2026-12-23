// gamestream - protocolo entre la capa Vulkan (dentro del juego) y el daemon.
// Socket UNIX abstracto, SOCK_SEQPACKET (cada mensaje llega entero), los
// descriptores de memoria GPU viajan con SCM_RIGHTS.
// OJO: la capa 3D Vision (3dvisionlinux/src/gamestream_protocol.h) y la capa VR
// (3dvrlinux/src/gamestream_protocol.h) usan una copia de este archivo: si cambias el
// protocolo, cópialo allí y recompila esos proyectos (./build.sh). Ver CLAUDE.md.
#pragma once
#include <stdint.h>

#define GS_SOCKET_NAME   "gamestream-capture-v1"   // namespace abstracto (\0 delante)
#define GS_PROTO_VERSION 2
#define GS_MAX_SLOTS     6
#define GS_MAX_STREAMS   3   // resoluciones de salida distintas a la vez (p. ej. 4K YouTube + 1080p Twitch)

enum GsMsgType : uint32_t {
    GS_HELLO = 1,     // capa/ctl -> daemon
    GS_TEXTURES,      // capa -> daemon (+ nslots fds)
    GS_FRAME,         // capa -> daemon: el slot N tiene un frame listo
    GS_TOGGLE,        // capa -> daemon: han pulsado el hotkey
    GS_START,         // daemon -> capa: empieza a capturar
    GS_STOP,          // daemon -> capa: deja de capturar y libera recursos
    GS_RELEASE,       // daemon -> capa: ya he copiado el slot N, puedes reutilizarlo
    GS_CTL,           // ctl -> daemon: orden de línea de comandos
    GS_CTL_REPLY,     // daemon -> ctl
    GS_FILTER_NEXT,   // capa -> daemon: han pulsado la tecla de cambiar el filtro de la cámara
};

// GS_ROLE_DESKTOP: gamestream-desktop (captura del escritorio entero, para juegos con
// antitrampas en los que no se carga la capa). Para el daemon es como un juego más.
enum GsRole : uint32_t { GS_ROLE_GAME = 0, GS_ROLE_CTL = 1, GS_ROLE_DESKTOP = 2 };
enum GsCtlCmd : uint32_t { GS_CTL_TOGGLE = 1, GS_CTL_START, GS_CTL_STOP, GS_CTL_STATUS, GS_CTL_QUIT, GS_CTL_FILTER_NEXT };
#define GS_CTL_FILTER_SET 100   // + número de filtro: poner ese filtro de cámara

struct GsHello {
    uint32_t type;      // GS_HELLO
    uint32_t version;
    int32_t  pid;
    uint32_t role;
    char     exe[128];
};

// Llegan nslots*nstreams fds, en orden: fd[slot * nstreams + stream]
struct GsTextures {
    uint32_t type;      // GS_TEXTURES
    uint32_t version;   // GS_PROTO_VERSION
    uint32_t generation;
    uint32_t nslots;
    uint32_t nstreams;
    uint32_t width[GS_MAX_STREAMS], height[GS_MAX_STREAMS];   // tamaño de cada salida
    uint32_t pitch[GS_MAX_STREAMS];                          // bytes por fila (alineado a 256)
    uint64_t alloc_size[GS_MAX_STREAMS];                     // tamaño de cada VkDeviceMemory
    uint32_t dedicated;       // la memoria es "dedicated allocation"
    uint32_t has_uuid;
    uint8_t  device_uuid[16]; // VkPhysicalDeviceIDProperties::deviceUUID
    uint32_t pixfmt;          // 0 = BGRA8 (siempre por ahora)
    uint32_t stereo;          // 0 = 2D, 1 = 3D lado a lado comprimido (half SBS), 2 = lado a lado completo
                              // (la capa 3D Vision; un mensaje sin este campo es 2D). NO QUITAR
    uint32_t stream_stereo[GS_MAX_STREAMS];   // lo mismo por salida (0 = como 'stereo'): la grabación
                              // MV-HEVC pide su salida en SBS completo y el directo sigue en half SBS. NO QUITAR
};

struct GsFrame {
    uint32_t type;      // GS_FRAME
    uint32_t generation;
    uint32_t slot;
    uint32_t pad;
    uint64_t ts_ns;     // CLOCK_MONOTONIC en el momento del present
};

struct GsStart {
    uint32_t type;      // GS_START
    uint32_t version;   // GS_PROTO_VERSION
    uint32_t fps;
    uint32_t nstreams;  // cuántas resoluciones de salida
    uint32_t width[GS_MAX_STREAMS], height[GS_MAX_STREAMS];   // 0x0 = la del juego
    // capa 3D: salidas que van en lado a lado completo (bit k = salida k; cada ojo al tamaño
    // pedido): la grabación MV-HEVC. Las capas que no lo conocen lo ignoran. NO QUITAR
    uint32_t sbs_full_mask;
};

struct GsSimple {       // GS_TOGGLE, GS_STOP
    uint32_t type;
};

struct GsRelease {
    uint32_t type;      // GS_RELEASE
    uint32_t generation;
    uint32_t slot;
};

struct GsCtl {
    uint32_t type;      // GS_CTL
    uint32_t cmd;
};

struct GsCtlReply {
    uint32_t type;      // GS_CTL_REPLY
    char     text[480];
};

#define GS_MAX_MSG 512
static_assert(sizeof(GsTextures) <= GS_MAX_MSG, "GsTextures demasiado grande");
