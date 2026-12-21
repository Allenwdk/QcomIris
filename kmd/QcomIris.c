/*
 * QcomIris.c - Native Windows 11 ARM64 SM7675 Iris v3 Hardware Video Codec KMD
 * for Xiaomi Pad 7 (uke, ACPI\QCOM0733\0 / UKEV0001).
 *
 * Strictly interrupt-driven (GIC_SPI 174 / GSIV 0xCE, ZERO polling):
 *   - Coexists with uke-soc-arb.sys (Apps SMMU Stage-1 LPAE CB/SMR for SIDs 0x1940 & 0x1947,
 *     plus RPMh mxc.lvl / mmcx.lvl / MM1 / CN0 arbitration; maps only GR0+GR1 8 KiB + owned 4 KiB CB!)
 *   - VIDEO_CC (0x0AAF0000) + 4 KiB GCC video branch page (0x00132000) (Sm7675VideoCc, 192 MHz initial core)
 *   - PAS 9 firmware authentication (C:\Windows\System32\drivers\WinUkeFw\fw_video\vpu30_2v.mbn)
 *     + tz_cp_config_vpu3 SCM (0x0C, 0x08) + Cliffs 2-pipe MMIO mmap ABI
 *   - Mainline HFI Gen2 Core + Session state machine (num_vpp_pipe = 2, Iris33 line-buffer sizing)
 *   - Exposes \\.\QcomIris (and legacy alias \\.\WinQcomIris) IOCTLs for WinQcomIrisMft.dll and iris_verify.exe
 */
#include "win_hid_irq.h"
#include "winsheng_klog.h"
#include "win_iris_ioctl.h"
#include "uke_arb_bridge.h"
#include "adreno740_dmabuf.h"
#include "iris_out_fifo.h"

#include "QcomIrisCore.h"
#include "QcomIrisSession.h"
#include "QcomIrisMmu.h"
#include "QcomIrisHfi.h"
#include "QcomIrisVpu.h"
#include "QcomMdt.h"
#include "QcomScm.h"
#include "Sm7675VideoCc.h"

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

#define PASSIVE_LEVEL 0U
#define IRP_MJ_CLEANUP 0x12U
typedef struct _IRIS_FILE_OBJECT {
    USHORT         Type;
    USHORT         Size;
    ULONG          Pad0;
    PDEVICE_OBJECT DeviceObject;
    PVOID          Vpb;
    PVOID          FsContext;
    PVOID          FsContext2;
} IRIS_FILE_OBJECT, *PIRIS_FILE_OBJECT;
_Static_assert(offsetof(IRIS_FILE_OBJECT, FsContext) == 0x18U, "FILE_OBJECT.FsContext must be at offset 0x18");
typedef BOOLEAN (*PKSYNCHRONIZE_ROUTINE)(PVOID SynchronizeContext);
DLLIMPORT BOOLEAN   NTAPI KeSynchronizeExecution(PKINTERRUPT Interrupt,
                                                 PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
                                                 PVOID SynchronizeContext);
DLLIMPORT KIRQL     NTAPI KeGetCurrentIrql(VOID);
DLLIMPORT VOID      NTAPI RtlCopyMemory(PVOID Destination, const VOID *Source, SIZE_T Length);
DLLIMPORT VOID      NTAPI RtlMoveMemory(PVOID Destination, const VOID *Source, SIZE_T Length);
DLLIMPORT VOID      NTAPI RtlZeroMemory(PVOID Destination, SIZE_T Length);
DLLIMPORT VOID      NTAPI RtlFillMemory(PVOID Destination, SIZE_T Length, UCHAR Fill);

typedef NTSTATUS (*PDRIVER_NOTIFICATION_CALLBACK_ROUTINE)(PVOID NotificationStructure, PVOID Context);
/* PIO_WORKITEM and PIO_WORKITEM_ROUTINE are already defined in win_hid_irq.h */
#define IRIS_EVENT_CAT_DEVICE_INTERFACE_CHANGE 2U
#define IRIS_PNPNOTIFY_INCLUDE_EXISTING        0x00000001U
#define IRIS_WORK_QUEUE_DELAYED                1U
#define IRIS_ARB_RETRY_MIN_MS                  100U
#define IRIS_ARB_RETRY_MAX_MS                  2000U
DLLIMPORT NTSTATUS     NTAPI IoRegisterPlugPlayNotification(
    ULONG EventCategory, ULONG EventCategoryFlags, PVOID EventCategoryData,
    PDRIVER_OBJECT DriverObject, PDRIVER_NOTIFICATION_CALLBACK_ROUTINE CallbackRoutine,
    PVOID Context, PVOID *NotificationEntry);
DLLIMPORT NTSTATUS     NTAPI IoUnregisterPlugPlayNotificationEx(PVOID NotificationEntry);
DLLIMPORT PIO_WORKITEM NTAPI IoAllocateWorkItem(PDEVICE_OBJECT DeviceObject);
DLLIMPORT VOID         NTAPI IoFreeWorkItem(PIO_WORKITEM IoWorkItem);
DLLIMPORT VOID         NTAPI IoQueueWorkItem(PIO_WORKITEM IoWorkItem, PIO_WORKITEM_ROUTINE WorkerRoutine,
                                             ULONG QueueType, PVOID Context);
DLLIMPORT VOID         NTAPI KeClearEvent(PKEVENT Event);
DLLIMPORT NTSTATUS     NTAPI ZwWaitForSingleObject(HANDLE Object, BOOLEAN Alertable, PLARGE_INTEGER Timeout);

/* WDM Power Policy Owner (PPO) S-IRP -> D-IRP declarations (exported by ntoskrnl.exe) */
#define IRIS_POWER_SYSTEM_UNSPECIFIED        0U
#define IRIS_POWER_SYSTEM_WORKING            1U
#define IRIS_POWER_SYSTEM_SLEEPING1          2U
#define IRIS_POWER_SYSTEM_SLEEPING2          3U
#define IRIS_POWER_SYSTEM_SLEEPING3          4U
#define IRIS_POWER_SYSTEM_HIBERNATE          5U
#define IRIS_POWER_SYSTEM_SHUTDOWN           6U
#define IRIS_STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016L)

typedef union _IRIS_POWER_STATE {
    ULONG SystemState;
    ULONG DeviceState;
} IRIS_POWER_STATE, *PIRIS_POWER_STATE;
_Static_assert(sizeof(IRIS_POWER_STATE) == 4U, "Windows POWER_STATE must be 4 bytes");

typedef VOID (*PIRIS_REQUEST_POWER_COMPLETE)(PDEVICE_OBJECT DeviceObject,
                                             UCHAR MinorFunction,
                                             IRIS_POWER_STATE PowerState,
                                             PVOID Context,
                                             PIO_STATUS_BLOCK IoStatus);

DLLIMPORT NTSTATUS         NTAPI PoRequestPowerIrp(PDEVICE_OBJECT DeviceObject,
                                                   UCHAR MinorFunction,
                                                   IRIS_POWER_STATE PowerState,
                                                   PIRIS_REQUEST_POWER_COMPLETE CompletionFunction,
                                                   PVOID Context,
                                                   PIRP *Irp);
DLLIMPORT IRIS_POWER_STATE NTAPI PoSetPowerState(PDEVICE_OBJECT DeviceObject,
                                                 ULONG Type,
                                                 IRIS_POWER_STATE State);

#include "iris_power.h"

#define IRIS_POOL_TAG               0x53495249U /* 'IRIS' */
#define PA_APPS_SMMU                0x15000000ULL
#define APPS_SMMU_WINDOW_BYTES      0x00100000U
#define APPS_SMMU_GR_BYTES          0x00002000U
#define APPS_SMMU_CB_BYTES          0x00001000U
#define PA_GCC_VIDEO_PAGE           0x00132000ULL
#define SZ_GCC_VIDEO_PAGE           0x00001000U
#define GCC_VIDEO_PAGE_OFF          0x00032000U
#define PA_VIDEO_CARVEOUT           0x9899C000ULL
#define SZ_VIDEO_CARVEOUT           0x00800000U

#define IRIS_MVS0_HZ                576000000U
#define IRIS_NUM_VPP_PIPE           2U
#define IRIS_SID_NS                 0x1940U
#define IRIS_SID_NS_PXL             0x1947U
#define IRIS_LEVEL_NOMINAL          256U
#define IRIS_SMMU_POLL_BUDGET       1000U

/* Wrapper / Cliffs preset registers (from UniXNU-uke / UkeVideoProbe.cpp) */
#define IRIS_WRAPPER_INTR_STATUS    0xB000CU
#define IRIS_WRAPPER_INTR_MASK      0xB0010U
#define IRIS_INTR_BITS              ((1U << 2) | (1U << 3)) /* A2HCPU | A2HWD */

static const struct {
    uint64_t physical;
    uint32_t iova;
    uint32_t mmap_word;
} kCliffsDeviceRegions[3] = {
    { 0x17421000ULL, 0xFFADE000U, 21U },
    { 0x00508000ULL, 0xFFADF000U, 19U },
    { 0x0AAE0000ULL, 0xFFAE0000U, 11U },
};

/* SCM constants */
#define IRIS_SCM_SVC_BOOT           0x01U
#define IRIS_SCM_BOOT_REMOTE_STATE  0x0AU
#define IRIS_SCM_SVC_MP             0x0CU
#define IRIS_SCM_MP_VIDEO_VAR       0x08U

#define MAX_TABLE_PAGES             1024U
#define MAX_INPUT_BUFS              4U
#define ENC_INPUT_BUFS              4U
#define MAX_OUTPUT_BUFS             24U
#define MAX_SESSIONS                16U

/* Freestanding libc shims backed by optimized ntoskrnl Rtl*Memory routines */
void *memset(void *dst, int v, size_t n) {
    if (n == 0U) return dst;
    if (v == 0) RtlZeroMemory(dst, n);
    else        RtlFillMemory(dst, n, (UCHAR)v);
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    if (n > 0U) RtlCopyMemory(dst, src, n);
    return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
    if (n > 0U) RtlMoveMemory(dst, src, n);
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
static void invalidate_to_poc(const volatile void *addr, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = (uintptr_t)4U << ((ctr >> 16) & 0xFU);
    if (line < 16U) line = 64U;
    uintptr_t p = (uintptr_t)addr & ~(line - 1U);
    uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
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
    ULONG     cache_type;
    BOOLEAN   mapped;
    BOOLEAN   external_gpu; /* TRUE when backed by pinned Adreno740 GEM BO (zero-copy dma-buf) */
    uint32_t  gem_handle;
    PVOID     gem_cookie;
} IRIS_DMA_BUF;

typedef struct _IRIS_USER_SESSION {
    volatile LONG             ref_count;
    BOOLEAN                   closing;
    BOOLEAN                   in_use;
    BOOLEAN                   is_encoder;
    BOOLEAN                   enc_started;
    BOOLEAN                   decode_order;
    PVOID                     owner_ctx;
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
    BOOLEAN                   firmware_lost;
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

#include "iris_log.h"

typedef struct _IRIS_EXT {
    PDEVICE_OBJECT     fdo;
    PDEVICE_OBJECT     pdo;
    PDEVICE_OBJECT     lower;
    IRIS_LOG          *log;
    uint32_t           open_handles;
    uint32_t           open_log_count;
    uint32_t           attach_log_count;
    BOOLEAN            started;
    BOOLEAN            hw_ready;
    IRIS_POWER         power;
    PIO_WORKITEM       power_workitem;
    LONG               power_online;
    EX_RUNDOWN_REF     clients;
    KEVENT             io_drained;
    ULONG              active_io;     /* admitted D0 operations, including unlocked waits */
    BOOLEAN            pm_ref;        /* activation retained for delayed work */
    BOOLEAN            initializing;
    BOOLEAN            quiescing;
    BOOLEAN            power_d3;      /* core_mutex, independent of PoFx acknowledgements */

    volatile uint8_t  *vpu_va;
    volatile uint8_t  *gcc_va;
    volatile uint8_t  *videocc_va;
    volatile uint8_t  *smmu_gr_va;
    volatile uint8_t  *smmu_cb_va;

    UKE_ARB_BRIDGE     arb;
    UKE_ARB_SMMU_GRANT smmu_grant;
    uint32_t           resume_smr[2];
    uint32_t           resume_s2cr[2];
    uint32_t           resume_ttbr0[2];
    uint32_t           smmu_extra_smr;
    uint32_t           smmu_cb_off;
    uint32_t           smmu_cb_idx;
    uint32_t           smmu_asid;
    BOOLEAN            smmu_acquired;

    PKINTERRUPT        irq_obj;
    KDPC               irq_dpc;
    KEVENT             irq_evt;
    KEVENT             init_evt;
    KEVENT             pm_evt;
    KEVENT             core_mutex; /* Binary SynchronizationEvent used as sleepable lock! */
    volatile LONG      stop_req;
    volatile LONG      irq_pending;
    volatile LONG      irq_enabled;
    volatile LONG      vpu_mmio_on;
    BOOLEAN            recovery_armed;
    BOOLEAN            suspend_armed;
    BOOLEAN            smmu_restore_pending;
    uint64_t           recovery_due_ms;
    uint64_t           suspend_due_ms;
    HANDLE             irq_thread;
    HANDLE             pm_thread;

    BOOLEAN            has_irq_desc;
    UCHAR              irq_share;
    USHORT             irq_flags;
    ULONG              irq_level;
    ULONG              irq_vector;
    ULONG_PTR          irq_affinity;
    PVOID              arb_pnp_notif;
    PIO_WORKITEM       arb_workitem;
    volatile LONG      arb_work_queued;
    volatile LONG      arb_pending;
    BOOLEAN            arb_retry_armed;
    uint64_t           arb_retry_due_ms;
    uint32_t           arb_retry_delay_ms;

    struct qcom_iris_core      core;
    struct qcom_iris_core_ops  core_ops;
    struct qcom_iris_session_ops sess_ops;
    struct qcom_iris_vpu_io    vpu_io;
    struct sm7675_video_cc_io  cc_io;
    struct sm7675_video_cc_state cc_state;
    struct qcom_iris_mmu       mmu;
    ArmSmmu4KTablePages        tbl_prov;

    IRIS_TABLE_PAGE    tbl_pages[MAX_TABLE_PAGES];
    uint32_t           tbl_count;
    uint64_t           phys_limit;
    IRIS_DMA_BUF       uc_buf;
    IRIS_DMA_BUF       fw_mmap_buf;

    uint32_t           rpmh_mask;
    BOOLEAN            rpmh_on;
    uint32_t           irq_count;
    uint32_t           irq_passes;
    int32_t            fw_load_rc;
    uint32_t           videocc_fail;
    int64_t            scm_x0;
    uint64_t           scm_x1;
    int32_t            init_rc;
    BOOLEAN            init_signalled;

    IRIS_USER_SESSION *sessions[MAX_SESSIONS];
    PCALLBACK_OBJECT   dmabuf_cb;
} IRIS_EXT;

static const WCHAR   g_IrisFwPath[]        = L"\\??\\C:\\Windows\\System32\\drivers\\WinUkeFw\\fw_video\\vpu30_2v.mbn";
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
        e->scm_x0 = res.x0;
        e->scm_x1 = res.x1;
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
static uint32_t cb_vpu_rd(void *ctx, uint32_t off) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!e->vpu_va || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return 0U;
    return rd32(e->vpu_va, off);
}
static void cb_vpu_wr(void *ctx, uint32_t off, uint32_t v) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!e->vpu_va || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return;
    wr32(e->vpu_va, off, v);
}
static void cb_delay_us(void *ctx, unsigned us) {
    (void)ctx;
    if (us >= 50U && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER li;
        li.QuadPart = -(LONGLONG)us * 10LL; /* relative 100-ns units */
        (void)KeDelayExecutionThread(KernelMode, FALSE, &li);
        return;
    }
    KeStallExecutionProcessor(us);
}

