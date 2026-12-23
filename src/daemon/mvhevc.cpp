// gamestream - codificador MV-HEVC con NVENC (API 13.1). Ver mvhevc.h.
//
// Cómo hay que darle los fotogramas a NVENC (comprobado con tools/mvhevc-probe):
//   * enableMVHEVC = 1, numViews = 2, y sólo con NV_ENC_TUNING_INFO_HIGH_QUALITY,
//     sin lookahead ni dos pasadas;
//   * cada fotograma se codifica dos veces, una por vista (hevcPicParams.viewId);
//   * cada vista con su propia superficie y su propio búfer de salida: la vista 0
//     devuelve NV_ENC_ERR_NEED_MORE_INPUT y su resultado sale al codificar la 1;
//   * se leen las salidas en orden (vista 0 y luego vista 1) y juntas son la
//     unidad de acceso.
#include "mvhevc.h"

#include <dlfcn.h>

#include <cstdio>
#include <cstring>

#include "nvEncodeAPI.h"   // third_party/nvenc13 (API 13.1)

static_assert(NVENCAPI_MAJOR_VERSION == 13, "mvhevc.cpp tiene que compilarse con third_party/nvenc13");

struct MvHevcEnc::Impl {
    MvHevcCuda cu;
    void* lib = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fl{};
    void* enc = nullptr;
    int w = 0, h = 0;
    uint64_t sbs = 0;       // fotograma lado a lado (para las superposiciones)
    size_t sbsPitch = 0;
    uint64_t view[2] = {0, 0};
    size_t viewPitch[2] = {0, 0};
    NV_ENC_REGISTERED_PTR reg[2] = {nullptr, nullptr};
    NV_ENC_OUTPUT_PTR bs[2] = {nullptr, nullptr};
    uint32_t frame = 0;
};

MvHevcEnc::MvHevcEnc() : p_(new Impl) {}
MvHevcEnc::~MvHevcEnc() { close(); }

static GUID presetGuid(const std::string& p) {
    if (p == "p1") return NV_ENC_PRESET_P1_GUID;
    if (p == "p2") return NV_ENC_PRESET_P2_GUID;
    if (p == "p3") return NV_ENC_PRESET_P3_GUID;
    if (p == "p5") return NV_ENC_PRESET_P5_GUID;
    if (p == "p6") return NV_ENC_PRESET_P6_GUID;
    if (p == "p7") return NV_ENC_PRESET_P7_GUID;
    return NV_ENC_PRESET_P4_GUID;
}

