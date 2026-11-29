/*
 * hw_cpu.c -- CPU 详情（品牌/基频/核心线程/缓存/TjMax/倍频/每核温度/功耗）
 *
 * 取数通道：图吧 WinRing0（别人签名的驱动）读 MSR + CPUID + 注册表 + GetLogicalProcessorInformationEx。
 * 打不开驱动时仍输出 CPUID/注册表可得的部分，温度与功耗填 null，source 标成 cpuid-only。
 *
 * 新增导出 HWCORE_CpuInfoJson，不改动原有 12 个导出。
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <powrprof.h>
#include <stdio.h>
#include <string.h>
#include <intrin.h>
#include "hwcore.h"

#define HW_IOCTL_OLS_READ_MSR 0x9C402084
#define HW_CPU_MAX_CORES     64

static HANDLE g_cpuDev = NULL;
static int    g_cpuDevTried = 0;

/* ---- 惰性打开 WinRing0 设备（依次试三个版本号） ---- */
static HANDLE HwCpuOpen(void)
{
    static const char *names[] = { "WinRing0_1_1_1", "WinRing0_1_2_0", "WinRing0_1_3_0" };
    char path[64];
    int i;

    if (g_cpuDevTried) return g_cpuDev;
    g_cpuDevTried = 1;
    for (i = 0; i < 3; i++) {
        sprintf(path, "%c%c%c%c%s", 92, 92, 46, 92, names[i]);
        g_cpuDev = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (g_cpuDev != INVALID_HANDLE_VALUE) return g_cpuDev;
    }
    g_cpuDev = INVALID_HANDLE_VALUE;
    return g_cpuDev;
}

static int HwCpuRdMsr(unsigned idx, unsigned *eax, unsigned *edx)
{
    DWORD in = idx, ret = 0;
    unsigned long long out = 0;

    if (HwCpuOpen() == INVALID_HANDLE_VALUE) return 0;
    if (!DeviceIoControl(g_cpuDev, HW_IOCTL_OLS_READ_MSR, &in, (DWORD)sizeof(in),
                         &out, 8, &ret, NULL)) return 0;
    *eax = (unsigned)(out & 0xFFFFFFFFULL);
    *edx = (unsigned)(out >> 32);
    return 1;
}

static unsigned HwCpuRegBaseMhz(void)
{
    /* 路径用 0x5C 拼，避免源码里的反斜杠被当成转义 */
    const unsigned short SEP = 0x5C;
    const wchar_t *parts[5] = { L"HARDWARE", L"DESCRIPTION", L"System", L"CentralProcessor", L"0" };
    wchar_t kp[128];
    HKEY k = NULL;
    DWORD v = 0, sz = sizeof(v), type = 0;
    int i, p = 0;

    for (i = 0; i < 5; i++) {
        const wchar_t *t = parts[i];
        if (i) kp[p++] = (wchar_t)SEP;
        while (*t && p < 120) kp[p++] = *t++;
    }
    kp[p] = 0;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kp, 0, KEY_READ, &k) == 0) {
        if (RegQueryValueExW(k, L"~MHz", NULL, &type, (LPBYTE)&v, &sz) != ERROR_SUCCESS ||
            type != REG_DWORD) {
            v = 0;
        }
        RegCloseKey(k);
    }
    return v;
}

typedef struct { unsigned level; unsigned type; unsigned long long bytes; unsigned count; } CPUC_CACHE;

