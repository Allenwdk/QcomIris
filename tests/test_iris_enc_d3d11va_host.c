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
#include "iris_out_fifo.h"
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
static struct qcom_iris_stream_info g_last_sc;
static unsigned g_sc_cnt = 0;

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
    (void)c; (void)s;
    g_last_sc = *i;
    g_sc_cnt++;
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

    /* 4. Reject 10-bit P010 on H.264 encode cleanly (-EINVAL) */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 13U, true, QcomIrisCodecH264, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 1920; cfg.height = 1080; cfg.profile = ~0u; cfg.level = ~0u; cfg.is_p010 = true;
    assert(qcom_iris_encoder_configure(&s, &cfg) == -22);
    assert(!s.enc_is_p010);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 5. 10-bit P010 HEVC Main10 Encoder: 1920x1080, 256-byte aligned stride, HFI_COLOR_FMT_P010, BIT_DEPTH_10 */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 14U, true, QcomIrisCodecHevc, 4U);
    assert(qcom_iris_session_open(&s) == 0);

    /* Compare 8-bit vs 10-bit internal buffer sizing */
    struct qcom_iris_enc_config cfg8 = {0};
    cfg8.width = 1920; cfg8.height = 1080; cfg8.profile = QcomIrisHevcProfileMain; cfg8.level = ~0u;
    assert(qcom_iris_encoder_configure(&s, &cfg8) == 0 && !s.enc_is_p010);
    uint32_t in8 = 0, out8 = 0;
    qcom_iris_encoder_buffer_sizes(&s, &in8, &out8);
    struct qcom_iris_buffer_query q8 = {
        .encoder = true, .codec = QcomIrisCodecHevc,
        .src_width = 1920, .src_height = 1088, .dst_width = 1920, .dst_height = 1088,
        .crop_width = 1920, .crop_height = 1080, .num_vpp_pipe = 4, .ten_bit = false,
        .max_mbpf = (8192 * 4352) / 256, .stage = 2, .frame_rc = 1,
    };
    struct qcom_iris_buffer_query q10 = q8;
    q10.ten_bit = true;
    assert(qcom_iris_buffer_size(&q10, QcomIrisBufLine) > qcom_iris_buffer_size(&q8, QcomIrisBufLine));
    assert(qcom_iris_buffer_size(&q10, QcomIrisBufScratch2) > qcom_iris_buffer_size(&q8, QcomIrisBufScratch2));
    assert(qcom_iris_buffer_size(&q10, QcomIrisBufOutput) > qcom_iris_buffer_size(&q8, QcomIrisBufOutput));

    /* Reject 128B-only (non-256B) stride and too-small stride on P010 */
    memset(&bad, 0, sizeof(bad));
    bad.width = 1920; bad.height = 1080; bad.profile = ~0u; bad.level = ~0u; bad.is_p010 = true;
    bad.stride = 3968; /* multiple of 128 but NOT 256 */
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);
    assert(!s.enc_is_p010); /* failed configure must not corrupt enc_is_p010 */
    bad.stride = 2048; /* < width * 2 (3840) */
    assert(qcom_iris_encoder_configure(&s, &bad) == -22);

    /* Configure via is_p010 = true with default profile -> auto Main10 + 3840x1088 (256x32 aligned) */
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 1920; cfg.height = 1080;
    cfg.frame_rate = 60;
    cfg.bitrate_bps = 25000000;
    cfg.bitrate_mode = QcomIrisBitrateModeVbr;
    cfg.gop_p_frames = 119;
    cfg.profile = ~0u;
    cfg.level = 8; /* HEVC Level 5.1 */
    cfg.prepend_sps_pps_to_idr = true;
    cfg.is_p010 = true;
    assert(qcom_iris_encoder_configure(&s, &cfg) == 0);
    assert(s.enc_is_p010);
    assert(s.enc_stride == 3840U && s.enc_scanline == 1088U);
    assert(s.caps[QcomIrisCapProfileHevc].value == QcomIrisHevcProfileMain10);
    assert(s.caps[QcomIrisCapBitDepth].value == ((10u << 16) | 10u));

    /* Also verify explicit 256B-aligned padded stride >= width*2 works */
    assert(qcom_iris_encoder_set_format(&s, 1920, 1080, 4096, 1088, 60) == 0);
    assert(s.enc_stride == 4096U);
    assert(qcom_iris_encoder_set_format(&s, 1920, 1080, 3840, 1088, 60) == 0);

    uint32_t p010_in = 0, p010_out = 0;
    qcom_iris_encoder_buffer_sizes(&s, &p010_in, &p010_out);
    assert(p010_in == ((3840U * 1088U + 3840U * 544U + 4095U) & ~4095U));
    assert(p010_in == in8 * 2U);
    assert(p010_out > out8 && (p010_out & 4095U) == 0U);

    b_in = g_sent_cnt;
    assert(qcom_iris_encoder_start_input(&s) == 0 && s.state == QcomIrisInputStreaming);
    p_cf = find_pkt(b_in, HFI_PROP_COLOR_FORMAT, HFI_PORT_RAW);
    assert(p_cf >= 0 && g_sent[p_cf].payload0 == HFI_COLOR_FMT_P010 && g_sent[p_cf].payload_info == HFI_PAYLOAD_U32_ENUM);
    p_str = find_pkt(b_in, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(p_str >= 0 && g_sent[p_str].payload0 == ((3840U << 16) | 1088U) &&
           g_sent[p_str].payload1 == ((3840U << 16) | 544U));
    int p_bd = find_pkt(b_in, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_PORT_BITSTREAM);
    assert(p_bd >= 0 && g_sent[p_bd].payload0 == ((10U << 16) | 10U) && g_sent[p_bd].payload_info == HFI_PAYLOAD_U32);
    p_prof = find_pkt(b_in, HFI_PROP_PROFILE, HFI_PORT_BITSTREAM);
    assert(p_prof >= 0 && g_sent[p_prof].payload0 == QcomIrisHevcProfileMain10);

    assert(qcom_iris_encoder_start_output(&s) == 0 && s.state == QcomIrisStreaming);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 6. Configuring HEVC with profile == Main10 (without is_p010 flag) also auto-enables P010 */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 15U, true, QcomIrisCodecHevc, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 320; cfg.height = 180; cfg.profile = QcomIrisHevcProfileMain10; cfg.level = ~0u;
    assert(qcom_iris_encoder_configure(&s, &cfg) == 0);
    assert(s.enc_is_p010 && s.enc_stride == 768U && s.enc_scanline == 192U); /* ALIGN_UP(640,256)=768, ALIGN_UP(180,32)=192 */
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    printf("hfi_gen2_encoder: AVC & HEVC Main/Main10 (NV12+P010), 256x32 align, CBR/VBR stage, clamp, sync-frame: ok\n");
}

/* ============================================================================
 * Part 2 & 3: Mock \\.\QcomIris KMD Backend for Encoder MFT + D3D11VA Bridge
 * ============================================================================ */
