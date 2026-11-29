/*
 * WinQcomIrisMft.c - Native Windows 11 ARM64 Media Foundation Hardware Video Decoder & Encoder MFT
 * + D3D11VA Hardware Video Decoder Bridge backed by QcomIris.sys (\\.\QcomIris, SM8550 Iris v3 VPU).
 *
 * Implements:
 *   1. Decoder MFT (CLSID_QcomIrisH264Decoder / MFT_CATEGORY_VIDEO_DECODER): H.264, HEVC, VP9, AV1 -> NV12 / P010
 *   2. Encoder MFT (CLSID_QcomIrisH264Encoder / MFT_CATEGORY_VIDEO_ENCODER): NV12 -> H.264 / HEVC Annex-B
 *   3. D3D11VA Bridge (QcomIrisD3d11Va.h): ID3D11VideoDevice / ID3D11VideoDecoder / ID3D11VideoContext
 * Zero-CRT freestanding ARM64 Windows DLL (cross-compiled cleanly with Clang + lld-link).
 */
#include <stdint.h>
#include <stddef.h>
#include "win_iris_ioctl.h"
#include "iris_bitstream_norm.h"

#ifdef WIN_IRIS_MFT_HOST_TEST
/* Host test build stubs Win32/MF types & device I/O so ASan+UBSan verifies the exact MFT logic! */
#include <stdlib.h>
#include <string.h>
typedef int32_t  HRESULT;
typedef uint32_t DWORD, ULONG, UINT32;
typedef uint16_t WORD, WCHAR;
typedef uint8_t  BYTE;
typedef int32_t  BOOL;
typedef int64_t  LONGLONG;
typedef uint64_t UINT64;
typedef void    *HANDLE, *LPVOID, *HMODULE;
#define WINAPI
#define STDAPI HRESULT
#define S_OK            ((HRESULT)0x00000000L)
#define S_FALSE         ((HRESULT)0x00000001L)
#define E_NOTIMPL       ((HRESULT)0x80004001L)
#define E_NOINTERFACE   ((HRESULT)0x80004002L)
#define E_POINTER       ((HRESULT)0x80004003L)
#define E_FAIL          ((HRESULT)0x80004005L)
#define E_OUTOFMEMORY   ((HRESULT)0x8007000EL)
#define E_INVALIDARG    ((HRESULT)0x80070057L)
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111L)
#define MF_E_TRANSFORM_TYPE_NOT_SET          ((HRESULT)0xC00D6D60L)
#define MF_E_TRANSFORM_NEED_MORE_INPUT       ((HRESULT)0xC00D6D72L)
#define MF_E_NO_MORE_TYPES                   ((HRESULT)0xC00D36B9L)
#define MF_E_INVALIDSTREAMNUMBER             ((HRESULT)0xC00D36B3L)
#define MF_E_INVALIDMEDIATYPE                ((HRESULT)0xC00D36B4L)
#define MF_E_NOTACCEPTING                    ((HRESULT)0xC00D36B5L)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

typedef struct _GUID { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
#define REFGUID const GUID *
#define REFIID  const GUID *
#define REFCLSID const GUID *

extern HANDLE mock_iris_open(void);
extern void   mock_iris_close(HANDLE h);
extern BOOL   mock_iris_ioctl(HANDLE h, DWORD code, void *inb, DWORD inl, void *outb, DWORD outl, DWORD *ret);
static inline void *mft_alloc(size_t n) { return calloc(1, n); }
static inline void  mft_free(void *p) { free(p); }
static inline HANDLE mft_dev_open(void) { return mock_iris_open(); }
static inline void   mft_dev_close(HANDLE h) { mock_iris_close(h); }
static inline BOOL   mft_dev_ioctl(HANDLE h, DWORD c, void *ib, DWORD il, void *ob, DWORD ol, DWORD *r) {
    return mock_iris_ioctl(h, c, ib, il, ob, ol, r);
}
#else
/* Native ARM64 Windows DLL imports */
typedef int32_t  HRESULT;
typedef uint32_t DWORD, ULONG, UINT32;
typedef uint16_t WORD, WCHAR;
typedef uint8_t  BYTE;
typedef int32_t  BOOL;
typedef int64_t  LONGLONG;
typedef uint64_t UINT64;
typedef void    *HANDLE, *LPVOID, *HMODULE;
#define WINAPI
#define STDAPI __declspec(dllexport) HRESULT
#define DLLIMPORT __declspec(dllimport)
#define S_OK            ((HRESULT)0x00000000L)
#define S_FALSE         ((HRESULT)0x00000001L)
#define E_NOTIMPL       ((HRESULT)0x80004001L)
#define E_NOINTERFACE   ((HRESULT)0x80004002L)
#define E_POINTER       ((HRESULT)0x80004003L)
#define E_FAIL          ((HRESULT)0x80004005L)
#define E_OUTOFMEMORY   ((HRESULT)0x8007000EL)
#define E_INVALIDARG    ((HRESULT)0x80070057L)
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111L)
#define MF_E_TRANSFORM_TYPE_NOT_SET          ((HRESULT)0xC00D6D60L)
#define MF_E_TRANSFORM_NEED_MORE_INPUT       ((HRESULT)0xC00D6D72L)
#define MF_E_NO_MORE_TYPES                   ((HRESULT)0xC00D36B9L)
#define MF_E_INVALIDSTREAMNUMBER             ((HRESULT)0xC00D36B3L)
#define MF_E_INVALIDMEDIATYPE                ((HRESULT)0xC00D36B4L)
#define MF_E_NOTACCEPTING                    ((HRESULT)0xC00D36B5L)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

typedef struct _GUID { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
#define REFGUID const GUID *
#define REFIID  const GUID *
#define REFCLSID const GUID *

DLLIMPORT HANDLE WINAPI GetProcessHeap(void);
DLLIMPORT LPVOID WINAPI HeapAlloc(HANDLE hHeap, DWORD dwFlags, size_t dwBytes);
DLLIMPORT BOOL   WINAPI HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem);
DLLIMPORT HANDLE WINAPI CreateFileW(const WCHAR *lpFileName, DWORD dwAccess, DWORD dwShare, LPVOID lpSec, DWORD dwDisp, DWORD dwFlags, HANDLE hTpl);
DLLIMPORT BOOL   WINAPI CloseHandle(HANDLE hObject);
DLLIMPORT BOOL   WINAPI DeviceIoControl(HANDLE hDev, DWORD dwCode, LPVOID lpIn, DWORD nIn, LPVOID lpOut, DWORD nOut, DWORD *lpRet, LPVOID lpOvl);
DLLIMPORT DWORD  WINAPI GetModuleFileNameW(HMODULE hMod, WCHAR *lpBuf, DWORD nSize);
DLLIMPORT HANDLE WINAPI LoadLibraryW(const WCHAR *lpLibFileName);
DLLIMPORT void  *WINAPI GetProcAddress(HANDLE hModule, const char *lpProcName);

typedef struct _MFT_REGISTER_TYPE_INFO { GUID guidMajorType; GUID guidSubtype; } MFT_REGISTER_TYPE_INFO;
typedef int32_t (*PFN_RegCreateKeyExW)(HANDLE, const WCHAR *, DWORD, WCHAR *, DWORD, DWORD, LPVOID, HANDLE *, DWORD *);
typedef int32_t (*PFN_RegSetValueExW)(HANDLE, const WCHAR *, DWORD, DWORD, const BYTE *, DWORD);
typedef int32_t (*PFN_RegCloseKey)(HANDLE);
typedef HRESULT (*PFN_MFCreateMediaType)(void **);
typedef HRESULT (*PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (*PFN_MFShutdown)(void);
typedef HRESULT (*PFN_MFTRegister)(GUID, GUID, WCHAR *, UINT32, UINT32, MFT_REGISTER_TYPE_INFO *, UINT32, MFT_REGISTER_TYPE_INFO *, void *);
typedef HRESULT (*PFN_MFTUnregister)(GUID);

static HMODULE g_DllInst = NULL;
static HANDLE  g_hMfPlat = NULL;
static HANDLE  g_hAdvapi = NULL;
static PFN_MFCreateMediaType dyn_MFCreateMediaType(void) {
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    return g_hMfPlat ? (PFN_MFCreateMediaType)GetProcAddress(g_hMfPlat, "MFCreateMediaType") : NULL;
}
#ifndef __MINGW32__
void *memset(void *d, int v, size_t n) { uint8_t *p=(uint8_t*)d; for(size_t i=0;i<n;i++) p[i]=(uint8_t)v; return d; }
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a=(uint8_t*)d; const uint8_t *b=(const uint8_t*)s; for(size_t i=0;i<n;i++) a[i]=b[i]; return d; }
#else
#include <string.h>
#endif

