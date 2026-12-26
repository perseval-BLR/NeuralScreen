// The fisheye lens: the picture the viewer sees, re-projected from the
// rectilinear frame a game renders into a fisheye (equidistant) one.
//
// A game with a field of view of 110-120 degrees stretches the edges of the
// frame - that is what a rectilinear projection does to wide angles. A real
// wide lens does the opposite: equal angles take equal distances from the
// centre, so the edges are compressed and straight lines bow. Knowing the
// game's horizontal field of view is enough to undo one and apply the other:
//
//   rectilinear  r_src = f_rect * tan(theta)   f_rect = (W/2) / tan(fov/2)
//   equidistant  r_dst = f_fish * theta
//
// f_fish is chosen so that the frame's corners stay where they are: the
// corner's angle is the largest angle the source holds, and the mapping is
// convex, so every output pixel then lands inside the source - no black
// borders, and the price of the compression is that the centre is enlarged.
// A small field of view gives an almost unchanged picture; a large one, the
// look of a wide lens. A simple barrel distortion laid over a 90-degree frame
// looks false because it does not know what angles the pixels stand for.
//
// The camera around it (each part on its own, 0 = off): webcam noise,
// a vignette, lateral chromatic aberration (red and blue land at slightly
// different radii, as through a cheap wide lens), a small sensor's look -
// a narrow dynamic range (crushed shadows, clipped highlights), less colour -
// and softness towards the corners. The last two were one amount until #168:
// the softness blurs a game's HUD and text, the tone does not, and a player
// wants the one without the other. Any of them works without the fisheye
// (#159: noise over an unbent picture), and with none of them on and the
// fisheye off the pass does not run at all.
//
// Where it runs: after the network, after the HDR composite and after Frame
// Generation - never on the network's input, the motion field or what DLSS-G
// interpolates (its motion is rectilinear). Each export site hands its source
// to LensApply, which writes the lens into a texture of its own and returns
// that in the source's state - or the source itself while the lens is off, so
// the ordinary path is the code it always was. The source is never written:
// the still-screen hold keeps v.output across frames, and a lens applied in
// place would compound.

#include "lens_shader.h"

// The lens settings, from LENS (client -> worker). Read between frames.
static bool  g_lens_on = false;      // the camera as a whole
static bool  g_lens_bend = true;     // the fisheye within it
static float g_lens_fov = 110.0f;   // the game's horizontal field of view, degrees
static float g_lens_noise = 0.0f;   // webcam noise, 0..1
static float g_lens_vignette = 0.0f;
static float g_lens_aberration = 0.0f;
static float g_lens_sensor = 0.0f;
static float g_lens_soft = 0.0f;     // softness towards the corners, 0..1
static float g_lens_saturation = 0.0f;   // #164, -1..1
static float g_lens_exposure = 0.0f;     // #164, stops, -1..1
static float g_lens_contrast = 0.0f;     // #164, -1..1
static float g_lens_warmth = 0.0f;       // #164, -1..1
static float g_lens_tint = 0.0f;         // #164, -1..1

static constexpr float kLensFovMin = 30.0f;
static constexpr float kLensFovMax = 170.0f;

// One target per use within a frame: what is shown, what is exported (Spout
// and the GPU recording), a second recording source on the HDR path, the
// pixel readback, and a scratch for Frame Generation's frames, which is
// copied back at once. A target outlives its list: the shown one is read by
// the back-buffer copy after the producer's list has run.
enum LensSlot { LENS_SHOWN, LENS_EXPORT, LENS_RECORD, LENS_PIXELS, LENS_FG, LENS_SLOTS };

static struct LensState {
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> pso;
    winrt::com_ptr<ID3D12DescriptorHeap> heap;
    ID3D12Resource *target[LENS_SLOTS] = {};
    D3D12_RESOURCE_STATES state[LENS_SLOTS] = {};
    UINT ring = 0;               // next SRV/UAV pair in the heap
    bool failed = false;         // pipeline creation failed: off for the process
    bool said = false;
} g_lens;

// Descriptor pairs written one per dispatch, round the ring. Every frame
// waits for its own work before the next one is recorded (the deferred tail
// keeps at most one in flight), so a pair is rewritten only long after the
// GPU last read it - at most eight dispatches a frame against 256 pairs.
static constexpr UINT kLensPairs = 256;

static bool LensColour()
{
    return g_lens_saturation != 0.0f || g_lens_exposure != 0.0f || g_lens_contrast != 0.0f ||
           g_lens_warmth != 0.0f || g_lens_tint != 0.0f;
}

static bool LensActive()
{
    // The camera needs its switch; the colour (#164) does not - it is the
    // picture's grading, set with the camera off as well.
    const bool camera = g_lens_on &&
        (g_lens_bend || g_lens_noise > 0.0f || g_lens_vignette > 0.0f ||
         g_lens_aberration > 0.0f || g_lens_sensor > 0.0f || g_lens_soft > 0.0f);
    return (camera || LensColour()) && !g_lens.failed && !g_submission_failed;
}

