// nvngx.dll - NeuralScreen's worker: the process that runs NVIDIA's neural
// pass (DLSS NR, feature 18) and everything that has to live next to it.
//
// The client (main.py) starts it with --live and talks to it over stdin and
// stdout in a binary protocol - the *_MAGIC constants below, with every struct
// pinned against its Python format by tests/test_protocol_sizes.py. The worker
// captures the desktop or one window (Desktop Duplication, Windows.Graphics.
// Capture), runs the network, presents the result in its own overlay window,
// and on request generates frames (DLSS-G), estimates motion (NVOFA),
// publishes over Spout2 and records on the GPU (gpu_recorder.cpp). It carries
// the name nvngx.dll because the NR runtime serves only callers whose module
// path does.
//
//   nvngx.dll --live   the client's worker; the only mode the app starts
//   nvngx.dll --video  the same protocol with a bounded frame count
//   nvngx.dll --test   self-test: synthetic frames, no client
//   nvngx.dll <pid>    the original DLSS5-Feeder mode: serve a 32-bit game's
//                      frames over the feed pipe (src/feed_ipc.h)
//
// In the protocol modes the log goes to stderr, where the client files it into
// NeuralScreen.log; otherwise to dlss5-feed-host.log next to the binary.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dwmapi.h>
// Windows Graphics Capture - the per-window input (WGCW). C++/WinRT needs
// C++17, which is why build-host.bat carries /std:c++17.
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>   // IDXGIOutput6: the captured display's colour space (HDR)
#include <d3dcompiler.h>
#include "spout_bridge.h"
#include "gpu_recorder.h"
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>   // strtoull: the panel's handle out of the environment
#include <tlhelp32.h>   // the parent process: whose panel to look for
#include <cstring>
#include <algorithm>
#include <cmath>
#include <emmintrin.h>
#include "scene_cut.h"   // the scene-cut rule, shared with app/scene_cut.py
#include <fcntl.h>
#include <io.h>
#include <string>
#include <vector>
#include <winver.h>
#pragma comment(lib, "version.lib")
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include "hdr_display.h"
#include "fg_pace.h"
#include "hdr_shaders.h"
#include "dll_trust.h"
#include "present_follow.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "../src/feed_ipc.h"

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

static char g_log_path[MAX_PATH];
static bool g_video_mode = false;    // stdin/stdout are a binary frame protocol in this mode

static void Log(const char *fmt, ...);
// Set around the repeated reopen of a lost capture source (RetryLostCapture):
// a lock screen can last hours, and every attempt would write the same five
// lines of output and format detail. Only the frame thread sets it.
static bool g_log_quiet = false;

static void Log(const char *fmt, ...)
{
    if (g_log_quiet) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(line, sizeof(line), _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    FILE *console = g_video_mode ? stderr : stdout;
    fprintf(console, "%02u:%02u:%02u.%03u  %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
    fflush(console);
    FILE *f = nullptr;
    if (!g_video_mode && fopen_s(&f, g_log_path, "a") == 0 && f != nullptr)
    {
        fprintf(f, "%02u:%02u:%02u.%03u  %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        fclose(f);
    }
}

static const char *NgxResultName(NVSDK_NGX_Result r)
{
    switch (static_cast<unsigned>(r))
    {
    case 0x1:        return "Success";
    case 0xBAD00000: return "Fail";
    case 0xBAD00001: return "FeatureNotSupported";
    // What the feature library answers when the call did not leave a module
    // whose path contains "nvngx.dll" - the commonest way for a broken
    // install to fail, and it used to print as "?".
    case 0xBAD00002: return "PlatformError";
    case 0xBAD00003: return "FeatureAlreadyExists";
    case 0xBAD00004: return "FeatureNotFound";
    case 0xBAD00005: return "InvalidParameter";
    case 0xBAD00006: return "ScratchBufferTooSmall";
    case 0xBAD00007: return "NotInitialized";
    case 0xBAD00008: return "UnsupportedInputFormat";
    case 0xBAD00009: return "RWFlagMissing";
    case 0xBAD0000A: return "MissingInput";
    case 0xBAD0000B: return "UnableToInitializeFeature";
    // The values in nvsdk_ngx_defs.h are DECIMAL, so `Fail | 12` is 0x0C,
    // not 0x12 - the two were conflated once and the log named both as "?".
    // 0x0C is the one a user with an older driver hits on the feature
    // requirements query (raycornea's log), 0x12 is NotImplemented.
    case 0xBAD0000C: return "OutOfDate";
    case 0xBAD0000D: return "OutOfGPUMemory";
    case 0xBAD0000E: return "UnsupportedFormat";
    case 0xBAD0000F: return "UnableToWriteToAppDataPath";
    case 0xBAD00010: return "UnsupportedParameter";
    case 0xBAD00011: return "Denied";
    case 0xBAD00012: return "NotImplemented";
    default:         return "?";
    }
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct Host
{
    HWND                       hwnd;
    ID3D12Device              *dev;
    ID3D12CommandQueue        *queue;      // NGX work
    ID3D12GraphicsCommandList *list;
    static const int           kFrames = 3;
    ID3D12CommandAllocator    *alloc[kFrames];
    UINT64                     alloc_fence[kFrames];
    int                        frame_slot;
    ID3D12Fence               *fence;      // internal (allocator ring)
    HANDLE                     fence_event;
    UINT64                     fence_value;

    // cross-process
    ID3D12Fence *fence_in;   // game signals, host waits
    ID3D12Fence *fence_out;  // host signals, game waits

    bool                 ngx_inited;
    NVSDK_NGX_Parameter *params;
    NVSDK_NGX_Handle    *feature;

    ID3D12Resource *tex[FEED_SLOTS];
    UINT            width, height;
    DXGI_FORMAT     color_fmt, output_fmt;
};

static Host h;

using PFN_NR_InitExt = NVSDK_NGX_Result (NVSDK_CONV *)(unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version, const NVSDK_NGX_Parameter *);
using PFN_NR_Create = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
using PFN_NR_Evaluate = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
using PFN_NR_Release = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Handle *);
static HMODULE g_nr_module;
static PFN_NR_InitExt g_nr_init_ext;
static PFN_NR_Create g_nr_create;
static PFN_NR_Evaluate g_nr_evaluate;
static PFN_NR_Release g_nr_release;
static uint32_t g_create_result;
static uint32_t g_eval_count;
static uint32_t g_feature_eval_attempts;


// ---------------------------------------------------------------------------
// GPU architecture spoof for feature 18 (NS_ARCH_SPOOF=0 to disable)
//
// nvngx_dlssnr.dll refuses to create the feature on anything older than
// Blackwell: inside it there is a check with the message
// "DLSSNR: Unsupported GPU architecture 0x%x, minimum required 0x%x".
// Yet the compiled kernels in it cover Turing (sm_75), Ampere (sm_86), Ada
// (sm_89) and Blackwell (sm_120) -- across all fifteen fatbins, with no gaps.
// So the refusal is policy, not missing code.
//
// The library learns the architecture through nvapi: it loads nvapi64.dll,
// takes its single export nvapi_QueryInterface and asks for the id
// NvAPI_GPU_GetArchInfo. Replacing nvapi64.dll with our own copy next to the
// worker is useless: the D3D12 driver loads the real one from System32 first
// and the name is already taken (checked against the process module list).
// So we patch in the memory of our own process instead.
//
// The patch is installed with the bytes preserved: before calling the real
// function the prologue is restored and put back afterwards. That way no
// trampoline is needed (it would require decoding instruction lengths) and
// any GPU handle is served by the real code rather than by our guesses.
//
// Nothing in the NVIDIA files is modified: the edit lives only in memory.
// Enabled by default (NS_ARCH_SPOOF=0 to disable); on Blackwell it does
// nothing at all.
// ---------------------------------------------------------------------------
static constexpr unsigned NVAPI_ID_INITIALIZE = 0x0150E828u;
static constexpr unsigned NVAPI_ID_ENUM_GPUS  = 0xE5AC921Fu;
static constexpr unsigned NVAPI_ID_GET_ARCH   = 0xD8265D24u;

static constexpr unsigned NV_ARCH_TURING    = 0x160u;
static constexpr unsigned NV_ARCH_AMPERE    = 0x170u;
static constexpr unsigned NV_ARCH_HOPPER    = 0x180u;
static constexpr unsigned NV_ARCH_ADA       = 0x190u;
// The spoof target. This is NOT the NVAPI name table (Turing 0x160, Ampere
// 0x170, Ada 0x190, Blackwell GB1XX 0x1A0 / GB2XX 0x1B0 - see gpuinfo.py) -
// it is the value the feature DLL is willing to accept. The leaked runtimes
// (dcc0dc24 and the 310.8.SF family) refuse feature 18 below 0x1B0, which
// is why v1.4.1+ (spoof 0x1A0, from commit 7e186fb) regressed RTX 30/40
// while v1.3.0 (spoof 0x1B0) worked on every generation. Keep it 0x1B0.
static constexpr unsigned NV_ARCH_BLACKWELL = 0x1B0u;

struct NvArchInfo
{
    unsigned version, architecture, implementation, revision;
};

using PFN_NvQueryInterface = void *(__cdecl *)(unsigned);
using PFN_NvGetArchInfo = int (__cdecl *)(void *, NvArchInfo *);

// The answers are cached at startup, before the patch is installed: the GPU
// architecture does not change while the process runs, and the cache removes
// the very cause of the race - the hook no longer needs to lift the prologue
// to call the real function.
static const int         kArchMaxGpus = 64;
static void             *g_arch_handles[kArchMaxGpus];
static NvArchInfo        g_arch_cache[kArchMaxGpus];
static int               g_arch_count;
static bool              g_arch_patched;
static unsigned          g_arch_real_group;   // what it actually was

static int __cdecl ArchInfoHook(void *gpu, NvArchInfo *info);

static bool WriteCode(void *at, const void *src, size_t bytes)
{
    DWORD old = 0;
    if (!VirtualProtect(at, bytes, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, src, bytes);
    DWORD tmp = 0;
    VirtualProtect(at, bytes, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), at, bytes);
    return true;
}

// mov rax, imm64 ; jmp rax
static void *g_arch_target;

static bool ArchApplyPatch()
{
    BYTE code[12] = { 0x48, 0xB8 };
    void *dst = reinterpret_cast<void *>(&ArchInfoHook);
    memcpy(code + 2, &dst, sizeof(dst));
    code[10] = 0xFF; code[11] = 0xE0;
    if (!WriteCode(g_arch_target, code, sizeof(code)))
        return false;
    g_arch_patched = true;
    return true;
}

static int __cdecl ArchInfoHook(void *gpu, NvArchInfo *info)
{
    if (info == nullptr) return -1;              // NVAPI_ERROR
    const unsigned want = info->version;
    // Find the handle in the cache; an unknown handle gets the primary
    // card's answer - it is almost always the same GPU reached through
    // another API path (NvAPI_GPU_GetHandleFromDXGI etc.), and an honest
    // error here would kill CreateFeature for no reason.
    int idx = -1;
    for (int i = 0; i < g_arch_count; ++i)
        if (g_arch_handles[i] == gpu) { idx = i; break; }
    if (idx < 0) idx = 0;
    // Keep the structure version the caller asked for: V1 and V2 differ
    // only in that field, the size is the same.
    *info = g_arch_cache[idx];
    info->version = want;
    // Spoof ONLY the primary card (idx 0): on multi-GPU machines the
    // secondary NVIDIA card (and any non-NVIDIA iGPU reached through other
    // APIs) must keep its real architecture, or NGX may try to create the
    // feature on the wrong adapter.
    const unsigned group = info->architecture & 0xFFFFFFF0u;
    if (idx == 0 && (group == NV_ARCH_TURING || group == NV_ARCH_AMPERE
        || group == NV_ARCH_ADA))
    {
        // Lie consistently: implementation/revision were taken from a
        // live RTX 5070 Ti - the check may look at more than the group.
        info->architecture   = NV_ARCH_BLACKWELL;
        info->implementation = 0x3u;
        info->revision       = 0xA1u;
    }
    return 0;                                     // NVAPI_OK
}

static bool ArchSpoofRequested()
{
    // On by default: on Blackwell the hook disables itself, and on older
    // cards it is the only way to get feature 18. NS_ARCH_SPOOF=0 turns it
    // off explicitly.
    char buf[8] = {};
    const DWORD got = GetEnvironmentVariableA("NS_ARCH_SPOOF", buf, sizeof(buf));
    if (got > 0 && got < sizeof(buf) && buf[0] == '0') return false;
    return true;
}

// Returns: 0 - not needed, 1 - installed, -1 - failed.
static int SetupArchSpoof()
{
    if (!ArchSpoofRequested()) return 0;
    // System32 only, like nvofapi64.dll: a bare name searches the worker's
    // own (user-writable) directory first. d3d12/dxgi are imported, so they
    // are already mapped by the time anything asks for them by name.
    HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (nvapi == nullptr)
    { Log("[arch] nvapi64.dll did not load, err=%lu", GetLastError()); return -1; }
    auto qi = reinterpret_cast<PFN_NvQueryInterface>(
        GetProcAddress(nvapi, "nvapi_QueryInterface"));
    if (qi == nullptr) { Log("[arch] no nvapi_QueryInterface"); return -1; }

    auto init = reinterpret_cast<int (__cdecl *)()>(qi(NVAPI_ID_INITIALIZE));
    auto enum_gpus = reinterpret_cast<int (__cdecl *)(void **, unsigned *)>(
        qi(NVAPI_ID_ENUM_GPUS));
    auto get_arch = reinterpret_cast<PFN_NvGetArchInfo>(qi(NVAPI_ID_GET_ARCH));
    if (init == nullptr || enum_gpus == nullptr || get_arch == nullptr)
    { Log("[arch] the nvapi functions did not resolve by id"); return -1; }
    if (init() != 0) { Log("[arch] NvAPI_Initialize failed"); return -1; }

    void *handles[kArchMaxGpus] = {};
    unsigned count = 0;
    if (enum_gpus(handles, &count) != 0 || count == 0)
    { Log("[arch] could not get the GPU list"); return -1; }
    if (count > static_cast<unsigned>(kArchMaxGpus)) count = kArchMaxGpus;

    // Take the answers for ALL cards before the patch: afterwards the real
    // function cannot be called, and the hook must answer for any handle.
    g_arch_count = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        NvArchInfo one = {};
        one.version = static_cast<unsigned>(sizeof(NvArchInfo)) | (2u << 16);
        if (get_arch(handles[i], &one) != 0)
        {
            one.version = static_cast<unsigned>(sizeof(NvArchInfo)) | (1u << 16);
            if (get_arch(handles[i], &one) != 0) continue;
        }
        g_arch_handles[g_arch_count] = handles[i];
        g_arch_cache[g_arch_count] = one;
        ++g_arch_count;
    }
    if (g_arch_count == 0)
    { Log("[arch] GetArchInfo answered for no card at all"); return -1; }

    const NvArchInfo info = g_arch_cache[0];
    g_arch_real_group = info.architecture & 0xFFFFFFF0u;
    // NS_ARCH_FORCE=1 installs the patch even where it is not needed. It is
    // there for testing: on Blackwell the hook is otherwise never executed and
    // there would be no way to confirm it answers at all. On such a card no
    // spoofing happens - the hook returns the cached real values.
    char force[8] = {};
    const DWORD force_got = GetEnvironmentVariableA("NS_ARCH_FORCE", force,
                                                    sizeof(force));
    const bool forced = force_got > 0 && force_got < sizeof(force)
                        && force[0] == '1';
    if (g_arch_real_group >= NV_ARCH_BLACKWELL && !forced)
    {
        Log("[arch] architecture 0x%X is supported anyway - no spoof needed",
            info.architecture);
        return 0;
    }

    g_arch_target = reinterpret_cast<void *>(get_arch);
    if (!ArchApplyPatch())
    { Log("[arch] could not install the patch, err=%lu", GetLastError()); return -1; }
    Log("[arch] patch installed: %d cards cached, architecture 0x%X%s",
        g_arch_count, info.architecture,
        forced ? " (NS_ARCH_FORCE=1, no spoofing)"
               : " (spoofed to the DLL's accepted value)");
    return 1;
}

// Point the four NGX pointers at our forwarder instead of at the feature
// library itself.
//
// nvngx_dlssnr.dll decides whether to serve a call by the path of the module
// the call returns to: it must contain the substring "nvngx.dll". The process
// name is not looked at - measured, see native/ns_forwarder.cpp. That is the
// only reason this executable is named nvngx.dll today, and routing the calls
// through a module that carries the substring in its own file name removes it.
//
// On failure this returns false and the caller falls back to the direct path,
// which works only while the executable itself is named nvngx.dll. The reason
// always goes to the log - a missing forwarder must not look like "Neural
// Rendering is not supported on this card".
static bool LoadNrForwarder(const wchar_t *dll_name)
{
    // NS_FORWARDER=<path> points at a different module. It exists for the
    // test that proves the rule: the same binary copied to a name without the
    // substring must be refused. Without a way to aim the worker at that copy
    // the rule could only be asserted in a comment.
    wchar_t path[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"NS_FORWARDER", path, MAX_PATH) == 0
        || wcscmp(path, L"1") == 0)   // NS_FORWARDER=1: the shipped module
    {
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (wchar_t *s = wcsrchr(path, L'\\')) *(s + 1) = L'\0';
        wcsncat_s(path, L"nvngx.dll_ns-forwarder.dll", _TRUNCATE);
    }

    const HMODULE fwd = LoadLibraryW(path);
    if (fwd == nullptr)
    { Log("[pure] forwarder %ls did not load, err=%lu", path, GetLastError()); return false; }

    const auto load = reinterpret_cast<int (*)(const wchar_t *)>(GetProcAddress(fwd, "NsFwdLoad"));
    const auto where = reinterpret_cast<void (*)(wchar_t *, unsigned int)>(GetProcAddress(fwd, "NsFwdPath"));
    const auto init_ext = reinterpret_cast<PFN_NR_InitExt>(GetProcAddress(fwd, "NsFwdInitExt"));
    const auto create = reinterpret_cast<PFN_NR_Create>(GetProcAddress(fwd, "NsFwdCreate"));
    const auto evaluate = reinterpret_cast<PFN_NR_Evaluate>(GetProcAddress(fwd, "NsFwdEvaluate"));
    const auto release = reinterpret_cast<PFN_NR_Release>(GetProcAddress(fwd, "NsFwdRelease"));
    if (load == nullptr || init_ext == nullptr || create == nullptr
        || evaluate == nullptr || release == nullptr)
    { Log("[pure] the forwarder is missing exports - is it an old build?"); return false; }

    const int lr = load(dll_name);
    if (lr != 0)
    { Log("[pure] the forwarder could not load %ls (%d)", dll_name, lr); return false; }

    g_nr_module = fwd;
    g_nr_init_ext = init_ext;
    g_nr_create = create;
    g_nr_evaluate = evaluate;
    g_nr_release = release;

    wchar_t actual[MAX_PATH] = {};
    if (where != nullptr) where(actual, MAX_PATH);
    Log("[pure] NGX calls go through %ls", actual[0] != L'\0' ? actual : path);
    return true;
}

static UINT NrPresetHint();   // below, with the feature's creation

// Which NR runtime this worker runs and which model it asks for, once per
// load: the runtimes differ in cost by up to 2x (310.9.16 added preset B, a
// smaller and faster model, and made it the default; preset A is 310.8's
// model, and 310.8 itself has one model and ignores the hint), so a log
// without the version cannot be compared with another. The file is BYO and
// its version resource is the only name it carries.
static void LogNrRuntime(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    const unsigned long long bytes = GetFileAttributesExW(path, GetFileExInfoStandard, &fa)
        ? (static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow : 0ull;
    const UINT hint = NrPresetHint();
    const char *preset = hint == 0 ? "the runtime's default" : hint == 1 ? "A" : hint == 2 ? "B" : "other";
    DWORD unused = 0;
    const DWORD n = GetFileVersionInfoSizeW(path, &unused);
    std::vector<BYTE> info(n ? n : 1);
    VS_FIXEDFILEINFO *fi = nullptr;
    UINT len = 0;
    if (n && GetFileVersionInfoW(path, 0, n, info.data()) &&
        VerQueryValueW(info.data(), L"\\", reinterpret_cast<void **>(&fi), &len) && fi)
        Log("[pure] NR runtime %u.%u.%u.%u (%llu bytes), preset hint %u (%s)",
            HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
            HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS), bytes, hint, preset);
    else
        Log("[pure] NR runtime: no version resource (%llu bytes), preset hint %u (%s)",
            bytes, hint, preset);
}

static bool InitDirectNr(const wchar_t *data_path)
{
    // Before the NVIDIA library is loaded: it asks for the architecture when
    // creating the feature, but we patch the prologue in advance, while none
    // of its threads exist in the process yet.
    SetupArchSpoof();
    // NS_NGX_CORE=<path to the driver's nvngx.dll>: load NGX Core before the
    // feature DLL.
    //
    // Historical: this experiment asked whether preloading the real NGX core
    // would let a differently named process through, on the suspicion that the
    // feature library only wanted a module called nvngx.dll to be PRESENT. It
    // never worked, and now we know why - the library wants the module that
    // CALLS it, not one that happens to be loaded. See LoadNrForwarder above;
    // the flag is kept because the preload costs nothing and the core is worth
    // having loaded first.
    wchar_t core[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"NS_NGX_CORE", core, MAX_PATH) > 0)
    {
        const HMODULE m = LoadLibraryW(core);
        Log("[pure] NGX core preload -> %s (err=%lu)",
            m != nullptr ? "loaded" : "FAILED", m != nullptr ? 0UL : GetLastError());
    }
    // NS_NGX_VIA_CORE=1: create and evaluate feature 18 through NGX Core
    // instead of calling the feature DLL directly.
    //
    // This was the other way out of the naming constraint, back when the
    // constraint looked like it was on the process. It is not needed for that
    // any more - the forwarder answers it - and creating feature 18 through
    // the core fails anyway (FAIL_UnableToInitializeFeature, every time). Kept
    // as a switch because the comparison is occasionally useful.
    char via[8] = {};
    const DWORD via_got = GetEnvironmentVariableA("NS_NGX_VIA_CORE", via, sizeof(via));
    if (via_got > 0 && via_got < sizeof(via) && via[0] == '1')
    {
        // The SDK declares the parameter block non-const where our pointers
        // take it const; the call itself is identical.
        g_nr_create = reinterpret_cast<PFN_NR_Create>(&NVSDK_NGX_D3D12_CreateFeature);
        g_nr_evaluate = reinterpret_cast<PFN_NR_Evaluate>(&NVSDK_NGX_D3D12_EvaluateFeature);
        g_nr_release = reinterpret_cast<PFN_NR_Release>(&NVSDK_NGX_D3D12_ReleaseFeature);
        Log("[pure] NS_NGX_VIA_CORE=1: feature 18 goes through NGX Core");
        return true;
    }
    // NS_NR_DLL=<path>: load a different runtime build without rebuilding
    // the worker (the swappable-runtime pattern from RHI's
    // dlss_manifest.json). The path is relative to the worker's directory
    // or absolute; the default is the bundled nvngx_dlssnr.dll.
    wchar_t dll_path[MAX_PATH] = {};
    // The bundled copy by its full path, next to the worker. By bare name,
    // a native\ folder without it sent LoadLibrary on through the system
    // folders and PATH - and loaded whichever nvngx_dlssnr.dll it met first.
    wchar_t bundled[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, bundled, MAX_PATH);
    if (auto slash = wcsrchr(bundled, L'\\')) *(slash + 1) = 0;
    wcscat_s(bundled, L"nvngx_dlssnr.dll");
    const wchar_t *dll_name = bundled;
    if (GetEnvironmentVariableW(L"NS_NR_DLL", dll_path, MAX_PATH) > 0)
    {
        // Through the same gate as the BYO folder. The value comes from the
        // `nr_dll` config key, which sits in a folder as writable as
        // native\libraries\ - so it used to be a way around the signature
        // check, and one that survived every update. A relative path is the
        // worker's directory's, as documented, not the process's current one.
        wchar_t full[MAX_PATH] = {};
        const bool absolute = (dll_path[0] != L'\0' && dll_path[1] == L':')
                              || (dll_path[0] == L'\\' && dll_path[1] == L'\\');
        if (absolute)
            wcscpy_s(full, dll_path);
        else
        {
            GetModuleFileNameW(nullptr, full, MAX_PATH);
            if (auto slash = wcsrchr(full, L'\\')) *(slash + 1) = 0;
            wcscat_s(full, dll_path);
        }
        if (NsGateByoDll(full, "NS_NR_DLL"))
        {
            wcscpy_s(dll_path, full);
            dll_name = dll_path;
            Log("[pure] NS_NR_DLL=%ls (verified)", dll_name);
        }
        else
            Log("[pure] NS_NR_DLL refused: %ls is missing or not a NVIDIA-signed "
                "runtime - using the bundled copy", full);
    }
    else
    {
        // The BYO library folder wins over the bundled copy: native\libraries\
        // is where users drop their own runtime build (see libraries/README).
        // A writable directory next to an executable - the file is verified
        // (NVIDIA signature, machine-root chain, product name) before it is
        // mapped, and held open so the verified bytes are the mapped ones.
        wchar_t worker_dir[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, worker_dir, MAX_PATH);
        if (auto slash = wcsrchr(worker_dir, L'\\')) *(slash + 1) = 0;
        wchar_t candidate[MAX_PATH] = {};
        wcscpy_s(candidate, worker_dir);
        wcscat_s(candidate, L"libraries\\nvngx_dlssnr.dll");
        // NS_NR_NO_BYO=1: the client found that the BYO runtime does not run
        // on this card (#175: the official 310.9.16 refuses the create on an
        // RTX 3060 Ti) and asks for the bundled one instead.
        char no_byo[4] = {};
        const bool skip_byo = GetEnvironmentVariableA("NS_NR_NO_BYO", no_byo, sizeof(no_byo)) > 0
                              && no_byo[0] == '1';
        if (skip_byo && GetFileAttributesW(candidate) != INVALID_FILE_ATTRIBUTES)
            Log("[pure] native\\libraries\\nvngx_dlssnr.dll skipped: it did not run on "
                "this card - the bundled runtime");
        if (!skip_byo && GetFileAttributesW(candidate) != INVALID_FILE_ATTRIBUTES)
        {
            if (!NsGateByoDll(candidate, "nvngx_dlssnr.dll"))
            {
                Log("[pure] BYO refused: nvngx_dlssnr.dll is not a "
                    "NVIDIA-signed runtime - falling back to the bundled "
                    "copy (%ls)", candidate);
            }
            else
            {
                // Copied into the function's own buffer, as the NS_NR_DLL
                // branch does: `candidate` ends with this block, and the
                // load below runs after it.
                wcscpy_s(dll_path, candidate);
                dll_name = dll_path;
                Log("[pure] NR runtime from native\\libraries\\ (BYO, verified)");
            }
        }
    }
    LogNrRuntime(dll_name);
    // The calls leave this executable by default (R8): the feature library
    // serves a caller whose module path contains "nvngx.dll" - and the
    // worker's own path native\nvngx.dll does. Measured on a 5070 Ti:
    // Init_Ext, CreateFeature(18) and hours of evaluate from the exe all
    // return Success with zero restarts; the forwarder existed for a
    // constraint our executable never had. NS_FORWARDER=1 brings the old
    // forwarding layer back as an escape hatch on a machine that refuses
    // the direct calls for some reason of its own.
    // NS_FORWARDER is set to either "1" (the shipped module) or a path -
    // any value asks for the forwarding layer; unset means direct.
    const DWORD fwd_got = GetEnvironmentVariableA("NS_FORWARDER", nullptr, 0);
    const bool asked_fwd = fwd_got > 0;
    // Direct unless the old layer is explicitly asked for - and the
    // forwarder stays as the fallback when the direct path fails to load
    // the runtime for some reason of its own.
    const bool direct = !asked_fwd || !LoadNrForwarder(dll_name);
    if (direct)
    {
        if (!asked_fwd)
            Log("[pure] NGX calls leave the worker itself (the module path "
                "carries nvngx.dll)");
        g_nr_module = LoadLibraryW(dll_name);
        if (!g_nr_module) { Log("[pure] LoadLibrary(%ls) failed %lu", dll_name, GetLastError()); return false; }
        g_nr_init_ext = reinterpret_cast<PFN_NR_InitExt>(GetProcAddress(g_nr_module, "NVSDK_NGX_D3D12_Init_Ext"));
        g_nr_create = reinterpret_cast<PFN_NR_Create>(GetProcAddress(g_nr_module, "NVSDK_NGX_D3D12_CreateFeature"));
        g_nr_evaluate = reinterpret_cast<PFN_NR_Evaluate>(GetProcAddress(g_nr_module, "NVSDK_NGX_D3D12_EvaluateFeature"));
        g_nr_release = reinterpret_cast<PFN_NR_Release>(GetProcAddress(g_nr_module, "NVSDK_NGX_D3D12_ReleaseFeature"));
        if (!g_nr_init_ext || !g_nr_create || !g_nr_evaluate || !g_nr_release)
        { Log("[pure] missing direct exports in nvngx_dlssnr.dll: Init_Ext=%s Create=%s Evaluate=%s Release=%s (GetLastError=%lu)",
             g_nr_init_ext ? "ok" : "MISSING", g_nr_create ? "ok" : "MISSING",
             g_nr_evaluate ? "ok" : "MISSING", g_nr_release ? "ok" : "MISSING",
             GetLastError()); return false; }
    }
    const auto r = g_nr_init_ext(0x1000000ULL, data_path, h.dev, NVSDK_NGX_Version_API, h.params);
    Log("[pure] DLSSNR Init_Ext (%s) -> 0x%08X (%s)",
        direct ? "from the worker" : "through the forwarder", r, NgxResultName(r));
    return NVSDK_NGX_SUCCEED(r);
}

// ---------------------------------------------------------------------------
// Command submission (allocator ring), same shape as the add-on
// ---------------------------------------------------------------------------

static void LogDeviceRemoved(const char *where, HRESULT known_reason = S_OK); // defined below BeginCommands
static bool WaitFenceValue(ID3D12Fence *f, UINT64 v, DWORD ms,
                           const char *where = "gpu-fence", bool fatal = true); // defined below
static bool PhaseEnabled();
static double PhaseNow();
static LARGE_INTEGER g_qpf;
static void AbortCommands();
// Once a submitted GPU operation can no longer be proven complete, no code is
// allowed to submit more work, write a success reply, or release resources that
// may still be referenced by the queue. The process exits and lets Windows tear
// the device down as one unit. Atomic because the FG presenter can discover the
// same failure on its own thread.
static std::atomic<bool> g_submission_failed{false};
static std::atomic<bool> g_failure_reported{false};
static std::atomic<bool> g_device_removed_logged{false};

// Deterministic, one-shot failure injection for the release tests. Ordinary
// launches never set NS_TEST_FAIL_STAGE. Supported values are deliberately the
// same words emitted by the structured failure line below.
// Is `stage` one of the comma-separated names in `requested`?
static bool TestStageNamed(const char *requested, const char *stage)
{
    const size_t n = strlen(stage);
    for (const char *p = requested; *p != '\0';)
    {
        const char *end = strchr(p, ',');
        const size_t length = end != nullptr ? static_cast<size_t>(end - p) : strlen(p);
        if (length == n && _strnicmp(p, stage, n) == 0) return true;
        if (end == nullptr) break;
        p = end + 1;
    }
    return false;
}

static bool TestFailureOnce(const char *stage)
{
    static std::once_flag read_once;
    static char requested[48] = {};
    static std::atomic<bool> consumed{false};
    std::call_once(read_once, [] {
        GetEnvironmentVariableA("NS_TEST_FAIL_STAGE", requested,
                                static_cast<DWORD>(sizeof(requested)));
    });
    if (!TestStageNamed(requested, stage)) return false;
    bool expected = false;
    if (!consumed.compare_exchange_strong(expected, true)) return false;
    Log("[test] injecting failure at stage=%s", stage);
    return true;
}

// A standing test condition rather than a one-shot failure: true for every
// call while NS_TEST_FAIL_STAGE names the stage (a driver quirk that keeps
// happening, not an event).
static bool TestStageRequested(const char *stage)
{
    static std::once_flag read_once;
    static char requested[48] = {};
    std::call_once(read_once, [] {
        GetEnvironmentVariableA("NS_TEST_FAIL_STAGE", requested,
                                static_cast<DWORD>(sizeof(requested)));
    });
    return TestStageNamed(requested, stage);
}

// The requirements query answered FAIL_OutOfDate (0xBAD0000C) before the
// create: the driver is older than the feature needs. A create that then
// fails - the 576.x drivers fault inside NVIDIA's runtime rather than refuse
// (#51, #83, #145) - is reported to the client as "update the driver"
// (CACK category 3), not as a bare failure.
static bool g_requirements_out_of_date = false;

static void ReportFailure(const char *stage, const char *kind, HRESULT code)
{
    Log("[failure] stage=%s kind=%s code=0x%08X", stage, kind,
        static_cast<unsigned>(code));
}

static bool IsDeviceRemovedResult(HRESULT hr)
{
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

static bool FailGpuWork(const char *stage, const char *kind, HRESULT code)
{
    HRESULT reason = h.dev != nullptr ? h.dev->GetDeviceRemovedReason() : S_OK;
    const bool removed = IsDeviceRemovedResult(code) || FAILED(reason);
    if (removed && !FAILED(reason)) reason = code;
    bool expected = false;
    if (g_failure_reported.compare_exchange_strong(expected, true))
        ReportFailure(stage, removed ? "device-removed" : kind,
                      removed ? reason : code);
    g_submission_failed = true;
    if (removed) LogDeviceRemoved(stage, reason);
    return false;
}

struct ProfileFrameStamp {
    double acquire_start, acquired, present_call, source_time;
    UINT64 source_qpc, capture;
    const char *kind = "none";
    UINT64 fence;
    bool reported;
};
static ProfileFrameStamp g_frame_stamp;
static UINT64 g_capture_generation, g_capture_serial, g_previous_source_qpc;
static char g_frame_records[256][480];
static unsigned g_frame_record_count;

static void FlushProfileFrames()
{
    for (unsigned i = 0; i < g_frame_record_count; ++i) Log("%s", g_frame_records[i]);
    g_frame_record_count = 0;
}

static void ProfileCapture(double acquire_start, UINT64 source_qpc, const char *kind)
{
    if (!PhaseEnabled()) return;
    g_frame_stamp.acquire_start = acquire_start;
    g_frame_stamp.acquired = PhaseNow();
    g_frame_stamp.kind = kind;
    g_frame_stamp.source_qpc = source_qpc;
    g_frame_stamp.capture = ++g_capture_serial;
    if (source_qpc && g_qpf.QuadPart > 0 && source_qpc >= g_previous_source_qpc)
    {
        const double source_ms = static_cast<double>(source_qpc) * 1000.0 / g_qpf.QuadPart;
        if (source_ms <= g_frame_stamp.acquired) g_frame_stamp.source_time = source_ms;
    }
    if (source_qpc) g_previous_source_qpc = source_qpc;
}

enum ProfileStage { PS_SWIZZLE, PS_GRAY, PS_MOTION, PS_EVAL, PS_PRESENT, PS_FG, PS_COUNT, PS_NONE = -1 };
static const char *kProfileStageNames[PS_COUNT] = { "swizzle", "gray", "motion", "eval", "present", "fg" };
static double g_ps_submit_sum[PS_COUNT], g_ps_submit_max[PS_COUNT];
static double g_ps_wait_sum[PS_COUNT], g_ps_wait_max[PS_COUNT];
static double g_ps_gpu_sum[PS_COUNT], g_ps_gpu_max[PS_COUNT];
static double g_ps_gap_sum[PS_COUNT], g_ps_gap_max[PS_COUNT];
static unsigned g_ps_submit_n[PS_COUNT], g_ps_wait_n[PS_COUNT], g_ps_gpu_n[PS_COUNT], g_ps_gap_n[PS_COUNT];
static unsigned g_ps_allocator_waits;
static double g_ps_allocator_wait_sum, g_ps_allocator_wait_max;
static unsigned g_ps_outstanding_max;
static int g_ps_active = PS_NONE;
static int g_ps_slot_stage[Host::kFrames] = { PS_NONE, PS_NONE, PS_NONE };
static UINT64 g_ps_slot_fence[Host::kFrames];
static void CollectProfileGpuTimes();

static bool ProfileGpuBegin(ProfileStage stage);
static void ProfileGpuEnd(ProfileStage stage, unsigned query_count = 2);
static bool ProfileWait(ProfileStage stage, UINT64 fence, DWORD ms,
                        const char *where = nullptr);

// ---------------------------------------------------------------------------
// GPU recording (RECS/RECE, gpu_recorder.cpp). The recorder rides the export
// copies: wherever the frame the viewer sees is copied for Spout, it is copied
// for the recorder too, in the same command list - a recorded frame costs one
// CopyResource and no submission of its own. EndCommands hands the list's
// fence to the encoder thread, which waits for it before reading the copy.
// ---------------------------------------------------------------------------
static int      g_rec_slot = -1;       // a copy recorded into the open list
static int64_t  g_rec_time = 0;        // its timestamp in the file
static uint32_t g_rec_frames = 0;      // frames handed over since RECS
// One recorded copy per worker frame. With HDR and Frame Generation both on,
// a frame passes two export sites - the HDR compose, then the FG evaluate - and
// the second, 10-20 ms later, often fell into the next slot: the same picture
// was encoded twice (224 frames made 448 export calls in a measured run).
static uint64_t g_frame_serial = 0;    // counts the frames RunVideo processes
static uint64_t g_rec_frame_done = UINT64_MAX;   // the last one recorded
// This recording is HDR10: the HDR composite feeds it, as 10-bit PQ BT.2020
// (PresentHdr), and no other export site does.
static bool g_rec_hdr = false;

// Whether this frame goes into the recording: its slot has come due and no
// other export site of the frame took it. The slot's time lands in *t.
static bool RecordWanted(int64_t *t)
{
    if (g_rec_slot >= 0 || !GpuRecActive() || g_rec_frame_done == g_frame_serial)
        return false;
    return GpuRecFrameDue(t);
}

// The pointer drawn over the recorded copy (cursor.inl, #131).
static ID3D12Resource *CursorApply(ID3D12GraphicsCommandList *list, ID3D12Resource *src);

// The copy of `src` (in COPY_SOURCE) into the recorder's ring, as this frame.
static void RecordCopyAt(ID3D12GraphicsCommandList *list, ID3D12Resource *src, int64_t t)
{
    src = CursorApply(list, src);
    const int slot = GpuRecReserve(src);
    if (slot < 0) return;   // the encoder is behind: counted as dropped
    GpuRecCopy(list, slot, src);
    g_rec_slot = slot;
    g_rec_time = t;
    g_rec_frame_done = g_frame_serial;
}

static void RecordCopy(ID3D12GraphicsCommandList *list, ID3D12Resource *src)
{
    // `src` is in COPY_SOURCE here, as it is at every export site. One copy
    // per list, and one per frame: the sites of one frame all show the same
    // picture. The first site whose slot is due takes it. Not for an HDR10
    // recording: every site but the HDR composite hands over the SDR
    // picture, which is not what that file holds.
    if (g_rec_hdr) return;
    int64_t t = 0;
    if (RecordWanted(&t)) RecordCopyAt(list, src, t);
}

// The list carrying the copy was submitted (fence != 0), or never will be.
static void RecordSubmitted(UINT64 fence)
{
    if (g_rec_slot < 0) return;
    if (fence != 0)
    {
        GpuRecSubmit(g_rec_slot, h.fence, fence, g_rec_time);
        ++g_rec_frames;
    }
    else
        GpuRecCancel(g_rec_slot);
    g_rec_slot = -1;
}

// Spout and the recorder take the same frame, so every export site calls this.
static void ExportCopy(ID3D12GraphicsCommandList *list, ID3D12Resource *src,
                       UINT width, UINT height)
{
    SpoutBridgeCopy(list, src, width, height);
    RecordCopy(list, src);
}

static bool BeginCommands()
{
    if (g_submission_failed || h.list == nullptr) return false;
    const int slot = h.frame_slot;
    const UINT64 retire = h.alloc_fence[slot];
    const UINT64 completed = h.fence->GetCompletedValue();
    if (completed == UINT64_MAX)
        return FailGpuWork("allocator-retire", "fence-error",
                           DXGI_ERROR_DEVICE_REMOVED);
    if (retire != 0 && completed < retire)
    {
        // Through the same helper as every other wait: this one carried a
        // second copy of the shared-event bug, and it also left a
        // registration behind on a timeout for the next wait to trip over.
        const bool phase = PhaseEnabled();
        const double t_wait = phase ? PhaseNow() : 0.0;
        if (!WaitFenceValue(h.fence, retire, 2000, "allocator-retire"))
        { Log("[host] GPU did not retire allocator slot %d", slot); return false; }
        if (phase)
        {
            const double elapsed = PhaseNow() - t_wait;
            ++g_ps_allocator_waits;
            g_ps_allocator_wait_sum += elapsed;
            if (elapsed > g_ps_allocator_wait_max) g_ps_allocator_wait_max = elapsed;
        }
    }
    if (PhaseEnabled()) CollectProfileGpuTimes();
    const HRESULT alloc_reset = h.alloc[slot]->Reset();
    if (FAILED(alloc_reset))
    {
        // The allocator Reset() is where a removed device surfaces first
        // (issue #1: Win10 TDR, "BeginCommands err=0"). Log the reason and
        // the DRED breadcrumbs - without them the log says only "code 6".
        return FailGpuWork("allocator-reset", "command-error", alloc_reset);
    }
    const HRESULT list_reset = h.list->Reset(h.alloc[slot], nullptr);
    if (FAILED(list_reset))
        return FailGpuWork("command-list-reset", "command-error", list_reset);
    return true;
}

// Log the device-removed reason plus DRED breadcrumbs, once per removal.
static void LogDeviceRemoved(const char *where, HRESULT known_reason)
{
    if (h.dev == nullptr) return;
    const HRESULT actual = h.dev->GetDeviceRemovedReason();
    const bool injected = !FAILED(actual) && FAILED(known_reason);
    const HRESULT reason = FAILED(actual) ? actual : known_reason;
    bool expected = false;
    if (!g_device_removed_logged.compare_exchange_strong(expected, true)) return;
    Log("[host] device removed at %s: reason 0x%08X%s", where,
        static_cast<unsigned>(reason), injected ? " (injected)" : "");
    if (injected) return;
    ID3D12DeviceRemovedExtendedData1 *dred = nullptr;
    if (FAILED(h.dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1),
                                     reinterpret_cast<void **>(&dred))))
        return;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs = {};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs)) && crumbs.pHeadAutoBreadcrumbNode)
    {
        const D3D12_AUTO_BREADCRUMB_NODE *n = crumbs.pHeadAutoBreadcrumbNode;
        Log("[host] DRED: %u breadcrumbs, last value %u, command list %p",
            n->BreadcrumbCount,
            n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0u,
            (void *)n->pCommandList);
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT pf = {};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA != 0)
        Log("[host] DRED: page fault at VA 0x%llX", (unsigned long long)pf.PageFaultVA);
    dred->Release();
}

static UINT64 EndCommands()
{
    const bool phase = PhaseEnabled();
    const double t_submit = phase ? PhaseNow() : 0.0;
    const HRESULT closed = h.list->Close();
    if (FAILED(closed))
    {
        Log("[host] command list Close failed 0x%08X; nothing submitted", closed);
        RecordSubmitted(0);
        g_ps_active = PS_NONE;
        FailGpuWork("command-close", "submission-error", closed);
        AbortCommands();
        return 0;
    }
    ID3D12CommandList *lists[] = { h.list };
    h.queue->ExecuteCommandLists(1, lists);
    const UINT64 v = ++h.fence_value;
    // Signal can fail with DXGI_ERROR_DEVICE_REMOVED - the fence value
    // would then never complete and every wait would time out. Surface
    // the failure instead of pretending the commands were submitted
    // (code review finding).
    const HRESULT sig = h.queue->Signal(h.fence, v);
    if (FAILED(sig))
    {
        Log("[host] queue Signal failed 0x%08X", sig);
        RecordSubmitted(0);
        g_ps_active = PS_NONE;
        FailGpuWork("queue-signal", "submission-error", sig);
        return 0;
    }
    h.alloc_fence[h.frame_slot] = v;
    RecordSubmitted(v);
    if (g_ps_active != PS_NONE && g_ps_slot_stage[h.frame_slot] != PS_NONE)
        g_ps_slot_fence[h.frame_slot] = v;
    h.frame_slot = (h.frame_slot + 1) % Host::kFrames;
    if (phase)
    {
        g_frame_stamp.fence = v;
        if (g_ps_active >= 0 && g_ps_active < PS_COUNT)
        {
            const double elapsed = PhaseNow() - t_submit;
            g_ps_submit_sum[g_ps_active] += elapsed;
            if (elapsed > g_ps_submit_max[g_ps_active]) g_ps_submit_max[g_ps_active] = elapsed;
            ++g_ps_submit_n[g_ps_active];
        }
        const UINT64 completed = h.fence->GetCompletedValue();
        const UINT64 outstanding = completed == UINT64_MAX || completed >= v ? 0 : v - completed;
        if (outstanding > g_ps_outstanding_max)
            g_ps_outstanding_max = static_cast<unsigned>(outstanding);
    }
    g_ps_active = PS_NONE;
    return v;
}

static bool WaitFenceValue(ID3D12Fence *f, UINT64 v, DWORD ms,
                           const char *where, bool fatal)
{
    // 0 means EndCommands could not submit (queue Signal failed) - there
    // is nothing to wait for, and waiting on 0 would be a false success
    // (the fence is already at 0 or beyond).
    if (v == 0 || f == nullptr || h.fence_event == nullptr) return false;
    if (fatal && TestFailureOnce("device-removed"))
        return FailGpuWork(where, "device-removed", DXGI_ERROR_DEVICE_REMOVED);
    if (fatal && TestFailureOnce("fence-timeout"))
        return FailGpuWork(where, "fence-timeout", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
    // UINT64_MAX is the device-removed marker: GetCompletedValue returns
    // it when the device is gone, and "completed >= v" would then be a
    // false success (code review finding). Check it first.
    UINT64 completed = f->GetCompletedValue();
    if (completed == UINT64_MAX)
        return fatal ? FailGpuWork(where, "fence-error", DXGI_ERROR_DEVICE_REMOVED)
                     : false;
    if (completed >= v) return true;
    // One auto-reset event serves every wait in this process - several
    // fences among them - and SetEventOnCompletion is NOT cancelled when a
    // wait returns. So the event can arrive already signalled by a
    // registration made for an older value, or be signalled by one while
    // this wait is asleep. Returning false on such a wake was the bug: the
    // next wait inherited the next stale signal and the pipeline stayed
    // exactly one completion out of step, for good. In the wild that read
    // as 2766 consecutive "[cap] swizzle fence timeout" lines, every one of
    // them 30 ms apart rather than the 10 s the timeout asks for, ending
    // only when a monitor switch tore the pipeline down and built it again
    // (issue #33: "NR worked on the second try").
    //
    // So: drop any stale signal, re-check, and treat an early wake as what
    // it is - not this wait's completion. Keep waiting until the value is
    // really reached or the deadline passes.
    ResetEvent(h.fence_event);
    completed = f->GetCompletedValue();
    if (completed == UINT64_MAX)
        return fatal ? FailGpuWork(where, "fence-error", DXGI_ERROR_DEVICE_REMOVED)
                     : false;
    if (completed >= v) return true;
    const HRESULT armed = f->SetEventOnCompletion(v, h.fence_event);
    if (FAILED(armed))
        return fatal ? FailGpuWork(where, "fence-error", armed) : false;
    const ULONGLONG deadline = GetTickCount64() + ms;
    for (;;)
    {
        const ULONGLONG now_ms = GetTickCount64();
        const DWORD left = now_ms >= deadline ? 0 : (DWORD)(deadline - now_ms);
        const DWORD waited = WaitForSingleObject(h.fence_event, left);
        if (waited != WAIT_OBJECT_0)
        {
            if (!fatal) return false;
            const HRESULT code = waited == WAIT_TIMEOUT
                ? HRESULT_FROM_WIN32(WAIT_TIMEOUT)
                : HRESULT_FROM_WIN32(GetLastError());
            return FailGpuWork(where,
                               waited == WAIT_TIMEOUT ? "fence-timeout" : "fence-error",
                               code);
        }
        const UINT64 now = f->GetCompletedValue();
        if (now == UINT64_MAX)
            return fatal ? FailGpuWork(where, "fence-error", DXGI_ERROR_DEVICE_REMOVED)
                         : false;
        if (now >= v) return true;
    }
}

static void CloseListGuarded()
{
    __try { h.list->Close(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void AbortCommands()   // never execute a list NGX crashed in
{
    RecordSubmitted(0);   // a recorder copy in the discarded list never runs
    if (h.list == nullptr) return;
    UINT64 retire = 0;
    for (int i = 0; i < Host::kFrames; ++i)
        if (h.alloc_fence[i] > retire) retire = h.alloc_fence[i];
    if (retire && !WaitFenceValue(h.fence, retire, 60000, "command-abort"))
    { g_submission_failed = true; Log("[host] cannot retire commands before list replacement"); return; }
    CloseListGuarded();
    h.list->Release();
    h.list = nullptr;
    HRESULT hr = h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, h.alloc[h.frame_slot], nullptr,
                                        __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void **>(&h.list));
    if (SUCCEEDED(hr)) hr = h.list->Close();
    if (FAILED(hr))
    {
        Log("[host] command list replacement failed 0x%08X", hr);
        if (h.list) h.list->Release();
        h.list = nullptr;
        g_submission_failed = true;
    }
}

// SafeCreateDLSS/SafeEvaluateDLSS used to wrap the NGX CORE entry points. They
// are gone: the feature is created and evaluated through the DLSSNR runtime
// (g_nr_create/g_nr_evaluate) on every path, and the core wrapper only ever
// answered 0xBAD00004 (FeatureNotFound) for a handle the runtime owns - the
// reason --test reported 0/300 for as long as it existed.

static void SafeReleaseFeature(NVSDK_NGX_Handle *f)
{
    if (f == nullptr) return;
    if (g_submission_failed)
    {
        Log("[host] ReleaseFeature skipped after a fatal GPU failure");
        return;
    }
    // Give the handle back to whoever issued it. The feature is created
    // through nvngx_dlssnr.dll (g_nr_create), and this released it through
    // the NGX CORE instead - a different implementation, which knows nothing
    // about that handle. Nothing was freed: every recreate left the model
    // and its scratch behind, ~420 MB a time, and dragging a slider (one
    // RNSZ per step) filled a 16 GB card in half a minute (issue #48,
    // measured: +12.6 GB over 30 rebuilds).
    //
    // g_nr_release is set on both paths - to the forwarder on the direct
    // one, to the core's own function under NS_NGX_VIA_CORE - so this is
    // simply "the matching release", not a special case.
    __try
    {
        if (g_nr_release != nullptr) g_nr_release(f);
        else NVSDK_NGX_D3D12_ReleaseFeature(f);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("[host] ReleaseFeature raised 0x%08X (ignored)", GetExceptionCode()); }
}

typedef HRESULT (WINAPI *PFN_D3D12CreateDevice_)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D12GetDebugInterface_)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1_)(REFIID, void **);

// #142: with an uncapped GPU-heavy game in the foreground the network's work
// is time-sliced away to the game - eval measured 200-650 ms on the GPU while
// the CPU side stayed under 1 ms, and Alt-Tab alone brought it back to 11 ms.
// A command queue's priority cannot help: NORMAL/HIGH rank queues inside ONE
// process, and under hardware scheduling the value is ignored. The process's
// GPU scheduling class is the documented lever across processes. Opt-in and
// unmeasured on the reporter's machine, so it is an experiment:
// NS_GPU_PRIORITY=above_normal|high (normal puts it back). The class is set
// on this process only - another process's handle is refused with
// STATUS_INVALID_PARAMETER (measured) - and read back into the log.
static void ApplyGpuPriorityFromEnv()
{
    char want[24] = {};
    const DWORD got = GetEnvironmentVariableA("NS_GPU_PRIORITY", want, sizeof(want));
    if (got == 0 || got >= sizeof(want)) return;
    // realtime (5) needs the process started as administrator; #142's A/B
    // (06.10) showed high changes nothing under hardware GPU scheduling, so
    // the class that may still reach that scheduler is offered as well.
    struct { const char *name; int cls; } const classes[] = {
        {"normal", 2}, {"above_normal", 3}, {"high", 4},
        {"realtime", 5}};   // D3DKMT_SCHEDULINGPRIORITYCLASS
    int cls = -1;
    for (const auto &c : classes)
        if (_stricmp(want, c.name) == 0) cls = c.cls;
    if (cls < 0)
    { Log("[gpu] NS_GPU_PRIORITY=%s is not normal, above_normal, high or realtime - ignored", want); return; }
    using SetFn = LONG(APIENTRY *)(HANDLE, int);
    using GetFn = LONG(APIENTRY *)(HANDLE, int *);
    const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    const auto set = gdi ? reinterpret_cast<SetFn>(
        GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")) : nullptr;
    const auto get = gdi ? reinterpret_cast<GetFn>(
        GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass")) : nullptr;
    if (set == nullptr || get == nullptr)
    { Log("[gpu] GPU scheduling priority is not available on this system"); return; }
    const LONG status = set(GetCurrentProcess(), cls);
    int now = -1;
    get(GetCurrentProcess(), &now);
    Log("[gpu] GPU scheduling priority %s: 0x%08lX, the class reads back %d%s", want,
        static_cast<unsigned long>(status), now,
        now == cls ? "" : " - not applied (it may need elevation)");
}

// DRED breadcrumbs: when the device is removed (TDR on Win10, issue #1) the
// reason code and the faulting command list are the only way to tell WHERE it
// died. Without them the log says only "code 6" and the user cannot help. The
// device itself is queried for the breadcrumbs at the failure site
// (LogDeviceRemoved).
//
// The settings belong to the D3D12 runtime, not to a device: they come from
// D3D12GetDebugInterface (they are not the debug layer and do not turn it on)
// and apply to the devices created AFTER them. They used to be asked of the
// device once it existed, which no Windows answers - "DRED settings
// unavailable (settings1=0x80004002, settings=0x80004002)" in every log, and
// a removed device with nothing behind its reason code.
// On by default: the breadcrumbs are what make a device-removal report
// diagnosable (issue #1 arrived as "code 6" and nothing else). They are not
// free - the D3D12 runtime inserts a breadcrumb after every render op, and
// Microsoft measures 2-5% on a typical AAA engine - so NS_DRED=0 turns them
// off for anyone chasing the last percent. Same convention as NS_ARCH_SPOOF.
static bool DredRequested()
{
    char buf[8] = {};
    const DWORD got = GetEnvironmentVariableA("NS_DRED", buf, sizeof(buf));
    if (got > 0 && got < sizeof(buf) && buf[0] == '0') return false;
    return true;
}

static void EnableDred(HMODULE d3d12)
{
    if (!DredRequested())
    {
        // Said out loud, and not as "unavailable": a log that cannot tell a
        // switch from a failure is how a real diagnostic gap hides.
        Log("[host] DRED breadcrumbs off (NS_DRED=0)");
        return;
    }
    auto get_debug = d3d12 ? reinterpret_cast<PFN_D3D12GetDebugInterface_>(
                                 GetProcAddress(d3d12, "D3D12GetDebugInterface")) : nullptr;
    if (get_debug == nullptr)
    {
        Log("[host] DRED settings unavailable (no D3D12GetDebugInterface)");
        return;
    }
    ID3D12DeviceRemovedExtendedDataSettings1 *dred1 = nullptr;
    const HRESULT hr1 = get_debug(__uuidof(ID3D12DeviceRemovedExtendedDataSettings1),
                                  reinterpret_cast<void **>(&dred1));
    if (SUCCEEDED(hr1) && dred1 != nullptr)
    {
        dred1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred1->Release();
        Log("[host] DRED breadcrumbs enabled (settings1)");
        return;
    }
    // Older SDKs / OS builds: the v1 settings interface.
    ID3D12DeviceRemovedExtendedDataSettings *dred = nullptr;
    const HRESULT hr0 = get_debug(__uuidof(ID3D12DeviceRemovedExtendedDataSettings),
                                  reinterpret_cast<void **>(&dred));
    if (SUCCEEDED(hr0) && dred != nullptr)
    {
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->Release();
        Log("[host] DRED breadcrumbs enabled (settings)");
        return;
    }
    // Pre-1903 Windows 10: the settings interface does not exist.
    Log("[host] DRED settings unavailable (settings1=0x%08X, settings=0x%08X)",
        (unsigned)hr1, (unsigned)hr0);
}

// --test and the feed mode have no window of their own any more, but this
// thread still owns a message queue (COM and the driver can post to it), so it
// is drained between frames.
static void PumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
}

// NS_GPU: which DXGI adapter the worker runs on, by the index EnumAdapters1
// uses - the same number the "[host] adapter N: ..." lines print, so the log
// of one run tells the user what to set.
//
// Unset is the default and stays the default. Two different defaults are
// deliberate: NGX picks the first NVIDIA adapter (on a hybrid laptop the
// integrated GPU is usually adapter 0 and NGX would refuse it), while the
// capture stays on adapter 0, which is where the display normally hangs.
//
// When it IS set, it applies to BOTH: the network and the capture have to
// live on one adapter, since the captured frame reaches D3D12 through an
// NT-shared texture and a shared handle does not cross adapters. Picking a
// card that drives no display therefore fails at DuplicateOutput, with the
// reason in the log, rather than producing a black picture.
//
// Returns -1 when unset or unusable.
static int SelectedAdapterIndex()
{
    char buf[16] = {};
    const DWORD got = GetEnvironmentVariableA("NS_GPU", buf, sizeof(buf));
    if (got == 0 || got >= sizeof(buf)) return -1;
    char *end = nullptr;
    const long value = strtol(buf, &end, 10);
    if (end == buf || *end != '\0' || value < 0 || value > 63)
    {
        Log("[host] NS_GPU=%s is not an adapter index - ignored", buf);
        return -1;
    }
    return static_cast<int>(value);
}


//: The adapter the network ACTUALLY runs on, as a DXGI index. NS_GPU is a
//: wish: an index that is not a usable NVIDIA adapter falls back to the
//: first one that is. The capture and the duplication have to land on the
//: same card - the frame crosses to D3D12 through a shared handle, which
//: does not cross adapters - so they ask this rather than NS_GPU, which is
//: what they used to do (issue #34: a hybrid laptop ran the network on the
//: 4090 and the capture on the iGPU, and showed nothing).
static int g_adapter_index = -1;
//: Kept for QueryVideoMemoryInfo - what this process has on the card right
//: now. Logged on every feature create, so a leak shows up in a user's log
//: as a number that climbs instead of "it crashed after a while" (#48).
static IDXGIAdapter3 *g_adapter3 = nullptr;

static void LogVideoMemory(const char *where)
{
    if (g_adapter3 == nullptr) return;
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    if (SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        Log("[host] video memory after %s: %llu MB of %llu MB budget", where,
            (unsigned long long)(info.CurrentUsage >> 20),
            (unsigned long long)(info.Budget >> 20));
}

static int ActiveAdapterIndex()
{
    return g_adapter_index >= 0 ? g_adapter_index : SelectedAdapterIndex();
}


static bool InitDisguise()
{
    // Pure D3D12 setup. No window, swapchain, ReShade, RenoDX, or DLSS carrier.
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    auto create_device  = d3d12 ? reinterpret_cast<PFN_D3D12CreateDevice_>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    auto create_factory = dxgi ? reinterpret_cast<PFN_CreateDXGIFactory1_>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (create_device == nullptr || create_factory == nullptr) { Log("[host] dxgi/d3d12 exports missing"); return false; }
    // Before the device exists: DRED applies to the devices created after it.
    EnableDred(d3d12);

    IDXGIFactory2 *factory = nullptr;
    HRESULT hr = create_factory(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory));
    if (FAILED(hr)) { Log("[host] CreateDXGIFactory1 failed 0x%08X", hr); return false; }

    // Hybrid laptops/desktops commonly expose the integrated adapter first. NGX initialization
    // then fails even when a supported RTX card is present, so explicitly select NVIDIA.
    // The whole list is logged either way: the index printed here is what
    // NS_GPU takes, so one run tells the user what to choose.
    const int want = SelectedAdapterIndex();
    IDXGIAdapter1 *nvidia = nullptr;
    IDXGIAdapter1 *chosen = nullptr;
    int nvidia_idx = -1;
    int chosen_idx = -1;
    for (UINT i = 0; ; ++i)
    {
        IDXGIAdapter1 *candidate = nullptr;
        if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        candidate->GetDesc1(&desc);
        // VRAM and the LUID go in the line too. One user has a single
        // RTX 5080 that DXGI reports as adapters 0 AND 2, and only one of
        // the two can run the neural pass (issue #33) - from the outside
        // the two entries are identical, and these are the fields that
        // might tell them apart. Nothing reads them yet; they are here so
        // the next log settles it instead of another round of guessing.
        Log("[host] adapter %u: %ls vendor=0x%04X vram=%lluMB luid=%08X:%08X",
            i, desc.Description, desc.VendorId,
            (unsigned long long)(desc.DedicatedVideoMemory >> 20),
            (unsigned)desc.AdapterLuid.HighPart, (unsigned)desc.AdapterLuid.LowPart);
        const bool usable = desc.VendorId == 0x10DE &&
                            !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        if (want >= 0 && static_cast<int>(i) == want && usable)
        { chosen = candidate; chosen_idx = static_cast<int>(i); continue; }
        if (nvidia == nullptr && usable)
        { nvidia = candidate; nvidia_idx = static_cast<int>(i); continue; }
        candidate->Release();
    }
    if (want >= 0 && chosen == nullptr)
        Log("[host] NS_GPU=%d is not a usable NVIDIA adapter - using the first one",
            want);
    if (chosen != nullptr)
    {
        if (nvidia != nullptr) nvidia->Release();
        nvidia = chosen;
        nvidia_idx = chosen_idx;
        Log("[host] adapter %d selected by NS_GPU", want);
    }
    if (nvidia == nullptr) { factory->Release(); Log("[host] no NVIDIA adapter found"); return false; }
    // From here on this is THE adapter: the capture and the duplication read
    // it instead of NS_GPU, so a wish that could not be granted cannot split
    // the pipeline across two cards (issue #34).
    g_adapter_index = nvidia_idx;
    Log("[host] adapter %d runs the network and the capture", nvidia_idx);
    if (FAILED(nvidia->QueryInterface(__uuidof(IDXGIAdapter3),
                                      reinterpret_cast<void **>(&g_adapter3))))
        g_adapter3 = nullptr;

    hr = create_device(nvidia, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                       reinterpret_cast<void **>(&h.dev));
    nvidia->Release();
    if (FAILED(hr)) { Log("[host] D3D12CreateDevice failed 0x%08X", hr); return false; }

    factory->Release();
    // NS_GPU_QUEUE_PRIORITY=high|realtime: the priority of the queue the
    // network runs on - an experiment for #142, off by default. It was the
    // hypothesis that the HAGS scheduler honours queue priorities; the
    // reporter's second A/B (08.10) answered no - `high` was accepted and eval
    // still waited ~700 ms, while the realtime process class (NS_GPU_PRIORITY,
    // elevated) took it to 5.7 ms. The system limits GLOBAL_REALTIME (refused with
    // 0x887A002B on the bench, elevated); a queue it refuses falls back to a
    // normal one and says so.
    D3D12_COMMAND_QUEUE_DESC qd = {};
    {
        char want[16] = {};
        const DWORD got = GetEnvironmentVariableA("NS_GPU_QUEUE_PRIORITY", want, sizeof(want));
        if (got > 0 && got < sizeof(want))
        {
            if (_stricmp(want, "high") == 0)
                qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            else if (_stricmp(want, "realtime") == 0)
                qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
            else
                Log("[gpu] NS_GPU_QUEUE_PRIORITY=%s is not high or realtime - ignored", want);
            if (qd.Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL)
            {
                const HRESULT qr = h.dev->CreateCommandQueue(
                    &qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void **>(&h.queue));
                if (SUCCEEDED(qr) && h.queue != nullptr)
                    Log("[gpu] command queue priority %s", want);
                else
                {
                    Log("[gpu] command queue priority %s refused 0x%08X - a normal queue "
                        "instead (the system limits realtime queues)", want, (unsigned)qr);
                    h.queue = nullptr;
                    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                }
            }
        }
    }
    if (h.queue == nullptr)
        h.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void **>(&h.queue));
    if (h.queue == nullptr) { Log("[host] queue creation failed"); return false; }
    Log("[pure] standalone D3D12 device ready; no swapchain or carrier modules");
    ApplyGpuPriorityFromEnv();

    // Ring + internal fence for our own submissions.
    for (int i = 0; i < Host::kFrames; ++i)
        h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                      reinterpret_cast<void **>(&h.alloc[i]));
    if (h.alloc[0] != nullptr)
        h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, h.alloc[0], nullptr,
                                 __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void **>(&h.list));
    if (h.list != nullptr) h.list->Close();
    h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void **>(&h.fence));
    h.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (h.list == nullptr || h.fence == nullptr) { Log("[host] list/fence creation failed"); return false; }
    // All of the ring, not just the first: BeginCommands resets whichever
    // allocator comes round, and a null one there is a crash two frames in.
    for (int i = 0; i < Host::kFrames; ++i)
        if (h.alloc[i] == nullptr) { Log("[host] command allocator %d creation failed", i); return false; }

    return true;
}

// NGX writes its own log file next to the program and mirrors lines into
// every sink it finds. We log everything that matters ourselves, so the
// runtime's file is pure noise: a discard callback with NextCallback=null
// plus DisableOtherLoggingSinks closes every sink but ours. The logging
// level is a floor, not a ceiling - only the discard callback + NextCallback
// NULL actually silences the other sinks (verified against the runtime's
// behavior, roadmap R3).
static void NVSDK_CONV NgxDiscardCallback(const char *, NVSDK_NGX_Logging_Level,
                                          NVSDK_NGX_Feature) {}

static NVSDK_NGX_FeatureCommonInfo g_ngx_common = {};

// R8 groundwork: fill PathListInfo so the driver's NGX core can find the
// feature DLL by itself. Our earlier NS_NGX_VIA_CORE attempt failed with
// Init -> FAIL_UnableToInitializeFeature, and the suspect was the nullptr
// FeatureCommonInfo the core had to work with. NS_NGX_PATHLIST=1 builds the
// real struct; the forwarder-removal decision rides on this test.
// PathListInfo holds raw pointers, so the strings outlive Init: static.
static wchar_t g_ngx_paths[2][MAX_PATH];
static const wchar_t *g_ngx_path_ptrs[2] = { g_ngx_paths[0], g_ngx_paths[1] };

static NVSDK_NGX_FeatureCommonInfo *NgxCommonInfo(const wchar_t *data_path)
{
    // Logging discard is unconditional (R3): the runtime's own log file
    // next to the program is noise - everything worth knowing is logged
    // by us, and a discard callback with NextCallback left null silences
    // the other sinks for good.
    g_ngx_common = {};
    g_ngx_common.LoggingInfo.LoggingCallback = NgxDiscardCallback;
    g_ngx_common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    g_ngx_common.LoggingInfo.DisableOtherLoggingSinks = true;

    char v[8] = {};
    const DWORD got = GetEnvironmentVariableA("NS_NGX_PATHLIST", v, sizeof(v));
    if (got > 0 && got < sizeof(v) && v[0] == '1')
    {
        // R8 groundwork: exe dir first, then the data dir we were already
        // passing as hint, so the driver's NGX core can find the feature
        // DLL without our forwarder. PathListInfo is a pointer list plus a
        // single length, and the strings must outlive the Init call.
        wcscpy_s(g_ngx_paths[0], MAX_PATH, data_path);
        wchar_t exe_dir[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe_dir, MAX_PATH);
        if (wchar_t *s = wcsrchr(exe_dir, L'\\')) *(s + 1) = L'\0';
        wcscpy_s(g_ngx_paths[1], MAX_PATH, exe_dir);
        g_ngx_common.PathListInfo.Path = g_ngx_path_ptrs;
        g_ngx_common.PathListInfo.Length = 2;
        Log("[host] NS_NGX_PATHLIST=1: PathListInfo = exe dir + worker dir");
    }
    return &g_ngx_common;
}

static bool InitNgx()
{
    wchar_t data_path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, data_path, MAX_PATH);
    if (wchar_t *s = wcsrchr(data_path, L'\\')) *(s + 1) = L'\0';

    // R4: debug toggles must land BEFORE Init - the runtime reads them once
    // at startup. NS_NGX_INDICATOR shows the in-model overlay (version,
    // preset, buffer sizes); NS_NGX_NO_CUBIN_CACHE skips the driver's cubin
    // cache, so a swapped runtime takes effect without a driver restart.
    char iv[8] = {};
    if (GetEnvironmentVariableA("NS_NGX_INDICATOR", iv, sizeof(iv)) > 0 && iv[0] == '1')
    {
        SetEnvironmentVariableA("__NGX_SHOW_INDICATOR", "1024");
        Log("[host] NS_NGX_INDICATOR=1: the in-model debug overlay is on");
    }
    char cv[8] = {};
    if (GetEnvironmentVariableA("NS_NGX_NO_CUBIN_CACHE", cv, sizeof(cv)) > 0 && cv[0] == '1')
    {
        SetEnvironmentVariableA("__NGX_CUBIN_DISABLE_RESOURCE_CACHE", "1");
        Log("[host] NS_NGX_NO_CUBIN_CACHE=1: the cubin cache is off");
    }

    NVSDK_NGX_FeatureCommonInfo *common = NgxCommonInfo(data_path);
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init(0x1000000ULL, data_path, h.dev, common, NVSDK_NGX_Version_API);
    Log("[host] NVSDK_NGX_D3D12_Init -> 0x%08X (%s)", r, NgxResultName(r));
    if (NVSDK_NGX_FAILED(r))
    {
        r = NVSDK_NGX_D3D12_Init_with_ProjectID("a0f57b54-1daf-4934-90ae-c4035c19df04", NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                "1.0", data_path, h.dev, common, NVSDK_NGX_Version_API);
        Log("[host] Init_with_ProjectID -> 0x%08X (%s)", r, NgxResultName(r));
    }
    if (NVSDK_NGX_FAILED(r)) return false;
    h.ngx_inited = true;

    r = NVSDK_NGX_D3D12_AllocateParameters(&h.params);
    if (NVSDK_NGX_FAILED(r) || h.params == nullptr) { Log("[host] AllocateParameters failed 0x%08X", r); return false; }
    return InitDirectNr(data_path);
}

// The NR model is chosen by a hint when the feature is created: 0 is the
// runtime's default, 1 preset A, 2 preset B (310.9.16: B is the new, smaller
// and faster model and the default; A is the previous one; 310.8 has one
// model and ignores the hint). The value comes from NS_NR_PRESET, which the
// client sets from the `nr_preset` setting before it starts the worker.
static UINT NrPresetHint()
{
    static int cached = -1;
    if (cached < 0)
    {
        char buf[16] = {};
        const DWORD got = GetEnvironmentVariableA("NS_NR_PRESET", buf, sizeof(buf));
        cached = (got > 0 && got < sizeof(buf)) ? atoi(buf) : 0;
        if (cached < 0) cached = 0;
    }
    return static_cast<UINT>(cached);
}

// How many NR passes run over one frame, 1-4, in bits 2-4. Zero reads as one
// pass, so a client that does not send it keeps working and the struct keeps
// its size - its layout mirrors the D5V3 header and a hundred tests build it
// by position.
static constexpr uint32_t RESIZE_FLAG_NR_PASSES_SHIFT = 2u;
static constexpr uint32_t RESIZE_FLAG_NR_PASSES_MASK  = 0x1Cu;
static constexpr unsigned NR_MAX_PASSES = 4u;

static inline unsigned NrPassesFromFlags(uint32_t flags)
{
    const unsigned raw =
        (flags & RESIZE_FLAG_NR_PASSES_MASK) >> RESIZE_FLAG_NR_PASSES_SHIFT;
    if (raw <= 1u) return 1u;
    return raw > NR_MAX_PASSES ? NR_MAX_PASSES : raw;
}

//: Features for passes 2..4. Pass 1 is h.feature, which the rest of this
//: file already knows about. Each pass gets its OWN feature: calling one
//: feature twice in a frame hands it two evaluations with no motion between
//: them, which is a lie to its temporal history and shows up as lost detail
//: on the later passes.
static NVSDK_NGX_Handle *g_nr_pass[NR_MAX_PASSES] = { nullptr, nullptr, nullptr, nullptr };

static bool CreateFeature(UINT w, UINT h_, int flags, NVSDK_NGX_Result *out_r, UINT full_w = 0, UINT full_h = 0)
{
    (void)flags;
    // New mode: the client sends full-res frames (full_w x full_h) and the feature
    // itself downsamples to the work resolution (w x h_), runs NR, and upsamples back.
    const bool upscale = (full_w > 0 && full_h > 0 && (full_w != w || full_h != h_));
    h.params->Reset();
    h.params->Set("CreationNodeMask", 1u);
    h.params->Set("VisibilityNodeMask", 1u);
    h.params->Set("DLSSNR.Width", w); h.params->Set("DLSSNR.Height", h_);
    // Eight more size parameters used to be Set here - InputWidth/Height,
    // OutputWidth/Height, Output.Width/Height, Upscaling and Scale - and the
    // runtime reads NONE of them. An NGX parameter block is a map keyed by the
    // name string, so a name that does not appear in the runtime cannot be
    // looked up: scanned nvngx_dlssnr.dll (165 840 496 bytes) for every
    // "DLSSNR.*" literal, 20.09.2026, and it carries 61 of them - Width,
    // Height, ScalingRatio and Hint.Render.Preset among them, and not one of
    // the eight. tests/test_ngx_params_exist.py keeps it that way.
    //
    // What survives is what the network is actually told: its own working
    // size, and the ratio. There is no "input size" to give it, which is the
    // same fact TECHNICAL.md reports from the other end - the network
    // enhances, it does not upscale, and the upscale mode is our composite
    // rather than something the feature does.
    h.params->Set("DLSSNR.ScalingRatio", upscale ? static_cast<float>(w) / static_cast<float>(full_w) : 1.0f);
    h.params->Set("DLSSNR.Hint.Render.Preset", NrPresetHint());
    h.params->Set("DLSS.Feature.Create.Flags", 0u);

    bool inject_create_fault = false;
    // R6: decode the runtime's own requirements before the create - the
    // result names the exact refusal reason (missing file vs driver vs
    // adapter vs OS) instead of a bare 0x FAIL code. Init is not required
    // for this query; the bitmask meanings come from the NGX header
    // (1 check absent, 2 driver, 4 adapter, 8 OS, 16 not implemented).
    // Measured on the bundled 310.8.0 runtime: the query itself returns
    // FAIL_NotImplemented (0xBAD00012 - the header's literals are decimal,
    // so `Fail | 18` is 0x12; `Fail | 12`, OutOfDate, is 0x0C and is the
    // code an older driver answers). The query is diagnostic only: the
    // create's own result stays the truth, and a NEWER BYO runtime
    // (310.9+) answers it - which is exactly the BYO UX case this is for.
    {
        wchar_t data_path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, data_path, MAX_PATH);
        if (wchar_t *sl = wcsrchr(data_path, L'\\')) *(sl + 1) = L'\0';
        NVSDK_NGX_FeatureDiscoveryInfo di = {};
        di.SDKVersion = NVSDK_NGX_Version_API;
        di.FeatureID = NVSDK_NGX_Feature_Reserved18;
        di.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
        di.Identifier.v.ProjectDesc.ProjectId = "a0f57b54-1daf-4934-90ae-c4035c19df04";
        di.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
        di.Identifier.v.ProjectDesc.EngineVersion = "1.0";
        di.ApplicationDataPath = data_path;
        di.FeatureInfo = &g_ngx_common;
        NVSDK_NGX_FeatureRequirement req = {};
        NVSDK_NGX_Result qrr = NVSDK_NGX_Result_Success;
        if (TestFailureOnce("requirements"))
            req.FeatureSupported = NVSDK_NGX_FeatureSupportResult_AdapterUnsupported;
        else if (TestFailureOnce("create-old-driver"))
        {
            // #145's sequence: OutOfDate here, then a fault in the create.
            qrr = static_cast<NVSDK_NGX_Result>(0xBAD0000Cu);
            inject_create_fault = true;
        }
        else
            qrr = NVSDK_NGX_D3D12_GetFeatureRequirements(g_adapter3, &di, &req);
        g_requirements_out_of_date = static_cast<uint32_t>(qrr) == 0xBAD0000Cu;
        if (!NVSDK_NGX_FAILED(qrr))
        {
            if (req.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported)
                Log("[host] feature requirements: supported (min arch 0x%X)", req.MinHWArchitecture);
            else
            {
                static const char *bits[] = {"check-not-present", "driver-unsupported",
                                             "adapter-unsupported", "os-below-minimum",
                                             "not-implemented"};
                char why[160] = {};
                int off = 0;
                for (int b = 0; b < 5; ++b)
                    if (req.FeatureSupported & (1 << b))
                        off += _snprintf_s(why + off, sizeof(why) - off, _TRUNCATE, "%s%s",
                                           off ? "+" : "", bits[b]);
                Log("[host] feature requirements: REFUSED (%s), min arch 0x%X, min OS %s",
                    why, req.MinHWArchitecture, req.MinOSVersion);
                ReportFailure("requirements", "unsupported",
                              static_cast<HRESULT>(req.FeatureSupported));
            }
        }
        else
            Log("[host] feature requirements query failed 0x%08X (%s) - continuing with the create",
                qrr, NgxResultName(qrr));
    }

    if (TestFailureOnce("create"))
    {
        const auto injected = NVSDK_NGX_Result_FAIL_FeatureNotSupported;
        g_create_result = static_cast<uint32_t>(injected);
        if (out_r != nullptr) *out_r = injected;
        h.feature = nullptr;
        ReportFailure("create", "ngx-result", static_cast<HRESULT>(injected));
        Log("[pure] direct feature 18 create failed 0x%08X (%s)", injected,
            NgxResultName(injected));
        return false;
    }
    if (!BeginCommands()) return false;
    DWORD ccode = 0;
    NVSDK_NGX_Result rf = static_cast<NVSDK_NGX_Result>(0x7FFFFFFF);
    if (inject_create_fault)
        ccode = EXCEPTION_ACCESS_VIOLATION;
    else
    {
        __try { rf = g_nr_create(h.list, NVSDK_NGX_Feature_Reserved18, h.params, &h.feature); }
        __except (EXCEPTION_EXECUTE_HANDLER) { ccode = GetExceptionCode(); }
    }
    g_create_result = static_cast<uint32_t>(rf);
    if (out_r != nullptr) *out_r = rf;
    if (ccode != 0)
    {
        AbortCommands();
        // NGX may have partially written *OutHandle before the fault; never trust it.
        h.feature = nullptr;
        ReportFailure("create", "seh", static_cast<HRESULT>(ccode));
        Log("[host] CreateFeature raised 0x%08X (caught; nothing submitted)", ccode);
        return false;
    }
    const UINT64 v = EndCommands();
    if (!WaitFenceValue(h.fence, v, 30000, "create"))
    { Log("[pure] feature create did not complete"); return false; }
    if (NVSDK_NGX_FAILED(rf) || h.feature == nullptr)
    {
        ReportFailure("create", "ngx-result", static_cast<HRESULT>(rf));
        Log("[pure] direct feature 18 create failed 0x%08X (%s)", rf, NgxResultName(rf));
        h.feature = nullptr;
        return false;
    }
    g_feature_eval_attempts = 0;
    Log("[pure] direct feature 18 ready: %ux%u%s preset=%u result=0x%08X", w, h_,
        upscale ? " (upscaling full->work->full)" : "", NrPresetHint(), rf);
    LogVideoMemory("feature create");
    return true;
}

// A crashed CreateFeature can leave NGX's own internal state broken (seen in BioShock
// Remastered: the add-on faulted once during a resolution/HDR change, and every following
// create failed too, with the SEH catching a different exception each time -- NGX was
// never going to recover on its own). Reset NGX itself as a last resort so the feed can
// come back without the user having to restart the game.
static bool ReinitNgx()
{
    Log("[host] NGX looks corrupted after repeated failures; reinitializing");
    if (h.params != nullptr) { NVSDK_NGX_D3D12_DestroyParameters(h.params); h.params = nullptr; }
    if (h.ngx_inited) { NVSDK_NGX_D3D12_Shutdown1(h.dev); h.ngx_inited = false; }
    h.feature = nullptr;
    return InitNgx();
}

// Forward declarations: the NR parameter block lives below (it needs
// SetVerifiedU/F and g_video_options, which are declared after
// this point), but Evaluate has to share it - both must set the same parameters
// the live path sets, or --test exercises a different contract than the program
// runs.
static void ApplyNrEvalParams(NVSDK_NGX_Parameter *p, ID3D12Resource *color,
                              ID3D12Resource *output, ID3D12Resource *mv,
                              UINT w, UINT h, int reset, float mvsx, float mvsy);

static bool Evaluate(ID3D12Resource *color, ID3D12Resource *output, ID3D12Resource *depth, ID3D12Resource *mv,
                     UINT w, UINT h_, int reset, float mvsx, float mvsy)
{
    if (!BeginCommands()) return false;

    // The feature is created through the DLSSNR runtime (g_nr_create), so it
    // must be evaluated through the same runtime. This used to call the NGX
    // CORE entry point (NGX_D3D12_EVALUATE_DLSS_EXT) - a different
    // implementation that knows nothing about that handle, so every evaluate
    // answered 0xBAD00004 (FeatureNotFound) and --test reported 0/300 while
    // the real pipeline was fine. The live path (EvaluateVideo) has always
    // used g_nr_evaluate; this is the same call, with the same parameter
    // contract.
    ApplyNrEvalParams(h.params, color, output, mv, w, h_, reset, mvsx, mvsy);
    DWORD ecode = 0;
    NVSDK_NGX_Result re = static_cast<NVSDK_NGX_Result>(0x7FFFFFFF);
    __try { re = g_nr_evaluate(h.list, h.feature, h.params, nullptr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ecode = GetExceptionCode(); }
    if (ecode != 0) { AbortCommands(); Log("[host] evaluate raised 0x%08X (caught; nothing submitted)", ecode); return false; }
    if (EndCommands() == 0) return false;   // queue Signal failed (device removed)
    if (NVSDK_NGX_FAILED(re)) { Log("[host] evaluate failed 0x%08X (%s)", re, NgxResultName(re)); return false; }
    return true;
}

static void ReleasePassFeatures()
{
    for (unsigned i = 1; i < NR_MAX_PASSES; ++i)
    {
        if (g_nr_pass[i] == nullptr) continue;
        SafeReleaseFeature(g_nr_pass[i]);
        g_nr_pass[i] = nullptr;
    }
}

// Why a cascade runs fewer passes than were asked for, for the build line.
// The passes ping-pong between two work-resolution buffers, and those exist
// only in the small-network mode: Boost on, and a work size below the frame.
// Boost comes first - with it off the panel hides both the pass count and the
// resolution slider, so "lower the processing resolution" pointed at a
// control that is not on screen.
static const char *CascadeShortfall(bool boost, bool upscale, bool nr_small,
                                    unsigned asked, unsigned effective)
{
    if (effective >= asked) return "";
    if (!boost)
        return " - Boost is off: the network runs on the whole frame, with no "
               "work-resolution buffers to cascade through; turn Boost on to "
               "engage it";
    if (!upscale)
        return " - the network runs at 1:1, which has no work-resolution "
               "scratch to cascade through; lower the processing resolution "
               "to engage it";
    return nr_small ? " - the second work buffer was not created"
                    : " - the work-resolution buffers could not be created";
}

// Reconcile executable passes, preserving the history of those still used.
// A create refusal shortens the cascade; a failed retirement returns zero.
static unsigned EnsurePassFeatures(UINT w, UINT h_, int flags, UINT full_w,
                                   UINT full_h, unsigned want)
{
    if (g_submission_failed) return 0u;
    if (want < 1u) want = 1u;
    if (want > NR_MAX_PASSES) want = NR_MAX_PASSES;
    bool surplus = false, changed = false;
    for (unsigned i = want; i < NR_MAX_PASSES; ++i)
        surplus = surplus || g_nr_pass[i] != nullptr;
    if (surplus && h.fence_value != 0 &&
        !WaitFenceValue(h.fence, h.fence_value, 2000, "nr-pass-retire"))
        return 0u;
    for (unsigned i = want; i < NR_MAX_PASSES; ++i)
    {
        if (g_nr_pass[i] == nullptr) continue;
        SafeReleaseFeature(g_nr_pass[i]);
        g_nr_pass[i] = nullptr;
        changed = true;
    }
    if (h.feature == nullptr) return 1u;    // no first pass, no cascade
    unsigned have = 1u;
    for (unsigned i = 1; i < want; ++i)
    {
        if (g_nr_pass[i] != nullptr) { ++have; continue; }
        // CreateFeature writes into the global h.feature - that is its
        // contract everywhere else here. Borrow it, take the new handle out,
        // put the main one back.
        NVSDK_NGX_Handle *keep = h.feature;
        h.feature = nullptr;
        NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
        const bool ok = CreateFeature(w, h_, flags, &r, full_w, full_h);
        g_nr_pass[i] = h.feature;
        h.feature = keep;
        if (g_submission_failed) return 0u;
        if (!ok || g_nr_pass[i] == nullptr)
        {
            g_nr_pass[i] = nullptr;
            Log("[video] NR pass %u could not be created (0x%08X) - the cascade runs "
                "%u pass(es)", i + 1u, static_cast<unsigned>(r), i);
            break;
        }
        ++have;
        changed = true;
        Log("[video] NR pass %u ready: its own feature, its own temporal history",
            i + 1u);
    }
    if (changed) LogVideoMemory("NR cascade");
    return have;
}

// ---------------------------------------------------------------------------
// --test: prove the whole stack with no game attached
// ---------------------------------------------------------------------------

static ID3D12Resource *MakeTex(UINT w, UINT h_, DXGI_FORMAT fmt, bool uav)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width            = w;
    rd.Height           = h_;
    rd.DepthOrArraySize = 1;
    rd.MipLevels        = 1;
    rd.Format           = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags            = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource *t = nullptr;
    h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                   __uuidof(ID3D12Resource), reinterpret_cast<void **>(&t));
    return t;
}

static int RunTest()
{
    const UINT W = 640, H = 360;
    Log("[host] --test: %ux%u synthetic DLAA", W, H);

    // No stream header in this mode, so the NR profile comes from
    // ShippedVideoDefaults() inside the shared parameter block - the same
    // fallback the Serve path uses. Nothing to set up here.

    ID3D12Resource *color  = MakeTex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false);
    ID3D12Resource *output = MakeTex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, true);
    ID3D12Resource *depth  = MakeTex(W, H, DXGI_FORMAT_R32_FLOAT, false);
    ID3D12Resource *mv     = MakeTex(W, H, DXGI_FORMAT_R16G16_FLOAT, false);
    if (!color || !output || !depth || !mv) { Log("[host] test texture creation failed"); return 1; }

    // A second of message pumping before the first create: the DLSS 5 add-on of
    // the feeder this began as needed it to arm its hooks. Nothing arms hooks
    // now; the self-test keeps its timing.
    for (int i = 0; i < 120; ++i) { PumpMessages(); Sleep(8); }

    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    NVSDK_NGX_Result rf = NVSDK_NGX_Result_Fail;
    if (!CreateFeature(W, H, flags, &rf)) return 1;

    int good = 0;
    for (int i = 0; i < 300; ++i)
    {
        PumpMessages();
        if (Evaluate(color, output, depth, mv, W, H, i == 0 ? 1 : 0, 1.0f, 1.0f)) ++good;
        else break;
        if (i == 180)   // the warm-up re-create, same medicine as in-game
        {
            Log("[host] warm-up: re-creating the feature once");
            NVSDK_NGX_Handle *old = h.feature;
            h.feature = nullptr;
            if (!CreateFeature(W, H, flags, &rf)) { h.feature = old; Log("[host] keeping the previous feature"); }
            else SafeReleaseFeature(old);
        }
    }
    Log("[host] --test finished: %d/300 evaluates succeeded", good);
    return good >= 250 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// --video: portable video-frame protocol for the Gradio front end
// ---------------------------------------------------------------------------

static constexpr uint32_t VIDEO_MAGIC     = 0x32563544u; // "D5V2" -- legacy 56-byte header
static constexpr uint32_t VIDEO_MAGIC_EXT = 0x33563544u; // "D5V3" -- 64-byte header with full_w/full_h
static constexpr uint32_t CAPTURE_MAGIC = 0x31504143u; // CAP1
static constexpr uint32_t FRAME_FLAG_PREPARED = 0x1000u;
static constexpr uint32_t FRAME_MAGIC = 0x314D5246u; // "FRM1"
static constexpr uint32_t OUT_MAGIC   = 0x3154554Fu; // "OUT1"
static constexpr uint32_t OUT_STATUS_OK = 0x1u;
// The frame brought a new source picture (source_fresh): the client counts
// these for the source's own rate - FG matched to the display divides the
// refresh rate by it. Processed frames overcount it (36 fps read as 37-40).
static constexpr uint32_t OUT_STATUS_FRESH = 0x2u;
// FRAME_FLAG_WORKER_SCENE frames: this reply carries the worker's scene
// score in bits 16-31 (x65535), and SCENE_CUT says the frame was reset on it.
static constexpr uint32_t OUT_STATUS_SCENE = 0x4u;
static constexpr uint32_t OUT_STATUS_SCENE_CUT = 0x8u;
// ORed into every reply the current frame gets; cleared as each frame starts,
// so an idle or empty answer never carries an old score.
static uint32_t g_frame_status = 0u;
static constexpr uint32_t RESIZE_MAGIC    = 0x5A534E52u; // "RNSZ" -- reconfigure on the fly (work size + params)
static constexpr uint32_t RESIZE_ACK_MAGIC = 0x4B434152u; // "RACK" -- worker -> client reply to RNSZ
static constexpr uint32_t CREATE_ACK_MAGIC = 0x4B434143u; // "CACK" -- initial CreateFeature verdict
static constexpr uint32_t SHM_MAGIC     = 0x494D4853u; // "SHMI" -- client -> worker: frame payload lives in shared memory
static constexpr uint32_t SHM_ACK_MAGIC = 0x4B434153u; // "SACK" -- worker -> client reply to SHMI
static constexpr uint32_t WINDOW_MAGIC     = 0x4F444E57u; // "WNDO" -- client -> worker: present results yourself
static constexpr uint32_t WINDOW_ACK_MAGIC = 0x4B434157u; // "WACK" -- worker -> client reply to WNDO
static constexpr uint32_t MOTION_MAGIC     = 0x53544F4Du; // "MOTS" -- client -> worker: motion arrives at this reduced size
static constexpr uint32_t MOTION_ACK_MAGIC = 0x4B43414Du; // "MACK" -- worker -> client reply to MOTS
static constexpr uint32_t PER_PASS_MAGIC     = 0x4D525050u; // "PPRM" -- client -> worker: passes 2..N get their own parameters
static constexpr uint32_t PER_PASS_ACK_MAGIC = 0x50414150u; // "PAAP" -- worker -> client reply to PPRM
static constexpr uint32_t LENS_MAGIC         = 0x534E454Cu; // "LENS" -- client -> worker: the fisheye lens
static constexpr uint32_t LENS_ACK_MAGIC     = 0x4B414E4Cu; // "LNAK" -- worker -> client reply to LENS
static constexpr uint32_t BADGE_MAGIC        = 0x47444142u; // "BADG" -- client -> worker: the rate badge's mapping (no reply)
static constexpr uint32_t UI_RECTS_MAGIC     = 0x43524955u; // "UIRC" -- client -> worker: FG's still-interface rectangles (no reply)
static constexpr uint32_t PER_PASS_FLAG_ENABLED = 0x1u;     // passes 2+ use this set; clear = main set for every pass
static constexpr uint32_t DDA_MAGIC        = 0x31414444u; // "DDA1" -- client -> worker: worker takes over capture
static constexpr uint32_t DDA_ACK_MAGIC    = 0x4B434144u; // "DACK" -- worker -> client reply to DDA1
static constexpr uint32_t WGC_MAGIC        = 0x57434757u; // "WGCW" -- client -> worker: capture ONE window, not the desktop
static constexpr uint32_t WGC_ACK_MAGIC    = 0x4B414757u; // "WGAK" -- worker -> client reply to WGCW
static constexpr uint32_t GRAY_MAGIC       = 0x59415247u; // "GRAY" -- client -> worker: gray goes back into this mapping
static constexpr uint32_t GRAY_ACK_MAGIC   = 0x4B434147u; // "GAK"  -- worker -> client reply to GRAY
// OUTS: the reverse channel for PIXELS. A recorded frame weighs 33 MB at 4K,
// and through the pipe that is ~7 ms per frame (measured: recv 17.4 -> 31.6 ms
// when recording is switched on). Through shared memory those bytes never
// travel down the pipe.
static constexpr uint32_t OUTS_MAGIC       = 0x5354554Fu; // "OUTS" -- client -> worker: pixels go into this mapping
static constexpr uint32_t OUTS_ACK_MAGIC   = 0x324B414Fu; // "OAK2" -- worker -> client reply to OUTS
// VideoResultHeader.bytes: the pixels are in the OUTS section, not in the pipe.
static constexpr uint32_t OUT_BYTES_IN_SHM = 0xFFFFFFFFu;
// RECS/RECE: record what the viewer sees, on the GPU (gpu_recorder.h). The
// frames never leave the card; the client supplies only the sound, through a
// PCM ring it names in RECS. REAK also comes unasked when the encoder fails.
static constexpr uint32_t REC_START_MAGIC     = 0x53434552u; // "RECS" -- client -> worker: record into this file
static constexpr uint32_t REC_START_ACK_MAGIC = 0x4B415352u; // "RSAK" -- worker -> client: recording (or why not)
static constexpr uint32_t REC_STOP_MAGIC      = 0x45434552u; // "RECE" -- client -> worker: stop and finalize
static constexpr uint32_t REC_DONE_MAGIC      = 0x4B414552u; // "REAK" -- worker -> client: the file is closed
// WNDO flags
static constexpr uint32_t WINDOW_FLAG_CAPTURABLE = 0x1u; // debug: do NOT hide the window from screen capture
static constexpr uint32_t WINDOW_FLAG_DISABLE    = 0x2u; // tear the window down, go back to sending pixels
// VideoFrameHeader.reserved bit 0: payload is in the mapping, not in the pipe.
static constexpr uint32_t FRAME_FLAG_SHM = 0x1u;
// bit 1: even while presenting into the overlay, send the pixels back for
// this one frame (the client needs them for a screenshot).
static constexpr uint32_t FRAME_FLAG_WANT_PIXELS = 0x2u;
// bit 2: the motion payload of this frame is at the reduced size agreed by
// MOTS; the worker upscales it to the work resolution on the GPU.
static constexpr uint32_t FRAME_FLAG_MOTION_SMALL = 0x4u;
// bit 3: DDA capture is active — this frame carries NO colour payload.
// The worker takes the colour from Desktop Duplication itself and reads
// only the motion block from the pipe.
static constexpr uint32_t FRAME_FLAG_NO_COLOR = 0x8u;
// bit 4: NR OFF — skip the NGX evaluate and present the raw captured
// colour instead. Keeps the overlay alive (picture + HUD) while the
// neural pass is disabled; the next non-bypass frame resumes NGX.
static constexpr uint32_t FRAME_FLAG_BYPASS = 0x10u;
// bit 5: show the frame with a before/after wipe - raw capture on the left,
// the NGX result on the right. The wipe position lives in the high 16 bits of
// reserved (0..65535 -> 0..1 of the frame width): there is no dedicated field
// in the header, and resizing it for a single number would break the protocol
// on both sides.
static constexpr uint32_t FRAME_FLAG_SPLIT = 0x20u;
// bit 13: answer as soon as the frame is on the GPU queue, not once it has
// been presented. The client's own per-frame work - the HUD, the commands, the
// next capture request - then runs while the GPU finishes this frame instead
// of after it, and the frame rate stops paying for Python's share of the loop.
// Honoured only where the tail of the frame is deferred already (a processed
// frame, present mode, worker capture, no pixels, no wipe, no Frame
// Generation): everywhere else the answer still follows the present.
static constexpr uint32_t FRAME_FLAG_EARLY_REPLY = 0x2000u;
// The client leaves the scene cut to the worker. With NVOFA the client's only
// use for the capture before FRM1 was mean(|gray - previous|)/255 > 0.24, and
// fetching it cost a round trip per frame (CAP1 -> Python -> FRM1) with the
// GPU idle in between: 2.07 ms a frame in a Boost run. The worker has the
// same gray already, so it scores it as it captures (UpdateSceneScore) and
// sets the reset itself - before NVOFA, the evaluate and Frame Generation
// read it.
static constexpr uint32_t FRAME_FLAG_WORKER_SCENE = 0x4000u;

static UINT SplitXFromFlags(uint32_t reserved, UINT width)
{
    const uint32_t frac = (reserved >> 16) & 0xFFFFu;
    return static_cast<UINT>((static_cast<uint64_t>(width) * frac) / 0xFFFFu);
}
static constexpr size_t   VIDEO_HEADER_LEGACY_SIZE = 56; // magic..skin_structure (no full_w/full_h)

#pragma pack(push, 1)
struct VideoHeader
{
    uint32_t magic, width, height, warmup, frame_count, profile, preset, style, auto_mask, ui_correction;
    float intensity, local_tone, local_structure, skin_structure;
    uint32_t full_w, full_h;   // full-res input/output frame size (new mode); 0 = legacy 1:1
};
struct VideoFrameHeader
{
    uint32_t magic, index, reset, reserved;
    int64_t pts;
};
struct VideoResultHeader
{
    uint32_t magic, index, ok, bytes, ngx_result;
    int64_t pts;
};
// RNSZ: client -> worker, between frames. Same field layout as the D5V3
// header (magic..skin_structure + full_w/full_h) so the client can reuse
// its header builder. The worker tears down the feature/textures, creates
// new ones at the new work size and replies with a fixed-size RACK.
struct VideoResizeCmd
{
    uint32_t magic, width, height, warmup;
    // The slot VideoHeader keeps frame_count in. A resize has no frame count,
    // so it carries flags instead - see RESIZE_FLAG_*. The layout stays
    // identical to the header, which is the whole point of reusing it.
    uint32_t flags;
    uint32_t profile, preset, style, auto_mask, ui_correction;
    float intensity, local_tone, local_structure, skin_structure;
    uint32_t full_w, full_h;
};
// Run the network at the work size and scale the result back up, instead of
// handing it the whole screen. Travels with the resize because in the menu it
// is one control: the resolution the network sees, with "full screen" at the
// top of the slider.
static constexpr uint32_t RESIZE_FLAG_NR_SMALL = 0x1u;
// Direct reconstruction: show what the network produced, stretched, instead
// of composing its delta onto the native frame. Only means anything while
// nr_small is on - at work == full the network already IS the output. This
// is the A/B the residual composite has never been measured against on real
// content, so it travels live: flipping it must not cost a feature.
static constexpr uint32_t RESIZE_FLAG_NR_DIRECT = 0x2u;
struct VideoResizeAck
{
    uint32_t magic, ok, ngx_result, reserved;
    int64_t pts;
};

struct VideoCreateAck
{
    uint32_t magic;
    uint32_t ok;
    uint32_t ngx_result;
    uint32_t category; // 0 success, 1 exact unsupported, 2 other create failure,
                       // 3 create failed after FAIL_OutOfDate (#145)
    int64_t pts;
};
// SHMI: client -> worker, once per worker lifetime (right after the stream
// header). Hands over the name of a named section that holds the input frame.
// Layout inside the mapping is fixed and does NOT depend on work_scale:
//     [0 .. color_bytes)                  RGBA8, full-res (capacity, not the
//                                         per-frame size)
//     [color_bytes .. +motion_bytes)      motion float16, work-res
// so RNSZ never needs to renegotiate. The first 24 bytes share the layout of
// VideoFrameHeader, which is how ReadVideoMessage can peek the magic first.
struct VideoShmCmd
{
    uint32_t magic, color_bytes, motion_bytes, flags;
    int64_t pts;
    char name[64];
};
struct VideoShmAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
// WNDO: client -> worker. "Open a borderless click-through overlay of this size
// and show the NGX result in it yourself." Same 24-byte shape as
// VideoFrameHeader, so no extra read is needed. While the window is up, OUT1
// carries bytes=0: the pixels never come back to the client at all.
struct VideoWindowCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
};
struct VideoWindowAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
// MOTS: client -> worker. "From now on the motion field arrives at this size;
// stretch it to the work resolution yourself." Sending 0x0 turns it off and
// motion goes back to arriving at the work resolution. Same 24-byte shape as
// VideoFrameHeader.
struct VideoMotionCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
};
struct VideoMotionAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
// PPRM: client -> worker. "Passes 2..N get their own NR parameters."
//
// The field order is load-bearing: int64_t pts forces 8-byte alignment on
// this struct, so the four uint32_t and four float fields before it add up to
// exactly 32 bytes and no padding is inserted. Reorder them, or drop one, and
// the struct silently grows to 48 while the client's "<4I4fq" still packs 40 -
// every field after the gap then lands one slot out of step.
//
// Pass 1 is deliberately NOT affected by this command: it is the pass the
// user's profile describes, and the cascade only differentiates from the
// second pass on. flags bit0 = use these for passes 2+; clear it (or never
// send the command) and every pass reads the main set, which is exactly the
// behaviour that shipped before this existed.
struct VideoPerPassCmd
{
    uint32_t magic, flags, style, auto_mask;
    float intensity, local_tone, local_structure, skin_structure;
    int64_t pts;
};
struct VideoPerPassAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
// LENS: client -> worker. The camera over what the viewer sees (lens.inl):
// flags bit0 = on, bit1 = the fisheye, bits 8-15 / 16-23 / 24-31 = vignette,
// chromatic aberration and the small sensor's look in 255ths; fov = the game's
// horizontal field of view in degrees, noise = webcam noise, 0..1. 24 bytes like DDA1, so it is
// the frame header's own size. Read between frames, applied to the next one;
// nothing is recreated.
struct VideoLensCmd
{
    uint32_t magic, flags;
    float fov, noise;
    int64_t pts;
    float saturation, exposure;   // #164: -1..1 each, 0 = as it is
    float contrast, warmth, tint; // #164: levels and white balance, -1..1 each
    float reserved;
};
using VideoLensAck = VideoPerPassAck;   // magic LNAK, ok, two reserved, pts
// UIRC: where the picture holds a still interface (app/ui_protect.py), in
// 1/65535ths of the frame: x, y, w, h. Frame Generation shows the real frame
// there instead of an interpolated one (frame_generation.inl).
static constexpr uint32_t kUiRectsMax = 32;
struct VideoUiRectsCmd
{
    uint32_t magic, count, reserved0, reserved1;
    int64_t pts;
    uint16_t rects[kUiRectsMax][4];
};
// BADG: the name of the client's badge bitmap (badge.inl); empty = none.
struct VideoBadgeCmd
{
    uint32_t magic, reserved0, reserved1, reserved2;
    int64_t pts;
    char name[64];
};
// DDA1: client -> worker. "Take over capture from the desktop yourself."
// width/height = required capture size (usually the full output size);
// flags: bit0 WANT pixels back (screenshot), bit1 = present overlay stays on.
// The worker opens Desktop Duplication (D3D11) and feeds the NGX pipeline
// straight from GPU textures; the client no longer sends FRM1 frames while
// active. Sending DDA1 with width=0 stops capture and reverts to pipe frames.
struct VideoDdaCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
};
struct VideoDdaAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
// WGCW: client -> worker. "Capture THIS WINDOW instead of the whole desktop."
// Windows Graphics Capture of a single window is unaffected by whatever is
// drawn on top of that window (measured: a fullscreen overlay over the target
// contributes 0% of the captured pixels), so there is no self-capture loop and
// our overlay no longer has to hide from screen capture - which is what lets
// OBS see it and the NVIDIA App record at all.
// hwnd = the target window, 0 stops the capture. width/height are advisory;
// the ack reports the size the capture actually produces, which on a scaled
// display is the window's PHYSICAL size, not its logical one.
struct VideoWgcCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
    uint64_t hwnd;
};
struct VideoWgcAck
{
    uint32_t magic, ok, width, height;
    int64_t pts;
};
// GRAY: client -> worker. "Downsample the captured colour to luminance
// (width x height, typically 320x180 = flow size) and write it into this
// named mapping — the client needs it for the optical-flow guides. The
// DDA capture must be active; the block is computed after the swizzle."
// Layout: width*height bytes, R8 (single channel), client-owned mapping.
struct VideoGrayCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
    char name[64];
};
struct VideoOutCmd
{
    uint32_t magic, width, height, flags;
    int64_t pts;
    char name[64];
};
struct VideoOutAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
struct VideoGrayAck
{
    uint32_t magic, ok, reserved0, reserved1;
    int64_t pts;
};
struct VideoRecCmd
{
    uint32_t magic, fps, codec, bitrate;   // codec GPUREC_CODEC_*; bitrate 0 = auto
    int64_t pts;
    int64_t start_qpc;                     // when the audio ring's frame 0 was
    uint32_t reserved0, reserved1;
    char audio[64];                        // the PCM ring's mapping; "" = no sound
    char path[1024];                       // UTF-8: the file to write
};
struct VideoRecAck
{
    uint32_t magic, ok, codec, hresult;
    int64_t pts;
    int64_t origin_qpc;                    // the file's time 0
    uint32_t width, height, fps, audio;    // as recorded
};
struct VideoRecStop
{
    uint32_t magic, reserved0, reserved1, reserved2;
    int64_t pts;
};
struct VideoRecDone
{
    uint32_t magic, ok, written, dropped;
    int64_t pts;
    uint32_t hresult, duration_ms, audio_frames, codec;
};
#pragma pack(pop)

// The wire protocol, pinned. Every size below is what main.py's struct format
// packs (struct.calcsize with '<' - no padding), and tests/test_protocol_sizes
// checks the same numbers from the Python side. If a field is added inside the
// packed region, or a struct drifts out of it, this stops being a mysterious
// "protocol desync" at runtime and becomes a compile error here.
static_assert(sizeof(VideoHeader) == 64, "VideoHeader != HEADER_FMT");
static_assert(sizeof(VideoFrameHeader) == 24, "VideoFrameHeader != FRAME_FMT");
static_assert(sizeof(VideoResultHeader) == 28, "VideoResultHeader != OUT_FMT");
static_assert(sizeof(VideoResizeCmd) == 64, "VideoResizeCmd != RESIZE_FMT");
static_assert(sizeof(VideoResizeAck) == 24, "VideoResizeAck != RACK_FMT");
static_assert(sizeof(VideoCreateAck) == 24, "VideoCreateAck != CREATE_ACK_FMT");
static_assert(sizeof(VideoShmCmd) == 88, "VideoShmCmd != SHM_FMT");
static_assert(sizeof(VideoShmAck) == 24, "VideoShmAck != SHM_ACK_FMT");
static_assert(sizeof(VideoWindowCmd) == 24, "VideoWindowCmd != WINDOW_FMT");
static_assert(sizeof(VideoWindowAck) == 24, "VideoWindowAck != WINDOW_ACK_FMT");
static_assert(sizeof(VideoMotionCmd) == 24, "VideoMotionCmd != MOTION_FMT");
static_assert(sizeof(VideoMotionAck) == 24, "VideoMotionAck != MOTION_ACK_FMT");
static_assert(sizeof(VideoDdaCmd) == 24, "VideoDdaCmd != DDA_FMT");
static_assert(sizeof(VideoDdaAck) == 24, "VideoDdaAck != DDA_ACK_FMT");
static_assert(sizeof(VideoWgcCmd) == 32, "VideoWgcCmd != WGC_FMT");
static_assert(sizeof(VideoWgcAck) == 24, "VideoWgcAck != WGC_ACK_FMT");
static_assert(sizeof(VideoGrayCmd) == 88, "VideoGrayCmd != GRAY_FMT");
static_assert(sizeof(VideoGrayAck) == 24, "VideoGrayAck != GRAY_ACK_FMT");
static_assert(sizeof(VideoOutCmd) == 88, "VideoOutCmd != OUTS_FMT");
static_assert(sizeof(VideoOutAck) == 24, "VideoOutAck != OUTS_ACK_FMT");
static_assert(sizeof(VideoRecCmd) == 1128, "VideoRecCmd != REC_START_FMT");
static_assert(sizeof(VideoRecAck) == 48, "VideoRecAck != REC_START_ACK_FMT");
static_assert(sizeof(VideoRecStop) == 24, "VideoRecStop != REC_STOP_FMT");
static_assert(sizeof(VideoRecDone) == 40, "VideoRecDone != REC_DONE_FMT");
// RECS lands here rather than in another out-parameter of ReadVideoMessage,
// like WGCW's command: the path alone is a kilobyte.
static VideoRecCmd g_rec_cmd = {};
// The offset of pts is what a mis-packed struct gets wrong first: the four
// leading uint32s are followed by an 8-byte field that natural alignment
// would push to 24.
static_assert(offsetof(VideoFrameHeader, pts) == 16, "VideoFrameHeader is not packed");
static_assert(offsetof(VideoResultHeader, pts) == 20, "VideoResultHeader is not packed");
static_assert(offsetof(VideoWgcCmd, hwnd) == 24, "VideoWgcCmd is not packed");
static_assert(sizeof(VideoLensCmd) == 48, "VideoLensCmd != LENS_FMT");
static_assert(sizeof(VideoBadgeCmd) == 88, "VideoBadgeCmd != BADGE_FMT");
static_assert(sizeof(VideoUiRectsCmd) == 280, "VideoUiRectsCmd != UI_RECTS_FMT");
static_assert(sizeof(VideoLensAck) == 24, "VideoLensAck != LENS_ACK_FMT");

struct VideoTex
{
    ID3D12Resource *tex = nullptr;
    ID3D12Resource *upload = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT rows = 0;
    UINT64 row_size = 0;
};

struct VideoState
{
    UINT w = 0, hgt = 0;          // work resolution (NGX feature resolution)
    UINT full_w = 0, full_h = 0;  // full-res frame size (0 = legacy 1:1 mode)
    bool upscale = false;         // full size given AND different from work: feature does full->work->full
    VideoTex color, depth, mv, mask;
    ID3D12Resource *output = nullptr;
    ID3D12Resource *readback = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT out_fp = {};
    UINT out_rows = 0;
    UINT64 out_row_size = 0;
    bool inputs_ready = false;
    // v.color.tex is created in COPY_DEST and rests in NON_PIXEL_SHADER_RESOURCE
    // once a frame has been copied in. The capture path cannot use
    // inputs_ready for this: a CAP1 or the WANT_PIXELS retry grabs before the
    // motion upload sets it.
    bool color_in_srv = false;

    // NS_NR_SMALL=1: run Neural Rendering on a smaller frame than the screen.
    //
    // The network is same-resolution - it enhances, it does not upscale - so
    // its cost tracks the pixels it is handed: 1.50 ms fixed + 1.51 ms per
    // megapixel on a 5070 Ti (measured). Handing it the full screen, which is
    // what "upscaling" mode really does, is why work_scale never bought
    // anything.
    //
    // Here colour is scaled down into nr_in, the network runs there, and
    // nr_out is scaled back up into output. Everything downstream of output -
    // the present, the wipe, the recording, the bypass - keeps seeing full-res
    // textures and needs no changes at all.
    bool nr_small = false;
    bool nr_small_asked = false;        // Boost, as asked; nr_small is what ran
    UINT nr_w = 0, nr_h = 0;
    ID3D12Resource *nr_in = nullptr;    // NON_PIXEL_SHADER_RESOURCE at rest
    ID3D12Resource *nr_out = nullptr;   // UNORDERED_ACCESS at rest
    // Matched residual composite: instead of stretching nr_out up to full
    // size, compose native + (nr_out_up - nr_in_up) * strength. The native
    // frame stays the 1:1 anchor, so text and edges keep full sharpness
    // while the network runs at the cheap work resolution.
    bool residual = false;
    float residual_strength = 1.0f;
    // The cascade. `passes` is what the client asked for; `passes_live` is
    // what the features allow - a create that fails latches the cascade at
    // the last pass that exists instead of failing every frame after it.
    unsigned passes = 1;
    unsigned passes_live = 1;
    // The ping-pong partner of nr_out: same size, same format, same resting
    // state. Allocated with the pair rather than when a second pass is asked
    // for, because allocating mid-frame is how a switch becomes a stutter.
    ID3D12Resource *nr_alt = nullptr;
};

// Two different questions, and conflating them is what turned a 10-bit
// desktop black (#58, reproduced here).
//
// g_capture_float: the duplicated frame arrived as FP16. That is true on an
// HDR desktop AND on a plain SDR desktop whose output is set to 10 bits per
// colour - measured: switching the colour depth to 10bpc makes duplication
// hand back format 10, not the R10G10B10A2 one might expect. The capture
// shader has to know, because it must tone-map those values down instead of
// copying them.
//
// g_hdr_capture: the picture is PRESENTED in scRGB. That may only happen
// when the user has switched HDR compatibility on. Deriving it from the
// format alone meant a 10-bit SDR desktop silently took the whole HDR
// presentation path with the switch off, and the screen went black.
static bool g_capture_float = false;
static bool g_hdr_capture = false;
// The swap chain took neither HDR10 nor scRGB: SDR until it is rebuilt.
static bool g_hdr_refused = false;
static HMONITOR g_capture_monitor = nullptr;
static HdrDisplayInfo g_capture_display;
static float g_hdr_frame_white = 1.0f;
// The captured monitor's HDR mode. The release tests ask for a display that
// reports HDR on machines without one.
static HdrDisplayInfo CaptureDisplay(HMONITOR monitor)
{
    HdrDisplayInfo info = QueryHdrDisplay(monitor);
    if (TestStageRequested("hdr-display")) info.enabled = true;
    return info;
}
// ...and for the FP16 frames a 10-bit SDR desktop hands over.
static bool CaptureDeepFormat(bool hdr) { return hdr || TestStageRequested("deep-sdr-capture"); }
static UINT g_hdr_split = UINT_MAX;
static bool PresentHdr(VideoState &v, bool bypass, bool allow_fg = true,
                       UINT64 *submitted = nullptr);
static bool FgRequested();
static void FgGiveUp(const char *why);
// `bypass` tells the presenter that the frame it is handing over is the raw
// capture (NR off), not the neural result: the export must follow the same
// source the screen shows. Defaulted so the two ordinary call sites are
// unchanged.
static bool FgPresent(VideoState &v, ID3D12Resource *color, D3D12_RESOURCE_STATES state,
                      bool bypass = false);
// The fence value FgPresent submitted and waited on. PresentFrame reads it
// for the defer-tail contract: the FG branch returns early, before the
// ordinary EndCommands/submit path fills the caller's token. Defined in
// frame_generation.inl.
static UINT64 g_fg_present_fence = 0;
static void StopFgPresentation();
static void CloseFgResources();
static bool g_fg_reset = true;
// What the capture says about the frame FgPresent is handed: whether it is a
// new picture, and when the source produced it (seconds on the QPC clock, 0 =
// unknown). Set per frame by the main loop; a frame sent over the pipe is
// always new and has no source clock.
static bool g_fg_source_fresh = true;
static double g_fg_source_seconds = 0.0;
static bool EnsurePresentFormat(bool hdr, bool pq = false);
static void CloseHdrResources();

static VideoHeader g_video_options = {};
// True once RunVideo has stored a stream header. --test and the Serve path (a
// 32-bit game on the feed pipe) never send one, and the NR parameter block has
// to fall back to the shipped defaults there instead of writing a zero profile
// that tells the runtime to do nothing.
static bool g_video_profile_set = false;
// Passes 2..N of the cascade, if the client has given them their own set
// (PPRM). `g_per_pass_set` false means "no set": every pass reads
// g_video_options, which is what a client that never sends PPRM gets, and
// also what ships by default. Pass 1 ALWAYS reads g_video_options - the set
// here describes the passes after the first, not a second profile.
static VideoPerPassCmd g_per_pass = {};
static bool g_per_pass_set = false;
static uint32_t g_last_eval_result = 0;
static bool     g_last_out_bypass = false;
// Which source the last frame presented: the neural result or the raw capture.
// FG's history is only valid inside one source, so the change of this flag is
// what resets the presenter - the bypass flag itself is true on every frame of
// the mode and resetting on it made the runtime interpolate nothing.
static bool     g_fg_source_bypass = false;
static bool g_live_force = false;   // --live: treat the stream as unbounded even with frame_count > 0

// Shared input frame (SHMI). Read-only view of the client's named section:
// the frame is uploaded to the GPU straight from here, so the payload never
// travels through the pipe and is never copied into a std::vector.
static HANDLE g_shm_handle = nullptr;
static const BYTE *g_shm_base = nullptr;
static size_t g_shm_bytes = 0;         // mapped length
static size_t g_shm_motion_off = 0;    // offset of the motion block (= colour capacity)

static void CloseSharedInput()
{
    if (g_shm_base != nullptr) { UnmapViewOfFile(g_shm_base); g_shm_base = nullptr; }
    if (g_shm_handle != nullptr) { CloseHandle(g_shm_handle); g_shm_handle = nullptr; }
    g_shm_bytes = 0;
    g_shm_motion_off = 0;
}

// ---------------------------------------------------------------------------
// Presentation window: the worker shows the NGX result itself, so the frame
// never goes back to the client. Kills the GPU->CPU readback, the return pipe
// and the client-side blit in one move.
// ---------------------------------------------------------------------------
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// Defined below, next to UploadVideoFrame.
static D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *r, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after);

static HWND                       g_present_hwnd;
// Where the overlay window belongs on the virtual desktop: the origin of the
// chosen monitor (the client puts it in NS_WINDOW_POS as "x,y"). Read on
// every OpenPresent - a monitor switch restarts the worker anyway.
static int                        g_present_x = 0;
static int                        g_present_y = 0;
static std::atomic<bool>          g_present_shown{false};      // shared with the FG presenter
static std::atomic<bool>          g_present_revealed{false};   // the first Present already happened
// The output no longer has the overlay's size (PresentModeActive): hidden
// until it has again, and nothing may show it before then.
static std::atomic<bool>          g_present_mismatch{false};
// The sizes match again, but the show waits for the next Present: showing
// first put the frame from before the mismatch on screen for one refresh
// (F9). Consumed by RevealOnFirstPresent, which every present path calls
// once its own Present has returned.
static std::atomic<bool>          g_present_reshow{false};
// The client watchdog (#195, #198): a client that stops talking - its main
// loop stalled on an overloaded GPU, a hang - left our topmost picture frozen
// over every window, and the only way out was killing the process. When no
// message has come for 10 s, a thread of its own hides the picture
// (ShowWindowAsync: the window belongs to the frame thread); the next message
// asks for it back through the ordinary re-show after a Present.
// NS_CLIENT_WATCHDOG_MS pins the wait (the tests).
static std::atomic<ULONGLONG>     g_client_last_msg{0};
static std::atomic<bool>          g_watchdog_hidden{false};
static RECT                       g_present_follow = {};   // where the target window was last seen
// Defined here rather than with the capture code below: the present window
// has to know whether one window is being captured, and which one, and this
// file is compiled top to bottom.
static bool                       g_wgc_active = false;
static HWND                       g_wgc_hwnd = nullptr;


static IDXGISwapChain3           *g_present_swap;
// R11: DWM releases the FG presenter on this handle, one vblank before the
// previous frame reaches the screen. Null = the wall-clock fallback path.
static HANDLE                     g_fg_waitable = nullptr;
// GetFrameLatencyWaitableObject hands out a handle the caller must close.
static void CloseFgWaitable()
{
    if (g_fg_waitable != nullptr) CloseHandle(g_fg_waitable);
    g_fg_waitable = nullptr;
}

// The swap chain's own queue. Every write into a back buffer, and every
// Present, goes through it - CopyToBackBuffer below and the FG presenter.
// On h.queue a frame due on screen queued behind whatever the worker had
// submitted first, which is usually the next frame's NR pass: measured at
// 4K with four passes, every real frame of FG 2x waited ~13 ms for its copy,
// generated frames at 3x/4x up to 24 ms, and at 4x one generated frame in
// nine missed its slot. It is also the queue DXGI stalls while the
// compositor still holds a back buffer, and that stall no longer holds up
// the network. High priority: one frame's copy fits in between the
// network's dispatches instead of after all of them.
static ID3D12CommandQueue        *g_present_queue = nullptr;
static ID3D12Fence               *g_present_fence = nullptr;
static UINT64                     g_present_fence_value = 0;
static ID3D12CommandAllocator    *g_present_alloc = nullptr;
static ID3D12GraphicsCommandList *g_present_list = nullptr;

// Created once, with the first overlay, and kept for the device's life. The
// list and fence are needed either way; if no queue of its own can be had,
// PresentQueue() hands out h.queue and everything runs where it always did.
static bool EnsurePresentQueue()
{
    if (g_present_list != nullptr) return true;
    if ((g_present_fence == nullptr &&
         FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_present_fence)))) ||
        (g_present_alloc == nullptr &&
         FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&g_present_alloc)))) ||
        FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_present_alloc,
                                        nullptr, IID_PPV_ARGS(&g_present_list))))
    {
        g_present_list = nullptr;
        Log("[present] the present list or fence could not be created");
        return false;
    }
    g_present_list->Close();
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(h.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_present_queue))))
    {
        g_present_queue = nullptr;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(h.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_present_queue))))
        {
            g_present_queue = nullptr;
            Log("[present] no queue of its own - frames go to the screen on the worker's");
            return true;
        }
        Log("[present] a high-priority queue was refused; the present queue runs at normal");
    }
    Log("[present] frames go to the screen on their own queue");
    return true;
}

static ID3D12CommandQueue *PresentQueue()
{
    return g_present_queue != nullptr ? g_present_queue : h.queue;
}

// Copy `source`, resting in `rest`, into the back buffer on the present queue
// and wait for it. The caller has already waited for the worker's list that
// produced `source`, so nothing on h.queue writes it meanwhile, and the
// source is back in `rest` when this returns.
static bool CopyToBackBuffer(ID3D12Resource *bb, ID3D12Resource *source,
                             D3D12_RESOURCE_STATES rest, const char *where)
{
    if (g_present_list == nullptr)
        return FailGpuWork(where, "command-error", E_POINTER);
    HRESULT hr = g_present_alloc->Reset();
    if (SUCCEEDED(hr)) hr = g_present_list->Reset(g_present_alloc, nullptr);
    if (FAILED(hr)) return FailGpuWork(where, "command-error", hr);
    const bool move = rest != D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_RESOURCE_BARRIER pre[] = {
        Transition(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
        Transition(source, rest, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g_present_list->ResourceBarrier(move ? 2 : 1, pre);
    g_present_list->CopyResource(bb, source);
    D3D12_RESOURCE_BARRIER post[] = {
        Transition(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
        Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, rest)};
    g_present_list->ResourceBarrier(move ? 2 : 1, post);
    hr = g_present_list->Close();
    if (FAILED(hr)) return FailGpuWork(where, "command-error", hr);
    ID3D12CommandList *lists[] = {g_present_list};
    PresentQueue()->ExecuteCommandLists(1, lists);
    const UINT64 v = ++g_present_fence_value;
    hr = PresentQueue()->Signal(g_present_fence, v);
    if (FAILED(hr)) return FailGpuWork(where, "fence-error", hr);
    return WaitFenceValue(g_present_fence, v, 2000, where);
}

// Nothing of ours in flight on the present queue: before ResizeBuffers and
// before the swap chain is released.
static void FlushPresentQueue(const char *where)
{
    if (g_present_queue == nullptr || g_present_fence == nullptr) return;
    const UINT64 v = ++g_present_fence_value;
    if (SUCCEEDED(g_present_queue->Signal(g_present_fence, v)))
        WaitFenceValue(g_present_fence, v, 2000, where, false);
}
// What the swap chain has already been told its colours mean. Asking DXGI
// every frame is both a waste and a way to fail on the SDR path, which has
// never made the call at all - see EnsurePresentFormat.
static DXGI_COLOR_SPACE_TYPE      g_present_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
static bool                       g_present_space_set = false;
static HANDLE                     g_present_thread;
static DWORD                      g_present_tid;
static UINT                       g_present_w, g_present_h;
static bool                       g_present_capturable;  // debug flag from WNDO
// The flags the present window was opened with, and whether the swap chain
// has to be built again before the next frame. See PresentStatus.
static uint32_t                   g_present_flags = 0;
// Atomic: the FG presenter thread sets it too (a mode change met on its own
// present), and the frame loop rebuilds on it.
static std::atomic<bool>          g_present_stale{false};

// Whether the picture window hides itself from screen capture.
//
// With Desktop Duplication as the input it MUST hide: otherwise the pipeline
// captures its own output and feeds on itself. With one window as the input
// there is no loop - the capture of a window is unaffected by anything drawn
// on top of it - so the flag comes off and an outside recorder can finally
// see the overlay. Called wherever the mode changes; a flag baked in at
// window creation would go stale on the next switch.
static void ApplyPresentAffinity()
{
    if (g_present_hwnd == nullptr) return;
    const bool hide = !(g_wgc_active || g_present_capturable);
    const DWORD want = hide ? WDA_EXCLUDEFROMCAPTURE : 0u /* WDA_NONE */;
    if (!SetWindowDisplayAffinity(g_present_hwnd, want))
        Log("[present] SetWindowDisplayAffinity(%lu) failed, err=%lu",
            want, GetLastError());
    else
        Log("[present] %s screen capture", hide ? "hidden from" : "VISIBLE to");
}

static volatile LONG              g_present_state;       // 0 = pending, 1 = window up, -1 = failed

static LRESULT CALLBACK PresentWndProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m)
    {
    // Clicks and hover fall through to whatever sits underneath. This replaces
    // WS_EX_TRANSPARENT: that style only makes a window click-through when it is
    // also WS_EX_LAYERED, and a layered window cannot host a flip-model
    // swapchain (CreateSwapChainForHwnd fails with DXGI_ERROR_INVALID_CALL).
    case WM_NCHITTEST:     return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND:    return 1;
    // The window belongs to THIS thread and only this thread can destroy
    // it. It used to hide instead, which left ClosePresent with nothing
    // that could ever take the window down - see ClosePresent (audit).
    case WM_CLOSE:         DestroyWindow(w); return 0;
    case WM_DESTROY:       PostQuitMessage(0); return 0;
    default: break;
    }
    return DefWindowProcW(w, m, wp, lp);
}

// The window lives on its own thread with its own message loop: the main thread
// spends its life blocked in ReadExact on stdin and would never pump messages,
// which Windows reports as a hung window after a few seconds.
// NS_WINDOW_POS: where to put the overlay window, "x,y" in virtual-desktop
// pixels. Without it the window was created at (0,0) - the primary monitor -
// while the chosen monitor can sit at a nonzero origin: the picture landed on
// the wrong screen (#28, #33).
static void ReadPresentOrigin()
{
    g_present_x = 0;
    g_present_y = 0;
    char buf[32] = {};
    const DWORD got = GetEnvironmentVariableA("NS_WINDOW_POS", buf, sizeof(buf));
    if (got == 0 || got >= sizeof(buf)) return;
    int x = 0, y = 0;
    if (sscanf_s(buf, "%d,%d", &x, &y) == 2) { g_present_x = x; g_present_y = y; }
}

static DWORD WINAPI PresentWindowThread(LPVOID)
{
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = PresentWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"NeuralScreenPresent";
    RegisterClassExW(&wc);   // duplicate registration is harmless: it just fails

    // WS_EX_TRANSPARENT on top of HTTRANSPARENT: the hit test alone was not
    // enough for the system - the click still went to the overlay (measured by
    // injecting a click, _work/test_present_clickthrough.py).
    g_present_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT,
        wc.lpszClassName, L"NeuralScreen", WS_POPUP,
        g_present_x, g_present_y, static_cast<int>(g_present_w), static_cast<int>(g_present_h),
        nullptr, nullptr, wc.hInstance, nullptr);
    if (g_present_hwnd == nullptr)
    {
        Log("[present] CreateWindowEx failed, err=%lu", GetLastError());
        InterlockedExchange(&g_present_state, -1);
        return 0;
    }
    // Hidden from screen capture unless a single window is the input (or the
    // debug flag says otherwise) - see ApplyPresentAffinity.
    ApplyPresentAffinity();

    // The window stays HIDDEN until the first successful Present: showing a
    // blank topmost window during the NGX warm-up flashes black over the
    // desktop on every start and on every one-window mode switch (user:
    // screen flashes black). Revealed by RevealOnFirstPresent below.
    SetWindowPos(g_present_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE | SWP_HIDEWINDOW);
    InterlockedExchange(&g_present_state, 1);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}

static void ClosePresent()
{
    CloseFgResources();
    // The FG presenter has stopped and the ordinary paths wait for their own
    // copies; what can still be queued there is Present itself.
    FlushPresentQueue("present-close");
    if (g_present_swap != nullptr) { g_present_swap->Release(); g_present_swap = nullptr; }
    CloseFgWaitable();
    // Only the thread that created the window can destroy it. This used to
    // post WM_QUIT to the thread FIRST, which ended the message loop before
    // the WM_CLOSE behind it could be dispatched, and then called
    // DestroyWindow from here - which fails across threads, silently. The
    // handle was nulled anyway, so a hidden, topmost, click-through window
    // survived with nothing left able to destroy it: one per mode switch.
    // And FindWindowW(L"NeuralScreenPresent", L"NeuralScreen") - how the HUD
    // is kept above the picture - would happily find a dead one (audit).
    //
    // So: ask the window to close, and let its own thread do the work. Its
    // WM_CLOSE destroys, WM_DESTROY posts the quit, the loop ends.
    if (g_present_hwnd != nullptr) PostMessageW(g_present_hwnd, WM_CLOSE, 0, 0);
    if (g_present_thread != nullptr)
    {
        if (WaitForSingleObject(g_present_thread, 2000) != WAIT_OBJECT_0)
        {
            // It never got there - the window may not exist yet, or the
            // thread is stuck. End the loop the blunt way, and say so:
            // a window left behind here is exactly what this avoids.
            Log("[present] the window thread did not exit on WM_CLOSE");
            if (g_present_tid != 0) PostThreadMessageW(g_present_tid, WM_QUIT, 0, 0);
            WaitForSingleObject(g_present_thread, 1000);
        }
        CloseHandle(g_present_thread);
        g_present_thread = nullptr;
    }
    g_present_hwnd = nullptr;
    g_present_tid = 0;
    g_present_w = g_present_h = 0;
    g_present_state = 0;
    // A fresh OpenPresent starts a fresh window: the reveal-on-first-Present
    // logic must run again (user: blank flash on mode switches).
    g_present_shown = false;
    g_present_revealed = false;
    g_present_mismatch = false;
    g_present_reshow = false;
    // ...and a fresh window is not where the target is: it opens at
    // NS_WINDOW_POS. Forget the target's last rect, or a follower that sees
    // an unmoved target never places the new window - after a mode-change
    // rebuild the picture sat in the monitor's corner until the target moved.
    g_present_follow = RECT{};
    // A fresh swap chain knows nothing about its colour space either.
    g_present_space_set = false;
    g_present_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    g_hdr_refused = false;
}

static bool OpenPresent(UINT width, UINT height, uint32_t flags)
{
    ClosePresent();
    if (width < 64 || height < 64 || width > 7680 || height > 4320)
    {
        Log("[present] refused: implausible window size %ux%u", width, height);
        return false;
    }
    g_present_w = width;
    g_present_h = height;
    ReadPresentOrigin();
    g_present_capturable = (flags & WINDOW_FLAG_CAPTURABLE) != 0;
    g_present_flags = flags;
    g_present_stale = false;
    g_present_state = 0;
    g_present_thread = CreateThread(nullptr, 0, PresentWindowThread, nullptr, 0, &g_present_tid);
    if (g_present_thread == nullptr) { Log("[present] CreateThread failed"); return false; }
    for (int i = 0; i < 500 && g_present_state == 0; ++i) Sleep(4);   // up to 2 s for the window
    if (g_present_state != 1) { Log("[present] window did not come up"); ClosePresent(); return false; }

    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    auto create_factory = dxgi ? reinterpret_cast<PFN_CreateDXGIFactory1_>(
                                     GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (create_factory == nullptr) { Log("[present] CreateDXGIFactory1 missing"); ClosePresent(); return false; }
    IDXGIFactory2 *factory = nullptr;
    HRESULT hr = create_factory(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory));
    if (FAILED(hr)) { Log("[present] CreateDXGIFactory1 failed 0x%08X", hr); ClosePresent(); return false; }

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width       = width;
    sd.Height      = height;
    sd.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;   // must match VideoState::output for CopyResource
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // R11: three buffers with a frame-latency waitable object - the FG
    // presenter waits on DWM's release before it presents, which paces it
    // to the compositor instead of wall-clock deadlines that drift.
    sd.BufferCount = 3;
    sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    // The waitable object exists only on a chain CREATED with this flag, and
    // ResizeBuffers keeps whatever the chain was created with - it cannot be
    // added later. Without it FgStart's SetMaximumFrameLatency(1) was refused
    // and the FG presenter always fell back to the clock. Created with it, the
    // chain's latency is 1, which is what flickered the ordinary path in R13;
    // it goes back to the default 3 right after the create, below.
    sd.Flags       = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1 *sc1 = nullptr;
    // The swapchain must be created on the very queue that will write the back
    // buffer. That is the present queue, not the one NGX submits on: nothing
    // but CopyToBackBuffer and the FG presenter writes a back buffer, and
    // both do it there.
    if (!EnsurePresentQueue()) { factory->Release(); ClosePresent(); return false; }
    hr = factory->CreateSwapChainForHwnd(PresentQueue(), g_present_hwnd, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr) || sc1 == nullptr)
    {
        Log("[present] CreateSwapChainForHwnd failed 0x%08X", hr);
        factory->Release(); ClosePresent(); return false;
    }
    factory->MakeWindowAssociation(g_present_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    factory->Release();
    // R11: latency 1 + the waitable object - but ONLY while Frame
    // Generation owns the present loop. The ordinary NR path presents
    // Present(0,0) per frame without consuming the waitable: with latency 1
    // the swapchain would queue one present and every ordinary present
    // would block or drop unpredictably against the compositor - the
    // fullscreen flicker. Default latency while NR runs; latency 1 is set
    // by FgStart (the FG thread consumes the releases) and restored to the
    // default by FgStop.
    IDXGISwapChain2 *sc2 = nullptr;
    hr = sc1->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void **>(&sc2));
    if (SUCCEEDED(hr) && sc2 != nullptr)
    {
        // The default a chain without the waitable flag has - see sd.Flags.
        const HRESULT latency = sc2->SetMaximumFrameLatency(3);
        if (FAILED(latency))
            Log("[present] the default frame latency was refused 0x%08X",
                static_cast<unsigned>(latency));
        sc2->Release();
    }
    CloseFgWaitable();
    hr = sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&g_present_swap));
    sc1->Release();
    if (FAILED(hr) || g_present_swap == nullptr)
    {
        Log("[present] IDXGISwapChain3 unavailable 0x%08X", hr);
        ClosePresent(); return false;
    }
    // Click-through. The order follows the working recipe from display.py:
    // style -> SetLayeredWindowAttributes -> SWP_FRAMECHANGED. Neither
    // HTTRANSPARENT nor WS_EX_TRANSPARENT alone lets the click through
    // (measured by injection, _work/test_present_clickthrough.py) -
    // WS_EX_LAYERED is required. The styles are set AFTER the swapchain is
    // created: CreateSwapChainForHwnd refuses a layered window, while an
    // already created chain keeps working.
    const LONG ex = GetWindowLongW(g_present_hwnd, GWL_EXSTYLE);
    SetWindowLongW(g_present_hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED | WS_EX_TRANSPARENT);
    if (!SetLayeredWindowAttributes(g_present_hwnd, 0, 255, LWA_ALPHA))
        Log("[present] SetLayeredWindowAttributes failed, err=%lu", GetLastError());
    SetWindowPos(g_present_hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);

    Log("[present] overlay %ux%u ready (flip-discard, layered click-through%s)",
        width, height, g_present_capturable ? ", CAPTURABLE" : ", hidden from capture");
    return true;
}

static bool ShowPresentBelowPanel();   // defined next to RevealOnFirstPresent

// True when the result can go straight to the overlay instead of the client.
static bool PresentModeActive(const VideoState &v)
{
    if (g_present_swap == nullptr) return false;
    // One line per mismatch episode rather than one per process (F9): a
    // session that resizes twice has two episodes, and the second one is
    // otherwise silent in the log exactly when someone is reading it.
    static bool warned = false;
    const UINT ow = v.upscale ? v.full_w : v.w;
    const UINT oh = v.upscale ? v.full_h : v.hgt;
    if (ow != g_present_w || oh != g_present_h)
    {
        if (!warned)
        {
            warned = true;
            Log("[present] output %ux%u does not match overlay %ux%u -- falling back to "
                "sending pixels to the client", ow, oh, g_present_w, g_present_h);
        }
        // A size change makes the overlay stale, not the pipeline: the client
        // rebuilds on its own when the window moves/resizes, and a one-time
        // warning is enough. The overlay must stay hidden rather than show a
        // stale-sized picture (audit C++ M1) - hidden, not just marked so:
        // clearing the flag alone left the last frame frozen on screen, and
        // in window mode FollowCapturedWindow took the cleared flag for a
        // minimise and showed the window again on the next frame.
        g_present_mismatch = true;
        if (g_present_shown && g_present_hwnd != nullptr)
        {
            ShowWindow(g_present_hwnd, SW_HIDE);
            Log("[present] the overlay is hidden until the output has its size again");
        }
        g_present_shown = false;
        return false;
    }
    if (g_present_mismatch)
    {
        g_present_mismatch = false;
        warned = false;             // one line per mismatch episode, not per process
        // Desktop mode has no follower to bring it back, so it ASKS for the
        // show here - and the show itself happens after the next Present (F9).
        // Showing it in this function put the picture on screen before the
        // frame was presented, so the frame from before the mismatch was what
        // the compositor had to show for one refresh.
        // Window mode leaves it to FollowCapturedWindow, which also knows
        // about a minimised target.
        if (!g_wgc_active && !g_present_shown && g_present_hwnd != nullptr
            && g_present_revealed)
            g_present_reshow = true;
    }
    return true;
}

// One-window mode: keep the overlay exactly on the window being processed.
//
// The position is followed here, in the worker, because the worker is what
// knows which window it captures - and it is two cheap calls plus a
// SetWindowPos only when the window actually moved. The SIZE is deliberately
// left alone (SWP_NOSIZE): the swap chain, the textures and the client's
// shared memory are all built for one frame size, so a resize means rebuilding
// the pipeline, which only the client can do. Until it does, the picture keeps
// the old size in the corner of the window.
static void FollowCapturedWindow()
{
    if (!g_wgc_active || g_present_hwnd == nullptr || g_wgc_hwnd == nullptr) return;
    if (!IsWindow(g_wgc_hwnd)) return;      // the client notices and switches back
    if (IsIconic(g_wgc_hwnd))
    {
        // Minimised: the capture falls silent, so the overlay gets out of the
        // way instead of hanging a frozen frame over whatever is underneath.
        if (g_present_shown)
        {
            ShowWindow(g_present_hwnd, SW_HIDE);
            g_present_shown = false;
            Log("[wgc] the window is minimised - the overlay is hidden");
        }
        return;
    }
    RECT r = {};
    // DWMWA_EXTENDED_FRAME_BOUNDS, not GetWindowRect: the latter includes the
    // invisible resize border, so the overlay would sit several pixels off
    // and the picture would not line up with the window under it. This is
    // also the rectangle Windows Graphics Capture hands over.
    if (FAILED(DwmGetWindowAttribute(g_wgc_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                     &r, sizeof(r))) &&
        !GetWindowRect(g_wgc_hwnd, &r))
        return;
    // Follow the size, but never stretch stale content. Two failure modes
    // measured on the real path (user, 14.09):
    //   * SWP_NOSIZE (the old behaviour): after a shrink the window's
    //     bottom/right part hung over the desktop with stale pixels - the
    //     trail of copies.
    //   * following the size with the OLD buffer (the first attempt): the
    //     compositor stretched the old-size capture into the new rect and
    //     kept re-stretching it at every intermediate drag size - the
    //     picture shimmered for the whole stability wait.
    // So the window keeps the buffer's own size, and a buffer that is
    // SMALLER than the target sits in its top-left corner, inside the rect.
    // A buffer that is LARGER than the target cannot be shown: it used to be
    // placed anyway - the origin "clamp" moved it left and then straight
    // back, so it hung past the right and bottom edges, the trail of copies
    // again. Until the client's live resize lands the new size, the overlay
    // gets out of the way, as it does for a minimised window.
    //
    // "Larger" is against the surface the buffer is presented on, not the
    // frame alone: on Windows 10 the capture carries the invisible resize
    // border and the frame does not, so a literal comparison hid the overlay
    // for EVERY window and the effect never came back (#139). The border is
    // measured here, in the same step. The decision itself lives in
    // present_follow.h, so it is driven with real numbers by its own harness
    // (tests/present_follow_check.cpp) instead of only being read as source.
    const UINT bw = g_present_w, bh = g_present_h;
    const UINT rw = (UINT)(r.right - r.left), rh = (UINT)(r.bottom - r.top);
    RECT wr = {};
    const bool capture_known = GetWindowRect(g_wgc_hwnd, &wr) != 0;
    const UINT slack_w = ns_present_follow::CaptureSlack(
        wr.right - wr.left, (std::int32_t)rw, capture_known);
    const UINT slack_h = ns_present_follow::CaptureSlack(
        wr.bottom - wr.top, (std::int32_t)rh, capture_known);
    if (ns_present_follow::DecideForStep(bw, bh, rw, rh, slack_w, slack_h) ==
        ns_present_follow::Verdict::Hide)
    {
        if (g_present_shown)
        {
            ShowWindow(g_present_hwnd, SW_HIDE);
            g_present_shown = false;
            Log("[wgc] the window is %ux%u (+%ux%u over the frame) and the "
                "picture is %ux%u - the overlay is hidden until the resize "
                "lands", rw, rh, slack_w, slack_h, bw, bh);
        }
        return;
    }
    if (r.left != g_present_follow.left || r.top != g_present_follow.top ||
        r.right != g_present_follow.right || r.bottom != g_present_follow.bottom)
    {
        g_present_follow = r;
        // The buffer fits: its own size (the exact size once the live resize
        // has landed), in the target's top-left corner.
        const int left = r.left, top = r.top;
        const UINT w = bw, hgt = bh;
        // A move, never a raise: the window keeps its place inside the
        // topmost band (SWP_NOZORDER), and the raise stays the client HUD
        // raise's business (P3 ownership). The previous shape had this
        // inverted - it kept the z-order only when the picture was ALREADY on
        // top and re-inserted it at HWND_TOPMOST exactly when something (the
        // panel, normally) was above it, so every follow step of a moving or
        // resizing window put the picture over the open panel (#96: "in
        // window mode the processed window is always on top of everything,
        // even the NR UI").
        SetWindowPos(g_present_hwnd, nullptr, left, top, w, hgt,
                     SWP_NOACTIVATE | SWP_NOZORDER);
    }
    // Shown only once it is in place (it used to come back one frame at the
    // position it was hidden from), and never while the output does not have
    // its size (PresentModeActive keeps it hidden until it does). And not
    // here: this runs BEFORE the frame's present, so showing now put the
    // frame from before the minimise on screen for a refresh (F9 was fixed
    // for the desktop only). The re-show is left to RevealOnFirstPresent,
    // right after this frame's Present.
    if (!g_present_shown && g_present_revealed && !g_present_mismatch && !g_present_reshow)
    {
        g_present_reshow = true;
        Log("[wgc] the window is back - the overlay is shown after this frame");
    }
}

// Come back on top now and then. A game that goes fullscreen raises its own
// window above every topmost window, ours included, and the picture would
// stay underneath for as long as the game runs. Rare on purpose: the client
// re-asserts the HUD above us much more often, and doing this every frame
// would leave the HUD blinking under the picture.
// The check is "is the topmost window ours?" - in the steady state the
// answer is yes (both our windows are topmost), so this is zero
// SetWindowPos calls and no DWM flicker. A borderless game (Cyberpunk)
// keeps itself on top and would hide the picture forever without this.
//
// SHELL CHROME AND OUR OWN PROGRAM ARE NOT "SOMETHING THAT TOOK THE TOP".
// Raising the picture above them is what pushed it over the client's panel and
// made the panel flash, and the reporter's own log names both cases (#107):
//
//     06:24:08  [z] foreign-above-hud  class='#32770' title='Save As'  pid=46044
//     06:22:40  [z] foreign-above-hud  class='Shell_TrayWnd'           pid=8020
//
// pid 46044 is the client itself - the Save As dialog is its modal window, the
// one the user is looking at while the screenshot is being saved. pid 8020 is
// the shell: Shell_TrayWnd, its flyouts (XamlExplorerHostIslandWindow,
// tooltips_class32) and SysDragImage, which take the topmost slot whenever the
// pointer touches the taskbar. Every one of those made this function raise the
// picture; the client's guard then put the HUD back one to three refreshes
// later, and that is the flash in #96 and #107. Measured in that session: 18
// losses of the top, 17 of them a foreign window, five of them the dialog.
//
// A real application window still raises the picture, which is the case this
// exists for. A hidden window cannot cover anything, so it is skipped too.
static HWND HudWindow();   // defined below; the pid of the panel is its owner

// The process that owns the shell's desktop window (explorer). Read on every
// call - this runs once per 300 frames: explorer can restart under a running
// session, and a pid cached before that (or a 0 cached before the shell was
// up, at autostart) made the new taskbar read as a stranger that took the top.
static DWORD ShellProcessId()
{
    const HWND shell = GetShellWindow();
    DWORD pid = 0;
    if (shell != nullptr) GetWindowThreadProcessId(shell, &pid);
    return pid;
}

// The process that owns the panel - the client. Its own dialogs and helpers
// are part of the program the user is driving, not a window that covered us.
static DWORD HudProcessId()
{
    const HWND hud = HudWindow();
    if (hud == nullptr) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(hud, &pid);
    return pid;
}

static bool PanelTopmost(HWND hud);   // defined next to RevealOnFirstPresent

// The raise of the panel and the picture under it, off the frame thread. The
// panel belongs to the client, and SetWindowPos on another thread's window
// SENDS it WM_WINDOWPOSCHANGING and waits until that thread pumps. The client
// pumps between frames, but not while it waits for one of our acks - so the
// frame thread stood in SetWindowPos until the client's 15-20 s ack timeout
// declared this worker dead (pre-release audit). Done here, the order is the
// same (panel up, then the picture inserted right under it) and a client that
// is busy delays only the raise. The last request wins; the thread lives as
// long as the process.
static void RaisePanelAndPicture(HWND hud, HWND picture)
{
    static std::mutex mutex;
    static std::condition_variable wake;
    static HWND want_hud = nullptr, want_picture = nullptr;
    static bool pending = false;
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread([] {
            for (;;)
            {
                HWND panel = nullptr, pic = nullptr;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    wake.wait(lock, [] { return pending; });
                    panel = want_hud; pic = want_picture; pending = false;
                }
                SetWindowPos(panel, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                SetWindowPos(pic, panel, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }).detach();
    });
    {
        std::lock_guard<std::mutex> lock(mutex);
        want_hud = hud; want_picture = picture; pending = true;
    }
    wake.notify_one();
}

static void ReassertPresentTopmost()
{
    if (g_present_hwnd == nullptr) return;
    static uint32_t tick = 0;
    if ((++tick % 300) != 0) return;
    RECT picture = {};
    if (!IsWindowVisible(g_present_hwnd) || !GetWindowRect(g_present_hwnd, &picture))
        return;  // hidden (a minimised target): nothing to keep on top
    const DWORD shell = ShellProcessId();
    const DWORD client = HudProcessId();
    const uint32_t self = static_cast<uint32_t>(GetCurrentProcessId());
    // Walk DOWN from the top of the stack to the picture, and let the first
    // window that could really cover it decide. Only the top window used to
    // be read, and the top of a busy desktop is DWM's and the shell's helpers:
    // a visible 1x1 ThumbnailDeviceHelperWnd, Narrator's 20x20 at -40000, a
    // cloaked Start or Search host (not explorer's pid). Every one of them
    // read as "something took the top" and raised the picture over the open
    // panel every 300 frames - #96, the panel blinking away in fullscreen on
    // a desktop whose first sixteen entries were fifteen helpers. The bound
    // is the client walk's (display.py).
    HWND w = GetTopWindow(nullptr);
    for (int step = 0; w != nullptr && w != g_present_hwnd && step < 512;
         ++step, w = GetWindow(w, GW_HWNDNEXT))
    {
        wchar_t cls[64] = {};
        // Our windows never decide: the panel (pygame) sits above the picture
        // by design, and the client's HUD raise owns that order (v1.10-review
        // P3). A window between the panel and the picture still covers the
        // picture, so the walk goes on past the panel instead of stopping.
        if (GetClassNameW(w, cls, 64) > 0
            && (wcscmp(cls, L"pygame") == 0 || wcscmp(cls, L"NeuralScreenPresent") == 0))
            continue;
        if (!IsWindowVisible(w))
            continue;  // a hidden window cannot cover anything
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
            && cloaked != 0)
            continue;  // DWM draws none of it: an immersive host on another desktop, or asleep
        RECT r = {}, both = {};
        if (!GetWindowRect(w, &r) || r.right - r.left < 16 || r.bottom - r.top < 16)
            continue;  // IME entries and helpers: too small to cover the picture
        if (!IntersectRect(&both, &r, &picture))
            continue;  // on another monitor, or beside the picture: covers nothing
        // Whose window is this? The shell's and the client's own are the
        // desktop and the program we draw over, not a window that took our
        // place - and their flyouts and dialogs must stay above the picture.
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid != 0 && ((shell != 0 && pid == shell) || pid == self ||
                         (client != 0 && pid == client)))
        {
            // Said ONCE per reason, not every 300 frames: a user's log is read
            // by a person, and this state persists for as long as the taskbar
            // is being used or a dialog is open.
            static DWORD last_skip_pid = 0;
            if (pid != last_skip_pid)
            {
                last_skip_pid = pid;
                Log("[z] present left as is: the top window belongs to %s (pid=%lu) - "
                    "the picture is not raised over the shell or our own program",
                    pid == self ? "this process" : (pid == shell ? "the shell" : "the client"),
                    static_cast<unsigned long>(pid));
            }
            return;
        }
        // A real application window over the picture: the borderless-game case
        // this function exists for. Named once per window - the raise used to
        // be the one z-order decision the log never recorded.
        static HWND last_raised = nullptr;
        if (w != last_raised)
        {
            last_raised = w;
            Log("[z] picture raised: covered by hwnd=0x%p pid=%lu class='%ls' "
                "rect=(%ld,%ld,%ld,%ld)", static_cast<void *>(w),
                static_cast<unsigned long>(pid), cls, r.left, r.top, r.right, r.bottom);
        }
        // The panel goes up first and the picture is inserted directly below
        // it: the same one-step order as the reveal, so there is no moment with
        // the picture over the panel for a refresh to catch. No usable panel:
        // the plain raise, as before.
        const HWND hud = HudWindow();
        if (PanelTopmost(hud))
            RaisePanelAndPicture(hud, g_present_hwnd);
        else
            SetWindowPos(g_present_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }
}

// Keep the picture on the panel's virtual desktop. The client moves its own
// windows after the taskbar button (display.follow_taskbar_desktop, #93), but
// MoveWindowToDesktop only works on the calling process's windows - it refused
// the picture, and after "Move to desktop 2" in Task View the panel went and
// the picture stayed behind. So the worker moves its own window, once per 300
// frames, and only when the two disagree.
// The public IVirtualDesktopManager, declared here rather than taken from
// shobjidl_core.h: that header's PS_* enumerators collide with this file's
// profiler stages. Same IID, CLSID and vtable order as the SDK's.
struct __declspec(uuid("a5cd92ff-29be-454c-8d04-d82879fb3f1b")) INsVirtualDesktopManager
    : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE IsWindowOnCurrentVirtualDesktop(HWND, BOOL *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetWindowDesktopId(HWND, GUID *) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveWindowToDesktop(HWND, REFGUID) = 0;
};
static const CLSID kVirtualDesktopManagerClsid =
    {0xaa509086, 0x5ca9, 0x4c25, {0x8f, 0x95, 0x58, 0x9d, 0x3c, 0x07, 0xb4, 0x8a}};

static void FollowPanelDesktop()
{
    if (g_present_hwnd == nullptr) return;
    static uint32_t tick = 0;
    if ((++tick % 300) != 0) return;
    static INsVirtualDesktopManager *manager = nullptr;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        // MTA like the WinRT capture; S_FALSE when this thread already is.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(CoCreateInstance(kVirtualDesktopManagerClsid, nullptr,
                                    CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager))))
            manager = nullptr;
    }
    if (manager == nullptr) return;
    const HWND hud = HudWindow();
    if (hud == nullptr || !IsWindow(hud)) return;
    GUID want = {}, have = {};
    if (FAILED(manager->GetWindowDesktopId(hud, &want)) || IsEqualGUID(want, GUID{}) ||
        FAILED(manager->GetWindowDesktopId(g_present_hwnd, &have)) || IsEqualGUID(want, have))
        return;
    const HRESULT hr = manager->MoveWindowToDesktop(g_present_hwnd, want);
    Log("[z] the picture follows the panel to its virtual desktop (0x%08X)",
        static_cast<unsigned>(hr));
}

// Show the present window on its first successful Present.
//
// The window is created hidden (PresentWindowThread) so a blank topmost
// window never flashes over the desktop during the NGX warm-up. The first
// frame that actually presents is the moment the window becomes visible -
// it appears with a picture already on it (user: screen flashes black on
// startup and on one-window mode switches).
// The process that started this worker - the client. Looked up once.
static DWORD ParentProcessId()
{
    static DWORD cached = 0;
    static bool looked = false;
    if (looked) return cached;
    looked = true;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    const DWORD self = GetCurrentProcessId();
    for (BOOL ok = Process32FirstW(snap, &entry); ok; ok = Process32NextW(snap, &entry))
        if (entry.th32ProcessID == self) { cached = entry.th32ParentProcessID; break; }
    CloseHandle(snap);
    return cached;
}

// The client's panel found by its owner: the pygame window of the parent.
static HWND FindClientPanel(DWORD client)
{
    if (client == 0) return nullptr;
    struct Search { DWORD pid; HWND found; } search = {client, nullptr};
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        auto *search = reinterpret_cast<Search *>(p);
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        wchar_t cls[16] = {};
        if (pid == search->pid && GetClassNameW(w, cls, 16) > 0 &&
            wcscmp(cls, L"pygame") == 0)
        { search->found = w; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// The parent's panel, published by it in NS_HUD_HWND and read once. The
// picture goes directly below this window when it is revealed.
//
// When the published handle stops naming a window - the client rebuilt its
// display without restarting this worker - the panel is looked up again by
// its owner instead of being "no panel" for the rest of the worker's life:
// that fallback showed the picture over the panel on every re-show and let
// the client's own Save As dialog read as a stranger (HudProcessId() == 0).
static HWND HudWindow()
{
    static HWND cached = reinterpret_cast<HWND>(-1);
    static bool published = false;
    if (cached == reinterpret_cast<HWND>(-1))
    {
        char buf[32] = {0};
        const DWORD got = GetEnvironmentVariableA("NS_HUD_HWND", buf,
                                                  static_cast<DWORD>(sizeof(buf)));
        cached = nullptr;
        if (got > 0 && got < sizeof(buf))
        {
            const unsigned long long v = strtoull(buf, nullptr, 10);
            if (v != 0ull) cached = reinterpret_cast<HWND>(
                static_cast<uintptr_t>(v));
        }
        published = cached != nullptr;
    }
    // Nothing published (a worker started on its own) stays "no panel", as
    // it always did; only a handle that WAS published and went stale is
    // looked up again, on every call until the new panel exists.
    if (!published || (cached != nullptr && IsWindow(cached))) return cached;
    const HWND found = FindClientPanel(ParentProcessId());
    if (found != cached)
        Log("[z] the published panel handle is gone; %s",
            found != nullptr ? "found the client's panel again by its owner"
                             : "the client has no panel window now");
    cached = found;
    return cached;
}

// A panel the picture can be inserted after: it exists and it is topmost.
// SetWindowPos placed after a NON-topmost window drops the picture out of the
// topmost band, and it would go behind other applications - much worse than a
// flash. A stale handle (a set_mode can hand the parent a different window)
// is not usable either.
static bool PanelTopmost(HWND hud)
{
    return hud != nullptr && IsWindow(hud) &&
        (GetWindowLongPtrW(hud, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

// Show (or re-show) the picture directly BELOW the panel, in one operation.
// False when there is no usable panel; the caller falls back to a plain show.
static bool ShowPresentBelowPanel()
{
    const HWND hud = HudWindow();
    if (!PanelTopmost(hud)) return false;
    SetWindowPos(g_present_hwnd, hud, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return true;
}

static bool CapturedWindowMinimised();   // defined with the WGC state, below

static void RevealOnFirstPresent()
{
    if (g_present_hwnd == nullptr) return;
    // The sizes match again after a mismatch (F9): PresentModeActive has
    // already asked for the re-show and this call is the first one since that
    // frame's Present returned, so the picture that goes on screen is the one
    // just presented. Showing it there instead put the pre-mismatch frame on
    // screen for one refresh - the overlay was visible and still carried the
    // old picture, which is what the log called "one frame early".
    if (g_present_reshow && !g_present_shown && g_present_revealed)
    {
        g_present_reshow = false;
        const bool below = ShowPresentBelowPanel();
        if (!below) ShowWindow(g_present_hwnd, SW_SHOWNOACTIVATE);
        g_present_shown = true;
        Log("[present] the output has the overlay's size again - shown");
        return;
    }
    if (g_present_revealed) return;
    // Not over a minimised target: a rebuild while the captured window is
    // minimised would show the picture over the desktop. The first present
    // after it comes back reveals it (FollowCapturedWindow shows only a
    // window that was revealed once).
    if (CapturedWindowMinimised()) return;
    // Shown directly BELOW the parent's panel rather than on top of it.
    //
    // ShowWindow puts a topmost window above every other topmost window, and
    // this one covers the whole monitor - so the panel vanished for as long
    // as it took the parent's z-order guard to notice and put it back.
    // Measured in a reporter's package (#89, v1.17.0): nine reveals, nine
    // `[z] picture-above-hud` lines, one to one, corrected 10-55 ms later.
    // That is one to three monitor refreshes with no panel, which is exactly
    // the single-refresh flash another reporter measured frame by frame in
    // his own video (#107).
    //
    // Inserting after the panel shows and orders the window in ONE operation,
    // so there is no moment in between to be caught (ShowPresentBelowPanel;
    // PanelTopmost says why the panel must be topmost). Without a usable
    // panel, fall back to what we did before and let the guard do its work.
    const bool usable = ShowPresentBelowPanel();
    if (!usable)
        ShowWindow(g_present_hwnd, SW_SHOWNOACTIVATE);
    g_present_shown = true;
    g_present_revealed = true;
    Log("[present] window revealed on the first Present (%s)",
        usable ? "below the panel" : "on top - no usable panel handle");
}

// Present answered - now read the answer properly.
//
// DXGI_STATUS_MODE_CHANGED and DXGI_STATUS_MODE_CHANGE_IN_PROGRESS are
// SUCCESS codes. SUCCEEDED() is true for them, so a present into a swap
// chain the desktop has moved out from under "worked", and every frame
// after it went somewhere nobody was looking. A reporter switched the
// output's colour depth from 8 to 10 bits while the program was running
// and the picture went black and stayed black (#58) - that is a mode
// change with no resolution change behind it, so nothing else in the
// program had any reason to notice.
//
// DXGI_STATUS_OCCLUDED means the window is fully covered: the frame was
// dropped on purpose, the chain is fine, and presenting again is right.
static bool PresentStatus(HRESULT hr, const char *where)
{
    if (TestFailureOnce("present")) hr = DXGI_ERROR_INVALID_CALL;
    if (hr == DXGI_STATUS_MODE_CHANGED || hr == DXGI_STATUS_MODE_CHANGE_IN_PROGRESS)
    {
        Log("[present] %s: the display mode changed under the swap chain "
            "(0x%08X) - rebuilding the window", where, (unsigned)hr);
        g_present_stale = true;
        return true;        // this frame is lost; the next one is not
    }
    if (FAILED(hr))
    {
        Log("[present] %s failed 0x%08X", where, (unsigned)hr);
        return FailGpuWork("present", "present-error", hr);
    }
    return true;
}

// A mode change left the chain behind (see PresentStatus): build the window
// again before anything touches it. Every present path calls this, including
// the bypass and the HDR one - a black screen after switching the output's
// colour depth does not care which of them was drawing.
static bool RebuildPresentIfStale()
{
    if (!g_present_stale || g_present_w == 0) return true;
    const UINT w = g_present_w, h = g_present_h;
    const uint32_t flags = g_present_flags;
    ClosePresent();
    if (!OpenPresent(w, h, flags))
    { Log("[present] could not rebuild after the mode change"); return false; }
    return true;
}

// FRAME_FLAG_EARLY_REPLY: the OUT1 this frame owes the client, which
// PresentFrame writes the moment the present list is on the queue. The present
// itself (the fence wait, Present) then overlaps the client's next iteration;
// nothing is reordered - the worker still reads the next message only after
// this frame is on screen.
static struct EarlyReply
{
    bool armed = false, sent = false, failed = false;
    uint32_t index = 0;
    int64_t pts = 0;
} g_early_reply;
static void SendEarlyReply();   // defined next to WriteExact, below

#include "lens.inl"
#include "badge.inl"

static bool PresentFrame(VideoState &v, UINT64 *submitted = nullptr)
{
    if (!RebuildPresentIfStale()) return false;
    if (submitted) *submitted = 0;
    // A display that refused HDR clears g_hdr_capture: the frame goes out as SDR.
    if (g_hdr_capture)
    {
        const bool ok = PresentHdr(v, false, true, submitted);
        if (ok || g_hdr_capture) return ok;
    }
    // Only when HDR compatibility is on. With it off there is nothing to put
    // back: the swap chain was created R8G8B8A8 and no HDR frame has ever
    // touched it, so the call has nothing to do - and it is not free. 1.8.0
    // ran it in front of every ordinary present, which put a SetColorSpace1
    // into a path that had never made one, and a reporter on a hybrid laptop
    // with an external monitor got a flicker on every cursor move that 1.7.0
    // did not have (#58). An explicit colour space makes the compositor
    // re-decide how the window is presented; on that hardware it decided
    // differently. Off means byte-identical to 1.7.x.
    if (HdrEnabled() && !EnsurePresentFormat(false)) return false;
    if (FgRequested() && FgPresent(v, v.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
    {
        // FG submitted and waited on its own fence; hand that token to the
        // defer-tail contract (present_done must exist and exceed eval_done).
        if (submitted) *submitted = g_fg_present_fence;
        return true;
    }
    StopFgPresentation();
    ID3D12Resource *bb = nullptr;
    const HRESULT get_buffer = g_present_swap->GetBuffer(
        g_present_swap->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&bb));
    if (FAILED(get_buffer) || bb == nullptr)
    {
        Log("[present] GetBuffer failed 0x%08X", static_cast<unsigned>(get_buffer));
        return FailGpuWork("present", "get-buffer-error",
                           FAILED(get_buffer) ? get_buffer : E_POINTER);
    }

    bool ok = false;
    if (BeginCommands())
    {
        ProfileGpuBegin(PS_PRESENT);
        // What the viewer sees: the network's frame, or its fisheye lens.
        ID3D12Resource *shown = LensApply(h.list, v.output,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, LENS_SHOWN);
        // The export stays on the worker's queue; the back buffer is written
        // on the present queue once this list is done (CopyToBackBuffer).
        auto pre = Transition(shown, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &pre);
        ExportCopy(h.list, shown, v.upscale ? v.full_w : v.w,
                   v.upscale ? v.full_h : v.hgt);
        auto post = Transition(shown, D3D12_RESOURCE_STATE_COPY_SOURCE,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.list->ResourceBarrier(1, &post);
        // The rate badge on what the screen gets, after the export: Spout and
        // the recording never carry it (badge.inl).
        shown = BadgeApply(h.list, shown, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ProfileGpuEnd(PS_PRESENT);
        const UINT64 fv = EndCommands();
        if (submitted) *submitted = fv;
        if (fv != 0) SendEarlyReply();
        if (ProfileWait(PS_PRESENT, fv, submitted ? 60000 : 2000)
            && CopyToBackBuffer(bb, shown, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "present"))
        {
            if (PhaseEnabled()) { g_frame_stamp.present_call = PhaseNow(); g_frame_stamp.fence = fv; }
            ok = PresentStatus(g_present_swap->Present(0, 0), "present");
            if (!ok)
            {
                g_frame_stamp.present_call = 0.0;
                return false; // Retain the backbuffer until failing-process teardown.
            }
            SpoutBridgeSend();
        }
        else
        {
            Log("[present] fence wait or back-buffer copy failed");
            return false; // Retain the backbuffer until failing-process teardown.
        }
    }
    else if (g_submission_failed)
        return false; // Retain the backbuffer until failing-process teardown.
    bb->Release();
    if (ok) RevealOnFirstPresent();
    return ok;
}

// NR OFF (FRAME_FLAG_BYPASS): show the raw capture (v.color) instead of the NGX result.
// v.color is full-res in upscale mode and work-res in 1:1 - it matches the
// window that PresentModeActive has already checked against the output size.
static bool PresentBypass(VideoState &v)
{
    if (!RebuildPresentIfStale()) return false;
    // NR OFF is not a reason to tear the presenter down. Frame Generation owns
    // the present loop on this path too; it only goes away when it is not
    // asked for (or the switch is off). This used to call
    // StopFgPresentation() unconditionally, which joined the presenter thread
    // and cleared its history on every bypass frame - so the runtime was
    // rebuilt per frame and never interpolated anything (#104).
    const bool framegen = FgRequested();
    if (!framegen) StopFgPresentation();
    if (g_hdr_capture)
    {
        const bool ok = PresentHdr(v, true);
        if (ok || g_hdr_capture) return ok;
    }
    // Same as PresentFrame: nothing to restore unless HDR has been on (#58).
    if (HdrEnabled() && !EnsurePresentFormat(false)) return false;
    // Before GetBuffer: FG submits and waits on its own fence, and the
    // backbuffer must not be taken and left unreleased. v.color rests in
    // NON_PIXEL_SHADER_RESOURCE between frames (see the barriers below).
    if (framegen && FgPresent(v, v.color.tex,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true))
        return true;
    // FG gave up on this frame (an evaluate fault leaves its presenter thread
    // running): stop it before presenting here, as PresentFrame does, or two
    // threads present into one swap chain.
    if (framegen) StopFgPresentation();
    ID3D12Resource *bb = nullptr;
    const HRESULT get_buffer = g_present_swap->GetBuffer(
        g_present_swap->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&bb));
    if (FAILED(get_buffer) || bb == nullptr)
    {
        Log("[present] bypass GetBuffer failed 0x%08X",
            static_cast<unsigned>(get_buffer));
        return FailGpuWork("present", "get-buffer-error",
                           FAILED(get_buffer) ? get_buffer : E_POINTER);
    }

    bool ok = false;
    if (BeginCommands())
    {
        ProfileGpuBegin(PS_PRESENT);
        ID3D12Resource *shown = LensApply(h.list, v.color.tex,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                          LENS_SHOWN);
        // As in PresentFrame: export here, the back buffer on the present queue.
        auto pre = Transition(shown, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_COPY_SOURCE);
        h.list->ResourceBarrier(1, &pre);
        ExportCopy(h.list, shown, v.upscale ? v.full_w : v.w,
                   v.upscale ? v.full_h : v.hgt);
        auto post = Transition(shown, D3D12_RESOURCE_STATE_COPY_SOURCE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        h.list->ResourceBarrier(1, &post);
        shown = BadgeApply(h.list, shown, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ProfileGpuEnd(PS_PRESENT);
        const UINT64 fv = EndCommands();
        if (ProfileWait(PS_PRESENT, fv, 2000)
            && CopyToBackBuffer(bb, shown, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                "bypass-present"))
        {
            if (PhaseEnabled()) { g_frame_stamp.present_call = PhaseNow(); g_frame_stamp.fence = fv; }
            ok = PresentStatus(g_present_swap->Present(0, 0), "present");
            if (!ok)
            {
                g_frame_stamp.present_call = 0.0;
                return false; // Retain the backbuffer until failing-process teardown.
            }
            SpoutBridgeSend();
        }
        else
        {
            Log("[present] bypass fence wait or back-buffer copy failed");
            return false; // Retain the backbuffer until failing-process teardown.
        }
    }
    else if (g_submission_failed)
        return false; // Retain the backbuffer until failing-process teardown.
    bb->Release();
    if (ok) RevealOnFirstPresent();
    return ok;
}

static bool ReadExact(FILE *f, void *p, size_t n)
{
    BYTE *dst = static_cast<BYTE *>(p);
    while (n != 0)
    {
        const size_t got = fread(dst, 1, n, f);
        if (got == 0) return false;
        dst += got; n -= got;
    }
    return true;
}

// The protocol pipe, and nobody else's.
//
// stdout carries the binary protocol, so anything else in this process that
// prints lands in the middle of it - NVIDIA's own logging, an injected
// overlay, a library's stray printf. A user's log showed the SHMI reply
// coming back as 0x3230325B, which is the bytes "[202": the first four
// characters of somebody's timestamped line. Every handshake after that
// timed out at 15 seconds while this worker cheerfully logged OK for each
// one, and the program spent its life restarting a worker that was
// answering into a stream nobody could read any more (issue #61).
//
// So fd 1 is duplicated into a private handle for the protocol and the real
// fd 1 is pointed at stderr: our writes go down the pipe, everyone else's
// go into the log, where they are merely noise.
static FILE *g_wire = nullptr;

static void OwnTheProtocolPipe()
{
    {
        // NS_SHARED_STDOUT=1: do not take the pipe, the way it was before
        // this existed. Only test_stdout_noise sets it, and it sets it to
        // prove that its other half means something - a check that passes
        // both with and without the thing it is checking is not a check.
        char v[8] = {};
        const DWORD got = GetEnvironmentVariableA("NS_SHARED_STDOUT", v, sizeof(v));
        if (got > 0 && got < sizeof(v) && v[0] == '1')
        {
            g_wire = stdout;
            Log("[video] NS_SHARED_STDOUT=1: the protocol shares stdout");
            return;
        }
    }
    const int copy = _dup(_fileno(stdout));
    if (copy < 0) { g_wire = stdout; return; }
    g_wire = _fdopen(copy, "wb");
    if (g_wire == nullptr) { g_wire = stdout; return; }
    _setmode(copy, _O_BINARY);
    setvbuf(g_wire, nullptr, _IONBF, 0);
    // From here a printf to stdout is a line in the log, not four bytes in
    // the middle of a reply.
    _dup2(_fileno(stderr), _fileno(stdout));
    // _dup2 only rewires the CRT's fd table. GetStdHandle(STD_OUTPUT_HANDLE)
    // still returns the original pipe handle, so a module that logs through
    // the Win32 handle - NVIDIA's runtime logger did exactly that on the
    // issue #61 machine - would sail past this redirect. Point the process
    // standard handle at stderr as well; the private fd 1 copy keeps the
    // protocol (the std handle is only read by whoever asks, our writes go
    // through g_wire).
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err != nullptr) SetStdHandle(STD_OUTPUT_HANDLE, err);
}

static bool WriteExact(FILE *f, const void *p, size_t n);

static void SendEarlyReply()
{
    if (!g_early_reply.armed || g_early_reply.sent) return;
    g_early_reply.sent = true;
    // The NGX result is known: the evaluate call returned before the present
    // list was recorded. Only the GPU's execution of it is still running.
    const VideoResultHeader out = { OUT_MAGIC, g_early_reply.index,
                                    OUT_STATUS_OK | g_frame_status,
                                    0u, g_last_eval_result, g_early_reply.pts };
    if (!WriteExact(g_wire, &out, sizeof(out))) g_early_reply.failed = true;
}

static bool WriteExact(FILE *f, const void *p, size_t n)
{
    if (g_submission_failed) return false;
    const BYTE *src = static_cast<const BYTE *>(p);
    while (n != 0)
    {
        const size_t put = fwrite(src, 1, n, f);
        if (put == 0) return false;
        src += put; n -= put;
    }
    fflush(f);
    return true;
}

static bool CreateVideoTex(VideoTex &v, UINT w, UINT hgt, DXGI_FORMAT fmt, UINT packed_pitch,
                           D3D12_RESOURCE_FLAGS res_flags = D3D12_RESOURCE_FLAG_NONE)
{
    D3D12_HEAP_PROPERTIES def = {};
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = hgt; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = fmt; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = res_flags;
    if (FAILED(h.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void **>(&v.tex)))) return false;

    UINT64 total = 0;
    h.dev->GetCopyableFootprints(&td, 0, 1, 0, &v.fp, &v.rows, &v.row_size, &total);
    if (v.rows != hgt || v.row_size < packed_pitch) return false;
    D3D12_HEAP_PROPERTIES up = {};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(h.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&v.upload)));
}

// Defined below with the rest of the scaling pipeline; needed here because the
// working textures cannot be created without it.
static bool EnsureScalePipeline();

// NS_NR_SMALL=1: run the network at the work resolution instead of the screen
// resolution. Off by default while the picture is being compared side by side.
static bool NrSmallRequested()
{
    static int cached = -1;
    if (cached < 0)
    {
        char buf[8] = {};
        const DWORD got = GetEnvironmentVariableA("NS_NR_SMALL", buf, sizeof(buf));
        cached = (got > 0 && got < sizeof(buf) && buf[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

// NS_NR_RESIDUAL=0: force the plain upscale path (tests only). By default
// the matched residual composite is ALWAYS on with nr_small - the user's
// single resolution slider must never produce a soft picture (the whole
// point of the Cost-Scaler principle: cheap network + 1:1 native anchor).
static bool ResidualRequested()
{
    char buf[8] = {};
    const DWORD got = GetEnvironmentVariableA("NS_NR_RESIDUAL", buf, sizeof(buf));
    return !(got > 0 && got < sizeof(buf) && buf[0] == '0');
}

// NS_NR_RESIDUAL_STRENGTH=0..1: how much of the neural delta is applied.
// 0.0 is a real value (the native frame untouched) - do not treat it as unset.
static float ResidualStrengthRequested()
{
    char buf[16] = {};
    const DWORD got = GetEnvironmentVariableA("NS_NR_RESIDUAL_STRENGTH", buf, sizeof(buf));
    if (got > 0 && got < sizeof(buf))
    {
        const float f = static_cast<float>(atof(buf));
        if (f >= 0.0f && f <= 2.0f) return f;
    }
    return 1.0f;
}

// Which of the two composites is in force, as the client last asked. The
// environment decides the very first frame (the client has not spoken yet);
// every RNSZ after that carries RESIZE_FLAG_NR_DIRECT and overwrites this.
// A global rather than a field of VideoState because the params-only resize
// path deliberately does not touch the view - see the RNSZ handler.
static bool g_nr_direct = !ResidualRequested();

// want_small < 0 means "whatever NS_NR_SMALL says" - used for the very first
// creation, before the client has had a chance to ask for anything.
// Keep in sync with resolution_limits.py. Never manufacture a square 64x64
// NR image from a wide capture when Boost and SR reductions compound.
static void SafeProcessingSize(UINT sw, UINT sh, UINT &w, UINT &height)
{
    const UINT mw=std::min(256u,sw), mh=std::min(144u,sh);
    if (w>=mw && height>=mh) return;
    const double ratio=std::min(1.,std::max({double(mw)/sw,double(mh)/sh,double(w)/sw,double(height)/sh}));
    w=std::min(sw,UINT(ceil(sw*ratio/2))*2);
    height=std::min(sh,UINT(ceil(sh*ratio/2))*2);
}

static bool CreateVideoResources(VideoState &v, UINT w, UINT hgt, UINT full_w = 0, UINT full_h = 0,
                                 int want_small = -1)
{
    v.w = w; v.hgt = hgt;
    v.full_w = full_w; v.full_h = full_h;
    v.upscale = (full_w > 0 && full_h > 0 && (full_w != w || full_h != hgt));
    // Only worth doing when the work resolution is actually smaller: at
    // work == full there is nothing to scale and the two extra passes would
    // be pure loss.
    const bool asked = (want_small < 0) ? NrSmallRequested() : (want_small != 0);
    v.nr_small_asked = asked;
    v.nr_small = v.upscale && asked;
    v.nr_w = v.nr_small ? w : 0;
    v.nr_h = v.nr_small ? hgt : 0;
    // Residual compose rides on nr_small: at work == full there is nothing
    // to compose (native would equal nr_in). The client asks for the other
    // composite with RESIZE_FLAG_NR_DIRECT; NS_NR_RESIDUAL=0 still decides
    // the first frame, before any RNSZ has arrived.
    v.residual = v.nr_small && !g_nr_direct;
    v.residual_strength = v.residual ? ResidualStrengthRequested() : 1.0f;
    const UINT cw = v.upscale ? full_w : w;   // color texture: full-res in upscale mode
    const UINT ch = v.upscale ? full_h : hgt;
    if (v.nr_small) SafeProcessingSize(cw,ch,v.nr_w,v.nr_h);
    v.color_in_srv = false;   // created in COPY_DEST
    if (!CreateVideoTex(v.color, cw, ch, DXGI_FORMAT_R8G8B8A8_UNORM, cw * 4) ||
        // ALLOW_UNORDERED_ACCESS: the motion field upscale shader writes into it
        !CreateVideoTex(v.mv, w, hgt, DXGI_FORMAT_R16G16_FLOAT, w * 4,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return false;

    D3D12_HEAP_PROPERTIES def = {};
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = cw; td.Height = ch; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(h.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&v.output)))) return false;

    if (v.nr_small)
    {
        // The scaling pipeline is normally brought up by MOTS; here it is
        // needed whether or not the client ever negotiated a motion size.
        if (!EnsureScalePipeline()) { v.nr_small = false; }
        else
        {
            D3D12_RESOURCE_DESC nd = td;
            nd.Width = v.nr_w; nd.Height = v.nr_h;
            const bool ok =
                SUCCEEDED(h.dev->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, &nd,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void **>(&v.nr_in))) &&
                SUCCEEDED(h.dev->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, &nd,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void **>(&v.nr_out))) &&
                SUCCEEDED(h.dev->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, &nd,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void **>(&v.nr_alt)));
            if (!ok)
            {
                Log("[nr] %ux%u working textures failed - staying at full resolution",
                    v.nr_w, v.nr_h);
                if (v.nr_in != nullptr) { v.nr_in->Release(); v.nr_in = nullptr; }
                if (v.nr_out != nullptr) { v.nr_out->Release(); v.nr_out = nullptr; }
                if (v.nr_alt != nullptr) { v.nr_alt->Release(); v.nr_alt = nullptr; }
                v.nr_small = false;
            }
            else
                Log("[nr] network runs at %ux%u, scaled back to %ux%u",
                    v.nr_w, v.nr_h, cw, ch);
        }
    }

    UINT64 total = 0;
    h.dev->GetCopyableFootprints(&td, 0, 1, 0, &v.out_fp, &v.out_rows, &v.out_row_size, &total);
    D3D12_HEAP_PROPERTIES rb = {};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(h.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&v.readback)));
}

static bool FillUpload(VideoTex &v, const BYTE *src, UINT src_pitch, UINT hgt)
{
    BYTE *dst = nullptr;
    if (FAILED(v.upload->Map(0, nullptr, reinterpret_cast<void **>(&dst)))) return false;
    for (UINT y = 0; y < hgt; ++y)
        memcpy(dst + static_cast<size_t>(y) * v.fp.Footprint.RowPitch,
               src + static_cast<size_t>(y) * src_pitch, src_pitch);
    v.upload->Unmap(0, nullptr);
    return true;
}

static void CopyUpload(ID3D12GraphicsCommandList *list, VideoTex &v)
{
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = v.upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = v.fp;
    dst.pResource = v.tex;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

static D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *r, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

// ---------------------------------------------------------------------------
// The scaling compute shader. For now it is used to upscale the motion field
// (the client sends it at the optical-flow resolution, ~320x180, instead of
// the work resolution) - that saved the CPU ~8 ms per frame: 6 million values,
// a resize plus a conversion to float16.
//
// Bilinear sampling with edge clamping - the same interpolation
// cv2.resize(INTER_LINEAR) did: pixel centres are taken as (i + 0.5) / size.
// ---------------------------------------------------------------------------
// Bilinear is done by hand instead of through the hardware sampler: sampler
// weights are quantised to 1/256 of a texel, and over a sevenfold upscale
// that showed up as up to 21 levels of difference in the final NGX frame
// against the cv2 path (measured). Here the weights are float32 and the
// mapping is exactly cv2.resize(INTER_LINEAR):
//     src = (dst + 0.5) * srcSize / dstSize - 0.5, edges clamped.
static const char kScaleHlsl[] =
    "Texture2D<float2>   gSrc : register(t0);\n"
    "RWTexture2D<float2> gDst : register(u0);\n"
    "cbuffer Sizes : register(b0) { uint gDstW; uint gDstH; uint gSrcW; uint gSrcH; };\n"
    "[numthreads(8, 8, 1)]\n"
    "void CSMain(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (id.x >= gDstW || id.y >= gDstH) return;\n"
    "    float2 src = (float2(id.xy) + 0.5f) * float2(gSrcW, gSrcH)\n"
    "                 / float2(gDstW, gDstH) - 0.5f;\n"
    "    float2 f  = frac(src);\n"
    "    int2   p0 = int2(floor(src));\n"
    "    int2   hi = int2(gSrcW - 1, gSrcH - 1);\n"
    "    int2   a  = clamp(p0,              int2(0, 0), hi);\n"
    "    int2   b  = clamp(p0 + int2(1, 1), int2(0, 0), hi);\n"
    "    float2 v00 = gSrc[int2(a.x, a.y)];\n"
    "    float2 v10 = gSrc[int2(b.x, a.y)];\n"
    "    float2 v01 = gSrc[int2(a.x, b.y)];\n"
    "    float2 v11 = gSrc[int2(b.x, b.y)];\n"
    "    gDst[id.xy] = lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);\n"
    "}\n";

// Area reduction / bilinear enlargement for four-channel colour (RGBA8).
// Kept as a separate shader
// rather than one generic float4 pass over both: the motion field is
// R16G16_FLOAT, and a typed UAV has to match the resource format exactly.
//
// Used to run Neural Rendering on a smaller frame than the screen. The network
// is same-resolution - it enhances, it does not upscale - so its cost tracks
// the pixel count it is handed: measured 1.50 ms fixed + 1.51 ms per megapixel
// on a 5070 Ti. Feeding it the work resolution and scaling the result back is
// therefore worth about half the frame time at 4K.
#include "quality_shaders.h"
// Matched residual composite (the DLSSNR-Cost-Scaler principle): run the
// network at the work resolution, then compose the neural delta onto the
// pristine 1:1 native frame instead of stretching the low-res result.
//   edit   = nr_out(up) - nr_in(up)   -- what the network changed
//   result = native + edit * strength  -- the native frame stays the anchor,
//                                        so text/edges keep full sharpness
// The arithmetic is in DISPLAY space (the textures are UNORM and the network
// works on those values, so the delta matches its input). Not linear light:
// deliberate, and the place to look first if shadows ever misbehave.
// while the cheap low-res network does the relighting.
static const char kResidualHlsl[] =
    "Texture2D<float4>   gNative : register(t0);\n"
    "Texture2D<float4>   gNrIn   : register(t1);\n"
    "Texture2D<float4>   gNrOut  : register(t2);\n"
    "RWTexture2D<float4> gDst    : register(u0);\n"
    "cbuffer RC : register(b0) { uint gW; uint gH; float gStrength; };\n"
    "SamplerState gSamp : register(s0);\n"
    "[numthreads(8, 8, 1)]\n"
    "void CSMain(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (id.x >= gW || id.y >= gH) return;\n"
    "    float2 uv = (float2(id.xy) + 0.5f) / float2(gW, gH);\n"
    "    float3 native = gNative[id.xy].rgb;\n"
    "    float3 nrIn  = gNrIn.SampleLevel(gSamp, uv, 0).rgb;\n"
    "    float3 nrOut = gNrOut.SampleLevel(gSamp, uv, 0).rgb;\n"
    "    float3 result = max(native + (nrOut - nrIn) * gStrength, 0.0);\n"
    "    gDst[id.xy] = float4(result, 1.0);\n"
    "}\n";

typedef HRESULT(WINAPI *PFN_D3DCompile_)(LPCVOID, SIZE_T, LPCSTR, const void *, void *,
                                         LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT(WINAPI *PFN_D3D12SerializeRootSignature_)(const D3D12_ROOT_SIGNATURE_DESC *,
                                                          D3D_ROOT_SIGNATURE_VERSION,
                                                          ID3DBlob **, ID3DBlob **);

static ID3D12RootSignature  *g_scale_rs;
static ID3D12PipelineState  *g_scale_pso;
static ID3D12DescriptorHeap *g_scale_heap;
static ID3D12Resource       *g_scale_src_bound;   // which resources already have descriptors
static ID3D12Resource       *g_scale_dst_bound;
static ID3D12PipelineState  *g_scale4_pso;        // the RGBA8 variant, for colour
static ID3D12PipelineState  *g_sharpen_pso;
static ID3D12DescriptorHeap *g_scale4_heap;
static ID3D12Resource       *g_scale4_src_bound;   // slot 0: the downscale pair
static ID3D12Resource       *g_scale4_dst_bound;
static ID3D12Resource       *g_scale4_src_bound2;  // slot 1: the upscale pair
static ID3D12Resource       *g_scale4_dst_bound2;
// Matched residual composite pass: native + (nr_out - nr_in) * strength.
// One descriptor set of three SRVs + one UAV, rebuilt on resource change.
static ID3D12RootSignature  *g_residual_rs;   // kept for the dispatch (PSO owns its own ref)
static ID3D12PipelineState  *g_residual_pso;
static ID3D12DescriptorHeap *g_residual_heap;
static ID3D12Resource       *g_res_native_bound;
static ID3D12Resource       *g_res_in_bound;
static ID3D12Resource       *g_res_out_bound;
static ID3D12Resource       *g_res_dst_bound;
static VideoTex              g_motion_small;      // motion field at flow resolution
static UINT                  g_motion_w, g_motion_h;  // 0 = motion arrives at work resolution

static void ReleaseVideoTex(VideoTex &t)
{
    if (t.tex != nullptr) { t.tex->Release(); t.tex = nullptr; }
    if (t.upload != nullptr) { t.upload->Release(); t.upload = nullptr; }
}

static void CloseMotionScaler()
{
    ReleaseVideoTex(g_motion_small);
    g_motion_w = g_motion_h = 0;
    g_scale_src_bound = nullptr;
    g_scale_dst_bound = nullptr;
}

// Shader and root signature compilation - once per process lifetime.
static bool EnsureScalePipeline()
{
    // Every object the build makes, heaps included: a build that failed at its
    // last step (the residual heap) left the pipelines but not the heap, and
    // the next call answered "ready" to a dispatch through a null heap.
    if (g_scale_pso != nullptr)
        return g_scale_heap && g_scale4_pso && g_sharpen_pso && g_scale4_heap &&
               g_residual_pso && g_residual_heap;

    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr,
                                      LOAD_LIBRARY_SEARCH_SYSTEM32);   // see nvapi64.dll
    auto compile = compiler ? reinterpret_cast<PFN_D3DCompile_>(
                                  GetProcAddress(compiler, "D3DCompile")) : nullptr;
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12SerializeRootSignature_>(
                                 GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (compile == nullptr || serialize == nullptr)
    { Log("[scale] D3DCompile/D3D12SerializeRootSignature unavailable"); return false; }

    ID3DBlob *code = nullptr, *errors = nullptr;
    HRESULT hr = compile(kScaleHlsl, sizeof(kScaleHlsl) - 1, "scale.hlsl", nullptr, nullptr,
                         "CSMain", "cs_5_0", 0, 0, &code, &errors);
    if (FAILED(hr) || code == nullptr)
    {
        Log("[scale] shader compile failed 0x%08X: %s", hr,
            errors ? static_cast<const char *>(errors->GetBufferPointer()) : "(no log)");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();

    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samp = {};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = _countof(params);
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &samp;

    ID3DBlob *rs_blob = nullptr;
    hr = serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &errors);
    if (FAILED(hr) || rs_blob == nullptr)
    {
        Log("[scale] root signature serialize failed 0x%08X: %s", hr,
            errors ? static_cast<const char *>(errors->GetBufferPointer()) : "(no log)");
        if (errors) errors->Release();
        code->Release();
        return false;
    }
    if (errors) errors->Release();
    hr = h.dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                    __uuidof(ID3D12RootSignature),
                                    reinterpret_cast<void **>(&g_scale_rs));
    rs_blob->Release();
    if (FAILED(hr)) { Log("[scale] CreateRootSignature failed 0x%08X", hr); code->Release(); return false; }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_scale_rs;
    pd.CS.pShaderBytecode = code->GetBufferPointer();
    pd.CS.BytecodeLength = code->GetBufferSize();
    hr = h.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                           reinterpret_cast<void **>(&g_scale_pso));
    code->Release();
    if (FAILED(hr)) { Log("[scale] CreateComputePipelineState failed 0x%08X", hr); return false; }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = h.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                     reinterpret_cast<void **>(&g_scale_heap));
    if (FAILED(hr)) { Log("[scale] CreateDescriptorHeap failed 0x%08X", hr); return false; }

    // The colour variant. Same root signature - the layout does not depend on
    // the texture format - so only the shader and a heap of its own are new.
    ID3DBlob *code4 = nullptr;
    hr = compile(kScaleHlsl4, sizeof(kScaleHlsl4) - 1, "scale4.hlsl", nullptr, nullptr,
                 "CSMain", "cs_5_0", 0, 0, &code4, &errors);
    if (FAILED(hr) || code4 == nullptr)
    {
        Log("[scale] colour shader compile failed 0x%08X: %s", hr,
            errors ? static_cast<const char *>(errors->GetBufferPointer()) : "(no log)");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();
    pd.CS.pShaderBytecode = code4->GetBufferPointer();
    pd.CS.BytecodeLength = code4->GetBufferSize();
    hr = h.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                           reinterpret_cast<void **>(&g_scale4_pso));
    code4->Release();
    if (FAILED(hr)) { Log("[scale] colour pipeline failed 0x%08X", hr); return false; }
    ID3DBlob *sharp_code=nullptr; errors=nullptr;
    hr=compile(kSharpenHlsl,sizeof(kSharpenHlsl)-1,"sharpen.hlsl",nullptr,nullptr,
               "CSMain","cs_5_0",0,0,&sharp_code,&errors);
    if (FAILED(hr) || !sharp_code) {
        Log("[scale] sharpening shader failed 0x%08X: %s",hr,
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no log");
        if(errors) errors->Release();
        return false;
    }
    if(errors) errors->Release();
    pd.CS.pShaderBytecode=sharp_code->GetBufferPointer();pd.CS.BytecodeLength=sharp_code->GetBufferSize();
    hr=h.dev->CreateComputePipelineState(&pd,__uuidof(ID3D12PipelineState),reinterpret_cast<void**>(&g_sharpen_pso));
    sharp_code->Release();
    if(FAILED(hr)) return false;
    hd.NumDescriptors = 4;   // two SRV/UAV pairs: one to scale down, one up
    hr = h.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                     reinterpret_cast<void **>(&g_scale4_heap));
    if (FAILED(hr)) { Log("[scale] colour descriptor heap failed 0x%08X", hr); return false; }

    Log("[scale] compute pipeline ready (area downscale, bilinear upscale; bounded sharpening)");

    // --- Matched residual composite pipeline -------------------------------
    // Three SRVs (native, nr_in, nr_out) + one UAV (dst), a 32-bit-constants
    // cbuffer (w, h, strength) and the same linear-clamp sampler. A separate
    // root signature because the layout differs from the scale pair.
    ID3DBlob *res_code = nullptr;
    hr = compile(kResidualHlsl, sizeof(kResidualHlsl) - 1, "residual.hlsl", nullptr, nullptr,
                 "CSMain", "cs_5_0", 0, 0, &res_code, &errors);
    if (FAILED(hr) || res_code == nullptr)
    {
        Log("[residual] shader compile failed 0x%08X: %s", hr,
            errors ? static_cast<const char *>(errors->GetBufferPointer()) : "(no log)");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();

    D3D12_DESCRIPTOR_RANGE rres[2] = {};
    rres[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rres[0].NumDescriptors = 3;
    rres[0].BaseShaderRegister = 0;
    rres[0].OffsetInDescriptorsFromTableStart = 0;
    rres[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rres[1].NumDescriptors = 1;
    rres[1].BaseShaderRegister = 0;
    rres[1].OffsetInDescriptorsFromTableStart = 3;

    D3D12_ROOT_PARAMETER rparams[2] = {};
    rparams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rparams[0].Constants.ShaderRegister = 0;
    rparams[0].Constants.Num32BitValues = 3;   // gW, gH, gStrength
    rparams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rparams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rparams[1].DescriptorTable.NumDescriptorRanges = 2;
    rparams[1].DescriptorTable.pDescriptorRanges = rres;
    rparams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rrsd = {};
    rrsd.NumParameters = _countof(rparams);
    rrsd.pParameters = rparams;
    rrsd.NumStaticSamplers = 1;
    rrsd.pStaticSamplers = &samp;

    ID3DBlob *rs_res = nullptr;
    hr = serialize(&rrsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_res, &errors);
    if (FAILED(hr) || rs_res == nullptr)
    {
        Log("[residual] root signature serialize failed 0x%08X", hr);
        if (errors) errors->Release();
        res_code->Release();
        return false;
    }
    if (errors) errors->Release();
    hr = h.dev->CreateRootSignature(0, rs_res->GetBufferPointer(), rs_res->GetBufferSize(),
                                    __uuidof(ID3D12RootSignature),
                                    reinterpret_cast<void **>(&g_residual_rs));
    rs_res->Release();
    if (FAILED(hr)) { Log("[residual] CreateRootSignature failed 0x%08X", hr); res_code->Release(); return false; }

    D3D12_COMPUTE_PIPELINE_STATE_DESC rpd = {};
    rpd.pRootSignature = g_residual_rs;
    rpd.CS.pShaderBytecode = res_code->GetBufferPointer();
    rpd.CS.BytecodeLength = res_code->GetBufferSize();
    hr = h.dev->CreateComputePipelineState(&rpd, __uuidof(ID3D12PipelineState),
                                           reinterpret_cast<void **>(&g_residual_pso));
    res_code->Release();
    if (FAILED(hr)) { Log("[residual] CreateComputePipelineState failed 0x%08X", hr); return false; }

    D3D12_DESCRIPTOR_HEAP_DESC rhd = {};
    rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    rhd.NumDescriptors = 4;
    rhd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = h.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap),
                                     reinterpret_cast<void **>(&g_residual_heap));
    if (FAILED(hr)) { Log("[residual] descriptor heap failed 0x%08X", hr); return false; }

    Log("[residual] compute pipeline ready (native + (nr_out - nr_in) * strength)");
    return true;
}

// The descriptors are recreated only when the resources change (RNSZ, MOTS).
static void BindScaleDescriptors(ID3D12Resource *src, ID3D12Resource *dst)
{
    if (src == g_scale_src_bound && dst == g_scale_dst_bound) return;
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_scale_heap->GetCPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R16G16_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    h.dev->CreateShaderResourceView(src, &sd, cpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R16G16_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += stride;
    h.dev->CreateUnorderedAccessView(dst, nullptr, &ud, cpu);

    g_scale_src_bound = src;
    g_scale_dst_bound = dst;
}

// Same idea for the colour pairs, on their own heap.
//
// Two slots, not one, and this is not an optimisation: a shader-visible
// descriptor heap is read by the GPU when the dispatch runs, not when it is
// recorded. The downscale and the upscale are recorded into the same command
// list, so writing both pairs into the same two descriptors means the first
// dispatch executes against the second pair's descriptors. That showed up as
// a completely blank frame - the network was fed a texture nothing had ever
// written to.
static void BindScale4Descriptors(ID3D12Resource *src, ID3D12Resource *dst, UINT slot)
{
    ID3D12Resource **bound_src = (slot == 0) ? &g_scale4_src_bound : &g_scale4_src_bound2;
    ID3D12Resource **bound_dst = (slot == 0) ? &g_scale4_dst_bound : &g_scale4_dst_bound2;
    if (src == *bound_src && dst == *bound_dst) return;
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_scale4_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * 2 * stride;

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    h.dev->CreateShaderResourceView(src, &sd, cpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += stride;
    h.dev->CreateUnorderedAccessView(dst, nullptr, &ud, cpu);

    *bound_src = src;
    *bound_dst = dst;
}

// Scale one RGBA8 texture into another, inside an already open
// command list. Barriers are the caller's: only it knows what these resources
// were doing before and after, and guessing here would mean transitioning
// twice on every frame.
//
// src must be in NON_PIXEL_SHADER_RESOURCE, dst in UNORDERED_ACCESS. slot
// picks which descriptor pair to use - two dispatches in one list need two.
static void ScaleColorInto(ID3D12Resource *src, UINT sw, UINT sh,
                           ID3D12Resource *dst, UINT dw, UINT dh, UINT slot)
{
    BindScale4Descriptors(src, dst, slot);
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12DescriptorHeap *heaps[] = { g_scale4_heap };
    h.list->SetDescriptorHeaps(1, heaps);
    h.list->SetComputeRootSignature(g_scale_rs);
    h.list->SetPipelineState(g_scale4_pso);
    const UINT sizes[4] = { dw, dh, sw, sh };
    h.list->SetComputeRoot32BitConstants(0, 4, sizes, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_scale4_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 2 * stride;
    h.list->SetComputeRootDescriptorTable(1, gpu);
    h.list->Dispatch((dw + 7) / 8, (dh + 7) / 8, 1);
}

// The residual composite needs three SRVs + one UAV, descriptor at slot 0.
// Recreated only when the resources change (RNSZ, MOTS, per-frame pointers
// are stable across frames in the steady state).
static void BindResidualDescriptors(ID3D12Resource *native, ID3D12Resource *nr_in,
                                    ID3D12Resource *nr_out, ID3D12Resource *dst)
{
    if (native == g_res_native_bound && nr_in == g_res_in_bound &&
        nr_out == g_res_out_bound && dst == g_res_dst_bound)
        return;
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_residual_heap->GetCPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    for (int i = 0; i < 3; ++i)
    {
        h.dev->CreateShaderResourceView(i == 0 ? native : (i == 1 ? nr_in : nr_out),
                                        &sd, cpu);
        cpu.ptr += stride;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    h.dev->CreateUnorderedAccessView(dst, nullptr, &ud, cpu);

    g_res_native_bound = native;
    g_res_in_bound = nr_in;
    g_res_out_bound = nr_out;
    g_res_dst_bound = dst;
}

// Compose native + (nr_out - nr_in) * strength at full resolution.
// native must be in NON_PIXEL_SHADER_RESOURCE, dst and (optionally) nr_out
// in UNORDERED_ACCESS - the caller owns the barriers, as with ScaleColorInto.
static void ResidualCompose(ID3D12Resource *native, ID3D12Resource *nr_in,
                            ID3D12Resource *nr_out, UINT w, UINT h_,
                            ID3D12Resource *dst, float strength)
{
    BindResidualDescriptors(native, nr_in, nr_out, dst);
    ID3D12DescriptorHeap *heaps[] = { g_residual_heap };
    h.list->SetDescriptorHeaps(1, heaps);
    h.list->SetComputeRootSignature(g_residual_rs);
    h.list->SetPipelineState(g_residual_pso);
    UINT32 rc[3] = { w, h_, 0 };
    float str = strength;
    memcpy(&rc[2], &str, sizeof(float));
    h.list->SetComputeRoot32BitConstants(0, 3, rc, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_residual_heap->GetGPUDescriptorHandleForHeapStart();
    h.list->SetComputeRootDescriptorTable(1, gpu);
    h.list->Dispatch((w + 7) / 8, (h_ + 7) / 8, 1);
}

// Open the "motion arrives downscaled" path. 0x0 closes it.
static bool OpenMotionScaler(UINT w, UINT hgt)
{
    CloseMotionScaler();
    if (w == 0 || hgt == 0) return true;   // turning it off counts as success
    if (w < 8 || hgt < 8 || w > 7680 || hgt > 4320)
    { Log("[scale] MOTS rejected: implausible motion size %ux%u", w, hgt); return false; }
    if (!EnsureScalePipeline()) return false;
    if (!CreateVideoTex(g_motion_small, w, hgt, DXGI_FORMAT_R16G16_FLOAT, w * 4))
    { Log("[scale] motion texture %ux%u creation failed", w, hgt); return false; }
    g_motion_w = w;
    g_motion_h = hgt;
    Log("[scale] motion arrives at %ux%u, stretched on the GPU", w, hgt);
    return true;
}

// Load the downscaled motion field and upscale it into v.mv.tex.
// Called inside an already open command list.
static bool ScaleMotionInto(VideoState &v, const BYTE *mv, bool mv_was_ready)
{
    if (!FillUpload(g_motion_small, mv, g_motion_w * 4, g_motion_h)) return false;
    D3D12_RESOURCE_BARRIER to_dst = Transition(
        g_motion_small.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST);
    if (g_scale_src_bound == g_motion_small.tex)  // not the first frame: the texture was an SRV
        h.list->ResourceBarrier(1, &to_dst);
    CopyUpload(h.list, g_motion_small);

    D3D12_RESOURCE_BARRIER pre[] = {
        Transition(g_motion_small.tex, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Transition(v.mv.tex,
                   mv_was_ready ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                : D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    h.list->ResourceBarrier(_countof(pre), pre);

    BindScaleDescriptors(g_motion_small.tex, v.mv.tex);
    ID3D12DescriptorHeap *heaps[] = { g_scale_heap };
    h.list->SetDescriptorHeaps(1, heaps);
    h.list->SetComputeRootSignature(g_scale_rs);
    h.list->SetPipelineState(g_scale_pso);
    const UINT sizes[4] = { v.w, v.hgt, g_motion_w, g_motion_h };
    h.list->SetComputeRoot32BitConstants(0, 4, sizes, 0);
    h.list->SetComputeRootDescriptorTable(
        1, g_scale_heap->GetGPUDescriptorHandleForHeapStart());
    h.list->Dispatch((v.w + 7) / 8, (v.hgt + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER post = Transition(v.mv.tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h.list->ResourceBarrier(1, &post);
    return true;
}

// ---------------------------------------------------------------------------
// Desktop Duplication capture (DDA1). When active, the colour frame is taken
// by this worker straight from the desktop (D3D11 DDA -> NT shared texture ->
// D3D12), swizzled BGRA->RGBA into v.color.tex, and the client keeps sending
// only motion. All guarded by g_dda_active, the pipe path stays untouched.
// ---------------------------------------------------------------------------
static bool                    g_dda_hdr_mode = false;
// "Landscape (flipped)": Desktop Duplication hands back the UNROTATED
// desktop, so the picture arrives upside down. Set from DXGI_OUTDUPL_DESC
// when the duplication opens, consumed by the capture shader. Duplication
// only - a window captured through WGC is already composed the way the
// user sees it, and turning that over would be the second rotation.
static bool                    g_capture_rotate180 = false;
// Once per dry spell, not once per frame: a recording asks for pixels on
// every slot, and reopening the capture for each of them would be thrashing.
static bool                    g_no_colour_retried = false;
static bool                    g_dda_active = false;   // DDA1 with w>0 has been acked
static bool                    g_capture_visual_changed = false;
// The capture brought a frame, and its picture is the one before (#183).
// Chromium, Photos, Photoshop - anything that presents through a swap chain -
// can present the same picture again and again; the capture hands every one
// over as a new frame, so a still picture in them never counted as still and
// the network ran on every frame. Told by the 320x180 luminance map the flow
// and the scene score already read: byte for byte the previous one = the same
// picture. Only when that map runs (g_gray_mapped); without it, as before.
static bool                    g_capture_identical = false;
static std::vector<BYTE>       g_gray_previous;
// When the source produced the picture the last grab returned, in seconds on
// the QPC clock (DDA LastPresentTime, WGC SystemRelativeTime); 0 = unknown.
// Frame Generation spaces its frames by this, not by when the loop got there.
static double                  g_capture_source_seconds = 0.0;
// The capture really missed something since its last new picture: the session
// was closed or reopened (CloseCaptureBridge), or the captured window was
// minimised or hidden, so what it shows next may have moved on without it. A
// desktop that simply did not change is not that: its last frame is still the
// picture, and the NR and FG histories built on it are still valid (F4).
static bool                    g_capture_interrupted = false;

// A capture source that went away under us and could not be opened again at
// once: the secure desktop of a UAC prompt, the lock screen or Ctrl+Alt+Del
// refuses DuplicateOutput for as long as it is up; a fullscreen game's mode
// switch does for a moment; a window capture recreated while the window is
// minimised has no size. The source stays WANTED: CaptureActive() still says
// yes, the last picture is kept, and the frame loop reopens it with a backoff.
// It used to count as gone - the next CAP1 or NO_COLOR frame then ended the
// worker, the client restarted it (NGX init, seconds), and three of those in
// a row turned NR off (pre-release audit).
static bool      g_capture_lost = false;
static bool      g_capture_lost_window = false;
static ULONGLONG g_capture_retry_at = 0;
static DWORD     g_capture_retry_ms = 0;
// NS_TEST_FAIL_STAGE=dda-lost: the desktop refuses duplication until then.
static ULONGLONG g_test_capture_refused_until = 0;

static void MarkCaptureLost(bool window)
{
    if (!g_capture_lost)
        Log("[cap] the %s is not available - keeping the last picture and retrying",
            window ? "captured window" : "desktop");
    g_capture_lost = true;
    g_capture_lost_window = window;
    g_capture_interrupted = true;   // its history is stale when it comes back
    g_capture_retry_ms = 250;
    g_capture_retry_at = GetTickCount64() + g_capture_retry_ms;
}

static UINT                    g_dda_w = 0, g_dda_h = 0;
static ID3D11Device           *g_dda_d11 = nullptr;
static ID3D11DeviceContext    *g_dda_ctx = nullptr;
static IDXGIOutputDuplication *g_dda_dup = nullptr;
static ID3D11Texture2D        *g_dda_shared = nullptr;
static HANDLE                  g_dda_nt = nullptr;
static ID3D12Resource         *g_dda_d12 = nullptr;
static ID3D12Resource         *g_dda_dst = nullptr;       // swizzled RGBA into color
static ID3D12Fence            *g_dda_signal = nullptr;   // shared, D3D11 side signals
static ID3D11Fence            *g_dda_signal11 = nullptr;
static HANDLE                  g_dda_fence_ev = nullptr;  // event wait for the D3D11 copy
static UINT64                  g_dda_fence_value = 1;
static bool                    g_dda_ready = false;      // current frame is in v.color
// True until the CURRENT duplication session has handed over one frame. The
// first AcquireNextFrame of a freshly opened Desktop Duplication session
// publishes an empty surface - the desktop has not been composited into it
// yet - and that frame is not a picture of anything (#128: a screenshot taken
// right after NR OFF woke the capture came back black, because it was
// answered from exactly that frame). Cleared where the duplication opens, set
// by the first frame it actually produces. Desktop Duplication only: a WGC
// frame pool carries frames the window has already produced.
static bool                    g_dda_first_frame = true;
static bool                    g_dda_empty_said = false;   // once per session
// Bits per colour of the captured display's scan-out, read from IDXGIOutput6
// when the capture opens. Above 8 the duplicated desktop alternates
// FP16/BGRA8 through the legacy DuplicateOutput, so the capture is pinned to
// FP16 through DuplicateOutput1 instead (#89).
static UINT                    g_capture_deep_bits = 8;
// The bit depth is not the whole story: a display that reports 8 bits and no
// HDR still alternated FP16/BGRA8 through the legacy DuplicateOutput - 307
// bridge rebuilds in two minutes in one real log (#151, three 8-bit monitors).
// g_dda_legacy says the current duplication took that path; once it has
// flipped format, g_dda_format_flips pins every later open of this process to
// FP16 through DuplicateOutput1, the same way the deep-bits case is.
static bool                    g_dda_legacy = false;
static bool                    g_dda_format_flips = false;
// The WGCW command, filled by the dispatcher and read by its handler.
static VideoWgcCmd             g_wgc_cmd = {};
// The PPRM command, same arrangement: the dispatcher reads it into this and
// returns a message number, the handler above applies it.
static VideoPerPassCmd         g_per_pass_cmd = {};
// LENS, read the same way.
static VideoLensCmd            g_lens_cmd = {};
static VideoBadgeCmd           g_badge_cmd = {};
static VideoUiRectsCmd         g_ui_rects = {};   // count 0: nothing protected
// Gray downsample (GRAY): write luminance (flow size) into a client mapping.
static HANDLE                  g_gray_file = nullptr;   // client's mapping handle
static BYTE                   *g_gray_map = nullptr;    // mapped view
static size_t                  g_gray_bytes = 0;
static UINT                    g_gray_w = 0, g_gray_h = 0;
static UINT                    g_gray_pitch = 0; // readback row pitch (aligned)
static ID3D12Resource         *g_gray_readback = nullptr; // R8 buffer for gray
static ID3D12Resource         *g_gray_uav = nullptr;      // R8 UAV texture (area kernel writes)
static bool                    g_gray_mapped = false;

static void CloseGray()
{
    g_gray_mapped = false;
    if (g_gray_map) { UnmapViewOfFile(g_gray_map); g_gray_map = nullptr; }
    if (g_gray_file) { CloseHandle(g_gray_file); g_gray_file = nullptr; }
    // The D3D12 resources created in OpenGray leak on every channel reopen
    // otherwise (audit C++ L4). OpenGray always re-creates them, so a plain
    // release is safe.
    if (g_gray_uav) { g_gray_uav->Release(); g_gray_uav = nullptr; }
    if (g_gray_readback) { g_gray_readback->Release(); g_gray_readback = nullptr; }
    g_gray_bytes = 0;
    g_gray_w = g_gray_h = 0;
    g_gray_pitch = 0;
}

// Release the size/format-dependent bridge while leaving the capture source,
// D3D11 device and context alive. WGC uses this when its frame pool is
// recreated for a new ContentSize; DDA uses it for an in-place format change.
static void CloseCaptureBridge()
{
    g_dda_ready = false;
    g_capture_interrupted = true;
    g_hdr_capture = false;
    g_capture_float = false;
    CloseHdrResources();
    if (g_dda_d12) { g_dda_d12->Release(); g_dda_d12 = nullptr; }
    if (g_dda_nt)  { CloseHandle(g_dda_nt); g_dda_nt = nullptr; }
    if (g_dda_signal) { g_dda_signal->Release(); g_dda_signal = nullptr; }
    if (g_dda_signal11) { g_dda_signal11->Release(); g_dda_signal11 = nullptr; }
    if (g_dda_dst) { g_dda_dst->Release(); g_dda_dst = nullptr; }
    if (g_dda_shared) { g_dda_shared->Release(); g_dda_shared = nullptr; }
}

static void CloseDda()
{
    if (PhaseEnabled()) { ++g_capture_generation; g_previous_source_qpc = 0; g_frame_stamp = {}; }
    CloseFgResources();
    g_dda_active = false;
    CloseCaptureBridge();
    if (g_dda_dup) { g_dda_dup->Release(); g_dda_dup = nullptr; }
    if (g_dda_ctx) { g_dda_ctx->Release(); g_dda_ctx = nullptr; }
    if (g_dda_d11) { g_dda_d11->Release(); g_dda_d11 = nullptr; }
    if (g_dda_fence_ev) { CloseHandle(g_dda_fence_ev); g_dda_fence_ev = nullptr; }
}

// Compute pipeline to swizzle BGRA->RGBA (the DDA frame and v.color are both
// RGBA; DDA gives B8G8R8A8). Shares the worker's D3D12 device.
static ID3D12RootSignature  *g_dda_rs = nullptr;
static ID3D12PipelineState  *g_dda_pso = nullptr;
static ID3D12DescriptorHeap *g_dda_heap = nullptr;
static bool EnsureDdaSwizzle()
{
    if (g_dda_pso) return true;
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(kHdrCaptureHlsl, sizeof(kHdrCaptureHlsl) - 1, "dda-swizzle.hlsl",
                            nullptr, nullptr, "CSMain", "cs_5_0", 0, 0, &code, &err);
    if (FAILED(hr)) { Log("[dda] swizzle compile failed: %s", err ? (char *)err->GetBufferPointer() : "?"); return false; }
    D3D12_ROOT_PARAMETER prm[3] = {};
    D3D12_DESCRIPTOR_RANGE r0 = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0 };
    D3D12_DESCRIPTOR_RANGE r1 = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0 };
    prm[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    prm[0].DescriptorTable.NumDescriptorRanges = 1; prm[0].DescriptorTable.pDescriptorRanges = &r0;
    prm[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    prm[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    prm[1].DescriptorTable.NumDescriptorRanges = 1; prm[1].DescriptorTable.pDescriptorRanges = &r1;
    prm[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    prm[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    prm[2].Constants.Num32BitValues = 4;   // isFloat, white, rotate180, hdr
    prm[2].Constants.ShaderRegister = 0;
    rsd.NumParameters = 3; rsd.pParameters = prm;
    ID3DBlob *sig = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)))
    { Log("[dda] RS serialize failed"); return false; }
    if (FAILED(h.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                          __uuidof(ID3D12RootSignature),
                                          reinterpret_cast<void **>(&g_dda_rs))))
    { Log("[dda] RS create failed"); return false; }
    sig->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_dda_rs;
    pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
    if (FAILED(h.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                 reinterpret_cast<void **>(&g_dda_pso))))
    { Log("[dda] PSO create failed"); return false; }
    code->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    // Two pairs: the swizzle's SRV/UAV in 0-1, the gray's in 2-3. They are
    // recorded into one command list (SwizzleCaptureIntoColor), and a list
    // reads its descriptors when it runs, not when it is recorded - sharing
    // one pair, the swizzle would run with the gray's.
    hd.NumDescriptors = 4; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(h.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                           reinterpret_cast<void **>(&g_dda_heap))))
    { Log("[dda] heap create failed"); return false; }
    Log("[dda] swizzle pipeline ready");
    return true;
}

static void BindDdaDescriptors(ID3D12Resource *src)
{
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_dda_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = src->GetDesc().Format; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    h.dev->CreateShaderResourceView(src, &sd, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += stride;
    h.dev->CreateUnorderedAccessView(g_dda_dst, nullptr, &ud, cpu);
}

// ---------------------------------------------------------------------------
// Gray downsample (GRAY): an honest block average RGBA -> R8 luminance.
// The block is exactly ceil(src/dst) (12x12 at 3840x2160 -> 320x180) - what
// cv2.resize(INTER_AREA) does. Bilinear sampling will NOT do: aliasing on text
// breaks the optical flow (verified).
// ---------------------------------------------------------------------------
static ID3D12RootSignature  *g_gray_rs = nullptr;
static ID3D12PipelineState  *g_gray_pso = nullptr;
// Block edges are id * src / dst, not id * ceil(src / dst): with the ceiling
// the last blocks of any size that does not divide started PAST the frame,
// ran zero iterations and wrote 0 - 46 black columns at 1366 -> 320, 53 at a
// 799-wide window. Optical flow, the scene score and the exposure all read
// this map. Products stay below 7680 * 7680, inside a uint.
static const char kGrayHlsl[] =
    "Texture2D<float4>   gSrc : register(t0);\n"
    "RWTexture2D<float>  gDst : register(u0);\n"
    "cbuffer Sizes : register(b0) { uint gSrcW; uint gSrcH; uint gDstW; uint gDstH; };\n"
    "[numthreads(8, 8, 1)]\n"
    "void CSMain(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (id.x >= gDstW || id.y >= gDstH) return;\n"
    "    uint x0 = id.x * gSrcW / gDstW, y0 = id.y * gSrcH / gDstH;\n"
    "    uint x1 = max(x0 + 1, (id.x + 1) * gSrcW / gDstW);\n"
    "    uint y1 = max(y0 + 1, (id.y + 1) * gSrcH / gDstH);\n"
    "    float sum = 0.0f;\n"
    "    for (uint y = y0; y < y1; ++y)\n"
    "        for (uint x = x0; x < x1; ++x)\n"
    "        {\n"
    "            float4 c = gSrc.Load(int3(x, y, 0));\n"
    "            sum += dot(c.rgb, float3(0.299f, 0.587f, 0.114f));\n"
    "        }\n"
    "    gDst[id.xy] = sum / (float)((x1 - x0) * (y1 - y0));\n"
    "}\n";

static bool EnsureGrayPipeline()
{
    if (g_gray_pso) return true;
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(kGrayHlsl, sizeof(kGrayHlsl) - 1, "gray-area.hlsl",
                            nullptr, nullptr, "CSMain", "cs_5_0", 0, 0, &code, &err);
    if (FAILED(hr)) { Log("[gray] compile failed: %s", err ? (char *)err->GetBufferPointer() : "?"); return false; }
    D3D12_DESCRIPTOR_RANGE r0 = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0 };
    D3D12_DESCRIPTOR_RANGE r1 = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0 };
    D3D12_ROOT_PARAMETER prm[3] = {};
    prm[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    prm[0].Constants.Num32BitValues = 4; prm[0].Constants.ShaderRegister = 0;
    prm[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    prm[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    prm[1].DescriptorTable.NumDescriptorRanges = 1; prm[1].DescriptorTable.pDescriptorRanges = &r0;
    prm[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    prm[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    prm[2].DescriptorTable.NumDescriptorRanges = 1; prm[2].DescriptorTable.pDescriptorRanges = &r1;
    prm[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 3; rsd.pParameters = prm;
    ID3DBlob *sig = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)))
    { Log("[gray] RS serialize failed"); return false; }
    if (FAILED(h.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                          __uuidof(ID3D12RootSignature),
                                          reinterpret_cast<void **>(&g_gray_rs))))
    { Log("[gray] RS create failed"); return false; }
    sig->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_gray_rs;
    pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
    if (FAILED(h.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                 reinterpret_cast<void **>(&g_gray_pso))))
    { Log("[gray] PSO create failed"); return false; }
    code->Release();
    Log("[gray] AREA pipeline ready");
    return true;
}

// Open the reverse client mapping (GRAY). w/h is the luminance size (320x180).
// --- OUTS: the section for the returned pixels ---------------------------
// Layout: [0..8) uint64 seqlock (odd while writing, even when done),
//         [8..8+size) the RGBA8 frame.
static HANDLE g_out_file;
static BYTE  *g_out_map;
static size_t g_out_bytes;
static uint64_t g_out_seq;

static void CloseOut()
{
    if (g_out_map != nullptr) { UnmapViewOfFile(g_out_map); g_out_map = nullptr; }
    if (g_out_file != nullptr) { CloseHandle(g_out_file); g_out_file = nullptr; }
    g_out_bytes = 0;
}

static bool OpenOut(const VideoOutCmd &oc)
{
    CloseOut();
    if (oc.width == 0 || oc.height == 0) { Log("[outs] off"); return true; }
    char name[64] = {};
    memcpy(name, oc.name, sizeof(name) - 1);
    const size_t need = static_cast<size_t>(oc.width) * oc.height * 4 + 8; // + seqlock
    g_out_file = OpenFileMappingA(FILE_MAP_WRITE, FALSE, name);
    if (g_out_file == nullptr)
    { Log("[outs] OpenFileMapping('%s') failed %lu", name, GetLastError()); return false; }
    // The client created the section and we must not write past its end.
    // The size cannot be asked with GetFileSizeEx: a section object is not a
    // file, and a pagefile-backed one answers 0 - that rejected every client
    // outright (the audit #3 check, caught by test_out_shm). So map the whole
    // section and ask the size of the mapped region instead.
    g_out_map = static_cast<BYTE *>(MapViewOfFile(g_out_file, FILE_MAP_WRITE, 0, 0, 0));
    if (g_out_map == nullptr)
    {
        Log("[outs] MapViewOfFile('%s') failed %lu", name, GetLastError());
        CloseHandle(g_out_file); g_out_file = nullptr;
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi = {};
    const size_t have = (VirtualQuery(g_out_map, &mbi, sizeof(mbi)) == sizeof(mbi))
                            ? static_cast<size_t>(mbi.RegionSize) : 0u;
    if (have < need)
    {
        Log("[outs] section '%s' is %zu bytes, need %zu - ignoring", name, have, need);
        CloseOut();
        return false;
    }
    g_out_bytes = need;
    Log("[outs] pixels will go into '%s', %zu bytes", name, need);
    return true;
}

// Deliver the pixels: into the section when it is agreed and the frame fits
// EXACTLY (a mismatched size would leave stale bytes in the tail - the client
// copies the whole slot), otherwise the old way - inline through the pipe.
// The seqlock in the first 8 bytes lets the client detect a torn frame:
// odd while we write, even when done.
// Set by DownloadVideoFrame when it wrote the pixels straight into the OUTS
// section (the client's result mapping): DeliverPixels then only answers.
static bool g_pixels_in_out = false;

static bool DeliverPixels(const std::vector<BYTE> &output, uint32_t index,
                          int64_t pts)
{
    if (g_pixels_in_out)
    {
        g_pixels_in_out = false;
        VideoResultHeader out = { OUT_MAGIC, index, OUT_STATUS_OK | g_frame_status,
                                  OUT_BYTES_IN_SHM, g_last_eval_result, pts };
        return WriteExact(g_wire, &out, sizeof(out));
    }
    if (g_out_map != nullptr && !output.empty()
        && output.size() + 8 == g_out_bytes)
    {
        uint64_t seq = ++g_out_seq;
        if ((seq & 1) == 0) ++seq;          // make it odd: writing
        memcpy(g_out_map, &seq, sizeof(seq));
        memcpy(g_out_map + 8, output.data(), output.size());
        ++seq;                              // even: done
        memcpy(g_out_map, &seq, sizeof(seq));
        g_out_seq = seq;                    // or the next frame repeats this odd value
        VideoResultHeader out = { OUT_MAGIC, index, OUT_STATUS_OK | g_frame_status,
                                  OUT_BYTES_IN_SHM, g_last_eval_result, pts };
        return WriteExact(g_wire, &out, sizeof(out));
    }
    VideoResultHeader out = { OUT_MAGIC, index, OUT_STATUS_OK | g_frame_status,
                              static_cast<uint32_t>(output.size()),
                              g_last_eval_result, pts };
    return WriteExact(g_wire, &out, sizeof(out))
        && WriteExact(g_wire, output.data(), output.size());
}

static void RefreshGray();
static bool OpenGray(const VideoGrayCmd &gc)
{
    CloseGray();
    char name[64] = {};
    memcpy(name, gc.name, sizeof(name) - 1);
    if (gc.width == 0 || gc.height == 0) { Log("[gray] off"); return true; }
    const size_t need = static_cast<size_t>(gc.width) * gc.height;
    g_gray_file = OpenFileMappingA(FILE_MAP_WRITE, FALSE, name);
    if (g_gray_file == nullptr) { Log("[gray] OpenFileMapping('%s') failed %lu", name, GetLastError()); return false; }
    g_gray_map = static_cast<BYTE *>(MapViewOfFile(g_gray_file, FILE_MAP_WRITE, 0, 0, need));
    if (g_gray_map == nullptr) { Log("[gray] MapViewOfFile(%zu) failed %lu", need, GetLastError()); CloseHandle(g_gray_file); g_gray_file = nullptr; return false; }
    g_gray_bytes = need; g_gray_w = gc.width; g_gray_h = gc.height;
    if (!EnsureGrayPipeline()) return false;
    // R8 UAV texture
    D3D12_HEAP_PROPERTIES def = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = gc.width; td.Height = gc.height; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(h.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td,
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                              __uuidof(ID3D12Resource),
                                              reinterpret_cast<void **>(&g_gray_uav))))
    { Log("[gray] UAV tex failed"); return false; }
    // The readback row pitch comes from the driver, not from the width:
    // D3D12 readback rows are aligned (320 is not a multiple of 256, so a
    // packed pitch would be UB - the copy would write past the row and the
    // client would read garbage on the last rows). Ask the driver for the
    // real footprint and size the buffer for pitch*h (code review finding).
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    h.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_size, &total);
    if (rows != gc.height || row_size < gc.width)
    { Log("[gray] unexpected footprint %ux%u row %llu", rows, gc.height, (unsigned long long)row_size); return false; }
    g_gray_pitch = static_cast<UINT>(fp.Footprint.RowPitch);
    // a readback buffer of exactly pitch*h bytes
    D3D12_HEAP_PROPERTIES rb = { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(g_gray_pitch) * gc.height; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(h.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd,
                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              __uuidof(ID3D12Resource),
                                              reinterpret_cast<void **>(&g_gray_readback))))
    { Log("[gray] readback failed"); return false; }
    g_gray_mapped = true;
    // `name`, the terminated copy: gc.name is the client's 64 bytes, and
    // nothing says the client left a NUL in them.
    Log("[gray] mapping '%s' %ux%u (%zu B, pitch %u) active", name, gc.width, gc.height, need, g_gray_pitch);
    RefreshGray();
    return true;
}

// Run the AREA average g_dda_dst -> gray and write it into the client mapping.
// Called from DdaGrab after the swizzle (it cannot be in the same Begin/End
// block - a separate fence is needed), hence its own Begin/End here.
static bool g_capture_gray_ok = true;
// Records the gray into the command list the capture has open: it used to
// be a submission of its own, with its own wait, right after the capture's -
// ~0.3 ms a frame of submit, wait and idle GPU between the two (NS_PHASE).
// CopyGrayOut hands it to the client once the capture's fence is done.
static bool RecordGray()
{
    if (!g_gray_mapped || !g_dda_dst) return false;
    // Is g_dda_dst in COPY_SOURCE after the copy into v.color? No - after the
    // swizzle it goes back to UNORDERED_ACCESS (see DdaGrab). We read it as an SRV.
    D3D12_RESOURCE_BARRIER to_srv = Transition(g_dda_dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h.list->ResourceBarrier(1, &to_srv);
    // descriptors: 2 = SRV g_dda_dst, 3 = UAV g_gray_uav (0-1 are the swizzle's)
    const UINT stride = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_dda_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += 2 * static_cast<SIZE_T>(stride);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    h.dev->CreateShaderResourceView(g_dda_dst, &sd, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8_UNORM; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu; cpu2.ptr += stride;
    h.dev->CreateUnorderedAccessView(g_gray_uav, nullptr, &ud, cpu2);
    ID3D12DescriptorHeap *heaps[] = { g_dda_heap };
    h.list->SetDescriptorHeaps(1, heaps);
    h.list->SetComputeRootSignature(g_gray_rs);
    h.list->SetPipelineState(g_gray_pso);
    const UINT sizes[4] = { g_dda_w, g_dda_h, g_gray_w, g_gray_h };
    h.list->SetComputeRoot32BitConstants(0, 4, sizes, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g0 = g_dda_heap->GetGPUDescriptorHandleForHeapStart();
    g0.ptr += 2 * static_cast<UINT64>(stride);
    D3D12_GPU_DESCRIPTOR_HANDLE g1 = g0; g1.ptr += stride;
    h.list->SetComputeRootDescriptorTable(1, g0);
    h.list->SetComputeRootDescriptorTable(2, g1);
    h.list->Dispatch((g_gray_w + 7) / 8, (g_gray_h + 7) / 8, 1);
    // gray UAV -> COPY_SOURCE, copy into the readback buffer
    D3D12_RESOURCE_BARRIER to_copy = Transition(g_gray_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
    h.list->ResourceBarrier(1, &to_copy);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = g_gray_uav; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = g_gray_readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Width = g_gray_w;
    dst.PlacedFootprint.Footprint.Height = g_gray_h;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = g_gray_pitch;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_UNORM;
    h.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    // Put g_dda_dst back into COPY_SOURCE? No - it stays
    // NON_PIXEL_SHADER_RESOURCE for the next swizzle? In DdaGrab it is put
    // back into UNORDERED_ACCESS after the copy. Here we took it into
    // NON_PIXEL from UNORDERED_ACCESS - so we put it back.
    D3D12_RESOURCE_BARRIER back_uav = Transition(g_dda_dst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER back_uav2 = Transition(g_gray_uav, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER backs[2] = { back_uav, back_uav2 };
    h.list->ResourceBarrier(2, backs);
    return true;
}

// After the fence of the list RecordGray went into.
static bool CopyGrayOut()
{
    // map the readback -> memcpy into the client mapping. The readback
    // rows are pitch-aligned; the client mapping is packed w*h, so the
    // copy is row by row (code review finding).
    BYTE *mapped = nullptr;
    D3D12_RANGE rr = { 0, static_cast<SIZE_T>(g_gray_pitch) * g_gray_h };
    if (FAILED(g_gray_readback->Map(0, &rr, reinterpret_cast<void **>(&mapped)))) return false;
    for (UINT y = 0; y < g_gray_h; ++y)
        memcpy(g_gray_map + static_cast<size_t>(y) * g_gray_w,
               mapped + static_cast<size_t>(y) * g_gray_pitch, g_gray_w);
    g_gray_readback->Unmap(0, nullptr);
    return true;
}

// The channel has just opened: give it the picture already captured. The
// window may be standing still, and then no capture is coming to fill it - and
// the flag below still said what it said before there was a channel. CAP1 took
// that for a failed update and ended the worker, on a picture nothing is wrong
// with.
static void RefreshGray()
{
    g_capture_gray_ok = true;
    if (!g_dda_ready || g_dda_dst == nullptr || !BeginCommands()) return;
    if (!RecordGray()) { AbortCommands(); return; }
    if (WaitFenceValue(h.fence, EndCommands(), 10000, "gray-open")) CopyGrayOut();
}

// The scene cut of the last capture, decided by native/scene_cut.h - the twin
// of app/scene_cut.py, which guides.py runs on the same grey on the client,
// so the cut lands on the same frames whichever side decides it. It replaced
// mean(|grey - previous grey|) / 255 > 0.24, which reset on every frame of a
// fast cel-shaded pan and missed cuts between dark pictures. The detector
// keeps its own copy of the previous frame - g_gray_map is the client's to
// read. g_scene_score is the aligned difference in units of 2 x MAD (a cut
// needs more than 0.40 of it and the envelope test), clamped to 1.
static ns_scene::Detector g_scene_detector;
static float g_scene_score = 0.0f;
static bool g_scene_cut = false;
static bool g_scene_fresh = false;      // a capture scored since a frame took it

static void UpdateSceneScore()
{
    if (g_gray_map == nullptr || g_gray_w == 0 || g_gray_h == 0) return;
    g_scene_fresh = true;
    const ns_scene::Result r = g_scene_detector.Step(
        g_gray_map, static_cast<int>(g_gray_w), static_cast<int>(g_gray_h),
        static_cast<int>(g_gray_w));
    g_scene_cut = r.cut;
    g_scene_score = r.score;
}

// There was an adaptive exposure here: the frame's mean luminance mapped
// into DLSS.Exposure.Scale to brighten dark scenes. The NR runtime never reads
// that parameter - its DLL carries no "Exposure" string at all, and outputs
// with Exposure.Scale and Pre.Exposure forced to 0.3, 1.0 and 3.0 are byte for
// byte the same (2026-10-08) - so the stage only claimed in the log to do
// something. A brightening that works has to happen before the network.

// Open capture. w/h = capture size; the worker keeps its own pipe for motion.
// The D3D11 device the capture runs on. Desktop Duplication and Windows
// Graphics Capture both hand their frames to the same bridge into D3D12, so
// they share one device; CloseDda releases it, and only one source is ever
// open at a time.
static bool EnsureCaptureDevice()
{
    if (g_dda_d11 != nullptr) return true;
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)))
    { Log("[cap] DXGI factory failed"); return false; }
    // The adapter the network landed on - NOT the raw NS_GPU. The capture has
    // to be on the same card as the network, because the frame crosses to
    // D3D12 through a shared handle and a shared handle does not cross
    // adapters. Reading NS_GPU here meant that an index the network had
    // REJECTED (a hybrid laptop's iGPU at index 0, which is also the shipped
    // default) still got the capture: the network on the 4090, the capture
    // on the integrated chip, and nothing on screen (issue #34).
    const int want = ActiveAdapterIndex();
    IDXGIAdapter1 *adapter = nullptr;
    if (FAILED(factory->EnumAdapters1(want >= 0 ? (UINT)want : 0, &adapter)))
    { Log("[cap] no adapter %d", want >= 0 ? want : 0); factory->Release(); return false; }
    if (want >= 0) Log("[cap] adapter %d, the one the network runs on", want);
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                         D3D11_SDK_VERSION, &g_dda_d11, nullptr,
                                         &g_dda_ctx);
    adapter->Release(); factory->Release();
    if (FAILED(hr)) { Log("[cap] D3D11 device failed 0x%08X", hr); return false; }
    return true;
}

static void CloseWgc();

// NS_OUTPUT: which OUTPUT of the chosen adapter to duplicate, by DXGI device
// name ("\\\\.\\DISPLAY2"). Without it the worker duplicated output 0 - on a
// multi-monitor machine that is the primary one, while the client was built
// for the chosen monitor and showed an empty picture on it (#28, #33). The
// name is the identity: it survives a reorder, an unplug or a dock change.
// An explicit name that is not on this adapter is a GPU/monitor mismatch, not
// permission to substitute output 0.  The client can still relay its Python
// capture through CPU memory to the selected network GPU; silently enhancing
// another desktop is worse than taking that safe fallback (#88).
static IDXGIOutput *EnumCaptureOutput(IDXGIAdapter1 *adapter)
{
    wchar_t want[64] = {};
    const DWORD got = GetEnvironmentVariableW(L"NS_OUTPUT", want, 64);
    // How many outputs this adapter actually exposes, named. A diagnostic
    // package lists every display driver in the registry, including
    // display-only adapters (Parsec, Cherry, virtual desktop tools) that
    // DXGI never reports as an adapter - so "the bundle lists a Parsec
    // display but the log never mentions it" had no honest answer (#96).
    // This line is that answer: these are the outputs the capture can use.
    {
        UINT total = 0;
        for (UINT i = 0; ; ++i)
        {
            IDXGIOutput *probe = nullptr;
            if (FAILED(adapter->EnumOutputs(i, &probe)) || probe == nullptr) break;
            DXGI_OUTPUT_DESC d = {};
            probe->GetDesc(&d);
            Log("[cap] output %u: %ls %dx%d at (%d,%d)", i, d.DeviceName,
                d.DesktopCoordinates.right - d.DesktopCoordinates.left,
                d.DesktopCoordinates.bottom - d.DesktopCoordinates.top,
                d.DesktopCoordinates.left, d.DesktopCoordinates.top);
            probe->Release();
            ++total;
        }
        Log("[cap] the capture adapter exposes %u output(s) - capture is limited to these", total);
    }
    UINT index = 0;
    if (got >= _countof(want))
    {
        Log("[dda] NS_OUTPUT is too long to resolve - refusing DDA (Python will relay frames)");
        return nullptr;
    }
    if (got > 0)
    {
        bool found = false;
        for (UINT i = 0; ; ++i)
        {
            IDXGIOutput *candidate = nullptr;
            // Any failure ends the search, not just NOT_FOUND: on another
            // error EnumOutputs leaves the pointer null and the GetDesc
            // below would dereference it (audit, cpp-worker).
            if (FAILED(adapter->EnumOutputs(i, &candidate)) || candidate == nullptr) break;
            DXGI_OUTPUT_DESC desc = {};
            candidate->GetDesc(&desc);
            const bool match = wcscmp(desc.DeviceName, want) == 0;
            candidate->Release();
            if (match) { index = i; found = true; break; }
        }
        if (found)
            Log("[dda] output %u selected by NS_OUTPUT (%ls)", index, want);
        else
        {
            Log("[dda] NS_OUTPUT=%ls is not an output of this adapter - "
                "refusing DDA (Python will relay frames)", want);
            return nullptr;
        }
    }
    IDXGIOutput *output = nullptr;
    if (FAILED(adapter->EnumOutputs(index, &output))) return nullptr;
    return output;
}

static bool OpenDda(UINT w, UINT hgt)
{
    CloseWgc();              // one source at a time; this also frees the bridge
    // The desktop is the source now, so the window target is forgotten with
    // it: the NO_COLOR recovery reopens "the capture" and preferred a stale
    // window handle over this desktop one (a WGCW 0 then DDA1 sequence).
    g_wgc_hwnd = nullptr;
    CloseDda();
    if (w == 0 || hgt == 0) { Log("[dda] capture off"); return true; }
    if (GetTickCount64() < g_test_capture_refused_until)
    { Log("[test] DuplicateOutput refused (secure desktop)"); return false; }
    if (!EnsureDdaSwizzle()) return false;
    if (!EnsureCaptureDevice()) return false;
    IDXGIFactory1 *factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory);
    if (FAILED(hr)) { Log("[dda] factory failed 0x%08X", hr); return false; }
    // Same adapter as the capture device, or DuplicateOutput would be asked
    // to duplicate an output that belongs to another card.
    const int want_dda = ActiveAdapterIndex();
    IDXGIAdapter1 *adapter = nullptr;
    if (FAILED(factory->EnumAdapters1(want_dda >= 0 ? (UINT)want_dda : 0, &adapter)))
    { Log("[dda] no adapter %d", want_dda >= 0 ? want_dda : 0); factory->Release(); return false; }
    IDXGIOutput *output = EnumCaptureOutput(adapter);
    if (output == nullptr) { Log("[dda] no output"); adapter->Release(); factory->Release(); return false; }
    // Is the captured display in HDR? The network is trained on SDR and the
    // result on an HDR desktop reads as "everything is too bright, and the
    // sliders do nothing" (issue #27 territory; a user asked for this notice
    // in issue #33). Asked of the OUTPUT being captured, not of the registry:
    // the registry answer is per monitor and says nothing about which one is
    // on screen here.
    {
        IDXGIOutput6 *out6 = nullptr;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void **)&out6)))
        {
            DXGI_OUTPUT_DESC1 d1 = {};
            if (SUCCEEDED(out6->GetDesc1(&d1)))
            {
                // Every PQ (ST.2084) colour space counts, not just the one
                // a display most commonly reports: full and studio range,
                // RGB and YCbCr. Matching a single value would miss an HDR
                // display that reports one of the others - a false NEGATIVE,
                // which is the harmless direction but still wrong.
                //
                // The raw number is logged either way, so a case this list
                // does not cover can be settled from a user's log instead of
                // by guesswork.
                const bool hdr =
                    d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                    d1.ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020 ||
                    d1.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020 ||
                    d1.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020;
                // The bit depth belongs in the log too. That a display was
                // set to 10 bits per colour was something one reporter
                // found by trying settings until the symptom moved (#58);
                // it should be a line anyone can read instead.
                Log("[dda] output colour space %d, %u bits per colour%s",
                    (int)d1.ColorSpace, d1.BitsPerColor,
                    hdr ? " - HDR IS ON for the captured display" : "");
                // The bit depth decides the duplication path below: a scan-out
                // deeper than 8 bits alternates FP16/BGRA8 through the legacy
                // DuplicateOutput, so that case is pinned to FP16 through
                // DuplicateOutput1 instead (#89).
                g_capture_deep_bits = d1.BitsPerColor;
            }
            out6->Release();
        }
    }
    IDXGIOutput1 *output1 = nullptr;
    if (FAILED(output->QueryInterface(__uuidof(IDXGIOutput1), (void **)&output1)))
    { Log("[dda] no Output1"); output->Release(); adapter->Release(); factory->Release(); return false; }
    DXGI_OUTPUT_DESC output_desc = {};
    output->GetDesc(&output_desc);
    g_capture_monitor = output_desc.Monitor;
    g_capture_display = CaptureDisplay(g_capture_monitor);
    g_dda_hdr_mode = HdrEnabled() && g_capture_display.enabled;
    IDXGIOutput5 *output5 = nullptr;
    hr = E_FAIL;
    const bool has_output5 = SUCCEEDED(output->QueryInterface(
        __uuidof(IDXGIOutput5), (void **)&output5));
    // The display can produce a high-colour surface - HDR-capable, or a
    // scan-out deeper than 8 bits per colour. That combination is what makes
    // the legacy DuplicateOutput below alternate FP16 and BGRA8: a real v1.13.1
    // log (#89, an HDR-capable display with HDR compatibility OFF) shows
    // `[dda] SDR capture fixed to BGRA8 through legacy duplication` followed by
    // 1955 FP16<->BGRA8 flips in 133 s, each one tearing the whole capture
    // bridge down, and `grab 43.0ms` against `NR 18.3 fps`. The same log shows
    // the storm stops completely - 0 flips for the rest of the session, and
    // `grab 3.0ms` against `NR 48.6 fps` - once the IDXGIOutput5 path is taken,
    // because DuplicateOutput1 accepts the high-colour format instead of
    // letting the compositor choose per frame.
    //
    // Note the reporter's log line: `output colour space 12, 8 bits per
    // colour`. The bit depth alone is NOT the trigger - an HDR-capable display
    // can report 8 - so the test is the display's own advanced-colour
    // capability, which is the same fact that made FP16 available at all.
    const bool high_colour_display = g_capture_display.enabled
                                     || g_capture_deep_bits > 8
                                     || g_dda_format_flips;
    g_dda_legacy = false;
    if (!g_dda_hdr_mode && has_output5 && high_colour_display)
    {
        // High-colour display with HDR compatibility off: ask for FP16 FIRST
        // through DuplicateOutput1. The capture shader already converts FP16 to
        // SDR (isFloat), so the picture stays what the user asked for - HDR
        // compatibility still governs the PRESENTATION, not the capture format,
        // and the log says so: `capture=FP16 (10-bit output) - presented as
        // SDR`. Accepting BGRA8 as the second format keeps a driver that
        // refuses FP16 working.
        const DXGI_FORMAT deep_formats[] = {
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = output5->DuplicateOutput1(g_dda_d11, 0, _countof(deep_formats),
                                       deep_formats, &g_dda_dup);
        if (SUCCEEDED(hr))
            Log(g_dda_format_flips && g_capture_deep_bits <= 8 && !g_capture_display.enabled
                    ? "[dda] the legacy duplication alternated formats: FP16 "
                      "duplication pinned through IDXGIOutput5 (no format flips)"
                    : "[dda] 10-bit scan-out: FP16 duplication pinned through "
                      "IDXGIOutput5 (no format flips)");
        else
            Log("[dda] FP16 duplication refused 0x%08X on a %u-bit output - "
                "falling back to legacy SDR", hr, g_capture_deep_bits);
    }
    if (SUCCEEDED(hr))
    {
        // Already opened above: the 10-bit path pinned the format itself.
    }
    else if (!g_dda_hdr_mode)
    {
        // DuplicateOutput1 was meant to pin SDR to the one advertised BGRA8
        // format. Real v1.12 logs from two drivers (#86 and #89) proved that
        // contract insufficient here: AcquireNextFrame still alternated FP16
        // and BGRA8 thousands of times although DuplicateOutput1 succeeded.
        // The original DuplicateOutput has the stronger SDR behaviour we need:
        // DXGI converts the desktop to 32-bit BGRA. Use it deliberately while
        // HDR compatibility is off, so one driver quirk cannot rebuild the
        // bridge on every mouse movement.
        hr = output1->DuplicateOutput(g_dda_d11, &g_dda_dup);
        g_dda_legacy = SUCCEEDED(hr);
        if (SUCCEEDED(hr))
            Log("[dda] SDR capture fixed to BGRA8 through legacy duplication");
    }
    else if (has_output5)
    {
        // HDR compatibility is the only mode that needs a high-colour surface.
        // Keep BGRA8 as the fallback format accepted by DuplicateOutput1.
        const DXGI_FORMAT hdr_formats[] = {
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = output5->DuplicateOutput1(g_dda_d11, 0, _countof(hdr_formats),
                                       hdr_formats, &g_dda_dup);
        if (FAILED(hr))
            Log("[hdr] FP16 duplication refused 0x%08X - capturing in SDR instead", hr);
    }
    else
        Log("[hdr] this Windows has no IDXGIOutput5 - capturing in SDR instead");
    // The QueryInterface above is what creates the reference, and it runs on
    // whichever path is taken - so this release has to as well. Keeping the
    // release inside a branch (which is how this read before the high-colour
    // path existed) leaks one reference on every path that branch does not
    // cover: an 8-bit display never enters the HDR branch, and an HDR-capable
    // display reporting 8 bits per colour (#89) is not covered by a "deeper
    // than 8 bits" test either.
    if (has_output5)
        output5->Release();
    if (g_dda_hdr_mode && FAILED(hr))
    {
        // HDR was requested but Output5 could not provide it. Fall back to the
        // stable SDR conversion, and never silently: the first staged frame
        // logs "capture=SDR" and the menu warns that HDR is not preserved.
        // g_dda_hdr_mode stays true so DdaGrab can still notice a real desktop
        // HDR mode change without reopening the duplication every second.
        hr = output1->DuplicateOutput(g_dda_d11, &g_dda_dup);
        g_dda_legacy = SUCCEEDED(hr);
    }
    output1->Release(); output->Release(); adapter->Release(); factory->Release();
    if (FAILED(hr)) { Log("[dda] DuplicateOutput failed 0x%08X", hr); return false; }
    // How the display is rotated, in the duplication's own words. Nothing
    // acts on it yet: a rotated desktop is duplicated UNROTATED, so on
    // "Landscape (flipped)" the picture we hand back is upside down, and on
    // a portrait mode the width and the height are swapped as well (issue
    // #47). Reading it is the half that can be shipped without a rotated
    // display to test on - the next log says what Windows actually reports
    // for that mode, which is what a fix has to key off.
    {
        DXGI_OUTDUPL_DESC dd = {};
        g_dda_dup->GetDesc(&dd);
        static const char *kRot[] = { "unspecified", "none", "90", "180", "270" };
        const unsigned r = (unsigned)dd.Rotation;
        // 180 - "Landscape (flipped)" - is the case that can be undone here
        // and nowhere else: the frame keeps its size, so turning it over as
        // it is read is the whole fix. Everything downstream then sees an
        // upright desktop: the network, the optical flow, the gray channel
        // and the picture that goes back on screen.
        //
        // 90 and 270 swap the width and the height, which changes the size
        // the whole pipeline was built for - the work resolution, the shared
        // memory, the overlay. That is not a shader flag, and it stays
        // unhandled rather than half-handled (issue #47).
        g_capture_rotate180 = (r == DXGI_MODE_ROTATION_ROTATE180);
        const bool unhandled = (r == DXGI_MODE_ROTATION_ROTATE90 ||
                                r == DXGI_MODE_ROTATION_ROTATE270);
        Log("[dda] desktop rotation: %s%s", r < 5 ? kRot[r] : "?",
            g_capture_rotate180 ? " - turned back over on capture"
            : unhandled ? " - NOT handled: the width and the height are "
                          "swapped, the picture will not match the screen"
                        : "");
    }
    g_dda_w = w; g_dda_h = hgt; g_dda_active = true;
    g_capture_lost = false;
    g_dda_first_frame = true;   // the duplication has produced nothing yet
    g_dda_empty_said = false;
    Log("[dda] capture %ux%u active", w, hgt);
    return true;
}

// The phase profiler is declared below (before RunVideo), but the probe is
// needed here - so the phase list and the prototypes are hoisted up.
enum { PH_ACQ, PH_DDA, PH_UPLOAD, PH_EVAL, PH_PRESENT, PH_FRAME, PH_COUNT };
static double PhaseNow();
static void PhaseAdd(int idx, double t0);
static bool PhaseEnabled();

// FormatChanged is NOT SizeChanged. SDR DDA is converted to BGRA8 through the
// original DuplicateOutput (#86/#89), so a 10-bit scan-out cannot alternate
// FP16/BGRA8 and churn this bridge. The distinction remains load-bearing for
// WGC and the HDR path: those sources can still change format, and reopening
// the whole capture for it costs far more than rebuilding this bridge.
enum class StageResult { Ok, SizeChanged, FormatChanged, Failed };

// Everything between "a captured D3D11 texture" and "the bytes are in the
// shared texture and D3D12 may read them". Desktop Duplication and Windows
// Graphics Capture produce the same kind of texture, so this half of the path
// exists once. The caller owns the source frame and releases it afterwards -
// duplication may only call ReleaseFrame() once the fence below has fired.
// NS_GPU_WAIT_CAPTURE=1 (an experiment, off by default): the D3D12 queue
// waits for the D3D11 copy instead of this thread. The swizzle is submitted at
// once behind a GPU-side wait, the CPU waits once - for the swizzle - and the
// duplication's frame is released after that. One CPU<->GPU hand-off less per
// captured frame; for an A/B with NS_PHASE (the `dda(total)` phase).
static bool GpuWaitCapture()
{
    static int cached = -1;
    if (cached < 0)
    {
        char buf[8] = {};
        cached = (GetEnvironmentVariableA("NS_GPU_WAIT_CAPTURE", buf, sizeof(buf)) > 0 &&
                  buf[0] == '1') ? 1 : 0;
        if (cached) Log("[cap] the D3D11 copy is waited for on the GPU (NS_GPU_WAIT_CAPTURE)");
    }
    return cached == 1;
}

// The D3D11 copy up to `value`, waited for on this thread.
static bool WaitDdaCopy(UINT64 value)
{
    if (g_dda_signal == nullptr || g_dda_signal->GetCompletedValue() >= value) return true;
    if (g_dda_fence_ev == nullptr)
        g_dda_fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_dda_fence_ev != nullptr) ResetEvent(g_dda_fence_ev);   // a late earlier completion
    if (g_dda_fence_ev != nullptr &&
        SUCCEEDED(g_dda_signal->SetEventOnCompletion(value, g_dda_fence_ev)))
        WaitForSingleObject(g_dda_fence_ev, 5000);
    return g_dda_signal->GetCompletedValue() >= value;
}

static StageResult StageCapturedFrame(ID3D11Texture2D *frame, UINT *out_w, UINT *out_h,
                                      DXGI_FORMAT *out_format = nullptr,
                                      UINT64 *gpu_wait_value = nullptr)
{
    if (gpu_wait_value != nullptr) *gpu_wait_value = 0;
    D3D11_TEXTURE2D_DESC fd = {};
    frame->GetDesc(&fd);
    if (out_w != nullptr) *out_w = fd.Width;
    if (out_h != nullptr) *out_h = fd.Height;
    if (out_format != nullptr) *out_format = fd.Format;
    // R10G10B10A2 belongs here too. An output set to 10 bits per colour can
    // hand the duplicated desktop back in it, and refusing the format means
    // refusing every frame: nothing is ever captured again and the picture
    // stops where it was. That is the shape of "it immediately turns into a
    // black screen the moment I switch to 10bpc" (#58) - and before this
    // check existed the same frame went through with an SRV hardcoded to
    // BGRA, which is the other half of that report.
    //
    // Nothing downstream needs to change: the SRV takes the source's own
    // format, and a UNORM format of any width reads as the same normalised
    // floats in the capture shader, which writes into an 8-bit destination
    // either way. The extra two bits per channel are lost there - the
    // network is 8-bit - but a slightly flatter gradient beats no picture.
    if (fd.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
        fd.Format != DXGI_FORMAT_R10G10B10A2_UNORM &&
        fd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
    { Log("[hdr] unsupported capture format %u", fd.Format); return StageResult::Failed; }
    if (g_dda_shared == nullptr)
    {
        g_capture_float = fd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        // The switch and the display's own mode decide the presentation, never
        // the format on its own: a 10-bit SDR desktop is FP16 too, and shown
        // through the HDR path it was encoded as PQ for an SDR screen.
        g_hdr_capture = g_capture_float && HdrEnabled() && g_capture_display.enabled
                        && !g_hdr_refused;
        // The format goes into the log every time the capture opens, not
        // only when it is refused: the last report needed the reporter to
        // find "10bpc" by trying settings until the symptom moved.
        Log("[cap] capture format %u (%s)", (unsigned)fd.Format,
            fd.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? "BGRA8" :
            fd.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? "RGB10A2 - a 10-bit output" :
            "FP16");
        Log("[hdr] capture=%s; neural processing=SDR proxy; export=SDR",
            g_capture_float ? (g_hdr_capture ? "FP16 scRGB"
                                             : "FP16 (10-bit output) - presented as SDR")
                            : "SDR");
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = fd.Width; sd.Height = fd.Height; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = fd.Format; sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        sd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (FAILED(g_dda_d11->CreateTexture2D(&sd, nullptr, &g_dda_shared)))
        { Log("[cap] shared tex failed"); return StageResult::Failed; }
        IDXGIResource1 *r1 = nullptr;
        g_dda_shared->QueryInterface(__uuidof(IDXGIResource1), (void **)&r1);
        if (!r1 || FAILED(r1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &g_dda_nt)))
        { Log("[cap] NT handle failed"); if (r1) r1->Release(); goto fail_capture; }
        r1->Release();
        if (FAILED(h.dev->OpenSharedHandle(g_dda_nt, __uuidof(ID3D12Resource),
                                           (void **)&g_dda_d12)))
        { Log("[cap] OpenSharedHandle failed"); goto fail_capture; }
        // cross-device signal fence
        g_dda_fence_value = 1;
        if (FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence),
                                      reinterpret_cast<void **>(&g_dda_signal))))
        { Log("[cap] signal fence failed"); goto fail_capture; }
        HANDLE nt_f = nullptr;
        h.dev->CreateSharedHandle(g_dda_signal, nullptr, GENERIC_ALL, nullptr, &nt_f);
        ID3D11Device5 *d5 = nullptr;
        if (g_dda_d11->QueryInterface(__uuidof(ID3D11Device5), (void **)&d5) == S_OK)
        {
            d5->OpenSharedFence(nt_f, __uuidof(ID3D11Fence), (void **)&g_dda_signal11);
            d5->Release();
        }
        if (nt_f) CloseHandle(nt_f);
        if (!g_dda_signal11)
        { Log("[cap] no D3D11 fence - capture invalid"); goto fail_capture; }
        D3D12_HEAP_PROPERTIES def = { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = fd.Width; td.Height = fd.Height; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(h.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  __uuidof(ID3D12Resource),
                                                  reinterpret_cast<void **>(&g_dda_dst))))
        { Log("[cap] dst UAV failed"); goto fail_capture; }
        Log("[cap] shared texture %ux%u ready", (UINT)fd.Width, (UINT)fd.Height);
    }
    // Any failure inside the "first frame" block leaves a PARTIAL bridge:
    // g_dda_shared alive with a NULL fence, and the next frame would copy
    // into the texture and hit g_dda_signal->GetCompletedValue() on null.
    // CloseDda() releases the whole bridge so the next attempt restarts
    // from scratch (audit #4, MEDIUM).
    // g_dda_shared is created for the size of the FIRST frame. When the source
    // changes size (monitor resolution, or the captured window resized), a
    // CopyResource with mismatched sizes gives device removed, and a cropped
    // copy would leave stale pixels in the tail that NGX would then evaluate -
    // garbage in the lower/right part of the frame (M2 of audit #3). So the
    // caller is told to rebuild the whole chain instead.
    {
        D3D11_TEXTURE2D_DESC sd = {};
        g_dda_shared->GetDesc(&sd);
        if (sd.Width != fd.Width || sd.Height != fd.Height)
            return StageResult::SizeChanged;
        if (sd.Format != fd.Format)
        {
            // The incoming frame's format differs from the shared texture's.
            // Through the pinned DuplicateOutput1 path above this cannot
            // happen; it is the legacy path on a driver that alternates
            // FP16/BGRA8 regardless (#86/#89).
            //
            // This teardown is what turned that into a storm: 1955 rebuilds in
            // 133 s in one real log, each one allocating a 3840x2160
            // cross-device texture plus its fences and losing the frame -
            // measured there as `grab 43.0ms` against 18.3 fps. The rebuild
            // itself is what makes the following frames valid, so it stays:
            // the fix for the storm is upstream, in pinning the duplication to
            // one format. A driver that flips anyway still gets correct
            // frames, at the cost this always had.
            Log("[cap] capture format %u -> %u - rebuilding the bridge",
                (unsigned)sd.Format, (unsigned)fd.Format);
            CloseCaptureBridge();
            return StageResult::FormatChanged;
        }
        D3D11_BOX box = { 0, 0, 0, sd.Width, sd.Height, 1 };
        g_dda_ctx->CopySubresourceRegion(g_dda_shared, 0, 0, 0, 0, frame, 0, &box);
    }
    ID3D11DeviceContext4 *ctx4 = nullptr;
    if (g_dda_ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4) == S_OK)
    {
        ctx4->Signal(g_dda_signal11, g_dda_fence_value);
        ctx4->Release();
    }
    g_dda_ctx->Flush();

    // Wait for the D3D11 copy with an event, NOT by polling with Sleep(1).
    // At the default Windows timer resolution Sleep(1) sleeps up to 15.6 ms,
    // and that gave 13 ms for the dda phase where the work takes 1-2 ms
    // (measured by the phase profiler: acq=0.0, dda=13.0).
    // SetEventOnCompletion wakes the thread precisely.
    const UINT64 want = g_dda_fence_value;
    if (gpu_wait_value != nullptr && SUCCEEDED(h.queue->Wait(g_dda_signal, want)))
    {
        *gpu_wait_value = want;
        ++g_dda_fence_value;
        return StageResult::Ok;
    }
    const DWORD wait_ms = 5000;
    if (g_dda_fence_ev == nullptr)
        g_dda_fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_dda_signal->GetCompletedValue() < want)
    {
        // Reset first: an earlier wait that timed out left its registration
        // behind, and the late copy's completion set the event - the next
        // wait returned at once and reported a false timeout.
        if (g_dda_fence_ev != nullptr) ResetEvent(g_dda_fence_ev);
        if (g_dda_fence_ev != nullptr &&
            SUCCEEDED(g_dda_signal->SetEventOnCompletion(want, g_dda_fence_ev)))
            WaitForSingleObject(g_dda_fence_ev, wait_ms);
        else
        {
            // The event is unavailable - fall back to the old polling.
            const DWORD start = GetTickCount();
            while (g_dda_signal->GetCompletedValue() < want &&
                   GetTickCount() - start < wait_ms) Sleep(1);
        }
    }
    if (g_dda_signal->GetCompletedValue() < want)
    {
        // Move past the value anyway: the copy may still finish, and the next
        // frame's wait for the SAME value would then pass at once - before
        // its own copy - and read a half-written texture.
        ++g_dda_fence_value;
        Log("[cap] signal fence timeout");
        return StageResult::Failed;
    }
    ++g_dda_fence_value;
    return StageResult::Ok;
fail_capture:
    // A partial bridge is worse than none: the texture without the fence
    // would be copied into and then dereferenced as NULL on the next frame.
    // Tear down ONLY the bridge - the source (dup/wgc, ctx, d11) stays up,
    // so the next StageCapturedFrame rebuilds the channel from scratch.
    CloseCaptureBridge();
    return StageResult::Failed;
}

// The D3D12 half: swizzle BGRA->RGBA out of the shared texture into
// g_dda_dst, copy that into v.color.tex, and hand the client the luminance
// frame the optical-flow guides need.
// The display mode of the captured monitor, asked of Windows at most once a
// second (and at once when the monitor changes). QueryDisplayConfig plus two
// DisplayConfigGetDeviceInfo calls on the frame thread; the swizzle and the
// two grabs each kept a timer of their own, so it ran two to three times a
// second - a periodic hitch where the call is slow.
static ULONGLONG g_capture_display_at = 0;
// The duplication acquire's wait. 100 ms in the frame loop; the no-colour
// retry polls with its own 10 ms steps and must not wait 100 on each of them.
static UINT g_dda_acquire_ms = 100;
// The longest a capture waits for a new frame while a GPU recording runs: a
// fraction of a 60 fps slot (the frame work still has to fit in it), so a
// still picture still fills every slot of the file.
static constexpr DWORD kCaptureWaitRecordingMs = 5;
static void RefreshCaptureDisplay(HMONITOR monitor)
{
    const ULONGLONG now = GetTickCount64();
    if (monitor == g_capture_monitor && g_capture_display_at != 0 &&
        now - g_capture_display_at <= 1000)
        return;
    g_capture_monitor = monitor;
    g_capture_display = CaptureDisplay(monitor);
    g_capture_display_at = now;
}

static bool SwizzleCaptureIntoColor(VideoState &v)
{
    RefreshCaptureDisplay(g_capture_monitor);
    g_hdr_frame_white = g_capture_display.white;
    if (!BeginCommands()) return false;
    ProfileGpuBegin(PS_SWIZZLE);
    D3D12_RESOURCE_BARRIER to_srv = Transition(g_dda_d12, D3D12_RESOURCE_STATE_COMMON,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h.list->ResourceBarrier(1, &to_srv);
    BindDdaDescriptors(g_dda_d12);
    ID3D12DescriptorHeap *heaps[] = { g_dda_heap };
    h.list->SetDescriptorHeaps(1, heaps);
    h.list->SetComputeRootSignature(g_dda_rs);
    h.list->SetPipelineState(g_dda_pso);
    D3D12_GPU_DESCRIPTOR_HANDLE g0 = g_dda_heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE g1 = g0;
    g1.ptr += h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    h.list->SetComputeRootDescriptorTable(0, g0);
    h.list->SetComputeRootDescriptorTable(1, g1);
    // rotate180 only for duplication: a WGC window is already composed the
    // way the user sees it, so turning it over would be a second rotation.
    // Source HDR controls conversion even when HDR presentation is disabled.
    // FP16 alone can also contain SDR on a high-bit-depth display.
    struct { UINT is_float; float white; UINT rotate180; UINT hdr; } hdr = {
        g_capture_float ? 1u : 0u, g_hdr_frame_white,
        (g_dda_active && g_capture_rotate180) ? 1u : 0u,
        // 1: tone-mapped for the HDR composite to invert; 2: shown as SDR
        // (no composite runs - see the capture shader).
        (g_capture_float && g_capture_display.enabled) ? (g_hdr_capture ? 1u : 2u) : 0u };
    h.list->SetComputeRoot32BitConstants(2, 4, &hdr, 0);
    h.list->Dispatch((g_dda_w + 7) / 8, (g_dda_h + 7) / 8, 1);
    // copy swizzled dst into v.color.tex
    D3D12_RESOURCE_BARRIER pre_color = Transition(v.color.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                  D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_BARRIER to_copy = Transition(g_dda_dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER pre_c[2] = { to_copy, pre_color };
    // The first copy into a fresh texture finds it in COPY_DEST already: a
    // barrier from a state it is not in is undefined (the debug layer's
    // INVALID_SUBRESOURCE_STATE), once per session and after every RNSZ.
    h.list->ResourceBarrier(v.color_in_srv ? 2 : 1, pre_c);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = g_dda_dst; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = v.color.tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    // The copy is strictly of the minimum size: g_dda_dst is fixed by the
    // first captured frame and v.color.tex by the client work/full size; when
    // the sizes diverge a whole-resource copy (a nullptr box) gives device
    // removed. A cropped frame for one tick beats a crash.
    {
        const D3D12_RESOURCE_DESC sd = g_dda_dst->GetDesc();
        const D3D12_RESOURCE_DESC dd = v.color.tex->GetDesc();
        const UINT cw = (UINT)((sd.Width < dd.Width) ? sd.Width : dd.Width);
        const UINT ch = (UINT)((sd.Height < dd.Height) ? sd.Height : dd.Height);
        // Said once per mismatch, not per frame: it lasts until the client's
        // resize, half a second or more of frames.
        static bool clip_said = false;
        const bool clipping = cw != sd.Width || ch != sd.Height;
        if (clipping && !clip_said)
            Log("[cap] size mismatch %llux%llu vs %llux%llu - clipped",
                (unsigned long long)sd.Width, (unsigned long long)sd.Height,
                (unsigned long long)dd.Width, (unsigned long long)dd.Height);
        clip_said = clipping;
        if (cw == 0 || ch == 0)
        {
            // The list is open: leaving it so made the next BeginCommands
            // reset an allocator that is still recording - a fatal failure.
            AbortCommands();
            Log("[cap] zero copy size - skip");
            return false;
        }
        D3D12_BOX box = { 0, 0, 0, cw, ch, 1 };
        h.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    D3D12_RESOURCE_BARRIER to_uav = Transition(g_dda_dst, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER to_nps = Transition(v.color.tex, D3D12_RESOURCE_STATE_COPY_DEST,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_BARRIER to_common = Transition(g_dda_d12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                  D3D12_RESOURCE_STATE_COMMON);
    D3D12_RESOURCE_BARRIER post_c[3] = { to_uav, to_nps, to_common };
    h.list->ResourceBarrier(3, post_c);
    v.color_in_srv = true;
    // The luminance frame (320x180) for the optical flow and the scene score,
    // in the same list.
    const bool gray = RecordGray();
    ProfileGpuEnd(PS_SWIZZLE);
    const UINT64 fence = EndCommands();
    if (!ProfileWait(PS_SWIZZLE, fence, 10000)) { Log("[cap] swizzle fence timeout"); return false; }
    g_capture_identical = false;
    if (gray && CopyGrayOut())
    {
        const size_t n = static_cast<size_t>(g_gray_w) * g_gray_h;
        g_capture_identical = g_gray_previous.size() == n &&
                              memcmp(g_gray_previous.data(), g_gray_map, n) == 0;
        g_gray_previous.assign(g_gray_map, g_gray_map + n);
        UpdateSceneScore();
    }
    // else best effort: guides go without a fresh frame
    g_capture_gray_ok = g_gray_mapped;
    if (g_submission_failed) return false;
    g_dda_ready = true;
    g_no_colour_retried = false;   // the dry spell is over
    return true;
}

#include "hdr_present.inl"

// Grab the latest desktop frame into v.color.tex (RGBA, GPU-resident).
static bool DdaGrab(VideoState &v)
{
    if (!g_dda_active) return false;
    g_capture_visual_changed = false;
    RefreshCaptureDisplay(g_capture_monitor);
    if (g_dda_hdr_mode != (HdrEnabled() && g_capture_display.enabled))
    {
        Log("[hdr] desktop display mode changed; recreating capture");
        if (!OpenDda(g_dda_w, g_dda_h) || !g_dda_active) MarkCaptureLost(false);
        return false;
    }
    IDXGIResource *res = nullptr;
    DXGI_OUTDUPL_FRAME_INFO fi = {};
    const double t_acq = PhaseNow();
    // The same for the desktop: a still screen answers WAIT_TIMEOUT after the
    // full acquire wait, and a recording would get one frame per wait.
    HRESULT hr = g_dda_dup->AcquireNextFrame(
        GpuRecActive() ? (std::min)(g_dda_acquire_ms, static_cast<UINT>(kCaptureWaitRecordingMs))
                       : g_dda_acquire_ms, &fi, &res);
    static unsigned test_acquires = 0;   // the injection waits for a live stream
    if (++test_acquires > 30 && TestFailureOnce("dda-lost"))
    {
        if (SUCCEEDED(hr)) { g_dda_dup->ReleaseFrame(); res->Release(); res = nullptr; }
        hr = DXGI_ERROR_ACCESS_LOST;
        g_test_capture_refused_until = GetTickCount64() + 1500;
    }
    PhaseAdd(PH_ACQ, t_acq);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;      // desktop unchanged
    if (FAILED(hr))
    {
        Log("[dda] acquire failed 0x%08X - recreating", hr);
        if (!OpenDda(g_dda_w, g_dda_h) || !g_dda_active) MarkCaptureLost(false);
        return false;
    }
    // LastPresentTime is zero for pointer-only updates. NR keeps processing
    // them, but they are not fresh desktop pictures: not in the opt-in
    // performance report, and not for Frame Generation, which holds them
    // (FgHold, #132).
    g_capture_visual_changed = fi.LastPresentTime.QuadPart != 0;
    if (g_capture_visual_changed)
    {
        LARGE_INTEGER qpf = {};
        QueryPerformanceFrequency(&qpf);
        g_capture_source_seconds = qpf.QuadPart > 0
            ? static_cast<double>(fi.LastPresentTime.QuadPart) / qpf.QuadPart : 0.0;
    }
    ProfileCapture(t_acq, static_cast<UINT64>(fi.LastPresentTime.QuadPart), "dda");
    ID3D11Texture2D *frame = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&frame)))
    {
        g_dda_dup->ReleaseFrame();
        res->Release();
        return false;
    }
    UINT new_w = 0, new_h = 0;
    DXGI_FORMAT new_format = DXGI_FORMAT_UNKNOWN;
    // With NS_GPU_WAIT_CAPTURE the copy may still be running here: `pending`
    // is its fence value, and the frame is released once it has finished.
    UINT64 pending = 0;
    StageResult st = StageCapturedFrame(frame, &new_w, &new_h, &new_format,
                                        GpuWaitCapture() ? &pending : nullptr);
    frame->Release();
    res->Release();
    // NS_TEST_FAIL_STAGE=dda-format-flip: the legacy duplication behaves like
    // the #151 driver and hands every 8th frame over in the other format.
    static unsigned test_flip_frames = 0;
    if (st == StageResult::Ok && g_dda_legacy && TestStageRequested("dda-format-flip") &&
        ++test_flip_frames % 8 == 0)
    {
        Log("[test] the legacy duplication changed format");
        if (pending) { WaitDdaCopy(pending); pending = 0; }
        CloseCaptureBridge();
        st = StageResult::FormatChanged;
    }
    // Desktop Duplication requires ReleaseFrame() only AFTER every read of the
    // frame has finished. StageCapturedFrame waits on the fence, so the copy
    // is done; releasing earlier let the compositor overwrite the surface
    // mid-copy (torn frames on motion). A copy waited for on the GPU is
    // released after the swizzle has waited for it (below).
    if (!pending) g_dda_dup->ReleaseFrame();
    // A format change already rebuilt the bridge inside StageCapturedFrame
    // and said so; it costs this one frame and nothing else (#62). On the
    // legacy path a change means this driver alternates formats whatever the
    // display reports (#151): pin the format now instead of paying a frame
    // and a bridge rebuild several times a second for the whole session.
    if (st == StageResult::FormatChanged)
    {
        if (g_dda_legacy && !g_dda_format_flips)
        {
            g_dda_format_flips = true;
            Log("[dda] the legacy duplication changed format on an %u-bit output - "
                "reopening it with the format pinned", g_capture_deep_bits);
            if (!OpenDda(g_dda_w, g_dda_h) || !g_dda_active) MarkCaptureLost(false);
        }
        return false;
    }
    if (st == StageResult::SizeChanged)
    {
        Log("[dda] capture resized -> %ux%u, format %u - recreating",
            new_w, new_h, (unsigned)new_format);
        if (!OpenDda(new_w, new_h) || !g_dda_active) MarkCaptureLost(false);
        return false;
    }
    if (st != StageResult::Ok) return false;
    // Desktop Duplication publishes an EMPTY surface on the first
    // AcquireNextFrame of a session: the desktop has not been composited in
    // yet, so there is nothing to duplicate. Swizzling it would overwrite the
    // last good frame in v.color with black, and that black is what a
    // screenshot taken right after the capture was reopened was made of
    // (#128: NR OFF suspended the capture, the screenshot woke it, and the
    // answer came from this very frame). Consume it and keep what is already
    // there; g_dda_ready stays false, so a consumer asking for pixels is told
    // "no colour yet" and gets the next frame instead of a black one.
    //
    // NOT done for WGC: a window's frame pool carries frames the window has
    // already produced, so its first frame is the picture, and discarding it
    // starves a static window of the only frame it will ever offer
    // (test_pixels_after_resize).
    if (g_dda_first_frame)
    {
        // Only an EMPTY first surface is consumed. A session's first frame
        // that carries a picture IS the current desktop, and it is exactly
        // what the no-colour fallback reopens the capture to get: discarding
        // it unconditionally threw that frame away, the retries then answered
        // WAIT_TIMEOUT on a still desktop, and a screenshot came back empty
        // (F3). Measured on the bench: the empty surface reports
        // AccumulatedFrames = 0 and LastPresentTime = 0 and reads black,
        // while the frame carrying the desktop reports AccumulatedFrames >= 1
        // and a real LastPresentTime (probe_dda_pixels).
        //
        // And not only the very first: until a frame carries the desktop, the
        // surface was never written. On a still desktop with the mouse moving
        // the next frames are pointer-only updates - AccumulatedFrames 0,
        // LastPresentTime 0, the same signature - over that same unwritten
        // surface, and showing one put black on screen and in a screenshot
        // until the desktop changed (after every reopen: a lock screen, an HDR
        // switch). The session stays "first" until it has a picture.
        if (fi.AccumulatedFrames == 0 && fi.LastPresentTime.QuadPart == 0)
        {
            if (!g_dda_empty_said)
                Log("[cap] the duplication session's first frame is empty - "
                    "consumed, not shown");
            g_dda_empty_said = true;
            if (pending) { WaitDdaCopy(pending); g_dda_dup->ReleaseFrame(); }
            return false;
        }
        g_dda_first_frame = false;
        Log("[cap] the duplication session's first frame carries the "
            "desktop - shown, not consumed");
    }
    const bool swizzled = SwizzleCaptureIntoColor(v);
    if (pending)
    {
        // The swizzle's own wait covered the copy whenever it was submitted;
        // a swizzle that failed before submitting is waited for here.
        if (!WaitDdaCopy(pending)) Log("[cap] signal fence timeout");
        g_dda_dup->ReleaseFrame();
    }
    return swizzled;
}

// ---------------------------------------------------------------------------
// Windows Graphics Capture of ONE window (WGCW). The frames arrive as the
// same ID3D11Texture2D duplication produces, so only the source differs.
// ---------------------------------------------------------------------------
namespace ns_wgc = winrt::Windows::Graphics::Capture;
namespace ns_wgdx = winrt::Windows::Graphics::DirectX;

// The surface -> ID3D11Texture2D bridge has no C++/WinRT projection; this
// hand-rolled declaration is the documented way to reach it.
struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
INsDxgiInterfaceAccess : ::IUnknown
{
    virtual HRESULT __stdcall GetInterface(GUID const &id, void **object) = 0;
};

// The WinRT objects live on the heap and are freed by CloseWgc. As globals
// with destructors they would be torn down during DLL unload, after WinRT
// itself is gone.
struct WgcSession
{
    ns_wgc::GraphicsCaptureItem item{nullptr};
    ns_wgc::Direct3D11CaptureFramePool pool{nullptr};
    ns_wgc::GraphicsCaptureSession session{nullptr};
    ns_wgdx::Direct3D11::IDirect3DDevice device{nullptr};
    bool hdr = false;
    UINT pool_w = 0, pool_h = 0;
    UINT pending_w = 0, pending_h = 0;
    ULONGLONG pending_since = 0;
    winrt::event_token arrived{};
};

static WgcSession *g_wgc = nullptr;   // g_wgc_active / g_wgc_hwnd live up with the present window
// Set by the pool's FrameArrived. WgcGrab waits on it when the pool is empty,
// the way DDA waits inside AcquireNextFrame: TryGetNextFrame returns at once,
// and without a wait a window that is not redrawing spun the whole loop -
// capture, NR, FG - on the same picture every few milliseconds (#132).
// Created once and never closed, so a handler still in flight while a session
// closes cannot signal a recycled handle.
static HANDLE g_wgc_arrived = nullptr;
static constexpr DWORD kWgcIdleWaitMs = 100;

static void CloseWgc()
{
    g_wgc_active = false;
    g_present_follow = RECT{};
    // Back to the desktop as the input: hide again or the pipeline would
    // capture its own output.
    ApplyPresentAffinity();
    if (!g_present_shown && g_present_hwnd != nullptr && g_present_revealed
        && !g_present_mismatch)
    {
        // It was hidden because the target was minimised; the next mode must
        // not inherit an invisible overlay. Only after the first Present:
        // before that the window has no picture yet and must stay hidden
        // until RevealOnFirstPresent (user: blank flash on mode switches).
        // Below the panel, like the reveal: a plain show puts a topmost
        // window above every other topmost one, the panel included.
        if (!ShowPresentBelowPanel()) ShowWindow(g_present_hwnd, SW_SHOWNOACTIVATE);
        g_present_shown = true;
    }
    if (g_wgc != nullptr)
    {
        try
        {
            if (g_wgc->pool != nullptr && g_wgc->arrived) g_wgc->pool.FrameArrived(g_wgc->arrived);
            if (g_wgc->session != nullptr) g_wgc->session.Close();
            if (g_wgc->pool != nullptr) g_wgc->pool.Close();
        }
        catch (winrt::hresult_error const &) { /* going away anyway */ }
        delete g_wgc;
        g_wgc = nullptr;
        Log("[wgc] window capture closed");
    }
    CloseDda();          // the bridge and the D3D11 device are shared
}

static bool CapturedWindowMinimised()
{
    return g_wgc_active && g_wgc_hwnd != nullptr && IsIconic(g_wgc_hwnd);
}

// Any capture source at all - the pipe path is the alternative.
static bool CaptureActive()
{
    return g_dda_active || g_wgc_active || g_capture_lost;
}

static bool OpenWgc(HWND hwnd)
{
    CloseWgc();
    if (hwnd == nullptr) { Log("[wgc] window capture off"); return true; }
    if (!IsWindow(hwnd)) { Log("[wgc] %p is not a window", (void *)hwnd); return false; }
    // No WinRT API may run before this thread owns an apartment. IsSupported
    // used to be called first and outside a try block; on a process where no
    // dependency happened to initialise COM for us, C++/WinRT terminated the
    // worker with 0xC0000409 before WGC could even log a refusal.
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    catch (winrt::hresult_error const &) {}
    try
    {
        if (!ns_wgc::GraphicsCaptureSession::IsSupported())
        { Log("[wgc] Windows Graphics Capture is not supported here"); return false; }
    }
    catch (winrt::hresult_error const &e)
    {
        Log("[wgc] support query threw 0x%08X", (unsigned)e.code());
        return false;
    }
    if (!EnsureDdaSwizzle()) return false;
    if (!EnsureCaptureDevice()) return false;

    WgcSession *s = new WgcSession();
    try
    {
        IDXGIDevice *dxgi = nullptr;
        if (FAILED(g_dda_d11->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)))
        { Log("[wgc] no IDXGIDevice"); delete s; return false; }
        winrt::com_ptr<::IInspectable> insp;
        const HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi, insp.put());
        dxgi->Release();
        if (FAILED(hr))
        { Log("[wgc] device wrap failed 0x%08X", hr); delete s; return false; }
        s->device = insp.as<ns_wgdx::Direct3D11::IDirect3DDevice>();
        auto interop = winrt::get_activation_factory<ns_wgc::GraphicsCaptureItem>()
                           .as<::IGraphicsCaptureItemInterop>();
        const HRESULT ir = interop->CreateForWindow(
            hwnd, winrt::guid_of<ns_wgc::GraphicsCaptureItem>(),
            winrt::put_abi(s->item));
        if (FAILED(ir) || s->item == nullptr)
        { Log("[wgc] CreateForWindow failed 0x%08X", ir); delete s; return false; }
        const auto item_size = s->item.Size();
        if (item_size.Width <= 0 || item_size.Height <= 0)
        { Log("[wgc] the window has no size (minimised?)"); delete s; return false; }
        // Open at the size the frames will have, not the item's (#140).
        RECT frame_rect = {};
        // Not while minimised: a minimised window's frame is its title-bar
        // stub (about 160x28 on Windows 10), not what it will deliver.
        const bool frame_known = !IsIconic(hwnd) && SUCCEEDED(DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame_rect, sizeof(frame_rect)));
        const auto opened = ns_present_follow::InitialCaptureSize(
            item_size.Width, item_size.Height, frame_known,
            frame_rect.right - frame_rect.left, frame_rect.bottom - frame_rect.top);
        winrt::Windows::Graphics::SizeInt32 size = item_size;
        size.Width = static_cast<int32_t>(opened.w);
        size.Height = static_cast<int32_t>(opened.h);
        if (size.Width != item_size.Width || size.Height != item_size.Height)
            Log("[wgc] window rect %dx%d, visible frame %dx%d - capturing the frame",
                item_size.Width, item_size.Height, size.Width, size.Height);
        g_capture_monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        g_capture_display = CaptureDisplay(g_capture_monitor);
        s->hdr = HdrEnabled() && g_capture_display.enabled;
        s->pool = ns_wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            s->device, CaptureDeepFormat(s->hdr) ? ns_wgdx::DirectXPixelFormat::R16G16B16A16Float
                                    : ns_wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
        s->pool_w = (UINT)size.Width;
        s->pool_h = (UINT)size.Height;
        if (g_wgc_arrived == nullptr) g_wgc_arrived = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_wgc_arrived != nullptr)
            s->arrived = s->pool.FrameArrived([](auto const &, auto const &) { SetEvent(g_wgc_arrived); });
        s->session = s->pool.CreateCaptureSession(s->item);
        try { s->session.IsCursorCaptureEnabled(false); }
        catch (winrt::hresult_error const &) { Log("[wgc] cursor capture stays on"); }
        // The yellow "this window is being captured" outline. Measured: the
        // setter takes effect for an unpackaged process on Windows 11 26200
        // even though GraphicsCaptureAccess(Borderless) answers
        // UserPromptRequired. Where it does not, the overlay covers the
        // window anyway.
        try { s->session.IsBorderRequired(false); }
        catch (winrt::hresult_error const &) { Log("[wgc] capture border stays on"); }
        // Without a minimum update interval current Windows 11 delivers the
        // window at most ~60 times a second, whatever it draws: one-window
        // mode lost 40% against desktop capture of the same game (#155,
        // 49 -> 63 NR frames/s with 4 ms on the reporter's machine; measured
        // here 60.0 -> 120.0 for a window drawing 240 on 120 Hz). 0 ms
        // bought nothing more in the reporter's test. Windows without the
        // property keep the default.
        try { s->session.MinUpdateInterval(std::chrono::milliseconds(4)); }
        catch (winrt::hresult_error const &) { Log("[wgc] update interval stays at the default"); }
        s->session.StartCapture();
        g_wgc = s;
        g_wgc_hwnd = hwnd;
        g_wgc_active = true;
        g_capture_lost = false;
        // No self-capture loop in this mode, so stop hiding: this is what
        // makes the overlay visible to OBS and lets the NVIDIA App record.
        ApplyPresentAffinity();
        g_dda_w = (UINT)size.Width;
        g_dda_h = (UINT)size.Height;
        Log("[wgc] capturing window %p, %dx%d", (void *)hwnd, size.Width, size.Height);
        return true;
    }
    catch (winrt::hresult_error const &e)
    {
        Log("[wgc] open threw 0x%08X", (unsigned)e.code());
        delete s;
        return false;
    }
}

// The frame loop's half of MarkCaptureLost: reopen the lost source when its
// time has come, doubling the wait to 2 s while it keeps refusing.
static void RetryLostCapture()
{
    if (!g_capture_lost) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_capture_retry_at) return;
    // The first attempt speaks; the rest are quiet until one succeeds.
    g_log_quiet = g_capture_retry_ms > 250;
    const bool back = g_capture_lost_window
        ? (g_wgc_hwnd != nullptr && IsWindow(g_wgc_hwnd) && OpenWgc(g_wgc_hwnd) && g_wgc_active)
        : (g_dda_w != 0 && OpenDda(g_dda_w, g_dda_h) && g_dda_active);
    g_log_quiet = false;
    if (back)
    {
        Log("[cap] the %s is back", g_capture_lost_window ? "captured window" : "desktop");
        g_capture_lost = false;
        return;
    }
    // OpenDda/OpenWgc clear the flag on success only, so it is still set.
    g_capture_retry_ms = (std::min)(g_capture_retry_ms * 2, static_cast<DWORD>(2000));
    g_capture_retry_at = now + g_capture_retry_ms;
}

// While the source is lost nothing paces the frame loop: DdaGrab/WgcGrab
// return at once, where a live capture's acquire waits for the next picture,
// and the client answers every instant reply with the next frame - ~500 a
// second on one CPU core for as long as the desktop stayed away (#157, an RDP
// session). A lost capture waits up to a 30 fps frame, or until its retry.
static constexpr ULONGLONG kLostCaptureFrameMs = 33;

static void PaceLostCapture()
{
    if (!g_capture_lost) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG wait = g_capture_retry_at > now ? g_capture_retry_at - now : 0;
    if (wait > 0) Sleep(static_cast<DWORD>((std::min)(wait, kLostCaptureFrameMs)));
}

static void RecreateWgcPool(UINT width, UINT height)
{
    winrt::Windows::Graphics::SizeInt32 size = {};
    size.Width = static_cast<int32_t>(width);
    size.Height = static_cast<int32_t>(height);
    CloseFgResources();
    CloseCaptureBridge();
    g_wgc->pool.Recreate(
        g_wgc->device,
        CaptureDeepFormat(g_wgc->hdr) ? ns_wgdx::DirectXPixelFormat::R16G16B16A16Float
                   : ns_wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        2, size);
    g_wgc->pool_w = g_dda_w = width;
    g_wgc->pool_h = g_dda_h = height;
    g_wgc->pending_w = g_wgc->pending_h = 0;
    g_wgc->pending_since = 0;
    // Do not let the WANT_PIXELS dry-spell recovery replace the pool we just
    // recreated with a full CloseWgc/OpenWgc cycle. One successful frame
    // clears this flag again in SwizzleCaptureIntoColor.
    g_no_colour_retried = true;
    if (PhaseEnabled())
    { ++g_capture_generation; g_previous_source_qpc = 0; g_frame_stamp = {}; }
    Log("[wgc] frame pool recreated for ContentSize %ux%u", width, height);
}

// Grab the latest frame of the captured WINDOW into v.color.tex.
static bool WgcGrab(VideoState &v)
{
    if (!g_wgc_active || g_wgc == nullptr) return false;
    g_capture_visual_changed = false;
    RefreshCaptureDisplay(MonitorFromWindow(g_wgc_hwnd, MONITOR_DEFAULTTONEAREST));
    if (g_wgc->hdr != (HdrEnabled() && g_capture_display.enabled))
    {
        const HWND hwnd = g_wgc_hwnd;
        Log("[hdr] window display mode changed; recreating capture");
        if (!OpenWgc(hwnd) || !g_wgc_active) MarkCaptureLost(true);
        return false;
    }
    try
    {
        const double t_acq = PhaseNow();
        // Drain-to-latest: the frame pool queues every frame the window
        // produces. After a stall (a slow eval, a resize hold, a lagging
        // main loop) the queue holds stale frames; grabbing one frame per
        // loop would replay the backlog at one frame per tick. Walk to the
        // LAST available frame and keep only that - one pool slot at a
        // time, closing everything older.
        auto latest = [] {
            auto frame = g_wgc->pool.TryGetNextFrame();
            for (int drained = 0; drained < 8; ++drained)
            {
                auto next = g_wgc->pool.TryGetNextFrame();
                if (next == nullptr) break;
                if (frame != nullptr) frame.Close();
                frame = next;
            }
            return frame;
        };
        // Reset before looking: a frame that lands after the look sets the
        // event again, and one that landed before it is already in the pool.
        if (g_wgc_arrived != nullptr) ResetEvent(g_wgc_arrived);
        auto frame = latest();
        // Nothing new while there is a picture to keep: wait for the window's
        // next frame, bounded like the DDA acquire. Not before the first
        // frame - the no-colour recovery polls on its own schedule there.
        if (frame == nullptr && g_dda_ready && g_wgc_arrived != nullptr)
        {
            // In slices, and back early when the window moves or is
            // minimised: a window whose content does not redraw produces no
            // frame while it is dragged, and one 100 ms wait per pass made
            // the overlay follow it at 10 Hz - the picture trailing the
            // window it sits on (native audit).
            // A GPU recording takes a frame per slot: waiting 100 ms for a
            // window that does not redraw made a recording of a still
            // window ten frames a second (HDR10 recording test: 19 frames
            // in 2 s at 60). While one runs, the wait is one slot at most.
            const ULONGLONG wait_end = GetTickCount64() +
                (GpuRecActive() ? kCaptureWaitRecordingMs : kWgcIdleWaitMs);
            for (;;)
            {
                if (WaitForSingleObject(g_wgc_arrived, 8) == WAIT_OBJECT_0) break;
                if (GetTickCount64() >= wait_end || IsIconic(g_wgc_hwnd)) break;
                if (g_present_hwnd == nullptr) continue;   // nothing follows the window
                RECT fr = {};
                if (SUCCEEDED(DwmGetWindowAttribute(g_wgc_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                                    &fr, sizeof(fr)))
                    && (fr.left != g_present_follow.left || fr.top != g_present_follow.top ||
                        fr.right != g_present_follow.right || fr.bottom != g_present_follow.bottom))
                    break;
            }
            frame = latest();
        }
        PhaseAdd(PH_ACQ, t_acq);
        // Nothing new: the window has not redrawn. Same meaning as
        // DXGI_ERROR_WAIT_TIMEOUT on the duplication path - the caller keeps
        // the previous frame.
        if (frame == nullptr)
        {
            // A static window may emit only one final resize frame. Complete
            // the debounced recreation even if no second frame arrives.
            if (g_wgc->pending_since != 0 &&
                GetTickCount64() - g_wgc->pending_since >= 250)
                RecreateWgcPool(g_wgc->pending_w, g_wgc->pending_h);
            // A minimised, hidden or cloaked window produces no frames while
            // its content may still change; a visible one that is silent has
            // simply not redrawn.
            BOOL cloaked = FALSE;
            if (IsIconic(g_wgc_hwnd) || !IsWindowVisible(g_wgc_hwnd) ||
                (SUCCEEDED(DwmGetWindowAttribute(g_wgc_hwnd, DWMWA_CLOAKED,
                                                 &cloaked, sizeof(cloaked))) && cloaked))
                g_capture_interrupted = true;
            return false;
        }
        ProfileCapture(t_acq, 0, "wgc");
        g_capture_visual_changed = true;
        g_capture_source_seconds = frame.SystemRelativeTime().count() / 1e7;

        // A WGC surface keeps the dimensions used to create the frame pool.
        // After a window resize only ContentSize changes; looking at the
        // texture descriptor therefore leaves the old pool alive forever.
        // Wait for an animated resize to settle, then recreate only the pool
        // and its size-dependent bridge. The capture item/session stay live.
        const auto content = frame.ContentSize();
        if (content.Width <= 0 || content.Height <= 0)
        { frame.Close(); return false; }
        const UINT content_w = (UINT)content.Width;
        const UINT content_h = (UINT)content.Height;
        if (content_w != g_wgc->pool_w || content_h != g_wgc->pool_h)
        {
            const ULONGLONG now = GetTickCount64();
            if (content_w != g_wgc->pending_w || content_h != g_wgc->pending_h)
            {
                g_wgc->pending_w = content_w;
                g_wgc->pending_h = content_h;
                g_wgc->pending_since = now;
                frame.Close();
                return false;
            }
            if (now - g_wgc->pending_since < 250)
            { frame.Close(); return false; }

            frame.Close();
            RecreateWgcPool(content_w, content_h);
            return false;
        }
        g_wgc->pending_w = g_wgc->pending_h = 0;
        g_wgc->pending_since = 0;

        auto access = frame.Surface().as<INsDxgiInterfaceAccess>();
        ID3D11Texture2D *tex = nullptr;
        if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), (void **)&tex)) ||
            tex == nullptr)
        { frame.Close(); return false; }
        UINT new_w = 0, new_h = 0;
        DXGI_FORMAT new_format = DXGI_FORMAT_UNKNOWN;
        const StageResult st = StageCapturedFrame(tex, &new_w, &new_h, &new_format);
        tex->Release();
        frame.Close();
        if (st == StageResult::SizeChanged)
        {
            // Recreate() should make the surface and bridge agree. If a
            // driver still hands us a different surface, discard only the
            // bridge and rebuild it from the next real frame.
            Log("[wgc] frame surface changed to %ux%u, format %u - rebuilding bridge",
                new_w, new_h, (unsigned)new_format);
            CloseFgResources();
            CloseCaptureBridge();
            g_wgc->pool_w = g_dda_w = new_w;
            g_wgc->pool_h = g_dda_h = new_h;
            return false;
        }
        if (st != StageResult::Ok) return false;
        return SwizzleCaptureIntoColor(v);
    }
    catch (winrt::hresult_error const &e)
    {
        Log("[wgc] grab threw 0x%08X - capture closed", (unsigned)e.code());
        CloseWgc();
        MarkCaptureLost(true);
        return false;
    }
}

static bool UploadVideoFrame(VideoState &v, const BYTE *color, const BYTE *mv, bool motion_small)
{
    const UINT cw = v.upscale ? v.full_w : v.w;
    const UINT ch = v.upscale ? v.full_h : v.hgt;
    if (!FillUpload(v.color, color, cw * 4, ch)) return false;
    if (!motion_small && !FillUpload(v.mv, mv, v.w * 4, v.hgt)) return false;
    if (!BeginCommands()) return false;
    ProfileGpuBegin(PS_MOTION);
    // The colour always goes as a copy; in downscaled-field mode it is
    // ScaleMotionInto, not this code, that moves MV into COPY_DEST - it has
    // its own state chain there. The colour's state is color_in_srv, not
    // inputs_ready: a CAP1 or the WANT_PIXELS retry leaves the colour in
    // NON_PIXEL_SHADER_RESOURCE before any motion has been uploaded.
    if (v.color_in_srv)
    {
        D3D12_RESOURCE_BARRIER pre = Transition(v.color.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
        h.list->ResourceBarrier(1, &pre);
    }
    if (v.inputs_ready && !motion_small)
    {
        D3D12_RESOURCE_BARRIER pre = Transition(v.mv.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
        h.list->ResourceBarrier(1, &pre);
    }
    CopyUpload(h.list, v.color);
    if (motion_small)
    {
        if (!ScaleMotionInto(v, mv, v.inputs_ready)) return false;
        D3D12_RESOURCE_BARRIER post = Transition(v.color.tex, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        h.list->ResourceBarrier(1, &post);
    }
    else
    {
        CopyUpload(h.list, v.mv);
        D3D12_RESOURCE_BARRIER post[] = {
            Transition(v.color.tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            Transition(v.mv.tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        };
        h.list->ResourceBarrier(_countof(post), post);
    }
    v.color_in_srv = true;
    ProfileGpuEnd(PS_MOTION);
    const UINT64 fence = EndCommands();
    if (fence == 0) return false;
    v.inputs_ready = true;
    return ProfileWait(PS_MOTION, fence, 30000);
}

// DDA mode: the colour is already in v.color.tex (DdaGrab), we upload only motion.
static bool UploadMotionOnly(VideoState &v, const BYTE *mv, bool motion_small,
                             UINT64 *submitted = nullptr)
{
    if (submitted) *submitted = 0;
    if (!motion_small && !FillUpload(v.mv, mv, v.w * 4, v.hgt)) return false;
    if (!BeginCommands()) return false;
    ProfileGpuBegin(PS_MOTION);
    // Full-size motion is copied into v.mv below and therefore needs SRV ->
    // COPY_DEST. Downscaled motion is different: ScaleMotionInto writes v.mv
    // as a UAV and owns its SRV/COPY_DEST -> UAV transition. Moving it to
    // COPY_DEST here first made ScaleMotionInto declare the wrong StateBefore
    // on every DDA/WGC frame after the first.
    if (v.inputs_ready && !motion_small)
    {
        D3D12_RESOURCE_BARRIER pre = Transition(v.mv.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
        h.list->ResourceBarrier(1, &pre);
    }
    if (motion_small)
    {
        if (!ScaleMotionInto(v, mv, v.inputs_ready)) return false;
    }
    else
    {
        CopyUpload(h.list, v.mv);
        D3D12_RESOURCE_BARRIER post = Transition(v.mv.tex, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        h.list->ResourceBarrier(1, &post);
    }
    ProfileGpuEnd(PS_MOTION);
    const UINT64 fence = EndCommands();
    if (fence == 0) return false;
    v.inputs_ready = true;
    if (submitted) { *submitted = fence; return true; }
    return ProfileWait(PS_MOTION, fence, 30000);
}

// ---------------------------------------------------------------------------
// GPU time for each serial submission boundary, plus the network itself.
//
// PH_EVAL measures submit plus the CPU wait on the fence: it includes both
// queueing the work and waking the thread. Timestamps on the queue answer how
// much of that the GPU really computes.
//
// Measured (RTX 5070 Ti, 2560x1600 desktop): CPU 8.9 ms, GPU 8.0 ms - 0.9 ms
// of overhead, the rest is real work.
//
// The numbers above were taken in the legacy upscale mode (nr_small off), and
// in THAT mode the GPU time does not depend on the input resolution: 7.9-8.6 ms
// over 0.37-3.32 MPix, nine times the pixels for the same time. The network is
// handed the whole frame there and downsamples to the work size internally, so
// the slider is a quality control, not a speed control - which is why it read
// as "work_scale never cost anything".
//
// That reading stopped holding once Boost (nr_small) became the shipped
// default: with it on the network IS handed the work size, and the slider costs
// exactly what it says. Measured as a 2x2 on eval GPU, work_scale 0.6 against
// 0.3 at a 4K desktop:
//
//                   scale 0.6   scale 0.3
//     Boost on        6.15 ms     2.75 ms
//     Boost off      15.97 ms    15.90 ms
//
// So the scale moves nothing with Boost off and 3.4 ms with it on. TECHNICAL.md
// carries the same correction under "work_scale costs nothing (in upscale mode)"
// - the mode matters, and this comment used to leave it out.
// ---------------------------------------------------------------------------
static ID3D12QueryHeap *g_ts_heap;
static ID3D12Resource  *g_ts_readback;
static UINT64           g_ts_freq;
static int              g_ts_state;   // 0 - not tried, 1 - ready, -1 - failed
static double           g_ts_sum;
static double           g_ts_max;
static unsigned         g_ts_n;

static bool EnsureTimestamps()
{
    if (g_ts_state != 0) return g_ts_state == 1;
    g_ts_state = -1;
    if (h.dev == nullptr || h.queue == nullptr) return false;
    D3D12_QUERY_HEAP_DESC qd = {};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 4 * Host::kFrames;
    if (FAILED(h.dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap),
                                      reinterpret_cast<void **>(&g_ts_heap))))
    { Log("[phase] CreateQueryHeap failed - no GPU stage timings"); return false; }
    D3D12_HEAP_PROPERTIES rb = {};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = sizeof(UINT64) * 4 * Host::kFrames; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(h.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
        reinterpret_cast<void **>(&g_ts_readback)))) return false;
    if (FAILED(h.queue->GetTimestampFrequency(&g_ts_freq)) || g_ts_freq == 0) return false;
    g_ts_state = 1;
    Log("[phase] GPU stage timestamps are on (frequency %llu Hz)", g_ts_freq);
    return true;
}

static UINT64 g_ps_previous_gpu_end;

static bool ProfileGpuBegin(ProfileStage stage)
{
    if (!PhaseEnabled()) return false;
    g_ps_active = stage;
    if (!EnsureTimestamps()) return false;
    g_ps_slot_stage[h.frame_slot] = stage;
    h.list->EndQuery(g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, h.frame_slot * 4);
    return true;
}

static void ProfileGpuEnd(ProfileStage, unsigned query_count)
{
    if (g_ts_state != 1) return;
    const UINT base = h.frame_slot * 4;
    h.list->EndQuery(g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, base + 1);
    h.list->ResolveQueryData(g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, base, query_count,
                             g_ts_readback, sizeof(UINT64) * base);
}

#include "nvofa.inl"
#include "stabilizer.inl"
#include "cursor.inl"

static void ReadProfileGpuTime(int slot)
{
    if (g_ts_state != 1) return;
    const int stage = g_ps_slot_stage[slot];
    D3D12_RANGE r = { sizeof(UINT64) * slot * 4, sizeof(UINT64) * (slot + 1) * 4 };
    void *mapped = nullptr;
    if (FAILED(g_ts_readback->Map(0, &r, &mapped)) || mapped == nullptr) return;
    const UINT64 *ts = static_cast<const UINT64 *>(mapped) + slot * 4;
    if (ts[1] > ts[0])
    {
        const double ms = static_cast<double>(ts[1] - ts[0]) * 1000.0
                          / static_cast<double>(g_ts_freq);
        g_ps_gpu_sum[stage] += ms;
        if (ms > g_ps_gpu_max[stage]) g_ps_gpu_max[stage] = ms;
        ++g_ps_gpu_n[stage];
        if (g_ps_previous_gpu_end != 0 && ts[0] >= g_ps_previous_gpu_end)
        {
            const double gap = static_cast<double>(ts[0] - g_ps_previous_gpu_end) * 1000.0
                               / static_cast<double>(g_ts_freq);
            g_ps_gap_sum[stage] += gap;
            if (gap > g_ps_gap_max[stage]) g_ps_gap_max[stage] = gap;
            ++g_ps_gap_n[stage];
        }
        g_ps_previous_gpu_end = ts[1];
    }
    if (stage == PS_EVAL && ts[3] > ts[2])
    {
        const double ms = static_cast<double>(ts[3] - ts[2]) * 1000.0
                          / static_cast<double>(g_ts_freq);
        g_ts_sum += ms;
        if (ms > g_ts_max) g_ts_max = ms;
        ++g_ts_n;
    }
    D3D12_RANGE none = { 0, 0 };
    g_ts_readback->Unmap(0, &none);
}

static void CollectProfileGpuTimes()
{
    if (g_ts_state != 1) return;
    const UINT64 completed = h.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    // Three slots, consumed in submission order before any region is reused.
    for (int n = 0; n < Host::kFrames; ++n)
    {
        int first = -1;
        for (int i = 0; i < Host::kFrames; ++i)
            if (g_ps_slot_fence[i] && g_ps_slot_fence[i] <= completed &&
                (first < 0 || g_ps_slot_fence[i] < g_ps_slot_fence[first])) first = i;
        if (first < 0) break;
        ReadProfileGpuTime(first);
        g_ps_slot_fence[first] = 0;
        g_ps_slot_stage[first] = PS_NONE;
    }
}

static bool ProfileWait(ProfileStage stage, UINT64 fence, DWORD ms,
                        const char *where)
{
    const double t_wait = PhaseEnabled() ? PhaseNow() : 0.0;
    const bool ok = WaitFenceValue(h.fence, fence, ms,
                                   where != nullptr ? where : kProfileStageNames[stage]);
    if (!PhaseEnabled()) return ok;
    const double elapsed = PhaseNow() - t_wait;
    g_ps_wait_sum[stage] += elapsed;
    if (elapsed > g_ps_wait_max[stage]) g_ps_wait_max[stage] = elapsed;
    ++g_ps_wait_n[stage];
    if (ok) CollectProfileGpuTimes();
    return ok;
}

// R5: every scalar parameter is read back after Set. A silent param drop
// (the runtime rejecting a key without failing the call) would otherwise
// ship a feature that runs on defaults while our UI reports the user's
// numbers - the read-back names the key and both values the moment it
// happens. Cost: ~40 Get calls per eval, nanoseconds next to the 20+ ms
// GPU pass.
static bool SetVerifiedF(NVSDK_NGX_Parameter *p, const char *name, float value)
{
    p->Set(name, value);
    float got = -1.0f;
    return !NVSDK_NGX_FAILED(static_cast<NVSDK_NGX_Result>(p->Get(name, &got))) && got == value;
}

static bool SetVerifiedU(NVSDK_NGX_Parameter *p, const char *name, unsigned int value)
{
    p->Set(name, value);
    unsigned int got = 0xFFFFFFFFu;
    return !NVSDK_NGX_FAILED(static_cast<NVSDK_NGX_Result>(p->Get(name, &got))) && got == value;
}

// The shipped Natural profile: what a live session sends when the user has not
// chosen anything else. `--test` and the Serve path (a 32-bit game on the feed
// pipe) never receive a stream header, so these are the values the NR
// parameters must be built from there - a zeroed profile would tell the runtime
// to do nothing (intensity 0, style 0) and would look like a broken build.
static VideoHeader ShippedVideoDefaults()
{
    VideoHeader vh = {};
    vh.warmup = 8;
    vh.intensity = 1.00f;
    vh.local_tone = 0.50f;
    vh.local_structure = 1.00f;
    vh.skin_structure = -1.0f;
    vh.style = 1;
    vh.auto_mask = 1;
    vh.ui_correction = 0;
    return vh;
}

// The NR parameter block, shared by the live evaluate, the self-test and the
// Serve path. All must set the same names with the same verification, or one of
// them exercises a different contract than the program runs.
static void ApplyNrEvalParams(NVSDK_NGX_Parameter *p, ID3D12Resource *color,
                              ID3D12Resource *output, ID3D12Resource *mv,
                              UINT w, UINT hgt, int reset, float mvsx, float mvsy)
{
    const VideoHeader opts = g_video_profile_set ? g_video_options : ShippedVideoDefaults();
    p->Reset();
    p->Set("DLSSNR.Color", color);
    p->Set("DLSSNR.Output", output);
    p->Set("DLSSNR.MVec", mv);
    p->Set("DLSSNR.ColorSubrectBaseX", 0u); p->Set("DLSSNR.ColorSubrectBaseY", 0u);
    p->Set("DLSSNR.ColorSubrectWidth", w); p->Set("DLSSNR.ColorSubrectHeight", hgt);
    p->Set("DLSSNR.MVecSubrectBaseX", 0u); p->Set("DLSSNR.MVecSubrectBaseY", 0u);
    p->Set("DLSSNR.MVecSubrectWidth", w); p->Set("DLSSNR.MVecSubrectHeight", hgt);
    p->Set("DLSSNR.OutputSubrectBaseX", 0u); p->Set("DLSSNR.OutputSubrectBaseY", 0u);
    p->Set("DLSSNR.OutputSubrectWidth", w); p->Set("DLSSNR.OutputSubrectHeight", hgt);
    p->Set("DLSSNR.MVecScaleX", mvsx); p->Set("DLSSNR.MVecScaleY", mvsy);
    bool verified = true;
    verified &= SetVerifiedU(p, "DLSSNR.Enabled", 1u);
    verified &= SetVerifiedU(p, "DLSSNR.Reset", (unsigned int)reset);
    verified &= SetVerifiedF(p, "DLSSNR.Intensity", opts.intensity);
    verified &= SetVerifiedF(p, "DLSSNR.LocalToneStrength", opts.local_tone);
    verified &= SetVerifiedF(p, "DLSSNR.LocalStructureStrength", opts.local_structure);
    verified &= SetVerifiedF(p, "DLSSNR.SkinStructureStrength", opts.skin_structure);
    verified &= SetVerifiedU(p, "DLSSNR.UseAutoMask", opts.auto_mask);
    verified &= SetVerifiedU(p, "DLSSNR.Style", opts.style);
    verified &= SetVerifiedU(p, "DLSSNR.UICorrection", opts.ui_correction);
    if (!verified)
        Log("[host] NGX parameter read-back mismatch - a value did not stick");
}

// One pass of the network, on the command list the caller has already opened.
//
// Lifted out of EvaluateVideo so the cascade can call it in a loop. A `for`
// wrapped around the old body would have enclosed the scale-down, the
// timestamps and the composite as well, none of which repeat per pass - and
// that shape reads correct right up until the first mistake, which here means
// a removed device rather than a failing test.
//
// `seh` receives the exception code if the runtime faults; the caller decides
// what to do about it, because only the caller knows whether the command list
// can still be abandoned cleanly.
static NVSDK_NGX_Result EvalNrPass(VideoState &v, NVSDK_NGX_Handle *feature,
                                   ID3D12Resource *nr_color,
                                   ID3D12Resource *nr_result,
                                   UINT nw, UINT nh, int reset, DWORD *seh,
                                   unsigned pass = 0)
{
    *seh = 0;
    // Which parameter set this pass runs with. Pass 1 (index 0) always takes
    // the user's profile; passes 2+ take the PPRM set when the client has
    // given one, and fall back to the profile otherwise. Reading the numbers
    // here rather than at create time is what makes this a parameter change:
    // CreateFeature only receives sizes and the preset hint, so no feature is
    // recreated when the set changes.
    const bool own = (pass > 0) && g_per_pass_set;
    const float p_intensity = own ? g_per_pass.intensity : g_video_options.intensity;
    // Without a set of their own, passes 2+ repeat the profile but NOT its
    // local tone: Natural's tone darkens a little on every pass, and the
    // cascade stacked it - the frame's mean luminance against the input went
    // 0.988 -> 0.978 -> 0.970 for 1, 2, 3 passes, while tone 0 on passes 2+
    // keeps 0.988 at any count and still lets them work on detail
    // (measured 2026-10-08, Natural, 832x468 work).
    const float p_tone = own ? g_per_pass.local_tone
                             : (pass > 0 ? 0.0f : g_video_options.local_tone);
    const float p_structure = own ? g_per_pass.local_structure : g_video_options.local_structure;
    const float p_skin = own ? g_per_pass.skin_structure : g_video_options.skin_structure;
    const unsigned p_auto_mask = own ? g_per_pass.auto_mask : g_video_options.auto_mask;
    const unsigned p_style = own ? g_per_pass.style : g_video_options.style;
    h.params->Reset();
    h.params->Set("DLSSNR.Color", nr_color); h.params->Set("DLSSNR.Output", nr_result);
    h.params->Set("DLSSNR.MVec", v.mv.tex);
    h.params->Set("DLSSNR.ColorSubrectBaseX", 0u); h.params->Set("DLSSNR.ColorSubrectBaseY", 0u);
    h.params->Set("DLSSNR.ColorSubrectWidth", nw); h.params->Set("DLSSNR.ColorSubrectHeight", nh);
    h.params->Set("DLSSNR.MVecSubrectBaseX", 0u); h.params->Set("DLSSNR.MVecSubrectBaseY", 0u);
    h.params->Set("DLSSNR.MVecSubrectWidth", v.w); h.params->Set("DLSSNR.MVecSubrectHeight", v.hgt);
    h.params->Set("DLSSNR.OutputSubrectBaseX", 0u); h.params->Set("DLSSNR.OutputSubrectBaseY", 0u);
    h.params->Set("DLSSNR.OutputSubrectWidth", nw); h.params->Set("DLSSNR.OutputSubrectHeight", nh);
    h.params->Set("DLSSNR.MVecScaleX", v.nr_small ? float(nw)/v.w : 1.0f);
    h.params->Set("DLSSNR.MVecScaleY", v.nr_small ? float(nh)/v.hgt : 1.0f);
    bool verified = true;
    verified &= SetVerifiedU(h.params, "DLSSNR.Enabled", 1u);
    verified &= SetVerifiedU(h.params, "DLSSNR.Reset", (unsigned int)reset);
    verified &= SetVerifiedF(h.params, "DLSSNR.Intensity", p_intensity);
    verified &= SetVerifiedF(h.params, "DLSSNR.LocalToneStrength", p_tone);
    verified &= SetVerifiedF(h.params, "DLSSNR.LocalStructureStrength", p_structure);
    verified &= SetVerifiedF(h.params, "DLSSNR.SkinStructureStrength", p_skin);
    verified &= SetVerifiedU(h.params, "DLSSNR.UseAutoMask", p_auto_mask);
    verified &= SetVerifiedU(h.params, "DLSSNR.Style", p_style);
    verified &= SetVerifiedU(h.params, "DLSSNR.UICorrection", g_video_options.ui_correction);
    if (!verified)
        Log("[host] NGX parameter read-back mismatch - a value did not stick");
    DWORD code = 0;
    NVSDK_NGX_Result result = static_cast<NVSDK_NGX_Result>(0x7FFFFFFF);
    __try { result = g_nr_evaluate(h.list, feature, h.params, nullptr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { code = GetExceptionCode(); }
    *seh = code;
    return result;
}

static bool EvaluateVideo(VideoState &v, int reset, UINT64 *submitted = nullptr)
{
    if (submitted) *submitted = 0;
    const char *failure_stage = g_feature_eval_attempts++ == 0
        ? "first-evaluate" : "steady-evaluate";
    if (TestFailureOnce(failure_stage))
    {
        const auto injected = NVSDK_NGX_Result_FAIL_PlatformError;
        g_last_eval_result = static_cast<uint32_t>(injected);
        ReportFailure(failure_stage, "ngx-result", static_cast<HRESULT>(injected));
        Log("[pure] direct evaluate failed 0x%08X (%s)", injected,
            NgxResultName(injected));
        return false;
    }
    if (!BeginCommands()) return false;
    const bool ts = ProfileGpuBegin(PS_EVAL);
    const UINT cw = v.upscale ? v.full_w : v.w;
    const UINT ch = v.upscale ? v.full_h : v.hgt;
    // What the network is actually handed. In nr_small mode that is the work
    // resolution, and colour has to be scaled down into nr_in first.
    const UINT nw = v.nr_small ? v.nr_w : cw;
    const UINT nh = v.nr_small ? v.nr_h : ch;
    if (v.nr_small)
    {
        D3D12_RESOURCE_BARRIER to_uav = Transition(
            v.nr_in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.list->ResourceBarrier(1, &to_uav);
        ScaleColorInto(v.color.tex, cw, ch, v.nr_in, nw, nh, 0);
        D3D12_RESOURCE_BARRIER to_srv = Transition(
            v.nr_in, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        h.list->ResourceBarrier(1, &to_srv);
    }
    // The timestamps go around the network alone: the scaling passes are our
    // own cost, and folding them into "eval on GPU" would make the number
    // incomparable with every measurement taken so far.
    if (ts) h.list->EndQuery(g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, h.frame_slot * 4 + 2);
    // The cascade. Outside nr_small the network writes the full-res output
    // directly, and a second pass there would need a full-res scratch - a
    // different trade and a different measurement - so it stays at one.
    //
    // The timestamps around this loop now measure ALL the passes together.
    // That is deliberate: "eval on GPU" should mean what the network cost
    // this frame, and with a cascade that is the whole cascade.
    unsigned passes = (v.nr_small && v.nr_alt != nullptr) ? v.passes_live : 1u;
    if (passes < 1u) passes = 1u;
    // NS_NR_INTERVAL: between the network's frames the edit is carried (see
    // NrInterval). Only with a history to carry and nothing asking for a reset.
    static unsigned interval_phase = 0;
    const unsigned interval = NrInterval();
    // A carry needs a history the stabilizer will really carry: at strength 0
    // it only copies the edit through (STAB_FLAG_PASS), which on a carry
    // frame would be the previous network frame's stale output.
    const bool carry = interval > 1 && v.nr_small && v.residual && StabRequested() &&
                       StabStrength() > 0.0f && g_stab.valid && reset == 0 &&
                       interval_phase != 0;
    interval_phase = (reset != 0 || interval < 2) ? 1u % (std::max)(interval, 1u)
                                                  : (interval_phase + 1u) % interval;
    if (passes > NR_MAX_PASSES) passes = NR_MAX_PASSES;
    // The count is settled BEFORE the first pass writes anything, because the
    // parity below depends on it: a cascade that ends early mid-loop would
    // leave the result in the buffer nothing downstream reads. Pass 0 is
    // h.feature, which the caller has already checked - a null one takes the
    // bypass path and never reaches here.
    {
        unsigned have = 1u;
        while (have < passes && g_nr_pass[have] != nullptr) ++have;
        // Said once per change, not once per frame: this sits on the frame
        // path, and a line that repeats sixty times a second buries the log
        // it is meant to explain.
        static unsigned reported_asked = 0u, reported_have = 0u;
        if (have != passes && (passes != reported_asked || have != reported_have))
        {
            reported_asked = passes; reported_have = have;
            Log("[video] NR cascade short: %u pass(es) asked for, %u built",
                passes, have);
        }
        passes = have;
    }
    ID3D12Resource *src = v.nr_small ? v.nr_in : v.color.tex;
    // Where pass 0 writes. The LAST pass has to land in v.nr_out: that is the
    // name the residual composite, the scale-up and the present all use. So
    // the ping-pong starts on whichever of the two scratch buffers makes the
    // parity come out right, and v.nr_in - the composite's anchor - is never
    // a destination.
    //
    // The other way to arrive there is to let the last pass land wherever it
    // lands and swap the two pointers afterwards. It costs the same nothing
    // per frame, and it is wrong: it changes WHICH resource v.nr_out is from
    // one frame to the next, and both composites cache their descriptors on
    // exactly that pointer (BindResidualDescriptors, BindScale4Descriptors).
    // An even pass count would then rewrite a shader-visible descriptor heap
    // on every single frame while up to two earlier frames are still reading
    // it - the same hazard the two scale slots exist to avoid, and the one
    // that showed up as a blank frame the last time it was hit. Parity is
    // free and leaves every pointer where it was.
    ID3D12Resource *dst = v.nr_small
        ? (((passes & 1u) != 0u) ? v.nr_out : v.nr_alt)
        : v.output;
    DWORD code = 0;
    NVSDK_NGX_Result result = carry ? NVSDK_NGX_Result_Success
                                    : static_cast<NVSDK_NGX_Result>(0x7FFFFFFF);
    for (unsigned pass = 0; !carry && pass < passes; ++pass)
    {
        NVSDK_NGX_Handle *feature = (pass == 0) ? h.feature : g_nr_pass[pass];
        if (pass > 0)
        {
            // The previous pass's output is this pass's input: NGX reads the
            // colour as a shader resource. It goes back to UAV immediately
            // after, so both scratch buffers keep ONE resting state between
            // frames and the next frame's barriers are always right.
            D3D12_RESOURCE_BARRIER to_srv = Transition(
                src, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            h.list->ResourceBarrier(1, &to_srv);
        }
        result = EvalNrPass(v, feature, src, dst, nw, nh, reset, &code, pass);
        g_last_eval_result = static_cast<uint32_t>(result);
        if (pass > 0)
        {
            D3D12_RESOURCE_BARRIER back = Transition(
                src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            h.list->ResourceBarrier(1, &back);
        }
        if (code != 0)
        {
            AbortCommands();
            StabFailed();
            ReportFailure(failure_stage, "seh", static_cast<HRESULT>(code));
            Log("[pure] direct evaluate exception 0x%08X (pass %u of %u)",
                code, pass + 1u, passes);
            return false;
        }
        if (NVSDK_NGX_FAILED(result)) break;   // reported below, as before
        if (pass + 1u < passes)
        {
            ID3D12Resource *next_src = dst;
            dst = (dst == v.nr_out) ? v.nr_alt : v.nr_out;
            src = next_src;
        }
    }
    if (ts) h.list->EndQuery(g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, h.frame_slot * 4 + 3);
    if (v.nr_small)
    {
        // The result is work-sized; stretch it into the full-res output the
        // rest of the pipeline expects. In residual mode the work-res nr_out
        // and nr_in are sampled at full-res UVs inside ResidualCompose and
        // the pristine native colour stays the anchor - the network does the
        // relighting, the native frame keeps the sharpness. output stays
        // UNORDERED_ACCESS, which is exactly what the compute pass writes to.
        D3D12_RESOURCE_BARRIER to_srv = Transition(
            v.nr_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        h.list->ResourceBarrier(1, &to_srv);
        // NS_STAB: the edit is steadied over time first (stabilizer.inl) and
        // the composite reads the steadied result instead of nr_out.
        ID3D12Resource *edit = v.nr_out;
        if (StabRequested() && StabilizeEdit(v, nw, nh, reset != 0, carry))
            edit = g_stab.out;
        // No network ran and nothing carried its edit (the stabilizer could
        // not run this frame): the plain picture, never the stale nr_out.
        else if (carry)
            edit = v.nr_in;
        if (v.residual)
            ResidualCompose(v.color.tex, v.nr_in, edit, cw, ch, v.output,
                            v.residual_strength);
        else
            ScaleColorInto(edit, nw, nh, v.output, cw, ch, 1);
        if (edit == g_stab.out) StabAfterCompose();
        D3D12_RESOURCE_BARRIER back = Transition(
            v.nr_out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.list->ResourceBarrier(1, &back);
    }
    if (ts) ProfileGpuEnd(PS_EVAL, 4);
    const UINT64 fence = EndCommands();
    if (submitted) *submitted = fence;
    if (fence == 0) { StabFailed(); return false; }
    if (NVSDK_NGX_FAILED(result))
    {
        ReportFailure(failure_stage, "ngx-result", static_cast<HRESULT>(result));
        Log("[pure] direct evaluate failed 0x%08X (%s)", result, NgxResultName(result));
        return false;
    }
    if (submitted) return true;
    if (!ProfileWait(PS_EVAL, fence, 60000, failure_stage)) return false;
    ++g_eval_count;
    return true;
}

// The wipe divider: a narrow strip over the output texture.
//
// Drawn through ClearUnorderedAccessViewFloat with a rectangle - a solid strip
// needs no shader, and v.output already sits in UNORDERED_ACCESS, so we get by
// without barriers. It needs two descriptors for the same UAV: one visible to
// shaders and an ordinary CPU one, hence the two tiny heaps.
static ID3D12DescriptorHeap *g_split_heap_gpu;
static ID3D12DescriptorHeap *g_split_heap_cpu;
static ID3D12Resource       *g_split_uav_for;   // which resource the UAV was made for

static bool EnsureSplitUav(ID3D12Resource *res)
{
    if (res == nullptr) return false;
    if (g_split_uav_for == res && g_split_heap_gpu != nullptr) return true;
    if (g_split_heap_gpu != nullptr) { g_split_heap_gpu->Release(); g_split_heap_gpu = nullptr; }
    if (g_split_heap_cpu != nullptr) { g_split_heap_cpu->Release(); g_split_heap_cpu = nullptr; }
    g_split_uav_for = nullptr;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(h.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void **>(&g_split_heap_gpu)))) return false;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(h.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void **>(&g_split_heap_cpu)))) return false;

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    h.dev->CreateUnorderedAccessView(res, nullptr, &ud,
        g_split_heap_gpu->GetCPUDescriptorHandleForHeapStart());
    h.dev->CreateUnorderedAccessView(res, nullptr, &ud,
        g_split_heap_cpu->GetCPUDescriptorHandleForHeapStart());
    g_split_uav_for = res;
    return true;
}

// The before/after wipe: the left part of the frame is replaced by the raw capture.
//
// Both textures are full size and of the same format (NGX shrinks its input
// internally), so this is a single region copy, entirely on the GPU. It runs
// BEFORE the present and before the pixels are handed over, so the wipe ends
// up in the recording and the screenshot by itself.
static bool SplitCompose(VideoState &v, UINT split_x)
{
    const UINT cw = v.upscale ? v.full_w : v.w;
    const UINT ch = v.upscale ? v.full_h : v.hgt;
    if (split_x == 0 || cw == 0 || ch == 0) return true;
    if (split_x > cw) split_x = cw;
    if (!BeginCommands()) return false;
    D3D12_RESOURCE_BARRIER pre[] = {
        Transition(v.color.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(v.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_DEST),
    };
    h.list->ResourceBarrier(_countof(pre), pre);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = v.color.tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = v.output;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    D3D12_BOX box = { 0, 0, 0, split_x, ch, 1 };
    h.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    D3D12_RESOURCE_BARRIER post[] = {
        Transition(v.color.tex, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Transition(v.output, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    h.list->ResourceBarrier(_countof(post), post);

    // The divider only when the wipe really splits the frame: at the edges the
    // strip would hug the border for no reason at all.
    if (split_x < cw && EnsureSplitUav(v.output))
    {
        const UINT lw = (ch >= 1400u) ? 3u : 2u;
        LONG left = static_cast<LONG>(split_x) - static_cast<LONG>(lw / 2);
        if (left < 0) left = 0;
        LONG right = left + static_cast<LONG>(lw);
        if (right > static_cast<LONG>(cw)) { right = static_cast<LONG>(cw); left = right - static_cast<LONG>(lw); }
        // #D97757 - the same clay accent as in the menu. The texture is plain
        // UNORM (not _SRGB), so the bytes go in as they are, without a gamma
        // conversion.
        const FLOAT accent[4] = { 217.0f / 255.0f, 119.0f / 255.0f, 87.0f / 255.0f, 1.0f };
        const D3D12_RECT rect = { left, 0, right, static_cast<LONG>(ch) };
        ID3D12DescriptorHeap *heaps[] = { g_split_heap_gpu };
        h.list->SetDescriptorHeaps(1, heaps);
        h.list->ClearUnorderedAccessViewFloat(
            g_split_heap_gpu->GetGPUDescriptorHandleForHeapStart(),
            g_split_heap_cpu->GetCPUDescriptorHandleForHeapStart(),
            v.output, accent, 1, &rect);
    }
    const UINT64 fence = EndCommands();
    return WaitFenceValue(h.fence, fence, 30000);
}

static bool DownloadVideoFrame(VideoState &v, std::vector<BYTE> &packed,
                               ID3D12Resource *src = nullptr,
                               D3D12_RESOURCE_STATES src_before = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATES src_after = D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
{
    if (src == nullptr) src = v.output;
    if (!BeginCommands()) return false;
    // The pixels the viewer sees: the lens too, when it is on (every caller
    // passes the same state before and after).
    src = LensApply(h.list, src, src_before, LENS_PIXELS);
    D3D12_RESOURCE_BARRIER a = Transition(src, src_before,
                                           D3D12_RESOURCE_STATE_COPY_SOURCE);
    h.list->ResourceBarrier(1, &a);
    D3D12_TEXTURE_COPY_LOCATION s = {}, d = {};
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.pResource = v.readback; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint = v.out_fp;
    h.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    // Without a present window this is the only copy of the frame the viewer
    // sees; with one, the present already took this slot and it is a no-op.
    RecordCopy(h.list, src);
    D3D12_RESOURCE_BARRIER b = Transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                           src_after);
    h.list->ResourceBarrier(1, &b);
    const UINT64 fence = EndCommands();
    if (!WaitFenceValue(h.fence, fence, 60000)) return false;

    BYTE *mapped = nullptr;
    // The readback buffer is RowPitch*(rows-1) + row_size bytes: D3D12 pads
    // every row of a copyable footprint to 256 bytes EXCEPT the last one.
    // Asking Map for RowPitch*rows reaches past the end of the resource and
    // Map simply fails - which killed the worker (exit 9, nothing logged) for
    // every frame width that is not a multiple of 64, those being the only
    // ones whose pitch needs no padding. Screen resolutions all are, so this
    // only surfaced when one-window mode made arbitrary widths normal.
    const UINT rb_rows = v.out_rows != 0 ? v.out_rows : v.hgt;
    const SIZE_T rb_bytes =
        static_cast<SIZE_T>(v.out_fp.Footprint.RowPitch) * (rb_rows - 1) +
        static_cast<SIZE_T>(v.out_row_size);
    D3D12_RANGE read_range = { 0, rb_bytes };
    if (FAILED(v.readback->Map(0, &read_range, reinterpret_cast<void **>(&mapped)))) return false;
    const UINT ow = v.upscale ? v.full_w : v.w;
    const UINT oh = v.upscale ? v.full_h : v.hgt;
    const size_t bytes = static_cast<size_t>(ow) * oh * 4;
    // The rows go straight into the client's result section when it has one
    // of exactly this size: one full-frame memcpy (33 MB at 4K) less for every
    // screenshot, CPU-recorded or converted frame. The sequence word brackets
    // the write as DeliverPixels does (odd while writing, even when done).
    g_pixels_in_out = false;
    BYTE *dst = nullptr;
    uint64_t seq = 0;
    if (g_out_map != nullptr && bytes + 8 == g_out_bytes)
    {
        seq = ++g_out_seq;
        if ((seq & 1) == 0) ++seq;
        memcpy(g_out_map, &seq, sizeof(seq));
        dst = g_out_map + 8;
        packed.clear();
    }
    else
    {
        packed.resize(bytes);
        dst = packed.data();
    }
    for (UINT y = 0; y < oh; ++y)
        memcpy(dst + static_cast<size_t>(y) * ow * 4,
               mapped + static_cast<size_t>(y) * v.out_fp.Footprint.RowPitch,
               static_cast<size_t>(ow) * 4);
    if (seq != 0)
    {
        ++seq;
        memcpy(g_out_map, &seq, sizeof(seq));
        g_out_seq = seq;
        g_pixels_in_out = true;
    }
    D3D12_RANGE written = { 0, 0 };
    v.readback->Unmap(0, &written);
    return true;
}

#include "frame_generation.inl"

// The frame on screen, recorded once more when the recording stops. A still
// screen sends no frames (skip-static), so without this the video track would
// end at the last change while the sound runs on to the stop - the file's
// last seconds would be sound over nothing in some players.
static void RecordClosingFrame(VideoState &v)
{
    if (!GpuRecActive() || g_rec_frames == 0 || g_submission_failed) return;
    ID3D12Resource *src = g_last_out_bypass ? v.color.tex : v.output;
    if (src == nullptr) return;
    const D3D12_RESOURCE_STATES rest = g_last_out_bypass
        ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!BeginCommands()) return;
    src = LensApply(h.list, src, rest, LENS_PIXELS);
    D3D12_RESOURCE_BARRIER pre = Transition(src, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    h.list->ResourceBarrier(1, &pre);
    ++g_frame_serial;          // the same picture, recorded again at the stop
    RecordCopy(h.list, src);   // nothing when the last frame is still current
    D3D12_RESOURCE_BARRIER post = Transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
    h.list->ResourceBarrier(1, &post);
    EndCommands();
}

// Stop and report. `pts` is the RECE's, or 0 when the worker stops by itself.
static bool FinishRecording(VideoState &v, int64_t pts, bool closing_frame)
{
    const bool was = GpuRecActive();
    if (was && closing_frame) RecordClosingFrame(v);
    const GpuRecStats st = GpuRecStop();
    g_rec_frames = 0;
    const bool ok = was && st.hr == S_OK && st.written > 0;
    const VideoRecDone done = {
        REC_DONE_MAGIC, ok ? 1u : 0u, st.written, st.dropped, pts,
        static_cast<uint32_t>(was ? st.hr : S_FALSE), st.duration_ms,
        st.audio_frames, st.codec | (g_rec_hdr ? GPUREC_CODEC_HDR10 : 0u)
    };
    g_rec_hdr = false;
    return WriteExact(g_wire, &done, sizeof(done));
}

// Reads the next 24-byte message header. Returns:
//   1 = frame ready (color_ptr/mv_ptr point at the pixels, either at the
//       std::vectors filled from the pipe or straight into the shared mapping),
//   2 = resize command read into rc,
//   3 = shared-memory handover read into sc,
//   4 = presentation-window command read into wc,
//   5 = motion-size command read into mc,
//   6 = desktop-capture command read into dc,
//   7 = gray-downsample command read into gc (88 bytes: 24 hdr + 64 name),
//  11 = recording start read into g_rec_cmd (1128 bytes),
//  12 = recording stop (24 bytes, all in fh),
//   0 = EOF/error.
static int ReadVideoMessage(VideoState &v, VideoFrameHeader &fh, std::vector<BYTE> &color,
                            std::vector<BYTE> &mv, VideoResizeCmd &rc, VideoShmCmd &sc,
                            VideoWindowCmd &wc, VideoMotionCmd &mc, VideoDdaCmd &dc,
                            VideoGrayCmd &gc, VideoOutCmd &oc,
                            const BYTE **color_ptr, const BYTE **mv_ptr)
{
    if (!ReadExact(stdin, &fh, sizeof(fh))) return 0;
    // SSC1 (0x31435353, SR input scale) removed with the SR feature - a
    // leftover reader here would fall through to full-frame handling.
    if (fh.magic == CAPTURE_MAGIC) return 10;
    if (fh.magic == FRAME_MAGIC)
    {
        bool no_color = (fh.reserved & FRAME_FLAG_NO_COLOR) != 0;
        if (no_color && !CaptureActive())
        {
            // The client thinks a capture is active but it died (recreate
            // failed). We try to reopen once; if that fails or there is
            // nothing to reopen (a protocol desync) we exit: the client will
            // restart the worker and set the capture up again. Otherwise we
            // would read colour from the pipe that is not there - a
            // "truncated frame".
            if (g_wgc_hwnd != nullptr)
            {
                if (!OpenWgc(g_wgc_hwnd) || !g_wgc_active) return 0;
            }
            else if (g_dda_w == 0 || g_dda_h == 0)
            { Log("[cap] NO_COLOR with no capture to reopen - protocol desync"); return 0; }
            else if (!OpenDda(g_dda_w, g_dda_h) || !g_dda_active) return 0;
        }
        const size_t cw = v.upscale ? v.full_w : v.w;
        const size_t ch = v.upscale ? v.full_h : v.hgt;
        const size_t color_bytes = cw * ch * 4;
        // The downscaled motion field (MOTS) takes as much as it takes, not
        // the work resolution - otherwise the stream parsing falls apart.
        const bool small_mv = (fh.reserved & FRAME_FLAG_MOTION_SMALL) != 0 && g_motion_w != 0;
        const size_t mv_bytes = small_mv
            ? static_cast<size_t>(g_motion_w) * g_motion_h * 4
            : static_cast<size_t>(v.w) * v.hgt * 4;
        if (no_color)
        {
            // DDA mode: the worker grabs the colour itself; the pipe carries only motion.
            *color_ptr = nullptr;
            mv.resize(mv_bytes);
            *mv_ptr = mv.data();
            return ReadExact(stdin, mv.data(), mv.size()) ? 1 : 0;
        }
        if ((fh.reserved & FRAME_FLAG_SHM) != 0)
        {
            // Pixels are already in the mapping; the pipe carried only this header.
            if (g_shm_base == nullptr || g_shm_motion_off < color_bytes ||
                g_shm_bytes < g_shm_motion_off + mv_bytes)
            {
                Log("[video] SHM frame %u but mapping is missing or too small "
                    "(mapped=%zu, need colour=%zu at 0, motion=%zu at %zu)",
                    fh.index, g_shm_bytes, color_bytes, mv_bytes, g_shm_motion_off);
                return 0;
            }
            *color_ptr = g_shm_base;
            *mv_ptr = g_shm_base + g_shm_motion_off;
            return 1;
        }
        color.resize(color_bytes); mv.resize(mv_bytes);
        *color_ptr = color.data(); *mv_ptr = mv.data();
        return ReadExact(stdin, color.data(), color.size()) && ReadExact(stdin, mv.data(), mv.size()) ? 1 : 0;
    }
    if (fh.magic == SHM_MAGIC)
    {
        BYTE *p = reinterpret_cast<BYTE *>(&sc);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(sc) - sizeof(fh))) return 0;
        return 3;
    }
    if (fh.magic == WINDOW_MAGIC)
    {
        // Same 24 bytes as the frame header — everything is already in fh.
        memcpy(&wc, &fh, sizeof(wc));
        return 4;
    }
    if (fh.magic == MOTION_MAGIC)
    {
        memcpy(&mc, &fh, sizeof(mc));
        return 5;
    }
    if (fh.magic == DDA_MAGIC)
    {
        memcpy(&dc, &fh, sizeof(dc));
        return 6;
    }
    if (fh.magic == WGC_MAGIC)
    {
        // 32 bytes: the 24-byte header is in fh, the HWND follows. It lands in
        // a file-scope command rather than another out-parameter - this
        // dispatcher already carries six of them.
        BYTE *p = reinterpret_cast<BYTE *>(&g_wgc_cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(g_wgc_cmd) - sizeof(fh))) return 0;
        return 9;
    }
    if (fh.magic == GRAY_MAGIC)
    {
        // The first 24 bytes are already in fh (it matches VideoFrameHeader);
        // read the remaining 64 bytes of the name - 88 in total, like SHMI.
        BYTE *p = reinterpret_cast<BYTE *>(&gc);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(gc) - sizeof(fh))) return 0;
        return 7;
    }
    if (fh.magic == OUTS_MAGIC)
    {
        // Same layout as GRAY: the 24-byte header is already read, the name follows.
        BYTE *p = reinterpret_cast<BYTE *>(&oc);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(oc) - sizeof(fh))) return 0;
        return 8;
    }
    if (fh.magic == REC_START_MAGIC)
    {
        BYTE *p = reinterpret_cast<BYTE *>(&g_rec_cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(g_rec_cmd) - sizeof(fh))) return 0;
        return 11;
    }
    if (fh.magic == REC_STOP_MAGIC) return 12;
    if (fh.magic == RESIZE_MAGIC)
    {
        // The first 24 bytes of the 64-byte command already sit in fh; read the rest.
        BYTE *p = reinterpret_cast<BYTE *>(&rc);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(rc) - sizeof(fh))) return 0;
        return 2;
    }
    if (fh.magic == PER_PASS_MAGIC)
    {
        // PPRM is 40 bytes: the 24-byte header is in fh, 16 more follow.
        // Like WGCW it lands in a file-scope command rather than yet another
        // out-parameter - this dispatcher already carries ten of them.
        BYTE *p = reinterpret_cast<BYTE *>(&g_per_pass_cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(g_per_pass_cmd) - sizeof(fh))) return 0;
        // 13, not 11: RECS (recording on the GPU) already claims 11, and two
        // branches on the same number never both run - the first `msg == 11`
        // below swallowed the record command and answered it with a PPRM ack,
        // so the client waited for an ack that was never coming. Numbers are
        // per-magic and must stay unique; 13 is the next free one.
        return 13;
    }
    if (fh.magic == LENS_MAGIC)
    {
        // The first 24 bytes are the header; the colour pair follows (#164).
        BYTE *p = reinterpret_cast<BYTE *>(&g_lens_cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(g_lens_cmd) - sizeof(fh))) return 0;
        return 14;   // unique, like every number here (see 13 above)
    }
    if (fh.magic == UI_RECTS_MAGIC)
    {
        VideoUiRectsCmd cmd = {};
        BYTE *p = reinterpret_cast<BYTE *>(&cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(cmd) - sizeof(fh))) return 0;
        cmd.count = (std::min)(cmd.count, kUiRectsMax);
        if (cmd.count != g_ui_rects.count)
            Log("[fg] interface protection: %u rectangle(s)", cmd.count);
        g_ui_rects = cmd;
        return 16;
    }
    if (fh.magic == BADGE_MAGIC)
    {
        BYTE *p = reinterpret_cast<BYTE *>(&g_badge_cmd);
        memcpy(p, &fh, sizeof(fh));
        if (!ReadExact(stdin, p + sizeof(fh), sizeof(g_badge_cmd) - sizeof(fh))) return 0;
        return 15;
    }
    // A magic no handler owns: the stream is out of step with the client, not
    // closed. It used to return 0 like EOF, so a desync left the log saying
    // "input stream closed" and the worker exiting 0 - a clean shutdown.
    Log("[video] unknown message 0x%08X - the stream is out of step with the client",
        fh.magic);
    return -1;
}

static void ReleaseVideoTextures(VideoState &v)
{
    CloseNvofa();
    CloseStab();
    CloseLens();
    CloseCursor();
    CloseBadge();
    NvofaResetLatch();
    if (PhaseEnabled()) { ++g_capture_generation; g_previous_source_qpc = 0; g_frame_stamp = {}; }
    CloseFgResources();
    // The shader descriptors referenced these resources - after they are
    // released the descriptors must be reissued (see BindScaleDescriptors).
    if (v.mv.tex == g_scale_dst_bound) g_scale_dst_bound = nullptr;
    if (v.color.tex != nullptr) { v.color.tex->Release(); v.color.tex = nullptr; }
    if (v.color.upload != nullptr) { v.color.upload->Release(); v.color.upload = nullptr; }
    if (v.mv.tex != nullptr) { v.mv.tex->Release(); v.mv.tex = nullptr; }
    if (v.mv.upload != nullptr) { v.mv.upload->Release(); v.mv.upload = nullptr; }
    if (v.output != nullptr) { v.output->Release(); v.output = nullptr; }
    if (v.readback != nullptr) { v.readback->Release(); v.readback = nullptr; }
    // The descriptors point at these resources; after a release they must be
    // reissued or the next frame samples freed memory.
    g_scale4_src_bound = g_scale4_dst_bound = nullptr;
    g_scale4_src_bound2 = g_scale4_dst_bound2 = nullptr;
    // Same for the matched residual pass: its descriptor set references the
    // nr_in/nr_out/native/output textures. Without the reset, an RNSZ whose
    // new allocations land at the just-freed addresses would make
    // BindResidualDescriptors skip the rebuild (pointer equality) and
    // dispatch against freed GPU memory (audit C++ H1).
    g_res_native_bound = g_res_in_bound = nullptr;
    g_res_out_bound = g_res_dst_bound = nullptr;
    // And the split-view wipe: its UAV is cached by v.output's address, so a
    // new output landing at the freed one would have the wipe's clear write
    // through a descriptor of the released texture.
    g_split_uav_for = nullptr;
    if (v.nr_in != nullptr) { v.nr_in->Release(); v.nr_in = nullptr; }
    if (v.nr_out != nullptr) { v.nr_out->Release(); v.nr_out = nullptr; }
    if (v.nr_alt != nullptr) { v.nr_alt->Release(); v.nr_alt = nullptr; }
    v.nr_small = false;
    v.inputs_ready = false;
    v.color_in_srv = false;
    // The capture flag says "the current frame is already in v.color" -
    // the texture was just released, so the flag is a lie. Without the
    // reset, an RNSZ in capture mode (WGCW/DDA1) evaluates on a freed
    // texture when the window has not redrawn: the frame comes out black
    // until the next real capture (user: the window goes black after a
    // profile change and only a click into it restores the picture).
    g_dda_ready = false;
}

// Forward declaration: defined below, called from RunVideo on shutdown.
static void CleanupVideoNgx();

// ---------------------------------------------------------------------------
// Frame phase profiling. The goal is to see where the time goes and, in
// particular, to test the vblank hypothesis - at 60 Hz the budget is 16.7 ms,
// and if Present paces the pipeline in multiples of it, that shows in a
// histogram rather than in an average. So Present also gets a bucket
// distribution.
// ---------------------------------------------------------------------------
static const char *kPhaseNames[PH_COUNT] =
    { "acq(wait desktop)", "dda(total)", "upload", "eval", "present", "frame" };
static double g_ph_sum[PH_COUNT];
static double g_ph_max[PH_COUNT];
static unsigned g_ph_n[PH_COUNT];
// Present buckets, ms: <5, 5-12, 12-20 (~1 vblank), 20-28, 28-40 (~2 vblank), 40+
static const double kPresentBins[] = { 5.0, 12.0, 20.0, 28.0, 40.0 };
static unsigned g_ph_bins[6];
static unsigned g_ph_requests;
static unsigned g_ph_fresh_sources;
static unsigned g_ph_evaluated;
// A capture that has not changed is evaluated a few times (the network's
// history settles on it) and then left alone: the last result stays on
// screen. On identical input the network's output never settles - it moves
// by ~0.26 of 255 on average and up to 3 every frame (measured 2026-10-08) -
// so a still desktop shimmered and kept the GPU busy for nothing. Any command
// (parameters, passes, resize, ...), a frame flag change (the wipe, a
// screenshot), a reset or new content brings the evaluation back.
//
// A duplicate inside a moving stream is not that: a 59.94 fps video on a
// 119.88 Hz display, a capture card, a player presenting at the display's
// rate hand over every picture twice, and each duplicate was evaluated
// again - up to half the network's time spent on an input it had just seen.
// A still frame that comes within kDuplicateRun frames of a fresh one keeps
// the result as it is; only when the stream has really stopped do the
// settling evaluations run. g_still_evals counts those evaluations.
static constexpr unsigned kStillEvaluations = 4;
static constexpr unsigned kDuplicateRun = 2;
static unsigned g_still_evals = 0;
static unsigned g_since_fresh = kDuplicateRun + 1;   // frames since a fresh source
static uint32_t g_still_flags = 0;
static unsigned g_ph_fresh_evaluated;
static unsigned g_ph_processed;
static unsigned g_ph_idle;
static unsigned g_ph_identical;     // captured frames whose picture was the one before (#183)
static UINT64 g_ph_tick;

// The profiler is turned on by the NS_PHASE=1 environment variable. Off by
// default: otherwise it litters the log with a line every 2 seconds all session.
static int g_phase_on = -1;

static bool PhaseEnabled()
{
    if (g_phase_on < 0)
    {
        char buf[8] = {};
        const DWORD got = GetEnvironmentVariableA("NS_PHASE", buf, sizeof(buf));
        g_phase_on = (got > 0 && buf[0] == '1') ? 1 : 0;
        if (g_phase_on) Log("[phase] phase profiler enabled (NS_PHASE=1)");
    }
    return g_phase_on == 1;
}

static double PhaseNow()
{
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(g_qpf.QuadPart);
}

static void PhaseAdd(int idx, double t0)
{
    if (!PhaseEnabled()) return;
    const double ms = PhaseNow() - t0;
    g_ph_sum[idx] += ms;
    if (ms > g_ph_max[idx]) g_ph_max[idx] = ms;
    ++g_ph_n[idx];
    if (idx == PH_PRESENT)
    {
        int b = 0;
        while (b < 5 && ms >= kPresentBins[b]) ++b;
        ++g_ph_bins[b];
    }
}

static void ProfileFrameResult(const VideoState &v, const VideoFrameHeader &fh,
                               bool fresh, const char *disposition)
{
    if (!PhaseEnabled()) return;
    if (g_frame_record_count == _countof(g_frame_records)) FlushProfileFrames();
    g_frame_stamp.reported = true;
    const double age = fresh && g_frame_stamp.present_call > 0 && g_frame_stamp.acquired > 0
        ? g_frame_stamp.present_call - g_frame_stamp.acquired : -1.0;
    const double source_age = age >= 0 && g_frame_stamp.source_time > 0
        ? g_frame_stamp.present_call - g_frame_stamp.source_time : -1.0;
    const UINT cw = v.upscale ? v.full_w : v.w, ch = v.upscale ? v.full_h : v.hgt;
    sprintf_s(g_frame_records[g_frame_record_count++],
        "[phase] frame index=%u pts=%lld generation=%llu capture=%llu kind=%s fresh=%u result=%s "
        "acquire-start=%.3f acquired=%.3f present-call=%.3f age=%.3f source-qpc=%llu source-age=%.3f "
        "clock=%s fence=%llu color=%ux%u neural=%ux%u output=%ux%u",
        fh.index, static_cast<long long>(fh.pts), g_capture_generation, g_frame_stamp.capture,
        g_frame_stamp.kind, fresh ? 1u : 0u, disposition, g_frame_stamp.acquire_start,
        g_frame_stamp.acquired, g_frame_stamp.present_call, age, g_frame_stamp.source_qpc, source_age,
        source_age >= 0 ? "dda-qpc" : "acquisition-to-present-call", g_frame_stamp.fence,
        cw, ch, v.nr_small ? v.nr_w : cw, v.nr_small ? v.nr_h : ch, cw, ch);
}

struct ProfileRequest
{
    const VideoState &video;
    const VideoFrameHeader &frame;
    ~ProfileRequest()
    {
        if (PhaseEnabled() && !g_frame_stamp.reported)
        {
            ProfileFrameResult(video, frame, false, "failure");
            FlushProfileFrames();
        }
    }
};

static void PhaseReport(bool bypass)
{
    if (!PhaseEnabled()) return;
    const UINT64 now = GetTickCount64();
    if (g_ph_tick == 0) { g_ph_tick = now; return; }
    if (now - g_ph_tick < 2000) return;
    const double seconds = static_cast<double>(now - g_ph_tick) / 1000.0;
    g_ph_tick = now;
    FlushProfileFrames();
    LogVideoMemory("phase sample");

    char line[640];
    int off = _snprintf_s(line, sizeof(line), _TRUNCATE, "[phase] %s", bypass ? "bypass" : "NR");
    for (int i = 0; i < PH_COUNT && off > 0; ++i)
    {
        if (g_ph_n[i] == 0) continue;
        off += _snprintf_s(line + off, sizeof(line) - off, _TRUNCATE, " | %s %.1f/%.1f",
                           kPhaseNames[i], g_ph_sum[i] / g_ph_n[i], g_ph_max[i]);
        g_ph_sum[i] = 0.0; g_ph_max[i] = 0.0; g_ph_n[i] = 0;
    }
    if (g_ts_n > 0)
    {
        _snprintf_s(line + off, sizeof(line) - off, _TRUNCATE,
                    " | eval on GPU %.1f/%.1f", g_ts_sum / g_ts_n, g_ts_max);
        g_ts_sum = 0.0; g_ts_max = 0.0; g_ts_n = 0;
    }
    Log("%s (mean/max, ms)", line);
    for (int i = 0; i < PS_COUNT; ++i)
    {
        if (g_ps_submit_n[i] == 0 && g_ps_wait_n[i] == 0 && g_ps_gpu_n[i] == 0) continue;
        Log("[phase] boundary %s: submit %.3f/%.3f wait %.3f/%.3f GPU %.3f/%.3f gap %.3f/%.3f ms",
            kProfileStageNames[i],
            g_ps_submit_n[i] ? g_ps_submit_sum[i] / g_ps_submit_n[i] : 0.0, g_ps_submit_max[i],
            g_ps_wait_n[i] ? g_ps_wait_sum[i] / g_ps_wait_n[i] : 0.0, g_ps_wait_max[i],
            g_ps_gpu_n[i] ? g_ps_gpu_sum[i] / g_ps_gpu_n[i] : 0.0, g_ps_gpu_max[i],
            g_ps_gap_n[i] ? g_ps_gap_sum[i] / g_ps_gap_n[i] : 0.0, g_ps_gap_max[i]);
        g_ps_submit_sum[i] = g_ps_submit_max[i] = 0.0; g_ps_submit_n[i] = 0;
        g_ps_wait_sum[i] = g_ps_wait_max[i] = 0.0; g_ps_wait_n[i] = 0;
        g_ps_gpu_sum[i] = g_ps_gpu_max[i] = 0.0; g_ps_gpu_n[i] = 0;
        g_ps_gap_sum[i] = g_ps_gap_max[i] = 0.0; g_ps_gap_n[i] = 0;
    }
    Log("[phase] queue: outstanding-max=%u allocator-waits=%u allocator-wait %.3f/%.3f ms",
        g_ps_outstanding_max, g_ps_allocator_waits,
        g_ps_allocator_waits ? g_ps_allocator_wait_sum / g_ps_allocator_waits : 0.0,
        g_ps_allocator_wait_max);
    g_ps_outstanding_max = g_ps_allocator_waits = 0;
    g_ps_allocator_wait_sum = g_ps_allocator_wait_max = 0.0;
    Log("[phase] activity %.2fs: requests=%u fresh-source=%u evaluated=%u "
        "fresh-enhanced=%u (%.1f/s) processed=%u idle=%u identical=%u",
        seconds, g_ph_requests, g_ph_fresh_sources, g_ph_evaluated,
        g_ph_fresh_evaluated, g_ph_fresh_evaluated / seconds,
        g_ph_processed, g_ph_idle, g_ph_identical);
    g_ph_requests = g_ph_fresh_sources = g_ph_evaluated = 0;
    g_ph_fresh_evaluated = g_ph_processed = g_ph_idle = g_ph_identical = 0;
    Log("[phase] present by bucket, ms: <5=%u 5-12=%u 12-20=%u 20-28=%u 28-40=%u 40+=%u",
        g_ph_bins[0], g_ph_bins[1], g_ph_bins[2], g_ph_bins[3], g_ph_bins[4], g_ph_bins[5]);
    for (int b = 0; b < 6; ++b) g_ph_bins[b] = 0;
}

static int RunVideo()
{
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    OwnTheProtocolPipe();
    {
        // NS_STDOUT_NOISE=1: print into stdout on purpose, the way the
        // thing that broke issue #61 did. With the protocol on its own
        // handle this is a line in the log; without it, it is four bytes
        // in the middle of the next reply. test_stdout_noise drives it.
        char v[8] = {};
        const DWORD got = GetEnvironmentVariableA("NS_STDOUT_NOISE", v, sizeof(v));
        if (got > 0 && got < sizeof(v) && v[0] == '1')
        {
            printf("[2026-09-13 00:00:00.000][NOISE] a stray line on stdout\n");
            fflush(stdout);
        }
    }
    VideoHeader vh = {};
    // Accept both the legacy 56-byte header (magic 0x32563544, no full_w/full_h)
    // and the extended 64-byte header (magic 0x33563544, with full_w/full_h).
    BYTE raw[sizeof(VideoHeader)] = {};
    if (!ReadExact(stdin, raw, VIDEO_HEADER_LEGACY_SIZE)) { Log("[video] no stream header"); return 2; }
    memcpy(&vh, raw, VIDEO_HEADER_LEGACY_SIZE);
    if (vh.magic == VIDEO_MAGIC_EXT)
    {
        if (!ReadExact(stdin, raw + VIDEO_HEADER_LEGACY_SIZE, sizeof(VideoHeader) - VIDEO_HEADER_LEGACY_SIZE))
        { Log("[video] truncated extended header"); return 2; }
        memcpy(&vh, raw, sizeof(VideoHeader));
    }
    if ((vh.magic != VIDEO_MAGIC && vh.magic != VIDEO_MAGIC_EXT) || vh.width < 64 || vh.height < 64 ||
        vh.width > 7680 || vh.height > 4320)
    { Log("[video] invalid stream header (magic=0x%08X)", vh.magic); return 2; }
    const bool upscale = (vh.magic == VIDEO_MAGIC_EXT) && vh.full_w > 0 && vh.full_h > 0 &&
                         (vh.full_w != vh.width || vh.full_h != vh.height);
    if (upscale && (vh.full_w < vh.width || vh.full_h < vh.height || vh.full_w > 7680 || vh.full_h > 4320))
    { Log("[video] invalid full-res size %ux%u", vh.full_w, vh.full_h); return 2; }
    g_video_options = vh;
    g_video_profile_set = true;
    const bool live = g_live_force || (vh.frame_count == 0);
    std::string full_note;
    if (upscale) full_note = " (full-res frames " + std::to_string(vh.full_w) + "x" + std::to_string(vh.full_h) + ")";
    Log("[video] stream %ux%u%s, %s, warmup=%u", vh.width, vh.height, full_note.c_str(),
        live ? "LIVE (unbounded)" : "bounded", vh.warmup);

    VideoState v;
    if (!CreateVideoResources(v, vh.width, vh.height, upscale ? vh.full_w : 0, upscale ? vh.full_h : 0))
    { Log("[video] resource creation failed"); return 3; }
    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    NVSDK_NGX_Result create_result = NVSDK_NGX_Result_Fail;
    // In nr_small mode the feature is created at the work resolution and told
    // nothing about the screen: it is handed a work-sized frame and returns a
    // work-sized one, and the scaling on both sides is ours.
    const bool feature_created = CreateFeature(
        vh.width, vh.height, flags, &create_result,
        (v.nr_small || !upscale) ? 0 : vh.full_w,
        (v.nr_small || !upscale) ? 0 : vh.full_h);
    // The cascade's extra features, if the header asked for more than one
    // pass. Done here rather than lazily on the first frame: a feature is
    // expensive to make - measured at 2560x1440, each extra one added about
    // 640 MB and some 70 ms - and paying that inside a frame is a stutter the
    // user would read as a fault. (An earlier comment here said 440 MB; that
    // was an estimate written before any of this ran.)
    // One pass at creation, always: the stream header has no room for a pass
    // count (that slot is frame_count), and the client sends an RNSZ with the
    // profile before the first frame anyway. The cascade is built there.
    v.passes = 1u;
    v.passes_live = 1u;
    const uint32_t create_category = feature_created ? 0u :
        (static_cast<uint32_t>(create_result) == 0xBAD00001u ? 1u :
         g_requirements_out_of_date ? 3u : 2u);
    const VideoCreateAck create_ack = {
        CREATE_ACK_MAGIC, feature_created ? 1u : 0u,
        static_cast<uint32_t>(create_result), create_category, 0
    };
    if (!WriteExact(g_wire, &create_ack, sizeof(create_ack)))
    {
        Log("[video] could not write the initial CreateFeature acknowledgement");
        return 10;
    }
    if (!feature_created)
    {
        if (g_submission_failed) return 3;
        // A feature-create refusal is not a reason to kill the desktop
        // overlay. Keep the worker alive and pass raw frames through (the
        // bypass path below shows v.color). This prevents the restart storm
        // and the black topmost window seen on unsupported or partially
        // spoofed GPUs. A later RNSZ can retry feature creation.
        h.feature = nullptr;
        Log("[video] NR feature unavailable (0x%08X) - SAFE PASSTHROUGH",
            static_cast<uint32_t>(create_result));
    }

    {
        static std::once_flag started;
        std::call_once(started, [] {
            char buf[16] = {};
            DWORD silent_ms = 10000;
            if (GetEnvironmentVariableA("NS_CLIENT_WATCHDOG_MS", buf, sizeof(buf)) > 0)
                silent_ms = (std::max)(200ul, strtoul(buf, nullptr, 10));
            std::thread([silent_ms] {
                for (;;)
                {
                    Sleep(200);
                    const ULONGLONG last = g_client_last_msg.load();
                    const HWND hwnd = g_present_hwnd;
                    if (last == 0 || hwnd == nullptr || g_watchdog_hidden.load()) continue;
                    if (GetTickCount64() - last < silent_ms || !IsWindowVisible(hwnd)) continue;
                    // The flag first: a message arriving from here on finds
                    // it and asks for the picture back. The hide itself is a
                    // plain ShowWindow - sent to the window's thread and done
                    // before it returns, so a show the frame thread asks for
                    // afterwards cannot be overtaken by a queued hide.
                    g_watchdog_hidden = true;
                    ShowWindow(hwnd, SW_HIDE);
                    Log("[present] the client has been silent for %lu ms - the picture is "
                        "hidden until it speaks again", silent_ms);
                }
            }).detach();
        });
    }
    VideoFrameHeader fh = {};
    std::vector<BYTE> color, mv, output;
    bool prepared = false, prepared_got = false;
    uint32_t prepared_index = 0;
    bool warmup_done = false;
    uint32_t frame = 0;
    for (;;)
    {
        VideoResizeCmd rc = {};
        VideoShmCmd sc = {};
        VideoWindowCmd wc = {};
        VideoMotionCmd mc = {};
        VideoDdaCmd dc = {};
        VideoGrayCmd gc = {};
        VideoOutCmd oc = {};
        const BYTE *color_ptr = nullptr;
        const BYTE *mv_ptr = nullptr;
        const int msg = ReadVideoMessage(v, fh, color, mv, rc, sc, wc, mc, dc, gc,
                                         oc, &color_ptr, &mv_ptr);
        g_client_last_msg = GetTickCount64();
        if (g_watchdog_hidden.exchange(false))
        {
            // Back the ordinary way: shown after the next Present, below the
            // panel, never with a frame from before the silence.
            // Window mode leaves it to FollowCapturedWindow, which knows
            // whether the target was minimised meanwhile.
            g_present_shown = false;
            if (!g_wgc_active) g_present_reshow = true;
            Log("[present] the client speaks again - the picture comes back after the next frame");
        }
        // 13 is PPRM (passes 2..N get their own set): a command that changes
        // parameters, so like 1/10/11/12 it does not invalidate the prepared
        // frame. Missing it here sent every PPRM through the "not prepared"
        // path and threw away the frame that was ready.
        if (msg != 1 && msg != 10 && msg != 11 && msg != 12 && msg != 13 && msg != 14 &&
            msg != 15 && msg != 16) prepared = false;
        // A command may change what the network makes. CAP1 (10) does not: it
        // only latches the capture the next FRM1 consumes, and on the CPU
        // motion path it precedes every frame - counting it here kept the
        // still-screen hold and the stabilizer's history from ever forming.
        // LENS (14) neither: the lens is applied after the network, to its
        // output, and the held result is exactly what it bends.
        // BADG (15) neither: the badge goes on the presented picture only.
        // UIRC (16) neither: it changes only what FG shows between real frames.
        if (msg != 1 && msg != 10 && msg != 14 && msg != 15 && msg != 16)
        { g_still_evals = 0; g_since_fresh = kDuplicateRun + 1; StabForget(); }
        if (msg < 0) return 11;   // protocol desync: not a clean end of input
        if (msg == 0)
        {
            if (live)
            {
                FlushProfileFrames();
                Log("[live] input stream closed after %u frames; %u direct evaluations", frame, g_eval_count);
                // Explicit NGX resource cleanup BEFORE exiting: without
                // ReleaseFeature/Shutdown1 the GPU resources (the D3D12 device,
                // NGX) are freed only when the process dies, and a quick
                // restart of a new worker conflicts with the leftovers of the
                // old one (exit 127 / a hang).
                //
                // A recording the client never stopped is closed first: the
                // file is finished properly and nobody is left to be told.
                if (GpuRecActive()) GpuRecStop();
                CleanupVideoNgx();
                CloseSharedInput();
                ClosePresent();
                CloseMotionScaler();
                CloseDda();
                CloseGray();
                // The Spout2 sender too: it holds a D3D11 device, a context
                // and a 4K shared texture with an NT handle, and it was the
                // one subsystem left to the process exit while everything
                // around it was torn down explicitly (audit). Safe when the
                // bridge was never enabled - every pointer is null.
                SpoutBridgeShutdown();
                return 0;
            }
            Log("[video] truncated frame %u", frame); return 5;
        }
        if (msg == 2)
        {
            // RNSZ: reconfigure the feature at a new work size WITHOUT restarting
            // the process. The client keeps the same stream; the next frame after
            // the RACK is interpreted at the new sizes.
            if (rc.width < 64 || rc.height < 64 || rc.width > 7680 || rc.height > 4320)
            {
                Log("[video] RNSZ rejected: invalid work size %ux%u", rc.width, rc.height);
                VideoResizeAck bad = { RESIZE_ACK_MAGIC, 0u, 0xBAD00005u, 0u, fh.pts };
                if (!WriteExact(g_wire, &bad, sizeof(bad))) return 10;
                continue;
            }
            const bool rup = rc.full_w > 0 && rc.full_h > 0 &&
                             (rc.full_w != rc.width || rc.full_h != rc.height);
            if (rup && (rc.full_w < rc.width || rc.full_h < rc.height ||
                        rc.full_w > 7680 || rc.full_h > 4320))
            {
                Log("[video] RNSZ rejected: invalid full size %ux%u", rc.full_w, rc.full_h);
                VideoResizeAck bad = { RESIZE_ACK_MAGIC, 0u, 0xBAD00005u, 0u, fh.pts };
                if (!WriteExact(g_wire, &bad, sizeof(bad))) return 10;
                continue;
            }
            // Nothing but the parameters changed? Then nothing has to be
            // built. The four sliders, the profile, the style, the mask and
            // the UI correction are Set on h.params before EVERY Evaluate
            // out of g_video_options - the NGX feature itself depends only
            // on the sizes and the upscale mode (CreateFeature ignores its
            // flags argument, and the preset hint is an environment
            // variable read once per process). Until now a slider still
            // drained the GPU, released the feature and the textures, and
            // built them again: 113-148 ms of frozen picture per step, and
            // it was this release/create pair that leaked 420 MB a time
            // until 1.7.1 fixed which library does the releasing (#48).
            //
            // The small-network mode is compared as a rebuild would set it,
            // `upscale && asked`, not as the flag: at 1:1 Boost cannot engage,
            // so the flag never matched there and every slider step at native
            // with Boost on rebuilt the feature - 15 such rebuilds in one
            // user's log, 172-257 ms of frozen picture each.
            const bool asked_small = (rc.flags & RESIZE_FLAG_NR_SMALL) != 0;
            const int want_small_now = (asked_small && rup) ? 1 : 0;
            const bool same_size = rc.width == v.w && rc.height == v.hgt &&
                                   want_small_now == (v.nr_small ? 1 : 0) &&
                                   (rup ? (v.upscale && rc.full_w == v.full_w &&
                                           rc.full_h == v.full_h)
                                        : !v.upscale);
            if (same_size && h.feature != nullptr)
            {
                memcpy(&g_video_options, &rc, sizeof(g_video_options));
                // Which composite is a parameter, not a size: the textures
                // and the feature are the same either way, so the switch
                // belongs on this path and must be applied to the view by
                // hand - nothing else here touches it.
                g_nr_direct = (rc.flags & RESIZE_FLAG_NR_DIRECT) != 0;
                // Keep the saved count, but allocate only passes EvaluateVideo
                // can execute. Surplus features retire instead of occupying VRAM.
                v.nr_small_asked = asked_small;   // Boost may flip here at 1:1
                const unsigned want = NrPassesFromFlags(rc.flags);
                const unsigned effective = (v.nr_small && v.nr_alt != nullptr) ? want : 1u;
                // Said on EVERY parameter apply, not only when it changes:
                // the first attempt at this went quiet, and a quiet cascade
                // is indistinguishable from one that was never asked for.
                Log("[video] NR cascade: flags=0x%08X asked=%u have=%u live=%u "
                    "small=%d", rc.flags, want, v.passes, v.passes_live,
                    v.nr_small ? 1 : 0);
                if (want != v.passes || v.passes_live != effective)
                {
                    v.passes = want;
                    v.passes_live = EnsurePassFeatures(
                        v.w, v.hgt, flags,
                        (v.nr_small || !rup) ? 0 : rc.full_w,
                        (v.nr_small || !rup) ? 0 : rc.full_h, effective);
                    if (v.passes_live == 0) return 6;
                    Log("[video] NR cascade built: asked=%u effective=%u allocated=%u%s",
                        v.passes, effective, v.passes_live,
                        CascadeShortfall(v.nr_small_asked, v.upscale,
                                         v.nr_small, v.passes, effective));
                }
                v.residual = v.nr_small && !g_nr_direct;
                v.residual_strength = v.residual ? ResidualStrengthRequested() : 1.0f;
                VideoResizeAck ok = { RESIZE_ACK_MAGIC, 1u,
                                      static_cast<uint32_t>(NVSDK_NGX_Result_Success),
                                      0u, fh.pts };
                if (!WriteExact(g_wire, &ok, sizeof(ok))) return 10;
                Log("[video] RNSZ: parameters only at %ux%u - the feature stays"
                    " (%s)", v.w, v.hgt,
                    !v.nr_small ? "no composite - the network is the output"
                                : (v.residual ? "matched residual"
                                              : "direct reconstruction"));
                continue;
            }
            Log("[video] RNSZ: work %ux%u -> %ux%u (full %ux%u), warmup=%u",
                v.w, v.hgt, rc.width, rc.height, rc.full_w, rc.full_h, rc.warmup);
            // 1. Drain the GPU: the old feature must be idle before release.
            // Continuing after this wait failed used to release the feature
            // and textures while the queue could still reference them.
            if (h.fence_value != 0 &&
                !WaitFenceValue(h.fence, h.fence_value, 2000, "resize-drain"))
            {
                Log("[video] RNSZ aborted: the old GPU work did not retire");
                return 6;
            }
            // 2. Release the old feature and textures.
            SafeReleaseFeature(h.feature);
            h.feature = nullptr;
            // The cascade is sized to the feature: a new work size means new
            // features for every pass, not a reused one at the wrong size.
            ReleasePassFeatures();
            ReleaseVideoTextures(v);
            // 3. New options (profile/params travel with the command).
            // VideoResizeCmd has the same packed layout as VideoHeader.
            memcpy(&g_video_options, &rc, sizeof(g_video_options));
            // 4. Recreate textures + feature at the new sizes. The composite
            // is read here too: CreateVideoResources decides v.residual off
            // this global, and a resize may well carry a changed switch.
            g_nr_direct = (rc.flags & RESIZE_FLAG_NR_DIRECT) != 0;
            const int want_small = (rc.flags & RESIZE_FLAG_NR_SMALL) != 0 ? 1 : 0;
            if (!CreateVideoResources(v, rc.width, rc.height, rup ? rc.full_w : 0,
                                      rup ? rc.full_h : 0, want_small))
            {
                // The resize cannot be honoured. Say so and STOP this command
                // (audit B2): the failure used to fall through into
                // CreateFeature and then write a SUCCESS ack (ok = 1) four
                // lines later, so the client believed the resize had been
                // applied. CreateVideoResources can fail after assigning
                // v.tex with v.upload still null, and FillUpload dereferences
                // v.upload unconditionally - the next frame was an access
                // violation with no [failure] line, which is why this crash
                // was invisible in user logs.
                //
                // The old size is gone too - its textures were released in
                // step 2 - so this worker has nothing left to draw with. It
                // used to log "keeping the previous size" and carry on, and
                // the next FRM1 dereferenced the null upload (pipe mode) or
                // colour texture (capture mode). Refuse, then end: every
                // client path answers a refused RNSZ with a rebuild, which
                // starts a fresh worker anyway.
                Log("[video] RNSZ aborted: resource creation failed at %ux%u "
                    "- the worker ends so the client rebuilds", rc.width, rc.height);
                VideoResizeAck bad = { RESIZE_ACK_MAGIC, 0u, 0x7FFFFFFFu, 0u, fh.pts };
                if (!WriteExact(g_wire, &bad, sizeof(bad))) return 3;
                ReleaseVideoTextures(v);
                SafeReleaseFeature(h.feature);
                h.feature = nullptr;
                return 6;
            }
            NVSDK_NGX_Result rr = NVSDK_NGX_Result_Fail;
            if (!CreateFeature(rc.width, rc.height, flags, &rr,
                               (v.nr_small || !rup) ? 0 : rc.full_w,
                               (v.nr_small || !rup) ? 0 : rc.full_h))
            {
                if (g_submission_failed) return 3;
                h.feature = nullptr;
                Log("[video] RNSZ: feature create failed at %ux%u - SAFE PASSTHROUGH",
                    rc.width, rc.height);
            }
            v.passes = NrPassesFromFlags(rc.flags);
            const unsigned effective = (v.nr_small && v.nr_alt != nullptr) ? v.passes : 1u;
            v.passes_live = (h.feature != nullptr)
                ? EnsurePassFeatures(rc.width, rc.height, flags,
                                     (v.nr_small || !rup) ? 0 : rc.full_w,
                                     (v.nr_small || !rup) ? 0 : rc.full_h,
                                     effective)
                : 1u;
            if (v.passes_live == 0) return 6;
            Log("[video] NR cascade built: asked=%u effective=%u allocated=%u%s",
                v.passes, effective, h.feature ? v.passes_live : 0u,
                CascadeShortfall(v.nr_small_asked, v.upscale,
                                 v.nr_small, v.passes, effective));
            warmup_done = (h.feature == nullptr);   // only warm a real NR feature
            VideoResizeAck ack = { RESIZE_ACK_MAGIC, 1u, static_cast<uint32_t>(rr), 0u, fh.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            // Not always ready: CreateFeature may have failed four lines up
            // and said SAFE PASSTHROUGH, and this line then contradicted it
            // in the same breath. It also names the composite now - the
            // parameters-only path has said which one is live since A7, and
            // the rebuild path stayed silent about it.
            Log("[video] RNSZ applied at %ux%u: %s, %s", rc.width, rc.height,
                h.feature != nullptr ? "feature ready" : "SAFE PASSTHROUGH",
                !v.nr_small ? "no composite"
                            : (v.residual ? "matched residual"
                                          : "direct reconstruction"));
            continue;
        }
        if (msg == 3)
        {
            // SHMI: open the client's named section. From now on frames whose
            // header carries FRAME_FLAG_SHM are uploaded straight from it.
            sc.name[sizeof(sc.name) - 1] = '\0';
            CloseSharedInput();
            const size_t need = static_cast<size_t>(sc.color_bytes) +
                                static_cast<size_t>(sc.motion_bytes);
            uint32_t ok = 0;
            if (sc.color_bytes == 0 || sc.motion_bytes == 0 || need > (size_t)1 << 31)
                Log("[video] SHMI rejected: implausible sizes colour=%u motion=%u",
                    sc.color_bytes, sc.motion_bytes);
            else
            {
                g_shm_handle = OpenFileMappingA(FILE_MAP_READ, FALSE, sc.name);
                if (g_shm_handle == nullptr)
                    Log("[video] SHMI: OpenFileMapping('%s') failed, err=%lu",
                        sc.name, GetLastError());
                else
                {
                    g_shm_base = static_cast<const BYTE *>(
                        MapViewOfFile(g_shm_handle, FILE_MAP_READ, 0, 0, need));
                    if (g_shm_base == nullptr)
                    {
                        Log("[video] SHMI: MapViewOfFile(%zu) failed, err=%lu", need, GetLastError());
                        CloseHandle(g_shm_handle);
                        g_shm_handle = nullptr;
                    }
                    else
                    {
                        g_shm_bytes = need;
                        g_shm_motion_off = sc.color_bytes;
                        ok = 1;
                        Log("[video] SHMI: mapped '%s', %zu bytes (motion at +%zu)",
                            sc.name, need, g_shm_motion_off);
                    }
                }
            }
            VideoShmAck ack = { SHM_ACK_MAGIC, ok, 0u, 0u, sc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 4)
        {
            // WNDO: raise (or tear down) the overlay the worker presents into.
            uint32_t ok = 0;
            if ((wc.flags & WINDOW_FLAG_DISABLE) != 0 || wc.width == 0 || wc.height == 0)
            {
                ClosePresent();
                Log("[present] overlay closed; results go back to the client");
                ok = 1;
            }
            else
                ok = OpenPresent(wc.width, wc.height, wc.flags) ? 1u : 0u;
            VideoWindowAck ack = { WINDOW_ACK_MAGIC, ok, 0u, 0u, wc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 5)
        {
            // MOTS: from now on the motion field arrives downscaled and we
            // upscale it on the GPU.
            const uint32_t ok = OpenMotionScaler(mc.width, mc.height) ? 1u : 0u;
            VideoMotionAck ack = { MOTION_ACK_MAGIC, ok, 0u, 0u, mc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 13)
        {
            // PPRM: passes 2..N get their own NR parameters.
            //
            // 13, not 11: RECS already owns 11. Two `if (msg == N)` branches
            // on the same number means only the first ever runs - this branch
            // sat ABOVE the RECS one and answered every record command with a
            // PPRM ack, so the client waited 8 s for an ack that never came.
            // Numbers must stay unique across the dispatcher; the next free
            // one is 13.
            //
            // Nothing is recreated here on purpose. Style and the strengths
            // are read at EVALUATE time (see EvalNrPass), while CreateFeature
            // only takes sizes and the preset hint - so this command changes
            // four numbers and no GPU object at all. The next frame shows it.
            //
            // A clear flag is not a failure: it means "every pass uses the
            // main set", which is the behaviour a client that never sends
            // this command also gets.
            const bool enabled = (g_per_pass_cmd.flags & PER_PASS_FLAG_ENABLED) != 0;
            g_per_pass = g_per_pass_cmd;
            g_per_pass_set = enabled;
            if (enabled)
                Log("[video] PPRM: passes 2+ get style %u, intensity %.2f, "
                    "tone %.2f, structure %.2f, skin %.2f",
                    g_per_pass_cmd.style, g_per_pass_cmd.intensity,
                    g_per_pass_cmd.local_tone,
                    g_per_pass_cmd.local_structure, g_per_pass_cmd.skin_structure);
            else
                Log("[video] PPRM: cleared - every pass uses the main set");
            const VideoPerPassAck ack = { PER_PASS_ACK_MAGIC, 1u, 0u, 0u, g_per_pass_cmd.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 16) continue;   // UIRC: taken in ReadVideoMessage, no reply
        if (msg == 15)
        {
            // BADG: where the client keeps the rate badge (badge.inl). No
            // reply - the client's reader has nothing to wait for.
            g_badge_cmd.name[sizeof(g_badge_cmd.name) - 1] = 0;
            OpenBadge(g_badge_cmd.name);
            continue;
        }
        if (msg == 14)
        {
            // LENS: the fisheye lens (lens.inl). Two numbers and no GPU
            // object: the next present draws with them. A field of view that
            // is not a number keeps the last good one.
            const bool on = (g_lens_cmd.flags & 1u) != 0;
            const bool bend = (g_lens_cmd.flags & 2u) != 0;
            const float vignette = static_cast<float>((g_lens_cmd.flags >> 8) & 0xFFu) / 255.0f;
            const float aberration = static_cast<float>((g_lens_cmd.flags >> 16) & 0xFFu) / 255.0f;
            const float sensor = static_cast<float>((g_lens_cmd.flags >> 24) & 0xFFu) / 255.0f;
            // The corner softness, in 63rds in bits 2-7 (#168).
            const float soft = static_cast<float>((g_lens_cmd.flags >> 2) & 0x3Fu) / 63.0f;
            if (bend != g_lens_bend || vignette != g_lens_vignette ||
                aberration != g_lens_aberration || sensor != g_lens_sensor ||
                soft != g_lens_soft)
                g_lens.said = false;   // the next frame says what it now draws
            g_lens_bend = bend;
            g_lens_vignette = vignette;
            g_lens_aberration = aberration;
            g_lens_sensor = sensor;
            g_lens_soft = soft;
            const float fov = g_lens_cmd.fov;
            if (std::isfinite(fov)) g_lens_fov = std::clamp(fov, kLensFovMin, kLensFovMax);
            if (std::isfinite(g_lens_cmd.noise))
                g_lens_noise = std::clamp(g_lens_cmd.noise, 0.0f, 1.0f);
            // The colour (#164): -1..1 each, anything else is "as it is".
            const auto colour = [](float v) {
                return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
            };
            const float sat = colour(g_lens_cmd.saturation), ev = colour(g_lens_cmd.exposure);
            const float con = colour(g_lens_cmd.contrast), warm = colour(g_lens_cmd.warmth);
            const float tint = colour(g_lens_cmd.tint);
            if (sat != g_lens_saturation || ev != g_lens_exposure || con != g_lens_contrast ||
                warm != g_lens_warmth || tint != g_lens_tint)
                g_lens.said = false;
            g_lens_saturation = sat;
            g_lens_exposure = ev;
            g_lens_contrast = con;
            g_lens_warmth = warm;
            g_lens_tint = tint;
            // Logged when it switches, not on every angle: a dragged slider
            // sends one command per degree.
            if (on != g_lens_on)
            {
                g_lens.said = false;
                if (!on) Log("[lens] off");
            }
            g_lens_on = on;
            const VideoLensAck ack = { LENS_ACK_MAGIC, 1u, 0u, 0u, g_lens_cmd.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 6)
        {
            // DDA1: take over the capture (width==0 turns it off, back to the pipe).
            uint32_t ok = 0;
            g_capture_lost = false;   // the client says what the source is now
            if (dc.width == 0 || dc.height == 0)
            {
                CloseDda();
                ok = 1;
            }
            else if (dc.width > 7680 || dc.height > 4320)
            {
                // The same ceiling as every other size on the wire: the
                // swizzle dispatches one thread group per 8x8 block, and a
                // size past it is a desync, not a monitor.
                Log("[video] DDA1 refused: %ux%u is outside 7680x4320", dc.width, dc.height);
                ok = 0;
            }
            else
                ok = OpenDda(dc.width, dc.height) ? 1u : 0u;
            Log("[video] DDA1 %s (%ux%u)", ok ? "OK" : "FAIL", dc.width, dc.height);
            VideoDdaAck ack = { DDA_ACK_MAGIC, ok, 0u, 0u, dc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 7)
        {
            // GRAY: the client passed a reverse mapping for luminance frames.
            uint32_t ok = 0;
            if (gc.width == 0 || gc.height == 0)
            {
                CloseGray();
                ok = 1;
            }
            else
                ok = OpenGray(gc) ? 1u : 0u;
            Log("[video] GRAY %s (%ux%u)", ok ? "OK" : "FAIL", gc.width, gc.height);
            VideoGrayAck ack = { GRAY_ACK_MAGIC, ok, 0u, 0u, gc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 8)
        {
            // OUTS: where to put the pixels instead of the pipe.
            const uint32_t ok = OpenOut(oc) ? 1u : 0u;
            Log("[video] OUTS %s (%ux%u)", ok ? "OK" : "FAIL", oc.width, oc.height);
            VideoOutAck ack = { OUTS_ACK_MAGIC, ok, 0u, 0u, oc.pts };
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 9)
        {
            // WGCW: capture one window instead of the desktop (hwnd == 0 off).
            const HWND hwnd = reinterpret_cast<HWND>((uintptr_t)g_wgc_cmd.hwnd);
            uint32_t ok = 0;
            g_capture_lost = false;   // the client says what the source is now
            if (hwnd == nullptr) { CloseWgc(); ok = 1; }
            else ok = OpenWgc(hwnd) ? 1u : 0u;
            // The size the capture really produces - physical pixels, which is
            // what the client has to size its textures for.
            VideoWgcAck ack = { WGC_ACK_MAGIC, ok, ok ? g_dda_w : 0u,
                                ok ? g_dda_h : 0u, g_wgc_cmd.pts };
            Log("[video] WGCW %s (%p -> %ux%u)", ok ? "OK" : "FAIL",
                (void *)hwnd, ack.width, ack.height);
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 10)
        {
            if (!CaptureActive()) { Log("[cap] CAP1 requires active capture"); return 10; }
            PaceLostCapture();
            prepared_got = g_wgc_active ? WgcGrab(v) : DdaGrab(v);
            if (g_dda_ready && g_gray_mapped && !g_capture_gray_ok)
            { Log("[cap] gray update failed; refusing mismatched motion"); return 10; }
            prepared_index = fh.index;
            prepared = true;
            VideoResultHeader ack = {OUT_MAGIC, fh.index, OUT_STATUS_OK, 0u, 0u, fh.pts};
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 11)
        {
            // RECS: record what the viewer sees, on the GPU, into this file.
            // Blocks for the encoder's setup (0.1-0.5 s): the frame rate
            // hiccups once at the start of a recording, never during it.
            VideoRecAck ack = { REC_START_ACK_MAGIC, 0u, 0u,
                                static_cast<uint32_t>(E_INVALIDARG), g_rec_cmd.pts,
                                0, 0u, 0u, 0u, 0u };
            g_rec_cmd.path[sizeof(g_rec_cmd.path) - 1] = '\0';
            g_rec_cmd.audio[sizeof(g_rec_cmd.audio) - 1] = '\0';
            static wchar_t wpath[1024];
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, g_rec_cmd.path, -1,
                                    wpath, _countof(wpath)) > 0)
            {
                GpuRecParams p = {};
                p.path = wpath;
                p.width = v.upscale ? v.full_w : v.w;
                p.height = v.upscale ? v.full_h : v.hgt;
                p.fps = g_rec_cmd.fps;
                p.codec = g_rec_cmd.codec;
                p.bitrate = g_rec_cmd.bitrate;
                p.start_qpc = g_rec_cmd.start_qpc;
                p.audio_name = g_rec_cmd.audio[0] != '\0' ? g_rec_cmd.audio : nullptr;
                // HDR10 when the client allows it and the frames are HDR: the
                // composite then feeds the file (PresentHdr). The mastering
                // peak stays the nominal 1000 nits - the display query does
                // not read the panel's own.
                // Only while the frames really go through that composite: HDR
                // capture with the overlay off (pixels to the client) would
                // start an HDR10 file nothing ever feeds.
                p.hdr = (g_rec_cmd.reserved0 & GPUREC_FLAG_HDR) != 0 && g_hdr_capture
                        && PresentModeActive(v);
                p.hdr_max_nits = 0;
                GpuRecStarted started = {};
                g_rec_slot = -1;
                g_rec_frames = 0;
                g_rec_frame_done = UINT64_MAX;
                const bool ok = GpuRecStart(h.dev, p, &started);
                g_rec_hdr = ok && started.hdr;
                ack.ok = ok ? 1u : 0u;
                ack.codec = started.codec | (g_rec_hdr ? GPUREC_CODEC_HDR10 : 0u);
                ack.hresult = static_cast<uint32_t>(started.hr);
                ack.origin_qpc = started.origin_qpc;
                ack.width = started.width;
                ack.height = started.height;
                ack.fps = started.fps;
                ack.audio = started.audio ? 1u : 0u;
                // The first frame goes into the file at once, even on a
                // screen that is not changing.
            }
            else
                Log("[grec] RECS: the file name is not valid UTF-8");
            if (!WriteExact(g_wire, &ack, sizeof(ack))) return 10;
            continue;
        }
        if (msg == 12)
        {
            // RECE: stop, finalize the file, report what went into it.
            if (!FinishRecording(v, fh.pts, true)) return 10;
            continue;
        }
        // A recording whose encoder failed (a full disk, a lost encoder) is
        // closed here and reported at once with an unasked REAK, so the
        // client tells the user now rather than when they press stop. Here,
        // at the top of every frame, and not after the frame: a still
        // screen skips the rest of the loop for as long as it stays still.
        if (GpuRecActive() && GpuRecFailed())
        {
            Log("[grec] the recording stopped itself after an encoder error");
            if (!FinishRecording(v, 0, false)) return 10;
        }
        // An HDR10 recording is fed by the HDR composite alone (PresentHdr);
        // every other export site hands over the SDR picture, which is not
        // what that file holds (RecordCopy). When the session leaves that path
        // - the bridge rebuilt as SDR (Windows HDR off, a game switching the
        // display, the window moved to an SDR monitor) or the overlay no longer
        // matching the output - the file got no frames at all: the last one
        // held to the stop time while the sound ran on, published as a
        // success. A moment without it is a resize in flight; a second of it
        // is a session that left HDR, and the file is closed there with what
        // it holds and reported the way an encoder failure is.
        static ULONGLONG hdr_feed_lost_at = 0;
        if (g_rec_hdr && GpuRecActive() && !(g_hdr_capture && PresentModeActive(v)))
        {
            const ULONGLONG now = GetTickCount64();
            if (hdr_feed_lost_at == 0) hdr_feed_lost_at = now;
            else if (now - hdr_feed_lost_at > 1000)
            {
                Log("[grec] the HDR10 recording lost its HDR picture (capture %s, overlay %s) "
                    "- closed with what it holds", g_hdr_capture ? "HDR" : "SDR",
                    g_present_swap != nullptr ? "on" : "off");
                hdr_feed_lost_at = 0;
                if (!FinishRecording(v, 0, false)) return 10;
            }
        }
        else
            hdr_feed_lost_at = 0;
        ++g_frame_serial;
        g_frame_status = 0u;
        ConfigureFgFrame(fh.reserved);
        const double t_frame = PhaseNow();
        const bool phase_on = PhaseEnabled();
        if (phase_on) g_frame_stamp = {};
        ProfileRequest profile_request{ v, fh };
        if (phase_on) ++g_ph_requests;
        bool source_fresh = true;
        bool defer_tail = false;
        UINT64 upload_done = 0, eval_done = 0, present_done = 0;
        // R12: a capture pause longer than a second leaves every history
        // (NR temporal accumulation, FG interpolation slots) pointing at a
        // picture that no longer exists. Marked here; the pause itself
        // forces the reset when frames resume.
        static ULONGLONG last_fresh_tick = GetTickCount64();
        static bool stall_pending = false;
        static unsigned long stall_gap_ms = 0;
        // A frame prepared by CAP1 was paced there already.
        if ((fh.reserved & FRAME_FLAG_PREPARED) == 0) PaceLostCapture();
        const ULONGLONG now_tick = GetTickCount64();
        RetryLostCapture();
        if (CaptureActive())
        {
            // Capture mode: the colour comes from the desktop (DDA1) or from
            // one window (WGCW) straight on the GPU, motion from the frame
            // sent in (the client keeps sending pairs).
            const double t_dda = PhaseNow();
            const bool use_prepared = (fh.reserved & FRAME_FLAG_PREPARED) != 0;
            if (use_prepared && (!prepared || prepared_index != fh.index))
            { Log("[cap] prepared frame ID mismatch; refusing stale motion"); return 10; }
            bool got = use_prepared ? prepared_got : (g_wgc_active ? WgcGrab(v) : DdaGrab(v));
            prepared = false;
            if (g_submission_failed) return 6;
            if (!got && !g_dda_ready && !use_prepared &&
                (fh.reserved & FRAME_FLAG_WANT_PIXELS) != 0)
            {
                // Pixels were asked for and there is not one captured frame
                // to give. That is a screenshot or a recording slot: the
                // screenshot retries on the next frame and heals itself, the
                // recording simply ends up with a hole where that slot was.
                //
                // The window this happens in is short and self-closing -
                // g_dda_ready is cleared by every RNSZ and by every capture
                // restart, and the next real frame sets it again - so one
                // more attempt is usually the whole difference. The DDA
                // acquire waits up to 100 ms by itself; WGC returns at once
                // and wants a moment for its pool to fill. Exactly one
                // retry: a recording would rather have a rare 100 ms hiccup
                // than a hole, and would not rather have a long stall
                // (audit cpp-worker).
                Sleep(8);
                got = g_wgc_active ? WgcGrab(v) : DdaGrab(v);
                if (g_submission_failed) return 6;
                // A WGC ContentSize change already has its own debounced
                // recovery: RecreateWgcPool keeps the capture item/session
                // alive and replaces only the size-dependent resources.
                // Reopening the whole session here races that path and can
                // make a resize appear to work without ever exercising the
                // pool recreation covered by the WGC resize regression test.
                const bool wgc_resize_pending =
                    g_wgc_active && g_wgc != nullptr && g_wgc->pending_since != 0;
                if (!got && !g_no_colour_retried && !wgc_resize_pending)
                {
                    // Still nothing, and on a screen that is not changing
                    // there never will be: duplication answers WAIT_TIMEOUT
                    // and a WGC pool stays empty until the window redraws.
                    // A FRESH capture session hands over the current content
                    // as its first frame, which is exactly what is being
                    // asked for. Once per dry spell - reopening the capture
                    // on every slot of a recording would be thrashing.
                    g_no_colour_retried = true;
                    const bool window = g_wgc_active;
                    const bool reopened = window
                        ? OpenWgc(g_wgc_hwnd) : OpenDda(g_dda_w, g_dda_h);
                    if (!reopened) MarkCaptureLost(window);
                    // A fresh session does not answer the same millisecond:
                    // the WGC pool fills on its own schedule, a frame
                    // interval or so. Up to ~120 ms of small steps, which is
                    // the difference between a hole and a hiccup, and still
                    // shorter than the acquire timeout we already accept.
                    // The acquire waits 10 ms here, not 100: twelve 100 ms
                    // acquires made this "~120 ms" up to 1.3 s of a frozen
                    // frame thread on a still desktop.
                    g_dda_acquire_ms = 10;
                    for (int i = 0; reopened && !got && i < 12; ++i)
                    {
                        Sleep(10);
                        got = g_wgc_active ? WgcGrab(v) : DdaGrab(v);
                        if (g_submission_failed) { g_dda_acquire_ms = 100; return 6; }
                    }
                    g_dda_acquire_ms = 100;
                    Log("[video] pixels asked for before the first capture "
                        "frame: reopened the capture, %s",
                        got ? "and it answered" : "still nothing");
                }
            }
            // A frame the capture handed over with the picture it had before
            // is not new (#183): the still-picture hold has to see it as the
            // still it is.
            if (phase_on && got && g_capture_visual_changed && g_capture_identical) ++g_ph_identical;
            source_fresh = got && g_capture_visual_changed && !g_capture_identical;
            if (source_fresh) g_frame_status |= OUT_STATUS_FRESH;
            g_fg_source_fresh = source_fresh;
            g_fg_source_seconds = source_fresh ? g_capture_source_seconds : 0.0;
            // The scene cut, when the client leaves it here. Only a frame that
            // really captured something has a score; a skipped or idle frame
            // leaves the reply without one.
            if ((fh.reserved & FRAME_FLAG_WORKER_SCENE) != 0 && got && g_scene_fresh)
            {
                const bool cut = g_scene_cut;
                if (cut) fh.reset = 1;
                const float clamped = (std::min)(1.0f, (std::max)(0.0f, g_scene_score));
                // ORed, not assigned: OUT_STATUS_FRESH is already set above, and
                // assigning here wiped it on every scored frame.
                g_frame_status |= OUT_STATUS_SCENE | (cut ? OUT_STATUS_SCENE_CUT : 0u) |
                    (static_cast<uint32_t>(clamped * 65535.0f + 0.5f) << 16);
            }
            g_scene_fresh = false;
            if (phase_on && source_fresh) ++g_ph_fresh_sources;            PhaseAdd(PH_DDA, t_dda);
            // R12: the pause detector. Fresh source = the clock restarts; a
            // silence longer than a second marks the reset for the next
            // fresh frame - evaluated with stale history once is enough to
            // see the smear, resetting on the FIRST stale frame keeps it
            // invisible.
            //
            // Only a silence in which the capture really missed something
            // (g_capture_interrupted: closed, reopened, a window minimised or
            // hidden). A desktop that did not change for a second answers
            // WAIT_TIMEOUT all along and its last frame IS the picture; since
            // the static-frame skip went (a0371ca) NR and FG run on every one
            // of those frames, so their history is valid, and resetting it
            // put a hitch on the first scroll or video frame after any pause
            // (F4).
            if (source_fresh)
            {
                // The pause is recorded here, not reset here: the reset is
                // consumed further down, where NR and FG both read it, and the
                // line is written there so it cannot announce a reset that
                // never happened (#130).
                if (g_capture_interrupted && now_tick - last_fresh_tick > 1000)
                {
                    stall_pending = true;
                    stall_gap_ms = (unsigned long)(now_tick - last_fresh_tick);
                }
                g_capture_interrupted = false;
                last_fresh_tick = now_tick;
            }
            if (!got && !g_dda_ready)
            {
                // Not a single real desktop frame yet: keep the protocol
                // paired with an empty OUT1 and wait for the screen to change,
                // WITHOUT running NGX on an empty colour (evaluate on zero hangs).
                VideoResultHeader empty = { OUT_MAGIC, fh.index, OUT_STATUS_OK, 0u, g_last_eval_result, fh.pts };
                if (!WriteExact(g_wire, &empty, sizeof(empty))) return 10;
                ProfileFrameResult(v, fh, false, "idle");
                if (phase_on) ++g_ph_idle;
                PhaseReport((fh.reserved & FRAME_FLAG_BYPASS) != 0 || h.feature == nullptr);
                continue;
            }
            // Boost is in too (PR #59 left nr_small out). Nothing in the
            // argument needs it excluded: ScaleColorInto and ResidualCompose
            // only record into h.list - neither submits - so the reduced
            // path is still ONE submission ending in one EndCommands, and
            // the present's fence still cannot complete before it. It is
            // also the mode where frames are cheapest and most numerous, so
            // it is the one with the most round trips to save.
            // HDR too (#149): PresentHdr takes the token and answers early like
            // PresentFrame. It was left out by the merge that brought the two
            // paths together, not for a reason - and lost ~20% of the frame
            // rate to three fence waits and a lockstep round trip.
            defer_tail = warmup_done && h.feature != nullptr &&
                PresentModeActive(v) &&
                (fh.reserved & (FRAME_FLAG_BYPASS | FRAME_FLAG_SPLIT | FRAME_FLAG_WANT_PIXELS)) == 0;
            // This frame is being processed: remember what it will show, so a
            // stop or a closing recording frame knows which source it is.
            g_last_out_bypass = (fh.reserved & FRAME_FLAG_BYPASS) != 0 || h.feature == nullptr;
            const double t_up = PhaseNow();
            const bool try_nvofa = NvofaRequested() && !g_nvofa.failed && g_gray_mapped;
            // The stall reset is consumed further down, after this - so the
            // first fresh frame after a pause measured its flow against the
            // frame from before the pause, with the old flow as its hint, and
            // handed NR a motion field for the frame that resets anyway.
            const bool resets_here = fh.reset != 0 || (stall_pending && source_fresh);
            const bool nvofa_used = try_nvofa && RunNvofa(v, resets_here, defer_tail ? &upload_done : nullptr,
                                                          !source_fresh);
            if (try_nvofa && !nvofa_used) fh.reset = 1; // do not reuse history after backend failure
            const bool up_ok = nvofa_used || UploadMotionOnly(v, mv_ptr,
                                  (fh.reserved & FRAME_FLAG_MOTION_SMALL) != 0 && g_motion_w != 0,
                                  defer_tail ? &upload_done : nullptr);
            PhaseAdd(PH_UPLOAD, t_up);
            if (!up_ok || (defer_tail && upload_done == 0)) return 6;
        }
        else
        {
            if (phase_on) ++g_ph_fresh_sources;
            g_fg_source_fresh = true;
            g_fg_source_seconds = 0.0;
            const double t_up = PhaseNow();
            const bool up_ok = UploadVideoFrame(v, color_ptr, mv_ptr,
                                   (fh.reserved & FRAME_FLAG_MOTION_SMALL) != 0 && g_motion_w != 0);
            PhaseAdd(PH_UPLOAD, t_up);
            if (!up_ok) return 6;
        }
        if (!warmup_done)
        {
            // No feature (SAFE PASSTHROUGH): nothing to warm up - the raw
            // frame goes out as-is. Evaluating with a null handle would
            // fault inside NGX.
            if (h.feature == nullptr)
            {
                warmup_done = true;
            }
            else
            {
                const uint32_t warmup = (std::min)(240u, (std::max)(1u, g_video_options.warmup));
                for (uint32_t i = 0; i < warmup; ++i)
                {
                    if (!EvaluateVideo(v, i == 0 ? 1 : 0)) return 7;
                }
                warmup_done = true;
                Log("[pure] direct feature 18 confirmed after %u discarded warmup frames", warmup);
            }
        }
        const UINT previous_hdr_split = g_hdr_split;
        g_hdr_split = (fh.reserved & FRAME_FLAG_SPLIT) ?
            SplitXFromFlags(fh.reserved, v.upscale ? v.full_w : v.w) : UINT_MAX;
        const bool bypass = (fh.reserved & FRAME_FLAG_BYPASS) != 0 || h.feature == nullptr;
        // A switch between the neural result and the raw capture invalidates
        // FG's history ONCE. The bypass flag itself must not: it is true on
        // every frame of the mode, and resetting on it made the runtime
        // interpolate nothing at all on that path (#104).
        const bool fg_source_switch = (bypass != g_fg_source_bypass);
        // The stall reset is consumed HERE, where both histories read it, and
        // it is the only place it happens. The detector above only marks the
        // pause: clearing the flag there (as it did since R12) left every
        // reset dead while the log still claimed one (#130).
        const bool stall_reset = stall_pending && source_fresh;
        g_fg_reset = frame == 0 || fh.reset != 0 || fg_source_switch
                     || previous_hdr_split != g_hdr_split || stall_reset;
        g_fg_source_bypass = bypass;
        if (stall_reset)
        {
            fh.reset = 1;
            stall_pending = false;
            Log("[reset] capture resumed after %lu ms - NR and FG history reset",
                stall_gap_ms);
        }
        const bool still_frame = !source_fresh && !g_fg_reset && fh.reset == 0 &&
                                 fh.reserved == g_still_flags;
        if (!still_frame) g_still_evals = 0;
        if (source_fresh) g_since_fresh = 0;
        else if (g_since_fresh <= kDuplicateRun) ++g_since_fresh;
        const bool duplicate_in_motion = still_frame && g_since_fresh <= kDuplicateRun;
        g_still_flags = fh.reserved;
        const bool keep_result = !bypass && still_frame &&
                                 (duplicate_in_motion || g_still_evals >= kStillEvaluations);
        if (still_frame && !bypass && !keep_result) ++g_still_evals;
        if (bypass) StabForget();   // the input moves on while NR is off
        if (!bypass && !keep_result)
        {
            const double t_eval = PhaseNow();
            const bool ev_ok = EvaluateVideo(v, (frame == 0 || fh.reset != 0) ? 1 : 0,
                                             defer_tail ? &eval_done : nullptr);
            PhaseAdd(PH_EVAL, t_eval);
            if (!ev_ok) return 9;
            if (defer_tail && eval_done <= upload_done)
            { Log("[video] tail token order failed: upload=%llu eval=%llu", upload_done, eval_done); return 9; }
            if (phase_on && !defer_tail)
            {
                ++g_ph_evaluated;
                if (source_fresh) ++g_ph_fresh_evaluated;
            }
            if ((fh.reserved & FRAME_FLAG_SPLIT) != 0)
            {
                // In bypass the wipe is meaningless: both halves would be the
                // raw capture, so only on a processed frame.
                const UINT cw = v.upscale ? v.full_w : v.w;
                if (!SplitCompose(v, SplitXFromFlags(fh.reserved, cw))) return 9;
            }
        }
        if (PresentModeActive(v))
        {
            // The overlay shows the result; the client gets an empty OUT1 as
            // the "frame done" signal and never sees the pixels -- unless it
            // explicitly asked for this one frame (screenshot).
            const double t_pres = PhaseNow();
            // NR OFF: show the raw capture (v.color is already full-res) - the
            // NGX evaluate is skipped but the pipeline is alive (window, HUD).
            FollowCapturedWindow();
            ReassertPresentTopmost();
            FollowPanelDesktop();
            g_early_reply = {};
            if (defer_tail && !bypass && (fh.reserved & FRAME_FLAG_EARLY_REPLY) != 0)
            {
                g_early_reply.armed = true;
                g_early_reply.index = fh.index;
                g_early_reply.pts = fh.pts;
            }
            const bool pres_ok = bypass ? PresentBypass(v) : PresentFrame(v, defer_tail ? &present_done : nullptr);
            // Whether PresentFrame answered already (FRAME_FLAG_EARLY_REPLY):
            // Frame Generation answers from FgPresent once its list is queued.
            const bool replied = g_early_reply.sent;
            const bool reply_failed = g_early_reply.failed;
            g_early_reply = {};
            PhaseAdd(PH_PRESENT, t_pres);
            if (reply_failed) return 10;
            if (!pres_ok) return 9;
            if (defer_tail)
            {
                if (present_done <= eval_done)
                { Log("[video] tail token order failed: eval=%llu present=%llu", eval_done, present_done); return 9; }
                if (!keep_result) ++g_eval_count;
                if (phase_on && !keep_result)
                {
                    ++g_ph_evaluated;
                    if (source_fresh) ++g_ph_fresh_evaluated;
                }
            }
            // Pixels for the client (screenshot/recording) - in bypass mode
            // too: the recording needs exactly the frame that is on screen
            // (the raw capture).
            if ((fh.reserved & FRAME_FLAG_WANT_PIXELS) != 0)
            {
                bool dl_ok = false;
                if (bypass)
                    dl_ok = DownloadVideoFrame(v, output, v.color.tex,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                else
                    dl_ok = DownloadVideoFrame(v, output);
                if (!dl_ok) return 9;
                if (!DeliverPixels(output, fh.index, fh.pts)) return 10;
            }
            else if (!replied)
            {
                VideoResultHeader out = { OUT_MAGIC, fh.index, OUT_STATUS_OK | g_frame_status,
                                          0u, g_last_eval_result, fh.pts };
                if (!WriteExact(g_wire, &out, sizeof(out))) return 10;
            }
        }
        else
        {
            // No present window: the pixels go back to the client. In bypass
            // mode the raw capture (v.color) is the frame - the same choice
            // the present branch makes above; output would hold the stale
            // NGX result from the last processed frame.
            if (bypass)
            {
                if (!DownloadVideoFrame(v, output, v.color.tex,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
                    return 9;
            }
            else if (!DownloadVideoFrame(v, output)) return 9;
            if (!DeliverPixels(output, fh.index, fh.pts)) return 10;
        }
        PhaseAdd(PH_FRAME, t_frame);
        ProfileFrameResult(v, fh, source_fresh && !bypass, bypass ? "bypass" : "enhanced");
        if (phase_on) ++g_ph_processed;
        PhaseReport(bypass);
        if (frame < 3 || ((frame + 1) % 30) == 0)
            Log("[video] delivered frame %u%s", frame + 1, live ? " (live)" : "");
        ++frame;
        if (!live && frame >= vh.frame_count) break;
    }
    FlushProfileFrames();
    Log("[pure] complete: %u frames delivered, %u direct evaluations", frame, g_eval_count);
    if (GpuRecActive()) GpuRecStop();
    CleanupVideoNgx();
    CloseOut();
    CloseSharedInput();
    ClosePresent();
    CloseMotionScaler();
    CloseDda();
    CloseGray();
    SpoutBridgeShutdown();
    return 0;
}

// ---------------------------------------------------------------------------
// CleanupVideoNgx: release the NGX resources of video/live mode before exit.
// Without this the GPU resources (the D3D12 device, the NGX feature) are freed
// only when the process dies - a quick worker restart conflicts with the
// leftovers (exit 127 / a hang on frame 0). Called on a normal shutdown.
// ---------------------------------------------------------------------------
static void CleanupVideoNgx()
{
    if (g_submission_failed)
    {
        Log("[video] explicit GPU cleanup skipped after a fatal failure; "
            "process teardown owns the device");
        return;
    }
    CloseNvofa();
    CloseFgResources();
    // The cascade first, and unconditionally: passes 2..4 are features like
    // any other, and the line below used to say "feature released" while up
    // to three of them were still alive.
    ReleasePassFeatures();
    if (h.feature != nullptr)
    {
        SafeReleaseFeature(h.feature);
        h.feature = nullptr;
        Log("[video] feature released");
    }
    if (h.params != nullptr)
    {
        NVSDK_NGX_D3D12_DestroyParameters(h.params);
        h.params = nullptr;
    }
    if (h.ngx_inited)
    {
        NVSDK_NGX_D3D12_Shutdown1(h.dev);
        h.ngx_inited = false;
        Log("[video] NGX shutdown");
    }
}

// ---------------------------------------------------------------------------
// Serve mode: the real pipe server for a 32-bit game
// ---------------------------------------------------------------------------

static bool ReadFull(HANDLE pipe, void *buf, DWORD len)
{
    DWORD got = 0;
    return ReadFile(pipe, buf, len, &got, nullptr) && got == len;
}

static int Serve(DWORD game_pid)
{
    char name[128];
    sprintf_s(name, FEED_PIPE_FMT, static_cast<unsigned long>(game_pid));
    // The first instance of the name, local clients only: the name is
    // predictable (the game's pid), so a process that got there first must not
    // be the server a game talks to, and nothing off this machine may connect.
    HANDLE pipe = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                   PIPE_REJECT_REMOTE_CLIENTS,
                                   1, 1024, 1024, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) { Log("[host] CreateNamedPipe failed %lu", GetLastError()); return 1; }
    Log("[host] serving on %s", name);
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED)
    { Log("[host] ConnectNamedPipe failed %lu", GetLastError()); return 1; }

    FeedHello hello = {};
    if (!ReadFull(pipe, &hello, sizeof(hello)) || hello.magic != FEED_IPC_MAGIC)
    { Log("[host] bad hello"); return 1; }
    // The pid in the hello is the client's word; the pipe knows who is really
    // on the other end, and the command line says who it should be. Handles
    // are duplicated INTO that process below, so all three must agree.
    ULONG client_pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid != hello.pid ||
        hello.pid != game_pid)
    {
        Log("[host] hello from pid %u, pipe client %lu, expected %lu - refused",
            hello.pid, client_pid, static_cast<unsigned long>(game_pid));
        return 1;
    }
    FeedHelloAck ack = { FEED_IPC_MAGIC, FEED_IPC_VERSION };
    DWORD put = 0;
    WriteFile(pipe, &ack, sizeof(ack), &put, nullptr);
    Log("[host] game pid %u connected (protocol v%u)", hello.pid, hello.version);

    HANDLE hgame = OpenProcess(PROCESS_DUP_HANDLE, FALSE, hello.pid);
    if (hgame == nullptr) { Log("[host] OpenProcess failed %lu", GetLastError()); return 1; }

    // Shared fences live for the whole session.
    HANDLE hin = nullptr, hout = nullptr;
    h.dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void **>(&h.fence_in));
    h.dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void **>(&h.fence_out));
    if (h.fence_in == nullptr || h.fence_out == nullptr ||
        FAILED(h.dev->CreateSharedHandle(h.fence_in, nullptr, GENERIC_ALL, nullptr, &hin)) ||
        FAILED(h.dev->CreateSharedHandle(h.fence_out, nullptr, GENERIC_ALL, nullptr, &hout)))
    { Log("[host] shared fence creation failed"); return 1; }

    HANDLE game_in = nullptr, game_out = nullptr;
    DuplicateHandle(GetCurrentProcess(), hin, hgame, &game_in, 0, FALSE, DUPLICATE_SAME_ACCESS);
    DuplicateHandle(GetCurrentProcess(), hout, hgame, &game_out, 0, FALSE, DUPLICATE_SAME_ACCESS);

    int flags_active = 0;
    bool transport_only = false;
    float mvsx = 1.0f, mvsy = 1.0f;
    // The DLSS 5 add-on arms its NGX hooks ~150 ms after NGX init; the first create must
    // not race that (a 15 ms miss latched STANDBY in Blacklist), so hold it briefly.
    UINT64 hold_until = GetTickCount64() + 800;
    UINT64 evaluated  = 0;
    bool   warm_done  = false;
    int    build_fails = 0;

    for (;;)
    {
        // Peek the next message type by size: Build (big) vs FrameMsg (small).
        // The pipe is byte-mode from a single writer, so read the smaller header
        // first and decide -- FeedFrameMsg and FeedBuild share no prefix, so the
        // client precedes every message with a 1-byte tag instead.
        //
        // A plain blocking ReadFile here starves the message pump whenever the
        // game stops feeding frames -- paused, loading, a menu. Poll instead, so
        // the thread's queue keeps draining. (It once kept a visible host window
        // and its ReShade overlay responsive; both are gone.)
        BYTE tag = 0;
        bool tag_read = false;
        for (;;)
        {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) break;   // pipe broken
            if (avail > 0) { tag_read = ReadFull(pipe, &tag, 1); break; }
            PumpMessages();
            Sleep(8);
        }
        if (!tag_read) { Log("[host] pipe closed by the game"); break; }

        if (tag == 'B')
        {
            FeedBuild b = {};
            if (!ReadFull(pipe, &b, sizeof(b))) break;
            Log("[host] build: %ux%u color=%u output=%u hdr=%d inverted=%d", b.width, b.height,
                b.color_fmt, b.output_fmt, b.hdr, b.depth_inverted);

            // Tear down the old set.
            SafeReleaseFeature(h.feature);
            h.feature = nullptr;
            for (int i = 0; i < FEED_SLOTS; ++i)
                if (h.tex[i] != nullptr) { h.tex[i]->Release(); h.tex[i] = nullptr; }

            // Open the game's textures (duplicate the handles out of the game).
            bool ok = true;
            for (int i = 0; i < FEED_SLOTS && ok; ++i)
            {
                HANDLE local = nullptr;
                if (!DuplicateHandle(hgame, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(b.tex[i])),
                                     GetCurrentProcess(), &local, 0, FALSE, DUPLICATE_SAME_ACCESS))
                { Log("[host] DuplicateHandle(tex %d) failed %lu", i, GetLastError()); ok = false; break; }
                HRESULT hr = h.dev->OpenSharedHandle(local, __uuidof(ID3D12Resource),
                                                     reinterpret_cast<void **>(&h.tex[i]));
                CloseHandle(local);
                if (FAILED(hr)) { Log("[host] OpenSharedHandle(tex %d) failed 0x%08X", i, hr); ok = false; }
            }
            // The build's size is the client's word too, and the copy box and
            // the NGX subrects are sized from it: every full-size slot must be
            // at least that large (the motion vectors are low-res by design).
            if (ok && (b.width < 64 || b.height < 64 || b.width > 7680 || b.height > 4320))
            { Log("[host] build refused: %ux%u is outside 64..7680x4320", b.width, b.height); ok = false; }
            for (int i = 0; i < FEED_SLOTS && ok; ++i)
            {
                if (i == FEED_MV) continue;
                const D3D12_RESOURCE_DESC d = h.tex[i]->GetDesc();
                if (d.Width < b.width || d.Height < b.height)
                {
                    Log("[host] build refused: slot %d is %llux%u, smaller than %ux%u", i,
                        static_cast<unsigned long long>(d.Width), d.Height, b.width, b.height);
                    ok = false;
                }
            }

            NVSDK_NGX_Result rf = NVSDK_NGX_Result_Fail;
            if (ok)
            {
                h.width = b.width; h.height = b.height;
                h.color_fmt  = static_cast<DXGI_FORMAT>(b.color_fmt);
                h.output_fmt = static_cast<DXGI_FORMAT>(b.output_fmt);
                mvsx = b.mv_scale_x; mvsy = b.mv_scale_y;
                transport_only = b.transport != 0;
                flags_active = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
                if (b.depth_inverted) flags_active |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
                if (b.hdr)            flags_active |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
                if (b.flags_override >= 0) flags_active = b.flags_override;

                if (transport_only)
                {
                    rf = static_cast<NVSDK_NGX_Result>(1);   // no NGX in the loop at all
                    Log("[host] transport-only mode: Color will be copied to Output, no evaluate");
                }
                else
                {
                    const UINT64 now = GetTickCount64();
                    if (now < hold_until) Sleep(static_cast<DWORD>(hold_until - now));  // hook-arming grace
                    ok = CreateFeature(b.width, b.height, flags_active, &rf);
                    hold_until = GetTickCount64() + 1000;   // next create not before +1 s

                    if (ok) build_fails = 0;
                    else if (++build_fails >= 2 && ReinitNgx())
                    {
                        Log("[host] retrying the create after an NGX reinit");
                        ok = CreateFeature(b.width, b.height, flags_active, &rf);
                        if (ok) build_fails = 0;
                    }
                }
            }

            evaluated = 0;
            warm_done = transport_only;   // no warm-up without NGX

            FeedBuildAck back = {};
            back.ok         = ok ? 1 : 0;
            back.ngx_result = static_cast<uint32_t>(rf);
            back.fence_in   = reinterpret_cast<uint64_t>(game_in);
            back.fence_out  = reinterpret_cast<uint64_t>(game_out);
            WriteFile(pipe, &back, sizeof(back), &put, nullptr);
        }
        else if (tag == 'F')
        {
            FeedFrameMsg fm = {};
            if (!ReadFull(pipe, &fm, sizeof(fm))) break;
            if (h.feature == nullptr && !transport_only) { h.fence_out->Signal(fm.n); continue; }

            if (!WaitFenceValue(h.fence_in, fm.n, 2000,
                                "input-fence", false))
            { Log("[host] frame %llu: in-fence never arrived", (unsigned long long)fm.n); h.fence_out->Signal(fm.n); continue; }
            h.queue->Wait(h.fence_in, fm.n);   // belt and braces on the GPU timeline

            bool done = false;
            if (transport_only)
            {
                if (BeginCommands())
                {
                    // Deliberately copy only the LEFT half: a split screen in the game is
                    // unambiguous visual proof that the host's output reaches the screen.
                    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
                    src.pResource = h.tex[FEED_COLOR];
                    src.Type      = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dst.pResource = h.tex[FEED_OUTPUT];
                    dst.Type      = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box = { 0, 0, 0, h.width / 2, h.height, 1 };
                    h.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                    done = EndCommands() != 0;
                }
            }
            else
                done = Evaluate(h.tex[FEED_COLOR], h.tex[FEED_OUTPUT], h.tex[FEED_DEPTH], h.tex[FEED_MV],
                                h.width, h.height, fm.reset ? 1 : 0, mvsx, mvsy);

            if (g_submission_failed) return 1;
            if (done)
            {
                h.queue->Signal(h.fence_out, fm.n);
                // One warm-up re-create per build: the DLSS 5 add-on misses the very first
                // create (STANDBY latch) when its hooks armed a moment too late.
                if (!warm_done && ++evaluated >= 180)
                {
                    warm_done = true;
                    Log("[host] warm-up: re-creating the feature once");
                    if (!WaitFenceValue(h.fence, h.fence_value, 2000,
                                        "serve-recreate"))
                        return 1;
                    NVSDK_NGX_Handle *old = h.feature;
                    h.feature = nullptr;
                    NVSDK_NGX_Result rr = NVSDK_NGX_Result_Fail;
                    if (CreateFeature(h.width, h.height, flags_active, &rr)) SafeReleaseFeature(old);
                    else { h.feature = old; Log("[host] keeping the previous feature"); }
                }
            }
            else
                h.fence_out->Signal(fm.n);     // CPU-signal so the game never hangs on us

            if (fm.n <= 3 || (fm.n % 1800) == 0)
                Log("[host] frame %llu evaluated", (unsigned long long)fm.n);
            PumpMessages();
        }
        else
        {
            Log("[host] unknown tag 0x%02X", tag);
            break;
        }
    }
    // Normal exit: release the NGX resources, otherwise a quick worker restart
    // conflicts with the leftovers (exit 127 / a hang on frame 0). The Spout2
    // sender goes the same way - a DX11 device and a 4K shared texture.
    CleanupVideoNgx();
    SpoutBridgeShutdown();
    return 0;
}

// ---------------------------------------------------------------------------

int main(int argc, char **argv)
{
    // Per-monitor DPI awareness BEFORE any window exists. Without it, on a
    // 125% desktop a window asked for as 3840x2160 is created 4800x2700
    // physical and the overlay is stretched (measured: GetWindowRect returned
    // 4800x2700 while the screen is 3840x2160).
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll"))
    {
        typedef BOOL(WINAPI * PFN_SetDpiCtx)(HANDLE);
        auto set_ctx = reinterpret_cast<PFN_SetDpiCtx>(
            GetProcAddress(u32, "SetProcessDpiAwarenessContext"));
        if (set_ctx == nullptr || !set_ctx(reinterpret_cast<HANDLE>(-4)))  // PER_MONITOR_AWARE_V2
            SetProcessDPIAware();
    }

    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], "--video") == 0 || strcmp(argv[i], "--live") == 0) g_video_mode = true;

    GetModuleFileNameA(nullptr, g_log_path, MAX_PATH);
    if (char *s = strrchr(g_log_path, '\\'))
        strcpy_s(s + 1, MAX_PATH - (s + 1 - g_log_path), "dlss5-feed-host.log");
    if (!g_video_mode) { FILE *f = nullptr; if (fopen_s(&f, g_log_path, "w") == 0 && f) fclose(f); }

    Log("dlss5-feed-host64 (built %s %s)", __DATE__, __TIME__);

    bool  test = false, video = false;
    DWORD pid = 0;
    for (int i = 1; i < argc; ++i)
    {
        if      (strcmp(argv[i], "--test") == 0) test = true;
        else if (strcmp(argv[i], "--video") == 0) video = true;
        else if (strcmp(argv[i], "--live") == 0) { video = true; g_live_force = true; }
        else if (strcmp(argv[i], "--hide") == 0) {}   // accepted: it hid a host window that is gone
        else pid = static_cast<DWORD>(strtoul(argv[i], nullptr, 10));
    }
    if (!test && !video && pid == 0)
    {
        Log("usage: nvngx.dll --test | --video | --live | <game pid>");
        return 1;
    }

    if (!InitDisguise()) return 1;
    if (!InitNgx()) { Log("[host] NGX unavailable"); return 1; }
    SpoutBridgeInit(h.dev);

    if (test) return RunTest();
    if (video)
    {
        const int code = RunVideo();
        // A recording still open here means RunVideo left on an error. Close
        // the file while the device answers; after a GPU failure the copies
        // can never be proven complete, and the fragments already on disk
        // (fragmented MP4) are what the recording keeps.
        if (GpuRecActive() && !g_submission_failed) GpuRecStop();
        return code;
    }
    return Serve(pid);
}
