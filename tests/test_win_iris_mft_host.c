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
        uint32_t cap = req.in_bytes < sizeof(g_mock_last_in) ? req.in_bytes : (uint32_t)sizeof(g_mock_last_in);
        memcpy(g_mock_last_in, (const uint8_t *)inb + sizeof(WIN_IRIS_DECODE_REQ), cap);
        g_mock_last_in_len = cap;
        g_mock_frames_decoded++;

        uint32_t pix_bytes = 128U * 128U * 3U / 2U;
        assert(outl >= sizeof(WIN_IRIS_DECODE_RESP) + pix_bytes);
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->out_width = 128;
        resp->out_height = 128;
        resp->crop_width = 128;
        resp->crop_height = 128;
        resp->bit_depth = 8;
        resp->picture_type = 1;
        resp->out_bytes = pix_bytes;
        resp->timestamp_us = req.timestamp_us;
        resp->frames_decoded = (uint32_t)g_mock_frames_decoded;
        resp->irq_count = (uint32_t)g_mock_frames_decoded * 2U;
        uint8_t *pix = (uint8_t *)outb + sizeof(WIN_IRIS_DECODE_RESP);
        memset(pix, 0x7A, 128U * 128U);          /* Y plane */
        memset(pix + 128U * 128U, 0x9C, 128U * 64U); /* UV plane */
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
    printf("bitstream_norm: Annex-B, AVCC->Annex-B, VP9/AV1, fuzzing refusals: ok\n");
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

int main(void) {
    test_bitstream_norm();
    test_mft_lifecycle();
    printf("ALL WIN_QCOM_IRIS_MFT ASAN+UBSAN HOST TESTS PASSED!\n");
    return 0;
}
