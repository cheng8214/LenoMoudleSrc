/*
 * hw_util.c -- 公共工具：字符串、注册表、名称表、来源枚举
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"

wchar_t g_hwDevicePath[260];

/* 名称映射表（由内部 HwAddNameMapping 注入，如 JEDEC/PCI 原始 ID） */
typedef struct { wchar_t key[64]; wchar_t val[64]; } NAME_ENTRY;
static NAME_ENTRY g_nameMap[HWCORE_MAX_NAME_MAP];
static int g_nameCount;
static CRITICAL_SECTION g_nameLock;
static BOOL g_nameLockReady;

static void NameLockInit(void)
{
    if (!g_nameLockReady) {
        InitializeCriticalSection(&g_nameLock);
        g_nameLockReady = TRUE;
    }
}

int HwAddNameMapping(const wchar_t *key, const wchar_t *value)
{
    if (!key || !value || !key[0]) return -1;
    int slot = -1;
    NameLockInit();
    EnterCriticalSection(&g_nameLock);
    for (int i = 0; i < g_nameCount; i++) {
        if (!_wcsicmp(g_nameMap[i].key, key)) { slot = i; break; }
    }
    if (slot < 0) {
        if (g_nameCount >= HWCORE_MAX_NAME_MAP) {
            LeaveCriticalSection(&g_nameLock);
            return -2;
        }
        slot = g_nameCount++;
    }
    HW_SafeCopy(g_nameMap[slot].key, 64, key);
    HW_SafeCopy(g_nameMap[slot].val, 64, value);
    LeaveCriticalSection(&g_nameLock);
    return 0;
}

BOOL HW_NameResolve(const wchar_t *key, wchar_t *out, int cch)
{
    if (!key || !key[0]) return FALSE;
    BOOL hit = FALSE;
    if (g_nameLockReady) {
        EnterCriticalSection(&g_nameLock);
        for (int i = 0; i < g_nameCount; i++) {
            if (!_wcsicmp(g_nameMap[i].key, key)) {
                HW_SafeCopy(out, cch, g_nameMap[i].val);
                hit = TRUE;
                break;
            }
        }
        LeaveCriticalSection(&g_nameLock);
    }
    return hit;
}

void HwSetHardwareDevice(const wchar_t *devicePath)
{
    HW_SafeCopy(g_hwDevicePath, 260, devicePath ? devicePath : L"");
}

const wchar_t *HwSourceName(HWCORE_SRC src)
{
    switch (src) {
    case HS_SMBIOS:   return L"SMBIOS";
    case HS_WMI:      return L"WMI";
    case HS_PNP:      return L"PNP";
    case HS_IOCTL:    return L"IOCTL";
    case HS_SDK:      return L"SDK";
    case HS_REGISTRY: return L"REG";
    default:          return L"-";
    }
}

void HW_SafeCopy(wchar_t *dst, size_t cch, const wchar_t *src)
{
    if (!dst || !cch) return;
    if (!src) { dst[0] = 0; return; }
    wcsncpy(dst, src, cch - 1);
    dst[cch - 1] = 0;
}

void HW_Trim(wchar_t *s)
{
    if (!s) return;
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t' || s[n - 1] == L'\r' ||
                 s[n - 1] == L'\n' || s[n - 1] == L'\x00a0')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == L' ' || s[i] == L'\t') i++;
    if (i) wmemmove(s, s + i, wcslen(s + i) + 1);
}

LONG HW_RegStr(HKEY root, const wchar_t *sub, const wchar_t *name, wchar_t *buf, DWORD cch)
{
    HKEY k; DWORD type = 0, size = cch * sizeof(wchar_t);
    if (buf && cch) buf[0] = 0;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) return -1;
    }
    LONG r = RegQueryValueExW(k, name, NULL, &type, (LPBYTE)buf, &size);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS) { if (buf && cch) buf[0] = 0; return r; }
    buf[cch - 1] = 0;
    HW_Trim(buf);
    return 0;
}

DWORD HW_RegDword(HKEY root, const wchar_t *sub, const wchar_t *name, DWORD defVal)
{
    HKEY k; DWORD type = 0, val = defVal, sz = sizeof(val);
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) return defVal;
    }
    if (RegQueryValueExW(k, name, NULL, &type, (LPBYTE)&val, &sz) != ERROR_SUCCESS || type != REG_DWORD)
        val = defVal;
    RegCloseKey(k);
    return val;
}

void HW_Warn(HWCORE_INFO *info, const wchar_t *msg)
{
    if (!info || !msg || !msg[0]) return;
    size_t n = wcslen(info->warnings);
    size_t m = wcslen(msg);
    if (n + m + 3 >= 512) return;
    if (n) { info->warnings[n++] = L';'; info->warnings[n++] = L' '; }
    wmemcpy(info->warnings + n, msg, m + 1);
}

