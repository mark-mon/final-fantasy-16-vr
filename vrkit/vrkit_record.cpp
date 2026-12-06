// vrkit recorder - core: private D3D11 device, RGB -> NV12 (video processor), Media Foundation hardware
// encoder (async MFT) on its own thread, instant-replay ring of compressed samples, MP4 writing
// (pass-through sink writer), .csv / .json data files, hotkeys / pad combo / trigger files.
// See vrkit_record.h and RECORD.md.
#include "vrkit_record_internal.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vrkit { namespace record {

// =====================================================================================================
// small helpers
// =====================================================================================================
namespace {

template <class T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com& o) : p(o.p) { if (p) p->AddRef(); }
    Com& operator=(const Com& o) { if (o.p) o.p->AddRef(); Reset(); p = o.p; return *this; }
    ~Com() { Reset(); }
    void Reset() { if (p) { p->Release(); p = nullptr; } }
    T** Put() { Reset(); return &p; }
    T* operator->() const { return p; }
    T* Get() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

std::mutex g_logMutex;
Settings g_cfg;

void LogLine(const char* s) {
    if (g_cfg.log) { g_cfg.log(s); return; }
    OutputDebugStringA(s);
    OutputDebugStringA("\n");
}

std::wstring ModuleDir() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleDir), &m);
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(m, buf, MAX_PATH);
    std::wstring s(buf);
    size_t k = s.find_last_of(L"\\/");
    return k == std::wstring::npos ? std::wstring() : s.substr(0, k + 1);
}

std::wstring WithSlash(std::wstring s) {
    if (!s.empty() && s.back() != L'\\' && s.back() != L'/') s += L'\\';
    return s;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
std::wstring Widen(const char* s) {
    if (!s || !*s) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

std::wstring Stamp() {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t b[32];
    swprintf(b, 32, L"%04d%02d%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

void MakeDirs(const std::wstring& dir) {
    for (size_t i = 3; i <= dir.size(); ++i)
        if (i == dir.size() || dir[i] == L'\\' || dir[i] == L'/') CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; snprintf(b, 8, "\\u%04x", c); o += b; } else o += char(c);
        }
    }
    return o;
}

std::string ReadTextFile(const std::wstring& path) {
    std::string s;
    if (path.empty()) return s;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return s;
    char b[4096]; size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0 && s.size() < (1u << 20)) s.append(b, n);
    fclose(f);
    return s;
}

bool IEq(const char* a, const char* b) { return _stricmp(a, b) == 0; }

} // namespace

namespace detail {
void Log(const char* fmt, ...) {
    char b[1024];
    int n = snprintf(b, sizeof b, "[record] ");
    va_list a; va_start(a, fmt); vsnprintf(b + n, sizeof b - n, fmt, a); va_end(a);
    std::lock_guard<std::mutex> lk(g_logMutex);
    LogLine(b);
}
}
using detail::Log;

// =====================================================================================================
// settings
// =====================================================================================================
bool ApplyConfigKey(Settings& s, const char* key, const char* v) {
    if (!key || !v) return false;
    auto I = [&] { return atoi(v); };
    auto B = [&] { return IEq(v, "1") || IEq(v, "true") || IEq(v, "on") || IEq(v, "yes"); };
    if (IEq(key, "RecordEnable")) s.enable = B();
    else if (IEq(key, "RecordCodec")) s.codec = IEq(v, "h264") || IEq(v, "avc") ? "h264" : "hevc";
    else if (IEq(key, "RecordEyeHeight")) s.eyeHeight = std::clamp(I(), 240, 8192);
    else if (IEq(key, "RecordBitrateMbps")) s.bitrateMbps = std::clamp(I(), 1, 400);
    else if (IEq(key, "RecordReplaySec")) s.replaySec = std::clamp(I(), 0, 600);
    else if (IEq(key, "RecordKeyframeSec")) s.keyframeSec = std::clamp(I(), 1, 10);
    else if (IEq(key, "RecordFps")) s.fps = std::clamp(I(), 10, 240);
    else if (IEq(key, "RecordHud")) s.hud = B();
    else if (IEq(key, "RecordFolder")) s.folder = Widen(v);
    else if (IEq(key, "RecordHotkeys")) s.hotkeys = B();
    else if (IEq(key, "RecordPadCombo")) s.padCombo = (uint16_t)strtoul(v, nullptr, 0);
    else if (IEq(key, "RecordPadComboMs")) s.padComboMs = std::clamp(I(), 100, 5000);
    else if (IEq(key, "RecordClipSec")) s.clipSec = std::clamp(I(), 1, 600);
    else return false;
    return true;
}

// =====================================================================================================
// recorder state
// =====================================================================================================
namespace {

struct Row {
    FrameInfo fi;
    char tag[32];
    bool encoded;
};

struct EncSample {
    int64_t t = 0;              // 100 ns, encoder time
    int64_t displayNs = 0;
    bool key = false;
    std::vector<uint8_t> data;
};
using EncPtr = std::shared_ptr<const EncSample>;

struct StreamFormat {
    GUID subtype{};
    int width = 0, height = 0, fps = 90, bitrate = 0;
    std::vector<uint8_t> seqHeader;   // SPS/PPS (VPS) with start codes
    std::string codec;
};

// ---------------------------------------------------------------------------------------------------
// MP4 + csv + json writer (own thread)
// ---------------------------------------------------------------------------------------------------
class Writer {
public:
    std::wstring base;          // path without extension
    std::string kind;           // "recording" / "replay"
    StreamFormat fmt;
    std::atomic<bool> done{false};
    std::atomic<uint64_t> written{0};
    int64_t firstT = -1, lastT = 0, firstDisplayNs = 0;

    void Begin(const std::wstring& b, const char* k, const StreamFormat& f, const std::string& api, int eyeW, int eyeH) {
        base = b; kind = k; fmt = f; m_api = api; m_eyeW = eyeW; m_eyeH = eyeH;
        m_thread = std::thread([this] { Run(); });
    }
    void Push(const EncPtr& s) { std::lock_guard<std::mutex> lk(m_m); m_q.push_back(s); m_cv.notify_one(); }
    void PushRow(const Row& r) { std::lock_guard<std::mutex> lk(m_m); m_rows.push_back(r); }
    void Finish() { std::lock_guard<std::mutex> lk(m_m); m_finish = true; m_cv.notify_one(); }
    void Join() { if (m_thread.joinable()) m_thread.join(); }
    double Seconds() const { return firstT < 0 ? 0.0 : double(lastT - firstT) * 1e-7; }

private:
    std::thread m_thread;
    std::mutex m_m;
    std::condition_variable m_cv;
    std::deque<EncPtr> m_q;
    std::vector<Row> m_rows;
    bool m_finish = false;
    std::string m_api;
    int m_eyeW = 0, m_eyeH = 0;

    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::wstring mp4 = base + L".mp4";
        Com<IMFSinkWriter> sw;
        DWORD stream = 0;
        bool ok = OpenSink(mp4, sw, stream);
        if (!ok) Log("could not create %s", Narrow(mp4).c_str());
        for (;;) {
            EncPtr s;
            {
                std::unique_lock<std::mutex> lk(m_m);
                m_cv.wait(lk, [&] { return m_finish || !m_q.empty(); });
                if (m_q.empty() && m_finish) break;
                s = m_q.front(); m_q.pop_front();
            }
            if (!ok) continue;
            if (firstT < 0) { if (!s->key) continue; firstT = s->t; firstDisplayNs = s->displayNs; }
            if (s->t < lastT) continue;
            lastT = s->t;
            Com<IMFMediaBuffer> buf;
            Com<IMFSample> smp;
            BYTE* p = nullptr;
            if (FAILED(MFCreateMemoryBuffer((DWORD)s->data.size(), buf.Put())) || FAILED(buf->Lock(&p, nullptr, nullptr))) continue;
            memcpy(p, s->data.data(), s->data.size());
            buf->Unlock();
            buf->SetCurrentLength((DWORD)s->data.size());
            MFCreateSample(smp.Put());
            smp->AddBuffer(buf.Get());
            smp->SetSampleTime(s->t - firstT);
            smp->SetSampleDuration(10000000LL / std::max(1, fmt.fps));
            if (s->key) smp->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
            if (SUCCEEDED(sw->WriteSample(stream, smp.Get()))) written++;
        }
        if (ok) {
            HRESULT hr = sw->Finalize();
            if (FAILED(hr)) Log("finalize %s failed: 0x%08lx", Narrow(mp4).c_str(), (unsigned long)hr);
        }
        sw.Reset();
        WriteCsv();
        WriteJson();
        Log("saved %s: %llu frames, %.1f s", Narrow(mp4).c_str(), (unsigned long long)written.load(), Seconds());
        CoUninitialize();
        done = true;
    }

