/*
 * hwcon_posix.c -- Linux / macOS 控制台：运行即打印本机硬件配置
 *
 * 编译（见 Makefile）：
 *   gcc -DHWCORE_EXPORTS -O2 -o bin/hwconfig-linux src/hwcon_posix.c src/hw_posix.c -I. -lm
 */
#ifndef _WIN32

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <unistd.h>
#include "hwcore.h"
#include "hw_internal.h"

static const wchar_t *Src(HWCORE_SRC s)
{
    return HwSourceName(s);
}

static void Row(const wchar_t *label, const wchar_t *value, HWCORE_SRC src)
{
    /* 标签按 8 列对齐；中文按 2 列宽估算 */
    int width = 0;
    for (const wchar_t *p = label; *p; p++) width += (wcwidth(*p) > 1) ? 2 : 1;
    int pad = 10 - width;
    if (pad < 0) pad = 0;
    printf("%s", "");
    fputws(label, stdout);
    for (int i = 0; i < pad; i++) fputc(' ', stdout);
    fputws((value && value[0]) ? value : L"(空)", stdout);
    fputws(L"  [", stdout);
    fputws(Src(src), stdout);
    fputws(L"]\n", stdout);
}

int main(void)
{
    HWCORE_INFO info;
    HWCORE_CollectInfo(&info);

    fputws(L"\n  本机硬件配置\n", stdout);
    fputws(L"  ──────────────────────────────────────────────────────────\n", stdout);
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
    fputws(L"  ──────────────────────────────────────────────────────────\n", stdout);

    if (info.biosVersion[0]) {
        fputws(L"  BIOS     ", stdout);
        fputws(info.biosVersion, stdout);
        fputws(L"\n", stdout);
    }
    if (info.diskBytes)
        wprintf(L"  磁盘容量 %llu GB\n", (unsigned long long)((info.diskBytes + 500000000ull) / 1000000000ull));
    if (info.gpuPnpId[0]) {
        fputws(L"  显卡ID   ", stdout);
        fputws(info.gpuPnpId, stdout);
        fputws(L"\n", stdout);
    }
    wprintf(L"  采集耗时 %d ms   后端: %s\n", info.usedMs,
            (info.flags & HWCORE_F_POSIX) ? L"POSIX" : L"Win32");
    if (info.warnings[0]) {
        fputws(L"  降级说明: ", stdout);
        fputws(info.warnings, stdout);
        fputws(L"\n", stdout);
    }

    if (isatty(STDIN_FILENO)) {
        fputws(L"\n  按回车退出…\n", stdout);
        getchar();
    }
    return 0;
}

#endif /* !_WIN32 */