bool MvHevcEnc::open(const MvHevcCuda& cu, int eyeW, int h, uint32_t fps, int bitrateKbps, int keyintSec,
                     const std::string& preset) {
    close();
    Impl& d = *p_;
    d.cu = cu;
    d.w = eyeW;
    d.h = h;
    auto fail = [&](const std::string& m) {
        err_ = m;
        if (d.cu.log) d.cu.log(("MV-HEVC: " + m).c_str());
        return false;
    };
    auto nverr = [&](NVENCSTATUS st, const char* what) {
        const char* m = d.enc && d.fl.nvEncGetLastErrorString ? d.fl.nvEncGetLastErrorString(d.enc) : "";
        char b[512];
        snprintf(b, sizeof b, "%s: error NVENC %d %s", what, (int)st, m ? m : "");
        return fail(b);
    };

    d.lib = dlopen("libnvidia-encode.so.1", RTLD_NOW);
    if (!d.lib) return fail("no se pudo cargar libnvidia-encode.so.1");
    auto getMax = (NVENCSTATUS(NVENCAPI*)(uint32_t*))dlsym(d.lib, "NvEncodeAPIGetMaxSupportedVersion");
    auto create = (NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*))dlsym(d.lib, "NvEncodeAPICreateInstance");
    if (!getMax || !create) return fail("libnvidia-encode incompleta");
    uint32_t maxv = 0;
    getMax(&maxv);
    const uint32_t need = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (maxv < need) {
        char b[160];
        snprintf(b, sizeof b, "el driver admite la API NVENC %u.%u y hace falta la %u.%u (driver NVIDIA más nuevo)",
                 maxv >> 4, maxv & 15, need >> 4, need & 15);
        return fail(b);
    }
    d.fl = {};
    d.fl.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create(&d.fl) != NV_ENC_SUCCESS) return fail("NvEncodeAPICreateInstance falló");

    d.cu.push();
    bool ok = [&]() -> bool {
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{};
        op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        op.device = d.cu.ctx;
        op.apiVersion = NVENCAPI_VERSION;
        NVENCSTATUS st = d.fl.nvEncOpenEncodeSessionEx(&op, &d.enc);
        if (st != NV_ENC_SUCCESS) { d.enc = nullptr; return nverr(st, "abrir sesión"); }

        NV_ENC_CAPS_PARAM cp{};
        cp.version = NV_ENC_CAPS_PARAM_VER;
        cp.capsToQuery = NV_ENC_CAPS_SUPPORT_MVHEVC_ENCODE;
        int mv = 0;
        if (d.fl.nvEncGetEncodeCaps(d.enc, NV_ENC_CODEC_HEVC_GUID, &cp, &mv) != NV_ENC_SUCCESS || !mv)
            return fail("esta GPU no codifica MV-HEVC (hace falta una RTX 30 o más nueva)");

        const GUID pg = presetGuid(preset);
        NV_ENC_PRESET_CONFIG pc{};
        pc.version = NV_ENC_PRESET_CONFIG_VER;
        pc.presetCfg.version = NV_ENC_CONFIG_VER;
        st = d.fl.nvEncGetEncodePresetConfigEx(d.enc, NV_ENC_CODEC_HEVC_GUID, pg, NV_ENC_TUNING_INFO_HIGH_QUALITY, &pc);
        if (st != NV_ENC_SUCCESS) return nverr(st, "preset");
        NV_ENC_CONFIG c = pc.presetCfg;
        const uint32_t gop = fps * (keyintSec > 0 ? keyintSec : 2);
        const uint32_t bps = (uint32_t)bitrateKbps * 1000;
        c.gopLength = gop;
        c.frameIntervalP = 1;   // sin B-frames
        c.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        c.rcParams.averageBitRate = bps;
        c.rcParams.maxBitRate = bps;
        c.rcParams.vbvBufferSize = bps;
        c.rcParams.vbvInitialDelay = bps;
        c.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;   // MV-HEVC no admite dos pasadas
        c.rcParams.enableLookahead = 0;
        c.rcParams.enableTemporalAQ = 0;
        auto& hc = c.encodeCodecConfig.hevcConfig;
        hc.idrPeriod = gop;
        hc.repeatSPSPPS = 1;   // cada IDR lleva VPS/SPS/PPS de las dos capas
        hc.enableMVHEVC = 1;
        hc.numViews = 2;
        auto& v = hc.hevcVUIParameters;   // NVENC convierte BGRA->YUV con BT.601 en rango limitado
        v.videoSignalTypePresentFlag = 1;
        v.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        v.videoFullRangeFlag = 0;
        v.colourDescriptionPresentFlag = 1;
        v.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        v.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        v.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT470BG;

        NV_ENC_INITIALIZE_PARAMS ip{};
        ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
        ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
        ip.presetGUID = pg;
        ip.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
        ip.encodeWidth = ip.darWidth = ip.maxEncodeWidth = (uint32_t)d.w;
        ip.encodeHeight = ip.darHeight = ip.maxEncodeHeight = (uint32_t)d.h;
        ip.frameRateNum = fps;
        ip.frameRateDen = 1;
        ip.enablePTD = 1;
        ip.encodeConfig = &c;
        st = d.fl.nvEncInitializeEncoder(d.enc, &ip);
        if (st != NV_ENC_SUCCESS) return nverr(st, "inicializar el codificador MV-HEVC");

        if (!d.cu.alloc(&d.sbs, &d.sbsPitch, (size_t)d.w * 8, (size_t)d.h)) return fail("sin memoria de vídeo");
        for (int k = 0; k < 2; k++) {
            NV_ENC_CREATE_BITSTREAM_BUFFER cb{};
            cb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
            st = d.fl.nvEncCreateBitstreamBuffer(d.enc, &cb);
            if (st != NV_ENC_SUCCESS) return nverr(st, "bitstream");
            d.bs[k] = cb.bitstreamBuffer;
            if (!d.cu.alloc(&d.view[k], &d.viewPitch[k], (size_t)d.w * 4, (size_t)d.h)) return fail("sin memoria de vídeo");
            NV_ENC_REGISTER_RESOURCE rr{};
            rr.version = NV_ENC_REGISTER_RESOURCE_VER;
            rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
            rr.width = (uint32_t)d.w;
            rr.height = (uint32_t)d.h;
            rr.pitch = (uint32_t)d.viewPitch[k];
            rr.resourceToRegister = (void*)(uintptr_t)d.view[k];
            rr.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;   // en memoria: B,G,R,A
            rr.bufferUsage = NV_ENC_INPUT_IMAGE;
            st = d.fl.nvEncRegisterResource(d.enc, &rr);
            if (st != NV_ENC_SUCCESS) return nverr(st, "registrar superficie");
            d.reg[k] = rr.registeredResource;
        }
        return true;
    }();
    d.cu.pop();
    if (!ok) close();
    return ok;
}

