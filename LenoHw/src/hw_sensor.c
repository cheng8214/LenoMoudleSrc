/*
 * hw_sensor.c -- 传感器接口：每个硬件一个函数，轻量、可高频轮询
 *
 * 与静态信息严格分离：这里不做 SMBIOS/WMI 全量采集，只碰一条通道。
 * 返回约定：0=成功，-1=该硬件/通道不支持，-2=参数非法。
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wbemcli.h>
#include <winioctl.h>
#include <stdio.h>
#include "hwcore.h"
#include "hw_internal.h"

/* GUID 自备，不依赖 wbemuuid.lib（与 hw_wmi.c 同一做法） */
static const CLSID CLSID_WbemLocator_S =
    { 0x4590f811, 0x1d3a, 0x11d0, { 0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 } };
static const IID IID_IWbemLocator_S =
    { 0xdc12a687, 0x737f, 0x11cf, { 0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 } };

/* CPU 温度：Windows 没有免驱动的核心温度通道。
 * 这里读 ACPI thermal zone（root\WMI:MSAcpi_ThermalZoneTemperature，单位 0.1K）；
 * 多 zone 时取最高值。驱动级 MSR 0x19C 需要签名驱动，不在通用实现内。 */
static int CpuTempByWmi(double *celsius)
{
    IWbemLocator *loc = NULL;
    IWbemServices *svc = NULL;
    IEnumWbemClassObject *it = NULL;
    BSTR ns = NULL, wql = NULL, lang = NULL, prop = NULL;
    double best = -1.0;
    HRESULT hr;
    BOOL com = FALSE;

    if (!celsius) return -2;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) com = TRUE;
    else if (hr != RPC_E_CHANGED_MODE) return -1;

    hr = CoCreateInstance(&CLSID_WbemLocator_S, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWbemLocator_S, (void **)&loc);
    if (FAILED(hr) || !loc) goto done;

    {
        wchar_t nsbuf[24];
        swprintf(nsbuf, 24, L"ROOT%cWMI", 92);
        ns = SysAllocString(nsbuf);
    }
    hr = loc->lpVtbl->ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &svc);
    if (FAILED(hr) || !svc) goto done;

    hr = CoSetProxyBlanket((IUnknown *)svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);
    (void)hr;

    lang = SysAllocString(L"WQL");
    wql  = SysAllocString(L"SELECT CurrentTemperature FROM MSAcpi_ThermalZoneTemperature");
    prop = SysAllocString(L"CurrentTemperature");
    hr = svc->lpVtbl->ExecQuery(svc, lang, wql,
                                WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                NULL, &it);
    if (FAILED(hr) || !it) goto done;

    for (;;) {
        IWbemClassObject *o = NULL;
        ULONG got = 0;
        VARIANT vr;
        hr = it->lpVtbl->Next(it, WBEM_INFINITE, 1, &o, &got);
        if (FAILED(hr) || !got || !o) break;
        VariantInit(&vr);
        if (SUCCEEDED(o->lpVtbl->Get(o, prop, 0, &vr, NULL, NULL)) && vr.vt == VT_I4) {
            double t = (double)vr.lVal / 10.0 - 273.15;
            if (t > best) best = t;
        }
        VariantClear(&vr);
        o->lpVtbl->Release(o);
    }

done:
    if (it)   it->lpVtbl->Release(it);
    if (svc)  svc->lpVtbl->Release(svc);
    if (loc)  loc->lpVtbl->Release(loc);
    if (ns)   SysFreeString(ns);
    if (wql)  SysFreeString(wql);
    if (lang) SysFreeString(lang);
    if (prop) SysFreeString(prop);
    if (com)  CoUninitialize();

    if (best < 0) return -1;
    *celsius = best;
    return 0;
}

