// windows/src/ours/nr_fsr2_hook.cpp - the FSR 2 route: NR around a game's own AMD FSR 2 (2.1 / 2.2), without OptiScaler.
//
// Games such as Red Dead Redemption 2 ship FSR 2 as separate DLLs (ffx_fsr2_api_x64.dll + ffx_fsr2_api_dx12_x64.dll).
// Every FSR 2 frame goes through ffxFsr2ContextDispatch, whose description carries the game's command list and the
// pre-upscale colour, depth, motion vectors and exposure - the inputs the OptiScaler route gets from OptiScaler. This
// module hooks it, hands those inputs to the plugin's D3D12 evaluate (ours/nr_ours_bridge.hpp) as an NGX-style block,
// and lets the plugin call the real dispatch with the colour NR made:
//   NRHookPoint = 1  NR before FSR 2, at render resolution, with the engine's motion vectors (the cheap, sharp place)
//   NRHookPoint = 0  NR on FSR 2's output
//   NRHookPoint = 2  NR at Present (the standalone route), now with FSR 2's depth and motion vectors as guides
// dlssnr-amd.ini [Ours] Fsr2Hook = 0 turns it off.
//
// The FSR 2 structures below are AMD's (FidelityFX FSR2 SDK, MIT licence), cut to the fields read here: every field up
// to `reset` sits at the same offset in FSR 2.1.x and 2.2.x (checked against the SDK headers of v2.1.2 and v2.2.1), so
// the description is never copied - only its colour is swapped for the call and put back.

#include "ours/nr_ours_bridge.hpp"
#include "nr_pe_log.hpp"

#include <MinHook.h>
#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace {

using nr::pe::log;

// ---- FSR 2.1 / 2.2 ABI (AMD FidelityFX FSR2 SDK, MIT) --------------------------------------------------------------
struct FfxResourceDescription { uint32_t type, format, width, height, depth, mipCount, flags; };
struct FfxResource {
    void* resource;                       // ID3D12Resource* (ffxGetResourceDX12)
    wchar_t name[64];
    FfxResourceDescription description;
    uint32_t state;                       // FfxResourceStates
    bool isDepth;
    uint64_t descriptorData;
};
struct FfxDispatchHead {                  // FfxFsr2DispatchDescription up to cameraFovAngleVertical
    void* commandList;                    // ID3D12GraphicsCommandList* (ffxGetCommandListDX12)
    FfxResource color, depth, motionVectors, exposure, reactive, transparencyAndComposition, output;
    float jitterX, jitterY;
    float mvScaleX, mvScaleY;
    uint32_t renderW, renderH;
    bool enableSharpening;
    float sharpness, frameTimeDelta, preExposure;
    bool reset;
    float cameraNear, cameraFar, cameraFovAngleVertical;
};
struct FfxContextHead { uint32_t flags, maxRenderW, maxRenderH, displayW, displayH; };   // FfxFsr2ContextDescription head
static_assert(sizeof(wchar_t) == 2, "FSR 2 names are 16-bit wchar_t");
static_assert(sizeof(FfxResource) == 184, "FfxResource as in FSR 2.1 / 2.2");
static_assert(offsetof(FfxDispatchHead, color) == 8 && offsetof(FfxDispatchHead, output) == 8 + 6 * 184,
              "the dispatch's resources as in FSR 2.1 / 2.2");
static_assert(offsetof(FfxDispatchHead, jitterX) == 1296 && offsetof(FfxDispatchHead, renderW) == 1312 &&
              offsetof(FfxDispatchHead, preExposure) == 1332 && offsetof(FfxDispatchHead, reset) == 1336,
              "the dispatch's scalars as in FSR 2.1 / 2.2");

constexpr uint32_t kFfxHdr = 1u << 0, kFfxDisplayResMv = 1u << 1, kFfxMvJittered = 1u << 2, kFfxDepthInverted = 1u << 3,
                   kFfxAutoExposure = 1u << 5;
constexpr uint32_t kFfxStateComputeRead = 1u << 1;
// NGX's DLSS create flags, as the plugin reads them (nr_asi_main.cpp kFlag*)
constexpr int kNgxHdr = 1 << 0, kNgxMvLowRes = 1 << 1, kNgxMvJittered = 1 << 2, kNgxDepthInverted = 1 << 3,
              kNgxAutoExposure = 1 << 6;
constexpr int32_t kFfxOk = 0;

