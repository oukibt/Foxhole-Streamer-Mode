#include <Windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>

// Automatically loads all custom *.dll mods placed in the same folder

static HMODULE g_SelfModule = nullptr;
static HMODULE g_RealXInput = nullptr;
static INIT_ONCE g_XInputInitOnce = INIT_ONCE_STATIC_INIT;

//

using FnXInputGetState = DWORD(WINAPI *)(DWORD, void *);
using FnXInputSetState = DWORD(WINAPI *)(DWORD, void *);
using FnXInputGetCapabilities = DWORD(WINAPI *)(DWORD, DWORD, void *);
using FnXInputEnable = void(WINAPI *)(BOOL);
using FnXInputGetDSoundAudioDeviceGuids = DWORD(WINAPI *)(DWORD, GUID *, GUID *);
using FnXInputGetBatteryInformation = DWORD(WINAPI *)(DWORD, BYTE, void *);
using FnXInputGetKeystroke = DWORD(WINAPI *)(DWORD, DWORD, void *);
using FnXInputGetStateEx = DWORD(WINAPI *)(DWORD, void *);
using FnXInputWaitForGuideButton = DWORD(WINAPI *)(DWORD, DWORD, void *);
using FnXInputCancelGuideButtonWait = DWORD(WINAPI *)(DWORD);
using FnXInputPowerOffController = DWORD(WINAPI *)(DWORD);

static FnXInputGetState pXInputGetState = nullptr;
static FnXInputSetState pXInputSetState = nullptr;
static FnXInputGetCapabilities pXInputGetCapabilities = nullptr;
static FnXInputEnable pXInputEnable = nullptr;
static FnXInputGetDSoundAudioDeviceGuids pXInputGetDSoundAudioDeviceGuids = nullptr;
static FnXInputGetBatteryInformation pXInputGetBatteryInformation = nullptr;
static FnXInputGetKeystroke pXInputGetKeystroke = nullptr;
static FnXInputGetStateEx pXInputGetStateEx = nullptr;
static FnXInputWaitForGuideButton pXInputWaitForGuideButton = nullptr;
static FnXInputCancelGuideButtonWait pXInputCancelGuideButtonWait = nullptr;
static FnXInputPowerOffController pXInputPowerOffController = nullptr;

template <typename T>
static T ResolveExport(HMODULE mod, const char *name, WORD ordinal)
{
    FARPROC proc = name ? GetProcAddress(mod, name) : nullptr;
    if (!proc)
        proc = GetProcAddress(mod, MAKEINTRESOURCEA(ordinal));
    return reinterpret_cast<T>(proc);
}

static BOOL CALLBACK InitRealXInputCallback(PINIT_ONCE, PVOID, PVOID *)
{
    wchar_t sysPath[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 24) return TRUE;

    wchar_t dllPath[MAX_PATH] = {};
    wcscpy_s(dllPath, sysPath);
    wcscat_s(dllPath, L"\\XINPUT1_3.dll");
    g_RealXInput = LoadLibraryW(dllPath);

    if (!g_RealXInput)
    {
        wcscpy_s(dllPath, sysPath);
        wcscat_s(dllPath, L"\\XInput1_4.dll");
        g_RealXInput = LoadLibraryW(dllPath);
    }
    if (!g_RealXInput) return TRUE;

    pXInputGetState = ResolveExport<FnXInputGetState>(g_RealXInput, "XInputGetState", 2);
    pXInputSetState = ResolveExport<FnXInputSetState>(g_RealXInput, "XInputSetState", 3);
    pXInputGetCapabilities = ResolveExport<FnXInputGetCapabilities>(g_RealXInput, "XInputGetCapabilities", 4);
    pXInputEnable = ResolveExport<FnXInputEnable>(g_RealXInput, "XInputEnable", 5);
    pXInputGetDSoundAudioDeviceGuids = ResolveExport<FnXInputGetDSoundAudioDeviceGuids>(g_RealXInput, "XInputGetDSoundAudioDeviceGuids", 6);
    pXInputGetBatteryInformation = ResolveExport<FnXInputGetBatteryInformation>(g_RealXInput, "XInputGetBatteryInformation", 7);
    pXInputGetKeystroke = ResolveExport<FnXInputGetKeystroke>(g_RealXInput, "XInputGetKeystroke", 8);
    pXInputGetStateEx = ResolveExport<FnXInputGetStateEx>(g_RealXInput, nullptr, 100);
    pXInputWaitForGuideButton = ResolveExport<FnXInputWaitForGuideButton>(g_RealXInput, nullptr, 101);
    pXInputCancelGuideButtonWait = ResolveExport<FnXInputCancelGuideButtonWait>(g_RealXInput, nullptr, 102);
    pXInputPowerOffController = ResolveExport<FnXInputPowerOffController>(g_RealXInput, nullptr, 103);
    return TRUE;
}

static void EnsureRealXInputLoaded()
{
    InitOnceExecuteOnce(&g_XInputInitOnce, InitRealXInputCallback, nullptr, nullptr);
}

