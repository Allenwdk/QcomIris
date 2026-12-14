/* Exercise the driver log with a deterministic work queue and a slow writer. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned KSPIN_LOCK, KIRQL, BOOLEAN;
typedef void VOID, *PVOID, *PDEVICE_OBJECT, *PIO_WORKITEM;
typedef wchar_t WCHAR;
#define TRUE 1
#define FALSE 0
#define POOL_FLAG_NON_PAGED 0x40
#define IRIS_POOL_TAG 1
#define IRIS_WORK_QUEUE_DELAYED 1
#define WINSHENG_KLOG_CAP 16384U
typedef struct { char buf[WINSHENG_KLOG_CAP]; uint32_t len; } WINSHENG_KLOG;
static void klog_reset(WINSHENG_KLOG *l) { l->len = 0; }
static void klog_char(WINSHENG_KLOG *l, char c) { assert(l->len + 1 < sizeof(l->buf)); l->buf[l->len++] = c; }
static void klog_str(WINSHENG_KLOG *l, const char *s) { while (*s) klog_char(l, *s++); }
static void klog_nl(WINSHENG_KLOG *l) { klog_str(l, "\r\n"); }
static void klog_hex32(WINSHENG_KLOG *l, uint32_t x) {
    char s[12]; snprintf(s, sizeof s, "0x%08X", x); klog_str(l, s);
}
static void klog_u32(WINSHENG_KLOG *l, uint32_t x) {
    char s[12]; snprintf(s, sizeof s, "%u", x); klog_str(l, s);
}
static void klog_flush(WINSHENG_KLOG *l, const WCHAR *path);
static void KeInitializeSpinLock(KSPIN_LOCK *l) { *l = 0; }
static KIRQL KeAcquireSpinLockRaiseToDpc(KSPIN_LOCK *l) { assert(!*l); *l = 1; return 0; }
static void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL old) { assert(*l && old == 0); *l = 0; }
static int pools, items, writes, update, remove_in_write;
static void *ExAllocatePool2(int flags, size_t n, int tag) {
    assert(flags == POOL_FLAG_NON_PAGED && tag == IRIS_POOL_TAG); ++pools; return calloc(1, n);
}
static void ExFreePoolWithTag(void *p, int tag) { assert(tag == IRIS_POOL_TAG); --pools; free(p); }
static PIO_WORKITEM IoAllocateWorkItem(PDEVICE_OBJECT device) { if (device) ++items; return device; }
static void IoFreeWorkItem(PIO_WORKITEM item) { assert(item); --items; }
static void (*worker)(PDEVICE_OBJECT, PVOID);
static void *context;
static void IoQueueWorkItem(PIO_WORKITEM item, void (*run)(PDEVICE_OBJECT, PVOID), int q, PVOID ctx) {
    assert(item && !worker && q == IRIS_WORK_QUEUE_DELAYED); worker = run; context = ctx;
}
#include "iris_log.h"

static char file[WINSHENG_KLOG_CAP];
static void klog_flush(WINSHENG_KLOG *l, const WCHAR *path)
{
    IRIS_LOG *log = context;
    assert(path == g_IrisLogPath && !log->lock && l == &log->snapshot && l->len < sizeof file);
    assert(l->len >= 2 && !memcmp(l->buf + l->len - 2, "\r\n", 2));
    if (update) { update = 0; iris_log_text(log, "late"); assert(!worker); }
    if (remove_in_write) { iris_log_destroy(log); assert(pools == 1); }
    memcpy(file, l->buf, l->len);
    file[l->len] = 0;
    ++writes;
}
static void drain(void)
{
    assert(worker);
    void (*run)(PDEVICE_OBJECT, PVOID) = worker;
    worker = NULL;
    run(NULL, context);
}
int main(void)
{
    assert(!iris_log_create(NULL) && !pools && !items);
    IRIS_LOG *log = iris_log_create(&items);
    iris_log_start(log);
    iris_log_status(log, "start=", 0);
    update = 1;
    drain();
    assert(writes == 2 && strstr(file, "start=0x00000000\r\nlate\r\n"));
    iris_log_text(log, "queued");
    iris_log_d3(log, 0, TRUE);
    drain();
    assert(writes == 2 && !worker);
    iris_log_text(log, "suspended");
    assert(!worker);
    iris_log_d0(log, -110);
    drain();
    assert(strstr(file, "restore=0xFFFFFF92 cycle=1"));
    iris_log_d3(log, 0, TRUE);
    iris_log_d0(log, 0);
    char fw[2048];
    memset(fw, 'x', sizeof fw);
    fw[7] = '\n';
    fw[sizeof fw - 1] = 0;
    for (int i = 0; i < 1000; ++i) iris_log_firmware(log, fw);
    iris_log_status(log, "last=", 1);
    drain();
    assert(strstr(file, "IRIS_POWER: D3 deinit=0x00000000 votes_released=1 cycle=2\r\n"));
    assert(strstr(file, "IRIS_POWER: D0 SMMU restore=0x00000000 cycle=2\r\nIRIS_FW: "));
    assert(!strstr(file, "cycle=1") && !strstr(file, "xxxxxxx\n"));
    assert(strstr(file, " [truncated]\r\nlast=0x00000001\r\n"));
    iris_log_start(log);
    iris_log_text(log, "restart");
    drain();
    assert(strstr(file, "restart") && !strstr(file, "cycle=") && !strstr(file, "last="));
    iris_log_destroy(log);
    assert(!pools && !items);
    log = iris_log_create(&items);
    iris_log_text(log, "queued removal");
    iris_log_destroy(log);
    assert(pools == 1);
    drain();
    assert(!pools && !items && !worker);
    log = iris_log_create(&items);
    remove_in_write = 1;
    iris_log_text(log, "in-flight removal");
    drain();
    assert(!pools && !items && !worker);
    puts("IRIS_LOG_HOST_TEST=PASS");
    return 0;
}
