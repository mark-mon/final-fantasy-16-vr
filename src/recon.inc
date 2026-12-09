// Fast AER (VRMode "Fast AER"): the rebuilt eye of an alternate-eye tick, by AER-infill.
//
// Ported from GOTGVR's Stereo Recon v2 (recon.cpp, "AER-infill", 0.7.x) by BerZerker96
// (https://github.com/BerZerker96), GPL-3.0, itself built on the FF16VR framework. Adapted to FF16VR's cameras (axes +
// symmetric tangents instead of clip matrices) and its captures (depth = near / view distance, render size). The HUD is
// a separate layer in FF16VR, so the UI split of the original is not needed. Passes (one list per tick):
//   kclear   the key map (render size) to "nothing"
//   forward  every drawn pixel moved into the other eye with its depth (InterlockedMin of distance, adaptive 2 x 2
//            footprint); edge pixels follow their colour, holes inside a surface (hair, foliage) take the surface's depth,
//            very close points are pushed out (close-object limit)
//   lfmatch  per 16 x 16 cell: the low-frequency difference between this eye's own last real frame and the drawn eye
//   lfblur   its 3 x 3 tent
//   resolve  every pixel of the other eye (output size): the drawn picture, sharp (Catmull-Rom, clamped), at the place
//            its key says; gaps (what the drawn eye cannot see) from this eye's own last real frame, found with its own
//            depth (fixed-point search) and accepted only behind the occluder; what is left from the background side
//   seamfix  seamless infill edges (Seamless_Infill_Edges.pdf, its own pass): thin-object strips and the seen pixels
//            beside a hole, from this eye's own last real frame or the same surface a band away
//   tres     smoothing toward this eye's last real frame (neighbourhood clip, weight falling with motion)
// Distances are view depth along the camera axis (game units). Tangents: left, right, up, down.
static const char kReconHlsl[] = R"(
cbuffer R : register(b0) {
    float4 dRight, dUp, dBack, dPos;   // this eye (rebuilt)
    float4 sRight, sUp, sBack, sPos;   // the drawn eye
    float4 hRight, hUp, hBack, hPos;   // this eye's last real frame
    float4 dTan, sTan, hTan;
    float4 KeySz;   // render size w, h, 1 / w, 1 / h (key map, depths)
    float4 OutSz;   // output size w, h, 1 / w, 1 / h
    float4 Nz;      // x drawn eye's near, y history's near, z close-object limit (game units), w gap search reach (key px)
    float4 Opt;     // x history usable, y low-frequency match on, z debug tint, w game units per metre
    float4 Trw;     // x smoothing weight, y clip gamma, z motion (px) at which it is gone, w on
    float4 Misc;    // x footprint, y statistics this frame, z lf map w, w lf map h
    float4 Seam;    // x seamless infill edges on, y step-away band (key cells)
    float4 Jit;     // where a depth texel was sampled, from its centre (render px): xy the drawn depth, zw the history's
                    // (the upscaler's jitter, signed by the debug "DLSS Fast AER jitter fix"; 0 = texel centres)
    float4 Mov;     // the drawn pass's object motion (ObjIn): xy its units -> uv, z present
};
Texture2D<float4> Scene : register(t0);      // the drawn eye (output size)
Texture2D<float4> History : register(t1);    // this eye's last real frame (output size)
Texture2D<float> SrcDepth : register(t2);    // the drawn eye's depth (render size)
Texture2D<float> HistDepth : register(t3);   // this eye's last real depth (render size)
Texture2D<uint> KeyIn : register(t4);
Texture2D<float4> LfRawIn : register(t5);
Texture2D<float4> LfIn : register(t6);
Texture2D<float4> RecIn : register(t7);
Texture2D<float> ZIn : register(t8);
Texture2D<float2> ObjIn : register(t9);      // the drawn pass's object motion (render size; moving characters)
RWTexture2D<uint> Key : register(u0);
RWTexture2D<float4> LfRaw : register(u1);
RWTexture2D<float4> LfBlur : register(u2);
RWTexture2D<float4> Rec : register(u3);
RWTexture2D<float> ZOut : register(u4);
RWTexture2D<float4> Out : register(u5);
RWByteAddressBuffer Counters : register(u6);
SamplerState Bilinear : register(s0);
static const uint NONE = 0xFFFFFFFF;

float3 EyeRay(float2 uv, float4 t) { return float3(lerp(t.x, t.y, uv.x), lerp(t.z, t.w, uv.y), -1); }
float3 ToWorld(float3 p, float4 r, float4 u, float4 b, float4 o) { return o.xyz + r.xyz * p.x + u.xyz * p.y + b.xyz * p.z; }
float3 ToEye(float3 w, float4 r, float4 u, float4 b, float4 o) { float3 v = w - o.xyz; return float3(dot(v, r.xyz), dot(v, u.xyz), dot(v, b.xyz)); }
float2 ToUv(float3 e, float4 t) { float2 q = e.xy / -e.z; return float2((q.x - t.x) / (t.y - t.x), (q.y - t.z) / (t.w - t.z)); }
bool Inside(float2 u) { return u.x >= 0.0 && u.y >= 0.0 && u.x <= 1.0 && u.y <= 1.0; }
float ZOf(float d, float nearZ) { return d > 1e-9 ? min(nearZ / d, 1e30) : 1e30; }
// world point of this eye's pixel uv at view depth z
float3 DestPoint(float2 uv, float z) { return ToWorld(EyeRay(uv, dTan) * z, dRight, dUp, dBack, dPos); }
// the drawn picture's place of a world point; false behind the drawn eye
bool DrawnUvW(float3 w, out float2 su) {
    float3 e = ToEye(w, sRight, sUp, sBack, sPos); su = float2(-1, -1);
    if (e.z >= -1e-6) return false;
    su = ToUv(e, sTan); return true;
}
bool DrawnUv(float2 uvK, float z, out float2 su) { return DrawnUvW(DestPoint(uvK, z), su) && Inside(su); }
uint NearAt(int2 q) { return (q.x < 0 || q.y < 0 || q.x >= (int)KeySz.x || q.y >= (int)KeySz.y) ? NONE : KeyIn.Load(int3(q, 0)); }

