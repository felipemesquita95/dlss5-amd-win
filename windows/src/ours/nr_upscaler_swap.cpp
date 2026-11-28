// windows/src/ours/nr_upscaler_swap.cpp - the game's FSR 2 replaced by AMD's current upscaler, inside our FSR 2 hook.
//
// A game with FSR 2 only (Red Dead Redemption 2) hands every frame's inputs to ffxFsr2ContextDispatch; nr_fsr2_hook.cpp
// takes that call. With [Ours] Upscaler set, the same inputs go to AMD's FidelityFX API instead (the signed
// amd_fidelityfx_loader_dx12.dll + amd_fidelityfx_upscaler_dx12.dll in dlssnr-amd\ffx\, never modified), whose upscaler
// offers FSR 3.1 and, on cards and drivers that have it, FSR 4.1 (RX 7000 with Adrenalin 26.6.2 or later: the INT8
// model, from the driver). The game's files are not touched; FSR 2 keeps running whenever the swap cannot.
//
//   [Ours] Upscaler = fsr2   the game's FSR 2 (default)
//                     fsr3   the newest FSR 3.x the runtime offers
//                     fsr4   the newest FSR 4.x (falls back to FSR 2 with a line in the log if none)
//                     best   whatever the runtime offers first (its default: the newest)
// Read again about once a second: a change destroys our contexts and the next frame starts a new one (history reset),
// so the automatic round (F8) can compare them.

#include "ours/nr_ours_bridge.hpp"
#include "nr_pe_log.hpp"

#include <d3d12.h>
#include <windows.h>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "upscalers/include/ffx_upscale.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using nr::pe::log;

using PFN_ffxCreateContext = ffxReturnCode_t (*)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using PFN_ffxDestroyContext = ffxReturnCode_t (*)(ffxContext*, const ffxAllocationCallbacks*);
using PFN_ffxQuery = ffxReturnCode_t (*)(ffxContext*, ffxQueryDescHeader*);
using PFN_ffxDispatch = ffxReturnCode_t (*)(ffxContext*, const ffxDispatchDescHeader*);

struct Api {
    bool tried = false;
    HMODULE dll = nullptr;
    PFN_ffxCreateContext create = nullptr;
    PFN_ffxDestroyContext destroy = nullptr;
    PFN_ffxQuery query = nullptr;
    PFN_ffxDispatch dispatch = nullptr;
};

enum class Want { Fsr2, Fsr3, Fsr4, Best };

struct Ours {
    ffxContext ctx = nullptr;
    uint32_t max_w = 0, max_h = 0, out_w = 0, out_h = 0;
    bool failed = false;   // creating it failed: FSR 2 until the setting changes
};

std::mutex g_lock;
Api g_api;
std::unordered_map<void*, Ours> g_ours;   // by the game's FSR 2 context
Want g_want = Want::Fsr2;
ULONGLONG g_read_ms = 0;
// what runs, for the OSD: written here under g_lock, read from the OSD without it (two buffers, swapped)
char g_names[2][96] = {"FSR 2 (game)", "FSR 2 (game)"};
std::atomic<int> g_name_i{0};
std::string g_name = "FSR 2 (game)";

void set_name(const std::string& n) {
    g_name = n;
    const int next = 1 - g_name_i.load();
    std::snprintf(g_names[next], sizeof g_names[next], "%s", n.c_str());
    g_name_i = next;
}

Want read_want() {
    char ini[MAX_PATH * 2], v[16] = {};
    std::snprintf(ini, sizeof ini, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
    GetPrivateProfileStringA("Ours", "Upscaler", "fsr2", v, sizeof v, ini);
    if (!_stricmp(v, "fsr3") || !_stricmp(v, "fsr31")) return Want::Fsr3;
    if (!_stricmp(v, "fsr4") || !_stricmp(v, "fsr41")) return Want::Fsr4;
    if (!_stricmp(v, "best")) return Want::Best;
    return Want::Fsr2;
}

const char* want_text(Want w) {
    switch (w) {
        case Want::Fsr3: return "fsr3";
        case Want::Fsr4: return "fsr4";
        case Want::Best: return "best";
        default: return "fsr2";
    }
}

bool load_api() {
    if (g_api.tried) return g_api.dll != nullptr;
    g_api.tried = true;
    char dir[MAX_PATH * 2];
    std::snprintf(dir, sizeof dir, "%s\\dlssnr-amd\\ffx", nr::pe::module_folder());
    const std::string path = std::string(dir) + "\\amd_fidelityfx_loader_dx12.dll";
    // its effect DLLs beside it: the loader finds them in its own folder
    g_api.dll = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_api.dll) {
        log("[ours] upscaler swap: %s not found or not loadable (error %lu): FSR 2 stays", path.c_str(), GetLastError());
        return false;
    }
    g_api.create = reinterpret_cast<PFN_ffxCreateContext>(GetProcAddress(g_api.dll, "ffxCreateContext"));
    g_api.destroy = reinterpret_cast<PFN_ffxDestroyContext>(GetProcAddress(g_api.dll, "ffxDestroyContext"));
    g_api.query = reinterpret_cast<PFN_ffxQuery>(GetProcAddress(g_api.dll, "ffxQuery"));
    g_api.dispatch = reinterpret_cast<PFN_ffxDispatch>(GetProcAddress(g_api.dll, "ffxDispatch"));
    if (!g_api.create || !g_api.destroy || !g_api.query || !g_api.dispatch) {
        log("[ours] upscaler swap: the loader lacks the FidelityFX API exports: FSR 2 stays");
        FreeLibrary(g_api.dll);
        g_api.dll = nullptr;
        return false;
    }
    log("[ours] upscaler swap: FidelityFX API loaded from %s", path.c_str());
    return true;
}

