#pragma once
// The camera's compute shader (lens.inl says what it does and where it runs).
// Apart from the worker so tests/hdr_gpu.cpp can run it on WARP.
static const char kLensHlsl[] = R"(
cbuffer LensCB : register(b0)
{
    uint2 gSize;      // output size = source size
    float gRect;      // rectilinear focal length, pixels
    float gFish;      // fisheye focal length, pixels
    float gNoise;     // webcam noise, 0..1
    uint  gSeed;      // the noise's frame: 30 a second, from the clock
    uint  gFlags;     // bit0 bend (the fisheye), bit1 a linear (scRGB) target,
                      // bit2 a PQ (HDR10) target,
                      // bits 8-15 the softness towards the corners, 255ths
    float gVignette;  // 0..1
    float gAberration;// 0..1
    float gSensor;    // a small sensor's look, 0..1
    float gSaturation;// #164: -1 grey .. 0 as it is .. 1 twice the colour
    float gExposure;  // #164: in stops, -1..1
    float gContrast;  // #164: -1 half .. 0 as it is .. 1 twice, about the middle grey
    float gWarmth;    // #164: -1 cooler (blue) .. 1 warmer (red)
    float gTint;      // #164: -1 greener .. 1 more magenta
    float gWhite;     // SDR white on an HDR target (scRGB units: 1.0 = 80 nits)
};
Texture2D<float4>   gSrc : register(t0);
RWTexture2D<float4> gDst : register(u0);
SamplerState        gLin : register(s0);

// Catmull-Rom through nine bilinear taps: sharper than one bilinear tap where
// the lens enlarges the centre, at a fixed cost.
float4 SampleCatmullRom(float2 uv, float2 size)
{
    float2 pos = uv * size;
    float2 c1 = floor(pos - 0.5) + 0.5;
    float2 f = pos - c1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 t0 = (c1 - 1.0) / size;
    float2 t3 = (c1 + 2.0) / size;
    float2 t12 = (c1 + o12) / size;
    float4 r = 0;
    r += gSrc.SampleLevel(gLin, float2(t0.x,  t0.y),  0) * w0.x  * w0.y;
    r += gSrc.SampleLevel(gLin, float2(t12.x, t0.y),  0) * w12.x * w0.y;
    r += gSrc.SampleLevel(gLin, float2(t3.x,  t0.y),  0) * w3.x  * w0.y;
    r += gSrc.SampleLevel(gLin, float2(t0.x,  t12.y), 0) * w0.x  * w12.y;
    r += gSrc.SampleLevel(gLin, float2(t12.x, t12.y), 0) * w12.x * w12.y;
    r += gSrc.SampleLevel(gLin, float2(t3.x,  t12.y), 0) * w3.x  * w12.y;
    r += gSrc.SampleLevel(gLin, float2(t0.x,  t3.y),  0) * w0.x  * w3.y;
    r += gSrc.SampleLevel(gLin, float2(t12.x, t3.y),  0) * w12.x * w3.y;
    r += gSrc.SampleLevel(gLin, float2(t3.x,  t3.y),  0) * w3.x  * w3.y;
    return r;
}

uint Hash(uint x)
{
    // PCG output permutation: one 32-bit hash per lattice point.
    uint s = x * 747796405u + 2891336453u;
    uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}

// Three roughly Gaussian values in [-1, 1] at a lattice point: the sum of two
// uniforms, a triangle, is close enough at this strength and costs no log.
float3 Lattice(int2 q, uint seed)
{
    uint h = Hash(uint(q.x) * 1973u ^ uint(q.y) * 9277u ^ seed * 26699u);
    uint g = Hash(h);
    float3 a = float3(h & 1023u, (h >> 10) & 1023u, (h >> 20) & 1023u) / 1023.0;
    float3 b = float3(g & 1023u, (g >> 10) & 1023u, (g >> 20) & 1023u) / 1023.0;
    return a + b - 1.0;
}

