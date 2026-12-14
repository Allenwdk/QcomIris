/*
 * QcomIris.c - Native Windows 11 ARM64 SM8550 Iris v3 Hardware Video Codec KMD
 * for Xiaomi Pad 6S Pro (sheng, ACPI\SHNG0008\0).
 *
 * Strictly interrupt-driven (GIC_SPI 174 / GSIV 0xCE, ZERO polling):
 *   - Apps SMMU (0x15000000) 4K Stage-1 domain for SIDs 0x1940 & 0x1947 (ArmSmmu4K + Sm8550AppsSmmu)
 *   - VIDEO_CC (0x0AAF0000) + GCC clocks/GDSCs/resets (Sm8550VideoCc, MVS0 1332 MHz / core 444 MHz)
 *   - RPMh nominal rails (mmcx.lvl, mxc.lvl, MM1)
 *   - PAS 9 firmware authentication (C:\Windows\System32\drivers\WinShengFw\fw_video\vpu30_4v.mbn)
 *     + tz_cp_config_vpu3 SCM (0x0C, 0x08)
 *   - Mainline HFI Gen2 Core + Session state machine:
 *       * Decoder: H.264 / HEVC / VP9 / AV1 -> NV12 / P010
 *       * Encoder: NV12 -> H.264 / HEVC Annex-B
 *   - Exposes \\.\QcomIris (and legacy alias \\.\WinQcomIris) IOCTLs for QcomIrisMft.dll and iris_verify.exe
 */
#include "win_hid_irq.h"
#include "winsheng_klog.h"
#include "win_iris_ioctl.h"
#include "adreno740_dmabuf.h"
#include "iris_out_fifo.h"

#include "QcomIrisCore.h"
#include "QcomIrisSession.h"
#include "QcomIrisMmu.h"
#include "QcomIrisHfi.h"
#include "QcomIrisVpu.h"
#include "QcomMdt.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "Sm8550AppsSmmu.h"
#include "Sm8550VideoCc.h"

/* Non-contiguous scatter-gather MDL APIs (exported by ntoskrnl.exe on Windows 11 ARM64) */
#define IRIS_MM_ALLOCATE_FULLY_REQUIRED 0x00000004U
#define IRIS_NORMAL_PAGE_PRIORITY       16U
#define IRIS_MDL_MAPPING_NO_EXECUTE     0x40000000U

typedef ULONG_PTR IRIS_PFN_NUMBER, *PIRIS_PFN_NUMBER;
typedef struct _IRIS_MDL {
    struct _IRIS_MDL *Next;
    int16_t           Size;
    int16_t           MdlFlags;
    uint16_t          AllocationProcessorNumber;
    uint16_t          Reserved;
    PVOID             Process;
    PVOID             MappedSystemVa;
    PVOID             StartVa;
    ULONG             ByteCount;
    ULONG             ByteOffset;
} IRIS_MDL, *PIRIS_MDL;
_Static_assert(sizeof(IRIS_MDL) == 48U, "Windows ARM64 MDL header must be 48 bytes");

DLLIMPORT PIRIS_MDL NTAPI MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS LowAddress,
                                                  PHYSICAL_ADDRESS HighAddress,
                                                  PHYSICAL_ADDRESS SkipBytes,
                                                  SIZE_T TotalBytes,
                                                  ULONG CacheType,
                                                  ULONG Flags);
DLLIMPORT PVOID     NTAPI MmMapLockedPagesSpecifyCache(PIRIS_MDL MemoryDescriptorList,
                                                       UCHAR AccessMode,
                                                       ULONG CacheType,
                                                       PVOID RequestedAddress,
                                                       ULONG BugCheckOnFailure,
                                                       ULONG Priority);
DLLIMPORT VOID      NTAPI MmUnmapLockedPages(PVOID BaseAddress, PIRIS_MDL MemoryDescriptorList);
DLLIMPORT VOID      NTAPI MmFreePagesFromMdl(PIRIS_MDL MemoryDescriptorList);
DLLIMPORT VOID      NTAPI IoFreeMdl(PIRIS_MDL Mdl);
DLLIMPORT PVOID     NTAPI IoGetCurrentProcess(VOID);

#define IRIS_POOL_TAG               0x53495249U /* 'IRIS' */
#define PA_APPS_RSC                 0x17A20000ULL
#define SZ_APPS_RSC                 0x00010000U
#define PA_CMD_DB                   0x81C60000ULL
#define SZ_CMD_DB                   0x00020000U
#define PA_VIDEO_CARVEOUT           0x9BB00000ULL
#define SZ_VIDEO_CARVEOUT           0x00700000U

#define IRIS_MVS0_HZ                1332000000U
#define IRIS_RSC_TCS_BASE           0x0D00U
#define IRIS_OWNED_TCS              2U
#define IRIS_LEVEL_NOMINAL          256U
#define IRIS_SMMU_POLL_BUDGET       1000U

/* Wrapper interrupt registers (from IrisVpu.c) */
#define IRIS_WRAPPER_INTR_STATUS    0xB000CU
#define IRIS_WRAPPER_INTR_MASK      0xB0010U
#define IRIS_INTR_BITS              ((1U << 2) | (1U << 3)) /* A2HCPU | A2HWD */

/* SCM constants */
#define IRIS_SCM_SVC_BOOT           0x01U
#define IRIS_SCM_BOOT_REMOTE_STATE  0x0AU
#define IRIS_SCM_SVC_MP             0x0CU
#define IRIS_SCM_MP_VIDEO_VAR       0x08U

#define MAX_TABLE_PAGES             1024U
#define MAX_INPUT_BUFS              4U
#define MAX_OUTPUT_BUFS             24U
#define MAX_SESSIONS                16U

/* Freestanding libc shims required by clang + kits */
void *memset(void *dst, int v, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)v;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (p[i] != q[i]) return (int)p[i] - (int)q[i];
    }
    return 0;
}
size_t strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}
int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == 0) return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
    }
    return 0;
}

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}
static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void clean_to_poc(const volatile void *addr, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = (uintptr_t)4U << ((ctr >> 16) & 0xFU);
    if (line < 16U) line = 64U;
    uintptr_t p = (uintptr_t)addr & ~(line - 1U);
    uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static void sleep_ms(ULONG ms) {
    LARGE_INTEGER li;
    li.QuadPart = -(LONGLONG)ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &li);
}
static uint64_t now_ms_host(void) {
    LARGE_INTEGER freq = {0};
    LARGE_INTEGER ctr = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0) return 0;
    return ((uint64_t)ctr.QuadPart * 1000ULL) / (uint64_t)freq.QuadPart;
}

/* Detect standalone VP9 invisible (show_frame == 0) alt-ref frames (excluding superframes).
 * VP9 alt-ref frames decode into Iris internal DPB without producing a display FBD; returning
 * immediately after queueing them prevents an 80 ms stall on every alt-ref (3-6x/sec at 4K60). */
static BOOLEAN iris_vp9_is_invisible_frame(const uint8_t *b, uint32_t len) {
    if (!b || len < 1U) return FALSE;
    /* Check VP9 superframe footer: if present, the superframe ends with a visible frame */
    if (len >= 2U && (b[len - 1U] & 0xE0U) == 0xC0U) {
        uint32_t marker = b[len - 1U];
        uint32_t bytes_per_sz = ((marker >> 3) & 3U) + 1U;
        uint32_t n_frames = (marker & 7U) + 1U;
        uint32_t idx_sz = 2U + n_frames * bytes_per_sz;
        if (idx_sz <= len && b[len - idx_sz] == marker) {
            return FALSE;
        }
    }
    uint32_t b0 = b[0];
    if ((b0 >> 6) != 2U) return FALSE; /* frame_marker must be 0b10 */
    uint32_t profile = ((b0 >> 5) & 1U) | (((b0 >> 4) & 1U) << 1);
    uint32_t show_existing = (profile == 3U) ? ((b0 >> 2) & 1U) : ((b0 >> 3) & 1U);
    if (show_existing != 0U) return FALSE; /* show_existing_frame emits a visible frame */
    uint32_t show_frame = (profile == 3U) ? (b0 & 1U) : ((b0 >> 1) & 1U);
    return (show_frame == 0U) ? TRUE : FALSE;
}

/* ---- SMMU Table Pages & DMA Buffer Tracking ---- */
typedef struct _IRIS_TABLE_PAGE {
    uint64_t phys;
    volatile uint64_t *va;
} IRIS_TABLE_PAGE;

typedef struct _IRIS_DMA_BUF {
    PVOID     va;
    PIRIS_MDL mdl;        /* non-NULL for scatter-gather MmAllocatePagesForMdlEx buffers */
    uint64_t  phys;       /* physical address for contiguous buffers */
    uint32_t  iova;
    uint32_t  bytes;
    BOOLEAN   mapped;
    BOOLEAN   external_gpu; /* TRUE when backed by pinned Adreno740 GEM BO (zero-copy dma-buf) */
    uint32_t  gem_handle;
    PVOID     gem_cookie;
} IRIS_DMA_BUF;

typedef struct _IRIS_USER_SESSION {
    BOOLEAN                   in_use;
    BOOLEAN                   is_encoder;
    BOOLEAN                   enc_started;
    BOOLEAN                   decode_order;
    BOOLEAN                   external_out_bufs;
    struct qcom_iris_session  sess;
    KEVENT                    ev_resp;
    KEVENT                    ev_frame;
    KSPIN_LOCK                fifo_lock;
    IRIS_OUT_FIFO             out_fifo;
    BOOLEAN                   sc_received;
    BOOLEAN                   drc_pending;
    BOOLEAN                   drc_last_seen;
    BOOLEAN                   draining;
    BOOLEAN                   drain_last_seen;
    BOOLEAN                   out_started;
    BOOLEAN                   failed_flag;
    uint32_t                  fail_hfi_err;
    struct qcom_iris_stream_info sc_info;
    struct qcom_iris_stream_info pending_sc_info;
    uint32_t                  frames_decoded;
    uint32_t                  frames_encoded;
    uint32_t                  enc_nv12_size;
    uint32_t                  enc_bs_size;
    IRIS_DMA_BUF              in_bufs[MAX_INPUT_BUFS];
    BOOLEAN                   in_buf_busy[MAX_INPUT_BUFS];
    IRIS_DMA_BUF              out_bufs[MAX_OUTPUT_BUFS];
    BOOLEAN                   out_buf_in_hw[MAX_OUTPUT_BUFS];
    BOOLEAN                   out_buf_held_by_gpu[MAX_OUTPUT_BUFS];
    uint32_t                  out_buf_retry_mask;
    uint32_t                  out_buf_count;
    uint32_t                  out_buf_size;
    uint32_t                  zero_out_seq;
} IRIS_USER_SESSION;

typedef struct _IRIS_EXT {
    PDEVICE_OBJECT     fdo;
    PDEVICE_OBJECT     pdo;
    PDEVICE_OBJECT     lower;
    uint32_t           open_handles;
    BOOLEAN            started;
    BOOLEAN            hw_ready;
    BOOLEAN            power_d3;

    volatile uint8_t  *vpu_va;
    volatile uint8_t  *gcc_va;
    volatile uint8_t  *videocc_va;
    volatile uint8_t  *smmu_va;
    volatile uint8_t  *rsc_va;

    PKINTERRUPT        irq_obj;
    KDPC               irq_dpc;
    KEVENT             irq_evt;
    KEVENT             init_evt;
    KEVENT             pm_evt;
    KEVENT             core_mutex; /* Binary SynchronizationEvent used as sleepable lock! */
    volatile LONG      stop_req;
    volatile LONG      irq_pending;
    volatile LONG      irq_enabled;
    volatile LONG      recovery_armed;
    volatile LONG      suspend_armed;
    volatile LONG      pm_resume_pending;
    uint64_t           recovery_due_ms;
    uint64_t           suspend_due_ms;
    PVOID              irq_thread;
    PVOID              pm_thread;

    struct qcom_iris_core      core;
    struct qcom_iris_session_ops sess_ops;
    struct qcom_iris_vpu_io    vpu_io;
    struct sm8550_video_cc_io  cc_io;
    struct sm8550_video_cc_state cc_state;
    struct sm8550_apps_smmu_domain smmu_dom;
    struct qcom_iris_mmu       mmu;
    ArmSmmu4KTablePages        tbl_prov;

    IRIS_TABLE_PAGE    tbl_pages[MAX_TABLE_PAGES];
    uint32_t           tbl_count;
    uint64_t           phys_limit;
    IRIS_DMA_BUF       uc_buf;

    BOOLEAN            rpmh_voted;
    uint32_t           rpmh_mask;
    uint32_t           irq_count;
    uint32_t           irq_passes;
    int32_t            fw_load_rc;
    uint32_t           videocc_fail;
    int32_t            scm_x0;
    uint32_t           scm_x1;
    int32_t            init_rc;
    BOOLEAN            init_signalled;

    IRIS_USER_SESSION *sessions[MAX_SESSIONS];
    PCALLBACK_OBJECT   dmabuf_cb;
} IRIS_EXT;

static WINSHENG_KLOG g_IrisLog;
static const WCHAR   g_IrisLogPath[]       = L"\\??\\C:\\Users\\Public\\winsheng_iris.log";
static const WCHAR   g_IrisFwPath[]        = L"\\??\\C:\\Windows\\System32\\drivers\\WinShengFw\\fw_video\\vpu30_4v.mbn";
static const WCHAR   g_IrisDevName[]       = L"\\Device\\QcomIris";
static const WCHAR   g_IrisSymLink[]       = L"\\DosDevices\\QcomIris";
static const WCHAR   g_IrisLegacySymLink[] = L"\\DosDevices\\WinQcomIris";

static void iris_lock(IRIS_EXT *e) {
    (void)KeWaitForSingleObject(&e->core_mutex, Executive, KernelMode, FALSE, NULL);
}
static void iris_unlock(IRIS_EXT *e) {
    KeSetEvent(&e->core_mutex, IO_NO_INCREMENT, FALSE);
}

/* ---- SCM Helper ---- */
typedef struct { int64_t x0; uint64_t x1; } IRIS_SCM_RET;
static IRIS_SCM_RET iris_scm(IRIS_EXT *e, uint32_t svc, uint32_t cmd, unsigned cnt,
                             uint64_t a, uint64_t b, uint64_t c, uint64_t d, BOOLEAN rw2) {
    IRIS_SCM_RET res = { -1, 0 };
    uint32_t arginfo = qcom_scm_args(cnt, 0, rw2 ? QCOM_SCM_RW : 0, 0);
    for (unsigned busy = 0; busy < 20U; busy++) {
        uint64_t fn = qcom_scm_fn(svc, cmd), sess = 0;
        for (unsigned r = 0; r < 100000U; r++) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = d;
            register uint64_t x6 __asm__("x6") = sess;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res.x0 = (int64_t)x0; res.x1 = x1;
            if (res.x0 != QCOM_SCM_INTERRUPTED) break;
            fn = QCOM_SCM_INTERRUPTED;
            sess = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        sleep_ms(30);
    }
    if (res.x0 != 0 || res.x1 != 0) {
        e->scm_x0 = (int32_t)res.x0;
        e->scm_x1 = (uint32_t)res.x1;
    }
    return res;
}

/* ---- SMMU Table Page Provider ---- */
static int tbl_alloc(void *cookie, uint64_t *physical, volatile uint64_t **mapping) {
    IRIS_EXT *e = (IRIS_EXT *)cookie;
    if (e->tbl_count >= MAX_TABLE_PAGES) return 1;
    PHYSICAL_ADDRESS lo, hi, bd;
    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)((e->phys_limit - 1ULL) & ~0xFFFULL);
    bd.QuadPart = 0;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(4096U, lo, hi, bd, MmCached);
    if (!va) return 1;
    uint64_t pa = (uint64_t)MmGetPhysicalAddress(va).QuadPart;
    if (!pa || (pa & 0xFFFULL) || pa >= e->phys_limit) {
        MmFreeContiguousMemorySpecifyCache(va, 4096U, MmCached);
        return 1;
    }
    memset(va, 0, 4096U);
    clean_to_poc(va, 4096U);
    e->tbl_pages[e->tbl_count].phys = pa;
    e->tbl_pages[e->tbl_count].va   = (volatile uint64_t *)va;
    e->tbl_count++;
    *physical = pa;
    *mapping  = (volatile uint64_t *)va;
    return 0;
}
static volatile uint64_t *tbl_find(void *cookie, uint64_t physical) {
    IRIS_EXT *e = (IRIS_EXT *)cookie;
    for (uint32_t i = 0; i < e->tbl_count; i++) {
        if (e->tbl_pages[i].phys == physical) return e->tbl_pages[i].va;
    }
    return NULL;
}
static int tbl_overlaps(void *cookie, uint64_t physical, uint64_t bytes) {
    IRIS_EXT *e = (IRIS_EXT *)cookie;
    for (uint32_t i = 0; i < e->tbl_count; i++) {
        uint64_t tp = e->tbl_pages[i].phys;
        if (tp < physical + bytes && tp + 4096ULL > physical) return 1;
    }
    return 0;
}
static int tbl_publish(void *cookie, volatile uint64_t *page, size_t bytes) {
    (void)cookie;
    clean_to_poc(page, bytes);
    return 0;
}

