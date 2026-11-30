/*
 * hw_dev.c -- 设备与厂商层：磁盘/SMART、显卡(DXGI+NVML)、显示器(EDID)
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <math.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"
#include "hw_parse.h"

/* MinGW 的 winioctl.h 未提供 ATA Pass-Through 结构，这里按 SDK 布局自备 */
#ifndef IOCTL_ATA_PASS_THROUGH
#define IOCTL_ATA_PASS_THROUGH CTL_CODE(0x00000004, 0x040B, METHOD_BUFFERED,                                        FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif
#ifndef ATA_FLAGS_DATA_IN
#define ATA_FLAGS_DATA_IN        0x02
#define ATA_FLAGS_DRDY_REQUIRED  0x01
#endif

typedef struct _HW_ATA_PT_EX {
    USHORT    Length;
    USHORT    AtaFlags;
    UCHAR     PathId;
    UCHAR     TargetId;
    UCHAR     Lun;
    UCHAR     ReservedAsUchar;
    DWORD     DataTransferLength;
    DWORD     TimeOutValue;
    DWORD     ReservedAsUlong;
    ULONG_PTR DataBufferOffset;
    UCHAR     PreviousTaskFile[8];
    UCHAR     CurrentTaskFile[8];
} HW_ATA_PT_EX;



/* ---------------- NVMe 健康日志（协议专有查询）+ ATA IDENTIFY ----------------
 * 依据：鲁大师 ComputerZ_HardwareDll.dll 里的 GetNVMeSmartInfoFx / GetNVMeIdInfoFx /
 * HealthPercentage / rotation 字符串，说明它同样靠 NVMe SMART log page 与 ATA IDENTIFY
 * 判定健康度、温度与机械/固态。这里用系统 IOCTL 复刻，不需要驱动。
 */
/* ★ 2026-11-29：把 NVMe SMART/Health 日志**原样**取回来（512 字节）
 *   拆出来是为了让"写入量"（log 0x90 的 Data Units Written）与温度/健康共用同一次 IOCTL ✓ */
static BOOL QueryNvmeLogRaw(HANDLE h, BYTE *log, DWORD logLen)
{
    /* ★ 2026-11-30：**本机实测的两个坑**（原来一律返回 ERROR_INVALID_PARAMETER / 被 Version 判掉）：
     *   ① 输入的 STORAGE_PROTOCOL_SPECIFIC_DATA 必须放在
     *      FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters) = **8**，
     *      也就是紧跟在 PropertyId/QueryType 之后；按"结构体末尾"（12）放会 87；
     *   ② PropertyId 用 **StorageDeviceProtocolSpecificProperty**（对设备查），
     *      用 StorageAdapterProtocolSpecificProperty 对 \\.\PhysicalDrive 也是 87；
     *   ③ 返回描述符的 Version 字段本机是 48（= 描述符头长度），**不是 1**
     *      ⇒ 不能按 "Version == 1" 校验，改成"偏移/长度自洽"校验 ✓
     *   本机（aigo NVMe，Win10 21H2）实测：成功时返回 560 = 48(描述符头) + 512(log) ✓ */
    BYTE in[128];
    BYTE out[8 + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) + 512];
    STORAGE_PROPERTY_QUERY *q;
    STORAGE_PROTOCOL_SPECIFIC_DATA *psd;
    STORAGE_PROTOCOL_DATA_DESCRIPTOR *d;
    DWORD inLen, ret = 0;
    DWORD dataOff;

    ZeroMemory(in, sizeof(in));
    ZeroMemory(out, sizeof(out));

    q = (STORAGE_PROPERTY_QUERY *)in;
    q->PropertyId = StorageDeviceProtocolSpecificProperty;
    q->QueryType  = PropertyStandardQuery;
    psd = (STORAGE_PROTOCOL_SPECIFIC_DATA *)q->AdditionalParameters;
    psd->ProtocolType                = ProtocolTypeNvme;
    psd->DataType                    = NVMeDataTypeLogPage;
    psd->ProtocolDataRequestValue    = 0x02;   /* SMART / Health Information Log */
    psd->ProtocolDataRequestSubValue = 0;
    psd->ProtocolDataOffset          = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    psd->ProtocolDataLength          = 512;
    inLen = (DWORD)(FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters)
                    + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA));

    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, in, inLen,
                         out, sizeof(out), &ret, NULL))
        return FALSE;

    d = (STORAGE_PROTOCOL_DATA_DESCRIPTOR *)out;
    if (d->ProtocolSpecificData.ProtocolDataOffset < sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA))
        return FALSE;
    dataOff = (DWORD)((BYTE *)&d->ProtocolSpecificData - out)
            + d->ProtocolSpecificData.ProtocolDataOffset;
    if (dataOff + 132 > ret || dataOff + 132 > sizeof(out))     /* 至少覆盖到 power-on hours */
        return FALSE;

    memcpy(log, out + dataOff, logLen < 512 ? logLen : 512);
    return TRUE;
}

static BOOL QueryNvmeSmart(HANDLE h, int *tempC, int *healthPct, int *poh)
{
    BYTE log[512];
    if (!QueryNvmeLogRaw(h, log, sizeof(log))) return FALSE;
    if (!HwParseNvmeLog(log, 512, tempC, healthPct, poh)) return FALSE;
    return TRUE;
}

/* ★ 2026-11-29：**CPU 总占用 / 内存占用**（LHM 的 CPU.Load / 内存百分比同口径）
 *   · CPU：PDH `\Processor(_Total)\% Processor Time`（0-100，需两次采样，200ms 一次）
 *   · 内存：GlobalMemoryStatusEx 的 dwMemoryLoad（瞬时值，不用采样）✓ */