static uint32_t cb_cc_rd(void *ctx, enum sm7675_video_cc_window w, uint32_t off) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (w == Sm7675VideoGcc) {
        if (off < GCC_VIDEO_PAGE_OFF || off + 4U > GCC_VIDEO_PAGE_OFF + SZ_GCC_VIDEO_PAGE) return 0U;
        return rd32(e->gcc_va, off - GCC_VIDEO_PAGE_OFF);
    }
    if (off + 4U > (uint32_t)SM7675_VIDEO_CC_SIZE) return 0U;
    return rd32(e->videocc_va, off);
}
static void cb_cc_wr(void *ctx, enum sm7675_video_cc_window w, uint32_t off, uint32_t v) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (w == Sm7675VideoGcc) {
        if (off < GCC_VIDEO_PAGE_OFF || off + 4U > GCC_VIDEO_PAGE_OFF + SZ_GCC_VIDEO_PAGE) return;
        wr32(e->gcc_va, off - GCC_VIDEO_PAGE_OFF, v);
        return;
    }
    if (off + 4U > (uint32_t)SM7675_VIDEO_CC_SIZE) return;
    wr32(e->videocc_va, off, v);
}

/* Virtualized SMMU accessor: permits ONLY GR0+GR1 (8 KiB) and the single ARB-granted 4 KiB CB page */
static volatile uint8_t *smmu_ptr(IRIS_EXT *e, size_t at, size_t width) {
    if (at <= (size_t)APPS_SMMU_GR_BYTES && width <= (size_t)APPS_SMMU_GR_BYTES - at) {
        return e->smmu_gr_va + at;
    }
    if (e->smmu_cb_va && at >= (size_t)e->smmu_cb_off &&
        (at - (size_t)e->smmu_cb_off) <= (size_t)APPS_SMMU_CB_BYTES &&
        width <= (size_t)APPS_SMMU_CB_BYTES - (at - (size_t)e->smmu_cb_off)) {
        return e->smmu_cb_va + (at - (size_t)e->smmu_cb_off);
    }
    return NULL;
}
static int cb_kit_rd32(void *ctx, size_t at, uint32_t *val) {
    volatile uint8_t *p = smmu_ptr((IRIS_EXT *)ctx, at, 4U);
    if (!p) return 1;
    *val = *(volatile uint32_t *)p;
    return 0;
}
static int cb_kit_rd64(void *ctx, size_t at, uint64_t *val) {
    if (at & 7U) return 1;
    volatile uint8_t *p = smmu_ptr((IRIS_EXT *)ctx, at, 8U);
    if (!p) return 1;
    *val = *(volatile uint64_t *)p;
    return 0;
}
static int cb_kit_wr32(void *ctx, size_t at, uint32_t val) {
    volatile uint8_t *p = smmu_ptr((IRIS_EXT *)ctx, at, 4U);
    if (!p) return 1;
    *(volatile uint32_t *)p = val;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int cb_kit_wr64(void *ctx, size_t at, uint64_t val) {
    if (at & 7U) return 1;
    volatile uint8_t *p = smmu_ptr((IRIS_EXT *)ctx, at, 8U);
    if (!p) return 1;
    *(volatile uint64_t *)p = val;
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

static void wc_zero_safe(volatile uint8_t *dst, uint64_t n);

/* ---- DMA Contiguous & Scatter-Gather SMMU Allocation ---- */
static int iris_dma_alloc_contiguous_ex(IRIS_EXT *e, uint32_t bytes, uint32_t align, ULONG cache_type, IRIS_DMA_BUF *out) {
    memset(out, 0, sizeof(*out));
    uint32_t sz = (bytes + 4095U) & ~4095U;
    if (sz == 0U) return -22;
    PHYSICAL_ADDRESS lo, hi, bd;
    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)((e->phys_limit - 1ULL) & ~0xFFFULL);
    bd.QuadPart = 0;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(sz, lo, hi, bd, cache_type);
    if (!va) return -12;
    uint64_t pa = (uint64_t)MmGetPhysicalAddress(va).QuadPart;
    if (!pa || (pa & 0xFFFULL) || pa + sz > e->phys_limit) {
        MmFreeContiguousMemorySpecifyCache(va, sz, cache_type);
        return -14;
    }
    if (cache_type == MmNonCached) {
        wc_zero_safe((volatile uint8_t *)va, sz);
        __asm__ volatile("dsb sy" ::: "memory");
    } else {
        memset(va, 0, sz);
        clean_to_poc(va, sz);
    }
    struct qcom_iris_segment seg = { pa, sz };
    uint32_t iova = 0;
    int rc = (cache_type == MmNonCached)
        ? qcom_iris_mmu_map_nc(&e->mmu, &seg, 1U, align ? align : 4096U, &iova)
        : qcom_iris_mmu_map(&e->mmu, &seg, 1U, align ? align : 4096U, &iova);
    if (rc != 0) {
        MmFreeContiguousMemorySpecifyCache(va, sz, cache_type);
        return rc;
    }
    out->va         = va;
    out->mdl        = NULL;
    out->phys       = pa;
    out->iova       = iova;
    out->bytes      = sz;
    out->cache_type = cache_type;
    out->mapped     = TRUE;
    return 0;
}

static int iris_dma_alloc_contiguous(IRIS_EXT *e, uint32_t bytes, uint32_t align, IRIS_DMA_BUF *out) {
    return iris_dma_alloc_contiguous_ex(e, bytes, align, MmCached, out);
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

    out->va         = va;
    out->mdl        = mdl;
    out->phys       = 0ULL;
    out->iova       = iova;
    out->bytes      = sz;
    out->cache_type = MmCached;
    out->mapped     = TRUE;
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
    /* PnP teardown revokes both SID routes before freeing the entire domain.
     * A live grant still requires a successful unmap and TLB invalidation. */
    if (b->mapped && e->smmu_acquired) {
        if (e->smmu_restore_pending || qcom_iris_mmu_unmap(&e->mmu, b->iova, b->bytes) != 0) {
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
        MmFreeContiguousMemorySpecifyCache(b->va, b->bytes, b->cache_type);
    }
    memset(b, 0, sizeof(*b));
}

/* All four votes are per-client. Zero removes this client's contribution. */
static BOOLEAN iris_set_rpmh(IRIS_EXT *e, BOOLEAN on) {
    const uint32_t full_mask = 0x0FU;
    if (!on && !e->rpmh_mask) return TRUE;
    if (on && e->rpmh_on) return TRUE;
    e->rpmh_on = FALSE;
    if (!e->arb.Connected || !e->arb.If.VoteArc || !e->arb.If.VoteBcm) return FALSE;

    PVOID ctx = e->arb.If.InterfaceHeader.Context;
    UKE_ARB_CLIENT_HANDLE client = e->arb.ClientHandle;
    ULONG level = on ? IRIS_LEVEL_NOMINAL : 0U;
    NTSTATUS status[4];
    status[0] = e->arb.If.VoteArc(ctx, client, "mmcx.lvl", level);
    status[1] = e->arb.If.VoteArc(ctx, client, "mxc.lvl", level);
    status[2] = e->arb.If.VoteBcm(ctx, client, "MM1", 0U, on ? 1U : 0U);
    status[3] = e->arb.If.VoteBcm(ctx, client, "CN0", 0U, on ? 1U : 0U);

    uint32_t succeeded = 0U;
    for (unsigned i = 0; i < 4U; ++i) {
        if (NT_SUCCESS(status[i])) {
            succeeded |= 1U << i;
        } else {
            {
                KIRQL log_irql;
                WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
                klog_str(line, "IRIS_RPMH: on="); klog_u32(line, on);
                klog_str(line, " vote="); klog_u32(line, i);
                klog_str(line, " status="); klog_hex32(line, (uint32_t)status[i]);
                iris_log_end(e->log, log_irql);
            }
        }
    }
    if (on) {
        /* Even a failed transaction can have updated the arbiter's client slot. */
        e->rpmh_mask = full_mask;
        if (succeeded != full_mask) {
            (void)iris_set_rpmh(e, FALSE);
            return FALSE;
        }
        e->rpmh_on = TRUE;
    } else {
        e->rpmh_mask &= ~succeeded;
    }
    return succeeded == full_mask;
}

static void wc_copy_safe(volatile uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3U) == 0U) {
        volatile uint32_t *d32 = (volatile uint32_t *)dst;
        const uint32_t *s32 = (const uint32_t *)src;
        for (; i + 4U <= n; i += 4U) d32[i >> 2] = s32[i >> 2];
    }
    for (; i < n; i++) dst[i] = src[i];
}
static void wc_zero_safe(volatile uint8_t *dst, uint64_t n) {
    uint64_t i = 0;
    if (((uintptr_t)dst & 3U) == 0U) {
        volatile uint32_t *d32 = (volatile uint32_t *)dst;
        for (; i + 4ULL <= n; i += 4ULL) d32[i >> 2] = 0U;
    }
    for (; i < n; i++) dst[i] = 0U;
}

/* ---- Firmware Load (PAS 9 vpu30_2v.mbn + tz_cp_config_vpu3) ---- */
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
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart <= 0) {
        ZwClose(fw.fh); e->fw_load_rc = -5;
        iris_log_status(e->log, "IRIS_FW_QUERY_FAIL: st=", (uint32_t)st);
        return -5;
    }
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
            wc_copy_safe(dst + done, bounce, n);
            done += n;
        }
        if (!rc && s->memory_size > s->file_size) {
            wc_zero_safe(dst + s->file_size, s->memory_size - s->file_size);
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
    {
        KIRQL log_irql;
        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
        klog_str(line, "IRIS_FW_LOAD: rc="); klog_hex32(line, (uint32_t)rc);
        klog_str(line, " scm_x0="); klog_hex32(line, (uint32_t)e->scm_x0);
        klog_str(line, " scm_x1="); klog_hex32(line, (uint32_t)e->scm_x1);
        iris_log_end(e->log, log_irql);
    }
    return rc;
}

static int cb_unload_firmware(void *ctx) {
    IRIS_EXT *e = ctx;
    if (!e->cc_state.hardware_on || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return -5;
    IRIS_SCM_RET r = iris_scm(e, QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID, 0, 0, 0, FALSE);
    return (r.x0 == 0 && r.x1 == 0) ? 0 : -5;
}
static int cb_set_remote_state(void *ctx, bool resume) {
    IRIS_SCM_RET r = iris_scm((IRIS_EXT *)ctx, IRIS_SCM_SVC_BOOT, IRIS_SCM_BOOT_REMOTE_STATE, 2, resume ? 1ULL : 0ULL, 0, 0, 0, FALSE);
    return (r.x0 == 0 && r.x1 == 0) ? 0 : -5;
}

/* ---- Core Power & Cliffs Boot Presets ---- */
static int cb_prepare_boot(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!e->vpu_va || !e->fw_mmap_buf.iova) return -5;
    /* Iris33 two-pipe presets and the Cliffs firmware's MMIO mmap ABI (UkeVideoProbe.cpp). */
    wr32(e->vpu_va, 0xB0088U, rd32(e->vpu_va, 0xB0088U) & ~0x11U);
    wr32(e->vpu_va, 0x10830U, 0x33332222U);
    wr32(e->vpu_va, 0x10834U, 0x44444444U);
    wr32(e->vpu_va, 0x10838U, 0x00001022U);
    wr32(e->vpu_va, 0xA013CU, 0x99U);
    wr32(e->vpu_va, 0x13518U, 1U);
    wr32(e->vpu_va, 0x13508U, 3U);
    wr32(e->vpu_va, 0x13240U, 1U);
    wr32(e->vpu_va, 0xA0060U, e->fw_mmap_buf.iova);
    wr32(e->vpu_va, 0xA0024U, kCliffsDeviceRegions[0].iova);
    wr32(e->vpu_va, 0xA0028U, (uint32_t)(3U * 4096U));
    return 0;
}

static BOOLEAN iris_mmio_gate_off_sync(PVOID ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    __atomic_store_n(&e->irq_enabled, 0, __ATOMIC_RELEASE);
    if (e->vpu_va && __atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) {
        uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
        wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m | IRIS_INTR_BITS);
    }
    __atomic_store_n(&e->vpu_mmio_on, 0, __ATOMIC_RELEASE);
    return TRUE;
}
static void iris_mmio_gate_off(IRIS_EXT *e) {
    if (e->irq_obj) (void)KeSynchronizeExecution(e->irq_obj, iris_mmio_gate_off_sync, e);
    else            (void)iris_mmio_gate_off_sync(e);
    __atomic_store_n(&e->irq_pending, 0, __ATOMIC_RELEASE);
}

