/*
 * hw_fw.c -- 固件层：SMBIOS('RSMB') 原始表解析
 *
 * 对应鲁大师 0x10194B01 处 GetProcAddress("GetSystemFirmwareTable") +
 * 0x10194B34 push 'RSMB' + call 的那一段。BIOS 写入的原始描述最权威，
 * 所以机型/主板/BIOS/内存槽位优先取这一层。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"

static const BYTE *SmbFindStr(const BYTE *strs, BYTE idx, const BYTE *end)
{
    if (!idx) return NULL;
    const BYTE *p = strs;
    for (int i = 1; i < idx; i++) {
        while (p < end && *p) p++;
        if (p >= end) return NULL;
        p++;
    }
    return (p < end && *p) ? p : NULL;
}

static void SmbStr(const BYTE *strs, BYTE idx, const BYTE *end, wchar_t *out, int cch)
{
    out[0] = 0;
    const BYTE *p = SmbFindStr(strs, idx, end);
    if (!p) return;
    char tmp[256]; int n = 0;
    while (p < end && *p && n < 255) tmp[n++] = (char)*p++;
    tmp[n] = 0;
    MultiByteToWideChar(CP_ACP, 0, tmp, -1, out, cch);
    HW_Trim(out);
}

void HwFwCollect(HW_FW *fw)
{
    ZeroMemory(fw, sizeof(*fw));

    DWORD sig = 0x52534D42u;                     /* 'RSMB' */
    DWORD sz = GetSystemFirmwareTable(sig, 0, NULL, 0);
    if (sz) {
        BYTE *buf = (BYTE *)malloc(sz);
        if (buf && GetSystemFirmwareTable(sig, 0, buf, sz) == sz) {
            BYTE *p = buf + 8;                   /* RAW_SMBIOS_DATA 头 8 字节 */
            BYTE *end = buf + sz;
            while (p + 4 <= end) {
                BYTE type = p[0], len = p[1];
                if (len < 4) break;
                BYTE *strs = p + len;
                BYTE *q = strs;
                while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) q++;
                BYTE *next = (q + 2 <= end) ? q + 2 : end;

                switch (type) {
                case 0:  /* BIOS Information */
                    if (len > 0x04) SmbStr(strs, p[0x04], end, fw->biosVendor, 64);
                    if (len > 0x05) SmbStr(strs, p[0x05], end, fw->biosVer, 96);
                    if (len > 0x08) SmbStr(strs, p[0x08], end, fw->biosDate, 32);
                    break;
                case 1:  /* System Information */
                    if (len > 0x05) {
                        SmbStr(strs, p[0x04], end, fw->sysMan, 64);
                        SmbStr(strs, p[0x05], end, fw->sysProd, 64);
                    }
                    if (len > 0x06) SmbStr(strs, p[0x06], end, fw->sysVer, 64);
                    break;
                case 2:  /* Baseboard */
                    if (len > 0x05) {
                        SmbStr(strs, p[0x04], end, fw->bbMan, 64);
                        SmbStr(strs, p[0x05], end, fw->bbProd, 64);
                    }
                    break;
                case 3:  /* Chassis */
                    if (len > 0x05) fw->chassis = p[0x05] & 0x7F;
                    break;
                case 4:  /* Processor */
                    if (len > 0x04) SmbStr(strs, p[0x04], end, fw->cpuSocket, 48);
                    if (len > 0x10) SmbStr(strs, p[0x10], end, fw->cpuVer, 128);
                    break;
                case 16: /* Physical Memory Array */
                    if (len >= 0x08) {
                        DWORD cap = *(DWORD *)(p + 0x04);
                        if (cap != 0x80000000u) fw->memArrayMB = (int)cap;
                    }
                    break;
                case 17: {  /* Memory Device */
                    if (len < 0x15 || fw->memCount >= HWCORE_MAX_MEMDEV) break;
                    HWCORE_MEMDEV *m = &fw->mem[fw->memCount];
                    ZeroMemory(m, sizeof(*m));
                    WORD sz16 = *(WORD *)(p + 0x0C);
                    if (sz16 == 0x7FFF && len >= 0x20) m->sizeMB = (int)(*(DWORD *)(p + 0x1C) & 0x7FFFFFFF);
                    else if (sz16 != 0xFFFF)           m->sizeMB = sz16 & 0x7FFF;
                    m->typeCode = p[0x12];
                    m->speedMTs = *(WORD *)(p + 0x15);
                    if (len >= 0x1E) {
                        SmbStr(strs, p[0x17], end, m->vendor, 64);
                        SmbStr(strs, p[0x1A], end, m->part,   96);
                    }
                    if (len >= 0x22 && *(WORD *)(p + 0x20)) m->speedMTs = *(WORD *)(p + 0x20);
                    SmbStr(strs, p[0x10], end, m->slot, 32);
                    m->src = HS_SMBIOS;
                    if (m->vendor[0] && !HW_NameResolve(m->vendor, m->vendorName, 64)) {
                        HW_SafeCopy(m->vendorName, 64, HW_VendorCN(m->vendor));
                        if (HW_IsHexTag(m->vendorName)) m->vendorName[0] = 0;
                    }
                    if (m->sizeMB > 0) fw->memCount++;
                    break;
                }
                default: break;
                }
                if (next <= p) break;
                p = next;
            }
            fw->ok = TRUE;
        }
        free(buf);
    }

    /* 固件层没读到时，用注册表兜底（标记由编排层处理） */
    if (!fw->ok) {
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BIOSVendor", fw->biosVendor, 64);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BIOSVersion", fw->biosVer, 96);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BIOSReleaseDate", fw->biosDate, 32);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BaseBoardManufacturer", fw->bbMan, 64);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"BaseBoardProduct", fw->bbProd, 64);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"SystemManufacturer", fw->sysMan, 64);
        HW_RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                  L"SystemProductName", fw->sysProd, 64);
    }

    /* 清掉 OEM 占位串，避免把 "To be filled by O.E.M." 当型号显示 */
    HW_SanitizeOem(fw->sysMan);
    HW_SanitizeOem(fw->sysProd);
    HW_SanitizeOem(fw->bbMan);
    HW_SanitizeOem(fw->bbProd);
    HW_SanitizeOem(fw->sysVer);
}