static bool LensPipeline()
{
    auto &s = g_lens;
    if (s.pso) return true;
    if (s.failed) return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER roots[2] = {};
    roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[0].Constants = {0, 0, 16};
    roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[1].DescriptorTable = {2, ranges};
    D3D12_STATIC_SAMPLER_DESC samp = {};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = {2, roots, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    winrt::com_ptr<ID3DBlob> code, errors;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, code.put(), errors.put())) ||
        FAILED(h.dev->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(),
                                          IID_PPV_ARGS(s.root.put()))))
    { s.failed = true; Log("[lens] root signature failed - the lens stays off"); return false; }
    code = nullptr; errors = nullptr;
    if (FAILED(D3DCompile(kLensHlsl, sizeof(kLensHlsl) - 1, "lens.hlsl", nullptr, nullptr, "CSMain",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), errors.put())))
    {
        s.failed = true;
        Log("[lens] shader failed to compile: %s - the lens stays off",
            errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = s.root.get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * kLensPairs,
                                     D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(h.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(s.pso.put()))) ||
        FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(s.heap.put()))))
    { s.failed = true; s.pso = nullptr; Log("[lens] pipeline failed - the lens stays off"); return false; }
    return true;
}

// Every lens target released; the next use makes them again. The producer
// queue is waited for first (the back-buffer copy that reads the shown target
// is waited for on the CPU when it is made); after a failed submission the
// targets are kept until the process ends.
static void CloseLens()
{
    if (g_submission_failed) return;
    bool any = false;
    for (int i = 0; i < LENS_SLOTS; ++i) any = any || g_lens.target[i] != nullptr;
    if (any && h.fence && h.fence_value != 0 &&
        !WaitFenceValue(h.fence, h.fence_value, 30000, "lens-close"))
        return;
    for (int i = 0; i < LENS_SLOTS; ++i)
        if (g_lens.target[i] != nullptr) { g_lens.target[i]->Release(); g_lens.target[i] = nullptr; }
}

// The slot's target in the source's size and format, made on first use and
// whenever either changes (a resize, HDR switching the composite's format).
static ID3D12Resource *LensTarget(LensSlot slot, const D3D12_RESOURCE_DESC &src)
{
    auto &s = g_lens;
    ID3D12Resource *&t = s.target[slot];
    if (t != nullptr)
    {
        const auto d = t->GetDesc();
        if (d.Width == src.Width && d.Height == src.Height && d.Format == src.Format) return t;
        // Its last reader is this frame's predecessor at the latest: wait for
        // the producer queue before it goes. A size or format change is a
        // rare event - a resize, an HDR switch - never a per-frame one.
        if (h.fence && h.fence_value != 0 &&
            !WaitFenceValue(h.fence, h.fence_value, 30000, "lens-resize"))
            return nullptr;
        t->Release();
        t = nullptr;
    }
    t = MakeTex(static_cast<UINT>(src.Width), src.Height, src.Format, true);
    s.state[slot] = D3D12_RESOURCE_STATE_COMMON;
    if (t == nullptr)
        Log("[lens] target %llux%u could not be created - this frame goes out without the lens",
            static_cast<unsigned long long>(src.Width), src.Height);
    return t;
}

