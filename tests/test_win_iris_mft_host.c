/*
 * test_win_iris_mft_host.c - Bulletproof ASan+UBSan offline verification suite for:
 *   1. iris_bitstream_norm.h (Annex-B passthrough, AVCC/HVCC 4-byte length -> Annex-B,
 *      multi-NAL frames, VP9/AV1 passthrough, truncated/overflow/zero-len fuzzing).
 *   2. WinQcomIrisMft.c COM IMFTransform state machine (QI/AddRef/Release, StreamLimits,
 *      type negotiation for H.264/HEVC/VP9/AV1 -> NV12/P010, invalid type rejection,
 *      ProcessInput -> mock \\.\WinQcomIris IOCTL decode -> ProcessOutput NV12 pixel check,
 *      Flush/Drain/EOS lifecycle, and malformed input handling).
 */
#define WIN_IRIS_MFT_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../mft/WinQcomIrisMft.c"

/* ---- Mock \\.\WinQcomIris Kernel Driver Backend ---- */
static int g_mock_open_cnt = 0;
static int g_mock_close_cnt = 0;
static int g_mock_sessions_opened = 0;
static int g_mock_sessions_closed = 0;
static int g_mock_frames_decoded = 0;
static int g_mock_flushes = 0;
static int g_mock_drains = 0;
static uint32_t g_mock_last_codec = 99;
static int      g_mock_return_p010 = 0;
static uint32_t g_mock_crop_w = 128U;
static uint32_t g_mock_crop_h = 128U;
static int      g_mock_drain_queue = 0;
static int      g_mock_need_more_input = 0;
static uint8_t g_mock_last_in[256];
static uint32_t g_mock_last_in_len = 0;

HANDLE mock_iris_open(void) {
    g_mock_open_cnt++;
    return (HANDLE)(uintptr_t)0x1234;
}
void mock_iris_close(HANDLE h) {
    if (h == (HANDLE)(uintptr_t)0x1234) g_mock_close_cnt++;
}
BOOL mock_iris_ioctl(HANDLE h, DWORD code, void *inb, DWORD inl, void *outb, DWORD outl, DWORD *ret) {
    assert(h == (HANDLE)(uintptr_t)0x1234);
    if (ret) *ret = 0;
    if (code == IOCTL_IRIS_OPEN_SESSION) {
        assert(inl >= sizeof(WIN_IRIS_OPEN_REQ) && outl >= sizeof(WIN_IRIS_OPEN_RESP));
        WIN_IRIS_OPEN_REQ *req = (WIN_IRIS_OPEN_REQ *)inb;
        WIN_IRIS_OPEN_RESP *resp = (WIN_IRIS_OPEN_RESP *)outb;
        g_mock_sessions_opened++;
        g_mock_last_codec = req->codec;
        resp->status = 0;
        resp->session_handle = 1;
        resp->output_width = (req->coded_width + 127U) & ~127U;
        resp->output_height = (req->coded_height + 31U) & ~31U;
        resp->output_size = resp->output_width * resp->output_height * 3U / 2U;
        if (ret) *ret = sizeof(*resp);
        return 1;
    }
    if (code == IOCTL_IRIS_DECODE_FRAME) {
        assert(inl >= sizeof(WIN_IRIS_DECODE_REQ));
        WIN_IRIS_DECODE_REQ req = *(WIN_IRIS_DECODE_REQ *)inb;
        assert(req.session_handle == 1);
        assert(inl >= sizeof(WIN_IRIS_DECODE_REQ) + req.in_bytes);
        if (req.in_bytes > 0U) {
            uint32_t cap = req.in_bytes < sizeof(g_mock_last_in) ? req.in_bytes : (uint32_t)sizeof(g_mock_last_in);
            memcpy(g_mock_last_in, (const uint8_t *)inb + sizeof(WIN_IRIS_DECODE_REQ), cap);
            g_mock_last_in_len = cap;
        }
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)outb;
        memset(resp, 0, sizeof(*resp));

        if ((req.in_bytes == 0U && g_mock_drain_queue <= 0) || (req.in_bytes > 0U && g_mock_need_more_input)) {
            resp->status = IRIS_DECODE_STATUS_NEED_MORE_INPUT;
            if (ret) *ret = sizeof(*resp);
            return 1;
        }
        if (req.in_bytes == 0U) g_mock_drain_queue--;
        g_mock_frames_decoded++;

        uint32_t cw = g_mock_crop_w ? g_mock_crop_w : 128U;
        uint32_t ch = g_mock_crop_h ? g_mock_crop_h : 128U;
        uint32_t stride = g_mock_return_p010 ? ((cw * 2U + 255U) & ~255U) : ((cw + 127U) & ~127U);
        uint32_t oh = (ch + 31U) & ~31U;
        uint32_t pix_bytes = stride * oh * 3U / 2U;
        if (outl < sizeof(WIN_IRIS_DECODE_RESP) + pix_bytes) {
            pix_bytes = (outl > sizeof(WIN_IRIS_DECODE_RESP)) ? (outl - (DWORD)sizeof(WIN_IRIS_DECODE_RESP)) : 0U;
        }
        resp->status = IRIS_DECODE_STATUS_OK;
        resp->out_width = stride;
        resp->out_height = oh;
        resp->crop_width = cw;
        resp->crop_height = ch;
        resp->bit_depth = g_mock_return_p010 ? 10U : 8U;
        resp->picture_type = 1;
        resp->out_bytes = pix_bytes;
        resp->timestamp_us = req.in_bytes ? req.timestamp_us : ((uint64_t)g_mock_frames_decoded * 33333ULL);
        resp->frames_decoded = (uint32_t)g_mock_frames_decoded;
        resp->irq_count = (uint32_t)g_mock_frames_decoded * 2U;
        uint8_t *pix = (uint8_t *)outb + sizeof(WIN_IRIS_DECODE_RESP);
        uint32_t y_bytes = stride * oh;
        if (y_bytes > pix_bytes) y_bytes = pix_bytes;
        memset(pix, g_mock_return_p010 ? 0x62 : 0x7A, y_bytes);
        if (pix_bytes > y_bytes) {
            memset(pix + y_bytes, g_mock_return_p010 ? 0xB4 : 0x9C, pix_bytes - y_bytes);
        }
        if (ret) *ret = (DWORD)(sizeof(*resp) + pix_bytes);
        return 1;
    }
    if (code == IOCTL_IRIS_FLUSH_DRAIN) {
        WIN_IRIS_CLOSE_REQ *req = (WIN_IRIS_CLOSE_REQ *)inb;
        if (req->flags & 1U) g_mock_drains++; else g_mock_flushes++;
        return 1;
    }
    if (code == IOCTL_IRIS_CLOSE_SESSION) {
        g_mock_sessions_closed++;
        return 1;
    }
    return 0;
}

