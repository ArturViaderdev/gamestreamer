# gamecapture — notas para quien modifique el código

## Cámara en 3D (3dvisionlinux) — NO QUITAR

La capa de 3dvisionlinux (`3dvisionlinux/src/stream.inc`) emite la imagen 3D lado a lado y manda
`GsTextures.stereo` (1 = half SBS, 2 = full SBS). gamestreamd lo usa para poner la cámara en los dos ojos
(`camera.h`, `CameraOptions::stereo`). Esto se ha perdido ya cuatro veces al reescribir `gamestreamd.cpp`
desde una copia antigua. Al modificar `src/daemon/gamestreamd.cpp`, conserva siempre:

- `case GS_TEXTURES`: acepta mensajes desde `offsetof(GsTextures, stereo)`, copia `min(n, sizeof t)` sobre
  `GsTextures t{}` y limita `t.stereo` a 0..2.
- `onTextures`: cierra la salida si cambia `out_.stereo()` y llama a `out_.open(cfg_, sizes, (int)t.stereo)`.
- `Output`: miembro `int stereo_`, `int stereo() const`, `open(..., int stereo = 0)` que guarda `stereo_`,
  y `co.stereo = stereo;` al crear la `CameraOverlay`.

- `src/common/protocol.h`: el campo `uint32_t stereo` al final de `GsTextures`.
- `src/daemon/camera.h`: `CameraOptions::stereo`; `apply()` llama a `place()` en cada mitad cuando hay
  stereo (margen horizontal a la mitad en half SBS); el tamaño usa el ancho de un ojo y en half SBS guarda
  la imagen a la mitad de ancho. Vale también para la persona recortada (`camera_background = remove`).

Todas esas líneas llevan el comentario `NO QUITAR`. Si se trabaja sobre una copia antigua del proyecto
(un tar, otra carpeta), vuelve a aplicar estos cambios antes de copiarla encima. Edita el archivo en sitio (cambios puntuales) en vez de
reescribirlo entero desde una versión anterior.

## Grabación 3D en MV-HEVC (record_3d = mvhevc)

- `src/common/protocol.h`: `GsStart.sbs_full_mask` (salidas que la capa 3D da en lado a lado completo) y
  `GsTextures.stream_stereo[]` (stereo por salida; 0 = como `stereo`). Son campos añadidos al final: las
  capas y daemons antiguos los ignoran.
- `gamestreamd.cpp`: `setupRecord3d()` (en `startStreaming`, sólo con un juego cuyo exe acaba en "(3D)")
  da a la grabación su propia salida y marca `Dest::mvhevc`; `Output::open` recibe `streamStereo` por
  salida; `NvEnc` delega en `MvHevcEnc` si `mvhevc`; `openSink` escribe `.mov` con `setMvHevcStream()`
  (hvc1, `AV_DISPOSITION_MULTILAYER`, `AV_PKT_DATA_STEREO3D`; extradata vacía: FFmpeg saca hvcC/lhvC del
  primer fotograma). Sólo con FFmpeg >= 7.1 (`GS_HAVE_MVHEVC_MUX`).
- `src/daemon/mvhevc.cpp`: codificador con la API NVENC 13.1 (`third_party/nvenc13`), en su propio
  archivo porque el resto usa la 12.0. Una superficie y un búfer de salida por vista; la vista 0 da
  NEED_MORE_INPUT y sale con la 1.
- `camera.h`: `CameraOptions::streamStereo` y `Target::stereo` (stereo por salida, NO QUITAR).
- `tools/mvhevc-probe.cpp`: prueba aparte de si la GPU/driver codifican MV-HEVC.

## Protocolo

`src/common/protocol.h` tiene copias en `3dvisionlinux/src/gamestream_protocol.h` (y en 3dvrlinux). Si
cambias el protocolo, cópialo allí y recompila esos proyectos.

## Escritorio entero (gamestream-desktop)

`src/desktop/gamestream_desktop.cpp`: cliente aparte (no se carga en el juego) para juegos con
antitrampas. Se conecta como `GS_ROLE_DESKTOP` y habla el mismo protocolo que la capa (GS_START,
GS_TEXTURES con buffers Vulkan OPAQUE_FD, GS_FRAME, GS_RELEASE). En el daemon, `isSource()` trata ese
rol como un juego, y `startStreaming` aplica `desktop_camera` / `desktop_camera_background`.
