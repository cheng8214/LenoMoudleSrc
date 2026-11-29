/*
 * hw_hw.c -- 硬件层：PnP 枚举取 PCI 身份 + 可选驱动 IOCTL
 *
 * 鲁大师这一层靠自带驱动读 PCI 配置空间（IOCTL_IOPMD_MiscPCIRead）、MSR（IOCTL_RUN_RDMSR）。
 * 不装驱动时，PCI 的 VEN/DEV/SUBSYS/REV 仍能从 PnP 拿到（SetupAPI 的 SPDRP_HARDWAREID），
 * 精度足够做型号识别；MSR（TjMax）必须有驱动，所以做成可选钩子：
 * 内部 HwSetHardwareDevice(L"\\\\.\\hwcore") 并放好驱动才启用，否则自动跳过。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"

/* 自研驱动的 IOCTL 契约（与 hwcore 驱动侧约定，非鲁大师的 IOCTL 编号） */
#define HWCORE_DEV_TYPE 0x8A00
#define IOCTL_HWCORE_READMSR \
    CTL_CODE(HWCORE_DEV_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct { ULONG Msr; } HWCORE_MSR_IN;
typedef struct { ULONG64 Value; } HWCORE_MSR_OUT;

static const GUID GUID_DEVCLASS_DISPLAY_ =
    { 0x4d36e968, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
static const GUID GUID_DEVCLASS_NET_ =
    { 0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
static const GUID GUID_DEVCLASS_MEDIA_ =
    { 0x4d36e96c, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

/* 从 "PCI\VEN_10DE&DEV_2D04&SUBSYS_41BC1458&REV_A1" 里抠四个字段 */
static void ParsePciId(const wchar_t *id, HW_HW *hw)
{
    const wchar_t *p;
    if ((p = wcsstr(id, L"VEN_")) != NULL) HW_SafeCopy(hw->gpuVen, 8, p + 4);
    if ((p = wcsstr(id, L"DEV_")) != NULL) HW_SafeCopy(hw->gpuDev, 8, p + 4);
    if ((p = wcsstr(id, L"SUBSYS_")) != NULL) HW_SafeCopy(hw->gpuSub, 12, p + 7);
    if ((p = wcsstr(id, L"REV_")) != NULL) HW_SafeCopy(hw->gpuRev, 8, p + 4);
    /* 截断到 '&' 或结束 */
    wchar_t *fields[4] = { hw->gpuVen, hw->gpuDev, hw->gpuSub, hw->gpuRev };
    for (int i = 0; i < 4; i++) {
        wchar_t *amp = wcschr(fields[i], L'&');
        if (amp) *amp = 0;
    }
}

static void CollectDisplay(HW_HW *hw)
{
    HDEVINFO hi = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY_, NULL, NULL, DIGCF_PRESENT);
    if (hi == INVALID_HANDLE_VALUE) return;
    SP_DEVINFO_DATA d; d.cbSize = sizeof(d);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hi, i, &d); i++) {
        wchar_t desc[300] = L"", nm[200] = L"";
        if (!SetupDiGetDeviceRegistryPropertyW(hi, &d, SPDRP_DEVICEDESC, NULL,
                                               (PBYTE)desc, sizeof(desc), NULL)) continue;
        if (!HW_ParseInfDesc(desc, nm, 200)) continue;
        if (wcsstr(nm, L"Basic Display") || wcsstr(nm, L"基本显示")) continue;

        wchar_t hid[400] = L"";
        SetupDiGetDeviceRegistryPropertyW(hi, &d, SPDRP_HARDWAREID, NULL,
                                          (PBYTE)hid, sizeof(hid), NULL);

        /* 显存：类键下的值 HardwareInformation.qwMemorySize */
        unsigned long long vram = 0;
        wchar_t drv[300] = L"";
        if (SetupDiGetDeviceRegistryPropertyW(hi, &d, SPDRP_DRIVER, NULL,
                                              (PBYTE)drv, sizeof(drv), NULL) && drv[0]) {
            wchar_t key[420];
            swprintf(key, 420, L"SYSTEM\\CurrentControlSet\\Control\\Class\\%s", drv);
            HKEY kv;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_READ, &kv) == ERROR_SUCCESS) {
                DWORD type = 0, sz = sizeof(vram);
                if (RegQueryValueExW(kv, L"HardwareInformation.qwMemorySize", NULL, &type,
                                     (LPBYTE)&vram, &sz) != ERROR_SUCCESS || vram == 0) {
                    DWORD dw = 0; sz = sizeof(dw); vram = 0;
                    if (RegQueryValueExW(kv, L"HardwareInformation.MemorySize", NULL, &type,
                                         (LPBYTE)&dw, &sz) == ERROR_SUCCESS && type == REG_DWORD)
                        vram = dw;
                }
                RegCloseKey(kv);
            }
        }

        if (!hw->gpuFound || vram > hw->gpuVram) {
            hw->gpuFound = TRUE;
            HW_SafeCopy(hw->gpuName, 160, nm);
            HW_SafeCopy(hw->gpuPnpId, 160, hid);
            hw->gpuVram = vram;
            ZeroMemory(hw->gpuVen, sizeof(hw->gpuVen));
            ZeroMemory(hw->gpuDev, sizeof(hw->gpuDev));
            ZeroMemory(hw->gpuSub, sizeof(hw->gpuSub));
            ZeroMemory(hw->gpuRev, sizeof(hw->gpuRev));
            if (hid[0]) ParsePciId(hid, hw);
        }
    }
    SetupDiDestroyDeviceInfoList(hi);
}

