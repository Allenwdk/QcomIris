/* SPDX-License-Identifier: MIT */
#pragma once
/*
 * Freestanding WDM client bridge from QcomIris.sys to uke-soc-arb.sys.
 * Matches uke-woa-repository/drivers/common/include/uke/soc_arb_if.h byte-for-byte
 * without needing WDK <ntddk.h> so Clang --target=aarch64-pc-windows-msvc compiles cleanly.
 */

#include "win_nt_min.h"

#ifndef IRP_MN_QUERY_INTERFACE
#define IRP_MN_QUERY_INTERFACE 0x08U
#endif

#ifndef UKE_SOC_ARB_INTERFACE_VERSION
#define UKE_SOC_ARB_INTERFACE_VERSION 1U
#endif

typedef PVOID   PFILE_OBJECT;
typedef PWCHAR  PZZWSTR;
typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint64_t UINT64, *PUINT64;
typedef ULONG   *PUINT32;
typedef UINT8   *PUINT8;

typedef struct _UKE_ARB_GUID {
    ULONG  Data1;
    USHORT Data2;
    USHORT Data3;
    UCHAR  Data4[8];
} UKE_ARB_GUID;
_Static_assert(sizeof(UKE_ARB_GUID) == 16, "GUID size");

typedef VOID (*PINTERFACE_REFERENCE_FN)(PVOID Context);
typedef VOID (*PINTERFACE_DEREFERENCE_FN)(PVOID Context);

typedef struct _UKE_WDK_INTERFACE {
    USHORT                    Size;
    USHORT                    Version;
    PVOID                     Context;
    PINTERFACE_REFERENCE_FN   InterfaceReference;
    PINTERFACE_DEREFERENCE_FN InterfaceDereference;
} UKE_WDK_INTERFACE;
_Static_assert(sizeof(UKE_WDK_INTERFACE) == 32, "WDK INTERFACE size on ARM64");

typedef struct _UKE_QUERY_INTERFACE_PARAMS {
    const UKE_ARB_GUID *InterfaceType;
    USHORT              Size;
    USHORT              Version;
    USHORT              Pad[2];
    PVOID               Interface;
    PVOID               InterfaceSpecificData;
} UKE_QUERY_INTERFACE_PARAMS;
_Static_assert(sizeof(UKE_QUERY_INTERFACE_PARAMS) == 32, "WDK QueryInterface params size");
_Static_assert(sizeof(IO_STACK_LOCATION) == 72, "IO_STACK_LOCATION size must match WDK");

typedef UINT32 UKE_ARB_CLIENT_HANDLE;
typedef UINT32 UKE_ARB_SMMU_HANDLE;

typedef enum _UKE_SMMU_TRANS_MODE {
    UKE_SMMU_MODE_BYPASS_S1_OFF = 0,
    UKE_SMMU_MODE_STAGE1_LPAE   = 1
} UKE_SMMU_TRANS_MODE;
_Static_assert(sizeof(UKE_SMMU_TRANS_MODE) == 4, "UKE_SMMU_TRANS_MODE size");

typedef struct _UKE_ARB_SMMU_REQ {
    UINT16              Sid;
    UINT16              SidMask;
    UKE_SMMU_TRANS_MODE TransMode;
    UINT64              IovaBase;
    UINT64              IovaSize;
    UINT32              CbarAttr;
    UINT32              MairAttr;
    UINT32              TlbDomain;
    UINT8               AllowShare;
    UINT8               PreferCbHint;
    UINT8               AllowReuseExisting;
    UINT8               Reserved;
} UKE_ARB_SMMU_REQ;
_Static_assert(sizeof(UKE_ARB_SMMU_REQ) == 40, "UKE_ARB_SMMU_REQ ABI size");

typedef struct _UKE_ARB_SMMU_GRANT {
    UKE_ARB_SMMU_HANDLE Handle;
    UINT32              SmrIdx;
    UINT32              CbIdx;
    UINT64              CbPhysBase;
    UINT8               Shared;
    UINT8               Reserved[3];
} UKE_ARB_SMMU_GRANT;
_Static_assert(sizeof(UKE_ARB_SMMU_GRANT) == 32, "UKE_ARB_SMMU_GRANT ABI size");

typedef struct _UKE_ARB_VRM_VOTE  UKE_ARB_VRM_VOTE;
typedef struct _UKE_ARB_DIAG_STATS UKE_ARB_DIAG_STATS;

typedef NTSTATUS (*PFN_UKE_ARB_REGISTER_CLIENT)(
    PVOID Context, const UKE_ARB_GUID *ClientGuid, const char *ClientName,
    UINT32 RequestedVersion, UKE_ARB_CLIENT_HANDLE *OutClient);
