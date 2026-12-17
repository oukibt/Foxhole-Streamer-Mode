// Foxhole Streamer Mode Mod (FoxholeStreamerMode.dll)
// Loaded automatically by XINPUT1_3.dll universal mod loader.

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <atomic>

#include "hook.h"
#include "overlay.h"

using Microsoft::WRL::ComPtr;

struct ModConfig
{
    bool Enabled = true;
    bool ShowDebugConsole = false;
    bool ModCtrl = true;
    bool ModShift = false;
    bool ModAlt = false;
    bool CtrlMRevealsOpenHiddenMap = true;
};

struct ScopedSRWLock
{
    SRWLOCK &Lock;
    explicit ScopedSRWLock(SRWLOCK &l) : Lock(l)
    {
        AcquireSRWLockExclusive(&Lock);
    }
    ~ScopedSRWLock()
    {
        ReleaseSRWLockExclusive(&Lock);
    }
};

static ModConfig g_Config;
static HMODULE g_SelfModule = nullptr;
static HANDLE g_ConsoleOut = INVALID_HANDLE_VALUE;
static SRWLOCK g_LogMutex = SRWLOCK_INIT;

static void LogMsg(const char *fmt, ...)
{
    if (g_ConsoleOut == INVALID_HANDLE_VALUE) return;

    ScopedSRWLock lock(g_LogMutex);
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 3, fmt, args);
    va_end(args);
    
    if (n < 0) n = 0;

    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n] = '\0';

    DWORD written = 0;
    WriteConsoleA(g_ConsoleOut, buf, static_cast<DWORD>(n), &written, nullptr);
}

static void LoadConfig()
{
    wchar_t iniPath[MAX_PATH] = {};
    GetModuleFileNameW(g_SelfModule, iniPath, MAX_PATH);
    wchar_t *dot = wcsrchr(iniPath, L'.');
    if (dot) wcscpy_s(dot, MAX_PATH - (dot - iniPath), L".ini");

    if (GetFileAttributesW(iniPath) == INVALID_FILE_ATTRIBUTES)
    {
        wchar_t exeDir[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
        if (wchar_t *slash = wcsrchr(exeDir, L'\\'))
        {
            *(slash + 1) = L'\0';
            wsprintfW(iniPath, L"%sFoxholeStreamerMode.ini", exeDir);
        }
    }

    g_Config.Enabled = GetPrivateProfileIntW(L"StreamerMode", L"Enabled", 1, iniPath) != 0;
    g_Config.ShowDebugConsole = GetPrivateProfileIntW(L"StreamerMode", L"ShowDebugConsole", 0, iniPath) != 0;
    g_Config.ModCtrl = GetPrivateProfileIntW(L"StreamerMode", L"ShowOnStreamCtrl", 1, iniPath) != 0;
    g_Config.ModShift = GetPrivateProfileIntW(L"StreamerMode", L"ShowOnStreamShift", 0, iniPath) != 0;
    g_Config.ModAlt = GetPrivateProfileIntW(L"StreamerMode", L"ShowOnStreamAlt", 0, iniPath) != 0;
    g_Config.CtrlMRevealsOpenHiddenMap = GetPrivateProfileIntW(L"StreamerMode", L"CtrlMRevealsOpenHiddenMap", 1, iniPath) != 0;

    if (g_Config.ShowDebugConsole)
    {
        if (AllocConsole()) SetConsoleTitleW(L"Foxhole Streamer Mode");
        g_ConsoleOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hIn != INVALID_HANDLE_VALUE)
        {
            DWORD mode = 0;
            if (GetConsoleMode(hIn, &mode))
            {
                SetConsoleMode(hIn, (mode & ~ENABLE_QUICK_EDIT_MODE) | ENABLE_EXTENDED_FLAGS);
            }
            CloseHandle(hIn);
        }
    }
    StreamerOverlay::SetLogCallback(&LogMsg);
}

// Types and hooks

static constexpr uint32_t kESimScreen_Map = 21;
static constexpr uint32_t kOffsetRootWidget = 0x0F00;
static uint32_t g_OffsetSimScreen = 0x0F90;

struct TArrayBatchView
{
    const uint8_t *Data;
    int32_t Num;
    int32_t Max;
};

using FnToggleMap = void(__fastcall *)(void *simPC, uint8_t mode);
using FnPlayerTick = void(__fastcall *)(void *simPC, float deltaTime);
using FnDrawElements = void(__fastcall *)(void *policy, void *rhiCmdList, void *slateBackBuf, void *colorTargetRef,
                                          void *postProcRef, int32_t firstBatchIdx, const TArrayBatchView *batches, const void *params);
using FnPresentChecked = bool(__fastcall *)(void *viewport, int32_t syncInterval);
using FnViewportCtor = void *(__fastcall *)(void *viewport, void *d3dRhi, HWND hwnd, uint32_t sizeX, uint32_t sizeY, bool isFullscreen, uint32_t pixelFormat);
using FnResizeViewport = void(__fastcall *)(void *viewport, uint32_t sizeX, uint32_t sizeY, bool isFullscreen, uint32_t pixelFormat);

static FnToggleMap Orig_ToggleMap = nullptr;
static FnPlayerTick Orig_PlayerTick = nullptr;
static FnDrawElements Orig_DrawElements = nullptr;
static FnPresentChecked Orig_PresentChecked = nullptr;
static FnViewportCtor Orig_ViewportCtor = nullptr;
static FnResizeViewport Orig_ResizeViewport = nullptr;