    bool OpenSink(const std::wstring& path, Com<IMFSinkWriter>& sw, DWORD& stream) {
        Com<IMFAttributes> a;
        MFCreateAttributes(a.Put(), 4);
        a->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        a->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, a.Get(), sw.Put());
        if (FAILED(hr)) { Log("MFCreateSinkWriterFromURL: 0x%08lx", (unsigned long)hr); return false; }
        Com<IMFMediaType> t;
        MFCreateMediaType(t.Put());
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, fmt.subtype);
        MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, fmt.width, fmt.height);
        MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, fmt.fps, 1);
        MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        t->SetUINT32(MF_MT_AVG_BITRATE, fmt.bitrate);
        t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (!fmt.seqHeader.empty()) t->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, fmt.seqHeader.data(), (UINT32)fmt.seqHeader.size());
        if (FAILED(hr = sw->AddStream(t.Get(), &stream))) { Log("sink AddStream: 0x%08lx", (unsigned long)hr); return false; }
        if (FAILED(hr = sw->SetInputMediaType(stream, t.Get(), nullptr))) { Log("sink SetInputMediaType: 0x%08lx", (unsigned long)hr); return false; }
        if (FAILED(hr = sw->BeginWriting())) { Log("sink BeginWriting: 0x%08lx", (unsigned long)hr); return false; }
        return true;
    }

    static void P(FILE* f, const Pose& p) { fprintf(f, ",%.5f,%.5f,%.5f,%.6f,%.6f,%.6f,%.6f", p.px, p.py, p.pz, p.qx, p.qy, p.qz, p.qw); }
    static void F(FILE* f, const Fov& v) { fprintf(f, ",%.6f,%.6f,%.6f,%.6f", v.left, v.right, v.up, v.down); }

    void WriteCsv() {
        std::vector<Row> rows;
        { std::lock_guard<std::mutex> lk(m_m); rows.swap(m_rows); }
        std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.fi.displayTimeNs < b.fi.displayTimeNs; });
        FILE* f = _wfopen((base + L".csv").c_str(), L"wb");
        if (!f) return;
        fprintf(f, "frame,t_ms,display_ns,game_frame,new_frame,reprojected,encoded,"
                   "head_px,head_py,head_pz,head_qx,head_qy,head_qz,head_qw,"
                   "rend_px,rend_py,rend_pz,rend_qx,rend_qy,rend_qz,rend_qw,"
                   "l_px,l_py,l_pz,l_qx,l_qy,l_qz,l_qw,r_px,r_py,r_pz,r_qx,r_qy,r_qz,r_qw,"
                   "l_fov_l,l_fov_r,l_fov_u,l_fov_d,r_fov_l,r_fov_r,r_fov_u,r_fov_d,"
                   "pad_buttons,pad_lx,pad_ly,pad_rx,pad_ry,pad_lt,pad_rt,tag\n");
        int64_t t0 = firstDisplayNs ? firstDisplayNs : (rows.empty() ? 0 : rows.front().fi.displayTimeNs);
        uint64_t n = 0;
        for (const Row& r : rows) {
            if (r.fi.displayTimeNs < t0) continue;
            const FrameInfo& fi = r.fi;
            fprintf(f, "%llu,%.3f,%lld,%llu,%d,%d,%d", (unsigned long long)n++, double(fi.displayTimeNs - t0) * 1e-6,
                    (long long)fi.displayTimeNs, (unsigned long long)fi.gameFrame, fi.newGameFrame ? 1 : 0, fi.reprojected ? 1 : 0,
                    r.encoded ? 1 : 0);
            P(f, fi.head); P(f, fi.rendered); P(f, fi.eye[0]); P(f, fi.eye[1]); F(f, fi.fov[0]); F(f, fi.fov[1]);
            fprintf(f, ",0x%04x,%d,%d,%d,%d,%d,%d,%s\n", fi.pad.buttons, fi.pad.lx, fi.pad.ly, fi.pad.rx, fi.pad.ry, fi.pad.lt, fi.pad.rt, r.tag);
        }
        fclose(f);
        m_rowsWritten = n;
    }
    uint64_t m_rowsWritten = 0;

    void WriteJson() {
        FILE* f = _wfopen((base + L".json").c_str(), L"wb");
        if (!f) return;
        auto fname = [](const std::wstring& p) { size_t k = p.find_last_of(L"\\/"); return Narrow(k == std::wstring::npos ? p : p.substr(k + 1)); };
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(f, "{\n");
        fprintf(f, "  \"kind\": \"%s\",\n", kind.c_str());
        fprintf(f, "  \"mod\": \"%s\",\n  \"mod_version\": \"%s\",\n", JsonEscape(g_cfg.modName).c_str(), JsonEscape(g_cfg.modVersion).c_str());
        fprintf(f, "  \"saved\": \"%04d-%02d-%02d %02d:%02d:%02d\",\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        fprintf(f, "  \"video\": \"%s.mp4\",\n  \"frames_csv\": \"%s.csv\",\n", JsonEscape(fname(base)).c_str(), JsonEscape(fname(base)).c_str());
        fprintf(f, "  \"codec\": \"%s\",\n  \"width\": %d,\n  \"height\": %d,\n  \"layout\": \"left eye | right eye\",\n",
                fmt.codec.c_str(), fmt.width, fmt.height);
        fprintf(f, "  \"source_eye_size\": [%d, %d],\n  \"api\": \"%s\",\n", m_eyeW, m_eyeH, m_api.c_str());
        fprintf(f, "  \"nominal_fps\": %d,\n  \"bitrate_mbps\": %.1f,\n", fmt.fps, fmt.bitrate / 1e6);
        fprintf(f, "  \"video_frames\": %llu,\n  \"csv_rows\": %llu,\n  \"duration_s\": %.3f,\n  \"first_display_ns\": %lld,\n",
                (unsigned long long)written.load(), (unsigned long long)m_rowsWritten, Seconds(), (long long)firstDisplayNs);
        fprintf(f, "  \"config_file\": \"%s\",\n", JsonEscape(Narrow(g_cfg.configPath)).c_str());
        fprintf(f, "  \"config\": \"%s\"\n}\n", JsonEscape(ReadTextFile(g_cfg.configPath)).c_str());
        fclose(f);
    }
};

// ---------------------------------------------------------------------------------------------------
// async-callback helpers
// ---------------------------------------------------------------------------------------------------
struct CallbackBase : IMFAsyncCallback {
    STDMETHODIMP QueryInterface(REFIID r, void** o) override {
        if (r == __uuidof(IUnknown) || r == __uuidof(IMFAsyncCallback)) { *o = static_cast<IMFAsyncCallback*>(this); return S_OK; }
        *o = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }     // static lifetime
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
};

struct PoolEntry;
struct SampleReturn : CallbackBase {
    PoolEntry* entry = nullptr;
    STDMETHODIMP Invoke(IMFAsyncResult* r) override;
};

struct PoolEntry {
    Com<ID3D11Texture2D> tex;
    Com<ID3D11VideoProcessorOutputView> view;
    std::mutex m;
    IMFSample* sample = nullptr;     // our reference while the entry is free
    std::atomic<bool> free{true};
    SampleReturn cb;
};

STDMETHODIMP SampleReturn::Invoke(IMFAsyncResult* r) {
    IUnknown* obj = nullptr;
    if (SUCCEEDED(r->GetObject(&obj)) && obj) {
        IMFSample* s = nullptr;
        obj->QueryInterface(__uuidof(IMFSample), (void**)&s);
        obj->Release();
        std::lock_guard<std::mutex> lk(entry->m);
        if (entry->sample) entry->sample->Release();
        entry->sample = s;
    }
    entry->free = true;
    return S_OK;
}

struct QueuedFrame {
    detail::Slot* slot;
    ID3D11Fence* fence;
    uint64_t value;
    FrameInfo fi;
    char tag[32];
};