// ---------------------------------------------------------------- kclear
[numthreads(16, 16, 1)] void kclear(uint3 t : SV_DispatchThreadID) {
    if (t.x < (uint)KeySz.x && t.y < (uint)KeySz.y) Key[t.xy] = NONE;
    if (t.x == 0 && t.y == 0 && Misc.y > 0.5) { Counters.Store4(0, uint4(0, 0, 0, 0)); Counters.Store4(16, uint4(0, 0, 0, 0)); }
}

// ---------------------------------------------------------------- forward
float3 PicAt(int2 p) {
    uint pw, ph; Scene.GetDimensions(pw, ph);
    int2 q = int2((float2(p) + 0.5) * float2(pw, ph) * KeySz.zw);
    return Scene.Load(int3(clamp(q, int2(0, 0), int2(pw, ph) - 1), 0)).rgb;
}
// a drawn pixel's 1 / view depth (0 = sky)
float WAt(int2 p) { return max(SrcDepth.Load(int3(p, 0)), 0.0) / max(Nz.x, 1e-9); }
groupshared float gsWv[240];
float WL(uint2 lt, int dx, int dy) { return gsWv[((int)lt.y + 2 + dy) * 20 + (int)lt.x + 2 + dx]; }
void SplatKey(float3 w) {
    float3 e = ToEye(w, dRight, dUp, dBack, dPos);
    if (e.z >= -1e-6) return;   // behind this eye
    float2 px = ToUv(e, dTan) * KeySz.xy;
    if (any(px < -1.0) || any(px > KeySz.xy + 1.0)) return;
    uint key = asuint(min(-e.z, 1e30)), was;
    // the cell that holds the point, plus the one beside it when the point lies within Misc.x of that edge (the forward
    // map spreads the grid where a surface turns toward this eye: no empty rows / columns)
    int2 c0 = int2(floor(px));
    float2 fr = px - floor(px);
    float F = Misc.x;
    int dx = fr.x < F ? -1 : fr.x > 1.0 - F ? 1 : 0;
    int dy = fr.y < F ? -1 : fr.y > 1.0 - F ? 1 : 0;
    [unroll] for (int j = 0; j < 4; j++) {
        int ox = (j & 1) ? dx : 0, oy = (j >> 1) ? dy : 0;
        if (j > 0 && (((j & 1) != 0 && dx == 0) || ((j >> 1) != 0 && dy == 0))) continue;
        int2 q = c0 + int2(ox, oy);
        if (q.x >= 0 && q.y >= 0 && q.x < (int)KeySz.x && q.y < (int)KeySz.y) InterlockedMin(Key[q], key, was);
    }
}
void forwardPoint(uint3 t, uint2 lt) {
    if (t.x >= (uint)KeySz.x || t.y >= (uint)KeySz.y) return;
    float2 uv = (t.xy + 0.5 + Jit.xy) * KeySz.zw;
    float wc = WL(lt, 0, 0);
    float z = wc > 1e-30 ? 1.0 / wc : 1e30;
    {
        float4 ww = wc;
        [unroll] for (int i = 0; i < 4; i++) {
            int2 n = int2(t.xy) + int2(i < 2 ? i - 2 : i - 1, 0);
            if (n.x >= 0 && n.x < (int)KeySz.x) ww[i] = WL(lt, i < 2 ? i - 2 : i - 1, 0);
        }
        float wmax = max(wc, max(max(ww.x, ww.y), max(ww.z, ww.w))), wmin = min(wc, min(min(ww.x, ww.y), min(ww.z, ww.w)));
        // holes inside a surface (hair, beards, foliage: dithered depth, smoothed colour): a far pixel with the same
        // nearer surface on both sides belongs to that surface
        bool hole = false;
        // dotted depth (hair, ropes, fur, foliage cards; REBUILT_STEREO_AGENT_GUIDE "closed depth copy", user video
        // res365 / res366: streaks on Clive's cheek, broken hair and rope beside his head in rebuilt frames): within
        // 2 texels, a texel clearly farther than the nearest, with 8+ texels of that nearest surface on OPPOSITE sides
        // (a hole between dots - not a pixel just outside a solid edge), takes the nearest depth
        if (Seam.w > 0.5) {
            float wn = wc;
            [unroll] for (int a = -2; a <= 2; a++) [unroll] for (int b = -2; b <= 2; b++) wn = max(wn, WL(lt, b, a));
            if (wc * 1.07 < wn) {
                int cnt = 0; uint quad = 0;
                [unroll] for (int a = -2; a <= 2; a++) [unroll] for (int b = -2; b <= 2; b++) {
                    if (WL(lt, b, a) * 1.07 < wn) continue;
                    cnt++;
                    if (a == 0 && b == -2) quad |= 1u; if (a == 0 && b == 2) quad |= 2u;     // both ends of the row
                    if (b == 0 && a == -2) quad |= 4u; if (b == 0 && a == 2) quad |= 8u;     // both ends of the column
                    if (b < 0 && a < 0) quad |= 16u; if (b > 0 && a > 0) quad |= 32u;
                    if (b > 0 && a < 0) quad |= 64u; if (b < 0 && a > 0) quad |= 128u;
                }
                bool opposite = (quad & 3u) == 3u || (quad & 12u) == 12u || (quad & 48u) == 48u || (quad & 192u) == 192u;
                if (cnt >= 8 && opposite) { z = 1.0 / wn; hole = true; }
            }
        }
        if (!hole) {
            float nl = max(ww.x, ww.y), nr = max(ww.z, ww.w);
            float wu = t.y > 0 ? WL(lt, 0, -1) : wc, wd = t.y + 1 < (uint)KeySz.y ? WL(lt, 0, 1) : wc;
            bool hx = min(nl, nr) > wc * 1.08 && abs(nl - nr) <= 0.05 * max(nl, nr);
            bool hy = min(wu, wd) > wc * 1.08 && abs(wu - wd) <= 0.05 * max(wu, wd);
            if (hx || hy) {
                float wn = hx ? (nl >= nr ? (ww.x >= ww.y ? ww.x : ww.y) : (ww.w >= ww.z ? ww.w : ww.z)) : (wu >= wd ? wu : wd);
                z = wn > 1e-30 ? 1.0 / wn : z; hole = true;
            }
        }
        // edge pixels follow their colour: at a depth step within 2 columns, a far-side pixel whose colour is closer to
        // the near side's moves with the near surface (no thin copy of the object's outline left beside the gap)
        if (!hole && wmax > wmin * 1.08 && wmax > wc * 1.08 && wmax > 1e-20) {
            float3 cc = PicAt(int2(t.xy)), nm = 0, fm = 0; float nn = 0, nf = 0;
            if (wc <= wmin * 1.03) { fm += cc; nf += 1; }
            [unroll] for (int j = 0; j < 4; j++) {
                int2 n = int2(t.xy) + int2(j < 2 ? j - 2 : j - 1, 0);
                if (n.x < 0 || n.x >= (int)KeySz.x) continue;
                float3 cn = PicAt(n);
                if (ww[j] >= wmax / 1.03) { nm += cn; nn += 1; }
                if (ww[j] <= wmin * 1.03) { fm += cn; nf += 1; }
            }
            if (nn > 0 && nf > 0) {
                nm /= nn; fm /= nf;
                float3 an = abs(cc - nm), af = abs(cc - fm);
                if (an.x + an.y + an.z < af.x + af.y + af.z) z = 1.0 / wmax;
            }
        }
    }
    float3 pe = EyeRay(uv, sTan) * z;
    // close-object limit: a point closer than Nz.z is moved out along its own ray, 1 / d growing as
    // (1 + ln(L / d)) / L below the limit (same value and slope at L): very close walls and characters no longer open
    // gaps far wider than the fill can handle
    if (Nz.z > 0.0 && z < 1e29) {
        float d = length(pe);
        if (d < Nz.z && d > 1e-6) pe *= (Nz.z / (1.0 + log(Nz.z / d))) / d;
    }
    SplatKey(ToWorld(pe, sRight, sUp, sBack, sPos));
}
[numthreads(16, 8, 1)] void forward(uint3 t : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 lt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    for (uint i = gi; i < 240u; i += 128u) {   // the group's 1 / depth and its 2-texel border
        int2 q = int2(gid.xy) * int2(16, 8) + int2(i % 20u, i / 20u) - int2(2, 2);
        gsWv[i] = WAt(clamp(q, int2(0, 0), int2(KeySz.xy) - 1));
    }
    GroupMemoryBarrierWithGroupSync();
    forwardPoint(t, lt.xy);
}