/* ---- Register I/O Callbacks ---- */
static uint32_t cb_vpu_rd(void *ctx, uint32_t off) { return rd32(((IRIS_EXT *)ctx)->vpu_va, off); }
static void cb_vpu_wr(void *ctx, uint32_t off, uint32_t v) { wr32(((IRIS_EXT *)ctx)->vpu_va, off, v); }
static void cb_delay_us(void *ctx, unsigned us) { (void)ctx; KeStallExecutionProcessor(us); }

static uint32_t cb_cc_rd(void *ctx, enum sm8550_video_cc_window w, uint32_t off) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    return rd32(w == Sm8550VideoGcc ? e->gcc_va : e->videocc_va, off);
}
static void cb_cc_wr(void *ctx, enum sm8550_video_cc_window w, uint32_t off, uint32_t v) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    wr32(w == Sm8550VideoGcc ? e->gcc_va : e->videocc_va, off, v);
}

static uint32_t cb_smmu_rd(void *ctx, uint32_t off) { return rd32(((IRIS_EXT *)ctx)->smmu_va, off); }
static void cb_smmu_wr(void *ctx, uint32_t off, uint32_t v) { wr32(((IRIS_EXT *)ctx)->smmu_va, off, v); }
static int cb_kit_rd32(void *ctx, size_t at, uint32_t *val) {
    if (at + 4U > (size_t)SM8550_APPS_SMMU_SIZE) return 1;
    *val = rd32(((IRIS_EXT *)ctx)->smmu_va, (uint32_t)at);
    return 0;
}
static int cb_kit_rd64(void *ctx, size_t at, uint64_t *val) {
    if (at + 8U > (size_t)SM8550_APPS_SMMU_SIZE || (at & 7U)) return 1;
    *val = *(volatile uint64_t *)(((IRIS_EXT *)ctx)->smmu_va + at);
    return 0;
}
static int cb_kit_wr32(void *ctx, size_t at, uint32_t val) {
    if (at + 4U > (size_t)SM8550_APPS_SMMU_SIZE) return 1;
    wr32(((IRIS_EXT *)ctx)->smmu_va, (uint32_t)at, val);
    return 0;
}
static int cb_kit_wr64(void *ctx, size_t at, uint64_t val) {
    if (at + 8U > (size_t)SM8550_APPS_SMMU_SIZE || (at & 7U)) return 1;
    *(volatile uint64_t *)(((IRIS_EXT *)ctx)->smmu_va + at) = val;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int cb_kit_barrier(void *ctx) { (void)ctx; __asm__ volatile("dsb sy" ::: "memory"); return 0; }
static void *cb_host_alloc(void *ctx, size_t bytes) {
    (void)ctx;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, IRIS_POOL_TAG);
}
static void cb_host_free(void *ctx, void *p, size_t bytes) {
    (void)ctx; (void)bytes;
    if (p) ExFreePoolWithTag(p, IRIS_POOL_TAG);
}

/* ---- DMA Contiguous & Scatter-Gather SMMU Allocation ---- */
static int iris_dma_alloc_contiguous(IRIS_EXT *e, uint32_t bytes, uint32_t align, IRIS_DMA_BUF *out) {
    memset(out, 0, sizeof(*out));
    uint32_t sz = (bytes + 4095U) & ~4095U;
    if (sz == 0U) return -22;
    PHYSICAL_ADDRESS lo, hi, bd;
    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)((e->phys_limit - 1ULL) & ~0xFFFULL);
    bd.QuadPart = 0;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(sz, lo, hi, bd, MmCached);
    if (!va) return -12;
    uint64_t pa = (uint64_t)MmGetPhysicalAddress(va).QuadPart;
    if (!pa || (pa & 0xFFFULL) || pa + sz > e->phys_limit) {
        MmFreeContiguousMemorySpecifyCache(va, sz, MmCached);
        return -14;
    }
    memset(va, 0, sz);
    clean_to_poc(va, sz);
    struct qcom_iris_segment seg = { pa, sz };
    uint32_t iova = 0;
    int rc = qcom_iris_mmu_map(&e->mmu, &seg, 1U, align ? align : 4096U, &iova);
    if (rc != 0) {
        MmFreeContiguousMemorySpecifyCache(va, sz, MmCached);
        return rc;
    }
    out->va     = va;
    out->mdl    = NULL;
    out->phys   = pa;
    out->iova   = iova;
    out->bytes  = sz;
    out->mapped = TRUE;
    return 0;
}

static int iris_dma_alloc(IRIS_EXT *e, uint32_t bytes, uint32_t align, IRIS_DMA_BUF *out) {
    memset(out, 0, sizeof(*out));
    uint32_t sz = (bytes + 4095U) & ~4095U;
    if (sz == 0U) return -22;
    /* Single 4 KiB page is trivially contiguous */
    if (sz <= 4096U) {
        return iris_dma_alloc_contiguous(e, sz, align, out);
    }

    PHYSICAL_ADDRESS lo, hi, skip;
    lo.QuadPart   = 0;
    hi.QuadPart   = (LONGLONG)((e->phys_limit - 1ULL) & ~0xFFFULL);
    skip.QuadPart = 0;
    PIRIS_MDL mdl = MmAllocatePagesForMdlEx(lo, hi, skip, sz, MmCached, IRIS_MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl) return -12;
    if (mdl->ByteCount < sz) {
        MmFreePagesFromMdl(mdl);
        IoFreeMdl(mdl);
        return -12;
    }

    PVOID va = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                            IRIS_NORMAL_PAGE_PRIORITY | IRIS_MDL_MAPPING_NO_EXECUTE);
    if (!va) {
        MmFreePagesFromMdl(mdl);
        IoFreeMdl(mdl);
        return -12;
    }

    uint32_t num_pages = sz >> 12;
    struct qcom_iris_segment *segs = (struct qcom_iris_segment *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (SIZE_T)num_pages * sizeof(struct qcom_iris_segment), IRIS_POOL_TAG);
    if (!segs) {
        MmUnmapLockedPages(va, mdl);
        MmFreePagesFromMdl(mdl);
        IoFreeMdl(mdl);
        return -12;
    }

    const PIRIS_PFN_NUMBER pfns = (const PIRIS_PFN_NUMBER)(mdl + 1);
    size_t seg_cnt = 0U;
    for (uint32_t i = 0; i < num_pages; i++) {
        uint64_t pa = ((uint64_t)pfns[i]) << 12;
        if (!pa || pa + 4096ULL > e->phys_limit) {
            ExFreePoolWithTag(segs, IRIS_POOL_TAG);
            MmUnmapLockedPages(va, mdl);
            MmFreePagesFromMdl(mdl);
            IoFreeMdl(mdl);
            return -14;
        }
        if (seg_cnt > 0U && segs[seg_cnt - 1U].physical + segs[seg_cnt - 1U].bytes == pa) {
            segs[seg_cnt - 1U].bytes += 4096ULL;
        } else {
            segs[seg_cnt].physical = pa;
            segs[seg_cnt].bytes    = 4096ULL;
            seg_cnt++;
        }
    }

    memset(va, 0, sz);
    clean_to_poc(va, sz);

    uint32_t iova = 0;
    int rc = qcom_iris_mmu_map(&e->mmu, segs, seg_cnt, align ? align : 4096U, &iova);
    ExFreePoolWithTag(segs, IRIS_POOL_TAG);
    if (rc != 0) {
        MmUnmapLockedPages(va, mdl);
        MmFreePagesFromMdl(mdl);
        IoFreeMdl(mdl);
        return rc;
    }

    out->va     = va;
    out->mdl    = mdl;
    out->phys   = 0ULL;
    out->iova   = iova;
    out->bytes  = sz;
    out->mapped = TRUE;
    return 0;
}

static BOOLEAN iris_dmabuf_ensure_cb(IRIS_EXT *e) {
    if (e->dmabuf_cb != NULL) return TRUE;
    UNICODE_STRING cb_name;
    OBJECT_ATTRIBUTES oa;
    RtlInitUnicodeString(&cb_name, A740_DMABUF_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &cb_name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
    NTSTATUS st = ExCreateCallback(&e->dmabuf_cb, &oa, TRUE, TRUE);
    return (NT_SUCCESS(st) && e->dmabuf_cb != NULL) ? TRUE : FALSE;
}

static void iris_dmabuf_unpin(IRIS_EXT *e, uint32_t gem_handle, PVOID cookie) {
    if (!e || !e->dmabuf_cb || gem_handle == 0U) return;
    A740_DMABUF_REQ req;
    memset(&req, 0, sizeof(req));
    req.Magic     = A740_DMABUF_MAGIC;
    req.Version   = A740_DMABUF_VERSION;
    req.Op        = A740_DMABUF_OP_UNPIN;
    req.GemHandle = gem_handle;
    req.Cookie    = cookie;
    req.OutStatus = -1;
    ExNotifyCallback(e->dmabuf_cb, &req, NULL);
}

static int iris_dma_import_gpu_bo(IRIS_EXT *e, uint32_t gem_handle, uint32_t min_bytes,
                                  PVOID owner_proc, IRIS_DMA_BUF *out) {
    memset(out, 0, sizeof(*out));
    uint32_t sz = (min_bytes + 4095U) & ~4095U;
    if (gem_handle == 0U || sz == 0U) return -22;
    if (!iris_dmabuf_ensure_cb(e)) return -19;

    A740_DMABUF_REQ req;
    memset(&req, 0, sizeof(req));
    req.Magic        = A740_DMABUF_MAGIC;
    req.Version      = A740_DMABUF_VERSION;
    req.Op           = A740_DMABUF_OP_PIN;
    req.GemHandle    = gem_handle;
    req.OwnerProcess = owner_proc;
    req.OutStatus    = -1;
    ExNotifyCallback(e->dmabuf_cb, &req, NULL);
    if (req.OutStatus != 0 || !req.OutMdl || req.OutSize < (unsigned long long)sz) {
        if (req.OutStatus == 0 && req.Cookie) {
            iris_dmabuf_unpin(e, gem_handle, req.Cookie);
        }
        return (req.OutStatus == 0) ? -22 : -13;
    }

    PIRIS_MDL mdl = (PIRIS_MDL)req.OutMdl;
    if (mdl->ByteCount < sz || (mdl->ByteOffset & 4095U) != 0U) {
        iris_dmabuf_unpin(e, gem_handle, req.Cookie);
        return -22;
    }

    uint32_t num_pages = sz >> 12;
    struct qcom_iris_segment *segs = (struct qcom_iris_segment *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (SIZE_T)num_pages * sizeof(struct qcom_iris_segment), IRIS_POOL_TAG);
    if (!segs) {
        iris_dmabuf_unpin(e, gem_handle, req.Cookie);
        return -12;
    }

    const PIRIS_PFN_NUMBER pfns = (const PIRIS_PFN_NUMBER)(mdl + 1);
    size_t seg_cnt = 0U;
    for (uint32_t i = 0; i < num_pages; i++) {
        uint64_t pa = ((uint64_t)pfns[i]) << 12;
        if (!pa || pa + 4096ULL > e->phys_limit) {
            ExFreePoolWithTag(segs, IRIS_POOL_TAG);
            iris_dmabuf_unpin(e, gem_handle, req.Cookie);
            return -14;
        }
        if (seg_cnt > 0U && segs[seg_cnt - 1U].physical + segs[seg_cnt - 1U].bytes == pa) {
            segs[seg_cnt - 1U].bytes += 4096ULL;
        } else {
            segs[seg_cnt].physical = pa;
            segs[seg_cnt].bytes    = 4096ULL;
            seg_cnt++;
        }
    }

    /* Match Adreno 740 SMMU cacheability: MSM_BO_WC -> NC OSH (MAIR0=0x44, zero cache flush!);
     * MSM_BO_CACHED -> WBWA ISH (MAIR1=0xFF). */
    BOOLEAN is_wc = ((req.OutFlags & A740_DMABUF_FLAG_WC) != 0U) ? TRUE : FALSE;
    uint32_t iova = 0;
    int rc = qcom_iris_mmu_map_attr(&e->mmu, segs, seg_cnt, 4096U,
                                    is_wc ? 0U : 1U, is_wc ? 2U : 3U, &iova);
    ExFreePoolWithTag(segs, IRIS_POOL_TAG);
    if (rc != 0) {
        iris_dmabuf_unpin(e, gem_handle, req.Cookie);
        return rc;
    }

    out->va           = NULL;
    out->mdl          = NULL;
    out->phys         = 0ULL;
    out->iova         = iova;
    out->bytes        = sz;
    out->mapped       = TRUE;
    out->external_gpu = TRUE;
    out->gem_handle   = gem_handle;
    out->gem_cookie   = req.Cookie;
    return 0;
}

static void iris_dma_free(IRIS_EXT *e, IRIS_DMA_BUF *b) {
    if (!b || (!b->va && !b->external_gpu)) return;
    if (b->mapped) {
        if (qcom_iris_mmu_unmap(&e->mmu, b->iova, b->bytes) != 0) {
            /* Keep buffer pinned if unmap failed so VPU cannot fault on freed RAM */
            memset(b, 0, sizeof(*b));
            return;
        }
    }
    if (b->external_gpu) {
        iris_dmabuf_unpin(e, b->gem_handle, b->gem_cookie);
    } else if (b->mdl) {
        MmUnmapLockedPages(b->va, b->mdl);
        MmFreePagesFromMdl(b->mdl);
        IoFreeMdl(b->mdl);
    } else if (b->va) {
        MmFreeContiguousMemorySpecifyCache(b->va, b->bytes, MmCached);
    }
    memset(b, 0, sizeof(*b));
}

/* ---- RPMh Votes (mmcx.lvl, mxc.lvl, MM1) ---- */
static BOOLEAN iris_vote_rpmh(IRIS_EXT *e) {
    if (e->rpmh_voted) return TRUE;
    uint8_t *db = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, SZ_CMD_DB, IRIS_POOL_TAG);
    if (!db) return FALSE;
    PHYSICAL_ADDRESS pa; pa.QuadPart = (LONGLONG)PA_CMD_DB;
    volatile uint8_t *dbva = (volatile uint8_t *)MmMapIoSpace(pa, SZ_CMD_DB, MmNonCached);
    if (!dbva) { ExFreePoolWithTag(db, IRIS_POOL_TAG); return FALSE; }
    for (uint32_t i = 0; i < SZ_CMD_DB; i += 4U) {
        uint32_t w = rd32(dbva, i);
        db[i]=w&0xFF; db[i+1]=(w>>8)&0xFF; db[i+2]=(w>>16)&0xFF; db[i+3]=(w>>24)&0xFF;
    }
    MmUnmapIoSpace((PVOID)dbva, SZ_CMD_DB);

    QcomRscLayout layout = qcom_rsc_layout(rd32(e->rsc_va, 0));
    QcomRpmhResource mmcx, mxc, mm1;
    uint32_t mmcx_lvl = 0, mxc_lvl = 0;
    e->rpmh_mask = 0;
    if (qcom_cmd_db_find(db, SZ_CMD_DB, "mmcx.lvl", &mmcx) == 0 &&
        qcom_rpmh_level_index(&mmcx, IRIS_LEVEL_NOMINAL, &mmcx_lvl) == 0) e->rpmh_mask |= 1U;
    if (qcom_cmd_db_find(db, SZ_CMD_DB, "mxc.lvl", &mxc) == 0 &&
        qcom_rpmh_level_index(&mxc, IRIS_LEVEL_NOMINAL, &mxc_lvl) == 0) e->rpmh_mask |= 2U;
    if (qcom_cmd_db_find(db, SZ_CMD_DB, "MM1", &mm1) == 0) e->rpmh_mask |= 4U;
    ExFreePoolWithTag(db, IRIS_POOL_TAG);

    if (e->rpmh_mask != 7U) return FALSE;

    uint32_t addrs[3] = { mxc.address, mmcx.address, mm1.address };
    uint32_t vals[3]  = { mxc_lvl, mmcx_lvl, (1U << 30) | (1U << 29) | 1U };
    for (unsigned k = 0; k < 3U; k++) {
        QcomRpmhWrite w[16];
        unsigned n = qcom_rpmh_active_request(&layout, IRIS_OWNED_TCS, &addrs[k], &vals[k], 1U, w, 16U);
        for (unsigned i = 0; i < n; i++) wr32(e->rsc_va, IRIS_RSC_TCS_BASE + w[i].offset, w[i].value);
        sleep_ms(2);
        unsigned m = qcom_rpmh_finish(&layout, IRIS_OWNED_TCS, w, 16U);
        for (unsigned i = 0; i < m; i++) wr32(e->rsc_va, IRIS_RSC_TCS_BASE + w[i].offset, w[i].value);
    }
    e->rpmh_voted = TRUE;
    return TRUE;
}