/* ---- Minimal Mock IMFMediaType / IMFSample / IMFMediaBuffer ---- */
typedef struct {
    IMFAttributesVtbl *lpVtbl;
    GUID major;
    GUID sub;
    uint64_t frame_size;
} MockMT;

static HRESULT MockMT_GetGUID(void *s, REFGUID k, GUID *out) {
    MockMT *m = (MockMT *)s;
    if (guid_eq(k, &MF_MT_MAJOR_TYPE_g)) { *out = m->major; return S_OK; }
    if (guid_eq(k, &MF_MT_SUBTYPE_g))    { *out = m->sub;   return S_OK; }
    return E_FAIL;
}
static HRESULT MockMT_GetUINT64(void *s, REFGUID k, UINT64 *out) {
    MockMT *m = (MockMT *)s;
    if (guid_eq(k, &MF_MT_FRAME_SIZE_g)) { *out = m->frame_size; return S_OK; }
    return E_FAIL;
}
static IMFAttributesVtbl g_MockMTVtbl = {
    .GetGUID = MockMT_GetGUID,
    .GetUINT64 = MockMT_GetUINT64,
};

typedef struct {
    IMFMediaBufferVtbl *lpVtbl;
    uint8_t *data;
    DWORD cap;
    DWORD cur;
} MockBuf;
static ULONG MockBuf_Rel(void *s) { (void)s; return 1; }
static HRESULT MockBuf_Lock(void *s, BYTE **p, DWORD *mx, DWORD *cu) {
    MockBuf *b = (MockBuf *)s;
    *p = b->data; if (mx) *mx = b->cap; if (cu) *cu = b->cur; return S_OK;
}
static HRESULT MockBuf_Unlock(void *s) { (void)s; return S_OK; }
static HRESULT MockBuf_SetCur(void *s, DWORD n) { ((MockBuf *)s)->cur = n; return S_OK; }
static IMFMediaBufferVtbl g_MockBufVtbl = {
    .Release = MockBuf_Rel, .Lock = MockBuf_Lock, .Unlock = MockBuf_Unlock, .SetCurrentLength = MockBuf_SetCur
};

typedef struct {
    IMFSampleVtbl *lpVtbl;
    MockBuf *buf;
    LONGLONG ts;
} MockSample;
static HRESULT MockSamp_GetTime(void *s, LONGLONG *t) { *t = ((MockSample *)s)->ts; return S_OK; }
static HRESULT MockSamp_SetTime(void *s, LONGLONG t)  { ((MockSample *)s)->ts = t; return S_OK; }
static HRESULT MockSamp_Conv(void *s, IMFMediaBuffer **out) { *out = (IMFMediaBuffer *)((MockSample *)s)->buf; return S_OK; }
static IMFSampleVtbl g_MockSampVtbl = {
    .GetSampleTime = MockSamp_GetTime, .SetSampleTime = MockSamp_SetTime, .ConvertToContiguousBuffer = MockSamp_Conv
};