// A context the GPU may still be using (the frames in flight recorded its dispatches): destroyed some frames later,
// not at once. Destroying it at once hung the GPU (TDR) on a switch back from FSR 3.1 to FSR 4.1.
struct Retired { ffxContext ctx; int frames_left; };
std::vector<Retired> g_retired;
constexpr int kRetireFrames = 8;

void retire(ffxContext& ctx) {
    if (ctx) g_retired.push_back({ctx, kRetireFrames});
    ctx = nullptr;
}

// once a game frame (each FSR 2 dispatch)
void tick_retired() {
    for (size_t i = 0; i < g_retired.size();) {
        if (--g_retired[i].frames_left > 0) { ++i; continue; }
        if (g_api.destroy) g_api.destroy(&g_retired[i].ctx, nullptr);
        g_retired.erase(g_retired.begin() + std::ptrdiff_t(i));
    }
}

void drop_all() {
    for (auto& [game, o] : g_ours) retire(o.ctx);
    g_ours.clear();
}

// The setting, about once a second; a change starts every context again.
void poll_setting() {
    const ULONGLONG now = GetTickCount64();
    if (g_read_ms && now - g_read_ms < 1000) return;
    g_read_ms = now;
    const Want w = read_want();
    if (w == g_want) return;
    log("[ours] upscaler swap: [Ours] Upscaler %s -> %s", want_text(g_want), want_text(w));
    g_want = w;
    if (g_api.dll) drop_all();
    if (w == Want::Fsr2) set_name("FSR 2 (game)");
}

int major_of(const char* name) {
    if (!name) return 0;
    for (const char* p = name; *p; ++p)
        if (*p >= '1' && *p <= '9') return *p - '0';
    return 0;
}

// The version to ask for (0: the runtime's default), per the setting; false: none fits.
bool pick_version(ID3D12Device* device, uint64_t* id, std::string* name) {
    *id = 0;
    uint64_t count = 0;
    ffxQueryDescGetVersions q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = device;
    q.outputCount = &count;
    if (g_api.query(nullptr, &q.header) != FFX_API_RETURN_OK || !count) {
        log("[ours] upscaler swap: no upscaler versions offered");
        return false;
    }
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count, nullptr);
    q.versionIds = ids.data();
    q.versionNames = names.data();
    if (g_api.query(nullptr, &q.header) != FFX_API_RETURN_OK) return false;
    std::string all;
    for (uint64_t i = 0; i < count; ++i) { all += i ? ", " : ""; all += names[i] ? names[i] : "?"; }
    log("[ours] upscaler swap: versions offered on this card and driver: %s", all.c_str());
    const int major = g_want == Want::Fsr3 ? 3 : g_want == Want::Fsr4 ? 4 : 0;
    for (uint64_t i = 0; i < count; ++i) {   // the runtime lists the newest first
        if (major && major_of(names[i]) != major) continue;
        *id = ids[i];
        *name = names[i] ? names[i] : "?";
        return true;
    }
    log("[ours] upscaler swap: no FSR %d.x here: FSR 2 stays", major);
    return false;
}

uint32_t state_of(uint32_t fsr2) {   // FSR 2's FfxResourceStates -> the FidelityFX API's
    uint32_t s = 0;
    if (fsr2 & (1u << 0)) s |= FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    if (fsr2 & (1u << 1)) s |= FFX_API_RESOURCE_STATE_COMPUTE_READ;
    if (fsr2 & (1u << 2)) s |= FFX_API_RESOURCE_STATE_COPY_SRC;
    if (fsr2 & (1u << 3)) s |= FFX_API_RESOURCE_STATE_COPY_DEST;
    return s ? s : FFX_API_RESOURCE_STATE_COMPUTE_READ;
}

