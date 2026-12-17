#include "overlay.h"
#include <dcomp.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <atomic>
#include <string.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

using Microsoft::WRL::ComPtr;

namespace StreamerOverlay
{

static void (*g_Log)(const char *fmt, ...) = nullptr;
#define LOG_ERR(fmt, ...)              \
do                                 \
{                                  \
    if (g_Log)                     \
        g_Log(fmt, ##__VA_ARGS__); \
} while (0)

void SetLogCallback(void (*logFn)(const char *fmt, ...))
{
    g_Log = logFn;
}

using FnDCompositionCreateDevice = HRESULT(WINAPI *)(IDXGIDevice *, REFIID, void **);
using FnD3DCompile = HRESULT(WINAPI *)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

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

// Clean 3D / base scene texture state
static SRWLOCK g_SceneMutex = SRWLOCK_INIT;
static ComPtr<ID3D11Resource> g_Scene3DRes;
static ComPtr<ID3D11ShaderResourceView> g_Scene3DSRV;

// Pre-Slate GPU copy buffer (used when UE4 renders directly to BackBuffer)
static SRWLOCK g_PreSlateMutex = SRWLOCK_INIT;
static ComPtr<ID3D11Texture2D> g_PreSlateTex;
static ComPtr<ID3D11ShaderResourceView> g_PreSlateSRV;
static uint32_t g_PreSlateW = 0;
static uint32_t g_PreSlateH = 0;
static DXGI_FORMAT g_PreSlateFmt = DXGI_FORMAT_UNKNOWN;

// Overlay Win32 thread state
static HANDLE g_WindowThread = nullptr;
static HANDLE g_WakeEvent = nullptr;
static HANDLE g_ReadyEvent = nullptr;
static std::atomic<bool> g_StopThread{false};
static std::atomic<HWND> g_GameHwnd{nullptr};
static std::atomic<HWND> g_OverlayHwnd{nullptr};
static std::atomic<bool> g_WantVisible{false};
static std::atomic<bool> g_IsVisible{false};
static std::atomic<bool> g_AffinityOk{false};

// Direct3D 11 & DirectComposition resources
static ID3D11Device *g_BoundDevice = nullptr;
static ComPtr<IDXGIFactory2> g_DxgiFactory2;
static ComPtr<IDXGISwapChain1> g_OverlaySwapChain;
static ComPtr<IDCompositionDevice> g_DCompDevice;
static ComPtr<IDCompositionTarget> g_DCompTarget;
static ComPtr<IDCompositionVisual> g_DCompVisual;

static ComPtr<ID3D11VertexShader> g_BlitVS;
static ComPtr<ID3D11PixelShader> g_BlitPS;
static ComPtr<ID3D11SamplerState> g_LinearSampler;
static ComPtr<ID3D11BlendState> g_OpaqueBlend;
static ComPtr<ID3D11RasterizerState> g_NoCullRS;
static ComPtr<ID3D11DepthStencilState> g_NoDepthDSS;

static uint32_t g_OverlayW = 0;
static uint32_t g_OverlayH = 0;
static bool g_OverlayActive = false;
static bool g_LoggedErrThisOpen = false;

static const char *kBlitHLSL = R"(
void VSMain(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
uv = float2((id << 1) & 2, id & 2);
pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
Texture2D SrcTex : register(t0);
SamplerState SrcSamp : register(s0);
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
return float4(SrcTex.SampleLevel(SrcSamp, uv, 0).rgb, 1.0);
}
)";

static DXGI_FORMAT ResolveColorFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}

// Click-Through Capture-Excluded Overlay Window Thread

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static bool GetClientScreenRect(HWND hwnd, RECT &out)
{
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return false;

    RECT rc = {};
    if (!GetClientRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) return false;

    POINT pt = {0, 0};
    if (!ClientToScreen(hwnd, &pt)) return false;
    
    out = {pt.x, pt.y, pt.x + (rc.right - rc.left), pt.y + (rc.bottom - rc.top)};
    return true;
}

