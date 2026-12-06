// Headset video recording: the shared vrkit recorder (D3D12 front-end), one menu action. See recorder.h.
#include "recorder.h"

#include <windows.h>

#include "config.h"
#include "log.h"
#include "version.h"
#include "vrkit_menu_d3d12.h"
#include "vrkit_record.h"

namespace recorder {
namespace {
vrkit::record::Settings g_rs;
bool g_inited = false;
uint64_t g_lastGameFrame = ~0ull;

void LogLine(const char* m) { LOG("%s", m); }

void Defaults(vrkit::record::Settings& s) {
    s.codec = "h264";      // plays everywhere (H.264 width limit 4096: two 1600 px eyes fit)
    s.eyeHeight = 1600;
    s.bitrateMbps = 40;
    s.clipSec = 30;
    s.replaySec = 0;       // encoder idle unless recording
    s.fps = 90;
    s.hud = false;
    s.hotkeys = true;      // Ctrl+F12 start / stop
}

// The clip is done: menu back, and a copy of the log next to the video (for debugging what it shows).
void ClipDone() {
    vrkit::menu12::SetOpen(true);
    const vrkit::record::Status st = vrkit::record::GetStatus();
    std::wstring f = st.lastSaved;
    if (f.empty()) return;
    const size_t dot = f.find_last_of(L'.');
    if (dot != std::wstring::npos && f.find_last_of(L"\\/") < dot) f = f.substr(0, dot);
    const std::wstring log = vr::g_gameDir + L"\\ff16vr.log";
    const std::wstring dst = f + L"_ff16vr.log";
    if (CopyFileW(log.c_str(), dst.c_str(), FALSE))
        LOG("Recorder: clip saved (%ls.mp4 / .csv / .json, log copy %ls)", f.c_str(), dst.c_str());
    else
        LOG("Recorder: clip saved (%ls.mp4); log copy failed (%lu)", f.c_str(), GetLastError());
}
}  // namespace

bool ConfigKey(const std::string& key, const std::string& value) {
    static bool s_def = false;
    if (!s_def) {
        s_def = true;
        Defaults(g_rs);
    }
    return vrkit::record::ApplyConfigKey(g_rs, key.c_str(), value.c_str());
}

void Init() {
    if (g_inited) return;
    ConfigKey("", "");  // defaults when config.txt had no Record* key
    g_rs.modName = "FF16VR";
    g_rs.modVersion = FF16VR_VERSION;
    g_rs.configPath = vr::g_gameDir + L"\\config.txt";
    if (g_rs.folder.empty()) g_rs.folder = vr::g_gameDir + L"\\recordings";
    if (g_rs.triggerFolder.empty()) g_rs.triggerFolder = vr::g_gameDir;
    g_rs.log = &LogLine;
    g_inited = vrkit::record::Init(g_rs);
    LOG("Recorder: %s (%s, %d px per eye, %d Mbit/s, clip %d s, folder %ls)", g_inited ? "ready" : "FAILED", g_rs.codec.c_str(),
        g_rs.eyeHeight, g_rs.bitrateMbps, g_rs.clipSec, g_rs.folder.c_str());
}

void StartClip() {
    if (!g_inited || vrkit::record::IsRecording()) return;
    vrkit::menu12::SetOpen(false);  // record the game, not the menu
    LOG("Recorder: recording %d s", vrkit::record::Config().clipSec);
    vrkit::record::RecordClip(vrkit::record::Config().clipSec, &ClipDone);
}

bool Wanted() { return g_inited && vrkit::record::Wanted(); }

void Submit(ID3D12CommandQueue* queue, ID3D12Resource* tex, int sliceL, int sliceR, int w, int h, int64_t displayTimeNs,
            uint64_t gameFrame, const View* views) {
    if (!Wanted() || !queue || !tex) return;
    vrkit::record::FrameInfo fi;
    fi.displayTimeNs = displayTimeNs;
    fi.gameFrame = gameFrame;
    fi.newGameFrame = gameFrame != g_lastGameFrame;
    g_lastGameFrame = gameFrame;
    if (views) {
        for (int e = 0; e < 2; ++e) {
            const View& v = views[e];
            vrkit::record::Pose& p = fi.eye[e];
            p.px = v.pose[0], p.py = v.pose[1], p.pz = v.pose[2], p.qx = v.pose[3], p.qy = v.pose[4], p.qz = v.pose[5], p.qw = v.pose[6];
            fi.fov[e].left = v.fov[0], fi.fov[e].right = v.fov[1], fi.fov[e].up = v.fov[2], fi.fov[e].down = v.fov[3];
        }
        // head = the middle of the two eyes, rotation of the left eye
        fi.head = fi.eye[0];
        fi.head.px = 0.5f * (fi.eye[0].px + fi.eye[1].px);
        fi.head.py = 0.5f * (fi.eye[0].py + fi.eye[1].py);
        fi.head.pz = 0.5f * (fi.eye[0].pz + fi.eye[1].pz);
        fi.rendered = fi.head;
    }
    vrkit::record::EyeD3D12 L, R;
    L.res = R.res = tex;
    L.rect = R.rect = vrkit::record::Rect{0, 0, w, h};
    L.arraySlice = sliceL;
    R.arraySlice = sliceR;
    L.state = R.state = 4;  // D3D12_RESOURCE_STATE_RENDER_TARGET
    vrkit::record::SubmitEyesD3D12(queue, L, R, fi);
}

void Shutdown() {
    if (!g_inited) return;
    vrkit::record::Shutdown();
    vrkit::record::ShutdownD3D12();
    g_inited = false;
}
}  // namespace recorder
