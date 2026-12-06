// vrkit recorder - D3D12 front-end. On the caller's queue: transitions the eye images to
// NON_PIXEL_SHADER_RESOURCE, runs the shared compute shader into a side-by-side slot texture (committed
// resource, D3D12_HEAP_FLAG_SHARED, opened on the recorder's D3D11 device), transitions everything back and
// signals a shared ID3D12Fence that the recorder waits for (opened as an ID3D11Fence).
// Never blocks: if the command allocator for this frame is still in flight, the frame is skipped.
#include "vrkit_record_internal.h"
#include "vrkit_record_shader.h"

#include <windows.h>
#include <d3d12.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <vector>

namespace vrkit { namespace record {
namespace {

template <class T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

constexpr int kSlots = 4;
constexpr int kCtx = 4;               // command lists in flight
constexpr int kDescPerCtx = 5;        // t0..t3, u0

struct Fe12 {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    UINT descSize = 0;
    ID3D12Fence* fence = nullptr;                 // shared; signalled after each submission
    ID3D11Fence* fenceRec = nullptr;              // the same fence on the recorder device
    uint64_t value = 0;
    struct Ctx { ID3D12CommandAllocator* alloc = nullptr; ID3D12GraphicsCommandList* list = nullptr; uint64_t value = 0; } ctx[kCtx];
    int ctxIdx = 0;
    struct S { ID3D12Resource* res = nullptr; ID3D11Texture2D* rec = nullptr; } s[kSlots];
    detail::Slot slot[kSlots];
    uint32_t gen = ~0u;
    int w = 0, h = 0;
    // private copies for sources created with DENY_SHADER_RESOURCE
    struct Copy { ID3D12Resource* res = nullptr; UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; } copies[4];
    bool failed = false, warnedDeny = false;

    void FreeSlots() { for (int i = 0; i < kSlots; ++i) { Rel(s[i].res); Rel(s[i].rec); slot[i].recTex = nullptr; slot[i].state = 0; } }
    void FreeAll() {
        // wait for our own work before releasing (shutdown only)
        if (fence && value && fence->GetCompletedValue() < value) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, e);
            WaitForSingleObject(e, 1000);
            CloseHandle(e);
        }
        FreeSlots();
        for (auto& c : copies) { Rel(c.res); c = Copy{}; }
        for (auto& c : ctx) { Rel(c.list); Rel(c.alloc); c.value = 0; }
        Rel(fenceRec); Rel(fence); Rel(heap); Rel(pso); Rel(rs); Rel(queue); Rel(dev);
        gen = ~0u; value = 0;
    }

    bool Init(ID3D12CommandQueue* q) {
        queue = q; queue->AddRef();
        if (FAILED(q->GetDevice(__uuidof(ID3D12Device), (void**)&dev))) return false;
        D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
        if (qd.Type == D3D12_COMMAND_LIST_TYPE_COPY) { detail::Log("D3D12 front-end: a copy queue cannot run the shader"); return false; }

        // root signature: b0 = constants, table t0-t3, table u0, static linear sampler s0
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 4; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = ranges[1].OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER rp[3] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.ShaderRegister = 0; rp[0].Constants.Num32BitValues = sizeof(detail::ShaderConsts) / 4;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable = {1, &ranges[0]};
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[2].DescriptorTable = {1, &ranges[1]};
        for (auto& p : rp) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
            detail::Log("D3D12 root signature: %s", err ? (const char*)err->GetBufferPointer() : "?"); Rel(err); return false;
        }
        Rel(err);
        HRESULT hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&rs);
        blob->Release();
        if (FAILED(hr)) return false;