// A small sensor's noise, the way a webcam shows it: not single pixels but
// soft specks about the size of a 720p pixel (demosaicing and the encoder
// smear it), mostly brightness with a little colour, and stronger in the
// shadows, where the sensor has the fewest photons to work with.
float3 WebcamNoise(float3 e, uint2 pos)
{
    float cell = max(1.0, float(gSize.y) / 720.0);
    float2 q = (float2(pos) + 0.5) / cell;
    int2 i = int2(floor(q - 0.5));
    float2 f = smoothstep(0.0, 1.0, q - 0.5 - float2(i));
    float3 n = lerp(lerp(Lattice(i, gSeed), Lattice(i + int2(1, 0), gSeed), f.x),
                    lerp(Lattice(i + int2(0, 1), gSeed), Lattice(i + int2(1, 1), gSeed), f.x), f.y);
    float y = saturate(dot(e, float3(0.2126, 0.7152, 0.0722)));
    // Measured on the worker: at 1.0 about 10 codes of spread in the shadows
    // and 4 in the light - a cheap webcam in a dim room; 0.3 is a hint of it.
    float sigma = gNoise * (0.03 + 0.12 * (1.0 - y) * (1.0 - y));
    float3 chroma = float3(n.y, -0.5 * (n.y + n.z), n.z) * 0.35;
    return e + sigma * (n.x + chroma);
}

// A small sensor in display terms: the black point lifted out of the shadows
// and the white point pulled into the highlights (what a phone-class sensor
// with a cheap ISP does to a scene's range), a gentle S between them, and a
// sixth of the colour gone at full strength. It is a tone of the range up to
// white: what an HDR target has above white is carried over it untouched -
// clipped there, the whole picture read as SDR (#211).
float3 SmallSensor(float3 e)
{
    float3 above = max(e - 1.0, 0.0);
    float lo = 0.05 * gSensor, hi = 1.0 - 0.10 * gSensor;
    float3 x = saturate((e - lo) / (hi - lo));
    float3 s = x * x * (3.0 - 2.0 * x);
    x = lerp(x, s, 0.35 * gSensor);
    float y = dot(x, float3(0.2126, 0.7152, 0.0722));
    return lerp(x, y.xxx, 0.17 * gSensor) + above;
}

// PQ (SMPTE ST 2084) code values to linear light, 1.0 = 10000 nits, and back.
float3 FromPq(float3 n)
{
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(saturate(n), 1.0 / m2);
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}