const wchar_t *HW_VendorCN(const wchar_t *in)
{
    static const struct { const wchar_t *en, *cn; } map[] = {
        { L"Micro-Star International Co., Ltd.", L"微星" },
        { L"Micro-Star International Co.,Ltd.",  L"微星" },
        { L"Micro-Star",          L"微星" },
        { L"ASUSTeK COMPUTER INC.", L"华硕" },
        { L"ASUSTeK",             L"华硕" },
        { L"Gigabyte Technology", L"技嘉" },
        { L"Gigabyte",            L"技嘉" },
        { L"ASRock",              L"华擎" },
        { L"Realtek",             L"瑞昱" },
        { L"HKC",                 L"惠科" },
        { L"Great Wall",          L"长城" },
        { L"American Megatrends", L"AMI" },
        { L"Intel",               L"英特尔" },
        { L"NVIDIA",              L"英伟达" },
        { L"Advanced Micro Devices", L"AMD" },
        { L"JGINYUE",             L"精粤" },
    };
    if (!in || !in[0]) return in;
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        size_t n = wcslen(map[i].en);
        if (!_wcsnicmp(in, map[i].en, n)) return map[i].cn;
    }
    return in;
}

void HW_LocalizeCPU(wchar_t *s, size_t cch)
{
    wchar_t tmp[240]; int n = 0;
    for (int i = 0; s[i] && n < 200; ) {
        if (!wcsncmp(s + i, L"Intel(R)", 8))  { wmemcpy(tmp + n, L"英特尔", 3); n += 3; i += 8; }
        else if (!wcsncmp(s + i, L"(TM)", 4)) { i += 4; }
        else if (!wcsncmp(s + i, L"(R)", 3))  { i += 3; }
        else if (!wcsncmp(s + i, L"CPU ", 4)) { i += 4; }
        else tmp[n++] = s[i++];
    }
    tmp[n] = 0;
    HW_SafeCopy(s, cch, tmp);
    HW_Trim(s);
}

BOOL HW_IsHexTag(const wchar_t *s)
{
    if (!s || s[0] != L'0') return FALSE;
    for (int i = 0; s[i]; i++)
        if (!((s[i] >= L'0' && s[i] <= L'9') || (s[i] >= L'A' && s[i] <= L'F') ||
              (s[i] >= L'a' && s[i] <= L'f') || s[i] == L'x' || s[i] == L'X')) return FALSE;
    return TRUE;
}

/* SMBIOS 常见 OEM 占位串，视为“没填” */
BOOL HW_SanitizeOem(wchar_t *s)
{
    static const wchar_t *junk[] = {
        L"To be filled by O.E.M.", L"To Be Filled By O.E.M.", L"Default string",
        L"System Product Name", L"System Manufacturer", L"OEM", L"INVALID",
        L"Not Specified", L"Unknown", L"None", L"Base Board Product Name",
        L"Base Board Manufacturer", L"Chassis Manufacture",
    };
    if (!s || !s[0]) return FALSE;
    for (unsigned i = 0; i < sizeof(junk) / sizeof(junk[0]); i++) {
        if (!_wcsicmp(s, junk[i])) { s[0] = 0; return TRUE; }
    }
    return FALSE;
}

const wchar_t *HW_MemTypeStr(int code)
{
    switch (code) {
    case 0x12: return L"DDR2";
    case 0x18: return L"DDR3";
    case 0x1A: return L"DDR4";
    case 0x1B: return L"LPDDR4";
    case 0x1C: return L"LPDDR4X";
    case 0x1D: return L"DDR5";
    case 0x1E: return L"LPDDR5";
    case 0x1F: return L"HBM2";
    default:   return NULL;
    }
}

const wchar_t *HW_BusTypeStr(DWORD bus)
{
    switch (bus) {
    case 0x00: return L"SCSI";
    case 0x01: return L"ATAPI";
    case 0x03: return L"IDE";
    case 0x07: return L"USB";
    case 0x08: return L"RAID";
    case 0x0A: return L"SAS";
    case 0x0B: return L"SATA";
    case 0x0D: return L"MMC";
    case 0x11: return L"NVMe";
    default:   return L"未知总线";
    }
}

/* "PCI\VEN_10DE&DEV_2D04&SUBSYS_41BC1458&REV_A1" / "@oem17.inf,%x%;Name" */
BOOL HW_ParseInfDesc(const wchar_t *in, wchar_t *out, size_t cch)
{
    const wchar_t *semi = wcsrchr(in, L';');
    HW_SafeCopy(out, cch, semi ? semi + 1 : in);
    HW_Trim(out);
    return out[0] != 0;
}