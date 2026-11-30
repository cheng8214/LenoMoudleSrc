/*
 * hw_sio.c -- 主板 SIO/EC 传感器（Nuvoton NCT67xx / ITE IT87xx / Winbond W836xx / Fintek F718xx）
 *
 * 通道：RWEverything 的 RwDrv.sys（图吧工具箱自带、签名有效、设备可直接打开）
 *   协议来自 RwDrv.sys 反汇编（不是猜的），功能码：
 *     0x222810 = in byte   （port@buf+0 → 值@buf+4）      ← 只读，寄存器读一律用它
 *     0x222814 = out byte  （port@buf+0, val@buf+4）
 *     0x222820 = in dword  / 0x222824 = out dword         （PCI 配置空间 0xCF8/0xCFC 用）
 *     0x222828 = out byte + in byte（port@0 / port@4 / val@8 → 值@0xC）
 *   ⚠ 0x222828 在读之前会先写 buf[8]（调用处传 0）⇒ 用它会顺手把 0 写进读到的寄存器，
 *     HWM 里 RW 的（风扇分频 / PWM）会被清零。所以注册器读只用 0x222810 ✓
 *
 * 读法依据 LibreHardwareMonitor：
 *   NCT6683D/6686D/6687D 走 EC 空间，不走传统 bank(0x4E/0x5)：
 *     base + 0x04 = PAGE 寄存器（同时是访问权标志，0xFF = 空闲）
 *     base + 0x05 = INDEX
 *     base + 0x06 = DATA
 *   时序：等 [base+4]==0xFF -> 写 page -> 写 index, 读 data -> 写 0xFF 释放
 *   温度 0x100,0x102,...,0x10C(page 1)：T = (sbyte)data + 0.5*((data[reg+1]>>7)&1)
 *   风扇 0x140,0x142,...,0x15E(page 1)：rpm = (data[reg]<<8)|data[reg+1]（直接 RPM）
 *   其余家族（NCT67xx banked / IT87xx / W836xx / F718xx）：写 base+5 ← 寄存器号，
 *   读 base+6（ITE 与 Fintek 没有 bank 概念；Winbond 先用 base+5←0x4E / base+6←bank）
 *
 * ★ 2026-11-30：**芯片认不到时先看 PCH 的 LPC 译码窗口**（见 SioEnsureDecode）——
 *   HUANANZHI B75 就是 BIOS 把 0x2E/0x4E 的译码窗口关了，端口读回 0xFF，
 *   看起来像"没有 SIO/芯片不支持"，实际补一个 Generic I/O Range 就通了（IT8772E）。
 *
 * 返回约定与其它模块一致：0=成功，-1=该硬件/通道不支持，-2=参数非法。
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "hwcore.h"
#include "hw_internal.h"

#define RW_PORT_RW_BYTE 0x222828

/* ★ 2026-11-29：配置端口改成**运行期可选**（0x4E/0x4F 或 0x2E/0x2F，见 SioProbe 说明） */
static unsigned short g_idx = 0x4E;        /* 配置索引口 */
static unsigned short g_dat = 0x4F;        /* 配置数据口 */
#define SIO_LDN        0x07
#define SIO_LDN_HWM    0x0B

/* 前向声明：ITE 段排在 RwWrRd / g_base 的定义之前（本文件顺序：ITE 常量 → 驱动通道 → HWM 访问） */
static unsigned short g_base;
static int RwWrRd(unsigned short wrPort, unsigned char val, unsigned short rdPort, unsigned char *out);
static int RwPortIn(unsigned short port, unsigned char *out);
static int RwPortOut(unsigned short port, unsigned char val);
static void SioNuvotonUnlock(int model);

/* ============================================================================
 * ITE IT87xx 家族（★ 2026-11-29 照 LibreHardwareMonitor IT87XX.cs / LpcIO.cs 复刻）
 * ----------------------------------------------------------------------------
 * 为什么加：LHM 支持的板子里 ITE 占很大一块（技嘉/华擎/老华硕），只认 Nuvoton 的话
 *   换台电脑就"通道不可用"。
 * 要点（与 Nuvoton 的差别）：
 *   · 芯片 id 是 **16 位字**（读 0x20 得高字节、0x21 得低字节）⇒ idw = (id<<8)|rev
 *   · 进门序列是 0x87 / 0x01 / 0x55 / 0xAA（Nuvoton 只要 0x87 两次）
 *   · HWM 逻辑设备是 LDN 0x04（Nuvoton 是 0x0B）
 *   · HWM 寄存器访问：写 base+5 <- 寄存器号，读 base+6（与 Nuvoton 同形）
 *   · 温度 0x29..0x2E（sbyte，0 < v < 127 才有效）
 *   · 风扇 6 路：0x0D/0x0E/0x0F/0x80/0x82/0x4C（低字节）+ 0x18/0x19/0x1A/0x81/0x83/0x4D（高字节）
 *     IT8665E / IT8625E 的第 6 路换成 0x93/0x94（LHM 的 *_ALT 表，整表替换）
 *     16 位计数：RPM = 1.35e6 / (count*2)；8 位：RPM = 1.35e6 / (v*divisor)，divisor 在 0x0B
 *   ⚠ 各芯片的"是否 16 位计数"有版本差异（LHM 对 IT8705F/IT8712F 按版本判）；另外
 *     **FAN3/FAN4/FAN5 是否真的在 16 位模式要读寄存器 0x0C 的 bit4/bit5/bit2**
 *     （IT8665E 的 FAN5 在 0x0B 的 bit3）—— 位为 0 时该通道读出来是垃圾，
 *     LHM 直接标成不可用 ✓
 * ========================================================================== */
enum {
    MI_UNKNOWN = 0,
    MI_8613 = 20, MI_8620, MI_8625, MI_8628, MI_8631, MI_8655, MI_8665,
    MI_8686, MI_8688, MI_8689, MI_8695, MI_8696, MI_8705, MI_8712,
    MI_8716, MI_8718, MI_8720, MI_8721, MI_8726, MI_8728, MI_8733,
    MI_8771, MI_8772, MI_8790, MI_8792,
    /* ★ 2026-11-30：后补的型号**追加在末尾**，不插在中间 —— 这些编号是跨模块/界面的
     *   （hw_viewer 的 sioName 按编号映射），插队会把已有编号全顶掉 ✓ */
    MI_8638 = 45
};

static int IteIdentify(unsigned short idw)
{
    switch (idw) {
    case 0x8613: return MI_8613;
    case 0x8620: return MI_8620;
    case 0x8625: return MI_8625;
    case 0x8628: return MI_8628;
    case 0x8631: return MI_8631;
    case 0x8638: return MI_8638;
    case 0x8655: return MI_8655;
    case 0x8665: return MI_8665;
    case 0x8686: return MI_8686;
    case 0x8688: return MI_8688;
    case 0x8689: return MI_8689;
    case 0x8695: return MI_8695;
    case 0x8696: return MI_8696;
    case 0x8705: return MI_8705;
    case 0x8712: return MI_8712;
    case 0x8716: return MI_8716;
    case 0x8718: return MI_8718;
    case 0x8720: return MI_8720;
    case 0x8721: return MI_8721;
    case 0x8726: return MI_8726;
    case 0x8728: return MI_8728;
    case 0x8733: return MI_8733;
    case 0x8771: return MI_8771;
    case 0x8772: return MI_8772;
    case 0x8790: return MI_8790;
    case 0x8792: return MI_8792;
    }
    return MI_UNKNOWN;
}

#define ITE_TEMP_COUNT 7
#define ITE_FAN_COUNT  6

/* ★ 2026-11-29：**各型号的通道数**（照 LHM IT87XX.cs 的 switch 表；没列到的走 default 9/3/5） */
static int g_iteTempN = 3, g_iteFanN = 5, g_iteVoltN = 9;
static unsigned char g_iteVer = 0;
static int g_ite16bit = 1;

static void IteProfile(int m)
{
    g_iteTempN = 3; g_iteFanN = 5; g_iteVoltN = 9;
    switch (m) {
    case MI_8613: g_iteVoltN = 10; g_iteTempN = 4; g_iteFanN = 5; break;
    case MI_8625: g_iteVoltN = 7;  g_iteTempN = 3; g_iteFanN = 6; break;
    case MI_8628: g_iteVoltN = 10; g_iteTempN = 6; g_iteFanN = 6; break;
    case MI_8631: g_iteVoltN = 9;  g_iteTempN = 2; g_iteFanN = 2; break;
    case MI_8638: g_iteVoltN = 9;  g_iteTempN = 2; g_iteFanN = 2; break;
    case MI_8655: g_iteVoltN = 9;  g_iteTempN = 6; g_iteFanN = 3; break;
    case MI_8665: g_iteVoltN = 9;  g_iteTempN = 6; g_iteFanN = 6; break;
    case MI_8686: g_iteVoltN = 10; g_iteTempN = 7; g_iteFanN = 6; break;   /* LHM：IT8686E 有 7 路温度 */
    case MI_8688: g_iteVoltN = 11; g_iteTempN = 6; g_iteFanN = 6; break;
    case MI_8689: g_iteVoltN = 10; g_iteTempN = 6; g_iteFanN = 6; break;
    case MI_8695: g_iteVoltN = 9;  g_iteTempN = 3; g_iteFanN = 3; break;   /* IT87952E */
    case MI_8696: g_iteVoltN = 10; g_iteTempN = 6; g_iteFanN = 6; break;
    case MI_8705: g_iteVoltN = 9;  g_iteTempN = 3; g_iteFanN = 3; break;
    case MI_8792: g_iteVoltN = 9;  g_iteTempN = 3; g_iteFanN = 3; break;   /* IT8792E（也覆盖 0x8733） */
    default: break;
    }
}

static int g_vendor = 0;              /* 0 = Nuvoton/banked，1 = ITE */
static int g_iteModel = MI_UNKNOWN;

/* HWM 寄存器读：写 base+5 <- reg，读 base+6（与 Nuvoton 的 BankedRead 同形，但没有 bank 概念）
 * ★ 2026-11-30：读走 RwPortIn（只读），不要用 RwWrRd —— 那个原语在读之前会先写 0 到
 *   读端口，等于把 HWM 里 RW 的寄存器（风扇分频 0x0B / PWM 0x15-0x1A）清零 ✓ */
static int IteRead(unsigned char reg, unsigned char *out)
{
    if (!RwPortOut((unsigned short)(g_base + 0x05), reg)) return 0;
    return RwPortIn((unsigned short)(g_base + 0x06), out);
}
/* ============================================================================
 * Winbond W836xx（★ 2026-11-29 照 LibreHardwareMonitor W836XX.cs 复刻）
 * ----------------------------------------------------------------------------
 * 识别：厂商 id —— bank 0x80 的 0x4F 左移 8，或 bank 0 的 0x4F，得 0x5CA3 ⇒ 是 Winbond ✓
 * 访问：与 Nuvoton banked 完全同形（base+5 ← 0x4E、base+6 ← bank、base+5 ← reg、读 base+6）
 * 温度 3 路：(bank,reg) = (1,0x50) (2,0x50) (0,0x27)，bank>0 时小数位在 reg+1 的 bit7，
 *           值 = ((sbyte)reg << 1 | 小数) / 2，-55..125 之外判无效
 * 风扇 5 路：(bank,reg) = (0,0x28) (0,0x29) (0,0x2A) (0,0x3F) (5,0x53)，
 *           8 位计数，分频位来自 (0,0x47/0x4B/0x4C/0x59/0x5D) 的 3 个位，
 *           RPM = 1.35e6 / (count * (1 << 分频))；count == 0xFF 视为无信号
 * ========================================================================== */
