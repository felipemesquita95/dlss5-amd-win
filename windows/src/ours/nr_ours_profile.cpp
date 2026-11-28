// windows/src/ours/nr_ours_profile.cpp - see nr_ours_profile.hpp.

#include "ours/nr_ours_profile.hpp"
#include "nr_pe_log.hpp"

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>

namespace nr::ours::profile {
namespace {

using nr::pe::log;

struct State {
    std::mutex lock;
    int enabled = -1;                  // -1 not read yet
    ID3D12Device* device = nullptr;
    ID3D12QueryHeap* heap = nullptr;
    ID3D12Resource* readback = nullptr;
    uint32_t capacity = 0;             // stamps the heap holds
    uint64_t hz = 0;
    ULONGLONG last_ms = 0;
    bool recording = false;            // between begin and end
    bool pending = false;              // a resolved frame waits for its readback
    uint32_t dispatches = 0, w = 0, h = 0;
    std::vector<std::string> names;    // the pending frame's kernels, by dispatch
    // totals over the profiled frames, by kernel, for each tag (the round's combination; "" outside it)
    struct Sum { uint64_t calls = 0; double ms = 0.0; };
    struct Totals { std::map<std::string, Sum> sums; double frames_ms = 0.0; uint64_t frames = 0; uint32_t w = 0, h = 0; };
    std::map<std::string, Totals> tags;
    std::string tag;          // the totals being added to
    std::string pending_tag;  // the pending frame's
    std::string play_key;     // outside the round: "(play) <network>", so each network keeps its own totals
    bool forced = false;
};
State g;

bool enabled() {
    if (g.forced) return true;
    if (g.enabled < 0) {
        char ini[MAX_PATH * 2];
        std::snprintf(ini, sizeof ini, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
        g.enabled = GetPrivateProfileIntA("Ours", "Profile", 0, ini) ? 1 : 0;
        if (g.enabled) log("[ours] profile on: one network frame about every 2 s, per dispatch -> dlssnr-amd-profile.csv");
    }
    return g.enabled == 1;
}

bool ensure(ID3D12GraphicsCommandList* cmd, uint32_t stamps) {
    if (g.heap && g.capacity >= stamps) return true;
    if (!g.device && FAILED(cmd->GetDevice(IID_PPV_ARGS(&g.device)))) return false;
    if (g.heap) { g.heap->Release(); g.heap = nullptr; }
    if (g.readback) { g.readback->Release(); g.readback = nullptr; }
    g.capacity = std::max<uint32_t>(stamps, 256);
    D3D12_QUERY_HEAP_DESC qh{};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = g.capacity;
    if (FAILED(g.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g.heap)))) { g.heap = nullptr; return false; }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = uint64_t(g.capacity) * 8;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&g.readback)))) { g.readback = nullptr; return false; }
    if (!g.hz) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* q = nullptr;
        if (SUCCEEDED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) && q) { q->GetTimestampFrequency(&g.hz); q->Release(); }
    }
    return g.hz != 0;
}

// The pending frame's stamps, read and summed; the totals written out.
void collect() {
    if (!g.pending) return;
    g.pending = false;
    uint64_t* t = nullptr;
    const D3D12_RANGE r{0, size_t(g.dispatches + 1) * 8};
    if (FAILED(g.readback->Map(0, &r, reinterpret_cast<void**>(&t))) || !t) return;
    std::vector<uint64_t> ts(t, t + g.dispatches + 1);
    const D3D12_RANGE none{0, 0};
    g.readback->Unmap(0, &none);
    if (ts.back() <= ts.front()) return;   // not executed (a recording dropped): nothing counted
    State::Totals& tt = g.tags[g.pending_tag];
    if (tt.w != g.w || tt.h != g.h) { tt = State::Totals{}; tt.w = g.w; tt.h = g.h; }   // a new size: new totals
    const double tick_ms = 1000.0 / double(g.hz);
    for (uint32_t i = 0; i < g.dispatches; ++i) {
        const double ms = ts[i + 1] > ts[i] ? double(ts[i + 1] - ts[i]) * tick_ms : 0.0;
        State::Sum& s = tt.sums[i < g.names.size() ? g.names[i] : "?"];
        ++s.calls;
        s.ms += ms;
    }
    tt.frames_ms += double(ts.back() - ts.front()) * tick_ms;
    ++tt.frames;

    char path[MAX_PATH * 2];
    std::snprintf(path, sizeof path, "%s\\dlssnr-amd-profile.csv", nr::pe::module_folder());
    if (FILE* f = std::fopen(path, "w")) {
        std::fprintf(f, "setting,kernel,calls_per_frame,ms_per_frame,share_percent,network_size,frames,network_ms_per_frame\n");
        for (auto& [tag, t] : g.tags) {
            if (!t.frames) continue;
            std::vector<std::pair<std::string, State::Sum>> rows(t.sums.begin(), t.sums.end());
            std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.second.ms > b.second.ms; });
            for (auto& [name, s] : rows)
                std::fprintf(f, "%s,%s,%.2f,%.3f,%.1f,%ux%u,%llu,%.3f\n", tag.c_str(), name.c_str(),
                             double(s.calls) / double(t.frames), s.ms / double(t.frames), 100.0 * s.ms / t.frames_ms, t.w, t.h,
                             (unsigned long long)t.frames, t.frames_ms / double(t.frames));
        }
        std::fclose(f);
    }
    if (tt.frames == 1 || tt.frames % 10 == 0) {
        std::vector<std::pair<std::string, State::Sum>> rows(tt.sums.begin(), tt.sums.end());
        std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.second.ms > b.second.ms; });
        log("[ours] profile [%s] (%llu frames, network %ux%u, %.2f ms a frame): heaviest kernels",
            g.pending_tag.c_str(), (unsigned long long)tt.frames, g.w, g.h,
            tt.frames_ms / double(tt.frames));
        for (size_t i = 0; i < rows.size() && i < 12; ++i)
            log("[ours]   %5.1f%%  %6.3f ms  x%.0f  %s", 100.0 * rows[i].second.ms / tt.frames_ms,
                rows[i].second.ms / double(tt.frames), double(rows[i].second.calls) / double(tt.frames), rows[i].first.c_str());
    }
}

}  // namespace