// ---------------------------------------------------------------- sharp resampling
// Catmull-Rom from 5 bilinear taps, clamped to the 2 x 2 texels around (no ringing)
float4 SharpOf(Texture2D<float4> tex, float2 uv) {
    uint sw, sh; tex.GetDimensions(sw, sh); float2 ts = float2(sw, sh);
    float2 sp = uv * ts, tp = floor(sp - 0.5) + 0.5, f = sp - tp;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f), w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2, o12 = w2 / max(w12, 1e-6);
    float2 t0 = (tp - 1.0) / ts, t3 = (tp + 2.0) / ts, t12 = (tp + o12) / ts;
    float wc = w12.x * w12.y, wl = w0.x * w12.y, wr = w3.x * w12.y, wt = w12.x * w0.y, wb = w12.x * w3.y;
    float4 r = (tex.SampleLevel(Bilinear, t12, 0) * wc + tex.SampleLevel(Bilinear, float2(t0.x, t12.y), 0) * wl +
                tex.SampleLevel(Bilinear, float2(t3.x, t12.y), 0) * wr + tex.SampleLevel(Bilinear, float2(t12.x, t0.y), 0) * wt +
                tex.SampleLevel(Bilinear, float2(t12.x, t3.y), 0) * wb) / (wc + wl + wr + wt + wb);
    int2 q = clamp(int2(tp - 0.5), int2(0, 0), int2(sw, sh) - 2);
    float4 a = tex.Load(int3(q, 0)), b = tex.Load(int3(q + int2(1, 0), 0)), c = tex.Load(int3(q + int2(0, 1), 0)), d = tex.Load(int3(q + int2(1, 1), 0));
    return clamp(r, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}
)"  // MSVC caps one string literal at 16 KB: the shader continues in the next literal.
R"(
// ---------------------------------------------------------------- this eye's own last real frame
// The history pixel that lands on this eye's pixel uv: start where the point at depth z was, then move the guess by the
// miss (4 steps), each time placing the history pixel with its OWN depth. hw = its view depth in this eye.
bool HistFind(float2 uv, float z, out float2 hu, out float hw) {
    hu = float2(-1, -1); hw = 0;
    float3 eh = ToEye(DestPoint(uv, z), hRight, hUp, hBack, hPos);
    if (eh.z >= -1e-6) return false;
    hu = ToUv(eh, hTan);
    float2 scale = float2((dTan.y - dTan.x) / (hTan.y - hTan.x), (dTan.w - dTan.z) / (hTan.w - hTan.z));
    // landing tolerance: 0.75 output px, but at least 0.75 of a depth texel (the history depth is render size: a point
    // placed with its texel's depth lands up to half a texel off on a slanted surface)
    float tol = 0.75 * max(1.0, OutSz.x * KeySz.z);
    bool ok = false;
    [unroll] for (int it = 0; it < 4; it++) {
        if (!ok && Inside(hu)) {
            float hz = ZOf(HistDepth.Load(int3(clamp(int2(floor(hu * KeySz.xy - Jit.zw)), int2(0, 0), int2(KeySz.xy) - 1), 0)), Nz.y);
            float3 ed = ToEye(ToWorld(EyeRay(hu, hTan) * hz, hRight, hUp, hBack, hPos), dRight, dUp, dBack, dPos);
            if (ed.z < -1e-6) {
                float2 miss = uv - ToUv(ed, dTan);
                if (length(miss * OutSz.xy) < tol) { ok = true; hw = -ed.z; }
                else hu += miss * scale;
            }
        }
    }
    return ok;
}

