#pragma once
/*
 * win_iris_ioctl.h - Shared User/Kernel ABI for QcomIris (SM8550 Iris v3 VPU).
 * Primary device symbolic link: \\.\QcomIris (legacy alias: \\.\WinQcomIris).
 */
#include <stdint.h>

#define QCOM_IRIS_DEVICE_PATH           L"\\\\.\\QcomIris"
#define QCOM_IRIS_LEGACY_DEVICE_PATH    L"\\\\.\\WinQcomIris"

#define WIN_IRIS_ABI_VERSION            0x00020000U
#define IRIS_ABI_VERSION                WIN_IRIS_ABI_VERSION

/* Decoder & Core IOCTLs (METHOD_BUFFERED) */
#define IOCTL_IRIS_GET_INFO             0x00222000U
#define IOCTL_IRIS_OPEN_SESSION         0x00222004U
#define IOCTL_IRIS_DECODE_FRAME         0x00222008U
#define IOCTL_IRIS_FLUSH_DRAIN          0x0022200CU
#define IOCTL_IRIS_CLOSE_SESSION        0x00222010U

/* Encoder IOCTLs (METHOD_BUFFERED, HFI Gen2 SM8550 Iris v3) */
#define IOCTL_IRIS_CREATE_ENC_SESSION   0x00222014U
#define IOCTL_IRIS_ENC_CONFIGURE        0x00222018U
#define IOCTL_IRIS_ENC_SUBMIT_FRAME     0x0022201CU

/* Codec enum matching enum qcom_iris_codec */
#define IRIS_CODEC_H264                 0U
#define IRIS_CODEC_HEVC                 1U
#define IRIS_CODEC_VP9                  2U
#define IRIS_CODEC_AV1                  3U

#define WIN_IRIS_CODEC_H264             IRIS_CODEC_H264
#define WIN_IRIS_CODEC_HEVC             IRIS_CODEC_HEVC
#define WIN_IRIS_CODEC_VP9              IRIS_CODEC_VP9
#define WIN_IRIS_CODEC_AV1              IRIS_CODEC_AV1

#define WIN_IRIS_CODEC_MASK_ALL         ((1U << 0) | (1U << 1) | (1U << 2) | (1U << 3))
#define IRIS_ENC_CODEC_MASK             ((1U << IRIS_CODEC_H264) | (1U << IRIS_CODEC_HEVC))

/* Encoder rate control modes (matching V4L2/HFI Gen2 QcomIrisBitrateMode*) */
#define IRIS_ENC_RC_VBR                 0U  /* HFI_RC_VBR_CFR */
#define IRIS_ENC_RC_CBR                 1U  /* HFI_RC_CBR_CFR */
#define IRIS_ENC_RC_CQ                  2U  /* HFI_RC_CQ */

/* Sentinel for "use codec default" on profile / level fields */
#define IRIS_ENC_DEFAULT_PARAM          0xFFFFFFFFU

/* Flags for IRIS_ENC_CREATE_REQ and IRIS_ENC_CONFIG_REQ */
#define IRIS_ENC_CFG_PREPEND_SPSPPS     (1U << 0)
#define IRIS_ENC_CFG_P010               (1U << 1)

/* Flags for IOCTL_IRIS_OPEN_SESSION (WIN_IRIS_OPEN_REQ.flags, 100% ABI backward-compatible) */
#define WIN_IRIS_OPEN_FLAG_DECODE_ORDER     (1U << 0) /* HFI_PROP_DECODE_ORDER_OUTPUT=1 (immediate decode-order output for D3D11VA) */

/* Flags & status values for IOCTL_IRIS_DECODE_FRAME (100% ABI backward-compatible) */
#define IRIS_DECODE_FLAG_DRAIN              (1U << 0)
#define IRIS_DECODE_FLAG_NEED_MORE_INPUT    (1U << 1)
#define IRIS_DECODE_FLAG_NONBLOCK           (1U << 2) /* Instant non-blocking FIFO pull when in_bytes == 0 */
#define IRIS_DECODE_STATUS_OK               0
#define IRIS_DECODE_STATUS_NEED_MORE_INPUT  1