#define WB_VENDOR_ID 0x5CA3
#define WB_TEMP_COUNT 3
#define WB_FAN_COUNT  5
#define MI_WINBOND    60        /* 型号编号（型号名由界面映射，先统一叫 W836xx） */
enum { MI_W83627DHG = 61, MI_W83667HG, MI_W83627DHGP, MI_W83667HGB, MI_W83627EHF,
       MI_W83627THF, MI_W83627HF, MI_W83687THF };

/* Winbond 型号细分：照 LHM LpcIO.cs 的 (id, rev) 表（认不出的仍按通用 W836xx 处理 ✓） */
static int WbIdentify(unsigned char id, unsigned char rev)
{
    switch (id) {
    case 0x52: if ((rev & 0xF0) == 0x20) return MI_W83627DHG; break;
    case 0x5C: if ((rev & 0xF0) == 0x30) return MI_W83627EHF; break;
    case 0x60: if ((rev & 0xF0) == 0x10) return MI_W83627THF; break;
    case 0x70: if ((rev & 0xF0) == 0x40) return MI_W83627HF; break;
    case 0x82: if ((rev & 0xF0) == 0x80) return MI_W83687THF; break;
    case 0xA5: if ((rev & 0xF0) == 0x10) return MI_W83667HG; break;
    case 0xB0: if ((rev & 0xF0) == 0x70) return MI_W83627DHGP; break;
    case 0xB3: if ((rev & 0xF0) == 0x50) return MI_W83667HGB; break;
    }
    return MI_WINBOND;
}

static int WbRead(unsigned char bank, unsigned char reg, unsigned char *out)
{
    if (!RwPortOut((unsigned short)(g_base + 0x05), 0x4E)) return 0;
    if (!RwPortOut((unsigned short)(g_base + 0x06), bank)) return 0;
    if (!RwPortOut((unsigned short)(g_base + 0x05), reg)) return 0;
    return RwPortIn((unsigned short)(g_base + 0x06), out);
}

/* ★ 2026-11-29：Winbond 的"这一路其实是 PECI"标记（LHM W836XX.cs 的 _peciTemperature）：
 *   W83667HG/HGB：0x49 的 bit2/bit6；W83627DHG/DHGP：0x49 的 bit0-2 / bit4-6
 *   被标成 PECI 的那路读数是"PECI 源选择"而不是温度 ⇒ 必须判无效（否则显示荒唐值）✓ */
static int g_wbPeci[WB_TEMP_COUNT];

static void WbSetupPeci(int modelId)
{
    unsigned char v = 0;
    g_wbPeci[0] = 0; g_wbPeci[1] = 0; g_wbPeci[2] = 0;
    if (!WbRead(0, 0x49, &v)) return;
    if (modelId == MI_W83667HG || modelId == MI_W83667HGB) {
        g_wbPeci[0] = (v & 0x04) ? 1 : 0;
        g_wbPeci[1] = (v & 0x40) ? 1 : 0;
    } else if (modelId == MI_W83627DHG || modelId == MI_W83627DHGP) {
        g_wbPeci[0] = (v & 0x07) ? 1 : 0;
        g_wbPeci[1] = (v & 0x70) ? 1 : 0;
    }
}

/* ============================================================================
 * Fintek F718xx（★ 2026-11-29 照 LibreHardwareMonitor F718XX.cs / LpcIO.cs 复刻）
 * ----------------------------------------------------------------------------
 * 识别：(0x20)=id、(0x21)=rev，LHM 的 (id,rev) 表：0x05/0x07→F71858、0x05/0x41→F71882、
 *       0x06/0x01→F71862、0x07/0x23→F71889F、0x08/0x14→F71869、0x09/0x01→F71808E、
 *       0x09/0x09→F71889ED、0x10/0x05→F71889AD、0x10/0x07→F71869A、0x11/0x06→F71878AD、
 *       0x11/0x18→F71811
 * 访问：写 base+5 ← 寄存器号，读 base+6（同 ITE）
 * 温度（default 分支）：0x70 + 2*(i+1)，sbyte，0 < v < 127 才有效
 * 风扇 4 路：0xA0/0xB0/0xC0/0xD0（16 位），RPM = 1.5e6 / value（value >= 0xFFF 视为无信号）
 * ========================================================================== */
#define FN_TEMP_COUNT 4
#define FN_FAN_COUNT  4
enum { MI_F71858 = 70, MI_F71882, MI_F71862, MI_F71889F, MI_F71869,
       MI_F71808E, MI_F71889ED, MI_F71889AD, MI_F71869A, MI_F71878AD, MI_F71811 };

static int FintekIdentify(unsigned char id, unsigned char rev)
{
    switch (id) {
    case 0x05: if (rev == 0x07) return MI_F71858; if (rev == 0x41) return MI_F71882; break;
    case 0x06: if (rev == 0x01) return MI_F71862; break;
    case 0x07: if (rev == 0x23) return MI_F71889F; break;
    case 0x08: if (rev == 0x14) return MI_F71869; break;
    case 0x09: if (rev == 0x01) return MI_F71808E; if (rev == 0x09) return MI_F71889ED; break;
    case 0x10: if (rev == 0x05) return MI_F71889AD; if (rev == 0x07) return MI_F71869A; break;
    case 0x11: if (rev == 0x06) return MI_F71878AD; if (rev == 0x18) return MI_F71811; break;
    }
    return MI_UNKNOWN;
}

static int g_fintekModel = MI_UNKNOWN;

/* ★ 2026-11-29：Fintek 各型号通道数（LHM F718XX.cs 的构造器）：
 *   电压 3（F71858）/9；温度 2（F71808E）/3；风扇 4（F71882、F71858）/3 */
static int g_fnTempN = 3, g_fnFanN = 3, g_fnVoltN = 9;

static void FnProfile(int m)
{
    g_fnVoltN = (m == MI_F71858) ? 3 : 9;
    g_fnTempN = (m == MI_F71808E) ? 2 : 3;
    g_fnFanN  = (m == MI_F71882 || m == MI_F71858) ? 4 : 3;
}

/* Fintek 的 HWM 寄存器读：与 ITE 同形（写 base+5，读 base+6） */
static int FnRead(unsigned char reg, unsigned char *out)
{
    if (!RwPortOut((unsigned short)(g_base + 0x05), reg)) return 0;
    return RwPortIn((unsigned short)(g_base + 0x06), out);
}

/* ============================================================================
 * 芯片型号表（Nuvoton NCT67xx 家族）
 * ----------------------------------------------------------------------------
 * 依据 LibreHardwareMonitor `LpcIO.cs` 的 (id, rev) → 型号 检测表：
 *   0x50/0x5x NCT610XD   0xB4/0x7x NCT6771F   0xC3/0x3x NCT6776F
 *   0xC4/0x02 NCT6799D   0xC4/0x06 NCT6701D   0xC5/0x6x NCT6779D
 *   0xC7/0x32 NCT6683D   0xC8/0x03 NCT6791D   0xC9/0x11 NCT6792D
 *   0xC9/0x13 NCT6792DA  0xD1/0x21 NCT6793D   0xD3/0x52 NCT6795D
 *   0xD4/0x23 NCT6796D   0xD4/0x2A NCT6796DR  0xD4/0x51 NCT6797D
 *   0xD4/0x2B NCT6798D   0xD4/0x40-41 NCT6686D  0xD5/0x92 NCT6687D
 * 目的（用户要求）：**任何一台电脑插上就能认**，不再靠"某台机器回报 id"逐个补。
 * 协议只有两套：
 *   · EC 空间（6683/6686/6687）：page/index/data at base+4/+5/+6
 *   · 传统 bank（其余）：base+5 ← 0x4E、base+6 ← bank、base+5 ← reg、读 base+6
 * 兼容：旧的 0xD2→6686D、0xD3→6683D（非 0x52 rev）照旧走 EC，避免把已能用的板子改坏 ✓
 * ========================================================================== */
enum {
    M_UNKNOWN = 0, M_610, M_6771, M_6776, M_6779, M_6791, M_6792, M_6792A,
    M_6793, M_6795, M_6796, M_6796R, M_6797, M_6798, M_6799, M_6701,
    M_6683, M_6686, M_6687
};

typedef struct {
    unsigned short reg;      /* 温度寄存器（bank 高字节 + 偏移） */
    unsigned short half;     /* 小数位寄存器（0 = 无） */
    unsigned short alt;      /* 备用寄存器（0 = 无） */
    unsigned char  halfBit;  /* 小数位在第几位（通常 7） */
    unsigned char  nameId;   /* 1=PECI 2=CPUTIN 3=SYSTIN 4..=AUXTIN0.. */
} TempDef;

/* banked 默认表（6779/6791/6792/6793/6795）—— LHM default 分支 ✓ */
static const TempDef kTempDefault[7] = {
    { 0x027, 0x000, 0x000, 0, 1 },
    { 0x073, 0x074, 0x491, 7, 2 },
    { 0x075, 0x076, 0x490, 7, 3 },
    { 0x077, 0x078, 0x492, 7, 4 },
    { 0x079, 0x07A, 0x493, 7, 5 },
    { 0x07B, 0x07C, 0x494, 7, 6 },
    { 0x150, 0x151, 0x495, 7, 7 }
};
/* 6771F / 6776F：顺序是 PECI / CPUTIN / AUXTIN / SYSTIN（LHM 6771 分支）✓ */
static const TempDef kTemp677x[4] = {
    { 0x027, 0x000, 0x000, 0, 1 },
    { 0x073, 0x074, 0x491, 7, 2 },
    { 0x075, 0x076, 0x490, 7, 4 },
    { 0x077, 0x078, 0x492, 7, 3 }
};
/* 6796D 家族：PECI/CPUTIN/SYSTIN/AUXTIN0..4（LHM 的 6796 分支，前 8 路）✓ */
static const TempDef kTemp6796[8] = {
    { 0x073, 0x074, 0x491, 7, 1 },
    { 0x075, 0x076, 0x490, 7, 2 },
    { 0x077, 0x078, 0x492, 7, 3 },
    { 0x079, 0x07A, 0x493, 7, 4 },
    { 0x07B, 0x07C, 0x494, 7, 5 },
    { 0x07D, 0x07E, 0x495, 7, 6 },
    { 0x4A0, 0x49E, 0x496, 6, 7 },
    { 0x027, 0x000, 0x000, 0, 8 }
};

#define SIO_TEMP_COUNT 7     /* EC 家族固定 7 路 */
#define SIO_FAN_COUNT  16    /* EC 家族固定 16 路 */