// ---------------------------------------------------------------- lfmatch / lfblur
// Per 16 x 16 cell: the difference between this eye's own last real frame (same surface, placed with its depth) and the
// drawn eye's pixel, clamped (a moved object or a light change is not taken), averaged. The resolve adds it to the pixels
// taken from the drawn eye: the drawn eye's screen-anchored look (vignette, exposure, screen-space shading) does not
// strobe as the eyes swap drawn / rebuilt.
[numthreads(8, 8, 1)] void lfmatch(uint3 t : SV_DispatchThreadID) {
    if (t.x >= (uint)Misc.z || t.y >= (uint)Misc.w) return;
    float3 acc = 0; float n = 0;
    // 16 samples per cell (run 374: 4 were too few - one wrong sample coloured 48 px). Not taken: a surface beside a
    // depth edge (the two eyes' edges differ - the old clamp let a character's edge tint the wall behind it: the
    // user's see-through ghost), a thing that moves by itself (its last real frame is elsewhere), a difference
    // larger than a share of the pixel's own brightness (a highlight or a light change, not the eye's look).
    [loop] for (int s = 0; s < 16; s++) {
        float2 uv = (float2(t.xy * 16u) + float2((s & 3) * 4 + 2, (s >> 2) * 4 + 2)) * OutSz.zw;
        if (any(uv >= 1.0)) continue;
        int2 kp = min(int2(uv * KeySz.xy), int2(KeySz.xy) - 1);
        uint key = NearAt(kp);
        if (key == NONE) continue;
        float dist = asfloat(key);
        if (dist >= 1e29) continue;
        bool edge = false;
        [unroll] for (int e = 0; e < 4; e++) {
            uint kn = NearAt(clamp(kp + (e == 0 ? int2(2, 0) : e == 1 ? int2(-2, 0) : e == 2 ? int2(0, 2) : int2(0, -2)),
                                   int2(0, 0), int2(KeySz.xy) - 1));
            if (kn == NONE || abs(asfloat(kn) - dist) > 0.03 * dist) edge = true;
        }
        if (edge) continue;
        float2 su; if (!DrawnUv(uv, dist, su)) continue;
        if (Mov.z > 0.5) {
            float2 m = ObjIn.Load(int3(min(int2(su * KeySz.xy), int2(KeySz.xy) - 1), 0)) * Mov.xy * OutSz.xy;
            if (dot(m, m) > 0.25) continue;
        }
        float2 hu; float hw;
        if (!HistFind(uv, dist, hu, hw) || abs(hw - dist) > 0.02 * dist) continue;   // the same surface in both
        float3 hc = History.SampleLevel(Bilinear, hu, 0).rgb, sc = Scene.SampleLevel(Bilinear, su, 0).rgb;
        float3 d = hc - sc;
        float lim = 0.02 + 0.35 * max(max(hc.r, max(hc.g, hc.b)), max(sc.r, max(sc.g, sc.b)));
        if (any(abs(d) > lim)) continue;
        acc += d; n += 1.0;
    }
    LfRaw[t.xy] = float4(n > 0.0 ? acc / n : 0.0, saturate(n / 6.0));
}
[numthreads(8, 8, 1)] void lfblur(uint3 t : SV_DispatchThreadID) {
    uint lw = (uint)Misc.z, lh = (uint)Misc.w;
    if (t.x >= lw || t.y >= lh) return;
    float4 acc = 0;
    [unroll] for (int j = -1; j <= 1; j++) [unroll] for (int i = -1; i <= 1; i++) {
        float w = (i == 0 ? 2.0 : 1.0) * (j == 0 ? 2.0 : 1.0);
        int2 q = clamp(int2(t.xy) + int2(i, j), int2(0, 0), int2(lw, lh) - 1);
        float4 v = LfRawIn.Load(int3(q, 0));
        acc += float4(v.rgb * v.a, v.a) * w;
    }
    LfBlur[t.xy] = acc;
}
float3 LfAt(float2 uv) {
    float4 acc = LfIn.SampleLevel(Bilinear, uv * (OutSz.xy / 16.0) / Misc.zw, 0);
    return acc.a > 1e-3 ? acc.rgb / acc.a * saturate(acc.a / 4.0) : 0.0;
}

