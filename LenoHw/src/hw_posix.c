/*
 * hw_posix.c -- Linux / macOS 后端，实现与 Windows 版相同的导出
 *
 * Linux：/sys/class/dmi（固件层）、/proc/cpuinfo 与 /proc/meminfo、
 *        /sys/block（磁盘）、/sys/class/net（网卡）、/proc/asound（声卡）、
 *        /sys/class/drm（显卡 GPU id、eDP/LVDS 的 EDID）
 * macOS：sysctl（hw.model / hw.memsize / machdep.cpu.brand_string / kern.osproductversion）
 *
 * 没有驱动、不要求 root；拿不到的字段留空并在 warnings 里写明降级原因。
 * 编译：gcc -O2 -fPIC -shared -o libhwcore.so src/hw_posix.c -I. -DHWCORE_EXPORTS
 */
#ifndef _WIN32

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <ctype.h>
#include <math.h>
#include <strings.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include "hwcore.h"

static wchar_t g_nameKey[HWCORE_MAX_NAME_MAP][64];
static wchar_t g_nameVal[HWCORE_MAX_NAME_MAP][64];
static int     g_nameCount;

/* ---------------- 工具 ---------------- */
static void CopyW(wchar_t *dst, size_t cch, const wchar_t *src)
{
    if (!dst || !cch) return;
    if (!src) { dst[0] = 0; return; }
    wcsncpy(dst, src, cch - 1);
    dst[cch - 1] = 0;
}

static void TrimW(wchar_t *s)
{
    size_t n = wcslen(s);
    while (n && iswspace(s[n - 1])) s[--n] = 0;
    size_t i = 0;
    while (s[i] && iswspace(s[i])) i++;
    if (i) wmemmove(s, s + i, wcslen(s + i) + 1);
}

/* UTF-8 -> wchar_t（不依赖 setlocale，避免污染宿主进程） */
static void Utf8ToW(const char *in, wchar_t *out, int cch)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && n < cch - 1) {
        unsigned c = *p;
        int extra = 0; unsigned cp = 0;
        if (c < 0x80)        { cp = c; p++; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; p++; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; p++; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; p++; }
        else { p++; continue; }
        for (int i = 0; i < extra && *p; i++) { cp = (cp << 6) | (*p & 0x3F); p++; }
        out[n++] = (wchar_t)cp;
    }
    out[n] = 0;
}

static void Warn(HWCORE_INFO *info, const wchar_t *msg)
{
    if (!info || !msg) return;
    size_t n = wcslen(info->warnings), m = wcslen(msg);
    if (n + m + 3 >= 512) return;
    if (n) { info->warnings[n++] = L';'; info->warnings[n++] = L' '; }
    wmemcpy(info->warnings + n, msg, m + 1);
}

/* 读一行文本文件 */
static int ReadLineFile(const char *path, char *buf, int cch)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, (size_t)cch - 1, f);
    fclose(f);
    buf[n] = 0;
    char *nl = strpbrk(buf, "\r\n");
    if (nl) *nl = 0;
    return (int)strlen(buf);
}

static void ReadText(const char *path, wchar_t *out, int cch)
{
    char buf[512];
    out[0] = 0;
    if (ReadLineFile(path, buf, sizeof(buf)) > 0) {
        Utf8ToW(buf, out, cch);
        TrimW(out);
    }
}

/* 读整文件（多行，如 sysfs 的 uevent）—— 只去掉末尾换行，不截断到首行。
 * ★ 2026-11-30：GPU/网卡的 PCI_ID 在 uevent 的第 3 行，用 ReadLineFile 只会拿到首行，
 *   于是永远匹配不到 PCI_ID（显卡显示"未检测到"、网卡退化成接口名）。 */
static int ReadFileAll(const char *path, char *buf, int cch)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    if (!f) return 0;
    n = fread(buf, 1, (size_t)cch - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    return (int)n;
}

static unsigned long long ReadU64(const char *path)
{
    char buf[64];
    if (ReadLineFile(path, buf, sizeof(buf)) <= 0) return 0;
    return strtoull(buf, NULL, 10);
}

/* 是否是"真硬盘"：排除回环/内存盘/软RAID/device-mapper/光驱(sr)/软驱(fd)/可移动盘。
 * ★ 2026-11-30：原来只排除 loop/ram/dm-/md，于是本机把光驱 sr0 当成了"主硬盘"
 *   （readdir 顺序里 sr0 先于 sda），显示成 "VMware SATA CD00（0 GB）"。 */
static int IsRealDisk(const char *dev)
{
    char p[320], v[16];
    if (!strncmp(dev, "loop", 4) || !strncmp(dev, "ram", 3) ||
        !strncmp(dev, "dm-", 3)   || !strncmp(dev, "md", 2)  ||
        !strncmp(dev, "sr", 2)    || !strncmp(dev, "fd", 2)  ||
        !strncmp(dev, "zram", 4)) return 0;
    snprintf(p, sizeof(p), "/sys/block/%s/removable", dev);
    if (ReadLineFile(p, v, sizeof(v)) > 0 && atoi(v) == 1) return 0;
    return 1;
}

/* ---------------- 名称表（内部用） ---------------- */
static BOOL NameResolve(const wchar_t *key, wchar_t *out, int cch)
{
    for (int i = 0; i < g_nameCount; i++)
        if (!wcscasecmp(g_nameKey[i], key)) { CopyW(out, cch, g_nameVal[i]); return TRUE; }
    return FALSE;
}

static void ResetInfo(HWCORE_INFO *info)
{
    if (!info) return;
    memset(info, 0, sizeof(*info));
    info->diskIsSsd = -1;
}

/* ---------------- PCI id -> 名称（用系统 pci.ids，没有就退回 ID） ---------------- */
static const char *PciIdsPath(void)
{
    static const char *cand[] = {
        "/usr/share/hwdata/pci.ids",
        "/usr/share/misc/pci.ids",
        "/usr/share/pci.ids",
        "/usr/local/share/pci.ids",
    };
    for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++)
        if (access(cand[i], R_OK) == 0) return cand[i];
    return NULL;
}

static BOOL PciLookup(const char *ven, const char *dev, wchar_t *out, int cch)
{
    const char *path = PciIdsPath();
    if (!path || !ven || !dev) return FALSE;
    FILE *f = fopen(path, "rb");
    if (!f) return FALSE;
    char line[256], want[8] = { 0 };
    /* 统一成小写十六进制比较 */
    for (int i = 0; i < 4 && ven[i]; i++) want[i] = (char)tolower(ven[i]);
    BOOL inVendor = FALSE, hit = FALSE;
    char devWant[8] = { 0 };
    for (int i = 0; i < 4 && dev[i]; i++) devWant[i] = (char)tolower(dev[i]);

    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        if (line[0] != '\t') {                     /* 厂商行：4 位 id + 空格 + 名称 */
            char id[8] = { 0 };
            if (sscanf(line, "%7s", id) == 1) {
                for (char *p = id; *p; p++) *p = (char)tolower(*p);
                inVendor = (strcmp(id, want) == 0);
            }
        } else if (inVendor && line[1] != '\t') {   /* 设备行 */
            char id[8] = { 0 };
            if (sscanf(line + 1, "%7s", id) == 1) {
                for (char *p = id; *p; p++) *p = (char)tolower(*p);
                if (strcmp(id, devWant) == 0) {
                    const char *name = strstr(line, "  ");
                    if (name) {
                        while (*name == ' ' || *name == '\t') name++;
                        Utf8ToW(name, out, cch);
                        TrimW(out);
                        hit = (out[0] != 0);
                    }
                    break;
                }
            }
        }
    }
    fclose(f);
    return hit;
}

