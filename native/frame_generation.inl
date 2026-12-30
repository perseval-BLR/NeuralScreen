// Experimental desktop DLSS-G. Capture has no engine depth: use a flat plane
// and the estimated motion field. Keep this opt-in; UI/occlusions can distort.
static PFN_NR_Evaluate g_fg_evaluate = nullptr;
// The exception code of the last DLSS-G call that faulted inside NVIDIA's
// runtime, 0 when it did not. NR's create and evaluate have always been
// guarded so; DLSS-G's were not, and an old driver that faults instead of
// refusing (#145's shape) took the whole worker down with FG on - no failure
// line, a restart, and the same again on the next frame with FG.
static DWORD g_fg_fault = 0;
static NVSDK_NGX_Result FgEvaluateBridge(ID3D12GraphicsCommandList *list,
    NVSDK_NGX_Handle *handle, NVSDK_NGX_Parameter *params, PFN_NVSDK_NGX_ProgressCallback cb)
{
    g_fg_fault = 0;
    __try
    {
        if (TestFailureOnce("fg-evaluate-fault"))
            RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
        return g_fg_evaluate(list, handle, params, cb);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_fg_fault = GetExceptionCode(); }
    return NVSDK_NGX_Result_Fail;
}

static NVSDK_NGX_Result FgCreateGuarded(PFN_NR_Create create, ID3D12GraphicsCommandList *list,
                                        const NVSDK_NGX_Parameter *params, NVSDK_NGX_Handle **out)
{
    g_fg_fault = 0;
    __try
    {
        if (TestFailureOnce("fg-create-fault"))
            RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
        return create(list, NVSDK_NGX_Feature_FrameGeneration, params, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_fg_fault = GetExceptionCode(); }
    return NVSDK_NGX_Result_Fail;
}
#define NVSDK_NGX_D3D12_EvaluateFeature_C FgEvaluateBridge
#include "include/nvsdk_ngx_helpers_dlssg.h"
#undef NVSDK_NGX_D3D12_EvaluateFeature_C

// The most generated frames per real one: DLSS 4.5 goes to 6x (#163) on the
// cards whose runtime says so; a card that stops lower refuses the step and
// FgStepDown walks it down, as it always did from 4x.
static constexpr unsigned kFgMaxGenerated = 5;

struct FgSlot {
    winrt::com_ptr<ID3D12Resource> real, interpolated[kFgMaxGenerated];
    unsigned count = 1;
    int state = 0; // free, writing, ready, presenting; protected by mutex
    UINT64 sequence = 0;
    bool interpolate = false;
    double interval = 0.016;
    double arrival = 0.0;   // FgNow() when the picture was ready to show
};
static double FgNow()
{
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
static struct FgState {
    HMODULE module = nullptr;
    PFN_NR_Create create = nullptr;
    PFN_NR_Release release = nullptr;
    NVSDK_NGX_Parameter *params = nullptr;
    NVSDK_NGX_Handle *feature = nullptr;
    VideoTex depth;
    winrt::com_ptr<ID3D12Resource> output[kFgMaxGenerated];
    winrt::com_ptr<ID3D12Resource> disable, disable_readback;
    UINT w = 0, height = 0, mw = 0, mh = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    FgSlot slots[3];
    std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stop{false}, failed{false};
    // Set with `stop`: the presenter's vblank wait wakes on it at once. Only
    // the condition variable woke on `stop` before, and a presenter standing
    // in the 2 s waitable wait (then a 2 s copy wait) held every caller of
    // StopFgPresentation - a resize, a format change, ClosePresent, the FG
    // toggle - for up to ~4 s (#138's residual).
    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // Set with every slot queued: the presenter's timed waits end on it.
    HANDLE slot_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ns_fg_pace::Cadence cadence;   // the producer's, for `interval`
    UINT64 sequence = 0;
    // `last` is the call time of the last NEW picture (the interval when the
    // source has no clock), `last_slot` of the last slot queued at all, and
    // `last_source` the source's own time of the last new picture.
    std::chrono::steady_clock::time_point last, last_slot;
    double last_source = 0.0;
    // Frames the capture did not renew and FG therefore did not take (#132).
    std::atomic<unsigned> held{0};
    bool history = false;
    // The store goes under the mutex (see StopFgPresentation).
    ~FgState()
    {
        { std::lock_guard<std::mutex> lock(mutex); stop = true; }
        wake.notify_all();
        if (thread.joinable()) thread.join();
    }
} g_fg;
// g_fg_present_fence lives in dlss5-feed-host64.cpp near the FgPresent
// forward declaration: PresentFrame consumes it for the defer-tail token,
// and the include of this file sits below that call site.

static int g_fg_ui_enabled = -1;
static unsigned g_fg_count = 1;
// FG "Lite" - DLSS-G preset C (DLSSG.LiteCandidateBlendingEnabled, in the
// 310.9.16 runtime): cheaper generated frames, NVIDIA quotes -10% at 2x and
// -36% at 6x on RTX 40/50. A create-time parameter, so a change recreates FG
// the way a new multiplier does. Bit 0x40 of the frame header, off unless set.
static bool g_fg_lite = false;
static constexpr uint32_t FRAME_FLAG_FG_LITE = 0x40u;
// What we actually ask the runtime for, 0-based: 1 = 2x, 3 = 4x, 5 = 6x.
//
// It starts at the DLSS 4.5 ceiling and drops only when a create or evaluation
// is actually refused - the runtime itself answered "not that step". Two
// refusals on a card that stops at 2x (4x, then 3x) land it on 2x and Frame
// Generation keeps running; before this, the first refusal killed the feature
// outright. Switching FG off and on re-arms the user's choice, so a newer
// stock provider or driver update gets a fair try without a restart.
static unsigned g_fg_count_limit = kFgMaxGenerated;
// Set when a refusal was answered by stepping the multiplier down: that frame
// is a retry, not a failure. FgPresent reads and clears it.
static bool g_fg_retry = false;

// Report-only: what the runtime says its own ceiling is, through
// DLSSG.MultiFrameCountMax (5 = 6x, 3 = 4x, 1 = 2x only). It is advisory and never
// clamps the request - the step-down below is what adapts, because it is
// driven by an answer this run actually got. The value is logged so that a
// log from a card which stops at 2x names the reason on the first attempt.
static unsigned g_fg_cap_reported = 0;

// Step the multiplier down after a refusal. True when a lower step remains to
// try; false when 2x itself was refused, which is the real "cannot run here".
static bool FgStepDown(unsigned refused)
{
    if (g_fg_count <= 1) return false;
    Log("[fg] %ux refused 0x%08X; stepping down to %ux",
        g_fg_count + 1, refused, g_fg_count);
    g_fg_count_limit = g_fg_count - 1;
    return true;
}

static bool FgRequested()
{
    static const bool requested = [] {
        char value[8] = {};
        return GetEnvironmentVariableA("NS_FRAMEGEN", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    return (g_fg_ui_enabled < 0 ? requested : g_fg_ui_enabled != 0) && !g_fg.failed;
}

static void StopFgPresentation()
{
    // Stored under the mutex. The presenter checks `stop` in its wait
    // predicate and then sleeps with no timeout; a store and notify that land
    // between the check and the sleep were lost, and the join below blocked
    // the worker for good (a stop on every FG toggle, resize, format change
    // and ClosePresent - rare, but a hang the client could only time out).
    { std::lock_guard<std::mutex> lock(g_fg.mutex); g_fg.stop = true; }
    if (g_fg.stop_event != nullptr) SetEvent(g_fg.stop_event);
    g_fg.wake.notify_all();
    if (g_fg.thread.joinable()) g_fg.thread.join();
    // The presenter has stopped: nothing waits on the handle any more.
    CloseFgWaitable();
    // A failed fence means the queue may still own every resource below.
    // Keep them alive until process teardown instead of releasing them from
    // the recovery path.
    if (g_submission_failed) { g_fg.history = false; return; }
    // Hand the swapchain back to the ordinary present path: default latency.
    if (g_present_swap != nullptr)
    {
        IDXGISwapChain2 *sc2 = nullptr;
        if (SUCCEEDED(g_present_swap->QueryInterface(
                __uuidof(IDXGISwapChain2), reinterpret_cast<void **>(&sc2)))
            && sc2 != nullptr)
        {
            sc2->SetMaximumFrameLatency(3);
            sc2->Release();
        }
    }
    for (auto &slot : g_fg.slots) { slot.real = nullptr; for (auto &image : slot.interpolated) image = nullptr; slot.state = 0; }
    g_fg.history = false;
}

static void CloseFgResources()
{
    StopFgPresentation();
    if (g_submission_failed) return;
    if (g_fg.feature) { g_fg.release(g_fg.feature); g_fg.feature = nullptr; }
    if (g_fg.depth.tex) { g_fg.depth.tex->Release(); g_fg.depth.tex = nullptr; }
    if (g_fg.depth.upload) { g_fg.depth.upload->Release(); g_fg.depth.upload = nullptr; }
    for (auto &image : g_fg.output) image = nullptr;
    g_fg.disable = nullptr; g_fg.disable_readback = nullptr;
    g_fg.w = g_fg.height = 0;
}

// Off for this session, with the line the client reads the verdict from
// (settings_io.FG_VERDICT_FAIL).
static void FgGiveUp(const char *why)
{
    Log("[fg] presenter failed: %s - Frame Generation off", why);
    CloseFgResources();
    g_fg.failed = true;
}

// The presenter has its own command list/allocator/fence. The producer never
// waits for frame pacing. Slots being displayed cannot be recycled by it.
// It submits on the present queue - the swap chain's own - so a frame due on
// screen is copied and shown while the producer's next NR pass is still
// running, not after it.
static void FgPresenter()
{
    winrt::com_ptr<ID3D12CommandAllocator> alloc;
    winrt::com_ptr<ID3D12GraphicsCommandList> list;
    winrt::com_ptr<ID3D12Fence> fence;
    if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.put()))) ||
        FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr, IID_PPV_ARGS(list.put()))) ||
        FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()))))
    { g_fg.failed = true; return; }
    list->Close();
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) { g_fg.failed = true; return; }
    UINT64 value = 0, previous = 0, shown = 0;
    auto report = std::chrono::steady_clock::now();
    // Where the presenter's time goes, for the phase profiler (NS_PHASE=1):
    // the copy wait runs from ExecuteCommandLists to the copy's fence, so it
    // holds whatever the queue had to finish first; the vblank wait is the
    // compositor's latency waitable. A generated frame is "late" when its
    // slot had passed before it could be shown, "superseded" when a newer
    // real frame arrived first. Counted always, logged only with the profiler.
    struct PresentStat { double sum = 0.0, max = 0.0; unsigned n = 0; };
    PresentStat copy_gen, copy_real, vblank;
    unsigned copy_bins[6] = {}, planned = 0, shown_gen = 0, late = 0,
             superseded = 0, flat = 0, skipped = 0;
    double last_copy_ms = 0.0;
    // How even the pictures land: the gaps between presents, and their spread.
    double gap_sum = 0.0, gap_sq = 0.0;
    unsigned gap_n = 0;
    std::chrono::steady_clock::time_point last_present{};
    auto add = [](PresentStat &s, double ms) { s.sum += ms; if (ms > s.max) s.max = ms; ++s.n; };
    auto bin_of = [](double ms) {
        return ms < 1.0 ? 0 : ms < 2.0 ? 1 : ms < 4.0 ? 2 : ms < 8.0 ? 3 : ms < 16.0 ? 4 : 5;
    };
    // One back buffer is free when the presenter starts with a count in hand
    // (see the drain below): the first present takes it without waiting.
    bool free_slot = false;
    auto wait_vblank = [&](DWORD ms) {
        if (free_slot) { free_slot = false; return static_cast<DWORD>(WAIT_OBJECT_0); }
        const auto t = std::chrono::steady_clock::now();
        const HANDLE both[2] = {g_fg_waitable, g_fg.stop_event};
        const DWORD r = g_fg.stop_event != nullptr
            ? WaitForMultipleObjects(2, both, FALSE, ms)
            : WaitForSingleObject(g_fg_waitable, ms);
        add(vblank, std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t).count());
        return r;
    };
    // R11: when the swapchain gave us a frame-latency waitable object, the
    // compositor paces us: waiting on it releases one back buffer one
    // vblank before the previous frame hits the screen. From here on every
    // present waits for that release, and the wall-clock deadlines become a
    // second-order hint rather than the pacing source. Without the waitable
    // (pre-8.1, blocked QI) the old wall-clock deadlines stay.
    //
    // The waitable is a semaphore that every retired present raises, and the
    // ordinary path presents without ever waiting on it: after a few seconds
    // of NR-only presenting it held ~40 counts (measured, F6), so one wait
    // here left the rest and no FG wait blocked for the whole session - the
    // log said "paced by the compositor" while the clock paced it. Every
    // count is drained; holding at least one means a back buffer is free now,
    // and the first present takes it without a wait.
    if (g_fg_waitable != nullptr)
    {
        unsigned drained = 0;
        while (WaitForSingleObject(g_fg_waitable, 0) == WAIT_OBJECT_0) ++drained;
        free_slot = drained > 0;
        if (drained > 1)
            Log("[fg] the latency waitable held %u counts from ordinary presenting - "
                "drained", drained);
    }
    auto present = [&](ID3D12Resource *source) {
        winrt::com_ptr<ID3D12Resource> bb;
        HRESULT hr = g_present_swap->GetBuffer(
            g_present_swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(bb.put()));
        if (FAILED(hr) || bb.get() == nullptr)
            return FailGpuWork("fg-present", "get-buffer-error",
                               FAILED(hr) ? hr : E_POINTER);
        hr = alloc->Reset();
        if (FAILED(hr)) return FailGpuWork("fg-present", "allocator-error", hr);
        hr = list->Reset(alloc.get(), nullptr);
        if (FAILED(hr)) return FailGpuWork("fg-present", "command-error", hr);
        auto pre = Transition(bb.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &pre);
        list->CopyResource(bb.get(), source);
        auto post = Transition(bb.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        list->ResourceBarrier(1, &post);
        hr = list->Close();
        if (FAILED(hr)) return FailGpuWork("fg-present", "command-error", hr);
        ID3D12CommandList *commands[] = {list.get()};
        const auto t_copy = std::chrono::steady_clock::now();
        PresentQueue()->ExecuteCommandLists(1, commands);
        hr = PresentQueue()->Signal(fence.get(), ++value);
        if (FAILED(hr))
        {
            bb.detach();
            return FailGpuWork("fg-present-fence", "fence-error", hr);
        }
        hr = fence->SetEventOnCompletion(value, event);
        if (FAILED(hr))
        {
            bb.detach();
            return FailGpuWork("fg-present-fence", "fence-error", hr);
        }
        const DWORD waited = WaitForSingleObject(event, 2000);
        if (waited != WAIT_OBJECT_0)
        {
            bb.detach();
            return FailGpuWork("fg-present-fence",
                               waited == WAIT_TIMEOUT ? "fence-timeout" : "fence-error",
                               waited == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(WAIT_TIMEOUT)
                                                      : HRESULT_FROM_WIN32(GetLastError()));
        }
        if (fence->GetCompletedValue() == UINT64_MAX)
        {
            bb.detach();
            return FailGpuWork("fg-present-fence", "fence-error",
                               DXGI_ERROR_DEVICE_REMOVED);
        }
        if (fence->GetCompletedValue() < value)
        {
            bb.detach();
            return FailGpuWork("fg-present-fence", "fence-error", E_FAIL);
        }
        last_copy_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t_copy).count();
        HRESULT pr = g_present_swap->Present(0, 0);
        if (TestFailureOnce("fg-mode-changed")) pr = DXGI_STATUS_MODE_CHANGED;
        // A change still IN PROGRESS loses this frame and nothing more: a
        // rebuild here would recreate the DLSS-G feature and the window on
        // every present for as long as the transition lasts (another app's
        // fullscreen switch, say). The ordinary path pays no feature create,
        // so it may rebuild on both; FG waits for MODE_CHANGED.
        if (pr == DXGI_STATUS_MODE_CHANGE_IN_PROGRESS) return true;
        if (pr == DXGI_STATUS_MODE_CHANGED)
        {
            // The mode changed under us and the chain is left behind. A
            // colour-depth change (#58) brings no resize, so nothing else
            // would rebuild it: mark it stale like PresentStatus does, and
            // the frame loop's RebuildPresentIfStale builds the window again
            // (stopping this presenter first). Until then each present here
            // is lost - said once, not on every present.
            if (!g_present_stale.exchange(true))
                Log("[fg] present reports a mode change (0x%08X) - rebuilding the window",
                    (unsigned)pr);
            return true;
        }
        if (pr == DXGI_STATUS_OCCLUDED)
        {
            // The window is hidden (minimised target): benign.
            return true;
        }
        if (FAILED(pr)) return FailGpuWork("present", "present-error", pr);
        RevealOnFirstPresent();
        ++shown;
        const auto shown_at = std::chrono::steady_clock::now();
        if (last_present.time_since_epoch().count() != 0)
        {
            const double gap = std::chrono::duration<double, std::milli>(shown_at - last_present).count();
            if (gap < 100.0) { gap_sum += gap; gap_sq += gap * gap; ++gap_n; }
        }
        last_present = shown_at;
        return true;
    };
    // The waits between the pictures. A condition variable's timeout is rounded
    // to the system timer - up to 15.6 ms, more than a whole step at 4x of a
    // film - so a frame due in 10 ms was waited for past the end of the next
    // one's turn, and that one was dropped as late: 80 of 96 frames a second
    // reached the screen (#203). Windows 10 1803 has a timer that is exact;
    // before it the plain timer stays.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer == nullptr) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    // Until `due`, or until `cut` says the slot being shown has to give way.
    // True when the time was reached.
    auto wait_until = [&](double due, auto cut) {
        for (;;)
        {
            if (g_fg.stop || cut()) return false;
            const double left = due - FgNow();
            if (left <= 0.0) return true;
            if (timer == nullptr) { Sleep(1); continue; }
            LARGE_INTEGER when;
            when.QuadPart = -(std::max)(1LL, static_cast<long long>(left * 1e7));
            SetWaitableTimer(timer, &when, 0, nullptr, nullptr, FALSE);
            const HANDLE any[] = {timer, g_fg.slot_event, g_fg.stop_event};
            if (WaitForMultipleObjects(3, any, FALSE, 100) == WAIT_FAILED) Sleep(1);
        }
    };
    double free_at = 0.0;   // when the slot before this one ends
    while (!g_fg.stop && !g_fg.failed)
    {
        FgSlot *chosen = nullptr;
        {
            std::unique_lock<std::mutex> lock(g_fg.mutex);
            g_fg.wake.wait(lock, [] {
                if (g_fg.stop) return true;
                for (auto &s : g_fg.slots) if (s.state == 2) return true;
                return false;
            });
            if (g_fg.stop) break;
            for (auto &s : g_fg.slots)
                if (s.state == 2 && (!chosen || s.sequence > chosen->sequence)) chosen = &s;
            for (auto &s : g_fg.slots) if (s.state == 2 && &s != chosen) { s.state = 0; ++skipped; }
            chosen->state = 3;
        }
        const auto start = std::chrono::steady_clock::now();
        // If a frame was dropped, do not interpolate against an unseen frame.
        const bool generated = chosen->interpolate && chosen->sequence == previous + 1;
        auto slot = ns_fg_pace::Plan(chosen->arrival, generated ? free_at : 0.0, FgNow(),
                                     chosen->interval, generated ? chosen->count : 0);
        // A newer picture ends this slot only when the slot would outlast it by
        // more than the cadence's own unevenness (fg_pace.h).
        auto cut = [&] {
            std::lock_guard<std::mutex> lock(g_fg.mutex);
            for (auto &s : g_fg.slots)
                if (s.state == 2 && s.sequence > chosen->sequence
                    && !ns_fg_pace::MayFinish(s.arrival, slot.end, chosen->interval)) return true;
            return false;
        };
        if (generated)
        {
            planned += chosen->count;
            for (unsigned index = 0; index < chosen->count && !g_fg.stop && !g_fg.failed; ++index)
            {
                if (!wait_until(slot.start + slot.step * index, cut))
                { superseded += chosen->count - index; break; }
                // A delayed GPU copy must not cause a burst of obsolete generated frames.
                if (FgNow() >= slot.start + slot.step * (index + 1)) { ++late; continue; }
                if (g_fg_waitable != nullptr)
                {
                    // The compositor's pacing: wait for the back buffer to
                    // be released instead of sleeping to a wall-clock
                    // deadline that drifts against the vblank.
                    if (wait_vblank(2000) != WAIT_OBJECT_0 && !g_fg.stop)
                        Log("[fg] waitable timeout - the compositor stalled");
                }
                if (g_fg.stop) break;   // a stop met in the wait: present nothing more
                if (!present(chosen->interpolated[index].get())) g_fg.failed = true;
                else { ++shown_gen; add(copy_gen, last_copy_ms); ++copy_bins[bin_of(last_copy_ms)]; }
            }
            if (!g_fg.failed) wait_until(slot.start + slot.step * chosen->count, cut);
        }
        else ++flat;
        if (!g_fg.stop && !g_fg.failed)
        {
            if (g_fg_waitable != nullptr
                && wait_vblank(2000) != WAIT_OBJECT_0 && !g_fg.stop)
                Log("[fg] waitable timeout on the real frame");
            if (g_fg.stop) {}
            else if (!present(chosen->real.get())) g_fg.failed = true;
            else add(copy_real, last_copy_ms);
        }
        free_at = generated && !cut() ? slot.end : 0.0;
        previous = chosen->sequence;
        {
            std::lock_guard<std::mutex> lock(g_fg.mutex);
            chosen->state = 0;
        }
        const double elapsed = std::chrono::duration<double>(start - report).count();
        if (elapsed >= 2.0)
        {
            // The "[fg] displayed" prefix is a contract: settings_io parses it
            // for the HUD counter. The step is appended, not prefixed, so that
            // parser keeps working and the line still names the multiplier it
            // really ran at (a silent clamp used to claim a step that never
            // ran).
            Log("[fg] displayed %.1f FPS (real + generated, %ux); experimental flat-depth guides",
                shown / elapsed, chosen->count + 1);
            if (PhaseEnabled())
                Log("[phase] fg presenter: copy wait generated %.2f/%.2f real %.2f/%.2f ms | "
                    "generated by copy wait <1=%u 1-2=%u 2-4=%u 4-8=%u 8-16=%u 16+=%u | "
                    "vblank wait %.2f/%.2f ms | generated shown %u of %u (late %u, "
                    "superseded %u) | real skipped %u, without generated %u | "
                    "source not new, held %u (mean/max) | gap %.2f ms, spread %.2f",
                    copy_gen.n ? copy_gen.sum / copy_gen.n : 0.0, copy_gen.max,
                    copy_real.n ? copy_real.sum / copy_real.n : 0.0, copy_real.max,
                    copy_bins[0], copy_bins[1], copy_bins[2], copy_bins[3], copy_bins[4],
                    copy_bins[5], vblank.n ? vblank.sum / vblank.n : 0.0, vblank.max,
                    shown_gen, planned, late, superseded, skipped, flat,
                    g_fg.held.exchange(0), gap_n ? gap_sum / gap_n : 0.0,
                    gap_n ? std::sqrt((std::max)(0.0, gap_sq / gap_n - (gap_sum / gap_n) * (gap_sum / gap_n))) : 0.0);
            gap_sum = gap_sq = 0.0; gap_n = 0;
            copy_gen = PresentStat{}; copy_real = PresentStat{}; vblank = PresentStat{};
            for (auto &b : copy_bins) b = 0;
            planned = shown_gen = late = superseded = flat = skipped = 0;
            shown = 0; report = start;
        }
    }
    if (timer != nullptr) CloseHandle(timer);
    CloseHandle(event);
    if (g_fg.failed) Log("[fg] presenter failed; returning to ordinary output");
}