static inline void *mft_alloc(size_t n) { return HeapAlloc(GetProcessHeap(), 0x00000008U /* HEAP_ZERO_MEMORY */, n); }
static inline void  mft_free(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static inline HANDLE mft_dev_open(void) {
    HANDLE h = CreateFileW(QCOM_IRIS_DEVICE_PATH, 0xC0000000U, 3U, NULL, 3U, 0x80U, NULL);
    if (!h || h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(QCOM_IRIS_LEGACY_DEVICE_PATH, 0xC0000000U, 3U, NULL, 3U, 0x80U, NULL);
    }
    return h;
}
static inline void mft_dev_close(HANDLE h) { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
static inline BOOL mft_dev_ioctl(HANDLE h, DWORD c, void *ib, DWORD il, void *ob, DWORD ol, DWORD *r) {
    return DeviceIoControl(h, c, ib, il, ob, ol, r, NULL);
}
#endif

/* ---- Well-Known Media Foundation & QcomIris GUIDs ---- */
/* CLSID_QcomIrisH264Decoder (legacy alias CLSID_WinQcomIrisMft) = {7A85501D-3C14-4F90-B217-5348454E4701} */
static const GUID CLSID_QcomIrisH264Decoder = { 0x7A85501DU, 0x3C14U, 0x4F90U, {0xB2,0x17,0x53,0x48,0x45,0x4E,0x47,0x01} };
#define CLSID_WinQcomIrisMft CLSID_QcomIrisH264Decoder
/* CLSID_QcomIrisH264Encoder = {7A85501D-3C14-4F90-B217-5348454E4702} */
static const GUID CLSID_QcomIrisH264Encoder = { 0x7A85501DU, 0x3C14U, 0x4F90U, {0xB2,0x17,0x53,0x48,0x45,0x4E,0x47,0x02} };

static const GUID IID_IUnknown_g       = { 0x00000000U, 0x0000U, 0x0000U, {0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46} };
static const GUID IID_IClassFactory_g  = { 0x00000001U, 0x0000U, 0x0000U, {0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46} };
static const GUID IID_IMFTransform_g   = { 0xBF94C121U, 0x5B05U, 0x4E6FU, {0x80,0x00,0xBA,0x59,0x89,0x61,0x41,0x4D} };

static const GUID MFT_CATEGORY_VIDEO_DECODER_g = { 0xD6C02D4BU, 0x6833U, 0x45B4U, {0x97,0x1A,0x05,0xA4,0xB0,0x4B,0xAB,0x91} };
static const GUID MFT_CATEGORY_VIDEO_ENCODER_g = { 0xF79EAC7DU, 0xE545U, 0x4387U, {0xBD,0xEE,0xD6,0x47,0xD7,0xBD,0xE4,0x2A} };
static const GUID MFMediaType_Video_g          = { 0x73646976U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_H264_g         = { 0x34363248U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_HEVC_g         = { 0x43564548U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_VP90_g         = { 0x30395056U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_AV1_g          = { 0x31305641U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_NV12_g         = { 0x3231564EU, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_P010_g         = { 0x30313050U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

static const GUID MF_MT_MAJOR_TYPE_g           = { 0x48EBA18EU, 0xF8C9U, 0x4687U, {0xBF,0x11,0x0A,0x74,0xC9,0xF9,0x6A,0x8F} };
static const GUID MF_MT_SUBTYPE_g              = { 0xF7E34C9AU, 0x42E8U, 0x4714U, {0xB7,0x4B,0xCB,0x29,0xD7,0x2C,0x35,0xE5} };
static const GUID MF_MT_FRAME_SIZE_g           = { 0x1652C33DU, 0xD6B2U, 0x4012U, {0xB8,0x34,0x72,0x03,0x08,0x49,0xA3,0x7D} };
static const GUID MF_MT_DEFAULT_STRIDE_g       = { 0x644B4E48U, 0x1E02U, 0x4516U, {0xB0,0xEB,0xC0,0x1C,0xA9,0xD4,0x9A,0xC6} };
static const GUID MF_MT_AVG_BITRATE_g          = { 0x20332624U, 0xFB0DU, 0x4D9EU, {0xBD,0x0D,0xCB,0xF6,0x78,0x6C,0x10,0x2E} };
static const GUID MF_MT_FRAME_RATE_g           = { 0xC459A2E8U, 0x3D2CU, 0x4E44U, {0xB1,0x32,0xFE,0xE5,0x15,0x6C,0x7B,0xB0} };
static const GUID MF_MT_MPEG2_PROFILE_g        = { 0xAD76A80BU, 0x2D5CU, 0x4E0BU, {0xB3,0x75,0x64,0xE5,0x20,0x13,0x70,0x36} };
static const GUID MF_MT_MPEG2_LEVEL_g          = { 0x96F66574U, 0x11C5U, 0x4015U, {0x86,0x66,0xBF,0xF5,0x16,0x43,0x6D,0xA7} };
static const GUID MFSampleExtension_CleanPoint_g = { 0x9CDF01D8U, 0xA0F0U, 0x43BAU, {0xB0,0x77,0xEA,0xA0,0x6C,0xBD,0x72,0x8A} };

static int guid_eq(const GUID *a, const GUID *b) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (size_t i = 0; i < sizeof(GUID); i++) if (p[i] != q[i]) return 0;
    return 1;
}

/* Minimal COM interface vtable layouts for IMFMediaType / IMFSample / IMFMediaBuffer */
typedef struct IMFAttributesVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *GetItem)(void *, REFGUID, void *);
    HRESULT (WINAPI *GetItemType)(void *, REFGUID, DWORD *);
    HRESULT (WINAPI *CompareItem)(void *, REFGUID, void *, BOOL *);
    HRESULT (WINAPI *Compare)(void *, void *, DWORD, BOOL *);
    HRESULT (WINAPI *GetUINT32)(void *, REFGUID, UINT32 *);
    HRESULT (WINAPI *GetUINT64)(void *, REFGUID, UINT64 *);
    HRESULT (WINAPI *GetDouble)(void *, REFGUID, double *);
    HRESULT (WINAPI *GetGUID)(void *, REFGUID, GUID *);
    void   *pad1[10];
    HRESULT (WINAPI *SetUINT32)(void *, REFGUID, UINT32);
    HRESULT (WINAPI *SetUINT64)(void *, REFGUID, UINT64);
    HRESULT (WINAPI *SetDouble)(void *, REFGUID, double);
    HRESULT (WINAPI *SetGUID)(void *, REFGUID, REFGUID);
} IMFAttributesVtbl;
typedef struct IMFMediaType { IMFAttributesVtbl *lpVtbl; } IMFMediaType;

typedef struct IMFMediaBufferVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *Lock)(void *, BYTE **, DWORD *, DWORD *);
    HRESULT (WINAPI *Unlock)(void *);
    HRESULT (WINAPI *GetCurrentLength)(void *, DWORD *);
    HRESULT (WINAPI *SetCurrentLength)(void *, DWORD);
    HRESULT (WINAPI *GetMaxLength)(void *, DWORD *);
} IMFMediaBufferVtbl;
typedef struct IMFMediaBuffer { IMFMediaBufferVtbl *lpVtbl; } IMFMediaBuffer;

typedef struct IMFSampleVtbl {
    /* First 33 slots = IMFAttributes (3 IUnknown + 30 IMFAttributes) */
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    void   *attr_pad0[4];                                    /* slots 3..6 */
    HRESULT (WINAPI *GetUINT32)(void *, REFGUID, UINT32 *);  /* slot 7 */
    void   *attr_pad1[13];                                   /* slots 8..20 */
    HRESULT (WINAPI *SetUINT32)(void *, REFGUID, UINT32);    /* slot 21 */
    void   *attr_pad2[11];                                   /* slots 22..32 */
    HRESULT (WINAPI *GetSampleFlags)(void *, DWORD *);
    HRESULT (WINAPI *SetSampleFlags)(void *, DWORD);
    HRESULT (WINAPI *GetSampleTime)(void *, LONGLONG *);
    HRESULT (WINAPI *SetSampleTime)(void *, LONGLONG);
    HRESULT (WINAPI *GetSampleDuration)(void *, LONGLONG *);
    HRESULT (WINAPI *SetSampleDuration)(void *, LONGLONG);
    HRESULT (WINAPI *GetBufferCount)(void *, DWORD *);
    HRESULT (WINAPI *GetBufferByIndex)(void *, DWORD, IMFMediaBuffer **);
    HRESULT (WINAPI *ConvertToContiguousBuffer)(void *, IMFMediaBuffer **);
    HRESULT (WINAPI *AddBuffer)(void *, IMFMediaBuffer *);
} IMFSampleVtbl;
typedef struct IMFSample { IMFSampleVtbl *lpVtbl; } IMFSample;

typedef struct _MFT_INPUT_STREAM_INFO  { LONGLONG hnsMaxLatency; DWORD dwFlags; DWORD cbSize; DWORD cbMaxLookahead; DWORD cbAlignment; } MFT_INPUT_STREAM_INFO;
typedef struct _MFT_OUTPUT_STREAM_INFO { DWORD dwFlags; DWORD cbSize; DWORD cbAlignment; } MFT_OUTPUT_STREAM_INFO;
typedef struct _MFT_OUTPUT_DATA_BUFFER { DWORD dwStreamID; IMFSample *pSample; DWORD dwStatus; void *pEvents; } MFT_OUTPUT_DATA_BUFFER;

typedef struct IMFTransformVtbl IMFTransformVtbl;
typedef struct IrisMft {
    const IMFTransformVtbl *lpVtbl;
    volatile long ref_cnt;
    HANDLE   h_dev;
    uint32_t session_handle;
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t out_stride;
    uint32_t out_height;
    uint32_t out_bytes;
    int      in_type_set;
    int      out_type_set;
    int      have_frame;
    int64_t  frame_ts_100ns;
    uint8_t *io_buf;
    size_t   io_cap;
    uint8_t *out_pix;
    size_t   out_pix_cap;
    uint32_t out_pix_len;
} IrisMft;

struct IMFTransformVtbl {
    HRESULT (WINAPI *QueryInterface)(IrisMft *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(IrisMft *);
    ULONG   (WINAPI *Release)(IrisMft *);
    HRESULT (WINAPI *GetStreamLimits)(IrisMft *, DWORD *, DWORD *, DWORD *, DWORD *);
    HRESULT (WINAPI *GetStreamCount)(IrisMft *, DWORD *, DWORD *);
    HRESULT (WINAPI *GetStreamIDs)(IrisMft *, DWORD, DWORD *, DWORD, DWORD *);
    HRESULT (WINAPI *GetInputStreamInfo)(IrisMft *, DWORD, MFT_INPUT_STREAM_INFO *);
    HRESULT (WINAPI *GetOutputStreamInfo)(IrisMft *, DWORD, MFT_OUTPUT_STREAM_INFO *);
    HRESULT (WINAPI *GetAttributes)(IrisMft *, void **);
    HRESULT (WINAPI *GetInputStreamAttributes)(IrisMft *, DWORD, void **);
    HRESULT (WINAPI *GetOutputStreamAttributes)(IrisMft *, DWORD, void **);
    HRESULT (WINAPI *DeleteInputStream)(IrisMft *, DWORD);
    HRESULT (WINAPI *AddInputStreams)(IrisMft *, DWORD, DWORD *);
    HRESULT (WINAPI *GetInputAvailableType)(IrisMft *, DWORD, DWORD, IMFMediaType **);
    HRESULT (WINAPI *GetOutputAvailableType)(IrisMft *, DWORD, DWORD, IMFMediaType **);
    HRESULT (WINAPI *SetInputType)(IrisMft *, DWORD, IMFMediaType *, DWORD);
    HRESULT (WINAPI *SetOutputType)(IrisMft *, DWORD, IMFMediaType *, DWORD);
    HRESULT (WINAPI *GetInputCurrentType)(IrisMft *, DWORD, IMFMediaType **);
    HRESULT (WINAPI *GetOutputCurrentType)(IrisMft *, DWORD, IMFMediaType **);
    HRESULT (WINAPI *GetInputStatus)(IrisMft *, DWORD, DWORD *);
    HRESULT (WINAPI *GetOutputStatus)(IrisMft *, DWORD *);
    HRESULT (WINAPI *SetOutputBounds)(IrisMft *, LONGLONG, LONGLONG);
    HRESULT (WINAPI *ProcessEvent)(IrisMft *, DWORD, void *);
    HRESULT (WINAPI *ProcessMessage)(IrisMft *, DWORD, uintptr_t);
    HRESULT (WINAPI *ProcessInput)(IrisMft *, DWORD, IMFSample *, DWORD);
    HRESULT (WINAPI *ProcessOutput)(IrisMft *, DWORD, DWORD, MFT_OUTPUT_DATA_BUFFER *, DWORD *);
};

static int subtype_to_codec(const GUID *sub, uint32_t *out_codec) {
    if (guid_eq(sub, &MFVideoFormat_H264_g)) { *out_codec = WIN_IRIS_CODEC_H264; return 1; }
    if (guid_eq(sub, &MFVideoFormat_HEVC_g)) { *out_codec = WIN_IRIS_CODEC_HEVC; return 1; }
    if (guid_eq(sub, &MFVideoFormat_VP90_g)) { *out_codec = WIN_IRIS_CODEC_VP9;  return 1; }
    if (guid_eq(sub, &MFVideoFormat_AV1_g))  { *out_codec = WIN_IRIS_CODEC_AV1;  return 1; }
    return 0;
}

static void iris_mft_close_session(IrisMft *self) {
    if (self->h_dev && self->h_dev != INVALID_HANDLE_VALUE && self->session_handle) {
        WIN_IRIS_CLOSE_REQ req = { self->session_handle, 0U };
        DWORD ret = 0;
        (void)mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CLOSE_SESSION, &req, sizeof(req), NULL, 0, &ret);
        self->session_handle = 0U;
    }
    self->have_frame = 0;
}

static int iris_mft_ensure_session(IrisMft *self) {
    if (self->session_handle) return 1;
    if (!self->h_dev || self->h_dev == INVALID_HANDLE_VALUE) {
        self->h_dev = mft_dev_open();
        if (!self->h_dev || self->h_dev == INVALID_HANDLE_VALUE) return 0;
    }
    WIN_IRIS_OPEN_REQ req = { self->codec, self->width ? self->width : 1280U, self->height ? self->height : 720U, 0U };
    WIN_IRIS_OPEN_RESP resp;
    memset(&resp, 0, sizeof(resp));
    DWORD ret = 0;
    if (!mft_dev_ioctl(self->h_dev, IOCTL_IRIS_OPEN_SESSION, &req, sizeof(req), &resp, sizeof(resp), &ret) || resp.status != 0)
        return 0;
    self->session_handle = resp.session_handle;
    self->out_stride = resp.output_width ? resp.output_width : ((req.coded_width + 127U) & ~127U);
    self->out_height = resp.output_height ? resp.output_height : ((req.coded_height + 31U) & ~31U);
    return self->session_handle != 0U;
}

/* ---- IMFTransform Methods ---- */
static HRESULT WINAPI Mft_QueryInterface(IrisMft *self, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_IMFTransform_g)) {
        *ppv = self;
        __atomic_fetch_add(&self->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI Mft_AddRef(IrisMft *self) { return (ULONG)__atomic_add_fetch(&self->ref_cnt, 1, __ATOMIC_RELAXED); }
static ULONG WINAPI Mft_Release(IrisMft *self) {
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        iris_mft_close_session(self);
        mft_dev_close(self->h_dev);
        mft_free(self->io_buf);
        mft_free(self->out_pix);
        mft_free(self);
    }
    return (ULONG)c;
}
static HRESULT WINAPI Mft_GetStreamLimits(IrisMft *s, DWORD *a, DWORD *b, DWORD *c, DWORD *d) {
    (void)s; if (!a||!b||!c||!d) return E_POINTER; *a=1; *b=1; *c=1; *d=1; return S_OK;
}
static HRESULT WINAPI Mft_GetStreamCount(IrisMft *s, DWORD *i, DWORD *o) {
    (void)s; if (!i||!o) return E_POINTER; *i=1; *o=1; return S_OK;
}
static HRESULT WINAPI Mft_GetStreamIDs(IrisMft *s, DWORD a, DWORD *b, DWORD c, DWORD *d) {
    (void)s;(void)a;(void)b;(void)c;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI Mft_GetInputStreamInfo(IrisMft *s, DWORD id, MFT_INPUT_STREAM_INFO *info) {
    (void)s; if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!info) return E_POINTER;
    memset(info, 0, sizeof(*info));
    info->dwFlags = 0x1U /* MFT_INPUT_STREAM_WHOLE_SAMPLES */;
    return S_OK;
}
static HRESULT WINAPI Mft_GetOutputStreamInfo(IrisMft *s, DWORD id, MFT_OUTPUT_STREAM_INFO *info) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!info) return E_POINTER;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    memset(info, 0, sizeof(*info));
    uint32_t w = s->out_stride ? s->out_stride : ((s->width + 127U) & ~127U);
    uint32_t h = s->out_height ? s->out_height : ((s->height + 31U) & ~31U);
    info->cbSize = w * h * 3U / 2U;
    info->cbAlignment = 64U;
    return S_OK;
}
static HRESULT WINAPI Mft_GetAttributes(IrisMft *s, void **p) { (void)s;(void)p; return E_NOTIMPL; }
static HRESULT WINAPI Mft_GetInputStreamAttributes(IrisMft *s, DWORD i, void **p) { (void)s;(void)i;(void)p; return E_NOTIMPL; }
static HRESULT WINAPI Mft_GetOutputStreamAttributes(IrisMft *s, DWORD i, void **p) { (void)s;(void)i;(void)p; return E_NOTIMPL; }
static HRESULT WINAPI Mft_DeleteInputStream(IrisMft *s, DWORD i) { (void)s;(void)i; return E_NOTIMPL; }
static HRESULT WINAPI Mft_AddInputStreams(IrisMft *s, DWORD n, DWORD *i) { (void)s;(void)n;(void)i; return E_NOTIMPL; }

static HRESULT WINAPI Mft_GetInputAvailableType(IrisMft *s, DWORD id, DWORD idx, IMFMediaType **pp) {
    (void)s;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (idx >= 4U) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    static const GUID *kSubs[4] = { &MFVideoFormat_H264_g, &MFVideoFormat_HEVC_g, &MFVideoFormat_VP90_g, &MFVideoFormat_AV1_g };
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, kSubs[idx]);
    *pp = mt;
    return S_OK;
#endif
}

static HRESULT WINAPI Mft_GetOutputAvailableType(IrisMft *s, DWORD id, DWORD idx, IMFMediaType **pp) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (idx >= 2U) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, idx == 0U ? &MFVideoFormat_NV12_g : &MFVideoFormat_P010_g);
    uint64_t fs = ((uint64_t)(s->width ? s->width : 1280U) << 32) | (uint64_t)(s->height ? s->height : 720U);
    mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_SIZE_g, fs);
    uint32_t stride = s->out_stride ? s->out_stride : ((s->width + 127U) & ~127U);
    mt->lpVtbl->SetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, stride);
    *pp = mt;
    return S_OK;
