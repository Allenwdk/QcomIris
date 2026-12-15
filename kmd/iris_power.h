/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include "iris_pofx.h"

/* Only IrisPmWorker issues D-IRPs. PoFx and the lower S-IRP completion can
 * run at DISPATCH_LEVEL, including reentrantly inside a PoFx acknowledgement.
 * Each producer has at most one unacknowledged request. Pop its preallocated
 * slot before acknowledging so the next callback can reuse it immediately. */
enum iris_request_kind {
    IrisRuntimeDown, IrisRuntimeUp, IrisDirectedDown, IrisDirectedUp, IrisSystem, IrisRequestCount
};
typedef struct _IRIS_POWER_REQUEST {
    struct _IRIS_POWER_REQUEST *next;
    enum iris_request_kind kind;
    ULONG target;
    PIRP system;
} IRIS_POWER_REQUEST;

enum { IrisStopping = 1, IrisSleeping = 2, IrisDirected = 4, IrisResuming = 8 };
typedef struct {
    POHANDLE handle;
    PDEVICE_OBJECT pdo;
    PKEVENT wake;
    EX_RUNDOWN_REF requests;
    KSPIN_LOCK queue_lock;
    IRIS_POWER_REQUEST slots[IrisRequestCount];
    IRIS_POWER_REQUEST *head, *tail;
    LONG blocked;
    LONG runtime_d3;
    KEVENT completed;
    NTSTATUS status;
} IRIS_POWER;

static LONG iris_power_blocked(IRIS_POWER *p)
{
    return __atomic_load_n(&p->blocked, __ATOMIC_ACQUIRE);
}

static void iris_power_queue(IRIS_POWER *p, enum iris_request_kind kind, ULONG target, PIRP system)
{
    IRIS_POWER_REQUEST *r = &p->slots[kind];
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&p->queue_lock);
    *r = (IRIS_POWER_REQUEST){.kind = kind, .target = target, .system = system};
    if (p->tail) p->tail->next = r;
    else p->head = r;
    p->tail = r;
    KeReleaseSpinLock(&p->queue_lock, irql);
    KeSetEvent(p->wake, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN iris_power_pop(IRIS_POWER *p, IRIS_POWER_REQUEST *out)
{
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&p->queue_lock);
    IRIS_POWER_REQUEST *r = p->head;
    if (r) {
        *out = *r;
        p->head = r->next;
        if (!p->head) p->tail = NULL;
    }
    KeReleaseSpinLock(&p->queue_lock, irql);
    return r != NULL;
}

static VOID IrisComponentActive(PVOID context, ULONG component)
{
    /* Clients use PO_FX_FLAG_BLOCKING and check the D0 gate on return. */
    (void)context;
    (void)component;
}

static VOID IrisComponentIdle(PVOID context, ULONG component)
{
    PoFxCompleteIdleCondition(((IRIS_POWER *)context)->handle, component);
}

static VOID IrisComponentState(PVOID context, ULONG component, ULONG state)
{
    /* F1 is already collapsed before the final idle. F0 permits lazy boot. */
    (void)state;
    PoFxCompleteIdleState(((IRIS_POWER *)context)->handle, component);
}

static VOID IrisPowerNotRequired(PVOID context)
{
    IRIS_POWER *p = context;
    if (ExAcquireRundownProtection(&p->requests))
        iris_power_queue(p, IrisRuntimeDown, PowerDeviceD3, NULL);
    else
        PoFxCompleteDevicePowerNotRequired(p->handle);
}

static VOID IrisPowerRequired(PVOID context)
{
    IRIS_POWER *p = context;
    if (ExAcquireRundownProtection(&p->requests))
        iris_power_queue(p, IrisRuntimeUp, PowerDeviceD0, NULL);
    else
        PoFxReportDevicePoweredOn(p->handle);
}

static VOID IrisDirectedPowerDown(PVOID context, ULONG flags)
{
    IRIS_POWER *p = context;
    (void)flags;
    if (ExAcquireRundownProtection(&p->requests)) {
        __atomic_fetch_or(&p->blocked, IrisDirected, __ATOMIC_ACQ_REL);
        iris_power_queue(p, IrisDirectedDown, PowerDeviceD3, NULL);
    } else {
        PoFxCompleteDirectedPowerDown(p->handle);
    }
}

static VOID IrisDirectedPowerUp(PVOID context, ULONG flags)
{
    IRIS_POWER *p = context;
    (void)flags;
    if (ExAcquireRundownProtection(&p->requests))
        iris_power_queue(p, IrisDirectedUp, PowerDeviceD0, NULL);
    else
        PoFxReportDevicePoweredOn(p->handle);
}