static constexpr uint8_t kModBit_Ctrl = 1 << 0;
static constexpr uint8_t kModBit_Shift = 1 << 1;
static constexpr uint8_t kModBit_Alt = 1 << 2;
static constexpr uint64_t kModifierBufferMs = 90;
static constexpr uint32_t kCloseTailFrameCount = 6;

static std::atomic<bool> g_IsMapOpen{false};
static std::atomic<bool> g_HideFromStream{true};
static std::atomic<uint32_t> g_CloseTailFrames{0};
static std::atomic<uint64_t> g_LastLocalTickMs{0};
static std::atomic<HWND> g_GameHwnd{nullptr};
static std::atomic<uint32_t> g_MainVpW{0};
static std::atomic<uint32_t> g_MainVpH{0};
static std::atomic<uint8_t> g_HeldModMask{0};
static std::atomic<uint64_t> g_LastModifierActiveMs{0};
static std::atomic<uint32_t> g_LastFrameTimeMs{16};
static std::atomic<bool> g_InDisplaySwitch{false};

static WNDPROC g_OrigWndProc = nullptr;
static HWND g_HookedHwnd = nullptr;

// Input & ASimPlayerController

static uint8_t GetRequiredModMask()
{
    uint8_t mask = 0;
    if (g_Config.ModCtrl) mask |= kModBit_Ctrl;
    if (g_Config.ModShift) mask |= kModBit_Shift;
    if (g_Config.ModAlt) mask |= kModBit_Alt;
    return mask;
}

static uint8_t ModBitFromVK(WPARAM vk)
{
    switch (vk)
    {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        return kModBit_Ctrl;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        return kModBit_Shift;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return kModBit_Alt;
    default:
        return 0;
    }
}

static bool IsRequiredModifierDownNow()
{
    const uint8_t req = GetRequiredModMask();
    if (!req) return false;

    if ((g_HeldModMask.load(std::memory_order_acquire) & req) == req) return true;

    if ((req & kModBit_Ctrl) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000)) return false;
    if ((req & kModBit_Shift) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000)) return false;
    if ((req & kModBit_Alt) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) return false;
    return true;
}

static bool ConsumeShowModifierIfActive()
{
    if (!GetRequiredModMask()) return false;

    if (IsRequiredModifierDownNow())
    {
        g_LastModifierActiveMs.store(0, std::memory_order_release);
        return true;
    }

    const uint64_t lastMs = g_LastModifierActiveMs.load(std::memory_order_acquire);
    if (!lastMs) return false;

    const uint64_t nowMs = GetTickCount64();
    const uint64_t frameMs = g_LastFrameTimeMs.load(std::memory_order_acquire);
    const uint64_t windowMs = frameMs * 3ULL + kModifierBufferMs;

    if (nowMs >= lastMs && (nowMs - lastMs) <= windowMs)
    {
        g_LastModifierActiveMs.store(0, std::memory_order_release);
        return true;
    }

    return false;
}

static LRESULT CALLBACK Hook_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (g_InDisplaySwitch.load(std::memory_order_acquire) &&
        (msg == WM_DISPLAYCHANGE || msg == WM_SIZE || msg == WM_WINDOWPOSCHANGING || msg == WM_WINDOWPOSCHANGED))
    {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATEAPP && !wParam))
    {
        g_HeldModMask.store(0, std::memory_order_release);
    }
    else if (g_Config.Enabled)
    {
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
        {
            const uint8_t req = GetRequiredModMask();
            if (req)
            {
                uint8_t mask = g_HeldModMask.load(std::memory_order_relaxed);
                if (uint8_t bit = ModBitFromVK(wParam))
                {
                    mask = static_cast<uint8_t>(mask | bit);
                    g_HeldModMask.store(mask, std::memory_order_release);
                }
                if ((mask & req) == req)
                {
                    g_LastModifierActiveMs.store(GetTickCount64(), std::memory_order_release);
                }
            }
        }
        else if (msg == WM_KEYUP || msg == WM_SYSKEYUP)
        {
            if (uint8_t bit = ModBitFromVK(wParam))
            {
                const uint8_t prev = g_HeldModMask.load(std::memory_order_relaxed);
                const uint8_t req = GetRequiredModMask();
                if (req && (prev & req) == req)
                {
                    g_LastModifierActiveMs.store(GetTickCount64(), std::memory_order_release);
                }
                g_HeldModMask.store(static_cast<uint8_t>(prev & ~bit), std::memory_order_release);
            }
        }
    }

    return CallWindowProcW(g_OrigWndProc, hwnd, msg, wParam, lParam);
}

static void EnsureWndProcHooked(HWND candidateHwnd = nullptr)
{
    HWND hwnd = candidateHwnd ? candidateHwnd : g_GameHwnd.load(std::memory_order_acquire);
    if (!hwnd || hwnd == g_HookedHwnd || !IsWindow(hwnd))
        return;
    if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
        return;

    if (auto prev = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hook_WndProc))))
    {
        g_OrigWndProc = prev;
        g_HookedHwnd = hwnd;
    }
}

