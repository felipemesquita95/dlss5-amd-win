// windows/src/ours/nr_framegen.cpp - AMD's FSR frame generation on a game that has none (Red Dead Redemption 2).
//
// The runtime is AMD's own, unmodified and signed: amd_fidelityfx_loader_dx12.dll and
// amd_fidelityfx_framegeneration_dx12.dll in dlssnr-amd\ffx\ (the copies OptiScaler ships), through the FidelityFX API.
//   - the swap chain: the game's CreateSwapChain / CreateSwapChainForHwnd is answered by the API's frame-generation
//     swap chain made with the same description (FRAMEGENERATIONSWAPCHAIN_NEW_DX12 / FOR_HWND_DX12, as OptiScaler
//     does), so the game holds the proxy from the start (nr_asi_main.cpp, its CreateSwapChain* detours; the Present
//     layers then follow the proxy as they do OptiScaler's). Wrapping the game's swap chain after it was made
//     (WRAP_DX12: it is released and made again) crashed the game at start, with another hook in the process;
//   - every frame, at the game's FSR 2 dispatch (nr_fsr2_hook.cpp run_upscaler): the frame-generation context is
//     configured (on / off, the proxy, the dispatch callback) and, when on, its prepare pass is recorded on the game's
//     command list with FSR 2's depth, motion vectors, jitter and camera;
//   - at the game's Present: the key, and frames with no FSR 2 dispatch (menus, loading) switch generation off for that
//     frame, so it never makes frames from old motion.
// The HUD is in the frames it generates (no HUD-less picture to give it).
//
//   [Ours] FrameGen = 1        wrap the game's swap chain at start (needs a game restart); 0 = never touch it (default)
//   [Ours] FrameGenOn = 0      generation at start: 1 on, 0 off
//   [Ours] FrameGenKey = Insert   switches generation in game (for this run)

#include "ours/nr_ours_bridge.hpp"
#include "nr_pe_config.hpp"
#include "nr_pe_crash.hpp"
#include "nr_pe_log.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace {

using nr::pe::log;

using PFN_Create = ffxReturnCode_t (*)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using PFN_Destroy = ffxReturnCode_t (*)(ffxContext*, const ffxAllocationCallbacks*);
using PFN_Configure = ffxReturnCode_t (*)(ffxContext*, const ffxConfigureDescHeader*);
using PFN_Dispatch = ffxReturnCode_t (*)(ffxContext*, const ffxDispatchDescHeader*);

struct Api {
    bool tried = false;
    HMODULE dll = nullptr;
    PFN_Create create = nullptr;
    PFN_Destroy destroy = nullptr;
    PFN_Configure configure = nullptr;
    PFN_Dispatch dispatch = nullptr;
} g_api;

std::mutex g_lock;
IDXGISwapChain4* g_proxy = nullptr;    // the proxy the game holds (not AddRef'd: the game owns it)
std::atomic<bool> g_proxy_live{false};
ffxContext g_sc_ctx = nullptr;         // the wrapping context
ffxContext g_fg_ctx = nullptr;         // frame generation's
uint32_t g_fg_w = 0, g_fg_h = 0, g_fg_fmt = 0;
uint32_t g_max_w = 0, g_max_h = 0;     // the frame-generation context's max render size
uint64_t g_frame_id = 0;
bool g_on = false;
bool g_dispatched = false;             // an FSR 2 dispatch since the last Present
bool g_failed = false;
int g_key_vk = VK_INSERT, g_key_mods = 0;
bool g_key_was = false;

struct Retired { ffxContext ctx; int presents_left; };
std::vector<Retired> g_retired;

char g_names[2][96] = {"off", "off"};
std::atomic<int> g_name_i{0};
void set_name(const char* n) {
    const int next = 1 - g_name_i.load();
    std::snprintf(g_names[next], sizeof g_names[next], "%s", n);
    g_name_i = next;
}

std::string ini_path() { return std::string(nr::pe::module_folder()) + "\\dlssnr-amd.ini"; }
int ini_int(const char* key, int def) { return int(GetPrivateProfileIntA("Ours", key, def, ini_path().c_str())); }

