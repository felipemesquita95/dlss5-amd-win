// windows/tools/fg_wrap_test.cpp - does AMD's frame-generation swap-chain wrap work the way nr_framegen.cpp uses it?
// A window, a D3D12 device and queue, a swap chain made through the factory as a game makes it, then the steps of
// nr::ours::fg_wrap one by one, each logged (flushed) before it runs; then a few presents through the proxy.
//   fg_wrap_test.exe --dll DIR [--legacy] [--fullscreen] [--frames N]
//   --legacy: IDXGIFactory::CreateSwapChain (DXGI_SWAP_CHAIN_DESC) instead of CreateSwapChainForHwnd

#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

#include <cstdio>
#include <cstring>
#include <string>

#define STEP(...) do { std::printf(__VA_ARGS__); std::printf("\n"); std::fflush(stdout); } while (0)

using PFN_Create = ffxReturnCode_t (*)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using PFN_Configure = ffxReturnCode_t (*)(ffxContext*, const ffxConfigureDescHeader*);

int main(int argc, char** argv) {
    std::string dll = ".";
    bool legacy = false, fullscreen = false, direct = false, plain = false;
    int frames = 120;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--dll") && i + 1 < argc) dll = argv[++i];
        else if (!std::strcmp(argv[i], "--legacy")) legacy = true;
        else if (!std::strcmp(argv[i], "--fullscreen")) fullscreen = true;
        else if (!std::strcmp(argv[i], "--direct")) direct = true;
        else if (!std::strcmp(argv[i], "--plain")) plain = true;   // as a game: make it and present (the mod does the rest)   // FOR_HWND / NEW instead of WRAP
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames = std::atoi(argv[++i]);
    }
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "fgwraptest";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA("fgwraptest", "fg wrap test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 1280, 720,
                              nullptr, nullptr, wc.hInstance, nullptr);
    STEP("window %p", (void*)hwnd);

    IDXGIFactory4* factory = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    ID3D12Device* device = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) { STEP("no device"); return 1; }
    D3D12_COMMAND_QUEUE_DESC qd{};
    ID3D12CommandQueue* queue = nullptr;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    STEP("device %p queue %p", (void*)device, (void*)queue);

    IDXGISwapChain4* sc4 = nullptr;
    ffxContext scctx = nullptr;
    HRESULT hr;
    HMODULE m = LoadLibraryExA((dll + "\\amd_fidelityfx_loader_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto create = reinterpret_cast<PFN_Create>(GetProcAddress(m, "ffxCreateContext"));
    auto configure = reinterpret_cast<PFN_Configure>(GetProcAddress(m, "ffxConfigure"));
    STEP("loader %p", (void*)m);
    if (direct) {
        ffxReturnCode_t r;
        if (legacy) {
            DXGI_SWAP_CHAIN_DESC d{};
            d.BufferDesc.Width = 1280; d.BufferDesc.Height = 720; d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3;
            d.OutputWindow = hwnd; d.Windowed = !fullscreen; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
            ffxCreateContextDescFrameGenerationSwapChainNewDX12 n{};
            n.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12;
            n.swapchain = &sc4; n.desc = &d; n.dxgiFactory = factory; n.gameQueue = queue;
            r = create(&scctx, &n.header, nullptr);
        } else {
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width = 1280; d.Height = 720; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
            d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
            fs.Windowed = !fullscreen;
            ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 n{};
            n.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
            n.swapchain = &sc4; n.hwnd = hwnd; n.desc = &d; n.fullscreenDesc = &fs; n.dxgiFactory = factory; n.gameQueue = queue;
            r = create(&scctx, &n.header, nullptr);
        }
        STEP("direct (%s) -> code %u, proxy %p", legacy ? "NEW" : "FOR_HWND", r, (void*)sc4);
        if (r != FFX_API_RETURN_OK) return 1;
    } else {
    IDXGISwapChain* sc = nullptr;
    if (legacy) {
        DXGI_SWAP_CHAIN_DESC d{};
        d.BufferDesc.Width = 1280; d.BufferDesc.Height = 720; d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3;
        d.OutputWindow = hwnd; d.Windowed = !fullscreen; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        hr = factory->CreateSwapChain(queue, &d, &sc);
    } else {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 1280; d.Height = 720; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
        fs.Windowed = !fullscreen;
        IDXGISwapChain1* sc1 = nullptr;
        hr = factory->CreateSwapChainForHwnd(queue, hwnd, &d, &fs, nullptr, &sc1);
        sc = sc1;
    }
    STEP("game swap chain %p hr 0x%08lx", (void*)sc, hr);
    if (FAILED(hr)) return 1;
    if (plain) {
        hr = sc->QueryInterface(IID_PPV_ARGS(&sc4));
        sc->Release();
        for (int i = 0; i < frames; ++i) {
            hr = sc4->Present(1, 0);
            if (i < 3 || FAILED(hr)) STEP("present %d hr 0x%08lx", i, hr);
            MSG msg;
            while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        }
        if (fullscreen) sc4->SetFullscreenState(FALSE, nullptr);
        STEP("plain done: %d presents", frames);
        return 0;
    }

    hr = sc->QueryInterface(IID_PPV_ARGS(&sc4));
    STEP("QI IDXGISwapChain4 %p hr 0x%08lx", (void*)sc4, hr);
    sc->Release();
    sc4->AddRef();
    const ULONG refs = sc4->Release();
    STEP("refs left before the wrap: %lu", refs);

    ffxCreateContextDescFrameGenerationSwapChainWrapDX12 w{};
    w.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12;
    w.swapchain = &sc4;
    w.gameQueue = queue;
    STEP("calling ffxCreateContext(WRAP)...");
    const ffxReturnCode_t r = create(&scctx, &w.header, nullptr);
    STEP("WRAP -> code %u, context %p, proxy %p", r, scctx, (void*)sc4);
    if (r != FFX_API_RETURN_OK) return 1;
    }

    ffxContext fg = nullptr;
    ffxCreateContextDescFrameGeneration d{};
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    d.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    d.displaySize = {1280, 720};
    d.maxRenderSize = {1280, 720};
    d.backBufferFormat = FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
    ffxCreateBackendDX12Desc be{};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.device = device;
    d.header.pNext = &be.header;
    const ffxReturnCode_t r2 = create(&fg, &d.header, nullptr);
    STEP("frame-generation context -> code %u, %p", r2, fg);

    for (int i = 0; i < frames; ++i) {
        ffxConfigureDescFrameGeneration c{};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        c.swapChain = sc4;
        c.frameGenerationEnabled = false;
        c.generationRect = {0, 0, 1280, 720};
        c.frameID = uint64_t(i + 1);
        if (fg) configure(&fg, &c.header);
        hr = sc4->Present(1, 0);
        if (i < 3 || FAILED(hr)) STEP("present %d hr 0x%08lx", i, hr);
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
    }
    STEP("done: %d presents through the proxy", frames);
    if (fullscreen) sc4->SetFullscreenState(FALSE, nullptr);
    return 0;
}