bool begin(ID3D12GraphicsCommandList* cmd, uint32_t dispatches, uint32_t width, uint32_t height) {
    if (!cmd || !dispatches || !enabled()) return false;
    std::lock_guard<std::mutex> lock(g.lock);
    const ULONGLONG now = GetTickCount64();
    if (g.recording || (g.last_ms && now - g.last_ms < (g.forced ? 400u : 2000u))) return false;
    collect();   // the previous profiled frame: executed long ago
    if (!ensure(cmd, dispatches + 1)) return false;
    if (g.tag.empty()) {
        char ini[MAX_PATH * 2], model[64] = {};
        std::snprintf(ini, sizeof ini, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
        GetPrivateProfileStringA("Network", "Model", "CC_SMALL_FP8", model, sizeof model, ini);
        char lv[8] = {};
        GetPrivateProfileStringA("Network", "OptimizedLayers", "3", lv, sizeof lv, ini);
        g.play_key = std::string("(play) ") + model;
        if (g.play_key.find("OPTIMIZED") != std::string::npos) g.play_key += std::string(" L") + lv;
    }
    g.last_ms = now;
    g.recording = true;
    g.dispatches = dispatches;
    g.w = width; g.h = height;
    return true;
}

void stamp(ID3D12GraphicsCommandList* cmd, uint32_t index) {
    if (!g.recording || index > g.dispatches) return;
    cmd->EndQuery(g.heap, D3D12_QUERY_TYPE_TIMESTAMP, index);
}

void end(ID3D12GraphicsCommandList* cmd, std::vector<std::string> names) {
    std::lock_guard<std::mutex> lock(g.lock);
    if (!g.recording) return;
    g.recording = false;
    cmd->ResolveQueryData(g.heap, D3D12_QUERY_TYPE_TIMESTAMP, 0, g.dispatches + 1, g.readback, 0);
    g.names = std::move(names);
    g.pending_tag = g.tag.empty() ? g.play_key : g.tag;
    g.pending = true;
}

void force(bool on) {
    std::lock_guard<std::mutex> lock(g.lock);
    g.forced = on;
    g.last_ms = 0;   // the next network frame is profiled
}

void set_tag(const std::string& tag) {
    std::lock_guard<std::mutex> lock(g.lock);
    g.tag = tag;
    g.last_ms = 0;
}

std::vector<Top> top(size_t n, float* network_ms) {
    std::lock_guard<std::mutex> lock(g.lock);
    std::vector<Top> out;
    *network_ms = 0.f;
    const auto it = g.tags.find(g.tag);
    if (it == g.tags.end() || !it->second.frames) return out;
    const State::Totals& t = it->second;
    *network_ms = float(t.frames_ms / double(t.frames));
    std::vector<std::pair<std::string, State::Sum>> rows(t.sums.begin(), t.sums.end());
    std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.second.ms > b.second.ms; });
    for (size_t i = 0; i < rows.size() && i < n; ++i)
        out.push_back({rows[i].first, float(rows[i].second.ms / double(t.frames)), float(100.0 * rows[i].second.ms / t.frames_ms)});
    return out;
}

}  // namespace nr::ours::profile