/* ---------------- 各字段：Linux ---------------- */
#if defined(__linux__)

static void FillDmi(HWCORE_INFO *info)
{
    wchar_t sysV[64] = L"", sysP[64] = L"", bbV[64] = L"", bbP[64] = L"", chassis[16] = L"";
    ReadText("/sys/class/dmi/id/sys_vendor",       sysV, 64);
    ReadText("/sys/class/dmi/id/product_name",     sysP, 64);
    ReadText("/sys/class/dmi/id/board_vendor",     bbV, 64);
    ReadText("/sys/class/dmi/id/board_name",       bbP, 64);
    ReadText("/sys/class/dmi/id/chassis_type",     chassis, 16);
    ReadText("/sys/class/dmi/id/bios_vendor",      info->biosVendor, 64);
    ReadText("/sys/class/dmi/id/bios_version",     info->biosVersion, 96);
    ReadText("/sys/class/dmi/id/bios_date",        info->biosDate, 32);

    if (sysP[0]) {
        const wchar_t *kind = L"电脑";
        int ct = (int)wcstol(chassis, NULL, 10);
        if (ct == 3 || ct == 4 || ct == 5 || ct == 6 || ct == 7 || ct == 15 || ct == 16) kind = L"台式电脑";
        else if (ct == 8 || ct == 9 || ct == 10 || ct == 14) kind = L"笔记本";
        swprintf(info->machine, HWCORE_TXT, L"%ls %ls %ls", sysV[0] ? sysV : L"", sysP, kind);
        TrimW(info->machine);
        info->srcMachine = HS_SMBIOS;
    } else {
        CopyW(info->machine, HWCORE_TXT, L"未知机型（无 DMI）");
        info->srcMachine = HS_NONE;
    }

    if (bbP[0]) {
        swprintf(info->board, HWCORE_TXT, L"%ls %ls（BIOS %ls）", bbV, bbP, info->biosVersion);
        TrimW(info->board);
        info->srcBoard = HS_SMBIOS;
    } else {
        CopyW(info->board, HWCORE_TXT, L"未检测到主板");
        info->srcBoard = HS_NONE;
    }
    info->srcBios = info->biosVersion[0] ? HS_SMBIOS : HS_NONE;
}

static void FillCpu(HWCORE_INFO *info)
{
    FILE *f = fopen("/proc/cpuinfo", "rb");
    wchar_t name[160] = L"", vendor[32] = L"";
    int cores = 0;
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (!strncasecmp(line, "model name", 10) && !name[0]) {
                char *v = strchr(line, ':');
                if (v) { Utf8ToW(v + 1, name, 160); TrimW(name); }
            } else if (!strncasecmp(line, "vendor_id", 9) && !vendor[0]) {
                char *v = strchr(line, ':');
                if (v) { Utf8ToW(v + 1, vendor, 32); TrimW(vendor); }
            } else if (!strncasecmp(line, "cpu cores", 9)) {
                char *v = strchr(line, ':');
                if (v && !cores) cores = atoi(v + 1);
            }
        }
        fclose(f);
    }
    long threads = sysconf(_SC_NPROCESSORS_ONLN);
    if (!name[0]) CopyW(name, 160, L"未知处理器");
    if (!cores) cores = (int)(threads > 0 ? threads : 1);

    /* 基准频率：cpufreq 基频（kHz） */
    unsigned long long khz = ReadU64("/sys/devices/system/cpu/cpu0/cpufreq/base_frequency");
    if (!khz) khz = ReadU64("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq");
    if (khz) info->cpuBaseMhz = (int)(khz / 1000);
    info->cpuMhz = info->cpuBaseMhz;
    info->cpuCores = cores;
    info->cpuThreads = (int)threads;
    CopyW(info->cpuVendor, 32, vendor);
    CopyW(info->cpuBrand, 128, name);
    swprintf(info->cpu, HWCORE_TXT, L"%ls（%d 核 %d 线程）", name, cores, (int)threads);
    info->srcCpu = HS_SYSFS;
}

static void FillMem(HWCORE_INFO *info)
{
    FILE *f = fopen("/proc/meminfo", "rb");
    unsigned long long kb = 0;
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "MemTotal:", 9)) { kb = strtoull(line + 9, NULL, 10); break; }
        }
        fclose(f);
    }
    if (!kb) { CopyW(info->memSummary, HWCORE_TXT, L"未知"); Warn(info, L"/proc/meminfo 读取失败"); return; }
    info->memTotalMB = kb / 1024ull;
    swprintf(info->memSummary, HWCORE_TXT, L"%llu GB",
             (kb + 512ull * 1024ull) / (1024ull * 1024ull));
    info->srcMem = HS_SYSFS;
    Warn(info, L"Linux 无权限读 DMI Type17，仅内存总量（root + dmidecode 可细化）");
}

static void FillGpu(HWCORE_INFO *info)
{
    DIR *d = opendir("/sys/class/drm");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "card", 4) != 0 || strchr(e->d_name, '-')) continue;
        char path[256];
        char uevent[512];
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/uevent", e->d_name);
        if (ReadFileAll(path, uevent, sizeof(uevent)) <= 0) continue;

        char ven[8] = { 0 }, dev[8] = { 0 };
        char *p = strstr(uevent, "PCI_ID=");
        if (!p) continue;
        if (sscanf(p + 7, "%7[^:]:%7s", ven, dev) != 2) continue;

        wchar_t venW[8] = L"", devW[8] = L"";
        Utf8ToW(ven, venW, 8);
        Utf8ToW(dev, devW, 8);

        wchar_t name[160] = L"";
        if (!PciLookup(ven, dev, name, 160)) {
            wchar_t vn[64] = L"";
            if (!NameResolve(venW, vn, 64)) {
                if (!wcscasecmp(L"10de", venW)) CopyW(vn, 64, L"NVIDIA");
                else if (!wcscasecmp(L"1002", venW)) CopyW(vn, 64, L"AMD");
                else if (!wcscasecmp(L"8086", venW)) CopyW(vn, 64, L"英特尔");
            }
            swprintf(name, 160, L"%ls GPU %ls:%ls", vn, venW, devW);
        }
        CopyW(info->gpu, HWCORE_TXT, name);
        swprintf(info->gpuPnpId, 160, L"PCI\\VEN_%ls&DEV_%ls", venW, devW);
        info->srcGpu = HS_PNP;
        break;
    }
    closedir(d);
    if (!info->gpu[0]) { CopyW(info->gpu, HWCORE_TXT, L"未检测到显卡"); Warn(info, L"无 /sys/class/drm 信息"); }
}