// ---------------------------------------------------------------------------------------------------
// the recorder
// ---------------------------------------------------------------------------------------------------
class Recorder;
struct EventCb : CallbackBase {
    Recorder* rec = nullptr;
    STDMETHODIMP Invoke(IMFAsyncResult* r) override;
};

class Recorder {
public:
    // ---- public state ----
    std::mutex m;
    std::condition_variable cv;
    bool initialized = false, stop = false;
    std::atomic<bool> recording{false};
    std::atomic<bool> errorState{false};
    std::string error;

    // device
    LUID luid{};
    bool haveDevice = false;
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D11DeviceContext4> ctx4;
    Com<ID3D11VideoDevice> vdev;
    Com<ID3D11VideoContext> vctx;
    Com<ID3D11Fence> fence;          // core's own fence: slot "done" values
    std::atomic<uint64_t> fenceValue{0};
    std::string api;
    int srcEyeW = 0, srcEyeH = 0;

    // size
    int outW = 0, outH = 0;
    std::atomic<uint32_t> gen{0};
    bool reconfig = false;

    // encoder
    Com<IMFActivate> act;
    Com<IMFTransform> mft;
    Com<IMFMediaEventGenerator> evgen;
    Com<ICodecAPI> codecApi;
    Com<IMFDXGIDeviceManager> mgr;
    UINT mgrToken = 0;
    Com<ID3D11VideoProcessorEnumerator> vpEnum;
    Com<ID3D11VideoProcessor> vp;
    Com<ID3D11Texture2D> vpIn;          // private copy of the slot for the video processor
    std::vector<std::pair<ID3D11Texture2D*, Com<ID3D11VideoProcessorInputView>>> inViews;
    std::vector<std::unique_ptr<PoolEntry>> pool;
    DWORD inId = 0, outId = 0;
    MFT_OUTPUT_STREAM_INFO outInfo{};
    StreamFormat fmt;
    bool encoderReady = false, encoderFailed = false;
    int needInput = 0;
    std::deque<MediaEventType> events;
    uint32_t encGeneration = 0;      // events from older encoders are ignored
    EventCb evCb;
    int64_t timeBase = 0, lastT = -1;
    std::deque<std::pair<int64_t, int64_t>> pendingTimes;   // encoder time -> display ns
    bool forceKey = false;

    // frames
    std::deque<QueuedFrame> frames;
    std::thread encThread, ctlThread;

    // replay ring + rows
    std::deque<EncPtr> replay;
    std::deque<Row> rows;            // last replaySec + 2 s of headset frames
    std::unique_ptr<Writer> recWriter;
    bool recWaitKey = false;
    std::vector<std::unique_ptr<Writer>> finishing;
    std::wstring lastSaved, currentFile;

    // stats
    std::atomic<uint64_t> framesEncoded{0}, framesSkipped{0}, headsetFrames{0};
    std::atomic<uint64_t> skipNoSlot{0}, skipBusy{0}, skipQueue{0}, skipNoPool{0}, skipOther{0};

    // pad (control thread)
    std::atomic<uint64_t> padPacked{0};
    std::atomic<bool> padValid{false};

