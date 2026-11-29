/*
 * hw_drvload.c -- 就地自动装载签名内核驱动（仿图吧工具的做法）
 *
 * 依据（反汇编自证，不是推测）：
 *   D:\HwCore\docs\figba-disasm\figba-disasm-report.md:29
 *   "宿主 exe 导入 OpenSCManagerW / CreateServiceW / StartServiceW / ControlService /
 *    DeleteService / WriteFile" —— 图吧工具并非"不需要注册驱动"，
 *   而是每次启动自己 CreateService + StartService，退出时 DeleteService。
 *
 * 这里做同一件事：设备打不开时就地装一次，之后照常用。
 *   · 需要管理员权限；没有权限就返回 -1，调用方继续走无驱动降级（不崩、不造假）
 *   · 服务已存在则只负责 StartService（幂等，可反复调用）
 *   · sys 文件按 DLL 自身目录 -> drv 子目录 -> 当前目录 -> HwCore 布局 依次找
 */
#define HWCORE_EXPORTS
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "hwcore.h"
#include "hw_internal.h"

static HMODULE SelfModule(void)
{
    HMODULE h = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&SelfModule, &h);
    return h;
}

/* DLL 所在目录（不含末尾反斜杠）；失败返回空串 */
static void SelfDir(char *out, int cch)
{
    char path[MAX_PATH];
    DWORD n;
    out[0] = 0;
    n = GetModuleFileNameA(SelfModule(), path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    while (n > 0 && path[n - 1] != '\\' && path[n - 1] != '/') n--;
    path[n > 0 ? n - 1 : 0] = 0;
    strncpy(out, path, (size_t)cch - 1);
    out[cch - 1] = 0;
}

/* ---------------- 内嵌驱动（tools/embed_sys.py 生成） ----------------
 * 图吧工具把 .sys 内嵌在 exe 里，拷一个 exe 到新机就能用（反汇编确认 107 个 PE 带内嵌驱动）。
 * 这里同样把两个签名驱动嵌进 DLL：外部找不到 .sys 时释放到 %TEMP%\hwcore_drv\ 再 CreateService，
 * 做到「只拷 hwcore.dll 过去」也能读到温度，不需要用户手放 sys 文件。
 */
extern const unsigned char g_drv_winring0[];
extern const unsigned int  g_drv_winring0_len;
extern const unsigned char g_drv_rwdrv[];
extern const unsigned int  g_drv_rwdrv_len;

static const unsigned char *EmbedDrv(const char *sysFile, unsigned int *len)
{
    if (sysFile[0] == 'W' || sysFile[0] == 'w') { *len = g_drv_winring0_len; return g_drv_winring0; }
    if (sysFile[0] == 'R' || sysFile[0] == 'r') { *len = g_drv_rwdrv_len;    return g_drv_rwdrv; }
    return NULL;
}

/* 释放内嵌驱动到 %TEMP%\hwcore_drv\<name>；成功返回 0（已存在则直接复用） */
static int ExtractEmbedded(const char *sysFile, char *out, int cch)
{
    const unsigned char *data;
    unsigned int len;
    char tmp[MAX_PATH];
    char dir[MAX_PATH];
    DWORD n;
    FILE *f;

    data = EmbedDrv(sysFile, &len);
    if (!data || !len) return -1;

    n = GetTempPathA(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) return -1;
    sprintf(dir, "%shwcore_drv", tmp);
    CreateDirectoryA(dir, NULL);
    sprintf(out, "%s\\%s", dir, sysFile);

    if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) return 0;

    f = fopen(out, "wb");
    if (!f) return -1;
    if (fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

/* 依次尝试几个位置找 .sys；都没有就释放内嵌副本；全失败返回 -1 */
int HwSysPath(const char *sysFile, char *out, int cch)
{
    char dir[MAX_PATH];
    char cand[MAX_PATH * 2];
    int i;
    SelfDir(dir, MAX_PATH);

    for (i = 0; i < 4; i++) {
        switch (i) {
        case 0: sprintf(cand, "%s\\%s", dir, sysFile); break;
        case 1: sprintf(cand, "%s\\drv\\%s", dir, sysFile); break;
        case 2: sprintf(cand, "%s\\..\\drv\\%s", dir, sysFile); break;
        default: sprintf(cand, "%s", sysFile); break;
        }
        if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
            strncpy(out, cand, (size_t)cch - 1);
            out[cch - 1] = 0;
            return 0;
        }
    }
    if (ExtractEmbedded(sysFile, out, cch) == 0) return 0;
    return -1;
}

/* 装并启动内核服务；0=已就绪（本次装起来或本来就在跑），-1=没权限/文件缺失，-2=装失败 */
int HwEnsureService(const char *svcName, const char *sysFile)
{
    char sysPath[MAX_PATH * 2];
    SC_HANDLE scm, svc;
    SERVICE_STATUS st;
    BOOL started;
    DWORD err;

    if (HwSysPath(sysFile, sysPath, sizeof(sysPath)) != 0) return -1;

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return -1;                      /* 非管理员 */

    svc = OpenServiceA(scm, svcName, SERVICE_ALL_ACCESS);
    if (!svc) {
        svc = CreateServiceA(scm, svcName, svcName, SERVICE_ALL_ACCESS,
                             SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
                             SERVICE_ERROR_NORMAL, sysPath,
                             NULL, NULL, NULL, NULL, NULL);
        if (!svc) { CloseServiceHandle(scm); return -2; }
    }

    started = StartServiceA(svc, 0, NULL);
    err = GetLastError();
    if (!started && err != ERROR_SERVICE_ALREADY_RUNNING) {
        /* 服务存在但停了，或刚创建 —— 再试一次 */
        QueryServiceStatus(svc, &st);
        if (st.dwCurrentState != SERVICE_RUNNING) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return -2;
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}