int HwDevCpuLoad(int *percent)
{
    static PDH_HQUERY q = NULL;
    static PDH_HCOUNTER c = NULL;
    static int state = 0;
    static ULONGLONG last = 0;
    PDH_FMT_COUNTERVALUE v;
    ULONGLONG now;

    if (!percent) return -2;
    if (state == 0) {
        if (PdhOpenQueryW(NULL, 0, &q) != ERROR_SUCCESS) { state = -1; return -1; }
        if (PdhAddEnglishCounterW(q, L"\\Processor(_Total)\\% Processor Time", 0, &c) != ERROR_SUCCESS) {
            PdhCloseQuery(q); q = NULL; c = NULL; state = -1;
            return -1;
        }
        PdhCollectQueryData(q);
        last = GetTickCount64();
        state = 1;
        *percent = 0;
        return 0;
    }
    if (state < 0) return -1;
    now = GetTickCount64();
    if (now - last < 200) { return -1; }        /* 采太快没意义（调用方按"读不到"处理） */
    last = now;
    if (PdhCollectQueryData(q) != ERROR_SUCCESS) return -1;
    if (PdhGetFormattedCounterValue(c, PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS) return -1;
    if (v.CStatus != ERROR_SUCCESS) return -1;
    if (v.doubleValue < 0.0) v.doubleValue = 0.0;
    if (v.doubleValue > 100.0) v.doubleValue = 100.0;
    *percent = (int)(v.doubleValue + 0.5);
    return 0;
}

int HwDevMemLoad(int *percent)
{
    MEMORYSTATUSEX ms;
    if (!percent) return -2;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return -1;
    *percent = (int)ms.dwMemoryLoad;
    return 0;
}

/* ★ 2026-11-29：电池（笔记本）—— GetSystemPowerStatus：百分比 + 是否插着电
 *   台式机 BatteryFlag == 128（无电池）⇒ 返回 -1，界面不显示这一行 ✓ */
int HwDevBattery(int *percent, int *onAc)
{
    SYSTEM_POWER_STATUS s;
    if (!percent || !onAc) return -2;
    if (!GetSystemPowerStatus(&s)) return -1;
    if (s.BatteryFlag == 128) return -1;
    *percent = (s.BatteryLifePercent == 255) ? -1 : (int)s.BatteryLifePercent;
    *onAc = (s.ACLineStatus == 1) ? 1 : 0;
    return 0;
}

/* NVMe 累计写入量（GB）—— SMART log 偏移 **0x30**（Data Units Written）起 16 字节小端，
 *   1 unit = 512,000 字节。★ 2026-11-30 修正：原来读 0x90（那是 Unsafe Shutdowns 计数）*/
static HANDLE OpenDrive(int index);
static BOOL AtaSmartCommand(HANDLE h, BYTE feature, BYTE *out512);

int HwDevDiskWrittenGb(int index, double *gb)
{
    HANDLE h;
    BYTE log[512];
    unsigned long long units = 0;
    int i;
    if (!gb || index < 0) return -2;
    h = OpenDrive(index);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (QueryNvmeLogRaw(h, log, sizeof(log))) {
        for (i = 15; i >= 0; i--) units = (units << 8) | (unsigned long long)log[0x30 + i];
        CloseHandle(h);
        *gb = (double)units * 512000.0 / 1e9;      /* 1 unit = 512,000 字节 */
        return 0;
    }
    /* ★ 2026-11-30：NVMe 读不到就退到 ATA 属性 241（Total LBAs Written，单位 512 字节）*/
    if (AtaSmartCommand(h, 0xD0, log) && HwParseAtaWrittenLba(log, 512, &units)) {
        CloseHandle(h);
        *gb = (double)units * 512.0 / 1e9;
        return 0;
    }
    CloseHandle(h);
    return -1;
}

/* ATA IDENTIFY DEVICE：word 217 == 1 表示非旋转介质（SSD） */
static BOOL QueryAtaRotation(HANDLE h, int *isSsd)
{
    struct {
        HW_ATA_PT_EX apt;
        USHORT              data[256];
    } cmd;
    ZeroMemory(&cmd, sizeof(cmd));
    cmd.apt.Length            = sizeof(HW_ATA_PT_EX);
    cmd.apt.AtaFlags          = ATA_FLAGS_DATA_IN | ATA_FLAGS_DRDY_REQUIRED;
    cmd.apt.DataTransferLength = 512;
    cmd.apt.TimeOutValue      = 5;
    cmd.apt.DataBufferOffset  = sizeof(HW_ATA_PT_EX);
    cmd.apt.CurrentTaskFile[6] = 0xEC;               /* IDENTIFY DEVICE */

    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_ATA_PASS_THROUGH, &cmd, sizeof(cmd),
                         &cmd, sizeof(cmd), &ret, NULL))
        return FALSE;
    USHORT w217 = cmd.data[217];
    if (w217 == 0) return FALSE;
    *isSsd = (w217 == 1) ? 1 : 0;
    return TRUE;
}


/* ---------------- 温度：STORAGE_TEMPERATURE_PROPERTY ----------------
 * 依据：图吧工具箱里 CrystalDiskInfo 的 IOCTL_STORAGE_QUERY_PROPERTY 命中 6 次、
 * CoreTemp 用 IOCTL_STORAGE_PROTOCOL_COMMAND —— 温度走系统属性查询最通用。
 * 本机实测：NVMe 盘 prop=51/52 返回 40℃、警告 90℃、危险 95℃、3 个传感器；
 * 而协议专有查询（log page 0x02）在本机恒返回 87，所以温度优先用属性查询。
 */
#define HW_PROP_DEV_TEMP 51
#define HW_PROP_ADP_TEMP 52

static int QueryStorageTemp(HANDLE h, int *crit)
{
    DWORD props[2];
    props[0] = HW_PROP_DEV_TEMP;
    props[1] = HW_PROP_ADP_TEMP;
    for (int i = 0; i < 2; i++) {
        STORAGE_PROPERTY_QUERY q;
        BYTE out[256];
        DWORD ret = 0;
        ZeroMemory(&q, sizeof(q));
        ZeroMemory(out, sizeof(out));
        q.PropertyId = props[i];
        q.QueryType  = PropertyStandardQuery;
        if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), out, sizeof(out), &ret, NULL))
            continue;
        {
            int t = 0;
            if (!HwParseTempDesc(out, (int)sizeof(out), &t, crit)) continue;
            return t;
        }
    }
    return -1;
}

