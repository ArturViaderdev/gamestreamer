# gamecapture — notas para quien modifique el código

## Cámara en 3D (3dvisionlinux) — NO QUITAR

La capa de 3dvisionlinux (`3dvisionlinux/src/stream.inc`) emite la imagen 3D lado a lado y manda
`GsTextures.stereo` (1 = half SBS, 2 = full SBS). gamestreamd lo usa para poner la cámara en los dos ojos
(`camera.h`, `CameraOptions::stereo`). Esto se ha perdido ya tres veces al reescribir `gamestreamd.cpp`
desde una copia antigua. Al modificar `src/daemon/gamestreamd.cpp`, conserva siempre:

- `case GS_TEXTURES`: acepta mensajes desde `offsetof(GsTextures, stereo)`, copia `min(n, sizeof t)` sobre
  `GsTextures t{}` y limita `t.stereo` a 0..2.
- `onTextures`: cierra la salida si cambia `out_.stereo()` y llama a `out_.open(cfg_, sizes, (int)t.stereo)`.
- `Output`: miembro `int stereo_`, `int stereo() const`, `open(..., int stereo = 0)` que guarda `stereo_`,
  y `co.stereo = stereo;` al crear la `CameraOverlay`.

Todas esas líneas llevan el comentario `NO QUITAR`. Edita el archivo en sitio (cambios puntuales) en vez de
reescribirlo entero desde una versión anterior.

## Protocolo

`src/common/protocol.h` tiene copias en `3dvisionlinux/src/gamestream_protocol.h` (y en 3dvrlinux). Si
cambias el protocolo, cópialo allí y recompila esos proyectos.