using PFN_Create = int32_t (*)(void* context, const FfxContextHead* description);
using PFN_Dispatch = int32_t (*)(void* context, const FfxDispatchHead* description);
using PFN_Destroy = int32_t (*)(void* context);
PFN_Create real_create = nullptr;
PFN_Dispatch real_dispatch = nullptr;
PFN_Destroy real_destroy = nullptr;

// ---- the contexts the game made -----------------------------------------------------------------------------------
struct Context {
    uint32_t id = 0; bool flags_known = false; uint32_t flags = 0; uint32_t display_w = 0, display_h = 0;
    uint32_t max_render_w = 0, max_render_h = 0;
};
std::mutex g_lock;
std::unordered_map<void*, Context> g_contexts;
uint32_t g_next_id = 0x46535200;   // "FSR\0": ids of their own, apart from OptiScaler's feature handles
std::atomic<bool> g_enabled{true};
std::atomic<uint64_t> g_frames{0};
std::atomic<bool> g_hooked{false};
std::atomic<unsigned long long> g_last_dispatch_ms{0};
std::atomic<uint32_t> g_render_w{0}, g_render_h{0}, g_out_w{0}, g_out_h{0};

Context context_of(void* ctx) {
    std::lock_guard<std::mutex> lock(g_lock);
    Context& c = g_contexts[ctx];
    if (!c.id) c.id = g_next_id++;
    return c;
}

int ngx_flags(uint32_t ffx) {
    int f = 0;
    if (ffx & kFfxHdr) f |= kNgxHdr;
    if (!(ffx & kFfxDisplayResMv)) f |= kNgxMvLowRes;
    if (ffx & kFfxMvJittered) f |= kNgxMvJittered;
    if (ffx & kFfxDepthInverted) f |= kNgxDepthInverted;
    if (ffx & kFfxAutoExposure) f |= kNgxAutoExposure;
    return f;
}

// ---- an NGX-style parameter block over one dispatch ------------------------------------------------------------------
// The plugin reads the evaluate's inputs by name (nr_asi_main.cpp read_frame / read_frame_extents) and may Set "Color"
// (NR's answer) for the upscaler. Values are kept as given and converted on Get, as NGX does.
struct Value {
    enum Kind { kPtr, kInt, kFloat } kind = kInt;
    void* p = nullptr;
    long long i = 0;
    double d = 0.0;
};
struct Block : NVSDK_NGX_Parameter {
    std::unordered_map<std::string, Value> values;
    Block();
    void put_ptr(const char* n, void* v) { Value x; x.kind = Value::kPtr; x.p = v; values[n] = x; }
    void put_int(const char* n, long long v) { Value x; x.kind = Value::kInt; x.i = v; values[n] = x; }
    void put_float(const char* n, double v) { Value x; x.kind = Value::kFloat; x.d = v; values[n] = x; }
    const Value* find(const char* n) const {
        const auto it = values.find(n);
        return it == values.end() ? nullptr : &it->second;
    }
};
Block* self(NVSDK_NGX_Parameter* p) { return static_cast<Block*>(p); }
const Block* self(const NVSDK_NGX_Parameter* p) { return static_cast<const Block*>(p); }

void NR_NGX_MSABI set_ptr(NVSDK_NGX_Parameter* p, const char* n, void* v) { self(p)->put_ptr(n, v); }
void NR_NGX_MSABI set_d12(NVSDK_NGX_Parameter* p, const char* n, ID3D12Resource* v) { self(p)->put_ptr(n, v); }
void NR_NGX_MSABI set_d11(NVSDK_NGX_Parameter* p, const char* n, ID3D11Resource* v) { self(p)->put_ptr(n, v); }
void NR_NGX_MSABI set_int(NVSDK_NGX_Parameter* p, const char* n, int v) { self(p)->put_int(n, v); }
void NR_NGX_MSABI set_uint(NVSDK_NGX_Parameter* p, const char* n, unsigned int v) { self(p)->put_int(n, v); }
void NR_NGX_MSABI set_double(NVSDK_NGX_Parameter* p, const char* n, double v) { self(p)->put_float(n, v); }
void NR_NGX_MSABI set_float(NVSDK_NGX_Parameter* p, const char* n, float v) { self(p)->put_float(n, v); }
void NR_NGX_MSABI set_ull(NVSDK_NGX_Parameter* p, const char* n, unsigned long long v) { self(p)->put_int(n, (long long)v); }