static int g_m_open = 0, g_m_close = 0;
static int g_m_dec_open = 0, g_m_dec_frames = 0;
static int g_m_enc_create = 0, g_m_enc_cfg = 0, g_m_enc_submit = 0, g_m_sess_close = 0;
static uint32_t g_m_last_enc_codec = 99U, g_m_last_enc_bitrate = 0U, g_m_last_enc_fps = 0U;
static uint32_t g_m_last_enc_rc_mode = 99U, g_m_last_enc_gop = 99U, g_m_last_enc_flags = 0U;
static uint32_t g_m_last_enc_create_flags = 0U, g_m_last_enc_cfg_flags = 0U, g_m_last_enc_profile = 0U;
static uint32_t g_m_last_enc_in_stride = 0U, g_m_last_enc_in_bytes = 0U;
static uint8_t  g_m_last_enc_pix_head[8];
static uint8_t  g_m_last_enc_uv_head[8];
static uint32_t g_m_last_dec_codec = 99U;
static int      g_m_dec_return_10bit = 0;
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
        g_m_last_enc_create_flags = req.flags;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->session_handle = 2U;
        int is_p010 = (req.flags & IRIS_ENC_CFG_P010) != 0U;
        resp->aligned_stride = is_p010 ? ((req.width * 2U + 255U) & ~255U) : ((req.width + 127U) & ~127U);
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
        g_m_last_enc_cfg_flags = req.flags;
        g_m_last_enc_profile = req.profile;
        IRIS_ENC_CONFIG_RESP *resp = (IRIS_ENC_CONFIG_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        int is_p010 = (req.flags & IRIS_ENC_CFG_P010) != 0U;
        resp->aligned_stride = is_p010 ? ((req.width * 2U + 255U) & ~255U) : ((req.width + 127U) & ~127U);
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
        g_m_last_enc_in_stride = req.in_stride;
        g_m_last_enc_in_bytes = req.in_bytes;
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
        uint32_t stride = g_m_dec_return_10bit ? 256U : 128U;
        uint32_t pix = stride * 128U * 3U / 2U;
        assert(outl >= sizeof(WIN_IRIS_DECODE_RESP) + pix);
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)outb;
        memset(resp, 0, sizeof(*resp));
        resp->status = 0;
        resp->out_width = stride;
        resp->out_height = 128U;
        resp->crop_width = 128U;
        resp->crop_height = 128U;
        resp->bit_depth = g_m_dec_return_10bit ? 10U : 8U;
        resp->picture_type = HFI_GEN2_PICTURE_IDR;
        resp->out_bytes = pix;
        resp->timestamp_us = req.timestamp_us;
        resp->frames_decoded = (uint32_t)g_m_dec_frames;
        resp->irq_count = (uint32_t)g_m_dec_frames * 2U;
        uint8_t *dst = (uint8_t *)outb + sizeof(WIN_IRIS_DECODE_RESP);
        memset(dst, g_m_dec_return_10bit ? 0x6C : 0x55, stride * 128U);
        memset(dst + stride * 128U, g_m_dec_return_10bit ? 0x9E : 0xAA, stride * 64U);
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
    const int closes_before_release = g_m_sess_close;
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 0);
    assert(g_m_sess_close == closes_before_release + 1);
    printf("encoder_mft: COM IMFTransform NV12 -> H.264/HEVC Annex-B, CleanPoint, flush/drain: ok\n");
}

static void test_d3d11va_bridge(void) {
    QcomIrisD3d11VideoDevice *vdev = NULL;
    assert(QcomIrisD3d11VaCreateVideoDevice(&vdev) == S_OK && vdev != NULL);

    void *qi = NULL;
    assert(vdev->lpVtbl->QueryInterface(vdev, &IID_ID3D11VideoDevice_g, &qi) == S_OK && qi == vdev);
    assert(vdev->lpVtbl->Release(vdev) == 1);

    /* Verify all 7 DXVA2 / D3D11VA profiles */
    UINT32 cnt = vdev->lpVtbl->GetVideoDecoderProfileCount(vdev);
    assert(cnt == 7U);
    GUID p0, p1, p2, p3, p4, p5, p6;
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 0, &p0) == S_OK && guid_eq(&p0, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 1, &p1) == S_OK && guid_eq(&p1, &D3D11_DECODER_PROFILE_H264_VLD_FGT_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 2, &p2) == S_OK && guid_eq(&p2, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 3, &p3) == S_OK && guid_eq(&p3, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 4, &p4) == S_OK && guid_eq(&p4, &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 5, &p5) == S_OK && guid_eq(&p5, &D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 6, &p6) == S_OK && guid_eq(&p6, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g));
    assert(vdev->lpVtbl->GetVideoDecoderProfile(vdev, 7, &p0) == E_INVALIDARG);

    /* Verify exact NV12 / P010 format matrix across all 7 profiles */
    BOOL sup = 0;
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 0);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_FGT_g,   DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_H264_VLD_FGT_g,   DXGI_FORMAT_P010, &sup) == S_OK && sup == 0);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g,  DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_g,  DXGI_FORMAT_P010, &sup) == S_OK && sup == 0);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 0);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g, DXGI_FORMAT_P010, &sup) == S_OK && sup == 1);
    assert(vdev->lpVtbl->CheckVideoDecoderFormat(vdev, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0_g, DXGI_FORMAT_NV12, &sup) == S_OK && sup == 1);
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

    /* Test H.264 FGT (NV12) and VP9 Profile 2 10-bit (P010) decoder creation & 10-bit decode */
    QCOM_D3D11_VIDEO_DECODER_DESC fgt_desc = { D3D11_DECODER_PROFILE_H264_VLD_FGT_g, 128U, 128U, DXGI_FORMAT_NV12 };
    QcomIrisD3d11VideoDecoder *fgt_dec = NULL;
    assert(vdev->lpVtbl->CreateVideoDecoder(vdev, &fgt_desc, &cfg, &fgt_dec) == S_OK && fgt_dec != NULL);
    assert(g_m_last_dec_codec == IRIS_CODEC_H264);
    assert(fgt_dec->lpVtbl->Release(fgt_dec) == 0);

    QCOM_D3D11_VIDEO_DECODER_DESC vp9p2_desc = { D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2_g, 128U, 128U, DXGI_FORMAT_P010 };
    QcomIrisD3d11VideoDecoder *vp9p2_dec = NULL;
    assert(vdev->lpVtbl->CreateVideoDecoder(vdev, &vp9p2_desc, &cfg, &vp9p2_dec) == S_OK && vp9p2_dec != NULL);
    assert(g_m_last_dec_codec == IRIS_CODEC_VP9 && vp9p2_dec->out_stride == 256U);
    g_m_dec_return_10bit = 1;
    assert(vctx->lpVtbl->DecoderBeginFrame(vctx, vp9p2_dec, view, 0U, NULL) == S_OK);
    assert(vctx->lpVtbl->GetDecoderBuffer(vctx, vp9p2_dec, QCOM_D3D11_VDB_BITSTREAM, &bsz, &bptr) == S_OK);
    const uint8_t vp9_frame[] = { 0xA2, 0x49, 0x83, 0x42, 0x00, 0x11 };
    memcpy(bptr, vp9_frame, sizeof(vp9_frame));
    bdesc.DataSize = (UINT32)sizeof(vp9_frame);
    assert(vctx->lpVtbl->SubmitDecoderBuffers(vctx, vp9p2_dec, 1U, &bdesc) == S_OK);
    assert(vctx->lpVtbl->DecoderEndFrame(vctx, vp9p2_dec) == S_OK);
    g_m_dec_return_10bit = 0;
    assert(view->frame_ready == 1 && view->format == DXGI_FORMAT_P010 && view->bit_depth == 10U);
    assert(view->width == 256U && view->pixel_len == 256U * 128U * 3U / 2U);
    assert(view->pixels[0] == 0x6C && view->pixels[256U * 128U] == 0x9E);
    assert(vp9p2_dec->lpVtbl->Release(vp9p2_dec) == 0);

    assert(QcomIrisD3d11VaReleaseOutputView(view) == S_OK);
    assert(hdec->lpVtbl->Release(hdec) == 0);
    assert(dec->lpVtbl->Release(dec) == 0);
    assert(vctx->lpVtbl->Release(vctx) == 0);
    assert(vdev->lpVtbl->Release(vdev) == 0);
    printf("d3d11va_bridge: 7 DXVA2/D3D11 profiles (incl. H.264 FGT & VP9 Profile 2 10-bit), NV12/P010 check & decode: ok\n");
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

