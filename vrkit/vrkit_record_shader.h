// vrkit recorder - compute shader shared by all front-ends (D3D11 cs_5_0, D3D12 uses the same DXBC).
// Scales the left eye into the left half and the right eye into the right half of the slot texture,
// 4 bilinear taps per pixel, optional sRGB encode (typed sRGB / float sources sample as linear),
// optional overlays (HUD / menu) composited like the OpenXR compositor would (premultiplied alpha).
#pragma once

namespace vrkit { namespace record { namespace detail {

static const char kRecordShader[] = R"HLSL(
Texture2DArray<float4> tL  : register(t0);
Texture2DArray<float4> tR  : register(t1);
Texture2DArray<float4> tO0 : register(t2);
Texture2DArray<float4> tO1 : register(t3);
RWTexture2D<unorm float4> dst : register(u0);
SamplerState smp : register(s0);
cbuffer C : register(b0) {
    float4 rectL; float4 rectR;
    float4 ovR[4];
    float2 ovA; uint2 ovOn;
    uint dstW; uint dstH; uint encL; uint encR;
    uint2 ovEnc; uint2 ovPm;
};
float3 Enc(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92, hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return float3(c.x <= 0.0031308 ? lo.x : hi.x, c.y <= 0.0031308 ? lo.y : hi.y, c.z <= 0.0031308 ? lo.z : hi.z);
}
float4 Tap4(Texture2DArray<float4> t, float2 uv, float2 fp) {
    float2 o = fp * 0.25;
    return 0.25 * (t.SampleLevel(smp, float3(uv + float2(-o.x, -o.y), 0), 0) + t.SampleLevel(smp, float3(uv + float2(o.x, -o.y), 0), 0) +
                   t.SampleLevel(smp, float3(uv + float2(-o.x, o.y), 0), 0) + t.SampleLevel(smp, float3(uv + float2(o.x, o.y), 0), 0));
}
float3 Over(float3 c, float4 o, uint enc, uint pm, float a) {
    if (enc) o.rgb = Enc(o.rgb);
    if (!pm) o.rgb *= o.a;
    o *= a;
    return o.rgb + (1.0 - o.a) * c;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= dstW || id.y >= dstH) return;
    uint halfW = dstW / 2;
    uint eye = id.x >= halfW ? 1 : 0;
    float2 e = float2((float(id.x - eye * halfW) + 0.5) / float(halfW), (float(id.y) + 0.5) / float(dstH));
    float3 c;
    if (eye == 0) {
        float2 uv = lerp(rectL.xy, rectL.zw, e);
        c = Tap4(tL, uv, (rectL.zw - rectL.xy) / float2(halfW, dstH)).rgb;
        if (encL) c = Enc(c);
    } else {
        float2 uv = lerp(rectR.xy, rectR.zw, e);
        c = Tap4(tR, uv, (rectR.zw - rectR.xy) / float2(halfW, dstH)).rgb;
        if (encR) c = Enc(c);
    }
    uint bit = 1u << eye;
    if (ovOn.x & bit) {
        float4 r = ovR[eye];
        float2 q = (e - r.xy) / (r.zw - r.xy);
        if (all(q >= 0) && all(q <= 1)) c = Over(c, tO0.SampleLevel(smp, float3(q, 0), 0), ovEnc.x, ovPm.x, ovA.x);
    }
    if (ovOn.y & bit) {
        float4 r = ovR[2 + eye];
        float2 q = (e - r.xy) / (r.zw - r.xy);
        if (all(q >= 0) && all(q <= 1)) c = Over(c, tO1.SampleLevel(smp, float3(q, 0), 0), ovEnc.y, ovPm.y, ovA.y);
    }
    dst[id.xy] = float4(c, 1);
}
)HLSL";

} } }
