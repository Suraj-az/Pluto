// Pluto "model" module - Direct3D 11 shaders (shader model 4.0, so feature level 10_0 and WARP work).
// Precompiled into model_shaders.h by model_shaders.ps1 (fxc from the Windows SDK). Re-run that script after editing
// this file. Everything between LIB-BEGIN and LIB-END also goes into model_shaders.h as text: the shaders generated from
// Blender materials (model_graph.cpp) are compiled at run time with it, so they are lit the same way.
//
// Colour pipeline: textures are sampled as _SRGB (hardware decode to linear), lighting is linear,
// the result is tone mapped (ACES fit) and encoded to sRGB here; the render target is plain UNORM.

//LIB-BEGIN
cbuffer Frame : register(b0)
{
    row_major float4x4 viewProj;
    float4 camPos;      // xyz eye, w = wireframe pull towards the camera (fraction of the distance)
    float4 keyDir;      // xyz towards the light, w intensity
    float4 fillDir;
    float4 rimDir;
    float4 sky;         // linear rgb, w = ambient intensity
    float4 ground;      // linear rgb
    float4 bgTop;       // sRGB
    float4 bgBottom;    // sRGB
    float4 gridColor;   // sRGB rgb, a = strength
    float4 gridParams;  // x cell size, y fade radius, z ground height, w quad half extent
    float4 gridCenter;  // xy = centre (x, z), z = shadow strength
    float4 shadowRad;   // xy = shadow radii (x, z)
    float4 wireColor;   // sRGB rgba
    float4 viewport;    // xy pixels, z exposure
};

//LIB-END
cbuffer Mat : register(b1)
{
    float4 baseColor;   // linear rgba
    float4 emissive;    // linear rgb, w = occlusion strength
    float4 params;      // x metallic, y roughness (spec-gloss: glossiness), z alpha cutoff (0 = off), w normal scale
    float4 mode;        // x specular-glossiness, y unlit, z roughness map holds glossiness
    float4 specular;    // rgb specular factor (specular-glossiness)
    float4 roughMask;   // channel selectors of the scalar maps (one-hot)
    float4 metalMask;
    float4 occMask;
    float4 tx[14];      // per texture slot: (a, b, c, uv set), (d, e, f, enabled); uv' = (a u + b v + c, d u + e v + f)
};

// Slots (model_common.h TexSlot): colour maps bound as sRGB views, data maps as linear views.
Texture2D tBase  : register(t0);
Texture2D tSpec  : register(t1);
Texture2D tRough : register(t2);
Texture2D tMetal : register(t3);
Texture2D tNorm  : register(t4);
Texture2D tOcc   : register(t5);
Texture2D tEmis  : register(t6);
SamplerState samp : register(s0);

struct VIn
{
    float3 pos : POSITION;
    float4 nrm : NORMAL;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
    float4 tan : TANGENT;     // w = handedness; all zero = no tangents (derived per pixel)
    float2 uv1 : TEXCOORD1;
};

struct VOut
{
    float4 pos : SV_Position;
    float3 wp  : WORLDPOS;
    float3 nrm : NORMAL;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
    float4 tan : TANGENT;
    float2 uv1 : TEXCOORD1;
};

float2 SlotUv(int s, float2 uv0, float2 uv1)
{
    float4 a = tx[s * 2], b = tx[s * 2 + 1];
    float2 uv = a.w > 0.5 ? uv1 : uv0;
    return float2(dot(a.xy, uv) + a.z, dot(b.xy, uv) + b.z);
}
bool SlotOn(int s) { return tx[s * 2 + 1].w > 0.5; }

//LIB-BEGIN
static const float PI = 3.14159265;

float3 SrgbToLinear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-7), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 Aces(float3 x)
{
    return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14));
}

//LIB-END
VOut VSMesh(VIn i)
{
    VOut o;
    o.pos = mul(viewProj, float4(i.pos, 1));
    o.wp = i.pos;
    o.nrm = i.nrm.xyz;
    o.uv = i.uv;
    o.col = i.col;
    o.tan = i.tan;
    o.uv1 = i.uv1;
    return o;
}

