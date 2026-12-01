/*
 * test_iris_enc_d3d11va_host.c - Thorough ASan+UBSan host verification suite for P3:
 *   1. Mainline HFI Gen2 Encoder session serialization (H.264 AVC & HEVC):
 *      exact property IDs, ports, payload types, NV12 128x32 alignment validation,
 *      CBR STAGE_1 vs VBR STAGE_2, GOP, profile/level, SPS/PPS prepend, dynamic bitrate,
 *      sync-frame request, internal buffers, and NV12 -> Annex-B queue/completion flow.
 *   2. Hardware Video Encoder MFT (CLSID_QcomIrisH264Encoder, MFT_CATEGORY_VIDEO_ENCODER):
 *      COM IMFTransform negotiation (NV12 -> H.264 / HEVC), ProcessInput -> encoder IOCTLs,
 *      ProcessOutput Annex-B bitstream + MFSampleExtension_CleanPoint, flush/drain/close.
 *   3. D3D11VA Hardware Video Decoder COM Bridge (QcomIrisD3d11Va.h):
 *      ID3D11VideoDevice profile enumeration (H264_VLD_NOFGT, HEVC_VLD_MAIN, HEVC_VLD_MAIN10,
 *      VP9_VLD_PROFILE0, AV1_VLD_PROFILE0), CheckVideoDecoderFormat (NV12/P010),
 *      GetVideoDecoderConfig, QcomIrisD3d11VaCreateDecoder, and ID3D11VideoContext slice
 *      submission -> \\.\QcomIris IOCTL_IRIS_DECODE_FRAME -> NV12 output view verification.
 */
#define WIN_IRIS_MFT_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisSession.h"
#include "../mft/WinQcomIrisMft.c"

/* ============================================================================
 * Part 1: HFI Gen2 Encoder Packet Recording & Verification
 * ============================================================================ */
struct hfi_rec {
    uint32_t type;
    uint32_t port;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t size;
    uint32_t payload0;
    uint32_t payload1;
    struct qcom_iris_hfi_buffer buffer;
};

static struct hfi_rec g_sent[2048];
static unsigned g_sent_cnt = 0;
static unsigned g_alloc_cnt = 0, g_rel_cnt = 0;
static uint64_t g_next_iova = 0x40000000ULL;
static struct qcom_iris_frame g_enc_in_done[16], g_enc_out_done[16];
static unsigned g_enc_in_cnt = 0, g_enc_out_cnt = 0;

static void deliver_resp(struct qcom_iris_session *s, uint32_t type, uint32_t port, uint32_t flags) {
    uint8_t msg[256];
    struct qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, msg, sizeof(msg), s->session_id, 1U);
    qcom_iris_hfi_add(&w, type, flags, HFI_PAYLOAD_NONE, port, 0U, NULL, 0U);
    assert(qcom_iris_hfi_valid(msg, qcom_iris_hfi_size(&w)));
    qcom_iris_session_handle(s, msg);
}

static void deliver_enc_buf_done(struct qcom_iris_session *s, uint32_t buf_type, uint32_t port,
                                 uint32_t idx, uint64_t addr, uint32_t data_size, uint32_t fw_flags,
                                 uint64_t ts, uint32_t pic_type) {
    uint8_t msg[512];
    struct qcom_iris_hfi_writer w;
    struct qcom_iris_hfi_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = buf_type;
    b.index = idx;
    b.base_address = addr;
    b.data_size = data_size;
    b.flags = fw_flags;
    b.timestamp = ts;
    qcom_iris_hfi_begin(&w, msg, sizeof(msg), s->session_id, 2U);
    if (pic_type)
        qcom_iris_hfi_add(&w, HFI_PROP_PICTURE_TYPE, port, 0U, HFI_PAYLOAD_U32, 0U, &pic_type, 4U);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, port, 0U, &b, sizeof(b));
    assert(qcom_iris_hfi_valid(msg, qcom_iris_hfi_size(&w)));
    qcom_iris_session_handle(s, msg);
}

static int rec_send(void *c, const void *m, uint32_t n) {
    (void)c;
    assert(qcom_iris_hfi_valid(m, n));
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(m, NULL); p; p = qcom_iris_hfi_next(m, p)) {
        assert(g_sent_cnt < 2048U);
        struct hfi_rec *r = &g_sent[g_sent_cnt++];
        memset(r, 0, sizeof(*r));
        r->type = p->type;
        r->port = p->port;
        r->flags = p->flags;
        r->payload_info = p->payload_info;
        r->size = p->size;
        if (p->size >= sizeof(*p) + 4U) r->payload0 = p->payload[0];
        if (p->size >= sizeof(*p) + 8U) r->payload1 = p->payload[1];
        if (p->type == HFI_CMD_BUFFER && p->size >= sizeof(*p) + sizeof(r->buffer))
            memcpy(&r->buffer, p->payload, sizeof(r->buffer));
    }
    return 0;
}
static int rec_alloc(void *c, uint32_t bytes, uint64_t *addr, void **handle) {
    (void)c;
    *addr = g_next_iova;
    g_next_iova += (bytes + 4095U) & ~4095U;
    *handle = (void *)(uintptr_t)(++g_alloc_cnt);
    return 0;
}
static void rec_rel(void *c, void *h) { (void)c; (void)h; g_rel_cnt++; }
static bool rec_wait(void *c, struct qcom_iris_session *s, unsigned ms) {
    (void)c; (void)ms;
    const struct hfi_rec *last = &g_sent[g_sent_cnt - 1U];
    deliver_resp(s, last->type, last->port, HFI_FW_FLAGS_SUCCESS);
    return s->responded;
}
static void rec_sig(void *c, struct qcom_iris_session *s) { (void)c; (void)s; }
static void rec_in_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    (void)c; (void)s; g_enc_in_done[g_enc_in_cnt++] = *f;
}
static void rec_out_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    (void)c; (void)s; g_enc_out_done[g_enc_out_cnt++] = *f;
}
static void rec_sc(void *c, struct qcom_iris_session *s, const struct qcom_iris_stream_info *i) {
    (void)c; (void)s; (void)i;
}
static void rec_fail(void *c, struct qcom_iris_session *s, uint32_t e) {
    (void)c; (void)s; printf("UNEXPECTED HFI FAIL: %#x\n", e); assert(0);
}
static const struct qcom_iris_session_ops g_rec_ops = {
    NULL, rec_send, rec_alloc, rec_rel, rec_wait, rec_sig, rec_in_done, rec_out_done, rec_sc, rec_fail
};