static NTSTATUS iris_power_register(IRIS_POWER *p, PDEVICE_OBJECT pdo, PKEVENT wake)
{
    p->pdo = pdo;
    p->wake = wake;
    KeInitializeEvent(&p->completed, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&p->requests);
    /* The worker handles the idle delay and physical collapse before F1.
     * The Fx callbacks only acknowledge software state (one 100 ns unit).
     * D0 and lazy firmware boot are separate. No wake source is armed. */
    PO_FX_COMPONENT_IDLE_STATE states[2] = {
        {.NominalPower = PO_FX_UNKNOWN_POWER},
        {.TransitionLatency = 1, .ResidencyRequirement = 1, .NominalPower = PO_FX_UNKNOWN_POWER},
    };
    PO_FX_DEVICE_V3 device = {
        .Version = PO_FX_VERSION_V3,
        .ComponentActiveConditionCallback = IrisComponentActive,
        .ComponentIdleConditionCallback = IrisComponentIdle,
        .ComponentIdleStateCallback = IrisComponentState,
        .DevicePowerRequiredCallback = IrisPowerRequired,
        .DevicePowerNotRequiredCallback = IrisPowerNotRequired,
        .DirectedPowerUpCallback = IrisDirectedPowerUp,
        .DirectedPowerDownCallback = IrisDirectedPowerDown,
        .DirectedFxTimeoutInSeconds = PO_FX_DIRECTED_FX_DEFAULT_IDLE_TIMEOUT,
        .DeviceContext = p,
        .ComponentCount = 1,
        .Components = {{.IdleStateCount = 2, .IdleStates = states}},
    };
    POHANDLE handle;
    NTSTATUS st = PoFxRegisterDevice(pdo, &device, &handle);
    if (!NT_SUCCESS(st)) return st;
    p->handle = handle;
    __atomic_store_n(&p->blocked, 0, __ATOMIC_RELEASE);
    return STATUS_SUCCESS;
}

static VOID IrisPowerComplete(PDEVICE_OBJECT device, UCHAR minor, IRIS_POWER_STATE state,
                              PVOID context, PIO_STATUS_BLOCK result)
{
    (void)device;
    (void)minor;
    (void)state;
    IRIS_POWER *p = context;
    p->status = result->Status;
    KeSetEvent(&p->completed, IO_NO_INCREMENT, FALSE);
}

static void iris_system_complete(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    PoStartNextPowerIrp(irp);
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

/* Dedicated PASSIVE_LEVEL thread, no core/queue lock held. A synchronous
 * submission failure has no completion. A successful submission can complete
 * inline, even before PoRequestPowerIrp returns. */
static NTSTATUS iris_power_issue(IRIS_POWER *p, const IRIS_POWER_REQUEST *r)
{
    if (r->system && r->target == PowerDeviceD0) {
        /* Completing S0 can admit another Sx before the D0 IRP finishes.
         * Its sleep gate must survive the previous resume notification. */
        __atomic_fetch_or(&p->blocked, IrisResuming, __ATOMIC_ACQ_REL);
        __atomic_fetch_and(&p->blocked, ~IrisSleeping, __ATOMIC_RELEASE);
        iris_system_complete(r->system, r->system->IoStatus.Status);
    }

    LONG blocked = iris_power_blocked(p);
    NTSTATUS st = STATUS_SUCCESS;
    BOOLEAN runtime = r->kind == IrisRuntimeUp || r->kind == IrisRuntimeDown;
    if (!(blocked & IrisStopping) && !(runtime && blocked) &&
        !(r->kind == IrisDirectedUp && (blocked & IrisSleeping)) &&
        !(r->kind == IrisSystem && r->target == PowerDeviceD0 && (blocked & IrisDirected))) {
        IRIS_POWER_STATE state = {.DeviceState = r->target};
        __atomic_store_n(&p->runtime_d3, r->kind == IrisRuntimeDown, __ATOMIC_RELEASE);
        st = PoRequestPowerIrp(p->pdo, IRP_MN_SET_POWER, state, IrisPowerComplete, p, NULL);
    }
    /* PoFx needs this decision immediately, even while D3 is in flight. */
    if (r->kind == IrisRuntimeDown) PoFxCompleteDevicePowerNotRequired(p->handle);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&p->completed, Executive, KernelMode, FALSE, NULL);
        st = p->status;
    }
    __atomic_store_n(&p->runtime_d3, 0, __ATOMIC_RELEASE);
    return st;
}

static void iris_power_finish(IRIS_POWER *p, const IRIS_POWER_REQUEST *r, NTSTATUS status)
{
    if (r->target == PowerDeviceD0) {
        /* Required on every up callback and S0, including failure. The
         * independent device gate still rejects access after failed D0. */
        if (r->kind == IrisSystem) __atomic_fetch_and(&p->blocked, ~IrisResuming, __ATOMIC_RELEASE);
        if (r->kind == IrisDirectedUp) __atomic_fetch_and(&p->blocked, ~IrisDirected, __ATOMIC_RELEASE);
        PoFxReportDevicePoweredOn(p->handle);
    } else if (r->kind == IrisDirectedDown) {
        PoFxCompleteDirectedPowerDown(p->handle);
    } else if (r->system) {
        if (!NT_SUCCESS(status)) __atomic_fetch_and(&p->blocked, ~IrisSleeping, __ATOMIC_RELEASE);
        iris_system_complete(r->system, status);
    }
    ExReleaseRundownProtection(&p->requests);
}