static bool EnsureFg(VideoState &v, DXGI_FORMAT format)
{
    const UINT w = v.upscale ? v.full_w : v.w, height = v.upscale ? v.full_h : v.hgt;
    if (g_fg.feature && g_fg.w == w && g_fg.height == height && g_fg.mw == v.w &&
        g_fg.mh == v.hgt && g_fg.format == format && g_fg.thread.joinable()) return true;
    CloseFgResources();
    if (!g_fg.module)
    {
        // The BYO library folder next to the worker, then the worker's own
        // directory: users drop nvngx_dlssg.dll into native\libraries\ to
        // pick the build they want, and native\ stays the bundled fallback.
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (auto slash = wcsrchr(path, L'\\')) *(slash + 1) = 0;
        wchar_t directory[MAX_PATH]; wcscpy_s(directory, path);
        wchar_t libraries[MAX_PATH]; wcscpy_s(libraries, directory);
        wcscat_s(libraries, L"libraries\\");
        wchar_t lib_path[MAX_PATH]; wcscpy_s(lib_path, libraries);
        wcscat_s(lib_path, L"nvngx_dlssg.dll");
        if (GetFileAttributesW(lib_path) != INVALID_FILE_ATTRIBUTES)
        {
            // The BYO file is verified (NVIDIA signature, machine-root
            // chain, product name) before it is mapped - a writable folder
            // next to the executable is otherwise the easiest DLL plant.
            if (NsGateByoDll(lib_path, "nvngx_dlssg.dll"))
            {
                g_fg.module = LoadLibraryW(lib_path);
                if (g_fg.module)
                    Log("[fg] FG runtime from native\\libraries\\ (BYO, "
                        "verified NVIDIA signature)");
            }
            else
                Log("[fg] BYO refused: nvngx_dlssg.dll is not a "
                    "NVIDIA-signed runtime - falling back to the bundled "
                    "copy (%ls)", lib_path);
        }
        if (!g_fg.module)
        {
            wcscpy_s(path, directory);
            wcscat_s(path, L"nvngx_dlssg.dll");
            g_fg.module = LoadLibraryW(path);
        }
        if (!g_fg.module) { Log("[fg] nvngx_dlssg.dll load failed: %lu", GetLastError()); return false; }
        // Any failure from here on unloads the runtime again. The module was
        // the only "initialised" marker, so a half-done init (an export
        // missing, AllocateParameters or Init_Ext refused) used to be kept:
        // the next FG switch-on skipped this block and called create on a
        // runtime never initialised, through params that could be null.
        auto unload = [] {
            if (g_fg.params) { NVSDK_NGX_D3D12_DestroyParameters(g_fg.params); g_fg.params = nullptr; }
            g_fg.create = nullptr; g_fg.release = nullptr; g_fg_evaluate = nullptr;
            FreeLibrary(g_fg.module); g_fg.module = nullptr;
            return false;
        };
        auto init = reinterpret_cast<PFN_NR_InitExt>(GetProcAddress(g_fg.module, "NVSDK_NGX_D3D12_Init_Ext"));
        g_fg.create = reinterpret_cast<PFN_NR_Create>(GetProcAddress(g_fg.module, "NVSDK_NGX_D3D12_CreateFeature"));
        g_fg.release = reinterpret_cast<PFN_NR_Release>(GetProcAddress(g_fg.module, "NVSDK_NGX_D3D12_ReleaseFeature"));
        g_fg_evaluate = reinterpret_cast<PFN_NR_Evaluate>(GetProcAddress(g_fg.module, "NVSDK_NGX_D3D12_EvaluateFeature"));
        if (!init || !g_fg.create || !g_fg.release || !g_fg_evaluate ||
            NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&g_fg.params)))
        { Log("[fg] the runtime is missing an entry point or parameters"); return unload(); }
        auto result = init(0x1000000ULL, directory, h.dev, NVSDK_NGX_Version_API, g_fg.params);
        if (TestFailureOnce("fg-init")) result = NVSDK_NGX_Result_Fail;
        Log("[fg] Init_Ext -> 0x%08X", result);
        if (NVSDK_NGX_FAILED(result)) return unload();
        // Ask the runtime what it says its own multiplier ceiling is, and log
        // it. DLSSG.MultiFrameCountMax is 5 for 6x, 3 for 4x and 1 for a card that stops
        // at 2x. This is REPORT ONLY: the request is not clamped by it, since
        // an unverified capability answer must not silently cost a working
        // step. What adapts is FgStepDown, driven by a refusal this run really
        // got. A log from a 2x card then names the reason on the first attempt
        // instead of leaving the two refused steps unexplained.
        NVSDK_NGX_Parameter *caps = nullptr;
        if (!NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)) && caps != nullptr)
        {
            unsigned reported = 0;
            if (!NVSDK_NGX_FAILED(caps->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &reported)) &&
                reported >= 1u)
            {
                g_fg_cap_reported = std::min(kFgMaxGenerated, reported);
                Log("[fg] the runtime reports a %ux multiplier ceiling",
                    g_fg_cap_reported + 1);
            }
            NVSDK_NGX_D3D12_DestroyParameters(caps);
        }
    }
    auto p = g_fg.params;
    p->Reset();
    p->Set("CreationNodeMask", 1u); p->Set("VisibilityNodeMask", 1u);
    p->Set("Width", w); p->Set("Height", height);
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, (unsigned)format);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, v.w);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, v.hgt);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
    // Set either way: a runtime without the key ignores it, and "0" keeps a
    // recreated feature from inheriting the last session's choice.
    p->Set("DLSSG.LiteCandidateBlendingEnabled", g_fg_lite ? 1u : 0u);
    if (!BeginCommands()) return false;
    const auto result = FgCreateGuarded(g_fg.create, h.list, p, &g_fg.feature);
    if (g_fg_fault != 0)
    {
        // Never execute a list NVIDIA's runtime faulted in, never trust a
        // handle it may have half-written; FG is off for this session.
        AbortCommands();
        g_fg.feature = nullptr;
        ReportFailure("fg-create", "seh", static_cast<HRESULT>(g_fg_fault));
        Log("[fg] CreateFeature raised 0x%08X (caught) - Frame Generation off", g_fg_fault);
        return false;
    }
    if (!WaitFenceValue(h.fence, EndCommands(), 30000) || NVSDK_NGX_FAILED(result) || !g_fg.feature)
    {
        Log("[fg] CreateFeature failed 0x%08X", result);
        // The frame that met the refusal is a retry, not a dead feature: mark
        // it so the caller lets the next header rebuild at the lower step
        // instead of turning Frame Generation off for this GPU.
        g_fg_retry = FgStepDown(result);
        return false;
    }
    if (!CreateVideoTex(g_fg.depth, v.w, v.hgt, DXGI_FORMAT_R32_FLOAT, v.w * 4)) return false;
    std::vector<float> depth(static_cast<size_t>(v.w) * v.hgt, 0.5f);
    if (!FillUpload(g_fg.depth, reinterpret_cast<BYTE *>(depth.data()), v.w * 4, v.hgt) || !BeginCommands()) return false;
    CopyUpload(h.list, g_fg.depth);
    auto b = Transition(g_fg.depth.tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h.list->ResourceBarrier(1, &b);
    if (!WaitFenceValue(h.fence, EndCommands(), 30000)) return false;
    // Four full-size frames per generated one: 6x of 4K is ~800 MB. Memory that
    // is not there for this step may be there for a lower one, so running out
    // steps down like a refusal instead of ending Frame Generation.
    auto no_memory = [] { g_fg_retry = FgStepDown(static_cast<unsigned>(E_OUTOFMEMORY)); return false; };
    for (unsigned i = 0; i < g_fg_count; ++i)
    {
        g_fg.output[i].attach(MakeTex(w, height, format, true));
        if (!g_fg.output[i]) return no_memory();
    }
    for (auto &slot : g_fg.slots)
    {
        slot.real.attach(TestFailureOnce("fg-alloc") ? nullptr : MakeTex(w, height, format, false));
        if (!slot.real) return no_memory();
        for (unsigned i = 0; i < g_fg_count; ++i)
        {
            slot.interpolated[i].attach(MakeTex(w, height, format, true));
            if (!slot.interpolated[i]) return no_memory();
        }
    }
    if (!BeginCommands()) return false;
    for (unsigned i = 0; i < g_fg_count; ++i)
    {
        auto to_copy = Transition(g_fg.output[i].get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &to_copy);
    }
    for (auto &slot : g_fg.slots) for (unsigned i = 0; i <= g_fg_count; ++i)
    {
        auto texture = i ? slot.interpolated[i - 1].get() : slot.real.get();
        auto to_copy = Transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &to_copy);
    }
    if (!WaitFenceValue(h.fence, EndCommands(), 30000)) return false;
    D3D12_RESOURCE_DESC buffer = {};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 4 * kFgMaxGenerated; buffer.Height = 1; buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1; buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap = {}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(h.dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(g_fg.disable.put())))) return false;
    heap.Type = D3D12_HEAP_TYPE_READBACK; buffer.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(h.dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(g_fg.disable_readback.put())))) return false;
    g_fg.w = w; g_fg.height = height; g_fg.mw = v.w; g_fg.mh = v.hgt; g_fg.format = format;
    g_fg.stop = false;
    if (g_fg.stop_event != nullptr) ResetEvent(g_fg.stop_event);
    // R11 refined: latency 1 belongs to the FG presenter while it owns the
    // present loop. The ordinary NR path presents Present(0,0) per frame and
    // never consumes the waitable - with latency 1 the swapchain would hold
    // a single queued present and every ordinary present would block or drop
    // against the compositor (the fullscreen flicker). The waitable handle
    // is taken here, from the same thread that will wait on it.
    if (g_present_swap != nullptr)
    {
        IDXGISwapChain2 *sc2 = nullptr;
        if (SUCCEEDED(g_present_swap->QueryInterface(
                __uuidof(IDXGISwapChain2), reinterpret_cast<void **>(&sc2)))
            && sc2 != nullptr)
        {
            // Both calls need a swap chain created with
            // DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT; without it
            // they refuse and there is no handle. OpenPresent creates the
            // chain with it (and puts the ordinary path back on latency 3);
            // the log still says which pacing actually runs, in case a driver
            // refuses anyway.
            CloseFgWaitable();
            const HRESULT latency = sc2->SetMaximumFrameLatency(1);
            if (SUCCEEDED(latency)) g_fg_waitable = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
            if (g_fg_waitable != nullptr)
                Log("[fg] the presenter is paced by the compositor (latency 1)");
            else
                Log("[fg] the presenter is paced by the clock: the swap chain has no "
                    "latency waitable (0x%08X)", static_cast<unsigned>(latency));
        }
    }
    g_fg.thread = std::thread(FgPresenter);
    Log("[fg] %ux enabled at %ux%u, format=%u%s; flat depth and estimated motion (experimental)",
        g_fg_count + 1, w, height, format, g_fg_lite ? ", lite (preset C)" : "");
    return true;
}

