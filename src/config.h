#pragma once
#include <string>
#include <vector>

namespace vr {

struct Config {
    bool enabled = true;

    // 0 = keep the game patches but don't hook rendering or start OpenXR
    // (use for RenderDoc / PIX captures of the plain game).
    bool vrOutput = true;

    // VRMode: 0 = Flat (game on a virtual screen, quad layer); 1 = Mono (head-tracked: the game camera follows the
    // headset and renders its field of view; both eyes see the same image on a projection layer); 2 = Native
    // (per-eye stereo rendering in gameplay). config.txt accepts the names or numbers. Default: Native.
    int vrMode = 2;
    bool positionTracking = true;
    float worldScale = 1.0f;       // game units per meter of head movement
    int poseLatencyFrames = 1;     // frames between the game's camera update and the Present that shows it
    float fovScale = 1.0f;         // >1 renders a wider field of view than the headset (reprojection margin)

    // Render resolution in Mono / Native (the game renders at its window's client size, so the mod sizes the window):
    // per-eye size = headset's recommended eye image (re-shaped to the rendered field of view) x renderScale.
    // renderWidth / renderHeight > 0 set the size directly. renderScale = 0: leave the window alone.
    float renderScale = 1.0f;
    int renderWidth = 0;
    int renderHeight = 0;