static DWORD WINAPI OverlayWindowThread(LPVOID)
{
    const wchar_t *kClass = L"FoxholeStreamerModeOverlayClass";
    WNDCLASSEXW wc = {sizeof(wc), CS_HREDRAW | CS_VREDRAW, OverlayWndProc, 0, 0,
                        GetModuleHandleW(nullptr), nullptr, nullptr, nullptr, nullptr, kClass, nullptr};
    RegisterClassExW(&wc);

    RECT initRc = {0, 0, 1280, 720};
    GetClientScreenRect(g_GameHwnd.load(std::memory_order_acquire), initRc);

    const DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
                            WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;

    HWND hwnd = CreateWindowExW(exStyle, kClass, L"Foxhole Streamer Overlay", WS_POPUP,
                                initRc.left, initRc.top, initRc.right - initRc.left, initRc.bottom - initRc.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) // Unowned popup
    {
        LOG_ERR("[StreamerMode] ERROR: CreateWindowExW failed (%lu)", GetLastError());
        SetEvent(g_ReadyEvent);
        return 1;
    }

    BOOL noAnim = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &noAnim, sizeof(noAnim));

    if (SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) ||
        SetWindowDisplayAffinity(hwnd, WDA_MONITOR))
    {
        g_AffinityOk.store(true, std::memory_order_release);
    }
    else
    {
        LOG_ERR("[StreamerMode] ERROR: SetWindowDisplayAffinity failed (%lu)", GetLastError());
    }

    g_OverlayHwnd.store(hwnd, std::memory_order_release);
    SetEvent(g_ReadyEvent);

    RECT lastRc = {};
    bool shown = false;
    bool topmost = true;

    while (!g_StopThread.load(std::memory_order_acquire))
    {
        DWORD waitRes = MsgWaitForMultipleObjects(1, &g_WakeEvent, FALSE, shown ? 15 : 200, QS_ALLINPUT);

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                g_StopThread.store(true, std::memory_order_release);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_StopThread.load(std::memory_order_acquire))
            break;

        HWND game = g_GameHwnd.load(std::memory_order_acquire);
        RECT rc = {};
        bool wantVis = g_WantVisible.load(std::memory_order_acquire) && GetClientScreenRect(game, rc);

        if (wantVis)
        {
            bool isFg = (GetForegroundWindow() == game);
            bool moved = (memcmp(&rc, &lastRc, sizeof(RECT)) != 0);
            bool lostTopmost = isFg && shown && ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
            bool zDiff = (isFg != topmost) || lostTopmost;

            if (!shown || moved || zDiff)
            {
                UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                                (moved ? 0 : (SWP_NOMOVE | SWP_NOSIZE)) |
                                (shown ? 0 : SWP_SHOWWINDOW);

                if (isFg)
                {
                    if (!zDiff && shown) flags |= SWP_NOZORDER;
                    SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, flags);
                }
                else
                {
                    if (topmost)
                    {
                        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                    }

                    HWND above = GetWindow(game, GW_HWNDPREV);
                    if (above == hwnd) above = GetWindow(hwnd, GW_HWNDPREV);
                    SetWindowPos(hwnd, above ? above : HWND_TOP, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, flags);
                }

                lastRc = rc;
                topmost = isFg;
                shown = true;
                g_IsVisible.store(true, std::memory_order_release);
                SetEvent(g_ReadyEvent);
            }
        }
        else if (shown)
        {
            ShowWindow(hwnd, SW_HIDE);
            shown = false;
            g_IsVisible.store(false, std::memory_order_release);
            SetEvent(g_ReadyEvent);
        }
        else if (waitRes == WAIT_OBJECT_0)
        {
            SetEvent(g_ReadyEvent);
        }
    }

    DestroyWindow(hwnd);
    g_OverlayHwnd.store(nullptr, std::memory_order_release);
    g_IsVisible.store(false, std::memory_order_release);
    UnregisterClassW(kClass, wc.hInstance);
    return 0;
}

static bool EnsureOverlayWindow(HWND gameHwnd)
{
    g_GameHwnd.store(gameHwnd, std::memory_order_release);
    if (!g_WindowThread)
    {
        g_WakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_ReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_StopThread.store(false, std::memory_order_release);
        g_WindowThread = CreateThread(nullptr, 0, OverlayWindowThread, nullptr, 0, nullptr);
        if (!g_WindowThread) return false;
        WaitForSingleObject(g_ReadyEvent, 2000);
    }
    return g_OverlayHwnd.load(std::memory_order_acquire) != nullptr &&
            g_AffinityOk.load(std::memory_order_acquire);
}

static void SetWindowVisibleSync(bool visible)
{
    if (g_WantVisible.load(std::memory_order_acquire) == visible &&
        g_IsVisible.load(std::memory_order_acquire) == visible) return;

    g_WantVisible.store(visible, std::memory_order_release);
    if (g_WakeEvent && g_ReadyEvent)
    {
        ResetEvent(g_ReadyEvent);
        SetEvent(g_WakeEvent);
        WaitForSingleObject(g_ReadyEvent, 50);
    }
}