    // ---------------------------------------------------------------------------------------------
    bool CreateDevice(const LUID& id) {
        HMODULE dxgi = LoadLibraryW(L"C:\\Windows\\System32\\dxgi.dll");
        HMODULE d3d = LoadLibraryW(L"C:\\Windows\\System32\\d3d11.dll");
        if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
        if (!d3d) d3d = LoadLibraryW(L"d3d11.dll");
        auto pFactory = (HRESULT(WINAPI*)(REFIID, void**))GetProcAddress(dxgi, "CreateDXGIFactory1");
        auto pCreate = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d, "D3D11CreateDevice");
        if (!pFactory || !pCreate) { error = "d3d11 / dxgi not found"; return false; }
        Com<IDXGIFactory1> f;
        if (FAILED(pFactory(__uuidof(IDXGIFactory1), (void**)f.Put()))) { error = "CreateDXGIFactory1 failed"; return false; }
        Com<IDXGIAdapter1> ad, found;
        for (UINT i = 0; SUCCEEDED(f->EnumAdapters1(i, ad.Put())); ++i) {
            DXGI_ADAPTER_DESC1 d{}; ad->GetDesc1(&d);
            if (d.AdapterLuid.LowPart == id.LowPart && d.AdapterLuid.HighPart == id.HighPart) { found = ad; break; }
        }
        if (!found) { error = "recording GPU not found by LUID"; return false; }
        D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = pCreate(found.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2, D3D11_SDK_VERSION,
                             dev.Put(), nullptr, ctx.Put());
        if (FAILED(hr)) { error = "D3D11CreateDevice (video) failed"; Log("D3D11CreateDevice: 0x%08lx", (unsigned long)hr); return false; }
        Com<ID3D11Multithread> mt;
        if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)mt.Put()))) mt->SetMultithreadProtected(TRUE);
        if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)ctx4.Put()))) { error = "ID3D11DeviceContext4 missing (Windows 10 1703+)"; return false; }
        Com<ID3D11Device5> d5;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)d5.Put())) ||
            FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void**)fence.Put()))) { error = "ID3D11Fence not available"; return false; }
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)vdev.Put())) ||
            FAILED(ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void**)vctx.Put()))) { error = "D3D11 video device missing"; return false; }
        DXGI_ADAPTER_DESC1 d{}; found->GetDesc1(&d);
        Log("recorder device on %s", Narrow(d.Description).c_str());
        return true;
    }

    void ComputeSize() {
        int h = std::min(g_cfg.eyeHeight, srcEyeH > 0 ? srcEyeH : g_cfg.eyeHeight);
        double aspect = srcEyeH > 0 ? double(srcEyeW) / double(srcEyeH) : 1.0;
        int ew = int(std::lround(h * aspect));
        int maxW = g_cfg.codec == "h264" ? 4096 : 8192, maxH = maxW;
        if (2 * ew > maxW) { double s = double(maxW) / (2.0 * ew); ew = int(ew * s); h = int(h * s); }
        if (h > maxH) { double s = double(maxH) / h; ew = int(ew * s); h = int(h * s); }
        ew &= ~7; h &= ~7;
        int w = 2 * ew;
        if (w != outW || h != outH) { outW = w; outH = h; gen++; }
    }

    // ---------------------------------------------------------------------------------------------
    // encoder
    bool CreateEncoder(const std::string& codec) {
        fmt = StreamFormat{};
        fmt.codec = codec;
        fmt.subtype = codec == "h264" ? MFVideoFormat_H264 : MFVideoFormat_HEVC;
        fmt.width = outW; fmt.height = outH; fmt.fps = g_cfg.fps; fmt.bitrate = g_cfg.bitrateMbps * 1000000;
        if (codec == "h264" && (outW > 4096 || outH > 4096)) { Log("h264: %dx%d is above the 4096 limit", outW, outH); return false; }

        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, out{MFMediaType_Video, fmt.subtype};
        IMFActivate** acts = nullptr; UINT32 n = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out, &acts, &n);
        if (FAILED(hr) || n == 0) { Log("no hardware %s encoder", codec.c_str()); if (acts) CoTaskMemFree(acts); return false; }
        UINT32 pick = 0;
        for (UINT32 i = 0; i < n; ++i) {
            UINT64 l = 0;
            if (SUCCEEDED(acts[i]->GetUINT64(MFT_ENUM_ADAPTER_LUID, &l)) &&
                (DWORD)(l & 0xffffffff) == luid.LowPart && (LONG)(l >> 32) == luid.HighPart) { pick = i; break; }
        }
        act.Reset(); act.p = acts[pick]; act->AddRef();
        for (UINT32 i = 0; i < n; ++i) acts[i]->Release();
        CoTaskMemFree(acts);
        wchar_t name[128] = L"?"; UINT32 nl = 0;
        act->GetString(MFT_FRIENDLY_NAME_Attribute, name, 128, &nl);
        if (FAILED(hr = act->ActivateObject(__uuidof(IMFTransform), (void**)mft.Put()))) { Log("ActivateObject: 0x%08lx", (unsigned long)hr); return false; }
        Com<IMFAttributes> at;
        if (SUCCEEDED(mft->GetAttributes(at.Put())) && at) {
            UINT32 async = 0;
            at->GetUINT32(MF_TRANSFORM_ASYNC, &async);
            if (!async) { Log("%s encoder is not asynchronous; not supported", Narrow(name).c_str()); return false; }
            at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            at->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        if (FAILED(hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr.Get()))) { Log("SET_D3D_MANAGER: 0x%08lx", (unsigned long)hr); return false; }
        if (mft->GetStreamIDs(1, &inId, 1, &outId) == E_NOTIMPL) { inId = 0; outId = 0; }

        if (SUCCEEDED(mft->QueryInterface(__uuidof(ICodecAPI), (void**)codecApi.Put())) && codecApi) {
            auto U = [&](const GUID& g, ULONG v) { VARIANT x; VariantInit(&x); x.vt = VT_UI4; x.ulVal = v; codecApi->SetValue(&g, &x); };
            auto Bo = [&](const GUID& g, bool v) { VARIANT x; VariantInit(&x); x.vt = VT_BOOL; x.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; codecApi->SetValue(&g, &x); };
            U(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
            U(CODECAPI_AVEncCommonMeanBitRate, fmt.bitrate);
            U(CODECAPI_AVEncCommonMaxBitRate, fmt.bitrate + fmt.bitrate / 2);
            U(CODECAPI_AVEncMPVGOPSize, std::max(1, g_cfg.fps * g_cfg.keyframeSec));
            U(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
            Bo(CODECAPI_AVLowLatencyMode, true);
        }

        Com<IMFMediaType> ot;
        MFCreateMediaType(ot.Put());
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        ot->SetGUID(MF_MT_SUBTYPE, fmt.subtype);
        ot->SetUINT32(MF_MT_AVG_BITRATE, fmt.bitrate);
        MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, outW, outH);
        MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, fmt.fps, 1);
        MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, codec == "h264" ? (UINT32)eAVEncH264VProfile_High : (UINT32)eAVEncH265VProfile_Main_420_8);
        ot->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        ot->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        ot->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        ot->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (FAILED(hr = mft->SetOutputType(outId, ot.Get(), 0))) { Log("%s SetOutputType %dx%d: 0x%08lx", codec.c_str(), outW, outH, (unsigned long)hr); return false; }

        Com<IMFMediaType> it;
        for (DWORD i = 0;; ++i) {
            Com<IMFMediaType> t;
            if (FAILED(mft->GetInputAvailableType(inId, i, t.Put()))) break;
            GUID st{}; t->GetGUID(MF_MT_SUBTYPE, &st);
            if (st == MFVideoFormat_NV12) { it = t; break; }
        }
        if (!it) { MFCreateMediaType(it.Put()); it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12); }
        MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, outW, outH);
        MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, fmt.fps, 1);
        MFSetAttributeRatio(it.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        it->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        it->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        if (FAILED(hr = mft->SetInputType(inId, it.Get(), 0))) { Log("SetInputType NV12: 0x%08lx", (unsigned long)hr); return false; }
        mft->GetOutputStreamInfo(outId, &outInfo);

        Com<IMFMediaEventGenerator> g;
        if (FAILED(mft->QueryInterface(__uuidof(IMFMediaEventGenerator), (void**)g.Put()))) return false;
        mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        { std::lock_guard<std::mutex> lk(m); encGeneration++; evgen = g; needInput = 0; events.clear(); }
        g->BeginGetEvent(&evCb, nullptr);
        Log("encoder: %s, %s %dx%d @ %d fps, %d Mbit/s, keyframe every %d s", Narrow(name).c_str(), codec.c_str(), outW, outH,
            fmt.fps, g_cfg.bitrateMbps, g_cfg.keyframeSec);
        return true;
    }

    bool CreateVideoProcessor() {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = outW; cd.InputHeight = outH; cd.OutputWidth = outW; cd.OutputHeight = outH;
        cd.InputFrameRate = {(UINT)g_cfg.fps, 1}; cd.OutputFrameRate = {(UINT)g_cfg.fps, 1};
        cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        HRESULT hr = vdev->CreateVideoProcessorEnumerator(&cd, vpEnum.Put());
        if (FAILED(hr)) { Log("CreateVideoProcessorEnumerator: 0x%08lx", (unsigned long)hr); return false; }
        UINT fl = 0;
        vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_R8G8B8A8_UNORM, &fl);
        if (!(fl & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) Log("warning: video processor reports no RGBA8 input support");
        if (FAILED(hr = vdev->CreateVideoProcessor(vpEnum.Get(), 0, vp.Put()))) { Log("CreateVideoProcessor: 0x%08lx", (unsigned long)hr); return false; }
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{}; inCs.RGB_Range = 0;            // full-range RGB in
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{}; outCs.YCbCr_Matrix = 1;       // BT.709, 16-235 out
        outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCs);
        vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &outCs);
        RECT r{0, 0, outW, outH};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &r);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &r);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &r);

        for (int i = 0; i < 8; ++i) {
            auto e = std::make_unique<PoolEntry>();
            e->cb.entry = e.get();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = outW; td.Height = outH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, e->tex.Put()))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, e->tex.Put()))) { Log("NV12 texture %dx%d: 0x%08lx", outW, outH, (unsigned long)hr); return false; }
            }
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(hr = vdev->CreateVideoProcessorOutputView(e->tex.Get(), vpEnum.Get(), &ovd, e->view.Put()))) { Log("VP output view: 0x%08lx", (unsigned long)hr); return false; }
            Com<IMFMediaBuffer> buf;
            if (FAILED(hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), e->tex.Get(), 0, FALSE, buf.Put()))) { Log("MFCreateDXGISurfaceBuffer: 0x%08lx", (unsigned long)hr); return false; }
            Com<IMFTrackedSample> ts;
            if (FAILED(hr = MFCreateTrackedSample(ts.Put()))) { Log("MFCreateTrackedSample: 0x%08lx", (unsigned long)hr); return false; }
            ts->QueryInterface(__uuidof(IMFSample), (void**)&e->sample);
            e->sample->AddBuffer(buf.Get());
            pool.push_back(std::move(e));
        }
        return true;
    }

    void DestroyEncoder() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        Com<IMFMediaEventGenerator> oldGen;
        { std::lock_guard<std::mutex> lk(m); encGeneration++; oldGen = evgen; evgen.Reset(); }
        if (act) act->ShutdownObject();
        oldGen.Reset(); codecApi.Reset(); mft.Reset(); act.Reset();
        // wait for the encoder to hand back our input samples, then free the pool
        for (int i = 0; i < 50; ++i) {
            bool all = true;
            for (auto& e : pool) all = all && e->free.load();
            if (all) break;
            Sleep(10);
        }
        bool all = true;
        for (auto& e : pool) all = all && e->free.load();
        if (all) {
            for (auto& e : pool) { std::lock_guard<std::mutex> lk(e->m); if (e->sample) { e->sample->Release(); e->sample = nullptr; } }
            pool.clear();
        } else {
            Log("encoder kept input samples; leaking the pool");
            for (auto& e : pool) e.release();
            pool.clear();
        }
        inViews.clear(); vp.Reset(); vpEnum.Reset(); vpIn.Reset();
        std::lock_guard<std::mutex> lk(m);
        encoderReady = false; needInput = 0; events.clear(); pendingTimes.clear(); lastT = -1;
    }

    bool SetUpEncoder() {
        if (!mgr) {
            if (FAILED(MFCreateDXGIDeviceManager(&mgrToken, mgr.Put())) || FAILED(mgr->ResetDevice(dev.Get(), mgrToken))) {
                error = "MFCreateDXGIDeviceManager failed"; return false;
            }
        }
        if (!CreateVideoProcessor()) { DestroyEncoder(); error = "video processor setup failed"; return false; }
        std::string first = g_cfg.codec == "h264" ? "h264" : "hevc";
        std::string second = first == "h264" ? "hevc" : "h264";
        if (!CreateEncoder(first)) {
            DestroyEncoder();
            Log("%s encoder unavailable, trying %s", first.c_str(), second.c_str());
            if (!CreateVideoProcessor() || !CreateEncoder(second)) {
                DestroyEncoder();
                error = "no usable hardware encoder (try RecordCodec / a lower RecordEyeHeight)";
                return false;
            }
        }
        encoderReady = true;
        timeBase = 0;
        return true;
    }

    ID3D11VideoProcessorInputView* InView(ID3D11Texture2D* t) {
        for (auto& p : inViews) if (p.first == t) return p.second.Get();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{}; d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        Com<ID3D11VideoProcessorInputView> v;
        HRESULT hr = vdev->CreateVideoProcessorInputView(t, vpEnum.Get(), &d, v.Put());
        if (FAILED(hr)) { Log("VP input view: 0x%08lx", (unsigned long)hr); return nullptr; }
        inViews.emplace_back(t, v);
        return v.Get();
    }

    void AddRow(const FrameInfo& fi, const char* tag, bool encoded) {
        Row r{};
        r.fi = fi; r.fi.tag = nullptr; r.encoded = encoded;
        if (!r.fi.pad.valid && padValid.load()) {
            uint64_t v = padPacked.load();
            r.fi.pad.buttons = uint16_t(v); r.fi.pad.lx = int16_t(v >> 16); r.fi.pad.ly = int16_t(v >> 32);
            r.fi.pad.lt = uint8_t(v >> 48); r.fi.pad.rt = uint8_t(v >> 56);
            r.fi.pad.rx = m_padRx; r.fi.pad.ry = m_padRy; r.fi.pad.valid = true;
        }
        snprintf(r.tag, sizeof r.tag, "%s", tag ? tag : "");
        for (char& c : r.tag) if (c == ',' || c == '\n' || c == '\r') c = ' ';
        // caller holds m
        if (recWriter) recWriter->PushRow(r);
        {
            rows.push_back(r);
            int64_t keepNs = int64_t(g_cfg.replaySec + 3) * 1000000000LL;
            while (!rows.empty() && (r.fi.displayTimeNs - rows.front().fi.displayTimeNs > keepNs || rows.size() > 200000)) rows.pop_front();
        }
    }
    std::atomic<int16_t> m_padRx{0}, m_padRy{0};

    // encoder thread: one frame in
    // Returns true when the frame went into the encoder. An async MFT asks for input (METransformNeedInput) and only
    // asks again after ProcessInput, so a frame dropped here must give its request back (caller), otherwise the
    // encoder waits forever (seen when the first frames were drawn before a size change).
    bool FeedFrame(QueuedFrame& f) {
        if (f.slot->w != outW || f.slot->h != outH) {     // drawn before a size change
            f.slot->state = 0;
            framesSkipped++;
            std::lock_guard<std::mutex> lk(m);
            AddRow(f.fi, f.tag, false);
            return false;
        }
        PoolEntry* e = nullptr;
        for (auto& p : pool) if (p->free.load()) { e = p.get(); break; }
        // The video processor gets a private, non-shared RGBA8 copy: on the RTX 5070 (MEA VR, 2026-11-29) it rejected
        // the shared slot texture (UAV + shared NT handle) with E_INVALIDARG on every Blt.
        if (!vpIn) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = outW; td.Height = outH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hc = dev->CreateTexture2D(&td, nullptr, vpIn.Put());
            if (FAILED(hc)) Log("VP input copy %dx%d: 0x%08lx", outW, outH, (unsigned long)hc);
        }
        ID3D11VideoProcessorInputView* iv = e && vpIn ? InView(vpIn.Get()) : nullptr;
        if (!e || !iv) {
            f.slot->state = 0;
            framesSkipped++;
            (e ? skipOther : skipNoPool)++;
            std::lock_guard<std::mutex> lk(m);
            AddRow(f.fi, f.tag, false);
            return false;
        }
        ctx4->Wait(f.fence, f.value);
        ctx->CopyResource(vpIn.Get(), f.slot->recTex);
        D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = iv;
        HRESULT hr = vctx->VideoProcessorBlt(vp.Get(), e->view.Get(), 0, 1, &st);
        if (FAILED(hr)) {
            static int n = 0;
            if (n++ < 2) {
                D3D11_TEXTURE2D_DESC a{}, b{}; f.slot->recTex->GetDesc(&a); e->tex->GetDesc(&b);
                Log("VideoProcessorBlt detail: slot %ux%u fmt %d bind 0x%x misc 0x%x, output %ux%u fmt %d bind 0x%x, content %dx%d",
                    a.Width, a.Height, (int)a.Format, a.BindFlags, a.MiscFlags, b.Width, b.Height, (int)b.Format, b.BindFlags, outW, outH);
            }
        }
        uint64_t v = ++fenceValue;
        ctx4->Signal(fence.Get(), v);
        f.slot->doneValue = v;
        f.slot->state = 3;
        ctx->Flush();
        if (FAILED(hr)) {
            static int n = 0; if (n++ < 5) Log("VideoProcessorBlt: 0x%08lx", (unsigned long)hr);
            framesSkipped++;
            std::lock_guard<std::mutex> lk(m);
            AddRow(f.fi, f.tag, false);
            return false;
        }
        if (timeBase == 0) timeBase = f.fi.displayTimeNs - 1;
        int64_t t = (f.fi.displayTimeNs - timeBase) / 100;
        if (t <= lastT) t = lastT + 1;
        lastT = t;
        IMFSample* s = nullptr;
        { std::lock_guard<std::mutex> lk(e->m); s = e->sample; e->sample = nullptr; }
        if (!s) { framesSkipped++; return false; }
        e->free = false;
        s->SetSampleTime(t);
        s->SetSampleDuration(10000000LL / std::max(1, fmt.fps));
        Com<IMFTrackedSample> ts;
        s->QueryInterface(__uuidof(IMFTrackedSample), (void**)ts.Put());
        if (ts) ts->SetAllocator(&e->cb, nullptr);
        if (forceKey && codecApi) {
            VARIANT x; VariantInit(&x); x.vt = VT_UI4; x.ulVal = 1;
            codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &x);
            forceKey = false;
        }
        hr = mft->ProcessInput(inId, s, 0);
        s->Release();      // the encoder holds it now; SampleReturn gets it back
        {
            std::lock_guard<std::mutex> lk(m);
            pendingTimes.emplace_back(t, f.fi.displayTimeNs);
            if (pendingTimes.size() > 64) pendingTimes.pop_front();
            AddRow(f.fi, f.tag, SUCCEEDED(hr));
        }
        if (SUCCEEDED(hr)) framesEncoded++;
        else { framesSkipped++; static int n = 0; if (n++ < 5) Log("ProcessInput: 0x%08lx", (unsigned long)hr); }
        return SUCCEEDED(hr);
    }

    static void ParamSets(const std::vector<uint8_t>& d, bool hevc, std::vector<uint8_t>& out) {
        size_t i = 0, n = d.size();
        auto next = [&](size_t from) -> size_t {
            for (size_t k = from; k + 3 <= n; ++k) if (d[k] == 0 && d[k + 1] == 0 && d[k + 2] == 1) return k;
            return n;
        };
        i = next(0);
        while (i < n) {
            size_t s = i + 3, e = next(s);
            size_t end = e;
            if (end < n && end > s && d[end - 1] == 0) --end;     // 4-byte start code of the next NAL
            if (s < n) {
                int type = hevc ? (d[s] >> 1) & 0x3f : d[s] & 0x1f;
                bool ps = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
                if (ps) { static const uint8_t sc[4] = {0, 0, 0, 1}; out.insert(out.end(), sc, sc + 4); out.insert(out.end(), d.begin() + s, d.begin() + end); }
            }
            i = e;
        }
    }

    // encoder thread: one frame out
    void DrainOutput() {
        MFT_OUTPUT_DATA_BUFFER ob{}; ob.dwStreamID = outId;
        Com<IMFSample> own;
        bool provides = (outInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        if (!provides) {
            Com<IMFMediaBuffer> b;
            MFCreateMemoryBuffer(std::max<DWORD>(outInfo.cbSize, DWORD(outW) * outH), b.Put());
            MFCreateSample(own.Put());
            own->AddBuffer(b.Get());
            ob.pSample = own.Get();
        }
        DWORD status = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            Com<IMFMediaType> t;
            if (SUCCEEDED(mft->GetOutputAvailableType(outId, 0, t.Put()))) mft->SetOutputType(outId, t.Get(), 0);
            mft->GetOutputStreamInfo(outId, &outInfo);
            if (ob.pSample && ob.pSample != own.Get()) ob.pSample->Release();
            return;
        }
        if (FAILED(hr) || !ob.pSample) { if (ob.pSample && ob.pSample != own.Get()) ob.pSample->Release(); return; }
        IMFSample* s = ob.pSample;
        auto es = std::make_shared<EncSample>();
        s->GetSampleTime(&es->t);
        UINT32 clean = 0;
        es->key = SUCCEEDED(s->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean;
        Com<IMFMediaBuffer> cb;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(cb.Put()))) {
            BYTE* p = nullptr; DWORD len = 0;
            if (SUCCEEDED(cb->Lock(&p, nullptr, &len))) { es->data.assign(p, p + len); cb->Unlock(); }
        }
        if (s != own.Get()) s->Release();
        if (es->data.empty()) return;
        if (fmt.seqHeader.empty()) {
            Com<IMFMediaType> t;
            UINT32 sz = 0;
            if (SUCCEEDED(mft->GetOutputCurrentType(outId, t.Put())) && SUCCEEDED(t->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &sz)) && sz) {
                fmt.seqHeader.resize(sz);
                t->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, fmt.seqHeader.data(), sz, nullptr);
            } else if (es->key) {
                ParamSets(es->data, fmt.subtype == MFVideoFormat_HEVC, fmt.seqHeader);
            }
            if (!fmt.seqHeader.empty()) Log("stream parameter sets: %u bytes", (unsigned)fmt.seqHeader.size());
        }
        std::lock_guard<std::mutex> lk(m);
        for (auto& pt : pendingTimes) if (pt.first == es->t) { es->displayNs = pt.second; break; }
        if (!es->displayNs) es->displayNs = timeBase + es->t * 100;
        EncPtr sp = es;
        if (g_cfg.replaySec > 0) {
            replay.push_back(sp);
            const int64_t span = int64_t(g_cfg.replaySec) * 10000000LL;
            for (;;) {
                size_t k = 1;
                while (k < replay.size() && !replay[k]->key) ++k;
                if (k >= replay.size() || replay.back()->t - replay[k]->t < span) break;
                replay.erase(replay.begin(), replay.begin() + k);
            }
            while (!replay.empty() && !replay.front()->key) replay.pop_front();
        } else if (!replay.empty()) replay.clear();
        if (recording.load()) {
            if (!recWriter && recWaitKey && sp->key) {
                recWriter = std::make_unique<Writer>();
                recWriter->Begin(currentFile, "recording", fmt, api, srcEyeW, srcEyeH);
                recWaitKey = false;
                for (const Row& r : rows) if (r.fi.displayTimeNs >= sp->displayNs) recWriter->PushRow(r);
            }
            if (recWriter) recWriter->Push(sp);
        }
    }

    void EncoderThread() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            cv.wait_for(lk, std::chrono::seconds(1), [&] {
                return stop || reconfig || !events.empty() || (!frames.empty() && (!encoderReady || needInput > 0));
            });
            if (stop) break;
            if (reconfig && !recording.load()) {
                reconfig = false;
                std::deque<QueuedFrame> drop; drop.swap(frames);
                lk.unlock();
                for (auto& f : drop) f.slot->state = 0;
                if (encoderReady) DestroyEncoder();
                lk.lock();
                replay.clear();
                ComputeSize();
                encoderFailed = false; errorState = false; error.clear();
                continue;
            }
            reconfig = false;
            if (!frames.empty() && !encoderReady) {
                if (encoderFailed) {
                    for (auto& f : frames) { f.slot->state = 0; AddRow(f.fi, f.tag, false); }
                    frames.clear();
                    continue;
                }
                lk.unlock();
                bool ok = SetUpEncoder();
                lk.lock();
                if (!ok) { encoderFailed = true; errorState = true; Log("recording disabled: %s", error.c_str()); }
                continue;
            }
            if (!events.empty()) {
                MediaEventType t = events.front(); events.pop_front();
                if (t == METransformNeedInput) needInput++;
                else if (t == METransformHaveOutput) { lk.unlock(); DrainOutput(); lk.lock(); }
                continue;
            }
            {
                static DWORD stallSince = 0, lastLog = 0;
                DWORD now = GetTickCount();
                if (!frames.empty() && needInput == 0) {
                    if (!stallSince) stallSince = now;
                    if (now - stallSince > 2000 && now - lastLog > 5000) {
                        lastLog = now;
                        Log("stall: %zu frames waiting, encoder ready %d, needInput %d, events %zu, no input request for %lu ms",
                            frames.size(), (int)encoderReady, needInput, events.size(), (unsigned long)(now - stallSince));
                    }
                } else stallSince = 0;
            }
            if (needInput > 0 && !frames.empty()) {
                QueuedFrame f = frames.front(); frames.pop_front();
                needInput--;
                lk.unlock();
                bool fed = FeedFrame(f);
                lk.lock();
                if (!fed) needInput++;   // the encoder's request is still open
            }
        }
        std::deque<QueuedFrame> drop; drop.swap(frames);
        lk.unlock();
        for (auto& f : drop) f.slot->state = 0;
        if (encoderReady) DestroyEncoder();
        CoUninitialize();
    }

    void OnEvent(MediaEventType t, uint32_t g) {
        std::lock_guard<std::mutex> lk(m);
        if (g != encGeneration) return;
        events.push_back(t);
        cv.notify_all();
    }

    // ---------------------------------------------------------------------------------------------
    // control
    void StartRec() {
        std::lock_guard<std::mutex> lk(m);
        if (recording.load() || !g_cfg.enable) return;
        std::wstring dir = WithSlash(g_cfg.folder.empty() ? ModuleDir() + L"recordings" : g_cfg.folder);
        MakeDirs(dir);
        currentFile = dir + L"rec_" + Stamp();
        recWaitKey = true;
        forceKey = true;
        recording = true;
        Log("recording started: %s.mp4", Narrow(currentFile).c_str());
        cv.notify_all();
    }

    void StopRec() {
        std::lock_guard<std::mutex> lk(m);
        if (!recording.load()) return;
        recording = false;
        if (recWriter) { recWriter->Finish(); lastSaved = recWriter->base + L".mp4"; finishing.push_back(std::move(recWriter)); }
        else Log("recording stopped before the first keyframe: nothing written");
        Log("recording stopped (headset frames %llu, encoded %llu, skipped: no free slot %llu, front-end busy %llu, queue full %llu, encoder busy %llu, other %llu)",
            (unsigned long long)headsetFrames.load(), (unsigned long long)framesEncoded.load(), (unsigned long long)skipNoSlot.load(),
            (unsigned long long)skipBusy.load(), (unsigned long long)skipQueue.load(), (unsigned long long)skipNoPool.load(), (unsigned long long)skipOther.load());
        if (reconfig) cv.notify_all();
    }

    void SaveReplayNow() {
        std::lock_guard<std::mutex> lk(m);
        if (replay.empty()) { Log("save replay: nothing buffered (RecordReplaySec = %d, encoder %s)", g_cfg.replaySec, encoderReady ? "running" : "not running"); return; }
        std::wstring dir = WithSlash(g_cfg.folder.empty() ? ModuleDir() + L"recordings" : g_cfg.folder);
        MakeDirs(dir);
        auto w = std::make_unique<Writer>();
        w->Begin(dir + L"replay_" + Stamp(), "replay", fmt, api, srcEyeW, srcEyeH);
        int64_t from = replay.front()->displayNs, to = replay.back()->displayNs;
        for (const Row& r : rows) if (r.fi.displayTimeNs >= from && r.fi.displayTimeNs <= to) w->PushRow(r);
        for (auto& s : replay) w->Push(s);
        w->Finish();
        lastSaved = w->base + L".mp4";
        Log("saving replay (%.1f s): %s", double(replay.back()->t - replay.front()->t) * 1e-7, Narrow(lastSaved).c_str());
        finishing.push_back(std::move(w));
    }

    void ReapWriters(bool all) {
        std::vector<std::unique_ptr<Writer>> done;
        {
            std::lock_guard<std::mutex> lk(m);
            for (auto it = finishing.begin(); it != finishing.end();) {
                if (all || (*it)->done.load()) { done.push_back(std::move(*it)); it = finishing.erase(it); } else ++it;
            }
        }
        for (auto& w : done) w->Join();
    }

    void ControlThread() {
        typedef DWORD(WINAPI * XGetState)(DWORD, XINPUT_STATE*);
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        HMODULE xi = LoadLibraryW((std::wstring(sys) + L"\\xinput1_4.dll").c_str());
        if (!xi) xi = LoadLibraryW((std::wstring(sys) + L"\\xinput9_1_0.dll").c_str());
        XGetState getState = xi ? (XGetState)GetProcAddress(xi, "XInputGetState") : nullptr;
        int padUser = -1; DWORD lastScan = 0, comboSince = 0; bool comboFired = false;
        bool prevRec = false, prevSave = false;
        DWORD lastFiles = 0;
        while (!m_ctlStop.load()) {
            DWORD now = GetTickCount();
            // pad
            if (getState) {
                XINPUT_STATE xs{};
                if (padUser < 0 && now - lastScan > 2000) {
                    lastScan = now;
                    for (int u = 0; u < 4; ++u) if (getState(u, &xs) == ERROR_SUCCESS) { padUser = u; break; }
                }
                if (padUser >= 0) {
                    if (getState(padUser, &xs) == ERROR_SUCCESS) {
                        const XINPUT_GAMEPAD& g = xs.Gamepad;
                        padPacked = uint64_t(g.wButtons) | (uint64_t(uint16_t(g.sThumbLX)) << 16) | (uint64_t(uint16_t(g.sThumbLY)) << 32) |
                                    (uint64_t(g.bLeftTrigger) << 48) | (uint64_t(g.bRightTrigger) << 56);
                        m_padRx = g.sThumbRX; m_padRy = g.sThumbRY;
                        padValid = true;
                        if (g_cfg.padCombo && (g.wButtons & g_cfg.padCombo) == g_cfg.padCombo) {
                            if (!comboSince) comboSince = now;
                            if (!comboFired && now - comboSince >= (DWORD)g_cfg.padComboMs) { comboFired = true; Log("pad combo: save replay"); SaveReplayNow(); }
                        } else { comboSince = 0; comboFired = false; }
                    } else { padUser = -1; padValid = false; }
                }
            }
            // hotkeys
            if (g_cfg.hotkeys) {
                bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                bool rec = ctrl && (GetAsyncKeyState(g_cfg.hotkeyRecordVk) & 0x8000);
                bool sav = ctrl && (GetAsyncKeyState(g_cfg.hotkeySaveVk) & 0x8000);
                if (rec && !prevRec) { if (recording.load()) StopRec(); else StartRec(); }
                if (sav && !prevSave) SaveReplayNow();
                prevRec = rec; prevSave = sav;
            }
            // trigger files
            if (now - lastFiles >= 250) {
                lastFiles = now;
                std::wstring d = WithSlash(g_cfg.triggerFolder.empty() ? ModuleDir() : g_cfg.triggerFolder);
                auto take = [&](const wchar_t* n) {
                    std::wstring p = d + n;
                    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
                    DeleteFileW(p.c_str());
                    Log("trigger file %s", Narrow(n).c_str());
                    return true;
                };
                if (take(L"record.start")) StartRec();
                if (take(L"record.stop")) StopRec();
                if (take(L"record.toggle")) { if (recording.load()) StopRec(); else StartRec(); }
                if (take(L"replay.save")) SaveReplayNow();
                if (take(L"record.clip")) StartClip(g_cfg.clipSec, nullptr);
                ReapWriters(false);
            }
            ClipPoll(GetTickCount());
            Sleep(10);
        }
    }
    std::atomic<bool> m_ctlStop{false};
    // timed clip (menu "Record N seconds video", record.clip trigger): Start, Stop after N s, then the callback
    std::atomic<DWORD> clipUntil{0};
    void (*clipDone)() = nullptr;
    void StartClip(int sec, void (*done)()) {
        if (recording.load()) { Log("clip: already recording"); if (done) done(); return; }
        clipDone = done;
        StartRec();
        if (!recording.load()) { clipDone = nullptr; if (done) done(); return; }
        clipUntil = GetTickCount() + (DWORD)(std::max(1, sec) * 1000) + 1;
        Log("clip: recording %d s", sec);
    }
    void ClipPoll(DWORD now) {
        DWORD u = clipUntil.load();
        if (!u || (int)(now - u) < 0) return;
        clipUntil = 0;
        StopRec();
        auto d = clipDone; clipDone = nullptr;
        if (d) d();
    }
};

