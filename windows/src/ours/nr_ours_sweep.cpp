// windows/src/ours/nr_ours_sweep.cpp - an automatic round of NR settings on the player's own card, shown in the OSD.
//
// [Ours] SweepKey (F8 by default) starts the rounds, and stops them. Play on: the combinations are gone through again and
// again (each about 12 s), so each one is measured in many scenes and its numbers are averaged. Every combination of
//   network   CC_SMALL_FP8, CC_SMALL_FP8_EXPERIMENTAL
//   passes    1, 2 (legacy: the network twice), 2 fast (the network once, its change strengthened)
//   scale     NRResolutionScale 1.0, 0.85, 0.7 (the network below the frame)
// is written to dlssnr-amd.ini (the plugin takes it within a second), left to settle (the network rebuilt when it must
// be), measured for 5 s - the frame rate where the OSD is drawn, NR's GPU time from the plugin's status - and shot with
// NR Control's screenshot (the same frame without and with NR, in NR Screenshots). The OSD shows the round's progress
// and the results so far; dlssnr-amd-sweep.csv keeps them. The settings the round changed are put back at its end.

#include "ours/nr_ours_bridge.hpp"
#include "nr_control_shared.hpp"
#include "nr_pe_control.hpp"
#include "nr_pe_log.hpp"
#include "nr_screenshot.hpp"
#include "ours/nr_ours_profile.hpp"

#include "imgui.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using nr::pe::log;

std::string ini_path() {
    char b[MAX_PATH * 2];
    std::snprintf(b, sizeof b, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
    return b;
}
std::string get(const char* sec, const char* key, const char* def) {
    char v[128] = {};
    GetPrivateProfileStringA(sec, key, def, v, sizeof v, ini_path().c_str());
    return v;
}
void put(const char* sec, const char* key, const std::string& v) {
    WritePrivateProfileStringA(sec, key, v.c_str(), ini_path().c_str());
}
bool has_section(const char* sec) {
    char buf[64] = {};
    return GetPrivateProfileSectionA(sec, buf, sizeof buf, ini_path().c_str()) > 0;
}

// One combination: a name and the ini values it sets ("Layer" = the layer section in use: [Layer1], else [RenoDX]).
struct Set { std::string sec, key, value; };
struct Combo { std::string name; std::vector<Set> sets; };

// The default round: network x passes x resolution scale (18).
std::vector<Combo> default_combos() {
    std::vector<Combo> v;
    for (const char* m : {"CC_SMALL_FP8", "CC_SMALL_FP8_EXPERIMENTAL"})
        for (int p = 0; p < 3; ++p)
            for (const char* sc : {"1.00", "0.85", "0.70"}) {
                char name[96];
                std::snprintf(name, sizeof name, "%s | %d%s pass | scale %s", std::strstr(m, "EXPERIMENTAL") ? "EXPERIMENTAL" : "CC_SMALL",
                              p == 0 ? 1 : 2, p == 2 ? " fast" : "", sc);
                v.push_back({name, {{"Network", "Model", m}, {"Layer", "NRPasses", p == 0 ? "1" : "2"},
                                    {"Layer", "NRPassesMode", p == 2 ? "fast" : "legacy"}, {"Layer", "NRResolutionScale", sc}}});
            }
    return v;
}

// A round of one's own: [OursSweep] Count = N, C1 .. CN = "name | Section.Key=value; Section.Key=value; ..."
// (the name is everything before the last '|').
std::vector<Combo> ini_combos() {
    std::vector<Combo> v;
    const int n = std::atoi(get("OursSweep", "Count", "0").c_str());
    for (int i = 1; i <= n && i <= 64; ++i) {
        char k[8];
        std::snprintf(k, sizeof k, "C%d", i);
        char line[1024] = {};
        GetPrivateProfileStringA("OursSweep", k, "", line, sizeof line, ini_path().c_str());
        std::string l = line;
        const size_t bar = l.rfind('|');
        if (bar == std::string::npos) continue;
        Combo c;
        c.name = l.substr(0, bar);
        while (!c.name.empty() && c.name.back() == ' ') c.name.pop_back();
        std::string rest = l.substr(bar + 1);
        size_t at = 0;
        while (at <= rest.size()) {
            size_t end = rest.find(';', at);
            if (end == std::string::npos) end = rest.size();
            std::string item = rest.substr(at, end - at);
            at = end + 1;
            while (!item.empty() && item.front() == ' ') item.erase(0, 1);
            while (!item.empty() && item.back() == ' ') item.pop_back();
            const size_t dot = item.find('.'), eq = item.find('=');
            if (dot == std::string::npos || eq == std::string::npos || eq < dot) continue;
            c.sets.push_back({item.substr(0, dot), item.substr(dot + 1, eq - dot - 1), item.substr(eq + 1)});
        }
        if (!c.sets.empty()) v.push_back(c);
    }
    return v;
}

struct Result { std::string label; float fps = 0.f, ms = 0.f, nr_ms = 0.f; int samples = 0; std::string heaviest; };   // averages over its turns

// what the OSD shows (the round's thread writes, the presenting thread reads)
std::mutex g_lock;
std::atomic<bool> g_running{false}, g_cancel{false};
int g_index = 0, g_total = 0, g_round = 0;
std::string g_now, g_phase;
std::vector<Result> g_results;
int g_key = VK_F8;
char g_key_name[8] = "F8";

void set_phase(const std::string& now, const std::string& phase) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_now = now;
    g_phase = phase;
}