static void CollectNetAudio(HW_HW *hw)
{
    /* 网卡：跳过虚拟设备；有 Wi-Fi/以太网字样的优先 */
    HDEVINFO hi = SetupDiGetClassDevsW(&GUID_DEVCLASS_NET_, NULL, NULL, DIGCF_PRESENT);
    if (hi != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA d; d.cbSize = sizeof(d);
        for (DWORD i = 0; SetupDiEnumDeviceInfo(hi, i, &d); i++) {
            wchar_t desc[200] = L"";
            if (!SetupDiGetDeviceRegistryPropertyW(hi, &d, SPDRP_DEVICEDESC, NULL,
                                                   (PBYTE)desc, sizeof(desc), NULL)) continue;
            HW_Trim(desc);
            if (!desc[0]) continue;
            if (wcsstr(desc, L"Virtual") || wcsstr(desc, L"虚拟") ||
                wcsstr(desc, L"WAN")     || wcsstr(desc, L"Loopback") ||
                wcsstr(desc, L"TAP-")    || wcsstr(desc, L"Hyper-V")) continue;
            if (!hw->netName[0]) {
                HW_SafeCopy(hw->netName, 160, desc);
                hw->netFound = TRUE;
            }
            if (wcsstr(desc, L"Wi-Fi") || wcsstr(desc, L"Wireless") ||
                wcsstr(desc, L"Ethernet") || wcsstr(desc, L"以太网") || wcsstr(desc, L"无线")) {
                HW_SafeCopy(hw->netName, 160, desc);
                hw->netFound = TRUE;
                break;
            }
        }
        SetupDiDestroyDeviceInfoList(hi);
    }

    /* 声卡：Realtek/HD Audio 优先，虚拟声卡排最后 */
    hi = SetupDiGetClassDevsW(&GUID_DEVCLASS_MEDIA_, NULL, NULL, DIGCF_PRESENT);
    if (hi != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA d; d.cbSize = sizeof(d);
        int bestScore = -1;
        for (DWORD i = 0; SetupDiEnumDeviceInfo(hi, i, &d); i++) {
            wchar_t desc[200] = L"";
            if (!SetupDiGetDeviceRegistryPropertyW(hi, &d, SPDRP_DEVICEDESC, NULL,
                                                   (PBYTE)desc, sizeof(desc), NULL)) continue;
            HW_Trim(desc);
            if (!desc[0]) continue;
            int score;
            if (wcsstr(desc, L"Realtek") || wcsstr(desc, L"瑞昱"))                  score = 100;
            else if (wcsstr(desc, L"Virtual") || wcsstr(desc, L"虚拟"))             score = 1;
            else if (wcsstr(desc, L"High Definition") || wcsstr(desc, L"高清晰度")) score = 50;
            else                                                                   score = 10;
            if (score > bestScore) {
                bestScore = score;
                HW_SafeCopy(hw->audioName, 160, desc);
                hw->audioFound = TRUE;
            }
        }
        SetupDiDestroyDeviceInfoList(hi);
    }
}

/* 可选驱动：读 TjMax（MSR 0x1A2），验证驱动确实可用 */
static void CollectDriver(HW_HW *hw)
{
    if (!g_hwDevicePath[0]) return;
    HANDLE h = CreateFileW(g_hwDevicePath, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    HWCORE_MSR_IN in; HWCORE_MSR_OUT out; DWORD ret = 0;
    in.Msr = 0x1A2;                       /* IA32_TEMPERATURE_TARGET */
    if (DeviceIoControl(h, IOCTL_HWCORE_READMSR, &in, sizeof(in), &out, sizeof(out), &ret, NULL)) {
        hw->driverOk = TRUE;
        hw->cpuTjMax = (int)((out.Value >> 16) & 0xFF);   /* TjMax 在 bit16..23 */
    }
    CloseHandle(h);
}

void HwHwCollect(HW_HW *hw)
{
    ZeroMemory(hw, sizeof(*hw));
    CollectDisplay(hw);
    CollectNetAudio(hw);
    CollectDriver(hw);
    hw->ok = hw->gpuFound || hw->netFound || hw->audioFound;
}