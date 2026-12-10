#pragma once
/*
 * QcomIrisD3d11Va.h - D3D11VA / DXVA2 Hardware Video Decoder COM Bridge for SM8550 Iris v3
 * backed by \\.\QcomIris (QcomIris.sys).
 *
 * Exposes standard COM vtables for:
 *   - ID3D11VideoDevice  ({10EC4D5B-975A-4689-B9E4-D0AAC30FE333})
 *   - ID3D11VideoDecoder ({3C9C5B51-995D-48D1-9B8D-FA5CAEDED65C})
 *   - ID3D11VideoContext ({61F21C45-3C0E-4A74-9CEA-67100D9AD5E4})
 *
 * Supported DXVA2 / D3D11VA VLD profiles:
 *   - D3D11_DECODER_PROFILE_H264_VLD_NOFGT         (NV12)
 *   - D3D11_DECODER_PROFILE_H264_VLD_FGT           (NV12)
 *   - D3D11_DECODER_PROFILE_HEVC_VLD_MAIN          (NV12)
 *   - D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10        (P010 / NV12)
 *   - D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0       (NV12)
 *   - D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2 (P010 / NV12)
 *   - D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0       (NV12 / P010)
 *
 * Designed to be included after Win32/COM base types, guid_eq(), mft_alloc/free,
 * mft_dev_open/close/ioctl, and iris_normalize_bitstream() in WinQcomIrisMft.c.
 */

/* ---- Official D3D11VA / DXVA2 GUIDs (Microsoft d3d11.h / dxva2api.h) ---- */
static const GUID IID_ID3D11VideoDevice_g  = { 0x10EC4D5BU, 0x975AU, 0x4689U, {0xB9,0xE4,0xD0,0xAA,0xC3,0x0F,0xE3,0x33} };
static const GUID IID_ID3D11VideoDecoder_g = { 0x3C9C5B51U, 0x995DU, 0x48D1U, {0x9B,0x8D,0xFA,0x5C,0xAE,0xDE,0xD6,0x5C} };
static const GUID IID_ID3D11VideoContext_g = { 0x61F21C45U, 0x3C0EU, 0x4A74U, {0x9C,0xEA,0x67,0x10,0x0D,0x9A,0xD5,0xE4} };

static const GUID D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g         = { 0x1B81BE68U, 0xA0C7U, 0x11D3U, {0xB9,0x84,0x00,0xC0,0x4F,0x2E,0x73,0xC5} };
static const GUID D3D11_DECODER_PROFILE_H264_VLD_FGT_g           = { 0x1B81BE69U, 0xA0C7U, 0x11D3U, {0xB9,0x84,0x00,0xC0,0x4F,0x2E,0x73,0xC5} };
static const GUID D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g          = { 0x5B11D51BU, 0x2F4CU, 0x4452U, {0xBC,0xC3,0x09,0xF2,0xA1,0x16,0x0C,0xC0} };
static const GUID D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g        = { 0x107AF0E0U, 0xEF1AU, 0x4D19U, {0xAB,0xA8,0x67,0xA1,0x63,0x07,0x3D,0x13} };
static const GUID D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g       = { 0x463707F8U, 0xA1D0U, 0x4585U, {0x87,0x6D,0x83,0xAA,0x6D,0x60,0xB8,0x9E} };
static const GUID D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g = { 0xA4C749EFU, 0x6ECFU, 0x48AAU, {0x84,0x48,0x50,0xA7,0xA1,0x16,0x5F,0xF7} };
#ifndef QCOM_IRIS_NO_AV1
static const GUID D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g       = { 0xB8BE4CCBU, 0xCF53U, 0x46BAU, {0x8D,0x59,0xD6,0xB8,0xA6,0xDA,0x5D,0x2A} };
#endif

/* ConfigBitstreamEncryption / DXVA_NoEncrypt */
static const GUID DXVA_NoEncrypt_g = { 0x1B81BE64U, 0xA0C7U, 0x11D3U, {0xB9,0x84,0x00,0xC0,0x4F,0x2E,0x73,0xC5} };

/* DXGI_FORMAT values */
#ifndef DXGI_FORMAT_UNKNOWN
#define DXGI_FORMAT_UNKNOWN 0U
#define DXGI_FORMAT_NV12    103U
#define DXGI_FORMAT_P010    104U
#endif

/* D3D11_VIDEO_DECODER_BUFFER_TYPE (d3d11.h) */
typedef enum QCOM_D3D11_VIDEO_DECODER_BUFFER_TYPE {
    QCOM_D3D11_VDB_PICTURE_PARAMETERS          = 0,
    QCOM_D3D11_VDB_MACROBLOCK_CONTROL          = 1,
    QCOM_D3D11_VDB_RESIDUAL_DIFFERENCE         = 2,
    QCOM_D3D11_VDB_DEBLOCKING_CONTROL          = 3,
    QCOM_D3D11_VDB_INVERSE_QUANTIZATION_MATRIX = 4,
    QCOM_D3D11_VDB_SLICE_CONTROL               = 5,
    QCOM_D3D11_VDB_BITSTREAM                   = 6,
    QCOM_D3D11_VDB_MOTION_VECTOR               = 7,
    QCOM_D3D11_VDB_FILM_GRAIN                  = 8,
    QCOM_D3D11_VDB_MAX                         = 9
} QCOM_D3D11_VIDEO_DECODER_BUFFER_TYPE;

typedef struct QCOM_D3D11_VIDEO_DECODER_DESC {
    GUID     Guid;
    uint32_t SampleWidth;
    uint32_t SampleHeight;
    uint32_t OutputFormat; /* DXGI_FORMAT */
} QCOM_D3D11_VIDEO_DECODER_DESC;