#endif
}

static HRESULT WINAPI Mft_SetInputType(IrisMft *s, DWORD id, IMFMediaType *mt, DWORD flags) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) { s->in_type_set = 0; iris_mft_close_session(s); return S_OK; }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    uint32_t codec = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 || !subtype_to_codec(&sub, &codec))
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = 1280U, h = 720U;
    if (mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (w < 64U || h < 64U || w > 4096U || h > 2304U) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U /* MFT_SET_TYPE_TEST_ONLY */) return S_OK;
    iris_mft_close_session(s);
    s->codec = codec;
    s->width = w;
    s->height = h;
    s->out_stride = (w + 127U) & ~127U;
    s->out_height = (h + 31U) & ~31U;
    s->in_type_set = 1;
    return S_OK;
}

static HRESULT WINAPI Mft_SetOutputType(IrisMft *s, DWORD id, IMFMediaType *mt, DWORD flags) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!mt) { s->out_type_set = 0; return S_OK; }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 ||
        (!guid_eq(&sub, &MFVideoFormat_NV12_g) && !guid_eq(&sub, &MFVideoFormat_P010_g)))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U) return S_OK;
    s->out_type_set = 1;
    return S_OK;
}

static HRESULT WINAPI Mft_GetInputCurrentType(IrisMft *s, DWORD id, IMFMediaType **pp) {
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return Mft_GetInputAvailableType(s, id, s->codec, pp);
}
static HRESULT WINAPI Mft_GetOutputCurrentType(IrisMft *s, DWORD id, IMFMediaType **pp) {
    if (!s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return Mft_GetOutputAvailableType(s, id, 0U, pp);
}
static HRESULT WINAPI Mft_GetInputStatus(IrisMft *s, DWORD id, DWORD *fl) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!fl) return E_POINTER;
    *fl = s->have_frame ? 0U : 1U /* MFT_INPUT_STATUS_ACCEPT_DATA */;
    return S_OK;
}
static HRESULT WINAPI Mft_GetOutputStatus(IrisMft *s, DWORD *fl) {
    if (!fl) return E_POINTER;
    *fl = s->have_frame ? 1U /* MFT_OUTPUT_STATUS_SAMPLE_READY */ : 0U;
    return S_OK;
}
static HRESULT WINAPI Mft_SetOutputBounds(IrisMft *s, LONGLONG a, LONGLONG b) { (void)s;(void)a;(void)b; return E_NOTIMPL; }
static HRESULT WINAPI Mft_ProcessEvent(IrisMft *s, DWORD i, void *e) { (void)s;(void)i;(void)e; return E_NOTIMPL; }