typedef NTSTATUS (*PFN_UKE_ARB_UNREGISTER_CLIENT)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, BOOLEAN DmaConfirmedStopped);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_VRM)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, const UKE_ARB_VRM_VOTE *Vote);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_ARC)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, const char *ArcName, UINT32 MinVlvl);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_BCM)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, const char *BcmName, UINT32 VoteX, UINT32 VoteY);
typedef NTSTATUS (*PFN_UKE_ARB_CMDDB_LOOKUP)(
    PVOID Context, const char *Name, PUINT32 OutAddr, PUINT32 OutSlvId);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_VRM_BY_ADDR)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UINT32 CmdDbAddr,
    UINT32 VoltageMv, UINT8 HasMode, UINT8 Mode, UINT8 Enable);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_ARC_HLVL_BY_ADDR)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UINT32 CmdDbAddr, UINT32 MinHlvl);
typedef NTSTATUS (*PFN_UKE_ARB_VOTE_BCM_BY_ADDR)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UINT32 CmdDbAddr, UINT32 VoteX, UINT32 VoteY);
typedef NTSTATUS (*PFN_UKE_ARB_SMMU_ACQUIRE)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, const UKE_ARB_SMMU_REQ *Req,
    UKE_ARB_SMMU_GRANT *OutGrant);
typedef NTSTATUS (*PFN_UKE_ARB_SMMU_BIND_EXTRA_SID)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UKE_ARB_SMMU_HANDLE PrimaryHandle,
    UINT16 ExtraSid, UINT16 ExtraSidMask, PUINT32 OutExtraSmrIdx);
typedef NTSTATUS (*PFN_UKE_ARB_SMMU_RELEASE)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UKE_ARB_SMMU_HANDLE SmmuHandle,
    BOOLEAN DmaConfirmedStopped, UINT64 QuarantinedBytesIfUnstopped);
typedef NTSTATUS (*PFN_UKE_ARB_SMMU_TLBI_SYNC)(
    PVOID Context, UKE_ARB_CLIENT_HANDLE Client, UKE_ARB_SMMU_HANDLE SmmuHandle);
typedef PVOID PFN_UKE_ARB_OPAQUE;

typedef struct _UKE_SOC_ARB_INTERFACE {
    UKE_WDK_INTERFACE                InterfaceHeader;
    PFN_UKE_ARB_REGISTER_CLIENT      RegisterClient;
    PFN_UKE_ARB_UNREGISTER_CLIENT    UnregisterClient;
    PFN_UKE_ARB_VOTE_VRM             VoteVrm;
    PFN_UKE_ARB_VOTE_ARC             VoteArc;
    PFN_UKE_ARB_VOTE_BCM             VoteBcm;
    PFN_UKE_ARB_CMDDB_LOOKUP         CmdDbLookup;
    PFN_UKE_ARB_VOTE_VRM_BY_ADDR     VoteVrmByAddr;
    PFN_UKE_ARB_VOTE_ARC_HLVL_BY_ADDR VoteArcHlvlByAddr;
    PFN_UKE_ARB_VOTE_BCM_BY_ADDR     VoteBcmByAddr;
    PFN_UKE_ARB_SMMU_ACQUIRE         SmmuAcquire;
    PFN_UKE_ARB_SMMU_BIND_EXTRA_SID  SmmuBindExtraSid;
    PFN_UKE_ARB_SMMU_RELEASE         SmmuRelease;
    PFN_UKE_ARB_SMMU_TLBI_SYNC       SmmuTlbiSync;
    PFN_UKE_ARB_OPAQUE               ClkVote;
    PFN_UKE_ARB_OPAQUE               QmpSend;
    PFN_UKE_ARB_OPAQUE               Tcsr3Lock;
    PFN_UKE_ARB_OPAQUE               Tcsr3Unlock;
    PFN_UKE_ARB_OPAQUE               GetStats;
} UKE_SOC_ARB_INTERFACE;
_Static_assert(sizeof(UKE_SOC_ARB_INTERFACE) == 176, "UKE_SOC_ARB_INTERFACE ABI size");

DLLIMPORT NTSTATUS NTAPI IoGetDeviceInterfaces(
    const UKE_ARB_GUID *InterfaceClassGuid, PDEVICE_OBJECT PhysicalDeviceObject,
    ULONG Flags, PZZWSTR *SymbolicLinkList);
DLLIMPORT NTSTATUS NTAPI IoGetDeviceObjectPointer(
    PUNICODE_STRING ObjectName, ULONG DesiredAccess,
    PFILE_OBJECT *FileObject, PDEVICE_OBJECT *DeviceObject);
