/*
 * hwcore.h -- 硬件配置采集 DLL（v3：跨平台 + 更准的温度/寿命字段）
 *
 * Windows：四层取证（固件 SMBIOS / 管理 WMI / 硬件 PnP+IOCTL / 设备厂商 DXGI+NVML）
 * Linux/macOS：POSIX 后端（/sys、/proc、sysctl），无驱动、无特权亦可取到基础配置
 *
 * 两个平台共用同一个结构体定义与导出名，宿主代码不需要改。
 */
#ifndef HWCORE_H
#define HWCORE_H

#ifdef _WIN32
#include <windows.h>
#include <stdint.h>
#ifdef HWCORE_EXPORTS
#define HWAPI __declspec(dllexport)
#else
#define HWAPI __declspec(dllimport)
#endif
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#else
#include <wchar.h>
#include <stdint.h>
typedef uint32_t DWORD;
typedef int      BOOL;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#ifndef WINAPI
#define WINAPI
#endif
#if defined(HWCORE_EXPORTS) && defined(__GNUC__)
#define HWAPI __attribute__((visibility("default")))
#else
#define HWAPI
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define HWCORE_VERSION          0x0600      /* 6.0：新增主板 SIO/EC 温度与机箱风扇 */
#define HWCORE_MAX_MEMDEV       8
#define HWCORE_TXT              256
#define HWCORE_MAX_NAME_MAP     64

/* 字段来源：对应四层取证 + 平台文件系统（Linux/macOS） */
typedef enum {
    HS_NONE = 0,
    HS_SMBIOS,      /* 固件层：Windows SMBIOS('RSMB') / Linux DMI / macOS IOKit */
    HS_WMI,         /* 管理层：WMI（Windows 专有） */
    HS_PNP,         /* 硬件层：SetupAPI / sysfs 设备树 */
    HS_IOCTL,       /* 设备层：DeviceIoControl / ioctl */
    HS_SDK,         /* 厂商/图形层：DXGI、NVML、Metal/IOKit */
    HS_REGISTRY,    /* 注册表 / 配置文件兜底 */
    HS_SYSFS        /* Linux/macOS 的 /sys、/proc、sysctl */
} HWCORE_SRC;

typedef struct {
    wchar_t     vendor[64];      /* 原始厂商串（可能是 JEDEC ID，如 0x0E29） */
    wchar_t     vendorName[64];  /* 名称表解析后的品牌 */
    wchar_t     part[96];
    wchar_t     slot[32];
    int         sizeMB;
    int         typeCode;        /* 0x1A=DDR4, 0x1D=DDR5 */
    int         speedMTs;
    HWCORE_SRC  src;
} HWCORE_MEMDEV;

typedef struct {
    /* 整机 / 系统 */
    wchar_t     machine[HWCORE_TXT];
    HWCORE_SRC  srcMachine;
    wchar_t     os[HWCORE_TXT];
    HWCORE_SRC  srcOs;

    /* 处理器 */
    wchar_t     cpu[HWCORE_TXT];
    HWCORE_SRC  srcCpu;
    wchar_t     cpuVendor[32];
    wchar_t     cpuBrand[128];
    int         cpuCores;
    int         cpuThreads;
    int         cpuMhz;          /* 当前/标称主频 */
    int         cpuBaseMhz;      /* CPUID 0x16 基准频率，0 表示不支持 */

    /* 内存 */
    wchar_t     memSummary[HWCORE_TXT];
    uint64_t memTotalMB;
    HWCORE_SRC  srcMem;
    HWCORE_MEMDEV mem[HWCORE_MAX_MEMDEV];
    int         memCount;

    /* 显卡 */
    wchar_t     gpu[HWCORE_TXT];
    HWCORE_SRC  srcGpu;
    wchar_t     gpuPnpId[160];
    uint64_t gpuVramMB;

    /* 主板 / BIOS */
    wchar_t     board[HWCORE_TXT];
    HWCORE_SRC  srcBoard;
    wchar_t     biosVendor[64];
    wchar_t     biosVersion[96];
    wchar_t     biosDate[32];
    HWCORE_SRC  srcBios;

    /* 显示器 */
    wchar_t     monitor[HWCORE_TXT];   /* 多个显示器用 " + " 连接 */
    HWCORE_SRC  srcMonitor;
    double      monitorInch;           /* 第一台显示器的英寸数 */
    int         monitorCount;

    /* 硬盘 */
    wchar_t     disk[HWCORE_TXT];
    HWCORE_SRC  srcDisk;
    uint64_t diskBytes;
    int         diskIsSsd;             /* 1=固态 0=机械 -1=未知 */

    /* 网卡 / 声卡 */
    wchar_t     net[HWCORE_TXT];
    HWCORE_SRC  srcNet;
    wchar_t     audio[HWCORE_TXT];
    HWCORE_SRC  srcAudio;

    /* 采集元信息 */
    DWORD       flags;
    int         usedMs;
    wchar_t     warnings[512];
} HWCORE_INFO;