static HRESULT WINAPI Mft_ProcessMessage(IrisMft *s, DWORD msg, uintptr_t param) {
    (void)param;
    if (msg == 0U /* MFT_MESSAGE_COMMAND_FLUSH */) {
        s->have_frame = 0;
        if (s->session_handle) {
            WIN_IRIS_CLOSE_REQ req = { s->session_handle, 0U };
            DWORD ret = 0;
            (void)mft_dev_ioctl(s->h_dev, IOCTL_IRIS_FLUSH_DRAIN, &req, sizeof(req), NULL, 0, &ret);
        }
    } else if (msg == 1U /* MFT_MESSAGE_COMMAND_DRAIN */) {
        if (s->session_handle) {
            WIN_IRIS_CLOSE_REQ req = { s->session_handle, 1U };
            DWORD ret = 0;
            (void)mft_dev_ioctl(s->h_dev, IOCTL_IRIS_FLUSH_DRAIN, &req, sizeof(req), NULL, 0, &ret);
        }
    } else if (msg == 0x10000001U /* MFT_MESSAGE_NOTIFY_END_OF_STREAM */) {
        iris_mft_close_session(s);
    }
    return S_OK;
}

static HRESULT WINAPI Mft_ProcessInput(IrisMft *s, DWORD id, IMFSample *sample, DWORD flags) {
    (void)flags;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!sample) return E_POINTER;
    if (!s->in_type_set || !s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (s->have_frame) return MF_E_NOTACCEPTING;
    if (!iris_mft_ensure_session(s)) return E_FAIL;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = sample->lpVtbl->ConvertToContiguousBuffer(sample, &buf);
    if (hr < 0 || !buf) return hr;

    BYTE *src = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &src, &max_l, &cur_l);
    if (hr < 0 || !src || cur_l == 0U) { buf->lpVtbl->Release(buf); return hr < 0 ? hr : S_OK; }

    LONGLONG ts = 0;
    (void)sample->lpVtbl->GetSampleTime(sample, &ts);

    size_t req_cap = sizeof(WIN_IRIS_DECODE_REQ) + (size_t)cur_l + 64U;
    size_t out_est = (size_t)s->out_stride * (size_t)s->out_height * 2U + sizeof(WIN_IRIS_DECODE_RESP);
    size_t need = (req_cap > out_est) ? req_cap : out_est;
    if (need > s->io_cap) {
        mft_free(s->io_buf);
        s->io_buf = (uint8_t *)mft_alloc(need);
        s->io_cap = s->io_buf ? need : 0U;
    }
    if (!s->io_buf) { buf->lpVtbl->Unlock(buf); buf->lpVtbl->Release(buf); return E_OUTOFMEMORY; }

    size_t norm_len = iris_normalize_bitstream(s->codec, src, cur_l,
                                               s->io_buf + sizeof(WIN_IRIS_DECODE_REQ),
                                               s->io_cap - sizeof(WIN_IRIS_DECODE_REQ));
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    if (norm_len == 0U) return E_INVALIDARG;

    WIN_IRIS_DECODE_REQ *req = (WIN_IRIS_DECODE_REQ *)s->io_buf;
    req->session_handle = s->session_handle;
    req->flags          = 0U;
    req->timestamp_us   = (ts > 0) ? ((uint64_t)ts / 10ULL) : 0ULL;
    req->in_bytes       = (uint32_t)norm_len;
    req->reserved       = 0U;

    DWORD ret_bytes = 0;
    BOOL ok = mft_dev_ioctl(s->h_dev, IOCTL_IRIS_DECODE_FRAME,
                            s->io_buf, (DWORD)(sizeof(WIN_IRIS_DECODE_REQ) + norm_len),
                            s->io_buf, (DWORD)s->io_cap, &ret_bytes);
    if (!ok || ret_bytes < sizeof(WIN_IRIS_DECODE_RESP)) return E_FAIL;

    WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)s->io_buf;
    if (resp->status < 0) return E_FAIL;
    if (resp->status == 0 && resp->out_bytes > 0U &&
        ret_bytes >= sizeof(WIN_IRIS_DECODE_RESP) + resp->out_bytes) {
        if (resp->out_bytes > s->out_pix_cap) {
            mft_free(s->out_pix);
            s->out_pix = (uint8_t *)mft_alloc(resp->out_bytes);
            s->out_pix_cap = s->out_pix ? resp->out_bytes : 0U;
        }
        if (!s->out_pix) return E_OUTOFMEMORY;
        memcpy(s->out_pix, s->io_buf + sizeof(WIN_IRIS_DECODE_RESP), resp->out_bytes);
        s->out_pix_len   = resp->out_bytes;
        s->out_stride    = resp->out_width ? resp->out_width : s->out_stride;
        s->out_height    = resp->out_height ? resp->out_height : s->out_height;
        s->frame_ts_100ns = (int64_t)(resp->timestamp_us * 10ULL);
        s->have_frame    = 1;
    }
    return S_OK;
}