/* ---------------- ATA SMART 属性：温度/通电小时/坏道 ----------------
 * 依据：CrystalDiskInfo 中 SMART_RCV_DRIVE_DATA(0x7C088) 命中 3 次，CPU-Z 亦用；
 * 这是 SATA 盘取温度(194/190)、通电小时(9)、坏道(5/197/198/199) 的标准通道。
 */
#ifndef IOCTL_SMART_RECEIVE_DRIVE_DATA
#define IOCTL_SMART_RECEIVE_DRIVE_DATA 0x0007C088
#endif
/* SMART 命令寄存器固定值：0xB0 = SMART 命令，0xD0 = READ DATA */
#define HW_SMART_CMD       0xB0
#define HW_SMART_READ_DATA 0xD0

/* 发一条 SMART 命令：features 是子命令（0xD8 使能 / 0xD0 读属性），数据回 bBuffer */
static BOOL AtaSmartCommand(HANDLE h, BYTE feature, BYTE *out512)
{
    SENDCMDINPARAMS in;
    BYTE out[sizeof(SENDCMDOUTPARAMS) + 512];
    DWORD ret = 0;
    SENDCMDOUTPARAMS *o;

    ZeroMemory(&in, sizeof(in));
    ZeroMemory(out, sizeof(out));
    in.cBufferSize = 512;
    in.irDriveRegs.bFeaturesReg     = feature;
    in.irDriveRegs.bSectorCountReg  = 1;
    in.irDriveRegs.bSectorNumberReg = 1;
    in.irDriveRegs.bCylLowReg       = 0x4F;
    in.irDriveRegs.bCylHighReg      = 0xC2;
    in.irDriveRegs.bDriveHeadReg    = 0xA0;
    in.irDriveRegs.bCommandReg      = HW_SMART_CMD;
    in.bDriveNumber = 0;

    if (!DeviceIoControl(h, IOCTL_SMART_RECEIVE_DRIVE_DATA, &in, sizeof(in),
                         out, sizeof(out), &ret, NULL))
        return FALSE;
    o = (SENDCMDOUTPARAMS *)out;
    if (o->DriverStatus.bDriverError) return FALSE;
    if (out512) memcpy(out512, o->bBuffer, 512);
    return TRUE;
}

/* ★ 2026-11-30：**先发 SMART ENABLE OPERATIONS（0xD8）再读** ——
 *   不少盘（本机 ST3250318AS 机械盘）出厂/被工具关过 SMART，直接 READ DATA 会
 *   返回 DRIVERSTATUS 错误；OHM 的 WindowsSmart 也是先 EnableSmart 再 ReadSmartData ✓ */
static BOOL QueryAtaSmart(HANDLE h, int *tempC, int *poh, int *badAttrs)
{
    BYTE blob[512];
    AtaSmartCommand(h, 0xD8, NULL);          /* 使能失败也继续试读（有的盘本来就开着） */
    if (!AtaSmartCommand(h, HW_SMART_READ_DATA, blob)) return FALSE;
    if (!HwParseAtaSmart(blob, 512, tempC, poh, badAttrs)) return FALSE;
    return TRUE;
}

/* ---------------- 磁盘：PhysicalDrive + STORAGE_QUERY_PROPERTY + SMART ---------------- */
static void CollectDisk(HWCORE_INFO *info)
{
    info->diskIsSsd = -1;      /* 未知，避免把未探到的盘误标成机械盘 */
    for (int i = 0; i < 32; i++) {
        wchar_t path[64];
        swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", i);
        HANDLE h = CreateFileW(path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;

        BYTE buf[1024]; ZeroMemory(buf, sizeof(buf));
        STORAGE_PROPERTY_QUERY q; ZeroMemory(&q, sizeof(q));
        q.PropertyId = StorageDeviceProperty;
        q.QueryType  = PropertyStandardQuery;
        DWORD ret = 0;
        wchar_t model[128] = L"";
        DWORD bus = 0; BOOL removable = FALSE;
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &ret, NULL)) {
            STORAGE_DEVICE_DESCRIPTOR *d = (STORAGE_DEVICE_DESCRIPTOR *)buf;
            if (d->ProductIdOffset && d->ProductIdOffset < ret) {
                MultiByteToWideChar(CP_ACP, 0, (char *)buf + d->ProductIdOffset, -1, model, 128);
                HW_Trim(model);
            }
            bus = d->BusType;
            removable = d->RemovableMedia;
        }
        if (!model[0] || removable) { CloseHandle(h); continue; }

        /* 介质类型（静态属性）：NVMe 直接是固态；ATA 看 IDENTIFY word217。
         * 温度/健康/寿命不在这里取 —— 那些走 HWCORE_GetDiskTemp / GetDiskHealth。 */
        if (bus == 0x11) {
            info->diskIsSsd = 1;
        } else if (bus == 0x0B || bus == 0x03 || bus == 0x00) {
            int ssd = -1;
            if (QueryAtaRotation(h, &ssd)) {
                info->diskIsSsd = ssd;
                info->flags |= HWCORE_F_ATA_IDENT;
            }
        }

        unsigned long long bytes = 0;
        GET_LENGTH_INFORMATION gli; ZeroMemory(&gli, sizeof(gli));
        if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &gli, sizeof(gli), &ret, NULL))
            bytes = (unsigned long long)gli.Length.QuadPart;
        if (!bytes) {
            DWORD geoSz = sizeof(DISK_GEOMETRY_EX) + 512;
            DISK_GEOMETRY_EX *geo = (DISK_GEOMETRY_EX *)malloc(geoSz);
            if (geo && DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, geo, geoSz, &ret, NULL))
                bytes = (unsigned long long)geo->DiskSize.QuadPart;
            free(geo);
        }
        CloseHandle(h);
        if (!bytes) continue;

        info->diskBytes = bytes;
        unsigned long long gb = (bytes + 500000000ull) / 1000000000ull;
        const wchar_t *kind;
        if (info->diskIsSsd == 1)      kind = L"固态硬盘";
        else if (info->diskIsSsd == 0) kind = L"机械硬盘";
        else if (bus == 0x11)          kind = L"固态硬盘";
        else                           kind = HW_BusTypeStr(bus);
        BOOL modelHasCap = (wcsstr(model, L"TB") || wcsstr(model, L"GB"));
        if (gb >= 1000 && !modelHasCap) {
            wchar_t cap[32];
            swprintf(cap, 32, L"%.0fTB", (double)gb / 1000.0);
            swprintf(info->disk, HWCORE_TXT, L"%s %s（%llu GB / %s）", model, cap, gb, kind);
        } else {
            swprintf(info->disk, HWCORE_TXT, L"%s（%llu GB / %s）", model, gb, kind);
        }
        info->srcDisk = HS_IOCTL;
        return;
    }
}

