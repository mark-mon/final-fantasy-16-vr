// vrkit recorder - interface between the core (vrkit_record.cpp) and the per-API front-ends.
// A front-end owns a few "slots": side-by-side RGBA8 textures shared between its device and the
// recorder's private D3D11 device, plus a fence shared the same way. Per frame it:
//   1. TryAcquire() a free slot (never waits; -1 = encoder behind, call NoteSkipped and return),
//   2. draws both eyes into the slot on its own queue (shader in vrkit_record_shader.h),
//   3. signals its shared fence with a new value and calls Queue(slot, recorderSideFence, value, info).
// The core waits for the fence on the GPU, converts the slot to NV12, and marks the slot free again
// once its own GPU work on it has finished.
#pragma once
#include "vrkit_record.h"
#include <atomic>
#include <cstdint>
#include <windows.h>

struct ID3D11Device;
struct ID3D11Fence;

namespace vrkit { namespace record { namespace detail {

struct Slot {
    ID3D11Texture2D* recTex = nullptr;      // the slot texture opened on the recorder device (front-end owns the ref)
    std::atomic<int> state{0};              // 0 free, 1 front-end drawing, 2 queued, 3 core converting
    std::atomic<uint64_t> doneValue{0};     // state 3: free once the core fence reaches this
    int w = 0, h = 0;                       // size the slot was created with (front-end sets it)
};

enum { kSlotFormat = 28 };                  // DXGI_FORMAT_R8G8B8A8_UNORM

// Front-end calls (any thread; one front-end active at a time).
bool Wanted();
// Creates the recorder device on the GPU with this LUID (first call) and decides the encoded size from the
// source eye size. outGen changes whenever the size changes: re-create your slots then.
bool Ensure(const LUID& luid, int eyeW, int eyeH, const char* api, int& outW, int& outH, uint32_t& outGen);
ID3D11Device* Device();                     // the recorder device (for OpenSharedResource1 / OpenSharedFence)
int TryAcquire(Slot* slots, int count);     // marks the returned slot "drawing"
void Queue(Slot* slot, ID3D11Fence* recorderSideFence, uint64_t value, const FrameInfo& fi);
void Abandon(Slot* slot);                   // drew nothing after all: back to free
enum Skip { SkipNoSlot = 0, SkipBusy = 1, SkipOther = 2 };
void NoteSkipped(const FrameInfo& fi, int reason = SkipNoSlot);   // headset frame not in the video (.csv row with encoded = 0)
void Log(const char* fmt, ...);

// Shared helpers for the front-ends.
// Typed SRV format for a source texture format, and whether the shader must sRGB-encode what it samples.
int SrvFormat(int dxgiFormat, bool& encodeSrgb);
struct ShaderConsts {                       // must match the cbuffer in vrkit_record_shader.h
    float rectL[4], rectR[4];               // source uv rectangles (u0 v0 u1 v1)
    float ovRect[4][4];                     // [overlay*2 + eye] where the overlay lands in the eye
    float ovAlpha[2]; uint32_t ovOn[2];     // opacity; bit 0 left eye, bit 1 right eye
    uint32_t dstW, dstH, encL, encR;
    uint32_t ovEnc[2], ovPremul[2];
};
void FillConsts(ShaderConsts& c, const Rect& l, int lw, int lh, bool encL, const Rect& r, int rw, int rh, bool encR,
                int dstW, int dstH);
void FillOverlay(ShaderConsts& c, int k, const OverlayRect& o, bool enc);
const char* ShaderSource();

} } } // namespace vrkit::record::detail