static void FillDisk(HWCORE_INFO *info)
{
    DIR *d = opendir("/sys/block");
    struct dirent *e;
    if (!d) return;
    while ((e = readdir(d))) {
        char path[320];
        char model[128] = { 0 };
        unsigned long long sectors, bytes, gb;
        int rot;
        wchar_t modelW[128] = L"";
        const wchar_t *kind;
        BOOL hasCap;

        if (e->d_name[0] == '.') continue;
        if (!IsRealDisk(e->d_name)) continue;

        snprintf(path, sizeof(path), "/sys/block/%s/device/model", e->d_name);
        ReadLineFile(path, model, sizeof(model));
        if (!model[0]) {
            snprintf(path, sizeof(path), "/sys/block/%s/device/../model", e->d_name);
            ReadLineFile(path, model, sizeof(model));
        }
        if (!model[0]) continue;

        snprintf(path, sizeof(path), "/sys/block/%s/size", e->d_name);
        sectors = ReadU64(path);
        if (!sectors) continue;

        Utf8ToW(model, modelW, 128);
        TrimW(modelW);

        snprintf(path, sizeof(path), "/sys/block/%s/queue/rotational", e->d_name);
        rot = (int)ReadU64(path);
        info->diskIsSsd = rot ? 0 : 1;

        bytes = sectors * 512ull;
        info->diskBytes = bytes;
        gb = (bytes + 500000000ull) / 1000000000ull;
        kind = info->diskIsSsd ? L"固态硬盘" : L"机械硬盘";
        hasCap = (wcsstr(modelW, L"TB") || wcsstr(modelW, L"GB"));
        if (gb >= 1000 && !hasCap) {
            wchar_t cap[32];
            swprintf(cap, 32, L"%.0fTB", (double)gb / 1000.0);
            swprintf(info->disk, HWCORE_TXT, L"%ls %ls（%llu GB / %ls）", modelW, cap, gb, kind);
        } else {
            swprintf(info->disk, HWCORE_TXT, L"%ls（%llu GB / %ls）", modelW, gb, kind);
        }
        TrimW(info->disk);
        info->srcDisk = HS_SYSFS;
        break;
    }
    closedir(d);
    if (!info->disk[0]) { CopyW(info->disk, HWCORE_TXT, L"未检测到硬盘"); Warn(info, L"/sys/block 无固定磁盘"); }
}

static void FillNet(HWCORE_INFO *info)
{
    DIR *d = opendir("/sys/class/net");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
        char path[320], uevent[512] = { 0 };
        snprintf(path, sizeof(path), "/sys/class/net/%s/device/uevent", e->d_name);
        if (ReadFileAll(path, uevent, sizeof(uevent)) <= 0) continue;   /* 虚拟口没有 device */

        char ven[8] = { 0 }, dev[8] = { 0 };
        char *p = strstr(uevent, "PCI_ID=");
        if (p) sscanf(p + 7, "%7[^:]:%7s", ven, dev);

        wchar_t name[160] = L"";
        if (ven[0] && !PciLookup(ven, dev, name, 160)) {
            Utf8ToW(e->d_name, name, 160);
        }
        if (!name[0]) Utf8ToW(e->d_name, name, 160);
        CopyW(info->net, HWCORE_TXT, name);
        info->srcNet = HS_SYSFS;
        break;
    }
    closedir(d);
    if (!info->net[0]) { CopyW(info->net, HWCORE_TXT, L"未检测到物理网卡"); Warn(info, L"/sys/class/net 无物理口"); }
}

static void FillAudio(HWCORE_INFO *info)
{
    FILE *f = fopen("/proc/asound/cards", "rb");
    if (!f) { CopyW(info->audio, HWCORE_TXT, L"未检测到声卡"); return; }
    char line[256];
    wchar_t best[160] = L"";
    while (fgets(line, sizeof(line), f)) {
        char *br = strchr(line, '[');
        char *dash = strstr(line, " - ");
        if (!br || !dash) continue;
        char name[160];
        snprintf(name, sizeof(name), "%s", dash + 3);
        char *nl = strpbrk(name, "\r\n");
        if (nl) *nl = 0;
        Utf8ToW(name, best, 160);
        TrimW(best);
        if (best[0]) break;
    }
    fclose(f);
    if (best[0]) { CopyW(info->audio, HWCORE_TXT, best); info->srcAudio = HS_SYSFS; }
    else { CopyW(info->audio, HWCORE_TXT, L"未检测到声卡"); }
}

static void FillMonitor(HWCORE_INFO *info)
{
    DIR *d = opendir("/sys/class/drm");
    if (!d) return;
    struct dirent *e;
    int count = 0;
    wchar_t first[160] = L"";
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "card", 4) != 0) continue;
        if (!strchr(e->d_name, '-')) continue;
        char path[320];
        snprintf(path, sizeof(path), "/sys/class/drm/%s/status", e->d_name);
        char st[32] = { 0 };
        if (ReadLineFile(path, st, sizeof(st)) <= 0 || strcmp(st, "connected") != 0) continue;
        count++;

        wchar_t nm[64] = L"";
        double inch = 0;
        snprintf(path, sizeof(path), "/sys/class/drm/%s/edid", e->d_name);
        {
            FILE *f = fopen(path, "rb");
            if (f) {
                unsigned char edid[512];
                size_t n = fread(edid, 1, sizeof(edid), f);
                fclose(f);
                if (n >= 0x48) {
                    int blk;
                    for (blk = 0x36; blk + 18 <= 0x6E; blk += 18) {
                        if (edid[blk] == 0 && edid[blk + 1] == 0 && edid[blk + 3] == 0xFC) {
                            int k = 0, t;
                            for (t = 5; t < 18 && edid[blk + t] && edid[blk + t] != 0x0A && k < 63; t++)
                                nm[k++] = (wchar_t)edid[blk + t];
                            nm[k] = 0;
                            break;
                        }
                    }
                    int hcm = edid[0x15], vcm = edid[0x16];
                    inch = (hcm > 0 && vcm > 0) ? sqrt((double)hcm * hcm + (double)vcm * vcm) / 2.54 : 0;
                }
            }
        }
        if (!first[0]) {
            if (nm[0] && inch > 0) swprintf(first, 160, L"%ls（%.1f 英寸）", nm, inch);
            else if (nm[0]) CopyW(first, 160, nm);
            else {   /* 无 EDID（虚拟机/采集受限）：至少报接口名（去掉 cardN- 前缀） */
                const char *conn = strchr(e->d_name, '-');
                Utf8ToW(conn ? conn + 1 : e->d_name, first, 160);
            }
            info->monitorInch = inch;
        }
    }
    closedir(d);
    info->monitorCount = count;
    if (first[0]) { CopyW(info->monitor, HWCORE_TXT, first); info->srcMonitor = HS_SYSFS; }
    else { CopyW(info->monitor, HWCORE_TXT, L"未检测到显示器"); }
}

static void FillMisc(HWCORE_INFO *info)
{
    /* 系统：/etc/os-release */
    FILE *f = fopen("/etc/os-release", "rb");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12;
                char *q = strpbrk(v, "\r\n");
                if (q) *q = 0;
                if (*v == '"') { v++; char *e2 = strchr(v, '"'); if (e2) *e2 = 0; }
                Utf8ToW(v, info->os, HWCORE_TXT);
                info->srcOs = HS_SYSFS;
                break;
            }
        }
        fclose(f);
    }
    if (!info->os[0]) CopyW(info->os, HWCORE_TXT, L"Linux");
}

#elif defined(__APPLE__)

static void SysctlStr(const char *name, wchar_t *out, int cch)
{
    char buf[512]; size_t len = sizeof(buf);
    out[0] = 0;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && len) {
        Utf8ToW(buf, out, cch);
        TrimW(out);
    }
}

