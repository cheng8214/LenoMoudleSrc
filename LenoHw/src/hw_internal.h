/*
 * hw_internal.h -- 分层模块之间的内部接口（不对外导出）
 */
#ifndef HW_INTERNAL_H
#define HW_INTERNAL_H

#include "hwcore.h"

/* ---------------- 固件层（hw_fw.c） ---------------- */
typedef struct {
    BOOL    ok;
    wchar_t sysMan[64], sysProd[64], sysVer[64];
    wchar_t bbMan[64], bbProd[64];
    wchar_t biosVendor[64], biosVer[96], biosDate[32];
    wchar_t cpuSocket[48], cpuVer[128];
    int     chassis;
    HWCORE_MEMDEV mem[HWCORE_MAX_MEMDEV];
    int     memCount;
    int     memArrayMB;
} HW_FW;

/* ---------------- 管理层（hw_wmi.c） ---------------- */
typedef struct {
    BOOL    ok;                 /* WMI 可用 */
    BOOL    hasBoard, hasBios, hasCpu, hasMem, hasGpu, hasDisk, hasOs, hasSystem;
    wchar_t boardMan[64], boardProd[64];
    wchar_t biosVer[96], biosDate[32];
    wchar_t cpuName[192];
    int     cpuCores, cpuThreads, cpuMhz;
    unsigned long long memTotalMB;
    wchar_t gpuName[160];
    wchar_t diskModel[160];
    unsigned long long diskBytes;
    wchar_t osCaption[192];
    wchar_t sysMan[64], sysProd[64];
} HW_WMI;

/* ---------------- 硬件层（hw_hw.c） ---------------- */
typedef struct {
    BOOL    ok;                 /* PnP 枚举成功 */
    BOOL    gpuFound;
    wchar_t gpuName[160];       /* PnP DeviceDesc（已去掉 INF 前缀） */
    wchar_t gpuPnpId[160];      /* PCI\VEN_10DE&DEV_2D04&SUBSYS_41BC1458&REV_A1 */
    wchar_t gpuVen[8], gpuDev[8], gpuSub[12], gpuRev[8];
    unsigned long long gpuVram; /* 字节，0 表示未知 */
    BOOL    netFound;
    wchar_t netName[160];
    BOOL    audioFound;
    wchar_t audioName[160];
    BOOL    driverOk;           /* 可选驱动挂接成功 */
    int     cpuTjMax;           /* MSR 读到的 TjMax，0 未知 */
} HW_HW;

/* ---------------- 工具（hw_util.c） ---------------- */
void  HW_SafeCopy(wchar_t *dst, size_t cch, const wchar_t *src);
void  HW_Trim(wchar_t *s);
LONG  HW_RegStr(HKEY root, const wchar_t *sub, const wchar_t *name, wchar_t *buf, DWORD cch);
DWORD HW_RegDword(HKEY root, const wchar_t *sub, const wchar_t *name, DWORD defVal);
void  HW_Warn(HWCORE_INFO *info, const wchar_t *msg);
const wchar_t *HW_VendorCN(const wchar_t *in);
void  HW_LocalizeCPU(wchar_t *s, size_t cch);
BOOL  HW_IsHexTag(const wchar_t *s);
BOOL  HW_NameResolve(const wchar_t *key, wchar_t *out, int cch);
BOOL  HW_SanitizeOem(wchar_t *s);          /* 清掉 "To be filled by O.E.M." 之类 */
const wchar_t *HW_MemTypeStr(int code);
const wchar_t *HW_BusTypeStr(DWORD bus);
BOOL  HW_ParseInfDesc(const wchar_t *in, wchar_t *out, size_t cch);

extern wchar_t g_hwDevicePath[260];        /* 可选驱动设备名，空=不挂 */

/* 四层入口 */
void HwFwCollect(HW_FW *fw);
void HwWmiCollect(HW_WMI *wmi);
void HwHwCollect(HW_HW *hw);
void HwDevCollect(HWCORE_INFO *info, HW_FW *fw, HW_HW *hw);

const wchar_t *HwSourceName(HWCORE_SRC src);   /* 内部用，不再导出 */

/* 设备层：供传感器接口按 index 调用（每次只碰一条通道） */
int  HwDevDiskCount(void);
int  HwDevDiskTemp(int index, double *celsius);
int  HwDevDiskHealth(int index, int *healthPct, int *powerOnHours);
/* ★ 2026-11-29：NVMe 累计写入量（GB）；非 NVMe / 读不到返回 -1 */
int  HwDevDiskWrittenGb(int index, double *gb);
/* ★ 2026-11-29：CPU 总占用 / 内存占用（百分比；读不到 -1） */
int  HwDevCpuLoad(int *percent);
int  HwDevMemLoad(int *percent);
/* ★ 2026-11-29：电池（笔记本）；台式机/无电池返回 -1 */
int  HwDevBattery(int *percent, int *onAc);
int  HwDevGpuCount(void);
int  HwDevGpuTemp(int index, double *celsius);
int  HwDevGpuLoad(int index, int *percent);
int  HwDevGpuFanRpm(int index, int *rpm);   /* 1=有读数 0=不支持 */

/* 主板 SIO/EC（hw_sio.c）：Nuvoton NCT6683D/6686D/6687D，经 RwDrv 端口通道读 EC 空间 */
int  HwSioBoardTempCount(void);
/* ★ 2026-11-29：电压通道（寄存器/增益照 LHM；EC 家族暂不支持 ⇒ 0） */
int  HwSioVoltCount(void);
int  HwSioVolt(int index, double *volts);
/* ★ 2026-11-29：电压通道名编号（EC 家族 1..14；其它厂商 0 = 无名字） */
int  HwSioVoltNameId(int index);
/* 通道名编号（1..7 = PECI_0/CPUTIN/SYSTIN/AUXTIN0-3；0 = 未知），见 hw_sio.c */
int  HwSioTempNameId(int index);
/* 型号编号（M_* 枚举，0=未知）—— 界面显示型号名用（id/rev 已由模块判定过） */
int  HwSioModelId(void);
int  HwSioBoardTemp(int index, double *celsius);
int  HwSioFanCount(void);
int  HwSioFanSpeed(int index, int *rpm);
int  HwSioChipId(unsigned int *chipId, unsigned int *revision, unsigned int *basePort);
/* ★ 2026-11-29：诊断 —— 芯片不在白名单时也能拿到原始 id/rev，以及**实际响应的配置口**
 *   （0x4E 或 0x2E；0 = 两对端口都没响应 ⇒ RwDrv 端口通道没生效） */
int  HwSioRawInfo(unsigned int *chipId, unsigned int *revision, unsigned int *cfgPort);
/* ★ 2026-11-29：驱动装载诊断（0=未尝试 1=已打开 2=CreateFile 失败 3=装服务失败
 *   4=装好但设备开不了 5=IOCTL 失败）；sysErr = 那一步的 Win32 错误码 */
int  HwSioDrvDiag(unsigned int *stage, unsigned int *sysErr);

/* 驱动自动装载（hw_drvload.c）：仿图吧工具，就地 CreateService + StartService */
int  HwSysPath(const char *sysFile, char *out, int cch);
int  HwEnsureService(const char *svcName, const char *sysFile);

#endif /* HW_INTERNAL_H */