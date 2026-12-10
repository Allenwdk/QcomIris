/*
 * WinQcomIrisMft.c - Native Windows 11 ARM64 Media Foundation Hardware Video Decoder & Encoder MFT
 * + D3D11VA Hardware Video Decoder Bridge backed by QcomIris.sys (\\.\QcomIris, SM8550 Iris v3 VPU).
 *
 * Implements:
 *   1. Decoder MFT (CLSID_QcomIrisH264Decoder / MFT_CATEGORY_VIDEO_DECODER): H.264, HEVC, VP9, AV1 -> NV12 / P010
 *   2. Encoder MFT (CLSID_QcomIrisH264Encoder / MFT_CATEGORY_VIDEO_ENCODER): NV12 / IYUV / I420 / P010 -> H.264 / HEVC Annex-B
 *   3. D3D11VA Bridge (QcomIrisD3d11Va.h): ID3D11VideoDevice / ID3D11VideoDecoder / ID3D11VideoContext
 *   4. MF_SA_D3D11_AWARE + MFT_MESSAGE_SET_D3D_MANAGER + IMFDXGIBuffer / IMF2DBuffer D3D11 Texture2D interop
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
#define MF_E_TRANSFORM_STREAM_CHANGE         ((HRESULT)0xC00D6D61L)
#define MF_E_TRANSFORM_NEED_MORE_INPUT       ((HRESULT)0xC00D6D72L)
#define MF_E_NO_MORE_TYPES                   ((HRESULT)0xC00D36B9L)
#define MF_E_INVALIDSTREAMNUMBER             ((HRESULT)0xC00D36B3L)
#define MF_E_INVALIDMEDIATYPE                ((HRESULT)0xC00D36B4L)
#define MF_E_NOTACCEPTING                    ((HRESULT)0xC00D36B5L)
#define MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE 0x00000100U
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
/* Native ARM64 / ARM64X / 32-bit x86 Windows DLL imports (zero-CRT freestanding) */
typedef int32_t  HRESULT;
typedef uint32_t DWORD, ULONG, UINT32;
typedef uint16_t WORD, WCHAR;
typedef uint8_t  BYTE;
typedef int32_t  BOOL;
typedef int64_t  LONGLONG;
typedef uint64_t UINT64;
typedef void    *HANDLE, *LPVOID, *HMODULE;
#if defined(_M_IX86) || defined(__i386__)
#define WINAPI __attribute__((stdcall))
#else
#define WINAPI
#endif
#define STDAPI __declspec(dllexport) HRESULT WINAPI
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
#define MF_E_TRANSFORM_STREAM_CHANGE         ((HRESULT)0xC00D6D61L)
#define MF_E_TRANSFORM_NEED_MORE_INPUT       ((HRESULT)0xC00D6D72L)
#define MF_E_NO_MORE_TYPES                   ((HRESULT)0xC00D36B9L)
#define MF_E_INVALIDSTREAMNUMBER             ((HRESULT)0xC00D36B3L)
#define MF_E_INVALIDMEDIATYPE                ((HRESULT)0xC00D36B4L)
#define MF_E_NOTACCEPTING                    ((HRESULT)0xC00D36B5L)
#define MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE 0x00000100U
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
typedef int32_t (WINAPI *PFN_RegCreateKeyExW)(HANDLE, const WCHAR *, DWORD, WCHAR *, DWORD, DWORD, LPVOID, HANDLE *, DWORD *);
typedef int32_t (WINAPI *PFN_RegSetValueExW)(HANDLE, const WCHAR *, DWORD, DWORD, const BYTE *, DWORD);
typedef int32_t (WINAPI *PFN_RegCloseKey)(HANDLE);
typedef HRESULT (WINAPI *PFN_MFCreateMediaType)(void **);
typedef HRESULT (WINAPI *PFN_MFCreateAttributes)(void **, UINT32);
typedef HRESULT (WINAPI *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (WINAPI *PFN_MFShutdown)(void);
typedef HRESULT (WINAPI *PFN_MFTRegister)(GUID, GUID, WCHAR *, UINT32, UINT32, MFT_REGISTER_TYPE_INFO *, UINT32, MFT_REGISTER_TYPE_INFO *, void *);
typedef HRESULT (WINAPI *PFN_MFTUnregister)(GUID);

static HMODULE g_DllInst = NULL;
static HANDLE  g_hMfPlat = NULL;
static HANDLE  g_hAdvapi = NULL;
static PFN_MFCreateMediaType dyn_MFCreateMediaType(void) {
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    return g_hMfPlat ? (PFN_MFCreateMediaType)GetProcAddress(g_hMfPlat, "MFCreateMediaType") : NULL;
}
static PFN_MFCreateAttributes dyn_MFCreateAttributes(void) {
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    return g_hMfPlat ? (PFN_MFCreateAttributes)GetProcAddress(g_hMfPlat, "MFCreateAttributes") : NULL;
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

static const GUID IID_IUnknown_g             = { 0x00000000U, 0x0000U, 0x0000U, {0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46} };
static const GUID IID_IClassFactory_g        = { 0x00000001U, 0x0000U, 0x0000U, {0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46} };
static const GUID IID_IMFTransform_g         = { 0xBF94C121U, 0x5B05U, 0x4E6FU, {0x80,0x00,0xBA,0x59,0x89,0x61,0x41,0x4D} };
static const GUID IID_ICodecAPI_g            = { 0x901DB4C7U, 0x31CEU, 0x41A2U, {0x85,0xDC,0x8F,0xA0,0xBF,0x41,0xB8,0xDA} };
static const GUID IID_IMFDXGIDeviceManager_g = { 0xEB533D5DU, 0x2DB6U, 0x40F8U, {0x97,0xA9,0x49,0x46,0x92,0x01,0x4F,0x07} };
static const GUID IID_IMFDXGIBuffer_g        = { 0xE7174CFAU, 0x1C9EU, 0x48B1U, {0x88,0x66,0x62,0x62,0x26,0xBF,0xC2,0x58} };
static const GUID IID_IMF2DBuffer_g          = { 0x7DC9D5F9U, 0x9ED9U, 0x44ECU, {0x9B,0xBF,0x06,0x00,0xBB,0x58,0x9F,0xBB} };
static const GUID IID_ID3D11Texture2D_g      = { 0x6F15AAF2U, 0xD208U, 0x4E89U, {0x9A,0xB4,0x48,0x95,0x35,0xD3,0x4F,0x9C} };

static const GUID MFT_CATEGORY_VIDEO_DECODER_g = { 0xD6C02D4BU, 0x6833U, 0x45B4U, {0x97,0x1A,0x05,0xA4,0xB0,0x4B,0xAB,0x91} };
static const GUID MFT_CATEGORY_VIDEO_ENCODER_g = { 0xF79EAC7DU, 0xE545U, 0x4387U, {0xBD,0xEE,0xD6,0x47,0xD7,0xBD,0xE4,0x2A} };
static const GUID MFMediaType_Video_g          = { 0x73646976U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_H264_g         = { 0x34363248U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_HEVC_g         = { 0x43564548U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_VP90_g         = { 0x30395056U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
#ifndef QCOM_IRIS_NO_AV1
static const GUID MFVideoFormat_AV1_g          = { 0x31305641U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
#define IRIS_DEC_SUB_COUNT 4U
#else
#define IRIS_DEC_SUB_COUNT 3U
#endif
static const GUID MFVideoFormat_NV12_g         = { 0x3231564EU, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_P010_g         = { 0x30313050U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_IYUV_g         = { 0x56555949U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID MFVideoFormat_I420_g         = { 0x30323449U, 0x0000U, 0x0010U, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

static const GUID MF_MT_MAJOR_TYPE_g           = { 0x48EBA18EU, 0xF8C9U, 0x4687U, {0xBF,0x11,0x0A,0x74,0xC9,0xF9,0x6A,0x8F} };
static const GUID MF_MT_SUBTYPE_g              = { 0xF7E34C9AU, 0x42E8U, 0x4714U, {0xB7,0x4B,0xCB,0x29,0xD7,0x2C,0x35,0xE5} };
static const GUID MF_MT_FRAME_SIZE_g           = { 0x1652C33DU, 0xD6B2U, 0x4012U, {0xB8,0x34,0x72,0x03,0x08,0x49,0xA3,0x7D} };
static const GUID MF_MT_DEFAULT_STRIDE_g       = { 0x644B4E48U, 0x1E02U, 0x4516U, {0xB0,0xEB,0xC0,0x1C,0xA9,0xD4,0x9A,0xC6} };
static const GUID MF_MT_AVG_BITRATE_g          = { 0x20332624U, 0xFB0DU, 0x4D9EU, {0xBD,0x0D,0xCB,0xF6,0x78,0x6C,0x10,0x2E} };
static const GUID MF_MT_FRAME_RATE_g           = { 0xC459A2E8U, 0x3D2CU, 0x4E44U, {0xB1,0x32,0xFE,0xE5,0x15,0x6C,0x7B,0xB0} };
static const GUID MF_MT_INTERLACE_MODE_g       = { 0xE2724BB8U, 0xE676U, 0x4806U, {0xB4,0xB2,0xA8,0xD6,0xEF,0xB4,0x4C,0xCD} };
static const GUID MF_MT_MPEG2_PROFILE_g        = { 0xAD76A80BU, 0x2D5CU, 0x4E0BU, {0xB3,0x75,0x64,0xE5,0x20,0x13,0x70,0x36} };
static const GUID MF_MT_MPEG2_LEVEL_g          = { 0x96F66574U, 0x11C5U, 0x4015U, {0x86,0x66,0xBF,0xF5,0x16,0x43,0x6D,0xA7} };
static const GUID MF_MT_MPEG_SEQUENCE_HEADER_g = { 0x3C036DE7U, 0x3AD0U, 0x4C9EU, {0x92,0x16,0xEE,0x6D,0x6A,0xC2,0x1C,0xB3} };
static const GUID MFSampleExtension_CleanPoint_g        = { 0x9CDF01D8U, 0xA0F0U, 0x43BAU, {0xB0,0x77,0xEA,0xA0,0x6C,0xBD,0x72,0x8A} };
static const GUID MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE_g   = { 0x53476A11U, 0x3F13U, 0x49FBU, {0xAC,0x42,0xEE,0x27,0x33,0xC9,0x67,0x41} };
static const GUID MF_SA_D3D11_AWARE_g                   = { 0x206B4FC8U, 0xFCF9U, 0x4C51U, {0xAF,0xE3,0x97,0x64,0x36,0x9E,0x33,0xA0} };
static const GUID MF_TRANSFORM_ASYNC_g                  = { 0xF81A699AU, 0x649AU, 0x497DU, {0x8C,0x73,0x29,0xF8,0xFE,0xD6,0xAD,0x7A} };

#define QCOM_MFT_MESSAGE_SET_D3D_MANAGER 0x00000002U

#ifndef DXGI_FORMAT_UNKNOWN
#define DXGI_FORMAT_UNKNOWN 0U
#define DXGI_FORMAT_NV12    103U
#define DXGI_FORMAT_P010    104U
#endif
#define QCOM_D3D11_USAGE_DEFAULT      0U
#define QCOM_D3D11_USAGE_STAGING      3U
#define QCOM_D3D11_CPU_ACCESS_WRITE   0x00010000U
#define QCOM_D3D11_CPU_ACCESS_READ    0x00020000U
#define QCOM_D3D11_MAP_READ           1U
#define QCOM_D3D11_MAP_WRITE          2U

/* Official Microsoft ICodecAPI Property GUIDs (codecapi.h) */
static const GUID CODECAPI_AVEncCommonRateControlMode_g = { 0x1C0608E9U, 0x370CU, 0x4710U, {0x8A,0x58,0xCB,0x61,0x81,0xC4,0x24,0x23} };
static const GUID CODECAPI_AVEncCommonMeanBitRate_g     = { 0xF7222374U, 0x2144U, 0x4815U, {0xB5,0x50,0xA3,0x7F,0x8E,0x12,0xEE,0x52} };
static const GUID CODECAPI_AVEncCommonQuality_g         = { 0xFCBF57A3U, 0x7EA5U, 0x4B0CU, {0x96,0x44,0x69,0xB4,0x0C,0x39,0xC3,0x91} };
static const GUID CODECAPI_AVEncMPVGOPSize_g            = { 0x95F31B26U, 0x95A4U, 0x41AAU, {0x93,0x03,0x24,0x6A,0x7F,0xC6,0xEE,0xF1} };
static const GUID CODECAPI_AVEncMPVDefaultBPictureCount_g = { 0x8D390AACU, 0xDC5CU, 0x4200U, {0xB5,0x7F,0x81,0x4D,0x04,0xBA,0xBA,0xB2} };
static const GUID CODECAPI_AVEncVideoForceKeyFrame_g    = { 0x398C1B98U, 0x8353U, 0x475AU, {0x9E,0xF2,0x8F,0x26,0x5D,0x26,0x03,0x45} };
static const GUID CODECAPI_AVLowLatencyMode_g           = { 0x9C27891AU, 0xED7AU, 0x40E1U, {0x88,0xE8,0xB2,0x27,0x27,0xA0,0x24,0xEE} };

/* ABI-exact Windows VARIANT (16B on 32-bit x86, 24B on 64-bit ARM64/x64) */
#define IRIS_VT_EMPTY  0U
#define IRIS_VT_I4     3U
#define IRIS_VT_BOOL   11U
#define IRIS_VT_UI4    19U
#define IRIS_VT_UI8    21U
typedef struct IRIS_VARIANT {
    uint16_t vt;
    uint16_t wReserved1;
    uint16_t wReserved2;
    uint16_t wReserved3;
    union {
        int64_t  llVal;
        uint64_t ullVal;
        int32_t  lVal;
        uint32_t ulVal;
        int16_t  boolVal;
        void    *ptr_pad[2];
    } u;
} IRIS_VARIANT;

typedef struct ICodecAPIVtbl ICodecAPIVtbl;
struct ICodecAPIVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *IsSupported)(void *, const GUID *);
    HRESULT (WINAPI *IsModifiable)(void *, const GUID *);
    HRESULT (WINAPI *GetParameterRange)(void *, const GUID *, IRIS_VARIANT *, IRIS_VARIANT *, IRIS_VARIANT *);
    HRESULT (WINAPI *GetParameterValues)(void *, const GUID *, IRIS_VARIANT **, ULONG *);
    HRESULT (WINAPI *GetDefaultValue)(void *, const GUID *, IRIS_VARIANT *);
    HRESULT (WINAPI *GetValue)(void *, const GUID *, IRIS_VARIANT *);
    HRESULT (WINAPI *SetValue)(void *, const GUID *, IRIS_VARIANT *);
    HRESULT (WINAPI *RegisterForEvent)(void *, const GUID *, intptr_t);
    HRESULT (WINAPI *UnregisterForEvent)(void *, const GUID *);
    HRESULT (WINAPI *SetAllDefaults)(void *);
    HRESULT (WINAPI *SetValueWithNotify)(void *, const GUID *, IRIS_VARIANT *, GUID **, ULONG *);
    HRESULT (WINAPI *SetAllDefaultsWithNotify)(void *, GUID **, ULONG *);
    HRESULT (WINAPI *GetAllSettings)(void *, void *);
    HRESULT (WINAPI *SetAllSettings)(void *, void *);
    HRESULT (WINAPI *SetAllSettingsWithNotify)(void *, void *, GUID **, ULONG *);
};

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
    void   *pad_str[3];                                                   /* slots 11..13 */
    HRESULT (WINAPI *GetBlobSize)(void *, REFGUID, UINT32 *);             /* slot 14 */
    HRESULT (WINAPI *GetBlob)(void *, REFGUID, BYTE *, UINT32, UINT32 *); /* slot 15 */
    void   *pad_mid[5];                                                   /* slots 16..20 */
    HRESULT (WINAPI *SetUINT32)(void *, REFGUID, UINT32);                 /* slot 21 */
    HRESULT (WINAPI *SetUINT64)(void *, REFGUID, UINT64);                 /* slot 22 */
    HRESULT (WINAPI *SetDouble)(void *, REFGUID, double);                 /* slot 23 */
    HRESULT (WINAPI *SetGUID)(void *, REFGUID, REFGUID);                  /* slot 24 */
    void   *pad_setstr;                                                   /* slot 25 */
    HRESULT (WINAPI *SetBlob)(void *, REFGUID, const BYTE *, UINT32);     /* slot 26 */
    void   *pad_tail[5];                                                  /* slots 27..31 */
    HRESULT (WINAPI *CopyAllItems)(void *, void *);                       /* slot 32 */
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

/* Minimal pure-COM vtable layouts for D3D11 / DXGI / 2D Buffer interop (ZERO d3d11.dll / dxgi.dll imports) */
typedef struct QcomUnknownVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
} QcomUnknownVtbl;
typedef struct QcomUnknown { const QcomUnknownVtbl *lpVtbl; } QcomUnknown;

typedef struct QcomMfDxgiDeviceManagerVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *CloseDeviceHandle)(void *, HANDLE);
    HRESULT (WINAPI *GetVideoService)(void *, HANDLE, REFIID, void **);
    HRESULT (WINAPI *LockDevice)(void *, HANDLE, REFIID, void **, BOOL);
    HRESULT (WINAPI *OpenDeviceHandle)(void *, HANDLE *);
    HRESULT (WINAPI *ResetDevice)(void *, void *, UINT32);
    HRESULT (WINAPI *TestDevice)(void *, HANDLE);
    HRESULT (WINAPI *UnlockDevice)(void *, HANDLE, BOOL);
} QcomMfDxgiDeviceManagerVtbl;
typedef struct QcomMfDxgiDeviceManager { const QcomMfDxgiDeviceManagerVtbl *lpVtbl; } QcomMfDxgiDeviceManager;

typedef struct QcomMfDxgiBufferVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *GetResource)(void *, REFIID, void **);
    HRESULT (WINAPI *GetSubresourceIndex)(void *, UINT32 *);
    HRESULT (WINAPI *GetUnknown)(void *, REFIID, REFIID, void **);
    HRESULT (WINAPI *SetUnknown)(void *, REFIID, void *);
} QcomMfDxgiBufferVtbl;
typedef struct QcomMfDxgiBuffer { const QcomMfDxgiBufferVtbl *lpVtbl; } QcomMfDxgiBuffer;

typedef struct QcomMf2dBufferVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *Lock2D)(void *, BYTE **, int32_t *);
    HRESULT (WINAPI *Unlock2D)(void *);
    HRESULT (WINAPI *GetScanline0AndPitch)(void *, BYTE **, int32_t *);
    HRESULT (WINAPI *IsContiguousFormat)(void *, BOOL *);
    HRESULT (WINAPI *GetContiguousLength)(void *, DWORD *);
    HRESULT (WINAPI *ContiguousCopyTo)(void *, BYTE *, DWORD);
    HRESULT (WINAPI *ContiguousCopyFrom)(void *, const BYTE *, DWORD);
} QcomMf2dBufferVtbl;
typedef struct QcomMf2dBuffer { const QcomMf2dBufferVtbl *lpVtbl; } QcomMf2dBuffer;

typedef struct QCOM_D3D11_TEXTURE2D_DESC {
    UINT32 Width;
    UINT32 Height;
    UINT32 MipLevels;
    UINT32 ArraySize;
    UINT32 Format;
    UINT32 SampleDesc_Count;
    UINT32 SampleDesc_Quality;
    UINT32 Usage;
    UINT32 BindFlags;
    UINT32 CPUAccessFlags;
    UINT32 MiscFlags;
} QCOM_D3D11_TEXTURE2D_DESC;

typedef struct QCOM_D3D11_MAPPED_SUBRESOURCE {
    void  *pData;
    UINT32 RowPitch;
    UINT32 DepthPitch;
} QCOM_D3D11_MAPPED_SUBRESOURCE;

typedef struct QcomD3d11Device        QcomD3d11Device;
typedef struct QcomD3d11DeviceContext QcomD3d11DeviceContext;
typedef struct QcomD3d11Texture2D     QcomD3d11Texture2D;

/* ID3D11Texture2D vtable (d3d11.h exact slots 0..10) */
typedef struct QcomD3d11Texture2DVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    void    (WINAPI *GetDevice)(void *, QcomD3d11Device **);      /* slot 3 */
    void   *pad_child_res[6];                                      /* slots 4..9 */
    void    (WINAPI *GetDesc)(void *, QCOM_D3D11_TEXTURE2D_DESC *);/* slot 10 */
} QcomD3d11Texture2DVtbl;
struct QcomD3d11Texture2D { const QcomD3d11Texture2DVtbl *lpVtbl; };

/* ID3D11Device vtable (d3d11.h exact slots 0..40) */
typedef struct QcomD3d11DeviceVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    void   *pad_before_tex2d[2];                                   /* slots 3..4 */
    HRESULT (WINAPI *CreateTexture2D)(void *, const QCOM_D3D11_TEXTURE2D_DESC *, const void *, QcomD3d11Texture2D **); /* slot 5 */
    void   *pad_after_tex2d[34];                                   /* slots 6..39 */
    void    (WINAPI *GetImmediateContext)(void *, QcomD3d11DeviceContext **); /* slot 40 */
} QcomD3d11DeviceVtbl;
struct QcomD3d11Device { const QcomD3d11DeviceVtbl *lpVtbl; };

