// mvhevc-probe: ¿puede esta gráfica NVIDIA codificar MV-HEVC (3D estéreo, dos vistas) con NVENC?
//
// 1. Pregunta al driver por NV_ENC_CAPS_SUPPORT_MVHEVC_ENCODE (API de NVENC 13).
// 2. Si dice que sí, codifica 3 s de prueba a 1920x1080 / 60 fps con dos vistas (izquierda y
//    derecha, un patrón desplazado) y las guarda en mvhevc-test.h265 (flujo HEVC en bruto).
//
// Compilar:  g++ -O2 -std=c++17 -I../third_party/nvenc13 mvhevc-probe.cpp -ldl -o mvhevc-probe
// Uso:       ./mvhevc-probe            (luego: ffprobe -show_streams mvhevc-test.h265)
//
// CUDA y NVENC se cargan con dlopen (libcuda.so.1, libnvidia-encode.so.1, del driver de NVIDIA).
#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "nvEncodeAPI.h"

typedef int CUresult;
typedef int CUdevice;
typedef struct CUctx_st* CUcontext;
typedef CUresult (*PcuInit)(unsigned);
typedef CUresult (*PcuDeviceGet)(CUdevice*, int);
typedef CUresult (*PcuDeviceGetName)(char*, int, CUdevice);
typedef CUresult (*PcuCtxCreate)(CUcontext*, unsigned, CUdevice);
typedef NVENCSTATUS (*PNvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST*);
typedef NVENCSTATUS (*PNvEncodeAPIGetMaxSupportedVersion)(uint32_t*);

static NV_ENCODE_API_FUNCTION_LIST nv = {NV_ENCODE_API_FUNCTION_LIST_VER};

