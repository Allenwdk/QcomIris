/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Deterministic WDM model for the actual callback and D-IRP sequencer. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DLLIMPORT
#define NTAPI
#define FALSE 0
#define TRUE 1
#define NT_SUCCESS(s) ((s) >= 0)
enum { STATUS_SUCCESS = 0, STATUS_PENDING = 259, PowerDeviceD0 = 1, PowerDeviceD3 = 4,
       IRP_MN_SET_POWER = 2, Executive = 0, KernelMode = 0, IO_NO_INCREMENT = 0, SynchronizationEvent = 1 };
typedef void VOID, *PVOID, *PDEVICE_OBJECT;
typedef uint8_t BOOLEAN, UCHAR, KIRQL;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t ULONGLONG, SIZE_T, *PSIZE_T;
typedef int32_t LONG, NTSTATUS;
typedef struct { ULONG words[4]; } UKE_ARB_GUID;
typedef struct { NTSTATUS Status; } IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;
typedef struct { IO_STATUS_BLOCK IoStatus; unsigned completed; } IRP, *PIRP;
typedef union { ULONG DeviceState; } IRIS_POWER_STATE;
typedef struct { int refs; } EX_RUNDOWN_REF;
typedef unsigned KEVENT, *PKEVENT, KSPIN_LOCK;
typedef void (*completion)(PDEVICE_OBJECT, UCHAR, IRIS_POWER_STATE, PVOID, PIO_STATUS_BLOCK);

static void ExInitializeRundownProtection(EX_RUNDOWN_REF *r) { r->refs = 0; }
static BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{
    if (r->refs < 0) return FALSE;
    ++r->refs;
    return TRUE;
}
static void ExReleaseRundownProtection(EX_RUNDOWN_REF *r) { assert(r->refs > 0); --r->refs; }
static KIRQL KeAcquireSpinLockRaiseToDpc(KSPIN_LOCK *l) { assert(!*l); *l = 1; return 0; }
static void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL irql) { assert(*l && !irql); *l = 0; }
static void KeInitializeEvent(PKEVENT e, int type, int initial) { assert(type == 1); *e = initial; }
static void KeSetEvent(PKEVENT e, int boost, int wait) { assert(!boost && !wait); *e = 1; }
static void PoStartNextPowerIrp(PIRP irp) { assert(!irp->completed); }
static void IoCompleteRequest(PIRP irp, int boost) { assert(!boost && !irp->completed); ++irp->completed; }
static NTSTATUS KeWaitForSingleObject(PKEVENT, int, int, int, PVOID);
static NTSTATUS PoRequestPowerIrp(PDEVICE_OBJECT, UCHAR, IRIS_POWER_STATE, completion, PVOID, PIRP *);

#include "iris_power.h"

static IRIS_POWER power;
static KEVENT wake;
static int pdo;
static unsigned idle, state, not_required, directed, reports, requests;
static BOOLEAN reject, delayed, wake_during_down;
static completion pending;
static IRIS_POWER_STATE target;
static NTSTATUS result;

NTSTATUS PoFxRegisterDevice(PDEVICE_OBJECT device, PO_FX_DEVICE_V3 *d, POHANDLE *handle)
{
    assert(device == &pdo && d->Version == 3 && d->ComponentCount == 1);
    assert(d->DeviceContext == &power && d->Components[0].IdleStateCount == 2);
    assert(!d->Components[0].IdleStates[0].TransitionLatency && d->Components[0].IdleStates[1].TransitionLatency);
    assert(d->DirectedPowerDownCallback == IrisDirectedPowerDown && d->DirectedPowerUpCallback == IrisDirectedPowerUp);
    assert(d->DevicePowerRequiredCallback == IrisPowerRequired && d->DevicePowerNotRequiredCallback == IrisPowerNotRequired);
    assert(!d->DirectedFxTimeoutInSeconds);
    if (reject) return -1;
    *handle = &power;
    return STATUS_SUCCESS;
}

void PoFxStartDevicePowerManagement(POHANDLE h)
{
    assert(h == power.handle);
    IrisComponentIdle(h, 0);
    IrisComponentState(h, 0, 1);
    IrisPowerNotRequired(h);
}

void PoFxCompleteIdleCondition(POHANDLE h, ULONG i) { assert(h == &power && !i); ++idle; }
void PoFxCompleteIdleState(POHANDLE h, ULONG i) { assert(h == &power && !i); ++state; }
void PoFxCompleteDevicePowerNotRequired(POHANDLE h)
{
    assert(h == &power && !power.queue_lock);
    ++not_required;
    if (wake_during_down) {
        assert(pending && power.runtime_d3);
        IrisPowerRequired(h);
    }
}
void PoFxCompleteDirectedPowerDown(POHANDLE h) { assert(h == &power && !pending); ++directed; }
void PoFxReportDevicePoweredOn(POHANDLE h) { assert(h == &power && !pending); ++reports; }

static void complete_request(void)
{
    IO_STATUS_BLOCK status = {result};
    completion cb = pending;
    pending = NULL;
    cb(&pdo, IRP_MN_SET_POWER, target, &power, &status);
}