/* ID3D11DeviceContext vtable (d3d11.h exact slots 0..48) */
typedef struct QcomD3d11DeviceContextVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    void   *pad_before_map[11];                                    /* slots 3..13 */
    HRESULT (WINAPI *Map)(void *, void *, UINT32, UINT32, UINT32, QCOM_D3D11_MAPPED_SUBRESOURCE *); /* slot 14 */
    void    (WINAPI *Unmap)(void *, void *, UINT32);               /* slot 15 */
    void   *pad_after_unmap[30];                                   /* slots 16..45 */
    void    (WINAPI *CopySubresourceRegion)(void *, void *, UINT32, UINT32, UINT32, UINT32, void *, UINT32, const void *); /* slot 46 */
    void    (WINAPI *CopyResource)(void *, void *, void *);        /* slot 47 */
    void    (WINAPI *UpdateSubresource)(void *, void *, UINT32, const void *, const void *, UINT32, UINT32); /* slot 48 */
} QcomD3d11DeviceContextVtbl;
struct QcomD3d11DeviceContext { const QcomD3d11DeviceContextVtbl *lpVtbl; };

typedef struct _MFT_INPUT_STREAM_INFO  { LONGLONG hnsMaxLatency; DWORD dwFlags; DWORD cbSize; DWORD cbMaxLookahead; DWORD cbAlignment; } MFT_INPUT_STREAM_INFO;
typedef struct _MFT_OUTPUT_STREAM_INFO { DWORD dwFlags; DWORD cbSize; DWORD cbAlignment; } MFT_OUTPUT_STREAM_INFO;
typedef struct _MFT_OUTPUT_DATA_BUFFER { DWORD dwStreamID; IMFSample *pSample; DWORD dwStatus; void *pEvents; } MFT_OUTPUT_DATA_BUFFER;

typedef struct IMFTransformVtbl IMFTransformVtbl;
typedef struct IrisMft {
    const IMFTransformVtbl *lpVtbl;
    volatile long ref_cnt;
    IMFMediaType *attrs;
    IMFMediaType *in_mt;
    QcomMfDxgiDeviceManager *dxgi_mgr;
    HANDLE   h_dev;
    uint32_t session_handle;
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t negotiated_w;
    uint32_t negotiated_h;
    int      negotiated_p010;
    uint32_t out_stride;
    uint32_t out_height;
    uint32_t out_bytes;
    int      out_is_p010;
    int      in_type_set;
    int      out_type_set;
    int      format_changed;
    int      draining;
    int      have_frame;
    int64_t  frame_ts_100ns;
    uint8_t *extradata;
    size_t   extradata_len;
    int      extradata_sent;
    QcomD3d11Texture2D *staging_tex;
    QcomD3d11Device    *staging_dev;
    uint32_t staging_w;
    uint32_t staging_h;
    uint32_t staging_fmt;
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
#ifndef QCOM_IRIS_NO_AV1
    if (guid_eq(sub, &MFVideoFormat_AV1_g))  { *out_codec = WIN_IRIS_CODEC_AV1;  return 1; }
#endif
    return 0;
}

static void iris_mft_release_staging(IrisMft *self) {
    if (self->staging_tex) {
        self->staging_tex->lpVtbl->Release(self->staging_tex);
        self->staging_tex = NULL;
    }
    self->staging_dev = NULL;
    self->staging_w   = 0U;
    self->staging_h   = 0U;
    self->staging_fmt = 0U;
}

static void iris_mft_close_session(IrisMft *self) {
    if (self->h_dev && self->h_dev != INVALID_HANDLE_VALUE && self->session_handle) {
        WIN_IRIS_CLOSE_REQ req = { self->session_handle, 0U };
        DWORD ret = 0;
        (void)mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CLOSE_SESSION, &req, sizeof(req), NULL, 0, &ret);
        self->session_handle = 0U;
    }
    self->have_frame     = 0;
    self->draining       = 0;
    self->format_changed = 0;
    self->extradata_sent = 0;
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

#ifdef WIN_IRIS_MFT_HOST_TEST
/* Lightweight in-memory IMFAttributes / IMFMediaType COM object for ASan+UBSan host verification */
typedef struct IrisHostAttrs {
    IMFAttributesVtbl *lpVtbl;
    volatile long ref_cnt;
    GUID   u32_keys[8];
    UINT32 u32_vals[8];
    uint32_t u32_count;
    GUID   u64_keys[4];
    UINT64 u64_vals[4];
    uint32_t u64_count;
    GUID   guid_keys[4];
    GUID   guid_vals[4];
    uint32_t guid_count;
    GUID   blob_key;
    uint8_t *blob_data;
    uint32_t blob_len;
} IrisHostAttrs;