VOut VSWire(VIn i)
{
    VOut o;
    // Pull the lines a little towards the eye so they win the depth test against their own faces.
    float3 p = i.pos + (camPos.xyz - i.pos) * camPos.w;
    o.pos = mul(viewProj, float4(p, 1));
    o.wp = p;
    o.nrm = i.nrm.xyz;
    o.uv = i.uv;
    o.col = i.col;
    o.tan = i.tan;
    o.uv1 = i.uv1;
    return o;
}

// ---------------------------------------------------------------- moves of a tool path
// One instance per move: a strip that faces the viewer and is lit like a round line. Without a width it is as thin as a hair
// at any distance.
struct VInP
{
    float3 a : POSITION0;
    float3 b : POSITION1;
    float2 size : TEXCOORD0;      // width, height
    float4 col : COLOR0;
    uint id : SV_VertexID;
};
VOut VSPath(VInP i)
{
    VOut o;
    const float end = (i.id == 1 || i.id == 2 || i.id == 4) ? 1 : 0, y = (i.id == 2 || i.id == 4 || i.id == 5) ? 1 : -1;
    const float3 d = i.b - i.a, at = i.a + d * end;
    const float len = length(d);
    const float3 dir = len > 1e-9 ? d / len : float3(1, 0, 0);
    const float3 flat3 = abs(dir.y) < 0.95 ? float3(0, 1, 0) : float3(1, 0, 0);
    const float3 side = normalize(cross(dir, flat3)), up = cross(side, dir);
    float3 s = cross(dir, normalize(camPos.xyz - at));
    const float sl = length(s);
    s = sl > 1e-4 ? s / sl : side;
    const float pixel = mul(viewProj, float4(at, 1)).w * 2 / (length(viewProj[1].xyz) * max(viewport.y, 1));
    const float2 e = float2(dot(s, side) * i.size.x, dot(s, up) * i.size.y);
    const float r = i.size.x > 0 ? max(length(e) * 0.5, pixel * 0.35) : pixel * 0.7;
    const float3 p = at + dir * ((end * 2 - 1) * (i.size.x > 0 ? i.size.x * 0.3 : 0)) + s * (y * r);
    o.pos = mul(viewProj, float4(p, 1));
    o.wp = p;
    o.nrm = normalize(cross(s, dir) + s * (y * 1.1));
    o.uv = 0;
    o.col = i.col;
    o.tan = 0;
    o.uv1 = 0;
    return o;
}

// ---------------------------------------------------------------- objects (.blend): meshes in object space, one matrix each
//LIB-BEGIN
cbuffer Obj : register(b2)
{
    row_major float4x4 objWorld;   // to Pluto's Y-up world
    row_major float4x4 objNrm;     // inverse transpose (3x3)
    float4 genLo, genInv;          // generated coordinates: (p - genLo) * genInv
    float4 objInfo;                // random 0..1, object index, animated
    float4 objColor;
};
struct VOutO
{
    float4 pos : SV_Position;
    float3 wp  : WORLDPOS;
    float3 nrm : NORMAL;
    float2 uv  : TEXCOORD0;        // v downwards (as the fixed shader wants it); the others as in Blender
    float4 col : COLOR0;
    float4 tan : TANGENT;
    float2 uv1 : TEXCOORD1;
    float4 uv23 : TEXCOORD2;
    float4 col1 : COLOR1;
    float3 op  : TEXCOORD3;
    float4 on  : TEXCOORD4;        // w = random per island
};
//LIB-END
struct VInO
{
    float3 pos : POSITION;
    float4 nrm : NORMAL;           // w = random per island
    float2 uv  : TEXCOORD0;
    float2 uv1 : TEXCOORD1;
    float2 uv2 : TEXCOORD2;
    float2 uv3 : TEXCOORD3;
    float4 col : COLOR0;
    float4 col1 : COLOR1;
};
VOutO VSObj(VInO i)
{
    VOutO o;
    o.wp = mul(objWorld, float4(i.pos, 1)).xyz;
    o.pos = mul(viewProj, float4(o.wp, 1));
    o.nrm = mul((float3x3)objNrm, i.nrm.xyz);
    o.uv = float2(i.uv.x, 1 - i.uv.y);
    o.col = 1;                     // vertex colours are for the generated shaders: in the tangent's place
    o.tan = i.col;
    o.uv1 = i.uv1;
    o.uv23 = float4(i.uv2, i.uv3);
    o.col1 = i.col1;
    o.op = i.pos;
    o.on = i.nrm;
    return o;
}
VOut VSWireObj(VInO i)
{
    VOut o;
    float3 p = mul(objWorld, float4(i.pos, 1)).xyz;
    p += (camPos.xyz - p) * camPos.w;
    o.pos = mul(viewProj, float4(p, 1));
    o.wp = p;
    o.nrm = i.nrm.xyz;
    o.uv = i.uv;
    o.col = 1;
    o.tan = 0;
    o.uv1 = i.uv1;
    return o;
}