/* Flags for IRIS_ENC_SUBMIT_REQ */
#define IRIS_ENC_FLAG_FORCE_KEYFRAME    (1U << 0)
#define IRIS_ENC_FLAG_DRAIN             (1U << 1)

typedef struct _WIN_IRIS_INFO {
    uint32_t abi_version;
    uint32_t core_state;
    uint32_t codec_mask;
    uint32_t smmu_bank;
    uint32_t smmu_asid;
    uint32_t output_bits;
    uint32_t irq_count;
    uint32_t irq_thread_passes;
    uint32_t last_error;
    int32_t  fw_load_rc;
    uint32_t videocc_fail;
    int32_t  scm_x0;
    uint32_t scm_x1;
    uint32_t rpmh_mask;
    int32_t  init_rc;
    uint32_t reserved;
    char     fw_version[128];
} WIN_IRIS_INFO;

typedef struct _WIN_IRIS_OPEN_REQ {
    uint32_t codec;          /* WIN_IRIS_CODEC_* */
    uint32_t coded_width;    /* e.g. 128..3840 */
    uint32_t coded_height;   /* e.g. 128..2160 */
    uint32_t flags;
} WIN_IRIS_OPEN_REQ;

typedef struct _WIN_IRIS_OPEN_RESP {
    int32_t  status;         /* 0 = OK, negative = -errno */
    uint32_t session_handle; /* 1..16 */
    uint32_t output_width;
    uint32_t output_height;
    uint32_t output_size;
    uint32_t reserved;
} WIN_IRIS_OPEN_RESP;

typedef struct _WIN_IRIS_CLOSE_REQ {
    uint32_t session_handle;
    uint32_t flags;          /* bit 0: drain before close */
} WIN_IRIS_CLOSE_REQ;

/*
 * Variable-length METHOD_BUFFERED payload for IOCTL_IRIS_DECODE_FRAME:
 *   Input buffer:  WIN_IRIS_DECODE_REQ followed by `in_bytes` of Annex-B / IVF bitstream.
 *   Output buffer: WIN_IRIS_DECODE_RESP followed by `out_bytes` of NV12/P010 pixels.
 */
typedef struct _WIN_IRIS_DECODE_REQ {
    uint32_t session_handle;
    uint32_t flags;          /* bit 0: drain after queuing this frame */
    uint64_t timestamp_us;
    uint32_t in_bytes;
    uint32_t reserved;
} WIN_IRIS_DECODE_REQ;

typedef struct _WIN_IRIS_DECODE_RESP {
    int32_t  status;         /* 0 = decoded frame ready, 1 = need more input, <0 = error */
    uint32_t out_width;      /* aligned NV12 stride (bytes per Y row) */
    uint32_t out_height;     /* aligned NV12 height (Y plane height) */
    uint32_t crop_width;
    uint32_t crop_height;
    uint32_t bit_depth;      /* 8 (NV12) or 10 (P010) */
    uint32_t picture_type;
    uint32_t out_bytes;      /* bytes written immediately after this header */
    uint64_t timestamp_us;
    uint32_t frames_decoded;
    uint32_t irq_count;
} WIN_IRIS_DECODE_RESP;

/* ---- Hardware Video Encoder (H.264 / HEVC, NV12 / P010 -> Annex-B) IOCTL Payloads ---- */

typedef struct _IRIS_ENC_CREATE_REQ {
    uint32_t codec;             /* IRIS_CODEC_H264 or IRIS_CODEC_HEVC */
    uint32_t width;             /* raw frame width (64..4096, even) */
    uint32_t height;            /* raw frame height (64..2304, even) */
    uint32_t fps;               /* target frame rate (1..120, 0 = default 30) */
    uint32_t flags;             /* IRIS_ENC_CFG_* */
} IRIS_ENC_CREATE_REQ;