Recorder* g_rec = nullptr;

STDMETHODIMP EventCb::Invoke(IMFAsyncResult* r) {
    Recorder* R = rec;
    Com<IMFMediaEvent> ev;
    IMFMediaEventGenerator* gen = nullptr;
    uint32_t g;
    {
        std::lock_guard<std::mutex> lk(R->m);
        gen = R->evgen.Get();
        g = R->encGeneration;
        if (!gen) return S_OK;
        gen->AddRef();
    }
    HRESULT hr = gen->EndGetEvent(r, ev.Put());
    if (SUCCEEDED(hr) && ev) {
        MediaEventType t = MEUnknown;
        ev->GetType(&t);
        R->OnEvent(t, g);
        bool again;
        { std::lock_guard<std::mutex> lk(R->m); again = R->evgen.Get() == gen && R->encGeneration == g; }
        if (again) gen->BeginGetEvent(this, nullptr);
    }
    gen->Release();
    return S_OK;
}

} // namespace

// =====================================================================================================
// detail (front-end interface)
// =====================================================================================================
namespace detail {

bool Wanted() {
    Recorder* R = g_rec;
    return R && g_cfg.enable && !R->errorState.load() && (R->recording.load() || g_cfg.replaySec > 0);
}

bool Ensure(const LUID& luid, int eyeW, int eyeH, const char* api, int& outW, int& outH, uint32_t& outGen) {
    Recorder* R = g_rec;
    if (!R) return false;
    std::lock_guard<std::mutex> lk(R->m);
    if (!R->haveDevice) {
        R->luid = luid;
        R->haveDevice = true;
        if (!R->CreateDevice(luid)) {
            R->errorState = true;
            Log("recording disabled: %s", R->error.c_str());
            return false;
        }
    }
    if (R->errorState.load() || !R->dev) return false;
    if (R->luid.LowPart != luid.LowPart || R->luid.HighPart != luid.HighPart) return false;
    if (R->srcEyeW == 0 || (!R->encoderReady && (R->srcEyeW != eyeW || R->srcEyeH != eyeH))) {
        R->srcEyeW = eyeW; R->srcEyeH = eyeH; R->api = api ? api : "";
        if (!R->encoderReady) R->ComputeSize();
    } else if (R->srcEyeW != eyeW || R->srcEyeH != eyeH) {
        static int n = 0;
        if (n++ < 3) Log("eye size changed %dx%d -> %dx%d; the video keeps %dx%d (stretched)", R->srcEyeW, R->srcEyeH, eyeW, eyeH, R->outW, R->outH);
    }
    outW = R->outW; outH = R->outH; outGen = R->gen.load();
    return outW > 0 && outH > 0;
}

ID3D11Device* Device() { return g_rec ? g_rec->dev.Get() : nullptr; }

int TryAcquire(Slot* slots, int count) {
    Recorder* R = g_rec;
    if (!R || !R->fence) return -1;
    uint64_t done = R->fence->GetCompletedValue();
    for (int i = 0; i < count; ++i) {
        int s = slots[i].state.load();
        if (s == 3 && done >= slots[i].doneValue.load()) { slots[i].state = 0; s = 0; }
        if (s == 0) { int z = 0; if (slots[i].state.compare_exchange_strong(z, 1)) return i; }
    }
    return -1;
}

void Queue(Slot* slot, ID3D11Fence* f, uint64_t value, const FrameInfo& fi) {
    Recorder* R = g_rec;
    if (!R) return;
    R->headsetFrames++;
    std::lock_guard<std::mutex> lk(R->m);
    QueuedFrame q{slot, f, value, fi, {}};
    snprintf(q.tag, sizeof q.tag, "%s", fi.tag ? fi.tag : "");
    q.fi.tag = nullptr;
    slot->state = 2;
    if (R->frames.size() >= 3) {      // encoder far behind: drop the oldest
        QueuedFrame old = R->frames.front(); R->frames.pop_front();
        old.slot->state = 0;
        R->framesSkipped++;
        R->skipQueue++;
        R->AddRow(old.fi, old.tag, false);
    }
    R->frames.push_back(q);
    R->cv.notify_all();
}

void Abandon(Slot* slot) { slot->state = 0; }

void NoteSkipped(const FrameInfo& fi, int reason) {
    Recorder* R = g_rec;
    if (!R) return;
    R->headsetFrames++;
    R->framesSkipped++;
    (reason == SkipNoSlot ? R->skipNoSlot : reason == SkipBusy ? R->skipBusy : R->skipOther)++;
    std::lock_guard<std::mutex> lk(R->m);
    R->AddRow(fi, fi.tag, false);
}

int SrvFormat(int f, bool& enc) {
    enc = false;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: enc = true; return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: enc = true; return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: enc = true; return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: enc = true; return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT: enc = true; return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: enc = true; return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return f;
    }
}