//LIB-BEGIN
float3 Light(float3 N, float3 V, float3 L, float intensity, float3 diffuseC, float3 F0, float rough)
{
    float NdL = saturate(dot(N, L));
    if (NdL <= 0) return 0;
    float3 H = normalize(L + V);
    float NdH = saturate(dot(N, H));
    float NdV = max(dot(N, V), 1e-3);
    float a = rough * rough;
    float a2 = a * a;
    float d = NdH * NdH * (a2 - 1) + 1;
    float D = a2 / (PI * d * d);
    float k = (rough + 1) * (rough + 1) / 8;
    float G = (NdL / (NdL * (1 - k) + k)) * (NdV / (NdV * (1 - k) + k));
    float3 F = F0 + (1 - F0) * pow(1 - saturate(dot(H, V)), 5);
    float3 spec = D * G * F / (4 * NdL * NdV + 1e-4);
    return intensity * NdL * (diffuseC * (1 - F) + PI * spec);
}

// A photo studio to reflect: soft gradient, a large box overhead, strip lights left, right and behind. Fixed in the
// world, so reflections travel over the surface while you orbit. Rougher surfaces see wider, dimmer lights.
float Box(float3 R, float3 dir, float cosHalf, float soft, float intensity)
{
    float s = smoothstep(cosHalf - soft, cosHalf + soft * 0.35, dot(R, dir));
    return s * intensity * saturate((1 - cosHalf + 0.06) / (1 - cosHalf + soft * 0.9));
}
float3 Studio(float3 R, float rough)
{
    float soft = 0.03 + rough * 0.75;
    float up = R.y * 0.5 + 0.5;
    float3 c = lerp(ground.rgb * 0.55, sky.rgb * 0.75, smoothstep(0.5 - 0.5 * rough - 0.12, 0.5 + 0.5 * rough + 0.3, up));
    float3 warm = float3(1.0, 0.975, 0.94), cool = float3(0.93, 0.97, 1.0);
    c += warm * Box(R, float3(0.10, 0.99, 0.10), 0.86, soft, 3.4);
    c += cool * Box(R, float3(-0.86, 0.36, 0.36), 0.93, soft, 2.6);
    c += warm * Box(R, float3(0.82, 0.24, 0.52), 0.955, soft, 2.0);
    c += cool * Box(R, float3(0.25, 0.30, -0.92), 0.94, soft, 1.7);
    return c;
}
// Environment BRDF (Karis' analytic fit): how much of the studio a surface with this F0 and roughness returns.
float3 EnvBrdf(float3 F0, float rough, float NdV)
{
    float4 c0 = float4(-1, -0.0275, -0.572, 0.022), c1 = float4(1, 0.0425, 1.04, -0.04);
    float4 r = rough * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NdV)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return F0 * ab.x + ab.y;
}