// Opt-in pixel regression capture, never enabled in ordinary runs.
static void FgDump(ID3D12Resource *source, D3D12_RESOURCE_STATES state, unsigned index)
{
    char dir[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("NS_FG_DUMP", dir, sizeof(dir)) ||
        (g_fg.sequence != 30 && g_fg.sequence != 150 && g_fg.sequence != 300)) return;
    auto desc = source->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT rows; UINT64 rowbytes, bytes;
    h.dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowbytes, &bytes);
    D3D12_HEAP_PROPERTIES heap = {}; heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    winrt::com_ptr<ID3D12Resource> rb;
    if (FAILED(h.dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.put()))) || !BeginCommands()) return;
    auto pre = Transition(source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) h.list->ResourceBarrier(1, &pre);
    D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
    from.pResource = source; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = rb.get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = fp;
    h.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    auto post = Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) h.list->ResourceBarrier(1, &post);
    if (!WaitFenceValue(h.fence, EndCommands(), 30000, "fg-dump"))
    {
        if (g_submission_failed) rb.detach();
        return;
    }
    BYTE *data = nullptr; D3D12_RANGE read = {0, static_cast<SIZE_T>(bytes)}, written = {0, 0};
    if (FAILED(rb->Map(0, &read, reinterpret_cast<void **>(&data)))) return;
    char path[MAX_PATH]; sprintf_s(path, "%s/fg-%llu-%u.raw", dir, g_fg.sequence, index);
    FILE *file = nullptr;
    if (!fopen_s(&file, path, "wb") && file) {
        for (UINT y = 0; y < rows; ++y) fwrite(data + size_t(y) * fp.Footprint.RowPitch, 1, size_t(rowbytes), file);
        fclose(file);
    }
    rb->Unmap(0, &written);
}