static int SioIdentify(unsigned char id, unsigned char rev)
{
    switch (id) {
    case 0x50: if ((rev & 0xF0) == 0x50) return M_610; break;
    case 0xB4: if ((rev & 0xF0) == 0x70) return M_6771; break;
    case 0xC3: if ((rev & 0xF0) == 0x30) return M_6776; break;
    case 0xC4: if (rev == 0x02) return M_6799; if (rev == 0x06) return M_6701; break;
    case 0xC5: if ((rev & 0xF0) == 0x60) return M_6779; break;
    case 0xC7: if (rev == 0x32) return M_6683; break;
    case 0xC8: if (rev == 0x03) return M_6791; break;
    case 0xC9: if (rev == 0x11) return M_6792; if (rev == 0x13) return M_6792A; break;
    case 0xD1: if (rev == 0x21) return M_6793; break;
    case 0xD2: return M_6686;                        /* 旧映射兜底（本模块历史） */
    case 0xD3: if (rev == 0x52) return M_6795; return M_6683;  /* 旧映射兜底 */
    case 0xD4: if (rev == 0x23) return M_6796; if (rev == 0x2A) return M_6796R;
               if (rev == 0x51) return M_6797; if (rev == 0x2B) return M_6798;
               if (rev == 0x40 || rev == 0x41) return M_6686; break;
    case 0xD5: if (rev == 0x92) return M_6687; break;
    }
    return M_UNKNOWN;
}

static int IsEcModel(int m) { return m == M_6683 || m == M_6686 || m == M_6687; }

/* 当前芯片的档案（probe 成功后填好，其它函数只读） */
static int              g_model   = M_UNKNOWN;
static const TempDef*   g_temps   = kTempDefault;
static int              g_tempN   = 7;
static int              g_fanKind = 0;      /* 0 = 13 位计数（RPM = 1.35e6/count），1 = 16 位 RPM 直读 */
static int              g_fanN    = 6;
static unsigned short   g_fanRegs[8];

static void SioProfile(int model)
{
    int i;
    g_model = model;
    g_fanKind = 0;
    if (model == M_6771 || model == M_6776) {
        g_temps = kTemp677x; g_tempN = 4;
        g_fanKind = 1; g_fanN = (model == M_6771) ? 4 : 5;
        for (i = 0; i < g_fanN; i++) g_fanRegs[i] = (unsigned short)(0x656 + (i << 1));
    } else if (model == M_610) {
        g_temps = kTempDefault; g_tempN = 7;
        g_fanKind = 1; g_fanN = 3;
        for (i = 0; i < g_fanN; i++) g_fanRegs[i] = (unsigned short)(0x030 + (i << 1));
    } else if (model == M_6796 || model == M_6796R || model == M_6797
               || model == M_6798 || model == M_6799 || model == M_6701) {
        g_temps = kTemp6796; g_tempN = 8;
        g_fanN = 7;
        for (i = 0; i < 7; i++) g_fanRegs[i] = (unsigned short)(0x4B0 + (i << 1));
        g_fanRegs[6] = 0x4CC;                     /* LHM：第 7 路在 0x4CC ✓ */
    } else {                                       /* 默认 banked 档 */
        g_temps = kTempDefault; g_tempN = 7;
        g_fanN = 6;
        for (i = 0; i < 6; i++) g_fanRegs[i] = (unsigned short)(0x4B0 + (i << 1));
    }
}

static HANDLE        g_rw    = INVALID_HANDLE_VALUE;
static int           g_state = 0;          /* 0=未尝试 1=可用 -1=不可用 */
static unsigned char g_chip  = 0;
static unsigned char g_rev   = 0;
static unsigned short g_base = 0;
/* ★ 2026-11-29：探测到的**原始** SIO id/rev —— 哪怕芯片不在白名单里也记下来。
 *   为什么要：原来不在白名单就直接 return，连 id 都没存 ⇒ 界面只能说"通道不可用"，
 *   用户/维护者无法判断"是驱动没起来"还是"这颗芯片没支持"（实测 PANSHI Z370-ITX 就是
 *   后者）。诊断接口 HWCORE_GetSioRawId 读这两个值 ✓ */
static unsigned char g_raw_id  = 0;
static unsigned char g_raw_rev = 0;
static unsigned short g_raw_port = 0;   /* 实际响应的配置索引口（0x4E / 0x2E；0 = 都没响应） */
/* ★ 2026-11-30：1 = 这颗芯片要 ITE 的四拍（0x87/0x01/0x55/0xAA）才进得去配置模式 */
static int            g_unlock = 0;

/* ★ 2026-11-30：**主板级传感器表**（LHM 生成，见 src/hw_sio_boards.c）
 *   芯片级只能给出"原始读数 + 通用名"；通道叫 CPUTIN 还是 +3VSB、电压要不要按分压比
 *   换算，是**主板级**的信息 ⇒ 认到芯片后再按 SMBIOS 的厂商/型号查一次表 ✓ */
static const HwLhmBoard *g_board = 0;      /* 0 = 这块板子不在表里（走芯片级默认） */
static char g_bdMfr[64]  = { 0 };          /* SMBIOS Type2 BaseBoardManufacturer */
static char g_bdProd[64] = { 0 };          /* SMBIOS Type2 BaseBoardProduct */
static int  g_bdTried    = 0;
/* ★ 2026-11-29：1 = 传统 bank 切换协议（NCT6791D），0 = EC 空间协议（NCT6683/86/87） */
static int g_banked = 0;
static CRITICAL_SECTION g_cs;
static int g_csReady = 0;

static void Lock(void)   { if (g_csReady) EnterCriticalSection(&g_cs); }
static void Unlock(void) { if (g_csReady) LeaveCriticalSection(&g_cs); }

/* ---------------- RwDrv 端口通道 ---------------- */

/* ★ 2026-11-29：**驱动装载的诊断状态**（用户现场：SIO 全 0xFF，到底是不是驱动没装上？）
 *   g_rw_stage：0=未尝试 1=设备已打开 2=CreateFile 失败 3=装服务失败 4=装好但设备仍开不了 5=IOCTL 失败
 *   g_rw_err  ：对应那一步的 Win32 错误码（5=拒绝访问 / 577=签名校验失败 / 1058=服务被禁用 …）
 *   ⇒ 界面把（stage, err）原样显示出来，不再靠猜 ✓ */
static int  g_rw_stage = 0;
static DWORD g_rw_err  = 0;

static int RwOpen(void)
{
    char path[64];
    int retry;

    if (g_rw != INVALID_HANDLE_VALUE) return 1;
    sprintf(path, "%c%c%c%c%s", 92, 92, 46, 92, "RwDrv");
    g_rw = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (g_rw != INVALID_HANDLE_VALUE) { g_rw_stage = 1; return 1; }
    g_rw_stage = 2;
    g_rw_err   = GetLastError();          /* 设备不存在（2）/ 拒绝访问（5）… */

    /* 设备不在 —— 仿图吧工具就地装驱动（需管理员；失败则返回 0，走无驱动降级） */
    if (HwEnsureService("RwDrv", "RwDrv.sys") == 0) {
        for (retry = 0; retry < 10; retry++) {
            Sleep(100);
            g_rw = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (g_rw != INVALID_HANDLE_VALUE) { g_rw_stage = 1; return 1; }
        }
        g_rw_stage = 4;
        g_rw_err   = GetLastError();
        return 0;
    }
    g_rw_stage = 3;                       /* HwEnsureService 失败：没权限 / 签名被拦 / 服务被禁 */
    g_rw_err   = GetLastError();
    return 0;
}

/* 写 wrPort <- val，然后读 rdPort -> *out；一次 IOCTL 完成 */
static int RwWrRd(unsigned short wrPort, unsigned char val, unsigned short rdPort, unsigned char *out)
{
    unsigned char buf[16];
    DWORD ret = 0;
    int ok;

    if (!RwOpen()) return 0;
    memset(buf, 0, sizeof(buf));
    *(unsigned short *)(buf + 0) = wrPort;
    *(unsigned short *)(buf + 4) = rdPort;
    buf[8] = val;
    ok = DeviceIoControl(g_rw, RW_PORT_RW_BYTE, buf, 16, buf, 16, &ret, NULL) ? 1 : 0;
    if (!ok) { g_rw_stage = 5; g_rw_err = GetLastError(); }
    if (ok && out) *out = buf[0xC];
    return ok;
}

/* ★ 2026-11-29：诊断导出（给界面显示"到底卡在哪一步"） */
int HwSioDrvDiag(unsigned int *stage, unsigned int *sysErr)
{
    if (stage)  *stage  = (unsigned int)g_rw_stage;
    if (sysErr) *sysErr = (unsigned int)g_rw_err;
    return 0;
}

/* ★ 2026-11-30：**只读 / 只写的端口原语**（功能码从 RwDrv.sys 反汇编确认）：
 *   0x222810 = in  byte   （port@buf+0 → 值@buf+4）
 *   0x222814 = out byte   （port@buf+0, val@buf+4）
 *   0x222820 = in  dword  （port@buf+0 → 值@buf+4）
 *   0x222824 = out dword  （port@buf+0, val@buf+4）
 *   0x222828 = out byte + in byte（原来全用这一个）
 *   为什么必须补：0x222828 在**读之前先写** buf[8]（调用处都传 0）⇒ 读任何寄存器都
 *   顺手把 0 写进去。只读寄存器（温度/芯片 id）看不出来，但 HWM 里 RW 的
 *   （风扇分频 0x0B、PWM 控制 0x15-0x1A）会被清零，是有真实副作用的 bug ✓ */
#define RW_PORT_IN_BYTE    0x222810
#define RW_PORT_OUT_BYTE   0x222814
#define RW_PORT_IN_DWORD   0x222820
#define RW_PORT_OUT_DWORD  0x222824

static int RwPortIn(unsigned short port, unsigned char *out)
{
    unsigned char buf[8];
    DWORD ret = 0;
    if (!RwOpen()) return 0;
    memset(buf, 0, sizeof(buf));
    *(unsigned short *)(buf + 0) = port;
    if (!DeviceIoControl(g_rw, RW_PORT_IN_BYTE, buf, 8, buf, 8, &ret, NULL)) {
        g_rw_stage = 5; g_rw_err = GetLastError();
        return 0;
    }
    if (out) *out = buf[4];
    return 1;
}

static int RwPortOut(unsigned short port, unsigned char val)
{
    unsigned char buf[8];
    DWORD ret = 0;
    if (!RwOpen()) return 0;
    memset(buf, 0, sizeof(buf));
    *(unsigned short *)(buf + 0) = port;
    buf[4] = val;
    if (!DeviceIoControl(g_rw, RW_PORT_OUT_BYTE, buf, 8, buf, 8, &ret, NULL)) {
        g_rw_stage = 5; g_rw_err = GetLastError();
        return 0;
    }
    return 1;
}

static int RwPortIn32(unsigned short port, unsigned int *out)
{
    unsigned char buf[8];
    DWORD ret = 0;
    if (!RwOpen()) return 0;
    memset(buf, 0, sizeof(buf));
    *(unsigned short *)(buf + 0) = port;
    if (!DeviceIoControl(g_rw, RW_PORT_IN_DWORD, buf, 8, buf, 8, &ret, NULL)) {
        g_rw_stage = 5; g_rw_err = GetLastError();
        return 0;
    }
    if (out) *out = *(unsigned int *)(buf + 4);
    return 1;
}