/* flags 位 */
#define HWCORE_F_FW_OK        0x0001u
#define HWCORE_F_WMI_OK       0x0002u
#define HWCORE_F_HW_OK        0x0004u
#define HWCORE_F_DRIVER       0x0008u
#define HWCORE_F_SDK_OK       0x0010u
#define HWCORE_F_ATA_IDENT    0x0080u   /* 读到 ATA IDENTIFY（判定 SSD/HDD） */
#define HWCORE_F_POSIX        0x0100u   /* POSIX 后端（Linux/macOS） */

/* ================= 一、静态信息（只调一次，内部不采集任何温度） ================= */
HWAPI int WINAPI HWCORE_CollectInfo(HWCORE_INFO *info);

/* JSON 输出：0=成功；-needed=缓冲不足（needed 为所需字节数，调用方扩容重试） */
HWAPI int WINAPI HWCORE_InfoJson(char *buf, int cch, int *outLen);

/* ================= 二、传感器（每硬件一接口，可高频轮询） =================
 * 统一返回：0=成功，-1=该硬件/通道不支持，-2=参数非法。
 * index 与 HWCORE_INFO 中设备顺序一致（显卡按枚举序，磁盘按 PhysicalDrive 序）。
 * 这些函数内部惰性打开设备句柄并缓存，不做 WMI/SMBIOS 采集。
 */
HWAPI int WINAPI HWCORE_GetCpuTemp(double *celsius);
HWAPI int WINAPI HWCORE_GetGpuCount(int *count);
HWAPI int WINAPI HWCORE_GetGpuTemp(int index, double *celsius);
HWAPI int WINAPI HWCORE_GetGpuLoad(int index, int *percent);
HWAPI int WINAPI HWCORE_GetDiskCount(int *count);
HWAPI int WINAPI HWCORE_GetDiskTemp(int index, double *celsius);
HWAPI int WINAPI HWCORE_GetDiskHealth(int index, int *healthPct, int *powerOnHours);
/* ★ 2026-11-29：NVMe 累计写入量（GB）；非 NVMe / 读不到返回 -1 */
HWAPI int WINAPI HWCORE_GetDiskWrittenGb(int index, double *gb);
/* ★ 2026-11-30：单块盘的型号/容量/介质/总线（界面按块列出所有盘用；名字是 UTF-8）
 *   0 = 成功；-1 = 打开失败（该 index 没有盘） */
HWAPI int WINAPI HWCORE_GetDiskDesc(int index, char *buf, int cch,
                                    unsigned long long *bytes, int *isSsd, int *busType);
/* ★ 2026-11-29：CPU 总占用 / 内存占用（百分比；读不到 -1） */
HWAPI int WINAPI HWCORE_GetCpuLoad(int *percent);
HWAPI int WINAPI HWCORE_GetMemLoad(int *percent);
/* ★ 2026-11-29：电池（笔记本）percent / onAc；无电池 -1 */
HWAPI int WINAPI HWCORE_GetBattery(int *percent, int *onAc);
/* ★ 2026-11-29：读一条 MSR（诊断用；0=成功，-1=驱动不可用/读失败） */
HWAPI int WINAPI HWCORE_ReadMsr(int index, unsigned *lo, unsigned *hi);
HWAPI int WINAPI HWCORE_GetFanSpeed(int index, int *rpm);   /* 显卡风扇（NVAPI tach） */

/* ---- 主板 SIO/EC（Nuvoton NCT6683D/6686D/6687D，经 RwDrv 端口通道） ----
 * 通道：RWEverything 的 RwDrv.sys（图吧工具箱自带，签名有效）。
 * 读法：NCT6687D 系列的 EC 空间（base+4 PAGE / base+5 INDEX / base+6 DATA）。
 * 没有该驱动或芯片不是这三型时返回 -1，不返回假数据。 */
HWAPI int WINAPI HWCORE_GetBoardTempCount(int *count);       /* 通常 7 */
HWAPI int WINAPI HWCORE_GetBoardTemp(int index, double *celsius);
/* ★ 2026-11-29：SIO 电压通道（各家寄存器/增益照 LHM；EC 家族暂不支持 ⇒ count = 0） */
HWAPI int WINAPI HWCORE_GetSioVoltCount(int *count);
HWAPI int WINAPI HWCORE_GetSioVolt(int index, double *volts);
/* ★ 2026-11-29：电压通道名编号（EC 家族 1..14；★ 2026-11-30：ITE 家族 15=+3VSB、16=CMOS 电池；
 *   其它通道/厂商 0 = 无名字，界面显示 Vn）。板级表命中时以 GetSioVoltName 的字符串为准 */