const nr::control::Shared* status() { return nr::pe::control::page(); }

// waits `ms` (cancelled: false)
bool wait(int ms) {
    for (int t = 0; t < ms; t += 100) {
        if (g_cancel) return false;
        Sleep(100);
    }
    return true;
}

void round_thread() {
    std::vector<Combo> list = ini_combos();
    const bool own = !list.empty();
    if (!own) list = default_combos();
    const std::string sec = has_section("Layer1") ? "Layer1" : "RenoDX";
    for (Combo& c : list) for (Set& st : c.sets) if (st.sec == "Layer") st.sec = sec;
    // what the round changes, kept to put back ("": the key was not in the file - it is removed again)
    struct Old { std::string sec, key, value; };
    std::vector<Old> old;
    auto keep = [&](const std::string& sc, const std::string& k) {
        for (const Old& o : old) if (o.sec == sc && o.key == k) return;
        old.push_back({sc, k, get(sc.c_str(), k.c_str(), "")});
    };
    keep("Network", "OSD");
    for (const Combo& c : list) for (const Set& st : c.sets) keep(st.sec, st.key);
    put("Network", "OSD", "cost");   // the OSD stays up during the round
    nr::ours::profile::force(true);   // the network's time per kernel, for each combination apart
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_results.clear();
        g_total = int(list.size());
    }
    log("[ours] sweep: %d combinations (%s) on [%s]", int(list.size()), own ? "[OursSweep]" : "default", sec.c_str());
    for (int round = 1; !g_cancel; ++round)
    for (size_t i = 0; i < list.size() && !g_cancel; ++i) {
        { std::lock_guard<std::mutex> lock(g_lock); g_round = round; }
        const Combo& c = list[i];
        const std::string& name = c.name;
        { std::lock_guard<std::mutex> lock(g_lock); g_index = int(i) + 1; }
        // back to the starting values first, so a combination sets only what it names
        for (const Old& o : old) if (o.key != "OSD") {
            if (o.value == "") WritePrivateProfileStringA(o.sec.c_str(), o.key.c_str(), nullptr, ini_path().c_str());
            else put(o.sec.c_str(), o.key.c_str(), o.value);
        }
        for (const Set& st : c.sets) put(st.sec.c_str(), st.key.c_str(), st.value);
        // settle: the plugin re-reads within a second; a network change builds (can take a while)
        set_phase(name, "applying");
        if (!wait(3000)) break;
        for (int t = 0; t < 600 && !g_cancel; ++t) {   // up to 60 s while a network builds
            const nr::control::Shared* s = status();
            if (!s || !s->building) break;
            set_phase(name, "network building");
            Sleep(100);
        }
        set_phase(name, "settling");
        if (!wait(2000)) break;
        // measure 5 s (the profile's totals of this combination: these frames only, not the build's or the shot's)
        nr::ours::profile::set_tag(name);
        float fps_sum = 0.f, ms_sum = 0.f, nr_sum = 0.f;
        int n = 0, nr_n = 0;
        for (int t = 0; t < 10 && !g_cancel; ++t) {
            char ph[32];
            std::snprintf(ph, sizeof ph, "measuring %d s", 5 - t / 2);
            set_phase(name, ph);
            Sleep(500);
            float fps = 0.f, ms = 0.f;
            nr::ours::osd_rate(&fps, &ms);
            if (fps > 0.f) { fps_sum += fps; ms_sum += ms; ++n; }
            if (const nr::control::Shared* s = status(); s && s->gpu_ms > 0.f) { nr_sum += s->gpu_ms; ++nr_n; }
        }
        float net_ms = 0.f;
        const std::vector<nr::ours::profile::Top> heavy = nr::ours::profile::top(3, &net_ms);
        nr::ours::profile::set_tag("");   // the shot and the next change are not this combination's
        if (g_cancel) break;
        nr::pe::screenshot::request();   // the same frame without and with NR, in NR Screenshots
        const float fps = n ? fps_sum / float(n) : 0.f, ms = n ? ms_sum / float(n) : 0.f,
                    nr_ms = nr_n ? nr_sum / float(nr_n) : 0.f;
        log("[ours] sweep %d/%d: %s -> %.1f fps (%.1f ms), NR %.2f ms", int(i) + 1, int(list.size()), name.c_str(),
            double(fps), double(ms), double(nr_ms));
        {
            std::lock_guard<std::mutex> lock(g_lock);
            auto it = std::find_if(g_results.begin(), g_results.end(), [&](const Result& r) { return r.label == name; });
            if (it == g_results.end()) { g_results.push_back(Result{name}); it = g_results.end() - 1; }
            const float k = float(it->samples);
            it->fps = (it->fps * k + fps) / (k + 1.f);
            it->ms = (it->ms * k + ms) / (k + 1.f);
            it->nr_ms = (it->nr_ms * k + nr_ms) / (k + 1.f);
            ++it->samples;
            it->heaviest.clear();
            for (const auto& h : heavy) {
                char b[96];
                std::snprintf(b, sizeof b, "%s%s %.0f%%", it->heaviest.empty() ? "" : ", ", h.kernel.c_str(), double(h.share));
                it->heaviest += b;
            }
        }
        if (!wait(1500)) break;   // the screenshot taken before the next change
    }
    nr::ours::profile::force(false);
    nr::ours::profile::set_tag("");
    // put back what the round changed
    for (const Old& o : old) {
        if (o.value == "") WritePrivateProfileStringA(o.sec.c_str(), o.key.c_str(), nullptr, ini_path().c_str());
        else put(o.sec.c_str(), o.key.c_str(), o.value);
    }
    // the results, by frame rate
    std::vector<Result> rows;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        rows = g_results;
    }
    char path[MAX_PATH * 2];
    std::snprintf(path, sizeof path, "%s\\dlssnr-amd-sweep.csv", nr::pe::module_folder());
    if (FILE* f = std::fopen(path, "w")) {
        std::fprintf(f, "combination,fps,frame_ms,nr_ms\n");
        for (const Result& r : rows) std::fprintf(f, "%s,%.1f,%.2f,%.2f\n", r.label.c_str(), double(r.fps), double(r.ms), double(r.nr_ms));
        std::fclose(f);
    }
    log("[ours] sweep %s: %zu results in dlssnr-amd-sweep.csv; settings put back", g_cancel ? "cancelled" : "done",
        rows.size());
    set_phase("", g_cancel ? "cancelled" : "done");
    g_running = false;
}