bool load_api() {
    if (g_api.tried) return g_api.dll != nullptr;
    g_api.tried = true;
    const std::string dir = std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\ffx\\";
    const std::string fg = dir + "amd_fidelityfx_framegeneration_dx12.dll";
    if (GetFileAttributesA(fg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log("[ours] frame generation: %s is missing: off", fg.c_str());
        return false;
    }
    const std::string path = dir + "amd_fidelityfx_loader_dx12.dll";
    g_api.dll = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_api.dll) {
        log("[ours] frame generation: %s not loadable (error %lu): off", path.c_str(), GetLastError());
        return false;
    }
    g_api.create = reinterpret_cast<PFN_Create>(GetProcAddress(g_api.dll, "ffxCreateContext"));
    g_api.destroy = reinterpret_cast<PFN_Destroy>(GetProcAddress(g_api.dll, "ffxDestroyContext"));
    g_api.configure = reinterpret_cast<PFN_Configure>(GetProcAddress(g_api.dll, "ffxConfigure"));
    g_api.dispatch = reinterpret_cast<PFN_Dispatch>(GetProcAddress(g_api.dll, "ffxDispatch"));
    if (!g_api.create || !g_api.destroy || !g_api.configure || !g_api.dispatch) {
        log("[ours] frame generation: the loader lacks the FidelityFX API exports: off");
        g_api.dll = nullptr;
        return false;
    }
    return true;
}

void read_key() {
    char v[64] = {};
    GetPrivateProfileStringA("Ours", "FrameGenKey", "Insert", v, sizeof v, ini_path().c_str());
    int vk = 0, mods = 0;
    if (v[0] && nr::pe::parse_key(v, &vk, &mods)) { g_key_vk = vk; g_key_mods = mods; }
    else g_key_vk = 0;
}

bool mods_down(int mods) {
    const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    return down(VK_CONTROL) == ((mods & MOD_CONTROL) != 0) && down(VK_SHIFT) == ((mods & MOD_SHIFT) != 0) &&
           down(VK_MENU) == ((mods & MOD_ALT) != 0);
}

bool our_window_in_front() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// The proxy's dispatch callback (on the swap chain's own thread): generation itself, by the frame-generation context.
ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user) {
    ffxContext* ctx = static_cast<ffxContext*>(user);
    if (!ctx || !*ctx) return FFX_API_RETURN_ERROR;
    return g_api.dispatch(ctx, &params->header);
}

// g_lock held. `on` false also when the frame has nothing to generate from.
void configure(bool on) {
    if (!g_fg_ctx || !g_proxy) return;
    ffxConfigureDescFrameGeneration c{};
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = g_proxy;
    c.presentCallback = nullptr;
    c.frameGenerationCallback = &generate;
    c.frameGenerationCallbackUserContext = &g_fg_ctx;
    c.frameGenerationEnabled = on;
    c.allowAsyncWorkloads = false;
    c.flags = 0;
    c.onlyPresentGenerated = false;
    c.generationRect = {0, 0, int32_t(g_fg_w), int32_t(g_fg_h)};
    c.frameID = g_frame_id;
    const ffxReturnCode_t r = g_api.configure(&g_fg_ctx, &c.header);
    if (r != FFX_API_RETURN_OK) {
        static int told = 0;
        if (told++ < 5) log("[ours] frame generation: configure failed (code %u)", r);
    }
}

// The frame-generation context for the swap chain's size and the game's render size (g_lock held).
bool ensure_context(const nr::ours::UpscaleContext& gc, const nr::ours::UpscaleCall& c) {
    DXGI_SWAP_CHAIN_DESC1 sd{};
    if (FAILED(g_proxy->GetDesc1(&sd))) return false;
    const uint32_t fmt = ffxApiGetSurfaceFormatDX12(sd.Format);
    if (g_fg_ctx && sd.Width == g_fg_w && sd.Height == g_fg_h && fmt == g_fg_fmt) return true;
    if (g_fg_ctx) {   // the swap chain changed size: a new context, the old one destroyed some presents later
        configure(false);
        g_retired.push_back({g_fg_ctx, 8});
        g_fg_ctx = nullptr;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(c.cmd->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    ffxCreateContextDescFrameGeneration d{};
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    // FSR 2's flags 1..4 (display-res motion vectors, jitter cancellation, depth inverted, depth infinite) mean the
    // same here; HDR (bit 5 here) is about the back buffer, which is SDR unless it is a float or 10-bit one
    d.flags = gc.fsr2_flags & 0x1eu;
    if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) d.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    d.displaySize = {sd.Width, sd.Height};
    d.maxRenderSize = {gc.max_render_w ? gc.max_render_w : c.render_w, gc.max_render_h ? gc.max_render_h : c.render_h};
    d.backBufferFormat = fmt;
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;
    d.header.pNext = &backend.header;
    const ffxReturnCode_t r = g_api.create(&g_fg_ctx, &d.header, nullptr);
    device->Release();
    if (r != FFX_API_RETURN_OK || !g_fg_ctx) {
        g_fg_ctx = nullptr;
        g_failed = true;
        log("[ours] frame generation: creating its context failed (code %u): off", r);
        set_name("failed (see the log)");
        return false;
    }
    g_fg_w = sd.Width; g_fg_h = sd.Height; g_fg_fmt = fmt;
    g_max_w = d.maxRenderSize.width; g_max_h = d.maxRenderSize.height;
    log("[ours] frame generation: context made (display %ux%u, max render %ux%u, flags 0x%x, back buffer format %u)",
        sd.Width, sd.Height, d.maxRenderSize.width, d.maxRenderSize.height, d.flags, sd.Format);
    return true;
}

uint32_t state_of(uint32_t fsr2) {   // FSR 2's FfxResourceStates -> the FidelityFX API's
    uint32_t s = 0;
    if (fsr2 & (1u << 0)) s |= FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    if (fsr2 & (1u << 1)) s |= FFX_API_RESOURCE_STATE_COMPUTE_READ;
    if (fsr2 & (1u << 2)) s |= FFX_API_RESOURCE_STATE_COPY_SRC;
    if (fsr2 & (1u << 3)) s |= FFX_API_RESOURCE_STATE_COPY_DEST;
    return s ? s : FFX_API_RESOURCE_STATE_COMPUTE_READ;
}

}  // namespace

