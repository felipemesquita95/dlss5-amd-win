// windows/tools/fsr_offline.cpp - AMD's upscaler (FidelityFX API: FSR 3.1 / FSR 4.x) on one still picture, with no game.
//
// What the upscaler swap (windows/src/ours/nr_upscaler_swap.cpp) would run, outside the game: which versions this card
// and driver offer, what one costs in GPU time, and what it makes of a picture (e.g. NR's output from test_d3d12_offline).
//   fsr_offline.exe --dll DIR --in FILE W H --out FILE OW OH [--version fsr3|fsr4|best] [--frames N] [--sharpness S]
// FILE: R10G10B10A2 pixels, rows packed (ffmpeg -pix_fmt x2bgr10le -f rawvideo). The same picture is given every frame
// with the upscaler's own jitter sequence, zero motion and a flat depth, so its history converges as on a still camera.
// It is not the game: no motion, no disocclusion - a check of availability, cost and look, not of ghosting.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "upscalers/include/ffx_upscale.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using PFN_Create = ffxReturnCode_t (*)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using PFN_Destroy = ffxReturnCode_t (*)(ffxContext*, const ffxAllocationCallbacks*);
using PFN_Query = ffxReturnCode_t (*)(ffxContext*, ffxQueryDescHeader*);
using PFN_Dispatch = ffxReturnCode_t (*)(ffxContext*, const ffxDispatchDescHeader*);

[[noreturn]] void fail(const char* what) {
    std::printf("FAIL: %s\n", what);
    std::exit(1);
}

ID3D12Resource* make_tex(ID3D12Device* d, uint32_t w, uint32_t h, DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES s) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
    rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = nullptr;
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, s, nullptr, IID_PPV_ARGS(&r)))) fail("texture");
    return r;
}

ID3D12Resource* make_buf(ID3D12Device* d, D3D12_HEAP_TYPE t, uint64_t n, D3D12_RESOURCE_STATES s) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = t;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = n; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, s, nullptr, IID_PPV_ARGS(&r)))) fail("buffer");
    return r;
}

struct Gpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    HANDLE ev = nullptr;
    void submit_wait() {
        list->Close();
        ID3D12CommandList* l[] = {list};
        q->ExecuteCommandLists(1, l);
        q->Signal(fence, ++value);
        fence->SetEventOnCompletion(value, ev);
        WaitForSingleObject(ev, INFINITE);
        alloc->Reset();
        list->Reset(alloc, nullptr);
    }
};

void barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    l->ResourceBarrier(1, &br);
}