static void FillMac(HWCORE_INFO *info)
{
    wchar_t model[128] = L""; SysctlStr("hw.model", model, 128);
    CopyW(info->machine, HWCORE_TXT, model[0] ? model : L"Mac");
    info->srcMachine = HS_SYSFS;

    uint64_t memsize = 0; size_t len = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) == 0 && memsize) {
        info->memTotalMB = memsize / (1024ull * 1024ull);
        swprintf(info->memSummary, HWCORE_TXT, L"%llu GB", memsize / (1024ull * 1024ull * 1024ull));
        info->srcMem = HS_SYSFS;
    }

    wchar_t brand[128] = L""; SysctlStr("machdep.cpu.brand_string", brand, 128);
    int ncpu = 0; len = sizeof(ncpu);
    sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0);
    if (brand[0]) {
        swprintf(info->cpu, HWCORE_TXT, L"%ls（%d 核）", brand, ncpu > 0 ? ncpu : 1);
        info->cpuCores = ncpu;
        info->cpuThreads = ncpu;
        info->srcCpu = HS_SYSFS;
    }

    wchar_t ver[64] = L""; SysctlStr("kern.osproductversion", ver, 64);
    wchar_t build[64] = L""; SysctlStr("kern.osversion", build, 64);
    swprintf(info->os, HWCORE_TXT, L"macOS %ls（%ls）", ver[0] ? ver : L"—", build[0] ? build : L"—");
    info->srcOs = HS_SYSFS;

    CopyW(info->board, HWCORE_TXT, model);
    info->srcBoard = HS_SYSFS;

    CopyW(info->gpu, HWCORE_TXT, L"未检测到显卡");
    CopyW(info->disk, HWCORE_TXT, L"未检测到硬盘");
    CopyW(info->monitor, HWCORE_TXT, L"未检测到显示器");
    CopyW(info->net, HWCORE_TXT, L"未检测到网卡");
    CopyW(info->audio, HWCORE_TXT, L"未检测到声卡");
    Warn(info, L"macOS 后端目前只覆盖 机型/系统/CPU/内存（sysctl）；GPU/磁盘/显示器需要 IOKit，未实现");
}

#endif

/* ---------------- 传感器（POSIX：只读 sysfs，不做采集） ---------------- */
static int NthBlockDev(int index, char *name, int cch)
{
#if defined(__linux__)
    DIR *d = opendir("/sys/block");
    struct dirent *e;
    int n = 0;
    if (!d) return 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!IsRealDisk(e->d_name)) continue;
        if (n == index) { snprintf(name, cch, "%s", e->d_name); closedir(d); return 1; }
        n++;
    }
    closedir(d);
#else
    (void)index; (void)name; (void)cch;
#endif
    return 0;
}

static int DiskTempByHwmon(const char *dev, double *celsius)
{
#if defined(__linux__)
    char hb[320], tp[380], v[32];
    const char *roots[2];
    int k;
    roots[0] = "/sys/block/%s/device/hwmon";
    roots[1] = "/sys/block/%s/device/../hwmon";
    for (k = 0; k < 2; k++) {
        DIR *hd;
        struct dirent *he;
        snprintf(hb, sizeof(hb), roots[k], dev);
        hd = opendir(hb);
        if (!hd) continue;
        while ((he = readdir(hd))) {
            long mv;
            if (strncmp(he->d_name, "hwmon", 5)) continue;
            snprintf(tp, sizeof(tp), "%s/%s/temp1_input", hb, he->d_name);
            if (ReadLineFile(tp, v, sizeof(v)) <= 0) continue;
            mv = strtol(v, NULL, 10);
            if (mv > 1000 && mv < 150000) { *celsius = mv / 1000.0; closedir(hd); return 1; }
        }
        closedir(hd);
    }
#else
    (void)dev; (void)celsius;
#endif
    return 0;
}

/* Linux 的真实核心温度：/dev/cpu/0/msr（需 root + modprobe msr），与 Windows 的
 * WinRing0 读 MSR 0x19C/0x1A2 完全同源；没有权限就退回 /sys/class/thermal。 */
static int LxReadMsr(int cpu, unsigned long long msr, unsigned long long *val)
{
#if defined(__linux__)
    char path[64];
    int fd;
    snprintf(path, sizeof(path), "/dev/cpu/%d/msr", cpu);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    if (pread(fd, val, sizeof(*val), (off_t)msr) != (ssize_t)sizeof(*val)) {
        close(fd);
        return 0;
    }
    close(fd);
    return 1;
#else
    (void)cpu; (void)msr; (void)val;
    return 0;
#endif
}

int WINAPI HWCORE_GetCpuTemp(double *celsius)
{
#if defined(__linux__)
    DIR *d;
    struct dirent *e;
    double best = -1.0;
    unsigned long long v;
    if (!celsius) return -2;

    if (LxReadMsr(0, 0x1A2, &v)) {                 /* TjMax */
        unsigned tjmax = (unsigned)((v >> 16) & 0xFF);
        if (tjmax >= 60 && tjmax <= 130 && LxReadMsr(0, 0x19C, &v)) {
            unsigned valid = (unsigned)((v >> 31) & 1);
            unsigned off = (unsigned)((v >> 16) & 0x7F);
            if (valid && off > 0 && off <= 110) {
                *celsius = (double)((long)tjmax - (long)off);
                return 0;
            }
        }
    }

    /* hwmon（coretemp / k10temp / zenpower / cpu_thermal）—— 不需要 root，优先于 thermal */
    {
        int h;
        for (h = 0; h < 16; h++) {
            char hp[256], hn[64] = { 0 }, hv[32];
            FILE *hf;
            snprintf(hp, sizeof(hp), "/sys/class/hwmon/hwmon%d/name", h);
            hf = fopen(hp, "rb");
            if (!hf) continue;
            if (fscanf(hf, "%63s", hn) != 1) hn[0] = 0;
            fclose(hf);
            if (!(strstr(hn, "coretemp") || strstr(hn, "k10temp") ||
                  strstr(hn, "zenpower") || strstr(hn, "cpu"))) continue;
            snprintf(hp, sizeof(hp), "/sys/class/hwmon/hwmon%d/temp1_input", h);
            if (ReadLineFile(hp, hv, sizeof(hv)) > 0) {
                long mv = strtol(hv, NULL, 10);
                if (mv > 1000 && mv < 150000) { *celsius = mv / 1000.0; return 0; }
            }
        }
    }

    d = opendir("/sys/class/thermal");
    if (!d) return -1;
    while ((e = readdir(d))) {
        char tp[320], ty[64] = { 0 }, v[32];
        long mv;
        if (strncmp(e->d_name, "thermal_zone", 12)) continue;
        snprintf(tp, sizeof(tp), "/sys/class/thermal/%s/temp", e->d_name);
        if (ReadLineFile(tp, v, sizeof(v)) <= 0) continue;
        mv = strtol(v, NULL, 10);
        if (mv <= 0) continue;
        snprintf(tp, sizeof(tp), "/sys/class/thermal/%s/type", e->d_name);
        ReadLineFile(tp, ty, sizeof(ty));
        if (!strncmp(ty, "x86_pkg_temp", 12) || !strncmp(ty, "cpu", 3)) {
            best = mv / 1000.0;
            break;
        }
        if (mv / 1000.0 > best) best = mv / 1000.0;
    }
    closedir(d);
    if (best < 0) return -1;
    *celsius = best;
    return 0;
#else
    (void)celsius;
    return -1;
#endif
}