void MvHevcEnc::upload(uint64_t src, size_t pitch, const std::function<void(uint64_t, size_t, int, int)>& overlay) {
    Impl& d = *p_;
    if (!d.enc) return;
    d.cu.push();
    d.cu.copy(d.sbs, d.sbsPitch, src, pitch, (size_t)d.w * 8, (size_t)d.h);
    if (overlay) overlay(d.sbs, d.sbsPitch, d.w * 2, d.h);   // la cámara en los dos ojos (NO QUITAR)
    for (int k = 0; k < 2; k++)
        d.cu.copy(d.view[k], d.viewPitch[k], d.sbs + (uint64_t)k * d.w * 4, d.sbsPitch, (size_t)d.w * 4, (size_t)d.h);
    d.cu.pop();
}

bool MvHevcEnc::encode(int64_t ptsUs, std::vector<uint8_t>& out, bool& key) {
    Impl& d = *p_;
    out.clear();
    key = false;
    if (!d.enc) return false;
    d.cu.push();
    bool ok = true;
    NV_ENC_MAP_INPUT_RESOURCE mr[2]{};
    int mapped = 0;
    auto bad = [&](NVENCSTATUS st, const char* what) {
        const char* m = d.fl.nvEncGetLastErrorString ? d.fl.nvEncGetLastErrorString(d.enc) : "";
        char b[256];
        snprintf(b, sizeof b, "MV-HEVC %s: error NVENC %d %s", what, (int)st, m ? m : "");
        err_ = b;
        if (d.cu.log) d.cu.log(b);
        ok = false;
    };
    bool have[2] = {false, false};
    for (int k = 0; k < 2 && ok; k++) {
        mr[k].version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mr[k].registeredResource = d.reg[k];
        NVENCSTATUS st = d.fl.nvEncMapInputResource(d.enc, &mr[k]);
        if (st != NV_ENC_SUCCESS) { bad(st, "map"); break; }
        mapped = k + 1;
        NV_ENC_PIC_PARAMS pp{};
        pp.version = NV_ENC_PIC_PARAMS_VER;
        pp.inputWidth = (uint32_t)d.w;
        pp.inputHeight = (uint32_t)d.h;
        pp.inputPitch = (uint32_t)d.viewPitch[k];
        pp.inputBuffer = mr[k].mappedResource;
        pp.bufferFmt = mr[k].mappedBufferFmt;
        pp.outputBitstream = d.bs[k];
        pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pp.inputTimeStamp = (uint64_t)ptsUs;
        pp.frameIdx = d.frame;
        pp.codecPicParams.hevcPicParams.viewId = (uint32_t)k;
        st = d.fl.nvEncEncodePicture(d.enc, &pp);
        if (st == NV_ENC_SUCCESS) {
            have[k] = true;
            if (k == 1) have[0] = true;   // la vista 0 sale con la 1
        } else if (st == NV_ENC_ERR_NEED_MORE_INPUT) {
            // normal en la vista 0
        } else {
            bad(st, "codificar");
        }
    }
    d.frame++;
    if (ok) {
        for (int k = 0; k < 2; k++) {
            if (!have[k]) continue;
            NV_ENC_LOCK_BITSTREAM lb{};
            lb.version = NV_ENC_LOCK_BITSTREAM_VER;
            lb.outputBitstream = d.bs[k];
            NVENCSTATUS st = d.fl.nvEncLockBitstream(d.enc, &lb);
            if (st != NV_ENC_SUCCESS) { bad(st, "lock"); break; }
            const uint8_t* b = (const uint8_t*)lb.bitstreamBufferPtr;
            out.insert(out.end(), b, b + lb.bitstreamSizeInBytes);
            if (k == 0) key = lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I;
            d.fl.nvEncUnlockBitstream(d.enc, d.bs[k]);
        }
        if (!ok) out.clear();
    }
    for (int k = 0; k < mapped; k++) d.fl.nvEncUnmapInputResource(d.enc, mr[k].mappedResource);
    d.cu.pop();
    return ok;
}

void MvHevcEnc::close() {
    Impl& d = *p_;
    if (d.enc) {
        d.cu.push();
        for (int k = 0; k < 2; k++) {
            if (d.reg[k]) d.fl.nvEncUnregisterResource(d.enc, d.reg[k]);
            if (d.bs[k]) d.fl.nvEncDestroyBitstreamBuffer(d.enc, d.bs[k]);
        }
        d.fl.nvEncDestroyEncoder(d.enc);
        d.cu.pop();
    }
    if (d.cu.free) {
        if (d.cu.push) d.cu.push();
        for (int k = 0; k < 2; k++)
            if (d.view[k]) d.cu.free(d.view[k]);
        if (d.sbs) d.cu.free(d.sbs);
        if (d.cu.pop) d.cu.pop();
    }
    d.enc = nullptr;
    for (int k = 0; k < 2; k++) { d.reg[k] = nullptr; d.bs[k] = nullptr; d.view[k] = 0; }
    d.sbs = 0;
    d.frame = 0;
    if (d.lib) { dlclose(d.lib); d.lib = nullptr; }
}