static NTSTATUS PoRequestPowerIrp(PDEVICE_OBJECT device, UCHAR minor, IRIS_POWER_STATE value,
                                  completion cb, PVOID context, PIRP *irp)
{
    assert(!pending && device == &pdo && minor == IRP_MN_SET_POWER && context == &power && !irp);
    assert(!power.queue_lock && !power.completed);
    target = value;
    ++requests;
    if (reject) return -1;
    pending = cb;
    if (!delayed) complete_request();
    return STATUS_PENDING;
}

static NTSTATUS KeWaitForSingleObject(PKEVENT e, int reason, int mode, int alert, PVOID timeout)
{
    assert(e == &power.completed && !reason && !mode && !alert && !timeout && !power.queue_lock);
    if (pending) {
        if (power.runtime_d3) assert(not_required);
        complete_request();
    }
    assert(*e);
    *e = 0;
    return STATUS_SUCCESS;
}

static void run(enum iris_request_kind expected, NTSTATUS status)
{
    IRIS_POWER_REQUEST request;
    assert(wake && iris_power_pop(&power, &request) && request.kind == expected);
    assert(iris_power_issue(&power, &request) == status);
    assert(!pending && !power.runtime_d3);
    iris_power_finish(&power, &request, status);
}

int main(void)
{
    reject = TRUE;
    assert(iris_power_register(&power, &pdo, &wake) == -1 && !power.handle && !wake);
    reject = FALSE;
    assert(!iris_power_register(&power, &pdo, &wake));
    PoFxStartDevicePowerManagement(power.handle);
    assert(idle == 1 && state == 1);

    /* Activation reenters at NOT_REQUIRED, before D3 completion. */
    delayed = wake_during_down = TRUE;
    run(IrisRuntimeDown, 0);
    assert(target.DeviceState == PowerDeviceD3 && reports == 0 && not_required == 1);
    delayed = wake_during_down = FALSE;
    run(IrisRuntimeUp, 0);
    assert(target.DeviceState == PowerDeviceD0 && reports == 1 && requests == 2);
    IrisComponentState(&power, 0, 0);
    IrisComponentActive(&power, 0);
    assert(state == 2);

    /* No normal wake during directed idle. Failed D0 still needs its ack. */
    IrisDirectedPowerDown(&power, 0);
    assert(iris_power_blocked(&power) == IrisDirected);
    delayed = TRUE;
    run(IrisDirectedDown, 0);
    assert(directed == 1 && target.DeviceState == PowerDeviceD3);
    IrisPowerRequired(&power);
    run(IrisRuntimeUp, 0);
    assert(iris_power_blocked(&power) && requests == 3 && reports == 2);
    IrisDirectedPowerUp(&power, 0);
    result = -2;
    run(IrisDirectedUp, -2);
    assert(!iris_power_blocked(&power) && reports == 3 && target.DeviceState == PowerDeviceD0);

    reject = TRUE;
    IrisPowerNotRequired(&power);
    run(IrisRuntimeDown, -1);
    IrisPowerRequired(&power);
    run(IrisRuntimeUp, -1);
    assert(reports == 4 && not_required == 2);

    /* A held S4 and a failed S0 each complete once. */
    reject = FALSE;
    result = 0;
    IRP sleep = {0}, resume = {.IoStatus.Status = -3};
    power.blocked = IrisSleeping;
    assert(ExAcquireRundownProtection(&power.requests));
    iris_power_queue(&power, IrisSystem, PowerDeviceD3, &sleep);
    run(IrisSystem, 0);
    assert(sleep.completed == 1 && iris_power_blocked(&power) && target.DeviceState == PowerDeviceD3);
    assert(ExAcquireRundownProtection(&power.requests));
    iris_power_queue(&power, IrisSystem, PowerDeviceD0, &resume);
    run(IrisSystem, 0);
    assert(resume.completed == 1 && resume.IoStatus.Status == -3 && reports == 5);
    assert(!iris_power_blocked(&power) && !power.requests.refs && !power.head && !power.tail);

    /* Fast resume permits a new Sx as soon as S0 has been completed. */
    IRP next_resume = {0}, next_sleep = {0};
    assert(ExAcquireRundownProtection(&power.requests));
    iris_power_queue(&power, IrisSystem, PowerDeviceD0, &next_resume);
    IRIS_POWER_REQUEST current;
    assert(iris_power_pop(&power, &current));
    assert(!iris_power_issue(&power, &current) && next_resume.completed);
    assert(iris_power_blocked(&power) == IrisResuming);
    power.blocked |= IrisSleeping;
    assert(ExAcquireRundownProtection(&power.requests));
    iris_power_queue(&power, IrisSystem, PowerDeviceD3, &next_sleep);
    iris_power_finish(&power, &current, STATUS_SUCCESS);
    assert(iris_power_blocked(&power) == IrisSleeping && reports == 6);
    reject = TRUE;
    run(IrisSystem, -1);
    assert(next_sleep.completed && next_sleep.IoStatus.Status == -1);
    assert(!power.requests.refs && !iris_power_blocked(&power));

    /* After rundown, complete callbacks inline without issuing any IRPs. */
    power.requests.refs = -1;
    IrisPowerNotRequired(&power);
    IrisDirectedPowerDown(&power, 0);
    IrisDirectedPowerUp(&power, 0);
    IrisPowerRequired(&power);
    assert(!power.head && not_required == 3 && directed == 2 && reports == 8);
    puts("IRIS_POFX_HOST_TEST=PASS");
}