void FillConsts(ShaderConsts& c, const Rect& l, int lw, int lh, bool encL, const Rect& r, int rw, int rh, bool encR, int dstW, int dstH) {
    memset(&c, 0, sizeof c);
    auto uv = [](float* o, const Rect& x, int w, int h) {
        int rw = x.w ? x.w : w, rh = x.h ? x.h : h;
        o[0] = float(x.x) / w; o[1] = float(x.y) / h; o[2] = float(x.x + rw) / w; o[3] = float(x.y + rh) / h;
    };
    uv(c.rectL, l, lw, lh); uv(c.rectR, r, rw, rh);
    c.dstW = dstW; c.dstH = dstH; c.encL = encL; c.encR = encR;
}

void FillOverlay(ShaderConsts& c, int k, const OverlayRect& o, bool enc) {
    for (int e = 0; e < 2; ++e) memcpy(c.ovRect[k * 2 + e], o.r[e], sizeof(float) * 4);
    c.ovAlpha[k] = o.opacity;
    c.ovOn[k] = (o.eye[0] ? 1u : 0u) | (o.eye[1] ? 2u : 0u);
    c.ovEnc[k] = enc; c.ovPremul[k] = o.premultiplied;
}

} // namespace detail

// =====================================================================================================
// public API
// =====================================================================================================
bool Init(const Settings& s) {
    if (g_rec) return true;
    g_cfg = s;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { Log("MFStartup failed: recording unavailable"); return false; }
    g_rec = new Recorder();
    g_rec->evCb.rec = g_rec;
    g_rec->initialized = true;
    g_rec->encThread = std::thread([] { g_rec->EncoderThread(); });
    g_rec->ctlThread = std::thread([] {
        // load the MP4 sink now, not on the first save (DLL loading takes the loader lock)
        LoadLibraryW(L"mfsrcsnk.dll"); LoadLibraryW(L"mfmp4srcsnk.dll"); LoadLibraryW(L"mfreadwrite.dll");
        g_rec->ControlThread();
    });
    Log("init: %s, eye height %d, %d Mbit/s, instant replay %d s, folder %s", g_cfg.codec.c_str(), g_cfg.eyeHeight, g_cfg.bitrateMbps,
        g_cfg.replaySec, Narrow(g_cfg.folder.empty() ? ModuleDir() + L"recordings" : g_cfg.folder).c_str());
    return true;
}