int WINAPI HWCORE_GetGpuCount(int *count)
{
#if defined(__linux__)
    DIR *d;
    struct dirent *e;
    int n = 0;
    if (!count) return -2;
    d = opendir("/sys/class/drm");
    if (!d) return -1;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "card", 4)) continue;
        if (strchr(e->d_name, '-')) continue;
        n++;
    }
    closedir(d);
    if (n <= 0) return -1;
    *count = n;
    return 0;
#else
    (void)count;
    return -1;
#endif
}

int WINAPI HWCORE_GetGpuTemp(int index, double *celsius)
{
#if defined(__linux__)
    char base[320];
    DIR *hd;
    struct dirent *he;
    if (!celsius || index < 0) return -2;
    snprintf(base, sizeof(base), "/sys/class/drm/card%d/device/hwmon", index);
    hd = opendir(base);
    if (!hd) return -1;
    while ((he = readdir(hd))) {
        char tp[420], v[32];
        long mv;
        if (strncmp(he->d_name, "hwmon", 5)) continue;
        snprintf(tp, sizeof(tp), "%s/%s/temp1_input", base, he->d_name);
        if (ReadLineFile(tp, v, sizeof(v)) <= 0) continue;
        mv = strtol(v, NULL, 10);
        if (mv > 1000 && mv < 150000) { *celsius = mv / 1000.0; closedir(hd); return 0; }
    }
    closedir(hd);
    return -1;
#else
    (void)index; (void)celsius;
    return -1;
#endif
}

int WINAPI HWCORE_GetGpuLoad(int index, int *percent)
{
#if defined(__linux__)
    char tp[360], v[32];
    if (!percent || index < 0) return -2;
    snprintf(tp, sizeof(tp), "/sys/class/drm/card%d/device/gpu_busy_percent", index);
    if (ReadLineFile(tp, v, sizeof(v)) <= 0) return -1;
    *percent = (int)strtol(v, NULL, 10);
    return 0;
#else
    (void)index; (void)percent;
    return -1;
#endif
}

int WINAPI HWCORE_GetDiskCount(int *count)
{
#if defined(__linux__)
    DIR *d;
    struct dirent *e;
    int n = 0;
    if (!count) return -2;
    d = opendir("/sys/block");
    if (!d) return -1;
    while ((e = readdir(d))) {
        char model[128] = { 0 }, path[320];
        if (e->d_name[0] == '.') continue;
        if (!IsRealDisk(e->d_name)) continue;
        snprintf(path, sizeof(path), "/sys/block/%s/device/model", e->d_name);
        ReadLineFile(path, model, sizeof(model));
        if (model[0]) n++;
    }
    closedir(d);
    if (n <= 0) return -1;
    *count = n;
    return 0;
#else
    (void)count;
    return -1;
#endif
}

int WINAPI HWCORE_GetDiskTemp(int index, double *celsius)
{
#if defined(__linux__)
    char dev[64];
    if (!celsius || index < 0) return -2;
    if (!NthBlockDev(index, dev, sizeof(dev))) return -1;
    if (!DiskTempByHwmon(dev, celsius)) return -1;
    return 0;
#else
    (void)index; (void)celsius;
    return -1;
#endif
}

int WINAPI HWCORE_GetDiskHealth(int index, int *healthPct, int *powerOnHours)
{
#if defined(__linux__)
    /* ★ 2026-11-29：Linux 内核**不把 SMART 暴露到 sysfs**（只有温度走 hwmon），
     *   所以这里照 hdparm/smartmontools 生态的通用做法：调 `smartctl -A -H` 再解析文本。
     *   没装 smartmontools ⇒ popen 失败 ⇒ 返回 -1（界面显示"未读取"，不报错）✓
     *   解析口径：
     *     · NVMe："Percentage Used: 3%"  → health = 100 - 3
     *             "Power On Hours: 1,234"
     *     · SATA："Power_On_Hours ... 1234"（属性表行）
     *             "SMART overall-health self-assessment test result: PASSED" → 100
     */
    char dev[64], cmd[256], line[512];
    char path[96];
    FILE *p;
    int pct = -1, hours = -1, health = -1;
    if (!healthPct && !powerOnHours) return -2;
    if (index < 0) return -2;
    if (!NthBlockDev(index, dev, sizeof(dev))) return -1;
    snprintf(path, sizeof(path), "/dev/%s", dev);
    snprintf(cmd, sizeof(cmd), "smartctl -A -H %s 2>/dev/null", path);
    p = popen(cmd, "r");
    if (!p) return -1;
    while (fgets(line, sizeof(line), p)) {
        char *c;
        if ((c = strstr(line, "Percentage Used:")) != NULL) {
            pct = atoi(c + 16);
        } else if ((c = strstr(line, "Power On Hours:")) != NULL) {
            hours = atoi(c + 16);
        } else if ((c = strstr(line, "Power_On_Hours")) != NULL) {
            char *n = c + 15;
            while (*n && (*n < '0' || *n > '9')) n++;
            if (*n) hours = atoi(n);
        } else if (strstr(line, "overall-health self-assessment test result: PASSED")) {
            health = 100;
        } else if (strstr(line, "overall-health self-assessment test result: FAILED")) {
            health = 0;
        } else if (strstr(line, "SMART Health Status: OK")) {
            health = 100;
        }
    }
    pclose(p);
    if (pct >= 0) health = 100 - pct;
    if (health < 0 && hours < 0) return -1;
    if (healthPct) *healthPct = health < 0 ? 0 : health;
    if (powerOnHours) *powerOnHours = hours < 0 ? 0 : hours;
    return 0;
#else
    (void)index; (void)healthPct; (void)powerOnHours;
    return -1;
#endif
}

int WINAPI HWCORE_GetFanSpeed(int index, int *rpm)
{
#if defined(__linux__)
    DIR *d;
    struct dirent *e;
    int n = 0;
    if (!rpm || index < 0) return -2;
    d = opendir("/sys/class/hwmon");
    if (!d) return -1;
    while ((e = readdir(d))) {
        char tp[320], v[32];
        if (strncmp(e->d_name, "hwmon", 5)) continue;
        snprintf(tp, sizeof(tp), "/sys/class/hwmon/%s/fan1_input", e->d_name);
        if (ReadLineFile(tp, v, sizeof(v)) <= 0) continue;
        if (n == index) { *rpm = (int)strtol(v, NULL, 10); closedir(d); return 0; }
        n++;
    }
    closedir(d);
#else
    (void)index; (void)rpm;
#endif
    return -1;
}

int WINAPI HWCORE_CollectInfo(HWCORE_INFO *info)
{
    if (!info) return -1;
    ResetInfo(info);
    info->flags |= HWCORE_F_POSIX;

#if defined(__linux__)
    FillDmi(info);
    FillMisc(info);
    FillCpu(info);
    FillMem(info);
    FillGpu(info);
    FillDisk(info);
    FillNet(info);
    FillAudio(info);
    FillMonitor(info);
#elif defined(__APPLE__)
    FillMac(info);
#endif
    return 0;
}