static int RwPortOut32(unsigned short port, unsigned int val)
{
    unsigned char buf[8];
    DWORD ret = 0;
    if (!RwOpen()) return 0;
    memset(buf, 0, sizeof(buf));
    *(unsigned short *)(buf + 0) = port;
    *(unsigned int *)(buf + 4) = val;
    if (!DeviceIoControl(g_rw, RW_PORT_OUT_DWORD, buf, 8, buf, 8, &ret, NULL)) {
        g_rw_stage = 5; g_rw_err = GetLastError();
        return 0;
    }
    return 1;
}

/* PCI 配置空间（0xCF8/0xCFC，只用 dword 读写 —— 保证"读"不会真的写寄存器） */
static int PciRead32(unsigned char bus, unsigned char dev, unsigned char fn,
                     unsigned char off, unsigned int *val)
{
    unsigned int addr = 0x80000000u | ((unsigned int)bus << 16)
                      | ((unsigned int)(dev & 0x1F) << 11) | ((unsigned int)(fn & 7) << 8)
                      | (off & 0xFC);
    if (!RwPortOut32(0xCF8, addr)) return 0;
    return RwPortIn32(0xCFC, val);
}

static int PciWrite32(unsigned char bus, unsigned char dev, unsigned char fn,
                      unsigned char off, unsigned int val)
{
    unsigned int addr = 0x80000000u | ((unsigned int)bus << 16)
                      | ((unsigned int)(dev & 0x1F) << 11) | ((unsigned int)(fn & 7) << 8)
                      | (off & 0xFC);
    if (!RwPortOut32(0xCF8, addr)) return 0;
    return RwPortOut32(0xCFC, val);
}

/* ---------------- SuperIO 配置口（只用于认芯片 + 取 base） ---------------- */

static unsigned char CfgRead(unsigned char reg)
{
    unsigned char v = 0;
    RwPortOut(g_idx, reg);            /* 只写索引 —— 不再顺带写 0 到数据口 */
    RwPortIn(g_dat, &v);
    return v;
}

static void CfgWrite(unsigned char reg, unsigned char val)
{
    RwPortOut(g_idx, reg);
    RwPortOut(g_dat, val);
}

/* ---------------- 进门序列（按厂商不同） ---------------- */

/* ★ 2026-11-30：**两家的进门序列不一样，必须分别试**：
 *     Nuvoton / Winbond / Fintek：往 index 口写两次 0x87；
 *     IT87xx                  ：写 0x87 / 0x01 / 0x55 / 0xAA 四拍（LHM IT87XX 的 Enter）。
 *   原来只写两次 0x87 就去读 0x20/0x21 —— 万一芯片是"先解开才给读"的（ITE 家族），
 *   读回 0xFF/0xFF 就被判成"这对端口没有器件"，下面那段 ITE 识别（IteIdentify）
 *   永远走不到。四拍对另外三家无副作用：第一拍 0x87 已进配置模式，后三拍只是把
 *   索引寄存器挪到 0xAA，紧接着 CfgRead 会重新写索引 ✓ */
static void SioEnterIte(void)
{
    /* ★ 2026-11-30（照 LHM LpcPort.IT87Enter 逐字）：四拍的**最后一拍看端口**——
     *   0x2E 是 0x55、0x4E 才是 0xAA。原来一律写 0xAA，0x2E 上的 ITE 可能进不去 ✓ */
    RwPortOut(g_idx, 0x87);
    RwPortOut(g_idx, 0x01);
    RwPortOut(g_idx, 0x55);
    RwPortOut(g_idx, (unsigned char)(g_idx == 0x4E ? 0xAA : 0x55));
}

static void SioEnterStd(void)
{
    int k;
    for (k = 0; k < 2; k++) RwPortOut(g_idx, 0x87);
}

static void SioExit(void)
{
    /* ★ 2026-11-30（照 LHM LpcPort.IT87Exit 逐字）：
     *   · ITE 的退出是"选寄存器 0x02，再往数据口写 0x02"两拍（原来只写了前一半）；
     *   · **0x4E 上的 ITE 不能退**（那是第二颗 SIO，退了会影响主板本身的监控）；
     *   · 0xAA 是 Nuvoton / Winbond / Fintek 的退出，对 ITE 只是普通索引写、无害 ✓ */
    if (g_unlock && g_idx != 0x4E) {
        RwPortOut(g_idx, 0x02);
        RwPortOut(g_dat, 0x02);
    }
    RwPortOut(g_idx, 0xAA);
}

/* ---------------- LPC 译码窗口（PCH 的 Generic I/O Range） ---------------- */

/* ★ 2026-11-30：**HUANANZHI B75 芯片读不到的真正原因** ——
 *   驱动可用（CMOS / KBC 端口都读得到），但 0x2E/0x4E 两对配置口一律 0xFF。
 *   读 D31:F0 配置空间发现：LPC 桥只开了一个通用译码窗口（0x84 = base 0x0A00，
 *   覆盖 0x0A00-0x0A3F 的 SIO 硬件监控块），**配置口 0x2E/0x4E 没有任何窗口覆盖**
 *   ⇒ 这两个地址的 I/O 周期根本不会转发到 LPC 总线，PCH 直接回 0xFF
 *   （BIOS 开机时用它，进系统前把窗口关了；便宜板子常见做法）。
 *   修法：探测不到时，在 GEN2/GEN3/GEN4 里挑一个**空闲**槽位配一个最小窗口，
 *   只覆盖这对配置口，不动 BIOS 已经在用的 GEN1。实测配好后同一个 0x4E 立刻
 *   读出 chipId 0x87（ITE 家族）✓
 *
 *   寄存器格式（PCH D31:F0）：bit0 = 使能，bits 15:1 = 基址（2 字节对齐），
 *   bits 27:16 = 长度字段。GEN1 实例 0x003C0A01 = base 0x0A00 + 长度 0x3C
 *   ⇒ 0x40 字节，正好对上 ACPI 声明的 0x0A00-0x0A3F，故长度 = 字段 + 4；
 *   只要覆盖 2 字节时填 0 即可。 */
static int SioRangeCovers(unsigned int v, unsigned short port)
{
    unsigned int b, sz;
    if (!(v & 1)) return 0;
    b  = v & 0xFFFEu;
    sz = (((v >> 16) & 0xFFFu) + 4u) & 0xFFFFu;
    return (unsigned int)port >= b && (unsigned int)port < b + sz;
}

static int SioEnsureDecode(unsigned short port)
{
    /* GEN3(0x8C) / GEN4(0x90) / GEN2(0x88)：GEN1(0x84) 是 BIOS 自己在用的，绝不碰 */
    static const unsigned char gens[3] = { 0x8C, 0x90, 0x88 };
    unsigned int v = 0, i;

    /* ★ 安全闸门：只对 Intel 的 LPC 桥（8086:…，class 0601）动这几个寄存器 ——
     *   别的平台（AMD 等）D31:F0:0x88 是**别的功能**，盲写会改坏硬件配置 ✓ */
    if (!PciRead32(0, 31, 0, 0x00, &v)) return -1;
    if ((v & 0xFFFFu) != 0x8086u) return -1;
    if (!PciRead32(0, 31, 0, 0x08, &v)) return -1;
    if (((v >> 8) & 0xFFFFFFu) != 0x060100u) return -1;

    for (i = 0; i < 3; i++) {
        if (!PciRead32(0, 31, 0, gens[i], &v)) return -1;
        if (SioRangeCovers(v, port)) return 0;              /* 已被别的窗口覆盖，不用动 */
        if (v & 1) continue;                                /* 这个槽位被占，换下一个 */
        if (!PciWrite32(0, 31, 0, gens[i], ((unsigned int)port & 0xFFFEu) | 1u)) return -1;
        v = 0;
        if (!PciRead32(0, 31, 0, gens[i], &v)) return -1;
        if ((v & 1) && ((v & 0xFFFEu) == ((unsigned int)port & 0xFFFEu))) return 0;
    }
    return -1;
}

/* ★ 2026-11-30（照 LHM LpcIO.DetectIT87 的顺序）：**先裸读，再进门** ——
 *   有的 ITE 芯片（IT8792 这类）如果已经处于配置态，再写一次进门序列会把
 *   自己的 chipId 报成 0x8883（LHM 注释里明确写着的坑）。所以：
 *   ① 先直接读 0x20/0x21，读到有效值就当它已经在配置态，不再写任何魔数；
 *   ② 否则按 ITE 四拍进门再读；
 *   ③ 还不行再按"两次 0x87"进门（Nuvoton / Winbond / Fintek）。
 *   返回 1 = 读到有效 id（config 模式保持打开），0 = 这对端口没有器件 ✓ */
static int SioTryPair(unsigned short idx, unsigned short dat, unsigned char *id, unsigned char *rev)
{
    unsigned char a, b;
    g_idx = idx;
    g_dat = dat;

    a = CfgRead(0x20); b = CfgRead(0x21);
    if (a != 0xFF && a != 0x00) { g_unlock = 0; *id = a; *rev = b; return 1; }

    SioEnterIte();
    a = CfgRead(0x20); b = CfgRead(0x21);
    if (a != 0xFF && a != 0x00) { g_unlock = 1; *id = a; *rev = b; return 1; }
    SioEnterStd();
    a = CfgRead(0x20); b = CfgRead(0x21);
    if (a != 0xFF && a != 0x00) { g_unlock = 0; *id = a; *rev = b; return 1; }
    SioExit();
    return 0;
}

/* ★ 2026-11-30（照 LHM LpcIO）：**基址读两次要比对 + 合法性校验** ——
 *   `addr >= 0x100 && (addr & 0xF007) == 0`（低 3 位为 0、bit4-11 全 0）。
 *   只读一次就信，会把总线浮空的 0x00FF / 0xFFFF 之类当成有效基址，
 *   后面一路读出垃圾温度和转速 ✓ 返回 0 = 无效。 */
static unsigned short SioReadBasePair(void)
{
    unsigned char h1, l1, h2, l2;
    unsigned short a, b;
    h1 = CfgRead(0x60); l1 = CfgRead(0x61);
    h2 = CfgRead(0x60); l2 = CfgRead(0x61);
    a = (unsigned short)(((unsigned short)h1 << 8) | l1);
    b = (unsigned short)(((unsigned short)h2 << 8) | l2);
    if (a != b) return 0;
    if (a < 0x100 || (a & 0xF007) != 0) return 0;
    return a;
}

/* ★ 2026-11-29：**两对配置端口都试**（PANSHI Z370-ITX：0x4E 读出 0xFF/0xFF）。
 *   LPC SuperIO 的配置口只有两套：0x4E/0x4F 与 0x2E/0x2F。
 *   顺序：先 0x4E，不行再 0x2E；读到 0xFF/0x00 视为该对无器件。
 *   ★ 2026-11-30：两对都读不到时，逐对开 LPC 译码窗口（见 SioEnsureDecode）再试
 *   —— 只在"确实读不到"时才碰 PCI 配置空间，别的机器行为完全不变 ✓ */
