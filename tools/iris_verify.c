/*
 * iris_verify.c - Pure kernel32-only static import ARM64 Live Hardware Verification Tool
 * for WinQcomIris.sys (\\.\WinQcomIris) + WinQcomIrisMft.dll.
 */
#include <stdint.h>
#include <stddef.h>
#include "win_iris_ioctl.h"
#include "test_h264_128x128.h"

typedef uint32_t DWORD, ULONG, UINT32;
typedef uint16_t WCHAR;
typedef int32_t  BOOL, HRESULT;
typedef void    *HANDLE, *LPVOID;
#define WINAPI
#define DLLIMPORT __declspec(dllimport)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

typedef struct _GUID { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
typedef struct _MFT_REGISTER_TYPE_INFO { GUID guidMajorType; GUID guidSubtype; } MFT_REGISTER_TYPE_INFO;

DLLIMPORT HANDLE WINAPI CreateFileW(const WCHAR *, DWORD, DWORD, LPVOID, DWORD, DWORD, HANDLE);
DLLIMPORT BOOL   WINAPI WriteFile(HANDLE, const void *, DWORD, DWORD *, LPVOID);
DLLIMPORT BOOL   WINAPI CloseHandle(HANDLE);
DLLIMPORT BOOL   WINAPI DeviceIoControl(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, DWORD *, LPVOID);
DLLIMPORT DWORD  WINAPI GetLastError(void);
DLLIMPORT HANDLE WINAPI GetStdHandle(DWORD);
DLLIMPORT HANDLE WINAPI LoadLibraryW(const WCHAR *);
DLLIMPORT void  *WINAPI GetProcAddress(HANDLE, const char *);
DLLIMPORT void   WINAPI ExitProcess(UINT32);

typedef HRESULT (*PFN_CoInit)(LPVOID, DWORD);
typedef void    (*PFN_CoUninit)(void);
typedef HRESULT (*PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (*PFN_MFShutdown)(void);
typedef HRESULT (*PFN_MFTEnum)(GUID, UINT32, MFT_REGISTER_TYPE_INFO *, MFT_REGISTER_TYPE_INFO *, void *, GUID **, UINT32 *);
typedef void (*PFN_CoTaskMemFree)(void *);
typedef HRESULT (*PFN_DllReg)(void);

void *memset(void *d, int v, size_t n) { uint8_t *p=(uint8_t*)d; for(size_t i=0;i<n;i++) p[i]=(uint8_t)v; return d; }
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a=(uint8_t*)d; const uint8_t *b=(const uint8_t*)s; for(size_t i=0;i<n;i++) a[i]=b[i]; return d; }

static char g_log[8192];
static size_t g_pos = 0;

static void lg_str(const char *s) { while (s && *s && g_pos + 1 < sizeof(g_log)) g_log[g_pos++] = *s++; }
static void lg_u32(uint32_t v) {
    char tmp[16]; int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && g_pos + 1 < sizeof(g_log)) g_log[g_pos++] = tmp[--n];
}
static void lg_i32(int32_t v) {
    if (v < 0) { lg_str("-"); lg_u32((uint32_t)(-v)); }
    else lg_u32((uint32_t)v);
}
static void lg_hex32(uint32_t v) {
    static const char hx[] = "0123456789ABCDEF";
    lg_str("0x");
    for (int i = 7; i >= 0 && g_pos + 1 < sizeof(g_log); i--) g_log[g_pos++] = hx[(v >> (i * 4)) & 0xF];
}
static size_t g_flushed_stdout = 0;
static uint8_t g_io[262144];
static void flush_log(void) {
    HANDLE hout = GetStdHandle((DWORD)-11);
    if (hout && hout != INVALID_HANDLE_VALUE && g_pos > g_flushed_stdout) {
        DWORD wr = 0;
        WriteFile(hout, g_log + g_flushed_stdout, (DWORD)(g_pos - g_flushed_stdout), &wr, NULL);
        g_flushed_stdout = g_pos;
    }
    HANDLE lf = CreateFileW(L"C:\\Users\\Public\\iris_verify.log", 0x40000000U, 3U, NULL, 2U, 0x80U, NULL);
    if (lf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(lf, g_log, (DWORD)g_pos, &wr, NULL);
        CloseHandle(lf);
    }
}

/* MFTEnumEx counts unrelated system codecs as well. Inspect the CLSID returned
 * by MFTEnum so an installed software decoder cannot satisfy an Iris check. */