#define CK(x)                                                         \
  do {                                                                \
    NVENCSTATUS s_ = (x);                                             \
    if (s_ != NV_ENC_SUCCESS) {                                       \
      fprintf(stderr, "%s falló: error NVENC %d\n", #x, int(s_));     \
      return 1;                                                       \
    }                                                                 \
  } while (0)

int main() {
  void* cu = dlopen("libcuda.so.1", RTLD_NOW);
  void* ne = dlopen("libnvidia-encode.so.1", RTLD_NOW);
  if (!cu || !ne) {
    printf("No encuentro %s (¿driver de NVIDIA?)\n", !cu ? "libcuda.so.1" : "libnvidia-encode.so.1");
    return 1;
  }
  auto cuInit = (PcuInit)dlsym(cu, "cuInit");
  auto cuDeviceGet = (PcuDeviceGet)dlsym(cu, "cuDeviceGet");
  auto cuDeviceGetName = (PcuDeviceGetName)dlsym(cu, "cuDeviceGetName");
  auto cuCtxCreate = (PcuCtxCreate)dlsym(cu, "cuCtxCreate_v2");
  auto create = (PNvEncodeAPICreateInstance)dlsym(ne, "NvEncodeAPICreateInstance");
  auto maxVer = (PNvEncodeAPIGetMaxSupportedVersion)dlsym(ne, "NvEncodeAPIGetMaxSupportedVersion");
  if (!cuInit || !cuDeviceGet || !cuCtxCreate || !create || !maxVer) {
    printf("Faltan funciones de CUDA / NVENC en el driver\n");
    return 1;
  }
  uint32_t v = 0;
  maxVer(&v);
  printf("Driver: API de NVENC %u.%u (esta prueba usa %d.%d)\n", v >> 4, v & 15, NVENCAPI_MAJOR_VERSION,
         NVENCAPI_MINOR_VERSION);
  if ((v >> 4) < 13 || ((v >> 4) == 13 && (v & 15) < NVENCAPI_MINOR_VERSION)) {
    printf("RESULTADO: el driver es demasiado antiguo para MV-HEVC (hace falta la API 13.%d o más)\n",
           NVENCAPI_MINOR_VERSION);
    return 2;
  }
  CUdevice dev;
  CUcontext ctx;
  char name[128] = "?";
  if (cuInit(0) || cuDeviceGet(&dev, 0) || cuCtxCreate(&ctx, 0, dev)) {
    printf("No se pudo iniciar CUDA\n");
    return 1;
  }
  if (cuDeviceGetName) cuDeviceGetName(name, sizeof name, dev);
  printf("GPU: %s\n", name);
  CK(create(&nv));

  NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op = {NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
  op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
  op.device = ctx;
  op.apiVersion = NVENCAPI_VERSION;
  void* enc = nullptr;
  CK(nv.nvEncOpenEncodeSessionEx(&op, &enc));

  NV_ENC_CAPS_PARAM cp = {NV_ENC_CAPS_PARAM_VER};
  cp.capsToQuery = NV_ENC_CAPS_SUPPORT_MVHEVC_ENCODE;
  int mv = 0;
  CK(nv.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_HEVC_GUID, &cp, &mv));
  printf("NV_ENC_CAPS_SUPPORT_MVHEVC_ENCODE = %d\n", mv);
  if (!mv) {
    printf("RESULTADO: esta GPU NO puede codificar MV-HEVC con NVENC\n");
    nv.nvEncDestroyEncoder(enc);
    return 3;
  }

  // codificador de prueba: 1920x1080, 60 fps, dos vistas
  const uint32_t W = 1920, H = 1080, FPS = 60, FRAMES = 180;
  NV_ENC_PRESET_CONFIG pc = {NV_ENC_PRESET_CONFIG_VER, 0, {NV_ENC_CONFIG_VER}};
  CK(nv.nvEncGetEncodePresetConfigEx(enc, NV_ENC_CODEC_HEVC_GUID, NV_ENC_PRESET_P4_GUID,
                                     NV_ENC_TUNING_INFO_HIGH_QUALITY, &pc));
  NV_ENC_CONFIG cfg = pc.presetCfg;
  cfg.gopLength = FPS * 2;
  cfg.frameIntervalP = 1;
  cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
  cfg.rcParams.averageBitRate = 20000000;
  cfg.rcParams.enableLookahead = 0;
  cfg.encodeCodecConfig.hevcConfig.idrPeriod = cfg.gopLength;
  cfg.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
  cfg.encodeCodecConfig.hevcConfig.enableMVHEVC = 1;
  cfg.encodeCodecConfig.hevcConfig.numViews = 2;
  NV_ENC_INITIALIZE_PARAMS ip = {NV_ENC_INITIALIZE_PARAMS_VER};
  ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
  ip.presetGUID = NV_ENC_PRESET_P4_GUID;
  ip.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
  ip.encodeWidth = ip.darWidth = ip.maxEncodeWidth = W;
  ip.encodeHeight = ip.darHeight = ip.maxEncodeHeight = H;
  ip.frameRateNum = FPS;
  ip.frameRateDen = 1;
  ip.enablePTD = 1;
  ip.encodeConfig = &cfg;
  NVENCSTATUS is = nv.nvEncInitializeEncoder(enc, &ip);
  if (is != NV_ENC_SUCCESS) {
    printf("RESULTADO: el driver dice que sí, pero no acepta un codificador MV-HEVC (error %d)\n", int(is));
    nv.nvEncDestroyEncoder(enc);
    return 4;
  }

  // una entrada y una salida por vista: NVENC devuelve "necesito más" con la izquierda y entrega las
  // dos vistas del fotograma cuando recibe la derecha
  NV_ENC_CREATE_INPUT_BUFFER ib[2];
  NV_ENC_CREATE_BITSTREAM_BUFFER bb[2];
  for (int k = 0; k < 2; ++k) {
    ib[k] = {NV_ENC_CREATE_INPUT_BUFFER_VER};
    ib[k].width = W;
    ib[k].height = H;
    ib[k].bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    CK(nv.nvEncCreateInputBuffer(enc, &ib[k]));
    bb[k] = {NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
    CK(nv.nvEncCreateBitstreamBuffer(enc, &bb[k]));
  }

  FILE* out = fopen("mvhevc-test.h265", "wb");
  if (!out) {
    printf("No puedo crear mvhevc-test.h265\n");
    return 1;
  }
  size_t total[2] = {0, 0};
  bool pending0 = false;
  for (uint32_t f = 0; f < FRAMES; ++f)
    for (uint32_t view = 0; view < 2; ++view) {
      // imagen: barras verticales que se mueven; la vista derecha desplazada 24 px (profundidad)
      NV_ENC_LOCK_INPUT_BUFFER li = {NV_ENC_LOCK_INPUT_BUFFER_VER};
      li.inputBuffer = ib[view].inputBuffer;
      CK(nv.nvEncLockInputBuffer(enc, &li));
      uint8_t* y = (uint8_t*)li.bufferDataPtr;
      const uint32_t pitch = li.pitch;
      for (uint32_t r = 0; r < H; ++r)
        for (uint32_t c = 0; c < W; ++c) {
          const uint32_t x = c + f * 4 + (view ? 24 : 0);
          y[r * pitch + c] = ((x / 64) & 1) ? 200 : 40;
        }
      uint8_t* uv = y + pitch * H;
      for (uint32_t r = 0; r < H / 2; ++r) memset(uv + r * pitch, view ? 100 : 160, W);
      CK(nv.nvEncUnlockInputBuffer(enc, ib[view].inputBuffer));

      NV_ENC_PIC_PARAMS pp = {NV_ENC_PIC_PARAMS_VER};
      pp.inputBuffer = ib[view].inputBuffer;
      pp.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
      pp.inputWidth = W;
      pp.inputHeight = H;
      pp.inputPitch = pitch;
      pp.outputBitstream = bb[view].bitstreamBuffer;
      pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
      pp.inputTimeStamp = f;
      pp.codecPicParams.hevcPicParams.viewId = view;
      NVENCSTATUS es = nv.nvEncEncodePicture(enc, &pp);
      if (es == NV_ENC_ERR_NEED_MORE_INPUT) {
        if (view == 0) pending0 = true;
        continue;
      }
      if (es != NV_ENC_SUCCESS) {
        printf("RESULTADO: falla al codificar la vista %u del fotograma %u (error %d)\n", view, f, int(es));
        return 5;
      }
      // salida: las vistas pendientes, en orden (la izquierda primero)
      for (uint32_t k = (view == 1 && pending0) ? 0 : view; k <= view; ++k) {
        NV_ENC_LOCK_BITSTREAM lb = {NV_ENC_LOCK_BITSTREAM_VER};
        lb.outputBitstream = bb[k].bitstreamBuffer;
        CK(nv.nvEncLockBitstream(enc, &lb));
        fwrite(lb.bitstreamBufferPtr, 1, lb.bitstreamSizeInBytes, out);
        total[k] += lb.bitstreamSizeInBytes;
        CK(nv.nvEncUnlockBitstream(enc, bb[k].bitstreamBuffer));
      }
      pending0 = false;
    }
  NV_ENC_PIC_PARAMS eos = {NV_ENC_PIC_PARAMS_VER};
  eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
  nv.nvEncEncodePicture(enc, &eos);
  fclose(out);
  for (int k = 0; k < 2; ++k) {
    nv.nvEncDestroyInputBuffer(enc, ib[k].inputBuffer);
    nv.nvEncDestroyBitstreamBuffer(enc, bb[k].bitstreamBuffer);
  }
  nv.nvEncDestroyEncoder(enc);
  printf("Vista izquierda: %zu bytes, vista derecha: %zu bytes (%u fotogramas)\n", total[0], total[1], FRAMES);
  // unidades NAL por capa (0 = vista base / izquierda, 1 = vista derecha) y si hay VPS
  {
    FILE* in = fopen("mvhevc-test.h265", "rb");
    std::vector<uint8_t> d;
    if (in) {
      uint8_t buf[65536];
      size_t k;
      while ((k = fread(buf, 1, sizeof buf, in)) > 0) d.insert(d.end(), buf, buf + k);
      fclose(in);
    }
    int layer[2] = {0, 0}, vps = 0, other = 0;
    for (size_t i = 0; i + 4 < d.size(); ++i)
      if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
        const int type = (d[i + 3] >> 1) & 63, lid = ((d[i + 3] & 1) << 5) | (d[i + 4] >> 3);
        if (type == 32) ++vps;
        if (lid < 2) ++layer[lid];
        else ++other;
        i += 2;
      }
    printf("Unidades NAL: capa 0 (izquierda) %d, capa 1 (derecha) %d, otras %d, VPS %d\n", layer[0], layer[1], other,
           vps);
    if (!layer[0] || !layer[1] || !vps) {
      printf("RESULTADO: la GPU dice que sí, pero el archivo no tiene las dos vistas bien\n");
      return 6;
    }
  }
  printf("RESULTADO: esta GPU SÍ codifica MV-HEVC. Prueba guardada en mvhevc-test.h265\n");
  return 0;
}