        ID3DBlob* code = nullptr;
        if (FAILED(D3DCompile(detail::kRecordShader, sizeof(detail::kRecordShader) - 1, "vrkit_record", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
            detail::Log("shader: %s", err ? (const char*)err->GetBufferPointer() : "compile failed"); Rel(err); return false;
        }
        Rel(err);
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs; pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        hr = dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&pso);
        code->Release();
        if (FAILED(hr)) { detail::Log("D3D12 PSO: 0x%08lx", (unsigned long)hr); return false; }

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCtx * kDescPerCtx, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&heap))) return false;
        descSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        for (auto& c : ctx) {
            if (FAILED(dev->CreateCommandAllocator(qd.Type, __uuidof(ID3D12CommandAllocator), (void**)&c.alloc))) return false;
            if (FAILED(dev->CreateCommandList(0, qd.Type, c.alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&c.list))) return false;
            c.list->Close();
        }

        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&fence))) { detail::Log("D3D12 shared fence failed"); return false; }
        HANDLE h = nullptr;
        if (FAILED(dev->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &h))) return false;
        ID3D11Device5* r5 = nullptr;
        hr = detail::Device() ? detail::Device()->QueryInterface(__uuidof(ID3D11Device5), (void**)&r5) : E_FAIL;
        if (SUCCEEDED(hr)) hr = r5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&fenceRec);
        CloseHandle(h);
        Rel(r5);
        if (FAILED(hr)) { detail::Log("D3D12 front-end: OpenSharedFence on the recorder device 0x%08lx", (unsigned long)hr); return false; }
        return true;
    }

    // The slot textures are created on the recorder's D3D11 device (shared NT handle) and opened here:
    // D3D11 cannot open D3D12-created UAV textures (OpenSharedResource1 -> E_INVALIDARG on NVIDIA).
    bool MakeSlots(int W, int H) {
        FreeSlots();
        ID3D11Device* rd = detail::Device();
        bool ok = rd != nullptr;
        for (int i = 0; i < kSlots && ok; ++i) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            HRESULT hr = rd->CreateTexture2D(&td, nullptr, &s[i].rec);
            if (FAILED(hr)) { detail::Log("D3D12 front-end: slot texture %dx%d: 0x%08lx", W, H, (unsigned long)hr); ok = false; break; }
            IDXGIResource1* r = nullptr; HANDLE h = nullptr;
            if (SUCCEEDED(s[i].rec->QueryInterface(__uuidof(IDXGIResource1), (void**)&r)))
                hr = r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h);
            Rel(r);
            if (!h) { detail::Log("D3D12 front-end: CreateSharedHandle(slot): 0x%08lx", (unsigned long)hr); ok = false; break; }
            hr = dev->OpenSharedHandle(h, __uuidof(ID3D12Resource), (void**)&s[i].res);
            CloseHandle(h);
            if (FAILED(hr)) { detail::Log("D3D12 front-end: OpenSharedHandle(slot): 0x%08lx", (unsigned long)hr); ok = false; break; }
            slot[i].recTex = s[i].rec; slot[i].w = W; slot[i].h = H; slot[i].state = 0;
        }
        if (!ok) { FreeSlots(); detail::Log("D3D12 front-end: could not share the slot textures with the recorder"); }
        return ok;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(int ci, int k) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(ci * kDescPerCtx + k) * descSize; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(int ci, int k) { auto h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(ci * kDescPerCtx + k) * descSize; return h; }
};

Fe12* g_fe = nullptr;

void Barrier(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    for (auto& x : v) if (x.Transition.pResource == r) return;    // same resource twice (both eyes in one image)
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    v.push_back(x);
}

} // namespace