// ---------------------------------------------------------------- resolve
groupshared uint gsCount[8];
[numthreads(16, 8, 1)] void resolve(uint3 t : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 8) gsCount[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (t.x < (uint)OutSz.x && t.y < (uint)OutSz.y) {
        int kind = 0;   // 0 seen by the drawn eye, 1 gap filled from the picture, 2 gap from this eye's own last frame, 3 nothing
        float2 uv = (t.xy + 0.5) * OutSz.zw;
        int2 kp = min(int2(uv * KeySz.xy), int2(KeySz.xy) - 1);
        uint key = NearAt(kp);
        bool gap = false;
        int bgDir = 0, bgDist = 0;
        float gapFg = 0.0;   // the occluder's depth at a two-sided gap (this eye's history must lie behind it)
        if (key == NONE) {
            uint kl = NONE, kr = NONE; int reach = (int)Nz.w, stride = max(1, reach / 24), i = 1, firstL = 0, firstR = 0;
            [loop] for (; i <= reach && (kl == NONE || kr == NONE); i += (i < 4 ? 1 : stride)) {
                if (kl == NONE) { kl = NearAt(kp - int2(i, 0)); firstL = i; }
                if (kr == NONE) { kr = NearAt(kp + int2(i, 0)); firstR = i; }
            }
            if (kl != NONE && kr != NONE) {
                float dl = asfloat(kl), dr = asfloat(kr);
                // close on both sides at nearly the same depth: a crack in one surface, not something hidden
                bool crack = firstL + firstR <= 6 && abs(dl - dr) <= 0.03 * min(dl, dr);
                key = crack ? min(kl, kr) : max(kl, kr);   // hidden: the deeper side is the background
                gap = !crack;
                if (gap) { bgDir = kl >= kr ? -1 : 1; bgDist = kl >= kr ? firstL : firstR; gapFg = min(dl, dr); }
            }
            else if (kl != NONE || kr != NONE) { key = kl != NONE ? kl : kr; gap = true; bgDir = kl != NONE ? -1 : 1; bgDist = kl != NONE ? firstL : firstR; }
            else { key = asuint(1e30); gap = true; kind = 3; }
        }
        float dist = asfloat(key);
        float zOut = dist;
        float2 su; bool front = DrawnUvW(DestPoint(uv, dist), su);
        bool seen = front && Inside(su);
        float4 col = gap ? Scene.SampleLevel(Bilinear, saturate(su), 0) : SharpOf(Scene, saturate(su));
        if (gap && bgDir != 0 && kind != 3) {   // the background beside the gap, softened (the fallback when no real pixels)
            float step = max(1.5, (float)bgDist * 0.35); float4 acc = 0; float wsum = 0;
            [unroll] for (int j = 0; j < 6; j++) {
                float2 uvT = (float2(kp) + 0.5 + float2(bgDir * ((float)(bgDist + 1) + j * step), 0)) * KeySz.zw;
                uint kT = NearAt(int2(uvT * KeySz.xy));
                if (kT == NONE || (j > 0 && asfloat(kT) < dist * 0.85)) continue;
                float2 s2; if (!DrawnUv(uvT, asfloat(kT), s2)) continue;
                float w = exp(-0.45 * j); acc += w * Scene.SampleLevel(Bilinear, s2, 0); wsum += w;
            }
            if (wsum > 0) col = acc / wsum;
            kind = 1;
        }
        if (gap || !seen) {
            if (kind == 0) kind = 1;
            // this eye's own last real frame shows what is hidden from the drawn eye now - real pixels at full detail.
            // Used where it lands on this pixel and, in a gap, lies behind the occluder (a moved object is not copied);
            // past the drawn view (the outer strip) at any depth.
            float2 hu; float hw;
            if (Opt.x > 0.5 && HistFind(uv, dist, hu, hw) &&
                (!gap || !seen || (gapFg > 0.0 ? hw >= gapFg * 1.02 : hw >= dist * 0.85))) {
                col = float4(SharpOf(History, hu).rgb, 1.0); kind = 2; zOut = hw;
            }
        }
        if (Misc.y > 0.5 && Opt.x > 0.5 && kind == 0 && seen && !gap && dist < 30.0) {
            // statistics: does this eye's own last real frame agree with the drawn eye here (same surface, same colour)?
            // Low when the drawn eye's depth is not its own (captures filed under the wrong eye) - the eye-label check
            float2 hu; float hw; uint o;
            InterlockedAdd(gsCount[4], 1u, o);
            if (HistFind(uv, dist, hu, hw) && abs(hw - dist) <= 0.03 * dist) {
                InterlockedAdd(gsCount[5], 1u, o);
                float3 hc = SharpOf(History, hu).rgb;
                float lh = dot(hc, float3(0.3, 0.5, 0.2)), ld = dot(col.rgb, float3(0.3, 0.5, 0.2));
                if (abs(lh - ld) <= 0.02 + 0.08 * max(lh, ld)) InterlockedAdd(gsCount[6], 1u, o);
            }
        }
        if (Mov.w > 0.5 && Opt.x > 0.5 && kind == 0 && seen && !gap) {
            // Held picture first (REBUILT_STEREO_AGENT_GUIDE): this eye's own last real frame IS this eye's look (its own
            // upscaler detail, its own screen-space shading), so where it shows the same surface that does not move by
            // itself it is taken whole; the drawn eye only for what it sees nearer, what the held frame lacks, and what
            // moves. The eye no longer flips between its real frame and a copy of the other eye's (runs 371 - 379).
            // depth tolerance: 3 % plus the surface's own slope across a depth texel (near slanted surfaces - the bread
            // basket, the bowls at 0.5 m - differ between the eyes' depth samples by more than a flat 4 %)
            float gk = 0.0;
            [unroll] for (int e = 0; e < 4; e++) {
                uint kn = NearAt(clamp(kp + (e == 0 ? int2(1, 0) : e == 1 ? int2(-1, 0) : e == 2 ? int2(0, 1) : int2(0, -1)), int2(0, 0), int2(KeySz.xy) - 1));
                if (kn != NONE) gk = max(gk, min(abs(asfloat(kn) - dist), 0.1 * dist));
            }
            float tolZ = 0.03 * dist + 1.5 * gk;
            float2 mUv = 0; bool still = true;
            if (Mov.z > 0.5) {
                mUv = ObjIn.Load(int3(min(int2(su * KeySz.xy), int2(KeySz.xy) - 1), 0)) * Mov.xy;
                float2 m = mUv * OutSz.xy;
                still = dot(m, m) <= 0.12;   // the held frame is 2 ticks old: 0.35 px per frame
            }
            float2 hu; float hw;
            bool found = still && HistFind(uv, dist, hu, hw) && abs(hw - dist) <= tolZ;
            if (!found && !still && Mov.w > 1.5 && dot(mUv * OutSz.xy, mUv * OutSz.xy) <= 16.0) {
                // a thing that moves by itself, slowly (an idle character: the user's "noise around the character"):
                // where it was in the held frame - 2 ticks of its own motion back from the still re-projection - if the
                // held depth there is the same surface (dev aerheld 2 / 3: the two signs of the motion)
                float3 eh = ToEye(DestPoint(uv, dist), hRight, hUp, hBack, hPos);
                if (eh.z < -1e-6) {
                    hu = ToUv(eh, hTan) - (Mov.w > 2.5 ? -2.0 : 2.0) * mUv;
                    if (Inside(hu)) {
                        hw = ZOf(HistDepth.Load(int3(clamp(int2(floor(hu * KeySz.xy - Jit.zw)), int2(0, 0), int2(KeySz.xy) - 1), 0)), Nz.y);
                        found = abs(hw - (-eh.z)) <= tolZ;
                    }
                }
            }
            if (found) {
                // the held depth's 2 x 2 texels around hu one surface: sharp resampling; beside a held depth edge the
                // nearest held pixel (no mix with the other surface)
                int2 hq = clamp(int2(floor(hu * KeySz.xy - Jit.zw - 0.5)), int2(0, 0), int2(KeySz.xy) - 2);
                float zmin = 1e30, zmax = 0;
                [unroll] for (int e = 0; e < 4; e++) {
                    float hz = ZOf(HistDepth.Load(int3(hq + int2(e & 1, e >> 1), 0)), Nz.y);
                    zmin = min(zmin, hz); zmax = max(zmax, hz);
                }
                uint hW, hH; History.GetDimensions(hW, hH);
                col = zmax > zmin * 1.04 ? History.Load(int3(min(int2(hu * float2(hW, hH)), int2(hW, hH) - 1), 0))
                                         : float4(SharpOf(History, hu).rgb, 1.0);
                kind = 4;
            }
        }
        if (Seam.z > 0.5 && kind == 0 && seen && !gap) {
            // Edge guard (run 365, the user's doubled sword): the colour image is up to 3x finer than the depth, so beside a
            // depth edge the picture's colour can belong to the other surface (the upscaler's edge reaches into the
            // neighbouring depth texel). Moved with this pixel's depth it becomes a second thin copy of the near object,
            // offset by the depth difference - every other frame. Near an edge in the drawn eye's depth: this eye's own
            // last real frame of the same surface, else the drawn picture a texel further from the other surface.
            float2 sk = su * KeySz.xy - Jit.xy;
            int2 q = clamp(int2(floor(sk)), int2(1, 1), int2(KeySz.xy) - 2);
            float wMe = 1.0 / max(dist, 1e-6);
            float wq[9];
            [unroll] for (int n = 0; n < 9; n++) wq[n] = WAt(q + int2(n % 3 - 1, n / 3 - 1));
            bool edge = abs(wq[4] - wMe) > 0.04 * wMe;
            float2 away = 0;
            [unroll] for (int a = 0; a < 4; a++) {   // axis pairs (n, 8 - n): a plane has no second difference
                float wa = wq[a], wb = wq[8 - a];
                if (abs(wa + wb - 2.0 * wq[4]) > 0.06 * wq[4]) edge = true;
                float2 oa = float2(a % 3 - 1, a / 3 - 1);
                away -= oa * (abs(wa - wMe) - abs(wb - wMe));   // towards the side that is this pixel's surface
            }
            if (edge) {
                float2 hu; float hw;
                if (Opt.x > 0.5 && HistFind(uv, dist, hu, hw) && abs(hw - dist) <= 0.03 * dist) {
                    col = float4(SharpOf(History, hu).rgb, 1.0);
                } else if (dot(away, away) > 1e-12) {
                    float2 su2 = su + normalize(away) * KeySz.zw;
                    int2 q2 = clamp(int2(floor(su2 * KeySz.xy - Jit.xy)), int2(0, 0), int2(KeySz.xy) - 1);
                    if (Inside(su2) && abs(WAt(q2) - wMe) <= 0.04 * wMe) col = Scene.SampleLevel(Bilinear, su2, 0);
                }
                if (Opt.z > 0.5 && Opt.z < 1.5) col.rgb = lerp(col.rgb, float3(1, 0, 1), 0.5);   // debug: magenta
            }
        }
        if (Opt.y > 0.5 && kind == 0 && seen && !gap) col.rgb = max(col.rgb + LfAt(uv), 0.0);
        if (Opt.z > 0.5 && Opt.z < 1.5) {   // debug: orange filled from the picture, blue this eye's own last frame, red nothing
            float3 tint = kind == 1 ? float3(1, 0.45, 0) : kind == 2 ? float3(0.1, 0.4, 1) : kind == 3 ? float3(1, 0, 0) :
                          kind == 4 ? lerp(col.rgb, float3(0.1, 0.9, 0.2), 0.4) : col.rgb;   // green: the held picture
            col.rgb = lerp(col.rgb, tint, 0.6);
        }
        col.a = 1.0;
        Rec[t.xy] = col;
        ZOut[t.xy] = zOut;
        if (Misc.y > 0.5) {
            uint o;
            InterlockedAdd(gsCount[0], 1u, o);
            if (kind == 1) InterlockedAdd(gsCount[1], 1u, o);
            if (kind == 2) InterlockedAdd(gsCount[2], 1u, o);
            if (kind == 3) InterlockedAdd(gsCount[3], 1u, o);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (Misc.y > 0.5 && gi < 8 && gsCount[gi]) { uint o; Counters.InterlockedAdd(gi * 4, gsCount[gi], o); }
}

)"  // next literal (MSVC 16 KB limit)
R"(
// ---------------------------------------------------------------- seamfix
// Seamless infill edges (GOTGVR 0.7.40 - 0.7.55, Seamless_Infill_Edges.pdf), a pass of its own after the resolve (the
// resolve keeps its size). Every pixel reads its key cell and its 4 neighbours and leaves unless it is
//  (a) a narrow hole the crack test calls a crack, but the drawn eye did NOT see that surface there (a thin object - a
//      strand, a pole, a finger - hid it): the resolve copied the drawn picture, i.e. the object, a second thin copy.
//      Replaced by this eye's own last real frame behind it, else the surface's own colours from both sides.
//  (b) a seen pixel beside a hole (any of 4 sides): it carries the drawn eye's edge mix (anti-aliasing, the upscaler's
//      edge) - a thin outline along the infill. Replaced by this eye's own last real frame (same surface, 5 %), else
//      the same surface a band further away from the hole in the drawn picture (motion: the history does not line up).
// A crack: the nearest filled cells either side at most 6 cells apart in total, at nearly the same distance.
bool CrackAt(int2 kp, out uint km, out int fl, out int fr, out float dl, out float dr) {
    km = NONE; fl = 0; fr = 0; dl = 0; dr = 0;
    uint kl = NONE, kr = NONE;
    [unroll] for (int i = 1; i <= 5; i++) {
        if (kl == NONE) { uint k = NearAt(kp - int2(i, 0)); if (k != NONE) { kl = k; fl = i; } }
        if (kr == NONE) { uint k = NearAt(kp + int2(i, 0)); if (k != NONE) { kr = k; fr = i; } }
    }
    if (kl == NONE || kr == NONE || fl + fr > 6) return false;
    dl = asfloat(kl); dr = asfloat(kr);
    if (abs(dl - dr) > 0.03 * min(dl, dr)) return false;
    km = min(kl, kr);
    return true;
}
// Did something at least 15 % nearer hide this point from the drawn eye? (3 drawn-depth taps across: a strand thinner
// than a depth texel, the upscaler's jitter)
bool HiddenInDrawn(float3 w, float2 su) {
    float3 e = ToEye(w, sRight, sUp, sBack, sPos);
    float zp = -e.z;
    if (zp <= 1e-6 || zp >= 1e29) return false;
    int2 q = clamp(int2(floor(su * KeySz.xy - Jit.xy)), int2(0, 0), int2(KeySz.xy) - 1);
    [unroll] for (int i = -1; i <= 1; i++) {
        float zb = ZOf(SrcDepth.Load(int3(clamp(q + int2(i, 0), int2(0, 0), int2(KeySz.xy) - 1), 0)), Nz.x);
        if (zb <= zp * 0.85) return true;
    }
    return false;
}
float3 Tint(float3 c, float3 t) { return Opt.z > 0.5 && Opt.z < 1.5 ? lerp(c, t, 0.6) : c; }
[numthreads(16, 8, 1)] void seamfix(uint3 t : SV_DispatchThreadID) {
    if (t.x >= (uint)OutSz.x || t.y >= (uint)OutSz.y) return;
    float2 uv = (t.xy + 0.5) * OutSz.zw;
    int2 kp = min(int2(uv * KeySz.xy), int2(KeySz.xy) - 1);
    uint key = NearAt(kp);
    uint kL = NearAt(kp - int2(1, 0)), kR = NearAt(kp + int2(1, 0)), kU = NearAt(kp - int2(0, 1)), kD = NearAt(kp + int2(0, 1));
    bool hole = key == NONE;
    if (!hole && kL != NONE && kR != NONE && kU != NONE && kD != NONE) return;   // 95 - 99 % of the pixels leave here
    float3 col = 0; float z = 0;
    if (hole) {
        uint km; int fl, fr; float dl, dr;
        if (!CrackAt(kp, km, fl, fr, dl, dr)) return;
        float dist = asfloat(km);
        float3 w = DestPoint(uv, dist);
        float2 su;
        if (!DrawnUvW(w, su) || !Inside(su) || !HiddenInDrawn(w, su)) return;   // a real crack: the resolve was right
        float2 hu; float hw;
        if (Opt.x > 0.5 && HistFind(uv, dist, hu, hw) && hw >= dist * 0.85) { col = Tint(SharpOf(History, hu).rgb, float3(0.1, 0.4, 1)); z = hw; }
        else {   // the hidden strip's colour without real pixels: the surface's own colours from both sides, across
            float2 sl, sr;
            bool okL = DrawnUv((float2(kp - int2(fl, 0)) + 0.5) * KeySz.zw, dl, sl), okR = DrawnUv((float2(kp + int2(fr, 0)) + 0.5) * KeySz.zw, dr, sr);
            if (!okL && !okR) return;
            float3 cl = okL ? SharpOf(Scene, sl).rgb : SharpOf(Scene, sr).rgb, cr = okR ? SharpOf(Scene, sr).rgb : cl;
            col = lerp(cl, cr, (float)fl / (float)max(fl + fr, 1));
            if (Opt.y > 0.5) col = max(col + LfAt(uv), 0.0);
            col = Tint(col, float3(1, 0.45, 0)); z = dist;
        }
    } else {
        float dist = asfloat(key);
        float2 hu; float hw; bool done = false;
        if (Opt.x > 0.5 && HistFind(uv, dist, hu, hw) && abs(hw - dist) <= 0.05 * dist) {
            col = Tint(SharpOf(History, hu).rgb, float3(0.1, 0.4, 1)); z = hw; done = true;
        }
        // motion (the history does not line up at a moving silhouette): the same surface a band further AWAY from the
        // hole, at this pixel's own sub-cell place, out of the drawn eye's edge mix. Band Seam.y cells (4 with an
        // upscaler's jittered, smaller depth). Stops at another surface; skips cells that border a hole themselves.
        int2 away = int2((kL == NONE ? 1 : 0) - (kR == NONE ? 1 : 0), (kU == NONE ? 1 : 0) - (kD == NONE ? 1 : 0));
        if (!done && (away.x != 0 || away.y != 0)) {
            int band = max(1, (int)(Seam.y + 0.5));
            bool blocked = false;
            [unroll] for (int s = 1; s <= 4; s++) {
                if (done || blocked) continue;
                int2 q = kp + away * s;
                uint kq = NearAt(q);
                if (kq == NONE || abs(asfloat(kq) - dist) > 0.03 * dist) { blocked = true; continue; }
                if (s < band) continue;
                if (NearAt(q + int2(1, 0)) == NONE || NearAt(q - int2(1, 0)) == NONE || NearAt(q + int2(0, 1)) == NONE ||
                    NearAt(q - int2(0, 1)) == NONE) continue;
                float2 sq;
                if (DrawnUv(uv + float2(away * s) * KeySz.zw, asfloat(kq), sq)) {
                    col = SharpOf(Scene, sq).rgb;
                    if (Opt.y > 0.5) col = max(col + LfAt(uv), 0.0);
                    col = Tint(col, float3(0.75, 0.2, 1)); z = dist; done = true;
                }
            }
        }
        if (!done) return;
    }
    Rec[t.xy] = float4(col, 1.0);
    ZOut[t.xy] = z;
}

// ---------------------------------------------------------------- tres
// The rebuilt eye blended toward this eye's own last real frame (reprojected with its depth; same surface only), the
// history clipped into this pixel's 3 x 3 neighbourhood (YCoCg box, Trw.y sigmas): the rebuilt frame and the real frames
// either side of it agree where nothing moves; the weight falls to 0 at Trw.z pixels of motion (no blur in motion).
float3 ToYcc(float3 c) { return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b); }
float3 FromYcc(float3 y) { return float3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
float4 Cr4(float t) { return float4(((-0.5 * t + 1.0) * t - 0.5) * t, (1.5 * t - 2.5) * t * t + 1.0, ((-1.5 * t + 2.0) * t + 0.5) * t, (0.5 * t - 0.5) * t * t); }
[numthreads(8, 8, 1)] void tres(uint3 t : SV_DispatchThreadID) {
    int2 p = int2(t.xy), sz = int2(OutSz.xy);
    if (p.x >= sz.x || p.y >= sz.y) return;
    float4 c = RecIn.Load(int3(p, 0));
    float3 o = c.rgb;
    if (Trw.w > 0.5 && Opt.x > 0.5) {
        float zc = ZIn.Load(int3(p, 0));
        float2 uv = (p + 0.5) * OutSz.zw;
        float3 eh = ToEye(DestPoint(uv, min(zc, 1e30)), hRight, hUp, hBack, hPos);
        bool ok = eh.z < -1e-6;
        float2 hu = ok ? ToUv(eh, hTan) : float2(-9, -9);
        float2 pp = hu * OutSz.xy - 0.5;
        int2 b = int2(floor(pp)); float2 f = pp - b;
        ok = ok && b.x >= 1 && b.y >= 1 && b.x + 2 < sz.x && b.y + 2 < sz.y;
        bool edgeTap = false; float3 hEdge = 0;
        if (ok) {   // the surface there was this one (not a moved / uncovered one)
            // ALL four history depth texels must be this surface (any one let a silhouette mix the background
            // into a moving character: a see-through ghost in the rebuilt eye, user video Dec 5)
            float ex = -eh.z; int same = 0;
            float2 hk = hu * KeySz.xy - 0.5 - Jit.zw; int2 kb = int2(floor(hk));
            [unroll] for (int j = 0; j < 4; j++) {
                int2 q = clamp(kb + int2(j & 1, j >> 1), int2(0, 0), int2(KeySz.xy) - 1);
                float zp = ZOf(HistDepth.Load(int3(q, 0)), Nz.y);
                if ((ex > 1e5 && zp > 1e5) || abs(zp - ex) <= 0.03 * ex) same++;
            }
            ok = same == 4;
            if (!ok && same > 0 && Trw.y > 2.5) {
                // at an edge (run 375: the rest of the real / rebuilt flip): the history's own pixels of THIS surface
                // only - the output pixels around the landing point whose depth texel is this surface, bilinear
                // weights renormalised (no mix with the other side of the edge)
                float wsum = 0;
                [unroll] for (int j = 0; j < 4; j++) {
                    int2 o = b + int2(j & 1, j >> 1);
                    float2 ou = (o + 0.5) * OutSz.zw;
                    int2 q = clamp(int2(floor(ou * KeySz.xy - Jit.zw)), int2(0, 0), int2(KeySz.xy) - 1);
                    float zp = ZOf(HistDepth.Load(int3(q, 0)), Nz.y);
                    if (!((ex > 1e5 && zp > 1e5) || abs(zp - ex) <= 0.03 * ex)) continue;
                    float w = ((j & 1) ? f.x : 1.0 - f.x) * ((j >> 1) ? f.y : 1.0 - f.y) + 1e-4;
                    hEdge += History.Load(int3(o, 0)).rgb * w; wsum += w;
                }
                if (wsum > 0) { hEdge /= wsum; edgeTap = true; ok = true; }
            }
        }
        if (ok) {
            float4 wx = Cr4(f.x), wy = Cr4(f.y); float3 acc = 0, lo = 1e9, hi = -1e9;
            [unroll] for (int j = 0; j < 4; j++) {
                float3 r = 0;
                [unroll] for (int i = 0; i < 4; i++) {
                    float3 v = History.Load(int3(b + int2(i - 1, j - 1), 0)).rgb; r += v * wx[i];
                    if (i >= 1 && i <= 2 && j >= 1 && j <= 2) { lo = min(lo, v); hi = max(hi, v); }
                }
                acc += r * wy[j];
            }
            float3 h = edgeTap ? hEdge : clamp(acc, lo, hi);
            float3 m = 0, m2 = 0;
            [unroll] for (int j2 = -1; j2 <= 1; j2++) [unroll] for (int i2 = -1; i2 <= 1; i2++) {
                float3 y = ToYcc(RecIn.Load(int3(clamp(p + int2(i2, j2), int2(0, 0), sz - 1), 0)).rgb); m += y; m2 += y * y;
            }
            m /= 9.0; float3 sd = sqrt(max(m2 / 9.0 - m * m, 0.0)) * Trw.y + 1.0 / 512.0;
            float3 v = ToYcc(h) - m, a = abs(v / sd); float mx = max(a.x, max(a.y, a.z));
            if (mx > 1.0) v /= mx;
            // head motion is NOT a reason to fade: a still surface's last real frame is re-projected exactly (run 377 on
            // the user's PC: 4 - 5 deg/s of natural head motion = 2 - 3 px a tick at 5240 px, the old 3 px fade left
            // the smoothing at ~15 % there - "didn't change anything"). Faded only in fast turns (3 - 6 % of the
            // width a tick) and for things that move by themselves (threshold in 1440 px-wide pixels, scaled)
            float pxScale = OutSz.x / 1440.0;
            float camv = length(pp - float2(p));
            float vel = 0.0;
            // things that move by themselves (characters, cloth, effects): their last real frame is somewhere else -
            // the depth check alone passes a character's own other part (a ghost inside / beside it). The drawn
            // pass's object motion at this surface (5 taps, 2 cells apart: the silhouette too), in output pixels
            // per tick (x2: this eye's last real frame is two ticks old)
            if (Mov.z > 0.5) {
                float2 su;
                if (DrawnUvW(DestPoint(uv, min(zc, 1e30)), su)) {
                    int2 q = int2(saturate(su) * KeySz.xy);
                    float om = 0.0;
                    [unroll] for (int k = 0; k < 5; k++) {
                        int2 o = k == 0 ? int2(0, 0) : k == 1 ? int2(2, 0) : k == 2 ? int2(-2, 0) : k == 3 ? int2(0, 2) : int2(0, -2);
                        float2 m = ObjIn.Load(int3(clamp(q + o, int2(0, 0), int2(KeySz.xy) - 1), 0)) * Mov.xy * OutSz.xy;
                        om = max(om, length(m));
                    }
                    vel = max(vel, 2.0 * om);
                }
            }
            // things that move by themselves: never from the history (user video res366: with the threshold scaled to
            // 5240 px Clive's idle motion passed and his face / side came from two ticks ago, blocky). In output px:
            // fully off from 1 px of own motion a tick
            float kv = saturate(1.0 - vel / 1.0);
            kv = min(kv, saturate(2.0 - camv / (0.03 * OutSz.x)));
            o = lerp(c.rgb, max(FromYcc(m + v), 0.0), Trw.x * kv);
            if (Opt.z > 3.5) o = float3(0, kv, mx > 1.0 ? 1.0 : 0.0);   // debug 4: green = used, blue = clipped
            if (Opt.z > 4.5) o = float3(Mov.z, saturate(vel / 4.0), saturate(camv / (0.03 * OutSz.x)));   // debug 5: obj on, own motion, head motion
        } else if (Opt.z > 3.5 && Opt.z < 4.5) o = float3(1, 0, 0);                    // debug 4: red = history rejected (depth / view)
    }
    if (Opt.z > 1.5 && Opt.z < 3.5) {   // debug 2: the drawn eye's picture (not moved) with its depth in red: do they line up?
        float2 uv2 = (p + 0.5) * OutSz.zw;
        int2 k2 = min(int2(uv2 * KeySz.xy), int2(KeySz.xy) - 1);
        float w2 = WAt(k2);
        float3 sc = Scene.SampleLevel(Bilinear, uv2, 0).rgb;
        float lum = dot(sc, float3(0.3, 0.5, 0.2));
        o = float3(saturate((w2 - 0.25) * 1.5), lum, lum);
        if (Opt.z > 2.5) o = float3(frac(1.0 / max(w2, 1e-6)), lum, 0);   // debug 3: depth in 1 m bands
    }
    Out[p] = float4(o, 1.0);
}
)";