namespace nr::ours {

bool fg_wanted() { return ini_int("FrameGen", 0) == 1; }

IDXGISwapChain4* fg_create(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc1,
                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, const DXGI_SWAP_CHAIN_DESC* desc, void** context) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!queue || !factory || (!desc && !desc1) || !load_api()) return nullptr;
    IDXGISwapChain4* sc4 = nullptr;
    ffxContext ctx = nullptr;
    ffxReturnCode_t r;
    if (desc) {   // IDXGIFactory::CreateSwapChain
        DXGI_SWAP_CHAIN_DESC d = *desc;
        log("[ours] frame generation: making the game's swap chain (CreateSwapChain %ux%u, format %u, %u buffers, %s, flags "
            "0x%x) as AMD's frame-generation swap chain...", d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format,
            d.BufferCount, d.Windowed ? "windowed" : "fullscreen", d.Flags);
        ffxCreateContextDescFrameGenerationSwapChainNewDX12 n{};
        n.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12;
        n.swapchain = &sc4;
        n.desc = &d;
        n.dxgiFactory = factory;
        n.gameQueue = queue;
        r = g_api.create(&ctx, &n.header, nullptr);
    } else {      // IDXGIFactory2::CreateSwapChainForHwnd
        DXGI_SWAP_CHAIN_DESC1 d = *desc1;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
        if (fullscreen) fs = *fullscreen;
        log("[ours] frame generation: making the game's swap chain (CreateSwapChainForHwnd %ux%u, format %u, %u buffers, %s, "
            "flags 0x%x) as AMD's frame-generation swap chain...", d.Width, d.Height, d.Format, d.BufferCount,
            !fullscreen || fs.Windowed ? "windowed" : "fullscreen", d.Flags);
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 n{};
        n.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        n.swapchain = &sc4;
        n.hwnd = hwnd;
        n.desc = &d;
        n.fullscreenDesc = fullscreen ? &fs : nullptr;
        n.dxgiFactory = factory;
        n.gameQueue = queue;
        r = g_api.create(&ctx, &n.header, nullptr);
    }
    if (r != FFX_API_RETURN_OK || !ctx || !sc4) {
        log("[ours] frame generation: AMD's swap chain could not be made (code %u): the game's own is made instead", r);
        return nullptr;
    }
    // a crash inside AMD's runtime is reported in the log too (with a minidump)
    nr::pe::watch_module(g_api.dll);
    nr::pe::watch_module(GetModuleHandleA("amd_fidelityfx_framegeneration_dx12.dll"));
    nr::pe::watch_module(GetModuleHandleA("amd_fidelityfx_upscaler_dx12.dll"));
    if (g_fg_ctx) { g_retired.push_back({g_fg_ctx, 8}); g_fg_ctx = nullptr; }
    g_proxy = sc4;
    g_proxy_live = true;
    g_sc_ctx = ctx;
    g_fg_w = g_fg_h = g_fg_fmt = 0;
    g_failed = false;
    g_on = ini_int("FrameGenOn", 0) == 1;
    read_key();
    set_name(g_on ? "on" : "off");
    if (context) *context = ctx;
    char key[64] = {};
    GetPrivateProfileStringA("Ours", "FrameGenKey", "Insert", key, sizeof key, ini_path().c_str());
    log("[ours] frame generation: the game presents to AMD's frame-generation swap chain %p (generation %s; %s switches "
        "it)", static_cast<void*>(sc4), g_on ? "on" : "off", key);
    return sc4;
}