static HRESULT WINAPI HostAttrs_QI(void *raw, REFIID riid, void **ppv) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g)) {
        *ppv = a;
        __atomic_fetch_add(&a->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI HostAttrs_AddRef(void *raw) {
    return (ULONG)__atomic_add_fetch(&((IrisHostAttrs *)raw)->ref_cnt, 1, __ATOMIC_RELAXED);
}
static ULONG WINAPI HostAttrs_Release(void *raw) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    long c = __atomic_sub_fetch(&a->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        mft_free(a->blob_data);
        mft_free(a);
    }
    return (ULONG)c;
}
static HRESULT WINAPI HostAttrs_GetUINT32(void *raw, REFGUID k, UINT32 *out) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !out) return E_POINTER;
    for (uint32_t i = 0; i < a->u32_count; i++) {
        if (guid_eq(&a->u32_keys[i], k)) { *out = a->u32_vals[i]; return S_OK; }
    }
    return E_FAIL;
}
static HRESULT WINAPI HostAttrs_SetUINT32(void *raw, REFGUID k, UINT32 v) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k) return E_POINTER;
    for (uint32_t i = 0; i < a->u32_count; i++) {
        if (guid_eq(&a->u32_keys[i], k)) { a->u32_vals[i] = v; return S_OK; }
    }
    if (a->u32_count >= 8U) return E_OUTOFMEMORY;
    a->u32_keys[a->u32_count] = *k;
    a->u32_vals[a->u32_count] = v;
    a->u32_count++;
    return S_OK;
}
static HRESULT WINAPI HostAttrs_GetUINT64(void *raw, REFGUID k, UINT64 *out) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !out) return E_POINTER;
    for (uint32_t i = 0; i < a->u64_count; i++) {
        if (guid_eq(&a->u64_keys[i], k)) { *out = a->u64_vals[i]; return S_OK; }
    }
    return E_FAIL;
}
static HRESULT WINAPI HostAttrs_SetUINT64(void *raw, REFGUID k, UINT64 v) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k) return E_POINTER;
    for (uint32_t i = 0; i < a->u64_count; i++) {
        if (guid_eq(&a->u64_keys[i], k)) { a->u64_vals[i] = v; return S_OK; }
    }
    if (a->u64_count >= 4U) return E_OUTOFMEMORY;
    a->u64_keys[a->u64_count] = *k;
    a->u64_vals[a->u64_count] = v;
    a->u64_count++;
    return S_OK;
}
static HRESULT WINAPI HostAttrs_GetGUID(void *raw, REFGUID k, GUID *out) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !out) return E_POINTER;
    for (uint32_t i = 0; i < a->guid_count; i++) {
        if (guid_eq(&a->guid_keys[i], k)) { *out = a->guid_vals[i]; return S_OK; }
    }
    return E_FAIL;
}
static HRESULT WINAPI HostAttrs_SetGUID(void *raw, REFGUID k, REFGUID v) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !v) return E_POINTER;
    for (uint32_t i = 0; i < a->guid_count; i++) {
        if (guid_eq(&a->guid_keys[i], k)) { a->guid_vals[i] = *v; return S_OK; }
    }
    if (a->guid_count >= 4U) return E_OUTOFMEMORY;
    a->guid_keys[a->guid_count] = *k;
    a->guid_vals[a->guid_count] = *v;
    a->guid_count++;
    return S_OK;
}
static HRESULT WINAPI HostAttrs_GetBlobSize(void *raw, REFGUID k, UINT32 *out) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !out) return E_POINTER;
    if (a->blob_data && a->blob_len > 0U && guid_eq(&a->blob_key, k)) {
        *out = a->blob_len;
        return S_OK;
    }
    return E_FAIL;
}
static HRESULT WINAPI HostAttrs_GetBlob(void *raw, REFGUID k, BYTE *buf, UINT32 cap, UINT32 *out) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || !buf) return E_POINTER;
    if (!a->blob_data || a->blob_len == 0U || !guid_eq(&a->blob_key, k)) return E_FAIL;
    if (cap < a->blob_len) return E_INVALIDARG;
    memcpy(buf, a->blob_data, a->blob_len);
    if (out) *out = a->blob_len;
    return S_OK;
}
static HRESULT WINAPI HostAttrs_SetBlob(void *raw, REFGUID k, const BYTE *buf, UINT32 len) {
    IrisHostAttrs *a = (IrisHostAttrs *)raw;
    if (!k || (!buf && len > 0U)) return E_POINTER;
    mft_free(a->blob_data);
    a->blob_data = NULL;
    a->blob_len  = 0U;
    if (len > 0U) {
        a->blob_data = (uint8_t *)mft_alloc(len);
        if (!a->blob_data) return E_OUTOFMEMORY;
        memcpy(a->blob_data, buf, len);
        a->blob_key = *k;
        a->blob_len = len;
    }
    return S_OK;
}
static HRESULT WINAPI HostAttrs_CopyAllItems(void *raw, void *dst_raw) {
    IrisHostAttrs *src = (IrisHostAttrs *)raw;
    IMFMediaType *dst = (IMFMediaType *)dst_raw;
    if (!dst || !dst->lpVtbl) return E_POINTER;
    for (uint32_t i = 0; i < src->u32_count; i++) {
        if (dst->lpVtbl->SetUINT32) (void)dst->lpVtbl->SetUINT32(dst, &src->u32_keys[i], src->u32_vals[i]);
    }
    for (uint32_t i = 0; i < src->u64_count; i++) {
        if (dst->lpVtbl->SetUINT64) (void)dst->lpVtbl->SetUINT64(dst, &src->u64_keys[i], src->u64_vals[i]);
    }
    for (uint32_t i = 0; i < src->guid_count; i++) {
        if (dst->lpVtbl->SetGUID) (void)dst->lpVtbl->SetGUID(dst, &src->guid_keys[i], &src->guid_vals[i]);
    }
    if (src->blob_data && src->blob_len > 0U && dst->lpVtbl->SetBlob) {
        (void)dst->lpVtbl->SetBlob(dst, &src->blob_key, src->blob_data, src->blob_len);
    }
    return S_OK;
}
static IMFAttributesVtbl g_HostAttrsVtbl = {
    .QueryInterface = HostAttrs_QI,
    .AddRef         = HostAttrs_AddRef,
    .Release        = HostAttrs_Release,
    .GetUINT32      = HostAttrs_GetUINT32,
    .GetUINT64      = HostAttrs_GetUINT64,
    .GetGUID        = HostAttrs_GetGUID,
    .GetBlobSize    = HostAttrs_GetBlobSize,
    .GetBlob        = HostAttrs_GetBlob,
    .SetUINT32      = HostAttrs_SetUINT32,
    .SetUINT64      = HostAttrs_SetUINT64,
    .SetGUID        = HostAttrs_SetGUID,
    .SetBlob        = HostAttrs_SetBlob,
    .CopyAllItems   = HostAttrs_CopyAllItems,
};
static IMFMediaType *host_create_media_type(void) {
    IrisHostAttrs *ha = (IrisHostAttrs *)mft_alloc(sizeof(IrisHostAttrs));
    if (!ha) return NULL;
    ha->lpVtbl  = &g_HostAttrsVtbl;
    ha->ref_cnt = 1;
    return (IMFMediaType *)ha;
}
#endif

static HRESULT mft_get_or_create_attrs(IMFMediaType **slot, void **pp) {
    if (!pp) return E_POINTER;
    *pp = NULL;
    if (!*slot) {
        IMFMediaType *a = NULL;
#ifdef WIN_IRIS_MFT_HOST_TEST
        IrisHostAttrs *ha = (IrisHostAttrs *)mft_alloc(sizeof(IrisHostAttrs));
        if (!ha) return E_OUTOFMEMORY;
        ha->lpVtbl  = &g_HostAttrsVtbl;
        ha->ref_cnt = 1;
        a = (IMFMediaType *)ha;
#else
        PFN_MFCreateAttributes pCreate = dyn_MFCreateAttributes();
        if (!pCreate) return E_NOTIMPL;
        HRESULT hr = pCreate((void **)&a, 3U);
        if (hr < 0 || !a) return hr < 0 ? hr : E_FAIL;
#endif
        if (a->lpVtbl->SetUINT32) {
            a->lpVtbl->SetUINT32(a, &MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE_g, 1U);
            a->lpVtbl->SetUINT32(a, &MF_SA_D3D11_AWARE_g, 1U);
            a->lpVtbl->SetUINT32(a, &MF_TRANSFORM_ASYNC_g, 0U);
        }
        *slot = a;
    }
    (*slot)->lpVtbl->AddRef(*slot);
    *pp = *slot;
    return S_OK;
}

static HRESULT mft_set_d3d_manager(QcomMfDxgiDeviceManager **slot, uintptr_t param) {
    if (param == 0U) {
        if (*slot) {
            (*slot)->lpVtbl->Release(*slot);
            *slot = NULL;
        }
        return S_OK;
    }
    QcomUnknown *unk = (QcomUnknown *)param;
    if (!unk->lpVtbl || !unk->lpVtbl->QueryInterface) {
        if (*slot) {
            (*slot)->lpVtbl->Release(*slot);
            *slot = NULL;
        }
        return E_NOINTERFACE;
    }
    QcomMfDxgiDeviceManager *mgr = NULL;
    HRESULT hr = unk->lpVtbl->QueryInterface(unk, &IID_IMFDXGIDeviceManager_g, (void **)&mgr);
    if (*slot) {
        (*slot)->lpVtbl->Release(*slot);
        *slot = NULL;
    }
    if (hr < 0 || !mgr) return E_NOINTERFACE;
    *slot = mgr;
    return S_OK;
}

static HRESULT mf_sample_get_buffer(IMFSample *sample, IMFMediaBuffer **out_buf) {
    if (!sample || !out_buf) return E_POINTER;
    *out_buf = NULL;
    if (sample->lpVtbl->GetBufferByIndex) {
        HRESULT hr = sample->lpVtbl->GetBufferByIndex(sample, 0U, out_buf);
        if (hr >= 0 && *out_buf) return hr;
    }
    if (sample->lpVtbl->ConvertToContiguousBuffer) {
        return sample->lpVtbl->ConvertToContiguousBuffer(sample, out_buf);
    }
    return E_NOTIMPL;
}

static void yuv_copy_rows_bounded(uint8_t *dst_y, uint32_t dst_pitch, uint32_t dst_plane_h,
                                  const uint8_t *src, size_t src_len, uint32_t src_stride, uint32_t src_scanline,
                                  uint32_t copy_row_bytes, uint32_t copy_h) {
    uint32_t row_n = (copy_row_bytes <= dst_pitch) ? copy_row_bytes : dst_pitch;
    if (row_n > src_stride) row_n = src_stride;
    for (uint32_t r = 0; r < copy_h; r++) {
        size_t s_off = (size_t)r * (size_t)src_stride;
        if (s_off + row_n > src_len) break;
        memcpy(dst_y + (size_t)r * (size_t)dst_pitch, src + s_off, row_n);
    }
    size_t src_uv_base = (size_t)src_stride * (size_t)src_scanline;
    uint8_t *dst_uv = dst_y + (size_t)dst_pitch * (size_t)dst_plane_h;
    uint32_t uv_rows = copy_h / 2U;
    for (uint32_t r = 0; r < uv_rows; r++) {
        size_t s_off = src_uv_base + (size_t)r * (size_t)src_stride;
        if (s_off + row_n > src_len) break;
        memcpy(dst_uv + (size_t)r * (size_t)dst_pitch, src + s_off, row_n);
    }
}

static HRESULT mft_write_yuv_to_sample(IrisMft *s, IMFSample *sample) {
    IMFMediaBuffer *buf = NULL;
    HRESULT hr = mf_sample_get_buffer(sample, &buf);
    if (hr < 0 || !buf) return hr < 0 ? hr : E_FAIL;

    uint32_t w = s->width ? s->width : 1280U;
    uint32_t h = s->height ? s->height : 720U;
    uint32_t src_stride = s->out_stride ? s->out_stride
                                        : (s->out_is_p010 ? ((w * 2U + 255U) & ~255U) : ((w + 127U) & ~127U));
    uint32_t src_scanline = s->out_height ? s->out_height : ((h + 31U) & ~31U);
    uint32_t row_bytes = s->out_is_p010 ? (w * 2U) : w;

    /* Path 1: IMFDXGIBuffer -> ID3D11Texture2D upload (staging Map+CopySubresourceRegion / UpdateSubresource) */
    if (buf->lpVtbl->QueryInterface) {
        QcomMfDxgiBuffer *dxgi_buf = NULL;
        if (buf->lpVtbl->QueryInterface(buf, &IID_IMFDXGIBuffer_g, (void **)&dxgi_buf) >= 0 && dxgi_buf) {
            QcomD3d11Texture2D *tex = NULL;
            UINT32 subres = 0U;
            hr = dxgi_buf->lpVtbl->GetResource(dxgi_buf, &IID_ID3D11Texture2D_g, (void **)&tex);
            if (hr >= 0 && tex) {
                if (dxgi_buf->lpVtbl->GetSubresourceIndex)
                    (void)dxgi_buf->lpVtbl->GetSubresourceIndex(dxgi_buf, &subres);
                QCOM_D3D11_TEXTURE2D_DESC desc;
                memset(&desc, 0, sizeof(desc));
                if (tex->lpVtbl->GetDesc) tex->lpVtbl->GetDesc(tex, &desc);
                QcomD3d11Device *dev = NULL;
                if (tex->lpVtbl->GetDevice) tex->lpVtbl->GetDevice(tex, &dev);
                QcomD3d11DeviceContext *ctx = NULL;
                if (dev && dev->lpVtbl->GetImmediateContext) dev->lpVtbl->GetImmediateContext(dev, &ctx);

                hr = E_FAIL;
                if (dev && ctx) {
                    uint32_t tex_w = desc.Width ? desc.Width : w;
                    uint32_t tex_h = desc.Height ? desc.Height : h;
                    uint32_t copy_w = (w < tex_w) ? w : tex_w;
                    uint32_t copy_h = (h < tex_h) ? h : tex_h;
                    if (copy_h > src_scanline) copy_h = src_scanline;
                    int is_p010 = (desc.Format == DXGI_FORMAT_P010) || (desc.Format == DXGI_FORMAT_UNKNOWN && s->out_is_p010);
                    uint32_t copy_row = copy_w * (is_p010 ? 2U : 1U);

                    int direct_map = (desc.Usage == QCOM_D3D11_USAGE_STAGING &&
                                      (desc.CPUAccessFlags & QCOM_D3D11_CPU_ACCESS_WRITE) != 0U);
                    QcomD3d11Texture2D *map_tex = direct_map ? tex : NULL;
                    UINT32 map_sub = direct_map ? subres : 0U;
                    if (!direct_map && dev->lpVtbl->CreateTexture2D) {
                        uint32_t want_fmt = desc.Format ? desc.Format : (is_p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
                        if (!s->staging_tex || s->staging_dev != dev ||
                            s->staging_w != tex_w || s->staging_h != tex_h || s->staging_fmt != want_fmt) {
                            iris_mft_release_staging(s);
                            QCOM_D3D11_TEXTURE2D_DESC sdesc = desc;
                            sdesc.Width              = tex_w;
                            sdesc.Height             = tex_h;
                            sdesc.MipLevels          = 1U;
                            sdesc.ArraySize          = 1U;
                            sdesc.Format             = want_fmt;
                            sdesc.SampleDesc_Count   = 1U;
                            sdesc.SampleDesc_Quality = 0U;
                            sdesc.Usage              = QCOM_D3D11_USAGE_STAGING;
                            sdesc.BindFlags          = 0U;
                            sdesc.CPUAccessFlags     = QCOM_D3D11_CPU_ACCESS_WRITE;
                            sdesc.MiscFlags          = 0U;
                            QcomD3d11Texture2D *created = NULL;
                            if (dev->lpVtbl->CreateTexture2D(dev, &sdesc, NULL, &created) >= 0 && created) {
                                s->staging_tex = created;
                                s->staging_dev = dev;
                                s->staging_w   = tex_w;
                                s->staging_h   = tex_h;
                                s->staging_fmt = want_fmt;
                            }
                        }
                        if (s->staging_tex) {
                            map_tex = s->staging_tex;
                        }
                    }

                    if (map_tex && ctx->lpVtbl->Map && ctx->lpVtbl->Unmap) {
                        QCOM_D3D11_MAPPED_SUBRESOURCE mapped;
                        memset(&mapped, 0, sizeof(mapped));
                        hr = ctx->lpVtbl->Map(ctx, map_tex, map_sub, QCOM_D3D11_MAP_WRITE, 0U, &mapped);
                        if (hr >= 0 && mapped.pData && mapped.RowPitch > 0U) {
                            yuv_copy_rows_bounded((uint8_t *)mapped.pData, mapped.RowPitch, tex_h,
                                                  s->out_pix, s->out_pix_len, src_stride, src_scanline,
                                                  copy_row, copy_h);
                            ctx->lpVtbl->Unmap(ctx, map_tex, map_sub);
                            if (!direct_map && ctx->lpVtbl->CopySubresourceRegion) {
                                ctx->lpVtbl->CopySubresourceRegion(ctx, tex, subres, 0U, 0U, 0U, s->staging_tex, 0U, NULL);
                            }
                            hr = S_OK;
                        } else if (hr >= 0) {
                            ctx->lpVtbl->Unmap(ctx, map_tex, map_sub);
                            hr = E_FAIL;
                        }
                    } else if (ctx->lpVtbl->UpdateSubresource && src_scanline == tex_h &&
                               s->out_pix_len >= (uint32_t)((size_t)src_stride * (size_t)src_scanline * 3U / 2U)) {
                        ctx->lpVtbl->UpdateSubresource(ctx, tex, subres, NULL, s->out_pix, src_stride,
                                                       (UINT32)((size_t)src_stride * (size_t)src_scanline * 3U / 2U));
                        hr = S_OK;
                    }
                }
                if (ctx) ctx->lpVtbl->Release(ctx);
                if (dev) dev->lpVtbl->Release(dev);
                tex->lpVtbl->Release(tex);
                dxgi_buf->lpVtbl->Release(dxgi_buf);
                buf->lpVtbl->Release(buf);
                return hr;
            }
            dxgi_buf->lpVtbl->Release(dxgi_buf);
        }

        /* Path 2: IMF2DBuffer -> Lock2D / Unlock2D */
        QcomMf2dBuffer *buf2d = NULL;
        if (buf->lpVtbl->QueryInterface(buf, &IID_IMF2DBuffer_g, (void **)&buf2d) >= 0 && buf2d) {
            BYTE *dst_y = NULL;
            int32_t pitch = 0;
            hr = buf2d->lpVtbl->Lock2D(buf2d, &dst_y, &pitch);
            if (hr >= 0 && dst_y && pitch > 0) {
                uint32_t dst_stride = (uint32_t)pitch;
                uint32_t copy_h = (h <= src_scanline) ? h : src_scanline;
                yuv_copy_rows_bounded(dst_y, dst_stride, h,
                                      s->out_pix, s->out_pix_len, src_stride, src_scanline,
                                      row_bytes, copy_h);
                buf2d->lpVtbl->Unlock2D(buf2d);
                if (buf->lpVtbl->SetCurrentLength) {
                    (void)buf->lpVtbl->SetCurrentLength(buf, (DWORD)((size_t)dst_stride * (size_t)h * 3U / 2U));
                }
                buf2d->lpVtbl->Release(buf2d);
                buf->lpVtbl->Release(buf);
                return S_OK;
            }
            if (hr >= 0) buf2d->lpVtbl->Unlock2D(buf2d);
            buf2d->lpVtbl->Release(buf2d);
        }
    }

    /* Path 3: Linear IMFMediaBuffer::Lock fallback */
    BYTE *dst = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &dst, &max_l, &cur_l);
    if (hr < 0 || !dst) { buf->lpVtbl->Release(buf); return hr < 0 ? hr : E_FAIL; }
    DWORD copy_n = (s->out_pix_len <= max_l) ? s->out_pix_len : max_l;
    memcpy(dst, s->out_pix, copy_n);
    buf->lpVtbl->SetCurrentLength(buf, copy_n);
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    return S_OK;
}