static int cb_power_on_ctrl(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!iris_set_rpmh(e, TRUE)) return -5;
    if (!sm7675_video_cc_configure(&e->cc_io, &e->cc_state, IRIS_MVS0_HZ) ||
        !sm7675_video_cc_controller_on(&e->cc_io, &e->cc_state)) {
        e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
        iris_log_status(e->log, "IRIS_POWER: ctrl_on failed=", e->videocc_fail);
        (void)iris_set_rpmh(e, FALSE);
        return -5;
    }
    __atomic_store_n(&e->vpu_mmio_on, 1, __ATOMIC_RELEASE);
    return 0;
}
static int cb_power_on_hw(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (sm7675_video_cc_hardware_on(&e->cc_io, &e->cc_state)) return 0;
    e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
    iris_log_status(e->log, "IRIS_POWER: hw_on failed=", e->videocc_fail);
    return -5;
}
static int cb_set_hwmode(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    return sm7675_video_cc_hardware_mode(&e->cc_io, &e->cc_state, true) ? 0 : -5;
}
static int cb_power_off_hw(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!sm7675_video_cc_hardware_off(&e->cc_io, &e->cc_state)) {
        e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
        return -5;
    }
    return 0;
}
static int cb_power_off_ctrl(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!e->cc_state.controller_on) {
        iris_mmio_gate_off(e);
        (void)iris_set_rpmh(e, FALSE);
        return 0;
    }
    if (__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) {
        /* Exact SM7675 OEM controller power-off sequence (UkeVideoProbe.cpp). */
        const uint32_t lpi = 0xB0054U, lpi_status = 0xB0058U;
        const uint32_t noc_clock = 0xE0020U, noc_reset = 0xE0018U, spare = 0xE0028U;
        wr32(e->vpu_va, lpi, 0U);
        for (unsigned i = 0; rd32(e->vpu_va, lpi_status) != 0U; ++i) {
            if (i == 10U) {
                iris_log_text(e->log, "IRIS_POWER: lpi_status timeout, forcing controller reset");
                break;
            }
            cb_delay_us(e, 200U);
        }
        wr32(e->vpu_va, 0xC0014U, 3U);
        wr32(e->vpu_va, 0xC0018U, 1U);
        wr32(e->vpu_va, 0xC0018U, 0U);
        wr32(e->vpu_va, 0xC0014U, 0U);
        if (!sm7675_video_cc_reset_controller(&e->cc_io)) {
            iris_log_text(e->log, "IRIS_POWER: controller reset failed, proceeding to gate clocks");
        }
        wr32(e->vpu_va, noc_clock, rd32(e->vpu_va, noc_clock) | 1U);
        wr32(e->vpu_va, noc_reset, rd32(e->vpu_va, noc_reset) | 1U);
        for (unsigned i = 0; (rd32(e->vpu_va, spare) & 1U) != 0U; ++i) {
            if (i == 50U) {
                iris_log_text(e->log, "IRIS_POWER: noc spare poll timeout, continuing reset");
                break;
            }
            sleep_ms(1U);
        }
        wr32(e->vpu_va, spare, rd32(e->vpu_va, spare) | 2U);
        if (!sm7675_video_cc_xo_reset(&e->cc_io, true)) {
            iris_log_text(e->log, "IRIS_POWER: xo_reset assert failed, continuing");
        }
        wr32(e->vpu_va, noc_reset, rd32(e->vpu_va, noc_reset) & ~1U);
        cb_delay_us(e, 100U);
        if (!sm7675_video_cc_xo_reset(&e->cc_io, false)) {
            iris_log_text(e->log, "IRIS_POWER: xo_reset deassert failed, continuing");
        }
        wr32(e->vpu_va, spare, rd32(e->vpu_va, spare) & ~2U);
        wr32(e->vpu_va, noc_clock, rd32(e->vpu_va, noc_clock) & ~1U);
    }
    /* Synchronize with DIRQL ISR/D3 power paths BEFORE gating clocks or GDSC. */
    iris_mmio_gate_off(e);
    int rc = 0;
    if (!sm7675_video_cc_controller_off(&e->cc_io, &e->cc_state)) {
        e->videocc_fail = e->cc_state.failed_step | (e->cc_state.failed_value << 8);
        rc = -5;
    }
    (void)iris_set_rpmh(e, FALSE);
    return rc;
}

static BOOLEAN iris_irq_unmask_sync(PVOID ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (!e->vpu_va || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return FALSE;
    __atomic_store_n(&e->irq_enabled, 1, __ATOMIC_RELEASE);
    uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
    wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m & ~IRIS_INTR_BITS);
    return TRUE;
}
static BOOLEAN iris_irq_mask_sync(PVOID ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    __atomic_store_n(&e->irq_enabled, 0, __ATOMIC_RELEASE);
    if (!e->vpu_va || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return TRUE;
    uint32_t m = rd32(e->vpu_va, IRIS_WRAPPER_INTR_MASK);
    wr32(e->vpu_va, IRIS_WRAPPER_INTR_MASK, m | IRIS_INTR_BITS);
    return TRUE;
}
static void iris_irq_unmask_hw(IRIS_EXT *e) {
    if (!e->vpu_va) return;
    if (e->irq_obj) (void)KeSynchronizeExecution(e->irq_obj, iris_irq_unmask_sync, e);
    else            (void)iris_irq_unmask_sync(e);
}
static void iris_irq_mask_hw(IRIS_EXT *e) {
    if (!e->vpu_va) return;
    if (e->irq_obj) (void)KeSynchronizeExecution(e->irq_obj, iris_irq_mask_sync, e);
    else            (void)iris_irq_mask_sync(e);
}
static void cb_enable_irq(void *ctx) { iris_irq_unmask_hw((IRIS_EXT *)ctx); }
static void cb_disable_irq(void *ctx) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    iris_irq_mask_hw(e);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeFlushQueuedDpcs();
    }
}

static bool cb_wait_init(void *ctx, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    if (e->init_signalled) {
        e->init_signalled = FALSE;
        KeClearEvent(&e->init_evt);
        return true;
    }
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
    e->recovery_due_ms = now_ms_host() + ms;
    e->recovery_armed = TRUE;
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
}
static void cb_schedule_suspend(void *ctx, unsigned ms) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    e->suspend_due_ms = now_ms_host() + ms;
    e->suspend_armed = TRUE;
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
}
static uint64_t cb_now_ms(void *ctx) { (void)ctx; return now_ms_host(); }
static void cb_log_fw(void *ctx, const char *text) {
    IRIS_EXT *e = (IRIS_EXT *)ctx;
    iris_log_firmware(e->log, text);
}