static uint32_t ReadSimScreen(void *simPC)
{
    __try
    {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uintptr_t>(simPC) + g_OffsetSimScreen);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

static void *ReadRootWidget(void *simPC)
{
    __try
    {
        return *reinterpret_cast<void **>(reinterpret_cast<uintptr_t>(simPC) + kOffsetRootWidget);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static void SyncMapScreenState(void *simPC)
{
    const bool nowOpen = (ReadSimScreen(simPC) == kESimScreen_Map);
    const bool prevOpen = g_IsMapOpen.exchange(nowOpen, std::memory_order_acq_rel);
    if (!prevOpen && nowOpen)
    {
        const bool showOnStream = ConsumeShowModifierIfActive();
        g_HideFromStream.store(!showOnStream, std::memory_order_release);
        if (showOnStream)
        {
            g_CloseTailFrames.store(0, std::memory_order_release);
        }
    }
    else if (prevOpen && !nowOpen)
    {
        if (g_HideFromStream.load(std::memory_order_acquire))
        {
            g_CloseTailFrames.store(kCloseTailFrameCount, std::memory_order_release);
        }
        g_HideFromStream.store(true, std::memory_order_release);
    }
}

static void __fastcall Hook_ToggleMap(void *simPC, uint8_t mode)
{
    if (!g_Config.Enabled || !simPC)
    {
        Orig_ToggleMap(simPC, mode);
        return;
    }

    const bool wasOpen = (ReadSimScreen(simPC) == kESimScreen_Map);
    if (wasOpen && g_HideFromStream.load(std::memory_order_acquire) &&
        g_Config.CtrlMRevealsOpenHiddenMap && ConsumeShowModifierIfActive())
    {
        g_HideFromStream.store(false, std::memory_order_release);
        g_CloseTailFrames.store(0, std::memory_order_release);
        g_LastLocalTickMs.store(GetTickCount64(), std::memory_order_release);
        return;
    }

    Orig_ToggleMap(simPC, mode);
    g_LastLocalTickMs.store(GetTickCount64(), std::memory_order_release);
    SyncMapScreenState(simPC);
}

static void __fastcall Hook_PlayerTick(void *simPC, float deltaTime)
{
    Orig_PlayerTick(simPC, deltaTime);
    if (!g_Config.Enabled || !simPC) return;

    EnsureWndProcHooked();
    if (!ReadRootWidget(simPC)) return;

    uint32_t frameMs = (deltaTime > 0.0f) ? static_cast<uint32_t>(deltaTime * 1000.0f + 0.5f) : 16;
    if (frameMs < 4) frameMs = 4;
    else if (frameMs > 300) frameMs = 300;

    g_LastFrameTimeMs.store(frameMs, std::memory_order_release);
    g_LastLocalTickMs.store(GetTickCount64(), std::memory_order_release);

    SyncMapScreenState(simPC);
}

// Slate & D3D11 Hooks (Render / RHI Thread)

struct RHITexCache
{
    void *RhiTex = nullptr;
    ID3D11Texture2D *D3DTex = nullptr;
    ID3D11ShaderResourceView *D3DSRV = nullptr;
    uint32_t Width = 0;
    uint32_t Height = 0;
    DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
    UINT BindFlags = 0;
};

static RHITexCache g_SceneCache;
static RHITexCache g_TargetCache;
static std::atomic<bool> g_HasSeparateSceneRT{false};
static std::atomic<bool> g_PrimedDirectCopy{false};
static std::atomic<uint64_t> g_ResizeEpoch{1};

static bool ExtractD3D11Texture(void *rhiTex, bool needSRV, RHITexCache &cache)
{
    if (!rhiTex) return false;
    __try
    {
        void **vtbl = *reinterpret_cast<void ***>(rhiTex);
        if (!vtbl) return false;

        using FnGetPtr = void *(__fastcall *)(void *);

        // FRHITexture::GetNativeResource
        void *rawRes = vtbl[7] ? reinterpret_cast<FnGetPtr>(vtbl[7])(rhiTex) : nullptr;

        // GetNativeShaderResourceView
        void *rawSRV = (needSRV && vtbl[8]) ? reinterpret_cast<FnGetPtr>(vtbl[8])(rhiTex) : nullptr;

        if (!rawRes || (needSRV && !rawSRV)) return false;
        if (cache.RhiTex == rhiTex && cache.D3DTex == rawRes && (!needSRV || cache.D3DSRV == rawSRV) && cache.Width > 0)
        {
            return true;
        }

        ID3D11Texture2D *tex = nullptr;
        if (FAILED(reinterpret_cast<IUnknown *>(rawRes)->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) || !tex)
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        tex->GetDesc(&desc);
        tex->Release();

        if (needSRV)
        {
            ID3D11ShaderResourceView *srv = nullptr;
            if (FAILED(reinterpret_cast<IUnknown *>(rawSRV)->QueryInterface(__uuidof(ID3D11ShaderResourceView), reinterpret_cast<void **>(&srv))) || !srv)
            {
                return false;
            }
                
            srv->Release();
        }

        cache = {rhiTex, static_cast<ID3D11Texture2D *>(rawRes), static_cast<ID3D11ShaderResourceView *>(rawSRV),
                 desc.Width, desc.Height, desc.Format, desc.BindFlags};

        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Custom UE4 RHI command for Direct-to-BackBuffer Pre-Slate GPU copy (0 COM refs on SwapChain)
struct FRHICommandPreSlateCopy
{
    void **VTable;
    void *Next;
    ID3D11Texture2D *TargetTex;
    uint64_t Epoch;
};

static void __fastcall PreSlateCmd_Exec(FRHICommandPreSlateCopy *self, void *, void *)
{
    if (self && self->TargetTex && self->Epoch == g_ResizeEpoch.load(std::memory_order_acquire))
    {
        StreamerOverlay::CapturePreSlateBackBuffer(self->TargetTex);
        self->TargetTex = nullptr;
    }
}

static void __fastcall PreSlateCmd_Dtor(FRHICommandPreSlateCopy *self)
{
    if (self) self->TargetTex = nullptr;
}

static const wchar_t *__fastcall PreSlateCmd_Name(FRHICommandPreSlateCopy *)
{
    return L"StreamerPreSlateCopy";
}

static void *g_PreSlateVTable[3] = {
    reinterpret_cast<void *>(&PreSlateCmd_Exec),
    reinterpret_cast<void *>(&PreSlateCmd_Dtor),
    reinterpret_cast<void *>(&PreSlateCmd_Name)};

static bool EnqueuePreSlateCopy(void *rhiCmdList, ID3D11Texture2D *targetTex)
{
    if (!rhiCmdList || !targetTex) return false;
    __try
    {
        const uintptr_t cl = reinterpret_cast<uintptr_t>(rhiCmdList);
        void ***cmdLink = reinterpret_cast<void ***>(cl + 0x08);
        uint32_t *numCmds = reinterpret_cast<uint32_t *>(cl + 0x14);
        uintptr_t *memTop = reinterpret_cast<uintptr_t *>(cl + 0x30);
        uintptr_t *memEnd = reinterpret_cast<uintptr_t *>(cl + 0x38);

        if (!*cmdLink || !*memTop || *memEnd <= *memTop) return false;
        const uintptr_t aligned = (*memTop + 7ULL) & ~7ULL;
        const uintptr_t nextTop = aligned + sizeof(FRHICommandPreSlateCopy);
        if (nextTop > *memEnd) return false;

        *memTop = nextTop;
        auto *cmd = reinterpret_cast<FRHICommandPreSlateCopy *>(aligned);
        cmd->VTable = g_PreSlateVTable;
        cmd->Next = nullptr;
        cmd->TargetTex = targetTex;
        cmd->Epoch = g_ResizeEpoch.load(std::memory_order_acquire);

        ++(*numCmds);
        **cmdLink = cmd;
        *cmdLink = &cmd->Next;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool TryFindSeparateSceneRT(void *targetRhi, int32_t firstIdx, const TArrayBatchView *batches)
{
    __try
    {
        if (!batches || !batches->Data || batches->Num <= 0) return false;

        ID3D11Texture2D *fbTex = nullptr;
        ID3D11ShaderResourceView *fbSRV = nullptr;
        uint32_t fbW = 0, fbH = 0;

        for (int step = 0, idx = firstIdx; step < 32 && idx >= 0 && idx < batches->Num; ++step)
        {
            const uint8_t *batch = batches->Data + static_cast<size_t>(idx) * 0x80;
            void *shaderRes = *reinterpret_cast<void *const *>(batch + 0x30);
            idx = *reinterpret_cast<const int32_t *>(batch + 0x6C);

            if (!shaderRes) continue;
            void **vtbl = *reinterpret_cast<void ***>(shaderRes);
            if (!vtbl || !vtbl[2]) continue;

            if (reinterpret_cast<uint32_t(__fastcall *)(void *)>(vtbl[2])(shaderRes) != 0) continue;

            void *sceneRhi = *reinterpret_cast<void **>(reinterpret_cast<uintptr_t>(shaderRes) + 0x08);
            if (!sceneRhi || sceneRhi == targetRhi) continue;
            if (!ExtractD3D11Texture(sceneRhi, true, g_SceneCache)) continue;

            if (g_SceneCache.D3DTex == g_TargetCache.D3DTex ||
                !(g_SceneCache.BindFlags & D3D11_BIND_RENDER_TARGET) ||
                g_SceneCache.Format == DXGI_FORMAT_A8_UNORM ||
                g_SceneCache.Format == DXGI_FORMAT_R8_UNORM)
                continue;

            const int dw = static_cast<int>(g_SceneCache.Width) - static_cast<int>(g_TargetCache.Width);
            const int dh = static_cast<int>(g_SceneCache.Height) - static_cast<int>(g_TargetCache.Height);
            if (dw >= -4 && dw <= 4 && dh >= -4 && dh <= 4)
            {
                StreamerOverlay::UpdateScene3DSRV(g_SceneCache.D3DTex, g_SceneCache.D3DSRV, g_SceneCache.Width, g_SceneCache.Height);
                return true;
            }
            if (!fbSRV && g_SceneCache.Width >= g_TargetCache.Width / 3 && g_SceneCache.Height >= g_TargetCache.Height / 3)
            {
                fbTex = g_SceneCache.D3DTex;
                fbSRV = g_SceneCache.D3DSRV;
                fbW = g_SceneCache.Width;
                fbH = g_SceneCache.Height;
            }
        }

        if (fbTex && fbSRV)
        {
            StreamerOverlay::UpdateScene3DSRV(fbTex, fbSRV, fbW, fbH);
            return true;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static void *ResolveTargetRHITex(void *slateBackBuf, void *colorTargetRef)
{
    __try
    {
        void *rhi = colorTargetRef ? *reinterpret_cast<void **>(colorTargetRef) : nullptr;
        if (!rhi && slateBackBuf)
        {
            void **vt = *reinterpret_cast<void ***>(slateBackBuf);
            if (vt && vt[1])
            {
                void **ref = reinterpret_cast<void **(__fastcall *)(void *)>(vt[1])(slateBackBuf);
                if (ref) rhi = *ref;
            }
        }
        return rhi;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static void __fastcall Hook_DrawElements(
    void *policy, void *rhiCmdList, void *slateBackBuf, void *colorTargetRef,
    void *postProcRef, int32_t firstBatchIdx, const TArrayBatchView *batches, const void *params)
{
    if (g_Config.Enabled)
    {
        void *targetRhi = ResolveTargetRHITex(slateBackBuf, colorTargetRef);
        if (targetRhi && ExtractD3D11Texture(targetRhi, false, g_TargetCache) &&
            g_TargetCache.Width >= 320 && g_TargetCache.Height >= 200)
        {

            const uint32_t mw = g_MainVpW.load(std::memory_order_acquire);
            const uint32_t mh = g_MainVpH.load(std::memory_order_acquire);
            const int dw = static_cast<int>(g_TargetCache.Width) - static_cast<int>(mw);
            const int dh = static_cast<int>(g_TargetCache.Height) - static_cast<int>(mh);

            if (!mw || !mh || (dw >= -4 && dw <= 4 && dh >= -4 && dh <= 4))
            {
                if (TryFindSeparateSceneRT(targetRhi, firstBatchIdx, batches))
                {
                    g_HasSeparateSceneRT.store(true, std::memory_order_release);
                }
                else if (!g_HasSeparateSceneRT.load(std::memory_order_acquire))
                {
                    const uint64_t lastTick = g_LastLocalTickMs.load(std::memory_order_acquire);
                    const bool inWorld = (lastTick != 0 && (GetTickCount64() - lastTick) < 2500);
                    const bool mapHidden = (g_IsMapOpen.load(std::memory_order_acquire) && g_HideFromStream.load(std::memory_order_acquire)) ||
                                           (g_CloseTailFrames.load(std::memory_order_acquire) > 0);
                    if (inWorld && (mapHidden || !g_PrimedDirectCopy.load(std::memory_order_acquire)))
                    {
                        if (EnqueuePreSlateCopy(rhiCmdList, g_TargetCache.D3DTex))
                        {
                            g_PrimedDirectCopy.store(true, std::memory_order_release);
                        }
                    }
                }
            }
        }
    }

    Orig_DrawElements(policy, rhiCmdList, slateBackBuf, colorTargetRef, postProcRef, firstBatchIdx, batches, params);
}

// Fullscreen Promotion & Viewport Resize Handling

#ifndef EDS_RAWMODE
#define EDS_RAWMODE 0x00000002
#endif

static SRWLOCK g_DisplayMutex = SRWLOCK_INIT;
static bool g_CustomDisplayModeActive = false;
static wchar_t g_CustomDisplayDevice[32] = {};
static uint32_t g_OrigDesktopW = 0;
static uint32_t g_OrigDesktopH = 0;
static uint32_t g_OrigDesktopHz = 0;
static std::atomic<bool> g_PromotedFullscreen{false};
static uint32_t g_PromotedW = 0;
static uint32_t g_PromotedH = 0;
static RECT g_PromotedMonRect = {};

static void RestoreCustomDisplayMode(HWND hwnd = nullptr)
{
    ScopedSRWLock lock(g_DisplayMutex);
    if (!g_CustomDisplayModeActive) return;
    if (hwnd && IsWindow(hwnd) && GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) return;

    g_InDisplaySwitch.store(true, std::memory_order_release);
    ChangeDisplaySettingsExW(g_CustomDisplayDevice[0] ? g_CustomDisplayDevice : nullptr, nullptr, nullptr, 0, nullptr);
    g_InDisplaySwitch.store(false, std::memory_order_release);

    g_CustomDisplayModeActive = false;
    g_CustomDisplayDevice[0] = L'\0';
}

static bool FindBestDisplayMode(const wchar_t *deviceName, uint32_t sizeX, uint32_t sizeY, uint32_t preferHz, DEVMODEW &outDm)
{
    const DWORD passes[2] = {0, EDS_RAWMODE};
    bool found = false;
    int bestScore = -1;

    for (DWORD flags : passes)
    {
        DEVMODEW dm = {};
        dm.dmSize = sizeof(dm);

        for (DWORD idx = 0; EnumDisplaySettingsExW(deviceName, idx, &dm, flags); ++idx)
        {
            if (dm.dmPelsWidth != sizeX || dm.dmPelsHeight != sizeY || dm.dmBitsPerPel < 32) continue;

            int score = static_cast<int>(dm.dmDisplayFrequency);
            if (!(dm.dmFields & DM_DISPLAYFIXEDOUTPUT) || dm.dmDisplayFixedOutput == DMDFO_DEFAULT)
            {
                score += 100000;
            }
            if (preferHz && dm.dmDisplayFrequency == preferHz)
            {
                score += 10000;
            }

            if (score > bestScore)
            {
                bestScore = score;
                outDm = dm;
                found = true;
            }
        }

        if (found) return true;
    }

    return false;
}

static bool PromoteFullscreenToBorderless(HWND hwnd, uint32_t sizeX, uint32_t sizeY, RECT &outMonRect)
{
    if (!hwnd || !sizeX || !sizeY) return false;
    if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) return false;

    EnsureWndProcHooked(hwnd);

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;

    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    DEVMODEW curDm = {};
    curDm.dmSize = sizeof(curDm);
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &curDm)) return false;

    ScopedSRWLock lock(g_DisplayMutex);

    if (!g_CustomDisplayModeActive)
    {
        g_OrigDesktopW = curDm.dmPelsWidth;
        g_OrigDesktopH = curDm.dmPelsHeight;
        g_OrigDesktopHz = curDm.dmDisplayFrequency;
    }
    else if (sizeX == g_OrigDesktopW && sizeY == g_OrigDesktopH)
    {
        g_InDisplaySwitch.store(true, std::memory_order_release);
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
        g_InDisplaySwitch.store(false, std::memory_order_release);
        g_CustomDisplayModeActive = false;
        g_CustomDisplayDevice[0] = L'\0';
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &curDm);
    }

    if (curDm.dmPelsWidth != sizeX || curDm.dmPelsHeight != sizeY)
    {
        DEVMODEW targetDm = {};
        const uint32_t preferHz = g_OrigDesktopHz ? g_OrigDesktopHz : curDm.dmDisplayFrequency;
        if (!FindBestDisplayMode(mi.szDevice, sizeX, sizeY, preferHz, targetDm)) return false;

        g_InDisplaySwitch.store(true, std::memory_order_release);
        LONG cds = ChangeDisplaySettingsExW(mi.szDevice, &targetDm, nullptr, CDS_FULLSCREEN, nullptr);
        g_InDisplaySwitch.store(false, std::memory_order_release);
        if (cds != DISP_CHANGE_SUCCESSFUL) return false;

        g_CustomDisplayModeActive = true;
        wcscpy_s(g_CustomDisplayDevice, mi.szDevice);
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &curDm);
    }

    outMonRect = {curDm.dmPosition.x, curDm.dmPosition.y,
                  curDm.dmPosition.x + static_cast<LONG>(sizeX),
                  curDm.dmPosition.y + static_cast<LONG>(sizeY)};

    g_PromotedMonRect = outMonRect;
    g_PromotedW = sizeX;
    g_PromotedH = sizeY;
    g_PromotedFullscreen.store(true, std::memory_order_release);
    return true;
}

static void ApplyBorderlessFullscreenWindow(HWND hwnd, const RECT &monRc)
{
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return;

    static thread_local bool s_InAdjust = false;
    if (s_InAdjust) return;
    s_InAdjust = true;

    const bool sameThread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
    bool styleChanged = false;
    bool clearTopmost = false;

    if (sameThread)
    {
        LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        LONG_PTR cleanStyle = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME | WS_SYSMENU | WS_MAXIMIZEBOX | WS_MINIMIZEBOX)) | WS_POPUP;
        if (cleanStyle != style)
        {
            SetWindowLongPtrW(hwnd, GWL_STYLE, cleanStyle);
            styleChanged = true;
        }

        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (exStyle & WS_EX_TOPMOST) clearTopmost = true;
    }

    RECT curRc = {};
    RECT cliRc = {};
    GetWindowRect(hwnd, &curRc);
    GetClientRect(hwnd, &cliRc);

    const LONG targetW = monRc.right - monRc.left;
    const LONG targetH = monRc.bottom - monRc.top;

    if (styleChanged || clearTopmost ||
        curRc.left != monRc.left || curRc.top != monRc.top ||
        curRc.right != monRc.right || curRc.bottom != monRc.bottom ||
        (cliRc.right - cliRc.left) != targetW || (cliRc.bottom - cliRc.top) != targetH)
    {
        UINT flags = SWP_NOOWNERZORDER | SWP_NOACTIVATE;
        if (!clearTopmost) flags |= SWP_NOZORDER;
        if (styleChanged) flags |= SWP_FRAMECHANGED;
        if (!sameThread) flags |= SWP_ASYNCWINDOWPOS;

        SetWindowPos(hwnd, clearTopmost ? HWND_NOTOPMOST : nullptr,
                     monRc.left, monRc.top, targetW, targetH, flags);
    }

    s_InAdjust = false;
}

static HWND ReadViewportHwnd(void *vpPtr)
{
    __try
    {
        return vpPtr ? *reinterpret_cast<HWND *>(reinterpret_cast<uintptr_t>(vpPtr) + 0x40) : nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static void *__fastcall Hook_ViewportCtor(
    void *viewport, void *d3dRhi, HWND hwnd, uint32_t sizeX, uint32_t sizeY, bool isFullscreen, uint32_t pixelFormat)
{
    RECT monRc = {};
    bool promoted = false;

    if (g_Config.Enabled)
    {
        if (isFullscreen && PromoteFullscreenToBorderless(hwnd, sizeX, sizeY, monRc))
        {
            isFullscreen = false;
            promoted = true;
        }
        else if (!isFullscreen)
        {
            g_PromotedFullscreen.store(false, std::memory_order_release);
            RestoreCustomDisplayMode(hwnd);
        }
    }

    void *result = Orig_ViewportCtor(viewport, d3dRhi, hwnd, sizeX, sizeY, isFullscreen, pixelFormat);

    if (promoted)
    {
        ApplyBorderlessFullscreenWindow(hwnd, monRc);
    }

    return result;
}

static void __fastcall Hook_ResizeViewport(
    void *viewport, uint32_t sizeX, uint32_t sizeY, bool isFullscreen, uint32_t pixelFormat)
{
    // Release any held D3D11 views/resources before SwapChain->ResizeBuffers runs
    g_ResizeEpoch.fetch_add(1, std::memory_order_acq_rel);
    g_PrimedDirectCopy.store(false, std::memory_order_release);
    g_SceneCache = {};
    g_TargetCache = {};
    StreamerOverlay::OnBeforeResize();

    HWND hwnd = ReadViewportHwnd(viewport);
    RECT monRc = {};
    bool promoted = false;

    if (g_Config.Enabled)
    {
        if (isFullscreen && PromoteFullscreenToBorderless(hwnd, sizeX, sizeY, monRc))
        {
            isFullscreen = false;
            promoted = true;
        }
        else if (!isFullscreen)
        {
            g_PromotedFullscreen.store(false, std::memory_order_release);
            RestoreCustomDisplayMode(hwnd);
        }
    }

    Orig_ResizeViewport(viewport, sizeX, sizeY, isFullscreen, pixelFormat);

    if (promoted)
    {
        ApplyBorderlessFullscreenWindow(hwnd, monRc);
    }
}

static bool ReadViewportSwapChain(void *vpPtr, HWND *outHwnd, uint32_t *outW, uint32_t *outH, bool *outFS, IDXGISwapChain **outSC)
{
    __try
    {
        if (!vpPtr) return false;
        const uintptr_t vp = reinterpret_cast<uintptr_t>(vpPtr);
        IDXGISwapChain *sc = *reinterpret_cast<IDXGISwapChain **>(vp + 0x68);
        if (!sc)
            return false;

        HWND hwnd = *reinterpret_cast<HWND *>(vp + 0x40);
        uint32_t w = *reinterpret_cast<uint32_t *>(vp + 0x4C);
        uint32_t h = *reinterpret_cast<uint32_t *>(vp + 0x50);
        bool isFS = (*reinterpret_cast<uint8_t *>(vp + 0x58) & 1) != 0;

        DXGI_SWAP_CHAIN_DESC sd = {};
        if (SUCCEEDED(sc->GetDesc(&sd)))
        {
            if (sd.OutputWindow) hwnd = sd.OutputWindow;
            if (sd.BufferDesc.Width) w = sd.BufferDesc.Width;
            if (sd.BufferDesc.Height) h = sd.BufferDesc.Height;
            if (!sd.Windowed) isFS = true;
        }

        *outHwnd = hwnd;
        *outW = w;
        *outH = h;
        *outFS = isFS;
        *outSC = sc;

        return hwnd != nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool g_WarnedFullscreen = false;

static bool __fastcall Hook_PresentChecked(void *viewport, int32_t syncInterval)
{
    HWND hwnd = nullptr;
    uint32_t w = 0, h = 0;
    bool isFS = false;
    IDXGISwapChain *sc = nullptr;

    if (g_Config.Enabled && ReadViewportSwapChain(viewport, &hwnd, &w, &h, &isFS, &sc) && w >= 320 && h >= 200)
    {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void **>(dev.GetAddressOf()))) && dev)
        {
            dev->GetImmediateContext(ctx.GetAddressOf());
        }

        HWND mainHwnd = g_GameHwnd.load(std::memory_order_acquire);
        if (!mainHwnd || !IsWindow(mainHwnd))
        {
            g_GameHwnd.store(hwnd, std::memory_order_release);
            mainHwnd = hwnd;
        }

        if (hwnd == mainHwnd && dev && ctx)
        {
            g_MainVpW.store(w, std::memory_order_release);
            g_MainVpH.store(h, std::memory_order_release);

            if (!isFS && g_PromotedFullscreen.load(std::memory_order_acquire) && !IsIconic(hwnd))
            {
                static uint64_t s_LastSnapCheckMs = 0;
                const uint64_t nowMs = GetTickCount64();
                if (nowMs - s_LastSnapCheckMs > 500)
                {
                    s_LastSnapCheckMs = nowMs;
                    RECT crc = {};
                    if (GetClientRect(hwnd, &crc) &&
                        (crc.right - crc.left != static_cast<LONG>(g_PromotedW) ||
                         crc.bottom - crc.top != static_cast<LONG>(g_PromotedH)))
                    {
                        ApplyBorderlessFullscreenWindow(hwnd, g_PromotedMonRect);
                    }
                }
            }

            if (isFS && !g_WarnedFullscreen)
            {
                g_WarnedFullscreen = true;
                LogMsg("[StreamerMode] WARNING: Unpromoted Exclusive Fullscreen active (%ux%u).", w, h);
            }

            const uint64_t lastTick = g_LastLocalTickMs.load(std::memory_order_acquire);
            const bool inWorld = (lastTick != 0 && (GetTickCount64() - lastTick) < 2500);
            bool activeHide = g_IsMapOpen.load(std::memory_order_acquire) && g_HideFromStream.load(std::memory_order_acquire);
            if (!activeHide)
            {
                uint32_t tail = g_CloseTailFrames.load(std::memory_order_acquire);
                while (tail > 0 && !g_CloseTailFrames.compare_exchange_weak(tail, tail - 1, std::memory_order_acq_rel))
                {
                }
                if (tail > 0) activeHide = true;
            }
            const bool shouldHide = !isFS && inWorld && activeHide;

            StreamerOverlay::OnBeforePresent(hwnd, dev.Get(), ctx.Get(), sc, w, h, shouldHide);
        }
    }

    return Orig_PresentChecked(viewport, syncInterval);
}

// Initialization

static void ExtractSimScreenOffset(uintptr_t onToggleMapAddr)
{
    const uint8_t *code = reinterpret_cast<const uint8_t *>(onToggleMapAddr);
    for (size_t i = 0; i < 96; ++i)
    {
        if (code[i] == 0x8B && code[i + 1] == 0x83 && code[i + 6] == 0x83 && code[i + 7] == 0xF8 && code[i + 8] == 0x15)
        {
            uint32_t off = *reinterpret_cast<const uint32_t *>(code + i + 2);
            if (off >= 0x400 && off <= 0x4000) g_OffsetSimScreen = off;
            break;
        }
    }
}

static DWORD WINAPI ModInitThread(LPVOID)
{
    LoadConfig();
    if (!g_Config.Enabled) return 0;

    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return 0;

    uintptr_t addrOnToggleMap = HookEngine::PatternScanModule(
        exe, "48 89 5C 24 08 57 48 83 EC 20 48 8B B9 48 02 00 00 48 8B D9 48 85 FF 74 2B E8 ?? ?? ?? ?? 48 8B 4F 10");

    if (!addrOnToggleMap)
    {
        if (uintptr_t inner = HookEngine::PatternScanModule(exe, "8B 83 ?? ?? 00 00 83 F8 15 77 ?? B9 05 00 20 00 0F A3 C1"))
        {
            addrOnToggleMap = inner - 0x44;
        }
    }

    uintptr_t addrToggleMap = HookEngine::PatternScanModule(
        exe, "40 53 55 57 48 83 EC 50 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 48 48 8B 99 48 02 00 00 0F B6 EA");

    uintptr_t addrPlayerTick = HookEngine::PatternScanModule(
        exe, "48 89 5C 24 08 57 48 83 EC 30 48 8B B9 48 02 00 00 48 8B D9 0F 29 74 24 20 0F 28 F1 48 85 FF 74 7C");

    uintptr_t addrDrawElements = HookEngine::PatternScanModule(
        exe, "4C 8B DC 55 49 8D AB 48 F5 FF FF 48 81 EC B0 0B 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 D0 09 00 00");

    uintptr_t addrPresentChecked = HookEngine::PatternScanModule(
        exe, "48 89 5C 24 18 48 89 74 24 20 57 48 81 EC A0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 90 00 00 00 48 8B F9 89 54 24 30 48 8B 89 C0 00 00 00");

    uintptr_t addrViewportCtor = HookEngine::PatternScanModule(
        exe, "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 28 48 8B D9 48 8D 05 ?? ?? ?? ?? 48 89 01 4C 8B EA 33 C9 48 8D 05 ?? ?? ?? ?? 89 4B 08 4C 8D A3 88 00 00 00");

    uintptr_t addrResizeViewport = HookEngine::PatternScanModule(
        exe, "4C 8B DC 57 48 81 EC A0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 70 49 89 5B 10 48 8B D9 48 8B 49 18 49 89 6B 18 48 83 C1 18");

    if (!addrOnToggleMap || !addrToggleMap || !addrPlayerTick || !addrDrawElements || !addrPresentChecked)
    {
        LogMsg("[StreamerMode] ERROR: Required Foxhole signatures not found (game update mismatch).");
        return 1;
    }

    ExtractSimScreenOffset(addrOnToggleMap);

    if (!HookEngine::InstallHook(reinterpret_cast<void *>(addrToggleMap), reinterpret_cast<void *>(&Hook_ToggleMap), reinterpret_cast<void **>(&Orig_ToggleMap)) ||
        !HookEngine::InstallHook(reinterpret_cast<void *>(addrPlayerTick), reinterpret_cast<void *>(&Hook_PlayerTick), reinterpret_cast<void **>(&Orig_PlayerTick)) ||
        !HookEngine::InstallHook(reinterpret_cast<void *>(addrDrawElements), reinterpret_cast<void *>(&Hook_DrawElements), reinterpret_cast<void **>(&Orig_DrawElements)) ||
        !HookEngine::InstallHook(reinterpret_cast<void *>(addrPresentChecked), reinterpret_cast<void *>(&Hook_PresentChecked), reinterpret_cast<void **>(&Orig_PresentChecked)))
    {
        LogMsg("[StreamerMode] ERROR: Failed to install inline hooks.");
        HookEngine::RemoveAllHooks();
        return 1;
    }

    if (addrViewportCtor)
    {
        HookEngine::InstallHook(reinterpret_cast<void *>(addrViewportCtor), reinterpret_cast<void *>(&Hook_ViewportCtor), reinterpret_cast<void **>(&Orig_ViewportCtor));
    }

    if (addrResizeViewport)
    {
        HookEngine::InstallHook(reinterpret_cast<void *>(addrResizeViewport), reinterpret_cast<void *>(&Hook_ResizeViewport), reinterpret_cast<void **>(&Orig_ResizeViewport));
    }

    LogMsg("[StreamerMode] Ready! [MapKey] = Map hidden from stream | [Modifier+MapKey] = Map visible on stream");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_SelfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        if (HANDLE h = CreateThread(nullptr, 0, ModInitThread, nullptr, 0, nullptr)) CloseHandle(h);
    }
    else if (reason == DLL_PROCESS_DETACH && reserved == nullptr)
    {
        if (g_HookedHwnd && g_OrigWndProc && IsWindow(g_HookedHwnd))
        {
            SetWindowLongPtrW(g_HookedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_OrigWndProc));
        }

        HookEngine::RemoveAllHooks();
        StreamerOverlay::Shutdown();
        RestoreCustomDisplayMode();
        if (g_ConsoleOut != INVALID_HANDLE_VALUE)
        {
            CloseHandle(g_ConsoleOut);
            g_ConsoleOut = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
}