/* ---- Refcounted Mock COM Objects for D3D11 / DXGI Manager & Texture2D / IMF2DBuffer ---- */
typedef struct MockDxgiMgr {
    const QcomMfDxgiDeviceManagerVtbl *lpVtbl;
    int ref_cnt;
    int accept_qi;
} MockDxgiMgr;

static HRESULT MockMgr_QI(void *raw, REFIID riid, void **ppv) {
    MockDxgiMgr *m = (MockDxgiMgr *)raw;
    if (!ppv) return E_POINTER;
    if (m->accept_qi && (guid_eq(riid, &IID_IMFDXGIDeviceManager_g) || guid_eq(riid, &IID_IUnknown_g))) {
        *ppv = m;
        m->ref_cnt++;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG MockMgr_AddRef(void *raw) { return (ULONG)(++((MockDxgiMgr *)raw)->ref_cnt); }
static ULONG MockMgr_Release(void *raw) {
    MockDxgiMgr *m = (MockDxgiMgr *)raw;
    assert(m->ref_cnt > 0);
    return (ULONG)(--m->ref_cnt);
}
static const QcomMfDxgiDeviceManagerVtbl g_MockMgrVtbl = {
    .QueryInterface = MockMgr_QI, .AddRef = MockMgr_AddRef, .Release = MockMgr_Release,
};

typedef struct MockD3d11Tex MockD3d11Tex;
typedef struct MockD3d11Dev MockD3d11Dev;
typedef struct MockD3d11Ctx MockD3d11Ctx;

struct MockD3d11Tex {
    const QcomD3d11Texture2DVtbl *lpVtbl;
    int ref_cnt;
    int owned_heap;
    MockD3d11Dev *dev;
    QCOM_D3D11_TEXTURE2D_DESC desc;
    uint32_t pitch;
    uint8_t *pixels;
    size_t   pix_size;
};

struct MockD3d11Ctx {
    const QcomD3d11DeviceContextVtbl *lpVtbl;
    int ref_cnt;
    int copy_calls;
    int map_calls;
    int unmap_calls;
};

struct MockD3d11Dev {
    const QcomD3d11DeviceVtbl *lpVtbl;
    int ref_cnt;
    int staging_created;
    MockD3d11Ctx *ctx;
};

static ULONG MockCtx_AddRef(void *r) { return (ULONG)(++((MockD3d11Ctx *)r)->ref_cnt); }
static ULONG MockCtx_Release(void *r) {
    MockD3d11Ctx *c = (MockD3d11Ctx *)r;
    assert(c->ref_cnt > 0);
    return (ULONG)(--c->ref_cnt);
}
static HRESULT MockCtx_Map(void *r, void *res, UINT32 sub, UINT32 mapType, UINT32 flags, QCOM_D3D11_MAPPED_SUBRESOURCE *out) {
    (void)sub; (void)flags;
    MockD3d11Ctx *c = (MockD3d11Ctx *)r;
    MockD3d11Tex *t = (MockD3d11Tex *)res;
    assert(t->desc.Usage == QCOM_D3D11_USAGE_STAGING);
    assert(mapType == QCOM_D3D11_MAP_READ || mapType == QCOM_D3D11_MAP_WRITE);
    c->map_calls++;
    out->pData = t->pixels;
    out->RowPitch = t->pitch;
    out->DepthPitch = (UINT32)t->pix_size;
    return S_OK;
}
static void MockCtx_Unmap(void *r, void *res, UINT32 sub) {
    (void)res; (void)sub;
    ((MockD3d11Ctx *)r)->unmap_calls++;
}
static void MockCtx_CopySub(void *r, void *dst_r, UINT32 dst_s, UINT32 dx, UINT32 dy, UINT32 dz,
                            void *src_r, UINT32 src_s, const void *box) {
    (void)dst_s; (void)dx; (void)dy; (void)dz; (void)src_s; (void)box;
    MockD3d11Ctx *c = (MockD3d11Ctx *)r;
    MockD3d11Tex *d = (MockD3d11Tex *)dst_r;
    MockD3d11Tex *s = (MockD3d11Tex *)src_r;
    c->copy_calls++;
    size_t n = d->pix_size < s->pix_size ? d->pix_size : s->pix_size;
    memcpy(d->pixels, s->pixels, n);
}
static const QcomD3d11DeviceContextVtbl g_MockD3d11CtxVtbl = {
    .AddRef = MockCtx_AddRef, .Release = MockCtx_Release,
    .Map = MockCtx_Map, .Unmap = MockCtx_Unmap, .CopySubresourceRegion = MockCtx_CopySub,
};

static ULONG MockTex_AddRef(void *r) { return (ULONG)(++((MockD3d11Tex *)r)->ref_cnt); }
static ULONG MockTex_Release(void *r) {
    MockD3d11Tex *t = (MockD3d11Tex *)r;
    assert(t->ref_cnt > 0);
    int c = --t->ref_cnt;
    if (c == 0 && t->owned_heap) {
        free(t->pixels);
        free(t);
    }
    return (ULONG)c;
}
static void MockTex_GetDev(void *r, QcomD3d11Device **pp) {
    MockD3d11Tex *t = (MockD3d11Tex *)r;
    t->dev->ref_cnt++;
    *pp = (QcomD3d11Device *)t->dev;
}
static void MockTex_GetDesc(void *r, QCOM_D3D11_TEXTURE2D_DESC *d) { *d = ((MockD3d11Tex *)r)->desc; }
static const QcomD3d11Texture2DVtbl g_MockD3d11TexVtbl = {
    .AddRef = MockTex_AddRef, .Release = MockTex_Release,
    .GetDevice = MockTex_GetDev, .GetDesc = MockTex_GetDesc,
};

static ULONG MockDev_AddRef(void *r) { return (ULONG)(++((MockD3d11Dev *)r)->ref_cnt); }
static ULONG MockDev_Release(void *r) {
    MockD3d11Dev *d = (MockD3d11Dev *)r;
    assert(d->ref_cnt > 0);
    return (ULONG)(--d->ref_cnt);
}
static HRESULT MockDev_CreateTex2D(void *r, const QCOM_D3D11_TEXTURE2D_DESC *desc, const void *init, QcomD3d11Texture2D **pp) {
    (void)init;
    MockD3d11Dev *d = (MockD3d11Dev *)r;
    MockD3d11Tex *t = (MockD3d11Tex *)calloc(1, sizeof(MockD3d11Tex));
    assert(t != NULL);
    t->lpVtbl = &g_MockD3d11TexVtbl;
    t->ref_cnt = 1;
    t->owned_heap = 1;
    t->dev = d;
    t->desc = *desc;
    uint32_t bpp = (desc->Format == DXGI_FORMAT_P010) ? 2U : 1U;
    t->pitch = desc->Width * bpp + 64U; /* deliberately padded pitch > active row bytes! */
    t->pix_size = (size_t)t->pitch * (size_t)desc->Height * 3U / 2U;
    t->pixels = (uint8_t *)calloc(1, t->pix_size);
    assert(t->pixels != NULL);
    d->staging_created++;
    *pp = (QcomD3d11Texture2D *)t;
    return S_OK;
}
static void MockDev_GetImmCtx(void *r, QcomD3d11DeviceContext **pp) {
    MockD3d11Dev *d = (MockD3d11Dev *)r;
    d->ctx->ref_cnt++;
    *pp = (QcomD3d11DeviceContext *)d->ctx;
}
static const QcomD3d11DeviceVtbl g_MockD3d11DevVtbl = {
    .AddRef = MockDev_AddRef, .Release = MockDev_Release,
    .CreateTexture2D = MockDev_CreateTex2D, .GetImmediateContext = MockDev_GetImmCtx,
};

typedef struct MockDxgiMediaBuf {
    IMFMediaBufferVtbl *lpVtbl;
    const QcomMfDxgiBufferVtbl *dxgi_vtbl;
    int ref_cnt;
    MockD3d11Tex *tex;
    UINT32 subres;
} MockDxgiMediaBuf;

static MockDxgiMediaBuf *dxgi_from_iface(void *p) {
    return (MockDxgiMediaBuf *)((uint8_t *)p - offsetof(MockDxgiMediaBuf, dxgi_vtbl));
}
static HRESULT MockDxgiMB_QI(void *r, REFIID riid, void **ppv) {
    MockDxgiMediaBuf *b = (MockDxgiMediaBuf *)r;
    if (guid_eq(riid, &IID_IMFDXGIBuffer_g)) {
        b->ref_cnt++;
        *ppv = &b->dxgi_vtbl;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG MockDxgiMB_AddRef(void *r) { return (ULONG)(++((MockDxgiMediaBuf *)r)->ref_cnt); }
static ULONG MockDxgiMB_Release(void *r) {
    MockDxgiMediaBuf *b = (MockDxgiMediaBuf *)r;
    assert(b->ref_cnt > 0);
    return (ULONG)(--b->ref_cnt);
}
static ULONG MockDxgi_Release(void *p) { return MockDxgiMB_Release(dxgi_from_iface(p)); }
static HRESULT MockDxgi_GetRes(void *p, REFIID riid, void **ppv) {
    MockDxgiMediaBuf *b = dxgi_from_iface(p);
    if (guid_eq(riid, &IID_ID3D11Texture2D_g)) {
        b->tex->ref_cnt++;
        *ppv = b->tex;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static HRESULT MockDxgi_GetSub(void *p, UINT32 *out) { *out = dxgi_from_iface(p)->subres; return S_OK; }
static IMFMediaBufferVtbl g_MockDxgiMBVtbl = {
    .QueryInterface = MockDxgiMB_QI, .AddRef = MockDxgiMB_AddRef, .Release = MockDxgiMB_Release,
};
static const QcomMfDxgiBufferVtbl g_MockDxgiVtbl = {
    .Release = MockDxgi_Release, .GetResource = MockDxgi_GetRes, .GetSubresourceIndex = MockDxgi_GetSub,
};

typedef struct Mock2dMediaBuf {
    IMFMediaBufferVtbl *lpVtbl;
    const QcomMf2dBufferVtbl *b2d_vtbl;
    int ref_cnt;
    uint8_t *pixels;
    int32_t pitch;
    int lock_cnt, unlock_cnt;
} Mock2dMediaBuf;
static Mock2dMediaBuf *b2d_from_iface(void *p) {
    return (Mock2dMediaBuf *)((uint8_t *)p - offsetof(Mock2dMediaBuf, b2d_vtbl));
}
static HRESULT Mock2dMB_QI(void *r, REFIID riid, void **ppv) {
    Mock2dMediaBuf *b = (Mock2dMediaBuf *)r;
    if (guid_eq(riid, &IID_IMF2DBuffer_g)) { b->ref_cnt++; *ppv = &b->b2d_vtbl; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG Mock2dMB_Release(void *r) {
    Mock2dMediaBuf *b = (Mock2dMediaBuf *)r; assert(b->ref_cnt > 0); return (ULONG)(--b->ref_cnt);
}
static ULONG Mock2d_Release(void *p) { return Mock2dMB_Release(b2d_from_iface(p)); }
static HRESULT Mock2d_Lock2D(void *p, BYTE **ptr, int32_t *pitch) {
    Mock2dMediaBuf *b = b2d_from_iface(p); b->lock_cnt++; *ptr = b->pixels; *pitch = b->pitch; return S_OK;
}
static HRESULT Mock2d_Unlock2D(void *p) { b2d_from_iface(p)->unlock_cnt++; return S_OK; }
static IMFMediaBufferVtbl g_Mock2dMBVtbl = { .QueryInterface = Mock2dMB_QI, .Release = Mock2dMB_Release };
static const QcomMf2dBufferVtbl g_Mock2dVtbl = { .Release = Mock2d_Release, .Lock2D = Mock2d_Lock2D, .Unlock2D = Mock2d_Unlock2D };

typedef struct MockGenSamp {
    IMFSampleVtbl *lpVtbl;
    IMFMediaBuffer *buf;
    int *buf_ref_cnt;
    LONGLONG ts;
} MockGenSamp;
static HRESULT MockGen_GetTime(void *s, LONGLONG *t) { *t = ((MockGenSamp *)s)->ts; return S_OK; }
static HRESULT MockGen_GetBufIdx(void *s, DWORD idx, IMFMediaBuffer **out) {
    if (idx != 0U) return E_INVALIDARG;
    MockGenSamp *ms = (MockGenSamp *)s;
    (*ms->buf_ref_cnt)++;
    *out = ms->buf;
    return S_OK;
}
static IMFSampleVtbl g_MockGenSampVtbl = {
    .GetSampleTime = MockGen_GetTime, .GetBufferByIndex = MockGen_GetBufIdx,
};

static void test_encoder_mft_p010_and_d3d11_interop(void) {
    IrisEncMft *enc = iris_enc_mft_create();
    assert(enc != NULL);

    /* 1. Verify MF_SA_D3D11_AWARE & MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE via GetAttributes() */
    IMFMediaType *attrs = NULL;
    assert(enc->lpVtbl->GetAttributes((IrisMft *)enc, (void **)&attrs) == S_OK && attrs != NULL);
    UINT32 d3d11_aware = 0, dyn_fmt = 0;
    assert(attrs->lpVtbl->GetUINT32(attrs, &MF_SA_D3D11_AWARE_g, &d3d11_aware) == S_OK && d3d11_aware == 1U);
    assert(attrs->lpVtbl->GetUINT32(attrs, &MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE_g, &dyn_fmt) == S_OK && dyn_fmt == 1U);
    assert(attrs->lpVtbl->Release(attrs) == 1U);

    /* 2. Verify MFT_MESSAGE_SET_D3D_MANAGER lifecycle (set, self-replace, replace, invalid QI, clear, release) */
    MockDxgiMgr mgrA = { &g_MockMgrVtbl, 1, 1 };
    MockDxgiMgr mgrB = { &g_MockMgrVtbl, 1, 1 };
    MockDxgiMgr badMgr = { &g_MockMgrVtbl, 1, 0 };
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&mgrA) == S_OK);
    assert(mgrA.ref_cnt == 2 && enc->dxgi_mgr == (QcomMfDxgiDeviceManager *)&mgrA);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&mgrA) == S_OK);
    assert(mgrA.ref_cnt == 2); /* self-replace must stay alive */
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&mgrB) == S_OK);
    assert(mgrA.ref_cnt == 1 && mgrB.ref_cnt == 2);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&badMgr) == E_NOINTERFACE);
    assert(mgrB.ref_cnt == 1 && enc->dxgi_mgr == NULL);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&mgrB) == S_OK);
    assert(mgrB.ref_cnt == 2);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, 0U) == S_OK);
    assert(mgrB.ref_cnt == 1 && enc->dxgi_mgr == NULL);
    assert(enc->lpVtbl->ProcessMessage((IrisMft *)enc, QCOM_MFT_MESSAGE_SET_D3D_MANAGER, (uintptr_t)&mgrB) == S_OK);
    assert(mgrB.ref_cnt == 2);

    /* 3. Verify P010 input type negotiation: rejected on H.264, allowed on HEVC Main10 */
    IMFMediaType *avail = NULL;
    assert(enc->lpVtbl->GetInputAvailableType((IrisMft *)enc, 0, 3, &avail) == S_OK); /* 4th type = P010 */
    assert(enc->lpVtbl->GetInputAvailableType((IrisMft *)enc, 0, 4, &avail) == MF_E_NO_MORE_TYPES);

    MockEncMT mt_h264 = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_H264_g, (128ULL << 32) | 128ULL, (30ULL << 32) | 1ULL, 6000000, 0, 100 };
    MockEncMT mt_hevc = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_HEVC_g, (128ULL << 32) | 128ULL, (60ULL << 32) | 1ULL, 10000000, 0, 0 };
    MockEncMT mt_p010 = { &g_EncMTVtbl, MFMediaType_Video_g, MFVideoFormat_P010_g, (128ULL << 32) | 128ULL, (60ULL << 32) | 1ULL, 0, 0, 0 };

    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_h264, 0) == S_OK);
    assert(enc->lpVtbl->GetInputAvailableType((IrisMft *)enc, 0, 3, &avail) == MF_E_NO_MORE_TYPES); /* hidden for H.264 */
    assert(enc->lpVtbl->SetInputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_p010, 0) == MF_E_INVALIDMEDIATYPE);

    /* Clear output, set P010 input first -> output restricted to HEVC only */
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, NULL, 0) == S_OK);
    assert(enc->lpVtbl->SetInputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_p010, 0) == S_OK);
    assert(enc->in_is_p010 == 1 && enc->in_stride == 256U && enc->aligned_stride == 256U);
    assert(enc->lpVtbl->GetOutputAvailableType((IrisMft *)enc, 0, 0, &avail) == S_OK);
    assert(enc->lpVtbl->GetOutputAvailableType((IrisMft *)enc, 0, 1, &avail) == MF_E_NO_MORE_TYPES);
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_h264, 0) == MF_E_INVALIDMEDIATYPE);
    assert(enc->lpVtbl->SetOutputType((IrisMft *)enc, 0, (IMFMediaType *)&mt_hevc, 0) == S_OK);
    assert(enc->profile == QcomIrisHevcProfileMain10);

    MFT_INPUT_STREAM_INFO isi;
    assert(enc->lpVtbl->GetInputStreamInfo((IrisMft *)enc, 0, &isi) == S_OK);
    assert(isi.cbSize == 256U * 128U * 3U / 2U && isi.cbAlignment == 256U);

    /* Linear P010 submit -> verifies IRIS_ENC_CFG_P010 + Main10 profile + 256B stride */
    uint8_t p010_raw[256 * 128 * 3 / 2];
    memset(p010_raw, 0x3A, 256 * 128);
    memset(p010_raw + 256 * 128, 0xC4, 256 * 64);
    MockBuf lin_buf = { &g_MBVtbl, p010_raw, sizeof(p010_raw), sizeof(p010_raw) };
    MockSamp lin_s  = { &g_MSVtbl, &lin_buf, 166670, 0 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&lin_s, 0) == S_OK);
    assert((g_m_last_enc_create_flags & IRIS_ENC_CFG_P010) != 0U);
    assert((g_m_last_enc_cfg_flags & IRIS_ENC_CFG_P010) != 0U);
    assert(g_m_last_enc_profile == QcomIrisHevcProfileMain10);
    assert(g_m_last_enc_in_stride == 256U && g_m_last_enc_in_bytes == sizeof(p010_raw));
    assert(g_m_last_enc_pix_head[0] == 0x3A && g_m_last_enc_uv_head[0] == 0xC4);

    uint8_t out_bs[256] = {0};
    MockBuf out_buf = { &g_MBVtbl, out_bs, sizeof(out_bs), 0 };
    MockSamp out_s  = { &g_MSVtbl, &out_buf, 0, 0 };
    MFT_OUTPUT_DATA_BUFFER odb = { 0, (IMFSample *)&out_s, 0, NULL };
    DWORD status = 0;
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);
    assert(out_bs[4] == 0x40);

    /* 4. IMFDXGIBuffer -> ID3D11Texture2D staging readback for 10-bit P010 with padded RowPitch! */
    MockD3d11Ctx dctx = { &g_MockD3d11CtxVtbl, 1, 0, 0, 0 };
    MockD3d11Dev ddev = { &g_MockD3d11DevVtbl, 1, 0, &dctx };
    uint32_t tex_pitch = 256U + 64U;
    size_t tex_sz = (size_t)tex_pitch * 128U * 3U / 2U;
    uint8_t *tex_pix = (uint8_t *)calloc(1, tex_sz);
    assert(tex_pix != NULL);
    for (uint32_t r = 0; r < 128U; r++) memset(tex_pix + r * tex_pitch, 0x5B, 256U);
    for (uint32_t r = 0; r < 64U; r++)  memset(tex_pix + tex_pitch * 128U + r * tex_pitch, 0xD2, 256U);
    MockD3d11Tex gpu_tex = {
        &g_MockD3d11TexVtbl, 1, 0, &ddev,
        { 128U, 128U, 1U, 1U, DXGI_FORMAT_P010, 1U, 0U, QCOM_D3D11_USAGE_DEFAULT, 0U, 0U, 0U },
        tex_pitch, tex_pix, tex_sz
    };
    MockDxgiMediaBuf dxgi_mb = { &g_MockDxgiMBVtbl, &g_MockDxgiVtbl, 1, &gpu_tex, 0U };
    MockGenSamp dxgi_samp = { &g_MockGenSampVtbl, (IMFMediaBuffer *)&dxgi_mb, &dxgi_mb.ref_cnt, 333330 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&dxgi_samp, 0) == S_OK);
    assert(ddev.staging_created == 1 && dctx.copy_calls == 1 && dctx.map_calls == 1 && dctx.unmap_calls == 1);
    assert(g_m_last_enc_in_stride == 256U && g_m_last_enc_pix_head[0] == 0x5B && g_m_last_enc_uv_head[0] == 0xD2);
    assert(dxgi_mb.ref_cnt == 1 && gpu_tex.ref_cnt == 1 && ddev.ref_cnt == 1 && dctx.ref_cnt == 1);
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);
    free(tex_pix);

    /* 5. IMF2DBuffer Lock2D/Unlock2D readback with padded pitch for P010 */
    uint32_t p2d_pitch = 320U;
    uint8_t *p2d_pix = (uint8_t *)calloc(1, (size_t)p2d_pitch * 128U * 3U / 2U);
    assert(p2d_pix != NULL);
    for (uint32_t r = 0; r < 128U; r++) memset(p2d_pix + r * p2d_pitch, 0x71, 256U);
    for (uint32_t r = 0; r < 64U; r++)  memset(p2d_pix + p2d_pitch * 128U + r * p2d_pitch, 0xE3, 256U);
    Mock2dMediaBuf mb2d = { &g_Mock2dMBVtbl, &g_Mock2dVtbl, 1, p2d_pix, (int32_t)p2d_pitch, 0, 0 };
    MockGenSamp s2d = { &g_MockGenSampVtbl, (IMFMediaBuffer *)&mb2d, &mb2d.ref_cnt, 500000 };
    assert(enc->lpVtbl->ProcessInput((IrisMft *)enc, 0, (IMFSample *)&s2d, 0) == S_OK);
    assert(mb2d.lock_cnt == 1 && mb2d.unlock_cnt == 1 && mb2d.ref_cnt == 1);
    assert(g_m_last_enc_pix_head[0] == 0x71 && g_m_last_enc_uv_head[0] == 0xE3);
    assert(enc->lpVtbl->ProcessOutput((IrisMft *)enc, 0, 1, &odb, &status) == S_OK);
    free(p2d_pix);

    /* Release encoder MFT -> must release mgrB cleanly */
    assert(enc->lpVtbl->Release((IrisMft *)enc) == 0);
    assert(mgrA.ref_cnt == 1 && mgrB.ref_cnt == 1);
    printf("encoder_p010_d3d11: P010 HEVC Main10, MF_SA_D3D11_AWARE, SET_D3D_MANAGER, IMFDXGIBuffer & IMF2DBuffer: ok\n");
}