static int iris_registered(PFN_MFTEnum enumerate, PFN_CoTaskMemFree release,
                           GUID category, MFT_REGISTER_TYPE_INFO *type, BOOL encoder) {
    const GUID expected = { 0x7A85501DU, 0x3C14U, 0x4F90U,
                            {0xB2,0x17,0x53,0x48,0x45,0x4E,0x47,(uint8_t)(encoder ? 2 : 1)} };
    GUID *ids = NULL;
    UINT32 count = 0;
    HRESULT hr = enumerate(category, 0, encoder ? NULL : type, encoder ? type : NULL,
                           NULL, &ids, &count);
    if (hr < 0) return -1;
    int matched = 0;
    for (UINT32 i = 0; i < count; ++i) {
        size_t j = 0;
        while (j < sizeof(GUID) && ((const uint8_t *)&ids[i])[j] == ((const uint8_t *)&expected)[j]) ++j;
        if (j == sizeof(GUID)) ++matched;
    }
    release(ids);
    return matched;
}

static BOOL probe_dec_open(HANDLE h, uint32_t codec, const char *name, uint32_t mask) {
    WIN_IRIS_OPEN_REQ oreq = { codec, 1280U, 720U, 0U };
    WIN_IRIS_OPEN_RESP oresp;
    memset(&oresp, 0, sizeof(oresp));
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_IRIS_OPEN_SESSION, &oreq, sizeof(oreq), &oresp, sizeof(oresp), &ret, NULL);
    lg_str("DEC_PROBE "); lg_str(name);
    lg_str(" ok="); lg_u32(ok ? 1U : 0U);
    lg_str(" rc="); lg_i32(oresp.status);
    lg_str("\r\n");
    flush_log();
    if (!ok || ret < sizeof(oresp)) return 0;
    if (oresp.status == 0 && oresp.session_handle != 0U) {
        WIN_IRIS_CLOSE_REQ creq = { oresp.session_handle, 0U };
        return DeviceIoControl(h, IOCTL_IRIS_CLOSE_SESSION, &creq, sizeof(creq), NULL, 0, &ret, NULL) &&
               (mask & (1U << codec)) != 0;
    }
    return !(mask & (1U << codec)) && oresp.status == -95 && !oresp.session_handle;
}

static BOOL probe_enc(HANDLE h, uint32_t codec, const char *name) {
    BOOL encoded = 0;
    IRIS_ENC_CREATE_REQ creq = { codec, 128U, 128U, 30U, IRIS_ENC_CFG_PREPEND_SPSPPS };
    IRIS_ENC_CREATE_RESP cresp;
    memset(&cresp, 0, sizeof(cresp));
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_IRIS_CREATE_ENC_SESSION, &creq, sizeof(creq), &cresp, sizeof(cresp), &ret, NULL);
    lg_str("ENC_CREATE "); lg_str(name);
    lg_str(" ok="); lg_u32(ok ? 1U : 0U);
    lg_str(" rc="); lg_i32(cresp.status);
    lg_str(" h="); lg_u32(cresp.session_handle);
    lg_str(" stride="); lg_u32(cresp.aligned_stride);
    lg_str(" scan="); lg_u32(cresp.aligned_scanline);
    lg_str("\r\n");
    flush_log();
    if (!ok || ret < sizeof(cresp) || cresp.status != 0 || cresp.session_handle == 0U) return 0;

    IRIS_ENC_CONFIG_REQ cfg;
    IRIS_ENC_CONFIG_RESP cfgr;
    memset(&cfg, 0, sizeof(cfg));
    memset(&cfgr, 0, sizeof(cfgr));
    cfg.session_handle = cresp.session_handle;
    cfg.bitrate_bps    = 2000000U;
    cfg.bitrate_mode   = IRIS_ENC_RC_CBR;
    cfg.gop_p_frames   = 30U;
    cfg.profile        = IRIS_ENC_DEFAULT_PARAM;
    cfg.level          = IRIS_ENC_DEFAULT_PARAM;
    cfg.flags          = IRIS_ENC_CFG_PREPEND_SPSPPS;
    ok = DeviceIoControl(h, IOCTL_IRIS_ENC_CONFIGURE, &cfg, sizeof(cfg), &cfgr, sizeof(cfgr), &ret, NULL);
    lg_str("ENC_CFG "); lg_str(name);
    lg_str(" ok="); lg_u32(ok ? 1U : 0U);
    lg_str(" rc="); lg_i32(cfgr.status);
    lg_str("\r\n");
    flush_log();

    if (ok && ret >= sizeof(cfgr) && cfgr.status == 0) {
        const uint32_t nv12_sz = 128U * 128U * 3U / 2U;
        IRIS_ENC_SUBMIT_REQ *sreq = (IRIS_ENC_SUBMIT_REQ *)g_io;
        memset(sreq, 0, sizeof(*sreq));
        sreq->session_handle = cresp.session_handle;
        sreq->flags          = IRIS_ENC_FLAG_FORCE_KEYFRAME | IRIS_ENC_FLAG_DRAIN;
        sreq->timestamp_us   = 33333ULL;
        sreq->in_stride      = 128U;
        sreq->in_scanline    = 128U;
        sreq->in_bytes       = nv12_sz;
        uint8_t *yuv = g_io + sizeof(IRIS_ENC_SUBMIT_REQ);
        for (uint32_t i = 0; i < 128U * 128U; i++) yuv[i] = (uint8_t)(0x40U + (i & 0x3FU));
        for (uint32_t i = 128U * 128U; i < nv12_sz; i++) yuv[i] = 0x80U;
        ok = DeviceIoControl(h, IOCTL_IRIS_ENC_SUBMIT_FRAME,
                             g_io, (DWORD)(sizeof(IRIS_ENC_SUBMIT_REQ) + nv12_sz),
                             g_io, (DWORD)sizeof(g_io), &ret, NULL);
        IRIS_ENC_SUBMIT_RESP *sresp = (IRIS_ENC_SUBMIT_RESP *)g_io;
        const uint8_t *bs = g_io + sizeof(IRIS_ENC_SUBMIT_RESP);
        lg_str("ENC_SUBMIT "); lg_str(name);
        lg_str(" ok="); lg_u32(ok ? 1U : 0U);
        lg_str(" status="); lg_i32(sresp->status);
        lg_str(" out="); lg_u32(sresp->out_bytes);
        lg_str(" kf="); lg_u32(sresp->is_keyframe);
        if (ok && ret >= sizeof(*sresp) && !sresp->status && sresp->out_bytes >= 4U &&
            sresp->out_bytes <= ret - sizeof(*sresp)) {
            encoded = !bs[0] && !bs[1] && (bs[2] == 1 || (!bs[2] && bs[3] == 1));
            lg_str(" hdr=");
            lg_hex32(((uint32_t)bs[0] << 24) | ((uint32_t)bs[1] << 16) | ((uint32_t)bs[2] << 8) | bs[3]);
        }
        lg_str("\r\n");
        flush_log();
    }

    WIN_IRIS_CLOSE_REQ cl = { cresp.session_handle, 0U };
    return DeviceIoControl(h, IOCTL_IRIS_CLOSE_SESSION, &cl, sizeof(cl), NULL, 0, &ret, NULL) && encoded;
}

