/*
 * hwcon.c -- 控制台成品：打开（双击）就直接打印本机硬件配置
 *
 * 构建：把四层模块与入口静态链接成单文件 exe，不依赖 hwcore.dll：
 *   gcc -municode -O2 -o bin\hwconfig.exe src\hwcon.c src\hwcore.c src\hw_util.c ^
 *       src\hw_fw.c src\hw_wmi.c src\hw_hw.c src\hw_dev.c -I. -Isrc ^
 *       -lsetupapi -liphlpapi -lole32 -loleaut32
 *
 * 行为：
 *   - 控制台（双击）运行：打印完配置后停下，按任意键退出，窗口不会一闪而过；
 *   - 输出被重定向（脚本/管道）：打印完就退出，不阻塞；
 *   - 支持 /nopause 强制不暂停。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <conio.h>
#include "hwcore.h"
#include "hw_internal.h"

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

static HANDLE g_out;
static BOOL   g_console;     /* stdout 是控制台 */
static BOOL   g_vt;          /* 控制台支持 ANSI 颜色 */

/* 控制台走 WriteConsoleW；重定向时转 UTF-8 写文件句柄，两边都不丢字 */
static void W(const wchar_t *s)
{
    DWORD n = 0;
    if (g_console) {
        WriteConsoleW(g_out, s, (DWORD)wcslen(s), &n, NULL);
    } else {
        char buf[8192];
        int len = WideCharToMultiByte(CP_UTF8, 0, s, -1, buf, sizeof(buf) - 1, NULL, NULL);
        if (len > 1) WriteFile(g_out, buf, (DWORD)(len - 1), &n, NULL);
    }
}

static void WL(const wchar_t *fmt, ...)
{
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(buf, 2048, fmt, ap);
    va_end(ap);
    W(buf);
}

/* 行：标签左对齐 8 列（中文按显示宽度粗略处理） */
static void Row(const wchar_t *label, const wchar_t *value, HWCORE_SRC src)
{
    int pad = 8;
    for (const wchar_t *p = label; *p; p++) if (*p > 0x2E80) pad--;
    if (pad < 0) pad = 0;

    W(L"  ");
    W(label);
    for (int i = 0; i < pad; i++) W(L" ");

    if (g_vt) W(L"\x1b[1m");                       /* 值加粗 */
    W((value && value[0]) ? value : L"(空)");
    if (g_vt) W(L"\x1b[0m");

    if (g_vt) W(L"\x1b[90m");                      /* 来源灰度 */
    WL(L"  [%s]", HwSourceName(src));
    if (g_vt) W(L"\x1b[0m");
    W(L"\n");
}

static void Sep(void)
{
    W(L"  ");
    for (int i = 0; i < 58; i++) W(L"─");
    W(L"\n");
}