HWAPI int WINAPI HWCORE_GetSioVoltNameId(int index);
/* ★ 2026-11-30：**主板级通道名**（数据来自 LHM 生成的板级表，见 README）
 *   0 = 写入了名字；-1 = 这块板子/这颗芯片没有该通道的名字（调用方显示 Vn / 序号） */
HWAPI int WINAPI HWCORE_GetSioVoltName(int index, char *buf, int cch);
HWAPI int WINAPI HWCORE_GetSioTempName(int index, char *buf, int cch);
HWAPI int WINAPI HWCORE_GetSioFanName(int index, char *buf, int cch);
/* ★ 2026-11-30：诊断 —— 0 = 命中 LHM 板级表，-1 = 未命中；
 *   buf 里给 "IT8772E @ Gigabyte/Z68XP-UD3R" 或 "IT8772E @ HUANANZHI/B75（未命中 LHM 板级表）" */
HWAPI int WINAPI HWCORE_GetSioBoardMatch(char *buf, int cch);
HWAPI int WINAPI HWCORE_GetSioFanCount(int *count);          /* 通常 16 */
HWAPI int WINAPI HWCORE_GetSioFanSpeed(int index, int *rpm); /* 0 RPM = 未接/停转 */
HWAPI int WINAPI HWCORE_GetSioInfo(int *chipId, int *revision, int *basePort);
/* ★ 2026-11-29：诊断接口 —— 芯片**不在白名单**时也能拿到探测到的原始 id/rev，
 *   以及**实际响应的配置端口**（0x4E / 0x2E）。
 *   0 = 至少读到 SIO（支持与否看 GetSioInfo）；-1 = 端口全无响应
 *   ★ 2026-11-30：**契约修正** —— 端口全无响应时必须返回 -1（原来填 chipId=0xFF 还返回 0，
 *   界面把"读不到"说成"芯片尚未支持"）。此时 stage 也会变成 6（见下） */
HWAPI int WINAPI HWCORE_GetSioRawId(int *chipId, int *revision, int *cfgPort);
/* ★ 2026-11-29：RwDrv 装载诊断 —— stage: 0=未尝试 1=已打开 2=CreateFile 失败
 *   3=装服务失败 4=装好但设备仍开不了 5=IOCTL 失败
 *   ★ 2026-11-30：6 = 驱动可用，但两对配置口（含补过 LPC 译码窗口之后）仍无响应；
 *   sysErr = 对应 Win32 错误码 ✓ */
HWAPI int WINAPI HWCORE_GetSioDrvDiag(int *stage, int *sysErr);
/* 温度通道名编号：1=PECI_0 2=CPUTIN 3=SYSTIN 4..7=AUXTIN0..3；0=未知（EC 家族没有权威名表） */
HWAPI int WINAPI HWCORE_GetSioTempNameId(int index);
/* ★ 2026-11-29：型号编号（hw_sio.c 的 M_* 枚举；0=未知）—— 型号名由上层映射 */
HWAPI int WINAPI HWCORE_GetSioModelId(void);

/* ================= 三、版本 ================= */
HWAPI DWORD WINAPI HWCORE_GetVersion(void);
/* ★ 2026-11-29：平台编号（0=Windows 1=Linux 2=macOS 3=其它）
 *   用途：界面要按平台给不同的"不可用"说明（Windows 是驱动/Super-IO，Linux 是 hwmon）✓ */
HWAPI int WINAPI HWCORE_GetPlatform(void);
/* CPU 详情（品牌/基频/核心线程/缓存/TjMax/倍频/每核温度/封装功耗）输出 UTF-8 JSON。
 * 返回写入字节数；cch 不足返回 -need；参数非法 -2。
 * 优先走 WinRing0 的 MSR，无驱动时输出 CPUID/注册表可得部分（source=cpuid-only）。 */
HWAPI int WINAPI HWCORE_CpuInfoJson(char *buf, int cch);

HWAPI const wchar_t * WINAPI HWCORE_GetVersionString(void);

/* 停止并删除本进程装过的驱动服务（正常退出由 DllMain 自动做；这里是显式通道）。
 * 返回删除的服务数量。POSIX 没有内核驱动 ⇒ 恒 0。 */
HWAPI int WINAPI HWCORE_ShutdownDrivers(void);

#ifdef __cplusplus
}
#endif

#endif /* HWCORE_H */