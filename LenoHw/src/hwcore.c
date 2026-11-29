/*
 * hwcore.c -- 编排层：四层采集 + 优先级合并 + 交叉校验 + 来源标记
 *
 * 合并优先级（与鲁大师“多源择优”的策略一致）：
 *   机型/主板/BIOS/内存槽位：SMBIOS  >  WMI  >  注册表
 *   显卡：PnP(在用设备)  >  DXGI/NVML  >  WMI
 *   硬盘/显示器/网卡/声卡：设备 IOCTL / PnP  >  WMI
 * 每一行都写 HWCORE_SRC，宿主能看出这条信息到底是哪一层给的。
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cpuid.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"

#ifndef PROCESSOR_ARCHITECTURE_ARM64
#define PROCESSOR_ARCHITECTURE_ARM64 12
#endif

static int g_threads;

/* ------------------------------------------------------------------ */
/* CPU 补充                                                            */
/* ------------------------------------------------------------------ */
static int CountCores(void)
{
    DWORD len = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) return 0;
    BYTE *buf = (BYTE *)malloc(len);
    int cores = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore,
            (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
        BYTE *p = buf;
        while (p < buf + len) {
            PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
            if (e->Relationship == RelationProcessorCore) cores++;
            if (!e->Size) break;
            p += e->Size;
        }
    }
    free(buf);
    return cores;
}


/* CPUID 0x16：eax=基准频率MHz, ebx=最大频率MHz, ecx=总线频率MHz（较新的 Intel/AMD 才有） */
static int CpuidBaseMhz(void)
{
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(0, &eax, &ebx, &ecx, &edx)) return 0;
    if (eax < 0x16) return 0;
    if (!__get_cpuid(0x16, &eax, &ebx, &ecx, &edx)) return 0;
    return (int)(eax & 0xFFFF);
}

static void CpuidBrand(wchar_t *out, int cch, wchar_t *vendor, int vcch)
{
    out[0] = 0; vendor[0] = 0;
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(0, &eax, &ebx, &ecx, &edx)) return;
    char v[13] = { 0 };
    memcpy(v, &ebx, 4); memcpy(v + 4, &edx, 4); memcpy(v + 8, &ecx, 4);
    MultiByteToWideChar(CP_ACP, 0, v, -1, vendor, vcch);

    if (!__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx) || eax < 0x80000004u) return;
    char brand[49] = { 0 };
    for (unsigned leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
        if (!__get_cpuid(leaf, &eax, &ebx, &ecx, &edx)) break;
        memcpy(brand + (leaf - 0x80000002u) * 16,      &eax, 4);
        memcpy(brand + (leaf - 0x80000002u) * 16 + 4,  &ebx, 4);
        memcpy(brand + (leaf - 0x80000002u) * 16 + 8,  &ecx, 4);
        memcpy(brand + (leaf - 0x80000002u) * 16 + 12, &edx, 4);
    }
    MultiByteToWideChar(CP_ACP, 0, brand, -1, out, cch);
    HW_Trim(out);
}

/* ------------------------------------------------------------------ */
/* 各字段合并                                                          */
/* ------------------------------------------------------------------ */
static void BuildMachine(HWCORE_INFO *info, HW_FW *fw, HW_WMI *wmi)
{
    if (fw->sysProd[0]) {
        const wchar_t *kind = L"电脑";
        switch (fw->chassis) {
        case 3: case 4: case 5: case 6: case 7: case 15: case 16: kind = L"台式电脑"; break;
        case 8: case 9: case 10: case 14: kind = L"笔记本"; break;
        case 30: case 31: case 32: kind = L"平板"; break;
        default: break;
        }
        swprintf(info->machine, HWCORE_TXT, L"%s %s %s",
                 HW_VendorCN(fw->sysMan), fw->sysProd, kind);
        info->srcMachine = HS_SMBIOS;
        return;
    }
    if (wmi->hasSystem) {
        swprintf(info->machine, HWCORE_TXT, L"%s %s", HW_VendorCN(wmi->sysMan), wmi->sysProd);
        info->srcMachine = HS_WMI;
        return;
    }
    if (fw->bbProd[0]) {
        swprintf(info->machine, HWCORE_TXT, L"%s %s", HW_VendorCN(fw->bbMan), fw->bbProd);
        info->srcMachine = HS_SMBIOS;
        return;
    }
    HW_SafeCopy(info->machine, HWCORE_TXT, L"未知机型");
    info->srcMachine = HS_NONE;
    HW_Warn(info, L"机型取不到：SMBIOS 与 WMI 都没有有效型号");
}