/* ---- Firmware Load (PAS 9 vpu30_4v.mbn + tz_cp_config_vpu3) ---- */
typedef struct { HANDLE fh; uint64_t size; } IRIS_FW_FILE;
static int fw_read_cb(void *ctx, uint64_t offset, void *to, size_t length) {
    IRIS_FW_FILE *f = (IRIS_FW_FILE *)ctx;
    uint8_t *dst = (uint8_t *)to;
    size_t done = 0;
    while (done < length) {
        IO_STATUS_BLOCK isb;
        LARGE_INTEGER off; off.QuadPart = (LONGLONG)(offset + done);
        ULONG chunk = (length - done > 262144U) ? 262144U : (ULONG)(length - done);
        NTSTATUS st = ZwReadFile(f->fh, NULL, NULL, NULL, &isb, dst + done, chunk, &off, NULL);
        if (!NT_SUCCESS(st) || isb.Information == 0U) return -5;
        done += (size_t)isb.Information;
    }
    return 0;
}

static int cb_load_firmware(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    UNICODE_STRING u; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK isb;
    IRIS_FW_FILE fw = { NULL, 0 };
    RtlInitUnicodeString(&u, g_IrisFwPath);
    InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&fw.fh, GENERIC_READ, &oa, &isb, NULL, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) { e->fw_load_rc = -2; return -2; }

    FILE_STANDARD_INFORMATION fsi;
    memset(&fsi, 0, sizeof(fsi));
    st = ZwQueryInformationFile(fw.fh, &isb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart <= 0) { ZwClose(fw.fh); e->fw_load_rc = -5; return -5; }
    fw.size = (uint64_t)fsi.EndOfFile.QuadPart;

    QcomMdtImage *img = (QcomMdtImage *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(QcomMdtImage), IRIS_POOL_TAG);
    if (!img) { ZwClose(fw.fh); e->fw_load_rc = -12; return -12; }
    int rc = qcom_mdt_parse(img, fw.size, fw_read_cb, &fw) ? -22 : 0;
    if (!rc && qcom_mdt_span(img) > SZ_VIDEO_CARVEOUT) rc = -22;

    uint64_t meta_bytes = rc ? 0 : qcom_mdt_metadata_size(img);
    SIZE_T meta_sz = (SIZE_T)((meta_bytes + 4095ULL) & ~4095ULL);
    PVOID meta_va = NULL;
    if (!rc) {
        PHYSICAL_ADDRESS lo, hi, bd;
        lo.QuadPart = 0; hi.QuadPart = 0x0000000FFFFFFFFFULL; bd.QuadPart = 0;
        meta_va = MmAllocateContiguousMemorySpecifyCache(meta_sz, lo, hi, bd, MmCached);
        if (!meta_va) rc = -12;
    }
    if (!rc) {
        if (qcom_mdt_metadata(img, fw_read_cb, &fw, (uint8_t *)meta_va, meta_bytes)) rc = -5;
        else clean_to_poc(meta_va, meta_sz);
    }
    if (!rc) {
        uint64_t meta_pa = (uint64_t)MmGetPhysicalAddress(meta_va).QuadPart;
        IRIS_SCM_RET r = iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE, 2, QCOM_IRIS_PAS_ID, meta_pa, 0, 0, TRUE);
        if (r.x0 != 0 || r.x1 != 0) rc = -101;
    }
    if (!rc && img->relocatable) {
        IRIS_SCM_RET r = iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP, 3, QCOM_IRIS_PAS_ID, PA_VIDEO_CARVEOUT, qcom_mdt_span(img), 0, FALSE);
        if (r.x0 != 0 || r.x1 != 0) rc = -102;
    }
    BOOLEAN initialized = (rc == 0);

    volatile uint8_t *carve_va = NULL;
    uint8_t *bounce = NULL;
    if (!rc) {
        PHYSICAL_ADDRESS cpa; cpa.QuadPart = (LONGLONG)PA_VIDEO_CARVEOUT;
        carve_va = (volatile uint8_t *)MmMapIoSpace(cpa, SZ_VIDEO_CARVEOUT, MmWriteCombined);
        bounce = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 262144U, IRIS_POOL_TAG);
        if (!carve_va || !bounce) rc = -12;
    }
    for (unsigned i = 0; !rc && i < img->count; i++) {
        const QcomMdtSegment *s = &img->segment[i];
        uint64_t at = 0;
        if (!s->load) continue;
        if (qcom_mdt_place(img, i, PA_VIDEO_CARVEOUT, SZ_VIDEO_CARVEOUT, &at)) { rc = -22; break; }
        volatile uint8_t *dst = carve_va + at;
        for (uint64_t done = 0; !rc && done < s->file_size;) {
            size_t n = (s->file_size - done > 262144ULL) ? 262144U : (size_t)(s->file_size - done);
            if (fw_read_cb(&fw, s->file_offset + done, bounce, n)) { rc = -5; break; }
            for (size_t k = 0; k < n; k++) dst[done + k] = bounce[k];
            done += n;
        }
        if (!rc && s->memory_size > s->file_size) {
            for (uint64_t k = s->file_size; k < s->memory_size; k++) dst[k] = 0;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) ExFreePoolWithTag(bounce, IRIS_POOL_TAG);
    if (carve_va) MmUnmapIoSpace((PVOID)carve_va, SZ_VIDEO_CARVEOUT);

    if (!rc) {
        IRIS_SCM_RET r = iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET, 1, QCOM_IRIS_PAS_ID, 0, 0, 0, FALSE);
        if (r.x0 != 0 || r.x1 != 0) rc = -103;
    }
    if (!rc) {
        /* tz_cp_config_vpu3 */
        IRIS_SCM_RET r = iris_scm(e, IRIS_SCM_SVC_MP, IRIS_SCM_MP_VIDEO_VAR, 4, 0, 0x25800000ULL, 0x01000000ULL, 0x24800000ULL, FALSE);
        if (r.x0 != 0 || r.x1 != 0) {
            (void)iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID, 0, 0, 0, FALSE);
            rc = -104;
        }
    } else if (initialized) {
        (void)iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID, 0, 0, 0, FALSE);
    }

    if (meta_va) MmFreeContiguousMemorySpecifyCache(meta_va, meta_sz, MmCached);
    ExFreePoolWithTag(img, IRIS_POOL_TAG);
    ZwClose(fw.fh);
    e->fw_load_rc = rc;
    klog_str(&g_IrisLog, "IRIS_FW_LOAD: rc="); klog_hex32(&g_IrisLog, (uint32_t)rc);
    klog_str(&g_IrisLog, " scm_x0="); klog_hex32(&g_IrisLog, (uint32_t)e->scm_x0);
    klog_str(&g_IrisLog, " scm_x1="); klog_hex32(&g_IrisLog, e->scm_x1);
    klog_nl(&g_IrisLog); klog_flush(&g_IrisLog, g_IrisLogPath);
    return rc;
}

static void cb_unload_firmware(void *ctx) {
    (void)iris_scm((IRIS_EXT *)ctx, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID, 0, 0, 0, FALSE);
}
static int cb_set_remote_state(void *ctx, bool resume) {
    IRIS_SCM_RET r = iris_scm((IRIS_EXT *)ctx, IRIS_SCM_SVC_BOOT, IRIS_SCM_BOOT_REMOTE_STATE, 2, resume ? 1ULL : 0ULL, 0, 0, 0, FALSE);
    return (r.x0 == 0 && r.x1 == 0) ? 0 : -5;
}

/* ---- Core Power & IRQ Callbacks ---- */
static int cb_power_on_ctrl(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!iris_vote_rpmh(e)) return -5;
    if (!sm8550_video_cc_configure(&e->cc_io, &e->cc_state, IRIS_MVS0_HZ) ||
        !sm8550_video_cc_controller_on(&e->cc_io, &e->cc_state)) {
        e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
        return -5;
    }
    return 0;
}
static int cb_power_on_hw(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (sm8550_video_cc_hardware_on(&e->cc_io, &e->cc_state)) return 0;
    e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
    return -5;
}
static int cb_set_hwmode(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    return sm8550_video_cc_hardware_mode(&e->cc_io, &e->cc_state, true) ? 0 : -5;
}
static void cb_power_off_hw(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    (void)sm8550_video_cc_hardware_mode(&e->cc_io, &e->cc_state, false);
    sm8550_video_cc_hardware_off(&e->cc_io, &e->cc_state);
}
static void cb_power_off_ctrl(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    sm8550_video_cc_controller_off(&e->cc_io, &e->cc_state);
}

static void iris_irq_unmask_hw(IRIS_EXT *e) {
    if (!e->vpu_va) return;
    __atomic_store_n(&e->irq_enabled, 1, __ATOMIC_RELEASE);
    uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
    wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m & ~IRIS_INTR_BITS);
}
static void iris_irq_mask_hw(IRIS_EXT *e) {
    if (!e->vpu_va) return;
    __atomic_store_n(&e->irq_enabled, 0, __ATOMIC_RELEASE);
    uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
    wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m | IRIS_INTR_BITS);
}
static void cb_enable_irq(void *ctx) { iris_irq_unmask_hw((IRIS_EXT *)ctx); }
static void cb_disable_irq(void *ctx) { iris_irq_mask_hw((IRIS_EXT *)ctx); }

static bool cb_wait_init(void *ctx, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (e->init_signalled) { e->init_signalled = FALSE; return true; }
    iris_unlock(e);
    LARGE_INTEGER to; to.QuadPart = -(LONGLONG)ms * 10000LL;
    (void)KeWaitForSingleObject(&e->init_evt, Executive, KernelMode, FALSE, &to);
    iris_lock(e);
    bool got = e->init_signalled ? true : false;
    e->init_signalled = FALSE;
    return got;
}
static void cb_signal_init(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    e->init_signalled = TRUE;
    KeSetEvent(&e->init_evt, IO_NO_INCREMENT, FALSE);
}
static void cb_schedule_recovery(void *ctx, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    __atomic_store_n(&e->recovery_due_ms, now_ms_host() + (uint64_t)ms, __ATOMIC_RELEASE);
    __atomic_store_n(&e->recovery_armed, 1, __ATOMIC_RELEASE);
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
}
static void cb_schedule_suspend(void *ctx, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    __atomic_store_n(&e->suspend_due_ms, now_ms_host() + (uint64_t)ms, __ATOMIC_RELEASE);
    __atomic_store_n(&e->suspend_armed, 1, __ATOMIC_RELEASE);
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
}
static uint64_t cb_now_ms(void *ctx) { (void)ctx; return now_ms_host(); }
static void cb_log_fw(void *ctx, const char *text) {
    (void)ctx;
    klog_str(&g_IrisLog, "IRIS_FW: "); klog_str(&g_IrisLog, text); klog_nl(&g_IrisLog);
    klog_flush(&g_IrisLog, g_IrisLogPath);
}

static const struct qcom_iris_core_ops g_CoreOps = {
    NULL,
    cb_power_on_ctrl, cb_power_on_hw, cb_set_hwmode, cb_power_off_hw, cb_power_off_ctrl,
    cb_load_firmware, cb_unload_firmware, cb_set_remote_state,
    cb_enable_irq, cb_disable_irq, cb_wait_init, cb_signal_init,
    cb_schedule_recovery, cb_schedule_suspend, cb_now_ms, cb_log_fw
};