// Studio lighting of one point: linear, before tone mapping.
float3 Shade(float3 N, float3 V, float3 diffuseC, float3 F0, float rough, float ao)
{
    float NdV = saturate(dot(N, V));
    // Hemispheric ambient + a matching fake environment for reflections.
    float3 amb = lerp(ground.rgb, sky.rgb, N.y * 0.5 + 0.5) * sky.w;
    float3 R = reflect(-V, N);
    float3 env = Studio(R, rough) * sky.w;
    float3 Fr = EnvBrdf(F0, rough, NdV);
    float specAo = saturate(pow(abs(NdV + ao), exp2(-16 * rough - 1)) - 1 + ao);

    float3 c = diffuseC * amb * (1 - Fr) * ao + env * Fr * specAo;
    c += Light(N, V, keyDir.xyz, keyDir.w, diffuseC, F0, rough);
    c += Light(N, V, fillDir.xyz, fillDir.w, diffuseC, F0, rough);
    c += Light(N, V, rimDir.xyz, rimDir.w, diffuseC, F0, rough);
    // Subtle fresnel rim so silhouettes separate from the background.
    c += pow(1 - NdV, 4) * 0.06 * sky.rgb * ao;
    return c;
}
//LIB-END

float4 PSMesh(VOut i) : SV_Target
{
    float3 V = normalize(camPos.xyz - i.wp);
    // Geometric normal from screen-space derivatives, facing the viewer (two-sided lighting).
    float3 ng = cross(ddy(i.wp), ddx(i.wp));
    float ngl = dot(ng, ng);
    ng = ngl > 1e-30 ? ng * rsqrt(ngl) : V;
    if (dot(ng, V) < 0) ng = -ng;
    float3 N = i.nrm;
    float nl = dot(N, N);
    float face = 1;
    if (nl < 1e-4) N = ng;                 // no normal in the file: flat facets
    else
    {
        N *= rsqrt(nl);
        if (dot(N, ng) < 0) face = -1;     // back side of a double-sided surface (flipped after normal mapping)
    }

    float4 albedo = baseColor * float4(SrgbToLinear(i.col.rgb), i.col.a);
    if (SlotOn(0)) albedo *= tBase.Sample(samp, SlotUv(0, i.uv, i.uv1));
    if (params.z > 0)
    {
        // Cut-outs (hair, leaves): a soft edge one pixel wide, turned into coverage by the multisampling.
        float a = albedo.a;
        albedo.a = saturate((a - params.z) / max(fwidth(a), 1e-3) + 0.5);
        if (mode.w > 0.5 ? albedo.a < 0.02 : a < params.z) discard;
    }
    if (mode.y > 0.5) return float4(LinearToSrgb(albedo.rgb), albedo.a);   // unlit

    // Normal map (OpenGL convention: green = up in the image). Tangent frame from the file when it has
    // tangents, otherwise from screen-space derivatives of position and uv (handles mirrored UVs).
    if (SlotOn(4) && nl >= 1e-4)
    {
        float2 uvn = SlotUv(4, i.uv, i.uv1);
        float3 ts = tNorm.Sample(samp, uvn).xyz, tn = ts * 2 - 1;
        if (ts.z < 0.002) tn.z = sqrt(saturate(1 - dot(tn.xy, tn.xy)));   // two channels only (compressed)
        tn.xy *= params.w;
        float3 T, B;
        if (abs(i.tan.w) > 0.5)
        {
            T = normalize(i.tan.xyz - N * dot(N, i.tan.xyz));
            B = cross(N, T) * (i.tan.w > 0 ? 1 : -1);
        }
        else
        {
            float3 dp1 = ddx(i.wp), dp2 = ddy(i.wp);
            float2 duv1 = ddx(uvn), duv2 = ddy(uvn);
            float3 dp2perp = cross(dp2, N), dp1perp = cross(N, dp1);
            T = dp2perp * duv1.x + dp1perp * duv2.x;
            B = -(dp2perp * duv1.y + dp1perp * duv2.y);   // uv v grows downwards; the map's +Y is up
            float m = max(dot(T, T), dot(B, B));
            float inv = m > 1e-30 ? rsqrt(m) : 0;
            T *= inv; B *= inv;
        }
        float3 pn = T * tn.x + B * tn.y + N * max(tn.z, 1e-3);
        float pl = dot(pn, pn);
        if (pl > 1e-12) N = pn * rsqrt(pl);
    }
    N *= face;

    float3 diffuseC, F0;
    float rough;
    if (mode.x > 0.5)
    {
        // Specular-glossiness: F0 = specular colour, roughness = 1 - glossiness.
        float4 sg = SlotOn(1) ? tSpec.Sample(samp, SlotUv(1, i.uv, i.uv1)) : 1;
        F0 = specular.rgb * sg.rgb;
        rough = 1 - saturate(params.y * sg.a);
        diffuseC = albedo.rgb * (1 - max(F0.r, max(F0.g, F0.b)));
    }
    else
    {
        float metal = params.x, r = params.y;
        if (SlotOn(2))
        {
            float v = dot(tRough.Sample(samp, SlotUv(2, i.uv, i.uv1)), roughMask);
            r *= mode.z > 0.5 ? 1 - v : v;
        }
        if (SlotOn(3)) metal *= dot(tMetal.Sample(samp, SlotUv(3, i.uv, i.uv1)), metalMask);
        metal = saturate(metal);
        rough = r;
        diffuseC = albedo.rgb * (1 - metal);
        F0 = lerp(float3(0.04, 0.04, 0.04), albedo.rgb, metal);
    }
    rough = clamp(rough, 0.045, 1.0);
    float ao = 1;
    if (SlotOn(5)) ao = 1 + emissive.w * (dot(tOcc.Sample(samp, SlotUv(5, i.uv, i.uv1)), occMask) - 1);
    float3 c = Shade(N, V, diffuseC, F0, rough, ao);
    float3 em = emissive.rgb;
    if (SlotOn(6)) em *= tEmis.Sample(samp, SlotUv(6, i.uv, i.uv1)).rgb;
    c += em;
    c = Aces(c * viewport.z);
    return float4(LinearToSrgb(c), albedo.a);
}