    // Native: DLSS keeps a separate history for each eye (right eye on its own Streamline viewport)
    bool perEyeDlss = true;
    // DLSS model preset forced on all quality modes: 0 = game / driver default, else sl::DLSSPreset (10 J, 11 K, 12 L, 13 M)
    int dlssPreset = 0;
    float lumaSharpen = 0.f;
    // Enhancements page (sharedtools vrkit FILTERS.md keys): anti-aliasing added in the headset blit, colour filters
    int filterAa = 0;              // filter_aa: game | fxaa (0 / 1)
    bool filterEnable = true;      // filter_enable: the colour rows on / off (A / B)
    float filterExposure = 0.f;    // filter_exposure  stops -2 .. 2
    float filterContrast = 1.f;    // filter_contrast  0.5 .. 2
    float filterGamma = 1.f;       // filter_gamma     0.4 .. 2.5
    float filterBlack = 0.f;       // filter_levels_black 0 .. 0.4
    float filterWhite = 1.f;       // filter_levels_white 0.5 .. 1
    float filterSaturation = 1.f;  // filter_saturation 0 .. 2
    float filterVibrance = 0.f;    // filter_vibrance  -1 .. 1
    float filterTemperature = 0.f; // filter_temperature -1 cool .. 1 warm
    float filterRed = 1.f, filterGreen = 1.f, filterBlue = 1.f;   // filter_red / _green / _blue 0.5 .. 1.5
    float textureLodBias = 0.f;
    bool taaDebug = false;
    bool foveatedDlss = true;       // DLSS only on a centre rectangle of each eye (sharedtools foveated_dlss)
    float foveatedDlssSize = 0.6f;  // centre size, fraction of the eye image
    bool foveatedDlssTaa = true;    // periphery stabilised by the module's TAA (off: plain upscale of the render image)
    bool stereoNoiseSync = false;  // both eyes of a tick use the same noise pattern index (part of DlssGhostingFix)
    // shared upscaler history: no history at edges the other eye couldn't see (halo). 1 on; dev: 2 smear the mask,
    // 3 no history anywhere
    int stereoEdgeFix = 0;
    // per-eye upscaler history: the motion vectors DLSS gets are rebuilt (mvfix.cpp): 0 off, 1 camera motion only,
    // 2 + each eye's own object motion, 3 + the first pass's object motion for the second pass (default)
    int motionRebuild = 3;
    // dev (frame warp, warp.cpp): in Native stereo, 1 = the right eye shows its rebuild from the left eye (with the
    // real right camera), to check the rebuild against what the game draws
    int warpLab = 0;
    // dev (test PC, fixed headset): simulated head motion added to the tracked pose, so paths that only matter when
    // the head moves between frames get exercised. Amplitude in metres and degrees, period in seconds.
    float devHeadSwayM = 0, devHeadSwayDeg = 0, devHeadSwayPeriod = 4;
    int devDlssMode = -1;                   // DevDlssMode: force the Streamline DLSS mode (test PC; 4 = Ultra Performance)
    bool disableDynamicResolution = true;   // DLSS: pin the render size (Streamline min = max = optimal): dynamic resolution
                                            // made the mod rebuild GPU objects constantly (0x139 bluescreens, 2026-11)
    bool devNoDlss = false;   // dev (test PC): report DLSS as unsupported to the game, so it falls back to FSR 3 (the
                              // game's config.xml does not switch the upscaler by itself, run 312)
    bool devCapture = false;  // dev: capture depth / motion vectors / camera per eye in plain Native (dumps with shots)
    bool cinematicTheater = true;  // in-engine cinematics on the theater screen (cinematic.cpp)
    // frame warp: around anything that moved, take the freshly drawn eye within this many depth-map texels (0 = off).
    // The rebuilt eye's own image keeps a faint old outline there otherwise (DLSS softens edges).
    int warpBand = 4;
    int warpBackSign = 1;    // dev: camera column 2 is back (+1) or forward (-1)
    bool warpMotion = false; // frame warp: move the other eye's held image by its own motion vectors (moving objects)
    bool warpObjects = true; // frame warp: things that move (object part of the drawn eye's rebuilt motion vectors) come from
                             // the drawn eye, not the rebuilt eye's tick-old own image (double characters, Nov 9)
    // Fast AER (VRMode FastAER = 3, recon.inc): one eye drawn per tick, the other rebuilt by AER-infill. fastAer false
    // with VRMode 3 = the older frame warp shader (config DevWarp).
    bool fastAer = true;
    float aerSmoothing = 1.0f;   // rebuilt eye taken from its own last real frame where that is the same, still surface
                                 // (runs 370 - 376: without it each eye flips between its own look and the other eye's
                                 // 45 times a second - DLSS detail, screen-space effects; full strength halves that flip,
                                 // no ghost on moving characters). Config key AerSmoothingV3 (V2 / older values dropped)
    bool aerLfMatch = false;     // low-frequency match (AerLfMatchV2). Off: runs 362 (head still, vs Native truth) - the
                                 // rebuilt eye's error 5.0 with it, 2.8 without, and a see-through ghost of characters
    float aerNearLimit = 0.35f;  // close-object limit, metres (0 off)
    bool aerSeamless = true;
    int frameLimit = 0;          // FrameLimit: Off / Full / Half / Third = 0..3 - the game held to headset refresh / N
    bool aerEdgeGuard = true;    // AerEdgeGuard: no second copy of thin near objects (colour finer than depth, run 365)
    int aerPairLag = 0;          // Fast AER: present paired with the eye's latest capture (0), one older (1), counted (-1)
    int aerJitterFix = 0;        // debug: depth read on the upscaler's jittered grid (0 off, 1 / 2 the two signs)     // seamless infill edges (thin-object strips, the seen pixels beside a hole)
    bool aerDebug = false;       // tint: orange gaps filled from the picture, blue the eye's own last frame, red nothing

    // Fixed foveated rendering (VRS Tier 2) in Mono / Native: full rate inside foveatedInner, 2x2 to foveatedMiddle,
    // foveatedOuterRate beyond (0 = 2x2, 1 = 4x4). Radii as a fraction of the image half height.
    bool foveatedRendering = false;  // off by default since 0.9.1: Foveated DLSS gains more and the two do not add up
    float foveatedInner = 0.5f;
    float foveatedMiddle = 0.8f;
    int foveatedOuterRate = 1;
    bool foveatedGaze = false;  // follow the eyes when the headset has eye tracking (XR_EXT_eye_gaze_interaction)

    // Virtual screen (meters, relative to the head pose at recenter time)
    float screenDistance = 2.5f;
    float screenWidth = 3.2f;
    float screenVerticalOffset = 0.0f;

    // HUD on its own layer (HudLayer = 1): head-locked panel in Mono / Native, on top of the screen in Flat / menus
    bool hudLayer = true;
    float hudDistance = 1.5f;      // meters
    float hudWidth = 1.6f;         // meters
    float hudHeight = 0.0f;        // vertical offset, meters
    int hudAnchor = 1;             // 0 = follows the head, 1 = fixed in the room (placed at recenter); default World