static HRESULT WINAPI Mft_ProcessOutput(IrisMft *s, DWORD flags, DWORD cnt, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) {
    (void)flags;
    if (!out || !status || cnt < 1U) return E_INVALIDARG;
    *status = 0U;
    if (!s->have_frame) return MF_E_TRANSFORM_NEED_MORE_INPUT;
    if (!out[0].pSample) return E_INVALIDARG;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = out[0].pSample->lpVtbl->ConvertToContiguousBuffer(out[0].pSample, &buf);
    if (hr < 0 || !buf) return hr;
    BYTE *dst = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &dst, &max_l, &cur_l);
    if (hr < 0 || !dst) { buf->lpVtbl->Release(buf); return hr; }
    DWORD copy_n = (s->out_pix_len <= max_l) ? s->out_pix_len : max_l;
    memcpy(dst, s->out_pix, copy_n);
    buf->lpVtbl->SetCurrentLength(buf, copy_n);
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    (void)out[0].pSample->lpVtbl->SetSampleTime(out[0].pSample, s->frame_ts_100ns);
    out[0].dwStatus = 0U;
    s->have_frame = 0;
    return S_OK;
}

static const IMFTransformVtbl g_IrisMftVtbl = {
    Mft_QueryInterface, Mft_AddRef, Mft_Release,
    Mft_GetStreamLimits, Mft_GetStreamCount, Mft_GetStreamIDs,
    Mft_GetInputStreamInfo, Mft_GetOutputStreamInfo,
    Mft_GetAttributes, Mft_GetInputStreamAttributes, Mft_GetOutputStreamAttributes,
    Mft_DeleteInputStream, Mft_AddInputStreams,
    Mft_GetInputAvailableType, Mft_GetOutputAvailableType,
    Mft_SetInputType, Mft_SetOutputType,
    Mft_GetInputCurrentType, Mft_GetOutputCurrentType,
    Mft_GetInputStatus, Mft_GetOutputStatus,
    Mft_SetOutputBounds, Mft_ProcessEvent, Mft_ProcessMessage,
    Mft_ProcessInput, Mft_ProcessOutput
};

static IrisMft *iris_mft_create(void) {
    IrisMft *m = (IrisMft *)mft_alloc(sizeof(IrisMft));
    if (!m) return NULL;
    m->lpVtbl  = &g_IrisMftVtbl;
    m->ref_cnt = 1;
    m->h_dev   = INVALID_HANDLE_VALUE;
    return m;
}

/* ============================================================================
 * Hardware Video Encoder MFT (CLSID_QcomIrisH264Encoder, MFT_CATEGORY_VIDEO_ENCODER)
 * NV12 -> H.264 / HEVC Annex-B via \\.\QcomIris (HFI Gen2)
 * ============================================================================ */
typedef struct IrisEncMft {
    const IMFTransformVtbl *lpVtbl;
    volatile long ref_cnt;
    HANDLE   h_dev;
    uint32_t session_handle;
    int      configured;
    uint32_t codec;          /* IRIS_CODEC_H264 or IRIS_CODEC_HEVC */
    uint32_t width;
    uint32_t height;
    uint32_t in_stride;      /* caller NV12 stride (0 = width) */
    uint32_t aligned_stride; /* hardware 128-byte aligned stride */
    uint32_t aligned_scanline;
    uint32_t nv12_buf_size;
    uint32_t bs_buf_size;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t bitrate_mode;
    uint32_t gop_p_frames;
    uint32_t profile;
    uint32_t level;
    int      in_type_set;
    int      out_type_set;
    int      have_bitstream;
    uint32_t last_is_keyframe;
    int64_t  frame_ts_100ns;
    uint8_t *io_buf;
    size_t   io_cap;
    uint8_t *out_bs;
    size_t   out_bs_cap;
    uint32_t out_bs_len;
} IrisEncMft;

static int enc_subtype_to_codec(const GUID *sub, uint32_t *out_codec) {
    if (guid_eq(sub, &MFVideoFormat_H264_g)) { *out_codec = IRIS_CODEC_H264; return 1; }
    if (guid_eq(sub, &MFVideoFormat_HEVC_g)) { *out_codec = IRIS_CODEC_HEVC; return 1; }
    return 0;
}

static uint32_t enc_map_mf_profile(uint32_t codec, uint32_t mf_prof) {
    if (codec == IRIS_CODEC_H264) {
        switch (mf_prof) {
        case 66U:  return 0U; /* QcomIrisH264ProfileBaseline */
        case 77U:  return 2U; /* QcomIrisH264ProfileMain */
        case 100U: return 4U; /* QcomIrisH264ProfileHigh */
        default:   return IRIS_ENC_DEFAULT_PARAM;
        }
    }
    if (codec == IRIS_CODEC_HEVC) {
        if (mf_prof == 1U) return 0U; /* QcomIrisHevcProfileMain */
        if (mf_prof == 2U) return 2U; /* QcomIrisHevcProfileMain10 */
    }
    return IRIS_ENC_DEFAULT_PARAM;
}

static uint32_t enc_map_mf_level(uint32_t codec, uint32_t mf_lvl) {
    if (codec == IRIS_CODEC_H264) {
        switch (mf_lvl) {
        case 30U: return 8U;  /* 3.0 */
        case 31U: return 9U;  /* 3.1 */
        case 32U: return 10U; /* 3.2 */
        case 40U: return 11U; /* 4.0 */
        case 41U: return 12U; /* 4.1 */
        case 42U: return 13U; /* 4.2 */
        case 50U: return 14U; /* 5.0 */
        case 51U: return 15U; /* 5.1 */
        case 52U: return 16U; /* 5.2 */
        case 60U: return 17U; /* 6.0 */
        default:  return IRIS_ENC_DEFAULT_PARAM;
        }
    }
    if (codec == IRIS_CODEC_HEVC) {
        switch (mf_lvl) {
        case 90U:  return 3U;  /* 3.0 */
        case 93U:  return 4U;  /* 3.1 */
        case 120U: return 5U;  /* 4.0 */
        case 123U: return 6U;  /* 4.1 */
        case 150U: return 7U;  /* 5.0 */
        case 153U: return 8U;  /* 5.1 */
        case 156U: return 9U;  /* 5.2 */
        case 180U: return 10U; /* 6.0 */
        case 183U: return 11U; /* 6.1 */
        case 186U: return 12U; /* 6.2 */
        default:   return IRIS_ENC_DEFAULT_PARAM;
        }
    }
    return IRIS_ENC_DEFAULT_PARAM;
}