static int SioProbe(void)
{
    unsigned char id = 0, rev = 0, en, hi, lo;
    unsigned short base = 0;
    int i, p, found = 0;
    static const unsigned short pairs[2][2] = { { 0x4E, 0x4F }, { 0x2E, 0x2F } };

    if (!RwOpen()) return -1;

    /* 第一轮：什么都不改，直接试两对配置口（绝大多数机器在这里就成功了） */
    for (p = 0; p < 2 && !found; p++) {
        if (SioTryPair(pairs[p][0], pairs[p][1], &id, &rev)) found = 1;
    }
    /* 第二轮：都读不到 ⇒ 逐对开 LPC 译码窗口再试（开一个试一个，成功就停，
     *   不会给用不上的那套端口留多余窗口） */
    for (p = 0; p < 2 && !found; p++) {
        if (SioEnsureDecode(pairs[p][0]) != 0) continue;
        if (SioTryPair(pairs[p][0], pairs[p][1], &id, &rev)) found = 1;
    }
    if (!found) {
        /* 两对端口都没响应：不是"芯片不支持"，是端口层面根本没器件/译码没开。
         * ★ 2026-11-30：**不能再报 ok=true + chipId 0xFF**（文档契约是
         *   "ok=false ⇒ 两对配置端口都没响应"；原来塞 0xFF 让界面说"尚未支持"，
         *   把"读不到"错报成"芯片没支持"，误导排查）。这里留 0 并单独标出 stage 6。 */
        g_raw_id = 0; g_raw_rev = 0; g_raw_port = 0;
        if (g_rw_stage == 1) { g_rw_stage = 6; g_rw_err = 0; }  /* 驱动可用但端口无响应 */
        return -1;
    }

    /* ★ 白名单判断**之前**先记下原始 id/rev/端口（诊断用，见 g_raw_id 注释） */
    g_raw_id   = id;
    g_raw_rev  = rev;
    g_raw_port = g_idx;
    /* ★ 2026-11-30：芯片标识在这里就填好 —— 原来只有 Nuvoton 分支末尾会填 g_chip/g_rev，
     *   ITE / Winbond / Fintek 认到芯片后 sioInfo() 仍报 chipId=0（界面显示不出来）✓ */
    g_chip = id;
    g_rev  = rev;

    g_model = SioIdentify(id, rev);
    if (g_model == M_UNKNOWN) {
        /* ★ 2026-11-29：不是 Nuvoton ⇒ 试 ITE（id 是 16 位字：0x20 高 + 0x21 低，
         *   HWM 逻辑设备 LDN 0x04）。进门序列按 LHM 的 IT87Enter：0x87/0x01/0x55/0xAA ✓ */
        unsigned short idw;
        if (g_unlock) SioEnterIte(); else SioEnterStd();
        id  = CfgRead(0x20);
        rev = CfgRead(0x21);
        idw = (unsigned short)(((unsigned int)id << 8) | rev);
        g_iteModel = IteIdentify(idw);
        if (g_iteModel != MI_UNKNOWN) {
            IteProfile(g_iteModel);
            g_vendor = 1;
            g_iteVer = (unsigned char)(CfgRead(0x22) & 0x0F);
            /* 老型号没有 16 位风扇计数（LHM：IT8705F < v3、IT8712F < v8）⇒ 走 8 位 + 分频 */
            g_ite16bit = (g_iteModel != MI_8705 || g_iteVer >= 3)
                      && (g_iteModel != MI_8712 || g_iteVer >= 8);
            g_raw_id = id; g_raw_rev = rev; g_raw_port = g_idx;
            CfgWrite(SIO_LDN, 0x04);                        /* IT87_ENVIRONMENT_CONTROLLER_LDN */
            base = SioReadBasePair();
            SioExit();
            if (base) {
                g_base = base;
                g_banked = 0;
                return 0;
            }
        }
        SioExit();                                          /* 退出 */
        /* ★ 2026-11-29：再试 Winbond —— 它的厂商 id 很独特（0x5CA3），先认了再谈寄存器 */
        SioEnterStd();
        CfgWrite(SIO_LDN, SIO_LDN_HWM);
        hi = CfgRead(0x60);
        lo = CfgRead(0x61);
        if (hi != 0xFF && (hi || lo)) {
            unsigned char vh = 0, vl = 0;
            g_base = (unsigned short)((hi << 8) | lo);
            if (WbRead(0x80, 0x4F, &vh) && WbRead(0x00, 0x4F, &vl)
                && ((((unsigned int)vh << 8) | vl) == WB_VENDOR_ID)) {
                g_vendor = 2;
                g_model = WbIdentify(id, rev);
                g_raw_id = id; g_raw_rev = rev; g_raw_port = g_idx;
                SioExit();
                WbSetupPeci(g_model);
                return 0;
            }
        }
        SioExit();
        /* ★ 2026-11-29：最后试 Fintek（(id,rev) 组合辨识） */
        SioEnterStd();
        id  = CfgRead(0x20);
        rev = CfgRead(0x21);
        g_fintekModel = FintekIdentify(id, rev);
        if (g_fintekModel != MI_UNKNOWN) {
            FnProfile(g_fintekModel);
            CfgWrite(SIO_LDN, SIO_LDN_HWM);
            base = SioReadBasePair();
            SioExit();
            if (base) {
                g_base   = base;
                g_vendor = 3;
                g_model  = g_fintekModel;
                g_raw_id = id; g_raw_rev = rev; g_raw_port = g_idx;
                return 0;
            }
        }
        SioExit();
        return -1;
    }

    /* 取 HWM 逻辑设备基址；本机实测所有 LDN 的 0x60/0x61 都是 0x0A20 */
    CfgWrite(SIO_LDN, SIO_LDN_HWM);
    en = CfgRead(0x30);
    base = SioReadBasePair();

    if (!base) {                              /* 回退：扫 enabled LDN 的基址 */
        for (i = 0; i < 0x10; i++) {
            CfgWrite(SIO_LDN, (unsigned char)i);
            en = CfgRead(0x30);
            if (en != 0x01) continue;
            base = SioReadBasePair();
            if (base) break;
        }
    }

    /* ★ 2026-11-30：NCT679x 的 HWM I/O 空间锁（LDN 0x0B 还在选中状态） */
    if (base) SioNuvotonUnlock(g_model);

    SioExit();                                                    /* 退出配置模式 */

    if (!base) return -1;

    g_chip = id;
    g_rev  = rev;
    g_base = base;
    g_banked = IsEcModel(g_model) ? 0 : 1;
    SioProfile(g_model);
    return 0;
}

/* ★ 2026-11-30（照 LHM LpcPort.NuvotonDisableIOSpaceLock / Linux nct6775）：
 *   NCT679x 这颗 HWM 的 I/O 空间有个"锁"，被 BIOS 锁上后寄存器读出来是 0xFF/垃圾
 *   （现象跟"配置口没译码"很像，但芯片 id 是读得到的）。解锁 = 清 LDN 0x0B 的
 *   寄存器 0x28 的 bit4。**只在 base 校验通过后做**，且只对这 11 个型号 ✓ */
static void SioNuvotonUnlock(int model)
{
    unsigned char opt;
    switch (model) {
    case M_6791: case M_6792: case M_6792A: case M_6793: case M_6795:
    case M_6796: case M_6796R: case M_6797: case M_6798: case M_6799: case M_6701:
        break;
    default:
        return;
    }
    opt = CfgRead(0x28);
    if (opt & 0x10) CfgWrite(0x28, (unsigned char)(opt & ~0x10));
}

/* ---------------- EC 空间读（NCT6683D/6686D/6687D） ---------------- */

/* ★ 2026-11-29：**传统 bank 切换**（NCT6791D 等）—— 与 EC 空间那套完全不同：
 *   写 base+5 <- 0x4E（bank 选择寄存器号），再写 base+6 <- bank 号；
 *   然后 写 base+5 <- 寄存器号，读 base+6 得值。
 *   依据：LibreHardwareMonitor Nct677X.cs 的 ReadByte（非 6687 分支）。
 *   现场：PANSHI Z370-ITX 的 SIO 是 NCT6791D（chipId 0xD1），芯片认到了但协议不同，
 *   原来只实现 EC 那套 ⇒ 主板温度/风扇全部读不到。 */

static int BankedRead(unsigned short addr, unsigned char *out)
{
    unsigned char bank = (unsigned char)(addr >> 8);
    unsigned char reg  = (unsigned char)(addr & 0xFF);

    if (!RwPortOut((unsigned short)(g_base + 0x05), 0x4E)) return 0;
    if (!RwPortOut((unsigned short)(g_base + 0x06), bank)) return 0;
    if (!RwPortOut((unsigned short)(g_base + 0x05), reg)) return 0;
    return RwPortIn((unsigned short)(g_base + 0x06), out);
}

/* ★ 2026-11-29：EC 空间**写**（LHM 用它在 668x 上"使能 SIO 电压"：0x1BB..0x1BF ← 0x61..0x65）
 *   时序与 EcRead 相同：等 base+4 == 0xFF → 写 page → 写 index（数据写到 base+6）→ 释放 0xFF */
static int EcWrite(unsigned char page, unsigned char index, unsigned char val)
{
    unsigned char access = 0, dummy = 0;
    int i;

    for (i = 0; i < 200; i++) {
        if (!RwWrRd((unsigned short)(g_base + 0x04), 0xFF,
                    (unsigned short)(g_base + 0x04), &access)) return 0;
        if (access == 0xFF) break;
        Sleep(0);
    }
    if (access != 0xFF) RwWrRd((unsigned short)(g_base + 0x04), 0xFF,
                               (unsigned short)(g_base + 0x04), &access);

    if (!RwWrRd((unsigned short)(g_base + 0x04), page,
                (unsigned short)(g_base + 0x04), &access)) return 0;
    if (!RwWrRd((unsigned short)(g_base + 0x05), index,
                (unsigned short)(g_base + 0x06), &dummy)) return 0;
    if (!RwWrRd((unsigned short)(g_base + 0x06), val,
                (unsigned short)(g_base + 0x06), &dummy)) return 0;
    RwWrRd((unsigned short)(g_base + 0x04), 0xFF, (unsigned short)(g_base + 0x04), &access);
    return 1;
}

static int EcRead(unsigned char page, unsigned char index, unsigned char *out)
{
    unsigned char access = 0;
    int i;

    for (i = 0; i < 200; i++) {
        if (!RwWrRd((unsigned short)(g_base + 0x04), 0xFF,
                    (unsigned short)(g_base + 0x04), &access)) return 0;
        if (access == 0xFF) break;
        Sleep(0);
    }
    if (access != 0xFF) RwWrRd((unsigned short)(g_base + 0x04), 0xFF,
                               (unsigned short)(g_base + 0x04), &access);

    if (!RwWrRd((unsigned short)(g_base + 0x04), page,
                (unsigned short)(g_base + 0x04), &access)) return 0;
    if (!RwPortOut((unsigned short)(g_base + 0x05), index)) return 0;
    if (!RwPortIn((unsigned short)(g_base + 0x06), out)) return 0;
    RwWrRd((unsigned short)(g_base + 0x04), 0xFF, (unsigned short)(g_base + 0x04), &access);
    return 1;
}

static int EcReadOk(unsigned char page, unsigned char index, unsigned char *out, int *ok)
{
    unsigned char v = 0;
    int r = EcRead(page, index, &v);
    *ok = r;
    if (out) *out = v;
    return r;
}

