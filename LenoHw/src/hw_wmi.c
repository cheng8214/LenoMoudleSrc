/*
 * hw_wmi.c -- 管理层：COM 调 WMI（与鲁大师同一条路）
 *
 * 鲁大师 0x10246963 处 CoCreateInstance(CLSID_WbemLocator, IID_IWbemLocator)，
 * ConnectServer("\\.\root\cimv2")，再 IWbemServices::ExecQuery。
 *
 * 这里用 mingw 自带的 wbemcli.h 接口定义（C 模式，通过 lpVtbl 调用），
 * 避免手写 vtable 索引出错；GUID 自己定义，故不依赖 wbemuuid.lib。
 */
#define _WIN32_WINNT 0x0601
#define _WIN32_DCOM
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <wbemcli.h>
#include <stdio.h>
#include <wchar.h>
#include "hw_internal.h"

/* 自己定义 GUID，省掉 wbemuuid.lib */
static const CLSID CLSID_WbemLocator_X =
    { 0x4590f811, 0x1d3a, 0x11d0, { 0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 } };
static const IID IID_IWbemLocator_X =
    { 0xdc12a687, 0x737f, 0x11cf, { 0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 } };

static IWbemServices *g_svc;
static BOOL g_comInited;

static void ReleaseIUnknown(void *p)
{
    if (p) ((IUnknown *)p)->lpVtbl->Release((IUnknown *)p);
}

static BOOL WmiConnect(void)
{
    if (g_svc) return TRUE;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) g_comInited = TRUE;
    else if (hr != RPC_E_CHANGED_MODE) return FALSE;

    IWbemLocator *loc = NULL;
    hr = CoCreateInstance(&CLSID_WbemLocator_X, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWbemLocator_X, (void **)&loc);
    if (FAILED(hr) || !loc) return FALSE;

    BSTR ns = SysAllocString(L"ROOT\\CIMV2");
    IWbemServices *svc = NULL;
    hr = loc->lpVtbl->ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &svc);
    SysFreeString(ns);
    ReleaseIUnknown(loc);
    if (FAILED(hr) || !svc) return FALSE;

    /* 与鲁大师一致：设代理空白，兼容远程/受限场景 */
    CoSetProxyBlanket((IUnknown *)svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);
    g_svc = svc;
    return TRUE;
}

static void WmiClose(void)
{
    if (g_svc) { ReleaseIUnknown(g_svc); g_svc = NULL; }
    if (g_comInited) { CoUninitialize(); g_comInited = FALSE; }
}

static BOOL VarToText(VARIANT *v, wchar_t *out, int cch)
{
    out[0] = 0;
    if (!v || v->vt == VT_NULL || v->vt == VT_EMPTY) return FALSE;
    switch (v->vt) {
    case VT_BSTR:
        if (!v->bstrVal) return FALSE;
        HW_SafeCopy(out, cch, v->bstrVal);
        HW_Trim(out);
        return out[0] != 0;
    case VT_I1: case VT_I2: case VT_I4: case VT_INT:
        swprintf(out, cch, L"%d", (int)v->lVal); return TRUE;
    case VT_UI1: case VT_UI2: case VT_UI4: case VT_UINT:
        swprintf(out, cch, L"%u", (unsigned)v->ulVal); return TRUE;
    case VT_I8:  swprintf(out, cch, L"%lld", (long long)v->llVal); return TRUE;
    case VT_UI8: swprintf(out, cch, L"%llu", (unsigned long long)v->ullVal); return TRUE;
    case VT_BOOL: swprintf(out, cch, L"%d", v->boolVal ? 1 : 0); return TRUE;
    default: return FALSE;
    }
}

/* 取第一条实例的若干个属性 */
static BOOL WmiQueryProps(const wchar_t *wql, const wchar_t **props, wchar_t **outs,
                          int cch, int count)
{
    if (!WmiConnect()) return FALSE;

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(wql);
    IEnumWbemClassObject *en = NULL;
    HRESULT hr = g_svc->lpVtbl->ExecQuery(g_svc, lang, query,
                                  WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                  NULL, &en);
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !en) return FALSE;

    IWbemClassObject *obj = NULL;
    ULONG got = 0;
    hr = en->lpVtbl->Next(en, 500, 1, &obj, &got);
    if (FAILED(hr) || !got || !obj) { ReleaseIUnknown(en); return FALSE; }

    BOOL any = FALSE;
    for (int i = 0; i < count; i++) {
        VARIANT var;
        VariantInit(&var);
        if (SUCCEEDED(obj->lpVtbl->Get(obj, props[i], 0, &var, NULL, NULL))) {
            if (VarToText(&var, outs[i], cch)) any = TRUE;
        }
        VariantClear(&var);
    }
    ReleaseIUnknown(obj);
    ReleaseIUnknown(en);
    return any;
}

static BOOL WmiStr(const wchar_t *wql, const wchar_t *prop, wchar_t *out, int cch)
{
    const wchar_t *props[1] = { prop };
    wchar_t *outs[1] = { out };
    return WmiQueryProps(wql, props, outs, cch, 1);
}