bool create_for(const nr::ours::UpscaleContext& gc, const nr::ours::UpscaleCall& c, Ours& o) {
    ID3D12Device* device = nullptr;
    if (FAILED(c.cmd->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    uint64_t version = 0;
    std::string vname;
    const bool picked = pick_version(device, &version, &vname);
    if (!picked) { device->Release(); return false; }

    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    // FSR 2's create flags 0..6 mean the same in the FidelityFX API (HDR, display-res mv, jitter cancellation, depth
    // inverted, depth infinite, auto exposure, dynamic resolution); 7 (1D textures) and 8 (debug) are left out
    desc.flags = gc.fsr2_flags & 0x7fu;
    o.max_w = gc.max_render_w ? gc.max_render_w : c.render_w;
    o.max_h = gc.max_render_h ? gc.max_render_h : c.render_h;
    o.out_w = c.out_w;
    o.out_h = c.out_h;
    desc.maxRenderSize = {o.max_w, o.max_h};
    desc.maxUpscaleSize = {o.out_w, o.out_h};
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;
    desc.header.pNext = &backend.header;
    ffxOverrideVersion over{};
    over.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    over.versionId = version;
    if (version) backend.header.pNext = &over.header;

    const ffxReturnCode_t r = g_api.create(&o.ctx, &desc.header, nullptr);
    device->Release();
    if (r != FFX_API_RETURN_OK || !o.ctx) {
        log("[ours] upscaler swap: creating %s failed (code %u): FSR 2 stays", vname.c_str(), r);
        o.ctx = nullptr;
        return false;
    }
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const bool known = g_api.query(&o.ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName;
    set_name(std::string("FSR ") + (known ? pv.versionName : vname.c_str()));
    log("[ours] upscaler swap: %s running in place of FSR 2 (flags 0x%x, max render %ux%u, output %ux%u)",
        g_name.c_str(), desc.flags, o.max_w, o.max_h, o.out_w, o.out_h);
    return true;
}

}  // namespace

namespace nr::ours {

bool swap_upscale(const UpscaleContext& gc, const UpscaleCall& c) {
    std::lock_guard<std::mutex> lock(g_lock);
    poll_setting();
    tick_retired();
    if (g_want == Want::Fsr2 || !c.cmd || !c.colour || !c.output) return false;
    if (!load_api()) return false;

    Ours& o = g_ours[gc.game];
    if (o.failed) return false;
    // a bigger frame than ours was made for: a new one
    if (o.ctx && (c.render_w > o.max_w || c.render_h > o.max_h || c.out_w != o.out_w || c.out_h != o.out_h)) {
        retire(o.ctx);
    }
    if (!o.ctx && !create_for(gc, c, o)) {
        o.failed = true;
        set_name("FSR 2 (game; swap failed, see the log)");
        return false;
    }

    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = c.cmd;
    d.color = ffxApiGetResourceDX12(c.colour, state_of(c.colour_state));
    d.depth = ffxApiGetResourceDX12(c.depth, state_of(c.depth_state));
    d.motionVectors = ffxApiGetResourceDX12(c.motion, state_of(c.motion_state));
    if (c.exposure) d.exposure = ffxApiGetResourceDX12(c.exposure, state_of(c.exposure_state));
    if (c.reactive) d.reactive = ffxApiGetResourceDX12(c.reactive, state_of(c.reactive_state));
    if (c.transparency) d.transparencyAndComposition = ffxApiGetResourceDX12(c.transparency, state_of(c.transparency_state));
    d.output = ffxApiGetResourceDX12(c.output, state_of(c.output_state));
    d.jitterOffset = {c.jitter_x, c.jitter_y};
    d.motionVectorScale = {c.mv_x, c.mv_y};
    d.renderSize = {c.render_w, c.render_h};
    d.upscaleSize = {c.out_w, c.out_h};
    d.enableSharpening = c.sharpen;
    d.sharpness = c.sharpness;
    d.frameTimeDelta = c.frame_ms;
    d.preExposure = c.pre_exposure > 0.f ? c.pre_exposure : 1.f;
    d.reset = c.reset;
    d.cameraNear = c.cam_near;
    d.cameraFar = c.cam_far;
    d.cameraFovAngleVertical = c.cam_fov;
    d.viewSpaceToMetersFactor = 1.f;
    d.flags = 0;
    const ffxReturnCode_t r = g_api.dispatch(&o.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        static int logged = 0;
        if (logged++ < 5) log("[ours] upscaler swap: dispatch failed (code %u): this frame by FSR 2", r);
        return false;
    }
    return true;
}

void swap_forget(void* game_context) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_ours.find(game_context);
    if (it == g_ours.end()) return;
    retire(it->second.ctx);
    g_ours.erase(it);
}

const char* swap_name() { return g_names[g_name_i.load()]; }

}  // namespace nr::ours