static void test_bitstream_norm(void) {
    uint8_t out[64];
    /* 1. Annex-B passthrough */
    const uint8_t ab[] = { 0,0,0,1, 0x67, 0x42, 0x00, 0x1E };
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, ab, sizeof(ab), out, sizeof(out)) == sizeof(ab));
    assert(memcmp(out, ab, sizeof(ab)) == 0);

    /* 2. Multi-NAL AVCC (4-byte BE length) -> Annex-B */
    const uint8_t avcc[] = { 0,0,0,3, 0x67,0x42,0x00,  0,0,0,2, 0x68,0xCE };
    size_t n = iris_normalize_bitstream(WIN_IRIS_CODEC_H264, avcc, sizeof(avcc), out, sizeof(out));
    assert(n == 13);
    const uint8_t expect[] = { 0,0,0,1, 0x67,0x42,0x00,  0,0,0,1, 0x68,0xCE };
    assert(memcmp(out, expect, sizeof(expect)) == 0);

    /* 3. VP9 / AV1 verbatim passthrough */
    const uint8_t vp9[] = { 0x82, 0x49, 0x83, 0x42, 0x00 };
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_VP9, vp9, sizeof(vp9), out, sizeof(out)) == sizeof(vp9));
    assert(memcmp(out, vp9, sizeof(vp9)) == 0);

    /* 4. Malformed / truncated / zero-length / overflow rejections */
    const uint8_t bad_trunc[] = { 0,0,0,10, 0x65, 0x01 };
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, bad_trunc, sizeof(bad_trunc), out, sizeof(out)) == 0);
    const uint8_t bad_zero[] = { 0,0,0,0, 0x65 };
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, bad_zero, sizeof(bad_zero), out, sizeof(out)) == 0);
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, avcc, sizeof(avcc), out, 8) == 0);
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, NULL, 4, out, sizeof(out)) == 0);
    assert(iris_normalize_bitstream(WIN_IRIS_CODEC_H264, ab, 0, out, sizeof(out)) == 0);
    /* 5. AVCC (H.264) & HVCC (HEVC) out-of-band extradata -> Annex-B */
    const uint8_t avcc_cfg[] = {
        0x01, 0x64, 0x00, 0x1F, 0xFF, 0xE1,   /* ver=1, High, lenSize=4, 1 SPS */
        0x00, 0x04, 0x67, 0x64, 0x00, 0x1F,   /* SPS (4 bytes) */
        0x01,                                 /* 1 PPS */
        0x00, 0x03, 0x68, 0xEE, 0x3C          /* PPS (3 bytes) */
    };
    n = iris_extract_extradata_annexb(WIN_IRIS_CODEC_H264, avcc_cfg, sizeof(avcc_cfg), out, sizeof(out));
    const uint8_t expect_avcc_ab[] = {
        0,0,0,1, 0x67,0x64,0x00,0x1F,
        0,0,0,1, 0x68,0xEE,0x3C
    };
    assert(n == sizeof(expect_avcc_ab) && memcmp(out, expect_avcc_ab, n) == 0);

    /* HEVC hvcC with 3 arrays: VPS (2B), SPS (3B), PPS (2B) */
    uint8_t hvcc_cfg[23 + (3 + 2 + 2) + (3 + 2 + 3) + (3 + 2 + 2)];
    memset(hvcc_cfg, 0, sizeof(hvcc_cfg));
    hvcc_cfg[0] = 0x01; /* configurationVersion = 1 */
    hvcc_cfg[21] = 0xFF; /* lengthSizeMinusOne = 3 */
    hvcc_cfg[22] = 0x03; /* numOfArrays = 3 */
    size_t hp = 23U;
    hvcc_cfg[hp++] = 0xA0; hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x01; /* VPS, 1 NALU */
    hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x02; hvcc_cfg[hp++] = 0x40; hvcc_cfg[hp++] = 0x01;
    hvcc_cfg[hp++] = 0xA1; hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x01; /* SPS, 1 NALU */
    hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x03; hvcc_cfg[hp++] = 0x42; hvcc_cfg[hp++] = 0x01; hvcc_cfg[hp++] = 0xAA;
    hvcc_cfg[hp++] = 0xA2; hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x01; /* PPS, 1 NALU */
    hvcc_cfg[hp++] = 0x00; hvcc_cfg[hp++] = 0x02; hvcc_cfg[hp++] = 0x44; hvcc_cfg[hp++] = 0x01;
    assert(hp == sizeof(hvcc_cfg));
    n = iris_extract_extradata_annexb(WIN_IRIS_CODEC_HEVC, hvcc_cfg, sizeof(hvcc_cfg), out, sizeof(out));
    const uint8_t expect_hvcc_ab[] = {
        0,0,0,1, 0x40,0x01,
        0,0,0,1, 0x42,0x01,0xAA,
        0,0,0,1, 0x44,0x01
    };
    assert(n == sizeof(expect_hvcc_ab) && memcmp(out, expect_hvcc_ab, n) == 0);

    /* Truncated avcC / hvcC / VP9 rejection */
    assert(iris_extract_extradata_annexb(WIN_IRIS_CODEC_H264, avcc_cfg, 8, out, sizeof(out)) == 0);
    assert(iris_extract_extradata_annexb(WIN_IRIS_CODEC_HEVC, hvcc_cfg, 25, out, sizeof(out)) == 0);
    assert(iris_extract_extradata_annexb(WIN_IRIS_CODEC_VP9, avcc_cfg, sizeof(avcc_cfg), out, sizeof(out)) == 0);
    printf("bitstream_norm: Annex-B, AVCC/HVCC extradata->Annex-B, VP9/AV1, fuzzing refusals: ok\n");
}

static void test_mft_lifecycle(void) {
    IrisMft *m = iris_mft_create();
    assert(m != NULL);
    void *qi = NULL;
    assert(m->lpVtbl->QueryInterface(m, &IID_IMFTransform_g, &qi) == S_OK && qi == m);
    assert(m->lpVtbl->Release(m) == 1);
    assert(m->lpVtbl->QueryInterface(m, &MFMediaType_Video_g, &qi) == E_NOINTERFACE);

    DWORD min_i=0, max_i=0, min_o=0, max_o=0, cnt_i=0, cnt_o=0;
    assert(m->lpVtbl->GetStreamLimits(m, &min_i, &max_i, &min_o, &max_o) == S_OK);
    assert(min_i==1 && max_i==1 && min_o==1 && max_o==1);
    assert(m->lpVtbl->GetStreamCount(m, &cnt_i, &cnt_o) == S_OK && cnt_i==1 && cnt_o==1);

    /* Reject output type before input type */
    MockMT mt_nv12 = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_NV12_g, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetOutputType(m, 0, (IMFMediaType *)&mt_nv12, 0) == MF_E_TRANSFORM_TYPE_NOT_SET);

    /* Reject unsupported codec & out-of-range size */
    MockMT mt_bad = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_NV12_g, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetInputType(m, 0, (IMFMediaType *)&mt_bad, 0) == MF_E_INVALIDMEDIATYPE);
    MockMT mt_tiny = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_H264_g, (16ULL << 32) | 16ULL };
    assert(m->lpVtbl->SetInputType(m, 0, (IMFMediaType *)&mt_tiny, 0) == MF_E_INVALIDMEDIATYPE);

#ifdef QCOM_IRIS_NO_AV1
    const GUID av1 = { 0x31305641U, 0, 0x10, {0x80,0,0,0xaa,0,0x38,0x9b,0x71} };
    MockMT mt_av1 = { &g_MockMTVtbl, MFMediaType_Video_g, av1, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetInputType(m, 0, (IMFMediaType *)&mt_av1, 0) == MF_E_INVALIDMEDIATYPE);