// Direct3D 11 & DirectComposition Pipeline

static void ReleaseD3DResources()
{
    if (g_DCompVisual) g_DCompVisual->SetContent(nullptr);
    if (g_DCompTarget) g_DCompTarget->SetRoot(nullptr);
    if (g_DCompDevice) g_DCompDevice->Commit();

    {
        ScopedSRWLock lock(g_PreSlateMutex);
        g_PreSlateSRV.Reset();
        g_PreSlateTex.Reset();
        g_PreSlateW = g_PreSlateH = 0;
        g_PreSlateFmt = DXGI_FORMAT_UNKNOWN;
    }

    g_OverlaySwapChain.Reset();
    g_DCompVisual.Reset();
    g_DCompTarget.Reset();
    g_DCompDevice.Reset();
    g_DxgiFactory2.Reset();
    g_BlitVS.Reset();
    g_BlitPS.Reset();
    g_LinearSampler.Reset();
    g_OpaqueBlend.Reset();
    g_NoCullRS.Reset();
    g_NoDepthDSS.Reset();

    g_BoundDevice = nullptr;
    g_OverlayW = g_OverlayH = 0;
    g_OverlayActive = false;
}

static bool InitD3DPipeline(ID3D11Device *dev)
{
    if (g_BlitVS && g_BlitPS) return true;

    HMODULE compiler = GetModuleHandleW(L"d3dcompiler_47.dll");
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler) return false;

    auto pCompile = reinterpret_cast<FnD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
    if (!pCompile) return false;

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(pCompile(kBlitHLSL, strlen(kBlitHLSL), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob)))
    {
        return false;
    }
    if (FAILED(pCompile(kBlitHLSL, strlen(kBlitHLSL), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob)))
    {
        return false;
    }

    if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_BlitVS)) ||
        FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_BlitPS)))
        return false;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateSamplerState(&sd, &g_LinearSampler)))
        return false;

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bd, &g_OpaqueBlend))) return false;

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &g_NoCullRS))) return false;

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    return SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_NoDepthDSS));
}

static bool EnsureOverlaySwapChain(HWND overlayHwnd, ID3D11Device *dev, uint32_t w, uint32_t h)
{
    if (!w || !h) return false;
    if (g_BoundDevice && g_BoundDevice != dev) ReleaseD3DResources();
    g_BoundDevice = dev;

    if (!InitD3DPipeline(dev)) return false;

    if (!g_OverlaySwapChain)
    {
        HMODULE dcomp = GetModuleHandleW(L"dcomp.dll");
        if (!dcomp) dcomp = LoadLibraryW(L"dcomp.dll");
        if (!dcomp) return false;

        auto pDCompCreate = reinterpret_cast<FnDCompositionCreateDevice>(GetProcAddress(dcomp, "DCompositionCreateDevice"));
        if (!pDCompCreate) return false;

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), &dxgiDev)) ||
            FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), &g_DxgiFactory2)))
            return false;

        DXGI_SWAP_CHAIN_DESC1 scd = {};
        scd.Width = w;
        scd.Height = h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(g_DxgiFactory2->CreateSwapChainForComposition(dev, &scd, nullptr, &g_OverlaySwapChain)) ||
            FAILED(pDCompCreate(dxgiDev.Get(), __uuidof(IDCompositionDevice), &g_DCompDevice)) ||
            FAILED(g_DCompDevice->CreateTargetForHwnd(overlayHwnd, TRUE, &g_DCompTarget)) ||
            FAILED(g_DCompDevice->CreateVisual(&g_DCompVisual)))
        {
            ReleaseD3DResources();
            return false;
        }

        g_DCompVisual->SetContent(g_OverlaySwapChain.Get());
        g_DCompTarget->SetRoot(g_DCompVisual.Get());
        g_DCompDevice->Commit();
        g_OverlayW = w;
        g_OverlayH = h;
    }
    else if (g_OverlayW != w || g_OverlayH != h)
    {
        if (FAILED(g_OverlaySwapChain->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) return false;

        g_OverlayW = w;
        g_OverlayH = h;
    }
    return true;
}