static ULONG WINAPI Mft_Release(IrisMft *self) {
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        iris_mft_close_session(self);
        iris_mft_release_staging(self);
        mft_dev_close(self->h_dev);
        if (self->in_mt && self->in_mt->lpVtbl && self->in_mt->lpVtbl->Release)
            self->in_mt->lpVtbl->Release(self->in_mt);
        if (self->dxgi_mgr) self->dxgi_mgr->lpVtbl->Release(self->dxgi_mgr);
        if (self->attrs) self->attrs->lpVtbl->Release(self->attrs);
        mft_free(self->extradata);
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
    uint32_t def_stride = s->out_is_p010 ? ((s->width * 2U + 255U) & ~255U) : ((s->width + 127U) & ~127U);
    uint32_t w = s->out_stride ? s->out_stride : def_stride;
    uint32_t h = s->out_height ? s->out_height : ((s->height + 31U) & ~31U);
    info->cbSize = w * h * 3U / 2U;
    info->cbAlignment = s->out_is_p010 ? 256U : 64U;
    return S_OK;
}
static HRESULT WINAPI Mft_GetAttributes(IrisMft *s, void **p) {
    return mft_get_or_create_attrs(&s->attrs, p);
}
static HRESULT WINAPI Mft_GetInputStreamAttributes(IrisMft *s, DWORD i, void **p) { (void)s;(void)i;(void)p; return E_NOTIMPL; }
static HRESULT WINAPI Mft_GetOutputStreamAttributes(IrisMft *s, DWORD i, void **p) { (void)s;(void)i;(void)p; return E_NOTIMPL; }
static HRESULT WINAPI Mft_DeleteInputStream(IrisMft *s, DWORD i) { (void)s;(void)i; return E_NOTIMPL; }
static HRESULT WINAPI Mft_AddInputStreams(IrisMft *s, DWORD n, DWORD *i) { (void)s;(void)n;(void)i; return E_NOTIMPL; }

static HRESULT WINAPI Mft_GetInputAvailableType(IrisMft *s, DWORD id, DWORD idx, IMFMediaType **pp) {
    (void)s;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (idx >= IRIS_DEC_SUB_COUNT) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    static const GUID *kSubs[IRIS_DEC_SUB_COUNT] = {
        &MFVideoFormat_H264_g, &MFVideoFormat_HEVC_g, &MFVideoFormat_VP90_g,
#ifndef QCOM_IRIS_NO_AV1
        &MFVideoFormat_AV1_g,
#endif
    };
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
    int offer_p010 = s->out_is_p010 ? (idx == 0U) : (idx == 1U);
#ifdef WIN_IRIS_MFT_HOST_TEST
    IMFMediaType *mt = host_create_media_type();
    if (!mt) return E_OUTOFMEMORY;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
#endif
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, offer_p010 ? &MFVideoFormat_P010_g : &MFVideoFormat_NV12_g);
    uint64_t fs = ((uint64_t)(s->width ? s->width : 1280U) << 32) | (uint64_t)(s->height ? s->height : 720U);
    mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_SIZE_g, fs);
    uint32_t w = s->width ? s->width : 1280U;
    uint32_t stride = offer_p010
                      ? ((s->out_is_p010 && s->out_stride) ? s->out_stride : ((w * 2U + 255U) & ~255U))
                      : ((!s->out_is_p010 && s->out_stride) ? s->out_stride : ((w + 127U) & ~127U));
    mt->lpVtbl->SetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, stride);
    *pp = mt;
    return S_OK;
}

static int iris_dim_valid(uint32_t w, uint32_t h) {
    uint32_t min_d = (w < h) ? w : h;
    uint32_t max_d = (w > h) ? w : h;
    return (min_d >= 64U && max_d <= 4096U && min_d <= 2304U) ? 1 : 0;
}

static HRESULT WINAPI Mft_SetInputType(IrisMft *s, DWORD id, IMFMediaType *mt, DWORD flags) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) {
        s->in_type_set = 0;
        if (s->in_mt && s->in_mt->lpVtbl && s->in_mt->lpVtbl->Release)
            s->in_mt->lpVtbl->Release(s->in_mt);
        s->in_mt = NULL;
        mft_free(s->extradata);
        s->extradata     = NULL;
        s->extradata_len = 0U;
        s->extradata_sent = 0;
        iris_mft_release_staging(s);
        iris_mft_close_session(s);
        return S_OK;
    }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    uint32_t codec = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 || !subtype_to_codec(&sub, &codec))
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = 1280U, h = 720U;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (!iris_dim_valid(w, h)) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U /* MFT_SET_TYPE_TEST_ONLY */) return S_OK;

    iris_mft_close_session(s);
    iris_mft_release_staging(s);
    if (s->in_mt && s->in_mt->lpVtbl && s->in_mt->lpVtbl->Release)
        s->in_mt->lpVtbl->Release(s->in_mt);
    s->in_mt = mt;
    if (mt->lpVtbl->AddRef) mt->lpVtbl->AddRef(mt);

    /* Extract out-of-band AVCC/HVCC/Annex-B sequence header from MF_MT_MPEG_SEQUENCE_HEADER */
    mft_free(s->extradata);
    s->extradata      = NULL;
    s->extradata_len  = 0U;
    s->extradata_sent = 0;
    if (codec < 2U && mt->lpVtbl->GetBlobSize && mt->lpVtbl->GetBlob) {
        UINT32 blob_sz = 0U;
        if (mt->lpVtbl->GetBlobSize(mt, &MF_MT_MPEG_SEQUENCE_HEADER_g, &blob_sz) >= 0 &&
            blob_sz > 0U && blob_sz <= 65536U) {
            uint8_t *raw = (uint8_t *)mft_alloc(blob_sz);
            if (raw) {
                UINT32 got = 0U;
                if (mt->lpVtbl->GetBlob(mt, &MF_MT_MPEG_SEQUENCE_HEADER_g, raw, blob_sz, &got) >= 0 && got > 0U) {
                    size_t cap = (size_t)got * 2U + 256U;
                    uint8_t *annexb = (uint8_t *)mft_alloc(cap);
                    if (annexb) {
                        size_t n = iris_extract_extradata_annexb(codec, raw, got, annexb, cap);
                        if (n > 0U) {
                            s->extradata     = annexb;
                            s->extradata_len = n;
                        } else {
                            mft_free(annexb);
                        }
                    }
                }
                mft_free(raw);
            }
        }
    }

    s->codec      = codec;
    s->width      = w;
    s->height     = h;
    s->out_stride = (w + 127U) & ~127U;
    s->out_height = (h + 31U) & ~31U;
    s->in_type_set = 1;
    return S_OK;
}

static HRESULT WINAPI Mft_SetOutputType(IrisMft *s, DWORD id, IMFMediaType *mt, DWORD flags) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!mt) {
        s->out_type_set   = 0;
        s->out_is_p010    = 0;
        s->format_changed = 0;
        iris_mft_release_staging(s);
        return S_OK;
    }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    int is_p010 = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0)
        return MF_E_INVALIDMEDIATYPE;
    if (guid_eq(&sub, &MFVideoFormat_NV12_g))      is_p010 = 0;
    else if (guid_eq(&sub, &MFVideoFormat_P010_g)) is_p010 = 1;
    else return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U) return S_OK;
    iris_mft_release_staging(s);
    s->out_is_p010     = is_p010;
    s->out_stride      = is_p010 ? ((s->width * 2U + 255U) & ~255U) : ((s->width + 127U) & ~127U);
    s->out_height      = (s->height + 31U) & ~31U;
    s->negotiated_w    = s->width;
    s->negotiated_h    = s->height;
    s->negotiated_p010 = is_p010;
    s->format_changed  = 0;
    s->out_type_set    = 1;
    return S_OK;
}

static HRESULT WINAPI Mft_GetInputCurrentType(IrisMft *s, DWORD id, IMFMediaType **pp) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
#ifdef WIN_IRIS_MFT_HOST_TEST
    IMFMediaType *clone = host_create_media_type();
    if (!clone) return E_OUTOFMEMORY;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *clone = NULL;
    HRESULT hr = pCreate((void **)&clone);
    if (hr < 0 || !clone) return hr < 0 ? hr : E_FAIL;
#endif
    if (s->in_mt && s->in_mt->lpVtbl && s->in_mt->lpVtbl->CopyAllItems) {
        HRESULT chr = s->in_mt->lpVtbl->CopyAllItems(s->in_mt, clone);
        if (chr < 0) {
            clone->lpVtbl->Release(clone);
            return chr;
        }
    } else {
        static const GUID *kSubs[IRIS_DEC_SUB_COUNT] = {
            &MFVideoFormat_H264_g, &MFVideoFormat_HEVC_g, &MFVideoFormat_VP90_g,
#ifndef QCOM_IRIS_NO_AV1
            &MFVideoFormat_AV1_g,
#endif
        };
        uint32_t c = (s->codec < IRIS_DEC_SUB_COUNT) ? s->codec : 0U;
        clone->lpVtbl->SetGUID(clone, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
        clone->lpVtbl->SetGUID(clone, &MF_MT_SUBTYPE_g, kSubs[c]);
        clone->lpVtbl->SetUINT64(clone, &MF_MT_FRAME_SIZE_g,
                                 ((uint64_t)(s->width ? s->width : 1280U) << 32) | (uint64_t)(s->height ? s->height : 720U));
        if (s->extradata && s->extradata_len > 0U && clone->lpVtbl->SetBlob) {
            (void)clone->lpVtbl->SetBlob(clone, &MF_MT_MPEG_SEQUENCE_HEADER_g, s->extradata, (UINT32)s->extradata_len);
        }
    }
    *pp = clone;
    return S_OK;
}
static HRESULT WINAPI Mft_GetOutputCurrentType(IrisMft *s, DWORD id, IMFMediaType **pp) {
    if (!s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return Mft_GetOutputAvailableType(s, id, 0U, pp);
}
static HRESULT WINAPI Mft_GetInputStatus(IrisMft *s, DWORD id, DWORD *fl) {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!fl) return E_POINTER;
    *fl = (s->have_frame || s->format_changed) ? 0U : 1U /* MFT_INPUT_STATUS_ACCEPT_DATA */;
    return S_OK;
}
static HRESULT WINAPI Mft_GetOutputStatus(IrisMft *s, DWORD *fl) {
    if (!fl) return E_POINTER;
    *fl = (s->have_frame || s->format_changed || s->draining) ? 1U /* MFT_OUTPUT_STATUS_SAMPLE_READY */ : 0U;
    return S_OK;
}
static HRESULT WINAPI Mft_SetOutputBounds(IrisMft *s, LONGLONG a, LONGLONG b) { (void)s;(void)a;(void)b; return E_NOTIMPL; }
static HRESULT WINAPI Mft_ProcessEvent(IrisMft *s, DWORD i, void *e) { (void)s;(void)i;(void)e; return E_NOTIMPL; }

