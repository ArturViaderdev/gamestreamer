# gamestream

**[Versión en español más abajo](#versión-en-español)**

Live streaming of Vulkan games on Linux (Twitch / YouTube) with the lowest possible performance impact.

An **implicit Vulkan layer** copies the game image GPU→GPU at `vkQueuePresentKHR` time, and a **daemon** imports it into CUDA (same VRAM, never touching the CPU) and encodes it with **NVENC**. It works with native games, Proton/DXVK/VKD3D (DirectX 9-12 through Vulkan) and standalone Proton. OpenGL is not supported.

```
 Game process                                        gamestreamd
┌──────────────────────────────┐   UNIX socket   ┌─────────────────────────────────┐
│ game → vkQueuePresentKHR     │   (VRAM fds)    │ cuImportExternalMemory (once)   │
│   └ layer: GPU copy/scale    │ ──────────────► │ VRAM→VRAM copy to surface       │
│     into exportable VRAM buf │  "frame ready"  │ [overlays: camera...]           │
│   └ thread: waits the fence  │ ◄────────────── │ NVENC (HW encoder) H.264/HEVC   │
│   └ thread: X11 hotkey+socket│  "buffer free"  │ + PulseAudio/PipeWire audio AAC │
└──────────────────────────────┘                 │ → FLV → RTMP (Twitch/YouTube)   │
                                                 └─────────────────────────────────┘
```

What it **never** does on the game thread: read pixels back to the CPU, wait for the GPU, encode, or touch the network. If the daemon falls behind, the layer drops frames instead of slowing the game down. While not streaming, the layer only adds one check per frame.

## Requirements

- NVIDIA GPU with the proprietary driver (CUDA + NVENC; `libcuda.so` and `libnvidia-encode.so` ship with the driver).
- FFmpeg (only for audio encoding, FLV and RTMP). NVENC is used directly through API 12.0, negotiated with the driver at runtime, so it does not matter which NVENC version your distro's FFmpeg was built against. NVIDIA driver >= 520.
- No distro `nvidia-*` packages are needed: headers only.
- RTMPS (Facebook, Kick): if your FFmpeg was built without TLS ("Protocol not found"), gamestreamd uses its own TLS tunnel through the system OpenSSL (`libssl3`), verifying the server certificate.

## Installation

```sh
./install.sh --deps      # Debian/Ubuntu dependencies + build + install to /usr
```

It installs:
- `/usr/lib/x86_64-linux-gnu/VkLayer_gamestream_64.so` (+ the 32-bit one if `g++-multilib` is present)
- `/usr/share/vulkan/implicit_layer.d/VkLayer_gamestream_{64,32}.json`
- `/usr/bin/gamestreamd`, `/usr/bin/gamestream`, user service `gamestreamd.service`

It installs to `/usr` on purpose: Steam's container (pressure-vessel) imports layers from there. The layer only depends on libc (libstdc++ is linked statically), so it works inside the Steam runtime.

## Configuration

`~/.config/gamestream/gamestream.conf` (the installer copies `gamestream.conf.example`):

```ini
service = twitch, youtube # list: twitch, youtube, steam, facebook, kick, custom
twitch_key = live_xxxxxxxx
youtube_key = xxxx-xxxx-xxxx-xxxx
twitch_bitrate = 6000     # optional, per service
youtube_bitrate = 12000
resolution = 1920x1080    # or "auto" (the game's resolution)
fps = 60
hotkey = Ctrl+Shift+F9
```

`service` is a list: every destination in it is streamed to at the same time (`both` = `twitch, youtube`). Steam needs `steam_key` + `steam_server` (the "Upload Token" and "Upload Server" from steamcommunity.com/broadcast/upload); Facebook and Kick only need `facebook_key` / `kick_key` (RTMPS servers by default; `kick_server` if your Kick dashboard shows a different one). Each destination can have its own bitrate, resolution and codec (`youtube_resolution = 3840x2160`, `youtube_codec = hevc`, `twitch_resolution = 1920x1080`; Twitch, Steam, Facebook and Kick always use H.264). Only the work that differs is done:

| Destinations | Images from the game | NVENC encodes |
|---|---|---|
| same resolution, bitrate and codec | 1 | 1 (shared) |
| same resolution, different bitrate/codec | 1 | 2 |
| different resolution (e.g. 4K + 1080p) | 2 (extra GPU blit, tenths of a ms) | 2 |

Each destination has its own connection and network thread: if one drops or lags, the other keeps going and you get a notification. `gamestreamd config` shows where it will stream (keys masked) and warns about unknown options; `gamestreamd status` shows each destination's state while live.

The config is re-read every time you start streaming. To test without going live: `service = custom` and `url = ~/test.mkv`. With `record = ~/Videos/match.mkv` it also records locally while streaming; by default it copies the highest-quality destination and reuses its encode.

## Usage

```sh
systemctl --user enable --now gamestreamd     # or simply: gamestreamd &
gamestream ./game                              # native game
gamestream proton run game.exe                 # standalone Proton
```

In Steam → Properties → Launch options: `gamestream %command%`

During the game press **Ctrl+Shift+F9** to start/stop. It can also be controlled from outside the game (handy as a global desktop shortcut, or for native Wayland games):

```sh
gamestreamd toggle | start | stop | status | config
```

Daemon log: `~/.local/state/gamestream/gamestreamd.log` (includes FFmpeg/NVENC errors). `GAMESTREAM_DEBUG=1` prints more information in the game's output. `DISABLE_GAMESTREAM=1` disables the layer.

**Force vsync (no tearing)**: `GAMESTREAM_VSYNC=1 gamestream ./game` (in Steam: `GAMESTREAM_VSYNC=1 gamestream %command%`). The layer makes the game present with vertical sync (FIFO) even if it asks for IMMEDIATE/MAILBOX, including games that switch the mode on every frame (DXVK/VKD3D). It works whether you stream or not. It is ignored when the 3dvisionlinux layer is active (`ENABLE_3DVISION=1`): that layer drives its own 120 Hz presentation and its 3D stream/recording, which stay untouched.

## Performance details

| Step | Where | Cost |
|---|---|---|
| Swapchain copy/scale | game queue, chained with semaphores | ~0.05-0.2 ms of GPU per streamed frame |
| Waiting for the copy | the layer's own thread | 0 on the game thread |
| Copy to NVENC surface | daemon, CUDA, VRAM→VRAM | ~0.05 ms |
| Encoding | NVENC chip (independent from shaders) | ~0% 3D performance |
| AAC audio + network | daemon (CPU, own threads) | negligible |

- Only the stream's frame rate is captured: if the game runs at 144 fps and you stream at 60, 60 are copied.
- If the swapchain is already BGRA and the stream's size, it is copied directly (no blit).
- With a different resolution it is scaled on the GPU with linear filtering, keeping the aspect ratio.
- HDR/10-bit formats are converted to 8 bits without tone mapping.
- Audio/video sync: video uses the system clock and audio uses the sound card clock. The drift between them (tens of ppm, ~0.2-0.4 s per hour) is corrected continuously by inaudibly resampling the audio (max ±0.5%); in a 2-hour simulation the offset stays below 5 ms. The sound system's capture latency is measured and compensated as well. The log shows the offset every 5 minutes; `audio_delay` (ms, negative = earlier) allows a fixed manual lip-sync adjustment.

## Facebook: automatic live on your profile + publishing to your Page

Facebook needs a click on "Go live" in Live Producer for every stream, and the RTMP API only works for Pages. `gamestream-facebook` solves both (optional):

```sh
./install.sh --facebook            # Playwright + Chromium in its own venv
gamestream-facebook login          # once: log in to Facebook in the browser that opens
gamestream-facebook check          # verifies session and buttons without going live
gamestream-facebook page-setup     # once: connect your Page (Meta app in dev mode + token)
```

```ini
service = youtube, facebook
facebook_key = YOUR_PERSISTENT_KEY         # Live Producer > "Use a persistent stream key"
facebook_autostart = browser               # clicks "Transmitir en directo"/"Finalizar" for you
record = ~/Videos/match-%Y%m%d-%H%M.mkv
facebook_page_upload = yes                 # uploads the recording to your Page when you stop
facebook_page_title = {juego} - directo del {fecha}
```

- **Profile live (browser automation)**: when streaming starts, gamestreamd runs `gamestream-facebook golive` in the background. A headless browser with your saved session opens Live Producer and prepares it ("Configurar vídeo en directo", "Software de streaming"). Facebook ties the incoming stream to the live video that exists when it connects, so the Facebook connection waits for that: Twitch, YouTube and the recording start right away, and Facebook joins once the browser reports Live Producer is ready (or after 60 s if it does not answer), starting on a keyframe. Then the browser waits until Facebook receives the signal and clicks the go-live button; when you stop, `end` clicks "Finalizar" and confirms. Buttons are found by their Spanish accessible names; if Facebook changes them, failures save a screenshot and the list of visible buttons in `~/.local/state/gamestream/facebook/`, and you can add new texts in `~/.config/gamestream/facebook-labels.json` (e.g. `{"go_live": ["^nuevo texto$"]}`) without touching code. Automating Facebook's UI is a grey area of its terms and can break when the UI changes.
- **Page upload (official API)**: after stopping, the recording is remuxed to MP4 (no re-encode) and uploaded with the resumable Video API to your Page with the title template. Publishing videos has no follower minimum (that only applies to going live on a Page).

## Webcam without background (optional)

```ini
camera_background = remove     # only the person, with the game behind (needs ./install.sh --matting)
```

Like video calls: a neural network (Robust Video Matting, run with ONNX Runtime on the CPU in a helper process, `gamestream-matting`) works out which pixels are the person, frame by frame, and only those are drawn over the game. The border is dropped and, at the bottom, the person sits on the lower edge. `./install.sh --matting` installs ONNX Runtime in gamestream's Python environment and downloads the model (~15 MB, GPL-3.0 licence from its author). The helper logs its time per frame every minute (`cámara: [matting] … ms de media`); `camera_matting_size` (default 384) trades edge detail for CPU. If the helper is missing or fails, the camera falls back to the normal box and the stream continues.

## Face filters (optional)

```ini
camera_filter = ninguno        # starting filter: ninguno | verde | ojos | alien | doom
filter_hotkey = Ctrl+Shift+F10 # next filter, during the game
```

Fun filters for the webcam, chosen live: **verde** (green skin), **ojos** (big eyes), **alien** (grey-green skin, big black almond eyes, taller head) and **doom** (the face pixelated with a reduced, warm palette, like the Doom status-bar portrait). `Ctrl+Shift+F10` cycles through them, including "ninguno" (none, the camera as usual), and a notification shows which one is active; `gamestreamd filter alien` (or `siguiente`, `ninguno`…) does the same from a terminal or a desktop shortcut. A face detector (YuNet from OpenCV) finds the face, eyes, nose and mouth corners in each frame; the green tint is applied only to pixels with the colour of your skin (sampled from your cheeks), so the background and hair stay as they are. It runs in the same helper as the background removal (works with or without it) and is installed by `./install.sh --matting`. The choice lasts until gamestreamd restarts; `camera_filter` sets the one it starts with.

## Streaming the whole desktop (games with anti-cheat)

Games with anti-cheat (Fortnite, Easy Anti-Cheat/BattlEye titles) should not load anything into the game, so do **not** start them with `gamestream`. Instead run `gamestream-desktop` (or "Emitir escritorio (gamestream)" from the KDE menu): it captures the whole screen from outside the game and goes to the same destinations, with the desktop audio, microphone and webcam.

- **KDE Wayland**: it uses the desktop's screen-sharing portal (PipeWire). The first time, KDE asks which screen to share; the choice is remembered, so it does not ask again (`gamestream-desktop --choose` to pick another). **X11**: it grabs the root window directly (XShm), with the mouse cursor.
- Starting `gamestream-desktop` begins the stream; running it again (or `gamestream-desktop --stop`) stops it and exits. `desktop_hotkey` (default **Ctrl+Shift+F11**, different from the games' Ctrl+Shift+F9 so they never clash) starts/stops it while it is running; `filter_hotkey` still cycles the face filters.
- The webcam is shown as a **silhouette** (person cut out) by default in this mode, whatever `camera_background` says for games: `desktop_camera = yes|no`, `desktop_camera_background = remove|keep` (needs `./install.sh --matting`).
- `--name Fortnite` sets the name used in titles (`{juego}`).
- It does not affect games launched with `gamestream`: they keep using the layer and Ctrl+Shift+F9. Only one thing is streamed at a time: the hotkey of each one chooses what.
- Cost: on Wayland KWin copies the screen to system memory and gamestream-desktop uploads it to the GPU (about 1-3 ms of CPU per frame at 1440p); the scaling and NVENC encoding stay on the GPU.

## Network input from retrocast (retro PC + webcams)

```ini
relay_port = 5600          # TCP; 0 or absent = off
relay_name = Retro         # {juego} in Facebook Page titles
```

gamestreamd also listens for [retrocast](../streamingretro), which builds a 720p60 picture on a laptop: a RetroArch game from a CRT retro PC plus two webcams. Each retrocast connection is a full broadcast to your usual destinations: it starts when retrocast connects and ends when it disconnects. Facebook, recording and the Page upload work the same as with games. The video is **copied without re-encoding**, so per-destination resolution, bitrate and codec do not apply. If a game is already streaming from the tower, the connection is refused.

## Camera and microphone (optional)

```ini
microphone = yes            # mixed with the game audio
microphone_volume = 100
camera = yes                # webcam in a corner
camera_size = 22            # % of the video width
camera_position = bottom-right
camera_mirror = no
```

- **Microphone**: captured on its own thread with its own clock correction and mixed with the game audio (each with its own volume). With `audio = none` only the microphone is streamed. Use headphones so the mic does not pick up the game sound.
- **Camera**: read directly through V4L2 (YUYV or MJPEG), scaled on the CPU to the small size (≈1.5-4 ms per frame) and copied into the frame's corner in VRAM right before NVENC. The game is not affected. If the camera is missing, busy in another program or gets unplugged, the stream continues without it and it retries every 3 s.
- `gamestreamd config` shows whether they are enabled.

## 3D recording in MV-HEVC (3dvisionlinux games)

When the game runs with the [3dvisionlinux](../3dvisionlinux) layer, the stream goes out side by side. The disk recording can instead be a real 3D video with two views (**MV-HEVC**, the "spatial video" format accepted by YouTube 3D and Apple Vision Pro):

```ini
record = ~/Vídeos/
record_3d = mvhevc
# record_bitrate = 30000      # default: twice the live bitrate (16000-120000 kbps)
# record_3d_fov = 90          # horizontal field of view of the game (metadata)
# record_3d_baseline = 63     # camera separation in mm (metadata)
```

- The recording asks the 3D layer for its own full side-by-side output (each eye at the recording resolution), while the live stream stays half SBS. The left eye is the base view (what a normal player shows) and the right eye the second view.
- The webcam (also with the background removed) is placed in both eyes before encoding.
- The file is saved as `.mov` with the 3D metadata (`lhvC`, `vexu`, `hfov`).
- 2D games and the live stream are not affected.
- Requirements: RTX 30 or newer, a recent driver (NVENC API 13.1), and gamestreamd built against FFmpeg 7.1 or newer. If anything is missing, the recording falls back to side by side and the log says why.
- `tools/mvhevc-probe` checks whether your GPU and driver can encode MV-HEVC.
- A `.mov` is only readable once the recording is stopped normally (if gamestreamd is killed, the file has no index).

## Current limitations

- NVIDIA only (CUDA/NVENC). For AMD/Intel the daemon's import would have to switch to VAAPI (dmabuf); the layer already works.
- The hotkey uses X11/XWayland (`XQueryKeymap`): Proton games and most native ones work; for native Wayland games use `gamestreamd toggle` with a desktop shortcut.
- Up to 3 different output resolutions at once (any number of destinations can share them).
- Only one game is captured at a time, even when streaming to several destinations (the last one that connected or the one that received the hotkey).
- If the game stops presenting (frozen loading screen), video pauses until the next frame.

## Testing without NVIDIA

`test/fake_facebook.py` is a local replica of Live Producer (Spanish labels, delayed go-live button, confirmation dialog) and of the resumable Video API, used to test `gamestream-facebook`.

`test/fake_daemon.cpp` acts as the daemon: it imports the memory exported by the layer into another Vulkan process, reads the pixels back and saves PPM images. It was used to validate the layer with lavapipe + Xvfb + `VK_LAYER_KHRONOS_validation` (no validation errors, exactly 30 fps with a 30 fps target, scaling, two simultaneous output resolutions and hotkey verified).

```sh
g++ -O1 -o build/fake_daemon test/fake_daemon.cpp -lvulkan
build/fake_daemon --autostart &   # or without --autostart and press Ctrl+Shift+F9 in the game
GAMESTREAM=1 vkcube
```

Building the daemon with `-DGS_FAKE_ENC` replaces NVENC with software x264 and adds `gamestreamd testout <seconds>`, which streams synthetic video plus real audio to the configured destinations (used to test multi-destination streaming, audio mixing and A/V timestamps).

---

## Versión en español

Emisión en directo de juegos Vulkan en Linux (Twitch / YouTube) con el mínimo impacto posible en el rendimiento.

Una **capa Vulkan implícita** copia la imagen del juego GPU→GPU en el momento del `vkQueuePresentKHR` y un **daemon** la importa en CUDA (misma VRAM, sin pasar por la CPU) y la codifica con **NVENC**. Funciona con juegos nativos, Proton/DXVK/VKD3D (DirectX 9-12 a través de Vulkan) y Proton standalone. OpenGL no está soportado.

```
 Proceso del juego                                   gamestreamd
┌──────────────────────────────┐   socket UNIX   ┌─────────────────────────────────┐
│ juego → vkQueuePresentKHR    │  (fds de VRAM)  │ cuImportExternalMemory (1 vez)  │
│   └ capa: copia/escala en GPU│ ──────────────► │ copia VRAM→VRAM a superficie    │
│     a buffer VRAM exportable │  "frame listo"  │ [overlays: cámara...]           │
│   └ hilo: espera la fence    │ ◄────────────── │ NVENC (chip dedicado) H.264/HEVC│
│   └ hilo: hotkey X11 + socket│  "buffer libre" │ + audio PulseAudio/PipeWire AAC │
└──────────────────────────────┘                 │ → FLV → RTMP (Twitch/YouTube)   │
                                                 └─────────────────────────────────┘
```

Lo que **no** hace nunca en el hilo del juego: leer píxeles a la CPU, esperar a la GPU, codificar ni tocar la red. Si el daemon va lento, la capa descarta frames en vez de frenar al juego. Mientras no se emite, la capa sólo añade una comprobación por frame.

### Requisitos

- GPU NVIDIA con driver propietario (CUDA + NVENC; `libcuda.so` y `libnvidia-encode.so` vienen con el driver).
- FFmpeg (sólo para audio, FLV y RTMP). NVENC se usa directamente con la API 12.0 negociada con el driver, así que da igual con qué versión de NVENC se compilase el FFmpeg de tu distro. Driver NVIDIA >= 520.
- No hace falta instalar ningún paquete `nvidia-*` de la distro: sólo cabeceras.
- RTMPS (Facebook, Kick): si tu FFmpeg está compilado sin TLS ("Protocol not found"), gamestreamd usa un túnel TLS propio con el OpenSSL del sistema (`libssl3`), verificando el certificado del servidor.

### Instalación

```sh
./install.sh --deps      # dependencias de Debian/Ubuntu + compilar + instalar en /usr
```

Instala:
- `/usr/lib/x86_64-linux-gnu/VkLayer_gamestream_64.so` (+ la de 32 bits si hay `g++-multilib`)
- `/usr/share/vulkan/implicit_layer.d/VkLayer_gamestream_{64,32}.json`
- `/usr/bin/gamestreamd`, `/usr/bin/gamestream`, servicio de usuario `gamestreamd.service`

Se instala en `/usr` a propósito: el contenedor de Steam (pressure-vessel) importa las capas de ahí. La capa sólo depende de libc (libstdc++ va enlazada estáticamente), así que funciona dentro del runtime de Steam.

### Configuración

`~/.config/gamestream/gamestream.conf` (el instalador copia `gamestream.conf.example`):

```ini
service = twitch, youtube # lista: twitch, youtube, steam, facebook, kick, custom
twitch_key = live_xxxxxxxx
youtube_key = xxxx-xxxx-xxxx-xxxx
twitch_bitrate = 6000     # opcional, por servicio
youtube_bitrate = 12000
resolution = 1920x1080    # o "auto" (la del juego)
fps = 60
hotkey = Ctrl+Shift+F9
```

`service` es una lista: se emite a la vez a todos los destinos que contenga (`ambos` = `twitch, youtube`). Steam necesita `steam_key` + `steam_server` (el "Upload Token" y el "Upload Server" de steamcommunity.com/broadcast/upload); Facebook y Kick sólo `facebook_key` / `kick_key` (servidores RTMPS por defecto; `kick_server` si tu panel de Kick muestra otro). Cada destino puede tener su tasa de bits, resolución y códec (`youtube_resolution = 3840x2160`, `youtube_codec = hevc`, `twitch_resolution = 1920x1080`; Twitch, Steam, Facebook y Kick usan siempre H.264). Sólo se hace el trabajo que difiere:

| Destinos | Imágenes desde el juego | Codificaciones NVENC |
|---|---|---|
| misma resolución, tasa y códec | 1 | 1 (compartida) |
| misma resolución, distinta tasa/códec | 1 | 2 |
| distinta resolución (p. ej. 4K + 1080p) | 2 (un blit más en la GPU, décimas de ms) | 2 |

Cada destino tiene su propia conexión e hilo de red: si uno se cae o va lento, el otro sigue y recibes una notificación. `gamestreamd config` muestra a dónde se va a emitir (con las claves ocultas) y avisa de opciones desconocidas; `gamestreamd status` el estado de cada destino durante la emisión.

Se relee cada vez que empiezas a emitir. Para probar sin emitir: `service = custom` y `url = ~/prueba.mkv`. Con `record = ~/Vídeos/partida.mkv` además graba en local mientras emite; por defecto copia el destino de más calidad y reutiliza su codificación.

### Uso

```sh
systemctl --user enable --now gamestreamd     # o simplemente: gamestreamd &
gamestream ./juego                             # juego nativo
gamestream proton run juego.exe                # Proton standalone
```

En Steam → Propiedades → Opciones de lanzamiento: `gamestream %command%`

Durante la partida pulsa **Ctrl+Shift+F9** para empezar/parar. También desde fuera del juego (útil como atajo global del escritorio, o en juegos Wayland nativos):

```sh
gamestreamd toggle | start | stop | status | config
```

Log del daemon: `~/.local/state/gamestream/gamestreamd.log` (incluye los errores de FFmpeg/NVENC). `GAMESTREAM_DEBUG=1` muestra más información en la salida del juego. `DISABLE_GAMESTREAM=1` desactiva la capa.

**Forzar el vsync (sin tearing)**: `GAMESTREAM_VSYNC=1 gamestream ./juego` (en Steam: `GAMESTREAM_VSYNC=1 gamestream %command%`). La capa hace que el juego presente con sincronización vertical (FIFO) aunque pida IMMEDIATE/MAILBOX, también en los juegos que cambian el modo en cada imagen (DXVK/VKD3D). Funciona emitas o no. Se ignora si está activa la capa de 3dvisionlinux (`ENABLE_3DVISION=1`): esa capa gobierna su propia presentación a 120 Hz y su emisión/grabación 3D, que quedan intactas.

### Detalles de rendimiento

| Paso | Dónde | Coste |
|---|---|---|
| Copia/escalado del swapchain | cola del juego, encadenada con semáforos | ~0,05-0,2 ms de GPU por frame emitido |
| Espera a que acabe la copia | hilo propio de la capa | 0 en el hilo del juego |
| Copia a superficie NVENC | daemon, CUDA, VRAM→VRAM | ~0,05 ms |
| Codificación | chip NVENC (independiente de los shaders) | ~0 % de rendimiento 3D |
| Audio AAC + red | daemon (CPU, hilos propios) | despreciable |

- Sólo se capturan los fps del stream: si el juego va a 144 fps y emites a 60, se copian 60.
- Si el swapchain ya es BGRA y del tamaño del stream, se copia directamente (sin blit).
- Con resolución distinta se escala en GPU con filtro lineal, manteniendo proporción.
- Formatos HDR/10 bits se convierten a 8 bits sin tone-mapping.
- Sincronía audio/vídeo: el vídeo usa el reloj del sistema y el audio el de la tarjeta de sonido. La deriva entre ambos (decenas de ppm, ~0,2-0,4 s por hora) se corrige continuamente remuestreando el audio de forma inaudible (máx. ±0,5 %); en simulación de 2 h el desfase se mantiene por debajo de 5 ms. También se mide y compensa la latencia de captura del sistema de sonido. El log muestra el desfase cada 5 minutos; `audio_delay` (ms, negativo = antes) permite un ajuste manual fijo de lip-sync.

### Facebook: directo automático en tu perfil + publicación en tu Página

Facebook exige pulsar "Transmitir en directo" en Live Producer en cada emisión, y su API sólo funciona con Páginas. `gamestream-facebook` resuelve las dos cosas (opcional):

```sh
./install.sh --facebook            # Playwright + Chromium en un entorno propio
gamestream-facebook login          # una vez: inicia sesión en el navegador que se abre
gamestream-facebook check          # comprueba sesión y botones sin emitir
gamestream-facebook page-setup     # una vez: conecta tu Página (app de Meta en modo desarrollo + token)
```

```ini
service = youtube, facebook
facebook_key = TU_CLAVE_PERSISTENTE        # Live Producer > "Usar una clave de transmisión persistente"
facebook_autostart = browser               # pulsa "Transmitir en directo"/"Finalizar" por ti
record = ~/Vídeos/partida-%Y%m%d-%H%M.mkv
facebook_page_upload = yes                 # al parar, sube la grabación a tu Página
facebook_page_title = {juego} - directo del {fecha}
```

- **Directo en el perfil (automatización del navegador)**: al empezar a emitir, gamestreamd lanza `gamestream-facebook golive` en segundo plano. Un navegador sin ventana con tu sesión guardada abre Live Producer y lo prepara ("Configurar vídeo en directo", "Software de streaming"). Facebook ata la emisión que llega al directo que existe en el momento de conectar, así que la conexión a Facebook espera a eso: Twitch, YouTube y la grabación empiezan al momento y Facebook se une cuando el navegador avisa de que Live Producer está listo (o a los 60 s si no responde), empezando en un fotograma clave. Después el navegador espera a que Facebook reciba la señal y pulsa el botón; al parar, `end` pulsa "Finalizar" y confirma. Los botones se buscan por su nombre en español; si Facebook los cambia, el fallo guarda una captura y la lista de botones visibles en `~/.local/state/gamestream/facebook/`, y puedes añadir los textos nuevos en `~/.config/gamestream/facebook-labels.json` (p. ej. `{"go_live": ["^nuevo texto$"]}`) sin tocar código. Automatizar la interfaz de Facebook está en zona gris de sus condiciones y puede romperse cuando cambie la interfaz.
- **Subida a la Página (API oficial)**: al parar, la grabación se convierte a MP4 (sin recodificar) y se sube con la API de vídeo por fragmentos a tu Página con el título indicado. Publicar vídeos no exige mínimo de seguidores (eso sólo afecta a emitir en directo en una Página).

### Webcam sin fondo (opcional)

```ini
camera_background = remove     # sólo la persona, con el juego detrás (necesita ./install.sh --matting)
```

Como en las videollamadas: una red neuronal (Robust Video Matting, con ONNX Runtime en la CPU dentro de un proceso auxiliar, `gamestream-matting`) calcula en cada fotograma qué píxeles son la persona, y sólo esos se pintan sobre el juego. Se quita el borde y, si va abajo, la persona queda apoyada en el borde inferior. `./install.sh --matting` instala ONNX Runtime en el entorno de Python de gamestream y descarga el modelo (~15 MB, licencia GPL-3.0 de su autor). El auxiliar apunta cada minuto en el log cuánto tarda por fotograma (`cámara: [matting] … ms de media`); `camera_matting_size` (384 por defecto) cambia detalle de los bordes por CPU. Si falta o falla, la cámara vuelve a su recuadro y el directo sigue.

### Filtros de cara (opcionales)

```ini
camera_filter = ninguno        # filtro al arrancar: ninguno | verde | ojos | alien | doom
filter_hotkey = Ctrl+Shift+F10 # siguiente filtro, durante la partida
```

Filtros graciosos para la webcam, que se eligen en directo: **verde** (piel verde), **ojos** (ojos grandes), **alien** (piel gris verdosa, ojos negros almendrados y grandes, cabeza más alta) y **doom** (la cara pixelada con una paleta reducida y cálida, como el retrato del marcador de Doom). `Ctrl+Mayús+F10` los va pasando, incluido "ninguno" (la cámara como siempre), y una notificación dice cuál está puesto; `gamestreamd filter alien` (o `siguiente`, `ninguno`…) hace lo mismo desde un terminal o un atajo del escritorio. Un detector de caras (YuNet, de OpenCV) encuentra en cada fotograma la cara, los ojos, la nariz y las comisuras de la boca; el tinte verde sólo se aplica a los píxeles con el color de tu piel (tomado de las mejillas), así que el fondo y el pelo no cambian. Corre en el mismo auxiliar que el recorte del fondo (funciona con o sin él) y se instala con `./install.sh --matting`. La elección dura hasta que se reinicia gamestreamd; `camera_filter` decide con cuál arranca.

### Emitir el escritorio entero (juegos con antitrampas)

Los juegos con antitrampas (Fortnite, los que usan Easy Anti-Cheat/BattlEye) no deben cargar nada dentro del juego, así que **no** los lances con `gamestream`. Ejecuta `gamestream-desktop` (o "Emitir escritorio (gamestream)" en el menú de KDE): captura la pantalla entera desde fuera del juego y emite a los mismos destinos, con el audio del escritorio, el micrófono y la webcam.

- **KDE Wayland**: usa el portal de compartir pantalla del escritorio (PipeWire). La primera vez KDE pregunta qué pantalla compartir; la elección se recuerda y no vuelve a preguntar (`gamestream-desktop --choose` para elegir otra). **X11**: captura la ventana raíz directamente (XShm), con el cursor del ratón.
- Al abrir `gamestream-desktop` empieza la emisión; al abrirlo otra vez (o `gamestream-desktop --stop`) se para y termina. `desktop_hotkey` (por defecto **Ctrl+Shift+F11**, distinta de la Ctrl+Shift+F9 de los juegos para que nunca choquen) la empieza o para mientras está abierto; `filter_hotkey` sigue cambiando los filtros de cara.
- En este modo la webcam sale como **silueta** (la persona recortada) por defecto, diga lo que diga `camera_background` para los juegos: `desktop_camera = yes|no`, `desktop_camera_background = remove|keep` (necesita `./install.sh --matting`).
- `--name Fortnite` pone el nombre de los títulos (`{juego}`).
- No afecta a los juegos que lanzas con `gamestream`: siguen usando la capa y Ctrl+Shift+F9. Se emite una sola cosa a la vez: la tecla de cada uno elige cuál.
- Coste: en Wayland KWin copia la pantalla a memoria del sistema y gamestream-desktop la sube a la GPU (1-3 ms de CPU por imagen a 1440p); el escalado y la codificación NVENC siguen en la GPU.

### Entrada de red desde retrocast (equipo retro + webcams)

```ini
relay_port = 5600          # TCP; 0 o sin poner = desactivada
relay_name = Retro         # {juego} en los títulos de la Página de Facebook
```

gamestreamd también escucha a [retrocast](../streamingretro), que compone en un portátil una imagen 720p60 con el juego de RetroArch del equipo retro con CRT y dos webcams. Cada conexión de retrocast es un directo completo a tus destinos de siempre: empieza al conectar y termina al desconectar. Facebook, la grabación y la subida a la Página funcionan igual que con los juegos. El vídeo se **copia sin recodificar**, así que no se aplican la resolución, la tasa ni el códec de cada destino. Si ya estás emitiendo un juego desde la torre, se rechaza la conexión.

### Cámara y micrófono (opcionales)

```ini
microphone = yes            # se mezcla con el audio del juego
microphone_volume = 100
camera = yes                # cámara en una esquina
camera_size = 22            # % del ancho del vídeo
camera_position = abajo-derecha
camera_mirror = no
```

- **Micrófono**: se captura en su propio hilo, con su propia corrección de reloj, y se mezcla con el audio del juego (cada uno con su volumen). Con `audio = none` sólo se emite el micrófono. Usa auriculares para que el micro no recoja el sonido del juego.
- **Cámara**: se lee directamente con V4L2 (YUYV o MJPEG), se escala en CPU al tamaño pequeño (≈1,5-4 ms por frame) y se copia a la esquina del frame en VRAM justo antes de NVENC. El juego no se ve afectado. Si la cámara no está, está ocupada por otro programa o se desconecta, el directo sigue sin ella y se reintenta cada 3 s.
- `gamestreamd config` muestra si están activados.

### Grabación 3D en MV-HEVC (juegos con 3dvisionlinux)

Cuando el juego va con la capa de [3dvisionlinux](../3dvisionlinux), el directo sale en lado a lado. La grabación en disco puede ser, en cambio, un vídeo 3D de verdad con dos vistas (**MV-HEVC**, el formato de "vídeo espacial" que aceptan YouTube 3D y Apple Vision Pro):

```ini
record = ~/Vídeos/
record_3d = mvhevc
# record_bitrate = 30000      # por defecto, el doble que el directo (16000-120000 kbps)
# record_3d_fov = 90          # campo de visión horizontal del juego (metadatos)
# record_3d_baseline = 63     # separación entre cámaras en mm (metadatos)
```

- La grabación pide a la capa 3D su propia salida en lado a lado completo (cada ojo a la resolución de la grabación), y el directo sigue en half SBS. El ojo izquierdo es la vista base (la que ve un reproductor normal) y el derecho, la segunda vista.
- La webcam (también con el fondo recortado) se pone en los dos ojos antes de codificar.
- El archivo se guarda en `.mov` con los metadatos 3D (`lhvC`, `vexu`, `hfov`).
- Los juegos 2D y el directo no cambian.
- Requisitos: RTX 30 o más nueva, un driver reciente (API 13.1 de NVENC) y gamestreamd compilado con FFmpeg 7.1 o más nuevo. Si falta algo, se graba en lado a lado y el registro dice por qué.
- `tools/mvhevc-probe` comprueba si tu gráfica y tu driver codifican MV-HEVC.
- Un `.mov` sólo se puede leer si la grabación se para normalmente (si se mata gamestreamd, el archivo queda sin índice).

### Limitaciones actuales

- Sólo NVIDIA (CUDA/NVENC). Para AMD/Intel habría que cambiar la importación por VAAPI (dmabuf) en el daemon; la capa ya sirve.
- El hotkey usa X11/XWayland (`XQueryKeymap`): los juegos Proton y la mayoría de nativos funcionan; en juegos Wayland nativos usa `gamestreamd toggle` con un atajo del escritorio.
- Hasta 3 resoluciones de salida distintas a la vez (cualquier número de destinos puede compartirlas).
- Sólo se captura un juego a la vez, aunque se emita a varios destinos (el último que se conectó o el que recibió el hotkey).
- Si el juego deja de presentar (pantalla de carga congelada), el vídeo se detiene hasta el siguiente frame.

### Prueba sin NVIDIA

`test/fake_facebook.py` es una réplica local de Live Producer (textos en español, botón que se activa con retraso, diálogo de confirmación) y de la API de vídeo por fragmentos, para probar `gamestream-facebook`.

`test/fake_daemon.cpp` hace de daemon, importa la memoria exportada por la capa en otro proceso Vulkan, lee los píxeles y guarda PPM. Se usó para validar la capa con lavapipe + Xvfb + `VK_LAYER_KHRONOS_validation` (sin errores de validación, 30 fps exactos con objetivo 30, escalado, dos resoluciones de salida a la vez y hotkey verificados).

```sh
g++ -O1 -o build/fake_daemon test/fake_daemon.cpp -lvulkan
build/fake_daemon --autostart &   # o sin --autostart y pulsar Ctrl+Shift+F9 en el juego
GAMESTREAM=1 vkcube
```

Compilando el daemon con `-DGS_FAKE_ENC` se sustituye NVENC por x264 por software y se añade `gamestreamd testout <segundos>`, que emite vídeo sintético con audio real a los destinos configurados (se usó para probar la emisión a varios destinos, la mezcla de audio y las marcas de tiempo).