DWORD WINAPI HWCORE_GetVersion(void) { return HWCORE_VERSION; }

/* ★ 2026-11-29：平台编号（0=Windows 1=Linux 2=macOS 3=其它） */
int WINAPI HWCORE_GetPlatform(void)
{
#if defined(__linux__)
    return 1;
#elif defined(__APPLE__)
    return 2;
#else
    return 3;
#endif
}

/* ============================================================================
 * ★ 2026-11-29：**Linux 上的 SIO 等价物** —— /sys/class/hwmon（lm-sensors 那套）
 * ----------------------------------------------------------------------------
 * Windows 侧的主板温度/风扇/电压是 Super-IO 芯片读数；Linux 内核（it87 / nct6775 /
 * f71882fg 这些驱动，源头就是 lm-sensors 项目）已经把同一批传感器暴露成 sysfs：
 *   /sys/class/hwmon/hwmonN/tempX_input   （毫摄氏度）
 *   /sys/class/hwmon/hwmonN/fanX_input    （RPM）
 *   /sys/class/hwmon/hwmonN/inX_input     （毫伏）
 * 所以这里不碰硬件，只把 sysfs 的数字换算成与 Windows 相同的口径 ✓
 *   · 温度：毫摄氏度 / 1000 → ℃（无效值 0 / 越界一律跳过）
 *   · 电压：毫伏 / 1000 → V
 *   · 风扇：RPM 原值
 * 上限：各 32 路（够用；再多也是虚拟传感器的噪声）
 * ========================================================================== */
#if defined(__linux__)
#define LN_SENSOR_MAX 32
static int   g_lnTempN = 0, g_lnFanN = 0, g_lnVoltN = 0;
static double g_lnTemp[LN_SENSOR_MAX];
static int   g_lnFan[LN_SENSOR_MAX];
static double g_lnVolt[LN_SENSOR_MAX];
static int   g_lnScanned = 0;

static int LnReadMilli(const char *path, double *out)   /* 读一个整数文件，返回是否成功 */
{
    FILE *f = fopen(path, "rb");
    long v = 0;
    if (!f) return 0;
    if (fscanf(f, "%ld", &v) != 1) { fclose(f); return 0; }
    fclose(f);
    if (out) *out = (double)v;
    return 1;
}

static void LnScanHwmon(void)
{
    int h, i;
    char p[256];
    double mv;
    if (g_lnScanned) return;
    g_lnScanned = 1;
    for (h = 0; h < 16 && (g_lnTempN < LN_SENSOR_MAX || g_lnFanN < LN_SENSOR_MAX); h++) {
        /* 该 hwmon 存在吗；顺带读 name —— CPU 专属的（coretemp/k10temp/zenpower）
         * 温度走 HWCORE_GetCpuTemp，不再混进"主板温度"通道。 */
        char hname[64] = { 0 };
        int isCpu;
        snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/name", h);
        {
            FILE *f = fopen(p, "rb");
            if (!f) continue;
            if (fscanf(f, "%63s", hname) != 1) hname[0] = 0;
            fclose(f);
        }
        isCpu = (strstr(hname, "coretemp") || strstr(hname, "k10temp") ||
                 strstr(hname, "zenpower") || strstr(hname, "cpu")) != NULL;
        for (i = 1; !isCpu && i <= 16 && g_lnTempN < LN_SENSOR_MAX; i++) {
            snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/temp%d_input", h, i);
            if (!LnReadMilli(p, &mv)) continue;
            if (mv <= 0) continue;
            {
                double c = mv / 1000.0;
                if (c > 0.0 && c <= 125.0) g_lnTemp[g_lnTempN++] = c;
            }
        }
        for (i = 1; i <= 16 && g_lnFanN < LN_SENSOR_MAX; i++) {
            snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/fan%d_input", h, i);
            if (!LnReadMilli(p, &mv)) continue;
            g_lnFan[g_lnFanN++] = (int)mv;
        }
        for (i = 0; i <= 16 && g_lnVoltN < LN_SENSOR_MAX; i++) {
            snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/in%d_input", h, i);
            if (!LnReadMilli(p, &mv)) continue;
            if (mv <= 0) continue;
            g_lnVolt[g_lnVoltN++] = mv / 1000.0;
        }
    }
}
#endif /* __linux__ */

/* ============================================================================
 * ★ 2026-11-29：**Windows 专属能力的 POSIX 降级桩**（用户要求跨平台一致）
 * ----------------------------------------------------------------------------
 * 为什么要有：lib/Hw.leno 是**一套门面**，Windows/Linux/macOS 共用同一份 Leno 代码。
 *   如果 .so 里少一个导出符号，Leno 侧编译不报错、运行时一调就崩 —— 必须在导出层面补齐。
 * 口径（与 Windows 侧"读不到"完全一致）：
 *   · 返回 -1  = 该能力在此平台不可用（调用方据此显示"— / 未读取"）
 *   · 返回 0   = 成功但没有数据（如 count=0）
 * 说明：这些能力目前只有 Windows 后端实现（SIO/主板传感器、MSR、PDH、电池、NVMe 写入量）；
 *   Linux 的等价数据在 hw_posix.c 上面那些 sysfs 实现里（有就继续用），
 *   这里只补"Windows 有、POSIX 没有"的符号，**不改已有行为** ✓
 * ========================================================================== */
/* ============ 静态信息 JSON（POSIX）============
 * Windows 侧的 HWCORE_InfoJson 在 hwcore.c；这里给 Linux/macOS 补一份同 schema 的实现，
 * 否则 Leno 只走 JSON、静态信息会全空。schema 与 hw_info.leno 的字段一一对应。 */
typedef struct { char *buf; int cch; int pos; int truncated; } PJSON;

static void JPut(PJSON *j, const char *s)
{
    int i;
    for (i = 0; s[i]; i++) {
        if (j->pos >= j->cch - 2) { j->truncated = 1; break; }
        j->buf[j->pos++] = s[i];
    }
    j->buf[j->pos] = 0;
}