/* ---------------- CPU 温度：优先 WinRing0 MSR（真实 DTS），失败退 ACPI ----------------
 * 驱动协议来自图吧自带 WinRing0x64.sys 反汇编：
 *   设备 \Device\WinRing0_1_1_1 -> 用户态 \.\WinRing0_1_1_1
 *   IOCTL 0x9C402084 = OLS_READ_MSR（入 DWORD 索引，出 8 字节 eax/edx）
 *   0x9C402000 返回 0x04010101（驱动版本 1.1.1.4），用于确认通道可用
 * 实测：TjMax(0x1A2)=100℃，DTS(0x19C) offset 52..58 → 核心 42~48℃，
 *       而 ACPI thermal zone 只有 27.9℃（不是核心温度）。
 */
#define HW_IOCTL_OLS_READ_MSR   0x9C402084   /* 图吧 WinRing0 1.1.1.4 的读 MSR */

/* 自有签名驱动 HwRing0（D:\HwCore\drv）：协议结构与 WinRing0 一致，但设备名/IOCTL 自定。
 * 优先用它，其次是图吧的 WinRing0，都没有就退回 ACPI thermal zone。 */
#define HW_IOCTL_HWR0_READ_MSR  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS)

static HANDLE g_hwr0 = INVALID_HANDLE_VALUE;
static BOOL   g_hwr0Tried = FALSE;

static HANDLE HwRing0Open(void)
{
    char path[64];

    if (g_hwr0Tried) return g_hwr0;
    g_hwr0Tried = TRUE;
    sprintf(path, "%c%c%c%c%s", 92, 92, 46, 92, "HwRing0_1_0_0");
    g_hwr0 = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    return g_hwr0;
}

static BOOL HwReadMsrHwRing0(DWORD msr, DWORD *eax, DWORD *edx)
{
    HANDLE h = HwRing0Open();
    DWORD in, ret = 0;

    if (h == INVALID_HANDLE_VALUE) return FALSE;
    in = msr;
    *eax = 0;
    *edx = 0;
    return DeviceIoControl(h, HW_IOCTL_HWR0_READ_MSR, &in, (DWORD)sizeof(in),
                           eax, 8, &ret, NULL) ? TRUE : FALSE;
}

#define HW_IOCTL_OLS_READ_MSR   0x9C402084

static HANDLE g_wr0 = INVALID_HANDLE_VALUE;
static BOOL   g_wr0Tried = FALSE;

static HANDLE WinRing0Open(void)
{
    const char *names[3];
    char path[64];
    int i, retry;

    if (g_wr0Tried) return g_wr0;
    g_wr0Tried = TRUE;

    names[0] = "WinRing0_1_1_1";
    names[1] = "WinRing0_1_2_0";
    names[2] = "WinRing0_1_3_0";

    /* 第一轮：服务已装好、设备已在 */
    for (i = 0; i < 3; i++) {
        sprintf(path, "%c%c%c%c%s", 92, 92, 46, 92, names[i]);
        g_wr0 = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (g_wr0 != INVALID_HANDLE_VALUE) return g_wr0;
    }

    /* 第二轮：设备不在 —— 仿图吧工具自己把签名驱动装起来（需管理员，失败不报错） */
    if (HwEnsureService("WinRing0", "WinRing0x64.sys") == 0) {
        for (retry = 0; retry < 10; retry++) {
            Sleep(100);
            for (i = 0; i < 3; i++) {
                sprintf(path, "%c%c%c%c%s", 92, 92, 46, 92, names[i]);
                g_wr0 = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                if (g_wr0 != INVALID_HANDLE_VALUE) return g_wr0;
            }
        }
    }
    return INVALID_HANDLE_VALUE;
}

static BOOL HwReadMsr(DWORD msr, DWORD *eax, DWORD *edx)
{
    HANDLE h = WinRing0Open();
    DWORD in, ret = 0;

    if (h == INVALID_HANDLE_VALUE) return FALSE;
    in = msr;
    *eax = 0;
    *edx = 0;
    return DeviceIoControl(h, HW_IOCTL_OLS_READ_MSR, &in, (DWORD)sizeof(in),
                           eax, 8, &ret, NULL) ? TRUE : FALSE;
}

static BOOL HwReadMsrAny(DWORD msr, DWORD *eax, DWORD *edx)
{
    if (HwReadMsrHwRing0(msr, eax, edx)) return TRUE;
    return HwReadMsr(msr, eax, edx);
}