typedef struct QCOM_D3D11_VIDEO_DECODER_CONFIG {
    GUID     guidConfigBitstreamEncryption;
    GUID     guidConfigMBcontrolEncryption;
    GUID     guidConfigResidDiffEncryption;
    uint32_t ConfigBitstreamRaw;
    uint32_t ConfigMBcontrolRasterOrder;
    uint32_t ConfigResidDiffHost;
    uint32_t ConfigSpatialResid8;
    uint32_t ConfigResid8Subtraction;
    uint32_t ConfigSpatialHost8or9Clipping;
    uint32_t ConfigSpatialResidInterleaved;
    uint32_t ConfigIntraResidUnsigned;
    uint32_t ConfigResidDiffAccelerator;
    uint32_t ConfigHostInverseScan;
    uint32_t ConfigSpecificIDCT;
    uint32_t Config4GroupedCoefs;
    uint16_t ConfigMinRenderTargetBuffCount;
    uint16_t ConfigDecoderSpecific;
} QCOM_D3D11_VIDEO_DECODER_CONFIG;

typedef struct QCOM_D3D11_VIDEO_DECODER_BUFFER_DESC {
    uint32_t BufferType; /* QCOM_D3D11_VIDEO_DECODER_BUFFER_TYPE */
    uint32_t BufferIndex;
    uint32_t DataOffset;
    uint32_t DataSize;
    uint32_t FirstMBaddress;
    uint32_t NumMBsInBuffer;
    uint32_t Width;
    uint32_t Height;
    uint32_t Stride;
    uint32_t ReservedBits;
    void    *pIV;
    uint32_t IVSize;
    BOOL     PartialEncryption;
    uint32_t EncryptedBlockInfo_NumEncryptedBytesAtBeginning;
    uint32_t EncryptedBlockInfo_NumBytesInSkipPattern;
    uint32_t EncryptedBlockInfo_NumBytesInEncryptPattern;
} QCOM_D3D11_VIDEO_DECODER_BUFFER_DESC;

/* Decoded frame target surface for D3D11VA output view */
typedef struct QcomIrisD3d11OutputView {
    volatile long ref_cnt;
    uint32_t format;       /* DXGI_FORMAT_NV12 / DXGI_FORMAT_P010 */
    uint32_t width;        /* aligned stride */
    uint32_t height;       /* aligned scanlines */
    uint32_t crop_width;
    uint32_t crop_height;
    uint32_t bit_depth;
    uint32_t picture_type;
    uint64_t timestamp_us;
    uint8_t *pixels;
    size_t   pixel_cap;
    uint32_t pixel_len;
    int      frame_ready;
} QcomIrisD3d11OutputView;

typedef struct QcomIrisD3d11VideoDeviceVtbl  QcomIrisD3d11VideoDeviceVtbl;
typedef struct QcomIrisD3d11VideoDecoderVtbl QcomIrisD3d11VideoDecoderVtbl;
typedef struct QcomIrisD3d11VideoContextVtbl QcomIrisD3d11VideoContextVtbl;

typedef struct QcomIrisD3d11VideoDevice {
    const QcomIrisD3d11VideoDeviceVtbl *lpVtbl;
    volatile long ref_cnt;
} QcomIrisD3d11VideoDevice;

typedef struct QcomIrisD3d11VideoDecoder {
    const QcomIrisD3d11VideoDecoderVtbl *lpVtbl;
    volatile long ref_cnt;
    QcomIrisD3d11VideoDevice       *device;
    QCOM_D3D11_VIDEO_DECODER_DESC   desc;
    QCOM_D3D11_VIDEO_DECODER_CONFIG config;
    uint32_t codec;
    HANDLE   h_dev;
    uint32_t session_handle;
    uint32_t out_stride;
    uint32_t out_height;
    uint32_t frames_decoded;
    /* Active frame staging buffers for GetDecoderBuffer / SubmitDecoderBuffers */
    QcomIrisD3d11OutputView *active_view;
    int      in_frame;
    uint8_t *bs_buf;
    size_t   bs_cap;
    uint32_t bs_size;
    uint8_t *pic_buf;
    size_t   pic_cap;
    uint8_t *slice_buf;
    size_t   slice_cap;
    uint8_t *io_buf;
    size_t   io_cap;
} QcomIrisD3d11VideoDecoder;

typedef struct QcomIrisD3d11VideoContext {
    const QcomIrisD3d11VideoContextVtbl *lpVtbl;
    volatile long ref_cnt;
    QcomIrisD3d11VideoDevice *device;
} QcomIrisD3d11VideoContext;