static HRESULT WINAPI Mft_ProcessMessage(IrisMft *s, DWORD msg, uintptr_t param) {
    if (msg == QCOM_MFT_MESSAGE_SET_D3D_MANAGER) {
        iris_mft_release_staging(s);
        return mft_set_d3d_manager(&s->dxgi_mgr, param);
    }
    if (msg == 0U /* MFT_MESSAGE_COMMAND_FLUSH */) {
        s->have_frame     = 0;
        s->draining       = 0;
        s->format_changed = 0;
        s->extradata_sent = 0;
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
            s->draining = 1;
        }
    } else if (msg == 0x10000001U /* MFT_MESSAGE_NOTIFY_END_OF_STREAM */) {
        iris_mft_release_staging(s);
        iris_mft_close_session(s);
    } else if (msg == 0x10000000U /* BEGIN_STREAMING */ || msg == 0x10000003U /* START_OF_STREAM */) {
        s->draining = 0;
    }
    return S_OK;
}

static HRESULT iris_mft_ensure_io_buf(IrisMft *s, size_t need) {
    const size_t kMinIoCap = 512U * 1024U;
    if (need < kMinIoCap) need = kMinIoCap;
    if (need > s->io_cap) {
        mft_free(s->io_buf);
        s->io_buf = (uint8_t *)mft_alloc(need);
        s->io_cap = s->io_buf ? need : 0U;
    }
    return s->io_buf ? S_OK : E_OUTOFMEMORY;
}

static HRESULT iris_mft_consume_decode_resp(IrisMft *s, const WIN_IRIS_DECODE_RESP *resp, DWORD ret_bytes) {
    if (resp->status < 0) return E_FAIL;
    /* Handle upscaled mid-stream DRC where KMD kept the frame in FIFO because s->io_cap was too small */
    if (resp->status == IRIS_DECODE_STATUS_OK && resp->out_bytes == 0U &&
        resp->out_width > 0U && resp->out_height > 0U && s->session_handle) {
        size_t need = (size_t)resp->out_width * (size_t)resp->out_height * 3U / 2U +
                      4096U + sizeof(WIN_IRIS_DECODE_RESP);
        if (need > s->io_cap) {
            HRESULT hr = iris_mft_ensure_io_buf(s, need);
            if (hr < 0) return hr;
            WIN_IRIS_DECODE_REQ *pull = (WIN_IRIS_DECODE_REQ *)s->io_buf;
            memset(pull, 0, sizeof(*pull));
            pull->session_handle = s->session_handle;
            DWORD pull_ret = 0;
            BOOL ok = mft_dev_ioctl(s->h_dev, IOCTL_IRIS_DECODE_FRAME,
                                    s->io_buf, (DWORD)sizeof(WIN_IRIS_DECODE_REQ),
                                    s->io_buf, (DWORD)s->io_cap, &pull_ret);
            if (!ok || pull_ret < sizeof(WIN_IRIS_DECODE_RESP)) return E_FAIL;
            resp = (const WIN_IRIS_DECODE_RESP *)s->io_buf;
            ret_bytes = pull_ret;
            if (resp->status < 0) return E_FAIL;
        }
    }
    if (resp->status == 0 && resp->out_bytes > 0U &&
        ret_bytes >= sizeof(WIN_IRIS_DECODE_RESP) + resp->out_bytes) {
        if (resp->out_bytes > s->out_pix_cap) {
            mft_free(s->out_pix);
            s->out_pix = (uint8_t *)mft_alloc(resp->out_bytes);
            s->out_pix_cap = s->out_pix ? resp->out_bytes : 0U;
        }
        if (!s->out_pix) return E_OUTOFMEMORY;
        memcpy(s->out_pix, (const uint8_t *)resp + sizeof(WIN_IRIS_DECODE_RESP), resp->out_bytes);
        s->out_pix_len = resp->out_bytes;

        uint32_t new_w    = resp->crop_width  ? resp->crop_width  : s->width;
        uint32_t new_h    = resp->crop_height ? resp->crop_height : s->height;
        int      new_p010 = (resp->bit_depth >= 10U) ? 1 : 0;
        if (new_w != s->negotiated_w || new_h != s->negotiated_h || new_p010 != s->negotiated_p010) {
            s->width          = new_w;
            s->height         = new_h;
            s->out_is_p010    = new_p010;
            s->format_changed = 1;
        }
        s->out_stride     = resp->out_width  ? resp->out_width
                                             : (new_p010 ? ((new_w * 2U + 255U) & ~255U) : ((new_w + 127U) & ~127U));
        s->out_height     = resp->out_height ? resp->out_height : ((new_h + 31U) & ~31U);
        s->frame_ts_100ns = (int64_t)(resp->timestamp_us * 10ULL);
        s->have_frame     = 1;
    }
    return S_OK;
}

static HRESULT WINAPI Mft_ProcessInput(IrisMft *s, DWORD id, IMFSample *sample, DWORD flags) {
    (void)flags;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!sample) return E_POINTER;
    if (!s->in_type_set || !s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (s->have_frame || s->format_changed) return MF_E_NOTACCEPTING;
    if (!iris_mft_ensure_session(s)) return E_FAIL;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = sample->lpVtbl->ConvertToContiguousBuffer(sample, &buf);
    if (hr < 0 || !buf) return hr;

    BYTE *src = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &src, &max_l, &cur_l);
    if (hr < 0 || !src || cur_l == 0U) { buf->lpVtbl->Release(buf); return hr < 0 ? hr : S_OK; }

    LONGLONG ts = 0;
    (void)sample->lpVtbl->GetSampleTime(sample, &ts);

    size_t extra_n = (s->extradata && s->extradata_len > 0U && !s->extradata_sent) ? s->extradata_len : 0U;
    size_t req_cap = sizeof(WIN_IRIS_DECODE_REQ) + extra_n + (size_t)cur_l + 64U;
    uint32_t p010_stride = ((s->width ? s->width : 1280U) * 2U + 255U) & ~255U;
    uint32_t est_stride = (s->out_stride > p010_stride) ? s->out_stride : p010_stride;
    size_t out_est = (size_t)est_stride * (size_t)s->out_height * 3U / 2U + 4096U + sizeof(WIN_IRIS_DECODE_RESP);
    size_t need = (req_cap > out_est) ? req_cap : out_est;
    if (iris_mft_ensure_io_buf(s, need) < 0) { buf->lpVtbl->Unlock(buf); buf->lpVtbl->Release(buf); return E_OUTOFMEMORY; }

    uint8_t *bs_dst = s->io_buf + sizeof(WIN_IRIS_DECODE_REQ);
    size_t bs_cap   = s->io_cap - sizeof(WIN_IRIS_DECODE_REQ);
    if (extra_n > 0U) {
        memcpy(bs_dst, s->extradata, extra_n);
    }
    size_t norm_len = iris_normalize_bitstream(s->codec, src, cur_l, bs_dst + extra_n, bs_cap - extra_n);
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    if (norm_len == 0U) return E_INVALIDARG;
    size_t total_bs = extra_n + norm_len;
    if (extra_n > 0U) s->extradata_sent = 1;

    WIN_IRIS_DECODE_REQ *req = (WIN_IRIS_DECODE_REQ *)s->io_buf;
    req->session_handle = s->session_handle;
    req->flags          = 0U;
    req->timestamp_us   = (ts > 0) ? ((uint64_t)ts / 10ULL) : 0ULL;
    req->in_bytes       = (uint32_t)total_bs;
    req->reserved       = 0U;

    DWORD ret_bytes = 0;
    BOOL ok = mft_dev_ioctl(s->h_dev, IOCTL_IRIS_DECODE_FRAME,
                            s->io_buf, (DWORD)(sizeof(WIN_IRIS_DECODE_REQ) + total_bs),
                            s->io_buf, (DWORD)s->io_cap, &ret_bytes);
    if (!ok || ret_bytes < sizeof(WIN_IRIS_DECODE_RESP)) return E_FAIL;

    s->draining = 0;
    return iris_mft_consume_decode_resp(s, (const WIN_IRIS_DECODE_RESP *)s->io_buf, ret_bytes);
}