/* ---------------- 显卡：DXGI 补名称/显存，NVML 补显存/温度 ---------------- */
typedef struct {
    WCHAR Description[128];
    UINT  VendorId, DeviceId, SubSysId, Revision;
    SIZE_T DedicatedVideoMemory, DedicatedSystemMemory, SharedSystemMemory;
    LUID   AdapterLuid;
} DXGI_ADAPTER_DESC_W;

typedef struct { unsigned long long total, free, used; } NVML_MEM;
typedef void *nvmlDevice_t;

static BOOL GpuByDXGI(wchar_t *name, int cch, unsigned long long *vram)
{
    HMODULE h = LoadLibraryW(L"dxgi.dll");
    if (!h) return FALSE;
    typedef HRESULT (WINAPI *PFN_CREATE)(const GUID *, void **);
    PFN_CREATE create = (PFN_CREATE)GetProcAddress(h, "CreateDXGIFactory1");
    if (!create) create = (PFN_CREATE)GetProcAddress(h, "CreateDXGIFactory");
    if (!create) { FreeLibrary(h); return FALSE; }

    static const GUID iidFactory = { 0x770aae78, 0xf26f, 0x4dba,
                                     { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
    void *fac = NULL;
    if (FAILED(create(&iidFactory, &fac)) || !fac) { FreeLibrary(h); return FALSE; }

    void **fvt = *(void ***)fac;
    HRESULT (WINAPI *enumAdapters)(void *, UINT, void **)  = (void *)fvt[6];
    HRESULT (WINAPI *enumAdapters1)(void *, UINT, void **) = (void *)fvt[11];

    unsigned long long best = 0;
    wchar_t bestName[128] = L"";
    for (UINT i = 0; i < 16; i++) {
        void *ad = NULL;
        HRESULT hr = enumAdapters1 ? enumAdapters1(fac, i, &ad) : enumAdapters(fac, i, &ad);
        if (FAILED(hr) || !ad) break;
        void **avt = *(void ***)ad;
        HRESULT (WINAPI *getDesc)(void *, DXGI_ADAPTER_DESC_W *) = (void *)avt[8];
        DXGI_ADAPTER_DESC_W d; ZeroMemory(&d, sizeof(d));
        if (SUCCEEDED(getDesc(ad, &d)) && d.Description[0]) {
            if (!wcsstr(d.Description, L"Software") && !wcsstr(d.Description, L"Basic Render")) {
                if (d.DedicatedVideoMemory >= best || !bestName[0]) {
                    best = (unsigned long long)d.DedicatedVideoMemory;
                    HW_SafeCopy(bestName, 128, d.Description);
                }
            }
        }
        ((HRESULT (WINAPI *)(void *))avt[2])(ad);
    }
    ((HRESULT (WINAPI *)(void *))fvt[2])(fac);
    FreeLibrary(h);
    if (!bestName[0]) return FALSE;
    HW_SafeCopy(name, cch, bestName);
    *vram = best;
    return TRUE;
}

static BOOL NvmlProbe(unsigned long long *vram, int *temp)
{
    HMODULE h = LoadLibraryW(L"nvml.dll");
    if (!h) {
        wchar_t path[320];
        const wchar_t *pf = _wgetenv(L"ProgramW6432");
        if (pf) {
            swprintf(path, 320, L"%s\\NVIDIA Corporation\\NVSMI\\nvml.dll", pf);
            h = LoadLibraryW(path);
        }
    }
    if (!h) return FALSE;

    typedef int (*PFN_INIT)(void);
    typedef int (*PFN_HANDLE)(unsigned, nvmlDevice_t *);
    typedef int (*PFN_MEM)(nvmlDevice_t, NVML_MEM *);
    typedef int (*PFN_TEMP)(nvmlDevice_t, int, unsigned *);
    PFN_INIT init = (PFN_INIT)GetProcAddress(h, "nvmlInit_v2");
    if (!init) init = (PFN_INIT)GetProcAddress(h, "nvmlInit");
    PFN_HANDLE hnd = (PFN_HANDLE)GetProcAddress(h, "nvmlDeviceGetHandleByIndex_v2");
    if (!hnd) hnd = (PFN_HANDLE)GetProcAddress(h, "nvmlDeviceGetHandleByIndex");
    PFN_MEM  mem  = (PFN_MEM)GetProcAddress(h, "nvmlDeviceGetMemoryInfo");
    PFN_TEMP tmp  = (PFN_TEMP)GetProcAddress(h, "nvmlDeviceGetTemperature");
    BOOL ok = FALSE;
    if (init && hnd && init() == 0) {
        nvmlDevice_t dev = NULL;
        if (hnd(0, &dev) == 0 && dev) {
            NVML_MEM m;
            if (mem && mem(dev, &m) == 0) { *vram = m.total; ok = TRUE; }
            unsigned t = 0;
            if (tmp && tmp(dev, 0, &t) == 0) { *temp = (int)t; ok = TRUE; }
        }
    }
    FreeLibrary(h);
    return ok;
}

static void ComposeGpu(HWCORE_INFO *info, HW_HW *hw)
{
    wchar_t name[160] = L"";
    unsigned long long vram = 0;
    HWCORE_SRC src = HS_NONE;

    if (hw && hw->gpuFound) {
        HW_SafeCopy(name, 160, hw->gpuName);
        vram = hw->gpuVram;
        HW_SafeCopy(info->gpuPnpId, 160, hw->gpuPnpId);
        src = HS_PNP;
        info->flags |= HWCORE_F_HW_OK;
    }

    wchar_t dxName[128] = L""; unsigned long long dxVram = 0;
    BOOL dx = GpuByDXGI(dxName, 128, &dxVram);
    if (!name[0] && dx) { HW_SafeCopy(name, 160, dxName); src = HS_SDK; }
    if (!vram && dx)    { vram = dxVram; if (src == HS_PNP) src = HS_PNP; }

    unsigned long long nvVram = 0; int nvTemp = 0;
    if (NvmlProbe(&nvVram, &nvTemp)) {      /* 只取显存；温度走 HWCORE_GetGpuTemp */
        info->flags |= HWCORE_F_SDK_OK;
        if (!vram && nvVram) vram = nvVram;
    }

    if (!name[0]) return;

    info->gpuVramMB = vram / (1024ull * 1024ull);
    if (vram)
        swprintf(info->gpu, HWCORE_TXT, L"%s（%llu GB 显存）", name, (vram + (1ull << 29)) >> 30);
    else
        HW_SafeCopy(info->gpu, HWCORE_TXT, name);
    info->srcGpu = src;
}

/* ---------------- 显示器：EnumDisplayDevices + EDID ---------------- */
static void CollectMonitor(HWCORE_INFO *info)
{
    wchar_t devName[128] = L"", extraMon[192] = L"";
    int monCount = 0;
    DISPLAY_DEVICEW dd; dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(NULL, i, &dd, 0); i++) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        DISPLAY_DEVICEW mon; mon.cb = sizeof(mon);
        for (DWORD j = 0; EnumDisplayDevicesW(dd.DeviceName, j, &mon, 0); j++) {
            if (!mon.DeviceString[0]) continue;
            if (!devName[0]) HW_SafeCopy(devName, 128, mon.DeviceString);
            else if (monCount < 4) {
                wchar_t t[160];
                swprintf(t, 160, L" + %s", mon.DeviceString);
                wcscat(extraMon, t);
            }
            monCount++;
            break;
        }
    }
    info->monitorCount = monCount;

    wchar_t edidName[64] = L"", edidVid[4] = L"", hwid[64] = L"";
    double inch = 0;
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\DISPLAY", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        wchar_t id[64];
        for (DWORD i = 0; i < 32; i++) {
            DWORD nl = 64;
            if (RegEnumKeyExW(k, i, id, &nl, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (edidName[0] && inch > 0) break;
            wchar_t sub[256];
            swprintf(sub, 256, L"SYSTEM\\CurrentControlSet\\Enum\\DISPLAY\\%s", id);
            HKEY k2;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &k2) != ERROR_SUCCESS) continue;
            wchar_t inst[64];
            for (DWORD j = 0; j < 16; j++) {
                DWORD nl2 = 64;
                if (RegEnumKeyExW(k2, j, inst, &nl2, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
                wchar_t p2[420];
                swprintf(p2, 420, L"%s\\%s\\Device Parameters", sub, inst);
                HKEY k3;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, p2, 0, KEY_READ, &k3) != ERROR_SUCCESS) continue;
                BYTE edid[512]; DWORD sz = sizeof(edid), type = 0;
                if (RegQueryValueExW(k3, L"EDID", NULL, &type, edid, &sz) == ERROR_SUCCESS && sz >= 0x48) {
                    if (!hwid[0]) HW_SafeCopy(hwid, 64, id);
                    int hcm = edid[0x15], vcm = edid[0x16];
                    if (hcm > 0 && vcm > 0)
                        inch = sqrt((double)hcm * hcm + (double)vcm * vcm) / 2.54;
                    int a = (edid[0x08] >> 2) & 0x1F;
                    int b = ((edid[0x08] & 3) << 3) | ((edid[0x09] >> 5) & 7);
                    int c = edid[0x09] & 0x1F;
                    swprintf(edidVid, 4, L"%c%c%c", L'A' + a - 1, L'A' + b - 1, L'A' + c - 1);
                    for (int blk = 0x36; blk + 18 <= 0x6E; blk += 18) {
                        if (edid[blk] == 0 && edid[blk + 1] == 0 && edid[blk + 3] == 0xFC) {
                            int n = 0;
                            for (int t = 5; t < 18 && edid[blk + t] && edid[blk + t] != 0x0A && n < 63; t++)
                                edidName[n++] = (wchar_t)edid[blk + t];
                            edidName[n] = 0;
                            HW_Trim(edidName);
                            break;
                        }
                    }
                }
                RegCloseKey(k3);
                if (edidName[0]) break;
            }
            RegCloseKey(k2);
        }
        RegCloseKey(k);
    }

    BOOL generic = !devName[0] || wcsstr(devName, L"Generic") || wcsstr(devName, L"通用") ||
                   wcsstr(devName, L"Flat Panel");
    wchar_t label[160] = L"";
    HWCORE_SRC src = HS_PNP;
    if (generic && (edidName[0] || hwid[0])) {
        if (hwid[0] && edidName[0])      swprintf(label, 160, L"%s %s", hwid, edidName);
        else if (edidName[0])            HW_SafeCopy(label, 160, edidName);
        else                             HW_SafeCopy(label, 160, hwid);
        /* 品牌优先用名称表（HKC -> 惠科），表外则保留原始三字母码 */
        wchar_t cn[64] = L"";
        if (edidVid[0] && !HW_NameResolve(edidVid, cn, 64)) {
            HW_SafeCopy(cn, 64, HW_VendorCN(edidVid));
            if (!_wcsicmp(cn, edidVid)) cn[0] = 0;   /* 名称表里没有就保留原始三字母码 */
        }
        if (cn[0]) {
            wchar_t tmp[192];
            swprintf(tmp, 192, L"%s %s", cn, label);
            HW_SafeCopy(label, 160, tmp);
        }
        src = HS_REGISTRY;
    } else if (edidName[0] && devName[0] && !wcsstr(devName, edidName)) {
        swprintf(label, 160, L"%s %s", devName, edidName);
        src = HS_PNP;
    } else {
        HW_SafeCopy(label, 160, devName[0] ? devName : edidName);
        src = devName[0] ? HS_PNP : HS_REGISTRY;
    }

    info->monitorInch = inch;
    if (label[0] && inch > 0) swprintf(info->monitor, HWCORE_TXT, L"%s（%.1f 英寸）%s", label, inch, extraMon);
    else if (label[0])        swprintf(info->monitor, HWCORE_TXT, L"%s%s", label, extraMon);
    else                      HW_SafeCopy(info->monitor, HWCORE_TXT, L"未检测到显示器");
    info->srcMonitor = label[0] ? src : HS_NONE;
}

