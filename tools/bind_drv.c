/*
 * bind_drv.c - Pure kernel32-only static import ARM64 SetupAPI/CfgMgr32 helper.
 * Binds a signed kernel service to a PnP instance and starts it cleanly.
 * Usage: bind_drv.exe <InstanceId> <ServiceName>
 */
#include <stdint.h>
#include <stddef.h>

typedef uint32_t DWORD, ULONG, UINT32, CONFIGRET, DEVINST;
typedef uint16_t WCHAR;
typedef int32_t  BOOL;
typedef void    *HANDLE, *HDEVINFO, *LPVOID;
#define WINAPI
#define DLLIMPORT __declspec(dllimport)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

typedef struct _GUID { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
typedef struct _SP_DEVINFO_DATA {
    DWORD cbSize;
    GUID  ClassGuid;
    DWORD DevInst;
    uintptr_t Reserved;
} SP_DEVINFO_DATA;

DLLIMPORT WCHAR  *WINAPI GetCommandLineW(void);
DLLIMPORT HANDLE  WINAPI CreateFileW(const WCHAR *, DWORD, DWORD, LPVOID, DWORD, DWORD, HANDLE);
DLLIMPORT BOOL    WINAPI WriteFile(HANDLE, const void *, DWORD, DWORD *, LPVOID);
DLLIMPORT BOOL    WINAPI CloseHandle(HANDLE);
DLLIMPORT HANDLE  WINAPI LoadLibraryW(const WCHAR *);
DLLIMPORT void   *WINAPI GetProcAddress(HANDLE, const char *);
DLLIMPORT DWORD   WINAPI GetLastError(void);
DLLIMPORT void    WINAPI ExitProcess(UINT32);

typedef HDEVINFO  (*PFN_CreateList)(const GUID *, HANDLE);
typedef BOOL      (*PFN_OpenDev)(HDEVINFO, const WCHAR *, HANDLE, DWORD, SP_DEVINFO_DATA *);
typedef BOOL      (*PFN_SetProp)(HDEVINFO, SP_DEVINFO_DATA *, DWORD, const uint8_t *, DWORD);
typedef BOOL      (*PFN_DestroyList)(HDEVINFO);
typedef CONFIGRET (*PFN_Locate)(DEVINST *, WCHAR *, ULONG);
typedef CONFIGRET (*PFN_DevOp)(DEVINST, ULONG);

static char g_buf[2048];
static size_t g_n = 0;
static void lg_s(const char *s) { while (*s && g_n + 1 < sizeof(g_buf)) g_buf[g_n++] = *s++; }
static void lg_w(const WCHAR *w) { while (*w && g_n + 1 < sizeof(g_buf)) g_buf[g_n++] = (char)(*w++ & 0x7F); }
static void lg_x(uint32_t v) {
    static const char hx[] = "0123456789ABCDEF";
    lg_s("0x");
    for (int i = 7; i >= 0 && g_n + 1 < sizeof(g_buf); i--) g_buf[g_n++] = hx[(v >> (i * 4)) & 0xF];
}

static const WCHAR *read_arg(const WCHAR *p, WCHAR *dst, size_t cap) {
    while (*p == L' ' || *p == L'\t') p++;
    size_t i = 0;
    if (*p == L'"') {
        p++;
        while (*p && *p != L'"' && i + 1 < cap) dst[i++] = *p++;
        if (*p == L'"') p++;
    } else {
        while (*p && *p != L' ' && *p != L'\t' && i + 1 < cap) dst[i++] = *p++;
    }
    dst[i] = 0;
    return p;
}

void mainCRTStartup(void) {
    WCHAR prog[260], inst[260], svc[128];
    const WCHAR *p = GetCommandLineW();
    p = read_arg(p, prog, 260);
    p = read_arg(p, inst, 260);
    p = read_arg(p, svc, 128);

    lg_s("BIND inst="); lg_w(inst); lg_s(" svc="); lg_w(svc); lg_s("\r\n");

    HANDLE hSetup = LoadLibraryW(L"setupapi.dll");
    HANDLE hCm    = LoadLibraryW(L"cfgmgr32.dll");
    lg_s("DLL setup="); lg_x(hSetup ? 1U : 0U); lg_s(" cm="); lg_x(hCm ? 1U : 0U); lg_s("\r\n");

    if (hSetup && hCm && inst[0] && svc[0]) {
        PFN_CreateList  pCreate = (PFN_CreateList)GetProcAddress(hSetup, "SetupDiCreateDeviceInfoList");
        PFN_OpenDev     pOpen   = (PFN_OpenDev)GetProcAddress(hSetup, "SetupDiOpenDeviceInfoW");
        PFN_SetProp     pSet    = (PFN_SetProp)GetProcAddress(hSetup, "SetupDiSetDeviceRegistryPropertyW");
        PFN_DestroyList pDest   = (PFN_DestroyList)GetProcAddress(hSetup, "SetupDiDestroyDeviceInfoList");
        PFN_Locate      pLoc    = (PFN_Locate)GetProcAddress(hCm, "CM_Locate_DevNodeW");
        PFN_DevOp       pDis    = (PFN_DevOp)GetProcAddress(hCm, "CM_Disable_DevNode");
        PFN_DevOp       pEn     = (PFN_DevOp)GetProcAddress(hCm, "CM_Enable_DevNode");
        PFN_DevOp       pReen   = (PFN_DevOp)GetProcAddress(hCm, "CM_Reenumerate_DevNode");
        PFN_DevOp       pSetDn  = (PFN_DevOp)GetProcAddress(hCm, "CM_Setup_DevNode");

        if (pCreate && pOpen && pSet && pDest) {
            HDEVINFO hdi = pCreate(NULL, NULL);
            SP_DEVINFO_DATA did;
            for (size_t i = 0; i < sizeof(did); i++) ((uint8_t *)&did)[i] = 0;
            did.cbSize = sizeof(did);
            BOOL o1 = (hdi != INVALID_HANDLE_VALUE) && pOpen(hdi, inst, NULL, 0, &did);
            lg_s("OPEN ok="); lg_x(o1 ? 1U : 0U); lg_s(" err="); lg_x(o1 ? 0U : GetLastError()); lg_s("\r\n");
            if (o1) {
                DWORD sb = 0; while (svc[sb / 2U]) sb += 2U; sb += 2U;
                BOOL o2 = pSet(hdi, &did, 4U /* SPDRP_SERVICE */, (const uint8_t *)svc, sb);
                DWORD zero = 0U;
                BOOL o3 = pSet(hdi, &did, 0x0AU /* SPDRP_CONFIGFLAGS */, (const uint8_t *)&zero, sizeof(zero));
                lg_s("SETSVC ok="); lg_x(o2 ? 1U : 0U); lg_s(" cfg0="); lg_x(o3 ? 1U : 0U);
                lg_s(" err="); lg_x(o2 ? 0U : GetLastError()); lg_s("\r\n");
                CONFIGRET r1 = pDis ? pDis(did.DevInst, 0) : 0xFFU;
                CONFIGRET r2 = pEn  ? pEn(did.DevInst, 0)  : 0xFFU;
                CONFIGRET r3 = pSetDn ? pSetDn(did.DevInst, 0) : 0xFFU;
                DEVINST root = 0;
                if (pLoc && pReen && pLoc(&root, NULL, 0) == 0) (void)pReen(root, 0);
                lg_s("CM dis="); lg_x(r1); lg_s(" en="); lg_x(r2); lg_s(" setup="); lg_x(r3); lg_s("\r\n");
            }
            if (hdi != INVALID_HANDLE_VALUE) pDest(hdi);
        }
    }

    HANDLE f = CreateFileW(L"D:\\WinShengDiag\\bind_drv.log", 0x00000004U /* FILE_APPEND_DATA */, 3U, NULL, 4U /* OPEN_ALWAYS */, 0x80U, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, g_buf, (DWORD)g_n, &wr, NULL);
        CloseHandle(f);
    }
    ExitProcess(0);
}