static int find_pkt(unsigned from, uint32_t type, uint32_t port) {
    for (unsigned i = from; i < g_sent_cnt; i++) {
        if (g_sent[i].type == type && (port == ~0u || g_sent[i].port == port)) return (int)i;
    }
    return -1;
}

static void test_hfi_gen2_encoder_h264_and_hevc(void) {
    struct qcom_iris_session s;
    uint32_t hdr_id = 0, pkt_id = 0;

    /* 1. Reject VP9 encoder (SM8550 Iris v3 encoder only supports AVC & HEVC) */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 10U, true, QcomIrisCodecVp9, 4U);
    assert(qcom_iris_session_open(&s) == -22);

    /* 2. H.264 AVC Encoder: 1920x1080@60fps, CBR 12 Mbps, GOP 119, High profile, prepend SPS/PPS */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0; g_enc_in_cnt = 0; g_enc_out_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 11U, true, QcomIrisCodecH264, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    assert(g_sent_cnt == 2U);
    assert(g_sent[0].type == HFI_CMD_OPEN && g_sent[0].payload0 == 11U);
    assert(g_sent[1].type == HFI_PROP_CODEC && g_sent[1].payload0 == HFI_CODEC_ENCODE_AVC &&
           g_sent[1].payload_info == HFI_PAYLOAD_U32_ENUM);

    /* Reject bad NV12 alignments & invalid configs */
    struct qcom_iris_enc_config bad = {0};
    bad.width = 1920; bad.height = 1080; bad.stride = 1984; bad.scanline = 1088; /* stride not multiple of 128 */
    bad.profile = ~0u; bad.level = ~0u;
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);
    bad.stride = 1920; bad.scanline = 1080; /* scanline not multiple of 32 */
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);
    bad.width = 1921; bad.height = 1080; bad.stride = 0; bad.scanline = 0; /* odd width */
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);
    bad.width = 1920; bad.height = 1080; bad.bitrate_mode = 99;
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);

    /* Valid H.264 CBR config */
    struct qcom_iris_enc_config cfg = {0};
    cfg.width = 1920; cfg.height = 1080;
    cfg.stride = 0; cfg.scanline = 0; /* auto 1920 (128-aligned) x 1088 (32-aligned) */
    cfg.frame_rate = 60;
    cfg.bitrate_bps = 12000000;
    cfg.bitrate_mode = QcomIrisBitrateModeCbr;
    cfg.gop_p_frames = 119;
    cfg.profile = QcomIrisH264ProfileHigh;
    cfg.level = 14; /* H.264 Level 5.0 */
    cfg.prepend_sps_pps_to_idr = true;
    assert(qcom_iris_encoder_configure(&s, &cfg) == 0);
    assert(s.enc_stride == 1920U && s.enc_scanline == 1088U);

    uint32_t nv12_sz = 0, bs_sz = 0;
    qcom_iris_encoder_buffer_sizes(&s, &nv12_sz, &bs_sz);
    assert(nv12_sz >= 1920U * 1088U * 3U / 2U && (nv12_sz & 4095U) == 0U);
    assert(bs_sz >= 4096U && (bs_sz & 4095U) == 0U);

    unsigned b_in = g_sent_cnt;
    assert(qcom_iris_encoder_start_input(&s) == 0 && s.state == QcomIrisInputStreaming);

    /* Verify exact mainline HFI Gen2 property IDs, ports, payload types & values */
    int p_cf = find_pkt(b_in, HFI_PROP_COLOR_FORMAT, HFI_PORT_RAW);
    assert(p_cf >= 0 && g_sent[p_cf].payload0 == HFI_COLOR_FMT_NV12 && g_sent[p_cf].payload_info == HFI_PAYLOAD_U32_ENUM);

    int p_raw = find_pkt(b_in, HFI_PROP_RAW_RESOLUTION, HFI_PORT_RAW);
    assert(p_raw >= 0 && g_sent[p_raw].payload0 == ((1920U << 16) | 1080U) && g_sent[p_raw].payload_info == HFI_PAYLOAD_32_PACKED);

    int p_str = find_pkt(b_in, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(p_str >= 0 && g_sent[p_str].payload_info == HFI_PAYLOAD_64_PACKED &&
           g_sent[p_str].payload0 == ((1920U << 16) | 1088U) &&
           g_sent[p_str].payload1 == ((1920U << 16) | 544U));

    int p_br = find_pkt(b_in, HFI_PROP_TOTAL_BITRATE, ~0u);
    assert(p_br >= 0 && g_sent[p_br].payload0 == 12000000U && g_sent[p_br].payload_info == HFI_PAYLOAD_U32);

    int p_peak = find_pkt(b_in, HFI_PROP_TOTAL_PEAK_BITRATE, ~0u);
    assert(p_peak >= 0 && g_sent[p_peak].payload0 == 12000000U);

    int p_rc = find_pkt(b_in, HFI_PROP_RATE_CONTROL, HFI_PORT_BITSTREAM);
    assert(p_rc >= 0 && g_sent[p_rc].payload0 == HFI_RC_CBR_CFR && g_sent[p_rc].payload_info == HFI_PAYLOAD_U32_ENUM);

    int p_stage = find_pkt(b_in, HFI_PROP_STAGE, HFI_PORT_NONE);
    assert(p_stage >= 0 && g_sent[p_stage].payload0 == 1U); /* Mainline iris_set_stage: CBR -> STAGE_1 */

    int p_gop = find_pkt(b_in, HFI_PROP_MAX_GOP_FRAMES, ~0u);
    assert(p_gop >= 0 && g_sent[p_gop].payload0 == 119U && g_sent[p_gop].payload_info == HFI_PAYLOAD_U32);

    int p_prof = find_pkt(b_in, HFI_PROP_PROFILE, HFI_PORT_BITSTREAM);
    assert(p_prof >= 0 && g_sent[p_prof].payload0 == QcomIrisH264ProfileHigh);

    int p_lvl = find_pkt(b_in, HFI_PROP_LEVEL, HFI_PORT_BITSTREAM);
    assert(p_lvl >= 0 && g_sent[p_lvl].payload0 == 14U);

    int p_seq = find_pkt(b_in, HFI_PROP_SEQ_HEADER_MODE, HFI_PORT_BITSTREAM);
    assert(p_seq >= 0 && g_sent[p_seq].payload0 == HFI_SEQ_HEADER_PREFIX_WITH_SYNC_FRAME);

    unsigned b_out = g_sent_cnt;
    assert(qcom_iris_encoder_start_output(&s) == 0 && s.state == QcomIrisStreaming);

    int p_bsres = find_pkt(b_out, HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM);
    assert(p_bsres >= 0 && g_sent[p_bsres].payload0 == ((1920U << 16) | 1088U) &&
           g_sent[p_bsres].payload_info == HFI_PAYLOAD_32_PACKED);

    int p_fps = find_pkt(b_out, HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM);
    assert(p_fps >= 0 && g_sent[p_fps].payload0 == (60U << 16) && g_sent[p_fps].payload_info == HFI_PAYLOAD_Q16);

    /* Queue NV12 input & Annex-B output buffer, request sync frame, simulate firmware completion */
    assert(qcom_iris_encoder_request_sync_frame(&s) == 0);
    assert(g_sent[g_sent_cnt - 1U].type == HFI_PROP_REQUEST_SYNC_FRAME &&
           g_sent[g_sent_cnt - 1U].payload0 == HFI_SYNC_FRAME_REQUEST_WITH_PREFIX_SEQ_HDR);

    assert(qcom_iris_session_queue_output(&s, 0U, 0x51000000ULL, bs_sz) == 0);
    assert(g_sent[g_sent_cnt - 1U].port == HFI_PORT_BITSTREAM &&
           g_sent[g_sent_cnt - 1U].buffer.type == HFI_BUFFER_BITSTREAM);

    assert(qcom_iris_session_queue_input(&s, 0U, 0x50000000ULL, nv12_sz, 0U, nv12_sz, 16667ULL, 0U) == 0);
    assert(g_sent[g_sent_cnt - 1U].port == HFI_PORT_RAW &&
           g_sent[g_sent_cnt - 1U].buffer.type == HFI_BUFFER_RAW);

    deliver_enc_buf_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 0U, 0x50000000ULL, 0U, 0U, 16667ULL, 0U);
    deliver_enc_buf_done(&s, HFI_BUFFER_BITSTREAM, HFI_PORT_BITSTREAM, 0U, 0x51000000ULL, 4096U, 0U, 16667ULL, HFI_GEN2_PICTURE_IDR);
    assert(g_enc_in_cnt == 1U && g_enc_out_cnt == 1U);
    assert(g_enc_out_done[0].data_size == 4096U && g_enc_out_done[0].keyframe && !g_enc_out_done[0].error);

    assert(qcom_iris_session_stop(&s, true) == 0);
    assert(qcom_iris_session_stop(&s, false) == 0);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 3. HEVC Encoder: 1280x720@30fps, VBR (STAGE_2), Main profile, HEVC 32-aligned bitstream res */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 12U, true, QcomIrisCodecHevc, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    assert(g_sent[1].type == HFI_PROP_CODEC && g_sent[1].payload0 == HFI_CODEC_ENCODE_HEVC);

    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 1280; cfg.height = 720;
    cfg.frame_rate = 30;
    cfg.bitrate_bps = 180000000; /* > CABAC_MAX_BITRATE (160 Mbps) -> must clamp to 160000000 */
    cfg.bitrate_mode = QcomIrisBitrateModeVbr;
    cfg.gop_p_frames = 59;
    cfg.profile = QcomIrisHevcProfileMain;
    cfg.level = 7;
    cfg.prepend_sps_pps_to_idr = false;
    assert(qcom_iris_encoder_configure(&s, &cfg) == 0);
    assert(s.enc_stride == 1280U && s.enc_scanline == 736U); /* 720 aligned to 32 = 736 */

    b_in = g_sent_cnt;
    assert(qcom_iris_encoder_start_input(&s) == 0);
    p_br = find_pkt(b_in, HFI_PROP_TOTAL_BITRATE, ~0u);
    assert(p_br >= 0 && g_sent[p_br].payload0 == 160000000U); /* HEVC CABAC clamp verified */
    p_rc = find_pkt(b_in, HFI_PROP_RATE_CONTROL, HFI_PORT_BITSTREAM);
    assert(p_rc >= 0 && g_sent[p_rc].payload0 == HFI_RC_VBR_CFR);
    p_stage = find_pkt(b_in, HFI_PROP_STAGE, HFI_PORT_NONE);
    assert(p_stage >= 0 && g_sent[p_stage].payload0 == 2U); /* VBR -> STAGE_2 */
    p_seq = find_pkt(b_in, HFI_PROP_SEQ_HEADER_MODE, HFI_PORT_BITSTREAM);
    assert(p_seq >= 0 && g_sent[p_seq].payload0 == HFI_SEQ_HEADER_JOINED_WITH_1ST_FRAME);

    b_out = g_sent_cnt;
    assert(qcom_iris_encoder_start_output(&s) == 0);
    p_bsres = find_pkt(b_out, HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM);
    assert(p_bsres >= 0 && g_sent[p_bsres].payload0 == ((1280U << 16) | 736U)); /* HEVC 32-aligned */
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    printf("hfi_gen2_encoder: AVC & HEVC IDs/ports/payloads, 128x32 align, CBR/VBR stage, clamp, sync-frame: ok\n");
}