void fg_frame(const UpscaleContext& gc, const UpscaleCall& c) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_proxy || g_failed || !c.cmd || !c.depth || !c.motion) return;
    if (!ensure_context(gc, c)) return;
    // What the prepare pass reads, checked before AMD's runtime makes its views of it: a depth or motion-vector image
    // that is smaller than the render size, of a format the API has no name for, or not a 2D texture, makes this frame
    // one without generation (the runtime's view of it failed inside D3D12 and the game crashed) - logged when it changes
    const D3D12_RESOURCE_DESC dd = c.depth->GetDesc(), md = c.motion->GetDesc();
    const bool depth_ok = dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.SampleDesc.Count == 1 &&
                          dd.Width >= c.render_w && dd.Height >= c.render_h &&
                          ffxApiGetSurfaceFormatDX12(dd.Format) != FFX_API_SURFACE_FORMAT_UNKNOWN;
    const bool motion_ok = md.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && md.SampleDesc.Count == 1 &&
                           md.Width >= c.render_w && md.Height >= c.render_h &&
                           ffxApiGetSurfaceFormatDX12(md.Format) != FFX_API_SURFACE_FORMAT_UNKNOWN;
    const bool size_ok = c.render_w && c.render_h && c.render_w <= g_max_w && c.render_h <= g_max_h;
    {
        static ID3D12Resource *last_depth = nullptr, *last_motion = nullptr;
        static uint32_t last_rw = 0, last_rh = 0;
        static int told = 0;
        if ((c.depth != last_depth || c.motion != last_motion || c.render_w != last_rw || c.render_h != last_rh) && told < 40) {
            ++told;
            log("[ours] frame generation: inputs now: render %ux%u (max %ux%u), depth %p %llux%u format %u state 0x%x%s, "
                "motion %p %llux%u format %u state 0x%x%s, list %p", c.render_w, c.render_h, g_max_w, g_max_h,
                static_cast<void*>(c.depth), (unsigned long long)dd.Width, dd.Height, dd.Format, c.depth_state,
                depth_ok ? "" : " (NOT usable)", static_cast<void*>(c.motion), (unsigned long long)md.Width, md.Height,
                md.Format, c.motion_state, motion_ok ? "" : " (NOT usable)", static_cast<void*>(c.cmd));
        }
        last_depth = c.depth; last_motion = c.motion; last_rw = c.render_w; last_rh = c.render_h;
    }
    ++g_frame_id;
    g_dispatched = true;
    const bool usable = depth_ok && motion_ok && size_ok;
    configure(g_on && usable);
    if (!g_on || !usable) return;
    ffxDispatchDescFrameGenerationPrepareV2 p{};
    p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    p.frameID = g_frame_id;
    p.flags = 0;
    p.commandList = c.cmd;
    p.renderSize = {c.render_w, c.render_h};
    p.jitterOffset = {c.jitter_x, c.jitter_y};
    p.motionVectorScale = {c.mv_x, c.mv_y};
    p.frameTimeDelta = c.frame_ms;
    p.reset = c.reset;
    p.cameraNear = c.cam_near;
    p.cameraFar = c.cam_far;
    p.cameraFovAngleVertical = c.cam_fov;
    p.viewSpaceToMetersFactor = 1.f;
    p.depth = ffxApiGetResourceDX12(c.depth, state_of(c.depth_state));
    p.motionVectors = ffxApiGetResourceDX12(c.motion, state_of(c.motion_state));
    const ffxReturnCode_t r = g_api.dispatch(&g_fg_ctx, &p.header);
    if (r != FFX_API_RETURN_OK) {
        static int told = 0;
        if (told++ < 5) log("[ours] frame generation: prepare failed (code %u)", r);
    }
}

void fg_present() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_proxy) return;
    // the key, on its press
    const bool down = g_key_vk && (GetAsyncKeyState(g_key_vk) & 0x8000) != 0 && mods_down(g_key_mods) &&
                      our_window_in_front();
    if (down && !g_key_was && !g_failed) {
        g_on = !g_on;
        set_name(g_on ? "on" : "off");
        log("[ours] frame generation: %s (key)", g_on ? "on" : "off");
    }
    g_key_was = down;
    // a frame without the game's FSR 2 (menu, loading screen): nothing to generate from
    if (!g_dispatched && g_fg_ctx) {
        ++g_frame_id;
        configure(false);
    }
    g_dispatched = false;
    for (size_t i = 0; i < g_retired.size();) {
        if (--g_retired[i].presents_left > 0) { ++i; continue; }
        g_api.destroy(&g_retired[i].ctx, nullptr);
        g_retired.erase(g_retired.begin() + std::ptrdiff_t(i));
    }
}

const char* fg_name() { return g_names[g_name_i.load()]; }

bool fg_active() { return g_proxy_live.load(); }

}  // namespace nr::ours
