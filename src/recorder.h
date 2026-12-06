#pragma once
// Headset video recording (sharedtools vrkit recorder, vrkit/vrkit_record*.cpp): "Record 30 seconds video" on the
// menu's last page. Records what the headset is sent (both eyes side by side, after everything the mod does) as
// H.264 MP4 + .csv (one row per headset frame: poses, FOVs) + .json, plus a copy of ff16vr.log, into
// <game folder>\recordings.
#include <cstdint>
#include <string>

struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace recorder {
void Init();                                                      // after LoadConfig
bool ConfigKey(const std::string& key, const std::string& value);  // Record* keys of config.txt
void StartClip();                                                 // the menu action: menu closes, 30 s, menu opens
bool Wanted();                                                    // a frame should be submitted now
struct View { float pose[7]; float fov[4]; };                     // px py pz qx qy qz qw; left right up down (rad)
// Both eyes of one headset frame: slices 0 / 1 of `tex` (same slice twice for mono / screen frames), in
// RENDER_TARGET state, on `queue` after the frame's own commands, before xrReleaseSwapchainImage.
void Submit(ID3D12CommandQueue* queue, ID3D12Resource* tex, int sliceL, int sliceR, int w, int h, int64_t displayTimeNs,
            uint64_t gameFrame, const View* views /* 2, or nullptr */);
void Shutdown();
}  // namespace recorder