/* COM Vtables aligned with d3d11.h slot order */
struct QcomIrisD3d11VideoDeviceVtbl {
    HRESULT (WINAPI *QueryInterface)(QcomIrisD3d11VideoDevice *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(QcomIrisD3d11VideoDevice *);
    ULONG   (WINAPI *Release)(QcomIrisD3d11VideoDevice *);
    HRESULT (WINAPI *CreateVideoDecoder)(QcomIrisD3d11VideoDevice *, const QCOM_D3D11_VIDEO_DECODER_DESC *,
                                         const QCOM_D3D11_VIDEO_DECODER_CONFIG *, QcomIrisD3d11VideoDecoder **);
    HRESULT (WINAPI *CreateVideoProcessor)(QcomIrisD3d11VideoDevice *, void *, uint32_t, void **);
    HRESULT (WINAPI *CreateAuthenticatedChannel)(QcomIrisD3d11VideoDevice *, uint32_t, void **);
    HRESULT (WINAPI *CreateCryptoSession)(QcomIrisD3d11VideoDevice *, REFGUID, REFGUID, REFGUID, void **);
    HRESULT (WINAPI *CreateVideoDecoderOutputView)(QcomIrisD3d11VideoDevice *, void *, const void *, QcomIrisD3d11OutputView **);
    HRESULT (WINAPI *CreateVideoProcessorInputView)(QcomIrisD3d11VideoDevice *, void *, void *, const void *, void **);
    HRESULT (WINAPI *CreateVideoProcessorOutputView)(QcomIrisD3d11VideoDevice *, void *, void *, const void *, void **);
    HRESULT (WINAPI *CreateVideoProcessorEnumerator)(QcomIrisD3d11VideoDevice *, const void *, void **);
    UINT32  (WINAPI *GetVideoDecoderProfileCount)(QcomIrisD3d11VideoDevice *);
    HRESULT (WINAPI *GetVideoDecoderProfile)(QcomIrisD3d11VideoDevice *, UINT32, GUID *);
    HRESULT (WINAPI *CheckVideoDecoderFormat)(QcomIrisD3d11VideoDevice *, REFGUID, uint32_t, BOOL *);
    HRESULT (WINAPI *GetVideoDecoderConfigCount)(QcomIrisD3d11VideoDevice *, const QCOM_D3D11_VIDEO_DECODER_DESC *, UINT32 *);
    HRESULT (WINAPI *GetVideoDecoderConfig)(QcomIrisD3d11VideoDevice *, const QCOM_D3D11_VIDEO_DECODER_DESC *, UINT32,
                                            QCOM_D3D11_VIDEO_DECODER_CONFIG *);
    HRESULT (WINAPI *GetContentProtectionCaps)(QcomIrisD3d11VideoDevice *, REFGUID, REFGUID, void *);
    HRESULT (WINAPI *CheckCryptoKeyExchange)(QcomIrisD3d11VideoDevice *, REFGUID, REFGUID, UINT32, GUID *);
    HRESULT (WINAPI *SetPrivateData)(QcomIrisD3d11VideoDevice *, REFGUID, UINT32, const void *);
    HRESULT (WINAPI *SetPrivateDataInterface)(QcomIrisD3d11VideoDevice *, REFGUID, const void *);
};

struct QcomIrisD3d11VideoDecoderVtbl {
    HRESULT (WINAPI *QueryInterface)(QcomIrisD3d11VideoDecoder *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(QcomIrisD3d11VideoDecoder *);
    ULONG   (WINAPI *Release)(QcomIrisD3d11VideoDecoder *);
    void    (WINAPI *GetDevice)(QcomIrisD3d11VideoDecoder *, void **);
    HRESULT (WINAPI *GetPrivateData)(QcomIrisD3d11VideoDecoder *, REFGUID, UINT32 *, void *);
    HRESULT (WINAPI *SetPrivateData)(QcomIrisD3d11VideoDecoder *, REFGUID, UINT32, const void *);
    HRESULT (WINAPI *SetPrivateDataInterface)(QcomIrisD3d11VideoDecoder *, REFGUID, const void *);
    HRESULT (WINAPI *GetCreationParameters)(QcomIrisD3d11VideoDecoder *, QCOM_D3D11_VIDEO_DECODER_DESC *,
                                            QCOM_D3D11_VIDEO_DECODER_CONFIG *);
    HRESULT (WINAPI *GetDriverHandle)(QcomIrisD3d11VideoDecoder *, HANDLE *);
};

struct QcomIrisD3d11VideoContextVtbl {
    HRESULT (WINAPI *QueryInterface)(QcomIrisD3d11VideoContext *, REFIID, void **);
    ULONG   (WINAPI *AddRef)(QcomIrisD3d11VideoContext *);
    ULONG   (WINAPI *Release)(QcomIrisD3d11VideoContext *);
    void    (WINAPI *GetDevice)(QcomIrisD3d11VideoContext *, void **);
    HRESULT (WINAPI *GetPrivateData)(QcomIrisD3d11VideoContext *, REFGUID, UINT32 *, void *);
    HRESULT (WINAPI *SetPrivateData)(QcomIrisD3d11VideoContext *, REFGUID, UINT32, const void *);
    HRESULT (WINAPI *SetPrivateDataInterface)(QcomIrisD3d11VideoContext *, REFGUID, const void *);
    HRESULT (WINAPI *GetDecoderBuffer)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *, uint32_t, UINT32 *, void **);
    HRESULT (WINAPI *ReleaseDecoderBuffer)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *, uint32_t);
    HRESULT (WINAPI *DecoderBeginFrame)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *, QcomIrisD3d11OutputView *,
                                        UINT32, const void *);
    HRESULT (WINAPI *DecoderEndFrame)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *);
    HRESULT (WINAPI *SubmitDecoderBuffers)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *, UINT32,
                                           const QCOM_D3D11_VIDEO_DECODER_BUFFER_DESC *);
    HRESULT (WINAPI *DecoderExtension)(QcomIrisD3d11VideoContext *, QcomIrisD3d11VideoDecoder *, const void *);
};

/* ---- Profile Mapping Table ---- */
static const GUID *const g_IrisD3d11Profiles[] = {
    &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g,
    &D3D11_DECODER_PROFILE_H264_VLD_FGT_g,
    &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g,
    &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g,
    &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g,
    &D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g,
#ifndef QCOM_IRIS_NO_AV1
    &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g,
#endif
};