static void BuildBoard(HWCORE_INFO *info, HW_FW *fw, HW_WMI *wmi)
{
    if (fw->bbProd[0]) {
        swprintf(info->board, HWCORE_TXT, L"%s %s（BIOS %s）",
                 HW_VendorCN(fw->bbMan), fw->bbProd, fw->biosVer);
        info->srcBoard = HS_SMBIOS;
    } else if (wmi->hasBoard) {
        swprintf(info->board, HWCORE_TXT, L"%s %s（BIOS %s）",
                 HW_VendorCN(wmi->boardMan), wmi->boardProd, wmi->biosVer);
        info->srcBoard = HS_WMI;
    } else {
        HW_SafeCopy(info->board, HWCORE_TXT, L"未检测到主板");
        info->srcBoard = HS_NONE;
    }

    HW_SafeCopy(info->biosVendor,  64, fw->biosVendor);
    HW_SafeCopy(info->biosVersion, 96, fw->biosVer);
    HW_SafeCopy(info->biosDate,    32, fw->biosDate);
    info->srcBios = fw->biosVer[0] ? HS_SMBIOS : HS_NONE;
    if (!info->biosVersion[0] && wmi->biosVer[0]) {
        HW_SafeCopy(info->biosVersion, 96, wmi->biosVer);
        HW_SafeCopy(info->biosDate,    32, wmi->biosDate);
        info->srcBios = HS_WMI;
    }
    if (!info->biosVersion[0]) {
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BIOSVersion", info->biosVersion, 96);
        if (info->biosVersion[0]) info->srcBios = HS_REGISTRY;
    }
}

static void BuildCPU(HWCORE_INFO *info, HW_FW *fw, HW_WMI *wmi, HW_HW *hw)
{
    const wchar_t *cp0 = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    wchar_t name[160] = L"";
    HWCORE_SRC src = HS_REGISTRY;

    HW_RegStr(HKEY_LOCAL_MACHINE, cp0, L"ProcessorNameString", name, 160);
    if (!name[0] && wmi->cpuName[0]) { HW_SafeCopy(name, 160, wmi->cpuName); src = HS_WMI; }
    if (!name[0] && fw->cpuVer[0])   { HW_SafeCopy(name, 160, fw->cpuVer);   src = HS_SMBIOS; }

    CpuidBrand(info->cpuBrand, 128, info->cpuVendor, 32);
    if (!name[0] && info->cpuBrand[0]) {
        HW_SafeCopy(name, 160, info->cpuBrand);
        src = HS_NONE;                       /* CPUID 不属于四层，标记为无来源 */
    }
    if (!name[0]) {
        HW_SafeCopy(info->cpu, HWCORE_TXT, L"未知处理器");
        info->srcCpu = HS_NONE;
        HW_Warn(info, L"CPU 型号取不到");
        return;
    }

    int mhz = (int)HW_RegDword(HKEY_LOCAL_MACHINE, cp0, L"~MHz", 0);
    if (!mhz) mhz = wmi->cpuMhz;
    int baseMhz = CpuidBaseMhz();
    info->cpuBaseMhz = baseMhz;
    if (!mhz) mhz = baseMhz;

    SYSTEM_INFO si; GetSystemInfo(&si);
    g_threads = (int)si.dwNumberOfProcessors;
    int cores = CountCores();
    if (!cores) cores = wmi->cpuCores;
    if (!cores) cores = g_threads;
    if (!g_threads) g_threads = wmi->cpuThreads;
    info->cpuCores = cores;
    info->cpuThreads = g_threads;
    info->cpuMhz = mhz;

    HW_LocalizeCPU(name, 160);
    if (g_threads > cores)
        swprintf(info->cpu, HWCORE_TXT, L"%s（%d 核 %d 线程）", name, cores, g_threads);
    else
        swprintf(info->cpu, HWCORE_TXT, L"%s（%d 核）", name, cores);
    info->srcCpu = src;
    if (hw->cpuTjMax > 0) {
        wchar_t extra[64];
        swprintf(extra, 64, L"TjMax %d℃（驱动 MSR）", hw->cpuTjMax);
        HW_Warn(info, extra);
    }
}