/* 电压通道（表与增益按厂商在 SioSetupVolt 里装） */
static int            g_voltN    = 0;
static float          g_voltGain = 0.008f;
static unsigned short g_voltRegs[16];

/* ★ 2026-11-29：按厂商装好电压表（表与增益都来自 LHM，见上方注释） */
static void SioSetupVolt(void)
{
    int i;
    if (g_vendor == 0) {
        if (g_banked) {
            g_voltN = 16;
            g_voltGain = 0.008f;
            for (i = 0; i < 16; i++) g_voltRegs[i] = (unsigned short)(0x480 + i);
        } else {
            /* ★ EC 家族（6683/6686/6687）：14 路，寄存器 0x120/0x122/…/0x13C（page 1），
             *   每路 12 位：v = 0.001 * (16*hi + lo>>4)，通道 0 ×12、1 ×5、4 ×2（LHM 口径）；
             *   还要先"使能 SIO 电压"（写 0x1BB..0x1BF = 0x61..0x65，LHM 的 init 段）✓ */
            static const unsigned short kEcVolt[14] = {
                0x120, 0x122, 0x124, 0x126, 0x128, 0x12A, 0x12C,
                0x12E, 0x130, 0x13A, 0x13E, 0x136, 0x138, 0x13C
            };
            unsigned char d = 0;
            g_voltN = 14;
            for (i = 0; i < 14; i++) g_voltRegs[i] = kEcVolt[i];
            if (RwWrRd((unsigned short)(g_base + 0x04), 0x01, (unsigned short)(g_base + 0x04), &d)) {
                unsigned char cur = 0;
                if (EcRead(0x01, 0x80, &cur) && (cur & 0x80) == 0) {
                    EcWrite(0x01, 0x80, (unsigned char)(cur | 0x80));
                }
                EcWrite(0x01, 0xBB, 0x61);
                EcWrite(0x01, 0xBC, 0x62);
                EcWrite(0x01, 0xBD, 0x63);
                EcWrite(0x01, 0xBE, 0x64);
                EcWrite(0x01, 0xBF, 0x65);
                RwWrRd((unsigned short)(g_base + 0x04), 0xFF, (unsigned short)(g_base + 0x04), &d);
            }
        }
    } else if (g_vendor == 1) {
        static const unsigned char ite[13] = { 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
                                               0x27, 0x28, 0x2F, 0x2C, 0x2D, 0x2E };
        g_voltN = (g_iteVoltN > 0 && g_iteVoltN <= 13) ? g_iteVoltN : 13;
        for (i = 0; i < 13; i++) g_voltRegs[i] = ite[i];
        switch (g_iteModel) {
        case MI_8613: case MI_8620: case MI_8628: case MI_8631: case MI_8721:
        case MI_8728: case MI_8771: case MI_8772: case MI_8686: case MI_8688:
        case MI_8689: case MI_8696: g_voltGain = 0.012f; break;
        case MI_8625: case MI_8792: g_voltGain = 0.011f; break;
        case MI_8655: case MI_8665: g_voltGain = 0.0109f; break;
        default: g_voltGain = 0.016f; break;
        }
    } else if (g_vendor == 2) {
        g_voltN = 9;
        g_voltGain = 0.008f;
        for (i = 0; i < 9; i++) g_voltRegs[i] = (unsigned short)(0x20 + i);
    } else if (g_vendor == 3) {
        g_voltN = (g_fnVoltN > 0 && g_fnVoltN <= 9) ? g_fnVoltN : 9;
        g_voltGain = 0.008f;
        for (i = 0; i < 9; i++) g_voltRegs[i] = (unsigned short)(0x20 + i);
    }
}

/* ---- ★ 2026-11-30：主板级表（LHM 生成）查询 ---- */

/* 我们自己的型号编号 → LHM 的 Chip 枚举名（只覆盖本模块支持的型号） */
static const char *SioLhmChipName(void)
{
    if (g_vendor == 1) {
        switch (g_iteModel) {
        case MI_8613: return "IT8613E";
        case MI_8620: return "IT8620E";
        case MI_8625: return "IT8625E";
        case MI_8628: return "IT8628E";
        case MI_8631: return "IT8631E";
        case MI_8638: return "IT8638E";
        case MI_8655: return "IT8655E";
        case MI_8665: return "IT8665E";
        case MI_8686: return "IT8686E";
        case MI_8688: return "IT8688E";
        case MI_8689: return "IT8689E";
        case MI_8695: return "IT87952E";
        case MI_8696: return "IT8696E";
        case MI_8705: return "IT8705F";
        case MI_8712: return "IT8712F";
        case MI_8716: return "IT8716F";
        case MI_8718: return "IT8718F";
        case MI_8720: return "IT8720F";
        case MI_8721: return "IT8721F";
        case MI_8726: return "IT8726F";
        case MI_8728: return "IT8728F";
        case MI_8733: return "IT8792E";
        case MI_8771: return "IT8771E";
        case MI_8772: return "IT8772E";
        case MI_8790: return "IT8790E";
        case MI_8792: return "IT8792E";
        default: return 0;
        }
    }
    if (g_vendor == 3) {
        switch (g_fintekModel) {
        case MI_F71858:  return "F71858";
        case MI_F71882:  return "F71882";
        case MI_F71862:  return "F71862";
        case MI_F71889F: return "F71889F";
        case MI_F71869:  return "F71869";
        case MI_F71808E: return "F71808E";
        case MI_F71889ED: return "F71889ED";
        case MI_F71889AD: return "F71889AD";
        case MI_F71869A: return "F71869A";
        case MI_F71878AD: return "F71878AD";
        case MI_F71811:  return "F71811";
        default: return 0;
        }
    }
    if (g_vendor == 2) {
        switch (g_model) {
        case MI_W83627DHG:  return "W83627DHG";
        case MI_W83667HG:   return "W83667HG";
        case MI_W83627DHGP: return "W83627DHGP";
        case MI_W83667HGB:  return "W83667HGB";
        case MI_W83627EHF:  return "W83627EHF";
        case MI_W83627THF:  return "W83627THF";
        case MI_W83627HF:   return "W83627HF";
        case MI_W83687THF:  return "W83687THF";
        default: return 0;
        }
    }
    switch (g_model) {                          /* Nuvoton */
    case M_610:   return "NCT610XD";
    case M_6771:  return "NCT6771F";
    case M_6776:  return "NCT6776F";
    case M_6779:  return "NCT6779D";
    case M_6791:  return "NCT6791D";
    case M_6792:  return "NCT6792D";
    case M_6792A: return "NCT6792DA";
    case M_6793:  return "NCT6793D";
    case M_6795:  return "NCT6795D";
    case M_6796:  return "NCT6796D";
    case M_6796R: return "NCT6796DR";
    case M_6797:  return "NCT6797D";
    case M_6798:  return "NCT6798D";
    case M_6799:  return "NCT6799D";
    case M_6701:  return "NCT6701D";
    case M_6683:  return "NCT6683D";
    case M_6686:  return "NCT6686D";
    case M_6687:  return "NCT6687D";
    default: return 0;
    }
}

/* SMBIOS Type2 的主板厂商/型号（ASCII，LHM 就是拿这两个串查表） */
static void SioLoadBoardId(void)
{
    HW_FW fw;
    if (g_bdTried) return;
    g_bdTried = 1;
    ZeroMemory(&fw, sizeof(fw));
    HwFwCollect(&fw);
    WideCharToMultiByte(CP_ACP, 0, fw.bbMan, -1, g_bdMfr, (int)sizeof(g_bdMfr), 0, 0);
    WideCharToMultiByte(CP_ACP, 0, fw.bbProd, -1, g_bdProd, (int)sizeof(g_bdProd), 0, 0);
    if (!g_bdProd[0] || !g_bdMfr[0]) {          /* Type2 没填 ⇒ 退到 Type1（整机） */
        WideCharToMultiByte(CP_ACP, 0, fw.sysMan, -1, g_bdMfr, (int)sizeof(g_bdMfr), 0, 0);
        WideCharToMultiByte(CP_ACP, 0, fw.sysProd, -1, g_bdProd, (int)sizeof(g_bdProd), 0, 0);
    }
}

static void SioResolveBoard(void)
{
    const char *chip = SioLhmChipName();
    if (!chip || !*chip) return;
    SioLoadBoardId();
    g_board = HwLhmFindBoard(chip, g_bdMfr, g_bdProd);
}

static const HwLhmVolt *SioBoardVolt(int index)
{
    int i;
    if (!g_board || !g_board->v) return 0;
    for (i = 0; i < g_board->vn; i++)
        if (g_board->v[i].idx == index) return &g_board->v[i];
    return 0;
}

static const HwLhmChan *SioBoardChan(const HwLhmChan *arr, int n, int index)
{
    int i;
    if (!arr) return 0;
    for (i = 0; i < n; i++)
        if (arr[i].idx == index) return &arr[i];
    return 0;
}

static int SioInitOnce(void)
{
    if (g_state) return g_state == 1 ? 0 : -1;
    if (!g_csReady) {
        InitializeCriticalSection(&g_cs);
        g_csReady = 1;
    }
    Lock();
    if (g_state == 0) {
        g_state = (SioProbe() == 0) ? 1 : -1;
        if (g_state == 1) {
            SioResolveBoard();
            /* ★ 2026-11-30：硬件监控块本身也可能没被 LPC 译码覆盖（配置口是靠
             *   SioEnsureDecode 现开的窗口）。只覆盖 base+4..base+7 这几个寄存器口，
             *   不动 BIOS 的范围；已经覆盖时 SioEnsureDecode 直接返回 ✓ */
            SioEnsureDecode((unsigned short)(g_base + 0x04));
            SioSetupVolt();
        }
    }
    Unlock();
    return g_state == 1 ? 0 : -1;
}

/* ---------------- 对外能力 ---------------- */

/* ★ 2026-11-29：**型号编号**（M_* 枚举）—— 界面按它显示型号名，
 *   不再靠 id 猜（0xC4/0xD4/0xD5 都是"同一 id 多个型号，看 rev"）✓ */
int HwSioModelId(void)
{
    (void)SioInitOnce();
    if (g_vendor == 1) return g_iteModel;
    if (g_vendor == 3) return g_fintekModel;
    return g_model;
}

/* ★ 2026-11-29：**电压通道**（照 LHM 三家的电压表；Nuvoton 只做 banked 家族，EC 家族寄存器不同没做）
 *   Winbond 0x20..0x28 × 0.008；Fintek 0x20..0x28 × 0.008；
 *   ITE 13 路（0x20..0x28/0x2F/0x2C/0x2D/0x2E），增益按型号 0.012 / 0.011 / 0.0109 / 0.016；
 *   Nuvoton banked 16 路 bank4 的 0x480..0x48F × 0.008 */
int HwSioVoltCount(void)
{
    (void)SioInitOnce();
    return g_voltN;
}

/* ★ 2026-11-29：电压通道名编号（EC 家族 1..14 对应 LHM 注释里的
 *   +12V / +5V / VCore / SIO / DRAM / CPU IO / CPU SA / SIO / +3.3V / VTT / VREF / VSB / AVSB / VBAT；
 *   其它厂商 LHM 没有权威名表 ⇒ 返回 0（界面只显示 Vn）✓ */