void Shutdown() {
    Recorder* R = g_rec;
    if (!R) return;
    R->StopRec();
    R->m_ctlStop = true;
    if (R->ctlThread.joinable()) R->ctlThread.join();
    { std::lock_guard<std::mutex> lk(R->m); R->stop = true; R->cv.notify_all(); }
    if (R->encThread.joinable()) R->encThread.join();
    R->ReapWriters(true);
    g_rec = nullptr;
    // the Recorder object is leaked on purpose: MF callbacks may still reference it during process exit
    MFShutdown();
}

Settings& Config() { return g_cfg; }

void SettingsChanged() {
    Recorder* R = g_rec;
    if (!R) return;
    std::lock_guard<std::mutex> lk(R->m);
    R->reconfig = true;
    R->cv.notify_all();
    if (R->recording.load()) Log("settings change applies after the recording stops");
}

void Start() { if (g_rec) g_rec->StartRec(); }
void Stop() { if (g_rec) g_rec->StopRec(); }
void Toggle() { if (g_rec) { if (g_rec->recording.load()) g_rec->StopRec(); else g_rec->StartRec(); } }
void SaveReplay() { if (g_rec) g_rec->SaveReplayNow(); }
void RecordClip(int seconds, void (*done)()) { if (g_rec) g_rec->StartClip(seconds, done); else if (done) done(); }
bool ClipRunning() { return g_rec && g_rec->clipUntil.load() != 0; }
bool IsRecording() { return g_rec && g_rec->recording.load(); }
bool Wanted() { return detail::Wanted(); }