struct ScopedD3D11State
{
    ID3D11DeviceContext *ctx;
    ID3D11RenderTargetView *rtvs[2] = {};
    ID3D11DepthStencilView *dsv = nullptr;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11RasterizerState *rs = nullptr;
    ID3D11BlendState *bs = nullptr;
    FLOAT bf[4] = {};
    UINT mask = 0;
    ID3D11DepthStencilState *dss = nullptr;
    UINT stencilRef = 0;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout *il = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11GeometryShader *gs = nullptr;
    ID3D11ShaderResourceView *srv0 = nullptr;
    ID3D11SamplerState *samp0 = nullptr;

    explicit ScopedD3D11State(ID3D11DeviceContext *c) : ctx(c)
    {
        ctx->OMGetRenderTargets(2, rtvs, &dsv);
        ctx->RSGetViewports(&numVps, vps);
        ctx->RSGetScissorRects(&numScissors, scissors);
        ctx->RSGetState(&rs);
        ctx->OMGetBlendState(&bs, bf, &mask);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->IAGetInputLayout(&il);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->PSGetShaderResources(0, 1, &srv0);
        ctx->PSGetSamplers(0, 1, &samp0);
    }

    ~ScopedD3D11State()
    {
        ctx->OMSetRenderTargets(2, rtvs, dsv);
        ctx->RSSetViewports(numVps, vps);
        ctx->RSSetScissorRects(numScissors, scissors);
        ctx->RSSetState(rs);
        ctx->OMSetBlendState(bs, bf, mask);
        ctx->OMSetDepthStencilState(dss, stencilRef);
        ctx->IASetPrimitiveTopology(topo);
        ctx->IASetInputLayout(il);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv0);
        ctx->PSSetSamplers(0, 1, &samp0);

        for (auto *p : rtvs)
        {
            if (p) p->Release();
        }

        if (dsv) dsv->Release();
        if (rs) rs->Release();
        if (bs) bs->Release();
        if (dss) dss->Release();
        if (il) il->Release();
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (gs) gs->Release();
        if (srv0) srv0->Release();
        if (samp0) samp0->Release();
    }
};

