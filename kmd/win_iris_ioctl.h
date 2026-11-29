#pragma once
/*
 * win_iris_ioctl.h - Shared User/Kernel ABI for WinQcomIris (SM8550 Iris v3 VPU).
 * Device symbolic link: \\.\WinQcomIris
 */
#include <stdint.h>

#define WIN_IRIS_ABI_VERSION        0x00010000U

#define IOCTL_IRIS_GET_INFO         0x00222000U
#define IOCTL_IRIS_OPEN_SESSION     0x00222004U
#define IOCTL_IRIS_DECODE_FRAME     0x00222008U
#define IOCTL_IRIS_FLUSH_DRAIN      0x0022200CU
#define IOCTL_IRIS_CLOSE_SESSION    0x00222010U

/* Codec enum matching enum qcom_iris_codec */
#define WIN_IRIS_CODEC_H264         0U
#define WIN_IRIS_CODEC_HEVC         1U
#define WIN_IRIS_CODEC_VP9          2U
#define WIN_IRIS_CODEC_AV1          3U

#define WIN_IRIS_CODEC_MASK_ALL     ((1U << 0) | (1U << 1) | (1U << 2) | (1U << 3))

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