static int CpuTempByMsr(double *celsius)
{
    DWORD eax = 0, edx = 0, tjmax, off, valid;

    if (!HwReadMsrAny(0x1A2, &eax, &edx)) return -1;
    tjmax = (eax >> 16) & 0xFF;
    if (tjmax < 60 || tjmax > 130) return -1;

    if (!HwReadMsrAny(0x19C, &eax, &edx)) return -1;
    valid = (eax >> 31) & 1;
    off   = (eax >> 16) & 0x7F;
    if (!valid || off == 0 || off > 110) return -1;

    *celsius = (double)((long)tjmax - (long)off);
    return 0;
}

int WINAPI HWCORE_GetCpuTemp(double *celsius)
{
    if (!celsius) return -2;
    if (CpuTempByMsr(celsius) == 0) return 0;   /* WinRing0 MSR：真实核心温度 */
    return CpuTempByWmi(celsius);               /* 回退 ACPI thermal zone */
}

int WINAPI HWCORE_GetGpuCount(int *count)
{
    int n;
    if (!count) return -2;
    n = HwDevGpuCount();
    if (n <= 0) return -1;
    *count = n;
    return 0;
}

int WINAPI HWCORE_GetGpuTemp(int index, double *celsius)
{
    return HwDevGpuTemp(index, celsius);
}

int WINAPI HWCORE_GetGpuLoad(int index, int *percent)
{
    return HwDevGpuLoad(index, percent);
}

int WINAPI HWCORE_GetDiskCount(int *count)
{
    int n;
    if (!count) return -2;
    n = HwDevDiskCount();
    if (n <= 0) return -1;
    *count = n;
    return 0;
}

int WINAPI HWCORE_GetDiskTemp(int index, double *celsius)
{
    return HwDevDiskTemp(index, celsius);
}

int WINAPI HWCORE_GetDiskHealth(int index, int *healthPct, int *powerOnHours)
{
    return HwDevDiskHealth(index, healthPct, powerOnHours);
}

/* ★ 2026-11-29：NVMe 累计写入量（GB） */
int WINAPI HWCORE_GetDiskWrittenGb(int index, double *gb)
{
    return HwDevDiskWrittenGb(index, gb);
}

/* ★ 2026-11-30：单块盘的型号/容量/介质/总线（见 hwcore.h） */
int WINAPI HWCORE_GetDiskDesc(int index, char *buf, int cch,
                              unsigned long long *bytes, int *isSsd, int *busType)
{
    return HwDevDiskDesc(index, buf, cch, bytes, isSsd, busType);
}

/* ★ 2026-11-29：CPU 总占用 / 内存占用 */
int WINAPI HWCORE_GetCpuLoad(int *percent)
{
    return HwDevCpuLoad(percent);
}

int WINAPI HWCORE_GetMemLoad(int *percent)
{
    return HwDevMemLoad(percent);
}

/* ★ 2026-11-29：平台编号（0=Windows 1=Linux 2=macOS 3=其它） */
int WINAPI HWCORE_GetPlatform(void)
{
    return 0;
}

/* ★ 2026-11-29：电池 */
int WINAPI HWCORE_GetBattery(int *percent, int *onAc)
{
    return HwDevBattery(percent, onAc);
}

/* 显卡风扇转速：桌面平台的主板风扇走 SIO/EC（见下方 HWCORE_GetSioFanSpeed），
 * 这里只负责显卡自带风扇（NVAPI tach），不支持时明确返回 -1，不给假数据。 */
int WINAPI HWCORE_GetFanSpeed(int index, int *rpm)
{
    int r = 0;
    if (!rpm || index < 0) return -2;
    if (HwDevGpuFanRpm(index, &r)) { *rpm = r; return 0; }   /* GPU 风扇（NVAPI tach） */
    return -1;
}

