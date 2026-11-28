// windows/src/ours: the one door from our modules into the plugin's D3D12 evaluate (nr_asi_main.cpp).
//
// A module that hands NR an upscaler's inputs (colour, depth, motion vectors, exposure, output, scalars) fills an
// NGX-style parameter block and calls evaluate_upscaler() on the game's command list. The plugin then runs the NR chain
// exactly as on the OptiScaler route - before the upscaler (NRHookPoint = 1), after it (0) or at Present with the
// call's depth and motion vectors as guides (2) - and calls `upscaler` to do the upscaling itself, with the colour
// the block holds at that moment ("Color": NR's answer when NR ran before it).
#pragma once

#include "nr_ngx_abi.hpp"

#include <cstdint>

#include <windows.h>

struct IDXGISwapChain;
struct IDXGIFactory;
struct DXGI_SWAP_CHAIN_DESC;
struct DXGI_SWAP_CHAIN_DESC1;
struct DXGI_SWAP_CHAIN_FULLSCREEN_DESC;
struct IDXGISwapChain4;
struct ID3D12CommandQueue;

namespace nr::ours {

using UpscalerFn = NVSDK_NGX_Result(NR_NGX_MSABI*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                   NVSDK_NGX_Parameter*, void*);

struct UpscalerInputs {
    bool colour_readable = true;   // colour in NON_PIXEL_SHADER_RESOURCE at the call (FSR 2: COMPUTE_READ)
    bool motion_readable = true;   // motion vectors too
};

// Runs the NR chain around one upscaler call. `caller`: the module the call came from (for the log). Thread-safe in the
// same way as OptiScaler's evaluate is.
NVSDK_NGX_Result evaluate_upscaler(UpscalerFn upscaler, HMODULE caller, ID3D12GraphicsCommandList* cmd,
                                   const NVSDK_NGX_Handle* handle, NVSDK_NGX_Parameter* params, const UpscalerInputs& in);

// Our modules, installed once MinHook runs (nr_asi_main.cpp, after OptiScaler's exports are hooked).
void install_modules();

// What the FSR 2 route sees (nr_fsr2_hook.cpp), for the OSD.
struct Fsr2Status {
    bool hooked = false;            // ffxFsr2ContextDispatch hooked
    unsigned long long frames = 0;  // dispatches seen
    unsigned render_w = 0, render_h = 0, out_w = 0, out_h = 0;   // the last dispatch's
};
Fsr2Status fsr2_status();

// The FSR 2 route is serving the game now (a dispatch hooked within the last second): the standalone route then keeps
// the layers' own placement (before / after FSR 2 / Present) instead of forcing them to Present (nr_asi_main.cpp chain).
bool fsr2_takes_placement();

// The upscaler swap (nr_upscaler_swap.cpp): the game's FSR 2 dispatch run by AMD's current upscaler (FidelityFX API:
// FSR 3.1, or FSR 4.1 where the driver offers it) instead. Resource states are FSR 2's (FfxResourceStates).
struct UpscaleCall {
    ID3D12GraphicsCommandList* cmd = nullptr;
    ID3D12Resource *colour = nullptr, *depth = nullptr, *motion = nullptr, *exposure = nullptr, *reactive = nullptr,
                   *transparency = nullptr, *output = nullptr;
    uint32_t colour_state = 0, depth_state = 0, motion_state = 0, exposure_state = 0, reactive_state = 0,
             transparency_state = 0, output_state = 0;
    float jitter_x = 0, jitter_y = 0, mv_x = 0, mv_y = 0;
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    bool sharpen = false, reset = false;
    float sharpness = 0, frame_ms = 0, pre_exposure = 1, cam_near = 0, cam_far = 0, cam_fov = 0;
};
struct UpscaleContext { void* game = nullptr; uint32_t fsr2_flags = 0; uint32_t max_render_w = 0, max_render_h = 0; };
// true: the call ran on the swapped upscaler (the caller then skips FSR 2); false: FSR 2 should run it.
bool swap_upscale(const UpscaleContext& ctx, const UpscaleCall& call);
// The game destroyed its FSR 2 context: ours for it goes too.
void swap_forget(void* game_context);
// What runs now, for the OSD ("FSR 2 (game)", "FSR 4.1.1", ...).
const char* swap_name();

// Frame generation (nr_framegen.cpp): AMD's FSR frame generation (the signed amd_fidelityfx_framegeneration_dx12.dll
// in dlssnr-amd\ffx\, through the FidelityFX loader) on the game's swap chain, fed from the game's FSR 2 dispatch.
// [Ours] FrameGen = 1: the game's swap chain is wrapped when it is made (0: never touched); FrameGenKey switches it.
bool fg_wanted();
// Makes the game's swap chain as AMD's frame-generation swap chain (CreateSwapChain: `desc`; CreateSwapChainForHwnd:
// `hwnd`, `desc1`, `fullscreen`): the proxy the game gets, or nullptr (then the game's own call runs). `context`: the
// swap chain's FidelityFX context.
IDXGISwapChain4* fg_create(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc1,
                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, const DXGI_SWAP_CHAIN_DESC* desc, void** context);
// At the game's FSR 2 dispatch (after the upscaler was recorded on the same command list).
void fg_frame(const UpscaleContext& ctx, const UpscaleCall& call);
// At the game's Present (before it reaches the proxy): the key, and frames without an FSR 2 dispatch.
void fg_present();
// For the OSD ("off", "on", "not available ...").
const char* fg_name();
// The game presents to our frame-generation swap chain: NR never moves to Present then (nr_asi_main.cpp chain_now).
bool fg_active();

// Our lines in NR Control's OSD and its key (nr_ours_osd.cpp).
void install_osd();
// The OSD's frame rate and frame time, measured where it is drawn (0 while it is hidden).
void osd_rate(float* fps, float* ms);

// The automatic round of settings (nr_ours_sweep.cpp): its key, and its lines in the OSD.
void install_sweep();
void draw_sweep();

}  // namespace nr::ours