typedef struct _IRIS_ENC_CREATE_RESP {
    int32_t  status;            /* 0 = OK, negative = -errno */
    uint32_t session_handle;    /* 1..MAX_SESSIONS */
    uint32_t aligned_stride;    /* NV12 (128B-aligned) or P010 (256B-aligned) row stride */
    uint32_t aligned_scanline;  /* luma scanlines (32-line aligned) */
    uint32_t nv12_buf_size;     /* aligned NV12/P010 input buffer size in bytes */
    uint32_t bitstream_buf_size;/* Annex-B output buffer capacity in bytes */
} IRIS_ENC_CREATE_RESP;

typedef struct _IRIS_ENC_CONFIG_REQ {
    uint32_t session_handle;
    uint32_t width;             /* raw width (0 = keep current) */
    uint32_t height;            /* raw height (0 = keep current) */
    uint32_t stride;            /* 0 = auto 128B-aligned (NV12) or 256B-aligned (P010) */
    uint32_t scanline;          /* 0 = auto 32-line aligned */
    uint32_t fps;               /* 0 = keep current */
    uint32_t bitrate_bps;       /* HFI_PROP_TOTAL_BITRATE (0 = default 20 Mbps) */
    uint32_t bitrate_mode;      /* IRIS_ENC_RC_VBR (0) or IRIS_ENC_RC_CBR (1) */
    uint32_t gop_p_frames;      /* HFI_PROP_MAX_GOP_FRAMES (0 = default 2*fps - 1) */
    uint32_t profile;           /* V4L2 profile enum or IRIS_ENC_DEFAULT_PARAM */
    uint32_t level;             /* V4L2 level enum or IRIS_ENC_DEFAULT_PARAM */
    uint32_t flags;             /* IRIS_ENC_CFG_* */
} IRIS_ENC_CONFIG_REQ;

typedef struct _IRIS_ENC_CONFIG_RESP {
    int32_t  status;            /* 0 = OK, negative = -errno */
    uint32_t aligned_stride;
    uint32_t aligned_scanline;
    uint32_t nv12_buf_size;
    uint32_t bitstream_buf_size;
    uint32_t reserved;
} IRIS_ENC_CONFIG_RESP;

/*
 * Variable-length METHOD_BUFFERED payload for IOCTL_IRIS_ENC_SUBMIT_FRAME:
 *   Input buffer:  IRIS_ENC_SUBMIT_REQ followed by `in_bytes` of NV12 or P010 pixel data.
 *   Output buffer: IRIS_ENC_SUBMIT_RESP followed by `out_bytes` of H.264/HEVC Annex-B bitstream.
 */
typedef struct _IRIS_ENC_SUBMIT_REQ {
    uint32_t session_handle;
    uint32_t flags;             /* IRIS_ENC_FLAG_FORCE_KEYFRAME | IRIS_ENC_FLAG_DRAIN */
    uint64_t timestamp_us;
    uint32_t in_stride;         /* caller row stride in bytes (0 = width for NV12, width*2 for P010) */
    uint32_t in_scanline;       /* caller luma rows (0 = height) */
    uint32_t in_bytes;          /* NV12/P010 payload bytes following this header */
    uint32_t reserved;
} IRIS_ENC_SUBMIT_REQ;

typedef struct _IRIS_ENC_SUBMIT_RESP {
    int32_t  status;            /* 0 = Annex-B frame ready, 1 = buffered, <0 = error */
    uint32_t out_bytes;         /* Annex-B bytes written immediately after this header */
    uint32_t picture_type;      /* HFI_GEN2_PICTURE_* */
    uint32_t is_keyframe;       /* 1 if IDR/I sync frame */
    uint64_t timestamp_us;
    uint32_t frames_encoded;
    uint32_t irq_count;
} IRIS_ENC_SUBMIT_RESP;