void mainCRTStartup(void) {
    uint32_t mask = 0;
    BOOL hardware = 0;
    lg_str("=== WinQcomIris Live Hardware Decode Verification ===\r\n");
    flush_log();

    HANDLE h = CreateFileW(L"\\\\.\\WinQcomIris", 0xC0000000U, 3U, NULL, 3U, 0x80U, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        lg_str("OPEN_DEV_FAIL err="); lg_u32(GetLastError()); lg_str("\r\n");
    } else {
        WIN_IRIS_INFO info;
        memset(&info, 0, sizeof(info));
        DWORD ret = 0;
        BOOL ok = DeviceIoControl(h, IOCTL_IRIS_GET_INFO, NULL, 0, &info, sizeof(info), &ret, NULL);
        lg_str("GET_INFO ok="); lg_u32(ok ? 1U : 0U);
        lg_str(" state="); lg_u32(info.core_state);
        lg_str(" codecs="); lg_hex32(info.codec_mask);
        lg_str(" init_rc="); lg_i32(info.init_rc);
        lg_str(" fw_rc="); lg_i32(info.fw_load_rc);
        lg_str(" vcc_fail="); lg_hex32(info.videocc_fail);
        lg_str(" scm_x0="); lg_hex32((uint32_t)info.scm_x0);
        lg_str(" scm_x1="); lg_hex32(info.scm_x1);
        lg_str(" rpmh="); lg_u32(info.rpmh_mask);
        lg_str(" bank="); lg_u32(info.smmu_bank);
        lg_str(" asid="); lg_u32(info.smmu_asid);
        lg_str(" bits="); lg_u32(info.output_bits);
        lg_str(" irqs="); lg_u32(info.irq_count);
        lg_str(" fw_ver="); lg_str(info.fw_version[0] ? info.fw_version : "(empty)");
        lg_str("\r\n");
        flush_log();

        if (ok && ret >= sizeof(info) && info.core_state == 2U && !info.init_rc && !info.fw_load_rc) {
            mask = info.codec_mask & WIN_IRIS_CODEC_MASK_ALL;
            WIN_IRIS_OPEN_REQ oreq = { WIN_IRIS_CODEC_H264, 128U, 128U, 0U };
            WIN_IRIS_OPEN_RESP oresp;
            memset(&oresp, 0, sizeof(oresp));
            ok = DeviceIoControl(h, IOCTL_IRIS_OPEN_SESSION, &oreq, sizeof(oreq), &oresp, sizeof(oresp), &ret, NULL);
            lg_str("OPEN_SESSION ok="); lg_u32(ok ? 1U : 0U);
            lg_str(" rc="); lg_i32(oresp.status);
            lg_str(" handle="); lg_u32(oresp.session_handle);
            lg_str(" out="); lg_u32(oresp.output_width); lg_str("x"); lg_u32(oresp.output_height);
            lg_str("\r\n");
            flush_log();

            if (ok && ret >= sizeof(oresp) && oresp.status == 0 && oresp.session_handle != 0U) {
                WIN_IRIS_DECODE_REQ *dreq = (WIN_IRIS_DECODE_REQ *)g_io;
                dreq->session_handle = oresp.session_handle;
                dreq->flags          = 1U;
                dreq->timestamp_us   = 33333ULL;
                dreq->in_bytes       = (uint32_t)sizeof(g_TestH264_128x128);
                dreq->reserved       = 0U;
                memcpy(g_io + sizeof(WIN_IRIS_DECODE_REQ), g_TestH264_128x128, sizeof(g_TestH264_128x128));

                ok = DeviceIoControl(h, IOCTL_IRIS_DECODE_FRAME,
                                     g_io, (DWORD)(sizeof(WIN_IRIS_DECODE_REQ) + sizeof(g_TestH264_128x128)),
                                     g_io, (DWORD)sizeof(g_io), &ret, NULL);
                WIN_IRIS_DECODE_RESP *dresp = (WIN_IRIS_DECODE_RESP *)g_io;
                lg_str("DECODE_H264 ok="); lg_u32(ok ? 1U : 0U);
                lg_str(" status="); lg_i32(dresp->status);
                lg_str(" out="); lg_u32(dresp->out_width); lg_str("x"); lg_u32(dresp->out_height);
                lg_str(" crop="); lg_u32(dresp->crop_width); lg_str("x"); lg_u32(dresp->crop_height);
                lg_str(" bytes="); lg_u32(dresp->out_bytes);
                lg_str(" depth="); lg_u32(dresp->bit_depth);
                lg_str(" pic="); lg_u32(dresp->picture_type);
                lg_str(" frames="); lg_u32(dresp->frames_decoded);
                lg_str(" irqs="); lg_u32(dresp->irq_count);
                lg_str("\r\n");

                if (ok && ret >= sizeof(*dresp) && !dresp->status &&
                    dresp->out_bytes <= ret - sizeof(*dresp) && dresp->out_bytes == 128U * 128U * 3U / 2U &&
                    dresp->out_width == 128U && dresp->out_height == 128U && dresp->frames_decoded) {
                    const uint8_t *pix = g_io + sizeof(WIN_IRIS_DECODE_RESP);
                    uint32_t fnv = 2166136261U, nonzero = 0U;
                    uint64_t y_sum = 0ULL;
                    uint32_t y_n = dresp->out_width * dresp->out_height;
                    if (y_n > dresp->out_bytes) y_n = dresp->out_bytes;
                    for (uint32_t i = 0; i < dresp->out_bytes; i++) {
                        fnv = (fnv ^ pix[i]) * 16777619U;
                        if (pix[i] != 0U) nonzero++;
                        if (i < y_n) y_sum += pix[i];
                    }
                    uint32_t y_avg = y_n ? (uint32_t)(y_sum / y_n) : 0U;
                    uint32_t u0 = (y_n + 1U < dresp->out_bytes) ? pix[y_n] : 0U;
                    uint32_t v0 = (y_n + 1U < dresp->out_bytes) ? pix[y_n + 1U] : 0U;
                    hardware = fnv == 0xE9C2BDC5U;
                    lg_str("NV12_VERIFY: nonzero="); lg_u32(nonzero);
                    lg_str("/"); lg_u32(dresp->out_bytes);
                    lg_str(" y_avg="); lg_u32(y_avg);
                    lg_str(" u0="); lg_u32(u0);
                    lg_str(" v0="); lg_u32(v0);
                    lg_str(" fnv="); lg_hex32(fnv);
                    lg_str("\r\n");
                }
                WIN_IRIS_CLOSE_REQ creq = { oresp.session_handle, 0U };
                if (!DeviceIoControl(h, IOCTL_IRIS_CLOSE_SESSION, &creq, sizeof(creq), NULL, 0, &ret, NULL)) hardware = 0;
            }
            if (!probe_dec_open(h, WIN_IRIS_CODEC_HEVC, "HEVC", mask)) hardware = 0;
            if (!probe_dec_open(h, WIN_IRIS_CODEC_VP9, "VP9", mask)) hardware = 0;
            if (!probe_dec_open(h, WIN_IRIS_CODEC_AV1, "AV1", mask)) hardware = 0;
            if (!probe_enc(h, IRIS_CODEC_H264, "H264")) hardware = 0;
            if (!probe_enc(h, IRIS_CODEC_HEVC, "HEVC")) hardware = 0;
        }
        CloseHandle(h);
    }
    flush_log();

    BOOL registered = 0;
    BOOL verified = 0;
    /* Dynamically load ole32 + mfplat + WinQcomIrisMft.dll so static loader NEVER fails! */
    HANDLE hOle = LoadLibraryW(L"ole32.dll");
    HANDLE hMf  = LoadLibraryW(L"mfplat.dll");
    if (hOle) {
        PFN_CoInit pInit = (PFN_CoInit)GetProcAddress(hOle, "CoInitializeEx");
        if (pInit) (void)pInit(NULL, 0U);
    }
    HANDLE hMft = LoadLibraryW(L"C:\\Windows\\System32\\WinQcomIrisMft.dll");
    if (hMft) {
        PFN_DllReg pReg = (PFN_DllReg)GetProcAddress(hMft, "DllRegisterServer");
        HRESULT rhr = pReg ? pReg() : (HRESULT)0x80004005L;
        registered = rhr >= 0;
        lg_str("MFT_REG hr="); lg_hex32((uint32_t)rhr); lg_str("\r\n");
    } else {
        lg_str("MFT_LOAD_FAIL err="); lg_u32(GetLastError()); lg_str("\r\n");
    }
    if (hMf) {
        PFN_MFStartup  pStart = (PFN_MFStartup)GetProcAddress(hMf, "MFStartup");
        PFN_MFShutdown pStop  = (PFN_MFShutdown)GetProcAddress(hMf, "MFShutdown");
        PFN_MFTEnum pEnum = (PFN_MFTEnum)GetProcAddress(hMf, "MFTEnum");
        PFN_CoTaskMemFree pFree = hOle ? (PFN_CoTaskMemFree)GetProcAddress(hOle, "CoTaskMemFree") : NULL;
        if (pStart && pEnum && pFree && pStart(0x00020070U, 0U) >= 0) {
            static const GUID kCat = { 0xD6C02D4BU, 0x6833U, 0x45B4U, {0x97,0x1A,0x05,0xA4,0xB0,0x4B,0xAB,0x91} };
            static const GUID kEnc = { 0xF79EAC7DU, 0xE545U, 0x4387U, {0xBD,0xEE,0xD6,0x47,0xD7,0xBD,0xE4,0x2A} };
            static const GUID kVid = { 0x73646976U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
            static const GUID kH264= { 0x34363248U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
            static const GUID kHEVC= { 0x43564548U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
            static const GUID kVP9 = { 0x30395056U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
            static const GUID kAV1 = { 0x31305641U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
            const GUID *codecs[4] = { &kH264, &kHEVC, &kVP9, &kAV1 };
            const char *names[4]  = { "H264", "HEVC", "VP9", "AV1" };
            verified = 1;
            for (int encoder = 0; encoder <= 1; ++encoder) {
                lg_str(encoder ? "IRIS_MFT_ENC:" : "IRIS_MFT_DEC:");
                for (int i = 0; i < (encoder ? 2 : 4); ++i) {
                    MFT_REGISTER_TYPE_INFO type = { kVid, *codecs[i] };
                    int count = iris_registered(pEnum, pFree, encoder ? kEnc : kCat, &type, encoder);
                    lg_str(" "); lg_str(names[i]); lg_str("="); lg_i32(count);
                    if (count != (encoder || (mask & (1U << i)) ? 1 : 0)) verified = 0;
                }
                lg_str("\r\n");
            }
            if (pStop) pStop();
        }
    }
    if (hOle) {
        PFN_CoUninit pUn = (PFN_CoUninit)GetProcAddress(hOle, "CoUninitialize");
        if (pUn) pUn();
    }
    lg_str(hardware ? "IRIS_HARDWARE=PASS" : "IRIS_HARDWARE=FAIL");
    lg_str(registered && verified ? " IRIS_MFT=PASS\r\n" : " IRIS_MFT=FAIL\r\n");
    flush_log();
    ExitProcess((hardware ? 0U : 1U) | (registered && verified ? 0U : 2U));
}