// Export follows the source the viewer sees: in bypass that is the raw
// capture, not the neural result, which on this path is a frame the screen
// is not showing at all. Records into h.list.
static void ExportFgSource(VideoState &v, bool bypass)
{
    const auto export_rest = bypass ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                    : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource *export_src = LensApply(h.list, bypass ? v.color.tex : v.output,
                                           export_rest, LENS_EXPORT);
    auto spout_pre = Transition(export_src, export_rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    h.list->ResourceBarrier(1, &spout_pre);
    ExportCopy(h.list, export_src, g_fg.w, g_fg.height);
    auto spout_post = Transition(export_src, D3D12_RESOURCE_STATE_COPY_SOURCE, export_rest);
    h.list->ResourceBarrier(1, &spout_post);
}

// A picture the capture did not renew is not a frame to generate from (#132).
// A pointer-only DDA update or a WGC pool with nothing new hands over the
// same pixels; taken as a new real frame it cost a full set of DLSS-G
// evaluates, and its slot - a few ms after the real one - superseded the
// generated frames of the real step. Nothing is queued, so the presenter
// keeps what it is showing (flip model: the last frame stays on screen). The
// export still runs, as it did for every frame, and the fence is the token
// the defer-tail contract needs from this call.
static constexpr int kFgHoldMs = 100;
static bool FgHold(VideoState &v, bool bypass)
{
    if (!BeginCommands()) { g_fg.failed = true; CloseFgResources(); return false; }
    ExportFgSource(v, bypass);
    const UINT64 fence = EndCommands();
    if (!WaitFenceValue(h.fence, fence, 30000, "fg-hold"))
    { g_fg.failed = true; CloseFgResources(); return false; }
    g_fg_present_fence = fence;
    SpoutBridgeSend();
    ++g_fg.held;
    return true;
}

static bool FgPresent(VideoState &v, ID3D12Resource *color, D3D12_RESOURCE_STATES state,
                      bool bypass)
{
    if (!FgRequested()) { StopFgPresentation(); return false; }
    if (!EnsureFg(v, color->GetDesc().Format))
    {
        // A refused multiplier stepped the ceiling down: this frame is a
        // retry, not a dead feature. Release what the failed attempt built and
        // let the next header rebuild at the lower step.
        if (g_fg_retry) { g_fg_retry = false; CloseFgResources(); return false; }
        g_fg.failed = true; CloseFgResources(); return false;
    }
    // The picture window is hidden (its target is minimised): nothing
    // presented into it reaches the screen, and a flip chain's hidden
    // presents are dropped silently - DXGI_STATUS_OCCLUDED never comes. A
    // slot queued every kFgHoldMs only stood the presenter in the
    // compositor's waitable (2 s timeouts) and in a copy wait on a chain
    // DWM was not retiring (H4). Hold instead: export and answer, queue
    // nothing; the first frame after the window is back presents again.
    if (g_present_revealed && !g_present_shown && !g_present_reshow)
        return FgHold(v, bypass);
    const auto now = std::chrono::steady_clock::now();
    // A frame that is not new is held - unless something else changed the
    // picture (a reset: the NR switch, the wipe, a stream reset), there is no
    // history yet, or the last slot is older than kFgHoldMs. That last case
    // is a plain real frame with nothing generated, so a still screen still
    // shows NR settling and a changed setting within a tenth of a second; it
    // can never cut into a slot's generated frames, which are all due within
    // the 50 ms interval clamp.
    const bool renewed = g_fg_source_fresh || g_fg_reset || !g_fg.history;
    if (!renewed && now - g_fg.last_slot < std::chrono::milliseconds(kFgHoldMs))
        return FgHold(v, bypass);
    // The interval is the source's: when the new picture was produced, not
    // when this loop reached it. The call time is the fallback where the
    // source has no clock (frames sent over the pipe).
    double interval = 0.016;
    if (g_fg.history && g_fg_source_fresh)
    {
        const double source = g_fg_source_seconds - g_fg.last_source;
        interval = g_fg_source_seconds > 0.0 && g_fg.last_source > 0.0 && source > 0.0
            ? source : std::chrono::duration<double>(now - g_fg.last).count();
    }
    const bool interpolate = g_fg.history && g_fg_source_fresh && !g_fg_reset && interval < 0.1;
    if (interpolate) interval = g_fg.cadence.Add(interval);
    else if (g_fg_source_fresh) g_fg.cadence.Reset();
    g_fg.last_slot = now;
    if (g_fg_source_fresh) { g_fg.last = now; g_fg.last_source = g_fg_source_seconds; }
    auto p = g_fg.params;
    p->Reset();
    NVSDK_NGX_DLSSG_Opt_Eval_Params opt = {};
    for (int i = 0; i < 4; ++i)
        opt.cameraViewToClip[i][i] = opt.clipToCameraView[i][i] = opt.clipToLensClip[i][i] =
        opt.clipToPrevClip[i][i] = opt.prevClipToClip[i][i] = 1.0f;
    // The unit of the motion field. The SDK header says "normalize to [-1,1]",
    // but the 310.9.16 runtime reads pixels of the motion texture: under 1/w a
    // 24 px step arrives as 0.02 px. FG Lite places its frames by these vectors
    // alone, so it repeated or cross-faded the real frames on either side and
    // no new position ever reached the screen (#203); at 1 they land at 1/4,
    // 1/2 and 3/4 of the step, with a reduced work size too.
    // The full preset measures motion itself, but only over a short reach: a
    // film's camera moves 100-250 px in one 24 fps step, and past ~80 px (of
    // 2560) it fell back to blurred double images. With real vectors the error
    // against the true in-between picture goes 8.6 -> 0.6 of 255 at 160 px and
    // 13.3 -> 1.4 at 240, and is the same on moderate real footage. The price
    // was an object crossing a still background slowly: 0.8 -> 1.5 at 12 px.
    opt.mvecScale[0] = opt.mvecScale[1] = 1.f;
    opt.cameraUp[1] = opt.cameraRight[0] = opt.cameraFwd[2] = 1;
    opt.cameraNear = 0.1f; opt.cameraFar = 1000; opt.cameraFOV = 1;
    opt.cameraAspectRatio = float(g_fg.w) / g_fg.height;
    opt.cameraMotionIncluded = opt.orthoProjection = opt.motionVectorsDilated = true;
    opt.colorBuffersHDR = g_fg.format == DXGI_FORMAT_R10G10B10A2_UNORM;
    opt.reset = !interpolate;
    // FG's own field where optical flow ran for this frame (nvofa.inl), the
    // network's otherwise. The vectors are in pixels of whichever it is.
    ID3D12Resource *motion = g_nvofa.fg_ready ? g_nvofa.fg_motion.get() : v.mv.tex;
    const auto motion_size = motion->GetDesc();
    opt.mvecsSubrectSize = {static_cast<unsigned>(motion_size.Width), motion_size.Height};
    opt.depthSubrectSize = {v.w, v.hgt};
    opt.backbufferSubrectSize = opt.outputInterpSubrectSize = {g_fg.w, g_fg.height};
    NVSDK_NGX_D3D12_DLSSG_Eval_Params ep = {};
    ep.pBackbuffer = color; ep.pMVecs = motion; ep.pDepth = g_fg.depth.tex;
    if (!BeginCommands()) { g_fg.failed = true; CloseFgResources(); return false; }
    const bool profile_fg = ProfileGpuBegin(PS_FG);
    bool allow_interpolation = true;
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, static_cast<unsigned long long>(g_fg.sequence + 1));
    opt.multiFrameCount = g_fg_count;
    for (unsigned index = 0; index < g_fg_count; ++index)
    {
        opt.multiFrameIndex = index + 1;
        ep.pOutputInterpFrame = g_fg.output[index].get();
        ep.pOutputDisableInterpolation = g_fg.disable.get();
        auto pre = Transition(color, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) h.list->ResourceBarrier(1, &pre);
        auto out_pre = Transition(g_fg.output[index].get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.list->ResourceBarrier(1, &out_pre);
        const auto result = NGX_D3D12_EVALUATE_DLSSG(h.list, g_fg.feature, p, &ep, &opt);
        if (g_fg_fault != 0)
        {
            AbortCommands();
            ReportFailure("fg-evaluate", "seh", static_cast<HRESULT>(g_fg_fault));
            Log("[fg] Evaluate raised 0x%08X (caught) - Frame Generation off", g_fg_fault);
            g_fg.failed = true;
            return false;
        }
        auto disable_pre = Transition(g_fg.disable.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &disable_pre);
        h.list->CopyBufferRegion(g_fg.disable_readback.get(), index * 4, g_fg.disable.get(), 0, 4);
        auto disable_post = Transition(g_fg.disable.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.list->ResourceBarrier(1, &disable_post);
        auto out_post = Transition(g_fg.output[index].get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &out_post);
        auto post = Transition(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, state);
        if (state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) h.list->ResourceBarrier(1, &post);
        if (NVSDK_NGX_FAILED(result))
        {
            if (profile_fg) ProfileGpuEnd(PS_FG);
            if (!ProfileWait(PS_FG, EndCommands(), 30000,
                                "fg-evaluate"))
            { g_fg.failed = true; return false; }
            // A refused multiplier is not a broken feature, and it used to be
            // treated as one: FG died at every count, including on a card that
            // runs 2x perfectly well. Step down; 2x is the floor, so a refusal
            // there does mean Frame Generation cannot run on this GPU. No
            // retry flag here: the create already succeeded, so the next frame
            // is an ordinary fresh build at the lower step and its own failure
            // must read as one.
            if (FgStepDown(result)) { CloseFgResources(); return false; }
            Log("[fg] Evaluate failed 0x%08X; falling back", result);
            g_fg.failed = true; CloseFgResources(); return false;
        }
    }
    if (profile_fg) ProfileGpuEnd(PS_FG);
    FgSlot *slot = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_fg.mutex);
        for (auto &s : g_fg.slots) if (s.state == 0) { slot = &s; break; }
        if (!slot) for (auto &s : g_fg.slots) if (s.state == 2) { slot = &s; break; }
        if (!slot)
        {
            // Starvation: every slot is mid-flight. The submitted work still
            // ends here - record its token, or PresentFrame hands the defer
            // contract a STALE g_fg_present_fence from an earlier frame and
            // the token-order guard kills the worker (the blink-out class).
            const UINT64 fence = EndCommands();
            if (!ProfileWait(PS_FG, fence, 30000, "fg-starvation"))
            { g_fg.failed = true; return false; }
            g_fg_present_fence = fence;
            return true;
        }
        slot->state = 1;
    }
    // The reserved slot is invisible to the presenter until the fence completes.
    // Hand it the generated textures and reuse its old buffers next frame.
    for (unsigned i = 0; i < g_fg_count; ++i)
        std::swap(g_fg.output[i], slot->interpolated[i]);
    {
        auto source = color;
        auto destination = slot->real.get();
        const auto rest = state;
        D3D12_RESOURCE_BARRIER before[] = {
            Transition(source, rest, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(destination, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
        h.list->ResourceBarrier(2, before);
        h.list->CopyResource(destination, source);
        D3D12_RESOURCE_BARRIER after[] = {
            Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, rest),
            Transition(destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE)};
        h.list->ResourceBarrier(2, after);
    }
    // Interface protection (v2.6.0): where the client found a still interface
    // over a moving picture - a HUD, subtitles, a score - the generated frames
    // show the real frame's pixels. DLSS-G warps text with the motion around
    // it, and a still label has no motion of its own to follow. Copied before
    // the lens and the badge, so both go on the protected frame as on any.
    if (g_ui_rects.count > 0)
    {
        const auto desc = slot->real->GetDesc();
        const UINT fw = static_cast<UINT>(desc.Width), fh = desc.Height;
        for (unsigned i = 0; i < g_fg_count; ++i)
        {
            ID3D12Resource *gen = slot->interpolated[i].get();
            auto to_dst = Transition(gen, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            h.list->ResourceBarrier(1, &to_dst);
            D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
            dl.pResource = gen; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.pResource = slot->real.get(); sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            for (uint32_t r = 0; r < g_ui_rects.count; ++r)
            {
                const auto &q = g_ui_rects.rects[r];
                const UINT x0 = static_cast<UINT>(static_cast<uint64_t>(q[0]) * fw / 65535u);
                const UINT y0 = static_cast<UINT>(static_cast<uint64_t>(q[1]) * fh / 65535u);
                const UINT x1 = (std::min)(fw, x0 + static_cast<UINT>(static_cast<uint64_t>(q[2]) * fw / 65535u));
                const UINT y1 = (std::min)(fh, y0 + static_cast<UINT>(static_cast<uint64_t>(q[3]) * fh / 65535u));
                if (x1 <= x0 || y1 <= y0) continue;
                D3D12_BOX box = {x0, y0, 0, x1, y1, 1};
                h.list->CopyTextureRegion(&dl, x0, y0, 0, &sl, &box);
            }
            auto back = Transition(gen, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            h.list->ResourceBarrier(1, &back);
        }
    }
    // The fisheye lens goes on what the presenter shows - the real frame and
    // each generated one, all resting in COPY_SOURCE - never on what DLSS-G
    // interpolated from: its motion field is the rectilinear picture's.
    LensInPlace(h.list, slot->real.get());
    for (unsigned i = 0; i < g_fg_count; ++i) LensInPlace(h.list, slot->interpolated[i].get());
    // And the rate badge, on every frame shown - nothing exports these.
    BadgeInPlace(h.list, slot->real.get());
    for (unsigned i = 0; i < g_fg_count; ++i) BadgeInPlace(h.list, slot->interpolated[i].get());
    ExportFgSource(v, bypass);
    const UINT64 fg_fence = EndCommands();
    // The early reply (FRAME_FLAG_EARLY_REPLY), as on the NR-only path: the
    // network and DLSS-G are on the queue, nothing the client does next can
    // touch this frame (its next message is read only after the frame is
    // handed to the presenter), so the client's own work overlaps the GPU
    // instead of following it. It was never sent on this path.
    if (fg_fence != 0) SendEarlyReply();
    if (!ProfileWait(PS_FG, fg_fence, 30000, "fg-evaluate"))
    { g_fg.failed = true; CloseFgResources(); return false; }
    g_fg_present_fence = fg_fence;
    BYTE *disabled = nullptr;
    D3D12_RANGE read = {0, g_fg_count * 4}, written = {0, 0};
    if (SUCCEEDED(g_fg.disable_readback->Map(0, &read, reinterpret_cast<void **>(&disabled))))
    {
        for (unsigned i = 0; i < g_fg_count; ++i)
            allow_interpolation = allow_interpolation && disabled[i * 4] == 0;
        g_fg.disable_readback->Unmap(0, &written);
    }
    else allow_interpolation = false;
    FgDump(color, state, 0);
    for (unsigned i = 0; i < g_fg_count; ++i) FgDump(slot->interpolated[i].get(), D3D12_RESOURCE_STATE_COPY_SOURCE, i + 1);
    SpoutBridgeSend();
    {
        std::lock_guard<std::mutex> lock(g_fg.mutex);
        slot->sequence = ++g_fg.sequence;
        slot->count = g_fg_count;
        slot->interpolate = interpolate && allow_interpolation;
        slot->interval = std::clamp(interval, ns_fg_pace::kMinGap, ns_fg_pace::kMaxGap);
        slot->arrival = FgNow();
        slot->state = 2;
    }
    g_fg.history = true;
    g_fg.wake.notify_one();
    SetEvent(g_fg.slot_event);
    return true;
}

// Explicit UI settings ride in each frame header, so toggling does not restart NR.
static void ConfigureFgFrame(uint32_t flags)
{
    if (!(flags & 0x800)) return; // older clients may still use NS_FRAMEGEN
    const int enabled = (flags & 0x100) != 0;
    // The multiplier minus two in bits 9-10, its third bit in bit 15 (#163).
    const unsigned step = ((flags >> 9) & 3u) | ((flags & 0x8000u) ? 4u : 0u);
    const unsigned requested = std::min(kFgMaxGenerated, step + 1u);
    // A step the runtime already refused is not offered again in this FG
    // session: the request is clamped to the last one that worked. Switching
    // FG off and on arms the user's choice again, so a newer stock provider
    // (BYO folder) or a driver update can lift the ceiling without a restart.
    const unsigned count = std::min(requested, g_fg_count_limit);
    const bool lite = (flags & FRAME_FLAG_FG_LITE) != 0;
    if (g_fg_ui_enabled == enabled && g_fg_count == count && g_fg_lite == lite) return;
    CloseFgResources();
    // A fresh switch-on is a fresh attempt: the ceiling goes back to the DLSS 4.5
    // maximum and the user's own choice is asked for again. A step this card
    // refused earlier is worth exactly one retry after a provider or driver
    // update, and those do not restart the program.
    if (enabled && g_fg_ui_enabled == 0) g_fg_count_limit = kFgMaxGenerated;
    g_fg_retry = false;
    g_fg_ui_enabled = enabled;
    g_fg_count = count;
    g_fg_lite = lite;
    g_fg.failed = false;
    Log("[fg] UI: %s, %ux%s%s", enabled ? "on" : "off", count + 1,
        lite ? ", lite" : "",
        count < requested ? " (capped by the runtime ceiling)" : "");
}