static void BuildMemory(HWCORE_INFO *info, HW_FW *fw, HW_WMI *wmi)
{
    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    info->memTotalMB = ms.ullTotalPhys / (1024ull * 1024ull);
    unsigned long long totalGB = (ms.ullTotalPhys + (1ull << 29)) >> 30;

    if (fw->memCount > 0) {
        memcpy(info->mem, fw->mem, sizeof(HWCORE_MEMDEV) * fw->memCount);
        info->memCount = fw->memCount;
        int perMB = info->mem[0].sizeMB, n = 0, speed = 0;
        const wchar_t *tp = NULL;
        wchar_t man[64] = L"";
        for (int i = 0; i < info->memCount; i++) {
            if (info->mem[i].sizeMB == perMB) n++;
            if (!tp) tp = HW_MemTypeStr(info->mem[i].typeCode);
            if (!speed) speed = info->mem[i].speedMTs;
            if (!man[0] && info->mem[i].vendorName[0]) HW_SafeCopy(man, 64, info->mem[i].vendorName);
            if (!info->mem[i].vendorName[0] && info->mem[i].vendor[0])
                HW_SafeCopy(info->mem[i].vendorName, 64, info->mem[i].vendor);
        }
        wchar_t mod[48] = L"";
        if (perMB >= 1024) swprintf(mod, 48, L"%dGB", perMB / 1024);
        else               swprintf(mod, 48, L"%dMB", perMB);

        if (tp && speed && man[0])
            swprintf(info->memSummary, HWCORE_TXT, L"%llu GB（%s %s %dMHz %s x %d）",
                     totalGB, man, tp, speed, mod, n);
        else if (tp && speed)
            swprintf(info->memSummary, HWCORE_TXT, L"%llu GB（%s %dMHz %s x %d）",
                     totalGB, tp, speed, mod, n);
        else
            swprintf(info->memSummary, HWCORE_TXT, L"%llu GB（%s x %d）", totalGB, mod, n);
        info->srcMem = HS_SMBIOS;
        return;
    }

    if (wmi->hasMem && wmi->memTotalMB) {
        info->memTotalMB = wmi->memTotalMB;
        swprintf(info->memSummary, HWCORE_TXT, L"%llu GB（WMI 报告总量，无槽位细节）",
                 (wmi->memTotalMB + 512) / 1024);
        info->srcMem = HS_WMI;
        HW_Warn(info, L"SMBIOS 无 Type17，内存仅总量（WMI）");
        return;
    }

    swprintf(info->memSummary, HWCORE_TXT, L"%llu GB", totalGB);
    info->srcMem = HS_NONE;
    HW_Warn(info, L"内存仅能从 GlobalMemoryStatusEx 取总量");
}

