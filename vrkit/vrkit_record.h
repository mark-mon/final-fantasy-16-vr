// vrkit - headset recorder: records what the user sees in the headset (both eyes side by side, at the
// headset rate, after every mod-side step: upscaler, per-eye history, sharpening, mod reprojection) into an
// MP4, plus a per-frame data file (poses, FOVs, game frame, pad) next to it.
//
//  * Start / stop recording       -> <folder>\rec_YYYYMMDD_HHMMSS.mp4 (+ .csv + .json)
//  * Instant replay (default on)  -> the last ReplaySec seconds of compressed video are kept in RAM;
//                                    SaveReplay() writes them -> <folder>\replay_YYYYMMDD_HHMMSS.mp4 (+ .csv + .json)
//  * Controls: Ctrl+F12 record / stop, Ctrl+F11 save replay, optional pad combo, trigger files
//    (record.start, record.stop, record.toggle, replay.save) in the trigger folder, menu page
//    (vrkit_record_menu.cpp), or the functions below.
//
// Graphics-API independent core: a private D3D11 device on the same GPU does colour conversion (video
// processor, RGB -> NV12) and Windows Media Foundation hardware H.264 / HEVC encoding (NVENC / AMF / QSV)
// on its own thread. Nothing to install. A small front-end per API scales both eyes into one shared
// side-by-side texture on the CALLER's GPU queue and hands it over with a shared fence:
//     D3D11 : vrkit_record_d3d11.cpp   SubmitEyesD3D11()
//     D3D12 : vrkit_record_d3d12.cpp   SubmitEyesD3D12()
//     D3D9 / 32-bit games submit through xrbridge's host, which is D3D11 -> use SubmitEyesD3D11 there.
//     Vulkan (future): same pattern, see "Writing a front-end" in RECORD.md.
// Call SubmitEyes once per HEADSET frame (xrEndFrame), after the final image has been written into the
// swapchain image and before xrReleaseSwapchainImage. It never waits for the encoder: if the encoder is
// behind, the frame is skipped in the video (still listed in the .csv with encoded = 0).
//
// Link: d3d11.lib dxgi.lib d3dcompiler.lib mfplat.lib mfuuid.lib mfreadwrite.lib (+ d3d12.lib for the
// D3D12 front-end). No vrkit menu dependency (vrkit_record_menu.cpp is the optional menu page).
#pragma once
#include <cstdint>
#include <string>

struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace vrkit { namespace record {

// ---- settings -----------------------------------------------------------------------------------------
struct Settings {
    bool enable = true;            // RecordEnable      master switch (false: SubmitEyes returns at once)
    std::string codec = "hevc";    // RecordCodec       hevc | h264 (falls back to the other if not available)
    int eyeHeight = 1600;          // RecordEyeHeight   each eye is scaled to this height, aspect kept
    int bitrateMbps = 25;          // RecordBitrateMbps
    int clipSec = 30;              // RecordClipSec     length of "Record N seconds video" (menu) / record.clip trigger
    int replaySec = 0;             // RecordReplaySec   instant-replay length in RAM; 0 = off (encoder idle
                                   //                   unless recording)
    int keyframeSec = 1;           // RecordKeyframeSec replay cut granularity
    int fps = 90;                  // RecordFps         nominal rate given to the encoder (timestamps are real)
    bool hud = false;              // RecordHud         for the host: pass the HUD / menu as overlays
    std::wstring folder;           // RecordFolder      default: <folder of the mod DLL>\recordings
    std::wstring triggerFolder;    //                   folder polled for record.start ...; default: mod DLL folder
    bool hotkeys = true;           // RecordHotkeys     Ctrl+F12 / Ctrl+F11
    int hotkeyRecordVk = 0x7B;     //                   VK_F12 (with Ctrl)
    int hotkeySaveVk = 0x7A;       //                   VK_F11 (with Ctrl)
    uint16_t padCombo = 0;         // RecordPadCombo    XINPUT_GAMEPAD_* mask held padComboMs -> save replay
                                   //                   (0 = off; e.g. 0x0020|0x0100|0x0200 = Back+LB+RB)
    int padComboMs = 700;
    // Written into the .json next to each video:
    std::string modName, modVersion;
    std::wstring configPath;       // a copy of this file goes into the .json
    void (*log)(const char* line) = nullptr;   // default: OutputDebugStringA
};

// Parses one config line's key / value ("RecordCodec", "h264"). True if the key belongs to the recorder.
// Accepts the keys listed above; values as written in config.txt.
bool ApplyConfigKey(Settings& s, const char* key, const char* value);

// ---- per-frame data ---------------------------------------------------------------------------------------
struct Pose { float px = 0, py = 0, pz = 0, qx = 0, qy = 0, qz = 0, qw = 1; };   // same layout as XrPosef
struct Fov  { float left = 0, right = 0, up = 0, down = 0; };                   // radians, same as XrFovf
struct Pad  { uint16_t buttons = 0; int16_t lx = 0, ly = 0, rx = 0, ry = 0; uint8_t lt = 0, rt = 0; bool valid = false; };

struct FrameInfo {
    int64_t displayTimeNs = 0;     // the frame's predicted display time (XrFrameState::predictedDisplayTime)
    uint64_t gameFrame = 0;        // game / render frame number of the image shown
    bool newGameFrame = true;      // false = the same game frame shown again (repeated / reprojected)
    bool reprojected = false;      // mod reprojection warped this image
    Pose head;                     // head pose the image was SHOWN with (layer pose / current head)
    Pose rendered;                 // head pose the image was RENDERED with
    Pose eye[2];                   // per-eye poses as submitted in the projection layer
    Fov fov[2];                    // per-eye FOV as submitted
    Pad pad;                       // leave .valid = false: the recorder reads XInput itself
    const char* tag = nullptr;     // optional short text for the .csv (no commas)
};

// ---- control ------------------------------------------------------------------------------------------
enum class State { Off, Idle, Buffering, Recording, Error };
struct Status {
    State state = State::Off;
    bool recording = false;
    double recordSec = 0;          // elapsed time of the running recording
    double replaySec = 0;          // seconds currently held for instant replay
    std::wstring file;             // current recording (or last file written)
    std::wstring lastSaved;        // last finished file (recording or replay)
    std::string codec;             // codec in use ("hevc" / "h264")
    int width = 0, height = 0;     // encoded size (both eyes)
    uint64_t framesEncoded = 0, framesSkipped = 0, headsetFrames = 0;
    std::string error;
};

bool Init(const Settings& s);      // once, at start-up (starts the control thread: hotkeys, trigger files)
void Shutdown();                   // finishes a running recording / replay save
Settings& Config();                // live settings (the menu page edits these)
void SettingsChanged();            // apply edited settings (encoder is rebuilt when not recording)
void Start();
void Stop();
void Toggle();
void SaveReplay();
// Timed clip: starts a recording, stops it after `seconds`, then calls `done` (from the recorder's control thread;
// also called at once if recording could not start). The menu page uses it: close menu -> record -> reopen.
void RecordClip(int seconds, void (*done)());
bool ClipRunning();
bool IsRecording();
Status GetStatus();
std::string StatusText();          // short line for a menu status line / log ("REC 0:12", "replay 30 s")
// True when SubmitEyes would do any work (enabled, and recording or instant replay on). Lets the host skip
// preparing overlays.
bool Wanted();

// ---- front-ends (each lives in its own .cpp; compile only the ones your mod needs) -------------------
struct Rect { int x = 0, y = 0, w = 0, h = 0; };   // pixels in the source texture; w = 0 / h = 0: whole texture

// An image drawn over an eye (HUD quad, menu quad), as the compositor would show it. rect = where it lands
// in each eye, in that eye's 0..1 picture coordinates (u0, v0, u1, v1; v down); use QuadToEyeRect().
struct OverlayRect { float r[2][4] = {}; bool eye[2] = {false, false}; float opacity = 1.0f; bool premultiplied = true; };

struct EyeD3D11 { ID3D11Texture2D* tex = nullptr; Rect rect; int arraySlice = 0; };
struct OverlayD3D11 { ID3D11Texture2D* tex = nullptr; OverlayRect where; };
// ctx: the immediate context of the device that owns the textures (the XR thread's context).
// The textures need D3D11_BIND_SHADER_RESOURCE (OpenXR: add XR_SWAPCHAIN_USAGE_SAMPLED_BIT to the eye
// swapchain); without it each eye is first copied into a private texture (more GPU time and memory).
// Restores the context's compute-shader bindings it changes.
void SubmitEyesD3D11(ID3D11DeviceContext* ctx, const EyeD3D11& left, const EyeD3D11& right, const FrameInfo& fi,
                     const OverlayD3D11* overlays = nullptr, int overlayCount = 0);

// D3D12: state = the resource's current D3D12_RESOURCE_STATES (OpenXR colour swapchain images:
// D3D12_RESOURCE_STATE_RENDER_TARGET = 4). The images are returned to that state. Work goes onto `queue`
// (the queue given to OpenXR), ordered after what is already on it and before what the runtime adds.
struct EyeD3D12 { ID3D12Resource* res = nullptr; Rect rect; int arraySlice = 0; uint32_t state = 4; };
struct OverlayD3D12 { ID3D12Resource* res = nullptr; uint32_t state = 4; OverlayRect where; };
void SubmitEyesD3D12(ID3D12CommandQueue* queue, const EyeD3D12& left, const EyeD3D12& right, const FrameInfo& fi,
                     const OverlayD3D12* overlays = nullptr, int overlayCount = 0);
void ShutdownD3D12();              // release the D3D12 front-end's objects (before the D3D12 device goes)
void ShutdownD3D11();

// Where a flat quad (pose + size in metres, same space as the eye pose) lands in an eye's picture:
// u0 v0 u1 v1 (bounding box of the projected corners). False if it is behind the eye / off screen.
bool QuadToEyeRect(const Pose& quad, float width, float height, const Pose& eye, const Fov& fov, float out[4]);

} } // namespace vrkit::record
