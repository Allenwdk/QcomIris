/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

/* The freestanding pack uses win_nt_min.h, which cannot include wdm.h.
 * ARM64 ABI for the one-component PoFx registration (WDK 10.0.26100). */
typedef PVOID POHANDLE;
#define PO_FX_VERSION_V3 3U
#define PO_FX_DIRECTED_FX_DEFAULT_IDLE_TIMEOUT 0U
#define PO_FX_FLAG_BLOCKING 1U
#define PO_FX_UNKNOWN_POWER 0xffffffffU

typedef struct {
    ULONGLONG TransitionLatency;
    ULONGLONG ResidencyRequirement;
    ULONG NominalPower;
} PO_FX_COMPONENT_IDLE_STATE;

typedef struct {
    UKE_ARB_GUID Id;
    ULONGLONG Flags;
    ULONG DeepestWakeableIdleState;
    ULONG IdleStateCount;
    PO_FX_COMPONENT_IDLE_STATE *IdleStates;
    ULONG ProviderCount;
    PULONG Providers;
} PO_FX_COMPONENT_V2;

typedef struct {
    ULONG Version;
    ULONGLONG Flags;
    VOID (*ComponentActiveConditionCallback)(PVOID, ULONG);
    VOID (*ComponentIdleConditionCallback)(PVOID, ULONG);
    VOID (*ComponentIdleStateCallback)(PVOID, ULONG, ULONG);
    VOID (*DevicePowerRequiredCallback)(PVOID);
    VOID (*DevicePowerNotRequiredCallback)(PVOID);
    NTSTATUS (*PowerControlCallback)(PVOID, const UKE_ARB_GUID *, PVOID, SIZE_T, PVOID, SIZE_T, PSIZE_T);
    VOID (*DirectedPowerUpCallback)(PVOID, ULONG);
    VOID (*DirectedPowerDownCallback)(PVOID, ULONG);
    ULONG DirectedFxTimeoutInSeconds;
    PVOID DeviceContext;
    ULONG ComponentCount;
    PO_FX_COMPONENT_V2 Components[1];
} PO_FX_DEVICE_V3;

_Static_assert(sizeof(PO_FX_COMPONENT_IDLE_STATE) == 24, "PoFx idle state ABI");
_Static_assert(sizeof(PO_FX_COMPONENT_V2) == 56 && offsetof(PO_FX_COMPONENT_V2, IdleStates) == 32, "PoFx component ABI");
_Static_assert(sizeof(PO_FX_DEVICE_V3) == 160 && offsetof(PO_FX_DEVICE_V3, DirectedPowerUpCallback) == 64 &&
               offsetof(PO_FX_DEVICE_V3, DeviceContext) == 88 && offsetof(PO_FX_DEVICE_V3, Components) == 104,
               "PoFx device ABI");

DLLIMPORT NTSTATUS NTAPI PoFxRegisterDevice(PDEVICE_OBJECT, PO_FX_DEVICE_V3 *, POHANDLE *);
DLLIMPORT VOID NTAPI PoFxStartDevicePowerManagement(POHANDLE);
DLLIMPORT VOID NTAPI PoFxUnregisterDevice(POHANDLE);
DLLIMPORT VOID NTAPI PoFxActivateComponent(POHANDLE, ULONG, ULONG);
DLLIMPORT VOID NTAPI PoFxIdleComponent(POHANDLE, ULONG, ULONG);
DLLIMPORT VOID NTAPI PoFxCompleteIdleCondition(POHANDLE, ULONG);
DLLIMPORT VOID NTAPI PoFxCompleteIdleState(POHANDLE, ULONG);
DLLIMPORT VOID NTAPI PoFxCompleteDevicePowerNotRequired(POHANDLE);
DLLIMPORT VOID NTAPI PoFxCompleteDirectedPowerDown(POHANDLE);
DLLIMPORT VOID NTAPI PoFxReportDevicePoweredOn(POHANDLE);