// One texture filled from rows of 4-byte texels (`pixel(x, y)`), left in NON_PIXEL_SHADER_RESOURCE.
template <class F>
ID3D12Resource* filled(Gpu& g, uint32_t w, uint32_t h, DXGI_FORMAT f, F pixel) {
    ID3D12Resource* t = make_tex(g.dev, w, h, f, false, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_DESC td = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0; UINT64 rb = 0, total = 0;
    g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &rb, &total);
    ID3D12Resource* up = make_buf(g.dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* m = nullptr;
    up->Map(0, nullptr, reinterpret_cast<void**>(&m));
    for (uint32_t y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(m + uint64_t(y) * fp.Footprint.RowPitch);
        for (uint32_t x = 0; x < w; ++x) row[x] = pixel(x, y);
    }
    up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = t; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(g.list, t, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.submit_wait();
    up->Release();
    return t;
}

int major_of(const char* n) {
    for (const char* p = n ? n : ""; *p; ++p)
        if (*p >= '1' && *p <= '9') return *p - '0';
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char *dll_dir = ".", *in_path = nullptr, *out_path = nullptr, *want = "best";
    uint32_t W = 0, H = 0, OW = 0, OH = 0;
    int frames = 64;
    float sharpness = 0.f;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--dll") && i + 1 < argc) dll_dir = argv[++i];
        else if (!std::strcmp(argv[i], "--in") && i + 3 < argc) { in_path = argv[++i]; W = std::atoi(argv[++i]); H = std::atoi(argv[++i]); }
        else if (!std::strcmp(argv[i], "--out") && i + 3 < argc) { out_path = argv[++i]; OW = std::atoi(argv[++i]); OH = std::atoi(argv[++i]); }
        else if (!std::strcmp(argv[i], "--version") && i + 1 < argc) want = argv[++i];
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames = (std::max)(8, std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--sharpness") && i + 1 < argc) sharpness = float(std::atof(argv[++i]));
    }
    if (!in_path || !out_path || !W || !H || !OW || !OH) fail("usage: --dll DIR --in FILE W H --out FILE OW OH [--version fsr3|fsr4|best]");

    std::vector<uint32_t> pixels(size_t(W) * H);
    {
        FILE* f = std::fopen(in_path, "rb");
        if (!f || std::fread(pixels.data(), 4, pixels.size(), f) != pixels.size()) fail("input picture size");
        std::fclose(f);
    }

    const std::string loader = std::string(dll_dir) + "\\amd_fidelityfx_loader_dx12.dll";
    HMODULE m = LoadLibraryExA(loader.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) fail("amd_fidelityfx_loader_dx12.dll not loadable");
    auto create = reinterpret_cast<PFN_Create>(GetProcAddress(m, "ffxCreateContext"));
    auto destroy = reinterpret_cast<PFN_Destroy>(GetProcAddress(m, "ffxDestroyContext"));
    auto query = reinterpret_cast<PFN_Query>(GetProcAddress(m, "ffxQuery"));
    auto dispatch = reinterpret_cast<PFN_Dispatch>(GetProcAddress(m, "ffxDispatch"));
    if (!create || !destroy || !query || !dispatch) fail("loader exports");

    Gpu g;
    IDXGIFactory6* fac = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&fac));
    IDXGIAdapter1* ad = nullptr;
    fac->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
    DXGI_ADAPTER_DESC1 add{};
    ad->GetDesc1(&add);
    std::printf("GPU: %ls\n", add.Description);
    if (FAILED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.dev)))) fail("device");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc, nullptr, IID_PPV_ARGS(&g.list));
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    g.ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);

    // the versions offered here
    uint64_t count = 0;
    ffxQueryDescGetVersions vq{};
    vq.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    vq.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    vq.device = g.dev;
    vq.outputCount = &count;
    if (query(nullptr, &vq.header) != FFX_API_RETURN_OK || !count) fail("no upscaler versions");
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    vq.versionIds = ids.data();
    vq.versionNames = names.data();
    query(nullptr, &vq.header);
    std::printf("Versions offered:");
    for (uint64_t i = 0; i < count; ++i) std::printf(" [%s]", names[i] ? names[i] : "?");
    std::printf("\n");
    const int major = !std::strcmp(want, "fsr2") ? 2 : !std::strcmp(want, "fsr3") ? 3 : !std::strcmp(want, "fsr4") ? 4 : 0;
    int pick = -1;
    for (uint64_t i = 0; i < count && pick < 0; ++i)
        if (!major || major_of(names[i]) == major) pick = int(i);
    if (pick < 0) { std::printf("RESULT: no FSR %d.x offered on this card and driver\n", major); return 2; }

    ffxCreateContextDescUpscale cd{};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cd.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;   // a display picture: sRGB, LDR, no auto exposure
    cd.maxRenderSize = {W, H};
    cd.maxUpscaleSize = {OW, OH};
    ffxCreateBackendDX12Desc be{};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.device = g.dev;
    ffxOverrideVersion ov{};
    ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ov.versionId = ids[pick];
    cd.header.pNext = &be.header;
    be.header.pNext = &ov.header;
    ffxContext ctx = nullptr;
    const ffxReturnCode_t cr = create(&ctx, &cd.header, nullptr);
    if (cr != FFX_API_RETURN_OK) { std::printf("FAIL: create %s: code %u\n", names[pick], cr); return 1; }
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    query(&ctx, &pv.header);
    std::printf("Running: %s (%ux%u -> %ux%u)\n", pv.versionName ? pv.versionName : names[pick], W, H, OW, OH);

    ID3D12Resource* colour = filled(g, W, H, DXGI_FORMAT_R10G10B10A2_UNORM, [&](uint32_t x, uint32_t y) { return pixels[size_t(y) * W + x]; });
    const float half = 0.5f;
    uint32_t half_bits;
    std::memcpy(&half_bits, &half, 4);
    ID3D12Resource* depth = filled(g, W, H, DXGI_FORMAT_R32_FLOAT, [&](uint32_t, uint32_t) { return half_bits; });
    ID3D12Resource* motion = filled(g, W, H, DXGI_FORMAT_R16G16_FLOAT, [&](uint32_t, uint32_t) { return 0u; });
    ID3D12Resource* output = make_tex(g.dev, OW, OH, DXGI_FORMAT_R10G10B10A2_UNORM, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    int32_t phases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount pc{};
    pc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    pc.renderWidth = W; pc.displayWidth = OW; pc.pOutPhaseCount = &phases;
    query(&ctx, &pc.header);

    ID3D12QueryHeap* qh = nullptr;
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2;
    g.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh));
    ID3D12Resource* ts = make_buf(g.dev, D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t hz = 0;
    g.q->GetTimestampFrequency(&hz);
    std::vector<double> ms;

    for (int f = 0; f < frames; ++f) {
        float jx = 0, jy = 0;
        ffxQueryDescUpscaleGetJitterOffset jo{};
        jo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
        jo.index = f; jo.phaseCount = phases > 0 ? phases : 8; jo.pOutX = &jx; jo.pOutY = &jy;
        query(&ctx, &jo.header);
        ffxDispatchDescUpscale d{};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = g.list;
        d.color = ffxApiGetResourceDX12(colour, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.output = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        d.jitterOffset = {jx, jy};
        d.motionVectorScale = {float(W), float(H)};
        d.renderSize = {W, H};
        d.upscaleSize = {OW, OH};
        d.enableSharpening = sharpness > 0.f;
        d.sharpness = sharpness;
        d.frameTimeDelta = 16.6f;
        d.preExposure = 1.f;
        d.reset = f == 0;
        d.cameraNear = 0.1f; d.cameraFar = 1000.f; d.cameraFovAngleVertical = 1.0f;
        d.viewSpaceToMetersFactor = 1.f;
        d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
        g.list->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        const ffxReturnCode_t r = dispatch(&ctx, &d.header);
        g.list->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        g.list->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts, 0);
        if (r != FFX_API_RETURN_OK) { std::printf("FAIL: dispatch code %u\n", r); return 1; }
        g.submit_wait();
        uint64_t* t = nullptr;
        ts->Map(0, nullptr, reinterpret_cast<void**>(&t));
        ms.push_back(double(t[1] - t[0]) * 1000.0 / double(hz));
        ts->Unmap(0, nullptr);
    }
    std::vector<double> tail(ms.begin() + ms.size() / 2, ms.end());
    std::sort(tail.begin(), tail.end());
    std::printf("RESULT: %s  GPU %.3f ms (median of the last %zu frames)\n", pv.versionName ? pv.versionName : names[pick],
                tail[tail.size() / 2], tail.size());

    // the output, read back
    D3D12_RESOURCE_DESC od = output->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0; UINT64 rb = 0, total = 0;
    g.dev->GetCopyableFootprints(&od, 0, 1, 0, &fp, &rows, &rb, &total);
    ID3D12Resource* back = make_buf(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(g.list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    src.pResource = output; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = back; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    g.submit_wait();
    uint8_t* mm = nullptr;
    back->Map(0, nullptr, reinterpret_cast<void**>(&mm));
    FILE* f = std::fopen(out_path, "wb");
    if (!f) fail("output file");
    for (uint32_t y = 0; y < OH; ++y) std::fwrite(mm + uint64_t(y) * fp.Footprint.RowPitch, 4, OW, f);
    std::fclose(f);
    back->Unmap(0, nullptr);
    destroy(&ctx, nullptr);
    std::printf("Output: %s\n", out_path);
    return 0;
}