static void iris_enc_mft_close_session(IrisEncMft *self) {
    if (self->h_dev && self->h_dev != INVALID_HANDLE_VALUE && self->session_handle) {
        WIN_IRIS_CLOSE_REQ req = { self->session_handle, 0U };
        DWORD ret = 0;
        (void)mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CLOSE_SESSION, &req, sizeof(req), NULL, 0, &ret);
        self->session_handle = 0U;
    }
    self->configured     = 0;
    self->have_bitstream = 0;
}

static int iris_enc_mft_ensure_session(IrisEncMft *self) {
    if (self->session_handle && self->configured) return 1;
    if (!self->h_dev || self->h_dev == INVALID_HANDLE_VALUE) {
        self->h_dev = mft_dev_open();
        if (!self->h_dev || self->h_dev == INVALID_HANDLE_VALUE) return 0;
    }
    uint32_t w = self->width ? self->width : 1280U;
    uint32_t h = self->height ? self->height : 720U;
    uint32_t fps = self->fps ? self->fps : 30U;

    if (!self->session_handle) {
        IRIS_ENC_CREATE_REQ creq;
        memset(&creq, 0, sizeof(creq));
        creq.codec  = self->codec;
        creq.width  = w;
        creq.height = h;
        creq.fps    = fps;
        creq.flags  = IRIS_ENC_CFG_PREPEND_SPSPPS;
        IRIS_ENC_CREATE_RESP cresp;
        memset(&cresp, 0, sizeof(cresp));
        DWORD ret = 0;
        if (!mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CREATE_ENC_SESSION, &creq, sizeof(creq), &cresp, sizeof(cresp), &ret) ||
            cresp.status != 0 || cresp.session_handle == 0U)
            return 0;
        self->session_handle   = cresp.session_handle;
        self->aligned_stride   = cresp.aligned_stride ? cresp.aligned_stride : ((w + 127U) & ~127U);
        self->aligned_scanline = cresp.aligned_scanline ? cresp.aligned_scanline : ((h + 31U) & ~31U);
        self->nv12_buf_size    = cresp.nv12_buf_size;
        self->bs_buf_size      = cresp.bitstream_buf_size;
    }

    if (!self->configured) {
        IRIS_ENC_CONFIG_REQ cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.session_handle = self->session_handle;
        cfg.width          = w;
        cfg.height         = h;
        cfg.stride         = self->aligned_stride;
        cfg.scanline       = self->aligned_scanline;
        cfg.fps            = fps;
        cfg.bitrate_bps    = self->bitrate_bps ? self->bitrate_bps : 8000000U;
        cfg.bitrate_mode   = self->bitrate_mode;
        cfg.gop_p_frames   = self->gop_p_frames;
        cfg.profile        = self->profile;
        cfg.level          = self->level;
        cfg.flags          = IRIS_ENC_CFG_PREPEND_SPSPPS;
        IRIS_ENC_CONFIG_RESP cresp;
        memset(&cresp, 0, sizeof(cresp));
        DWORD ret = 0;
        if (!mft_dev_ioctl(self->h_dev, IOCTL_IRIS_ENC_CONFIGURE, &cfg, sizeof(cfg), &cresp, sizeof(cresp), &ret) ||
            cresp.status != 0)
            return 0;
        if (cresp.aligned_stride)     self->aligned_stride   = cresp.aligned_stride;
        if (cresp.aligned_scanline)   self->aligned_scanline = cresp.aligned_scanline;
        if (cresp.nv12_buf_size)      self->nv12_buf_size    = cresp.nv12_buf_size;
        if (cresp.bitstream_buf_size) self->bs_buf_size      = cresp.bitstream_buf_size;
        self->configured = 1;
    }
    return 1;
}

static HRESULT WINAPI EncMft_QueryInterface(IrisMft *raw, REFIID riid, void **ppv) {
    IrisEncMft *self = (IrisEncMft *)raw;
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_IMFTransform_g)) {
        *ppv = self;
        __atomic_fetch_add(&self->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI EncMft_AddRef(IrisMft *raw) {
    return (ULONG)__atomic_add_fetch(&((IrisEncMft *)raw)->ref_cnt, 1, __ATOMIC_RELAXED);
}
static ULONG WINAPI EncMft_Release(IrisMft *raw) {
    IrisEncMft *self = (IrisEncMft *)raw;
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        iris_enc_mft_close_session(self);
        mft_dev_close(self->h_dev);
        mft_free(self->io_buf);
        mft_free(self->out_bs);
        mft_free(self);
    }
    return (ULONG)c;
}
static HRESULT WINAPI EncMft_GetInputStreamInfo(IrisMft *raw, DWORD id, MFT_INPUT_STREAM_INFO *info) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!info) return E_POINTER;
    memset(info, 0, sizeof(*info));
    info->dwFlags     = 0x1U /* MFT_INPUT_STREAM_WHOLE_SAMPLES */;
    uint32_t w        = s->width ? s->width : 1280U;
    uint32_t h        = s->height ? s->height : 720U;
    info->cbSize      = w * h * 3U / 2U;
    info->cbAlignment = 128U;
    return S_OK;
}
static HRESULT WINAPI EncMft_GetOutputStreamInfo(IrisMft *raw, DWORD id, MFT_OUTPUT_STREAM_INFO *info) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!info) return E_POINTER;
    if (!s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    memset(info, 0, sizeof(*info));
    uint32_t w = s->width ? s->width : 1280U;
    uint32_t h = s->height ? s->height : 720U;
    info->cbSize      = s->bs_buf_size ? s->bs_buf_size : (w * h * 3U / 2U);
    info->cbAlignment = 64U;
    return S_OK;
}
static HRESULT WINAPI EncMft_GetInputAvailableType(IrisMft *raw, DWORD id, DWORD idx, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (idx >= 1U) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    (void)s; *pp = NULL; return S_OK;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, &MFVideoFormat_NV12_g);
    if (s->width && s->height) {
        mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_SIZE_g, ((uint64_t)s->width << 32) | (uint64_t)s->height);
        mt->lpVtbl->SetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, s->in_stride ? s->in_stride : s->width);
    }
    *pp = mt;
    return S_OK;
#endif
}
static HRESULT WINAPI EncMft_GetOutputAvailableType(IrisMft *raw, DWORD id, DWORD idx, IMFMediaType **pp) {
    (void)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (idx >= 2U) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, idx == 0U ? &MFVideoFormat_H264_g : &MFVideoFormat_HEVC_g);
    *pp = mt;
    return S_OK;