// ---------------------------------------------------------------- glow: the bright part of emissive surfaces, blurred
// at a quarter of the size and added on top (strong lights bleed, normal surfaces don't change).
float4 PSGlow(VOut i) : SV_Target
{
    float4 albedo = baseColor;
    if (SlotOn(0)) albedo *= tBase.Sample(samp, SlotUv(0, i.uv, i.uv1));
    if (params.z > 0 && albedo.a < params.z) discard;
    float3 em = emissive.rgb;
    if (SlotOn(6)) em *= tEmis.Sample(samp, SlotUv(6, i.uv, i.uv1)).rgb;
    if (mode.y > 0.5) em = 0;
    em = min(em, 12.0);
    float l = max(em.r, max(em.g, em.b));
    return float4(em * saturate((l - 0.7) / max(l, 1e-3)), 1);
}

float4 PSWire(VOut i) : SV_Target
{
    return wireColor;
}

// ---------------------------------------------------------------- ground grid + contact shadow
struct GOut
{
    float4 pos : SV_Position;
    float3 wp  : WORLDPOS;
};

GOut VSGrid(uint id : SV_VertexID)
{
    static const float2 k[6] = { float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1) };
    float2 xz = gridCenter.xy + k[id] * gridParams.w;
    GOut o;
    o.wp = float3(xz.x, gridParams.z, xz.y);
    o.pos = mul(viewProj, float4(o.wp, 1));
    return o;
}

float GridLines(float2 p, out float density)
{
    float2 w = max(fwidth(p), 1e-6);
    float2 g = abs(frac(p - 0.5) - 0.5) / w;
    density = max(w.x, w.y);
    return 1 - saturate(min(g.x, g.y));
}