/* ★ 2026-11-30：**通道名的字符串出口**（板级表用英文名，与 LHM 一致；不塞 UTF-8 进 DLL）
 *   返回 0 = 查到了名字（写进 buf）；-1 = 没有（调用方显示 Vn / 序号）✓ */
static int CopyName(const char *name, char *buf, int cch)
{
    int n = 0;
    if (!name || !*name || !buf || cch <= 1) return -1;
    while (name[n] && n < cch - 1) { buf[n] = name[n]; n++; }
    buf[n] = 0;
    return 0;
}

int HwSioVoltName(int index, char *buf, int cch)
{
    const HwLhmVolt *bv;
    if (SioInitOnce() != 0) return -1;
    bv = SioBoardVolt(index);
    if (!bv || bv->hidden) return -1;
    return CopyName(bv->name, buf, cch);
}

int HwSioTempName(int index, char *buf, int cch)
{
    const HwLhmChan *bc;
    if (SioInitOnce() != 0) return -1;
    if (!g_board) return -1;
    bc = SioBoardChan(g_board->t, g_board->tn, index);
    return bc ? CopyName(bc->name, buf, cch) : -1;
}

int HwSioFanName(int index, char *buf, int cch)
{
    const HwLhmChan *bc;
    if (SioInitOnce() != 0) return -1;
    if (!g_board) return -1;
    bc = SioBoardChan(g_board->f, g_board->fn, index);
    return bc ? CopyName(bc->name, buf, cch) : -1;
}

/* 诊断：这块板子有没有命中 LHM 的板级表（"ITE IT8772E @ Gigabyte/Z68XP-UD3R"）。
 * 返回 0 = 命中（写 buf）；-1 = 没命中（buf 里给 "芯片@SMBIOS厂商/SMBIOS型号" 便于报问题） */
int HwSioBoardMatch(char *buf, int cch)
{
    char tmp[192];
    const char *chip;
    int hit;
    if (SioInitOnce() != 0) return -1;
    chip = SioLhmChipName();
    hit = g_board ? 0 : -1;
    if (g_board && g_board->mfr && g_board->model)
        _snprintf(tmp, sizeof(tmp), "%s @ %s/%s", chip ? chip : "?", g_board->mfr, g_board->model);
    else
        _snprintf(tmp, sizeof(tmp), "%s @ %s/%s（未命中 LHM 板级表）",
                  chip ? chip : "?", g_bdMfr[0] ? g_bdMfr : "?", g_bdProd[0] ? g_bdProd : "?");
    tmp[sizeof(tmp) - 1] = 0;
    CopyName(tmp, buf, cch);
    return hit;
}

int HwSioVoltNameId(int index)
{
    (void)SioInitOnce();
    if (g_vendor == 1) {
        /* ★ 2026-11-30（照 LHM SuperIOHardware.cs 的 ITE 默认配置）：
         *   15 = "+3V Standby"、16 = "CMOS Battery"。
         *   ITE 的**逐通道名字是主板级的**（同一颗芯片在技嘉/华硕/微星板子上叫法完全不同），
         *   芯片级只有这两个能通用：新家族（GetIteConfigurationsB/C 默认）index7 = +3VSB、
         *   index8 = CMOS 电池；老家族（A：8705/8712/8716/8718/8720/8726）只有 index8 确定。
         *   其余通道 LHM 默认就标成隐藏的 "Voltage #n"，这里返回 0 ⇒ 界面显示 Vn ✓ */
        if (index < 0 || index >= g_voltN) return 0;
        if (index == 8) return 16;
        if (index == 7 && g_iteModel != MI_8705 && g_iteModel != MI_8712
            && g_iteModel != MI_8716 && g_iteModel != MI_8718
            && g_iteModel != MI_8720 && g_iteModel != MI_8726) return 15;
        return 0;
    }
    if (g_vendor != 0 || g_banked) return 0;
    if (index < 0 || index >= g_voltN) return 0;
    return index + 1;
}

int HwSioVolt(int index, double *volts)
{
    unsigned char raw = 0;
    if (!volts) return -2;
    if (index < 0 || index >= g_voltN) return -2;
    if (SioInitOnce() != 0) return -1;
    Lock();
    if (g_vendor == 0 && !g_banked) {
        /* EC 家族：14 路 12 位电压（高字节 + 次高字节>>4），通道 0/1/4 有倍率 */
        unsigned char hi = 0, lo = 0;
        int ok = 0;
        unsigned short a = g_voltRegs[index];
        unsigned char page = (unsigned char)(a >> 8);
        unsigned char idx  = (unsigned char)(a & 0xFF);
        double v;
        if (!EcReadOk(page, idx, &hi, &ok) || !ok) { Unlock(); return -1; }
        if (!EcReadOk(page, (unsigned char)(idx + 1), &lo, &ok) || !ok) { Unlock(); return -1; }
        Unlock();
        v = 0.001 * ((16.0 * (double)hi) + (double)(lo >> 4));
        if (index == 0) v *= 12.0;
        else if (index == 1) v *= 5.0;
        else if (index == 4) v *= 2.0;
        *volts = v;
        return 0;
    }
    if (g_vendor == 0 && g_banked) {
        if (!BankedRead(g_voltRegs[index], &raw)) { Unlock(); return -1; }
    } else if (g_vendor == 1) {
        if (!IteRead((unsigned char)(g_voltRegs[index] & 0xFF), &raw)) { Unlock(); return -1; }
    } else if (g_vendor == 2) {
        if (!WbRead(0, (unsigned char)(g_voltRegs[index] & 0xFF), &raw)) { Unlock(); return -1; }
    } else if (g_vendor == 3) {
        if (!FnRead((unsigned char)(g_voltRegs[index] & 0xFF), &raw)) { Unlock(); return -1; }
    } else {
        Unlock();
        return -1;
    }
    Unlock();
    *volts = (double)raw * (double)g_voltGain;
    {   /* ★ 2026-11-30（照 LHM Voltage + SuperIOHardware）：板级表里有这条通道时，
         *   按分压比换算 —— V = value + (value - Vf) * Ri / Rf。
         *   没有分压的通道表里是 (0,1,0) ⇒ 原值不变。**这是 +12V 这类通道能读出
         *   真值 12V 而不是 2V 的原因**（原来只乘芯片增益，读数看着"全是 1-2V"）✓ */
        const HwLhmVolt *bv = SioBoardVolt(index);
        if (bv && bv->rf != 0.0f) {
            double v = *volts;
            v = v + (v - (double)bv->vf) * ((double)bv->ri / (double)bv->rf);
            if (v > -100.0 && v < 100.0) *volts = v;
        }
    }
    return 0;
}

int HwSioBoardTempCount(void)
{
    if (SioInitOnce() != 0) return -1;
    if (g_vendor == 1) return g_iteTempN;
    if (g_vendor == 2) return WB_TEMP_COUNT;
    if (g_vendor == 3) return g_fnTempN;
    return g_banked ? g_tempN : SIO_TEMP_COUNT;
}

/* ★ 2026-11-29：**通道名** —— 只返回编号，文案放 Leno 侧（DLL 不塞 UTF-8）
 *   banked：按各型号自己的温度表给（见 kTemp* 的 nameId）
 *   EC 家族（668x）没有权威名表 ⇒ 返回 0（调用方显示序号） */
int HwSioTempNameId(int index)
{
    if (SioInitOnce() != 0) return 0;
    if (g_vendor == 1) return 0;                 /* ITE：模块里没有权威名表 ⇒ 只显示序号 */
    if (g_vendor == 2) return 0;                 /* Winbond：同上 */
    if (g_vendor == 3) return 0;                 /* Fintek：同上 */
    if (!g_banked) return 0;
    if (index < 0 || index >= g_tempN) return 0;
    return g_temps[index].nameId;
}

int HwSioBoardTemp(int index, double *celsius)
{
    unsigned char whole = 0, halfb = 0;
    int ok = 0;
    unsigned int reg;

    if (!celsius) return -2;
    if (index < 0 || index >= (g_vendor == 1 ? g_iteTempN
                                  : (g_vendor == 2 ? WB_TEMP_COUNT
                                     : (g_vendor == 3 ? g_fnTempN
                                        : (g_banked ? g_tempN : SIO_TEMP_COUNT))))) return -2;
    if (SioInitOnce() != 0) return -1;

    /* ★ 2026-11-29：Fintek —— 0x70 + 2*(i+1)，sbyte，0 < v < 127 */
    if (g_vendor == 3) {
        unsigned char t = 0;
        Lock();
        if (!FnRead((unsigned char)(0x70 + 2 * (index + 1)), &t)) { Unlock(); return -1; }
        Unlock();
        {
            int v = (int)(signed char)t;
            if (v <= 0 || v >= 127) return -1;
            *celsius = (double)v;
        }
        return 0;
    }

    /* ★ 2026-11-29：Winbond —— (bank,reg) = (1,0x50) (2,0x50) (0,0x27)
     *   被标成 PECI 源的那两路（见 WbSetupPeci）读数不是温度 ⇒ 直接判无效 ✓ */
    if (g_vendor == 2) {
        static const unsigned char kBank[WB_TEMP_COUNT] = { 1, 2, 0 };
        static const unsigned char kReg[WB_TEMP_COUNT]  = { 0x50, 0x50, 0x27 };
        unsigned char t = 0, h = 0;
        int val;
        if (index < WB_TEMP_COUNT && g_wbPeci[index]) return -1;
        Lock();
        if (!WbRead(kBank[index], kReg[index], &t)) { Unlock(); return -1; }
        if (kBank[index] > 0 && !WbRead(kBank[index], (unsigned char)(kReg[index] + 1), &h)) { Unlock(); return -1; }
        Unlock();
        val = ((int)(signed char)t) << 1;
        if (kBank[index] > 0) val |= (h >> 7) & 1;
        *celsius = 0.5 * (double)val;
        if (*celsius > 125.0 || *celsius < -55.0) return -1;
        return 0;
    }

    /* ★ 2026-11-29：ITE —— 温度 0x29..0x2E，sbyte，LHM 判据 0 < v < 127 才算有效 */
    if (g_vendor == 1) {
        unsigned char t = 0;
        Lock();
        if (!IteRead((unsigned char)(0x29 + index), &t)) { Unlock(); return -1; }
        Unlock();
        {
            int v = (int)(signed char)t;
            if (v <= 0 || v >= 127) return -1;
            *celsius = (double)v;
        }
        return 0;
    }

    /* ★ 2026-11-29：banked 家族按 g_temps 表读（型号决定表）；主值不可信（<=0 或 >125）
     *   就按 LHM 口径用备用寄存器兜底（sbyte，要求 0 < v <= 125）✓ */
    if (g_banked) {
        const TempDef* d = &g_temps[index];
        int val;
        unsigned char h = 0, av = 0;
        Lock();
        if (!BankedRead(d->reg, &whole)) { Unlock(); return -1; }
        if (d->half != 0 && !BankedRead(d->half, &h)) { Unlock(); return -1; }
        Unlock();
        val = ((int)(signed char)whole) << 1;
        if (d->half != 0) val |= (h >> d->halfBit) & 1;
        *celsius = 0.5 * (double)val;
        if (*celsius > 0.0 && *celsius <= 125.0) return 0;
        if (d->alt != 0) {
            Lock();
            if (!BankedRead(d->alt, &av)) { Unlock(); return -1; }
            Unlock();
            *celsius = (double)(signed char)av;
            if (*celsius > 0.0 && *celsius <= 125.0) return 0;
        }
        return -1;
    }

    reg = 0x100u + ((unsigned int)index << 1);
    Lock();
    if (!EcReadOk(0x01, (unsigned char)(reg & 0xFF), &whole, &ok) || !ok) { Unlock(); return -1; }
    if (!EcReadOk(0x01, (unsigned char)((reg & 0xFF) + 1), &halfb, &ok) || !ok) { Unlock(); return -1; }
    Unlock();

    *celsius = (double)(signed char)whole + 0.5 * ((halfb >> 7) & 1);
    if (*celsius > 125.0 || *celsius < -55.0) return -1;
    return 0;
}