#endif
}
static HRESULT WINAPI EncMft_SetOutputType(IrisMft *raw, DWORD id, IMFMediaType *mt, DWORD flags) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) { s->out_type_set = 0; iris_enc_mft_close_session(s); return S_OK; }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    uint32_t codec = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 || !enc_subtype_to_codec(&sub, &codec))
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = s->width ? s->width : 1280U, h = s->height ? s->height : 720U;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (w < 64U || h < 64U || w > 4096U || h > 2304U || (w & 1U) || (h & 1U)) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U /* MFT_SET_TYPE_TEST_ONLY */) return S_OK;
    iris_enc_mft_close_session(s);
    s->codec  = codec;
    s->width  = w;
    s->height = h;
    s->aligned_stride   = (w + 127U) & ~127U;
    s->aligned_scanline = (h + 31U) & ~31U;
    uint32_t br = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_AVG_BITRATE_g, &br) >= 0 && br > 0U)
        s->bitrate_bps = br;
    uint64_t fr = 0;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_RATE_g, &fr) >= 0 && fr != 0ULL) {
        uint32_t num = (uint32_t)(fr >> 32), den = (uint32_t)(fr & 0xFFFFFFFFU);
        if (den > 0U && num / den >= 1U && num / den <= 120U) s->fps = num / den;
    }
    uint32_t prof = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_MPEG2_PROFILE_g, &prof) >= 0)
        s->profile = enc_map_mf_profile(codec, prof);
    uint32_t lvl = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_MPEG2_LEVEL_g, &lvl) >= 0)
        s->level = enc_map_mf_level(codec, lvl);
    s->out_type_set = 1;
    return S_OK;
}
static HRESULT WINAPI EncMft_SetInputType(IrisMft *raw, DWORD id, IMFMediaType *mt, DWORD flags) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) { s->in_type_set = 0; iris_enc_mft_close_session(s); return S_OK; }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 || !guid_eq(&sub, &MFVideoFormat_NV12_g))
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = s->width ? s->width : 1280U, h = s->height ? s->height : 720U;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (w < 64U || h < 64U || w > 4096U || h > 2304U || (w & 1U) || (h & 1U)) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U) return S_OK;
    s->width  = w;
    s->height = h;
    uint32_t stride = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, &stride) >= 0 && stride >= w)
        s->in_stride = stride;
    else
        s->in_stride = w;
    s->aligned_stride   = (w + 127U) & ~127U;
    s->aligned_scanline = (h + 31U) & ~31U;
    s->in_type_set      = 1;
    return S_OK;
}
static HRESULT WINAPI EncMft_GetInputCurrentType(IrisMft *raw, DWORD id, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return EncMft_GetInputAvailableType(raw, id, 0U, pp);
}
static HRESULT WINAPI EncMft_GetOutputCurrentType(IrisMft *raw, DWORD id, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return EncMft_GetOutputAvailableType(raw, id, s->codec == IRIS_CODEC_HEVC ? 1U : 0U, pp);
}
static HRESULT WINAPI EncMft_GetInputStatus(IrisMft *raw, DWORD id, DWORD *fl) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!fl) return E_POINTER;
    *fl = s->have_bitstream ? 0U : 1U;
    return S_OK;
}
static HRESULT WINAPI EncMft_GetOutputStatus(IrisMft *raw, DWORD *fl) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!fl) return E_POINTER;
    *fl = s->have_bitstream ? 1U : 0U;
    return S_OK;
}
static HRESULT WINAPI EncMft_ProcessMessage(IrisMft *raw, DWORD msg, uintptr_t param) {
    (void)param;
    IrisEncMft *s = (IrisEncMft *)raw;
    if (msg == 0U /* MFT_MESSAGE_COMMAND_FLUSH */) {
        s->have_bitstream = 0;
        if (s->session_handle) {
            WIN_IRIS_CLOSE_REQ req = { s->session_handle, 0U };
            DWORD ret = 0;
            (void)mft_dev_ioctl(s->h_dev, IOCTL_IRIS_FLUSH_DRAIN, &req, sizeof(req), NULL, 0, &ret);
        }
    } else if (msg == 1U /* MFT_MESSAGE_COMMAND_DRAIN */) {
        if (s->session_handle) {
            WIN_IRIS_CLOSE_REQ req = { s->session_handle, 1U };
            DWORD ret = 0;
            (void)mft_dev_ioctl(s->h_dev, IOCTL_IRIS_FLUSH_DRAIN, &req, sizeof(req), NULL, 0, &ret);
        }
    } else if (msg == 0x10000001U /* MFT_MESSAGE_NOTIFY_END_OF_STREAM */) {
        iris_enc_mft_close_session(s);
    }
    return S_OK;
}
static HRESULT WINAPI EncMft_ProcessInput(IrisMft *raw, DWORD id, IMFSample *sample, DWORD flags) {
    (void)flags;
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!sample) return E_POINTER;
    if (!s->in_type_set || !s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (s->have_bitstream) return MF_E_NOTACCEPTING;
    if (!iris_enc_mft_ensure_session(s)) return E_FAIL;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = sample->lpVtbl->ConvertToContiguousBuffer(sample, &buf);
    if (hr < 0 || !buf) return hr;

    BYTE *src = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &src, &max_l, &cur_l);
    if (hr < 0 || !src || cur_l == 0U) { buf->lpVtbl->Release(buf); return hr < 0 ? hr : S_OK; }

    LONGLONG ts = 0;
    (void)sample->lpVtbl->GetSampleTime(sample, &ts);

    size_t req_sz = sizeof(IRIS_ENC_SUBMIT_REQ) + (size_t)cur_l;
    size_t out_est = sizeof(IRIS_ENC_SUBMIT_RESP) + (size_t)(s->bs_buf_size ? s->bs_buf_size : (s->width * s->height * 2U));
    size_t need = (req_sz > out_est) ? req_sz : out_est;
    if (need > s->io_cap) {
        mft_free(s->io_buf);
        s->io_buf = (uint8_t *)mft_alloc(need);
        s->io_cap = s->io_buf ? need : 0U;
    }
    if (!s->io_buf) { buf->lpVtbl->Unlock(buf); buf->lpVtbl->Release(buf); return E_OUTOFMEMORY; }

    IRIS_ENC_SUBMIT_REQ *req = (IRIS_ENC_SUBMIT_REQ *)s->io_buf;
    req->session_handle = s->session_handle;
    req->flags          = 0U;
    req->timestamp_us   = (ts > 0) ? ((uint64_t)ts / 10ULL) : 0ULL;
    req->in_stride      = s->in_stride ? s->in_stride : s->width;
    req->in_scanline    = s->height;
    req->in_bytes       = cur_l;
    req->reserved       = 0U;
    memcpy(s->io_buf + sizeof(IRIS_ENC_SUBMIT_REQ), src, cur_l);
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);

    DWORD ret_bytes = 0;
    BOOL ok = mft_dev_ioctl(s->h_dev, IOCTL_IRIS_ENC_SUBMIT_FRAME,
                            s->io_buf, (DWORD)req_sz,
                            s->io_buf, (DWORD)s->io_cap, &ret_bytes);
    if (!ok || ret_bytes < sizeof(IRIS_ENC_SUBMIT_RESP)) return E_FAIL;

    IRIS_ENC_SUBMIT_RESP *resp = (IRIS_ENC_SUBMIT_RESP *)s->io_buf;
    if (resp->status < 0) return E_FAIL;
    if (resp->status == 0 && resp->out_bytes > 0U &&
        ret_bytes >= sizeof(IRIS_ENC_SUBMIT_RESP) + resp->out_bytes) {
        if (resp->out_bytes > s->out_bs_cap) {
            mft_free(s->out_bs);
            s->out_bs     = (uint8_t *)mft_alloc(resp->out_bytes);
            s->out_bs_cap = s->out_bs ? resp->out_bytes : 0U;
        }
        if (!s->out_bs) return E_OUTOFMEMORY;
        memcpy(s->out_bs, s->io_buf + sizeof(IRIS_ENC_SUBMIT_RESP), resp->out_bytes);
        s->out_bs_len       = resp->out_bytes;
        s->last_is_keyframe = resp->is_keyframe;
        s->frame_ts_100ns   = (int64_t)(resp->timestamp_us * 10ULL);
        s->have_bitstream   = 1;
    }
    return S_OK;
}
static HRESULT WINAPI EncMft_ProcessOutput(IrisMft *raw, DWORD flags, DWORD cnt, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) {
    (void)flags;
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!out || !status || cnt < 1U) return E_INVALIDARG;
    *status = 0U;
    if (!s->have_bitstream) return MF_E_TRANSFORM_NEED_MORE_INPUT;
    if (!out[0].pSample) return E_INVALIDARG;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = out[0].pSample->lpVtbl->ConvertToContiguousBuffer(out[0].pSample, &buf);
    if (hr < 0 || !buf) return hr;
    BYTE *dst = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &dst, &max_l, &cur_l);
    if (hr < 0 || !dst) { buf->lpVtbl->Release(buf); return hr; }
    DWORD copy_n = (s->out_bs_len <= max_l) ? s->out_bs_len : max_l;
    memcpy(dst, s->out_bs, copy_n);
    buf->lpVtbl->SetCurrentLength(buf, copy_n);
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    (void)out[0].pSample->lpVtbl->SetSampleTime(out[0].pSample, s->frame_ts_100ns);
    if (s->last_is_keyframe && out[0].pSample->lpVtbl->SetUINT32) {
        (void)out[0].pSample->lpVtbl->SetUINT32(out[0].pSample, &MFSampleExtension_CleanPoint_g, 1U);
    }
    out[0].dwStatus   = 0U;
    s->have_bitstream = 0;
    return S_OK;
}