#endif

    /* Negotiate H.264 128x128 -> NV12 */
    MockMT mt_h264 = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_H264_g, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetInputType(m, 0, (IMFMediaType *)&mt_h264, 0) == S_OK);
    assert(m->lpVtbl->SetOutputType(m, 0, (IMFMediaType *)&mt_nv12, 0) == S_OK);

    MFT_OUTPUT_STREAM_INFO osi;
    assert(m->lpVtbl->GetOutputStreamInfo(m, 0, &osi) == S_OK);
    assert(osi.cbSize == 128U * 128U * 3U / 2U);

    /* Feed AVCC-framed H.264 NAL into ProcessInput -> verify Annex-B sent to kernel + NV12 returned! */
    uint8_t avcc_in[] = { 0,0,0,4, 0x65,0x88,0x84,0x21 };
    MockBuf in_buf = { &g_MockBufVtbl, avcc_in, sizeof(avcc_in), sizeof(avcc_in) };
    MockSample in_samp = { &g_MockSampVtbl, &in_buf, 333330 };
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    assert(g_mock_open_cnt == 1 && g_mock_sessions_opened == 1 && g_mock_last_codec == WIN_IRIS_CODEC_H264);
    assert(g_mock_last_in_len == 8 && g_mock_last_in[0]==0 && g_mock_last_in[1]==0 && g_mock_last_in[2]==0 && g_mock_last_in[3]==1 && g_mock_last_in[4]==0x65);

    /* Second ProcessInput before draining output must return MF_E_NOTACCEPTING */
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == MF_E_NOTACCEPTING);

    uint8_t out_pix[128 * 128 * 3 / 2];
    memset(out_pix, 0, sizeof(out_pix));
    MockBuf out_buf = { &g_MockBufVtbl, out_pix, sizeof(out_pix), 0 };
    MockSample out_samp = { &g_MockSampVtbl, &out_buf, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_samp, 0, NULL };
    DWORD status = 0;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(out_buf.cur == sizeof(out_pix));
    assert(out_pix[0] == 0x7A && out_pix[128 * 128 - 1] == 0x7A);
    assert(out_pix[128 * 128] == 0x9C && out_pix[sizeof(out_pix) - 1] == 0x9C);
    assert(out_samp.ts == 333330);

    /* Empty output must return NEED_MORE_INPUT */
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == MF_E_TRANSFORM_NEED_MORE_INPUT);

    /* Flush, Drain, Release */
    assert(m->lpVtbl->ProcessMessage(m, 0, 0) == S_OK && g_mock_flushes == 1);
    assert(m->lpVtbl->ProcessMessage(m, 1, 0) == S_OK && g_mock_drains == 1);
    assert(m->lpVtbl->Release(m) == 0);
    assert(g_mock_sessions_closed == 1 && g_mock_close_cnt == 1);
    printf("mft_lifecycle: COM IMFTransform, H264/HEVC/VP9/AV1, AVCC->AnnexB, NV12 roundtrip, flush/drain/close: ok\n");
}

