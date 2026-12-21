#pragma once

/* Per-device Iris diagnostics. Only the work item touches the filesystem.
 * The spin lock protects a single record or a bounded in-memory snapshot,
 * never a file operation, session wait or firmware transaction. */
#define IRIS_LOG_VERSION "=== QcomIris v2.6.1.11-uke (SM7675 Iris v3 / vpu30_2v Hardware Video Codec) ==="
#define IRIS_LOG_PREFIX_BYTES 256U
#define IRIS_LOG_RECORD_BYTES 512U

typedef struct _IRIS_LOG {
    KSPIN_LOCK lock;
    PIO_WORKITEM work;
    BOOLEAN queued;
    BOOLEAN dirty;
    BOOLEAN paused;
    BOOLEAN closing;
    uint32_t record_start;
    uint32_t cycle;
    uint32_t deinit_rc;
    uint32_t restore_rc;
    BOOLEAN released;
    WINSHENG_KLOG history;
    WINSHENG_KLOG snapshot;
} IRIS_LOG;

static const WCHAR g_IrisLogPath[] = L"\\??\\C:\\Users\\Public\\winuke_iris.log";

static void iris_log_free(IRIS_LOG *log)
{
    IoFreeWorkItem(log->work);
    ExFreePoolWithTag(log, IRIS_POOL_TAG);
}

static void iris_log_snapshot(IRIS_LOG *log)
{
    WINSHENG_KLOG *out = &log->snapshot;
    klog_reset(out);
    klog_str(out, IRIS_LOG_VERSION);
    klog_nl(out);
    /* Keep the most recent D3/D0 pair independent of codec log turnover. */
    if (log->cycle) {
        klog_str(out, "IRIS_POWER: D3 deinit="); klog_hex32(out, log->deinit_rc);
        klog_str(out, " votes_released="); klog_u32(out, log->released);
        klog_str(out, " cycle="); klog_u32(out, log->cycle);
        klog_nl(out);
        klog_str(out, "IRIS_POWER: D0 SMMU restore="); klog_hex32(out, log->restore_rc);
        klog_str(out, " cycle="); klog_u32(out, log->cycle);
        klog_nl(out);
    }
    memcpy(out->buf + out->len, log->history.buf, log->history.len);
    out->len += log->history.len;
}

static VOID IrisLogWorker(PDEVICE_OBJECT device, PVOID context)
{
    IRIS_LOG *log = (IRIS_LOG *)context;
    (void)device;
    for (;;) {
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
        if (!log->dirty || log->paused || log->closing) {
            BOOLEAN closing = log->closing;
            log->queued = FALSE;
            KeReleaseSpinLock(&log->lock, irql);
            if (closing) iris_log_free(log);
            return;
        }
        log->dirty = FALSE;
        iris_log_snapshot(log);
        KeReleaseSpinLock(&log->lock, irql);
        klog_flush(&log->snapshot, g_IrisLogPath);
    }
}

static void iris_log_publish_locked(IRIS_LOG *log)
{
    log->dirty = TRUE;
    if (!log->paused && !log->closing && !log->queued) {
        log->queued = TRUE;
        IoQueueWorkItem(log->work, IrisLogWorker, IRIS_WORK_QUEUE_DELAYED, log);
    }
}

static void iris_log_start(IRIS_LOG *log)
{
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
    klog_reset(&log->history);
    log->cycle = 0;
    log->paused = FALSE;
    log->dirty = FALSE;
    KeReleaseSpinLock(&log->lock, irql);
}

static WINSHENG_KLOG *iris_log_begin(IRIS_LOG *log, KIRQL *irql)
{
    *irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
    WINSHENG_KLOG *out = &log->history;
    if (out->len >= WINSHENG_KLOG_CAP - IRIS_LOG_PREFIX_BYTES - IRIS_LOG_RECORD_BYTES) {
        /* Compact only at the high watermark, always on a line boundary. */
        uint32_t first = out->len / 2U;
        while (first < out->len && out->buf[first++] != '\n') {}
        out->len -= first;
        memmove(out->buf, out->buf + first, out->len);
    }
    log->record_start = out->len;
    return out;
}

static void iris_log_end(IRIS_LOG *log, KIRQL irql)
{
    WINSHENG_KLOG *out = &log->history;
    if (out->len - log->record_start > IRIS_LOG_RECORD_BYTES - 2U) {
        static const char marker[] = " [truncated]";
        out->len = log->record_start + IRIS_LOG_RECORD_BYTES - 2U - (sizeof(marker) - 1U);
        klog_str(out, marker);
    }
    klog_nl(out);
    iris_log_publish_locked(log);
    KeReleaseSpinLock(&log->lock, irql);
}

static void iris_log_text(IRIS_LOG *log, const char *text)
{
    KIRQL irql;
    WINSHENG_KLOG *line = iris_log_begin(log, &irql);
    klog_str(line, text);
    iris_log_end(log, irql);
}

static void iris_log_status(IRIS_LOG *log, const char *text, uint32_t rc)
{
    KIRQL irql;
    WINSHENG_KLOG *line = iris_log_begin(log, &irql);
    klog_str(line, text);
    klog_hex32(line, rc);
    iris_log_end(log, irql);
}

static void iris_log_firmware(IRIS_LOG *log, const char *text)
{
    KIRQL irql;
    WINSHENG_KLOG *line = iris_log_begin(log, &irql);
    klog_str(line, "IRIS_FW: ");
    unsigned i = 0;
    while (i < IRIS_LOG_RECORD_BYTES && text[i]) {
        char c = text[i++];
        klog_char(line, c == '\r' || c == '\n' ? ' ' : c);
    }
    iris_log_end(log, irql);
}

static void iris_log_d3(IRIS_LOG *log, int rc, BOOLEAN released)
{
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
    log->paused = TRUE;
    log->deinit_rc = (uint32_t)rc;
    log->released = released;
    KeReleaseSpinLock(&log->lock, irql);
}

static void iris_log_d0(IRIS_LOG *log, int rc)
{
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
    log->restore_rc = (uint32_t)rc;
    ++log->cycle;
    log->paused = FALSE;
    iris_log_publish_locked(log);
    KeReleaseSpinLock(&log->lock, irql);
}

static IRIS_LOG *iris_log_create(PDEVICE_OBJECT device)
{
    IRIS_LOG *log = (IRIS_LOG *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*log), IRIS_POOL_TAG);
    if (!log) return NULL;
    log->work = IoAllocateWorkItem(device);
    if (!log->work) {
        ExFreePoolWithTag(log, IRIS_POOL_TAG);
        return NULL;
    }
    KeInitializeSpinLock(&log->lock);
    return log;
}

static void iris_log_destroy(IRIS_LOG *log)
{
    /* Producers have stopped. A queued work item holds the device object
     * and owns the final free, so removal never waits on filesystem I/O. */
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&log->lock);
    log->closing = TRUE;
    BOOLEAN queued = log->queued;
    KeReleaseSpinLock(&log->lock, irql);
    if (!queued) iris_log_free(log);
}