static const IMFTransformVtbl g_IrisEncMftVtbl = {
    EncMft_QueryInterface, EncMft_AddRef, EncMft_Release,
    Mft_GetStreamLimits, Mft_GetStreamCount, Mft_GetStreamIDs,
    EncMft_GetInputStreamInfo, EncMft_GetOutputStreamInfo,
    Mft_GetAttributes, Mft_GetInputStreamAttributes, Mft_GetOutputStreamAttributes,
    Mft_DeleteInputStream, Mft_AddInputStreams,
    EncMft_GetInputAvailableType, EncMft_GetOutputAvailableType,
    EncMft_SetInputType, EncMft_SetOutputType,
    EncMft_GetInputCurrentType, EncMft_GetOutputCurrentType,
    EncMft_GetInputStatus, EncMft_GetOutputStatus,
    Mft_SetOutputBounds, Mft_ProcessEvent, EncMft_ProcessMessage,
    EncMft_ProcessInput, EncMft_ProcessOutput
};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static IrisEncMft *iris_enc_mft_create(void) {
    IrisEncMft *m = (IrisEncMft *)mft_alloc(sizeof(IrisEncMft));
    if (!m) return NULL;
    m->lpVtbl       = &g_IrisEncMftVtbl;
    m->ref_cnt      = 1;
    m->h_dev        = INVALID_HANDLE_VALUE;
    m->codec        = IRIS_CODEC_H264;
    m->fps          = 30U;
    m->bitrate_bps  = 8000000U;
    m->bitrate_mode = IRIS_ENC_RC_VBR;
    m->profile      = IRIS_ENC_DEFAULT_PARAM;
    m->level        = IRIS_ENC_DEFAULT_PARAM;
    return m;
}

/* Include D3D11VA Hardware Video Decoder COM Bridge */
#include "QcomIrisD3d11Va.h"

#ifndef WIN_IRIS_MFT_HOST_TEST
/* ---- COM ClassFactory & DLL Entrypoints ---- */
typedef struct IClassFactoryVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *CreateInstance)(void *, void *, REFIID, void **);
    HRESULT (WINAPI *LockServer)(void *, BOOL);
} IClassFactoryVtbl;
typedef struct { const IClassFactoryVtbl *lpVtbl; int is_encoder; } IrisFactory;

static HRESULT WINAPI Fac_QI(void *self, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_IClassFactory_g)) { *ppv = self; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG WINAPI Fac_AddRef(void *s) { (void)s; return 2; }
static ULONG WINAPI Fac_Rel(void *s)    { (void)s; return 1; }
static HRESULT WINAPI Fac_Create(void *s, void *outer, REFIID riid, void **ppv) {
    if (outer) return E_NOINTERFACE;
    IrisFactory *fac = (IrisFactory *)s;
    if (fac->is_encoder) {
        IrisEncMft *e = iris_enc_mft_create();
        if (!e) return E_OUTOFMEMORY;
        HRESULT hr = EncMft_QueryInterface((IrisMft *)e, riid, ppv);
        EncMft_Release((IrisMft *)e);
        return hr;
    }
    IrisMft *m = iris_mft_create();
    if (!m) return E_OUTOFMEMORY;
    HRESULT hr = Mft_QueryInterface(m, riid, ppv);
    Mft_Release(m);
    return hr;
}
static HRESULT WINAPI Fac_Lock(void *s, BOOL f) { (void)s;(void)f; return S_OK; }
static const IClassFactoryVtbl g_FacVtbl = { Fac_QI, Fac_AddRef, Fac_Rel, Fac_Create, Fac_Lock };
static IrisFactory g_DecFactory = { &g_FacVtbl, 0 };
static IrisFactory g_EncFactory = { &g_FacVtbl, 1 };

BOOL WINAPI DllMain(HMODULE hMod, DWORD reason, LPVOID res) {
    (void)res;
    if (reason == 1U /* DLL_PROCESS_ATTACH */) g_DllInst = hMod;
    return 1;
}

STDAPI DllCanUnloadNow(void) { return S_FALSE; }

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(rclsid, &CLSID_QcomIrisH264Decoder)) return Fac_QI(&g_DecFactory, riid, ppv);
    if (guid_eq(rclsid, &CLSID_QcomIrisH264Encoder)) return Fac_QI(&g_EncFactory, riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}

static void reg_clsid_inproc(const WCHAR *sub, const WCHAR *mod_path, DWORD mod_chars) {
    if (!g_hAdvapi) g_hAdvapi = LoadLibraryW(L"advapi32.dll");
    if (!g_hAdvapi) return;
    PFN_RegCreateKeyExW pCreate = (PFN_RegCreateKeyExW)GetProcAddress(g_hAdvapi, "RegCreateKeyExW");
    PFN_RegSetValueExW  pSet    = (PFN_RegSetValueExW)GetProcAddress(g_hAdvapi, "RegSetValueExW");
    PFN_RegCloseKey     pClose  = (PFN_RegCloseKey)GetProcAddress(g_hAdvapi, "RegCloseKey");
    HANDLE hKey = NULL;
    static const WCHAR tm[] = L"Both";
    if (pCreate && pSet && pClose &&
        pCreate((HANDLE)(uintptr_t)0x80000000ULL, sub, 0, NULL, 0, 0x20006U, NULL, &hKey, NULL) == 0 && hKey) {
        pSet(hKey, NULL, 0, 1U, (const BYTE *)mod_path, (mod_chars + 1U) * 2U);
        pSet(hKey, L"ThreadingModel", 0, 1U, (const BYTE *)tm, sizeof(tm));
        pClose(hKey);
    }
}

STDAPI DllRegisterServer(void) {
    WCHAR mod_path[260];
    DWORD n = GetModuleFileNameW(g_DllInst, mod_path, 260U);
    if (n == 0U || n >= 260U) return E_FAIL;

    /* Register HKCR\CLSID\...\InprocServer32 for Decoder & Encoder MFTs */
    static const WCHAR dec_sub[] = L"CLSID\\{7A85501D-3C14-4F90-B217-5348454E4701}\\InprocServer32";
    static const WCHAR enc_sub[] = L"CLSID\\{7A85501D-3C14-4F90-B217-5348454E4702}\\InprocServer32";
    reg_clsid_inproc(dec_sub, mod_path, n);
    reg_clsid_inproc(enc_sub, mod_path, n);

    MFT_REGISTER_TYPE_INFO dec_in[4] = {
        { MFMediaType_Video_g, MFVideoFormat_H264_g },
        { MFMediaType_Video_g, MFVideoFormat_HEVC_g },
        { MFMediaType_Video_g, MFVideoFormat_VP90_g },
        { MFMediaType_Video_g, MFVideoFormat_AV1_g  },
    };
    MFT_REGISTER_TYPE_INFO dec_out[2] = {
        { MFMediaType_Video_g, MFVideoFormat_NV12_g },
        { MFMediaType_Video_g, MFVideoFormat_P010_g },
    };
    MFT_REGISTER_TYPE_INFO enc_in[1] = {
        { MFMediaType_Video_g, MFVideoFormat_NV12_g },
    };
    MFT_REGISTER_TYPE_INFO enc_out[2] = {
        { MFMediaType_Video_g, MFVideoFormat_H264_g },
        { MFMediaType_Video_g, MFVideoFormat_HEVC_g },
    };
    static WCHAR dec_name[] = L"Qualcomm SM8550 Iris v3 Hardware Video Decoder";
    static WCHAR enc_name[] = L"Qualcomm SM8550 Iris v3 Hardware Video Encoder";
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    if (!g_hMfPlat) return E_FAIL;
    PFN_MFStartup   pStart = (PFN_MFStartup)GetProcAddress(g_hMfPlat, "MFStartup");
    PFN_MFShutdown  pStop  = (PFN_MFShutdown)GetProcAddress(g_hMfPlat, "MFShutdown");
    PFN_MFTRegister pReg   = (PFN_MFTRegister)GetProcAddress(g_hMfPlat, "MFTRegister");
    if (!pReg) return E_FAIL;
    if (pStart) (void)pStart(0x00020070U, 0U);
    HRESULT hr1 = pReg(CLSID_QcomIrisH264Decoder, MFT_CATEGORY_VIDEO_DECODER_g, dec_name,
                       0x00000001U /* MFT_ENUM_FLAG_SYNCMFT */, 4U, dec_in, 2U, dec_out, NULL);
    HRESULT hr2 = pReg(CLSID_QcomIrisH264Encoder, MFT_CATEGORY_VIDEO_ENCODER_g, enc_name,
                       0x00000001U /* MFT_ENUM_FLAG_SYNCMFT */, 1U, enc_in, 2U, enc_out, NULL);
    if (pStop) (void)pStop();
    return (hr1 < 0) ? hr1 : hr2;
}

STDAPI DllUnregisterServer(void) {
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    PFN_MFTUnregister pUnreg = g_hMfPlat ? (PFN_MFTUnregister)GetProcAddress(g_hMfPlat, "MFTUnregister") : NULL;
    if (!pUnreg) return E_FAIL;
    HRESULT hr1 = pUnreg(CLSID_QcomIrisH264Decoder);
    HRESULT hr2 = pUnreg(CLSID_QcomIrisH264Encoder);
    return (hr1 < 0) ? hr1 : hr2;
}
#endif