// The lens of `src` (resting in `state`), recorded into `list`: returns the
// lens target in that same state, so the caller's own barriers and copies
// work on it unchanged - or `src` itself when the lens is off or cannot run.
static ID3D12Resource *LensApply(ID3D12GraphicsCommandList *list, ID3D12Resource *src,
                                 D3D12_RESOURCE_STATES state, LensSlot slot)
{
    if (!LensActive() || src == nullptr || list == nullptr) return src;
    if (!LensPipeline()) return src;
    auto &s = g_lens;
    const auto desc = src->GetDesc();
    ID3D12Resource *dst = LensTarget(slot, desc);
    if (dst == nullptr) return src;
    if (!s.said)
    {
        char bend[48] = "no fisheye";
        if (g_lens_bend) snprintf(bend, sizeof(bend), "fisheye from a %.0f-degree field of view", g_lens_fov);
        if (!g_lens_on) snprintf(bend, sizeof(bend), "camera off, colour only");
        Log("[lens] on: %s, webcam noise %.0f%%, vignette %.0f%%, aberration %.0f%%, small sensor %.0f%%, "
            "soft corners %.0f%%, saturation %+.0f%%, exposure %+.2f EV, contrast %+.0f%%, "
            "warmth %+.0f%%, tint %+.0f%%",
            bend, g_lens_noise * 100.0f, g_lens_vignette * 100.0f, g_lens_aberration * 100.0f,
            g_lens_sensor * 100.0f, g_lens_soft * 100.0f, g_lens_saturation * 100.0f,
            g_lens_exposure, g_lens_contrast * 100.0f, g_lens_warmth * 100.0f,
            g_lens_tint * 100.0f);
        s.said = true;
    }
    const UINT w = static_cast<UINT>(desc.Width), hgt = desc.Height;
    // The focal lengths, from the field of view and this frame's size.
    const float fov = std::clamp(g_lens_fov, kLensFovMin, kLensFovMax) * 3.14159265f / 180.0f;
    const float half_w = 0.5f * static_cast<float>(w);
    const float half_diag = 0.5f * std::sqrt(static_cast<float>(w) * w + static_cast<float>(hgt) * hgt);
    const float f_rect = half_w / std::tan(0.5f * fov);
    const float corner = std::atan(half_diag / f_rect);
    // The noise changes 30 times a second by the clock, not per dispatch:
    // what is shown, exported and recorded in one frame carries the same
    // specks, and Frame Generation's frames are not each given their own -
    // a sensor reads out at its own rate whatever the display does.
    const bool linear = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool pq = desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;   // HDR10 (as badge.inl)
    // With the camera off only the colour runs: the camera's parts at zero.
    const float cam = g_lens_on ? 1.0f : 0.0f;
    struct { UINT size[2]; float rect, fish, noise; UINT seed, flags;
             float vignette, aberration, sensor, saturation, exposure, contrast, warmth,
             tint, white; } cb = {
        {w, hgt}, f_rect, half_diag / corner, cam * std::clamp(g_lens_noise, 0.0f, 1.0f),
        static_cast<UINT>(GetTickCount64() / 33u),
        (g_lens_on && g_lens_bend ? 1u : 0u) | (linear ? 2u : 0u) | (pq ? 4u : 0u) |
            (static_cast<UINT>(cam * std::clamp(g_lens_soft, 0.0f, 1.0f) * 255.0f + 0.5f) << 8),
        cam * std::clamp(g_lens_vignette, 0.0f, 1.0f), cam * std::clamp(g_lens_aberration, 0.0f, 1.0f),
        cam * std::clamp(g_lens_sensor, 0.0f, 1.0f), std::clamp(g_lens_saturation, -1.0f, 1.0f),
        std::clamp(g_lens_exposure, -1.0f, 1.0f), std::clamp(g_lens_contrast, -1.0f, 1.0f),
        std::clamp(g_lens_warmth, -1.0f, 1.0f), std::clamp(g_lens_tint, -1.0f, 1.0f),
        (std::max)(1.0f, g_hdr_frame_white)};
    static_assert(sizeof(cb) == 64, "LensCB is 16 constants");

    const UINT step = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT pair = s.ring++ % kLensPairs;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(pair) * 2u * step;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = desc.Format;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    h.dev->CreateShaderResourceView(src, &sd, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = desc.Format;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    h.dev->CreateUnorderedAccessView(dst, nullptr, &ud, cpu);

    D3D12_RESOURCE_BARRIER pre[2];
    UINT npre = 0;
    if (state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        pre[npre++] = Transition(src, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (s.state[slot] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        pre[npre++] = Transition(dst, s.state[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    else
    {
        // Back to back on the same target (Frame Generation's scratch): the
        // previous write must land before this one.
        pre[npre] = {};
        pre[npre].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        pre[npre].UAV.pResource = dst;
        ++npre;
    }
    list->ResourceBarrier(npre, pre);
    ID3D12DescriptorHeap *heaps[] = {s.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(s.root.get());
    list->SetPipelineState(s.pso.get());
    list->SetComputeRoot32BitConstants(0, 16, &cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(pair) * 2u * step;
    list->SetComputeRootDescriptorTable(1, gpu);
    list->Dispatch((w + 7) / 8, (hgt + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER post[2];
    UINT npost = 0;
    if (state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        post[npost++] = Transition(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, state);
    if (state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        post[npost++] = Transition(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, state);
    if (npost) list->ResourceBarrier(npost, post);
    s.state[slot] = state;
    return dst;
}

// The Frame Generation path's frames, warped where they lie: `image` rests in
// COPY_SOURCE (a generated frame in its slot, or a slot's real frame) and is
// overwritten with its own lens through the scratch target.
static void LensInPlace(ID3D12GraphicsCommandList *list, ID3D12Resource *image)
{
    if (!LensActive() || image == nullptr) return;
    ID3D12Resource *lens = LensApply(list, image, D3D12_RESOURCE_STATE_COPY_SOURCE, LENS_FG);
    if (lens == image) return;
    D3D12_RESOURCE_BARRIER to = Transition(image, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &to);
    list->CopyResource(image, lens);
    D3D12_RESOURCE_BARRIER back = Transition(image, D3D12_RESOURCE_STATE_COPY_DEST,
                                             D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &back);
}