static void EnableColor(void)
{
    DWORD mode = 0;
    if (g_out && GetConsoleMode(g_out, &mode) &&
        SetConsoleMode(g_out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        g_vt = TRUE;
}

int wmain(int argc, wchar_t **argv)
{
    BOOL noPause = FALSE;
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"/nopause") || !_wcsicmp(argv[i], L"--no-pause"))
            noPause = TRUE;
    }

    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD outMode = 0;
    g_console = (g_out && GetConsoleMode(g_out, &outMode)) ? TRUE : FALSE;
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleW(L"硬件配置信息");
    EnableColor();

    HWCORE_INFO info;
    HWCORE_CollectInfo(&info);            /* 打开即采集，失败也照常打印已有内容 */

    if (g_vt) W(L"\x1b[92m");
    W(L"\n  本机硬件配置\n");
    if (g_vt) W(L"\x1b[0m");
    Sep();

    Row(L"机器",   info.machine,    info.srcMachine);
    Row(L"系统",   info.os,         info.srcOs);
    Row(L"处理器", info.cpu,        info.srcCpu);
    Row(L"内存",   info.memSummary, info.srcMem);
    Row(L"显卡",   info.gpu,        info.srcGpu);
    Row(L"主板",   info.board,      info.srcBoard);
    Row(L"显示器", info.monitor,    info.srcMonitor);
    Row(L"主硬盘", info.disk,       info.srcDisk);
    Row(L"网卡",   info.net,        info.srcNet);
    Row(L"声卡",   info.audio,      info.srcAudio);

    Sep();

    /* 明细：内存条逐条、BIOS、PCI ID、温度/显存、容量 */
    for (int i = 0; i < info.memCount; i++) {
        WL(L"  内存条%d  %s  %dMB  %s %dMT/s  %s\n", i + 1,
           info.mem[i].slot[0] ? info.mem[i].slot : L"-",
           info.mem[i].sizeMB,
           info.mem[i].typeCode == 0x1A ? L"DDR4" :
           info.mem[i].typeCode == 0x1D ? L"DDR5" : L"",
           info.mem[i].speedMTs,
           info.mem[i].part[0] ? info.mem[i].part : L"");
    }
    if (info.biosVersion[0])
        WL(L"  BIOS     %s %s (%s)\n", info.biosVendor, info.biosVersion, info.biosDate);
    if (info.gpuPnpId[0])
        WL(L"  显卡ID   %s\n", info.gpuPnpId);
    if (info.diskBytes)
        WL(L"  磁盘容量 %llu 字节（%llu GB）\n",
           (unsigned long long)info.diskBytes,
           (unsigned long long)((info.diskBytes + 500000000ull) / 1000000000ull));
    if (info.gpuVramMB)
        WL(L"  显存     %llu MB\n", (unsigned long long)info.gpuVramMB);

    /* 传感器：每条独立调用，失败就不打印（不猜） */
    {
        double ct = 0, gt = 0, dt = 0;
        int hp = 0, poh = 0, load = 0, rpm = 0;
        if (HWCORE_GetCpuTemp(&ct) == 0)
            WL(L"  CPU 温度 %.1f℃\n", ct);
        if (HWCORE_GetGpuTemp(0, &gt) == 0) {
            WL(L"  GPU 温度 %.1f℃", gt);
            if (HWCORE_GetGpuLoad(0, &load) == 0) WL(L"（负载 %d%%）", load);
            WL(L"\n");
        }
        if (HWCORE_GetDiskTemp(0, &dt) == 0)
            WL(L"  磁盘温度 %.1f℃\n", dt);
if (HWCORE_GetFanSpeed(0, &rpm) == 0)
            WL(L"  显卡风扇 %d RPM\n", rpm);
        if (HWCORE_GetDiskHealth(0, &hp, &poh) == 0)
            WL(L"  磁盘健康 %d%% / 通电 %d 小时\n", hp, poh);

        /* 主板 SIO/EC：温度逐路、风扇逐路（0 表示未接/停转，不打印则通道不可用） */
        {
            int cid = 0, crev = 0, cbase = 0, n = 0, i;
            if (HWCORE_GetSioInfo(&cid, &crev, &cbase) == 0)
                WL(L"  SIO 芯片 0x%02X rev 0x%02X base 0x%04X\n", cid, crev, cbase);
            if (HWCORE_GetBoardTempCount(&n) == 0) {
                WL(L"  主板温度");
                for (i = 0; i < n; i++) {
                    double t = 0;
                    if (HWCORE_GetBoardTemp(i, &t) == 0) WL(L" [%d]%.1f℃", i, t);
                }
                WL(L"\n");
            }
            if (HWCORE_GetSioFanCount(&n) == 0) {
                WL(L"  主板风扇");
                for (i = 0; i < n; i++) {
                    int r2 = 0;
                    if (HWCORE_GetSioFanSpeed(i, &r2) == 0) WL(L" [%d]%dRPM", i, r2);
                }
                WL(L"\n");
            }
        }
    }

    Sep();
    WL(L"  采集耗时 %d ms   数据层: %s%s%s%s\n",
       info.usedMs,
       (info.flags & HWCORE_F_FW_OK)  ? L"固件✓ " : L"固件✗ ",
       (info.flags & HWCORE_F_WMI_OK) ? L"WMI✓ "  : L"WMI✗ ",
       (info.flags & HWCORE_F_HW_OK)  ? L"PnP✓ "  : L"PnP✗ ",
       (info.flags & HWCORE_F_SDK_OK) ? L"SDK✓"   : L"SDK✗");
    if (info.warnings[0])
        WL(L"  降级说明: %s\n", info.warnings);

    /* 只有 stdin 也是控制台（双击/交互）时才暂停，重定向时不阻塞 */
    DWORD mode = 0;
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    BOOL interactive = g_console && hin && hin != INVALID_HANDLE_VALUE &&
                       GetConsoleMode(hin, &mode);
    if (interactive && !noPause) {
        W(L"\n  按任意键退出…\n");
        _getch();
    }
    return 0;
}