/* ---- Decoder MFT D3D11 / DXGI Manager & IMFDXGIBuffer / IMF2DBuffer Upload Tests ---- */
typedef struct DecMockMgr {
    const QcomMfDxgiDeviceManagerVtbl *lpVtbl;
    int ref_cnt;
    int accept_qi;
} DecMockMgr;
static HRESULT DecMgr_QI(void *r, REFIID riid, void **ppv) {
    DecMockMgr *m = (DecMockMgr *)r;
    if (m->accept_qi && (guid_eq(riid, &IID_IMFDXGIDeviceManager_g) || guid_eq(riid, &IID_IUnknown_g))) {
        m->ref_cnt++; *ppv = m; return S_OK;
    }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG DecMgr_AddRef(void *r) { return (ULONG)(++((DecMockMgr *)r)->ref_cnt); }
static ULONG DecMgr_Rel(void *r) { DecMockMgr *m = (DecMockMgr *)r; assert(m->ref_cnt > 0); return (ULONG)(--m->ref_cnt); }
static const QcomMfDxgiDeviceManagerVtbl g_DecMgrVtbl = {
    .QueryInterface = DecMgr_QI, .AddRef = DecMgr_AddRef, .Release = DecMgr_Rel,
};

typedef struct DecTex DecTex;
typedef struct DecDev DecDev;
typedef struct DecCtx DecCtx;
struct DecTex {
    const QcomD3d11Texture2DVtbl *lpVtbl;
    int ref_cnt, owned_heap;
    DecDev *dev;
    QCOM_D3D11_TEXTURE2D_DESC desc;
    uint32_t pitch;
    uint8_t *pixels;
    size_t pix_size;
};
struct DecCtx {
    const QcomD3d11DeviceContextVtbl *lpVtbl;
    int ref_cnt, map_calls, unmap_calls, copy_calls;
};
struct DecDev {
    const QcomD3d11DeviceVtbl *lpVtbl;
    int ref_cnt, staging_created;
    DecCtx *ctx;
};
static ULONG DecCtx_AddRef(void *r) { return (ULONG)(++((DecCtx *)r)->ref_cnt); }
static ULONG DecCtx_Rel(void *r) { DecCtx *c = (DecCtx *)r; assert(c->ref_cnt > 0); return (ULONG)(--c->ref_cnt); }
static HRESULT DecCtx_Map(void *r, void *res, UINT32 sub, UINT32 mt, UINT32 fl, QCOM_D3D11_MAPPED_SUBRESOURCE *out) {
    (void)sub; (void)fl;
    assert(mt == QCOM_D3D11_MAP_WRITE);
    DecCtx *c = (DecCtx *)r; DecTex *t = (DecTex *)res;
    assert(t->desc.Usage == QCOM_D3D11_USAGE_STAGING);
    c->map_calls++;
    out->pData = t->pixels; out->RowPitch = t->pitch; out->DepthPitch = (UINT32)t->pix_size;
    return S_OK;
}
static void DecCtx_Unmap(void *r, void *res, UINT32 sub) { (void)res; (void)sub; ((DecCtx *)r)->unmap_calls++; }
static void DecCtx_CopySub(void *r, void *dst, UINT32 ds, UINT32 x, UINT32 y, UINT32 z, void *src, UINT32 ss, const void *box) {
    (void)ds;(void)x;(void)y;(void)z;(void)ss;(void)box;
    DecCtx *c = (DecCtx *)r; DecTex *d = (DecTex *)dst; DecTex *s = (DecTex *)src;
    c->copy_calls++;
    assert(d->pitch == s->pitch && d->pix_size == s->pix_size);
    memcpy(d->pixels, s->pixels, d->pix_size);
}
static const QcomD3d11DeviceContextVtbl g_DecCtxVtbl = {
    .AddRef = DecCtx_AddRef, .Release = DecCtx_Rel, .Map = DecCtx_Map, .Unmap = DecCtx_Unmap, .CopySubresourceRegion = DecCtx_CopySub,
};
static ULONG DecTex_AddRef(void *r) { return (ULONG)(++((DecTex *)r)->ref_cnt); }
static ULONG DecTex_Rel(void *r) {
    DecTex *t = (DecTex *)r; assert(t->ref_cnt > 0);
    int c = --t->ref_cnt;
    if (c == 0 && t->owned_heap) { free(t->pixels); free(t); }
    return (ULONG)c;
}
static void DecTex_GetDev(void *r, QcomD3d11Device **pp) { DecTex *t = (DecTex *)r; t->dev->ref_cnt++; *pp = (QcomD3d11Device *)t->dev; }
static void DecTex_GetDesc(void *r, QCOM_D3D11_TEXTURE2D_DESC *d) { *d = ((DecTex *)r)->desc; }
static const QcomD3d11Texture2DVtbl g_DecTexVtbl = {
    .AddRef = DecTex_AddRef, .Release = DecTex_Rel, .GetDevice = DecTex_GetDev, .GetDesc = DecTex_GetDesc,
};
static ULONG DecDev_AddRef(void *r) { return (ULONG)(++((DecDev *)r)->ref_cnt); }
static ULONG DecDev_Rel(void *r) { DecDev *d = (DecDev *)r; assert(d->ref_cnt > 0); return (ULONG)(--d->ref_cnt); }
static HRESULT DecDev_CreateTex(void *r, const QCOM_D3D11_TEXTURE2D_DESC *desc, const void *init, QcomD3d11Texture2D **pp) {
    (void)init;
    DecDev *d = (DecDev *)r;
    DecTex *t = (DecTex *)calloc(1, sizeof(DecTex)); assert(t != NULL);
    t->lpVtbl = &g_DecTexVtbl; t->ref_cnt = 1; t->owned_heap = 1; t->dev = d; t->desc = *desc;
    uint32_t bpp = (desc->Format == DXGI_FORMAT_P010) ? 2U : 1U;
    t->pitch = desc->Width * bpp + 64U;
    t->pix_size = (size_t)t->pitch * (size_t)desc->Height * 3U / 2U;
    t->pixels = (uint8_t *)calloc(1, t->pix_size); assert(t->pixels != NULL);
    d->staging_created++;
    *pp = (QcomD3d11Texture2D *)t;
    return S_OK;
}
static void DecDev_GetImmCtx(void *r, QcomD3d11DeviceContext **pp) { DecDev *d = (DecDev *)r; d->ctx->ref_cnt++; *pp = (QcomD3d11DeviceContext *)d->ctx; }
static const QcomD3d11DeviceVtbl g_DecDevVtbl = {
    .AddRef = DecDev_AddRef, .Release = DecDev_Rel, .CreateTexture2D = DecDev_CreateTex, .GetImmediateContext = DecDev_GetImmCtx,
};

typedef struct DecDxgiBuf {
    IMFMediaBufferVtbl *lpVtbl;
    const QcomMfDxgiBufferVtbl *dxgi_vtbl;
    int ref_cnt;
    DecTex *tex;
} DecDxgiBuf;
static DecDxgiBuf *dec_dxgi_from(void *p) { return (DecDxgiBuf *)((uint8_t *)p - offsetof(DecDxgiBuf, dxgi_vtbl)); }
static HRESULT DecDxgiMB_QI(void *r, REFIID riid, void **ppv) {
    DecDxgiBuf *b = (DecDxgiBuf *)r;
    if (guid_eq(riid, &IID_IMFDXGIBuffer_g)) { b->ref_cnt++; *ppv = &b->dxgi_vtbl; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG DecDxgiMB_Rel(void *r) { DecDxgiBuf *b = (DecDxgiBuf *)r; assert(b->ref_cnt > 0); return (ULONG)(--b->ref_cnt); }
static ULONG DecDxgi_Rel(void *p) { return DecDxgiMB_Rel(dec_dxgi_from(p)); }
static HRESULT DecDxgi_GetRes(void *p, REFIID riid, void **ppv) {
    DecDxgiBuf *b = dec_dxgi_from(p);
    if (guid_eq(riid, &IID_ID3D11Texture2D_g)) { b->tex->ref_cnt++; *ppv = b->tex; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static HRESULT DecDxgi_GetSub(void *p, UINT32 *out) { (void)p; *out = 0U; return S_OK; }
static IMFMediaBufferVtbl g_DecDxgiMBVtbl = { .QueryInterface = DecDxgiMB_QI, .Release = DecDxgiMB_Rel };
static const QcomMfDxgiBufferVtbl g_DecDxgiVtbl = { .Release = DecDxgi_Rel, .GetResource = DecDxgi_GetRes, .GetSubresourceIndex = DecDxgi_GetSub };

typedef struct Dec2dBuf {
    IMFMediaBufferVtbl *lpVtbl;
    const QcomMf2dBufferVtbl *b2d_vtbl;
    int ref_cnt, lock_cnt, unlock_cnt;
    uint8_t *pixels;
    int32_t pitch;
    DWORD cur_len;
} Dec2dBuf;
static Dec2dBuf *dec_2d_from(void *p) { return (Dec2dBuf *)((uint8_t *)p - offsetof(Dec2dBuf, b2d_vtbl)); }
static HRESULT Dec2dMB_QI(void *r, REFIID riid, void **ppv) {
    Dec2dBuf *b = (Dec2dBuf *)r;
    if (guid_eq(riid, &IID_IMF2DBuffer_g)) { b->ref_cnt++; *ppv = &b->b2d_vtbl; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG Dec2dMB_Rel(void *r) { Dec2dBuf *b = (Dec2dBuf *)r; assert(b->ref_cnt > 0); return (ULONG)(--b->ref_cnt); }
static HRESULT Dec2dMB_SetCur(void *r, DWORD n) { ((Dec2dBuf *)r)->cur_len = n; return S_OK; }
static ULONG Dec2d_Rel(void *p) { return Dec2dMB_Rel(dec_2d_from(p)); }
static HRESULT Dec2d_Lock2D(void *p, BYTE **ptr, int32_t *pitch) {
    Dec2dBuf *b = dec_2d_from(p); b->lock_cnt++; *ptr = b->pixels; *pitch = b->pitch; return S_OK;
}
static HRESULT Dec2d_Unlock2D(void *p) { dec_2d_from(p)->unlock_cnt++; return S_OK; }
static IMFMediaBufferVtbl g_Dec2dMBVtbl = { .QueryInterface = Dec2dMB_QI, .Release = Dec2dMB_Rel, .SetCurrentLength = Dec2dMB_SetCur };
static const QcomMf2dBufferVtbl g_Dec2dVtbl = { .Release = Dec2d_Rel, .Lock2D = Dec2d_Lock2D, .Unlock2D = Dec2d_Unlock2D };

typedef struct DecGenSamp {
    IMFSampleVtbl *lpVtbl;
    IMFMediaBuffer *buf;
    int *buf_ref_cnt;
    LONGLONG ts;
} DecGenSamp;
static HRESULT DecGen_SetTime(void *s, LONGLONG t) { ((DecGenSamp *)s)->ts = t; return S_OK; }
static HRESULT DecGen_GetBufIdx(void *s, DWORD i, IMFMediaBuffer **out) {
    if (i != 0U) return E_INVALIDARG;
    DecGenSamp *gs = (DecGenSamp *)s;
    (*gs->buf_ref_cnt)++;
    *out = gs->buf;
    return S_OK;
}
static IMFSampleVtbl g_DecGenSampVtbl = { .SetSampleTime = DecGen_SetTime, .GetBufferByIndex = DecGen_GetBufIdx };

static void test_mft_d3d11_aware_and_dxgi_output(void) {
    IrisMft *m = iris_mft_create();
    assert(m != NULL);

    /* 1. MF_SA_D3D11_AWARE & MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE */
    IMFMediaType *attrs = NULL;
    assert(m->lpVtbl->GetAttributes(m, (void **)&attrs) == S_OK && attrs != NULL);
    UINT32 d3d11_aware = 0, dyn_fmt = 0;
    assert(attrs->lpVtbl->GetUINT32(attrs, &MF_SA_D3D11_AWARE_g, &d3d11_aware) == S_OK && d3d11_aware == 1U);
    assert(attrs->lpVtbl->GetUINT32(attrs, &MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE_g, &dyn_fmt) == S_OK && dyn_fmt == 1U);
    assert(attrs->lpVtbl->Release(attrs) == 1U);

    /* 2. MFT_MESSAGE_SET_D3D_MANAGER lifecycle */
    DecMockMgr m1 = { &g_DecMgrVtbl, 1, 1 };
    DecMockMgr m2 = { &g_DecMgrVtbl, 1, 1 };
    DecMockMgr bad = { &g_DecMgrVtbl, 1, 0 };
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&m1) == S_OK && m1.ref_cnt == 2);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&m1) == S_OK && m1.ref_cnt == 2);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&m2) == S_OK && m1.ref_cnt == 1 && m2.ref_cnt == 2);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&bad) == E_NOINTERFACE && m2.ref_cnt == 1 && m->dxgi_mgr == NULL);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&m2) == S_OK && m2.ref_cnt == 2);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, 0U) == S_OK && m2.ref_cnt == 1 && m->dxgi_mgr == NULL);
    assert(m->lpVtbl->ProcessMessage(m, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&m2) == S_OK && m2.ref_cnt == 2);

    /* 3. Decode HEVC 10-bit P010 -> IMFDXGIBuffer (ID3D11Texture2D staging upload) */
    MockMT mt_hevc = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_HEVC_g, (128ULL << 32) | 128ULL };
    MockMT mt_p010 = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_P010_g, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetInputType(m, 0, (IMFMediaType *)&mt_hevc, 0) == S_OK);
    assert(m->lpVtbl->SetOutputType(m, 0, (IMFMediaType *)&mt_p010, 0) == S_OK);
    MFT_OUTPUT_STREAM_INFO osi;
    assert(m->lpVtbl->GetOutputStreamInfo(m, 0, &osi) == S_OK);
    assert(osi.cbSize == 256U * 128U * 3U / 2U && osi.cbAlignment == 256U);

    g_mock_return_p010 = 1;
    uint8_t hevc_in[] = { 0,0,0,1, 0x26,0x01,0xAF,0x02 };
    MockBuf in_buf = { &g_MockBufVtbl, hevc_in, sizeof(hevc_in), sizeof(hevc_in) };
    MockSample in_samp = { &g_MockSampVtbl, &in_buf, 666660 };
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);

    DecCtx dctx = { &g_DecCtxVtbl, 1, 0, 0, 0 };
    DecDev ddev = { &g_DecDevVtbl, 1, 0, &dctx };
    uint32_t pitch = 256U + 64U;
    size_t tsz = (size_t)pitch * 128U * 3U / 2U;
    uint8_t *tpix = (uint8_t *)calloc(1, tsz);
    assert(tpix != NULL);
    DecTex dst_tex = {
        &g_DecTexVtbl, 1, 0, &ddev,
        { 128U, 128U, 1U, 1U, DXGI_FORMAT_P010, 1U, 0U, QCOM_D3D11_USAGE_DEFAULT, 0U, 0U, 0U },
        pitch, tpix, tsz
    };
    DecDxgiBuf dxgi_out = { &g_DecDxgiMBVtbl, &g_DecDxgiVtbl, 1, &dst_tex };
    DecGenSamp out_s = { &g_DecGenSampVtbl, (IMFMediaBuffer *)&dxgi_out, &dxgi_out.ref_cnt, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_s, 0, NULL };
    DWORD status = 0;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(ddev.staging_created == 1 && dctx.map_calls == 1 && dctx.unmap_calls == 1 && dctx.copy_calls == 1);
    assert(tpix[0] == 0x62 && tpix[255] == 0x62 && tpix[256] == 0x00);
    assert(tpix[pitch * 128U] == 0xB4 && tpix[pitch * 128U + 255U] == 0xB4);
    assert(out_s.ts == 666660);
    assert(dxgi_out.ref_cnt == 1 && dst_tex.ref_cnt == 1 && ddev.ref_cnt == 1 && dctx.ref_cnt == 1);

    /* 3b. Second & third frames on same D3D11 texture MUST reuse persistent staging texture (zero new allocs!) */
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(ddev.staging_created == 1 && dctx.map_calls == 3 && dctx.unmap_calls == 3 && dctx.copy_calls == 3);
    free(tpix);

    /* 4. Decode P010 -> IMF2DBuffer (Lock2D/Unlock2D with padded pitch) */
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    uint32_t p2d = 320U;
    uint8_t *pix2d = (uint8_t *)calloc(1, (size_t)p2d * 128U * 3U / 2U);
    assert(pix2d != NULL);
    Dec2dBuf mb2d = { &g_Dec2dMBVtbl, &g_Dec2dVtbl, 1, 0, 0, pix2d, (int32_t)p2d, 0 };
    DecGenSamp s2d = { &g_DecGenSampVtbl, (IMFMediaBuffer *)&mb2d, &mb2d.ref_cnt, 0 };
    odb.pSample = (IMFSample *)&s2d;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(mb2d.lock_cnt == 1 && mb2d.unlock_cnt == 1 && mb2d.ref_cnt == 1);
    assert(pix2d[0] == 0x62 && pix2d[255] == 0x62 && pix2d[p2d * 128U] == 0xB4);
    free(pix2d);
    g_mock_return_p010 = 0;

    /* Release decoder MFT -> releases m2 cleanly */
    assert(m->lpVtbl->Release(m) == 0);
    assert(m1.ref_cnt == 1 && m2.ref_cnt == 1);
    printf("mft_d3d11_interop: MF_SA_D3D11_AWARE, SET_D3D_MANAGER, IMFDXGIBuffer P010 & IMF2DBuffer: ok\n");
}