    // In-headset settings menu (Insert, or hold L3 + R3): head-locked panel distance and width in meters
    float menuDistance = 1.0f;
    float menuWidth = 0.9f;
    float menuOffsetY = -0.05f;  // meters up (+) / down (-) from eye level
    int menuAnchor = 0;          // 0 = World (stays where it opened), 1 = Head (follows the headset)

    // Keyboard virtual-key code used to recenter the screen (default F8 = 0x77)
    int recenterKey = 0x77;

    // Game patches (replace the equivalent FFXVIFix options)
    bool uncapCutsceneFps = true;
    bool disableDepthOfField = true;
    bool disableMotionBlur = true;
    int blurMenuFixHoldMs = 1000;    // live: how long the fix keeps the pause menu open (10..1000 ms)
    bool disableTaa = false;
    bool perEyeHistory = true;       // live: each eye's previous camera comes from its own last frame (motion vectors)         // live: replace the game's TAA pass with a plain copy (no effect with DLSS/FSR/XeSS)   // live: keep the game's motion blur off (also after loads)
    // Characters / animated objects: remove the other eye\'s offset from their motion vectors (taa.cpp, GPU pass).
    bool perEyeObjectMotion = true;
    // Both eyes of a tick use the same TAA / DLSS / FSR jitter sample (camera_hook.cpp).
    bool stereoJitterSync = true;
    // Per-eye DLSS: each eye\'s motion vectors against its own previous camera (cam_prev.cpp).
    bool perEyeMotionVectors = true;
    // Per-eye history for the game's temporal effects: TAA, fog, half-res effects (eye_history.cpp).
    bool perEyeEffectHistory = true;
    // Per-eye FSR 3 history: the right eye gets its own FidelityFX upscale context (ffx_hooks.cpp).
    bool perEyeFsr = true;
    // DlssGhostingFix: the one config / menu switch for the five per-eye fixes above (PerEyeDlss, PerEyeHistory,
    // PerEyeObjectMotion, StereoJitterSync, PerEyeMotionVectors); see ApplyDlssGhostingFix.
    bool dlssGhostingFix = true;  // default on since the rebuilt motion vectors (Nov 9); off was sharper before (Oct 29)
    bool disableCinematicEffects = true;
    bool disableGraphicsDebuggerCheck = false;  // development only (RenderDoc / PIX); off for players

    // Load *.asi plugins (e.g. FFXVIFix) from the game folder, since this DLL
    // replaces the dinput8.dll that ASI loaders normally use.
    bool loadAsiPlugins = false;

    // Extra DLLs to load, separated by ';' (relative to the game folder)
    std::vector<std::wstring> chainLoad;

    bool verboseLog = false;

    // Development: load RenderDoc in-process for frame captures (see rdoc.h)
    bool renderDoc = false;
    // Pipeline-creation guard: always on under RenderDoc; PsoGuard = 1 also installs it (log only) without RenderDoc
    bool psoGuard = false;
    // Development: log frame flow (stacks, threads, per-second counts) for native stereo work
    bool frameProbe = false;
    // Let the game's NVAPI calls through RenderDoc (RenderDoc option AllowUnsupportedVendorExtensions = 0x10DE).
    // Without it the game doesn't recognise the NVIDIA GPU and picks wave-64 shaders the driver rejects.
    bool renderDocNvApi = true;
    int renderDocDelayMs = -1;  // <0: load at D3D12 device creation (Streamline bypassed); 0: at start; >0: after N ms
    std::wstring renderDocDir = L"D:\\vrconversions\\sharedtools\\renderdoc\\RenderDoc_1.46_64";
    std::wstring captureDir = L"D:\\vrconversions\\ff16\\captures";
};

extern Config g_config;
void ApplyDlssGhostingFix();  // copy dlssGhostingFix to the five per-eye fields
void ApplyFoveatedDlss();     // pass FoveatedDlss / FoveatedDlssSize to the foveated DLSS module
extern std::wstring g_gameDir;

// Loads <gameDir>\config.txt, writing a commented default file if missing.
void LoadConfig();

}  // namespace vr