static void HwCpuCache(CPUC_CACHE *cs, int *ncs)
{
    DWORD len = 0;
    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buf;
    int ci;

    *ncs = 0;
    if (!GetLogicalProcessorInformationEx(RelationCache, NULL, &len) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) return;

    buf = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)malloc(len ? len : 1);
    if (!buf) return;
    if (GetLogicalProcessorInformationEx(RelationCache, buf, &len)) {
        unsigned char *p = (unsigned char *)buf;
        while (p < (unsigned char *)buf + len) {
            PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
            if (e->Relationship == RelationCache) {
                for (ci = 0; ci < *ncs; ci++)
                    if (cs[ci].level == e->Cache.Level && cs[ci].type == e->Cache.Type) break;
                if (ci == *ncs && *ncs < 8) {
                    cs[*ncs].level = e->Cache.Level;
                    cs[*ncs].type = e->Cache.Type;
                    (*ncs)++;
                }
                cs[ci].bytes += e->Cache.CacheSize;
                cs[ci].count++;
            }
            p += e->Size;
        }
    }
    free(buf);
}

static unsigned long long HwCpuCacheKb(CPUC_CACHE *cs, int ncs, unsigned level, unsigned isData)
{
    int i;
    for (i = 0; i < ncs; i++) {
        if (cs[i].level != level) continue;
        if (level == 1 && ((isData && cs[i].type != 1) || (!isData && cs[i].type == 1)))
            return cs[i].bytes / 1024ULL;
        if (level != 1) return cs[i].bytes / 1024ULL;
    }
    return 0;
}

/*
 * 输出 UTF-8 JSON。返回写入字节数；cch 不足返回 -need（绝对值 = 需要的字节数）；
 * 参数非法返回 -2。
 */