int HwSioFanCount(void)
{
    if (SioInitOnce() != 0) return -1;
    if (g_vendor == 1) return g_iteFanN;
    if (g_vendor == 2) return WB_FAN_COUNT;
    if (g_vendor == 3) return g_fnFanN;
    return g_banked ? g_fanN : SIO_FAN_COUNT;
}

int HwSioFanSpeed(int index, int *rpm)
{
    unsigned char hi = 0, lo = 0;
    int ok = 0;
    unsigned int reg, v;

    if (!rpm) return -2;
    if (index < 0 || index >= (g_vendor == 1 ? g_iteFanN
                                  : (g_vendor == 2 ? WB_FAN_COUNT
                                     : (g_vendor == 3 ? g_fnFanN
                                        : (g_banked ? g_fanN : SIO_FAN_COUNT))))) return -2;
    if (SioInitOnce() != 0) return -1;

    /* ★ 2026-11-29：Fintek —— 4 路 16 位，RPM = 1.5e6 / value（>=0xFFF 视为无信号） */
    if (g_vendor == 3) {
        static const unsigned char kReg[4] = { 0xA0, 0xB0, 0xC0, 0xD0 };
        unsigned char h = 0, l = 0;
        int v;
        Lock();
        if (!FnRead(kReg[index], &h)) { Unlock(); return -1; }
        if (!FnRead((unsigned char)(kReg[index] + 1), &l)) { Unlock(); return -1; }
        Unlock();
        v = ((int)h << 8) | (int)l;
        if (v == 0) { *rpm = 0; return 0; }
        if (v >= 0x0FFF) { *rpm = 0; return 0; }
        *rpm = (int)(1500000.0 / (double)v + 0.5);
        return 0;
    }

    /* ★ 2026-11-29：Winbond —— 8 位计数 + 分频位（照 LHM W836XX.cs 的位表） */
    if (g_vendor == 2) {
        static const unsigned char kBank[WB_FAN_COUNT] = { 0, 0, 0, 0, 5 };
        static const unsigned char kReg[WB_FAN_COUNT]  = { 0x28, 0x29, 0x2A, 0x3F, 0x53 };
        static const unsigned char kBitReg[WB_FAN_COUNT] = { 0x47, 0x4B, 0x4C, 0x59, 0x5D };
        static const unsigned char kDivBit[WB_FAN_COUNT][3] = {
            { 36, 37, 5 }, { 38, 39, 6 }, { 30, 31, 7 }, { 8, 9, 23 }, { 10, 11, 15 }
        };
        unsigned long long bits = 0;
        unsigned char cnt = 0, t = 0;
        int j, divisorBits, divisor;
        Lock();
        for (j = 0; j < WB_FAN_COUNT; j++) {
            if (!WbRead(0, kBitReg[j], &t)) { Unlock(); return -1; }
            bits = (bits << 8) | (unsigned long long)t;
        }
        if (!WbRead(kBank[index], kReg[index], &cnt)) { Unlock(); return -1; }
        Unlock();
        divisorBits = (int)((((bits >> kDivBit[index][2]) & 1ULL) << 2)
                          | (((bits >> kDivBit[index][1]) & 1ULL) << 1)
                          |   ((bits >> kDivBit[index][0]) & 1ULL));
        divisor = 1 << divisorBits;
        if (cnt >= 0xFF) { *rpm = 0; return 0; }          /* 无信号 */
        if (cnt == 0)    { *rpm = 0; return 0; }          /* 停转 / 未接 */
        *rpm = (int)(1350000.0 / ((double)cnt * (double)divisor) + 0.5);
        return 0;
    }

    /* ★ 2026-11-29：ITE —— 16 位计数（低字节 + 扩展字节），RPM = 1.35e6 / (count*2)
     *   寄存器表照 LHM IT87XX.cs：0x0D/0x0E/0x0F/0x80/0x82/0x4C + 0x18/0x19/0x1A/0x81/0x83/0x4D
     *   ★ 2026-11-30：IT8665E / IT8625E 的第 6 路换成 0x93/0x94（LHM 的 ALT 表） */
    if (g_vendor == 1) {
        static const unsigned char kLo[ITE_FAN_COUNT] = { 0x0D, 0x0E, 0x0F, 0x80, 0x82, 0x4C };
        static const unsigned char kHi[ITE_FAN_COUNT] = { 0x18, 0x19, 0x1A, 0x81, 0x83, 0x4D };
        static const unsigned char kLoAlt[ITE_FAN_COUNT] = { 0x0D, 0x0E, 0x0F, 0x80, 0x82, 0x93 };
        static const unsigned char kHiAlt[ITE_FAN_COUNT] = { 0x18, 0x19, 0x1A, 0x81, 0x83, 0x94 };
        int alt6 = (g_iteModel == MI_8665 || g_iteModel == MI_8625);
        unsigned char l = 0, h = 0;
        int count;
        Lock();
        /* ★ 2026-11-30（照 LHM）：FAN3/FAN4/FAN5 只有在 0x0C 的 bit4/bit5/bit2 置位时
         *   才真的在跑 16 位计数；位为 0 的通道读出来是垃圾 ⇒ 报"不可用"而不是乱码 RPM。
         *   IT8665E 的 FAN5 例外：模式位在 0x0B 的 bit3 ✓ */
        if (g_ite16bit && index >= 3) {
            unsigned char modes = 0;
            int enabled;
            if (!IteRead(0x0C, &modes)) { Unlock(); return -1; }
            if (index == 5) {
                if (g_iteModel == MI_8665) {
                    unsigned char m2 = 0;
                    if (!IteRead(0x0B, &m2)) { Unlock(); return -1; }
                    enabled = (m2 & (1 << 3)) != 0;
                } else {
                    enabled = (modes & (1 << 2)) != 0;
                }
            } else {
                enabled = (modes & (1 << (index + 1))) != 0;   /* index3 → bit4，index4 → bit5 */
            }
            if (!enabled) { Unlock(); return -1; }
        }
        /* ★ 2026-11-29：老 ITE 没有 16 位计数（IT8705F < v3 / IT8712F < v8）⇒ 8 位 + 分频
         *   分频位在寄存器 0x0B，每路 3 位，只有前两路用（LHM 口径）✓ */
        if (!g_ite16bit) {
            unsigned char d8 = 0;
            int divisor = 2;
            if (!IteRead(kLo[index], &l)) { Unlock(); return -1; }
            if (index < 2) {
                if (!IteRead(0x0B, &d8)) { Unlock(); return -1; }
                divisor = 1 << ((d8 >> (3 * index)) & 0x7);
            }
            Unlock();
            if (l == 0) { *rpm = 0; return 0; }
            if (l >= 0xFF) { *rpm = 0; return 0; }
            *rpm = (int)(1350000.0 / ((double)l * (double)divisor) + 0.5);
            return 0;
        }
        if (!IteRead(alt6 ? kLoAlt[index] : kLo[index], &l)) { Unlock(); return -1; }
        if (!IteRead(alt6 ? kHiAlt[index] : kHi[index], &h)) { Unlock(); return -1; }
        Unlock();
        count = (int)l | ((int)h << 8);
        if (count <= 0x3F) return -1;                       /* 无信号 / 未接 */
        if (count >= 0xFFFF) { *rpm = 0; return 0; }
        *rpm = (int)(1350000.0 / ((double)count * 2.0) + 0.5);
        return 0;
    }

    /* ★ 2026-11-29：banked 风扇按型号档案（g_fanRegs / g_fanKind）
     *   0 = 13 位计数（bank 4，RPM = 1.35e6/count）；1 = 16 位 RPM 直读（6771F/6776F/610） */
    if (g_banked) {
        unsigned short reg2 = g_fanRegs[index];
        int count;
        Lock();
        if (!BankedRead(reg2, &hi)) { Unlock(); return -1; }
        if (!BankedRead((unsigned short)(reg2 + 1), &lo)) { Unlock(); return -1; }
        Unlock();
        if (g_fanKind == 1) {                       /* 16 位 RPM 直读 */
            int v2 = ((int)hi << 8) | (int)lo;
            if (v2 >= 0xFFFF) return -1;
            *rpm = v2;
            return 0;
        }
        count = ((int)hi << 5) | ((int)lo & 0x1F);
        if (count < 0x15) { *rpm = 0; return 0; }          /* 停转 / 未接 */
        if (count >= 0x1FFF) { *rpm = 0; return 0; }       /* 计数满 = 无信号 */
        *rpm = (int)(1350000.0 / (double)count + 0.5);
        return 0;
    }

    reg = 0x140u + ((unsigned int)index << 1);
    Lock();
    if (!EcReadOk(0x01, (unsigned char)(reg & 0xFF), &hi, &ok) || !ok) { Unlock(); return -1; }
    if (!EcReadOk(0x01, (unsigned char)((reg & 0xFF) + 1), &lo, &ok) || !ok) { Unlock(); return -1; }
    Unlock();

    v = ((unsigned int)hi << 8) | lo;
    if (v == 0xFFFF) return -1;       /* 无信号 */
    if (v == 0) { *rpm = 0; return 0; } /* 停转或未接 */
    if (v > 20000) return -1;
    *rpm = (int)v;
    return 0;
}

/* 供 hwconfig / JSON 用的芯片标识 */
int HwSioChipId(unsigned int *chipId, unsigned int *revision, unsigned int *basePort)
{
    if (SioInitOnce() != 0) return -1;
    if (chipId)   *chipId   = g_chip;
    if (revision) *revision = g_rev;
    if (basePort) *basePort = g_base;
    return 0;
}

/* ★ 2026-11-29：**诊断用** —— 不管芯片认不认，返回探测到的原始 id/rev/端口。
 *   返回 0 = 至少有一对配置端口响应了（支持与否另说）；-1 = 两对端口都没响应
 *   ⇒ 界面据此能区分"RwDrv 端口通道没生效" 与 "芯片不在白名单" ✓ */
int HwSioRawInfo(unsigned int *chipId, unsigned int *revision, unsigned int *cfgPort)
{
    (void)SioInitOnce();              /* 不可用也照样跑过探测 ⇒ g_raw_* 已就绪 */
    if (g_raw_id == 0) return -1;
    if (chipId)   *chipId   = g_raw_id;
    if (revision) *revision = g_raw_rev;
    if (cfgPort)  *cfgPort  = g_raw_port;
    return 0;
}