float4 PSGrid(GOut i) : SV_Target
{
    float cell = gridParams.x;
    float2 p = i.wp.xz / cell;
    float dMinor, dMajor;
    float minor = GridLines(p, dMinor);
    float major = GridLines(p / 10, dMajor);
    minor *= saturate(1.6 - dMinor * 2.5);   // minor lines fade out before they turn into moire
    major *= saturate(1.6 - dMajor * 2.5);
    float d = distance(i.wp.xz, gridCenter.xy);
    float fade = 1 - smoothstep(gridParams.y * 0.15, gridParams.y, d);
    fade *= fade;
    float3 V = normalize(camPos.xyz - i.wp);
    fade *= saturate(abs(V.y) * 5);         // grazing angles: no aliasing soup at the horizon
    float a = max(minor * 0.28, major * 0.7) * gridColor.a * fade;
    // Soft elliptical contact shadow under the model.
    float2 q = (i.wp.xz - gridCenter.xy) / max(shadowRad.xy, 1e-6);
    float sh = saturate(1 - dot(q, q));
    sh = sh * sh * gridCenter.z * step(gridParams.z, camPos.y);   // no shadow seen from below
    float outA = a + sh * (1 - a);
    return float4(gridColor.rgb * a, outA);   // premultiplied (shadow is black)
}

// ---------------------------------------------------------------- background gradient
struct BOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

BOut VSBg(uint id : SV_VertexID)
{
    BOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float4 PSBg(BOut i) : SV_Target
{
    float t = saturate(i.uv.y);
    float3 c = lerp(bgTop.rgb, bgBottom.rgb, t * t * (3 - 2 * t));
    // Very soft radial lift in the middle (studio backdrop), plus dithering against banding.
    float2 r = (i.uv - float2(0.5, 0.45)) * float2(1.2, 1.0);
    c += (1 - saturate(dot(r, r) * 2.2)) * bgTop.a;
    float n = frac(sin(dot(i.pos.xy, float2(12.9898, 78.233))) * 43758.5453);
    c += (n - 0.5) / 255.0;
    return float4(c, 1);
}

float3 Blur(float2 uv, float2 dir)
{
    uint w, h;
    tBase.GetDimensions(w, h);
    float2 px = dir / float2(w, h) * 1.6;
    static const float k[7] = { 0.1329, 0.1253, 0.1050, 0.0782, 0.0517, 0.0304, 0.0159 };
    float3 c = tBase.SampleLevel(samp, uv, 0).rgb * k[0];
    for (int i = 1; i < 7; ++i)
        c += (tBase.SampleLevel(samp, uv + px * i, 0).rgb + tBase.SampleLevel(samp, uv - px * i, 0).rgb) * k[i];
    return c;
}
float4 PSBlurH(BOut i) : SV_Target { return float4(Blur(i.uv, float2(1, 0)), 1); }
float4 PSBlurV(BOut i) : SV_Target { return float4(Blur(i.uv, float2(0, 1)), 1); }
float4 PSAdd(BOut i) : SV_Target
{
    float3 c = tBase.SampleLevel(samp, i.uv, 0).rgb;
    return float4(1 - exp(-c * 0.55), 0);
}

// ---------------------------------------------------------------- overlay lines / dots (bones)
// World-space triangles with a per-vertex sRGB colour, drawn without depth test on top of the mesh.
struct OIn
{
    float3 pos : POSITION;
    float4 col : COLOR0;
};
struct OOut
{
    float4 pos : SV_Position;
    float4 col : COLOR0;
};

OOut VSOver(OIn i)
{
    OOut o;
    o.pos = mul(viewProj, float4(i.pos, 1));
    o.col = i.col;
    return o;
}

float4 PSOver(OOut i) : SV_Target
{
    return i.col;
}

// ---------------------------------------------------------------- what is under the pointer
// One pixel: the number of the part that was drawn there, and how far away it is (the depth as it is stored).
cbuffer Pick : register(b4) { uint4 pickPart; };
uint2 PSPick(float4 pos : SV_Position) : SV_Target
{
    return uint2(pickPart.x + 1, asuint(pos.z));
}
