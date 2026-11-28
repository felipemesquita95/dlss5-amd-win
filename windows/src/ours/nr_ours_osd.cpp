// windows/src/ours/nr_ours_osd.cpp - our lines in NR Control's OSD, and a key that shows / hides the OSD.
//
// NR Control draws its OSD (the network and, with [Network] OSD = cost, its cost) with the menu closed and re-reads
// dlssnr-amd.ini once a second (nr_pe_menu.cpp). Under its lines we add (nr::pe::menu::set_extra_osd):
//   FPS and frame time, measured at each Present the OSD is drawn on
//   where NR runs ([RenoDX] NRHookPoint: before the upscaler / after it / at Present) and the network ([Network] Model)
//   what the FSR 2 route sees (render size -> output size), or that it is not hooked
// The key ([Ours] OsdKey, F7 by default) switches [Network] OSD between "cost" and "off" in the ini; the menu follows
// within a second.

#include "ours/nr_ours_bridge.hpp"
#include "nr_pe_log.hpp"
#include "nr_pe_menu.hpp"

#include "imgui.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {

using nr::pe::log;

std::string ini_path() {
    char b[MAX_PATH * 2];
    std::snprintf(b, sizeof b, "%s\\dlssnr-amd.ini", nr::pe::module_folder());
    return b;
}

// ---- the key ------------------------------------------------------------------------------------------------------
struct Key { int vk; char name[8]; };
Key key_from_ini() {
    char v[16] = {};
    GetPrivateProfileStringA("Ours", "OsdKey", "F7", v, sizeof v, ini_path().c_str());
    Key k{VK_F7, "F7"};
    if ((v[0] == 'F' || v[0] == 'f') && v[1] >= '1' && v[1] <= '9') {
        const int n = std::atoi(v + 1);
        if (n >= 1 && n <= 12) { k.vk = VK_F1 + n - 1; std::snprintf(k.name, sizeof k.name, "F%d", n); }
    }
    return k;
}
Key g_key{VK_F7, "F7"};

bool game_in_front() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

void key_thread() {
    bool was_down = false;
    for (;;) {
        Sleep(30);
        const bool down = (GetAsyncKeyState(g_key.vk) & 0x8000) != 0;
        if (down && !was_down && game_in_front()) {
            const std::string ini = ini_path();
            char cur[16] = {};
            GetPrivateProfileStringA("Network", "OSD", "switch", cur, sizeof cur, ini.c_str());
            const char* next = _stricmp(cur, "off") == 0 ? "cost" : "off";
            WritePrivateProfileStringA("Network", "OSD", next, ini.c_str());
            log("[ours] %s: OSD %s", g_key.name, next);
        }
        was_down = down;
    }
}

// ---- the lines ----------------------------------------------------------------------------------------------------
// Drawn on the presenting thread, once per Present while the OSD shows: the frame rate is measured here, over half a
// second, from the time between these calls.
struct Rate {
    LARGE_INTEGER freq{}, last{};
    double window_s = 0.0;
    int frames = 0;
    float fps = 0.f, ms = 0.f;
    void tick() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        if (last.QuadPart) {
            const double dt = double(now.QuadPart - last.QuadPart) / double(freq.QuadPart);
            if (dt > 1.0) { window_s = 0.0; frames = 0; }   // the OSD was hidden: start again
            else { window_s += dt; ++frames; }
            if (window_s >= 0.5 && frames) {
                fps = float(frames / window_s);
                ms = float(1000.0 * window_s / frames);
                window_s = 0.0;
                frames = 0;
            }
        }
        last = now;
    }
};
Rate g_rate;

struct Settings { ULONGLONG read_ms = 0; int hook_point = 2; char model[64] = "CC_SMALL_FP8"; };
Settings g_settings;
void read_settings() {
    const ULONGLONG now = GetTickCount64();
    if (g_settings.read_ms && now - g_settings.read_ms < 1000) return;
    g_settings.read_ms = now;
    const std::string ini = ini_path();
    g_settings.hook_point = int(GetPrivateProfileIntA("RenoDX", "NRHookPoint", 2, ini.c_str()));
    GetPrivateProfileStringA("Network", "Model", "CC_SMALL_FP8", g_settings.model, sizeof g_settings.model, ini.c_str());
}
const char* placement(int hook_point) {
    switch (hook_point) {
        case 0: return "after the upscaler (post)";
        case 1: return "before the upscaler (pre)";
        default: return "at Present (final picture)";
    }
}

void draw_lines() {
    g_rate.tick();
    read_settings();
    ImGui::Separator();
    if (g_rate.fps > 0.f) ImGui::Text("FPS: %.0f   (%.1f ms)", double(g_rate.fps), double(g_rate.ms));
    else ImGui::TextUnformatted("FPS: ...");
    // what runs, not only what is chosen: without the FSR 2 route the standalone route puts every layer at Present
    if (g_settings.hook_point != 2 && !nr::ours::fsr2_takes_placement())
        ImGui::Text("NR place: at Present (chosen: %s; FSR 2 not active)", placement(g_settings.hook_point));
    else
        ImGui::Text("NR place: %s", placement(g_settings.hook_point));
    ImGui::Text("Network: %s", g_settings.model);
    const nr::ours::Fsr2Status st = nr::ours::fsr2_status();
    if (st.hooked && st.frames) ImGui::Text("FSR 2: %ux%u -> %ux%u", st.render_w, st.render_h, st.out_w, st.out_h);
    else if (st.hooked) ImGui::TextUnformatted("FSR 2: hooked, no frame yet");
    else ImGui::TextUnformatted("FSR 2: not hooked");
    if (st.hooked) ImGui::Text("Upscaler: %s", nr::ours::swap_name());
    if (nr::ours::fg_wanted()) ImGui::Text("Frame gen (FSR FG): %s", nr::ours::fg_name());
    ImGui::TextDisabled("%s hides this", g_key.name);
    nr::ours::draw_sweep();
}

}  // namespace

namespace nr::ours {

void osd_rate(float* fps, float* ms) {
    *fps = g_rate.fps;
    *ms = g_rate.ms;
}

void install_osd() {
    g_key = key_from_ini();
    nr::pe::menu::set_extra_osd(&draw_lines);
    std::thread(key_thread).detach();
    log("[ours] OSD lines installed; %s shows / hides the OSD ([Network] OSD cost <-> off)", g_key.name);
}

}  // namespace nr::ours