int WINAPI HWCORE_CpuInfoJson(char *buf, int cch)
{
    char brand[64] = { 0 };
    char tmp[4096];
    unsigned r[4], eax = 0, edx = 0;
    unsigned rmax, base = 0, maxmhz = 0, physCores = 0, threads = 0;
    unsigned tjmax = 0, ratio = 0, hasDrv, i;
    unsigned long long vid = 0;
    int off0, n, haveTemp = 0, ncores = 0, k;
    int temps[HW_CPU_MAX_CORES];
    /* ★ 2026-11-29：每逻辑核实时频率（LHM 同口径：CallNtPowerInformation 的 CurrentMhz） */
    int mhz[HW_CPU_MAX_CORES];
    int nmhz = 0;
    int tmin = 0, tmax = 0;
    double tsum = 0, tavg = 0, power = -1;
    CPUC_CACHE cs[8];
    int ncs = 0;
    memset(cs, 0, sizeof(cs));
    SYSTEM_INFO si;
    int len;

    if (!buf || cch <= 0) return -2;

    /* 品牌串 */
    for (i = 0; i < 3; i++) { __cpuid((int *)r, 0x80000002 + i); memcpy(brand + i * 16, r, 16); }
    for (off0 = 0; off0 < 48; off0++) if (brand[off0] != ' ') break;

    /* 基频：CPUID 0x16 优先，注册表兜底 */
    __cpuid((int *)r, 0);
    rmax = r[0];
    if (rmax >= 0x16) { __cpuid((int *)r, 0x16); base = r[0]; maxmhz = r[1]; }
    if (!base) base = HwCpuRegBaseMhz();

    /* 物理核 */
    {
        DWORD l = 0;
        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX b;
        GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &l);
        b = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)malloc(l ? l : 1);
        if (b && l && GetLogicalProcessorInformationEx(RelationProcessorCore, b, &l)) {
            unsigned char *p = (unsigned char *)b;
            while (p < (unsigned char *)b + l) {
                PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
                if (e->Relationship == RelationProcessorCore) physCores++;
                p += e->Size;
            }
        }
        if (b) free(b);
    }
    GetSystemInfo(&si);
    threads = si.dwNumberOfProcessors;

    HwCpuCache(cs, &ncs);

    /* MSR */
    hasDrv = (HwCpuRdMsr(0x1A2, &eax, &edx)) ? 1 : 0;
    if (hasDrv) tjmax = (eax >> 16) & 0xFF;
    if (HwCpuRdMsr(0x198, &eax, &edx)) ratio = (eax >> 8) & 0xFF;
    if (HwCpuRdMsr(0xCE, &eax, &edx)) vid = ((unsigned long long)edx << 32) | eax;

    /* 每核温度 */
    n = (int)si.dwNumberOfProcessors;
    if (n > HW_CPU_MAX_CORES) n = HW_CPU_MAX_CORES;
    if (hasDrv && tjmax >= 60 && tjmax <= 130) {
        for (i = 0; i < (unsigned)n; i++) {
            DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << i);
            unsigned e2, d2;
            int valid = 0, t = 0;
            if (HwCpuRdMsr(0x19C, &e2, &d2)) {
                valid = (int)((e2 >> 31) & 1);
                {
                    unsigned off = (e2 >> 16) & 0x7F;
                    if (valid && off <= 110) t = (int)tjmax - (int)off;
                    else valid = 0;
                }
            }
            SetThreadAffinityMask(GetCurrentThread(), prev);
            temps[ncores++] = valid ? t : -1;
            if (valid) {
                haveTemp = 1;
                if (!tmin || t < tmin) tmin = t;
                if (!tmax || t > tmax) tmax = t;
                tsum += t;
            }
        }
    }

    /* 封装功耗：0x606 单位 + 0x611 差值，采样 200ms */
    if (hasDrv) {
        unsigned esu = 0;
        if (HwCpuRdMsr(0x606, &eax, &edx)) esu = (eax >> 8) & 0x1F;
        if (esu && HwCpuRdMsr(0x611, &eax, &edx)) {
            unsigned long long e0 = ((unsigned long long)edx << 32) | eax, e1;
            LARGE_INTEGER f, t0, t1;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            Sleep(200);
            if (HwCpuRdMsr(0x611, &eax, &edx)) {
                e1 = ((unsigned long long)edx << 32) | eax;
                QueryPerformanceCounter(&t1);
                {
                    double dt = (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart;
                    double de = (double)(e1 - e0) / (double)(1u << esu);
                    if (dt > 0.05) power = de / dt;
                }
            }
        }
    }

    /* ★ 2026-11-29：HWiNFO 那几项"静态细节"——CPUID 签名 / 微码 / 功耗上限（PL1/PL2）
     *   · 签名：CPUID.1.EAX（0x000906F2 这种）
     *   · 微码：MSR 0x8B
     *   · PL1/PL2：MSR 0x610（PKG_POWER_LIMIT），功率单位 1/8 W、时间单位 1 s
     *     低 32 位 = PL1(bit14:0 功率, bit23:16 时间)，高 32 位 = PL2（同样的位布局）✓ */
    unsigned sig = 0, microcode = 0;
    double pl1 = -1, pl2 = -1;
    unsigned pl1t = 0, pl2t = 0;
    { int rr[4]; __cpuid(rr, 1); sig = (unsigned)rr[0]; }
    if (hasDrv) {
        unsigned e2, d2;
        if (HwCpuRdMsr(0x8B, &e2, &d2)) microcode = e2;
        if (HwCpuRdMsr(0x610, &e2, &d2)) {
            unsigned p1 = e2 & 0x7FFF, t1 = (e2 >> 16) & 0xFF;
            unsigned p2 = d2 & 0x7FFF, t2 = (d2 >> 16) & 0xFF;
            if (p1) { pl1 = (double)p1 / 8.0; pl1t = t1; }
            if (p2) { pl2 = (double)p2 / 8.0; pl2t = t2; }
        }
    }

    if (haveTemp && tsum > 0) {
        int cnt = 0;
        for (k = 0; k < ncores; k++) if (temps[k] >= 0) cnt++;
        if (cnt > 0) tavg = tsum / cnt;
    }

    /* ★ 2026-11-29：每逻辑核实时频率 —— powrprof 的 ProcessorInformation(11)，
     *   每个逻辑处理器一条 PROCESSOR_POWER_INFORMATION（LHM 用的是同一条 API）✓ */
    {
        typedef struct {
            ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
        } PPI;
        PPI ppi[HW_CPU_MAX_CORES];
        int nn = (int)threads;
        if (nn > HW_CPU_MAX_CORES) nn = HW_CPU_MAX_CORES;
        memset(ppi, 0, sizeof(ppi));
        memset(mhz, 0, sizeof(mhz));
        if (nn > 0) {
            LONG st = CallNtPowerInformation(11, NULL, 0, ppi, (ULONG)(sizeof(PPI) * nn));
            if (st == 0) {
                for (k = 0; k < nn; k++) mhz[k] = (int)ppi[k].CurrentMhz;
                nmhz = nn;
            }
        }
    }

    len = snprintf(tmp, sizeof(tmp),
        "{\"ok\":1,\"brand\":\"%s\",\"baseMhz\":%u,\"maxMhz\":%u,\"cores\":%u,\"threads\":%u,"
        "\"tjmaxC\":%u,\"ratio\":%u,\"curMhz\":%u",
        brand + off0, base, maxmhz, physCores, threads, tjmax, ratio, ratio * 100);
    if (len < 0) return -1;
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"vidRaw\":\"0x%08X\"",
                    (unsigned)(vid & 0xFFFFFFFFULL));
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"cpuid\":\"0x%08X\",\"microcode\":\"0x%X\"",
                    sig, microcode);
    if (pl1 > 0)
        len += snprintf(tmp + len, sizeof(tmp) - len, ",\"pl1W\":%.1f,\"pl1S\":%u", pl1, pl1t);
    else
        len += snprintf(tmp + len, sizeof(tmp) - len, ",\"pl1W\":null,\"pl1S\":0");
    if (pl2 > 0)
        len += snprintf(tmp + len, sizeof(tmp) - len, ",\"pl2W\":%.1f,\"pl2S\":%u", pl2, pl2t);
    else
        len += snprintf(tmp + len, sizeof(tmp) - len, ",\"pl2W\":null,\"pl2S\":0");
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"l1dKb\":%llu", HwCpuCacheKb(cs, ncs, 1, 1));
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"l1iKb\":%llu", HwCpuCacheKb(cs, ncs, 1, 0));
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"l2Kb\":%llu", HwCpuCacheKb(cs, ncs, 2, 0));
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"l3Kb\":%llu", HwCpuCacheKb(cs, ncs, 3, 0));
    len += snprintf(tmp + len, sizeof(tmp) - len, ",\"coreTemps\":[");
    for (k = 0; k < ncores; k++)
        len += snprintf(tmp + len, sizeof(tmp) - len, "%s%d", k ? "," : "", temps[k]);
    len += snprintf(tmp + len, sizeof(tmp) - len, "],");
    if (haveTemp)
        len += snprintf(tmp + len, sizeof(tmp) - len,
                        "\"tempMin\":%d,\"tempMax\":%d,\"tempAvg\":%.1f,", tmin, tmax, tavg);
    else
        len += snprintf(tmp + len, sizeof(tmp) - len, "\"tempMin\":null,\"tempMax\":null,\"tempAvg\":null,");
    len += snprintf(tmp + len, sizeof(tmp) - len, "\"coreMhz\":[");
    for (k = 0; k < nmhz; k++)
        len += snprintf(tmp + len, sizeof(tmp) - len, "%s%d", k ? "," : "", mhz[k]);
    len += snprintf(tmp + len, sizeof(tmp) - len, "],");
    if (power >= 0)
        len += snprintf(tmp + len, sizeof(tmp) - len, "\"powerW\":%.1f,", power);
    else
        len += snprintf(tmp + len, sizeof(tmp) - len, "\"powerW\":null,");
    len += snprintf(tmp + len, sizeof(tmp) - len, "\"source\":\"%s\"}",
                    hasDrv ? "winring0-msr+cpuid" : "cpuid-only");

    if (len < 0) return -1;
    if (len >= cch) return -len;      /* 绝对值即所需字节数（含结尾 0） */
    memcpy(buf, tmp, (size_t)len + 1);
    return len;
}