static HRESULT WINAPI Mft_ProcessOutput(IrisMft *s, DWORD flags, DWORD cnt, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) {
    (void)flags;
    if (!out || !status || cnt < 1U) return E_INVALIDARG;
    *status = 0U;
    out[0].dwStatus = 0U;

    if (s->format_changed) {
        s->format_changed = 0;
        s->out_type_set   = 0;
        out[0].dwStatus   = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
        return MF_E_TRANSFORM_STREAM_CHANGE;
    }

    /* During DRAIN, pull remaining FIFO frames from KMD with in_bytes == 0 */
    if (!s->have_frame && s->draining && s->session_handle) {
        uint32_t p010_stride = ((s->width ? s->width : 1280U) * 2U + 255U) & ~255U;
        uint32_t est_stride  = (s->out_stride > p010_stride) ? s->out_stride : p010_stride;
        size_t need = (size_t)est_stride * (size_t)(s->out_height ? s->out_height : 736U) * 3U / 2U +
                      4096U + sizeof(WIN_IRIS_DECODE_RESP);
        if (iris_mft_ensure_io_buf(s, need) < 0) return E_OUTOFMEMORY;

        WIN_IRIS_DECODE_REQ *req = (WIN_IRIS_DECODE_REQ *)s->io_buf;
        memset(req, 0, sizeof(*req));
        req->session_handle = s->session_handle;
        DWORD ret_bytes = 0;
        BOOL ok = mft_dev_ioctl(s->h_dev, IOCTL_IRIS_DECODE_FRAME,
                                s->io_buf, (DWORD)sizeof(WIN_IRIS_DECODE_REQ),
                                s->io_buf, (DWORD)s->io_cap, &ret_bytes);
        if (!ok || ret_bytes < sizeof(WIN_IRIS_DECODE_RESP)) {
            s->draining = 0;
            return E_FAIL;
        }
        HRESULT chr = iris_mft_consume_decode_resp(s, (const WIN_IRIS_DECODE_RESP *)s->io_buf, ret_bytes);
        if (chr < 0) {
            s->draining = 0;
            return chr;
        }
        if (s->format_changed) {
            s->format_changed = 0;
            s->out_type_set   = 0;
            out[0].dwStatus   = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }
        if (!s->have_frame) {
            s->draining = 0;
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        }
    }

    if (!s->have_frame) return MF_E_TRANSFORM_NEED_MORE_INPUT;
    if (!out[0].pSample) return E_INVALIDARG;

    HRESULT hr = mft_write_yuv_to_sample(s, out[0].pSample);
    if (hr < 0) return hr;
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

#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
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
 * NV12 / IYUV / I420 / P010 -> H.264 / HEVC Annex-B via \\.\QcomIris (HFI Gen2)
 * Implements IMFTransform + ICodecAPI (CBR/VBR, bitrate, GOP, quality, low-latency, force-IDR)
 * ============================================================================ */
typedef struct IrisEncMft {
    const IMFTransformVtbl *lpVtbl;
    const ICodecAPIVtbl    *codec_api_vtbl;
    volatile long ref_cnt;
    IMFMediaType *attrs;
    QcomMfDxgiDeviceManager *dxgi_mgr;
    HANDLE   h_dev;
    uint32_t session_handle;
    int      configured;
    uint32_t codec;          /* IRIS_CODEC_H264 or IRIS_CODEC_HEVC */
    uint32_t width;
    uint32_t height;
    uint32_t in_stride;      /* caller NV12/IYUV/P010 stride (0 = width or width*2) */
    uint32_t aligned_stride; /* hardware 128B-aligned (NV12) or 256B-aligned (P010) stride */
    uint32_t aligned_scanline;
    uint32_t nv12_buf_size;
    uint32_t bs_buf_size;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t bitrate_mode;
    uint32_t rc_mode_mf;     /* eAVEncCommonRateControlMode */
    uint32_t quality;        /* 0..100 */
    uint32_t gop_p_frames;
    uint32_t profile;
    uint32_t level;
    int      low_latency;
    int      force_keyframe;
    int      in_is_planar420;/* 1 if IYUV/I420 input -> auto-convert to NV12 */
    int      in_is_p010;     /* 1 if 10-bit P010 input -> HEVC Main10 only */
    int      in_subtype_idx; /* 0=NV12, 1=IYUV, 2=I420, 3=P010 */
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
    QcomD3d11Texture2D *staging_tex;
    QcomD3d11Device    *staging_dev;
    uint32_t staging_w;
    uint32_t staging_h;
    uint32_t staging_fmt;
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

static void iris_enc_mft_release_staging(IrisEncMft *self) {
    if (self->staging_tex) {
        self->staging_tex->lpVtbl->Release(self->staging_tex);
        self->staging_tex = NULL;
    }
    self->staging_dev = NULL;
    self->staging_w   = 0U;
    self->staging_h   = 0U;
    self->staging_fmt = 0U;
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
    uint32_t cfg_flags = IRIS_ENC_CFG_PREPEND_SPSPPS | (self->in_is_p010 ? IRIS_ENC_CFG_P010 : 0U);
    uint32_t def_stride = self->in_is_p010 ? ((w * 2U + 255U) & ~255U) : ((w + 127U) & ~127U);

    if (!self->session_handle) {
        IRIS_ENC_CREATE_REQ creq;
        memset(&creq, 0, sizeof(creq));
        creq.codec  = self->codec;
        creq.width  = w;
        creq.height = h;
        creq.fps    = fps;
        creq.flags  = cfg_flags;
        IRIS_ENC_CREATE_RESP cresp;
        memset(&cresp, 0, sizeof(cresp));
        DWORD ret = 0;
        if (!mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CREATE_ENC_SESSION, &creq, sizeof(creq), &cresp, sizeof(cresp), &ret) ||
            cresp.status != 0 || cresp.session_handle == 0U)
            return 0;
        self->session_handle   = cresp.session_handle;
        self->aligned_stride   = cresp.aligned_stride ? cresp.aligned_stride : def_stride;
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
        cfg.profile        = (self->in_is_p010 && self->codec == IRIS_CODEC_HEVC) ? 2U : self->profile;
        cfg.level          = self->level;
        cfg.flags          = cfg_flags;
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
    if (guid_eq(riid, &IID_ICodecAPI_g)) {
        *ppv = &self->codec_api_vtbl;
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
        iris_enc_mft_release_staging(self);
        mft_dev_close(self->h_dev);
        if (self->dxgi_mgr) self->dxgi_mgr->lpVtbl->Release(self->dxgi_mgr);
        if (self->attrs) self->attrs->lpVtbl->Release(self->attrs);
        mft_free(self->io_buf);
        mft_free(self->out_bs);
        mft_free(self);
    }
    return (ULONG)c;
}
static HRESULT WINAPI EncMft_GetAttributes(IrisMft *raw, void **p) {
    return mft_get_or_create_attrs(&((IrisEncMft *)raw)->attrs, p);
}

/* ---- ICodecAPI Implementation for IrisEncMft (OBS / FFmpeg h264_mf / IMFSinkWriter) ---- */
static inline IrisEncMft *enc_from_codecapi(void *pApi) {
    return (IrisEncMft *)((uint8_t *)pApi - offsetof(IrisEncMft, codec_api_vtbl));
}
static void var_set_ui4(IRIS_VARIANT *v, uint32_t val) {
    memset(v, 0, sizeof(*v));
    v->vt = IRIS_VT_UI4;
    v->u.ulVal = val;
}
static void var_set_bool(IRIS_VARIANT *v, int b) {
    memset(v, 0, sizeof(*v));
    v->vt = IRIS_VT_BOOL;
    v->u.boolVal = b ? (int16_t)-1 : (int16_t)0;
}
static int var_get_u32(const IRIS_VARIANT *v, uint32_t *out) {
    if (!v || !out) return 0;
    if (v->vt == IRIS_VT_UI4) { *out = v->u.ulVal; return 1; }
    if (v->vt == IRIS_VT_I4)  { *out = (v->u.lVal < 0) ? 0U : (uint32_t)v->u.lVal; return 1; }
    if (v->vt == IRIS_VT_UI8) { *out = (uint32_t)v->u.ullVal; return 1; }
    if (v->vt == IRIS_VT_BOOL){ *out = (v->u.boolVal != 0) ? 1U : 0U; return 1; }
    return 0;
}
static int enc_codecapi_known(const GUID *api) {
    if (!api) return 0;
    return guid_eq(api, &CODECAPI_AVEncCommonRateControlMode_g) ||
           guid_eq(api, &CODECAPI_AVEncCommonMeanBitRate_g) ||
           guid_eq(api, &CODECAPI_AVEncCommonQuality_g) ||
           guid_eq(api, &CODECAPI_AVEncMPVGOPSize_g) ||
           guid_eq(api, &CODECAPI_AVEncMPVDefaultBPictureCount_g) ||
           guid_eq(api, &CODECAPI_AVEncVideoForceKeyFrame_g) ||
           guid_eq(api, &CODECAPI_AVLowLatencyMode_g);
}
static HRESULT WINAPI EncCodecApi_QI(void *pApi, REFIID riid, void **ppv) {
    return EncMft_QueryInterface((IrisMft *)enc_from_codecapi(pApi), riid, ppv);
}
static ULONG WINAPI EncCodecApi_AddRef(void *pApi) {
    return EncMft_AddRef((IrisMft *)enc_from_codecapi(pApi));
}
static ULONG WINAPI EncCodecApi_Release(void *pApi) {
    return EncMft_Release((IrisMft *)enc_from_codecapi(pApi));
}
static HRESULT WINAPI EncCodecApi_IsSupported(void *pApi, const GUID *api) {
    (void)pApi;
    if (!api) return E_POINTER;
    return enc_codecapi_known(api) ? S_OK : E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_IsModifiable(void *pApi, const GUID *api) {
    (void)pApi;
    if (!api) return E_POINTER;
    return enc_codecapi_known(api) ? S_OK : E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_GetParameterRange(void *pApi, const GUID *api,
                                                    IRIS_VARIANT *vmin, IRIS_VARIANT *vmax, IRIS_VARIANT *vstep) {
    (void)pApi;
    if (!api || !vmin || !vmax || !vstep) return E_POINTER;
    if (guid_eq(api, &CODECAPI_AVEncCommonMeanBitRate_g)) {
        var_set_ui4(vmin, 100000U); var_set_ui4(vmax, 100000000U); var_set_ui4(vstep, 1000U);
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncCommonQuality_g)) {
        var_set_ui4(vmin, 0U); var_set_ui4(vmax, 100U); var_set_ui4(vstep, 1U);
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncMPVGOPSize_g)) {
        var_set_ui4(vmin, 1U); var_set_ui4(vmax, 600U); var_set_ui4(vstep, 1U);
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncMPVDefaultBPictureCount_g)) {
        var_set_ui4(vmin, 0U); var_set_ui4(vmax, 0U); var_set_ui4(vstep, 1U);
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncCommonRateControlMode_g)) {
        var_set_ui4(vmin, 0U); var_set_ui4(vmax, 3U); var_set_ui4(vstep, 1U);
        return S_OK;
    }
    return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_GetParameterValues(void *pApi, const GUID *api, IRIS_VARIANT **vals, ULONG *cnt) {
    (void)pApi; (void)api;
    if (vals) *vals = NULL;
    if (cnt) *cnt = 0U;
    return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_GetDefaultValue(void *pApi, const GUID *api, IRIS_VARIANT *val) {
    (void)pApi;
    if (!api || !val) return E_POINTER;
    if (guid_eq(api, &CODECAPI_AVEncCommonRateControlMode_g))   { var_set_ui4(val, 2U /* UnconstrainedVBR */); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncCommonMeanBitRate_g))       { var_set_ui4(val, 8000000U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncCommonQuality_g))           { var_set_ui4(val, 70U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncMPVGOPSize_g))              { var_set_ui4(val, 60U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncMPVDefaultBPictureCount_g)) { var_set_ui4(val, 0U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncVideoForceKeyFrame_g))      { var_set_ui4(val, 0U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVLowLatencyMode_g))             { var_set_bool(val, 1); return S_OK; }
    return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_GetValue(void *pApi, const GUID *api, IRIS_VARIANT *val) {
    IrisEncMft *s = enc_from_codecapi(pApi);
    if (!api || !val) return E_POINTER;
    if (guid_eq(api, &CODECAPI_AVEncCommonRateControlMode_g))   { var_set_ui4(val, s->rc_mode_mf); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncCommonMeanBitRate_g))       { var_set_ui4(val, s->bitrate_bps ? s->bitrate_bps : 8000000U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncCommonQuality_g))           { var_set_ui4(val, s->quality); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncMPVGOPSize_g))              { var_set_ui4(val, s->gop_p_frames ? (s->gop_p_frames + 1U) : (s->fps ? s->fps * 2U : 60U)); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncMPVDefaultBPictureCount_g)) { var_set_ui4(val, 0U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVEncVideoForceKeyFrame_g))      { var_set_ui4(val, s->force_keyframe ? 1U : 0U); return S_OK; }
    if (guid_eq(api, &CODECAPI_AVLowLatencyMode_g))             { var_set_bool(val, s->low_latency); return S_OK; }
    return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_SetValue(void *pApi, const GUID *api, IRIS_VARIANT *val) {
    IrisEncMft *s = enc_from_codecapi(pApi);
    if (!api || !val) return E_POINTER;
    uint32_t u = 0;
    if (guid_eq(api, &CODECAPI_AVEncCommonRateControlMode_g)) {
        if (!var_get_u32(val, &u) || u > 6U) return E_INVALIDARG;
        s->rc_mode_mf   = u;
        if (u == 0U /* CBR */)          s->bitrate_mode = IRIS_ENC_RC_CBR;
        else if (u == 3U /* Quality */) s->bitrate_mode = IRIS_ENC_RC_CQ;
        else                            s->bitrate_mode = IRIS_ENC_RC_VBR;
        if (s->configured) s->configured = 0;
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncCommonMeanBitRate_g)) {
        if (!var_get_u32(val, &u) || u == 0U) return E_INVALIDARG;
        if (u < 100000U) u = 100000U;
        if (u > 100000000U) u = 100000000U;
        s->bitrate_bps = u;
        if (s->configured) s->configured = 0;
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncCommonQuality_g)) {
        if (!var_get_u32(val, &u)) return E_INVALIDARG;
        s->quality = (u > 100U) ? 100U : u;
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncMPVGOPSize_g)) {
        if (!var_get_u32(val, &u) || u == 0U) return E_INVALIDARG;
        if (u > 600U) u = 600U;
        s->gop_p_frames = (u > 1U) ? (u - 1U) : 0U;
        if (s->configured) s->configured = 0;
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncMPVDefaultBPictureCount_g)) {
        if (!var_get_u32(val, &u)) return E_INVALIDARG;
        /* Iris low-latency IPPP pipeline uses 0 B-frames; accept cleanly */
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVEncVideoForceKeyFrame_g)) {
        if (!var_get_u32(val, &u)) return E_INVALIDARG;
        if (u != 0U) s->force_keyframe = 1;
        return S_OK;
    }
    if (guid_eq(api, &CODECAPI_AVLowLatencyMode_g)) {
        if (!var_get_u32(val, &u)) return E_INVALIDARG;
        s->low_latency = (u != 0U) ? 1 : 0;
        return S_OK;
    }
    return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_RegEvent(void *pApi, const GUID *api, intptr_t userData) {
    (void)pApi; (void)api; (void)userData; return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_UnregEvent(void *pApi, const GUID *api) {
    (void)pApi; (void)api; return E_NOTIMPL;
}
static HRESULT WINAPI EncCodecApi_SetAllDefaults(void *pApi) {
    IrisEncMft *s = enc_from_codecapi(pApi);
    s->bitrate_bps    = 8000000U;
    s->bitrate_mode   = IRIS_ENC_RC_VBR;
    s->rc_mode_mf     = 2U;
    s->quality        = 70U;
    s->gop_p_frames   = 0U;
    s->low_latency    = 1;
    s->force_keyframe = 0;
    if (s->configured) s->configured = 0;
    return S_OK;
}
static HRESULT WINAPI EncCodecApi_SetValueWithNotify(void *pApi, const GUID *api, IRIS_VARIANT *val,
                                                     GUID **changed, ULONG *cnt) {
    if (changed) *changed = NULL;
    if (cnt) *cnt = 0U;
    return EncCodecApi_SetValue(pApi, api, val);
}
static HRESULT WINAPI EncCodecApi_SetAllDefaultsWithNotify(void *pApi, GUID **changed, ULONG *cnt) {
    if (changed) *changed = NULL;
    if (cnt) *cnt = 0U;
    return EncCodecApi_SetAllDefaults(pApi);
}
static HRESULT WINAPI EncCodecApi_GetAllSettings(void *pApi, void *stm) { (void)pApi; (void)stm; return E_NOTIMPL; }
static HRESULT WINAPI EncCodecApi_SetAllSettings(void *pApi, void *stm) { (void)pApi; (void)stm; return E_NOTIMPL; }
static HRESULT WINAPI EncCodecApi_SetAllSettingsWithNotify(void *pApi, void *stm, GUID **c, ULONG *n) {
    (void)pApi; (void)stm; if (c) *c = NULL; if (n) *n = 0U; return E_NOTIMPL;
}

static const ICodecAPIVtbl g_IrisEncCodecApiVtbl = {
    EncCodecApi_QI, EncCodecApi_AddRef, EncCodecApi_Release,
    EncCodecApi_IsSupported, EncCodecApi_IsModifiable,
    EncCodecApi_GetParameterRange, EncCodecApi_GetParameterValues,
    EncCodecApi_GetDefaultValue, EncCodecApi_GetValue, EncCodecApi_SetValue,
    EncCodecApi_RegEvent, EncCodecApi_UnregEvent,
    EncCodecApi_SetAllDefaults, EncCodecApi_SetValueWithNotify,
    EncCodecApi_SetAllDefaultsWithNotify, EncCodecApi_GetAllSettings,
    EncCodecApi_SetAllSettings, EncCodecApi_SetAllSettingsWithNotify
};
static HRESULT WINAPI EncMft_GetInputStreamInfo(IrisMft *raw, DWORD id, MFT_INPUT_STREAM_INFO *info) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!info) return E_POINTER;
    memset(info, 0, sizeof(*info));
    info->dwFlags     = 0x1U /* MFT_INPUT_STREAM_WHOLE_SAMPLES */;
    uint32_t w        = s->width ? s->width : 1280U;
    uint32_t h        = s->height ? s->height : 720U;
    uint32_t row_b    = s->in_is_p010 ? (w * 2U) : w;
    info->cbSize      = row_b * h * 3U / 2U;
    info->cbAlignment = s->in_is_p010 ? 256U : 128U;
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
    DWORD max_types = (s->out_type_set && s->codec == IRIS_CODEC_H264) ? 3U : 4U;
    if (idx >= max_types) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    static const GUID *kInSubs[4] = {
        &MFVideoFormat_NV12_g, &MFVideoFormat_IYUV_g, &MFVideoFormat_I420_g, &MFVideoFormat_P010_g
    };
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, kInSubs[idx]);
    mt->lpVtbl->SetUINT32(mt, &MF_MT_INTERLACE_MODE_g, 2U /* MFVideoInterlace_Progressive */);
    if (s->width && s->height) {
        mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_SIZE_g, ((uint64_t)s->width << 32) | (uint64_t)s->height);
        uint32_t def_s = (idx == 3U)
                         ? ((s->in_is_p010 && s->in_stride) ? s->in_stride : (s->width * 2U))
                         : ((!s->in_is_p010 && s->in_stride) ? s->in_stride : s->width);
        mt->lpVtbl->SetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, def_s);
    }
    if (s->fps) {
        mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_RATE_g, ((uint64_t)s->fps << 32) | 1ULL);
    }
    *pp = mt;
    return S_OK;