/* ---- Interrupt ISR / DPC / Worker Thread & PM/Recovery Worker (ZERO polling!) ---- */
static VOID IrisIrqDpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2) {
    (void)Dpc; (void)A1; (void)A2;
    IRIS_EXT *e = (IRIS_EXT *)Ctx;
    KeSetEvent(&e->irq_evt, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN IrisIsr(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    (void)Interrupt;
    IRIS_EXT *e = (IRIS_EXT *)ServiceContext;
    if (!e->vpu_va || !__atomic_load_n(&e->irq_enabled, __ATOMIC_ACQUIRE)) return FALSE;
    /* Mask at VPU wrapper immediately so level-triggered SPI 174 cannot re-fire before worker drains HFI */
    uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
    wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m | IRIS_INTR_BITS);
    __atomic_fetch_add(&e->irq_count, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&e->irq_pending, 1, __ATOMIC_RELEASE);
    KeInsertQueueDpc(&e->irq_dpc, NULL, NULL);
    return TRUE;
}

static VOID IrisIrqWorker(PVOID Ctx) {
    IRIS_EXT *e = (IRIS_EXT *)Ctx;
    while (!__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE)) {
        (void)KeWaitForSingleObject(&e->irq_evt, Executive, KernelMode, FALSE, NULL);
        if (__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE)) break;
        if (!__atomic_exchange_n(&e->irq_pending, 0, __ATOMIC_ACQ_REL)) continue;
        iris_lock(e);
        bool reenable = qcom_iris_core_thread(&e->core);
        e->irq_passes++;
        /* Wake sessions waiting on standalone HFI_INFO_HFI_FLAG_PSC_LAST / DRAIN_LAST */
        for (uint32_t i = 0; i < MAX_SESSIONS; i++) {
            IRIS_USER_SESSION *us = e->sessions[i];
            if (!us) continue;
            if ((us->drc_pending && (us->sess.sub_state & QcomIrisSubDrcLast)) ||
                (us->draining && (us->sess.sub_state & QcomIrisSubDrainLast))) {
                if (us->sess.sub_state & QcomIrisSubDrcLast)   us->drc_last_seen   = TRUE;
                if (us->sess.sub_state & QcomIrisSubDrainLast) us->drain_last_seen = TRUE;
                KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
            }
        }
        if (reenable && e->core.powered) iris_irq_unmask_hw(e);
        iris_unlock(e);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID IrisPmWorker(PVOID Ctx) {
    IRIS_EXT *e = (IRIS_EXT *)Ctx;
    while (!__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&e->pm_resume_pending, 0, __ATOMIC_ACQ_REL)) {
            iris_lock(e);
            if (!e->power_d3 && e->smmu_va && e->mmu.programmed) {
                const struct sm8550_apps_smmu_io sio = { e, cb_smmu_rd, cb_smmu_wr };
                (void)sm8550_apps_smmu_route(&sio, &e->smmu_dom);
            }
            iris_unlock(e);
        }

        uint64_t now = now_ms_host();
        LONG rec_armed = __atomic_load_n(&e->recovery_armed, __ATOMIC_ACQUIRE);
        LONG sus_armed = __atomic_load_n(&e->suspend_armed, __ATOMIC_ACQUIRE);
        uint64_t rec_due = __atomic_load_n(&e->recovery_due_ms, __ATOMIC_ACQUIRE);
        uint64_t sus_due = __atomic_load_n(&e->suspend_due_ms, __ATOMIC_ACQUIRE);

        if (rec_armed && now >= rec_due) {
            __atomic_store_n(&e->recovery_armed, 0, __ATOMIC_RELEASE);
            iris_lock(e);
            if (e->started && e->hw_ready && !e->power_d3 && e->core.state == QcomIrisCoreError) {
                qcom_iris_core_recover(&e->core);
                klog_str(&g_IrisLog, "IRIS_PM: core recovery completed state=");
                klog_u32(&g_IrisLog, (uint32_t)e->core.state);
                klog_str(&g_IrisLog, " recoveries=");
                klog_u32(&g_IrisLog, (uint32_t)e->core.recoveries);
                klog_nl(&g_IrisLog); klog_flush(&g_IrisLog, g_IrisLogPath);
            }
            iris_unlock(e);
            continue;
        }
        if (sus_armed && now >= sus_due) {
            __atomic_store_n(&e->suspend_armed, 0, __ATOMIC_RELEASE);
            iris_lock(e);
            if (e->started && e->hw_ready && !e->power_d3 && e->core.state == QcomIrisCoreInit) {
                qcom_iris_core_autosuspend(&e->core);
            }
            iris_unlock(e);
            continue;
        }

        PLARGE_INTEGER pto = NULL;
        LARGE_INTEGER to;
        uint64_t next_due = 0ULL;
        if (rec_armed) next_due = rec_due;
        if (sus_armed && (next_due == 0ULL || sus_due < next_due)) next_due = sus_due;
        if (next_due != 0ULL) {
            uint64_t wait_ms = (next_due > now) ? (next_due - now) : 1ULL;
            if (wait_ms > 60000ULL) wait_ms = 60000ULL;
            to.QuadPart = -(LONGLONG)wait_ms * 10000LL;
            pto = &to;
        }
        (void)KeWaitForSingleObject(&e->pm_evt, Executive, KernelMode, FALSE, pto);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- Session Callbacks ---- */
static IRIS_USER_SESSION *find_us(IRIS_EXT *e, struct qcom_iris_session *s) {
    for (uint32_t i = 0; i < MAX_SESSIONS; i++) {
        if (e->sessions[i] && &e->sessions[i]->sess == s) return e->sessions[i];
    }
    return NULL;
}
static int sess_send_cb(void *ctx, const void *msg, uint32_t sz) {
    return qcom_iris_core_send(&((IRIS_EXT *)ctx)->core, msg, sz);
}
static int sess_alloc_cb(void *ctx, uint32_t bytes, uint64_t *dev_addr, void **handle) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    IRIS_DMA_BUF *b = (IRIS_DMA_BUF *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(IRIS_DMA_BUF), IRIS_POOL_TAG);
    if (!b) return -12;
    int rc = iris_dma_alloc(e, bytes, 4096U, b);
    if (rc) { ExFreePoolWithTag(b, IRIS_POOL_TAG); return rc; }
    *dev_addr = b->iova;
    *handle = b;
    return 0;
}
static void sess_rel_cb(void *ctx, void *handle) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    IRIS_DMA_BUF *b = (IRIS_DMA_BUF *)handle;
    if (!b) return;
    iris_dma_free(e, b);
    ExFreePoolWithTag(b, IRIS_POOL_TAG);
}
static bool sess_wait_cb(void *ctx, struct qcom_iris_session *s, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    IRIS_USER_SESSION *us = find_us(e, s);
    if (!us) return false;
    if (s->responded) return true;
    iris_unlock(e);
    LARGE_INTEGER to; to.QuadPart = -(LONGLONG)ms * 10000LL;
    (void)KeWaitForSingleObject(&us->ev_resp, Executive, KernelMode, FALSE, &to);
    iris_lock(e);
    return s->responded;
}
static void sess_signal_cb(void *ctx, struct qcom_iris_session *s) {
    IRIS_USER_SESSION *us = find_us((IRIS_EXT *)ctx, s);
    if (us) KeSetEvent(&us->ev_resp, IO_NO_INCREMENT, FALSE);
}
static BOOLEAN us_fifo_push(IRIS_USER_SESSION *us, const struct qcom_iris_frame *f) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&us->fifo_lock);
    bool ok = iris_out_fifo_push(&us->out_fifo, f);
    KeReleaseSpinLock(&us->fifo_lock, irql);
    return ok ? TRUE : FALSE;
}
static BOOLEAN us_fifo_pop(IRIS_USER_SESSION *us, struct qcom_iris_frame *out) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&us->fifo_lock);
    bool ok = iris_out_fifo_pop(&us->out_fifo, out);
    KeReleaseSpinLock(&us->fifo_lock, irql);
    return ok ? TRUE : FALSE;
}
static uint32_t us_fifo_count(IRIS_USER_SESSION *us) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&us->fifo_lock);
    uint32_t n = iris_out_fifo_count(&us->out_fifo);
    KeReleaseSpinLock(&us->fifo_lock, irql);
    return n;
}

static uint32_t iris_info_byte_stride(const struct qcom_iris_stream_info *si, const struct qcom_iris_session *s) {
    if (si && si->output_stride) return si->output_stride;
    if (si && si->output_width) {
        BOOLEAN is10 = ((si->bit_depth & 0xFFFFU) == 10U) ? TRUE : FALSE;
        return is10 ? ((si->output_width * 2U + 255U) & ~255U)
                    : ((si->output_width + 127U) & ~127U);
    }
    return s ? s->dst_stride : 0U;
}