static void deliver_settings_change(struct qcom_iris_session *s, uint32_t w, uint32_t h,
                                    bool p010, uint32_t min_out, uint32_t film_grain, uint32_t super_block) {
    uint8_t msg[1024];
    struct qcom_iris_hfi_writer wr;
    uint32_t res = (w << 16) | h;
    uint32_t crop[2] = { 0U, (w << 16) | h };
    uint32_t bd = p010 ? ((10U << 16) | 10U) : ((8U << 16) | 8U);
    qcom_iris_hfi_begin(&wr, msg, sizeof(msg), s->session_id, 10U);
    qcom_iris_hfi_add(&wr, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, 0U, &res, 4U);
    qcom_iris_hfi_add(&wr, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, 0U, crop, 8U);
    qcom_iris_hfi_add(&wr, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0U, &bd, 4U);
    qcom_iris_hfi_add(&wr, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0U, &min_out, 4U);
    if (s->codec == QcomIrisCodecAv1) {
        qcom_iris_hfi_add(&wr, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0U, &film_grain, 4U);
        qcom_iris_hfi_add(&wr, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0U, &super_block, 4U);
    }
    qcom_iris_hfi_add(&wr, HFI_CMD_SETTINGS_CHANGE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_BITSTREAM, 0U, NULL, 0U);
    assert(qcom_iris_hfi_valid(msg, qcom_iris_hfi_size(&wr)));
    qcom_iris_session_handle(s, msg);
}