extern "C"
{
    DWORD WINAPI Proxy_XInputGetState(DWORD idx, void *state)
    {
        EnsureRealXInputLoaded();
        return pXInputGetState ? pXInputGetState(idx, state) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputSetState(DWORD idx, void *vib)
    {
        EnsureRealXInputLoaded();
        return pXInputSetState ? pXInputSetState(idx, vib) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputGetCapabilities(DWORD idx, DWORD fl, void *c)
    {
        EnsureRealXInputLoaded();
        return pXInputGetCapabilities ? pXInputGetCapabilities(idx, fl, c) : ERROR_DEVICE_NOT_CONNECTED;
    }
    void WINAPI Proxy_XInputEnable(BOOL enable)
    {
        EnsureRealXInputLoaded();
        if (pXInputEnable) pXInputEnable(enable);
    }
    DWORD WINAPI Proxy_XInputGetDSoundAudioDeviceGuids(DWORD i, GUID *r, GUID *c)
    {
        EnsureRealXInputLoaded();
        return pXInputGetDSoundAudioDeviceGuids ? pXInputGetDSoundAudioDeviceGuids(i, r, c) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputGetBatteryInformation(DWORD i, BYTE t, void *b)
    {
        EnsureRealXInputLoaded();
        return pXInputGetBatteryInformation ? pXInputGetBatteryInformation(i, t, b) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputGetKeystroke(DWORD i, DWORD r, void *k)
    {
        EnsureRealXInputLoaded();
        return pXInputGetKeystroke ? pXInputGetKeystroke(i, r, k) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputGetStateEx(DWORD i, void *s)
    {
        EnsureRealXInputLoaded();
        return pXInputGetStateEx ? pXInputGetStateEx(i, s) : (pXInputGetState ? pXInputGetState(i, s) : ERROR_DEVICE_NOT_CONNECTED);
    }
    DWORD WINAPI Proxy_XInputWaitForGuideButton(DWORD i, DWORD f, void *p)
    {
        EnsureRealXInputLoaded();
        return pXInputWaitForGuideButton ? pXInputWaitForGuideButton(i, f, p) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputCancelGuideButtonWait(DWORD i)
    {
        EnsureRealXInputLoaded();
        return pXInputCancelGuideButtonWait ? pXInputCancelGuideButtonWait(i) : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI Proxy_XInputPowerOffController(DWORD i)
    {
        EnsureRealXInputLoaded();
        return pXInputPowerOffController ? pXInputPowerOffController(i) : ERROR_DEVICE_NOT_CONNECTED;
    }
}

//

static bool IsSystemOrProxyDllName(const wchar_t *fileName)
{
    static const wchar_t *kIgnoredNames[] = {
        L"xinput1_3.dll", L"xinput1_4.dll", L"xinput9_1_0.dll",
        L"dxgi.dll", L"d3d9.dll", L"d3d11.dll", L"d3d12.dll", L"opengl32.dll",
        L"dwmapi.dll", L"version.dll", L"winmm.dll", L"dsound.dll",
        L"x3daudio1_7.dll", L"xapofx1_5.dll", L"dbghelp.dll", L"hid.dll"};

    for (const wchar_t *ignored : kIgnoredNames)
    {
        if (_wcsicmp(fileName, ignored) == 0) return true;
    }

    return false;
}

static int CompareWidePaths(const void *a, const void *b)
{
    return _wcsicmp(static_cast<const wchar_t *>(a), static_cast<const wchar_t *>(b));
}

static void LoadAllModsInDirectory(const wchar_t *dir, const wchar_t *selfFullPath)
{
    wchar_t pattern[MAX_PATH] = {};
    wcscpy_s(pattern, dir);
    wcscat_s(pattern, L"\\*.dll");

    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    static constexpr size_t kMaxMods = 128;
    auto *dllPaths = static_cast<wchar_t(*)[MAX_PATH]>(calloc(kMaxMods, sizeof(wchar_t[MAX_PATH])));
    if (!dllPaths)
    {
        FindClose(hFind);
        return;
    }

    size_t count = 0;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (IsSystemOrProxyDllName(fd.cFileName)) continue;

        wchar_t fullPath[MAX_PATH] = {};
        wcscpy_s(fullPath, dir);
        wcscat_s(fullPath, L"\\");
        wcscat_s(fullPath, fd.cFileName);

        if (_wcsicmp(fullPath, selfFullPath) == 0) continue;

        wcscpy_s(dllPaths[count++], fullPath);
    } while (count < kMaxMods && FindNextFileW(hFind, &fd));

    FindClose(hFind);

    if (count > 1)
    {
        qsort(dllPaths, count, sizeof(wchar_t[MAX_PATH]), &CompareWidePaths);
    }

    for (size_t i = 0; i < count; ++i)
    {
        HMODULE existing = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, dllPaths[i], &existing) && existing)
        {
            continue;
        }

        LoadLibraryW(dllPaths[i]);
    }

    free(dllPaths);
}

static DWORD WINAPI LoaderThreadProc(LPVOID)
{
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);

    const wchar_t *exeBase = wcsrchr(exePath, L'\\');
    exeBase = exeBase ? (exeBase + 1) : exePath;
    if (_wcsicmp(exeBase, L"CrashReportClient.exe") == 0) return 0;

    wchar_t selfPath[MAX_PATH] = {};
    if (!GetModuleFileNameW(g_SelfModule, selfPath, MAX_PATH)) return 0;

    wchar_t baseDir[MAX_PATH] = {};
    wcscpy_s(baseDir, selfPath);
    wchar_t *slash = wcsrchr(baseDir, L'\\');
    if (!slash) slash = wcsrchr(baseDir, L'/');
    if (!slash) return 0;
    *slash = L'\0';

    LoadAllModsInDirectory(baseDir, selfPath);

    wchar_t modsSubdir[MAX_PATH] = {};
    wcscpy_s(modsSubdir, baseDir);
    wcscat_s(modsSubdir, L"\\Mods");

    DWORD attr = GetFileAttributesW(modsSubdir);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        LoadAllModsInDirectory(modsSubdir, selfPath);
    }

    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_SelfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, LoaderThreadProc, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    }
    return TRUE;
}