void HwDevCollect(HWCORE_INFO *info, HW_FW *fw, HW_HW *hw)
{
    (void)fw;
    CollectDisk(info);
    ComposeGpu(info, hw);
    CollectMonitor(info);
}

/* ================= 传感器：按 index 单点取值（句柄惰性打开并缓存） ================= */

typedef struct {
    HMODULE h;
    void   *init;
    void   *cnt;
    void   *hnd;
    void   *tmp;
    void   *util;
    void   *dev[8];
    int     count;
    BOOL    tried;
    BOOL    ready;
} HW_NVML2;

static HW_NVML2 g_nv2;

static void NvmlEnsure(void)
{
    typedef int (*PFN_INIT)(void);
    typedef int (*PFN_COUNT)(unsigned *);
    typedef int (*PFN_HANDLE)(unsigned, void **);
    unsigned n = 0;
    int i;

    if (g_nv2.tried) return;
    g_nv2.tried = TRUE;

    g_nv2.h = LoadLibraryW(L"nvml.dll");
    if (!g_nv2.h) {
        wchar_t path[320];
        const wchar_t *pf = _wgetenv(L"ProgramW6432");
        if (pf) {
            swprintf(path, 320, L"%s%cNVIDIA Corporation%cNVSMI%cnvml.dll", pf, 92, 92, 92);
            g_nv2.h = LoadLibraryW(path);
        }
    }
    if (!g_nv2.h) return;

    g_nv2.init = (void *)GetProcAddress(g_nv2.h, "nvmlInit_v2");
    if (!g_nv2.init) g_nv2.init = (void *)GetProcAddress(g_nv2.h, "nvmlInit");
    g_nv2.cnt  = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetCount_v2");
    if (!g_nv2.cnt) g_nv2.cnt = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetCount");
    g_nv2.hnd  = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetHandleByIndex_v2");
    if (!g_nv2.hnd) g_nv2.hnd = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetHandleByIndex");
    g_nv2.tmp  = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetTemperature");
    g_nv2.util = (void *)GetProcAddress(g_nv2.h, "nvmlDeviceGetUtilizationRates");

    if (!g_nv2.init || !g_nv2.hnd || ((PFN_INIT)g_nv2.init)() != 0) return;
    if (g_nv2.cnt && ((PFN_COUNT)g_nv2.cnt)(&n) != 0) n = 0;
    if (!n) n = 1;
    if (n > 8) n = 8;
    for (i = 0; i < (int)n; i++) {
        void *dev = NULL;
        if (((PFN_HANDLE)g_nv2.hnd)((unsigned)i, &dev) == 0 && dev) g_nv2.dev[i] = dev;
    }
    g_nv2.count = (int)n;
    g_nv2.ready = TRUE;
}