/* ---------------- 主板 SIO/EC（Nuvoton NCT6683D/6686D/6687D） ----------------
 * 通道：RWEverything 的 RwDrv.sys（图吧工具箱自带、签名有效、设备可打开）。
 * 读法：EC 空间（base+4 PAGE / base+5 INDEX / base+6 DATA），详见 hw_sio.c。
 * 实测本机（MSI PRO B760M-A / NCT6687D）：7 路温度、16 路风扇。
 */
int WINAPI HWCORE_GetBoardTempCount(int *count)
{
    int n;
    if (!count) return -2;
    n = HwSioBoardTempCount();
    if (n <= 0) return -1;
    *count = n;
    return 0;
}

int WINAPI HWCORE_GetBoardTemp(int index, double *celsius)
{
    return HwSioBoardTemp(index, celsius);
}

/* ★ 2026-11-29：SIO 电压（见 hwcore.h） */
int WINAPI HWCORE_GetSioVoltCount(int *count)
{
    int n = HwSioVoltCount();
    if (n < 0) return -1;
    if (count) *count = n;
    return 0;
}

int WINAPI HWCORE_GetSioVolt(int index, double *volts)
{
    return HwSioVolt(index, volts);
}

/* ★ 2026-11-29：电压通道名编号（见 hwcore.h） */
int WINAPI HWCORE_GetSioVoltNameId(int index)
{
    return HwSioVoltNameId(index);
}

/* ★ 2026-11-30：主板级通道名（LHM 生成的板级表；0 = 有名字） */
int WINAPI HWCORE_GetSioVoltName(int index, char *buf, int cch)
{
    return HwSioVoltName(index, buf, cch);
}

int WINAPI HWCORE_GetSioTempName(int index, char *buf, int cch)
{
    return HwSioTempName(index, buf, cch);
}

int WINAPI HWCORE_GetSioFanName(int index, char *buf, int cch)
{
    return HwSioFanName(index, buf, cch);
}

/* ★ 2026-11-30：诊断 —— 这块板子有没有命中 LHM 的板级表 */
int WINAPI HWCORE_GetSioBoardMatch(char *buf, int cch)
{
    return HwSioBoardMatch(buf, cch);
}

int WINAPI HWCORE_GetSioFanCount(int *count)
{
    int n;
    if (!count) return -2;
    n = HwSioFanCount();
    if (n <= 0) return -1;
    *count = n;
    return 0;
}

int WINAPI HWCORE_GetSioFanSpeed(int index, int *rpm)
{
    return HwSioFanSpeed(index, rpm);
}

int WINAPI HWCORE_GetSioInfo(int *chipId, int *revision, int *basePort)
{
    unsigned int c = 0, r = 0, b = 0;
    if (HwSioChipId(&c, &r, &b) != 0) return -1;
    if (chipId)   *chipId   = (int)c;
    if (revision) *revision = (int)r;
    if (basePort) *basePort = (int)b;
    return 0;
}

/* ★ 2026-11-29：诊断 —— 白名单外的芯片也能报出探测到的 id/rev/端口（见 hwcore.h 说明） */
int WINAPI HWCORE_GetSioRawId(int *chipId, int *revision, int *cfgPort)
{
    unsigned int c = 0, r = 0, p = 0;
    if (HwSioRawInfo(&c, &r, &p) != 0) return -1;
    if (chipId)   *chipId   = (int)c;
    if (revision) *revision = (int)r;
    if (cfgPort)  *cfgPort  = (int)p;
    return 0;
}

/* ★ 2026-11-29：温度通道名编号（见 hwcore.h） */
int WINAPI HWCORE_GetSioTempNameId(int index)
{
    return HwSioTempNameId(index);
}

/* ★ 2026-11-29：型号编号（见 hwcore.h） */
int WINAPI HWCORE_GetSioModelId(void)
{
    return HwSioModelId();
}

/* ★ 2026-11-29：驱动装载诊断（见 hwcore.h） */
int WINAPI HWCORE_GetSioDrvDiag(int *stage, int *sysErr)
{
    unsigned int s = 0, e = 0;
    HwSioDrvDiag(&s, &e);
    if (stage)  *stage  = (int)s;
    if (sysErr) *sysErr = (int)e;
    return 0;
}