void SubmitEyesD3D12(ID3D12CommandQueue* queue, const EyeD3D12& left, const EyeD3D12& right, const FrameInfo& fi,
                     const OverlayD3D12* ov, int nov) {
    if (!queue || !left.res || !right.res || !detail::Wanted()) return;
    if (!g_fe) g_fe = new Fe12();
    Fe12& F = *g_fe;
    if (F.failed) return;
    if (F.queue && F.queue != queue) F.FreeAll();

    D3D12_RESOURCE_DESC ld = left.res->GetDesc();
    int eyeW = left.rect.w ? left.rect.w : (int)ld.Width, eyeH = left.rect.h ? left.rect.h : (int)ld.Height;
    int W = 0, H = 0; uint32_t gen = 0;
    {
        ID3D12Device* d = nullptr;
        if (FAILED(queue->GetDevice(__uuidof(ID3D12Device), (void**)&d))) return;
        LUID l = d->GetAdapterLuid();
        d->Release();
        if (!detail::Ensure(l, eyeW, eyeH, "d3d12", W, H, gen)) return;
    }
    if (!F.dev && !F.Init(queue)) { F.FreeAll(); F.failed = true; detail::Log("D3D12 front-end disabled"); return; }
    if (gen != F.gen) {
        for (int i = 0; i < kSlots; ++i) if (F.slot[i].state.load() == 1 || F.slot[i].state.load() == 2) return;
        if (F.fence->GetCompletedValue() < F.value) return;          // our last writes to the old slots
        if (!F.MakeSlots(W, H)) { F.failed = true; return; }
        F.gen = gen; F.w = W; F.h = H;
    }
    Fe12::Ctx& C = F.ctx[F.ctxIdx];
    if (F.fence->GetCompletedValue() < C.value) { detail::NoteSkipped(fi, detail::SkipBusy); return; }
    int si = detail::TryAcquire(F.slot, kSlots);
    if (si < 0) { detail::NoteSkipped(fi); return; }
    int ci = F.ctxIdx;
    F.ctxIdx = (F.ctxIdx + 1) % kCtx;

    C.alloc->Reset();
    C.list->Reset(C.alloc, F.pso);
    ID3D12GraphicsCommandList* L = C.list;

    // sources: eyes (index 0, 1) and overlays (2, 3)
    struct Src { ID3D12Resource* res; D3D12_RESOURCE_STATES st; Rect rc; int slice; };
    Src src[4] = {{left.res, (D3D12_RESOURCE_STATES)left.state, left.rect, left.arraySlice},
                  {right.res, (D3D12_RESOURCE_STATES)right.state, right.rect, right.arraySlice}, {}, {}};
    int nsrc = 2;
    for (int k = 0; k < nov && k < 2; ++k) {
        if (!ov[k].res) continue;
        src[2 + k] = Src{ov[k].res, (D3D12_RESOURCE_STATES)ov[k].state, Rect{}, 0};
        nsrc = 3 + k;
    }

    // sources the shader may not read directly -> copy first
    bool viaCopy[4] = {};
    for (int i = 0; i < nsrc; ++i) {
        if (!src[i].res) continue;
        D3D12_RESOURCE_DESC d = src[i].res->GetDesc();
        if (d.SampleDesc.Count > 1) {     // MSAA swapchains are not supported
            if (!F.warnedDeny) { F.warnedDeny = true; detail::Log("D3D12 front-end: multisampled source not supported"); }
            C.list->Close(); detail::Abandon(&F.slot[si]); detail::NoteSkipped(fi); return;
        }
        viaCopy[i] = (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0;
        if (viaCopy[i] && !F.warnedDeny) { F.warnedDeny = true; detail::Log("D3D12 front-end: source denies shader access; copying it first"); }
    }
    std::vector<D3D12_RESOURCE_BARRIER> pre, post;
    for (int i = 0; i < nsrc; ++i) {
        if (!src[i].res) continue;
        D3D12_RESOURCE_STATES want = viaCopy[i] ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Barrier(pre, src[i].res, src[i].st, want);
        Barrier(post, src[i].res, want, src[i].st);
    }
    // the copy targets
    D3D12_RESOURCE_DESC sdesc[4] = {};
    for (int i = 0; i < nsrc; ++i) {
        if (!src[i].res || !viaCopy[i]) continue;
        D3D12_RESOURCE_DESC d = src[i].res->GetDesc();
        UINT w = src[i].rc.w ? src[i].rc.w : (UINT)d.Width, h = src[i].rc.h ? src[i].rc.h : d.Height;
        auto& c = F.copies[i];
        if (!c.res || c.w != w || c.h != h || c.fmt != d.Format) {
            if (F.fence->GetCompletedValue() < F.value) { C.list->Close(); detail::Abandon(&F.slot[si]); detail::NoteSkipped(fi); return; }
            Rel(c.res);
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC cd{}; cd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; cd.Width = w; cd.Height = h;
            cd.DepthOrArraySize = 1; cd.MipLevels = 1; cd.Format = d.Format; cd.SampleDesc.Count = 1;
            if (FAILED(F.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      __uuidof(ID3D12Resource), (void**)&c.res))) { C.list->Close(); detail::Abandon(&F.slot[si]); F.failed = true; return; }
            c.w = w; c.h = h; c.fmt = d.Format;
        } else {
            Barrier(pre, c.res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        sdesc[i] = d;
    }
    Barrier(pre, F.s[si].res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!pre.empty()) L->ResourceBarrier((UINT)pre.size(), pre.data());
    std::vector<D3D12_RESOURCE_BARRIER> mid;
    for (int i = 0; i < nsrc; ++i) {
        if (!src[i].res || !viaCopy[i]) continue;
        auto& c = F.copies[i];
        {
            D3D12_TEXTURE_COPY_LOCATION dst{c.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; dst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION sl{src[i].res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            sl.SubresourceIndex = src[i].slice * sdesc[i].MipLevels;
            D3D12_BOX box{(UINT)src[i].rc.x, (UINT)src[i].rc.y, 0, (UINT)src[i].rc.x + c.w, (UINT)src[i].rc.y + c.h, 1};
            L->CopyTextureRegion(&dst, 0, 0, 0, &sl, &box);
        }
        D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = c.res;
        x.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; x.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        mid.push_back(x);
    }
    if (!mid.empty()) L->ResourceBarrier((UINT)mid.size(), mid.data());

    // descriptors
    bool enc[4] = {};
    Rect used[4]; int tw[4] = {}, th[4] = {};
    for (int i = 0; i < 4; ++i) {
        int from = (i < nsrc && src[i].res) ? i : 0;      // unused overlay slots: bind the left eye
        ID3D12Resource* r = viaCopy[from] ? F.copies[from].res : src[from].res;
        D3D12_RESOURCE_DESC d = r->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = (DXGI_FORMAT)detail::SrvFormat(d.Format, enc[i]);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2DArray.MipLevels = 1;
        sd.Texture2DArray.FirstArraySlice = viaCopy[from] ? 0 : src[from].slice;
        sd.Texture2DArray.ArraySize = 1;
        F.dev->CreateShaderResourceView(r, &sd, F.Cpu(ci, i));
        used[i] = viaCopy[from] ? Rect{0, 0, (int)F.copies[from].w, (int)F.copies[from].h} : src[from].rc;
        tw[i] = (int)d.Width; th[i] = (int)d.Height;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    F.dev->CreateUnorderedAccessView(F.s[si].res, nullptr, &ud, F.Cpu(ci, 4));

    detail::ShaderConsts c;
    detail::FillConsts(c, used[0], tw[0], th[0], enc[0], used[1], tw[1], th[1], enc[1], F.w, F.h);
    for (int k = 0; k < nov && k < 2; ++k) if (ov[k].res) detail::FillOverlay(c, k, ov[k].where, enc[2 + k]);

    L->SetDescriptorHeaps(1, &F.heap);
    L->SetComputeRootSignature(F.rs);
    L->SetComputeRoot32BitConstants(0, sizeof(c) / 4, &c, 0);
    L->SetComputeRootDescriptorTable(1, F.Gpu(ci, 0));
    L->SetComputeRootDescriptorTable(2, F.Gpu(ci, 4));
    L->Dispatch((F.w + 7) / 8, (F.h + 7) / 8, 1);

    Barrier(post, F.s[si].res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    L->ResourceBarrier((UINT)post.size(), post.data());
    if (FAILED(L->Close())) { detail::Abandon(&F.slot[si]); detail::NoteSkipped(fi); return; }
    ID3D12CommandList* lists[] = {L};
    queue->ExecuteCommandLists(1, lists);
    uint64_t v = ++F.value;
    queue->Signal(F.fence, v);
    C.value = v;
    detail::Queue(&F.slot[si], F.fenceRec, v, fi);
}

void ShutdownD3D12() {
    if (g_fe) { g_fe->FreeAll(); delete g_fe; g_fe = nullptr; }
}

} } // namespace vrkit::record