Status GetStatus() {
    Status st;
    Recorder* R = g_rec;
    if (!R) return st;
    std::lock_guard<std::mutex> lk(R->m);
    st.recording = R->recording.load();
    st.state = R->errorState.load() ? State::Error : !g_cfg.enable ? State::Off : st.recording ? State::Recording
             : (g_cfg.replaySec > 0 && R->encoderReady) ? State::Buffering : State::Idle;
    st.recordSec = R->recWriter ? R->recWriter->Seconds() : 0.0;
    st.replaySec = R->replay.size() > 1 ? double(R->replay.back()->t - R->replay.front()->t) * 1e-7 : 0.0;
    st.file = R->recording.load() ? R->currentFile + L".mp4" : R->lastSaved;
    st.lastSaved = R->lastSaved;
    st.codec = R->fmt.codec;
    st.width = R->outW; st.height = R->outH;
    st.framesEncoded = R->framesEncoded.load(); st.framesSkipped = R->framesSkipped.load(); st.headsetFrames = R->headsetFrames.load();
    st.error = R->error;
    return st;
}

std::string StatusText() {
    Status s = GetStatus();
    char b[160];
    switch (s.state) {
    case State::Off: return "recorder off";
    case State::Error: snprintf(b, sizeof b, "recorder error: %s", s.error.c_str()); return b;
    case State::Recording: { int t = int(s.recordSec); snprintf(b, sizeof b, "REC %d:%02d", t / 60, t % 60); return b; }
    case State::Buffering: snprintf(b, sizeof b, "replay %.0f s", s.replaySec); return b;
    default: return "recorder ready";
    }
}

// Pose math for QuadToEyeRect.
namespace {
void Rot(const Pose& p, const float v[3], float o[3]) {   // q * v * q^-1
    float x = p.qx, y = p.qy, z = p.qz, w = p.qw;
    float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    o[0] = v[0] + w * tx + (y * tz - z * ty);
    o[1] = v[1] + w * ty + (z * tx - x * tz);
    o[2] = v[2] + w * tz + (x * ty - y * tx);
}
}

bool QuadToEyeRect(const Pose& quad, float width, float height, const Pose& eye, const Fov& fov, float out[4]) {
    float tl = std::tan(fov.left), tr = std::tan(fov.right), tu = std::tan(fov.up), td = std::tan(fov.down);
    Pose inv = eye; inv.qx = -eye.qx; inv.qy = -eye.qy; inv.qz = -eye.qz;
    float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
    int front = 0;
    for (int i = 0; i < 4; ++i) {
        float c[3] = {(i & 1 ? 0.5f : -0.5f) * width, (i & 2 ? 0.5f : -0.5f) * height, 0}, w[3], d[3], l[3];
        Rot(quad, c, w);
        d[0] = w[0] + quad.px - eye.px; d[1] = w[1] + quad.py - eye.py; d[2] = w[2] + quad.pz - eye.pz;
        Rot(inv, d, l);
        if (l[2] > -0.01f) continue;
        front++;
        float x = l[0] / -l[2], y = l[1] / -l[2];
        float u = (x - tl) / (tr - tl), v = (tu - y) / (tu - td);
        u0 = std::min(u0, u); u1 = std::max(u1, u); v0 = std::min(v0, v); v1 = std::max(v1, v);
    }
    if (front < 4 || u1 <= 0 || v1 <= 0 || u0 >= 1 || v0 >= 1) return false;
    out[0] = u0; out[1] = v0; out[2] = u1; out[3] = v1;
    return true;
}

} } // namespace vrkit::record