float3 ToPq(float3 l)
{
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 y = pow(saturate(l), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

// The colour (#164) on 2.2-encoded light: exposure and the balance as gains
// in linear light (the balance keeps the luminance, so it moves the colour
// and not the brightness), contrast about the middle grey, saturation.
float3 Colour(float3 e)
{
    if (gExposure != 0.0 || gWarmth != 0.0 || gTint != 0.0)
    {
        float3 gain = float3(exp2(0.25 * gWarmth), exp2(-0.25 * gTint), exp2(-0.25 * gWarmth));
        gain *= exp2(gExposure) / dot(gain, float3(0.2126, 0.7152, 0.0722));
        e = pow(pow(max(e, 0.0), 2.2) * gain, 1.0 / 2.2);
    }
    if (gContrast != 0.0)
        e = max((e - 0.5) * exp2(gContrast) + 0.5, 0.0);
    if (gSaturation != 0.0)
    {
        float y = dot(e, float3(0.2126, 0.7152, 0.0722));
        e = lerp(y.xxx, e, 1.0 + gSaturation);
    }
    return e;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gSize.x || id.y >= gSize.y) return;
    float2 size = float2(gSize);
    float2 centre = size * 0.5;
    float2 d = float2(id.xy) + 0.5 - centre;
    // 0 at the centre, 1 in the corners of the output.
    float rn = length(d) / length(centre);
    float2 p = float2(id.xy) + 0.5;
    if ((gFlags & 1u) != 0)
    {
        float r = length(d);
        float theta = r / gFish;
        if (theta >= 1.5607)       // past ~89.4 degrees: no source pixel to take
        {
            gDst[id.xy] = float4(0, 0, 0, 1);
            return;
        }
        p = r > 1e-4 ? centre + d * (gRect * tan(theta) / r) : centre;
        if (any(p < 0.0) || any(p > size))
        {
            gDst[id.xy] = float4(0, 0, 0, 1);
            return;
        }
    }
    float4 c = (gFlags & 1u) != 0 ? SampleCatmullRom(p / size, size) : gSrc.Load(int3(id.xy, 0));
    // Lateral chromatic aberration: red a little further out, blue a little
    // further in, by up to ~0.5% of the radius - about 5 px in a 1080p corner.
    if (gAberration > 0.0)
    {
        float k = 0.005 * gAberration;
        float2 q = p - centre;
        c.r = gSrc.SampleLevel(gLin, (centre + q * (1.0 - k)) / size, 0).r;
        c.b = gSrc.SampleLevel(gLin, (centre + q * (1.0 + k)) / size, 0).b;
    }
    // Softness towards the corners: four taps a few pixels apart, blended in
    // from the middle of the radius outwards.
    const float softness = float((gFlags >> 8) & 255u) / 255.0;
    if (softness > 0.0)
    {
        float soft = softness * smoothstep(0.45, 1.0, rn);
        if (soft > 0.0)
        {
            float2 o = 1.8 * max(1.0, size.y / 1080.0) / size;
            float2 uv = p / size;
            float4 b = 0.25 * (gSrc.SampleLevel(gLin, uv + float2(o.x, o.y), 0) +
                               gSrc.SampleLevel(gLin, uv + float2(-o.x, o.y), 0) +
                               gSrc.SampleLevel(gLin, uv + float2(o.x, -o.y), 0) +
                               gSrc.SampleLevel(gLin, uv + float2(-o.x, -o.y), 0));
            c.rgb = lerp(c.rgb, b.rgb, soft);
        }
    }
    // The rest in display terms: 2.2-encoded light with SDR white at 1, on
    // every target. Neither HDR one is that as it stands: scRGB's 1.0 is 80
    // nits, well under the white of an HDR desktop, and PQ code values (HDR10
    // with FG, the HDR recording) are not proportional to light at all.
    if (gSensor > 0.0 || gVignette > 0.0 || gNoise > 0.0 || gExposure != 0.0 ||
        gWarmth != 0.0 || gTint != 0.0 || gContrast != 0.0 || gSaturation != 0.0)
    {
        const bool lin = (gFlags & 2u) != 0, pq = (gFlags & 4u) != 0;
        const float white = max(gWhite, 1.0);
        const float nits = 80.0 * white;
        float3 e = lin ? pow(max(c.rgb, 0.0) / white, 1.0 / 2.2)
                 : pq ? pow(FromPq(c.rgb) * (10000.0 / nits), 1.0 / 2.2) : c.rgb;
        if (gSensor > 0.0)
            e = SmallSensor(e);
        // Exposure, white balance, contrast and saturation (#164), after the
        // sensor's tone and before the vignette and the noise: a camera's ISP
        // sets them before the lens falls off and before its readout noise.
        e = Colour(e);
        // The vignette before the noise: the darkened corners are where a
        // small sensor's noise shows most.
        if (gVignette > 0.0)
            e *= 1.0 - 0.65 * gVignette * smoothstep(0.30, 1.15, rn);
        if (gNoise > 0.0)
            e = WebcamNoise(e, id.xy);
        c.rgb = lin ? pow(max(e, 0.0), 2.2) * white
              : pq ? ToPq(pow(max(e, 0.0), 2.2) * (nits / 10000.0)) : e;
    }
    // The filter overshoots a little at hard edges: never below black. Above
    // one is a real value in scRGB, and a UNORM target clamps it on store.
    gDst[id.xy] = float4(max(c.rgb, 0.0), 1.0);
}
)";