/* ============================================================================
 * Part 2 & 3: Mock \\.\QcomIris KMD Backend for Encoder MFT + D3D11VA Bridge
 * ============================================================================ */
static int g_m_open = 0, g_m_close = 0;
static int g_m_dec_open = 0, g_m_dec_frames = 0;
static int g_m_enc_create = 0, g_m_enc_cfg = 0, g_m_enc_submit = 0, g_m_sess_close = 0;
static uint32_t g_m_last_enc_codec = 99U, g_m_last_enc_bitrate = 0U, g_m_last_enc_fps = 0U;
static uint32_t g_m_last_enc_rc_mode = 99U, g_m_last_enc_gop = 99U, g_m_last_enc_flags = 0U;
static uint8_t  g_m_last_enc_pix_head[8];
static uint8_t  g_m_last_enc_uv_head[8];
static uint32_t g_m_last_dec_codec = 99U;
static uint8_t  g_m_last_dec_bs[128];
static uint32_t g_m_last_dec_bs_len = 0;

HANDLE mock_iris_open(void) { g_m_open++; return (HANDLE)(uintptr_t)0x5678; }
void mock_iris_close(HANDLE h) { if (h == (HANDLE)(uintptr_t)0x5678) g_m_close++; }

BOOL mock_iris_ioctl(HANDLE h, DWORD code, void *inb, DWORD inl, void *outb, DWORD outl, DWORD *ret) {
    assert(h == (HANDLE)(uintptr_t)0x5678);
    if (ret) *ret = 0;

    if (code == IOCTL_IRIS_CREATE_ENC_SESSION) {
        assert(inl >= sizeof(IRIS_ENC_CREATE_REQ) && outl >= sizeof(IRIS_ENC_CREATE_RESP));
        IRIS_ENC_CREATE_REQ req = *(const IRIS_ENC_CREATE_REQ *)inb;
        IRIS_ENC_CREATE_RESP *resp = (IRIS_ENC_CREATE_RESP *)outb;
        g_m_enc_create++;
        g_m_last_enc_codec = req.codec;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->session_handle = 2U;
        resp->aligned_stride = (req.width + 127U) & ~127U;
        resp->aligned_scanline = (req.height + 31U) & ~31U;
        resp->nv12_buf_size = (resp->aligned_stride * resp->aligned_scanline * 3U / 2U + 4095U) & ~4095U;
        resp->bitstream_buf_size = 524288U;
        if (ret) *ret = sizeof(*resp);
        return 1;
    }
    if (code == IOCTL_IRIS_ENC_CONFIGURE) {
        assert(inl >= sizeof(IRIS_ENC_CONFIG_REQ) && outl >= sizeof(IRIS_ENC_CONFIG_RESP));
        IRIS_ENC_CONFIG_REQ req = *(const IRIS_ENC_CONFIG_REQ *)inb;
        assert(req.session_handle == 2U);
        g_m_enc_cfg++;
        g_m_last_enc_bitrate = req.bitrate_bps;
        g_m_last_enc_fps = req.fps;
        g_m_last_enc_rc_mode = req.bitrate_mode;
        g_m_last_enc_gop = req.gop_p_frames;
        IRIS_ENC_CONFIG_RESP *resp = (IRIS_ENC_CONFIG_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->aligned_stride = (req.width + 127U) & ~127U;
        resp->aligned_scanline = (req.height + 31U) & ~31U;
        resp->nv12_buf_size = (resp->aligned_stride * resp->aligned_scanline * 3U / 2U + 4095U) & ~4095U;
        resp->bitstream_buf_size = 524288U;
        if (ret) *ret = sizeof(*resp);
        return 1;
    }
    if (code == IOCTL_IRIS_ENC_SUBMIT_FRAME) {
        assert(inl >= sizeof(IRIS_ENC_SUBMIT_REQ));
        IRIS_ENC_SUBMIT_REQ req = *(const IRIS_ENC_SUBMIT_REQ *)inb;
        assert(req.session_handle == 2U && req.in_bytes > 0U);
        assert(inl >= sizeof(IRIS_ENC_SUBMIT_REQ) + req.in_bytes);
        g_m_enc_submit++;
        g_m_last_enc_flags = req.flags;
        const uint8_t *pix = (const uint8_t *)inb + sizeof(IRIS_ENC_SUBMIT_REQ);
        if (req.in_bytes >= 8U) memcpy(g_m_last_enc_pix_head, pix, 8U);
        if (req.in_stride && req.in_scanline &&
            (size_t)req.in_stride * (size_t)req.in_scanline + 8U <= req.in_bytes) {
            memcpy(g_m_last_enc_uv_head, pix + (size_t)req.in_stride * (size_t)req.in_scanline, 8U);
        }
        static const uint8_t kAnnexB_H264[] = { 0,0,0,1, 0x67,0x64,0x00,0x1F, 0,0,0,1, 0x68,0xEE,0x3C, 0,0,0,1, 0x65,0x88,0x80 };
        static const uint8_t kAnnexB_HEVC[] = { 0,0,0,1, 0x40,0x01, 0,0,0,1, 0x42,0x01, 0,0,0,1, 0x26,0x01,0xAF };
        const uint8_t *bs = (g_m_last_enc_codec == IRIS_CODEC_HEVC) ? kAnnexB_HEVC : kAnnexB_H264;
        uint32_t bs_len = (g_m_last_enc_codec == IRIS_CODEC_HEVC) ? (uint32_t)sizeof(kAnnexB_HEVC) : (uint32_t)sizeof(kAnnexB_H264);
        assert(outl >= sizeof(IRIS_ENC_SUBMIT_RESP) + bs_len);
        IRIS_ENC_SUBMIT_RESP *resp = (IRIS_ENC_SUBMIT_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->out_bytes = bs_len;
        resp->picture_type = HFI_GEN2_PICTURE_IDR;
        resp->is_keyframe = 1U;
        resp->timestamp_us = req.timestamp_us;
        resp->frames_encoded = (uint32_t)g_m_enc_submit;
        resp->irq_count = (uint32_t)g_m_enc_submit * 2U;
        memcpy((uint8_t *)outb + sizeof(IRIS_ENC_SUBMIT_RESP), bs, bs_len);
        if (ret) *ret = (DWORD)(sizeof(*resp) + bs_len);
        return 1;
    }
    if (code == IOCTL_IRIS_OPEN_SESSION) {
        assert(inl >= sizeof(WIN_IRIS_OPEN_REQ) && outl >= sizeof(WIN_IRIS_OPEN_RESP));
        WIN_IRIS_OPEN_REQ req = *(const WIN_IRIS_OPEN_REQ *)inb;
        WIN_IRIS_OPEN_RESP *resp = (WIN_IRIS_OPEN_RESP *)outb;
        g_m_dec_open++;
        g_m_last_dec_codec = req.codec;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->session_handle = 1U;
        resp->output_width = (req.coded_width + 127U) & ~127U;
        resp->output_height = (req.coded_height + 31U) & ~31U;
        resp->output_size = resp->output_width * resp->output_height * 3U / 2U;
        if (ret) *ret = sizeof(*resp);
        return 1;
    }
    if (code == IOCTL_IRIS_DECODE_FRAME) {
        assert(inl >= sizeof(WIN_IRIS_DECODE_REQ));
        WIN_IRIS_DECODE_REQ req = *(const WIN_IRIS_DECODE_REQ *)inb;
        assert(req.session_handle == 1U && inl >= sizeof(WIN_IRIS_DECODE_REQ) + req.in_bytes);
        uint32_t cap = req.in_bytes < sizeof(g_m_last_dec_bs) ? req.in_bytes : (uint32_t)sizeof(g_m_last_dec_bs);
        memcpy(g_m_last_dec_bs, (const uint8_t *)inb + sizeof(WIN_IRIS_DECODE_REQ), cap);
        g_m_last_dec_bs_len = cap;
        g_m_dec_frames++;
        uint32_t pix = 128U * 128U * 3U / 2U;
        assert(outl >= sizeof(WIN_IRIS_DECODE_RESP) + pix);
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->out_width = 128U;
        resp->out_height = 128U;
        resp->crop_width = 128U;
        resp->crop_height = 128U;
        resp->bit_depth = 8U;
        resp->picture_type = HFI_GEN2_PICTURE_IDR;
        resp->out_bytes = pix;
        resp->timestamp_us = req.timestamp_us;
        resp->frames_decoded = (uint32_t)g_m_dec_frames;
        resp->irq_count = (uint32_t)g_m_dec_frames * 2U;
        uint8_t *dst = (uint8_t *)outb + sizeof(WIN_IRIS_DECODE_RESP);
        memset(dst, 0x55, 128U * 128U);
        memset(dst + 128U * 128U, 0xAA, 128U * 64U);
        if (ret) *ret = (DWORD)(sizeof(*resp) + pix);
        return 1;
    }
    if (code == IOCTL_IRIS_FLUSH_DRAIN) return 1;
    if (code == IOCTL_IRIS_CLOSE_SESSION) { g_m_sess_close++; return 1; }
    return 0;
}

/* ---- Minimal Mock IMFMediaType / IMFSample / IMFMediaBuffer ---- */
typedef struct {
    IMFAttributesVtbl *lpVtbl;
    GUID major, sub;
    uint64_t frame_size, frame_rate;
    uint32_t bitrate, stride, profile;
} MockEncMT;

static HRESULT MT_GetGUID(void *s, REFGUID k, GUID *out) {
    MockEncMT *m = (MockEncMT *)s;
    if (guid_eq(k, &MF_MT_MAJOR_TYPE_g)) { *out = m->major; return S_OK; }
    if (guid_eq(k, &MF_MT_SUBTYPE_g))    { *out = m->sub;   return S_OK; }
    return E_FAIL;
}
static HRESULT MT_GetU64(void *s, REFGUID k, UINT64 *out) {
    MockEncMT *m = (MockEncMT *)s;
    if (guid_eq(k, &MF_MT_FRAME_SIZE_g) && m->frame_size) { *out = m->frame_size; return S_OK; }
    if (guid_eq(k, &MF_MT_FRAME_RATE_g) && m->frame_rate) { *out = m->frame_rate; return S_OK; }
    return E_FAIL;
}
static HRESULT MT_GetU32(void *s, REFGUID k, UINT32 *out) {
    MockEncMT *m = (MockEncMT *)s;
    if (guid_eq(k, &MF_MT_AVG_BITRATE_g) && m->bitrate)    { *out = m->bitrate; return S_OK; }
    if (guid_eq(k, &MF_MT_DEFAULT_STRIDE_g) && m->stride)  { *out = m->stride;  return S_OK; }
    if (guid_eq(k, &MF_MT_MPEG2_PROFILE_g) && m->profile)  { *out = m->profile; return S_OK; }
    return E_FAIL;
}
static IMFAttributesVtbl g_EncMTVtbl = { .GetGUID = MT_GetGUID, .GetUINT64 = MT_GetU64, .GetUINT32 = MT_GetU32 };

typedef struct { IMFMediaBufferVtbl *lpVtbl; uint8_t *data; DWORD cap, cur; } MockBuf;
static ULONG MB_Rel(void *s) { (void)s; return 1; }
static HRESULT MB_Lock(void *s, BYTE **p, DWORD *mx, DWORD *cu) {
    MockBuf *b = (MockBuf *)s; *p = b->data; if (mx) *mx = b->cap; if (cu) *cu = b->cur; return S_OK;
}
static HRESULT MB_Unlock(void *s) { (void)s; return S_OK; }
static HRESULT MB_SetCur(void *s, DWORD n) { ((MockBuf *)s)->cur = n; return S_OK; }
static IMFMediaBufferVtbl g_MBVtbl = { .Release = MB_Rel, .Lock = MB_Lock, .Unlock = MB_Unlock, .SetCurrentLength = MB_SetCur };

typedef struct { IMFSampleVtbl *lpVtbl; MockBuf *buf; LONGLONG ts; uint32_t clean_point; } MockSamp;
static HRESULT MS_SetU32(void *s, REFGUID k, UINT32 v) {
    if (guid_eq(k, &MFSampleExtension_CleanPoint_g)) { ((MockSamp *)s)->clean_point = v; return S_OK; }
    return S_OK;
}
static HRESULT MS_GetTime(void *s, LONGLONG *t) { *t = ((MockSamp *)s)->ts; return S_OK; }
static HRESULT MS_SetTime(void *s, LONGLONG t)  { ((MockSamp *)s)->ts = t; return S_OK; }
static HRESULT MS_Conv(void *s, IMFMediaBuffer **out) { *out = (IMFMediaBuffer *)((MockSamp *)s)->buf; return S_OK; }
static IMFSampleVtbl g_MSVtbl = {
    .SetUINT32 = MS_SetU32, .GetSampleTime = MS_GetTime, .SetSampleTime = MS_SetTime, .ConvertToContiguousBuffer = MS_Conv
};

static void test_encoder_mft_h264_and_hevc(void) {
    IrisEncMft *enc = iris_enc_mft_create();
    assert(enc != NULL);
    void *qi = NULL;
    assert(enc->lpVtbl->QueryInterface((IrisMft *)enc, &IID_IMFTransform_g, &qi) == S_OK && qi == enc);
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 1);

    /* Reject invalid output subtype (NV12) and invalid input subtype (H264) */
    MockEncMT mt_nv12 = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_NV12_g, (128ULL << 32) | 128ULL, (60ULL << 32) | 1ULL, 0, 128, 0 };
    MockEncMT mt_h264 = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_H264_g, (128ULL << 32) | 128ULL, (60ULL << 32) | 1ULL, 6000000, 0, 100 };
    MockEncMT mt_hevc = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_HEVC_g, (128ULL << 32) | 128ULL, (30ULL << 32) | 1ULL, 4000000, 0, 1 };

    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_nv12, 0) == MF_E_INVALIDMEDIATYPE);
    assert(enc->lpVtbl->SetInputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_h264, 0) == MF_E_INVALIDMEDIATYPE);

    /* Negotiate output H.264 first, then NV12 input */
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_h264, 0) == S_OK);
    assert(enc->lpVtbl->SetInputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_nv12, 0) == S_OK);

    uint8_t nv12_raw[128 * 128 * 3 / 2];
    memset(nv12_raw, 0x40, 128 * 128);
    memset(nv12_raw + 128 * 128, 0x80, 128 * 64);
    MockBuf in_buf = { &g_MBVtbl, nv12_raw, sizeof(nv12_raw), sizeof(nv12_raw) };
    MockSamp in_s  = { &g_MSVtbl, &in_buf, 166670, 0 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&in_s, 0) == S_OK);
    assert(g_m_enc_create == 1 && g_m_enc_cfg == 1 && g_m_enc_submit == 1);
    assert(g_m_last_enc_codec == IRIS_CODEC_H264 && g_m_last_enc_bitrate == 6000000U && g_m_last_enc_fps == 60U);

    uint8_t out_bs[256];
    memset(out_bs, 0, sizeof(out_bs));
    MockBuf out_buf = { &g_MBVtbl, out_bs, sizeof(out_bs), 0 };
    MockSamp out_s  = { &g_MSVtbl, &out_buf, 0, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_s, 0, NULL };
    DWORD status = 0;
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);
    assert(out_buf.cur == 22U && out_bs[0] == 0 && out_bs[1] == 0 && out_bs[2] == 0 && out_bs[3] == 1 && out_bs[4] == 0x67);
    assert(out_s.clean_point == 1U && out_s.ts == 166670);

    /* Reconfigure to HEVC and encode one frame */
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_hevc, 0) == S_OK);
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&in_s, 0) == S_OK);
    assert(g_m_last_enc_codec == IRIS_CODEC_HEVC && g_m_last_enc_bitrate == 4000000U);
    out_buf.cur = 0; out_s.clean_point = 0;
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);
    assert(out_buf.cur == 19U && out_bs[4] == 0x40 && out_s.clean_point == 1U);

    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, 0, 0) == S_OK);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, 1, 0) == S_OK);
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 0);
    printf("encoder_mft: COM IMFTransform NV12 -> H.264/HEVC Annex-B, CleanPoint, flush/drain: ok\n");
}