DLLIMPORT PIRP NTAPI IoBuildSynchronousFsdRequest(
    ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER StartingOffset, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
DLLIMPORT VOID NTAPI ExFreePool(PVOID P);

static const UKE_ARB_GUID UKE_BRIDGE_DEVIF_SOC_ARB_GUID = {
    0x554B4501U, 0x534FU, 0x4341U, { 0x52U, 0x42U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U }
};
static const UKE_ARB_GUID UKE_BRIDGE_SOC_ARB_IF_GUID = {
    0x554B4501U, 0x534FU, 0x4341U, { 0x52U, 0x42U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x10U }
};
static const UKE_ARB_GUID UKE_BRIDGE_CLIENT_IRIS_GUID = {
    0x554B4502U, 0x4952U, 0x4953U, { 0x33U, 0x30U, 0x56U, 0x50U, 0x55U, 0x00U, 0x00U, 0x01U }
};

typedef struct _UKE_ARB_BRIDGE {
    PFILE_OBJECT          FileObj;
    PDEVICE_OBJECT        TargetDevObj;
    UKE_SOC_ARB_INTERFACE If;
    UKE_ARB_CLIENT_HANDLE ClientHandle;
    BOOLEAN               Connected;
} UKE_ARB_BRIDGE;

static inline NTSTATUS UkeArbBridgeQueryIf(PDEVICE_OBJECT TargetDev, UKE_SOC_ARB_INTERFACE *OutIf) {
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, TargetDev, NULL, 0U, NULL, &ev, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sp = irp->Tail.CurrentStackLocation - 1;
    sp->MajorFunction = IRP_MJ_PNP;
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    UKE_QUERY_INTERFACE_PARAMS *qi = (UKE_QUERY_INTERFACE_PARAMS *)&sp->Parameters.Others;
    qi->InterfaceType         = &UKE_BRIDGE_SOC_ARB_IF_GUID;
    qi->Size                  = (USHORT)sizeof(*OutIf);
    qi->Version               = (USHORT)UKE_SOC_ARB_INTERFACE_VERSION;
    qi->Interface             = OutIf;
    qi->InterfaceSpecificData = NULL;

    NTSTATUS st = IoCallDriver(TargetDev, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    return st;
}

static inline NTSTATUS UkeArbBridgeConnect(UKE_ARB_BRIDGE *B, ULONG MaxWaitMs) {
    ULONG waited = 0U;
    for (;;) {
        PZZWSTR symList = NULL;
        UNICODE_STRING symName;
        NTSTATUS st = IoGetDeviceInterfaces(&UKE_BRIDGE_DEVIF_SOC_ARB_GUID, NULL, 0U, &symList);
        if (NT_SUCCESS(st) && symList && symList[0] != L'\0') {
            RtlInitUnicodeString(&symName, symList);
            st = IoGetDeviceObjectPointer(&symName, FILE_READ_DATA | FILE_WRITE_DATA, &B->FileObj, &B->TargetDevObj);
            ExFreePool(symList);
            if (NT_SUCCESS(st)) {
                for (size_t i = 0; i < sizeof(B->If); i++) ((uint8_t *)&B->If)[i] = 0;
                st = UkeArbBridgeQueryIf(B->TargetDevObj, &B->If);
                if (NT_SUCCESS(st) && B->If.RegisterClient && B->If.SmmuAcquire && B->If.VoteArc && B->If.VoteBcm) {
                    st = B->If.RegisterClient(B->If.InterfaceHeader.Context, &UKE_BRIDGE_CLIENT_IRIS_GUID,
                                              "QcomIris", UKE_SOC_ARB_INTERFACE_VERSION, &B->ClientHandle);
                    if (NT_SUCCESS(st)) {
                        B->Connected = TRUE;
                        return STATUS_SUCCESS;
                    }
                    if (B->If.InterfaceHeader.InterfaceDereference) {
                        B->If.InterfaceHeader.InterfaceDereference(B->If.InterfaceHeader.Context);
                    }
                }
                ObDereferenceObject(B->FileObj);
                B->FileObj = NULL;
                B->TargetDevObj = NULL;
                if (!NT_SUCCESS(st)) return st;
            }
        } else if (symList) {
            ExFreePool(symList);
        }

        if (waited >= MaxWaitMs) return STATUS_DEVICE_NOT_READY;
        LARGE_INTEGER delay;
        delay.QuadPart = -100000LL; /* 10 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
        waited += 10U;
    }
}

static inline void UkeArbBridgeDisconnect(UKE_ARB_BRIDGE *B, BOOLEAN DmaStopped) {
    if (!B || !B->Connected) return;
    if (B->If.UnregisterClient && B->ClientHandle != 0U) {
        (void)B->If.UnregisterClient(B->If.InterfaceHeader.Context, B->ClientHandle, DmaStopped);
    }
    if (B->If.InterfaceHeader.InterfaceDereference) {
        B->If.InterfaceHeader.InterfaceDereference(B->If.InterfaceHeader.Context);
    }
    if (B->FileObj) ObDereferenceObject(B->FileObj);
    B->FileObj = NULL;
    B->TargetDevObj = NULL;
    B->ClientHandle = 0U;
    B->Connected = FALSE;
}
