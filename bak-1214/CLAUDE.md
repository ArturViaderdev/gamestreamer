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

## Protocolo

`src/common/protocol.h` tiene copias en `3dvisionlinux/src/gamestream_protocol.h` (y en 3dvrlinux). Si
cambias el protocolo, cópialo allí y recompila esos proyectos.

## Escritorio entero (gamestream-desktop)

`src/desktop/gamestream_desktop.cpp`: cliente aparte (no se carga en el juego) para juegos con
antitrampas. Se conecta como `GS_ROLE_DESKTOP` y habla el mismo protocolo que la capa (GS_START,
GS_TEXTURES con buffers Vulkan OPAQUE_FD, GS_FRAME, GS_RELEASE). En el daemon, `isSource()` trata ese
rol como un juego, y `startStreaming` aplica `desktop_camera` / `desktop_camera_background`.