void key_thread() {
    bool was_down = false;
    for (;;) {
        Sleep(30);
        const bool down = (GetAsyncKeyState(g_key) & 0x8000) != 0;
        if (down && !was_down) {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            if (pid == GetCurrentProcessId()) {
                if (g_running) { g_cancel = true; log("[ours] sweep: cancel asked"); }
                else {
                    g_cancel = false;
                    g_running = true;
                    std::thread(round_thread).detach();
                }
            }
        }
        was_down = down;
    }
}

}  // namespace

namespace nr::ours {

void install_sweep() {
    const std::string k = get("Ours", "SweepKey", "F8");
    if ((k[0] == 'F' || k[0] == 'f') && k.size() >= 2) {
        const int n = std::atoi(k.c_str() + 1);
        if (n >= 1 && n <= 12) { g_key = VK_F1 + n - 1; std::snprintf(g_key_name, sizeof g_key_name, "F%d", n); }
    }
    std::thread(key_thread).detach();
    log("[ours] sweep ready: %s runs the automatic round (and cancels it)", g_key_name);
}

void draw_sweep() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_running && g_results.empty()) {
        ImGui::TextDisabled("%s: automatic round of settings", g_key_name);
        return;
    }
    ImGui::Separator();
    if (g_running)
        ImGui::Text("Round %d, %d/%d: %s - %s  (%s stops)", g_round, g_index, g_total, g_now.c_str(), g_phase.c_str(), g_key_name);
    else
        ImGui::Text("Round %s: %zu tested (dlssnr-amd-sweep.csv)", g_phase.c_str(), g_results.size());
    if (g_running) {   // the bottleneck now: the heaviest kernels of the combination being measured
        float net = 0.f;
        const std::vector<nr::ours::profile::Top> heavy = nr::ours::profile::top(3, &net);
        if (net > 0.f) {
            ImGui::Text("Network %.1f ms, heaviest:", double(net));
            for (const auto& h : heavy) ImGui::Text("   %4.1f%%  %5.2f ms  %s", double(h.share), double(h.ms), h.kernel.c_str());
        }
    }
    std::vector<const Result*> best;
    for (const Result& r : g_results) best.push_back(&r);
    std::sort(best.begin(), best.end(), [](auto* a, auto* b) { return a->fps > b->fps; });
    for (size_t i = 0; i < best.size() && i < 8; ++i)
        ImGui::Text("%5.1f fps  NR %5.1f ms  %s  (x%d)", double(best[i]->fps), double(best[i]->nr_ms), best[i]->label.c_str(),
                    best[i]->samples);
}

}  // namespace nr::ours