template <class T> NVSDK_NGX_Result get_ptr(const NVSDK_NGX_Parameter* p, const char* n, T** out) {
    const Value* v = self(p)->find(n);
    if (!v || v->kind != Value::kPtr || !out) return NVSDK_NGX_Result_Fail;
    *out = static_cast<T*>(v->p);
    return NVSDK_NGX_Result_Success;
}
template <class T> NVSDK_NGX_Result get_num(const NVSDK_NGX_Parameter* p, const char* n, T* out) {
    const Value* v = self(p)->find(n);
    if (!v || v->kind == Value::kPtr || !out) return NVSDK_NGX_Result_Fail;
    *out = v->kind == Value::kInt ? T(v->i) : T(v->d);
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NR_NGX_MSABI get_vptr(const NVSDK_NGX_Parameter* p, const char* n, void** o) { return get_ptr(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_d12(const NVSDK_NGX_Parameter* p, const char* n, ID3D12Resource** o) { return get_ptr(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_d11(const NVSDK_NGX_Parameter* p, const char* n, ID3D11Resource** o) { return get_ptr(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_int(const NVSDK_NGX_Parameter* p, const char* n, int* o) { return get_num(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_uint(const NVSDK_NGX_Parameter* p, const char* n, unsigned int* o) { return get_num(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_double(const NVSDK_NGX_Parameter* p, const char* n, double* o) { return get_num(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_float(const NVSDK_NGX_Parameter* p, const char* n, float* o) { return get_num(p, n, o); }
NVSDK_NGX_Result NR_NGX_MSABI get_ull(const NVSDK_NGX_Parameter* p, const char* n, unsigned long long* o) { return get_num(p, n, o); }
void NR_NGX_MSABI reset_block(NVSDK_NGX_Parameter* p) { self(p)->values.clear(); }

const NVSDK_NGX_ParameterVtbl kBlockVtbl = {set_ptr, set_d12,    set_d11,   set_int, set_uint, set_double,
                                            set_float, set_ull,  get_vptr,  get_d12, get_d11,  get_int,
                                            get_uint, get_double, get_float, get_ull, reset_block};
Block::Block() { vtbl = &kBlockVtbl; }

// ---- the upscaling itself: AMD's current upscaler when [Ours] Upscaler asks for it (nr_upscaler_swap.cpp), else FSR 2
int32_t run_upscaler(void* context, const FfxDispatchHead* d) {
    if (d && d->commandList && d->color.resource && d->output.resource) {
        Context ctx;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            auto it = g_contexts.find(context);
            if (it != g_contexts.end()) ctx = it->second;
        }
        nr::ours::UpscaleContext uc;
        uc.game = context;
        uc.fsr2_flags = ctx.flags_known ? ctx.flags : 0;
        uc.max_render_w = ctx.max_render_w;
        uc.max_render_h = ctx.max_render_h;
        nr::ours::UpscaleCall c;
        c.cmd = static_cast<ID3D12GraphicsCommandList*>(d->commandList);
        c.colour = static_cast<ID3D12Resource*>(d->color.resource);             c.colour_state = d->color.state;
        c.depth = static_cast<ID3D12Resource*>(d->depth.resource);              c.depth_state = d->depth.state;
        c.motion = static_cast<ID3D12Resource*>(d->motionVectors.resource);     c.motion_state = d->motionVectors.state;
        c.exposure = static_cast<ID3D12Resource*>(d->exposure.resource);        c.exposure_state = d->exposure.state;
        c.reactive = static_cast<ID3D12Resource*>(d->reactive.resource);        c.reactive_state = d->reactive.state;
        c.transparency = static_cast<ID3D12Resource*>(d->transparencyAndComposition.resource);
        c.transparency_state = d->transparencyAndComposition.state;
        c.output = static_cast<ID3D12Resource*>(d->output.resource);            c.output_state = d->output.state;
        c.jitter_x = d->jitterX; c.jitter_y = d->jitterY;
        c.mv_x = d->mvScaleX; c.mv_y = d->mvScaleY;
        c.render_w = d->renderW; c.render_h = d->renderH;
        c.out_w = ctx.display_w ? ctx.display_w : d->output.description.width;
        c.out_h = ctx.display_h ? ctx.display_h : d->output.description.height;
        c.sharpen = d->enableSharpening; c.sharpness = d->sharpness;
        c.frame_ms = d->frameTimeDelta; c.pre_exposure = d->preExposure; c.reset = d->reset;
        c.cam_near = d->cameraNear; c.cam_far = d->cameraFar; c.cam_fov = d->cameraFovAngleVertical;
        if (nr::ours::swap_upscale(uc, c)) { nr::ours::fg_frame(uc, c); return kFfxOk; }
        const int32_t r = real_dispatch(context, d);
        if (r == kFfxOk) nr::ours::fg_frame(uc, c);
        return r;
    }
    return real_dispatch(context, d);
}

// ---- the dispatch -------------------------------------------------------------------------------------------------
// The plugin calls `upscale` (the upscaler after NR) with the block; the dispatch it runs is this thread's one.
struct Call { void* context = nullptr; FfxDispatchHead* desc = nullptr; int32_t result = kFfxOk; bool ran = false; };
thread_local Call* t_call = nullptr;
thread_local int t_depth = 0;

NVSDK_NGX_Result NR_NGX_MSABI upscale(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter* p, void*) {
    Call* c = t_call;
    if (!c || c->ran) return NVSDK_NGX_Result_Fail;
    c->ran = true;
    ID3D12Resource* colour = nullptr;
    p->Get("Color", &colour);
    void* const game_colour = c->desc->color.resource;
    if (colour) c->desc->color.resource = colour;   // NR's answer, in the colour's state (the plugin hands it back so)
    c->result = run_upscaler(c->context, c->desc);
    c->desc->color.resource = game_colour;
    return c->result == kFfxOk ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

bool usable(const FfxDispatchHead* d) {
    return d && d->commandList && d->color.resource && d->output.resource && d->depth.resource &&
           d->motionVectors.resource && d->renderW && d->renderH;
}

int32_t hk_dispatch(void* context, const FfxDispatchHead* desc) {
    if (t_depth) return real_dispatch(context, desc);
    if (!g_enabled.load(std::memory_order_relaxed) || !usable(desc)) return run_upscaler(context, desc);
    struct Depth { Depth() { ++t_depth; } ~Depth() { --t_depth; } } depth;
    const Context ctx = context_of(context);
    FfxDispatchHead* d = const_cast<FfxDispatchHead*>(desc);   // the game's own description: only `color` is swapped

    Block b;
    b.put_ptr("Color", d->color.resource);
    b.put_ptr("Output", d->output.resource);
    b.put_ptr("Depth", d->depth.resource);
    b.put_ptr("MotionVectors", d->motionVectors.resource);
    if (d->exposure.resource) b.put_ptr("ExposureTexture", d->exposure.resource);
    b.put_int("Width", d->renderW);
    b.put_int("Height", d->renderH);
    b.put_int("DLSS.Render.Subrect.Dimensions.Width", d->renderW);
    b.put_int("DLSS.Render.Subrect.Dimensions.Height", d->renderH);
    const uint32_t out_w = ctx.display_w ? ctx.display_w : d->output.description.width;
    const uint32_t out_h = ctx.display_h ? ctx.display_h : d->output.description.height;
    if (out_w && out_h) { b.put_int("OutWidth", out_w); b.put_int("OutHeight", out_h); }
    b.put_int("Reset", d->reset ? 1 : 0);
    b.put_float("MV.Scale.X", d->mvScaleX);
    b.put_float("MV.Scale.Y", d->mvScaleY);
    b.put_float("Jitter.Offset.X", d->jitterX);
    b.put_float("Jitter.Offset.Y", d->jitterY);
    if (d->preExposure > 0.0f && std::isfinite(d->preExposure)) b.put_float("DLSS.Pre.Exposure", d->preExposure);
    if (ctx.flags_known) b.put_int("DLSS.Feature.Create.Flags", ngx_flags(ctx.flags));

    const uint64_t n = g_frames.fetch_add(1) + 1;
    g_render_w = d->renderW; g_render_h = d->renderH; g_out_w = out_w; g_out_h = out_h;
    g_last_dispatch_ms = GetTickCount64();
    if (n == 1 || n == 600) {
        log("[ours] FSR 2 dispatch #%llu (context %u): render %ux%u -> output %ux%u, mv scale %.4f %.4f, jitter %.3f %.3f, "
            "pre-exposure %.3f, flags %s0x%x, colour state 0x%x, motion state 0x%x", (unsigned long long)n, ctx.id,
            d->renderW, d->renderH, out_w, out_h, d->mvScaleX, d->mvScaleY, d->jitterX, d->jitterY, d->preExposure,
            ctx.flags_known ? "" : "(create not seen) ", ctx.flags, d->color.state, d->motionVectors.state);
    }

    nr::ours::UpscalerInputs in;
    in.colour_readable = (d->color.state & kFfxStateComputeRead) != 0;
    in.motion_readable = (d->motionVectors.state & kFfxStateComputeRead) != 0;
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(__builtin_return_address(0)), &caller);
    NVSDK_NGX_Handle handle{ctx.id};
    Call call;
    call.context = context;
    call.desc = d;
    t_call = &call;
    nr::ours::evaluate_upscaler(&upscale, caller, static_cast<ID3D12GraphicsCommandList*>(d->commandList), &handle, &b, in);
    t_call = nullptr;
    if (!call.ran) return run_upscaler(context, desc);   // the plugin declined the call before its upscaler: no NR
    return call.result;
}

int32_t hk_create(void* context, const FfxContextHead* desc) {
    const int32_t r = real_create(context, desc);
    if (r == kFfxOk && context && desc) {
        std::lock_guard<std::mutex> lock(g_lock);
        Context& c = g_contexts[context];
        if (!c.id) c.id = g_next_id++;
        c.flags_known = true;
        c.flags = desc->flags;
        c.display_w = desc->displayW;
        c.display_h = desc->displayH;
        c.max_render_w = desc->maxRenderW;
        c.max_render_h = desc->maxRenderH;
        log("[ours] FSR 2 context %u created: flags 0x%x (HDR %d, display-res mv %d, jittered mv %d, depth inverted %d, "
            "auto exposure %d), max render %ux%u, display %ux%u", c.id, desc->flags, !!(desc->flags & kFfxHdr),
            !!(desc->flags & kFfxDisplayResMv), !!(desc->flags & kFfxMvJittered), !!(desc->flags & kFfxDepthInverted),
            !!(desc->flags & kFfxAutoExposure), desc->maxRenderW, desc->maxRenderH, desc->displayW, desc->displayH);
    }
    return r;
}

int32_t hk_destroy(void* context) {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_contexts.erase(context);
    }
    nr::ours::swap_forget(context);
    return real_destroy(context);
}

// ---- install ------------------------------------------------------------------------------------------------------
bool hook_export(HMODULE m, const char* name, void* detour, void** original) {
    void* target = reinterpret_cast<void*>(GetProcAddress(m, name));
    if (!target) { log("[ours] FSR 2: %s not exported", name); return false; }
    if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK) {
        log("[ours] FSR 2: %s could not be hooked", name);
        return false;
    }
    return true;
}

bool try_install() {
    HMODULE m = GetModuleHandleW(L"ffx_fsr2_api_x64.dll");
    if (!m) return false;
    const bool dispatch = hook_export(m, "ffxFsr2ContextDispatch", reinterpret_cast<void*>(&hk_dispatch),
                                      reinterpret_cast<void**>(&real_dispatch));
    const bool create = hook_export(m, "ffxFsr2ContextCreate", reinterpret_cast<void*>(&hk_create),
                                    reinterpret_cast<void**>(&real_create));
    const bool destroy = hook_export(m, "ffxFsr2ContextDestroy", reinterpret_cast<void*>(&hk_destroy),
                                     reinterpret_cast<void**>(&real_destroy));
    g_hooked = dispatch;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    log("[ours] FSR 2 route: %ls hooked (dispatch %s, create %s, destroy %s)", path, dispatch ? "yes" : "NO",
        create ? "yes" : "NO", destroy ? "yes" : "NO");
    return true;
}

int ini_int(const char* section, const char* key, int fallback) {
    char ini[MAX_PATH * 2];
    std::snprintf(ini, sizeof ini, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
    return int(GetPrivateProfileIntA(section, key, fallback, ini));
}

}  // namespace

namespace nr::ours {

Fsr2Status fsr2_status() {
    Fsr2Status st;
    st.hooked = g_hooked.load();
    st.frames = g_frames.load();
    st.render_w = g_render_w.load(); st.render_h = g_render_h.load();
    st.out_w = g_out_w.load(); st.out_h = g_out_h.load();
    return st;
}

bool fsr2_takes_placement() {
    const unsigned long long last = g_last_dispatch_ms.load();
    return g_enabled.load() && g_hooked.load() && last && GetTickCount64() - last < 1000;
}

void install_modules() {
    install_osd();
    install_sweep();
    if (ini_int("Ours", "Fsr2Hook", 1) == 0) {
        g_enabled = false;
        log("[ours] FSR 2 route off ([Ours] Fsr2Hook = 0)");
        return;
    }
    if (try_install()) return;
    // not loaded yet: watched for a while (a game loads its FSR 2 at start, or when the option is turned on)
    std::thread([] {
        for (int i = 0; i < 1200; ++i) {   // 2 minutes
            Sleep(100);
            if (try_install()) return;
        }
        log("[ours] FSR 2 route: no ffx_fsr2_api_x64.dll in this game");
    }).detach();
}

}  // namespace nr::ours