/* ---------------- NVAPI：温度/负载优先走这里 ----------------
 * 依据：LibreHardwareMonitor Interop/NvApi.cs 的 QueryInterface ID：
 *   0x0150E828 nvapi_Initialize / 0xE5AC921F EnumPhysicalGPUs
 *   0xE3640A56 GetThermalSettings（版本号 = sizeof(NvThermalSettings) | 1<<16，
 *             该结构只有 3 个 sensor 槽位 = 68 字节，传 88 会返回 INVALID_ARGUMENT）
 *   0x189A1FDF GetUsages / 0x5F608315 GetTachReading
 * 好处：只要装了 NVIDIA 驱动就有 nvapi64.dll，不依赖 NVSMI/nvml.dll。
 */
typedef struct { int Controller; unsigned MinT, MaxT, CurT; int Target; } NV_SENSOR;
typedef struct { unsigned Version, Count; NV_SENSOR Sensor[3]; } NV_THERMAL;
typedef struct { unsigned Present, Percent, R1, R2; } NV_USAGE_ENTRY;
typedef struct { unsigned Version, Reserved; NV_USAGE_ENTRY Entries[8]; } NV_USAGES;

typedef struct {
    HMODULE h;
    void   *init;
    void   *en;
    void   *thermal;
    void   *usages;
    void   *tach;
    void   *gpu[8];
    int     count;
    BOOL    tried;
    BOOL    ready;
} HW_NVAPI;

static HW_NVAPI g_nva;

static void NvapiEnsure(void)
{
    typedef FARPROC (*PFN_QI)(unsigned);
    PFN_QI qi;
    int n = 0;

    if (g_nva.tried) return;
    g_nva.tried = TRUE;

    g_nva.h = LoadLibraryW(L"nvapi64.dll");
    if (!g_nva.h) g_nva.h = LoadLibraryW(L"nvapi.dll");
    if (!g_nva.h) return;
    qi = (PFN_QI)GetProcAddress(g_nva.h, "nvapi_QueryInterface");
    if (!qi) return;

    g_nva.init    = (void *)qi(0x0150E828);
    g_nva.en      = (void *)qi(0xE5AC921F);
    g_nva.thermal = (void *)qi(0xE3640A56);
    g_nva.usages  = (void *)qi(0x189A1FDF);
    g_nva.tach    = (void *)qi(0x5F608315);
    if (!g_nva.init || !g_nva.en) return;
    if (((int (*)(void))g_nva.init)() != 0) return;

    ((int (*)(void **, int *))g_nva.en)(g_nva.gpu, &n);
    if (n <= 0) return;
    if (n > 8) n = 8;
    g_nva.count = n;
    g_nva.ready = TRUE;
}