#endif
}
static HRESULT WINAPI EncMft_GetOutputAvailableType(IrisMft *raw, DWORD id, DWORD idx, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!pp) return E_POINTER;
    int hevc_only = (s->in_type_set && s->in_is_p010);
    if (idx >= (hevc_only ? 1U : 2U)) return MF_E_NO_MORE_TYPES;
#ifdef WIN_IRIS_MFT_HOST_TEST
    *pp = NULL; return S_OK;
#else
    PFN_MFCreateMediaType pCreate = dyn_MFCreateMediaType();
    if (!pCreate) return E_FAIL;
    IMFMediaType *mt = NULL;
    HRESULT hr = pCreate((void **)&mt);
    if (hr < 0 || !mt) return hr;
    mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    const GUID *sub = (hevc_only || idx == 1U) ? &MFVideoFormat_HEVC_g : &MFVideoFormat_H264_g;
    mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE_g, sub);
    mt->lpVtbl->SetUINT32(mt, &MF_MT_INTERLACE_MODE_g, 2U /* MFVideoInterlace_Progressive */);
    if (s->width && s->height) {
        mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_SIZE_g, ((uint64_t)s->width << 32) | (uint64_t)s->height);
    }
    if (s->fps) {
        mt->lpVtbl->SetUINT64(mt, &MF_MT_FRAME_RATE_g, ((uint64_t)s->fps << 32) | 1ULL);
    }
    if (s->bitrate_bps) {
        mt->lpVtbl->SetUINT32(mt, &MF_MT_AVG_BITRATE_g, s->bitrate_bps);
    }
    *pp = mt;
    return S_OK;
#endif
}
static HRESULT WINAPI EncMft_SetOutputType(IrisMft *raw, DWORD id, IMFMediaType *mt, DWORD flags) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) { s->out_type_set = 0; iris_enc_mft_release_staging(s); iris_enc_mft_close_session(s); return S_OK; }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    uint32_t codec = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0 || !enc_subtype_to_codec(&sub, &codec))
        return MF_E_INVALIDMEDIATYPE;
    if (s->in_type_set && s->in_is_p010 && codec != IRIS_CODEC_HEVC)
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = s->width ? s->width : 1280U, h = s->height ? s->height : 720U;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (!iris_dim_valid(w, h) || (w & 1U) || (h & 1U)) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U /* MFT_SET_TYPE_TEST_ONLY */) return S_OK;
    iris_enc_mft_release_staging(s);
    iris_enc_mft_close_session(s);
    s->codec  = codec;
    s->width  = w;
    s->height = h;
    s->aligned_stride   = s->in_is_p010 ? ((w * 2U + 255U) & ~255U) : ((w + 127U) & ~127U);
    s->aligned_scanline = (h + 31U) & ~31U;
    s->profile = IRIS_ENC_DEFAULT_PARAM;
    s->level   = IRIS_ENC_DEFAULT_PARAM;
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
    if (s->in_is_p010 && codec == IRIS_CODEC_HEVC)
        s->profile = 2U; /* QcomIrisHevcProfileMain10 */
    uint32_t lvl = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_MPEG2_LEVEL_g, &lvl) >= 0)
        s->level = enc_map_mf_level(codec, lvl);
    s->out_type_set = 1;
    return S_OK;
}
static HRESULT WINAPI EncMft_SetInputType(IrisMft *raw, DWORD id, IMFMediaType *mt, DWORD flags) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!mt) {
        s->in_type_set = 0;
        s->in_is_p010 = 0;
        s->in_is_planar420 = 0;
        iris_enc_mft_release_staging(s);
        iris_enc_mft_close_session(s);
        return S_OK;
    }
    GUID maj, sub;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_MAJOR_TYPE_g, &maj) < 0 || !guid_eq(&maj, &MFMediaType_Video_g))
        return MF_E_INVALIDMEDIATYPE;
    int is_planar = 0;
    int is_p010 = 0;
    int sub_idx = 0;
    if (mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE_g, &sub) < 0)
        return MF_E_INVALIDMEDIATYPE;
    if (guid_eq(&sub, &MFVideoFormat_NV12_g))      { is_planar = 0; is_p010 = 0; sub_idx = 0; }
    else if (guid_eq(&sub, &MFVideoFormat_IYUV_g)) { is_planar = 1; is_p010 = 0; sub_idx = 1; }
    else if (guid_eq(&sub, &MFVideoFormat_I420_g)) { is_planar = 1; is_p010 = 0; sub_idx = 2; }
    else if (guid_eq(&sub, &MFVideoFormat_P010_g)) { is_planar = 0; is_p010 = 1; sub_idx = 3; }
    else return MF_E_INVALIDMEDIATYPE;
    if (is_p010 && s->out_type_set && s->codec != IRIS_CODEC_HEVC)
        return MF_E_INVALIDMEDIATYPE;
    uint64_t fsz = 0;
    uint32_t w = s->width ? s->width : 1280U, h = s->height ? s->height : 720U;
    if (mt->lpVtbl->GetUINT64 && mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE_g, &fsz) >= 0 && fsz != 0ULL) {
        w = (uint32_t)(fsz >> 32);
        h = (uint32_t)(fsz & 0xFFFFFFFFU);
    }
    if (!iris_dim_valid(w, h) || (w & 1U) || (h & 1U)) return MF_E_INVALIDMEDIATYPE;
    if (flags & 1U) return S_OK;
    if (s->in_is_p010 != is_p010 || s->width != w || s->height != h) {
        iris_enc_mft_release_staging(s);
        iris_enc_mft_close_session(s);
    }
    int prev_p010 = s->in_is_p010;
    s->width  = w;
    s->height = h;
    uint32_t min_stride = is_p010 ? (w * 2U) : w;
    uint32_t stride = 0;
    if (mt->lpVtbl->GetUINT32 && mt->lpVtbl->GetUINT32(mt, &MF_MT_DEFAULT_STRIDE_g, &stride) >= 0 && stride >= min_stride)
        s->in_stride = stride;
    else
        s->in_stride = min_stride;
    s->in_is_planar420  = is_planar;
    s->in_is_p010       = is_p010;
    s->in_subtype_idx   = sub_idx;
    s->aligned_stride   = is_p010 ? ((w * 2U + 255U) & ~255U) : ((w + 127U) & ~127U);
    s->aligned_scanline = (h + 31U) & ~31U;
    if (is_p010) {
        s->profile = 2U; /* QcomIrisHevcProfileMain10 */
    } else if (prev_p010 && s->codec == IRIS_CODEC_HEVC && s->profile == 2U) {
        s->profile = IRIS_ENC_DEFAULT_PARAM;
    }
    s->in_type_set      = 1;
    return S_OK;
}
static HRESULT WINAPI EncMft_GetInputCurrentType(IrisMft *raw, DWORD id, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!s->in_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return EncMft_GetInputAvailableType(raw, id, (DWORD)s->in_subtype_idx, pp);
}
static HRESULT WINAPI EncMft_GetOutputCurrentType(IrisMft *raw, DWORD id, IMFMediaType **pp) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (!s->out_type_set) return MF_E_TRANSFORM_TYPE_NOT_SET;
    DWORD out_idx = (s->in_type_set && s->in_is_p010) ? 0U : (s->codec == IRIS_CODEC_HEVC ? 1U : 0U);
    return EncMft_GetOutputAvailableType(raw, id, out_idx, pp);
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
static int enc_ensure_io_buf(IrisEncMft *s, size_t payload_len) {
    uint32_t w = s->width ? s->width : 1280U;
    uint32_t h = s->height ? s->height : 720U;
    size_t req_sz = sizeof(IRIS_ENC_SUBMIT_REQ) + payload_len;
    size_t out_est = sizeof(IRIS_ENC_SUBMIT_RESP) + (size_t)(s->bs_buf_size ? s->bs_buf_size : (w * h * 2U));
    size_t need = (req_sz > out_est) ? req_sz : out_est;
    if (need > s->io_cap) {
        mft_free(s->io_buf);
        s->io_buf = (uint8_t *)mft_alloc(need);
        s->io_cap = s->io_buf ? need : 0U;
    }
    return s->io_buf != NULL;
}

static void enc_convert_planar420_to_nv12(uint8_t *dst_pix, const uint8_t *src, uint32_t w, uint32_t h, uint32_t src_stride) {
    uint32_t uv_stride = src_stride / 2U;
    uint32_t half_w = w / 2U, half_h = h / 2U;
    const uint8_t *y_src = src;
    const uint8_t *u_src = src + (size_t)src_stride * (size_t)h;
    const uint8_t *v_src = u_src + (size_t)uv_stride * (size_t)half_h;
    for (uint32_t r = 0; r < h; r++) {
        memcpy(dst_pix + (size_t)r * (size_t)w, y_src + (size_t)r * (size_t)src_stride, w);
    }
    uint8_t *uv_dst = dst_pix + (size_t)w * (size_t)h;
    for (uint32_t r = 0; r < half_h; r++) {
        const uint8_t *ur = u_src + (size_t)r * (size_t)uv_stride;
        const uint8_t *vr = v_src + (size_t)r * (size_t)uv_stride;
        uint8_t *dr = uv_dst + (size_t)r * (size_t)w;
        for (uint32_t c = 0; c < half_w; c++) {
            dr[2U * c]      = ur[c];
            dr[2U * c + 1U] = vr[c];
        }
    }
}

/* Read NV12/P010/IYUV frame from IMFSample into s->io_buf + sizeof(IRIS_ENC_SUBMIT_REQ).
 * Returns S_OK with *out_in_bytes > 0 (or S_OK with *out_in_bytes == 0 for empty input). */
