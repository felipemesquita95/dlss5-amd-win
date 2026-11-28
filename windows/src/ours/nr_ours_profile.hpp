// windows/src/ours: the network's GPU time per dispatch, on the player's own card.
//
// [Ours] Profile = 1 in dlssnr-amd.ini: one network frame about every 2 s gets a GPU timestamp before each of its
// dispatches and one after the last (nr_d3d12_passthrough_net.cpp records them). The stamps are read back at the next
// profiled frame (long done by then), summed per kernel and written to dlssnr-amd-profile.csv beside the game (one row a
// kernel: calls, total and mean ms, share of the network's time), with the heaviest kernels in dlssnr-amd.log.
// A dispatch recorded without a barrier after it may overlap the next one: their time is then split between them as the
// stamps fall.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ID3D12GraphicsCommandList;

namespace nr::ours::profile {

// Whether this network frame is profiled (enabled, and ~2 s since the last). `dispatches`: how many it records.
bool begin(ID3D12GraphicsCommandList* cmd, uint32_t dispatches, uint32_t width, uint32_t height);
// The stamp before dispatch `index` (0-based), and `dispatches` after the last.
void stamp(ID3D12GraphicsCommandList* cmd, uint32_t index);
// After the last stamp: resolves them and keeps each dispatch's kernel name for the readback.
void end(ID3D12GraphicsCommandList* cmd, std::vector<std::string> names);

// The automatic round (nr_ours_sweep.cpp): profiles without [Ours] Profile while it runs, and keeps the totals of each
// combination apart (`tag`); every tag's totals go to dlssnr-amd-profile.csv.
void force(bool on);
void set_tag(const std::string& tag);
struct Top { std::string kernel; float ms = 0.f, share = 0.f; };
// The heaviest kernels of the current tag, and its network time a frame (0: nothing measured yet).
std::vector<Top> top(size_t n, float* network_ms);

}  // namespace nr::ours::profile
