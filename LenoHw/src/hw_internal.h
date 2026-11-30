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
/* ★ 2026-11-30：单块盘的身份（型号 UTF-8 / 容量字节 / 1=固态 0=机械 -1=未知 / 总线类型） */
int  HwDevDiskDesc(int index, char *buf, int cch, unsigned long long *bytes, int *isSsd, int *busType);

/* 主板 SIO/EC（hw_sio.c）：Nuvoton NCT6683D/6686D/6687D，经 RwDrv 端口通道读 EC 空间 */
int  HwSioBoardTempCount(void);
/* ★ 2026-11-29：电压通道（寄存器/增益照 LHM；EC 家族暂不支持 ⇒ 0） */
int  HwSioVoltCount(void);
int  HwSioVolt(int index, double *volts);
/* ★ 2026-11-29：电压通道名编号（EC 家族 1..14；★ 2026-11-30：ITE 家族 15=+3VSB / 16=CMOS 电池；
 *   其它通道/厂商 0 = 无名字，界面显示 Vn）。板级表命中时以字符串接口为准 */
int  HwSioVoltNameId(int index);
/* ★ 2026-11-30：板级表（LHM 生成）给的通道名 —— 0 = 查到了，-1 = 没有 */
int  HwSioVoltName(int index, char *buf, int cch);
int  HwSioTempName(int index, char *buf, int cch);
int  HwSioFanName(int index, char *buf, int cch);
/* ★ 2026-11-30：诊断 —— 0 = 命中 LHM 板级表，-1 = 未命中（buf 里给"芯片@厂商/型号"） */
int  HwSioBoardMatch(char *buf, int cch);
/* 通道名编号（1..7 = PECI_0/CPUTIN/SYSTIN/AUXTIN0-3；0 = 未知），见 hw_sio.c */
int  HwSioTempNameId(int index);
/* 型号编号（M_* 枚举，0=未知）—— 界面显示型号名用（id/rev 已由模块判定过） */
int  HwSioModelId(void);
int  HwSioBoardTemp(int index, double *celsius);
int  HwSioFanCount(void);
int  HwSioFanSpeed(int index, int *rpm);
int  HwSioChipId(unsigned int *chipId, unsigned int *revision, unsigned int *basePort);
/* ★ 2026-11-29：诊断 —— 芯片不在白名单时也能拿到原始 id/rev，以及**实际响应的配置口**
 *   （0x4E 或 0x2E）；返回 -1 = 两对端口都没响应（含补过 LPC 译码窗口之后） */
int  HwSioRawInfo(unsigned int *chipId, unsigned int *revision, unsigned int *cfgPort);
/* ============================================================================
 * 主板级传感器表（★ 2026-11-30，由 gen_lhm_boards.py 从 LibreHardwareMonitor 生成）
 * ----------------------------------------------------------------------------
 * 为什么需要：Super I/O 的通道含义和电压分压比是 **主板厂商 × 主板型号** 级的
 *   —— 同一颗 IT8772E，技嘉板 index7 是 +3VSB，华硕板可能是别的。芯片级只能给出
 *   "原始读数"，只有查板级表才能显示正确的名字和电压值（LHM 的 3000+ 行表就是干这个的）。
 * ========================================================================== */
typedef struct {
    const char *name;        /* 通道名（UTF-8 英文，与 LHM 一致） */
    unsigned char idx;       /* 芯片通道号 */
    float ri, rf, vf;        /* 分压比：V = value + (value - vf) * ri / rf */
    unsigned char hidden;    /* 1 = LHM 自己也标记为"不展示"（我们按无名处理） */
} HwLhmVolt;

typedef struct { const char *name; unsigned char idx; } HwLhmChan;

typedef struct {
    const char *chip;        /* LHM 的 Chip 枚举名，如 "IT8772E" / "NCT6791D" */
    const char *mfr;         /* LHM 的 Manufacturer 枚举名；0 = 任意厂商 */
    const char *model;       /* LHM 的 Model 枚举名；0 = 该厂商任意型号 */
    const HwLhmVolt *v; unsigned char vn;
    const HwLhmChan *t; unsigned char tn;
    const HwLhmChan *f; unsigned char fn;
} HwLhmBoard;

typedef struct { const char *pat; unsigned char mode; short id; } HwLhmPat;  /* mode: 0=StartsWith 1=Equals 2=Contains */

/* chipName 用 LHM 的 Chip 名；smbiosMfr/Prod = SMBIOS Type2 的厂商/型号原始串。
 * 返回 0 = 这颗芯片在表里没有匹配这块板子的条目（走芯片级默认）✓ */
const HwLhmBoard *HwLhmFindBoard(const char *chipName, const char *smbiosMfr, const char *smbiosProd);

/* ★ 2026-11-29：驱动装载诊断（0=未尝试 1=已打开 2=CreateFile 失败 3=装服务失败
 *   4=装好但设备开不了 5=IOCTL 失败 6=驱动可用但配置口无响应）；sysErr = 那一步的错误码 */
int  HwSioDrvDiag(unsigned int *stage, unsigned int *sysErr);

/* 驱动自动装载（hw_drvload.c）：仿图吧工具，就地 CreateService + StartService */
int  HwSysPath(const char *sysFile, char *out, int cch);
int  HwEnsureService(const char *svcName, const char *sysFile);

#endif /* HW_INTERNAL_H */