static HRESULT enc_read_yuv_from_sample(IrisEncMft *s, IMFSample *sample,
                                        uint32_t *out_in_stride, uint32_t *out_in_scanline, uint32_t *out_in_bytes) {
    *out_in_stride = 0U;
    *out_in_scanline = 0U;
    *out_in_bytes = 0U;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr = mf_sample_get_buffer(sample, &buf);
    if (hr < 0 || !buf) return hr < 0 ? hr : E_FAIL;

    uint32_t w = s->width, h = s->height;
    uint32_t min_stride = s->in_is_p010 ? (w * 2U) : w;
    size_t packed_len = (size_t)min_stride * (size_t)h * 3U / 2U;

    /* Path 1: IMFDXGIBuffer -> ID3D11Texture2D staging readback (NV12 / P010) */
    if (!s->in_is_planar420 && buf->lpVtbl->QueryInterface) {
        QcomMfDxgiBuffer *dxgi_buf = NULL;
        if (buf->lpVtbl->QueryInterface(buf, &IID_IMFDXGIBuffer_g, (void **)&dxgi_buf) >= 0 && dxgi_buf) {
            QcomD3d11Texture2D *tex = NULL;
            UINT32 subres = 0U;
            hr = dxgi_buf->lpVtbl->GetResource(dxgi_buf, &IID_ID3D11Texture2D_g, (void **)&tex);
            if (hr >= 0 && tex) {
                if (dxgi_buf->lpVtbl->GetSubresourceIndex)
                    (void)dxgi_buf->lpVtbl->GetSubresourceIndex(dxgi_buf, &subres);
                QCOM_D3D11_TEXTURE2D_DESC desc;
                memset(&desc, 0, sizeof(desc));
                if (tex->lpVtbl->GetDesc) tex->lpVtbl->GetDesc(tex, &desc);
                QcomD3d11Device *dev = NULL;
                if (tex->lpVtbl->GetDevice) tex->lpVtbl->GetDevice(tex, &dev);
                QcomD3d11DeviceContext *ctx = NULL;
                if (dev && dev->lpVtbl->GetImmediateContext) dev->lpVtbl->GetImmediateContext(dev, &ctx);

                hr = E_FAIL;
                if (desc.Format != DXGI_FORMAT_UNKNOWN &&
                    ((s->in_is_p010 && desc.Format != DXGI_FORMAT_P010) ||
                     (!s->in_is_p010 && desc.Format != DXGI_FORMAT_NV12))) {
                    hr = MF_E_INVALIDMEDIATYPE;
                } else if (dev && ctx && enc_ensure_io_buf(s, packed_len)) {
                    uint32_t tex_w = desc.Width ? desc.Width : w;
                    uint32_t tex_h = desc.Height ? desc.Height : h;
                    uint32_t copy_h = (h <= tex_h) ? h : tex_h;
                    uint32_t copy_row = ((w <= tex_w) ? w : tex_w) * (s->in_is_p010 ? 2U : 1U);

                    int direct_map = (desc.Usage == QCOM_D3D11_USAGE_STAGING &&
                                      (desc.CPUAccessFlags & QCOM_D3D11_CPU_ACCESS_READ) != 0U);
                    QcomD3d11Texture2D *map_tex = direct_map ? tex : NULL;
                    UINT32 map_sub = direct_map ? subres : 0U;
                    if (!direct_map && dev->lpVtbl->CreateTexture2D && ctx->lpVtbl->CopySubresourceRegion) {
                        uint32_t want_fmt = desc.Format ? desc.Format : (s->in_is_p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
                        if (!s->staging_tex || s->staging_dev != dev ||
                            s->staging_w != tex_w || s->staging_h != tex_h || s->staging_fmt != want_fmt) {
                            iris_enc_mft_release_staging(s);
                            QCOM_D3D11_TEXTURE2D_DESC sdesc = desc;
                            sdesc.Width              = tex_w;
                            sdesc.Height             = tex_h;
                            sdesc.MipLevels          = 1U;
                            sdesc.ArraySize          = 1U;
                            sdesc.Format             = want_fmt;
                            sdesc.SampleDesc_Count   = 1U;
                            sdesc.SampleDesc_Quality = 0U;
                            sdesc.Usage              = QCOM_D3D11_USAGE_STAGING;
                            sdesc.BindFlags          = 0U;
                            sdesc.CPUAccessFlags     = QCOM_D3D11_CPU_ACCESS_READ;
                            sdesc.MiscFlags          = 0U;
                            if (dev->lpVtbl->CreateTexture2D(dev, &sdesc, NULL, &s->staging_tex) >= 0 && s->staging_tex) {
                                s->staging_dev = dev;
                                s->staging_w   = tex_w;
                                s->staging_h   = tex_h;
                                s->staging_fmt = want_fmt;
                            } else {
                                s->staging_tex = NULL;
                            }
                        }
                        if (s->staging_tex) {
                            ctx->lpVtbl->CopySubresourceRegion(ctx, s->staging_tex, 0U, 0U, 0U, 0U, tex, subres, NULL);
                            map_tex = s->staging_tex;
                        }
                    }

                    if (map_tex && ctx->lpVtbl->Map && ctx->lpVtbl->Unmap) {
                        QCOM_D3D11_MAPPED_SUBRESOURCE mapped;
                        memset(&mapped, 0, sizeof(mapped));
                        hr = ctx->lpVtbl->Map(ctx, map_tex, map_sub, QCOM_D3D11_MAP_READ, 0U, &mapped);
                        if (hr >= 0 && mapped.pData && mapped.RowPitch > 0U) {
                            uint8_t *dst_pix = s->io_buf + sizeof(IRIS_ENC_SUBMIT_REQ);
                            uint32_t row_n = (copy_row <= mapped.RowPitch) ? copy_row : mapped.RowPitch;
                            if (row_n < min_stride || copy_h < h) memset(dst_pix, 0, packed_len);
                            const uint8_t *src_y = (const uint8_t *)mapped.pData;
                            for (uint32_t r = 0; r < copy_h; r++) {
                                memcpy(dst_pix + (size_t)r * (size_t)min_stride,
                                       src_y + (size_t)r * (size_t)mapped.RowPitch, row_n);
                            }
                            const uint8_t *src_uv = src_y + (size_t)mapped.RowPitch * (size_t)tex_h;
                            uint8_t *dst_uv = dst_pix + (size_t)min_stride * (size_t)h;
                            uint32_t uv_rows = copy_h / 2U;
                            for (uint32_t r = 0; r < uv_rows; r++) {
                                memcpy(dst_uv + (size_t)r * (size_t)min_stride,
                                       src_uv + (size_t)r * (size_t)mapped.RowPitch, row_n);
                            }
                            ctx->lpVtbl->Unmap(ctx, map_tex, map_sub);
                            *out_in_stride   = min_stride;
                            *out_in_scanline = h;
                            *out_in_bytes    = (uint32_t)packed_len;
                            hr = S_OK;
                        } else if (hr >= 0) {
                            ctx->lpVtbl->Unmap(ctx, map_tex, map_sub);
                            hr = E_FAIL;
                        }
                    }
                } else if (!s->io_buf) {
                    hr = E_OUTOFMEMORY;
                }
                if (ctx) ctx->lpVtbl->Release(ctx);
                if (dev) dev->lpVtbl->Release(dev);
                tex->lpVtbl->Release(tex);
                dxgi_buf->lpVtbl->Release(dxgi_buf);
                buf->lpVtbl->Release(buf);
                return hr;
            }
            dxgi_buf->lpVtbl->Release(dxgi_buf);
        }
    }

    /* Path 2: IMF2DBuffer -> Lock2D / Unlock2D */
    if (buf->lpVtbl->QueryInterface) {
        QcomMf2dBuffer *buf2d = NULL;
        if (buf->lpVtbl->QueryInterface(buf, &IID_IMF2DBuffer_g, (void **)&buf2d) >= 0 && buf2d) {
            BYTE *src_y = NULL;
            int32_t pitch = 0;
            hr = buf2d->lpVtbl->Lock2D(buf2d, &src_y, &pitch);
            if (hr >= 0 && src_y && pitch > 0 && (uint32_t)pitch >= min_stride) {
                if (!enc_ensure_io_buf(s, packed_len)) {
                    buf2d->lpVtbl->Unlock2D(buf2d);
                    buf2d->lpVtbl->Release(buf2d);
                    buf->lpVtbl->Release(buf);
                    return E_OUTOFMEMORY;
                }
                uint8_t *dst_pix = s->io_buf + sizeof(IRIS_ENC_SUBMIT_REQ);
                uint32_t src_stride = (uint32_t)pitch;
                if (s->in_is_planar420) {
                    enc_convert_planar420_to_nv12(dst_pix, src_y, w, h, src_stride);
                } else {
                    for (uint32_t r = 0; r < h; r++) {
                        memcpy(dst_pix + (size_t)r * (size_t)min_stride,
                               src_y + (size_t)r * (size_t)src_stride, min_stride);
                    }
                    const uint8_t *src_uv = src_y + (size_t)src_stride * (size_t)h;
                    uint8_t *dst_uv = dst_pix + (size_t)min_stride * (size_t)h;
                    uint32_t uv_rows = h / 2U;
                    for (uint32_t r = 0; r < uv_rows; r++) {
                        memcpy(dst_uv + (size_t)r * (size_t)min_stride,
                               src_uv + (size_t)r * (size_t)src_stride, min_stride);
                    }
                }
                buf2d->lpVtbl->Unlock2D(buf2d);
                buf2d->lpVtbl->Release(buf2d);
                buf->lpVtbl->Release(buf);
                *out_in_stride   = min_stride;
                *out_in_scanline = h;
                *out_in_bytes    = (uint32_t)packed_len;
                return S_OK;
            }
            if (hr >= 0) buf2d->lpVtbl->Unlock2D(buf2d);
            buf2d->lpVtbl->Release(buf2d);
        }
    }

    /* Path 3: Linear IMFMediaBuffer::Lock fallback */
    BYTE *src = NULL; DWORD max_l = 0, cur_l = 0;
    hr = buf->lpVtbl->Lock(buf, &src, &max_l, &cur_l);
    if (hr < 0 || !src || cur_l == 0U) {
        buf->lpVtbl->Release(buf);
        return hr < 0 ? hr : S_OK;
    }

    uint32_t src_stride = (s->in_stride >= min_stride) ? s->in_stride : min_stride;
    size_t payload_len = (size_t)cur_l;
    if (s->in_is_planar420) {
        uint32_t uv_stride = src_stride / 2U;
        size_t min_planar = (size_t)src_stride * (size_t)h + (size_t)uv_stride * (size_t)h;
        if ((size_t)cur_l < min_planar) {
            buf->lpVtbl->Unlock(buf);
            buf->lpVtbl->Release(buf);
            return E_INVALIDARG;
        }
        payload_len = (size_t)w * (size_t)h * 3U / 2U;
    } else {
        size_t min_semi = (size_t)src_stride * (size_t)h + (size_t)src_stride * (size_t)(h / 2U);
        if ((size_t)cur_l < min_semi) {
            buf->lpVtbl->Unlock(buf);
            buf->lpVtbl->Release(buf);
            return E_INVALIDARG;
        }
    }

    if (!enc_ensure_io_buf(s, payload_len)) {
        buf->lpVtbl->Unlock(buf);
        buf->lpVtbl->Release(buf);
        return E_OUTOFMEMORY;
    }

    uint8_t *dst_pix = s->io_buf + sizeof(IRIS_ENC_SUBMIT_REQ);
    if (s->in_is_planar420) {
        enc_convert_planar420_to_nv12(dst_pix, src, w, h, src_stride);
        *out_in_stride   = w;
        *out_in_scanline = h;
        *out_in_bytes    = (uint32_t)payload_len;
    } else {
        memcpy(dst_pix, src, cur_l);
        *out_in_stride   = src_stride;
        *out_in_scanline = h;
        *out_in_bytes    = cur_l;
    }
    buf->lpVtbl->Unlock(buf);
    buf->lpVtbl->Release(buf);
    return S_OK;
}

static HRESULT WINAPI EncMft_ProcessMessage(IrisMft *raw, DWORD msg, uintptr_t param) {
    IrisEncMft *s = (IrisEncMft *)raw;
    if (msg == QCOM_MFT_MESSAGE_SET_D3D_MANAGER) {
        iris_enc_mft_release_staging(s);
        return mft_set_d3d_manager(&s->dxgi_mgr, param);
    }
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

    LONGLONG ts = 0;
    (void)sample->lpVtbl->GetSampleTime(sample, &ts);

    uint32_t in_stride = 0U, in_scanline = 0U, in_bytes = 0U;
    HRESULT hr = enc_read_yuv_from_sample(s, sample, &in_stride, &in_scanline, &in_bytes);
    if (hr < 0) return hr;
    if (in_bytes == 0U) return S_OK;

    IRIS_ENC_SUBMIT_REQ *req = (IRIS_ENC_SUBMIT_REQ *)s->io_buf;
    req->session_handle = s->session_handle;
    req->flags          = s->force_keyframe ? IRIS_ENC_FLAG_FORCE_KEYFRAME : 0U;
    s->force_keyframe   = 0;
    req->timestamp_us   = (ts > 0) ? ((uint64_t)ts / 10ULL) : 0ULL;
    req->in_stride      = in_stride;
    req->in_scanline    = in_scanline;
    req->in_bytes       = in_bytes;
    req->reserved       = 0U;

    size_t req_sz = sizeof(IRIS_ENC_SUBMIT_REQ) + (size_t)in_bytes;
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
    EncMft_GetAttributes, Mft_GetInputStreamAttributes, Mft_GetOutputStreamAttributes,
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
    m->lpVtbl         = &g_IrisEncMftVtbl;
    m->codec_api_vtbl = &g_IrisEncCodecApiVtbl;
    m->ref_cnt        = 1;
    m->h_dev          = INVALID_HANDLE_VALUE;
    m->codec          = IRIS_CODEC_H264;
    m->fps            = 30U;
    m->bitrate_bps    = 8000000U;
    m->bitrate_mode   = IRIS_ENC_RC_VBR;
    m->rc_mode_mf     = 2U; /* eAVEncCommonRateControlMode_UnconstrainedVBR */
    m->quality        = 70U;
    m->low_latency    = 1;
    m->profile        = IRIS_ENC_DEFAULT_PARAM;
    m->level          = IRIS_ENC_DEFAULT_PARAM;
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
        pCreate((HANDLE)(intptr_t)(int32_t)0x80000000U /* HKEY_CLASSES_ROOT */,
                sub, 0, NULL, 0, 0x20006U, NULL, &hKey, NULL) == 0 && hKey) {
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

    MFT_REGISTER_TYPE_INFO dec_in[] = {
        { MFMediaType_Video_g, MFVideoFormat_H264_g },
        { MFMediaType_Video_g, MFVideoFormat_HEVC_g },
        { MFMediaType_Video_g, MFVideoFormat_VP90_g },
#ifndef QCOM_IRIS_NO_AV1
        { MFMediaType_Video_g, MFVideoFormat_AV1_g  },
#endif
    };
    MFT_REGISTER_TYPE_INFO dec_out[2] = {
        { MFMediaType_Video_g, MFVideoFormat_NV12_g },
        { MFMediaType_Video_g, MFVideoFormat_P010_g },
    };
    MFT_REGISTER_TYPE_INFO enc_in[4] = {
        { MFMediaType_Video_g, MFVideoFormat_NV12_g },
        { MFMediaType_Video_g, MFVideoFormat_IYUV_g },
        { MFMediaType_Video_g, MFVideoFormat_I420_g },
        { MFMediaType_Video_g, MFVideoFormat_P010_g },
    };
    MFT_REGISTER_TYPE_INFO enc_out[2] = {
        { MFMediaType_Video_g, MFVideoFormat_H264_g },
        { MFMediaType_Video_g, MFVideoFormat_HEVC_g },
    };
#ifdef QCOM_IRIS_NO_AV1
    static WCHAR dec_name[] = L"Qualcomm SM7675 Iris v3 Hardware Video Decoder";
    static WCHAR enc_name[] = L"Qualcomm SM7675 Iris v3 Hardware Video Encoder";
#else
    static WCHAR dec_name[] = L"Qualcomm SM8550 Iris v3 Hardware Video Decoder";
    static WCHAR enc_name[] = L"Qualcomm SM8550 Iris v3 Hardware Video Encoder";
#endif
    if (!g_hMfPlat) g_hMfPlat = LoadLibraryW(L"mfplat.dll");
    if (!g_hMfPlat) return E_FAIL;
    PFN_MFStartup   pStart = (PFN_MFStartup)GetProcAddress(g_hMfPlat, "MFStartup");
    PFN_MFShutdown  pStop  = (PFN_MFShutdown)GetProcAddress(g_hMfPlat, "MFShutdown");
    PFN_MFTRegister pReg   = (PFN_MFTRegister)GetProcAddress(g_hMfPlat, "MFTRegister");
    if (!pReg) return E_FAIL;
    if (pStart) (void)pStart(0x00020070U, 0U);
    HRESULT hr1 = pReg(CLSID_QcomIrisH264Decoder, MFT_CATEGORY_VIDEO_DECODER_g, dec_name,
                       0x00000001U /* MFT_ENUM_FLAG_SYNCMFT */,
                       (UINT32)(sizeof(dec_in) / sizeof(dec_in[0])), dec_in, 2U, dec_out, NULL);
    HRESULT hr2 = pReg(CLSID_QcomIrisH264Encoder, MFT_CATEGORY_VIDEO_ENCODER_g, enc_name,
                       0x00000001U /* MFT_ENUM_FLAG_SYNCMFT */, 4U, enc_in, 2U, enc_out, NULL);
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