static void test_v24_p010_av1_drc_align_and_fifo(void) {
    struct qcom_iris_session s;
    uint32_t hdr_id = 100U, pkt_id = 100U;

    /* 1. P2.2: codec_align() -> H.264 = 16, HEVC = 32, VP9 = 32, AV1 = 32 */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 50U, false, QcomIrisCodecH264, 4U);
    assert(qcom_iris_decoder_set_format(&s, 1280U, 720U) == 0);
    assert(s.src_width == 1280U && s.src_height == 720U);

    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 51U, false, QcomIrisCodecVp9, 4U);
    assert(qcom_iris_decoder_set_format(&s, 1280U, 720U) == 0);
    assert(s.src_width == 1280U && s.src_height == 736U);

    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 52U, false, QcomIrisCodecAv1, 4U);
    assert(qcom_iris_decoder_set_format(&s, 1280U, 720U) == 0);
    assert(s.src_width == 1280U && s.src_height == 736U);

    /* 2. P0.4: 10-bit P010 byte stride (dst_stride) vs pixel width (dst_width) */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0; g_sc_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 53U, false, QcomIrisCodecHevc, 4U);
    assert(qcom_iris_decoder_set_format(&s, 320U, 180U) == 0);
    assert(s.dst_width == 384U && s.dst_stride == 384U && s.dst_height == 192U);
    assert(qcom_iris_decoder_set_format(&s, 1920U, 1080U) == 0);
    assert(s.dst_width == 1920U && s.dst_stride == 1920U && s.dst_height == 1088U);
    assert(qcom_iris_session_open(&s) == 0);
    assert(qcom_iris_decoder_start_input(&s) == 0);
    deliver_settings_change(&s, 3840U, 2160U, true, 6U, 0U, 0U);
    assert(g_sc_cnt == 1U);
    assert((g_last_sc.bit_depth & 0xFFFFU) == 10U);
    assert(g_last_sc.output_width == 3840U);   /* pixel-aligned */
    assert(g_last_sc.output_stride == 7680U);  /* byte stride: ALIGN_UP(3840*2, 256) */
    assert(g_last_sc.output_height == 2176U);
    unsigned b_p010 = g_sent_cnt;
    assert(qcom_iris_decoder_start_output(&s, g_last_sc.output_width, g_last_sc.output_height) == 0);
    int p_cf = find_pkt(b_p010, HFI_PROP_COLOR_FORMAT, HFI_PORT_RAW);
    assert(p_cf >= 0 && g_sent[p_cf].payload0 == HFI_COLOR_FMT_P010);
    int p_str = find_pkt(b_p010, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    /* Linux mainline iris_hfi_gen2_set_linear_stride_scanline(): decoder passes
     * pixel-aligned fmt_dst->width (3840), NOT byte stride (7680); firmware
     * doubles internally for HFI_COLOR_FMT_P010. */
    assert(p_str >= 0 && g_sent[p_str].payload_info == HFI_PAYLOAD_64_PACKED &&
           g_sent[p_str].payload0 == ((3840U << 16) | 2176U) &&
           g_sent[p_str].payload1 == ((3840U << 16) | 1088U));
    assert(qcom_iris_session_stop(&s, true) == 0);
    assert(qcom_iris_session_stop(&s, false) == 0);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 3. P0.3: AV1 Hardware Decode (HFI_CODEC_DECODE_AV1, Partial Data, dec_in_av1, UBWC stride, buffers) */
    struct qcom_iris_buffer_query av1q;
    memset(&av1q, 0, sizeof(av1q));
    av1q.codec = QcomIrisCodecAv1;
    av1q.src_width = 1920U; av1q.src_height = 1088U;
    av1q.dst_width = 1920U; av1q.dst_height = 1088U;
    av1q.crop_width = 1920U; av1q.crop_height = 1080U;
    av1q.fw_min_count = 9U; av1q.output_min_count = 11U;
    av1q.num_vpp_pipe = 4U; av1q.ten_bit = true; av1q.max_mbpf = 138240U;
    assert(qcom_iris_buffer_size(&av1q, QcomIrisBufPartial) > 0U);
    assert(qcom_iris_buffer_count(&av1q, QcomIrisBufPartial) >= 1U);
    assert(qcom_iris_buffer_size(&av1q, QcomIrisBufDpb) > 0U);
    assert(qcom_iris_buffer_count(&av1q, QcomIrisBufDpb) == 11U);
    assert(qcom_iris_buffer_size(&av1q, QcomIrisBufInput) > 0U);
    assert(qcom_iris_buffer_size(&av1q, QcomIrisBufOutput) >= 3840U * 1088U * 3U / 2U);

    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0; g_sc_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 54U, false, QcomIrisCodecAv1, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    assert(g_sent[1].type == HFI_PROP_CODEC && g_sent[1].payload0 == HFI_CODEC_DECODE_AV1);
    assert(qcom_iris_decoder_set_format(&s, 1920U, 1080U) == 0);
    unsigned b_av1_in = g_sent_cnt;
    assert(qcom_iris_decoder_start_input(&s) == 0);

    /* Must subscribe AV1-specific change params & allocate PARTIAL_DATA (and 0 NON_COMV) */
    int p_fg = find_pkt(b_av1_in, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_PORT_BITSTREAM);
    int p_sb = find_pkt(b_av1_in, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_PORT_BITSTREAM);
    assert(p_fg >= 0 && p_sb >= 0);
    unsigned partial_seen = 0, non_comv_seen = 0;
    for (unsigned i = b_av1_in; i < g_sent_cnt; i++) {
        if (g_sent[i].type == HFI_CMD_BUFFER && g_sent[i].buffer.type == HFI_BUFFER_PARTIAL_DATA)
            partial_seen++;
        if (g_sent[i].type == HFI_CMD_BUFFER && g_sent[i].buffer.type == HFI_BUFFER_NON_COMV)
            non_comv_seen++;
    }
    assert(partial_seen >= 1U && non_comv_seen == 0U);

    /* Settings change to 1920x1080 10-bit AV1 with film_grain + super_block */
    deliver_settings_change(&s, 1920U, 1080U, true, 9U, 1U, 1U);
    assert(g_sc_cnt == 1U && (g_last_sc.bit_depth & 0xFFFFU) == 10U && g_last_sc.output_stride == 3840U);
    unsigned b_av1_out = g_sent_cnt;
    assert(qcom_iris_decoder_start_output(&s, g_last_sc.output_width, g_last_sc.output_height) == 0);

    /* Verify AV1 output sets LINEAR_STRIDE_SCANLINE (pixel width 1920x1088 per Linux mainline) AND UBWC_STRIDE_SCANLINE + 11 DPB bufs */
    int p_av1_lin = find_pkt(b_av1_out, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(p_av1_lin >= 0 && g_sent[p_av1_lin].payload0 == ((1920U << 16) | 1088U));
    int p_av1_ubwc = find_pkt(b_av1_out, HFI_PROP_UBWC_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(p_av1_ubwc >= 0 && g_sent[p_av1_ubwc].payload_info == HFI_PAYLOAD_64_PACKED &&
           g_sent[p_av1_ubwc].payload0 != 0U && g_sent[p_av1_ubwc].payload1 != 0U);
    unsigned dpb_seen = 0;
    for (unsigned i = b_av1_out; i < g_sent_cnt; i++) {
        if (g_sent[i].type == HFI_CMD_BUFFER && g_sent[i].buffer.type == HFI_BUFFER_DPB)
            dpb_seen++;
    }
    assert(dpb_seen == 11U);
    assert(qcom_iris_session_stop(&s, true) == 0);
    assert(qcom_iris_session_stop(&s, false) == 0);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 4. P1.1: Mid-stream DRC (720p 8-bit -> 1080p 10-bit P010) releases old DPB + sends RESUME cleanly */
    g_sent_cnt = 0; g_alloc_cnt = 0; g_rel_cnt = 0; g_sc_cnt = 0;
    qcom_iris_session_init(&s, &g_rec_ops, &hdr_id, &pkt_id, 55U, false, QcomIrisCodecHevc, 4U);
    assert(qcom_iris_session_open(&s) == 0);
    assert(qcom_iris_decoder_start_input(&s) == 0);
    deliver_settings_change(&s, 1280U, 720U, false, 4U, 0U, 0U);
    assert(qcom_iris_decoder_start_output(&s, g_last_sc.output_width, g_last_sc.output_height) == 0 &&
           s.state == QcomIrisStreaming);
    unsigned alloc_after_first = g_alloc_cnt;
    assert(alloc_after_first > 0U);

    /* Trigger mid-stream DRC while Streaming */
    deliver_settings_change(&s, 1920U, 1080U, true, 6U, 0U, 0U);
    assert(g_sc_cnt == 2U && (s.sub_state & QcomIrisSubDrc) != 0U);
    deliver_enc_buf_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 0U, 0x51000000ULL, 0U, HFI_BUF_FW_FLAG_PSC_LAST, 0ULL, 0U);
    assert((s.sub_state & QcomIrisSubDrcLast) != 0U);

    unsigned b_drc_stop = g_sent_cnt;
    unsigned rel_before_drc_stop = g_rel_cnt;
    assert(qcom_iris_session_stop(&s, false) == 0);
    unsigned b_drc_out = g_sent_cnt;
    assert(qcom_iris_decoder_start_output(&s, g_last_sc.output_width, g_last_sc.output_height) == 0 &&
           s.state == QcomIrisStreaming);
    /* Verify old DPB buffers were asked back with HFI_BUF_HOST_FLAG_RELEASE and freed when FW returns them */
    unsigned dpb_rel_cmds = 0;
    for (unsigned i = b_drc_stop; i < g_sent_cnt; i++) {
        if (g_sent[i].type == HFI_CMD_BUFFER && g_sent[i].buffer.type == HFI_BUFFER_DPB &&
            (g_sent[i].buffer.flags & HFI_BUF_HOST_FLAG_RELEASE)) {
            dpb_rel_cmds++;
            deliver_enc_buf_done(&s, HFI_BUFFER_DPB, HFI_PORT_RAW, g_sent[i].buffer.index,
                                 g_sent[i].buffer.base_address, 0U, 0U, 0ULL, 0U);
        }
    }
    assert(dpb_rel_cmds > 0U && g_rel_cnt == rel_before_drc_stop + dpb_rel_cmds);
    int p_drc_str = find_pkt(b_drc_out, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(p_drc_str >= 0 && g_sent[p_drc_str].payload0 == ((1920U << 16) | 1088U));
    int p_resume = find_pkt(b_drc_out, HFI_CMD_RESUME, HFI_PORT_BITSTREAM);
    assert(p_resume >= 0);
    assert(qcom_iris_session_stop(&s, true) == 0);
    assert(qcom_iris_session_stop(&s, false) == 0);
    assert(qcom_iris_session_close(&s) == 0 && g_alloc_cnt == g_rel_cnt);

    /* 5. P1.1: KMD Circular Output FIFO Ring (wrap-around, peek, full-ring protection, zero overwrites) */
    IRIS_OUT_FIFO fifo;
    iris_out_fifo_init(&fifo);
    assert(iris_out_fifo_empty(&fifo) && !iris_out_fifo_full(&fifo) && iris_out_fifo_count(&fifo) == 0U);
    struct qcom_iris_frame f_in, f_out;
    assert(!iris_out_fifo_peek(&fifo, &f_out));
    assert(!iris_out_fifo_pop(&fifo, &f_out));

    /* Fill to exact capacity (32), verify 33rd push rejected & dropped++ without clobbering slot 0 */
    for (uint32_t i = 0; i < IRIS_OUT_FIFO_CAP; i++) {
        memset(&f_in, 0, sizeof(f_in));
        f_in.index = i; f_in.data_size = 1000U + i; f_in.timestamp = 100ULL * i;
        assert(iris_out_fifo_push(&fifo, &f_in));
    }
    assert(iris_out_fifo_full(&fifo) && iris_out_fifo_count(&fifo) == IRIS_OUT_FIFO_CAP);
    assert(iris_out_fifo_peek(&fifo, &f_out) && f_out.index == 0U && iris_out_fifo_count(&fifo) == IRIS_OUT_FIFO_CAP);
    memset(&f_in, 0, sizeof(f_in));
    f_in.index = 999U; f_in.data_size = 9999U;
    assert(!iris_out_fifo_push(&fifo, &f_in));
    assert(fifo.dropped == 1U);

    /* Pop 16, push 16 more (wraps around ring boundary!), verify exact FIFO ordering across 128 cycles */
    for (uint32_t i = 0; i < 16U; i++) {
        assert(iris_out_fifo_pop(&fifo, &f_out));
        assert(f_out.index == i && f_out.data_size == 1000U + i);
    }
    assert(iris_out_fifo_count(&fifo) == 16U);
    for (uint32_t i = IRIS_OUT_FIFO_CAP; i < IRIS_OUT_FIFO_CAP + 16U; i++) {
        memset(&f_in, 0, sizeof(f_in));
        f_in.index = i; f_in.data_size = 1000U + i;
        assert(iris_out_fifo_push(&fifo, &f_in));
    }
    assert(iris_out_fifo_full(&fifo));
    for (uint32_t i = 16U; i < IRIS_OUT_FIFO_CAP + 16U; i++) {
        assert(iris_out_fifo_pop(&fifo, &f_out));
        assert(f_out.index == i && f_out.data_size == 1000U + i);
    }
    assert(iris_out_fifo_empty(&fifo));

    /* Multi-wrap stress across 128 push/pop batches */
    for (uint32_t round = 0; round < 128U; round++) {
        memset(&f_in, 0, sizeof(f_in));
        f_in.index = round; f_in.timestamp = (uint64_t)round * 33333ULL;
        assert(iris_out_fifo_push(&fifo, &f_in));
        assert(iris_out_fifo_pop(&fifo, &f_out));
        assert(f_out.index == round && f_out.timestamp == (uint64_t)round * 33333ULL);
    }
    assert(iris_out_fifo_empty(&fifo));
    printf("v24_p010_av1_drc_align_fifo: P010 byte stride, AV1 HFI+PARTIAL+UBWC, DRC, VP9/AV1 align=32, FIFO ring: ok\n");
}

int main(void) {
    test_hfi_gen2_encoder_h264_and_hevc();
    test_v24_p010_av1_drc_align_and_fifo();
    test_encoder_mft_h264_and_hevc();
    test_encoder_codecapi_and_iyuv();
    test_encoder_mft_p010_and_d3d11_interop();
    test_d3d11va_bridge();
    assert(g_m_open == g_m_close);
    printf("ALL P3 + v2.4 IRIS DECODER/ENCODER/D3D11VA ASAN+UBSAN HOST TESTS PASSED!\n");
    return 0;
}