static void test_d3d11va_bridge(void) {
    QcomIrisD3d11VideoDevice *vdev = NULL;
    assert(QcomIrisD3d11VaCreateVideoDevice(&vdev) == S_OK && vdev != NULL);

    void *qi = NULL;
    assert(vdev->lpVtbl->QueryInterface(vdev, &IID_ID3D11VideoDevice_g, &qi) == S_OK && qi == vdev);
    assert(vdev->lpVtbl->Release(vdev) == 1);

    /* Verify profile enumeration */
    UINT32 cnt = vdev->lpVtbl->GetVideoDecoderProfileCount(vdev);
    assert(cnt == 5U);
    GUID p0, p1, p2, p3, p4;
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 0, &p0) == S_OK && guid_eq(&p0, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 1, &p1) == S_OK && guid_eq(&p1, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 2, &p2) == S_OK && guid_eq(&p2, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 3, &p3) == S_OK && guid_eq(&p3, &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 4, &p4) == S_OK && guid_eq(&p4, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 5, &p0) == E_INVALIDARG);

    /* Verify format support (NV12 vs P010) */
    BOOL sup = 0;
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 0);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g,  DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, 999U, &sup) == S_OK && sup == 0);

    /* Query config & create H.264 VLD decoder */
    QCOM_D3D11_VIDEO_DECODER_DESC desc = { D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, 128U, 128U, DXGI_FORMAT_NV12 };
    UINT32 cfg_cnt = 0;
    assert(vdev->lpVtbl->GetVideoDecoderConfigCount(vdev, &desc, &cfg_cnt) == S_OK && cfg_cnt == 1U);
    QCOM_D3D11_VIDEO_DECODER_CONFIG cfg;
    assert(vdev->lpVtbl->GetVideoDecoderConfig(vdev, &desc, 0U, &cfg) == S_OK && cfg.ConfigBitstreamRaw == 2U);

    QcomIrisD3d11VideoDecoder *dec = NULL;
    assert(QcomIrisD3d11VaCreateDecoder(vdev, &desc, &cfg, &dec) == S_OK && dec != NULL);
    assert(g_m_dec_open == 1 && g_m_last_dec_codec == IRIS_CODEC_H264);

    QCOM_D3D11_VIDEO_DECODER_DESC got_desc;
    QCOM_D3D11_VIDEO_DECODER_CONFIG got_cfg;
    assert(dec->lpVtbl->GetCreationParameters(dec, &got_desc, &got_cfg) == S_OK);
    assert(guid_eq(&got_desc.Guid, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g) && got_cfg.ConfigBitstreamRaw == 2U);

    /* Create VideoContext & OutputView, submit AVCC slice -> Annex-B -> NV12 frame! */
    QcomIrisD3d11VideoContext *vctx = NULL;
    assert(QcomIrisD3d11VaCreateVideoContext(vdev, &vctx) == S_OK && vctx != NULL);
    QcomIrisD3d11OutputView *view = NULL;
    assert(QcomIrisD3d11VaCreateOutputView(&view) == S_OK && view != NULL);

    assert(vctx->lpVtbl->DecoderBeginFrame(vctx, dec, view, 0U, NULL) == S_OK);
    UINT32 bsz = 0; void *bptr = NULL;
    assert(vctx->lpVtbl->GetDecoderBuffer(vctx, dec, QCOM_D3D11_VDB_BITSTREAM, &bsz, &bptr) == S_OK && bptr != NULL);
    const uint8_t avcc_slice[] = { 0,0,0,5, 0x65, 0x88, 0x84, 0x21, 0xA0 };
    memcpy(bptr, avcc_slice, sizeof(avcc_slice));
    assert(vctx->lpVtbl->ReleaseDecoderBuffer(vctx, dec, QCOM_D3D11_VDB_BITSTREAM) == S_OK);

    QCOM_D3D11_VIDEO_DECODER_BUFFER_DESC bdesc;
    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.BufferType = QCOM_D3D11_VDB_BITSTREAM;
    bdesc.DataOffset = 0U;
    bdesc.DataSize   = (UINT32)sizeof(avcc_slice);
    assert(vctx->lpVtbl->SubmitDecoderBuffers(vctx, dec, 1U, &bdesc) == S_OK);
    assert(vctx->lpVtbl->DecoderEndFrame(vctx, dec) == S_OK);

    assert(g_m_dec_frames == 1);
    assert(g_m_last_dec_bs_len == 9U && g_m_last_dec_bs[0] == 0 && g_m_last_dec_bs[1] == 0 &&
           g_m_last_dec_bs[2] == 0 && g_m_last_dec_bs[3] == 1 && g_m_last_dec_bs[4] == 0x65);
    assert(view->frame_ready == 1 && view->format == DXGI_FORMAT_NV12 && view->pixel_len == 128U * 128U * 3U / 2U);
    assert(view->pixels[0] == 0x55 && view->pixels[128U * 128U] == 0xAA);

    /* Also test HEVC VLD Main decoder creation & slice submission */
    QCOM_D3D11_VIDEO_DECODER_DESC hdesc = { D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g, 1920U, 1080U, DXGI_FORMAT_NV12 };
    QcomIrisD3d11VideoDecoder *hdec = NULL;
    assert(vdev->lpVtbl->CreateVideoDecoder(vdev, &hdesc, &cfg, &hdec) == S_OK && hdec != NULL);
    assert(g_m_last_dec_codec == IRIS_CODEC_HEVC);

    assert(vctx->lpVtbl->DecoderBeginFrame(vctx, hdec, view, 0U, NULL) == S_OK);
    assert(vctx->lpVtbl->GetDecoderBuffer(vctx, hdec, QCOM_D3D11_VDB_BITSTREAM, &bsz, &bptr) == S_OK);
    const uint8_t hevc_slice[] = { 0,0,0,1, 0x26, 0x01, 0xAF, 0x02 };
    memcpy(bptr, hevc_slice, sizeof(hevc_slice));
    bdesc.DataSize = (UINT32)sizeof(hevc_slice);
    assert(vctx->lpVtbl->SubmitDecoderBuffers(vctx, hdec, 1U, &bdesc) == S_OK);
    assert(vctx->lpVtbl->DecoderEndFrame(vctx, hdec) == S_OK);
    assert(g_m_dec_frames == 2 && g_m_last_dec_bs[4] == 0x26);

    assert(QcomIrisD3d11VaReleaseOutputView(view) == S_OK);
    assert(hdec->lpVtbl->Release(hdec) == 0);
    assert(dec->lpVtbl->Release(dec) == 0);
    assert(vctx->lpVtbl->Release(vctx) == 0);
    assert(vdev->lpVtbl->Release(vdev) == 0);
    printf("d3d11va_bridge: 5 DXVA2/D3D11 profiles, NV12/P010 check, H.264/HEVC VLD slice decode: ok\n");
}