static BOOL NvapiTemp(int index, int *tempC)
{
    NV_THERMAL t;
    NvapiEnsure();
    if (!g_nva.ready || !g_nva.thermal || index < 0 || index >= g_nva.count) return FALSE;
    ZeroMemory(&t, sizeof(t));
    t.Version = (unsigned)sizeof(NV_THERMAL) | (1u << 16);
    if (((int (*)(void *, int, NV_THERMAL *))g_nva.thermal)(g_nva.gpu[index], 0, &t) != 0) return FALSE;
    if (t.Count == 0 || t.Sensor[0].CurT == 0) return FALSE;
    *tempC = (int)t.Sensor[0].CurT;
    return TRUE;
}

static BOOL NvapiLoad(int index, int *percent)
{
    NV_USAGES u;
    NvapiEnsure();
    if (!g_nva.ready || !g_nva.usages || index < 0 || index >= g_nva.count) return FALSE;
    ZeroMemory(&u, sizeof(u));
    u.Version = (unsigned)sizeof(NV_USAGES) | (1u << 16);
    if (((int (*)(void *, NV_USAGES *))g_nva.usages)(g_nva.gpu[index], &u) != 0) return FALSE;
    if (!u.Entries[0].Present) return FALSE;
    *percent = (int)u.Entries[0].Percent;
    return TRUE;
}

int HwDevGpuFanRpm(int index, int *rpm)
{
    NvapiEnsure();
    if (!g_nva.ready || !g_nva.tach || index < 0 || index >= g_nva.count) return 0;
    return ((int (*)(void *, int *))g_nva.tach)(g_nva.gpu[index], rpm) == 0 ? 1 : 0;
}

int HwDevGpuCount(void)
{
    NvmlEnsure();
    return g_nv2.ready ? g_nv2.count : 0;
}

int HwDevGpuTemp(int index, double *celsius)
{
    typedef int (*PFN_TEMP)(void *, int, unsigned *);
    unsigned t = 0;
    int nv = 0;
    if (!celsius || index < 0) return -2;
    if (NvapiTemp(index, &nv)) { *celsius = (double)nv; return 0; }   /* 无需 nvml.dll */
    NvmlEnsure();
    if (!g_nv2.ready || index >= g_nv2.count || !g_nv2.dev[index] || !g_nv2.tmp) return -1;
    if (((PFN_TEMP)g_nv2.tmp)(g_nv2.dev[index], 0, &t) != 0) return -1;
    *celsius = (double)t;
    return 0;
}

int HwDevGpuLoad(int index, int *percent)
{
    typedef int (*PFN_UTIL)(void *, unsigned *);
    unsigned u[2];
    int nv = 0;
    if (!percent || index < 0) return -2;
    if (NvapiLoad(index, &nv)) { *percent = nv; return 0; }
    NvmlEnsure();
    if (g_nv2.ready && index < g_nv2.count && g_nv2.dev[index] && g_nv2.util) {
        u[0] = 0; u[1] = 0;
        if (((PFN_UTIL)g_nv2.util)(g_nv2.dev[index], u) == 0) {
            *percent = (int)u[0];
            return 0;
        }
    }
    /* ★ 2026-11-29：**核显 / A 卡**没有 NVAPI/NVML ⇒ 回落到 Windows 自带的 GPU 性能计数器
     *   （`\GPU Engine(*)\Utilization Percentage`，PDH）。这是 LHM 对 Intel/AMD 用的同一条路 ✓
     *   只取 engtype_3D 那些实例求和（视频解码/拷贝引擎不算"负载"）✓
     *   计数器需要**两次采样**才有值 ⇒ 首次调用先打点返回 0，之后每 200ms 采一次。 */
    {
        static PDH_HQUERY q = NULL;
        static PDH_HCOUNTER c = NULL;
        static int state = 0;              /* 0=未试 1=可用 -1=不可用 */
        static ULONGLONG last = 0;
        static unsigned char *buf = NULL;
        static DWORD bufCap = 0;
        DWORD size = 0, count = 0;
        ULONGLONG now;
        double sum = 0.0;
        DWORD i;

        if (state == 0) {
            if (PdhOpenQueryW(NULL, 0, &q) != ERROR_SUCCESS) { state = -1; return -1; }
            if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*)\\Utilization Percentage", 0, &c) != ERROR_SUCCESS) {
                PdhCloseQuery(q); q = NULL; c = NULL; state = -1;
                return -1;
            }
            PdhCollectQueryData(q);
            last = GetTickCount64();
            state = 1;
            *percent = 0;
            return 0;
        }
        if (state < 0) return -1;
        now = GetTickCount64();
        if (now - last < 200) { *percent = 0; return 0; }
        last = now;
        if (PdhCollectQueryData(q) != ERROR_SUCCESS) return -1;
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, NULL) != PDH_MORE_DATA)
            return -1;
        if (size > bufCap) {
            unsigned char *nb = (unsigned char *)realloc(buf, size);
            if (!nb) return -1;
            buf = nb; bufCap = size;
        }
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count,
                                         (PDH_FMT_COUNTERVALUE_ITEM_W *)buf) != ERROR_SUCCESS)
            return -1;
        {
            PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)buf;
            for (i = 0; i < count; i++) {
                if (!items[i].szName) continue;
                if (!wcsstr(items[i].szName, L"engtype_3D")) continue;
                if (items[i].FmtValue.CStatus != ERROR_SUCCESS) continue;
                sum += items[i].FmtValue.doubleValue;
            }
        }
        if (sum < 0.0) sum = 0.0;
        if (sum > 100.0) sum = 100.0;
        *percent = (int)(sum + 0.5);
        return 0;
    }
}