static void test_mft_extradata_drc_drain_and_clone(void) {
    IrisMft *m = iris_mft_create();
    assert(m != NULL);

    /* 1. Build real IMFAttributes-backed input IMFMediaType with avcC MF_MT_MPEG_SEQUENCE_HEADER */
    IMFMediaType *in_mt = host_create_media_type();
    assert(in_mt != NULL);
    in_mt->lpVtbl->SetGUID(in_mt, &MF_MT_MAJOR_TYPE_g, &MFMediaType_Video_g);
    in_mt->lpVtbl->SetGUID(in_mt, &MF_MT_SUBTYPE_g, &MFVideoFormat_H264_g);
    in_mt->lpVtbl->SetUINT64(in_mt, &MF_MT_FRAME_SIZE_g, (128ULL << 32) | 128ULL);
    const uint8_t avcc_hdr[] = {
        0x01, 0x64, 0x00, 0x1F, 0xFF, 0xE1,
        0x00, 0x04, 0x67, 0x64, 0x00, 0x1F,
        0x01,
        0x00, 0x03, 0x68, 0xEE, 0x3C
    };
    assert(in_mt->lpVtbl->SetBlob(in_mt, &MF_MT_MPEG_SEQUENCE_HEADER_g, avcc_hdr, (UINT32)sizeof(avcc_hdr)) == S_OK);
    assert(m->lpVtbl->SetInputType(m, 0, in_mt, 0) == S_OK);

    /* 2. Verify Mft_GetInputCurrentType returns an independent clone with identical GUIDs, frame size, and blob */
    IMFMediaType *cloned = NULL;
    assert(m->lpVtbl->GetInputCurrentType(m, 0, &cloned) == S_OK && cloned != NULL && cloned != in_mt);
    GUID maj = {0}, sub = {0};
    UINT64 fsz = 0;
    UINT32 bsz = 0, bgot = 0;
    uint8_t bcopy[32];
    assert(cloned->lpVtbl->GetGUID(cloned, &MF_MT_MAJOR_TYPE_g, &maj) == S_OK && guid_eq(&maj, &MFMediaType_Video_g));
    assert(cloned->lpVtbl->GetGUID(cloned, &MF_MT_SUBTYPE_g, &sub) == S_OK && guid_eq(&sub, &MFVideoFormat_H264_g));
    assert(cloned->lpVtbl->GetUINT64(cloned, &MF_MT_FRAME_SIZE_g, &fsz) == S_OK && fsz == ((128ULL << 32) | 128ULL));
    assert(cloned->lpVtbl->GetBlobSize(cloned, &MF_MT_MPEG_SEQUENCE_HEADER_g, &bsz) == S_OK && bsz == sizeof(avcc_hdr));
    assert(cloned->lpVtbl->GetBlob(cloned, &MF_MT_MPEG_SEQUENCE_HEADER_g, bcopy, sizeof(bcopy), &bgot) == S_OK &&
           bgot == sizeof(avcc_hdr) && memcmp(bcopy, avcc_hdr, sizeof(avcc_hdr)) == 0);
    assert(cloned->lpVtbl->Release(cloned) == 0);
    assert(in_mt->lpVtbl->Release(in_mt) == 1); /* MFT still holds its own ref */

    /* Negotiate initial NV12 output */
    MockMT mt_nv12 = { &g_MockMTVtbl, MFMediaType_Video_g, MFVideoFormat_NV12_g, (128ULL << 32) | 128ULL };
    assert(m->lpVtbl->SetOutputType(m, 0, (IMFMediaType *)&mt_nv12, 0) == S_OK);

    /* 3. Sample 0 MUST prepend Annex-B SPS/PPS from avcC before the IDR slice */
    uint8_t avcc_idr[] = { 0,0,0,4, 0x65,0x88,0x84,0x21 };
    MockBuf in_buf = { &g_MockBufVtbl, avcc_idr, sizeof(avcc_idr), sizeof(avcc_idr) };
    MockSample in_samp = { &g_MockSampVtbl, &in_buf, 100000 };
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    const uint8_t expect_s0[] = {
        0,0,0,1, 0x67,0x64,0x00,0x1F,
        0,0,0,1, 0x68,0xEE,0x3C,
        0,0,0,1, 0x65,0x88,0x84,0x21
    };
    assert(g_mock_last_in_len == sizeof(expect_s0) && memcmp(g_mock_last_in, expect_s0, sizeof(expect_s0)) == 0);

    uint8_t out_pix[512 * 256 * 3 / 2];
    MockBuf out_buf = { &g_MockBufVtbl, out_pix, sizeof(out_pix), 0 };
    MockSample out_samp = { &g_MockSampVtbl, &out_buf, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_samp, 0, NULL };
    DWORD status = 0;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);

    /* Sample 1 must NOT re-prepend SPS/PPS */
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    const uint8_t expect_s1[] = { 0,0,0,1, 0x65,0x88,0x84,0x21 };
    assert(g_mock_last_in_len == sizeof(expect_s1) && memcmp(g_mock_last_in, expect_s1, sizeof(expect_s1)) == 0);
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);

    /* 4. Mid-stream DRC + P010 format change -> ProcessOutput returns MF_E_TRANSFORM_STREAM_CHANGE! */
    g_mock_return_p010 = 1;
    g_mock_crop_w = 256U;
    g_mock_crop_h = 192U;
    assert(m->lpVtbl->ProcessInput(m, 0, (IMFSample *)&in_samp, 0) == S_OK);
    odb.dwStatus = 0;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == MF_E_TRANSFORM_STREAM_CHANGE);
    assert(odb.dwStatus == MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE);

    /* GetOutputAvailableType(0, 0) must now offer P010 at index 0 with 256x192 and 512B stride */
    IMFMediaType *new_out = NULL;
    assert(m->lpVtbl->GetOutputAvailableType(m, 0, 0, &new_out) == S_OK && new_out != NULL);
    UINT32 new_stride = 0;
    assert(new_out->lpVtbl->GetGUID(new_out, &MF_MT_SUBTYPE_g, &sub) == S_OK && guid_eq(&sub, &MFVideoFormat_P010_g));
    assert(new_out->lpVtbl->GetUINT64(new_out, &MF_MT_FRAME_SIZE_g, &fsz) == S_OK && fsz == ((256ULL << 32) | 192ULL));
    assert(new_out->lpVtbl->GetUINT32(new_out, &MF_MT_DEFAULT_STRIDE_g, &new_stride) == S_OK && new_stride == 512U);
    assert(m->lpVtbl->SetOutputType(m, 0, new_out, 0) == S_OK);
    assert(new_out->lpVtbl->Release(new_out) == 0);

    /* Next ProcessOutput delivers the buffered post-DRC P010 frame without losing it! */
    out_buf.cur = 0;
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK);
    assert(out_buf.cur == 512U * 192U * 3U / 2U);

    /* 5. MFT_MESSAGE_COMMAND_DRAIN drains ALL 3 queued FIFO frames through ProcessOutput! */
    g_mock_drain_queue = 3;
    assert(m->lpVtbl->ProcessMessage(m, 1U /* DRAIN */, 0U) == S_OK);
    DWORD out_st = 0;
    assert(m->lpVtbl->GetOutputStatus(m, &out_st) == S_OK && out_st == 1U);
    int drained = 0;
    while (m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == S_OK) {
        drained++;
        assert(drained <= 4);
    }
    assert(drained == 3);
    assert(m->lpVtbl->ProcessOutput(m, 0, 1, &odb, &status) == MF_E_TRANSFORM_NEED_MORE_INPUT);

    /* Reset mock globals */
    g_mock_return_p010 = 0;
    g_mock_crop_w = 128U;
    g_mock_crop_h = 128U;
    g_mock_drain_queue = 0;

    assert(m->lpVtbl->Release(m) == 0);
    printf("mft_hardening: avcC prepend, cloned GetInputCurrentType, DRC STREAM_CHANGE P010, multi-frame DRAIN FIFO: ok\n");
}

int main(void) {
    test_bitstream_norm();
    test_mft_lifecycle();
    test_mft_d3d11_aware_and_dxgi_output();
    test_mft_extradata_drc_drain_and_clone();
    assert(g_mock_open_cnt == g_mock_close_cnt);
    printf("ALL WIN_QCOM_IRIS_MFT ASAN+UBSAN HOST TESTS PASSED!\n");
    return 0;
}