static void test_encoder_codecapi_and_iyuv(void) {
    /* Verify ABI-exact VARIANT size (16B on 32-bit, 24B on 64-bit) */
    assert(sizeof(IRIS_VARIANT) == (sizeof(void *) == 8U ? 24U : 16U));

    IrisEncMft *enc = iris_enc_mft_create();
    assert(enc != NULL);

    /* QueryInterface for ICodecAPI & verify COM identity (QI(IUnknown) matches IMFTransform) */
    struct { const ICodecAPIVtbl *lpVtbl; } *capi = NULL;
    assert(enc->lpVtbl->QueryInterface((IrisMft *)enc, &IID_ICodecAPI_g, (void **)&capi) == S_OK && capi != NULL);
    void *unk1 = NULL, *unk2 = NULL;
    assert(enc->lpVtbl->QueryInterface((IrisMft *)enc, &IID_IUnknown_g, &unk1) == S_OK);
    assert(capi->lpVtbl->QueryInterface(capi, &IID_IUnknown_g, &unk2) == S_OK);
    assert(unk1 == unk2 && unk1 == (void *)enc);
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 3);
    assert(capi->lpVtbl->Release(capi) == 2);

    /* IsSupported / IsModifiable / GetParameterRange / GetDefaultValue */
    assert(capi->lpVtbl->IsSupported(capi, &CODECAPI_AVEncCommonRateControlMode_g) == S_OK);
    assert(capi->lpVtbl->IsSupported(capi, &CODECAPI_AVEncCommonMeanBitRate_g) == S_OK);
    assert(capi->lpVtbl->IsSupported(capi, &CODECAPI_AVEncMPVGOPSize_g) == S_OK);
    assert(capi->lpVtbl->IsSupported(capi, &CODECAPI_AVEncVideoForceKeyFrame_g) == S_OK);
    assert(capi->lpVtbl->IsSupported(capi, &CODECAPI_AVLowLatencyMode_g) == S_OK);
    assert(capi->lpVtbl->IsSupported(capi, &MFMediaType_Video_g) == E_NOTIMPL);
    assert(capi->lpVtbl->IsModifiable(capi, &CODECAPI_AVEncCommonMeanBitRate_g) == S_OK);

    IRIS_VARIANT vmin, vmax, vstep, vval;
    assert(capi->lpVtbl->GetParameterRange(capi, &CODECAPI_AVEncCommonMeanBitRate_g, &vmin, &vmax, &vstep) == S_OK);
    assert(vmin.vt == IRIS_VT_UI4 && vmin.u.ulVal == 100000U && vmax.u.ulVal == 100000000U);
    assert(capi->lpVtbl->GetDefaultValue(capi, &CODECAPI_AVLowLatencyMode_g, &vval) == S_OK);
    assert(vval.vt == IRIS_VT_BOOL && vval.u.boolVal == (int16_t)-1);

    /* Configure CBR, 12 Mbps, GOP=30 (29 P-frames), Quality=85, ForceKeyFrame=1 via ICodecAPI */
    var_set_ui4(&vval, 0U /* CBR */);
    assert(capi->lpVtbl->SetValue(capi, &CODECAPI_AVEncCommonRateControlMode_g, &vval) == S_OK);
    var_set_ui4(&vval, 12000000U);
    assert(capi->lpVtbl->SetValue(capi, &CODECAPI_AVEncCommonMeanBitRate_g, &vval) == S_OK);
    var_set_ui4(&vval, 30U);
    assert(capi->lpVtbl->SetValue(capi, &CODECAPI_AVEncMPVGOPSize_g, &vval) == S_OK);
    var_set_ui4(&vval, 85U);
    assert(capi->lpVtbl->SetValue(capi, &CODECAPI_AVEncCommonQuality_g, &vval) == S_OK);
    var_set_ui4(&vval, 1U);
    assert(capi->lpVtbl->SetValueWithNotify(capi, &CODECAPI_AVEncVideoForceKeyFrame_g, &vval, NULL, NULL) == S_OK);

    assert(capi->lpVtbl->GetValue(capi, &CODECAPI_AVEncCommonMeanBitRate_g, &vval) == S_OK && vval.u.ulVal == 12000000U);
    assert(capi->lpVtbl->GetValue(capi, &CODECAPI_AVEncCommonQuality_g, &vval) == S_OK && vval.u.ulVal == 85U);
    assert(capi->lpVtbl->GetValue(capi, &CODECAPI_AVEncMPVGOPSize_g, &vval) == S_OK && vval.u.ulVal == 30U);

    /* Test IYUV planar -> NV12 interleaved UV auto-conversion + FORCE_KEYFRAME flag delivery */
    MockEncMT mt_iyuv = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_IYUV_g, (128ULL << 32) | 128ULL, (30ULL << 32) | 1ULL, 0, 128, 0 };
    MockEncMT mt_h264 = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_H264_g, (128ULL << 32) | 128ULL, (30ULL << 32) | 1ULL, 0, 0, 100 };
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_h264, 0) == S_OK);
    assert(enc->lpVtbl->SetInputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_iyuv, 0) == S_OK);

    /* Reject truncated planar buffer cleanly (OOB safety) */
    uint8_t short_buf[64] = {0};
    MockBuf bad_buf = { &g_MBVtbl, short_buf, sizeof(short_buf), sizeof(short_buf) };
    MockSamp bad_s  = { &g_MSVtbl, &bad_buf, 0, 0 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&bad_s, 0) == E_INVALIDARG);

    /* Valid 128x128 IYUV frame: Y=0x11, U=0x22, V=0x33 -> NV12 UV must interleave 22,33,22,33 */
    uint8_t iyuv[128 * 128 + 64 * 64 + 64 * 64];
    memset(iyuv, 0x11, 128 * 128);
    memset(iyuv + 128 * 128, 0x22, 64 * 64);
    memset(iyuv + 128 * 128 + 64 * 64, 0x33, 64 * 64);
    MockBuf in_buf = { &g_MBVtbl, iyuv, sizeof(iyuv), sizeof(iyuv) };
    MockSamp in_s  = { &g_MSVtbl, &in_buf, 333330, 0 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&in_s, 0) == S_OK);
    assert(g_m_last_enc_rc_mode == IRIS_ENC_RC_CBR && g_m_last_enc_bitrate == 12000000U && g_m_last_enc_gop == 29U);
    assert(g_m_last_enc_flags == IRIS_ENC_FLAG_FORCE_KEYFRAME);
    assert(g_m_last_enc_pix_head[0] == 0x11 && g_m_last_enc_pix_head[7] == 0x11);
    assert(g_m_last_enc_uv_head[0] == 0x22 && g_m_last_enc_uv_head[1] == 0x33 &&
           g_m_last_enc_uv_head[2] == 0x22 && g_m_last_enc_uv_head[3] == 0x33);

    /* Consume output & verify FORCE_KEYFRAME auto-clears on next frame */
    uint8_t out_bs[256] = {0};
    MockBuf out_buf = { &g_MBVtbl, out_bs, sizeof(out_bs), 0 };
    MockSamp out_s  = { &g_MSVtbl, &out_buf, 0, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_s, 0, NULL };
    DWORD status = 0;
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);

    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&in_s, 0) == S_OK);
    assert(g_m_last_enc_flags == 0U);
    assert(capi->lpVtbl->SetAllDefaults(capi) == S_OK);
    assert(capi->lpVtbl->GetValue(capi, &CODECAPI_AVEncCommonMeanBitRate_g, &vval) == S_OK && vval.u.ulVal == 8000000U);

    assert(capi->lpVtbl->Release(capi) == 1);
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 0);
    printf("encoder_codecapi_iyuv: ICodecAPI (CBR/bitrate/GOP/quality/ForceKeyFrame), IYUV->NV12 & OOB guard: ok\n");
}

int main(void) {
    test_hfi_gen2_encoder_h264_and_hevc();
    test_encoder_mft_h264_and_hevc();
    test_encoder_codecapi_and_iyuv();
    test_d3d11va_bridge();
    assert(g_m_open == g_m_close);
    printf("ALL P3 IRIS ENCODER + D3D11VA ASAN+UBSAN HOST TESTS PASSED!\n");
    return 0;
}
