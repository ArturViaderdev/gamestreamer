#!/bin/sh
# Compila e instala gamestream en /usr (capa 64 bits + 32 bits si es posible).
#   ./install.sh            -> compila e instala (pide sudo para instalar)
#   ./install.sh --deps     -> instala antes las dependencias de Debian/Ubuntu
#   ./install.sh --matting  -> además instala el recorte de la persona de la webcam y
#                              los filtros de cara (ONNX Runtime, OpenCV, modelos RVM y YuNet)
#   ./install.sh --facebook -> además instala Playwright + Chromium para automatizar
#                              el directo de Facebook en tu perfil (gamestream-facebook)
set -e
cd "$(dirname "$0")"

DEPS=0; FACEBOOK=0; MATTING=0
for a in "$@"; do
    case "$a" in
        --deps) DEPS=1 ;;
        --facebook) FACEBOOK=1 ;;
        --matting) MATTING=1 ;;
    esac
done

if [ $DEPS = 1 ]; then
    sudo apt-get install -y build-essential cmake ninja-build pkg-config \
        libvulkan-dev libavcodec-dev libavformat-dev libavutil-dev \
        libpulse0 libnotify-bin g++-multilib python3-venv \
        libpipewire-0.3-dev libglib2.0-dev libx11-dev libxext-dev libxfixes-dev
fi

ARCH64=$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || echo x86_64-linux-gnu)

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR="lib/$ARCH64"
# --clean-first: recompila siempre (si se copian fuentes con fechas antiguas, ninja no lo detectaría)
cmake --build build --clean-first

BUILD32=0
if echo 'int main(){}' | g++ -m32 -x c++ - -o /tmp/gs32test 2>/dev/null; then
    cmake -S . -B build32 -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_DAEMON=OFF \
          -DLAYER_SUFFIX=32 -DCMAKE_CXX_FLAGS=-m32 \
          -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib/i386-linux-gnu
    cmake --build build32 --clean-first
    BUILD32=1
else
    echo "AVISO: sin g++-multilib no se compila la capa de 32 bits (juegos de 32 bits no se capturarán)"
fi

sudo ninja -C build install
# reinicia el daemon si estaba en marcha, para usar el binario nuevo
/usr/bin/gamestreamd quit >/dev/null 2>&1 || true
pkill -x gamestreamd 2>/dev/null || true
[ $BUILD32 = 1 ] && sudo ninja -C build32 install

CONF="${XDG_CONFIG_HOME:-$HOME/.config}/gamestream/gamestream.conf"
if [ ! -f "$CONF" ]; then
    mkdir -p "$(dirname "$CONF")"
    cp gamestream.conf.example "$CONF"
    echo "Config creada en $CONF: pon tu clave de emisión ahí."
fi
if [ $FACEBOOK = 1 ]; then
    # Entorno propio (no toca los paquetes de Python del sistema)
    VENV="${XDG_DATA_HOME:-$HOME/.local/share}/gamestream/venv"
    if ! python3 -m venv --help >/dev/null 2>&1 || ! python3 -c "import ensurepip" 2>/dev/null; then
        echo "ERROR: falta el módulo venv de Python. Instálalo con:  sudo apt install python3-venv"
        exit 1
    fi
    [ -x "$VENV/bin/pip" ] || { rm -rf "$VENV"; python3 -m venv "$VENV"; }   # rehace un venv a medias
    "$VENV/bin/pip" install --upgrade --quiet playwright
    "$VENV/bin/python3" -m playwright install chromium
    "$VENV/bin/python3" -c "import playwright.sync_api" && echo "Playwright instalado en $VENV"
    echo "Playwright listo. Inicia sesión una vez con:  gamestream-facebook login"
fi

if [ $MATTING = 1 ]; then
    # Recorte de la persona: ONNX Runtime (CPU) en el mismo venv y el modelo
    # Robust Video Matting (mobilenetv3, ~15 MB, licencia GPL-3.0 del autor)
    DATA="${XDG_DATA_HOME:-$HOME/.local/share}/gamestream"
    VENV="$DATA/venv"
    if ! python3 -m venv --help >/dev/null 2>&1 || ! python3 -c "import ensurepip" 2>/dev/null; then
        echo "ERROR: falta el módulo venv de Python. Instálalo con:  sudo apt install python3-venv"
        exit 1
    fi
    [ -x "$VENV/bin/pip" ] || { rm -rf "$VENV"; python3 -m venv "$VENV"; }
    "$VENV/bin/pip" install --upgrade --quiet onnxruntime numpy opencv-python-headless
    mkdir -p "$DATA/models"
    FACE="$DATA/models/face_detection_yunet_2023mar.onnx"
    if [ ! -s "$FACE" ]; then
        echo "== Descargando el detector de caras (YuNet, OpenCV)"
        curl -fL --retry 3 -o "$FACE.part" \
            https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx \
            && mv "$FACE.part" "$FACE"
    fi
    MODEL="$DATA/models/rvm_mobilenetv3_fp32.onnx"
    if [ ! -s "$MODEL" ]; then
        echo "== Descargando el modelo de recorte (Robust Video Matting)"
        curl -fL --retry 3 -o "$MODEL.part" \
            https://github.com/PeterL1n/RobustVideoMatting/releases/download/v1.0.0/rvm_mobilenetv3_fp32.onnx \
            && mv "$MODEL.part" "$MODEL"
    fi
    if "$VENV/bin/python3" -c "import onnxruntime, numpy, cv2" && [ -s "$MODEL" ] && [ -s "$FACE" ]; then
        echo "Recorte y filtros listos. En gamestream.conf:  camera_background = remove"
        echo "Filtros: Ctrl+Mayús+F10 durante la partida o  gamestreamd filter [verde|ojos|alien|doom|ninguno]"
    else
        echo "AVISO: el recorte no ha quedado instalado (mira los errores de arriba)"
    fi
fi

systemctl --user daemon-reload 2>/dev/null || true
systemctl --user is-enabled gamestreamd >/dev/null 2>&1 && systemctl --user restart gamestreamd
echo
echo "Listo. Para lanzar un juego:  gamestream ./juego   |  Steam: gamestream %command%"
echo "Arranque automático del daemon: systemctl --user enable --now gamestreamd"