static int iris_d3d11_profile_to_codec(REFGUID profile, uint32_t *out_codec, int *out_10bit) {
    if (!profile) return 0;
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g) ||
        guid_eq(profile, &D3D11_DECODER_PROFILE_H264_VLD_FGT_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_H264;
        if (out_10bit) *out_10bit = 0;
        return 1;
    }
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_HEVC;
        if (out_10bit) *out_10bit = 0;
        return 1;
    }
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_HEVC;
        if (out_10bit) *out_10bit = 1;
        return 1;
    }
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_VP9;
        if (out_10bit) *out_10bit = 0;
        return 1;
    }
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_VP9;
        if (out_10bit) *out_10bit = 1;
        return 1;
    }
#ifndef QCOM_IRIS_NO_AV1
    if (guid_eq(profile, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g)) {
        if (out_codec) *out_codec = IRIS_CODEC_AV1;
        if (out_10bit) *out_10bit = 1;
        return 1;
    }
#endif
    return 0;
}

static int iris_d3d11_format_supported(REFGUID profile, uint32_t dxgi_fmt) {
    int allow_10bit = 0;
    if (!iris_d3d11_profile_to_codec(profile, NULL, &allow_10bit)) return 0;
    if (dxgi_fmt == DXGI_FORMAT_NV12) return 1;
    if (dxgi_fmt == DXGI_FORMAT_P010 && allow_10bit) return 1;
    return 0;
}

/* ---- Forward Vtable Declarations ---- */
static const QcomIrisD3d11VideoDeviceVtbl  g_IrisD3d11DevVtbl;
static const QcomIrisD3d11VideoDecoderVtbl g_IrisD3d11DecVtbl;
static const QcomIrisD3d11VideoContextVtbl g_IrisD3d11CtxVtbl;