static void BuildOS(HWCORE_INFO *info, HW_WMI *wmi)
{
    wchar_t prod[128] = L"", disp[64] = L"", build[32] = L"";
    const wchar_t *cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    HW_RegStr(HKEY_LOCAL_MACHINE, cv, L"ProductName", prod, 128);
    HW_RegStr(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion", disp, 64);
    HW_RegStr(HKEY_LOCAL_MACHINE, cv, L"CurrentBuildNumber", build, 32);
    if (!disp[0]) HW_RegStr(HKEY_LOCAL_MACHINE, cv, L"ReleaseId", disp, 64);
    if (!build[0]) HW_RegStr(HKEY_LOCAL_MACHINE, cv, L"CurrentBuild", build, 32);

    static const struct { const wchar_t *en, *cn; } ed[] = {
        { L"Professional", L"专业版" }, { L"Pro", L"专业版" },
        { L"Enterprise",   L"企业版" }, { L"Education", L"教育版" },
        { L"Home",         L"家庭版" },
    };
    for (unsigned i = 0; i < sizeof(ed) / sizeof(ed[0]); i++) {
        const wchar_t *hit = wcsstr(prod, ed[i].en);
        if (hit) {
            wchar_t tmp[160];
            int prefix = (int)(hit - prod);
            swprintf(tmp, 160, L"%.*s%s", prefix, prod, ed[i].cn);
            HW_SafeCopy(prod, 128, tmp);
            break;
        }
    }

    SYSTEM_INFO si; GetNativeSystemInfo(&si);
    const wchar_t *arch = (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) ? L"64 位" :
                          (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) ? L"ARM64" : L"32 位";

    if (prod[0]) {
        swprintf(info->os, HWCORE_TXT, L"%s %s（Version %s / Build %s）",
                 prod, arch, disp[0] ? disp : L"—", build[0] ? build : L"—");
        info->srcOs = HS_REGISTRY;
    } else if (wmi->hasOs) {
        HW_SafeCopy(info->os, HWCORE_TXT, wmi->osCaption);
        info->srcOs = HS_WMI;
    } else {
        HW_SafeCopy(info->os, HWCORE_TXT, L"Windows");
        info->srcOs = HS_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* 导出                                                                */
/* ------------------------------------------------------------------ */
static void ResetInfo(HWCORE_INFO *info)
{
    if (info) ZeroMemory(info, sizeof(*info));
}

int WINAPI HWCORE_CollectInfo(HWCORE_INFO *info)
{
    if (!info) return -1;
    ResetInfo(info);
    DWORD t0 = GetTickCount();

    static HW_FW  fw;
    static HW_WMI wmi;
    static HW_HW  hw;

    /* 1) 固件层 */
    HwFwCollect(&fw);
    if (fw.ok) info->flags |= HWCORE_F_FW_OK;
    else HW_Warn(info, L"固件层 SMBIOS 读取失败，机型/主板退化为 WMI/注册表");

    /* 2) 管理层 */
    HwWmiCollect(&wmi);
    if (wmi.ok) info->flags |= HWCORE_F_WMI_OK;
    else HW_Warn(info, L"管理层 WMI 不可用（服务被禁用或 COM 初始化失败）");

    /* 3) 硬件层 */
    HwHwCollect(&hw);
    if (hw.ok) info->flags |= HWCORE_F_HW_OK;
    if (hw.driverOk) info->flags |= HWCORE_F_DRIVER;

    /* 4) 设备与厂商层（显卡/磁盘/显示器） */
    HwDevCollect(info, &fw, &hw);

    /* 合并：整机、主板、CPU、内存、系统 */
    BuildMachine(info, &fw, &wmi);
    BuildBoard(info, &fw, &wmi);
    BuildCPU(info, &fw, &wmi, &hw);
    BuildMemory(info, &fw, &wmi);
    BuildOS(info, &wmi);

    /* 显卡兜底：PnP/DXGI 都没拿到时用 WMI 的名字 */
    if (!info->gpu[0] && wmi.hasGpu) {
        HW_SafeCopy(info->gpu, HWCORE_TXT, wmi.gpuName);
        info->srcGpu = HS_WMI;
    } else if (!info->gpu[0]) {
        HW_SafeCopy(info->gpu, HWCORE_TXT, L"未检测到显卡");
        info->srcGpu = HS_NONE;
        HW_Warn(info, L"显卡枚举为空（可能无图形输出或无显示适配器驱动）");
    }

    /* 硬盘兜底：设备层拿不到时用 WMI 的型号 */
    if (!info->disk[0] && wmi.hasDisk) {
        if (wmi.diskBytes) {
            unsigned long long gb = (wmi.diskBytes + 500000000ull) / 1000000000ull;
            swprintf(info->disk, HWCORE_TXT, L"%s（%llu GB / WMI）", wmi.diskModel, gb);
        } else {
            HW_SafeCopy(info->disk, HWCORE_TXT, wmi.diskModel);
        }
        info->diskBytes = wmi.diskBytes;
        info->srcDisk = HS_WMI;
    } else if (!info->disk[0]) {
        HW_SafeCopy(info->disk, HWCORE_TXT, L"未检测到硬盘");
        info->srcDisk = HS_NONE;
        HW_Warn(info, L"未取到固定硬盘（权限不足或全为虚拟盘）");
    }

    /* 网卡 / 声卡 */
    if (hw.netFound) {
        HW_LocalizeCPU(hw.netName, 160);
        HW_SafeCopy(info->net, HWCORE_TXT, hw.netName);
        info->srcNet = HS_PNP;
    } else {
        HW_SafeCopy(info->net, HWCORE_TXT, L"未检测到网卡");
        info->srcNet = HS_NONE;
        HW_Warn(info, L"网卡枚举为空");
    }

    if (hw.audioFound) {
        wchar_t loc[200];
        HW_SafeCopy(loc, 200, hw.audioName);
        static const wchar_t *pre[] = { L"Realtek", L"NVIDIA", L"Intel" };
        static const wchar_t *cn[]  = { L"瑞昱",    L"英伟达",  L"英特尔" };
        for (int i = 0; i < 3; i++) {
            size_t n = wcslen(pre[i]);
            if (!wcsncmp(hw.audioName, pre[i], n)) {
                swprintf(loc, 200, L"%s%s", cn[i], hw.audioName + n);
                break;
            }
        }
        HW_SafeCopy(info->audio, HWCORE_TXT, loc);
        info->srcAudio = HS_PNP;
    } else {
        HW_SafeCopy(info->audio, HWCORE_TXT, L"未检测到声卡");
        info->srcAudio = HS_NONE;
        HW_Warn(info, L"声卡枚举为空");
    }

    if (!info->monitor[0]) {
        HW_SafeCopy(info->monitor, HWCORE_TXT, L"未检测到显示器");
        info->srcMonitor = HS_NONE;
    }

    info->usedMs = (int)(GetTickCount() - t0);
    return 0;
}

DWORD WINAPI HWCORE_GetVersion(void)
{
    return HWCORE_VERSION;
}

const wchar_t * WINAPI HWCORE_GetVersionString(void)
{
    return L"hwcore 4.0 (2026-11-29) / 静态信息与传感器分离 / Windows";
}

/* 显式释放驱动服务：正常退出由 DllMain(DLL_PROCESS_DETACH) 负责，
 * 这里给宿主一个"想提前释放"的通道。当前实现为无操作（返回删除数 0）。 */
int WINAPI HWCORE_ShutdownDrivers(void)
{
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(hInst);
    return TRUE;
}

/* ================= 扁平接口：UTF-8 JSON =================
 * 目的：让 FFI 宿主（Leno / Python / Go）不用构造 HWCORE_INFO 就能一次拿到全部静态信息。
 * 返回：0=成功；-needed=缓冲不足（needed 为所需字节数，调用方扩容后重试）。
 * 用法（Leno）：
 *   clib hwcore { i32 HWCORE_InfoJson(Ptr buf, i32 cch, Ptr outLen) }
 */
typedef struct { char *buf; int cch; int pos; int truncated; } HWCORE_JSON;

static void JRaw(HWCORE_JSON *j, const char *s)
{
    int i;
    for (i = 0; s[i]; i++) {
        if (j->pos >= j->cch - 2) { j->truncated = 1; break; }
        j->buf[j->pos++] = s[i];
    }
    j->buf[j->pos] = 0;
}

static void JStr(HWCORE_JSON *j, const wchar_t *w)
{
    char u8[1024];
    char q[2];
    int n, i;
    q[0] = (char)34;
    q[1] = 0;
    if (!w || !w[0]) { JRaw(j, q); JRaw(j, q); return; }
    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, u8, (int)sizeof(u8) - 4, NULL, NULL);
    if (n <= 1) { JRaw(j, q); JRaw(j, q); return; }
    JRaw(j, q);
    for (i = 0; u8[i]; i++) {
        unsigned char c = (unsigned char)u8[i];
        char e[8];
        if (c == 34 || c == 92) {
            e[0] = (char)92; e[1] = (char)c; e[2] = 0; JRaw(j, e);
        } else if (c < 0x20) {
            e[0] = (char)92; e[1] = 'u'; sprintf(e + 2, "%04X", (unsigned)c); JRaw(j, e);
        } else {
            e[0] = (char)c; e[1] = 0; JRaw(j, e);
        }
    }
    JRaw(j, q);
}

static void JNum(HWCORE_JSON *j, const char *key, long long v)
{
    char t[96];
    sprintf(t, "\"%s\":%lld,", key, v);
    JRaw(j, t);
}

int WINAPI HWCORE_InfoJson(char *buf, int cch, int *outLen)
{
    HWCORE_INFO info;
    HWCORE_JSON j;
    wchar_t bios[256];
    int i;

    int rc;
    if (!buf || cch < 128) return -2;
    if (outLen) *outLen = 0;
    j.buf = buf; j.cch = cch; j.pos = 0; j.truncated = 0;
    buf[0] = 0;
    rc = HWCORE_CollectInfo(&info);
    if (rc < 0) return rc;

    JRaw(&j, "{\"ok\":1,");
    JNum(&j, "version", (long long)HWCORE_GetVersion());
    JNum(&j, "usedMs", info.usedMs);
    JNum(&j, "flags", (long long)info.flags);

    JRaw(&j, "\"machine\":");  JStr(&j, info.machine);  JRaw(&j, ",");
    JRaw(&j, "\"os\":");       JStr(&j, info.os);       JRaw(&j, ",");
    JRaw(&j, "\"cpu\":");      JStr(&j, info.cpu);      JRaw(&j, ",");
    JNum(&j, "cpuCores", info.cpuCores);
    JNum(&j, "cpuThreads", info.cpuThreads);
    JNum(&j, "cpuMhz", info.cpuMhz);
    JNum(&j, "cpuBaseMhz", info.cpuBaseMhz);

    JRaw(&j, "\"mem\":");      JStr(&j, info.memSummary); JRaw(&j, ",");
    JNum(&j, "memTotalMB", (long long)info.memTotalMB);
    JNum(&j, "memCount", info.memCount);

    JRaw(&j, "\"gpu\":");      JStr(&j, info.gpu);      JRaw(&j, ",");
    JRaw(&j, "\"gpuPnpId\":"); JStr(&j, info.gpuPnpId);  JRaw(&j, ",");
    JNum(&j, "gpuVramMB", (long long)info.gpuVramMB);

    JRaw(&j, "\"board\":");    JStr(&j, info.board);    JRaw(&j, ",");
    swprintf(bios, 256, L"%s %s (%s)", info.biosVendor, info.biosVersion, info.biosDate);
    JRaw(&j, "\"bios\":");     JStr(&j, bios);           JRaw(&j, ",");

    JRaw(&j, "\"monitor\":");  JStr(&j, info.monitor);  JRaw(&j, ",");
    JNum(&j, "monitorCount", info.monitorCount);
    JNum(&j, "monitorInchX10", (long long)(info.monitorInch * 10));

    JRaw(&j, "\"disk\":");     JStr(&j, info.disk);     JRaw(&j, ",");
    JNum(&j, "diskBytes", (long long)info.diskBytes);
    JNum(&j, "diskIsSsd", info.diskIsSsd);

    JRaw(&j, "\"net\":");      JStr(&j, info.net);      JRaw(&j, ",");
    JRaw(&j, "\"audio\":");    JStr(&j, info.audio);    JRaw(&j, ",");

    JRaw(&j, "\"memdev\":[");
    for (i = 0; i < info.memCount && i < HWCORE_MAX_MEMDEV && i < 8; i++) {
        char t[64];
        if (i) JRaw(&j, ",");
        JRaw(&j, "{\"slot\":");   JStr(&j, info.mem[i].slot);
        JRaw(&j, ",\"vendor\":"); JStr(&j, info.mem[i].vendorName[0] ? info.mem[i].vendorName : info.mem[i].vendor);
        JRaw(&j, ",\"part\":");   JStr(&j, info.mem[i].part);
        sprintf(t, ",\"sizeMB\":%d,\"speedMTs\":%d}", info.mem[i].sizeMB, info.mem[i].speedMTs);
        JRaw(&j, t);
    }
    JRaw(&j, "],");

    JRaw(&j, "\"warnings\":"); JStr(&j, info.warnings);
    JRaw(&j, "}");
    if (j.truncated) {
        int need = j.pos * 2 + 512;
        if (outLen) *outLen = need;
        return -need;
    }
    if (outLen) *outLen = j.pos;
    return 0;
}