static void sess_in_done_cb(void *ctx, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    IRIS_USER_SESSION *us = find_us((IRIS_EXT *)ctx, s);
    if (us) {
        if (f && f->index < MAX_INPUT_BUFS) us->in_buf_busy[f->index] = FALSE;
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}
static void us_retry_pending_outputs(IRIS_USER_SESSION *us) {
    if (!us || us->out_buf_retry_mask == 0U || us->drc_pending || !us->out_started ||
        us->sess.state != QcomIrisStreaming) {
        return;
    }
    uint32_t mask = us->out_buf_retry_mask;
    for (uint32_t k = 0; k < us->out_buf_count && k < MAX_OUTPUT_BUFS && k < 32U; k++) {
        uint32_t bit = (1U << k);
        if ((mask & bit) == 0U) continue;
        if (us->out_buf_in_hw[k] || us->out_buf_held_by_gpu[k] || !us->out_bufs[k].mapped) {
            us->out_buf_retry_mask &= ~bit;
            continue;
        }
        if (qcom_iris_session_queue_output(&us->sess, k, us->out_bufs[k].iova, us->out_bufs[k].bytes) == 0) {
            us->out_buf_in_hw[k] = TRUE;
            us->out_buf_retry_mask &= ~bit;
        }
    }
}

static void sess_out_done_cb(void *ctx, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    IRIS_USER_SESSION *us = find_us((IRIS_EXT *)ctx, s);
    if (us && f) {
        if (f->index < MAX_OUTPUT_BUFS) us->out_buf_in_hw[f->index] = FALSE;
        if (f->hfi_flags & HFI_BUF_FW_FLAG_PSC_LAST) us->drc_last_seen = TRUE;
        if (f->hfi_flags & HFI_BUF_FW_FLAG_LAST)     us->drain_last_seen = TRUE;

        if (f->data_size > 0U) {
            if (us_fifo_push(us, f)) {
                if (s->encoder) us->frames_encoded++;
                else us->frames_decoded++;
            } else if (f->index < us->out_buf_count && us->out_bufs[f->index].mapped &&
                       !us->drc_pending && s->state == QcomIrisStreaming) {
                /* FIFO full safety: immediately return buffer to VPU so it never leaks */
                if (qcom_iris_session_queue_output(s, f->index, us->out_bufs[f->index].iova, us->out_bufs[f->index].bytes) == 0)
                    us->out_buf_in_hw[f->index] = TRUE;
                else if (f->index < 32U)
                    us->out_buf_retry_mask |= (1U << f->index);
            }
        } else {
            /* 0-byte buffer (invisible alt-ref / EOS / PSC_LAST / skip): re-queue only if streaming normally */
            if (!(f->hfi_flags & (HFI_BUF_FW_FLAG_PSC_LAST | HFI_BUF_FW_FLAG_LAST))) {
                us->zero_out_seq++;
            }
            if (!us->drc_pending && !(f->hfi_flags & (HFI_BUF_FW_FLAG_PSC_LAST | HFI_BUF_FW_FLAG_LAST)) &&
                f->index < us->out_buf_count && us->out_bufs[f->index].mapped &&
                s->state == QcomIrisStreaming) {
                if (qcom_iris_session_queue_output(s, f->index, us->out_bufs[f->index].iova, us->out_bufs[f->index].bytes) == 0)
                    us->out_buf_in_hw[f->index] = TRUE;
                else if (f->index < 32U)
                    us->out_buf_retry_mask |= (1U << f->index);
            }
        }
        us_retry_pending_outputs(us);
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}
static void sess_sc_cb(void *ctx, struct qcom_iris_session *s, const struct qcom_iris_stream_info *info) {
    IRIS_USER_SESSION *us = find_us((IRIS_EXT *)ctx, s);
    if (us && info) {
        us->pending_sc_info = *info;
        us->sc_received = TRUE;
        if (us->out_started) {
            us->drc_pending = TRUE;
            us->drc_last_seen = FALSE;
        } else {
            us->sc_info = *info;
        }
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}
static void sess_failed_cb(void *ctx, struct qcom_iris_session *s, uint32_t err) {
    IRIS_USER_SESSION *us = find_us((IRIS_EXT *)ctx, s);
    if (us) {
        us->failed_flag = TRUE;
        us->fail_hfi_err = err;
        KeSetEvent(&us->ev_resp, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}

/* ---- Lazy Core Init ---- */
static int iris_ensure_core_ready(IRIS_EXT *e) {
    if (!e->hw_ready || e->power_d3) return -19;
    if (__atomic_exchange_n(&e->pm_resume_pending, 0, __ATOMIC_ACQ_REL)) {
        if (e->smmu_va && e->mmu.programmed) {
            const struct sm8550_apps_smmu_io sio = { e, cb_smmu_rd, cb_smmu_wr };
            (void)sm8550_apps_smmu_route(&sio, &e->smmu_dom);
        }
    }
    if (e->core.state == QcomIrisCoreInit) return 0;
    int rc = qcom_iris_core_get(&e->core);
    if (rc == 0) {
        rc = qcom_iris_core_init(&e->core);
        if (rc != 0) qcom_iris_core_put(&e->core);
    }
    e->init_rc = rc;
    klog_str(&g_IrisLog, "IRIS_CORE_INIT: rc="); klog_hex32(&g_IrisLog, (uint32_t)rc);
    klog_str(&g_IrisLog, " state="); klog_u32(&g_IrisLog, (uint32_t)e->core.state);
    klog_str(&g_IrisLog, " fw="); klog_str(&g_IrisLog, e->core.version);
    klog_str(&g_IrisLog, " irqs="); klog_u32(&g_IrisLog, e->irq_count);
    klog_nl(&g_IrisLog); klog_flush(&g_IrisLog, g_IrisLogPath);
    return rc;
}

static void iris_destroy_session(IRIS_EXT *e, uint32_t idx) {
    IRIS_USER_SESSION *us = e->sessions[idx];
    if (!us) return;
    if (us->sess.state == QcomIrisStreaming || us->sess.state == QcomIrisInputStreaming)
        (void)qcom_iris_session_stop(&us->sess, true);
    if (us->sess.state == QcomIrisStreaming || us->sess.state == QcomIrisOutputStreaming)
        (void)qcom_iris_session_stop(&us->sess, false);
    (void)qcom_iris_session_close(&us->sess);
    qcom_iris_core_remove_session(&e->core, &us->sess);
    for (uint32_t i = 0; i < MAX_INPUT_BUFS; i++) iris_dma_free(e, &us->in_bufs[i]);
    for (uint32_t i = 0; i < MAX_OUTPUT_BUFS; i++) iris_dma_free(e, &us->out_bufs[i]);
    ExFreePoolWithTag(us, IRIS_POOL_TAG);
    e->sessions[idx] = NULL;
}

/* Initial settings_change or mid-stream DRC: stop old RAW port if running, free & reallocate output buffers */
static int iris_apply_output_reconfig(IRIS_EXT *e, IRIS_USER_SESSION *us) {
    int rc = 0;
    if (us->out_started) {
        rc = qcom_iris_session_stop(&us->sess, false);
        if (rc != 0) return rc;
        for (uint32_t i = 0; i < MAX_OUTPUT_BUFS; i++) {
            iris_dma_free(e, &us->out_bufs[i]);
            us->out_buf_in_hw[i] = FALSE;
        }
        us->out_buf_count = 0U;
        us->out_buf_size  = 0U;
        us->out_started   = FALSE;
    }

    us->sc_info       = us->pending_sc_info;
    us->sc_received   = FALSE;
    us->drc_pending   = FALSE;
    us->drc_last_seen = FALSE;

    uint32_t cnt = us->sc_info.output_min_count;
    if (cnt < 2U) cnt = 2U;
    if (cnt > MAX_OUTPUT_BUFS) cnt = MAX_OUTPUT_BUFS;
    uint32_t osz = us->sc_info.output_size;
    if (osz < 4096U) osz = 4096U;

    rc = qcom_iris_decoder_start_output(&us->sess, us->sc_info.output_width, us->sc_info.output_height);
    for (uint32_t i = 0; rc == 0 && i < cnt; i++) {
        rc = iris_dma_alloc(e, osz, 4096U, &us->out_bufs[i]);
        if (rc == 0) {
            rc = qcom_iris_session_queue_output(&us->sess, i, us->out_bufs[i].iova, us->out_bufs[i].bytes);
            if (rc == 0) us->out_buf_in_hw[i] = TRUE;
        }
    }
    if (rc == 0) {
        us->out_buf_count = cnt;
        us->out_buf_size  = osz;
        us->out_started   = TRUE;
    }
    return rc;
}

static int iris_enc_start_streaming(IRIS_EXT *e, IRIS_USER_SESSION *us) {
    if (us->enc_started) return 0;
    uint32_t in_sz = 0, out_sz = 0;
    qcom_iris_encoder_buffer_sizes(&us->sess, &in_sz, &out_sz);
    if (in_sz < 4096U) in_sz = 4096U;
    if (out_sz < 4096U) out_sz = 4096U;

    int rc = qcom_iris_encoder_start_input(&us->sess);
    if (rc == 0) rc = qcom_iris_encoder_start_output(&us->sess);
    if (rc == 0) rc = iris_dma_alloc(e, in_sz, 4096U, &us->in_bufs[0]);
    uint32_t cnt = 4U;
    if (cnt > MAX_OUTPUT_BUFS) cnt = MAX_OUTPUT_BUFS;
    for (uint32_t i = 0; rc == 0 && i < cnt; i++) {
        rc = iris_dma_alloc(e, out_sz, 4096U, &us->out_bufs[i]);
        if (rc == 0) {
            rc = qcom_iris_session_queue_output(&us->sess, i, us->out_bufs[i].iova, us->out_bufs[i].bytes);
            if (rc == 0) us->out_buf_in_hw[i] = TRUE;
        }
    }
    if (rc == 0) {
        us->enc_nv12_size = in_sz;
        us->enc_bs_size   = out_sz;
        us->out_buf_count = cnt;
        us->out_buf_size  = out_sz;
        us->out_started   = TRUE;
        us->enc_started   = TRUE;
    }
    return rc;
}

static int iris_pack_yuv_to_dma(uint8_t *dst, uint32_t dst_cap, uint32_t dst_stride, uint32_t dst_scanline,
                                const uint8_t *src, uint32_t src_bytes, uint32_t width, uint32_t height,
                                uint32_t src_stride, uint32_t src_scanline, BOOLEAN is_p010) {
    if (!dst || !src || width == 0U || height == 0U || (height & 1U)) return -22;
    uint32_t row_bytes = is_p010 ? (width * 2U) : width;
    if (src_stride == 0U) src_stride = row_bytes;
    if (src_scanline == 0U) src_scanline = height;
    if (src_stride < row_bytes || src_scanline < height) return -22;
    if (dst_stride < row_bytes || dst_scanline < height) return -22;

    uint64_t dst_need = (uint64_t)dst_stride * (uint64_t)dst_scanline +
                        (uint64_t)dst_stride * (uint64_t)(dst_scanline / 2U);
    uint64_t src_uv_off = (uint64_t)src_stride * (uint64_t)src_scanline;
    uint64_t src_need = src_uv_off + (uint64_t)src_stride * (uint64_t)(height / 2U);
    if (dst_need > dst_cap || src_need > src_bytes) return -22;

    if (src_stride == dst_stride && src_scanline == dst_scanline && dst_need <= src_bytes) {
        memcpy(dst, src, (size_t)dst_need);
        return 0;
    }
    memset(dst, 0, (size_t)dst_need);
    for (uint32_t y = 0; y < height; y++) {
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row_bytes);
    }
    uint8_t *dst_uv = dst + (size_t)dst_stride * dst_scanline;
    const uint8_t *src_uv = src + (size_t)src_uv_off;
    uint32_t uv_rows = height / 2U;
    for (uint32_t y = 0; y < uv_rows; y++) {
        memcpy(dst_uv + (size_t)y * dst_stride, src_uv + (size_t)y * src_stride, row_bytes);
    }
    return 0;
}

/* ---- IOCTL Dispatch ---- */
static NTSTATUS IrisCreateClose(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = (IRIS_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (e->started && e->hw_ready) {
        iris_lock(e);
        if (sl->MajorFunction == IRP_MJ_CREATE) {
            e->open_handles++;
        } else if (sl->MajorFunction == IRP_MJ_CLOSE) {
            if (e->open_handles > 0U) e->open_handles--;
            if (e->open_handles == 0U) {
                for (uint32_t i = 0; i < MAX_SESSIONS; i++) iris_destroy_session(e, i);
                if (e->core.state == QcomIrisCoreInit) {
                    qcom_iris_core_deinit(&e->core);
                    klog_str(&g_IrisLog, "IRIS_CORE_DEINIT: idle power-off ok\r\n");
                    klog_flush(&g_IrisLog, g_IrisLogPath);
                }
            }
        }
        iris_unlock(e);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS IrisDeviceControl(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = (IRIS_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG code   = sl->Parameters.DeviceIoControl.IoControlCode;
    ULONG in_len = sl->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out_len = sl->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf    = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st  = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (!e->started || !e->hw_ready || e->power_d3) {
        st = STATUS_DEVICE_NOT_READY;
        goto complete;
    }

    switch (code) {
    case IOCTL_IRIS_GET_INFO: {
        if (!buf || out_len < sizeof(WIN_IRIS_INFO)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        iris_lock(e);
        (void)iris_ensure_core_ready(e);
        WIN_IRIS_INFO *r = (WIN_IRIS_INFO *)buf;
        memset(r, 0, sizeof(*r));
        r->abi_version       = WIN_IRIS_ABI_VERSION;
        r->core_state        = (uint32_t)e->core.state;
        r->codec_mask        = WIN_IRIS_CODEC_MASK_ALL;
        r->smmu_bank         = e->smmu_dom.bank;
        r->smmu_asid         = e->smmu_dom.asid;
        r->output_bits       = e->mmu.arena.config.output_bits;
        r->irq_count         = e->irq_count;
        r->irq_thread_passes = e->irq_passes;
        r->last_error        = e->core.last_error;
        r->fw_load_rc        = e->fw_load_rc;
        r->videocc_fail      = e->videocc_fail;
        r->scm_x0            = e->scm_x0;
        r->scm_x1            = e->scm_x1;
        r->rpmh_mask         = e->rpmh_mask;
        r->init_rc           = e->init_rc;
        memcpy(r->fw_version, e->core.version, sizeof(r->fw_version));
        iris_unlock(e);
        info = sizeof(WIN_IRIS_INFO);
        break;
    }
    case IOCTL_IRIS_OPEN_SESSION: {
        if (!buf || in_len < sizeof(WIN_IRIS_OPEN_REQ) || out_len < sizeof(WIN_IRIS_OPEN_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_OPEN_REQ req = *(const WIN_IRIS_OPEN_REQ *)buf;
        WIN_IRIS_OPEN_RESP *resp = (WIN_IRIS_OPEN_RESP *)buf;
        memset(resp, 0, sizeof(*resp));

        if (req.codec > WIN_IRIS_CODEC_AV1) {
            resp->status = -22;
            info = sizeof(WIN_IRIS_OPEN_RESP);
            break;
        }

        BOOLEAN flush_open_log = FALSE;
        iris_lock(e);
        int rc = iris_ensure_core_ready(e);
        uint32_t slot = MAX_SESSIONS;
        if (rc == 0) {
            for (uint32_t i = 0; i < MAX_SESSIONS; i++) {
                if (!e->sessions[i]) { slot = i; break; }
            }
            if (slot >= MAX_SESSIONS) rc = -16;
        }
        if (rc == 0) {
            IRIS_USER_SESSION *us = (IRIS_USER_SESSION *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(IRIS_USER_SESSION), IRIS_POOL_TAG);
            if (!us) { rc = -12; }
            else {
                memset(us, 0, sizeof(*us));
                us->in_use = TRUE;
                KeInitializeEvent(&us->ev_resp, SynchronizationEvent, FALSE);
                KeInitializeEvent(&us->ev_frame, SynchronizationEvent, FALSE);
                KeInitializeSpinLock(&us->fifo_lock);
                iris_out_fifo_init(&us->out_fifo);

                uint32_t sid = qcom_iris_core_session_id(&e->core);
                qcom_iris_session_init(&us->sess, &e->sess_ops, &e->core.header_id, &e->core.packet_id,
                                       sid, false, (enum qcom_iris_codec)req.codec, 4U);
                e->sessions[slot] = us;
                rc = qcom_iris_core_add_session(&e->core, &us->sess);
                if (rc == 0) rc = qcom_iris_session_open(&us->sess);
                if (rc == 0) rc = qcom_iris_decoder_set_format(&us->sess, req.coded_width, req.coded_height);
                if (rc == 0 && (req.flags & WIN_IRIS_OPEN_FLAG_DECODE_ORDER)) {
                    rc = qcom_iris_session_set_cap(&us->sess, QcomIrisCapOutputOrder, 1);
                    if (rc == 0) us->decode_order = TRUE;
                }
                if (req.flags & WIN_IRIS_OPEN_FLAG_EXTERNAL_OUT_BUFS) {
                    us->external_out_bufs = TRUE;
                }
                uint32_t init_in_sz = ((uint64_t)req.coded_width * (uint64_t)req.coded_height <= 640ULL * 640ULL)
                                    ? (256U * 1024U) : (1024U * 1024U);
                if (rc == 0) rc = qcom_iris_decoder_start_input(&us->sess);
                if (rc == 0) rc = iris_dma_alloc(e, init_in_sz, 4096U, &us->in_bufs[0]);
                if (rc != 0) {
                    iris_destroy_session(e, slot);
                } else {
                    static uint32_t s_open_log_cnt = 0U;
                    resp->session_handle = slot + 1U;
                    resp->output_width   = us->sess.dst_stride;
                    resp->output_height  = us->sess.dst_height;
                    if (__atomic_add_fetch(&s_open_log_cnt, 1U, __ATOMIC_RELAXED) <= 16U) {
                        klog_str(&g_IrisLog, "IRIS_OPEN: slot="); klog_u32(&g_IrisLog, slot + 1U);
                        klog_str(&g_IrisLog, " codec="); klog_u32(&g_IrisLog, req.codec);
                        klog_str(&g_IrisLog, " "); klog_u32(&g_IrisLog, req.coded_width);
                        klog_str(&g_IrisLog, "x"); klog_u32(&g_IrisLog, req.coded_height);
                        klog_str(&g_IrisLog, " dec_order="); klog_u32(&g_IrisLog, us->decode_order ? 1U : 0U);
                        klog_str(&g_IrisLog, " zc="); klog_u32(&g_IrisLog, us->external_out_bufs ? 1U : 0U);
                        klog_nl(&g_IrisLog);
                        flush_open_log = TRUE;
                    }
                }
            }
        }
        resp->status = rc;
        iris_unlock(e);
        if (flush_open_log) klog_flush(&g_IrisLog, g_IrisLogPath);
        info = sizeof(WIN_IRIS_OPEN_RESP);
        break;
    }
    case IOCTL_IRIS_DECODE_FRAME: {
        if (!buf || in_len < sizeof(WIN_IRIS_DECODE_REQ) || out_len < sizeof(WIN_IRIS_DECODE_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_DECODE_REQ req = *(const WIN_IRIS_DECODE_REQ *)buf;
        if (in_len < sizeof(WIN_IRIS_DECODE_REQ) + req.in_bytes) { st = STATUS_INVALID_PARAMETER; break; }
        ULONG max_pix = out_len - (ULONG)sizeof(WIN_IRIS_DECODE_RESP);
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)buf;

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS || !e->sessions[req.session_handle - 1U]) {
            memset(resp, 0, sizeof(*resp));
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_DECODE_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        int rc = 0;
        BOOLEAN queued_in = FALSE;
        uint32_t queued_idx = 0U;

        /* Apply pending mid-stream DRC if FIFO is already drained and PSC_LAST arrived */
        if (us->drc_pending && us_fifo_count(us) == 0U &&
            (us->drc_last_seen || (us->sess.sub_state & QcomIrisSubDrcLast))) {
            rc = iris_apply_output_reconfig(e, us);
        }

        /* Queue input bitstream directly from SystemBuffer into a free slot (ZERO ExAllocatePool2!) */
        if (rc == 0 && req.in_bytes > 0U && !us->failed_flag) {
            uint32_t in_idx = MAX_INPUT_BUFS;
            uint64_t slot_deadline = now_ms_host() + 1500ULL;
            while (!us->failed_flag) {
                for (uint32_t k = 0; k < MAX_INPUT_BUFS; k++) {
                    if (!us->in_buf_busy[k]) { in_idx = k; break; }
                }
                if (in_idx < MAX_INPUT_BUFS) break;
                uint64_t now = now_ms_host();
                if (now >= slot_deadline) { rc = -11; break; }
                uint64_t rem = slot_deadline - now;
                iris_unlock(e);
                LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
                (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
                iris_lock(e);
            }
            if (rc == 0 && in_idx < MAX_INPUT_BUFS && !us->failed_flag) {
                uint32_t want_sz = req.in_bytes;
                if (want_sz < 262144U) want_sz = 262144U;
                if (us->in_bufs[in_idx].bytes < req.in_bytes) {
                    iris_dma_free(e, &us->in_bufs[in_idx]);
                    rc = iris_dma_alloc(e, want_sz, 4096U, &us->in_bufs[in_idx]);
                }
                if (rc == 0) {
                    memcpy(us->in_bufs[in_idx].va, (const uint8_t *)buf + sizeof(WIN_IRIS_DECODE_REQ), req.in_bytes);
                    clean_to_poc(us->in_bufs[in_idx].va, (req.in_bytes + 4095U) & ~4095U);
                    us->in_buf_busy[in_idx] = TRUE;
                    rc = qcom_iris_session_queue_input(&us->sess, in_idx,
                                                       us->in_bufs[in_idx].iova, us->in_bufs[in_idx].bytes,
                                                       0U, req.in_bytes, req.timestamp_us, 0U);
                    if (rc != 0) {
                        us->in_buf_busy[in_idx] = FALSE;
                    } else {
                        queued_in = TRUE;
                        queued_idx = in_idx;
                    }
                }
            }
        }
        /* Input bitstream is now safely copied into DMA buffer; safe to initialize output header */
        memset(resp, 0, sizeof(*resp));
        if (rc == 0 && (req.flags & IRIS_DECODE_FLAG_DRAIN)) {
            us->draining = TRUE;
            us->drain_last_seen = FALSE;
            (void)qcom_iris_decoder_drain(&us->sess);
        }

        /*
         * Bounded interrupt-driven wait (ZERO polling):
         * - Immediate return if output FIFO already has a decoded frame
         * - 40 ms bounded wait in steady-state streaming (avoids 1500 ms stall on B-frames/headers)
         * - Up to 1500 ms for explicit single-shot drain or initial/DRC startup
         */
        BOOLEAN vp9_invis = (us->out_started && !us->drc_pending && !us->draining &&
                             us->sess.codec == QcomIrisCodecVp9 && queued_in && req.in_bytes > 0U &&
                             iris_vp9_is_invisible_frame((const uint8_t *)buf + sizeof(WIN_IRIS_DECODE_REQ), req.in_bytes));
        uint32_t start_zero_seq = us->zero_out_seq;
        uint64_t start_ms = now_ms_host();
        uint64_t wait_ms = us->decode_order ? 80ULL : 40ULL;
        if (us_fifo_count(us) > 0U)                                        wait_ms = 0ULL;
        else if (req.flags & IRIS_DECODE_FLAG_NONBLOCK)                    wait_ms = 0ULL;
        else if (vp9_invis)                                                wait_ms = 0ULL;
        else if (req.flags & IRIS_DECODE_FLAG_DRAIN)                       wait_ms = 1500ULL;
        else if (us->draining)                                             wait_ms = 250ULL;
        else if (us->drc_pending)                                          wait_ms = 1000ULL;
        else if (!us->out_started)                                         wait_ms = 400ULL;
        else if (req.in_bytes == 0U)                                       wait_ms = 25ULL;
        uint64_t deadline = start_ms + wait_ms;

        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag) {
            if (!us->out_started && us->sc_received) {
                rc = iris_apply_output_reconfig(e, us);
                if (rc == 0) {
                    uint64_t min_dl = now_ms_host() + 250ULL;
                    if (deadline < min_dl) deadline = min_dl;
                }
                continue;
            }
            if (us->drc_pending && (us->drc_last_seen || (us->sess.sub_state & QcomIrisSubDrcLast))) {
                rc = iris_apply_output_reconfig(e, us);
                if (rc == 0) {
                    uint64_t min_dl = now_ms_host() + 250ULL;
                    if (deadline < min_dl) deadline = min_dl;
                }
                continue;
            }
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) {
                break;
            }
            if (us->out_started && !us->drc_pending && !us->draining && us->zero_out_seq != start_zero_seq) {
                break;
            }
            uint64_t now = now_ms_host();
            if (!us->out_started && !us->sc_received && queued_in && !us->in_buf_busy[queued_idx] &&
                now >= start_ms + 40ULL) {
                /* Header-only packet consumed with no settings change yet; let caller send next frame */
                break;
            }
            if (now >= deadline) break;
            uint64_t rem = deadline - now;
            iris_unlock(e);
            LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
            (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
            iris_lock(e);
        }

        struct qcom_iris_frame out_f;
        KIRQL peek_irql = KeAcquireSpinLockRaiseToDpc(&us->fifo_lock);
        BOOLEAN has_peek = (!us->failed_flag && rc == 0) ? (BOOLEAN)iris_out_fifo_peek(&us->out_fifo, &out_f) : FALSE;
        KeReleaseSpinLock(&us->fifo_lock, peek_irql);

        uint32_t out_byte_stride = iris_info_byte_stride(&us->sc_info, &us->sess);
        uint32_t out_scanlines   = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
        uint32_t min_yuv_bytes   = out_byte_stride * out_scanlines * 3U / 2U;
        BOOLEAN  buf_too_small   = (has_peek && min_yuv_bytes > 0U && max_pix < min_yuv_bytes);
        BOOLEAN  have_out        = (has_peek && !buf_too_small) ? us_fifo_pop(us, &out_f) : FALSE;

        if (us->failed_flag) {
            resp->status = -(int32_t)(us->fail_hfi_err ? us->fail_hfi_err : 5U);
            info = sizeof(WIN_IRIS_DECODE_RESP);
        } else if (rc != 0) {
            resp->status = rc;
            info = sizeof(WIN_IRIS_DECODE_RESP);
        } else if (buf_too_small) {
            /* Caller's IOCTL buffer cannot hold the post-DRC upscaled frame yet; keep it in FIFO! */
            resp->status         = IRIS_DECODE_STATUS_OK;
            resp->out_width      = out_byte_stride;
            resp->out_height     = out_scanlines;
            resp->crop_width     = us->sc_info.crop_width ? us->sc_info.crop_width : us->sc_info.coded_width;
            resp->crop_height    = us->sc_info.crop_height ? us->sc_info.crop_height : us->sc_info.coded_height;
            resp->bit_depth      = ((us->sc_info.bit_depth & 0xFFFFU) == 10U) ? 10U : 8U;
            resp->picture_type   = out_f.picture_type;
            resp->out_bytes      = 0U;
            resp->timestamp_us   = out_f.timestamp;
            resp->frames_decoded = us->frames_decoded;
            resp->irq_count      = e->irq_count;
            info = sizeof(WIN_IRIS_DECODE_RESP);
        } else if (have_out) {
            uint32_t idx = out_f.index;
            uint32_t got = out_f.data_size;
            if (idx < us->out_buf_count && us->out_bufs[idx].va) {
                if (got == 0U || got > us->out_bufs[idx].bytes) got = us->sc_info.output_size;
                if (got > max_pix) got = max_pix;
                clean_to_poc(us->out_bufs[idx].va, (got + 4095U) & ~4095U);
                if (got > 0U) {
                    memcpy((uint8_t *)buf + sizeof(WIN_IRIS_DECODE_RESP), us->out_bufs[idx].va, got);
                }
                /* Re-queue output buffer back to hardware unless draining out for mid-stream DRC */
                if (!us->drc_pending && us->out_started && !us->out_buf_in_hw[idx] &&
                    us->sess.state == QcomIrisStreaming) {
                    if (qcom_iris_session_queue_output(&us->sess, idx, us->out_bufs[idx].iova, us->out_bufs[idx].bytes) == 0)
                        us->out_buf_in_hw[idx] = TRUE;
                    else if (idx < 32U)
                        us->out_buf_retry_mask |= (1U << idx);
                }
                us_retry_pending_outputs(us);
            } else {
                got = 0U;
            }
            resp->status         = IRIS_DECODE_STATUS_OK;
            resp->out_width      = iris_info_byte_stride(&us->sc_info, &us->sess);
            resp->out_height     = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
            resp->crop_width     = us->sc_info.crop_width ? us->sc_info.crop_width : us->sc_info.coded_width;
            resp->crop_height    = us->sc_info.crop_height ? us->sc_info.crop_height : us->sc_info.coded_height;
            resp->bit_depth      = ((us->sc_info.bit_depth & 0xFFFFU) == 10U) ? 10U : 8U;
            resp->picture_type   = out_f.picture_type;
            resp->out_bytes      = got;
            resp->timestamp_us   = out_f.timestamp;
            resp->frames_decoded = us->frames_decoded;
            resp->irq_count      = e->irq_count;
            info = sizeof(WIN_IRIS_DECODE_RESP) + got;
        } else {
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) {
                us->draining = FALSE;
                us->drain_last_seen = FALSE;
            }
            /* Input accepted / buffered (e.g. SPS/PPS or B-frame reorder), need more input */
            resp->status       = IRIS_DECODE_STATUS_NEED_MORE_INPUT;
            resp->out_width    = iris_info_byte_stride(&us->sc_info, &us->sess);
            resp->out_height   = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
            resp->irq_count    = e->irq_count;
            info = sizeof(WIN_IRIS_DECODE_RESP);
        }
        iris_unlock(e);
        break;
    }
    case IOCTL_IRIS_ATTACH_GPU_BUFS: {
        if (!buf || in_len < sizeof(WIN_IRIS_ATTACH_BUFS_REQ) || out_len < sizeof(WIN_IRIS_ATTACH_BUFS_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_ATTACH_BUFS_REQ req = *(const WIN_IRIS_ATTACH_BUFS_REQ *)buf;
        WIN_IRIS_ATTACH_BUFS_RESP *resp = (WIN_IRIS_ATTACH_BUFS_RESP *)buf;
        memset(resp, 0, sizeof(*resp));
        PVOID caller_proc = IoGetCurrentProcess();

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS || !e->sessions[req.session_handle - 1U]) {
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_ATTACH_BUFS_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        if (!us->external_out_bufs || req.buf_count < 2U || req.buf_count > IRIS_ZC_MAX_BUFS || req.buf_count > MAX_OUTPUT_BUFS) {
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_ATTACH_BUFS_RESP);
            break;
        }

        int rc = 0;
        /* Stop & unpin any previous output ring (mid-stream DRC) */
        if (us->out_started) {
            rc = qcom_iris_session_stop(&us->sess, false);
            for (uint32_t i = 0; i < MAX_OUTPUT_BUFS; i++) {
                iris_dma_free(e, &us->out_bufs[i]);
                us->out_buf_in_hw[i]       = FALSE;
                us->out_buf_held_by_gpu[i] = FALSE;
            }
            us->out_buf_retry_mask = 0U;
            us->out_buf_count = 0U;
            us->out_buf_size  = 0U;
            us->out_started   = FALSE;
            struct qcom_iris_frame dropped;
            while (us_fifo_pop(us, &dropped)) {}
        }

        if (rc == 0) {
            if (us->sc_received || us->drc_pending) {
                us->sc_info       = us->pending_sc_info;
                us->sc_received   = FALSE;
                us->drc_pending   = FALSE;
                us->drc_last_seen = FALSE;
            }
            uint32_t osz = us->sc_info.output_size;
            if (osz < 4096U) osz = 4096U;
            osz = (osz + 4095U) & ~4095U;

            for (uint32_t i = 0; rc == 0 && i < req.buf_count; i++) {
                uint32_t bsz = req.buf_sizes[i];
                if (bsz < osz) { rc = -22; break; }
                rc = iris_dma_import_gpu_bo(e, req.gem_handles[i], osz, caller_proc, &us->out_bufs[i]);
            }
            if (rc == 0) {
                rc = qcom_iris_decoder_start_output(&us->sess, us->sc_info.output_width, us->sc_info.output_height);
            }
            for (uint32_t i = 0; rc == 0 && i < req.buf_count; i++) {
                rc = qcom_iris_session_queue_output(&us->sess, i, us->out_bufs[i].iova, us->out_bufs[i].bytes);
                if (rc == 0) {
                    us->out_buf_in_hw[i]       = TRUE;
                    us->out_buf_held_by_gpu[i] = FALSE;
                }
            }
            if (rc != 0) {
                for (uint32_t i = 0; i < req.buf_count; i++) {
                    iris_dma_free(e, &us->out_bufs[i]);
                    us->out_buf_in_hw[i]       = FALSE;
                    us->out_buf_held_by_gpu[i] = FALSE;
                }
                us->out_buf_retry_mask = 0U;
                us->out_buf_count = 0U;
                us->out_buf_size  = 0U;
                us->out_started   = FALSE;
            } else {
                us->out_buf_retry_mask = 0U;
                us->out_buf_count = req.buf_count;
                us->out_buf_size  = osz;
                us->out_started   = TRUE;
                resp->attached_count = req.buf_count;
                resp->output_stride  = iris_info_byte_stride(&us->sc_info, &us->sess);
                resp->output_height  = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
            }
        }
        BOOLEAN flush_zc_log = FALSE;
        {
            static uint32_t s_zc_log_cnt = 0U;
            if (rc != 0 || __atomic_add_fetch(&s_zc_log_cnt, 1U, __ATOMIC_RELAXED) <= 8U) {
                klog_str(&g_IrisLog, "IRIS_ZC_ATTACH: slot="); klog_u32(&g_IrisLog, req.session_handle);
                klog_str(&g_IrisLog, " n="); klog_u32(&g_IrisLog, req.buf_count);
                klog_str(&g_IrisLog, " sz="); klog_u32(&g_IrisLog, us->out_buf_size);
                klog_str(&g_IrisLog, " rc="); klog_hex32(&g_IrisLog, (uint32_t)rc);
                klog_nl(&g_IrisLog);
                flush_zc_log = TRUE;
            }
        }
        resp->status = rc;
        iris_unlock(e);
        if (flush_zc_log) klog_flush(&g_IrisLog, g_IrisLogPath);
        info = sizeof(WIN_IRIS_ATTACH_BUFS_RESP);
        break;
    }
    case IOCTL_IRIS_DECODE_ZC: {
        if (!buf || in_len < sizeof(WIN_IRIS_DECODE_ZC_REQ) || out_len < sizeof(WIN_IRIS_DECODE_ZC_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_DECODE_ZC_REQ req = *(const WIN_IRIS_DECODE_ZC_REQ *)buf;
        if (in_len < sizeof(WIN_IRIS_DECODE_ZC_REQ) + req.in_bytes) { st = STATUS_INVALID_PARAMETER; break; }
        WIN_IRIS_DECODE_ZC_RESP *resp = (WIN_IRIS_DECODE_ZC_RESP *)buf;

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS || !e->sessions[req.session_handle - 1U]) {
            memset(resp, 0, sizeof(*resp));
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_DECODE_ZC_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        if (!us->external_out_bufs) {
            memset(resp, 0, sizeof(*resp));
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_DECODE_ZC_RESP);
            break;
        }

        /* 1. Re-queue any GPU-finished output buffers piggybacked in release_buf_mask */
        if (req.release_buf_mask != 0U) {
            for (uint32_t k = 0; k < us->out_buf_count && k < IRIS_ZC_MAX_BUFS; k++) {
                if ((req.release_buf_mask & (1U << k)) != 0U && us->out_buf_held_by_gpu[k]) {
                    us->out_buf_held_by_gpu[k] = FALSE;
                    if (!us->drc_pending && us->out_started && !us->out_buf_in_hw[k] &&
                        us->out_bufs[k].mapped && us->sess.state == QcomIrisStreaming) {
                        if (qcom_iris_session_queue_output(&us->sess, k, us->out_bufs[k].iova, us->out_bufs[k].bytes) == 0) {
                            us->out_buf_in_hw[k] = TRUE;
                            us->out_buf_retry_mask &= ~(1U << k);
                        } else if (k < 32U) {
                            us->out_buf_retry_mask |= (1U << k);
                        }
                    }
                }
            }
        }
        us_retry_pending_outputs(us);

        int rc = 0;
        BOOLEAN queued_in = FALSE;
        uint32_t queued_idx = 0U;

        /* 2. Queue compressed bitstream directly from SystemBuffer into input DMA slot */
        if (req.in_bytes > 0U && !us->failed_flag) {
            uint32_t in_idx = MAX_INPUT_BUFS;
            uint64_t slot_deadline = now_ms_host() + 1500ULL;
            while (!us->failed_flag) {
                for (uint32_t k = 0; k < MAX_INPUT_BUFS; k++) {
                    if (!us->in_buf_busy[k]) { in_idx = k; break; }
                }
                if (in_idx < MAX_INPUT_BUFS) break;
                uint64_t now = now_ms_host();
                if (now >= slot_deadline) { rc = -11; break; }
                uint64_t rem = slot_deadline - now;
                iris_unlock(e);
                LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
                (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
                iris_lock(e);
            }
            if (rc == 0 && in_idx < MAX_INPUT_BUFS && !us->failed_flag) {
                uint32_t want_sz = req.in_bytes;
                if (want_sz < 262144U) want_sz = 262144U;
                if (us->in_bufs[in_idx].bytes < req.in_bytes) {
                    iris_dma_free(e, &us->in_bufs[in_idx]);
                    rc = iris_dma_alloc(e, want_sz, 4096U, &us->in_bufs[in_idx]);
                }
                if (rc == 0) {
                    memcpy(us->in_bufs[in_idx].va, (const uint8_t *)buf + sizeof(WIN_IRIS_DECODE_ZC_REQ), req.in_bytes);
                    clean_to_poc(us->in_bufs[in_idx].va, (req.in_bytes + 4095U) & ~4095U);
                    us->in_buf_busy[in_idx] = TRUE;
                    rc = qcom_iris_session_queue_input(&us->sess, in_idx,
                                                       us->in_bufs[in_idx].iova, us->in_bufs[in_idx].bytes,
                                                       0U, req.in_bytes, req.timestamp_us, 0U);
                    if (rc != 0) {
                        us->in_buf_busy[in_idx] = FALSE;
                    } else {
                        queued_in = TRUE;
                        queued_idx = in_idx;
                    }
                }
            }
        }
        BOOLEAN vp9_invis = (us->out_started && !us->drc_pending && !us->draining &&
                             us->sess.codec == QcomIrisCodecVp9 && queued_in && req.in_bytes > 0U &&
                             iris_vp9_is_invisible_frame((const uint8_t *)buf + sizeof(WIN_IRIS_DECODE_ZC_REQ), req.in_bytes));
        uint32_t start_zero_seq = us->zero_out_seq;
        memset(resp, 0, sizeof(*resp));

        if (rc == 0 && (req.flags & IRIS_DECODE_FLAG_DRAIN)) {
            us->draining = TRUE;
            us->drain_last_seen = FALSE;
            (void)qcom_iris_decoder_drain(&us->sess);
        }

        /* 3. Bounded interrupt-driven wait (ZERO polling; exits immediately on NEED_BUFS,
         *    VP9 invisible alt-ref frames, and 0-byte FBD skips!) */
        uint64_t start_ms = now_ms_host();
        uint64_t wait_ms = us->decode_order ? 80ULL : 40ULL;
        if (us_fifo_count(us) > 0U)                                            wait_ms = 0ULL;
        else if (req.flags & IRIS_DECODE_FLAG_NONBLOCK)                        wait_ms = 0ULL;
        else if (vp9_invis)                                                    wait_ms = 0ULL;
        else if (req.flags & IRIS_DECODE_FLAG_DRAIN)                           wait_ms = 1500ULL;
        else if (us->draining)                                                 wait_ms = 250ULL;
        else if (us->drc_pending)                                              wait_ms = 1000ULL;
        else if (!us->out_started)                                             wait_ms = 400ULL;
        else if (req.in_bytes == 0U)                                           wait_ms = 80ULL;
        uint64_t deadline = start_ms + wait_ms;
        BOOLEAN need_bufs = FALSE;

        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag) {
            if (!us->out_started && us->sc_received) {
                need_bufs = TRUE;
                break;
            }
            if (us->drc_pending && (us->drc_last_seen || (us->sess.sub_state & QcomIrisSubDrcLast))) {
                need_bufs = TRUE;
                break;
            }
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) {
                break;
            }
            if (us->out_started && !us->drc_pending && !us->draining && us->zero_out_seq != start_zero_seq) {
                break;
            }
            uint64_t now = now_ms_host();
            if (!us->out_started && !us->sc_received && queued_in && !us->in_buf_busy[queued_idx] &&
                now >= start_ms + 40ULL) {
                break;
            }
            if (now >= deadline) break;
            uint64_t rem = deadline - now;
            iris_unlock(e);
            LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
            (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
            iris_lock(e);
        }

        uint32_t hw_queued = 0U;
        for (uint32_t k = 0; k < us->out_buf_count; k++) {
            if (us->out_buf_in_hw[k]) hw_queued++;
        }

        struct qcom_iris_frame out_f;
        BOOLEAN have_out = (!us->failed_flag && rc == 0 && !need_bufs) ? us_fifo_pop(us, &out_f) : FALSE;

        if (us->failed_flag) {
            resp->status = -(int32_t)(us->fail_hfi_err ? us->fail_hfi_err : 5U);
        } else if (rc != 0) {
            resp->status = rc;
        } else if (need_bufs) {
            const struct qcom_iris_stream_info *si = &us->pending_sc_info;
            uint32_t cnt = si->output_min_count;
            if (cnt < 2U) cnt = 2U;
            if (cnt > IRIS_ZC_MAX_BUFS) cnt = IRIS_ZC_MAX_BUFS;
            uint32_t osz = si->output_size;
            if (osz < 4096U) osz = 4096U;
            osz = (osz + 4095U) & ~4095U;
            resp->status          = IRIS_DECODE_STATUS_NEED_BUFS;
            resp->out_width       = iris_info_byte_stride(si, &us->sess);
            resp->out_height      = si->output_height ? si->output_height : us->sess.dst_height;
            resp->crop_width      = si->crop_width ? si->crop_width : si->coded_width;
            resp->crop_height     = si->crop_height ? si->crop_height : si->coded_height;
            resp->bit_depth       = ((si->bit_depth & 0xFFFFU) == 10U) ? 10U : 8U;
            resp->min_buf_count   = cnt;
            resp->req_buf_size    = osz;
            resp->hw_queued_count = hw_queued;
            resp->frames_decoded  = us->frames_decoded;
        } else if (have_out) {
            uint32_t idx = out_f.index;
            if (idx < us->out_buf_count && us->out_bufs[idx].mapped) {
                /* Hold buffer for GPU copy; ZERO CPU memcpy, ZERO cache flush! */
                us->out_buf_held_by_gpu[idx] = TRUE;
                resp->status          = IRIS_DECODE_STATUS_OK;
                resp->buf_index       = idx;
                resp->out_width       = iris_info_byte_stride(&us->sc_info, &us->sess);
                resp->out_height      = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
                resp->crop_width      = us->sc_info.crop_width ? us->sc_info.crop_width : us->sc_info.coded_width;
                resp->crop_height     = us->sc_info.crop_height ? us->sc_info.crop_height : us->sc_info.coded_height;
                resp->bit_depth       = ((us->sc_info.bit_depth & 0xFFFFU) == 10U) ? 10U : 8U;
                resp->picture_type    = out_f.picture_type;
                resp->timestamp_us    = out_f.timestamp;
                resp->hw_queued_count = hw_queued;
                resp->frames_decoded  = us->frames_decoded;
            } else {
                resp->status          = IRIS_DECODE_STATUS_NEED_MORE_INPUT;
                resp->hw_queued_count = hw_queued;
            }
        } else {
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) {
                us->draining = FALSE;
                us->drain_last_seen = FALSE;
            }
            resp->status          = IRIS_DECODE_STATUS_NEED_MORE_INPUT;
            resp->out_width       = iris_info_byte_stride(&us->sc_info, &us->sess);
            resp->out_height      = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
            resp->hw_queued_count = hw_queued;
            resp->frames_decoded  = us->frames_decoded;
        }
        iris_unlock(e);
        info = sizeof(WIN_IRIS_DECODE_ZC_RESP);
        break;
    }
    case IOCTL_IRIS_FLUSH_DRAIN: {
        if (!buf || in_len < sizeof(WIN_IRIS_CLOSE_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        WIN_IRIS_CLOSE_REQ req = *(const WIN_IRIS_CLOSE_REQ *)buf;
        iris_lock(e);
        if (req.session_handle >= 1U && req.session_handle <= MAX_SESSIONS && e->sessions[req.session_handle - 1U]) {
            IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
            if (req.flags & 1U) {
                us->draining = TRUE;
                us->drain_last_seen = FALSE;
                if (us->is_encoder) (void)qcom_iris_encoder_drain(&us->sess);
                else                (void)qcom_iris_decoder_drain(&us->sess);
            } else {
                /* Flush / resume: discard queued FIFO frames and return held output buffers to HW */
                us->draining = FALSE;
                us->drain_last_seen = FALSE;
                struct qcom_iris_frame dropped;
                while (us_fifo_pop(us, &dropped)) {
                    uint32_t idx = dropped.index;
                    if (idx < us->out_buf_count && us->out_bufs[idx].mapped && !us->out_buf_in_hw[idx] &&
                        !us->out_buf_held_by_gpu[idx] &&
                        us->sess.state == QcomIrisStreaming && !us->drc_pending) {
                        if (qcom_iris_session_queue_output(&us->sess, idx, us->out_bufs[idx].iova, us->out_bufs[idx].bytes) == 0)
                            us->out_buf_in_hw[idx] = TRUE;
                        else if (idx < 32U)
                            us->out_buf_retry_mask |= (1U << idx);
                    }
                }
                if (us->sess.sub_state & (QcomIrisSubDrainLast | QcomIrisSubDrcLast)) {
                    if (us->is_encoder) (void)qcom_iris_encoder_resume(&us->sess);
                    else                (void)qcom_iris_decoder_resume(&us->sess);
                }
                us_retry_pending_outputs(us);
            }
        }
        iris_unlock(e);
        break;
    }
    case IOCTL_IRIS_CLOSE_SESSION: {
        if (!buf || in_len < sizeof(WIN_IRIS_CLOSE_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        WIN_IRIS_CLOSE_REQ req = *(const WIN_IRIS_CLOSE_REQ *)buf;
        iris_lock(e);
        if (req.session_handle >= 1U && req.session_handle <= MAX_SESSIONS && e->sessions[req.session_handle - 1U]) {
            iris_destroy_session(e, req.session_handle - 1U);
        }
        iris_unlock(e);
        break;
    }
    case IOCTL_IRIS_CREATE_ENC_SESSION: {
        if (!buf || in_len < sizeof(IRIS_ENC_CREATE_REQ) || out_len < sizeof(IRIS_ENC_CREATE_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        IRIS_ENC_CREATE_REQ req = *(const IRIS_ENC_CREATE_REQ *)buf;
        IRIS_ENC_CREATE_RESP *resp = (IRIS_ENC_CREATE_RESP *)buf;
        memset(resp, 0, sizeof(*resp));

        if (req.codec != IRIS_CODEC_H264 && req.codec != IRIS_CODEC_HEVC) {
            resp->status = -22;
            info = sizeof(IRIS_ENC_CREATE_RESP);
            break;
        }

        iris_lock(e);
        int rc = iris_ensure_core_ready(e);
        uint32_t slot = MAX_SESSIONS;
        if (rc == 0) {
            for (uint32_t i = 0; i < MAX_SESSIONS; i++) {
                if (!e->sessions[i]) { slot = i; break; }
            }
            if (slot >= MAX_SESSIONS) rc = -16;
        }
        if (rc == 0) {
            IRIS_USER_SESSION *us = (IRIS_USER_SESSION *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(IRIS_USER_SESSION), IRIS_POOL_TAG);
            if (!us) { rc = -12; }
            else {
                memset(us, 0, sizeof(*us));
                us->in_use = TRUE;
                us->is_encoder = TRUE;
                KeInitializeEvent(&us->ev_resp, SynchronizationEvent, FALSE);
                KeInitializeEvent(&us->ev_frame, SynchronizationEvent, FALSE);
                KeInitializeSpinLock(&us->fifo_lock);
                iris_out_fifo_init(&us->out_fifo);

                uint32_t sid = qcom_iris_core_session_id(&e->core);
                qcom_iris_session_init(&us->sess, &e->sess_ops, &e->core.header_id, &e->core.packet_id,
                                       sid, true, (enum qcom_iris_codec)req.codec, 4U);
                e->sessions[slot] = us;
                rc = qcom_iris_core_add_session(&e->core, &us->sess);
                if (rc == 0) rc = qcom_iris_session_open(&us->sess);
                if (rc == 0) {
                    struct qcom_iris_enc_config cfg;
                    memset(&cfg, 0, sizeof(cfg));
                    cfg.width      = req.width ? req.width : 1280U;
                    cfg.height     = req.height ? req.height : 720U;
                    cfg.frame_rate = req.fps ? req.fps : 30U;
                    cfg.profile    = IRIS_ENC_DEFAULT_PARAM;
                    cfg.level      = IRIS_ENC_DEFAULT_PARAM;
                    cfg.prepend_sps_pps_to_idr = (req.flags & IRIS_ENC_CFG_PREPEND_SPSPPS) != 0U;
                    cfg.is_p010    = (req.flags & IRIS_ENC_CFG_P010) != 0U;
                    rc = qcom_iris_encoder_configure(&us->sess, &cfg);
                }
                if (rc != 0) {
                    iris_destroy_session(e, slot);
                } else {
                    uint32_t in_sz = 0, out_sz = 0;
                    qcom_iris_encoder_buffer_sizes(&us->sess, &in_sz, &out_sz);
                    us->enc_nv12_size      = in_sz;
                    us->enc_bs_size        = out_sz;
                    resp->session_handle   = slot + 1U;
                    resp->aligned_stride   = us->sess.enc_stride;
                    resp->aligned_scanline = us->sess.enc_scanline;
                    resp->nv12_buf_size    = in_sz;
                    resp->bitstream_buf_size = out_sz;
                }
            }
        }
        resp->status = rc;
        iris_unlock(e);
        info = sizeof(IRIS_ENC_CREATE_RESP);
        break;
    }
    case IOCTL_IRIS_ENC_CONFIGURE: {
        if (!buf || in_len < sizeof(IRIS_ENC_CONFIG_REQ) || out_len < sizeof(IRIS_ENC_CONFIG_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        IRIS_ENC_CONFIG_REQ req = *(const IRIS_ENC_CONFIG_REQ *)buf;
        IRIS_ENC_CONFIG_RESP *resp = (IRIS_ENC_CONFIG_RESP *)buf;
        memset(resp, 0, sizeof(*resp));

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS ||
            !e->sessions[req.session_handle - 1U] || !e->sessions[req.session_handle - 1U]->is_encoder) {
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(IRIS_ENC_CONFIG_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        int rc = 0;
        if (!us->enc_started) {
            struct qcom_iris_enc_config cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.width        = req.width ? req.width : us->sess.enc_raw_width;
            cfg.height       = req.height ? req.height : us->sess.enc_raw_height;
            cfg.stride       = req.stride;
            cfg.scanline     = req.scanline;
            cfg.frame_rate   = req.fps ? req.fps : us->sess.frame_rate;
            cfg.bitrate_bps  = req.bitrate_bps;
            cfg.bitrate_mode = req.bitrate_mode;
            cfg.gop_p_frames = req.gop_p_frames;
            cfg.profile      = req.profile;
            cfg.level        = req.level;
            cfg.prepend_sps_pps_to_idr = (req.flags & IRIS_ENC_CFG_PREPEND_SPSPPS) != 0U;
            cfg.is_p010      = ((req.flags & IRIS_ENC_CFG_P010) != 0U) ||
                               (us->sess.codec == QcomIrisCodecHevc && req.profile == QcomIrisHevcProfileMain10);
            rc = qcom_iris_encoder_configure(&us->sess, &cfg);
            if (rc == 0) rc = iris_enc_start_streaming(e, us);
        } else {
            /* Dynamic updates while streaming (HFI_PROP_TOTAL_BITRATE / HFI_PROP_MAX_GOP_FRAMES) */
            if (req.bitrate_bps != 0U)
                rc = qcom_iris_session_set_cap(&us->sess, QcomIrisCapBitrate, (int64_t)req.bitrate_bps);
            if (rc == 0 && req.gop_p_frames != 0U)
                rc = qcom_iris_session_set_cap(&us->sess, QcomIrisCapGopSize, (int64_t)req.gop_p_frames);
        }
        resp->status             = rc;
        resp->aligned_stride     = us->sess.enc_stride;
        resp->aligned_scanline   = us->sess.enc_scanline;
        resp->nv12_buf_size      = us->enc_nv12_size;
        resp->bitstream_buf_size = us->enc_bs_size;
        iris_unlock(e);
        info = sizeof(IRIS_ENC_CONFIG_RESP);
        break;
    }
    case IOCTL_IRIS_ENC_SUBMIT_FRAME: {
        if (!buf || in_len < sizeof(IRIS_ENC_SUBMIT_REQ) || out_len < sizeof(IRIS_ENC_SUBMIT_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        IRIS_ENC_SUBMIT_REQ req = *(const IRIS_ENC_SUBMIT_REQ *)buf;
        if (in_len < sizeof(IRIS_ENC_SUBMIT_REQ) + req.in_bytes) { st = STATUS_INVALID_PARAMETER; break; }
        uint8_t *in_copy = NULL;
        if (req.in_bytes > 0U) {
            in_copy = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, req.in_bytes, IRIS_POOL_TAG);
            if (!in_copy) { st = STATUS_INSUFFICIENT_RESOURCES; break; }
            memcpy(in_copy, (const uint8_t *)buf + sizeof(IRIS_ENC_SUBMIT_REQ), req.in_bytes);
        }

        IRIS_ENC_SUBMIT_RESP *resp = (IRIS_ENC_SUBMIT_RESP *)buf;
        memset(resp, 0, sizeof(*resp));
        ULONG max_bs = out_len - (ULONG)sizeof(IRIS_ENC_SUBMIT_RESP);

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS ||
            !e->sessions[req.session_handle - 1U] || !e->sessions[req.session_handle - 1U]->is_encoder) {
            resp->status = -22;
            iris_unlock(e);
            if (in_copy) ExFreePoolWithTag(in_copy, IRIS_POOL_TAG);
            info = sizeof(IRIS_ENC_SUBMIT_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        int rc = 0;
        if (!us->enc_started) {
            rc = iris_enc_start_streaming(e, us);
        }
        if (rc == 0 && req.in_bytes > 0U) {
            rc = iris_pack_yuv_to_dma((uint8_t *)us->in_bufs[0].va, us->in_bufs[0].bytes,
                                      us->sess.enc_stride, us->sess.enc_scanline,
                                      in_copy, req.in_bytes,
                                      us->sess.enc_raw_width, us->sess.enc_raw_height,
                                      req.in_stride, req.in_scanline,
                                      us->sess.enc_is_p010 ? TRUE : FALSE);
            if (rc == 0) {
                clean_to_poc(us->in_bufs[0].va, us->enc_nv12_size);
                if (req.flags & IRIS_ENC_FLAG_FORCE_KEYFRAME) {
                    (void)qcom_iris_encoder_request_sync_frame(&us->sess);
                }
                us->in_buf_busy[0] = TRUE;
                rc = qcom_iris_session_queue_input(&us->sess, 0U, us->in_bufs[0].iova, us->in_bufs[0].bytes,
                                                   0U, us->enc_nv12_size, req.timestamp_us, 0U);
                if (rc != 0) us->in_buf_busy[0] = FALSE;
            }
        }
        if (rc == 0 && (req.flags & IRIS_ENC_FLAG_DRAIN)) {
            us->draining = TRUE;
            us->drain_last_seen = FALSE;
            (void)qcom_iris_encoder_drain(&us->sess);
        }

        /* Purely interrupt-driven wait for encoded Annex-B output frame (ZERO polling) */
        uint64_t deadline = now_ms_host() + 1500ULL;
        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag) {
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) break;
            uint64_t now = now_ms_host();
            if (now >= deadline) break;
            uint64_t rem = deadline - now;
            iris_unlock(e);
            LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
            (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
            iris_lock(e);
        }

        struct qcom_iris_frame enc_out;
        BOOLEAN have_enc = (!us->failed_flag && rc == 0) ? us_fifo_pop(us, &enc_out) : FALSE;

        if (us->failed_flag) {
            resp->status = -(int32_t)(us->fail_hfi_err ? us->fail_hfi_err : 5U);
            info = sizeof(IRIS_ENC_SUBMIT_RESP);
        } else if (rc != 0) {
            resp->status = rc;
            info = sizeof(IRIS_ENC_SUBMIT_RESP);
        } else if (have_enc) {
            uint32_t idx = enc_out.index;
            uint32_t off = enc_out.data_offset;
            uint32_t got = enc_out.data_size;
            if (idx < us->out_buf_count && us->out_bufs[idx].va && off < us->out_bufs[idx].bytes) {
                uint32_t avail = us->out_bufs[idx].bytes - off;
                if (got > avail) got = avail;
                if (got > max_bs) got = max_bs;
                if (got > 0U) {
                    clean_to_poc((uint8_t *)us->out_bufs[idx].va + off, (got + 4095U) & ~4095U);
                    memcpy((uint8_t *)buf + sizeof(IRIS_ENC_SUBMIT_RESP), (const uint8_t *)us->out_bufs[idx].va + off, got);
                }
                if (!us->out_buf_in_hw[idx] && us->sess.state == QcomIrisStreaming) {
                    if (qcom_iris_session_queue_output(&us->sess, idx, us->out_bufs[idx].iova, us->out_bufs[idx].bytes) == 0)
                        us->out_buf_in_hw[idx] = TRUE;
                }
            } else {
                got = 0U;
            }
            resp->status         = 0;
            resp->out_bytes      = got;
            resp->picture_type   = enc_out.picture_type;
            resp->is_keyframe    = enc_out.keyframe ? 1U : 0U;
            resp->timestamp_us   = enc_out.timestamp;
            resp->frames_encoded = us->frames_encoded;
            resp->irq_count      = e->irq_count;
            info = sizeof(IRIS_ENC_SUBMIT_RESP) + got;
        } else {
            resp->status         = 1;
            resp->frames_encoded = us->frames_encoded;
            resp->irq_count      = e->irq_count;
            info = sizeof(IRIS_ENC_SUBMIT_RESP);
        }
        iris_unlock(e);
        if (in_copy) ExFreePoolWithTag(in_copy, IRIS_POOL_TAG);
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

complete:
    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* ---- PnP / Power ---- */
typedef struct __attribute__((packed)) _CM_PARTIAL_DESC_MIN {
    uint8_t  Type;
    uint8_t  ShareDisposition;
    uint16_t Flags;
    union {
        struct { uint32_t Level; uint32_t Vector; uint64_t Affinity; } Interrupt;
        uint8_t Raw[16];
    } u;
} CM_PARTIAL_DESC_MIN;

typedef struct __attribute__((packed)) _CM_FULL_DESC_MIN {
    uint32_t InterfaceType;
    uint32_t BusNumber;
    uint16_t Version;
    uint16_t Revision;
    uint32_t Count;
    CM_PARTIAL_DESC_MIN Descs[1];
} CM_FULL_DESC_MIN;

typedef struct __attribute__((packed)) _CM_RES_LIST_MIN {
    uint32_t Count;
    CM_FULL_DESC_MIN List[1];
} CM_RES_LIST_MIN;

static void iris_cleanup_hw(IRIS_EXT *e) {
    e->started = FALSE;
    e->hw_ready = FALSE;
    __atomic_store_n(&e->stop_req, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e->recovery_armed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->suspend_armed, 0, __ATOMIC_RELEASE);
    KeSetEvent(&e->irq_evt, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
    if (e->pm_thread) {
        KeWaitForSingleObject(e->pm_thread, Executive, KernelMode, FALSE, NULL);
        ObfDereferenceObject(e->pm_thread);
        e->pm_thread = NULL;
    }
    if (e->irq_thread) {
        KeWaitForSingleObject(e->irq_thread, Executive, KernelMode, FALSE, NULL);
        ObfDereferenceObject(e->irq_thread);
        e->irq_thread = NULL;
    }
    for (uint32_t i = 0; i < MAX_SESSIONS; i++) iris_destroy_session(e, i);
    if (e->dmabuf_cb) {
        ObDereferenceObject(e->dmabuf_cb);
        e->dmabuf_cb = NULL;
    }
    if (e->core.state == QcomIrisCoreInit) {
        qcom_iris_core_deinit(&e->core);
    }
    if (e->irq_obj) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_FULLY_SPECIFIED, { e->irq_obj } };
        IoDisconnectInterruptEx(&d);
        e->irq_obj = NULL;
    }
    iris_dma_free(e, &e->uc_buf);
    if (e->smmu_va && e->smmu_dom.routed) {
        const struct sm8550_apps_smmu_io sio = { e, cb_smmu_rd, cb_smmu_wr };
        sm8550_apps_smmu_unroute(&sio, &e->smmu_dom);
    }
    for (uint32_t i = 0; i < e->tbl_count; i++) {
        if (e->tbl_pages[i].va) MmFreeContiguousMemorySpecifyCache((PVOID)e->tbl_pages[i].va, 4096U, MmCached);
    }
    e->tbl_count = 0;
    if (e->vpu_va)     { MmUnmapIoSpace((PVOID)e->vpu_va, QCOM_IRIS_SIZE); e->vpu_va = NULL; }
    if (e->gcc_va)     { MmUnmapIoSpace((PVOID)e->gcc_va, SM8550_GCC_SIZE); e->gcc_va = NULL; }
    if (e->videocc_va) { MmUnmapIoSpace((PVOID)e->videocc_va, SM8550_VIDEO_CC_SIZE); e->videocc_va = NULL; }
    if (e->smmu_va)    { MmUnmapIoSpace((PVOID)e->smmu_va, SM8550_APPS_SMMU_SIZE); e->smmu_va = NULL; }
    if (e->rsc_va)     { MmUnmapIoSpace((PVOID)e->rsc_va, SZ_APPS_RSC); e->rsc_va = NULL; }
}

static NTSTATUS IrisStartDevice(IRIS_EXT *e, const CM_RES_LIST_MIN *trans) {
    klog_reset(&g_IrisLog);
    klog_str(&g_IrisLog, "=== QcomIris v2.6.1.0 (SM8550 Iris v3 Hardware Video Decoder & Encoder) ===\r\n");

    e->sess_ops.context         = e;
    e->sess_ops.send            = sess_send_cb;
    e->sess_ops.allocate        = sess_alloc_cb;
    e->sess_ops.release         = sess_rel_cb;
    e->sess_ops.wait            = sess_wait_cb;
    e->sess_ops.signal          = sess_signal_cb;
    e->sess_ops.input_done      = sess_in_done_cb;
    e->sess_ops.output_done     = sess_out_done_cb;
    e->sess_ops.settings_change = sess_sc_cb;
    e->sess_ops.failed          = sess_failed_cb;

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)QCOM_IRIS_BASE;        e->vpu_va     = (volatile uint8_t *)MmMapIoSpace(pa, QCOM_IRIS_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)SM8550_GCC_BASE;       e->gcc_va     = (volatile uint8_t *)MmMapIoSpace(pa, SM8550_GCC_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)SM8550_VIDEO_CC_BASE;  e->videocc_va = (volatile uint8_t *)MmMapIoSpace(pa, SM8550_VIDEO_CC_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)SM8550_APPS_SMMU_BASE; e->smmu_va    = (volatile uint8_t *)MmMapIoSpace(pa, SM8550_APPS_SMMU_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)PA_APPS_RSC;           e->rsc_va     = (volatile uint8_t *)MmMapIoSpace(pa, SZ_APPS_RSC, MmNonCached);

    if (!e->vpu_va || !e->gcc_va || !e->videocc_va || !e->smmu_va || !e->rsc_va) {
        klog_str(&g_IrisLog, "IRIS_START: MMIO map failed\r\n"); klog_flush(&g_IrisLog, g_IrisLogPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    e->vpu_io.context = e; e->vpu_io.read = cb_vpu_rd; e->vpu_io.write = cb_vpu_wr; e->vpu_io.delay_us = cb_delay_us;
    e->cc_io.context  = e; e->cc_io.read  = cb_cc_rd;  e->cc_io.write  = cb_cc_wr;  e->cc_io.delay_us  = cb_delay_us;

    /* Setup SM8550 Apps SMMU 4K Stage-1 domain for SIDs 0x1940 & 0x1947 */
    static const uint16_t kSids[2] = { 0x1940U, 0x1947U };
    const struct sm8550_apps_smmu_io sio = { e, cb_smmu_rd, cb_smmu_wr };
    int rc = sm8550_apps_smmu_pick(&sio, kSids, 2U, &e->smmu_dom);
    if (rc == 0) {
        static const uint8_t oas[6] = { 32, 36, 40, 42, 44, 48 };
        unsigned code = (e->smmu_dom.id2 >> 4) & 0xFU;
        unsigned out_bits = (code < 6U) ? oas[code] : 0U;
        if (out_bits == 0U) rc = -95;
        else {
            e->phys_limit = 1ULL << out_bits;
            e->tbl_prov.cookie = e;
            e->tbl_prov.allocate = tbl_alloc;
            e->tbl_prov.find = tbl_find;
            e->tbl_prov.overlaps = tbl_overlaps;
            const struct qcom_iris_mmu_memory mem = { e, cb_host_alloc, cb_host_free };
            const ArmSmmu4KLiveVisibility vis = { e, tbl_publish };
            rc = qcom_iris_mmu_prepare(&e->mmu, &mem, &e->tbl_prov, &vis, out_bits);
            const ArmSmmu4KIo kit = { e, (size_t)SM8550_APPS_SMMU_SIZE, cb_kit_rd32, cb_kit_rd64, cb_kit_wr32, cb_kit_wr64, cb_kit_barrier };
            if (rc == 0) rc = qcom_iris_mmu_program(&e->mmu, &kit, e->smmu_dom.bank, e->smmu_dom.asid, IRIS_SMMU_POLL_BUDGET);
            if (rc == 0) rc = sm8550_apps_smmu_route(&sio, &e->smmu_dom);
        }
    }
    klog_str(&g_IrisLog, "IRIS_SMMU: rc="); klog_hex32(&g_IrisLog, (uint32_t)rc);
    klog_str(&g_IrisLog, " bank="); klog_u32(&g_IrisLog, e->smmu_dom.bank);
    klog_str(&g_IrisLog, " asid="); klog_u32(&g_IrisLog, e->smmu_dom.asid);
    klog_str(&g_IrisLog, " out_bits="); klog_u32(&g_IrisLog, e->mmu.arena.config.output_bits);
    klog_nl(&g_IrisLog);
    if (rc != 0) { klog_flush(&g_IrisLog, g_IrisLogPath); return STATUS_SUCCESS; }

    /* Allocate 1 MiB-aligned contiguous UC Queue + SFR region (required contiguous by firmware) */
    uint32_t uc_sz = qcom_iris_uc_region_size();
    rc = iris_dma_alloc_contiguous(e, uc_sz, (1U << 20), &e->uc_buf);
    if (rc != 0) {
        klog_str(&g_IrisLog, "IRIS_UC: alloc failed rc="); klog_hex32(&g_IrisLog, (uint32_t)rc);
        klog_nl(&g_IrisLog); klog_flush(&g_IrisLog, g_IrisLogPath);
        return STATUS_SUCCESS;
    }

    static struct qcom_iris_core_ops ops_inst;
    ops_inst = g_CoreOps;
    ops_inst.context = e;
    uint8_t *base = (uint8_t *)e->uc_buf.va;
    struct qcom_iris_queues queues = { base, e->uc_buf.iova };
    qcom_iris_core_setup(&e->core, &ops_inst, &e->vpu_io, &queues,
                         (volatile uint32_t *)(base + QCOM_IRIS_QUEUE_BYTES),
                         e->uc_buf.iova + (uint32_t)QCOM_IRIS_QUEUE_BYTES, 4U);

    /* Connect GIC_SPI 174 (GSIV 0xCE) from Translated resources */
    KeInitializeDpc(&e->irq_dpc, IrisIrqDpc, e);
    KeInitializeEvent(&e->irq_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->init_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->pm_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->core_mutex, SynchronizationEvent, TRUE); /* Signalled = unlocked */

    NTSTATUS irq_st = STATUS_UNSUCCESSFUL;
    if (trans && trans->Count >= 1U) {
        ULONG cnt = trans->List[0].Count;
        if (cnt > 16U) cnt = 16U;
        for (ULONG i = 0; i < cnt; i++) {
            if (trans->List[0].Descs[i].Type == 2U /* CmResourceTypeInterrupt */) {
                const CM_PARTIAL_DESC_MIN *d = &trans->List[0].Descs[i];
                IO_CONNECT_INTERRUPT_PARAMETERS p;
                memset(&p, 0, sizeof(p));
                p.Version = CONNECT_FULLY_SPECIFIED;
                p.FullySpecified.PhysicalDeviceObject = e->pdo;
                p.FullySpecified.InterruptObject = &e->irq_obj;
                p.FullySpecified.ServiceRoutine = IrisIsr;
                p.FullySpecified.ServiceContext = e;
                p.FullySpecified.SynchronizeIrql = (KIRQL)d->u.Interrupt.Level;
                p.FullySpecified.ShareVector = (d->ShareDisposition == 3U) ? TRUE : FALSE;
                p.FullySpecified.Vector = d->u.Interrupt.Vector;
                p.FullySpecified.Irql = (KIRQL)d->u.Interrupt.Level;
                p.FullySpecified.InterruptMode = (d->Flags & 1U) ? 1U : 0U;
                p.FullySpecified.ProcessorEnableMask = (KAFFINITY)d->u.Interrupt.Affinity;
                irq_st = IoConnectInterruptEx(&p);
                break;
            }
        }
    }

    HANDLE th = NULL;
    if (NT_SUCCESS(irq_st) && NT_SUCCESS(PsCreateSystemThread(&th, 0x001F03FFU, NULL, NULL, NULL, IrisIrqWorker, e))) {
        (void)ObReferenceObjectByHandle(th, 0x00100000U, NULL, KernelMode, &e->irq_thread, NULL);
        ZwClose(th);
        HANDLE pm_th = NULL;
        if (NT_SUCCESS(PsCreateSystemThread(&pm_th, 0x001F03FFU, NULL, NULL, NULL, IrisPmWorker, e))) {
            (void)ObReferenceObjectByHandle(pm_th, 0x00100000U, NULL, KernelMode, &e->pm_thread, NULL);
            ZwClose(pm_th);
        }
        e->hw_ready = TRUE;
    }

    klog_str(&g_IrisLog, "IRIS_IRQ_CONNECT="); klog_hex32(&g_IrisLog, (uint32_t)irq_st);
    klog_str(&g_IrisLog, " hw_ready="); klog_u32(&g_IrisLog, e->hw_ready ? 1U : 0U);
    klog_str(&g_IrisLog, " uc_iova="); klog_hex32(&g_IrisLog, e->uc_buf.iova);
    klog_nl(&g_IrisLog);
    klog_flush(&g_IrisLog, g_IrisLogPath);
    return STATUS_SUCCESS;
}

static NTSTATUS IrisPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = (IRIS_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        const CM_RES_LIST_MIN *trans = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument2;
        NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
        if (IoForwardIrpSynchronously(e->lower, Irp)) {
            st = Irp->IoStatus.Status;
            if (NT_SUCCESS(st) && !e->started) {
                st = IrisStartDevice(e, trans);
                if (NT_SUCCESS(st)) e->started = TRUE;
            }
        }
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL) {
        iris_cleanup_hw(e);
    } else if (minor == IRP_MN_REMOVE_DEVICE) {
        iris_cleanup_hw(e);
        UNICODE_STRING sym, legacy_sym;
        RtlInitUnicodeString(&sym, g_IrisSymLink);
        RtlInitUnicodeString(&legacy_sym, g_IrisLegacySymLink);
        IoDeleteSymbolicLink(&sym);
        IoDeleteSymbolicLink(&legacy_sym);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(e->lower, Irp);
        IoDetachDevice(e->lower);
        IoDeleteDevice(Dev);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS IrisPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = (IRIS_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (sl->MinorFunction == IRP_MN_SET_POWER && sl->Parameters.Power.Type == DevicePowerState) {
        ULONG dstate = sl->Parameters.Power.State;
        if (dstate >= PowerDeviceD3) {
            if (e->started && e->hw_ready) {
                iris_lock(e);
                e->power_d3 = TRUE;
                __atomic_store_n(&e->recovery_armed, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&e->suspend_armed, 0, __ATOMIC_RELEASE);
                for (uint32_t i = 0; i < MAX_SESSIONS; i++) {
                    if (e->sessions[i]) qcom_iris_session_fail(&e->sessions[i]->sess, HFI_ERROR_FATAL);
                }
                if (e->core.state == QcomIrisCoreInit) {
                    qcom_iris_core_deinit(&e->core);
                }
                e->rpmh_voted = FALSE;
                klog_str(&g_IrisLog, "IRIS_POWER: entered D3 (VPU powered off)\r\n");
                klog_flush(&g_IrisLog, g_IrisLogPath);
                iris_unlock(e);
            }
        } else if (dstate == PowerDeviceD0) {
            if (e->started && e->hw_ready) {
                iris_lock(e);
                e->power_d3 = FALSE;
                __atomic_store_n(&e->pm_resume_pending, 1, __ATOMIC_RELEASE);
                klog_str(&g_IrisLog, "IRIS_POWER: resumed D0 (SMMU re-route & lazy core re-init armed)\r\n");
                klog_flush(&g_IrisLog, g_IrisLogPath);
                iris_unlock(e);
                KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
            }
        }
    }
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(e->lower, Irp);
}

static NTSTATUS IrisPassThrough(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = (IRIS_EXT *)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS IrisAddDevice(PDRIVER_OBJECT Drv, PDEVICE_OBJECT Pdo) {
    UNICODE_STRING dev_name, sym_name, legacy_sym_name;
    RtlInitUnicodeString(&dev_name, g_IrisDevName);
    RtlInitUnicodeString(&sym_name, g_IrisSymLink);
    RtlInitUnicodeString(&legacy_sym_name, g_IrisLegacySymLink);
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(Drv, sizeof(IRIS_EXT), &dev_name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    IRIS_EXT *e = (IRIS_EXT *)fdo->DeviceExtension;
    memset(e, 0, sizeof(*e));
    e->fdo   = fdo;
    e->pdo   = Pdo;
    e->lower = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!e->lower) { IoDeleteDevice(fdo); return STATUS_NO_SUCH_DEVICE; }
    (void)IoCreateSymbolicLink(&sym_name, &dev_name);
    (void)IoCreateSymbolicLink(&legacy_sym_name, &dev_name);
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID IrisUnload(PDRIVER_OBJECT Drv) { (void)Drv; }

NTSTATUS DriverEntry(PDRIVER_OBJECT Drv, PUNICODE_STRING RegPath) {
    (void)RegPath;
    Drv->DriverUnload = IrisUnload;
    Drv->DriverExtension->AddDevice = IrisAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) Drv->MajorFunction[i] = IrisPassThrough;
    Drv->MajorFunction[IRP_MJ_CREATE]         = IrisCreateClose;
    Drv->MajorFunction[IRP_MJ_CLOSE]          = IrisCreateClose;
    Drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = IrisDeviceControl;
    Drv->MajorFunction[IRP_MJ_PNP]            = IrisPnp;
    Drv->MajorFunction[IRP_MJ_POWER]          = IrisPower;
    return STATUS_SUCCESS;
}
