#pragma once
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>

namespace StreamerOverlay {

void SetLogCallback(void(*logFn)(const char* fmt, ...));

void UpdateScene3DSRV(ID3D11Resource* sceneResource, ID3D11ShaderResourceView* sceneSRV, uint32_t width, uint32_t height);
void CapturePreSlateBackBuffer(ID3D11Texture2D* colorTargetTex);
void OnBeforeResize();

// Splits the frame right before IDXGISwapChain::Present:
void OnBeforePresent(
    HWND gameHwnd,
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    IDXGISwapChain* gameSwapChain,
    uint32_t viewportWidth,
    uint32_t viewportHeight,
    bool shouldHideMap
);

void Shutdown();

} // namespace StreamerOverlay