static HANDLE OpenDrive(int index)
{
    wchar_t path[64];
    HANDLE h;
    swprintf(path, 64, L"%c%c%c%cPhysicalDrive%d", 92, 92, 46, 92, index);
    /* ★ 2026-11-30：**SMART 的 IOCTL 要求句柄有写权限**（SMART_RCV_DRIVE_DATA 文档口径），
     *   原来只用 GENERIC_READ ⇒ 机械盘的 SMART 一律读不到。先要读写权限，拿不到再退回只读 ✓ */
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) return h;
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, 0, NULL);
}

/* ★ 2026-11-30：**单块盘的身份**（型号 / 容量 / 固态 or 机械 / 总线类型）——
 *   原来模块只报一块"主硬盘"，界面就没法把两块盘分别列出来。这里按 PhysicalDriveN
 *   查 STORAGE_DEVICE_DESCRIPTOR（与 CollectDisk 同一来源），容量走
 *   IOCTL_DISK_GET_LENGTH_INFO，机械/固态先看 BusType（NVMe 一定是固态），
 *   再退回 ATA IDENTIFY word217。名字按 UTF-8 写回（界面直接用）✓ */
int HwDevDiskDesc(int index, char *buf, int cch, unsigned long long *bytes, int *isSsd, int *busType)
{
    HANDLE h;
    BYTE raw[1024];
    DWORD ret = 0;
    STORAGE_PROPERTY_QUERY q;
    STORAGE_DEVICE_DESCRIPTOR *d;
    GET_LENGTH_INFORMATION len;

    if (index < 0) return -2;
    if (bytes) *bytes = 0;
    if (isSsd) *isSsd = -1;
    if (busType) *busType = 0;
    if (buf && cch > 0) buf[0] = 0;

    h = OpenDrive(index);
    if (h == INVALID_HANDLE_VALUE) return -1;

    ZeroMemory(raw, sizeof(raw));
    ZeroMemory(&q, sizeof(q));
    q.PropertyId = StorageDeviceProperty;
    q.QueryType  = PropertyStandardQuery;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), raw, sizeof(raw), &ret, NULL)) {
        wchar_t wname[128] = L"";
        d = (STORAGE_DEVICE_DESCRIPTOR *)raw;
        if (d->ProductIdOffset && d->ProductIdOffset < ret) {
            MultiByteToWideChar(CP_ACP, 0, (char *)raw + d->ProductIdOffset, -1, wname, 128);
            HW_Trim(wname);
        }
        if (buf && cch > 0 && wname[0])
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, buf, cch, NULL, NULL);
        if (busType) *busType = (int)d->BusType;
        if (isSsd && d->BusType == BusTypeNvme) *isSsd = 1;
    }

    ZeroMemory(&len, sizeof(len));
    if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &ret, NULL)
        && bytes)
        *bytes = (unsigned long long)len.Length.QuadPart;

    if (isSsd && *isSsd < 0) {
        int ssd = -1;
        if (QueryAtaRotation(h, &ssd)) *isSsd = ssd;
    }
    CloseHandle(h);
    return 0;
}

int HwDevDiskCount(void)
{
    int i, n = 0;
    for (i = 0; i < 32; i++) {
        HANDLE h = OpenDrive(i);
        BYTE buf[1024];
        STORAGE_PROPERTY_QUERY q;
        STORAGE_DEVICE_DESCRIPTOR *d;
        DWORD ret = 0;
        if (h == INVALID_HANDLE_VALUE) continue;
        ZeroMemory(buf, sizeof(buf));
        ZeroMemory(&q, sizeof(q));
        q.PropertyId = StorageDeviceProperty;
        q.QueryType  = PropertyStandardQuery;
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            buf, sizeof(buf), &ret, NULL)) {
            d = (STORAGE_DEVICE_DESCRIPTOR *)buf;
            if (d->ProductIdOffset && d->ProductIdOffset < ret && !d->RemovableMedia) n++;
        }
        CloseHandle(h);
    }
    return n;
}

int HwDevDiskTemp(int index, double *celsius)
{
    HANDLE h;
    int t = -1;
    if (!celsius || index < 0) return -2;
    h = OpenDrive(index);
    if (h == INVALID_HANDLE_VALUE) return -1;

    {   int kt = 0, hp = 0, po = 0;         /* NVMe 健康日志优先 */
        if (QueryNvmeSmart(h, &kt, &hp, &po) && kt > 0) t = kt;
    }
    if (t <= 0) t = QueryStorageTemp(h, NULL);   /* 温度属性（NVMe/SATA 通用） */
    if (t <= 0) {
        int at = -1, po = -1, bad = 0;           /* ATA SMART 属性表 */
        if (QueryAtaSmart(h, &at, &po, &bad) && at > 0) t = at;
    }
    CloseHandle(h);
    if (t <= 0) return -1;
    *celsius = (double)t;
    return 0;
}

int HwDevDiskHealth(int index, int *healthPct, int *powerOnHours)
{
    HANDLE h;
    if (index < 0 || (!healthPct && !powerOnHours)) return -2;
    h = OpenDrive(index);
    if (h == INVALID_HANDLE_VALUE) return -1;

    {   int kt = 0, hp = 0, po = 0;
        if (QueryNvmeSmart(h, &kt, &hp, &po)) {
            if (healthPct)    *healthPct = hp;
            if (powerOnHours) *powerOnHours = po;
            CloseHandle(h);
            return 0;
        }
    }
    {   int at = -1, po = -1, hp = 100;
        if (QueryAtaSmart(h, &at, &po, &hp)) {
            if (healthPct)    *healthPct = hp;      /* 关键属性最小 normalized 值（见 HwParseAtaSmart） */
            if (powerOnHours) *powerOnHours = po;
            CloseHandle(h);
            return 0;
        }
    }
    CloseHandle(h);
    return -1;
}