/* wchar_t（Linux/macOS 上是 UTF-32）→ 带转义的 UTF-8 JSON 字符串 */
static void JWStr(PJSON *j, const wchar_t *w)
{
    JPut(j, "\"");
    if (w) {
        for (; *w; w++) {
            unsigned cp = (unsigned)*w;
            char e[8];
            if (cp == '"' || cp == '\\') {
                e[0] = '\\'; e[1] = (char)cp; e[2] = 0; JPut(j, e);
            } else if (cp < 0x20) {
                sprintf(e, "\\u%04X", cp); JPut(j, e);
            } else if (cp < 0x80) {
                e[0] = (char)cp; e[1] = 0; JPut(j, e);
            } else if (cp < 0x800) {
                e[0] = (char)(0xC0 | (cp >> 6));
                e[1] = (char)(0x80 | (cp & 0x3F)); e[2] = 0; JPut(j, e);
            } else if (cp < 0x10000) {
                e[0] = (char)(0xE0 | (cp >> 12));
                e[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                e[2] = (char)(0x80 | (cp & 0x3F)); e[3] = 0; JPut(j, e);
            } else {
                e[0] = (char)(0xF0 | (cp >> 18));
                e[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                e[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                e[3] = (char)(0x80 | (cp & 0x3F)); e[4] = 0; JPut(j, e);
            }
        }
    }
    JPut(j, "\"");
}

static void JKey(PJSON *j, const char *key) { JPut(j, "\""); JPut(j, key); JPut(j, "\":"); }
static void JInt(PJSON *j, const char *key, long long v)
{
    char t[96];
    sprintf(t, "\"%s\":%lld,", key, v);
    JPut(j, t);
}

/* 宽字符拼接（不依赖 %s/%ls 在 glibc swprintf 里的歧义） */
static void WCscat(wchar_t *dst, size_t cch, const wchar_t *src)
{
    size_t n = wcslen(dst);
    if (n >= cch - 1 || !src) return;
    wcsncat(dst, src, cch - 1 - n);
}

int WINAPI HWCORE_InfoJson(char *buf, int cch, int *outLen)
{
    HWCORE_INFO info;
    PJSON j;
    wchar_t bios[256];
    int i, rc;

    if (!buf || cch < 128) return -2;
    if (outLen) *outLen = 0;
    j.buf = buf; j.cch = cch; j.pos = 0; j.truncated = 0;
    buf[0] = 0;
    rc = HWCORE_CollectInfo(&info);
    if (rc < 0) return rc;

    JPut(&j, "{\"ok\":1,");
    JInt(&j, "version", (long long)HWCORE_GetVersion());
    JInt(&j, "usedMs", info.usedMs);
    JInt(&j, "flags", (long long)info.flags);

    JKey(&j, "machine"); JWStr(&j, info.machine); JPut(&j, ",");
    JKey(&j, "os");      JWStr(&j, info.os);      JPut(&j, ",");
    JKey(&j, "cpu");     JWStr(&j, info.cpu);     JPut(&j, ",");
    JInt(&j, "cpuCores", info.cpuCores);
    JInt(&j, "cpuThreads", info.cpuThreads);
    JInt(&j, "cpuMhz", info.cpuMhz);
    JInt(&j, "cpuBaseMhz", info.cpuBaseMhz);

    JKey(&j, "mem");     JWStr(&j, info.memSummary); JPut(&j, ",");
    JInt(&j, "memTotalMB", (long long)info.memTotalMB);
    JInt(&j, "memCount", info.memCount);

    JKey(&j, "gpu");     JWStr(&j, info.gpu);     JPut(&j, ",");
    JKey(&j, "gpuPnpId"); JWStr(&j, info.gpuPnpId); JPut(&j, ",");
    JInt(&j, "gpuVramMB", (long long)info.gpuVramMB);

    JKey(&j, "board");   JWStr(&j, info.board);   JPut(&j, ",");
    bios[0] = 0;
    WCscat(bios, 256, info.biosVendor);
    WCscat(bios, 256, L" ");
    WCscat(bios, 256, info.biosVersion);
    WCscat(bios, 256, L" (");
    WCscat(bios, 256, info.biosDate);
    WCscat(bios, 256, L")");
    JKey(&j, "bios");    JWStr(&j, bios);         JPut(&j, ",");

    JKey(&j, "monitor"); JWStr(&j, info.monitor);  JPut(&j, ",");
    JInt(&j, "monitorCount", info.monitorCount);
    JInt(&j, "monitorInchX10", (long long)(info.monitorInch * 10));

    JKey(&j, "disk");    JWStr(&j, info.disk);    JPut(&j, ",");
    JInt(&j, "diskBytes", (long long)info.diskBytes);
    JInt(&j, "diskIsSsd", info.diskIsSsd);

    JKey(&j, "net");     JWStr(&j, info.net);     JPut(&j, ",");
    JKey(&j, "audio");   JWStr(&j, info.audio);   JPut(&j, ",");

    JPut(&j, "\"memdev\":[");
    for (i = 0; i < info.memCount && i < HWCORE_MAX_MEMDEV && i < 8; i++) {
        char t[64];
        if (i) JPut(&j, ",");
        JPut(&j, "{\"slot\":");   JWStr(&j, info.mem[i].slot);
        JPut(&j, ",\"vendor\":"); JWStr(&j, info.mem[i].vendorName[0] ? info.mem[i].vendorName : info.mem[i].vendor);
        JPut(&j, ",\"part\":");   JWStr(&j, info.mem[i].part);
        sprintf(t, ",\"sizeMB\":%d,\"speedMTs\":%d}", info.mem[i].sizeMB, info.mem[i].speedMTs);
        JPut(&j, t);
    }
    JPut(&j, "],");

    JKey(&j, "warnings"); JWStr(&j, info.warnings);
    JPut(&j, "}");
    if (j.truncated) {
        int need = j.pos * 2 + 512;
        if (outLen) *outLen = need;
        return -need;
    }
    if (outLen) *outLen = j.pos;
    return 0;
}

int WINAPI HWCORE_CpuInfoJson(char *buf, int cch)
{
    (void)buf; (void)cch;
    return -1;
}

/* 显式释放驱动服务 —— POSIX 没有内核驱动可删，恒返回 0（与 Windows "没有可删的" 同口径）。
 * ★ 必须导出：Leno 侧 clib 声明并会调用它，少这个符号就是运行期"找不到函数"。 */
int WINAPI HWCORE_ShutdownDrivers(void)
{
    return 0;
}

#if defined(__linux__)
/* ---- Linux：hwmon 真实现（见上面的 LnScanHwmon） ---- */
int WINAPI HWCORE_GetBoardTempCount(int *count)
{
    LnScanHwmon();
    if (count) *count = g_lnTempN;
    return g_lnTempN > 0 ? 0 : -1;
}

int WINAPI HWCORE_GetBoardTemp(int index, double *celsius)
{
    LnScanHwmon();
    if (!celsius || index < 0 || index >= g_lnTempN) return -2;
    *celsius = g_lnTemp[index];
    return 0;
}

int WINAPI HWCORE_GetSioFanCount(int *count)
{
    LnScanHwmon();
    if (count) *count = g_lnFanN;
    return g_lnFanN > 0 ? 0 : -1;
}

int WINAPI HWCORE_GetSioFanSpeed(int index, int *rpm)
{
    LnScanHwmon();
    if (!rpm || index < 0 || index >= g_lnFanN) return -2;
    *rpm = g_lnFan[index];
    return 0;
}

int WINAPI HWCORE_GetSioVoltCount(int *count)
{
    LnScanHwmon();
    if (count) *count = g_lnVoltN;
    return g_lnVoltN > 0 ? 0 : -1;
}

int WINAPI HWCORE_GetSioVolt(int index, double *volts)
{
    LnScanHwmon();
    if (!volts || index < 0 || index >= g_lnVoltN) return -2;
    *volts = g_lnVolt[index];
    return 0;
}

/* Linux 下超频/驱动通道没有（不走 Super-IO，也就没有"驱动装载"概念） */
int WINAPI HWCORE_GetSioInfo(int *chipId, int *revision, int *basePort)
{
    (void)chipId; (void)revision; (void)basePort;
    return -1;
}

int WINAPI HWCORE_GetSioRawId(int *chipId, int *revision, int *cfgPort)
{
    (void)chipId; (void)revision; (void)cfgPort;
    return -1;
}

int WINAPI HWCORE_GetSioDrvDiag(int *stage, int *sysErr)
{
    (void)stage; (void)sysErr;
    return -1;
}

int WINAPI HWCORE_GetSioTempNameId(int index) { (void)index; return 0; }

int WINAPI HWCORE_GetSioModelId(void) { return 0; }

int WINAPI HWCORE_GetSioVoltNameId(int index) { (void)index; return 0; }

/* ---- CPU / 内存 / 电池：/proc 与 /sys/class/power_supply（psutil、gopsutil 同源） ---- */
int WINAPI HWCORE_GetCpuLoad(int *percent)
{
    static long long prevTotal = 0, prevIdle = 0;
    static int have = 0;
    FILE *f = fopen("/proc/stat", "rb");
    char line[256];
    long long v[10];
    int i;
    long long total = 0, idle;
    if (!f) return -1;
    if (!fgets(line, sizeof(line), f)) { fclose(f); return -1; }
    fclose(f);
    memset(v, 0, sizeof(v));
    if (sscanf(line, "cpu %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]) < 4)
        return -1;
    for (i = 0; i < 10; i++) total += v[i];
    idle = v[3] + v[4];
    if (!have) { prevTotal = total; prevIdle = idle; have = 1; if (percent) *percent = 0; return 0; }
    {
        long long dt = total - prevTotal, di = idle - prevIdle;
        prevTotal = total; prevIdle = idle;
        if (percent) {
            if (dt <= 0) *percent = 0;
            else {
                int p = (int)((dt - di) * 100 / dt);
                if (p < 0) p = 0;
                if (p > 100) p = 100;
                *percent = p;
            }
        }
    }
    return 0;
}

int WINAPI HWCORE_GetMemLoad(int *percent)
{
    FILE *f = fopen("/proc/meminfo", "rb");
    char k[64];
    long long val, total = 0, avail = 0;
    char unit[16];
    if (!f) return -1;
    while (fscanf(f, "%63s %lld %15s", k, &val, unit) == 3) {
        if (strcmp(k, "MemTotal:") == 0) total = val;
        else if (strcmp(k, "MemAvailable:") == 0) avail = val;
        if (total > 0 && avail > 0) break;
    }
    fclose(f);
    if (total <= 0) return -1;
    if (percent) *percent = (int)((total - avail) * 100 / total);
    return 0;
}

int WINAPI HWCORE_GetBattery(int *percent, int *onAc)
{
    double cap = 0;
    char st[64] = {0};
    FILE *f;
    if (!percent || !onAc) return -2;
    if (!LnReadMilli("/sys/class/power_supply/BAT0/capacity", &cap)) return -1;
    f = fopen("/sys/class/power_supply/BAT0/status", "rb");
    if (f) { if (!fgets(st, sizeof(st), f)) st[0] = 0; fclose(f); }
    *percent = (int)cap;
    *onAc = (strncmp(st, "Discharging", 11) == 0) ? 0 : 1;
    return 0;
}
#else
/* ---- macOS / 其它：保持"不可用"，符号必须存在 ---- */
int WINAPI HWCORE_GetBoardTempCount(int *count)
{
    if (count) *count = 0;
    return -1;
}

int WINAPI HWCORE_GetBoardTemp(int index, double *celsius)
{
    (void)index; (void)celsius;
    return -1;
}

int WINAPI HWCORE_GetSioFanCount(int *count)
{
    if (count) *count = 0;
    return -1;
}

int WINAPI HWCORE_GetSioFanSpeed(int index, int *rpm)
{
    (void)index; (void)rpm;
    return -1;
}

int WINAPI HWCORE_GetSioInfo(int *chipId, int *revision, int *basePort)
{
    (void)chipId; (void)revision; (void)basePort;
    return -1;
}

int WINAPI HWCORE_GetSioRawId(int *chipId, int *revision, int *cfgPort)
{
    (void)chipId; (void)revision; (void)cfgPort;
    return -1;
}

int WINAPI HWCORE_GetSioDrvDiag(int *stage, int *sysErr)
{
    (void)stage; (void)sysErr;
    return -1;
}

int WINAPI HWCORE_GetSioTempNameId(int index) { (void)index; return 0; }

int WINAPI HWCORE_GetSioModelId(void) { return 0; }

int WINAPI HWCORE_GetSioVoltCount(int *count)
{
    if (count) *count = 0;
    return -1;
}

int WINAPI HWCORE_GetSioVolt(int index, double *volts)
{
    (void)index; (void)volts;
    return -1;
}

int WINAPI HWCORE_GetSioVoltNameId(int index) { (void)index; return 0; }

int WINAPI HWCORE_GetCpuLoad(int *percent)
{
    (void)percent;
    return -1;
}

int WINAPI HWCORE_GetMemLoad(int *percent)
{
    (void)percent;
    return -1;
}

int WINAPI HWCORE_GetBattery(int *percent, int *onAc)
{
    (void)percent; (void)onAc;
    return -1;
}
#endif /* __linux__ */

int WINAPI HWCORE_GetDiskWrittenGb(int index, double *gb)
{
#if defined(__linux__)
    /* ★ 2026-11-29：NVMe 的累计写入量同样只在 SMART 里（sysfs 不给）⇒ smartctl 解析
     *   "Data Units Written: 12,345,678 [6.32 TB]" —— 1 unit = 512,000 字节 ✓ */
    char dev[64], cmd[256], line[512];
    FILE *p;
    unsigned long long units = 0;
    if (!gb || index < 0) return -2;
    if (!NthBlockDev(index, dev, sizeof(dev))) return -1;
    snprintf(cmd, sizeof(cmd), "smartctl -A /dev/%s 2>/dev/null", dev);
    p = popen(cmd, "r");
    if (!p) return -1;
    while (fgets(line, sizeof(line), p)) {
        char *c = strstr(line, "Data Units Written:");
        if (c) {
            char *n = c + 19;
            while (*n) {
                if (*n >= '0' && *n <= '9') units = units * 10 + (unsigned long long)(*n - '0');
                else if (*n == '[' || *n == '\n') break;
                n++;
            }
            break;
        }
    }
    pclose(p);
    if (units == 0) return -1;
    *gb = (double)units * 512000.0 / 1e9;
    return 0;
#else
    (void)index; (void)gb;
    return -1;
#endif
}

int WINAPI HWCORE_ReadMsr(int index, unsigned *lo, unsigned *hi)
{
#if defined(__linux__)
    /* ★ 2026-11-29：Linux 读 MSR 走 /dev/cpu/0/msr（需 `modprobe msr` + root）
     *   偏移 = MSR 号 × 8，一次 pread 8 字节。打不开就返回 -1（调用方显示未读取）✓ */
    int fd;
    unsigned long long v = 0;
    ssize_t n;
    fd = open("/dev/cpu/0/msr", O_RDONLY);
    if (fd < 0) return -1;
    n = pread(fd, &v, sizeof(v), (off_t)((unsigned)index * 8));
    close(fd);
    if (n != (ssize_t)sizeof(v)) return -1;
    if (lo) *lo = (unsigned)(v & 0xFFFFFFFFu);
    if (hi) *hi = (unsigned)(v >> 32);
    return 0;
#else
    (void)index; (void)lo; (void)hi;
    return -1;
#endif
}

const wchar_t * WINAPI HWCORE_GetVersionString(void)
{
    return L"hwcore 4.0 (2026-11-29) / POSIX backend (Linux sysfs, macOS sysctl)";
}

#endif /* !_WIN32 */