/* ---- ID3D11VideoDecoder Implementation ---- */
static HRESULT WINAPI D3d11Dec_QI(QcomIrisD3d11VideoDecoder *self, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_ID3D11VideoDecoder_g)) {
        *ppv = self;
        __atomic_fetch_add(&self->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI D3d11Dec_AddRef(QcomIrisD3d11VideoDecoder *self) {
    return (ULONG)__atomic_add_fetch(&self->ref_cnt, 1, __ATOMIC_RELAXED);
}
static ULONG WINAPI D3d11Dec_Release(QcomIrisD3d11VideoDecoder *self) {
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        if (self->h_dev && self->h_dev != INVALID_HANDLE_VALUE && self->session_handle) {
            WIN_IRIS_CLOSE_REQ req = { self->session_handle, 0U };
            DWORD ret = 0;
            (void)mft_dev_ioctl(self->h_dev, IOCTL_IRIS_CLOSE_SESSION, &req, sizeof(req), NULL, 0, &ret);
            self->session_handle = 0U;
        }
        mft_dev_close(self->h_dev);
        if (self->device) self->device->lpVtbl->Release(self->device);
        mft_free(self->bs_buf);
        mft_free(self->pic_buf);
        mft_free(self->slice_buf);
        mft_free(self->io_buf);
        mft_free(self);
    }
    return (ULONG)c;
}
static void WINAPI D3d11Dec_GetDevice(QcomIrisD3d11VideoDecoder *self, void **pp) {
    if (!pp) return;
    *pp = self->device;
    if (self->device) self->device->lpVtbl->AddRef(self->device);
}
static HRESULT WINAPI D3d11Dec_GetPrivateData(QcomIrisD3d11VideoDecoder *s, REFGUID g, UINT32 *sz, void *d) {
    (void)s;(void)g;(void)sz;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dec_SetPrivateData(QcomIrisD3d11VideoDecoder *s, REFGUID g, UINT32 sz, const void *d) {
    (void)s;(void)g;(void)sz;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dec_SetPrivateDataInterface(QcomIrisD3d11VideoDecoder *s, REFGUID g, const void *d) {
    (void)s;(void)g;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dec_GetCreationParameters(QcomIrisD3d11VideoDecoder *self,
                                                     QCOM_D3D11_VIDEO_DECODER_DESC *pDesc,
                                                     QCOM_D3D11_VIDEO_DECODER_CONFIG *pCfg) {
    if (!pDesc || !pCfg) return E_POINTER;
    *pDesc = self->desc;
    *pCfg  = self->config;
    return S_OK;
}
static HRESULT WINAPI D3d11Dec_GetDriverHandle(QcomIrisD3d11VideoDecoder *self, HANDLE *pHandle) {
    if (!pHandle) return E_POINTER;
    *pHandle = self->h_dev;
    return S_OK;
}

static const QcomIrisD3d11VideoDecoderVtbl g_IrisD3d11DecVtbl = {
    D3d11Dec_QI, D3d11Dec_AddRef, D3d11Dec_Release,
    D3d11Dec_GetDevice, D3d11Dec_GetPrivateData, D3d11Dec_SetPrivateData, D3d11Dec_SetPrivateDataInterface,
    D3d11Dec_GetCreationParameters, D3d11Dec_GetDriverHandle
};

/* ---- ID3D11VideoDevice Implementation ---- */
static HRESULT WINAPI D3d11Dev_QI(QcomIrisD3d11VideoDevice *self, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_ID3D11VideoDevice_g)) {
        *ppv = self;
        __atomic_fetch_add(&self->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI D3d11Dev_AddRef(QcomIrisD3d11VideoDevice *self) {
    return (ULONG)__atomic_add_fetch(&self->ref_cnt, 1, __ATOMIC_RELAXED);
}
static ULONG WINAPI D3d11Dev_Release(QcomIrisD3d11VideoDevice *self) {
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) mft_free(self);
    return (ULONG)c;
}
static UINT32 WINAPI D3d11Dev_GetVideoDecoderProfileCount(QcomIrisD3d11VideoDevice *self) {
    (void)self;
    return (UINT32)(sizeof(g_IrisD3d11Profiles) / sizeof(g_IrisD3d11Profiles[0]));
}
static HRESULT WINAPI D3d11Dev_GetVideoDecoderProfile(QcomIrisD3d11VideoDevice *self, UINT32 idx, GUID *pProfile) {
    (void)self;
    if (!pProfile) return E_POINTER;
    if (idx >= (UINT32)(sizeof(g_IrisD3d11Profiles) / sizeof(g_IrisD3d11Profiles[0]))) return E_INVALIDARG;
    *pProfile = *g_IrisD3d11Profiles[idx];
    return S_OK;
}
static HRESULT WINAPI D3d11Dev_CheckVideoDecoderFormat(QcomIrisD3d11VideoDevice *self, REFGUID pProfile,
                                                       uint32_t dxgiFmt, BOOL *pSupported) {
    (void)self;
    if (!pProfile || !pSupported) return E_POINTER;
    *pSupported = iris_d3d11_format_supported(pProfile, dxgiFmt) ? 1 : 0;
    return S_OK;
}
static int iris_d3d11_dim_valid(uint32_t w, uint32_t h) {
    uint32_t mx = (w > h) ? w : h;
    uint32_t mn = (w < h) ? w : h;
    return mn >= 64U && mx <= 4096U && mn <= 2304U;
}
static HRESULT WINAPI D3d11Dev_GetVideoDecoderConfigCount(QcomIrisD3d11VideoDevice *self,
                                                          const QCOM_D3D11_VIDEO_DECODER_DESC *pDesc, UINT32 *pCount) {
    (void)self;
    if (!pDesc || !pCount) return E_POINTER;
    if (!iris_d3d11_format_supported(&pDesc->Guid, pDesc->OutputFormat) ||
        !iris_d3d11_dim_valid(pDesc->SampleWidth, pDesc->SampleHeight)) {
        *pCount = 0U;
        return S_OK;
    }
    *pCount = 1U;
    return S_OK;
}
static HRESULT WINAPI D3d11Dev_GetVideoDecoderConfig(QcomIrisD3d11VideoDevice *self,
                                                     const QCOM_D3D11_VIDEO_DECODER_DESC *pDesc, UINT32 idx,
                                                     QCOM_D3D11_VIDEO_DECODER_CONFIG *pConfig) {
    (void)self;
    if (!pDesc || !pConfig) return E_POINTER;
    if (idx != 0U || !iris_d3d11_format_supported(&pDesc->Guid, pDesc->OutputFormat)) return E_INVALIDARG;
    if (!iris_d3d11_dim_valid(pDesc->SampleWidth, pDesc->SampleHeight)) return E_INVALIDARG;
    memset(pConfig, 0, sizeof(*pConfig));
    pConfig->guidConfigBitstreamEncryption = DXVA_NoEncrypt_g;
    pConfig->guidConfigMBcontrolEncryption = DXVA_NoEncrypt_g;
    pConfig->guidConfigResidDiffEncryption = DXVA_NoEncrypt_g;
    pConfig->ConfigBitstreamRaw            = 2U; /* Raw VLD slice/Annex-B bitstream mode */
    pConfig->ConfigMinRenderTargetBuffCount = 4U;
    return S_OK;
}
static HRESULT WINAPI D3d11Dev_CreateVideoDecoder(QcomIrisD3d11VideoDevice *self,
                                                  const QCOM_D3D11_VIDEO_DECODER_DESC *pDesc,
                                                  const QCOM_D3D11_VIDEO_DECODER_CONFIG *pConfig,
                                                  QcomIrisD3d11VideoDecoder **ppDecoder) {
    if (!pDesc || !pConfig || !ppDecoder) return E_POINTER;
    *ppDecoder = NULL;
    uint32_t codec = 0;
    if (!iris_d3d11_profile_to_codec(&pDesc->Guid, &codec, NULL) ||
        !iris_d3d11_format_supported(&pDesc->Guid, pDesc->OutputFormat))
        return E_INVALIDARG;
    if (!iris_d3d11_dim_valid(pDesc->SampleWidth, pDesc->SampleHeight))
        return E_INVALIDARG;

    HANDLE h_dev = mft_dev_open();
    if (!h_dev || h_dev == INVALID_HANDLE_VALUE) return E_FAIL;

    WIN_IRIS_OPEN_REQ req = { codec, pDesc->SampleWidth, pDesc->SampleHeight, 0U };
    WIN_IRIS_OPEN_RESP resp;
    memset(&resp, 0, sizeof(resp));
    DWORD ret = 0;
    if (!mft_dev_ioctl(h_dev, IOCTL_IRIS_OPEN_SESSION, &req, sizeof(req), &resp, sizeof(resp), &ret) ||
        resp.status != 0 || resp.session_handle == 0U) {
        mft_dev_close(h_dev);
        return E_FAIL;
    }

    QcomIrisD3d11VideoDecoder *dec = (QcomIrisD3d11VideoDecoder *)mft_alloc(sizeof(QcomIrisD3d11VideoDecoder));
    if (!dec) {
        WIN_IRIS_CLOSE_REQ creq = { resp.session_handle, 0U };
        (void)mft_dev_ioctl(h_dev, IOCTL_IRIS_CLOSE_SESSION, &creq, sizeof(creq), NULL, 0, &ret);
        mft_dev_close(h_dev);
        return E_OUTOFMEMORY;
    }
    dec->lpVtbl         = &g_IrisD3d11DecVtbl;
    dec->ref_cnt        = 1;
    dec->device         = self;
    if (self) self->lpVtbl->AddRef(self);
    dec->desc           = *pDesc;
    dec->config         = *pConfig;
    dec->codec          = codec;
    dec->h_dev          = h_dev;
    dec->session_handle = resp.session_handle;
    uint32_t def_stride = (pDesc->OutputFormat == DXGI_FORMAT_P010)
                          ? ((pDesc->SampleWidth * 2U + 255U) & ~255U)
                          : ((pDesc->SampleWidth + 127U) & ~127U);
    dec->out_stride     = (pDesc->OutputFormat == DXGI_FORMAT_P010 && resp.output_width < def_stride)
                          ? def_stride
                          : (resp.output_width ? resp.output_width : def_stride);
    dec->out_height     = resp.output_height ? resp.output_height : ((pDesc->SampleHeight + 31U) & ~31U);
    *ppDecoder          = dec;
    return S_OK;
}
static HRESULT WINAPI D3d11Dev_CreateVideoDecoderOutputView(QcomIrisD3d11VideoDevice *self, void *pResource,
                                                            const void *pDesc, QcomIrisD3d11OutputView **ppView) {
    (void)self;(void)pResource;(void)pDesc;
    if (!ppView) return E_POINTER;
    QcomIrisD3d11OutputView *v = (QcomIrisD3d11OutputView *)mft_alloc(sizeof(QcomIrisD3d11OutputView));
    if (!v) return E_OUTOFMEMORY;
    v->ref_cnt = 1;
    v->format  = DXGI_FORMAT_NV12;
    *ppView    = v;
    return S_OK;
}
static HRESULT WINAPI D3d11Dev_StubNotImpl3(QcomIrisD3d11VideoDevice *s, void *a, uint32_t b, void **c) {
    (void)s;(void)a;(void)b;(void)c; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImpl2u(QcomIrisD3d11VideoDevice *s, uint32_t a, void **b) {
    (void)s;(void)a;(void)b; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImplCrypto(QcomIrisD3d11VideoDevice *s, REFGUID a, REFGUID b, REFGUID c, void **d) {
    (void)s;(void)a;(void)b;(void)c;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImplVPView(QcomIrisD3d11VideoDevice *s, void *a, void *b, const void *c, void **d) {
    (void)s;(void)a;(void)b;(void)c;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImplVPEnum(QcomIrisD3d11VideoDevice *s, const void *a, void **b) {
    (void)s;(void)a;(void)b; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImplCaps(QcomIrisD3d11VideoDevice *s, REFGUID a, REFGUID b, void *c) {
    (void)s;(void)a;(void)b;(void)c; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubNotImplKeyEx(QcomIrisD3d11VideoDevice *s, REFGUID a, REFGUID b, UINT32 c, GUID *d) {
    (void)s;(void)a;(void)b;(void)c;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubSetPD(QcomIrisD3d11VideoDevice *s, REFGUID a, UINT32 b, const void *c) {
    (void)s;(void)a;(void)b;(void)c; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Dev_StubSetPDI(QcomIrisD3d11VideoDevice *s, REFGUID a, const void *b) {
    (void)s;(void)a;(void)b; return E_NOTIMPL;
}

static const QcomIrisD3d11VideoDeviceVtbl g_IrisD3d11DevVtbl = {
    D3d11Dev_QI, D3d11Dev_AddRef, D3d11Dev_Release,
    D3d11Dev_CreateVideoDecoder,
    D3d11Dev_StubNotImpl3,
    D3d11Dev_StubNotImpl2u,
    D3d11Dev_StubNotImplCrypto,
    D3d11Dev_CreateVideoDecoderOutputView,
    D3d11Dev_StubNotImplVPView,
    D3d11Dev_StubNotImplVPView,
    D3d11Dev_StubNotImplVPEnum,
    D3d11Dev_GetVideoDecoderProfileCount,
    D3d11Dev_GetVideoDecoderProfile,
    D3d11Dev_CheckVideoDecoderFormat,
    D3d11Dev_GetVideoDecoderConfigCount,
    D3d11Dev_GetVideoDecoderConfig,
    D3d11Dev_StubNotImplCaps,
    D3d11Dev_StubNotImplKeyEx,
    D3d11Dev_StubSetPD,
    D3d11Dev_StubSetPDI
};

/* ---- ID3D11VideoContext Implementation (Slice Submission -> \\.\QcomIris) ---- */
static HRESULT WINAPI D3d11Ctx_QI(QcomIrisD3d11VideoContext *self, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (guid_eq(riid, &IID_IUnknown_g) || guid_eq(riid, &IID_ID3D11VideoContext_g)) {
        *ppv = self;
        __atomic_fetch_add(&self->ref_cnt, 1, __ATOMIC_RELAXED);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI D3d11Ctx_AddRef(QcomIrisD3d11VideoContext *self) {
    return (ULONG)__atomic_add_fetch(&self->ref_cnt, 1, __ATOMIC_RELAXED);
}
static ULONG WINAPI D3d11Ctx_Release(QcomIrisD3d11VideoContext *self) {
    long c = __atomic_sub_fetch(&self->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        if (self->device) self->device->lpVtbl->Release(self->device);
        mft_free(self);
    }
    return (ULONG)c;
}
static void WINAPI D3d11Ctx_GetDevice(QcomIrisD3d11VideoContext *self, void **pp) {
    if (!pp) return;
    *pp = self->device;
    if (self->device) self->device->lpVtbl->AddRef(self->device);
}
static HRESULT WINAPI D3d11Ctx_GetPD(QcomIrisD3d11VideoContext *s, REFGUID g, UINT32 *sz, void *d) {
    (void)s;(void)g;(void)sz;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Ctx_SetPD(QcomIrisD3d11VideoContext *s, REFGUID g, UINT32 sz, const void *d) {
    (void)s;(void)g;(void)sz;(void)d; return E_NOTIMPL;
}
static HRESULT WINAPI D3d11Ctx_SetPDI(QcomIrisD3d11VideoContext *s, REFGUID g, const void *d) {
    (void)s;(void)g;(void)d; return E_NOTIMPL;
}

static HRESULT WINAPI D3d11Ctx_DecoderBeginFrame(QcomIrisD3d11VideoContext *self, QcomIrisD3d11VideoDecoder *dec,
                                                 QcomIrisD3d11OutputView *view, UINT32 keySz, const void *pKey) {
    (void)self;(void)keySz;(void)pKey;
    if (!dec || !view) return E_POINTER;
    if (dec->in_frame) return E_FAIL;
    dec->active_view = view;
    dec->bs_size     = 0U;
    dec->in_frame    = 1;
    view->frame_ready = 0;
    return S_OK;
}

static HRESULT WINAPI D3d11Ctx_GetDecoderBuffer(QcomIrisD3d11VideoContext *self, QcomIrisD3d11VideoDecoder *dec,
                                                uint32_t type, UINT32 *pBufSize, void **ppBuf) {
    (void)self;
    if (!dec || !pBufSize || !ppBuf) return E_POINTER;
    if (!dec->in_frame) return E_FAIL;
    uint8_t **slot = NULL;
    size_t *cap = NULL;
    size_t want = 0;
    if (type == QCOM_D3D11_VDB_BITSTREAM) {
        slot = &dec->bs_buf; cap = &dec->bs_cap; want = 1024U * 1024U;
    } else if (type == QCOM_D3D11_VDB_PICTURE_PARAMETERS) {
        slot = &dec->pic_buf; cap = &dec->pic_cap; want = 4096U;
    } else if (type == QCOM_D3D11_VDB_SLICE_CONTROL) {
        slot = &dec->slice_buf; cap = &dec->slice_cap; want = 65536U;
    } else {
        return E_INVALIDARG;
    }
    if (*cap < want) {
        mft_free(*slot);
        *slot = (uint8_t *)mft_alloc(want);
        *cap  = *slot ? want : 0U;
    }
    if (!*slot) return E_OUTOFMEMORY;
    *ppBuf    = *slot;
    *pBufSize = (UINT32)*cap;
    return S_OK;
}

static HRESULT WINAPI D3d11Ctx_ReleaseDecoderBuffer(QcomIrisD3d11VideoContext *self, QcomIrisD3d11VideoDecoder *dec,
                                                    uint32_t type) {
    (void)self;(void)type;
    if (!dec) return E_POINTER;
    return S_OK;
}

static HRESULT WINAPI D3d11Ctx_SubmitDecoderBuffers(QcomIrisD3d11VideoContext *self, QcomIrisD3d11VideoDecoder *dec,
                                                    UINT32 numBuffers, const QCOM_D3D11_VIDEO_DECODER_BUFFER_DESC *pDescs) {
    (void)self;
    if (!dec || !pDescs || numBuffers == 0U) return E_INVALIDARG;
    if (!dec->in_frame || !dec->active_view || !dec->session_handle) return E_FAIL;

    uint32_t bs_off = 0, bs_len = 0;
    int have_bs = 0;
    for (UINT32 i = 0; i < numBuffers; i++) {
        if (pDescs[i].BufferType == QCOM_D3D11_VDB_BITSTREAM) {
            bs_off  = pDescs[i].DataOffset;
            bs_len  = pDescs[i].DataSize;
            have_bs = 1;
            break;
        }
    }
    if (!have_bs || bs_len == 0U || !dec->bs_buf || (size_t)bs_off + (size_t)bs_len > dec->bs_cap)
        return E_INVALIDARG;

    size_t req_cap = sizeof(WIN_IRIS_DECODE_REQ) + (size_t)bs_len + 64U;
    uint32_t p010_stride = (dec->desc.SampleWidth * 2U + 255U) & ~255U;
    uint32_t est_stride = (dec->out_stride > p010_stride) ? dec->out_stride : p010_stride;
    size_t out_est = (size_t)est_stride * (size_t)dec->out_height * 3U / 2U + 4096U + sizeof(WIN_IRIS_DECODE_RESP);
    size_t need = (req_cap > out_est) ? req_cap : out_est;
    if (need > dec->io_cap) {
        mft_free(dec->io_buf);
        dec->io_buf = (uint8_t *)mft_alloc(need);
        dec->io_cap = dec->io_buf ? need : 0U;
    }
    if (!dec->io_buf) return E_OUTOFMEMORY;

    size_t norm_len = iris_normalize_bitstream(dec->codec, dec->bs_buf + bs_off, bs_len,
                                               dec->io_buf + sizeof(WIN_IRIS_DECODE_REQ),
                                               dec->io_cap - sizeof(WIN_IRIS_DECODE_REQ));
    if (norm_len == 0U) return E_INVALIDARG;

    WIN_IRIS_DECODE_REQ *req = (WIN_IRIS_DECODE_REQ *)dec->io_buf;
    req->session_handle = dec->session_handle;
    req->flags          = 0U;
    req->timestamp_us   = (uint64_t)dec->frames_decoded * 16667ULL;
    req->in_bytes       = (uint32_t)norm_len;
    req->reserved       = 0U;

    DWORD ret_bytes = 0;
    BOOL ok = mft_dev_ioctl(dec->h_dev, IOCTL_IRIS_DECODE_FRAME,
                            dec->io_buf, (DWORD)(sizeof(WIN_IRIS_DECODE_REQ) + norm_len),
                            dec->io_buf, (DWORD)dec->io_cap, &ret_bytes);
    if (!ok || ret_bytes < sizeof(WIN_IRIS_DECODE_RESP)) return E_FAIL;

    WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)dec->io_buf;
    if (resp->status < 0) return E_FAIL;

    QcomIrisD3d11OutputView *view = dec->active_view;
    if (resp->status == 0 && resp->out_bytes > 0U &&
        ret_bytes >= sizeof(WIN_IRIS_DECODE_RESP) + resp->out_bytes) {
        if (resp->out_bytes > view->pixel_cap) {
            mft_free(view->pixels);
            view->pixels    = (uint8_t *)mft_alloc(resp->out_bytes);
            view->pixel_cap = view->pixels ? resp->out_bytes : 0U;
        }
        if (!view->pixels) return E_OUTOFMEMORY;
        memcpy(view->pixels, dec->io_buf + sizeof(WIN_IRIS_DECODE_RESP), resp->out_bytes);
        view->pixel_len    = resp->out_bytes;
        view->width        = resp->out_width ? resp->out_width : dec->out_stride;
        view->height       = resp->out_height ? resp->out_height : dec->out_height;
        view->crop_width   = resp->crop_width ? resp->crop_width : dec->desc.SampleWidth;
        view->crop_height  = resp->crop_height ? resp->crop_height : dec->desc.SampleHeight;
        view->bit_depth    = resp->bit_depth ? resp->bit_depth : 8U;
        view->format       = (view->bit_depth >= 10U) ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        view->picture_type = resp->picture_type;
        view->timestamp_us = resp->timestamp_us;
        view->frame_ready  = 1;
        dec->out_stride    = view->width;
        dec->out_height    = view->height;
        dec->frames_decoded++;
    }
    return S_OK;
}

static HRESULT WINAPI D3d11Ctx_DecoderEndFrame(QcomIrisD3d11VideoContext *self, QcomIrisD3d11VideoDecoder *dec) {
    (void)self;
    if (!dec || !dec->in_frame) return E_FAIL;
    dec->active_view = NULL;
    dec->in_frame    = 0;
    return S_OK;
}

static HRESULT WINAPI D3d11Ctx_DecoderExtension(QcomIrisD3d11VideoContext *s, QcomIrisD3d11VideoDecoder *d, const void *p) {
    (void)s;(void)d;(void)p; return E_NOTIMPL;
}

static const QcomIrisD3d11VideoContextVtbl g_IrisD3d11CtxVtbl = {
    D3d11Ctx_QI, D3d11Ctx_AddRef, D3d11Ctx_Release,
    D3d11Ctx_GetDevice, D3d11Ctx_GetPD, D3d11Ctx_SetPD, D3d11Ctx_SetPDI,
    D3d11Ctx_GetDecoderBuffer, D3d11Ctx_ReleaseDecoderBuffer,
    D3d11Ctx_DecoderBeginFrame, D3d11Ctx_DecoderEndFrame,
    D3d11Ctx_SubmitDecoderBuffers, D3d11Ctx_DecoderExtension
};

/* ---- Public Exported D3D11VA Bridge Entrypoints ---- */
STDAPI QcomIrisD3d11VaCreateVideoDevice(QcomIrisD3d11VideoDevice **ppVideoDevice) {
    if (!ppVideoDevice) return E_POINTER;
    QcomIrisD3d11VideoDevice *dev = (QcomIrisD3d11VideoDevice *)mft_alloc(sizeof(QcomIrisD3d11VideoDevice));
    if (!dev) return E_OUTOFMEMORY;
    dev->lpVtbl  = &g_IrisD3d11DevVtbl;
    dev->ref_cnt = 1;
    *ppVideoDevice = dev;
    return S_OK;
}

STDAPI QcomIrisD3d11VaCreateDecoder(QcomIrisD3d11VideoDevice *pVideoDevice,
                                    const QCOM_D3D11_VIDEO_DECODER_DESC *pDesc,
                                    const QCOM_D3D11_VIDEO_DECODER_CONFIG *pConfig,
                                    QcomIrisD3d11VideoDecoder **ppDecoder) {
    return D3d11Dev_CreateVideoDecoder(pVideoDevice, pDesc, pConfig, ppDecoder);
}

STDAPI QcomIrisD3d11VaCreateVideoContext(QcomIrisD3d11VideoDevice *pVideoDevice,
                                         QcomIrisD3d11VideoContext **ppVideoContext) {
    if (!ppVideoContext) return E_POINTER;
    QcomIrisD3d11VideoContext *ctx = (QcomIrisD3d11VideoContext *)mft_alloc(sizeof(QcomIrisD3d11VideoContext));
    if (!ctx) return E_OUTOFMEMORY;
    ctx->lpVtbl  = &g_IrisD3d11CtxVtbl;
    ctx->ref_cnt = 1;
    ctx->device  = pVideoDevice;
    if (pVideoDevice) pVideoDevice->lpVtbl->AddRef(pVideoDevice);
    *ppVideoContext = ctx;
    return S_OK;
}

STDAPI QcomIrisD3d11VaCreateOutputView(QcomIrisD3d11OutputView **ppView) {
    return D3d11Dev_CreateVideoDecoderOutputView(NULL, NULL, NULL, ppView);
}

STDAPI QcomIrisD3d11VaReleaseOutputView(QcomIrisD3d11OutputView *pView) {
    if (!pView) return E_POINTER;
    long c = __atomic_sub_fetch(&pView->ref_cnt, 1, __ATOMIC_ACQ_REL);
    if (c == 0) {
        mft_free(pView->pixels);
        mft_free(pView);
    }
    return S_OK;
}
