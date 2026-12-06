#pragma once
/*
 * iris_bitstream_norm.h - Pure, ASan/UBSan-verifiable Annex-B / AVCC / HVCC
 * bitstream normalizer shared by WinQcomIrisMft.dll and host tests.
 *
 * Converts MP4/MediaFoundation length-prefixed AVCC/HVCC NAL units into
 * start-code-prefixed Annex-B (00 00 00 01) for Qualcomm SM8550 Iris v3 HFI Gen2.
 * Passes existing Annex-B (00 00 01 / 00 00 00 01) and VP9/AV1 OBU streams untouched.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

static inline bool iris_is_annexb(const uint8_t *buf, size_t len) {
    if (!buf || len < 4U) return false;
    if (buf[0] == 0U && buf[1] == 0U && buf[2] == 1U) return true;
    if (buf[0] == 0U && buf[1] == 0U && buf[2] == 0U && buf[3] == 1U) return true;
    return false;
}

/*
 * Normalize H.264/HEVC input buffer into `out` (capacity `out_cap`).
 * - If already Annex-B or codec is VP9/AV1 (codec >= 2): copies verbatim.
 * - If length-prefixed (4-byte big-endian NAL sizes): emits 00 00 00 01 + NAL payload.
 * Returns number of bytes written, or 0 on invalid/truncated/overflow input.
 */
static inline size_t iris_normalize_bitstream(uint32_t codec, const uint8_t *in, size_t in_len,
                                              uint8_t *out, size_t out_cap) {
    if (!in || !out || in_len == 0U) return 0U;
    if (codec >= 2U || iris_is_annexb(in, in_len)) {
        if (in_len > out_cap) return 0U;
        for (size_t i = 0; i < in_len; i++) out[i] = in[i];
        return in_len;
    }
    /* Validate & convert 4-byte length-prefixed AVCC/HVCC NALUs */
    size_t pos = 0U, dst = 0U;
    while (pos < in_len) {
        if (in_len - pos < 4U) return 0U;
        uint32_t nlen = ((uint32_t)in[pos] << 24) | ((uint32_t)in[pos + 1] << 16) |
                        ((uint32_t)in[pos + 2] << 8) | (uint32_t)in[pos + 3];
        pos += 4U;
        if (nlen == 0U || nlen > in_len - pos) return 0U;
        if (dst + 4U + nlen > out_cap) return 0U;
        out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 1U;
        for (uint32_t i = 0; i < nlen; i++) out[dst++] = in[pos + i];
        pos += nlen;
    }
    return dst;
}

/*
 * Parse out-of-band MP4/MKV sequence header (MF_MT_MPEG_SEQUENCE_HEADER) into
 * start-code-prefixed Annex-B SPS/PPS (H.264) or VPS/SPS/PPS (HEVC).
 * Supports:
 *   1. Already Annex-B (00 00 01 / 00 00 00 01) -> verbatim copy
 *   2. ISO/IEC 14496-15 avcC (H.264, version == 1) -> Annex-B SPS + PPS
 *   3. ISO/IEC 14496-15 hvcC (HEVC, version == 1) -> Annex-B VPS + SPS + PPS
 *   4. Raw 4-byte length-prefixed NAL units -> Annex-B
 * Returns bytes written to `out`, or 0 if invalid/empty/VP9/AV1/overflow.
 */
static inline size_t iris_extract_extradata_annexb(uint32_t codec, const uint8_t *in, size_t in_len,
                                                   uint8_t *out, size_t out_cap) {
    if (!in || !out || in_len == 0U || codec >= 2U) return 0U;

    /* 1. Already Annex-B */
    if (iris_is_annexb(in, in_len)) {
        if (in_len > out_cap) return 0U;
        for (size_t i = 0; i < in_len; i++) out[i] = in[i];
        return in_len;
    }

    /* 2. H.264 avcC (AVCDecoderConfigurationRecord) */
    if (codec == 0U && in[0] == 1U && in_len >= 7U) {
        size_t pos = 6U, dst = 0U;
        uint8_t num_sps = in[5] & 0x1FU;
        for (uint8_t i = 0; i < num_sps; i++) {
            if (in_len - pos < 2U) return 0U;
            uint16_t nlen = (uint16_t)(((uint16_t)in[pos] << 8) | in[pos + 1U]);
            pos += 2U;
            if (nlen == 0U || nlen > in_len - pos) return 0U;
            if (dst + 4U + nlen > out_cap) return 0U;
            out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 1U;
            for (uint16_t k = 0; k < nlen; k++) out[dst++] = in[pos + k];
            pos += nlen;
        }
        if (pos < in_len) {
            uint8_t num_pps = in[pos++];
            for (uint8_t i = 0; i < num_pps; i++) {
                if (in_len - pos < 2U) return 0U;
                uint16_t nlen = (uint16_t)(((uint16_t)in[pos] << 8) | in[pos + 1U]);
                pos += 2U;
                if (nlen == 0U || nlen > in_len - pos) return 0U;
                if (dst + 4U + nlen > out_cap) return 0U;
                out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 1U;
                for (uint16_t k = 0; k < nlen; k++) out[dst++] = in[pos + k];
                pos += nlen;
            }
        }
        if (dst > 0U) return dst;
    }

    /* 3. HEVC hvcC (HEVCDecoderConfigurationRecord) */
    if (codec == 1U && in[0] == 1U && in_len >= 23U) {
        size_t pos = 23U, dst = 0U;
        uint8_t num_arrays = in[22];
        for (uint8_t a = 0; a < num_arrays; a++) {
            if (in_len - pos < 3U) return 0U;
            uint16_t num_nalus = (uint16_t)(((uint16_t)in[pos + 1U] << 8) | in[pos + 2U]);
            pos += 3U;
            for (uint16_t i = 0; i < num_nalus; i++) {
                if (in_len - pos < 2U) return 0U;
                uint16_t nlen = (uint16_t)(((uint16_t)in[pos] << 8) | in[pos + 1U]);
                pos += 2U;
                if (nlen == 0U || nlen > in_len - pos) return 0U;
                if (dst + 4U + nlen > out_cap) return 0U;
                out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 1U;
                for (uint16_t k = 0; k < nlen; k++) out[dst++] = in[pos + k];
                pos += nlen;
            }
        }
        if (dst > 0U) return dst;
    }

    /* 4. Fallback: raw 4-byte length-prefixed NALUs */
    return iris_normalize_bitstream(codec, in, in_len, out, out_cap);
}