static const struct qcom_iris_core_ops g_CoreOps = {
    NULL,
    cb_power_on_ctrl, cb_power_on_hw, cb_set_hwmode, cb_power_off_hw, cb_power_off_ctrl,
    cb_load_firmware, cb_unload_firmware, cb_set_remote_state,
    cb_enable_irq, cb_disable_irq, cb_wait_init, cb_signal_init,
    cb_schedule_recovery, cb_schedule_suspend, cb_now_ms, cb_log_fw, cb_prepare_boot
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
    if (!e->vpu_va || !__atomic_load_n(&e->irq_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) return FALSE;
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
        iris_lock(e);
        if (!__atomic_exchange_n(&e->irq_pending, 0, __ATOMIC_ACQ_REL) ||
            e->power_d3 || !e->core.powered || !__atomic_load_n(&e->vpu_mmio_on, __ATOMIC_ACQUIRE)) {
            iris_unlock(e);
            continue;
        }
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
        if (reenable && e->core.powered && !e->power_d3) {
            iris_irq_unmask_hw(e);
        }
        iris_unlock(e);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static int iris_smmu_resume_restore(IRIS_EXT *e) {
    if (!e->smmu_cb_va || !e->smmu_gr_va) return -5;
    /* Clear any transient poison from prior D3/power loss before restoring context bank. */
    qcom_iris_mmu_reset_poison(&e->mmu);
    const uint32_t slots[2] = {e->smmu_grant.SmrIdx, e->smmu_extra_smr};

    for (unsigned i = 0; i < 2U; ++i) {
        uint32_t smr = rd32(e->smmu_gr_va, 0x800U + slots[i] * 4U);
        if ((smr & 0x80000000U) &&
            (smr != e->resume_smr[i] ||
             rd32(e->smmu_gr_va, 0xC00U + slots[i] * 4U) != e->resume_s2cr[i])) {
            return -5; /* A live route has another owner. */
        }
    }
    if ((rd32(e->smmu_cb_va, 0x00U) & 1U) != 0U &&
        (rd32(e->smmu_cb_va, 0x20U) != e->resume_ttbr0[0] ||
         rd32(e->smmu_cb_va, 0x24U) != e->resume_ttbr0[1])) {
        return -5;
    }
    if (!e->mmu.programmed || (rd32(e->smmu_cb_va, 0x00U) & 1U) == 0U) {
        /* A cold boot can recreate a stream match in a different slot. */
        uint32_t count = rd32(e->smmu_gr_va, 0x20U) & 0xffU;
        for (uint32_t slot = 0U; slot < count; ++slot) {
            if (slot == slots[0] || slot == slots[1]) continue;
            uint32_t smr = rd32(e->smmu_gr_va, 0x800U + slot * 4U);
            uint32_t sid_mask = ~(smr >> 16) & 0x7fffU;
            if ((smr & 0x80000000U) &&
                ((((smr ^ IRIS_SID_NS) & sid_mask) == 0U) ||
                 (((smr ^ IRIS_SID_NS_PXL) & sid_mask) == 0U))) {
                return -5;
            }
        }
        const ArmSmmu4KIo kit = { e, (size_t)APPS_SMMU_WINDOW_BYTES, cb_kit_rd32, cb_kit_rd64, cb_kit_wr32, cb_kit_wr64, cb_kit_barrier };
        e->mmu.programmed = false;
        int rc = qcom_iris_mmu_program(&e->mmu, &kit, e->smmu_cb_idx, e->smmu_asid, IRIS_SMMU_POLL_BUDGET);
        if (rc != 0) return rc;
    }
    if (rd32(e->smmu_cb_va, 0x04U) != 0x103U) {
        wr32(e->smmu_cb_va, 0x04U, 0x103U);
        if (rd32(e->smmu_cb_va, 0x04U) != 0x103U) return -5;
    }
    for (unsigned i = 0; i < 2U; ++i) {
        uint32_t smr_offset = 0x800U + slots[i] * 4U;
        uint32_t s2cr_offset = 0xC00U + slots[i] * 4U;
        if (rd32(e->smmu_gr_va, smr_offset) != e->resume_smr[i]) {
            wr32(e->smmu_gr_va, s2cr_offset, e->resume_s2cr[i]);
            if (rd32(e->smmu_gr_va, s2cr_offset) != e->resume_s2cr[i]) return -5;
            wr32(e->smmu_gr_va, smr_offset, e->resume_smr[i]);
            if (rd32(e->smmu_gr_va, smr_offset) != e->resume_smr[i]) return -5;
        }
    }
    /* Keep DMA gated until TLBSYNC actually completes. A failed D0 restore is
     * retried under core_mutex before any session is allowed to start. */
    int rc = qcom_iris_mmu_sync_restored(&e->mmu, e->smmu_cb_off);
    if (rc != 0) return rc;
    e->smmu_restore_pending = FALSE;
    return 0;
}

static void iris_enter_d3(IRIS_EXT *e, BOOLEAN runtime);
static void iris_fail_sessions(IRIS_EXT *e);
static VOID IrisArbDeferredInitWork(PDEVICE_OBJECT device, PVOID context);

static void iris_recover(IRIS_EXT *e) {
    e->initializing = TRUE;
    e->recovery_armed = FALSE;
    iris_fail_sessions(e);
    qcom_iris_core_recover(&e->core);
    /* A watchdog during re-init must not create a second recovery loop. */
    e->recovery_armed = FALSE;
    e->initializing = FALSE;
    iris_log_status(e->log, "IRIS_PM: recovered state=", (uint32_t)e->core.state);
}

static BOOLEAN iris_has_sessions(IRIS_EXT *e) {
    for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
        if (e->sessions[i] && !e->sessions[i]->failed_flag) return TRUE;
    }
    return FALSE;
}

/* Called under core_mutex. Retain the activation across each busy retry
 * and never report F1 with a live, unquiesced firmware. */
static BOOLEAN iris_pm_idle(IRIS_EXT *e) {
    if (e->active_io || !e->pm_ref || e->power_d3) return FALSE;
    if (e->hw_ready) {
        BOOLEAN retain = iris_has_sessions(e) && e->core.state == QcomIrisCoreInit;
        if (retain) {
            qcom_iris_core_autosuspend(&e->core);
            if (e->suspend_armed || e->core.usage) return FALSE;
            /* No successful collapse and no retry left. Resolve a stalled
             * firmware with the same fail-safe shutdown used for DFx. */
            retain = e->core.suspended;
        }
        if (!retain) {
            iris_fail_sessions(e);
            if (qcom_iris_core_deinit(&e->core)) {
                iris_log_text(e->log, "IRIS_PM: idle shutdown failed");
                return FALSE;
            }
        }
        if (!iris_set_rpmh(e, FALSE)) iris_log_text(e->log, "IRIS_PM: pending votes at idle");
    }
    e->pm_ref = FALSE;
    e->recovery_armed = FALSE;
    return TRUE;
}

static VOID IrisPmWorker(PVOID Ctx) {
    IRIS_EXT *e = Ctx;
    while (!__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE)) {
        IRIS_POWER_REQUEST request;
        if (iris_power_pop(&e->power, &request)) {
            NTSTATUS st = iris_power_issue(&e->power, &request);
            if (!NT_SUCCESS(st)) {
                iris_log_status(e->log, "IRIS_PM: D-IRP failed=", (uint32_t)st);
                if (request.kind == IrisDirectedDown) iris_enter_d3(e, FALSE);
            }
            iris_power_finish(&e->power, &request, st);
            continue;
        }
        iris_lock(e);
        if (__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE)) {
            iris_unlock(e);
            break;
        }
        /* Preserve timer ownership if an S-IRP fails before reaching D3. */
        if (iris_power_blocked(&e->power)) {
            iris_unlock(e);
            (void)KeWaitForSingleObject(&e->pm_evt, Executive, KernelMode, FALSE, NULL);
            continue;
        }
        uint64_t now = now_ms_host();
        if (!e->hw_ready && e->arb_retry_armed && now >= e->arb_retry_due_ms) {
            e->arb_retry_armed = FALSE;
            __atomic_store_n(&e->arb_pending, 1, __ATOMIC_RELEASE);
        }
        /* Consume interface arrivals and ARB retry deadlines only in S0.
         * Activation runs elsewhere because this thread must service its
         * PowerRequired callback. */
        if (!e->hw_ready && !e->arb_retry_armed &&
            !__atomic_load_n(&e->arb_work_queued, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&e->arb_pending, __ATOMIC_ACQUIRE) &&
            ExAcquireRundownProtection(&e->clients)) {
            (void)__atomic_exchange_n(&e->arb_pending, 0, __ATOMIC_ACQ_REL);
            __atomic_store_n(&e->arb_work_queued, 1, __ATOMIC_RELEASE);
            IoQueueWorkItem(e->arb_workitem, IrisArbDeferredInitWork, IRIS_WORK_QUEUE_DELAYED, e);
        }
        if (e->recovery_armed && now >= e->recovery_due_ms) {
            e->recovery_armed = FALSE;
            if (e->pm_ref && !e->active_io && !e->power_d3 &&
                e->core.state == QcomIrisCoreError) iris_recover(e);
            iris_unlock(e);
            continue;
        }
        if (e->suspend_armed && now >= e->suspend_due_ms) {
            e->suspend_armed = FALSE;
            BOOLEAN idle = iris_pm_idle(e);
            iris_unlock(e);
            if (idle) PoFxIdleComponent(e->power.handle, 0, 0);
            continue;
        }
        PLARGE_INTEGER timeout = NULL;
        LARGE_INTEGER to;
        uint64_t due = 0u;
        BOOLEAN have_due = FALSE;
        if (e->recovery_armed) {
            due = e->recovery_due_ms;
            have_due = TRUE;
        }
        if (e->suspend_armed && (!have_due || e->suspend_due_ms < due)) {
            due = e->suspend_due_ms;
            have_due = TRUE;
        }
        if (e->arb_retry_armed && (!have_due || e->arb_retry_due_ms < due)) {
            due = e->arb_retry_due_ms;
            have_due = TRUE;
        }
        if (have_due) {
            uint64_t wait_ms = (due > now) ? (due - now) : 1u;
            to.QuadPart = -(LONGLONG)wait_ms * 10000LL;
            timeout = &to;
        }
        iris_unlock(e);
        (void)KeWaitForSingleObject(&e->pm_evt, Executive, KernelMode, FALSE, timeout);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- Session Callbacks ---- */
static IRIS_USER_SESSION *us_from_sess(struct qcom_iris_session *s) {
    if (!s) return NULL;
    return (IRIS_USER_SESSION *)((uint8_t *)s - offsetof(IRIS_USER_SESSION, sess));
}
static void iris_session_addref(IRIS_USER_SESSION *us) {
    if (us) __atomic_fetch_add(&us->ref_count, 1, __ATOMIC_RELAXED);
}
static void iris_session_release_locked(IRIS_EXT *e, IRIS_USER_SESSION *us) {
    if (!us) return;
    if (__atomic_sub_fetch(&us->ref_count, 1, __ATOMIC_ACQ_REL) == 0) {
        for (uint32_t i = 0; i < MAX_INPUT_BUFS; i++) iris_dma_free(e, &us->in_bufs[i]);
        for (uint32_t i = 0; i < MAX_OUTPUT_BUFS; i++) iris_dma_free(e, &us->out_bufs[i]);
        ExFreePoolWithTag(us, IRIS_POOL_TAG);
    }
}
static int sess_send_cb(void *ctx, const void *msg, uint32_t sz) {
    IRIS_EXT *e = ctx;
    if (e->power_d3 || e->smmu_restore_pending) return -19;
    return qcom_iris_core_send(&e->core, msg, sz);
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
    IRIS_USER_SESSION *us = us_from_sess(s);
    if (!us) return false;
    if (s->responded) return true;
    iris_session_addref(us);
    iris_unlock(e);
    LARGE_INTEGER to; to.QuadPart = -(LONGLONG)ms * 10000LL;
    (void)KeWaitForSingleObject(&us->ev_resp, Executive, KernelMode, FALSE, &to);
    iris_lock(e);
    bool responded = s->responded;
    iris_session_release_locked(e, us);
    return responded;
}
static void sess_signal_cb(void *ctx, struct qcom_iris_session *s) {
    (void)ctx;
    IRIS_USER_SESSION *us = us_from_sess(s);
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
    (void)ctx;
    IRIS_USER_SESSION *us = us_from_sess(s);
    if (us) {
        if (f && f->index < MAX_INPUT_BUFS) us->in_buf_busy[f->index] = FALSE;
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}
/* Called with the Iris lock held. Imported GEM pages have no kernel VA.
 * Only CPU-backed decoder buffers need invalidation before reuse. */
_Static_assert(MAX_OUTPUT_BUFS <= 32U, "output retry mask width");

static void us_requeue_output(IRIS_USER_SESSION *us, uint32_t index) {
    if (us->closing || us->failed_flag || us->drc_pending || !us->out_started ||
        us->sess.state != QcomIrisStreaming || index >= us->out_buf_count) return;
    IRIS_DMA_BUF *buf = &us->out_bufs[index];
    uint32_t bit = 1U << index;
    us->out_buf_retry_mask &= ~bit;
    if (!buf->mapped || us->out_buf_in_hw[index] || us->out_buf_held_by_gpu[index]) return;
    if (!us->is_encoder && !buf->external_gpu) invalidate_to_poc(buf->va, buf->bytes);
    if (qcom_iris_session_queue_output(&us->sess, index, buf->iova, buf->bytes) == 0)
        us->out_buf_in_hw[index] = TRUE;
    else
        us->out_buf_retry_mask |= bit;
}

static void us_retry_pending_outputs(IRIS_USER_SESSION *us) {
    uint32_t mask = us->out_buf_retry_mask;
    for (uint32_t k = 0; mask && k < us->out_buf_count; ++k) {
        uint32_t bit = 1U << k;
        if (mask & bit) us_requeue_output(us, k);
        mask &= ~bit;
    }
}

static void sess_out_done_cb(void *ctx, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    (void)ctx;
    IRIS_USER_SESSION *us = us_from_sess(s);
    if (us && f) {
        if (f->index < MAX_OUTPUT_BUFS) us->out_buf_in_hw[f->index] = FALSE;
        if (f->hfi_flags & HFI_BUF_FW_FLAG_PSC_LAST) us->drc_last_seen = TRUE;
        if (f->hfi_flags & HFI_BUF_FW_FLAG_LAST)     us->drain_last_seen = TRUE;

        if (us->closing) {
            KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
            return;
        }

        if (f->data_size > 0U) {
            if (us_fifo_push(us, f)) {
                if (s->encoder) us->frames_encoded++;
                else us->frames_decoded++;
            } else {
                us_requeue_output(us, f->index);
            }
        } else if (!(f->hfi_flags & (HFI_BUF_FW_FLAG_PSC_LAST | HFI_BUF_FW_FLAG_LAST))) {
            /* Invisible alt-ref or skipped frame, not an EOS or DRC marker. */
            us->zero_out_seq++;
            us_requeue_output(us, f->index);
        }
        us_retry_pending_outputs(us);
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}
static void sess_sc_cb(void *ctx, struct qcom_iris_session *s, const struct qcom_iris_stream_info *info) {
    (void)ctx;
    IRIS_USER_SESSION *us = us_from_sess(s);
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
    (void)ctx;
    IRIS_USER_SESSION *us = us_from_sess(s);
    if (us) {
        us->failed_flag = TRUE;
        us->fail_hfi_err = err;
        KeSetEvent(&us->ev_resp, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    }
}

/* ---- Lazy Core Init ---- */
static int iris_ensure_core_ready(IRIS_EXT *e) {
    if (!e->hw_ready || e->power_d3 || iris_power_blocked(&e->power)) return -19;
    if (e->initializing) return -16;
    if (e->smmu_restore_pending) {
        e->init_rc = iris_smmu_resume_restore(e);
        if (e->init_rc != 0) return e->init_rc;
    }
    if (e->core.state == QcomIrisCoreError) {
        if (e->active_io > 1) return -16;
        iris_recover(e);
    }
    if (e->core.state == QcomIrisCoreInit) return 0;
    int rc = qcom_iris_core_get(&e->core);
    if (rc == 0) {
        e->initializing = TRUE;
        rc = qcom_iris_core_init(&e->core);
        e->initializing = FALSE;
        qcom_iris_core_put(&e->core);
    }
    e->init_rc = rc;
    {
        KIRQL log_irql;
        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
        klog_str(line, "IRIS_CORE_INIT: rc="); klog_hex32(line, (uint32_t)rc);
        klog_str(line, " state="); klog_u32(line, (uint32_t)e->core.state);
        klog_str(line, " fw="); klog_str(line, e->core.version);
        klog_str(line, " irqs="); klog_u32(line, e->irq_count);
        klog_str(line, " fw_rc="); klog_hex32(line, (uint32_t)e->fw_load_rc);
        klog_str(line, " vc="); klog_hex32(line, e->videocc_fail);
        iris_log_end(e->log, log_irql);
    }
    return rc;
}

static void iris_destroy_session(IRIS_EXT *e, uint32_t idx) {
    IRIS_USER_SESSION *us = e->sessions[idx];
    if (!us) return;
    us->closing = TRUE;
    e->sessions[idx] = NULL;
    KeSetEvent(&us->ev_resp, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&us->ev_frame, IO_NO_INCREMENT, FALSE);
    /* A forced D3 destroyed the firmware session. Close only host buffers. */
    if (us->firmware_lost) us->sess.state = QcomIrisDeinit;
    if (us->sess.state == QcomIrisStreaming || us->sess.state == QcomIrisInputStreaming)
        (void)qcom_iris_session_stop(&us->sess, true);
    if (us->sess.state == QcomIrisStreaming || us->sess.state == QcomIrisOutputStreaming)
        (void)qcom_iris_session_stop(&us->sess, false);
    (void)qcom_iris_session_close(&us->sess);
    qcom_iris_core_remove_session(&e->core, &us->sess);
    iris_session_release_locked(e, us);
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
        us->out_buf_retry_mask = 0U;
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

    IRIS_DMA_BUF tmp_out[MAX_OUTPUT_BUFS];
    memset(tmp_out, 0, sizeof(tmp_out));
    for (uint32_t i = 0; i < cnt; i++) {
        rc = iris_dma_alloc(e, osz, 4096U, &tmp_out[i]);
        if (rc != 0) {
            for (uint32_t j = 0; j < i; j++) iris_dma_free(e, &tmp_out[j]);
            return rc;
        }
    }

    rc = qcom_iris_decoder_start_output(&us->sess, us->sc_info.output_width, us->sc_info.output_height);
    if (rc != 0) {
        for (uint32_t j = 0; j < cnt; j++) iris_dma_free(e, &tmp_out[j]);
        return rc;
    }

    for (uint32_t i = 0; i < cnt; i++) {
        invalidate_to_poc(tmp_out[i].va, tmp_out[i].bytes);
        rc = qcom_iris_session_queue_output(&us->sess, i, tmp_out[i].iova, tmp_out[i].bytes);
        if (rc != 0) {
            (void)qcom_iris_session_stop(&us->sess, false);
            for (uint32_t j = 0; j < cnt; j++) iris_dma_free(e, &tmp_out[j]);
            return rc;
        }
    }

    for (uint32_t i = 0; i < cnt; i++) {
        us->out_bufs[i]      = tmp_out[i];
        us->out_buf_in_hw[i] = TRUE;
    }
    us->out_buf_count = cnt;
    us->out_buf_size  = osz;
    us->out_started   = TRUE;
    return 0;
}

static int iris_enc_start_streaming(IRIS_EXT *e, IRIS_USER_SESSION *us) {
    if (us->enc_started) return 0;
    uint32_t in_sz = 0, out_sz = 0;
    qcom_iris_encoder_buffer_sizes(&us->sess, &in_sz, &out_sz);
    if (in_sz < 4096U) in_sz = 4096U;
    if (out_sz < 4096U) out_sz = 4096U;

    uint32_t in_cnt = ENC_INPUT_BUFS;
    if (in_cnt > MAX_INPUT_BUFS) in_cnt = MAX_INPUT_BUFS;
    uint32_t out_cnt = 4U;
    if (out_cnt > MAX_OUTPUT_BUFS) out_cnt = MAX_OUTPUT_BUFS;

    /* Two-phase DMA allocation so partial failures never leak or half-populate session state. */
    IRIS_DMA_BUF tmp_in[MAX_INPUT_BUFS];
    IRIS_DMA_BUF tmp_out[MAX_OUTPUT_BUFS];
    memset(tmp_in, 0, sizeof(tmp_in));
    memset(tmp_out, 0, sizeof(tmp_out));

    int rc = 0;
    for (uint32_t i = 0; rc == 0 && i < in_cnt; i++) {
        rc = iris_dma_alloc(e, in_sz, 4096U, &tmp_in[i]);
    }
    for (uint32_t i = 0; rc == 0 && i < out_cnt; i++) {
        rc = iris_dma_alloc(e, out_sz, 4096U, &tmp_out[i]);
    }
    if (rc != 0) {
        for (uint32_t i = 0; i < in_cnt; i++) iris_dma_free(e, &tmp_in[i]);
        for (uint32_t i = 0; i < out_cnt; i++) iris_dma_free(e, &tmp_out[i]);
        return rc;
    }

    BOOLEAN in_started = FALSE, out_started = FALSE;
    rc = qcom_iris_encoder_start_input(&us->sess);
    if (rc == 0) in_started = TRUE;
    if (rc == 0) {
        rc = qcom_iris_encoder_start_output(&us->sess);
        if (rc == 0) out_started = TRUE;
    }
    for (uint32_t i = 0; rc == 0 && i < out_cnt; i++) {
        rc = qcom_iris_session_queue_output(&us->sess, i, tmp_out[i].iova, tmp_out[i].bytes);
    }
    if (rc != 0) {
        if (out_started) (void)qcom_iris_session_stop(&us->sess, false);
        if (in_started)  (void)qcom_iris_session_stop(&us->sess, true);
        for (uint32_t i = 0; i < in_cnt; i++) iris_dma_free(e, &tmp_in[i]);
        for (uint32_t i = 0; i < out_cnt; i++) iris_dma_free(e, &tmp_out[i]);
        return rc;
    }

    for (uint32_t i = 0; i < in_cnt; i++) {
        us->in_bufs[i]     = tmp_in[i];
        us->in_buf_busy[i] = FALSE;
    }
    for (uint32_t i = 0; i < out_cnt; i++) {
        us->out_bufs[i]      = tmp_out[i];
        us->out_buf_in_hw[i] = TRUE;
    }
    us->enc_nv12_size = in_sz;
    us->enc_bs_size   = out_sz;
    us->out_buf_count = out_cnt;
    us->out_buf_size  = out_sz;
    us->out_started   = TRUE;
    us->enc_started   = TRUE;
    return 0;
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
/* clients pins both the registration and the mapped resources. Never wait
 * for a PoFx activation under core_mutex: the D0 IRP needs that lock. D3
 * drains only admitted clients, never a client still waiting for D0. */
static BOOLEAN iris_client_acquire(IRIS_EXT *e) {
    iris_lock(e);
    BOOLEAN acquired = e->started && ExAcquireRundownProtection(&e->clients);
    iris_unlock(e);
    return acquired;
}

/* A handle can disappear while the stack is directed off. Retire its
 * mappings only after a successful TLB sync. A live firmware CLOSE needs
 * an admitted client, never the D0 power completion thread. */
static void iris_reap_sessions(IRIS_EXT *e, BOOLEAN host_only) {
    for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
        IRIS_USER_SESSION *us = e->sessions[i];
        if (us && !us->owner_ctx && (us->firmware_lost || !host_only)) iris_destroy_session(e, i);
    }
}

enum iris_io_kind { IrisClientIo, IrisDiagnostics, IrisDeferredInit };

static BOOLEAN iris_io_begin(IRIS_EXT *e, enum iris_io_kind kind) {
    if (iris_power_blocked(&e->power)) return FALSE;
    PoFxActivateComponent(e->power.handle, 0, PO_FX_FLAG_BLOCKING);
    iris_lock(e);
    BOOLEAN ready = !iris_power_blocked(&e->power) && !e->power_d3 && !e->quiescing && (kind == IrisDeferredInit || e->hw_ready);
    if (ready && e->smmu_restore_pending && kind != IrisDiagnostics) {
        e->init_rc = iris_smmu_resume_restore(e);
        ready = e->init_rc == 0;
    }
    if (ready) {
        if (!e->active_io++) KeClearEvent(&e->io_drained);
        if (!e->smmu_restore_pending) iris_reap_sessions(e, FALSE);
    }
    iris_unlock(e);
    if (!ready) PoFxIdleComponent(e->power.handle, 0, 0);
    return ready;
}

static void iris_io_end(IRIS_EXT *e) {
    iris_lock(e);
    /* Transfer one activation to the worker across the idle delay. This
     * covers interrupts and recovery even after the caller has returned. */
    BOOLEAN release = e->pm_ref;
    e->pm_ref = TRUE;
    if (!--e->active_io) {
        if (e->core.state == QcomIrisCoreError && !e->recovery_armed && e->open_handles)
            cb_schedule_recovery(e, QCOM_IRIS_RECOVERY_MS);
        cb_schedule_suspend(e, e->open_handles ? QCOM_IRIS_AUTOSUSPEND_MS : 0);
        KeSetEvent(&e->io_drained, IO_NO_INCREMENT, FALSE);
    }
    iris_unlock(e);
    if (release) PoFxIdleComponent(e->power.handle, 0, 0);
}

static NTSTATUS IrisCreateClose(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    PIRIS_FILE_OBJECT fo = sl->FileObject;
    BOOLEAN create = sl->MajorFunction == IRP_MJ_CREATE;
    NTSTATUS status = create ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
    if (iris_client_acquire(e)) {
        if (create) {
            if (fo && iris_io_begin(e, IrisClientIo)) {
                iris_lock(e);
                fo->FsContext = fo;
                ++e->open_handles;
                iris_unlock(e);
                iris_io_end(e);
                status = STATUS_SUCCESS;
            }
        } else if (sl->MajorFunction == IRP_MJ_CLEANUP && fo && fo->FsContext) {
            /* An empty handle can close in D3 without waking the device. */
            iris_lock(e);
            BOOLEAN owned = FALSE;
            for (unsigned i = 0; i < MAX_SESSIONS; ++i)
                if (e->sessions[i] && e->sessions[i]->owner_ctx == fo) owned = TRUE;
            iris_unlock(e);
            if (owned) {
                BOOLEAN active = iris_io_begin(e, IrisClientIo);
                iris_lock(e);
                for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
                    IRIS_USER_SESSION *us = e->sessions[i];
                    if (!us || us->owner_ctx != fo) continue;
                    if (active) iris_destroy_session(e, i);
                    else us->owner_ctx = NULL; /* reap after D0, never unmap in D3 */
                }
                iris_unlock(e);
                if (active) iris_io_end(e);
            }
        } else if (sl->MajorFunction == IRP_MJ_CLOSE && fo && fo->FsContext) {
            iris_lock(e);
            fo->FsContext = NULL;
            if (e->open_handles && !--e->open_handles && e->pm_ref && !e->active_io)
                cb_schedule_suspend(e, 0);
            iris_unlock(e);
        }
        ExReleaseRundownProtection(&e->clients);
    }
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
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

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !iris_client_acquire(e)) {
        st = STATUS_DEVICE_NOT_READY;
        goto complete;
    }
    if (!iris_io_begin(e, code == IOCTL_IRIS_GET_INFO ? IrisDiagnostics : IrisClientIo)) {
        ExReleaseRundownProtection(&e->clients);
        st = STATUS_DEVICE_NOT_READY;
        goto complete;
    }

    switch (code) {
    case IOCTL_IRIS_GET_INFO: {
        if (!buf || out_len < sizeof(WIN_IRIS_INFO)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        iris_lock(e);
        e->init_rc = iris_ensure_core_ready(e);
        WIN_IRIS_INFO *r = (WIN_IRIS_INFO *)buf;
        memset(r, 0, sizeof(*r));
        r->abi_version       = WIN_IRIS_ABI_VERSION;
        r->core_state        = (uint32_t)e->core.state;
        r->codec_mask        = WIN_IRIS_CODEC_MASK_ALL & ~(1U << WIN_IRIS_CODEC_AV1);
        r->smmu_bank         = e->smmu_cb_idx;
        r->smmu_asid         = e->smmu_asid;
        r->output_bits       = e->mmu.arena.config.output_bits;
        r->irq_count         = e->irq_count;
        r->irq_thread_passes = e->irq_passes;
        r->last_error        = e->core.last_error;
        r->fw_load_rc        = e->fw_load_rc;
        r->videocc_fail      = e->videocc_fail;
        r->scm_x0            = (int32_t)e->scm_x0;
        r->scm_x1            = (uint32_t)e->scm_x1;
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

        if (req.codec > WIN_IRIS_CODEC_VP9) {
            resp->status = -95; /* SM7675 vpu30_2v does not support HW AV1 decode */
            info = sizeof(WIN_IRIS_OPEN_RESP);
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
                us->ref_count = 1;
                us->in_use = TRUE;
                us->owner_ctx = sl->FileObject ? ((PIRIS_FILE_OBJECT)sl->FileObject)->FsContext : NULL;
                KeInitializeEvent(&us->ev_resp, SynchronizationEvent, FALSE);
                KeInitializeEvent(&us->ev_frame, SynchronizationEvent, FALSE);
                KeInitializeSpinLock(&us->fifo_lock);
                iris_out_fifo_init(&us->out_fifo);

                uint32_t sid = qcom_iris_core_session_id(&e->core);
                qcom_iris_session_init(&us->sess, &e->sess_ops, &e->core.header_id, &e->core.packet_id,
                                       sid, false, (enum qcom_iris_codec)req.codec, IRIS_NUM_VPP_PIPE);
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
                    resp->session_handle = slot + 1U;
                    resp->output_width   = us->sess.dst_stride;
                    resp->output_height  = us->sess.dst_height;
                    if (e->open_log_count < 16U) {
                        ++e->open_log_count;
                        KIRQL log_irql;
                        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
                        klog_str(line, "IRIS_OPEN: slot="); klog_u32(line, slot + 1U);
                        klog_str(line, " codec="); klog_u32(line, req.codec);
                        klog_str(line, " "); klog_u32(line, req.coded_width);
                        klog_str(line, "x"); klog_u32(line, req.coded_height);
                        klog_str(line, " dec_order="); klog_u32(line, us->decode_order ? 1U : 0U);
                        klog_str(line, " zc="); klog_u32(line, us->external_out_bufs ? 1U : 0U);
                        iris_log_end(e->log, log_irql);
                    }
                }
            }
        }
        resp->status = rc;
        iris_unlock(e);
        info = sizeof(WIN_IRIS_OPEN_RESP);
        break;
    }
    case IOCTL_IRIS_DECODE_FRAME: {
        if (!buf || in_len < sizeof(WIN_IRIS_DECODE_REQ) || out_len < sizeof(WIN_IRIS_DECODE_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_DECODE_REQ req = *(const WIN_IRIS_DECODE_REQ *)buf;
        if (in_len < sizeof(req) || req.in_bytes > in_len - sizeof(req)) { st = STATUS_INVALID_PARAMETER; break; }
        ULONG max_pix = out_len - (ULONG)sizeof(WIN_IRIS_DECODE_RESP);
        WIN_IRIS_DECODE_RESP *resp = (WIN_IRIS_DECODE_RESP *)buf;

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS ||
            !e->sessions[req.session_handle - 1U] || e->sessions[req.session_handle - 1U]->closing ||
            e->sessions[req.session_handle - 1U]->external_out_bufs || e->sessions[req.session_handle - 1U]->is_encoder) {
            memset(resp, 0, sizeof(*resp));
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(WIN_IRIS_DECODE_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        iris_session_addref(us);
        int rc = 0;
        BOOLEAN queued_in = FALSE;
        uint32_t queued_idx = 0U;

        /* Apply pending mid-stream DRC if FIFO is already drained and PSC_LAST arrived */
        if (us->drc_pending && us_fifo_count(us) == 0U &&
            (us->drc_last_seen || (us->sess.sub_state & QcomIrisSubDrcLast))) {
            rc = iris_apply_output_reconfig(e, us);
        }

        /* Queue input bitstream directly from SystemBuffer into a free slot (ZERO ExAllocatePool2!) */
        if (rc == 0 && req.in_bytes > 0U && !us->failed_flag && !us->closing) {
            uint32_t in_idx = MAX_INPUT_BUFS;
            uint64_t slot_deadline = now_ms_host() + 1500ULL;
            while (!us->failed_flag && !us->closing) {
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
            if (us->closing) rc = -19;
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
        /* Inspect VP9 invisible-frame header BEFORE memset(resp) overwrites shared SystemBuffer! */
        BOOLEAN vp9_invis = (us->out_started && !us->drc_pending && !us->draining &&
                             us->sess.codec == QcomIrisCodecVp9 && queued_in && req.in_bytes > 0U &&
                             iris_vp9_is_invisible_frame((const uint8_t *)buf + sizeof(WIN_IRIS_DECODE_REQ), req.in_bytes));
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

        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag && !us->closing) {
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
        if (us->closing && rc == 0) rc = -19;

        struct qcom_iris_frame out_f;
        KIRQL peek_irql = KeAcquireSpinLockRaiseToDpc(&us->fifo_lock);
        BOOLEAN has_peek = (!us->failed_flag && !us->closing && rc == 0) ? (BOOLEAN)iris_out_fifo_peek(&us->out_fifo, &out_f) : FALSE;
        KeReleaseSpinLock(&us->fifo_lock, peek_irql);

        uint32_t out_byte_stride = iris_info_byte_stride(&us->sc_info, &us->sess);
        uint32_t out_scanlines   = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
        uint32_t min_yuv_bytes   = out_byte_stride * out_scanlines * 3U / 2U;
        BOOLEAN  buf_too_small   = (has_peek && min_yuv_bytes > 0U && max_pix < min_yuv_bytes);
        BOOLEAN  have_out        = (has_peek && !buf_too_small) ? us_fifo_pop(us, &out_f) : FALSE;

        memset(resp, 0, sizeof(*resp));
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
                if (got > us->out_bufs[idx].bytes) got = us->out_bufs[idx].bytes;
                if (got > max_pix) got = max_pix;
                invalidate_to_poc(us->out_bufs[idx].va, (got + 4095U) & ~4095U);
                if (got > 0U) {
                    memcpy((uint8_t *)buf + sizeof(WIN_IRIS_DECODE_RESP), us->out_bufs[idx].va, got);
                }
                us_requeue_output(us, idx);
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
        iris_session_release_locked(e, us);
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
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS ||
            !e->sessions[req.session_handle - 1U] || e->sessions[req.session_handle - 1U]->closing) {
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

        /* STOP and START can drop the Iris lock via sess_wait_cb. The
         * IOCTL owns a reference until all post-wait accesses are done. */
        iris_session_addref(us);
        int rc = 0;
        /* Stop & unpin any previous output ring (mid-stream DRC) */
        if (us->out_started) {
            rc = qcom_iris_session_stop(&us->sess, false);
            if (us->closing || us->failed_flag) rc = -19;
        }
        if (us->out_started && rc == 0) {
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
                if (us->closing || us->failed_flag) rc = -19;
            }
            for (uint32_t i = 0; rc == 0 && i < req.buf_count; i++) {
                rc = qcom_iris_session_queue_output(&us->sess, i, us->out_bufs[i].iova, us->out_bufs[i].bytes);
                if (rc == 0) {
                    us->out_buf_in_hw[i]       = TRUE;
                    us->out_buf_held_by_gpu[i] = FALSE;
                }
            }
            if (rc != 0 && !us->closing && us->sess.state == QcomIrisStreaming) {
                /* Never unpin buffers that may still be in a firmware queue.
                 * A failed STOP retains the ring until session teardown. */
                int stop_rc = qcom_iris_session_stop(&us->sess, false);
                if (stop_rc != 0) {
                    us->failed_flag = TRUE;
                    rc = stop_rc;
                }
            }
            if (rc != 0 && !us->closing && !us->failed_flag) {
                for (uint32_t i = 0; i < req.buf_count; i++) {
                    iris_dma_free(e, &us->out_bufs[i]);
                    us->out_buf_in_hw[i]       = FALSE;
                    us->out_buf_held_by_gpu[i] = FALSE;
                }
                us->out_buf_retry_mask = 0U;
                us->out_buf_count = 0U;
                us->out_buf_size  = 0U;
                us->out_started   = FALSE;
            } else if (rc == 0) {
                us->out_buf_retry_mask = 0U;
                us->out_buf_count = req.buf_count;
                us->out_buf_size  = osz;
                us->out_started   = TRUE;
                resp->attached_count = req.buf_count;
                resp->output_stride  = iris_info_byte_stride(&us->sc_info, &us->sess);
                resp->output_height  = us->sc_info.output_height ? us->sc_info.output_height : us->sess.dst_height;
            }
        }
        if (rc != 0 || e->attach_log_count < 8U) {
            if (!rc) ++e->attach_log_count;
            KIRQL log_irql;
            WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
            klog_str(line, "IRIS_ZC_ATTACH: slot="); klog_u32(line, req.session_handle);
            klog_str(line, " n="); klog_u32(line, req.buf_count);
            klog_str(line, " sz="); klog_u32(line, us->out_buf_size);
            klog_str(line, " rc="); klog_hex32(line, (uint32_t)rc);
            iris_log_end(e->log, log_irql);
        }
        resp->status = rc;
        iris_session_release_locked(e, us);
        iris_unlock(e);
        info = sizeof(WIN_IRIS_ATTACH_BUFS_RESP);
        break;
    }
    case IOCTL_IRIS_DECODE_ZC: {
        if (!buf || in_len < sizeof(WIN_IRIS_DECODE_ZC_REQ) || out_len < sizeof(WIN_IRIS_DECODE_ZC_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        WIN_IRIS_DECODE_ZC_REQ req = *(const WIN_IRIS_DECODE_ZC_REQ *)buf;
        if (req.in_bytes > in_len - sizeof(req)) { st = STATUS_INVALID_PARAMETER; break; }
        WIN_IRIS_DECODE_ZC_RESP *resp = (WIN_IRIS_DECODE_ZC_RESP *)buf;

        iris_lock(e);
        if (req.session_handle == 0U || req.session_handle > MAX_SESSIONS ||
            !e->sessions[req.session_handle - 1U] || e->sessions[req.session_handle - 1U]->closing) {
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

        iris_session_addref(us);
        /* 1. Re-queue any GPU-finished output buffers piggybacked in release_buf_mask */
        if (req.release_buf_mask != 0U) {
            for (uint32_t k = 0; k < us->out_buf_count && k < IRIS_ZC_MAX_BUFS; k++) {
                if ((req.release_buf_mask & (1U << k)) != 0U && us->out_buf_held_by_gpu[k]) {
                    us->out_buf_held_by_gpu[k] = FALSE;
                    us_requeue_output(us, k);
                }
            }
        }
        us_retry_pending_outputs(us);

        int rc = 0;
        BOOLEAN queued_in = FALSE;
        uint32_t queued_idx = 0U;

        /* 2. Queue compressed bitstream directly from SystemBuffer into input DMA slot */
        if (req.in_bytes > 0U && !us->failed_flag && !us->closing) {
            uint32_t in_idx = MAX_INPUT_BUFS;
            uint64_t slot_deadline = now_ms_host() + 1500ULL;
            while (!us->failed_flag && !us->closing) {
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
            if (us->closing) rc = -19;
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

        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag && !us->closing) {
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

        if (us->closing && rc == 0) rc = -19;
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
        iris_session_release_locked(e, us);
        iris_unlock(e);
        info = sizeof(WIN_IRIS_DECODE_ZC_RESP);
        break;
    }
    case IOCTL_IRIS_FLUSH_DRAIN: {
        if (!buf || in_len < sizeof(WIN_IRIS_CLOSE_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        WIN_IRIS_CLOSE_REQ req = *(const WIN_IRIS_CLOSE_REQ *)buf;
        iris_lock(e);
        if (req.session_handle >= 1U && req.session_handle <= MAX_SESSIONS &&
            e->sessions[req.session_handle - 1U] && !e->sessions[req.session_handle - 1U]->closing) {
            IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
            iris_session_addref(us);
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
                    us_requeue_output(us, dropped.index);
                }
                if (us->sess.sub_state & (QcomIrisSubDrainLast | QcomIrisSubDrcLast)) {
                    if (us->is_encoder) (void)qcom_iris_encoder_resume(&us->sess);
                    else                (void)qcom_iris_decoder_resume(&us->sess);
                }
                us_retry_pending_outputs(us);
            }
            iris_session_release_locked(e, us);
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
                us->ref_count = 1;
                us->in_use = TRUE;
                us->is_encoder = TRUE;
                us->owner_ctx = sl->FileObject ? ((PIRIS_FILE_OBJECT)sl->FileObject)->FsContext : NULL;
                KeInitializeEvent(&us->ev_resp, SynchronizationEvent, FALSE);
                KeInitializeEvent(&us->ev_frame, SynchronizationEvent, FALSE);
                KeInitializeSpinLock(&us->fifo_lock);
                iris_out_fifo_init(&us->out_fifo);

                uint32_t sid = qcom_iris_core_session_id(&e->core);
                qcom_iris_session_init(&us->sess, &e->sess_ops, &e->core.header_id, &e->core.packet_id,
                                       sid, true, (enum qcom_iris_codec)req.codec, IRIS_NUM_VPP_PIPE);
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
            !e->sessions[req.session_handle - 1U] || e->sessions[req.session_handle - 1U]->closing ||
            !e->sessions[req.session_handle - 1U]->is_encoder) {
            resp->status = -22;
            iris_unlock(e);
            info = sizeof(IRIS_ENC_CONFIG_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        iris_session_addref(us);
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
        iris_session_release_locked(e, us);
        iris_unlock(e);
        info = sizeof(IRIS_ENC_CONFIG_RESP);
        break;
    }
    case IOCTL_IRIS_ENC_SUBMIT_FRAME: {
        if (!buf || in_len < sizeof(IRIS_ENC_SUBMIT_REQ) || out_len < sizeof(IRIS_ENC_SUBMIT_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        IRIS_ENC_SUBMIT_REQ req = *(const IRIS_ENC_SUBMIT_REQ *)buf;
        if (in_len < sizeof(req) || req.in_bytes > in_len - sizeof(req)) { st = STATUS_INVALID_PARAMETER; break; }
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
            !e->sessions[req.session_handle - 1U] || e->sessions[req.session_handle - 1U]->closing ||
            !e->sessions[req.session_handle - 1U]->is_encoder) {
            resp->status = -22;
            iris_unlock(e);
            if (in_copy) ExFreePoolWithTag(in_copy, IRIS_POOL_TAG);
            info = sizeof(IRIS_ENC_SUBMIT_RESP);
            break;
        }
        IRIS_USER_SESSION *us = e->sessions[req.session_handle - 1U];
        iris_session_addref(us);
        int rc = 0;
        if (!us->enc_started) {
            rc = iris_enc_start_streaming(e, us);
        }
        if (rc == 0 && req.in_bytes > 0U && !us->failed_flag && !us->closing) {
            uint32_t in_idx = ENC_INPUT_BUFS;
            uint64_t slot_deadline = now_ms_host() + 1500ULL;
            while (!us->failed_flag && !us->closing) {
                for (uint32_t k = 0; k < ENC_INPUT_BUFS; k++) {
                    if (!us->in_buf_busy[k] && us->in_bufs[k].va) { in_idx = k; break; }
                }
                if (in_idx < ENC_INPUT_BUFS) break;
                uint64_t now = now_ms_host();
                if (now >= slot_deadline) { rc = -11; break; }
                uint64_t rem = slot_deadline - now;
                iris_unlock(e);
                LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
                (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
                iris_lock(e);
            }
            if (us->closing) rc = -19;
            if (rc == 0 && in_idx < ENC_INPUT_BUFS && !us->failed_flag) {
                rc = iris_pack_yuv_to_dma((uint8_t *)us->in_bufs[in_idx].va, us->in_bufs[in_idx].bytes,
                                          us->sess.enc_stride, us->sess.enc_scanline,
                                          in_copy, req.in_bytes,
                                          us->sess.enc_raw_width, us->sess.enc_raw_height,
                                          req.in_stride, req.in_scanline,
                                          us->sess.enc_is_p010 ? TRUE : FALSE);
                if (rc == 0) {
                    clean_to_poc(us->in_bufs[in_idx].va, us->enc_nv12_size);
                    if (req.flags & IRIS_ENC_FLAG_FORCE_KEYFRAME) {
                        (void)qcom_iris_encoder_request_sync_frame(&us->sess);
                    }
                    us->in_buf_busy[in_idx] = TRUE;
                    rc = qcom_iris_session_queue_input(&us->sess, in_idx, us->in_bufs[in_idx].iova, us->in_bufs[in_idx].bytes,
                                                       0U, us->enc_nv12_size, req.timestamp_us, 0U);
                    if (rc != 0) us->in_buf_busy[in_idx] = FALSE;
                }
            }
        }
        if (rc == 0 && (req.flags & IRIS_ENC_FLAG_DRAIN) && !us->closing) {
            us->draining = TRUE;
            us->drain_last_seen = FALSE;
            (void)qcom_iris_encoder_drain(&us->sess);
        }

        /* Purely interrupt-driven wait for encoded Annex-B output frame (ZERO polling) */
        uint64_t deadline = now_ms_host() + 1500ULL;
        while (rc == 0 && us_fifo_count(us) == 0U && !us->failed_flag && !us->closing) {
            if (us->draining && (us->drain_last_seen || (us->sess.sub_state & QcomIrisSubDrainLast))) break;
            uint64_t now = now_ms_host();
            if (now >= deadline) break;
            uint64_t rem = deadline - now;
            iris_unlock(e);
            LARGE_INTEGER to; to.QuadPart = -(LONGLONG)rem * 10000LL;
            (void)KeWaitForSingleObject(&us->ev_frame, Executive, KernelMode, FALSE, &to);
            iris_lock(e);
        }
        if (us->closing && rc == 0) rc = -19;

        struct qcom_iris_frame enc_out;
        BOOLEAN have_enc = (!us->failed_flag && !us->closing && rc == 0) ? us_fifo_pop(us, &enc_out) : FALSE;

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
                us_requeue_output(us, idx);
                us_retry_pending_outputs(us);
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
        iris_session_release_locked(e, us);
        iris_unlock(e);
        if (in_copy) ExFreePoolWithTag(in_copy, IRIS_POOL_TAG);
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    iris_io_end(e);
    ExReleaseRundownProtection(&e->clients);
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

static void iris_release_hw(IRIS_EXT *e) {
    if (!e->power_d3 && e->core.ops && e->core.state != QcomIrisCoreDeinit) {
        int rc = qcom_iris_core_deinit(&e->core);
        if (rc) iris_log_status(e->log, "IRIS_STOP: shutdown failed=", (uint32_t)rc);
    }
    if (e->irq_obj) {
        iris_mmio_gate_off(e);
        IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_FULLY_SPECIFIED, { e->irq_obj } };
        IoDisconnectInterruptEx(&d);
        e->irq_obj = NULL;
        KeFlushQueuedDpcs();
    }
    /* Detach the entire domain before releasing its buffers. If D0 failed
     * or the device vanished, never touch the unvalidated context bank.
     * The arbiter owns both SID routes and can revoke the grant directly. */
    if (e->mmu.programmed && !e->smmu_restore_pending) {
        int rc = qcom_iris_mmu_disable(&e->mmu);
        if (rc) iris_log_status(e->log, "IRIS_STOP: disable CB failed=", (uint32_t)rc);
    }
    if (e->smmu_acquired) {
        NTSTATUS st = e->arb.If.SmmuRelease(e->arb.If.InterfaceHeader.Context, e->arb.ClientHandle,
                                             e->smmu_grant.Handle, TRUE, 0);
        if (NT_SUCCESS(st)) e->smmu_acquired = FALSE;
        else iris_log_status(e->log, "IRIS_STOP: grant release failed=", (uint32_t)st);
    }
    for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
        if (e->sessions[i]) {
            e->sessions[i]->firmware_lost = TRUE;
            iris_destroy_session(e, i);
        }
    }
    if (e->dmabuf_cb) {
        ObDereferenceObject(e->dmabuf_cb);
        e->dmabuf_cb = NULL;
    }
    iris_dma_free(e, &e->fw_mmap_buf);
    iris_dma_free(e, &e->uc_buf);
    qcom_iris_mmu_free(&e->mmu);
    (void)iris_set_rpmh(e, FALSE);
    UkeArbBridgeDisconnect(&e->arb, TRUE);
    /* Never recycle tables still reachable through a failed revocation. */
    for (uint32_t i = 0; !e->smmu_acquired && i < e->tbl_count; i++) {
        if (e->tbl_pages[i].va) MmFreeContiguousMemorySpecifyCache((PVOID)e->tbl_pages[i].va, 4096U, MmCached);
    }
    e->tbl_count = 0;
    e->smmu_acquired = FALSE;
    if (e->vpu_va)     { MmUnmapIoSpace((PVOID)e->vpu_va, QCOM_IRIS_SIZE); e->vpu_va = NULL; }
    if (e->gcc_va)     { MmUnmapIoSpace((PVOID)e->gcc_va, SZ_GCC_VIDEO_PAGE); e->gcc_va = NULL; }
    if (e->videocc_va) { MmUnmapIoSpace((PVOID)e->videocc_va, SM7675_VIDEO_CC_SIZE); e->videocc_va = NULL; }
    if (e->smmu_cb_va) { MmUnmapIoSpace((PVOID)e->smmu_cb_va, APPS_SMMU_CB_BYTES); e->smmu_cb_va = NULL; }
    if (e->smmu_gr_va) { MmUnmapIoSpace((PVOID)e->smmu_gr_va, APPS_SMMU_GR_BYTES); e->smmu_gr_va = NULL; }
    memset(&e->core, 0, sizeof e->core);
    memset(&e->cc_state, 0, sizeof e->cc_state);
    memset(&e->mmu, 0, sizeof e->mmu);
    e->hw_ready = FALSE;
}

static void iris_join_thread(HANDLE *thread, PKEVENT wake) {
    if (!*thread) return;
    KeSetEvent(wake, IO_NO_INCREMENT, FALSE);
    (void)ZwWaitForSingleObject(*thread, FALSE, NULL);
    ZwClose(*thread);
    *thread = NULL;
}

static void iris_cleanup_hw(IRIS_EXT *e, BOOLEAN surprise) {
    /* Drain activation callers and all D-IRP completions while both threads
     * can still service them. No callback may wait for core_mutex here. */
    iris_lock(e);
    e->started = FALSE;
    /* On a normal stop, obtain D0 before tearing down suspended firmware
     * or releasing DMA mappings. Do not wake a directed-off device. */
    BOOLEAN activate = !surprise && e->power.handle && e->hw_ready && !iris_power_blocked(&e->power);
    iris_unlock(e);
    if (activate) PoFxActivateComponent(e->power.handle, 0, PO_FX_FLAG_BLOCKING);
    __atomic_fetch_or(&e->power.blocked, IrisStopping, __ATOMIC_ACQ_REL);
    if (e->arb_pnp_notif) {
        (void)IoUnregisterPlugPlayNotificationEx(e->arb_pnp_notif);
        e->arb_pnp_notif = NULL;
    }
    if (e->power.handle) {
        ExWaitForRundownProtectionRelease(&e->clients);
        ExWaitForRundownProtectionRelease(&e->power.requests);
        __atomic_store_n(&e->power_online, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&e->stop_req, 1, __ATOMIC_RELEASE);
    iris_join_thread(&e->pm_thread, &e->pm_evt);
    iris_join_thread(&e->irq_thread, &e->irq_evt);
    if (e->power_workitem) {
        IoFreeWorkItem(e->power_workitem);
        e->power_workitem = NULL;
    }
    if (e->arb_workitem) {
        IoFreeWorkItem(e->arb_workitem);
        e->arb_workitem = NULL;
    }
    if (surprise) {
        /* The bus may already have removed the register aperture. */
        __atomic_store_n(&e->irq_enabled, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&e->vpu_mmio_on, 0, __ATOMIC_RELEASE);
        e->power_d3 = TRUE;
        e->smmu_restore_pending = TRUE;
    }
    iris_release_hw(e);
    if (e->power.handle) {
        if (e->pm_ref) PoFxIdleComponent(e->power.handle, 0, 0);
        if (activate) PoFxIdleComponent(e->power.handle, 0, 0);
        e->pm_ref = FALSE;
        PoFxUnregisterDevice(e->power.handle);
        e->power.handle = NULL;
    }
}

static NTSTATUS IrisCompleteHwInit(IRIS_EXT *e) {
    NTSTATUS fail_st = STATUS_UNSUCCESSFUL;

    if (!e->arb.If.SmmuBindExtraSid || !e->arb.If.SmmuRelease) return STATUS_NOT_SUPPORTED;

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)QCOM_IRIS_BASE;        e->vpu_va     = (volatile uint8_t *)MmMapIoSpace(pa, QCOM_IRIS_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)PA_GCC_VIDEO_PAGE;     e->gcc_va     = (volatile uint8_t *)MmMapIoSpace(pa, SZ_GCC_VIDEO_PAGE, MmNonCached);
    pa.QuadPart = (LONGLONG)SM7675_VIDEO_CC_BASE;  e->videocc_va = (volatile uint8_t *)MmMapIoSpace(pa, SM7675_VIDEO_CC_SIZE, MmNonCached);
    pa.QuadPart = (LONGLONG)PA_APPS_SMMU;          e->smmu_gr_va = (volatile uint8_t *)MmMapIoSpace(pa, APPS_SMMU_GR_BYTES, MmNonCached);

    if (!e->vpu_va || !e->gcc_va || !e->videocc_va || !e->smmu_gr_va) {
        iris_log_text(e->log, "IRIS_START: MMIO map failed");
        fail_st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    e->vpu_io.context = e; e->vpu_io.read = cb_vpu_rd; e->vpu_io.write = cb_vpu_wr; e->vpu_io.delay_us = cb_delay_us;
    e->cc_io.context  = e; e->cc_io.read  = cb_cc_rd;  e->cc_io.write  = cb_cc_wr;  e->cc_io.delay_us  = cb_delay_us;

    /* Acquire an isolated Apps SMMU 4K Stage-1 Context Bank + SIDs 0x1940 & 0x1947 from uke-soc-arb.sys */
    UKE_ARB_SMMU_REQ smmu_req;
    memset(&smmu_req, 0, sizeof(smmu_req));
    smmu_req.Sid                = IRIS_SID_NS;
    smmu_req.SidMask            = 0U;
    smmu_req.TransMode          = UKE_SMMU_MODE_STAGE1_LPAE;
    smmu_req.IovaBase           = QCOM_IRIS_IOVA_BASE;
    smmu_req.IovaSize           = (uint64_t)(QCOM_IRIS_IOVA_END - QCOM_IRIS_IOVA_BASE);
    smmu_req.CbarAttr           = 0x0001F300U; /* Stage 1 translate, Stage 2 bypass */
    smmu_req.MairAttr           = 0x0000FF44U;
    smmu_req.TlbDomain          = 3U;
    smmu_req.AllowShare         = 0U;
    smmu_req.PreferCbHint       = 0xFFU;
    smmu_req.AllowReuseExisting = 0U;

    int rc = 0;
    NTSTATUS sst = e->arb.If.SmmuAcquire(e->arb.If.InterfaceHeader.Context, e->arb.ClientHandle,
                                         &smmu_req, &e->smmu_grant);
    if (!NT_SUCCESS(sst)) rc = -16;
    if (rc == 0) {
        e->smmu_acquired = TRUE;
        sst = e->arb.If.SmmuBindExtraSid(e->arb.If.InterfaceHeader.Context, e->arb.ClientHandle,
                                         e->smmu_grant.Handle, IRIS_SID_NS_PXL, 0U, &e->smmu_extra_smr);
        if (!NT_SUCCESS(sst)) rc = -17;
    }
    if (rc == 0) {
        pa.QuadPart = (LONGLONG)e->smmu_grant.CbPhysBase;
        e->smmu_cb_va = (volatile uint8_t *)MmMapIoSpace(pa, APPS_SMMU_CB_BYTES, MmNonCached);
        if (!e->smmu_cb_va) rc = -12;
    }
    if (rc == 0) {
        static const uint8_t oas[6] = { 32, 36, 40, 42, 44, 48 };
        uint32_t id1 = rd32(e->smmu_gr_va, 0x24U);
        uint32_t id2 = rd32(e->smmu_gr_va, 0x28U);
        uint32_t stride = (id1 >> 31) ? 0x10000U : 0x1000U;
        uint32_t pages  = 1U << (((id1 >> 28) & 7U) + 1U);
        e->smmu_cb_idx  = e->smmu_grant.CbIdx;
        e->smmu_cb_off  = (pages + e->smmu_cb_idx) * stride;
        e->smmu_asid    = 0x80U + (e->smmu_cb_idx & 0x3FU);

        unsigned code = (id2 >> 4) & 0xFU;
        unsigned out_bits = (code < 6U) ? oas[code] : 0U;
        if (out_bits == 0U || stride != APPS_SMMU_CB_BYTES) rc = -95;
        else {
            e->phys_limit = 1ULL << out_bits;
            e->tbl_prov.cookie = e;
            e->tbl_prov.allocate = tbl_alloc;
            e->tbl_prov.find = tbl_find;
            e->tbl_prov.overlaps = tbl_overlaps;
            const struct qcom_iris_mmu_memory mem = { e, cb_host_alloc, cb_host_free };
            const ArmSmmu4KLiveVisibility vis = { e, tbl_publish };
            rc = qcom_iris_mmu_prepare(&e->mmu, &mem, &e->tbl_prov, &vis, out_bits);
            const ArmSmmu4KIo kit = { e, (size_t)APPS_SMMU_WINDOW_BYTES, cb_kit_rd32, cb_kit_rd64, cb_kit_wr32, cb_kit_wr64, cb_kit_barrier };
            if (rc == 0) rc = qcom_iris_mmu_program(&e->mmu, &kit, e->smmu_cb_idx, e->smmu_asid, IRIS_SMMU_POLL_BUDGET);
            if (rc == 0) {
                /* UkeVideoProbe.cpp L719-721: set ACTLR = 0x103 and verify readback */
                wr32(e->smmu_cb_va, 0x04U, 0x103U);
                if (rd32(e->smmu_cb_va, 0x04U) != 0x103U) rc = -5;
            }
            for (unsigned i = 0; rc == 0 && i < 3U; i++) {
                rc = qcom_iris_mmu_map_device(&e->mmu, kCliffsDeviceRegions[i].iova,
                                              kCliffsDeviceRegions[i].physical);
            }
        }
    }
    {
        KIRQL log_irql;
        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
        klog_str(line, "IRIS_SMMU: rc="); klog_hex32(line, (uint32_t)rc);
        klog_str(line, " bank="); klog_u32(line, e->smmu_cb_idx);
        klog_str(line, " smr0="); klog_u32(line, e->smmu_grant.SmrIdx);
        klog_str(line, " smr1="); klog_u32(line, e->smmu_extra_smr);
        klog_str(line, " asid="); klog_u32(line, e->smmu_asid);
        klog_str(line, " out_bits="); klog_u32(line, e->mmu.arena.config.output_bits);
        klog_str(line, " sst="); klog_hex32(line, (uint32_t)sst);
        iris_log_end(e->log, log_irql);
    }
    if (rc != 0) {
        fail_st = !NT_SUCCESS(sst) ? sst : ((rc == -12) ? STATUS_INSUFFICIENT_RESOURCES : STATUS_UNSUCCESSFUL);
        goto fail;
    }

    const uint32_t slots[2] = {e->smmu_grant.SmrIdx, e->smmu_extra_smr};
    for (unsigned i = 0; i < 2U; ++i) {
        e->resume_smr[i] = rd32(e->smmu_gr_va, 0x800U + slots[i] * 4U);
        e->resume_s2cr[i] = rd32(e->smmu_gr_va, 0xC00U + slots[i] * 4U);
    }

    e->resume_ttbr0[0] = rd32(e->smmu_cb_va, 0x20U);
    e->resume_ttbr0[1] = rd32(e->smmu_cb_va, 0x24U);

    /* Allocate 1 MiB-aligned contiguous Non-Cached UC Queue + SFR region (coherent with VPU),
     * plus 4 KiB Cliffs firmware mmap descriptor page. */
    uint32_t uc_sz = qcom_iris_uc_region_size();
    rc = iris_dma_alloc_contiguous_ex(e, uc_sz, (1U << 20), MmNonCached, &e->uc_buf);
    if (rc == 0) rc = iris_dma_alloc_contiguous(e, 4096U, 4096U, &e->fw_mmap_buf);
    if (rc != 0) {
        iris_log_status(e->log, "IRIS_UC: alloc failed rc=", (uint32_t)rc);
        fail_st = (rc == -12) ? STATUS_INSUFFICIENT_RESOURCES : STATUS_UNSUCCESSFUL;
        goto fail;
    }
    uint32_t *fw_mmap = (uint32_t *)e->fw_mmap_buf.va;
    fw_mmap[0] = 1U;
    for (unsigned i = 0; i < 3U; i++) {
        fw_mmap[kCliffsDeviceRegions[i].mmap_word]      = kCliffsDeviceRegions[i].iova;
        fw_mmap[kCliffsDeviceRegions[i].mmap_word + 1U] = 4096U;
    }
    clean_to_poc(fw_mmap, 4096U);

    e->core_ops = g_CoreOps;
    e->core_ops.context = e;
    uint8_t *base = (uint8_t *)e->uc_buf.va;
    struct qcom_iris_queues queues = { base, e->uc_buf.iova };
    qcom_iris_core_setup(&e->core, &e->core_ops, &e->vpu_io, &queues,
                         (volatile uint32_t *)(base + QCOM_IRIS_QUEUE_BYTES),
                         e->uc_buf.iova + (uint32_t)QCOM_IRIS_QUEUE_BYTES, IRIS_NUM_VPP_PIPE);

    /* Connect GIC_SPI 174 (GSIV 0xCE) from saved Translated resources */
    NTSTATUS irq_st = STATUS_UNSUCCESSFUL;
    if (e->has_irq_desc) {
        IO_CONNECT_INTERRUPT_PARAMETERS p;
        memset(&p, 0, sizeof(p));
        p.Version = CONNECT_FULLY_SPECIFIED;
        p.FullySpecified.PhysicalDeviceObject = e->pdo;
        p.FullySpecified.InterruptObject = &e->irq_obj;
        p.FullySpecified.ServiceRoutine = IrisIsr;
        p.FullySpecified.ServiceContext = e;
        p.FullySpecified.SynchronizeIrql = (KIRQL)e->irq_level;
        p.FullySpecified.ShareVector = (e->irq_share == 3U) ? TRUE : FALSE;
        p.FullySpecified.Vector = e->irq_vector;
        p.FullySpecified.Irql = (KIRQL)e->irq_level;
        p.FullySpecified.InterruptMode = (e->irq_flags & 1U) ? 1U : 0U;
        p.FullySpecified.ProcessorEnableMask = (KAFFINITY)e->irq_affinity;
        irq_st = IoConnectInterruptEx(&p);
    }

    if (!NT_SUCCESS(irq_st)) {
        iris_log_status(e->log, "IRIS_IRQ_CONNECT=", (uint32_t)irq_st);
        fail_st = irq_st;
        goto fail;
    }

    NTSTATUS th_st = PsCreateSystemThread(&e->irq_thread, 0x00100000U, NULL, NULL, NULL, IrisIrqWorker, e);
    if (!NT_SUCCESS(th_st)) {
        fail_st = th_st;
        goto fail;
    }
    e->hw_ready = TRUE;

    {
        KIRQL log_irql;
        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
        klog_str(line, "IRIS_IRQ_CONNECT="); klog_hex32(line, (uint32_t)irq_st);
        klog_str(line, " hw_ready="); klog_u32(line, e->hw_ready ? 1U : 0U);
        klog_str(line, " uc_iova="); klog_hex32(line, e->uc_buf.iova);
        iris_log_end(e->log, log_irql);
    }
    return STATUS_SUCCESS;

fail:
    iris_log_status(e->log, "IRIS_START: rollback fail_st=", (uint32_t)fail_st);
    return fail_st;
}

static VOID IrisArbArmRetryLocked(IRIS_EXT *e) {
    uint32_t delay = e->arb_retry_delay_ms ? e->arb_retry_delay_ms : IRIS_ARB_RETRY_MIN_MS;
    if (delay < IRIS_ARB_RETRY_MIN_MS) delay = IRIS_ARB_RETRY_MIN_MS;
    if (delay > IRIS_ARB_RETRY_MAX_MS) delay = IRIS_ARB_RETRY_MAX_MS;
    e->arb_retry_due_ms = now_ms_host() + delay;
    e->arb_retry_armed = TRUE;
    e->arb_retry_delay_ms = (delay >= IRIS_ARB_RETRY_MAX_MS / 2u)
                                ? IRIS_ARB_RETRY_MAX_MS : (delay * 2u);
    __atomic_store_n(&e->arb_pending, 1, __ATOMIC_RELEASE);
}

static VOID IrisArbDeferredInitWork(PDEVICE_OBJECT DeviceObject, PVOID Context) {
    (void)DeviceObject;
    IRIS_EXT *e = Context;
    if (iris_io_begin(e, IrisDeferredInit)) {
        iris_lock(e);
        NTSTATUS st = UkeArbBridgeConnect(&e->arb, 0U);
        iris_log_status(e->log, "IRIS_ARB_DEFER_CONNECT: st=", (uint32_t)st);
        if (NT_SUCCESS(st) && !NT_SUCCESS(IrisCompleteHwInit(e))) iris_release_hw(e);
        if (e->hw_ready) {
            e->arb_retry_armed = FALSE;
            e->arb_retry_delay_ms = 0u;
            __atomic_store_n(&e->arb_pending, 0, __ATOMIC_RELEASE);
        } else {
            /* A PnP arrival is delivered once. If the arb interface exists but
             * is not answering yet, keep a bounded-backoff retry armed until
             * hardware init succeeds or the device stops. */
            IrisArbArmRetryLocked(e);
        }
        iris_unlock(e);
        iris_io_end(e);
    } else {
        iris_lock(e);
        if (!__atomic_load_n(&e->stop_req, __ATOMIC_ACQUIRE) && !e->hw_ready)
            IrisArbArmRetryLocked(e);
        iris_unlock(e);
    }
    __atomic_store_n(&e->arb_work_queued, 0, __ATOMIC_RELEASE);
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
    ExReleaseRundownProtection(&e->clients);
}

static NTSTATUS IrisArbPnpNotify(PVOID NotificationStructure, PVOID Context) {
    (void)NotificationStructure;
    IRIS_EXT *e = Context;
    __atomic_store_n(&e->arb_pending, 1, __ATOMIC_RELEASE);
    KeSetEvent(&e->pm_evt, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS IrisStartDevice(IRIS_EXT *e, const CM_RES_LIST_MIN *trans) {
    __atomic_store_n(&e->stop_req, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->irq_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->irq_enabled, 0, __ATOMIC_RELEASE);
    e->recovery_armed = FALSE;
    e->suspend_armed = FALSE;
    e->power_d3 = FALSE;
    __atomic_store_n(&e->arb_work_queued, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->arb_pending, 0, __ATOMIC_RELEASE);
    e->arb_retry_armed = FALSE;
    e->arb_retry_due_ms = 0u;
    e->arb_retry_delay_ms = 0u;
    e->smmu_restore_pending = FALSE;
    e->init_signalled = FALSE;
    e->rpmh_on = FALSE;
    e->rpmh_mask = 0U;
    e->has_irq_desc = FALSE;
    e->open_log_count = 0U;
    e->attach_log_count = 0U;
    iris_log_start(e->log);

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

    KeInitializeDpc(&e->irq_dpc, IrisIrqDpc, e);
    KeInitializeEvent(&e->irq_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->init_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->pm_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->io_drained, NotificationEvent, TRUE);
    KeInitializeSpinLock(&e->power.queue_lock);
    ExInitializeRundownProtection(&e->clients);

    if (trans && trans->Count >= 1U) {
        ULONG cnt = trans->List[0].Count;
        if (cnt > 16U) cnt = 16U;
        for (ULONG i = 0; i < cnt; i++) {
            if (trans->List[0].Descs[i].Type == 2U /* CmResourceTypeInterrupt */) {
                const CM_PARTIAL_DESC_MIN *d = &trans->List[0].Descs[i];
                e->has_irq_desc = TRUE;
                e->irq_share    = d->ShareDisposition;
                e->irq_flags    = d->Flags;
                e->irq_level    = d->u.Interrupt.Level;
                e->irq_vector   = d->u.Interrupt.Vector;
                e->irq_affinity = (ULONG_PTR)d->u.Interrupt.Affinity;
                break;
            }
        }
    }

    /* Non-blocking instant check: NEVER sleep on the PnP start thread, which would
     * deadlock uke_soc_arb (ROOT\SYSTEM\0001) during SMSSInit boot! */
    NTSTATUS arb_st = UkeArbBridgeConnect(&e->arb, 0U);
    {
        KIRQL log_irql;
        WINSHENG_KLOG *line = iris_log_begin(e->log, &log_irql);
        klog_str(line, "IRIS_ARB_CONNECT: st="); klog_hex32(line, (uint32_t)arb_st);
        klog_str(line, " ch="); klog_u32(line, e->arb.ClientHandle);
        iris_log_end(e->log, log_irql);
    }
    NTSTATUS st = STATUS_SUCCESS;
    if (NT_SUCCESS(arb_st)) st = IrisCompleteHwInit(e);
    if (NT_SUCCESS(st)) {
        e->power_workitem = IoAllocateWorkItem(e->fdo);
        if (!e->power_workitem) st = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(st)) {
        st = PsCreateSystemThread(&e->pm_thread, 0x00100000U, NULL, NULL, NULL, IrisPmWorker, e);
    }
    if (NT_SUCCESS(st)) {
        IRIS_POWER_STATE d0 = {.DeviceState = PowerDeviceD0};
        (void)PoSetPowerState(e->fdo, DevicePowerState, d0);
        st = iris_power_register(&e->power, e->pdo, &e->pm_evt);
        if (NT_SUCCESS(st)) {
            __atomic_store_n(&e->power_online, 1, __ATOMIC_RELEASE);
            PoFxStartDevicePowerManagement(e->power.handle);
        }
    }
    if (!NT_SUCCESS(st)) {
        iris_log_status(e->log, "IRIS_START: power/init failed=", (uint32_t)st);
        iris_cleanup_hw(e, FALSE);
        return st;
    }
    if (NT_SUCCESS(arb_st)) return STATUS_SUCCESS;

    /* uke_soc_arb not up yet: register an event-driven PnP device-interface
     * notification (ZERO polling) and return STATUS_SUCCESS immediately. */
    e->arb_workitem = IoAllocateWorkItem(e->fdo);
    if (!e->arb_workitem) {
        iris_log_text(e->log, "IRIS_ARB_DEFER: IoAllocateWorkItem failed");
        iris_cleanup_hw(e, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NTSTATUS nst = IoRegisterPlugPlayNotification(
        IRIS_EVENT_CAT_DEVICE_INTERFACE_CHANGE,
        IRIS_PNPNOTIFY_INCLUDE_EXISTING,
        (PVOID)&UKE_BRIDGE_DEVIF_SOC_ARB_GUID,
        e->fdo->DriverObject,
        IrisArbPnpNotify,
        e,
        &e->arb_pnp_notif
    );
    iris_log_status(e->log, "IRIS_ARB_DEFER: notif_st=", (uint32_t)nst);
    if (!NT_SUCCESS(nst)) {
        iris_cleanup_hw(e, FALSE);
        return nst;
    }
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
                if (NT_SUCCESS(st)) {
                    iris_lock(e);
                    e->started = TRUE;
                    iris_unlock(e);
                }
            }
        }
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL) {
        iris_cleanup_hw(e, minor == IRP_MN_SURPRISE_REMOVAL);
    } else if (minor == IRP_MN_REMOVE_DEVICE) {
        iris_cleanup_hw(e, FALSE);
        iris_log_destroy(e->log);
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

static ULONG iris_map_system_to_device_power(ULONG sstate) {
    if (sstate == IRIS_POWER_SYSTEM_WORKING) {
        return PowerDeviceD0;
    }
    if (sstate >= IRIS_POWER_SYSTEM_SLEEPING1 && sstate <= IRIS_POWER_SYSTEM_SHUTDOWN) {
        return PowerDeviceD3;
    }
    return 0U; /* PowerDeviceUnspecified: do not request D-IRP */
}

/* Lower S-IRP completion transfers the request rundown reference to the
 * sequencer. S0 must be reported to PoFx even on a lower-stack failure. */
static NTSTATUS IrisSystemPowerComplete(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context) {
    (void)Device;
    IRIS_POWER *p = Context;
    ULONG target = iris_map_system_to_device_power(IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
    if (target == PowerDeviceD3 && !NT_SUCCESS(Irp->IoStatus.Status)) {
        __atomic_fetch_and(&p->blocked, ~IrisSleeping, __ATOMIC_RELEASE);
        KeSetEvent(p->wake, IO_NO_INCREMENT, FALSE);
        ExReleaseRundownProtection(&p->requests);
        PoStartNextPowerIrp(Irp);
        return STATUS_SUCCESS;
    }
    iris_power_queue(p, IrisSystem, target, Irp);
    return IRIS_STATUS_MORE_PROCESSING_REQUIRED;
}

static void iris_fail_sessions(IRIS_EXT *e) {
    for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
        IRIS_USER_SESSION *us = e->sessions[i];
        if (!us || us->firmware_lost) continue;
        qcom_iris_session_fail(&us->sess, HFI_ERROR_FATAL);
        us->firmware_lost = TRUE;
        us->closing = TRUE;
        us->out_buf_retry_mask = 0;
        us->out_started = us->enc_started = FALSE;
        us->drc_pending = us->drc_last_seen = FALSE;
        us->draining = us->drain_last_seen = FALSE;
        memset(us->in_buf_busy, 0, sizeof us->in_buf_busy);
        memset(us->out_buf_in_hw, 0, sizeof us->out_buf_in_hw);
    }
}

/* DO_POWER_PAGABLE. Let admitted operations finish their bounded firmware
 * waits with the IRQ worker live. Block new acquisitions before sampling the
 * drain event, including operations racing the directed-down callback. */
static void iris_enter_d3(IRIS_EXT *e, BOOLEAN runtime) {
    iris_lock(e);
    e->quiescing = TRUE;
    iris_unlock(e);
    (void)KeWaitForSingleObject(&e->io_drained, Executive, KernelMode, FALSE, NULL);
    iris_lock(e);
    e->recovery_armed = e->suspend_armed = FALSE;
    BOOLEAN idle = e->pm_ref;
    e->pm_ref = FALSE;
    if (e->hw_ready) {
        /* Ordinary RTD3 retains the firmware's remote-suspend context and
         * session buffers. Never re-power just to issue PAS_SHUTDOWN here.
         * Sx/DFx invalidate sessions, including S4 entered from RTD3. */
        int rc = 0;
        if (!runtime || e->core.powered) {
            iris_fail_sessions(e);
            if (!e->power_d3) rc = qcom_iris_core_deinit(&e->core);
            e->core.powered = e->core.suspended = e->core.firmware_loaded = false;
            e->core.state = QcomIrisCoreDeinit;
            e->init_signalled = FALSE;
            KeClearEvent(&e->init_evt);
        }
        iris_mmio_gate_off(e);
        KeFlushQueuedDpcs();
        e->cc_state.configured = e->cc_state.controller_on = e->cc_state.hardware_on = false;
        /* Keep mmu.programmed: warm D0 must validate ownership before
         * deciding whether SCTLR.M was lost and reprogramming the bank. */
        e->smmu_restore_pending = TRUE;
        BOOLEAN released = iris_set_rpmh(e, FALSE);
        iris_log_d3(e->log, rc, released);
    }
    e->power_d3 = TRUE;
    e->quiescing = FALSE;
    iris_unlock(e);
    if (idle) PoFxIdleComponent(e->power.handle, 0, 0);
}

/* The one outstanding device set-power IRP owns the preallocated work item
 * and a requests rundown reference. No waits in DispatchPower or completion.
 * D3 runs before forwarding, D0 after lower completion, both at PASSIVE. */
static VOID IrisDevicePowerWork(PDEVICE_OBJECT device, PVOID context) {
    IRIS_EXT *e = device->DeviceExtension;
    PIRP irp = context;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
    IRIS_POWER_STATE state = {.DeviceState = sl->Parameters.Power.State};
    if (state.DeviceState == PowerDeviceD3) {
        (void)PoSetPowerState(device, DevicePowerState, state);
        iris_enter_d3(e, __atomic_load_n(&e->power.runtime_d3, __ATOMIC_ACQUIRE));
        PIO_STACK_LOCATION next = sl - 1;
        memcpy(next, sl, offsetof(IO_STACK_LOCATION, CompletionRoutine));
        next->Control = 0;
        PoStartNextPowerIrp(irp);
        (void)PoCallDriver(e->lower, irp);
    } else {
        if (NT_SUCCESS(irp->IoStatus.Status)) {
            iris_lock(e);
            if (e->hw_ready && e->power_d3) {
                e->init_rc = iris_smmu_resume_restore(e);
                iris_log_d0(e->log, e->init_rc);
                if (!e->init_rc) iris_reap_sessions(e, TRUE);
            }
            e->power_d3 = FALSE;
            iris_unlock(e);
            (void)PoSetPowerState(device, DevicePowerState, state);
        }
        PoStartNextPowerIrp(irp);
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
    ExReleaseRundownProtection(&e->power.requests);
}

static NTSTATUS IrisLowerPowerComplete(PDEVICE_OBJECT device, PIRP irp, PVOID context) {
    (void)device;
    IRIS_EXT *e = context;
    IoQueueWorkItem(e->power_workitem, IrisDevicePowerWork, IRIS_WORK_QUEUE_DELAYED, irp);
    return IRIS_STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS IrisPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    IRIS_EXT *e = Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (sl->MinorFunction == IRP_MN_SET_POWER) {
        BOOLEAN system = sl->Parameters.Power.Type == SystemPowerState;
        ULONG target = system ? iris_map_system_to_device_power(sl->Parameters.Power.State)
                              : sl->Parameters.Power.State;
        if ((target == PowerDeviceD0 || target == PowerDeviceD3) &&
            __atomic_load_n(&e->power_online, __ATOMIC_ACQUIRE) &&
            ExAcquireRundownProtection(&e->power.requests)) {
            IoMarkIrpPending(Irp);
            if (!system && target == PowerDeviceD3) {
                IoQueueWorkItem(e->power_workitem, IrisDevicePowerWork, IRIS_WORK_QUEUE_DELAYED, Irp);
            } else {
                if (system) __atomic_fetch_or(&e->power.blocked, IrisSleeping, __ATOMIC_ACQ_REL);
                PIO_STACK_LOCATION next = sl - 1;
                memcpy(next, sl, offsetof(IO_STACK_LOCATION, CompletionRoutine));
                next->CompletionRoutine = system ? (PVOID)IrisSystemPowerComplete : (PVOID)IrisLowerPowerComplete;
                next->Context = system ? (PVOID)&e->power : (PVOID)e;
                next->Control = 0xE0U; /* invoke on success, error or cancellation */
                (void)PoCallDriver(e->lower, Irp);
            }
            return STATUS_PENDING;
        }
    } else if (sl->MinorFunction == IRP_MN_QUERY_POWER) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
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
    KeInitializeDpc(&e->irq_dpc, IrisIrqDpc, e);
    KeInitializeEvent(&e->irq_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->init_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->pm_evt, SynchronizationEvent, FALSE);
    KeInitializeEvent(&e->core_mutex, SynchronizationEvent, TRUE); /* Signalled = unlocked */
    e->log = iris_log_create(fdo);
    if (!e->log) { IoDeleteDevice(fdo); return STATUS_INSUFFICIENT_RESOURCES; }
    e->lower = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!e->lower) {
        iris_log_destroy(e->log);
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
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
    Drv->MajorFunction[IRP_MJ_CLEANUP]        = IrisCreateClose;
    Drv->MajorFunction[IRP_MJ_CLOSE]          = IrisCreateClose;
    Drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = IrisDeviceControl;
    Drv->MajorFunction[IRP_MJ_PNP]            = IrisPnp;
    Drv->MajorFunction[IRP_MJ_POWER]          = IrisPower;
    return STATUS_SUCCESS;
}