static void BlitTexture(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *dstRTV, ID3D11ShaderResourceView *srcSRV, uint32_t w, uint32_t h)
{
    ID3D11ShaderResourceView *nullSRV = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSRV);
    ctx->OMSetRenderTargets(1, &dstRTV, nullptr);

    D3D11_VIEWPORT vp = {0.f, 0.f, static_cast<float>(w), static_cast<float>(h), 0.f, 1.f};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_NoCullRS.Get());

    const float bf[4] = {1.f, 1.f, 1.f, 1.f};
    ctx->OMSetBlendState(g_OpaqueBlend.Get(), bf, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(g_NoDepthDSS.Get(), 0);

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(g_BlitVS.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(g_BlitPS.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srcSRV);
    ID3D11SamplerState *samp = g_LinearSampler.Get();
    ctx->PSSetSamplers(0, 1, &samp);

    ctx->Draw(3, 0);

    ctx->PSSetShaderResources(0, 1, &nullSRV);
    ID3D11RenderTargetView *nullRTV = nullptr;
    ctx->OMSetRenderTargets(1, &nullRTV, nullptr);
}

// Public Entry Points

void UpdateScene3DSRV(ID3D11Resource *sceneResource, ID3D11ShaderResourceView *sceneSRV, uint32_t width, uint32_t height)
{
    if (!sceneResource || !sceneSRV || width < 320 || height < 200) return;
    ScopedSRWLock lock(g_SceneMutex);
    g_Scene3DRes = sceneResource;
    g_Scene3DSRV = sceneSRV;
}

void CapturePreSlateBackBuffer(ID3D11Texture2D *colorTargetTex)
{
    if (!colorTargetTex) return;

    D3D11_TEXTURE2D_DESC srcDesc = {};
    colorTargetTex->GetDesc(&srcDesc);
    if (srcDesc.Width < 320 || srcDesc.Height < 200) return;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    colorTargetTex->GetDevice(&dev);
    if (!dev) return;
    dev->GetImmediateContext(&ctx);
    if (!ctx) return;

    ComPtr<ID3D11Texture2D> dstTex;
    ComPtr<ID3D11ShaderResourceView> dstSRV;

    {
        ScopedSRWLock lock(g_PreSlateMutex);
        if (!g_PreSlateTex || !g_PreSlateSRV ||
            g_PreSlateW != srcDesc.Width || g_PreSlateH != srcDesc.Height || g_PreSlateFmt != srcDesc.Format)
        {
            g_PreSlateSRV.Reset();
            g_PreSlateTex.Reset();

            D3D11_TEXTURE2D_DESC dstDesc = {};
            dstDesc.Width = srcDesc.Width;
            dstDesc.Height = srcDesc.Height;
            dstDesc.MipLevels = 1;
            dstDesc.ArraySize = 1;
            dstDesc.Format = srcDesc.Format;
            dstDesc.SampleDesc.Count = 1;
            dstDesc.Usage = D3D11_USAGE_DEFAULT;
            dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            if (FAILED(dev->CreateTexture2D(&dstDesc, nullptr, &g_PreSlateTex))) return;

            D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
            srvd.Format = ResolveColorFormat(srcDesc.Format);
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            if (FAILED(dev->CreateShaderResourceView(g_PreSlateTex.Get(), &srvd, &g_PreSlateSRV)))
            {
                g_PreSlateTex.Reset();
                return;
            }

            g_PreSlateW = srcDesc.Width;
            g_PreSlateH = srcDesc.Height;
            g_PreSlateFmt = srcDesc.Format;
        }

        dstTex = g_PreSlateTex;
        dstSRV = g_PreSlateSRV;
    }

    if (srcDesc.SampleDesc.Count > 1)
    {
        ctx->ResolveSubresource(dstTex.Get(), 0, colorTargetTex, 0, ResolveColorFormat(srcDesc.Format));
    }
    else
    {
        ctx->CopyResource(dstTex.Get(), colorTargetTex);
    }

    UpdateScene3DSRV(dstTex.Get(), dstSRV.Get(), srcDesc.Width, srcDesc.Height);
}

void OnBeforeResize()
{
    {
        ScopedSRWLock lock(g_SceneMutex);
        g_Scene3DSRV.Reset();
        g_Scene3DRes.Reset();
    }

    {
        ScopedSRWLock lock(g_PreSlateMutex);
        g_PreSlateSRV.Reset();
        g_PreSlateTex.Reset();
        g_PreSlateW = g_PreSlateH = 0;
        g_PreSlateFmt = DXGI_FORMAT_UNKNOWN;
    }

    if (g_OverlayActive)
    {
        if (g_DCompTarget && g_DCompDevice)
        {
            g_DCompTarget->SetRoot(nullptr);
            g_DCompDevice->Commit();
        }
        SetWindowVisibleSync(false);
        g_OverlayActive = false;
    }
}

void OnBeforePresent(
    HWND gameHwnd,
    ID3D11Device *device,
    ID3D11DeviceContext *context,
    IDXGISwapChain *gameSwapChain,
    uint32_t viewportWidth,
    uint32_t viewportHeight,
    bool shouldHideMap)
{
    if (!shouldHideMap)
    {
        g_LoggedErrThisOpen = false;
        if (g_OverlayActive)
        {
            if (g_OverlaySwapChain && context)
            {
                ComPtr<ID3D11Texture2D> ovBuf;
                ComPtr<ID3D11RenderTargetView> ovRTV;
                if (SUCCEEDED(g_OverlaySwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), &ovBuf)) &&
                    SUCCEEDED(device->CreateRenderTargetView(ovBuf.Get(), nullptr, &ovRTV)))
                {
                    const float clear[4] = {0.f, 0.f, 0.f, 0.f};
                    context->ClearRenderTargetView(ovRTV.Get(), clear);
                    g_OverlaySwapChain->Present(0, 0);
                }
            }
            if (g_DCompTarget && g_DCompDevice)
            {
                g_DCompTarget->SetRoot(nullptr);
                g_DCompDevice->Commit();
            }
            SetWindowVisibleSync(false);
            g_OverlayActive = false;
        }
        return;
    }

    if (!gameHwnd || !device || !context || !gameSwapChain || !viewportWidth || !viewportHeight) return;

    ComPtr<ID3D11Resource> sceneRes;
    ComPtr<ID3D11ShaderResourceView> sceneSRV;
    {
        ScopedSRWLock lock(g_SceneMutex);
        sceneRes = g_Scene3DRes;
        sceneSRV = g_Scene3DSRV;
    }
    if (!sceneRes || !sceneSRV)
    {
        if (!g_LoggedErrThisOpen)
        {
            g_LoggedErrThisOpen = true;
            LOG_ERR("[StreamerMode] WARNING: 3D scene texture not captured yet.");
        }
        return;
    }

    ComPtr<ID3D11Texture2D> gameBB;
    if (FAILED(gameSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), &gameBB)) || !gameBB) return;
    if (sceneRes.Get() == static_cast<ID3D11Resource *>(gameBB.Get())) return;

    D3D11_TEXTURE2D_DESC bbDesc = {};
    gameBB->GetDesc(&bbDesc);
    const uint32_t w = bbDesc.Width ? bbDesc.Width : viewportWidth;
    const uint32_t h = bbDesc.Height ? bbDesc.Height : viewportHeight;
    const DXGI_FORMAT viewFmt = ResolveColorFormat(bbDesc.Format);

    if (!EnsureOverlayWindow(gameHwnd)) return;
    if (!EnsureOverlaySwapChain(g_OverlayHwnd.load(std::memory_order_acquire), device, w, h)) return;

    // Never cache SRV/RTV on GameBackBuffer across frames; SwapChain->ResizeBuffers requires 0 outstanding refs
    ComPtr<ID3D11ShaderResourceView> bbSRV;
    ComPtr<ID3D11RenderTargetView> bbRTV;

    if ((bbDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) && bbDesc.SampleDesc.Count <= 1)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = viewFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(gameBB.Get(), &sd, &bbSRV);
    }

    if (viewFmt == bbDesc.Format)
    {
        device->CreateRenderTargetView(gameBB.Get(), nullptr, &bbRTV);
    }
    else
    {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = viewFmt;
        rd.ViewDimension = (bbDesc.SampleDesc.Count > 1) ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(gameBB.Get(), &rd, &bbRTV);
    }

    if (!bbRTV) return;

    // Fallback
    if (!bbSRV)
    {
        D3D11_TEXTURE2D_DESC cd = bbDesc;
        cd.SampleDesc = {1, 0};
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> tmp;

        if (FAILED(device->CreateTexture2D(&cd, nullptr, &tmp))) return;

        if (bbDesc.SampleDesc.Count > 1) context->ResolveSubresource(tmp.Get(), 0, gameBB.Get(), 0, viewFmt);
        else context->CopyResource(tmp.Get(), gameBB.Get());

        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = viewFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        
        if (FAILED(device->CreateShaderResourceView(tmp.Get(), &sd, &bbSRV))) return;
    }

    // Ensure raw non-sRGB view on sceneSRV so gamma stays 1:1
    D3D11_SHADER_RESOURCE_VIEW_DESC sceneDesc = {};
    sceneSRV->GetDesc(&sceneDesc);
    if (sceneDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
        sceneDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        sceneDesc.Format = ResolveColorFormat(sceneDesc.Format);
        ComPtr<ID3D11ShaderResourceView> rawSRV;
        if (SUCCEEDED(device->CreateShaderResourceView(sceneRes.Get(), &sceneDesc, &rawSRV)))
        {
            sceneSRV = rawSRV;
        }
    }

    ComPtr<ID3D11Texture2D> ovBuf;
    ComPtr<ID3D11RenderTargetView> ovRTV;
    if (FAILED(g_OverlaySwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), &ovBuf)) ||
        FAILED(device->CreateRenderTargetView(ovBuf.Get(), nullptr, &ovRTV)))
        return;

    ScopedD3D11State savedState(context);

    BlitTexture(context, ovRTV.Get(), bbSRV.Get(), w, h);
    if (FAILED(g_OverlaySwapChain->Present(0, 0))) return;

    if (!g_OverlayActive)
    {
        g_DCompTarget->SetRoot(g_DCompVisual.Get());
        g_DCompDevice->Commit();
    }

    SetWindowVisibleSync(true);
    g_OverlayActive = true;

    BlitTexture(context, bbRTV.Get(), sceneSRV.Get(), w, h);
}

void Shutdown()
{
    g_StopThread.store(true, std::memory_order_release);
    if (g_WakeEvent) SetEvent(g_WakeEvent);
    if (g_WindowThread)
    {
        WaitForSingleObject(g_WindowThread, 1500);
        CloseHandle(g_WindowThread);
        g_WindowThread = nullptr;
    }

    if (g_WakeEvent)
    {
        CloseHandle(g_WakeEvent);
        g_WakeEvent = nullptr;
    }
    
    if (g_ReadyEvent)
    {
        CloseHandle(g_ReadyEvent);
        g_ReadyEvent = nullptr;
    }
    
    {
        ScopedSRWLock lock(g_SceneMutex);
        g_Scene3DSRV.Reset();
        g_Scene3DRes.Reset();
    }
    
    ReleaseD3DResources();
}

} // namespace StreamerOverlay