static unsigned long long WmiU64(const wchar_t *wql, const wchar_t *prop, BOOL *okp)
{
    wchar_t buf[HWCORE_TXT] = L"";
    BOOL ok = WmiStr(wql, prop, buf, HWCORE_TXT);
    if (okp) *okp = ok;
    return ok ? _wcstoui64(buf, NULL, 10) : 0;
}

static int WmiI32(const wchar_t *wql, const wchar_t *prop, BOOL *okp)
{
    wchar_t buf[64] = L"";
    BOOL ok = WmiStr(wql, prop, buf, 64);
    if (okp) *okp = ok;
    return ok ? (int)wcstol(buf, NULL, 10) : 0;
}

void HwWmiCollect(HW_WMI *w)
{
    ZeroMemory(w, sizeof(*w));
    if (!WmiConnect()) { w->ok = FALSE; return; }
    w->ok = TRUE;

    wchar_t m[64] = L"", p[64] = L"";
    if (WmiStr(L"SELECT Manufacturer,Product FROM Win32_BaseBoard", L"Manufacturer", m, 64) &&
        WmiStr(L"SELECT Manufacturer,Product FROM Win32_BaseBoard", L"Product", p, 64)) {
        HW_SafeCopy(w->boardMan, 64, m);
        HW_SafeCopy(w->boardProd, 64, p);
        HW_SanitizeOem(w->boardMan);
        HW_SanitizeOem(w->boardProd);
        w->hasBoard = (w->boardProd[0] != 0);
    }

    wchar_t bv[96] = L"", bd[32] = L"";
    WmiStr(L"SELECT SMBIOSBIOSVersion,ReleaseDate FROM Win32_BIOS", L"SMBIOSBIOSVersion", bv, 96);
    WmiStr(L"SELECT SMBIOSBIOSVersion,ReleaseDate FROM Win32_BIOS", L"ReleaseDate", bd, 32);
    if (bv[0] || bd[0]) {
        HW_SafeCopy(w->biosVer, 96, bv);
        HW_SafeCopy(w->biosDate, 32, bd);
        w->hasBios = TRUE;
    }

    wchar_t cn[192] = L"";
    if (WmiStr(L"SELECT Name FROM Win32_Processor", L"Name", cn, 192)) {
        HW_SafeCopy(w->cpuName, 192, cn);
        w->cpuCores = WmiI32(L"SELECT NumberOfCores FROM Win32_Processor", L"NumberOfCores", NULL);
        w->cpuThreads = WmiI32(L"SELECT NumberOfLogicalProcessors FROM Win32_Processor",
                               L"NumberOfLogicalProcessors", NULL);
        w->cpuMhz = WmiI32(L"SELECT MaxClockSpeed FROM Win32_Processor", L"MaxClockSpeed", NULL);
        w->hasCpu = TRUE;
    }

    BOOL okMem = FALSE;
    unsigned long long total = WmiU64(L"SELECT TotalPhysicalMemory FROM Win32_ComputerSystem",
                                      L"TotalPhysicalMemory", &okMem);
    if (okMem && total) {
        w->memTotalMB = total / (1024ull * 1024ull);
        w->hasMem = TRUE;
    }

    wchar_t sysM[64] = L"", sysP[64] = L"";
    WmiStr(L"SELECT Manufacturer,Model FROM Win32_ComputerSystem", L"Manufacturer", sysM, 64);
    WmiStr(L"SELECT Manufacturer,Model FROM Win32_ComputerSystem", L"Model", sysP, 64);
    if (sysP[0]) {
        HW_SafeCopy(w->sysMan, 64, sysM);
        HW_SafeCopy(w->sysProd, 64, sysP);
        HW_SanitizeOem(w->sysMan);
        HW_SanitizeOem(w->sysProd);
        w->hasSystem = (w->sysProd[0] != 0);
    }

    wchar_t gpu[160] = L"";
    if (WmiStr(L"SELECT Name FROM Win32_VideoController", L"Name", gpu, 160)) {
        HW_SafeCopy(w->gpuName, 160, gpu);
        w->hasGpu = TRUE;
    }

    wchar_t dm[160] = L"";
    if (WmiStr(L"SELECT Model FROM Win32_DiskDrive", L"Model", dm, 160)) {
        HW_SafeCopy(w->diskModel, 160, dm);
        BOOL okSz = FALSE;
        unsigned long long szb = WmiU64(L"SELECT Size FROM Win32_DiskDrive", L"Size", &okSz);
        if (okSz) w->diskBytes = szb;
        w->hasDisk = TRUE;
    }

    wchar_t cap[192] = L"";
    if (WmiStr(L"SELECT Caption FROM Win32_OperatingSystem", L"Caption", cap, 192)) {
        HW_SafeCopy(w->osCaption, 192, cap);
        w->hasOs = TRUE;
    }

    WmiClose();
}