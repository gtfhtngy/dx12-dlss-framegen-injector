// SN_DLSSG - real NVIDIA DLSS Frame Generation (via Streamline / sl.dlss_g) injector, D3D12.
// Proxy for winmm.dll. Written for Scarlet Nexus (UE4, D3D12) - separate from the DLAA/DLSS-SR project.
// v18: also supports UE5 D3D12 games next to UE4 (see README 'v18'); UE4 behaviour is unchanged with the default cfg.
// v21: c2p monitor (diagnostic + switch if the locked ClipToPrevClip never moves) - camera 'swimming / rubber-band' suspicion.
// v20: dynamic resolution fix - FG now uses the real view rect (viewport on the depth buffer) instead of the whole buffer (stale L-shaped band at the bottom/right edge).
// v19: UE5 game log showed vel=0 forever (no R16G16 velocity target found) -> FG never started. Now: velocity-less fallback (camera-only motion vectors) + render-target census in the log.
//
// What it does:
//   1. Loads sl.interposer.dll (+ plugins next to it) and calls slInit BEFORE the game creates its D3D12 device.
//   2. Inline-hooks D3D12CreateDevice / CreateDXGIFactory* and redirects them to the Streamline interposer,
//      so Streamline sees the device/factory/swap chain (automatic hooking mode).
//   3. Finds the UE4 depth + velocity buffers and the view uniform buffer (camera matrices) exactly like the DLAA project,
//      converts velocity -> pixel motion vectors with a small compute shader and tags depth / MVs (and optionally a
//      HUD-less copy of the back buffer) every frame, sets Streamline common constants, Reflex/PCL markers and
//      DLSS-G options (mode on, numFramesToGenerate = mult-1).
// NOT verified on hardware by the author of this file - see README for the staged bring-up (stage=1,2,3).
#define SN_VERSION "1.1.9"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcommon.h>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <tuple>
#include <vector>
#include <string>
#include <unordered_map>
#include <map>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <type_traits>
#include <memory>

#include "MinHook.h"
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>

// ------------------------------------------------------------------ winmm forwarding (same as FG v5)
#include "logic.h"      // v27: pure helpers (presets, fps cap, hudless decision, anti-cheat names, zip ...)
#include "camcore.h"    // v27: pure view-buffer scan core (also used by tests/replay_viewbuf.cpp)
#include "winmm_stubs.inc"
extern "C" { void* g_fwd[WINMM_EXPORT_COUNT]; }
static HMODULE g_realWinmm = nullptr;
static void LoadRealWinmm() {
    if (g_realWinmm) return;
    wchar_t p[MAX_PATH]; GetSystemDirectoryW(p, MAX_PATH); wcscat(p, L"\\winmm.dll");
    g_realWinmm = LoadLibraryW(p);
    if (!g_realWinmm) return;
    for (int i = 0; i < WINMM_EXPORT_COUNT; i++) g_fwd[i] = (void*)GetProcAddress(g_realWinmm, g_fwdNames[i]);
}

// ------------------------------------------------------------------ MSVC-ABI struct returns (mingw passes the hidden pointer in a different order)
template <class T> static T VRet(void* obj, int idx) {
    typedef T* (STDMETHODCALLTYPE* F)(void*, T*);
    T out; memset(&out, 0, sizeof out);
    ((F)(*(void***)obj)[idx])(obj, &out);
    return out;
}
static D3D12_RESOURCE_DESC ResDesc(ID3D12Resource* r) { return VRet<D3D12_RESOURCE_DESC>(r, 10); }
static D3D12_COMMAND_QUEUE_DESC QDesc(ID3D12CommandQueue* q) { return VRet<D3D12_COMMAND_QUEUE_DESC>(q, 18); }
static D3D12_CPU_DESCRIPTOR_HANDLE CpuStart(ID3D12DescriptorHeap* h) { return VRet<D3D12_CPU_DESCRIPTOR_HANDLE>(h, 9); }
static D3D12_GPU_DESCRIPTOR_HANDLE GpuStart(ID3D12DescriptorHeap* h) { return VRet<D3D12_GPU_DESCRIPTOR_HANDLE>(h, 10); }

#include "config.inc"   // v27: Cfg struct, Log, key names, LoadCfg

static LONG CALLBACK DiagVEH(PEXCEPTION_POINTERS ep) {
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (!g_cfg.log) return EXCEPTION_CONTINUE_SEARCH;
    if (c == 0xC0000005 || c == 0xC000001D || c == 0xC0000094 || c == 0xC00000FD || c == 0xC0000409) {
        static std::atomic<int> n{0};
        if (n.fetch_add(1) < 8) {
            void* a = ep->ExceptionRecord->ExceptionAddress; HMODULE m = nullptr; char name[MAX_PATH] = "?";
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m);
            if (m) GetModuleFileNameA(m, name, MAX_PATH);
            Log("first-chance exception 0x%08X at %p (%s +0x%llX) tid=%u  [informational: the game/OS may handle this itself, e.g. while shutting down - NOT necessarily a crash]", (unsigned)c, a, name, (unsigned long long)((BYTE*)a - (BYTE*)m), (unsigned)GetCurrentThreadId());
            void* st[24]; USHORT nf = CaptureStackBackTrace(0, 24, st, nullptr);
            for (USHORT i = 0; i < nf; i++) {
                HMODULE sm = nullptr; char sn[MAX_PATH] = "?";
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)st[i], &sm);
                if (sm) GetModuleFileNameA(sm, sn, MAX_PATH);
                const char* b = strrchr(sn, '\\');
                Log("  #%02u %p %s+0x%llX", (unsigned)i, st[i], b ? b + 1 : sn, (unsigned long long)((BYTE*)st[i] - (BYTE*)sm));
            }
            LogFlush();
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void* Patch(void** vt, int idx, void* hk) {
    DWORD old; VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    void* o = vt[idx]; vt[idx] = hk; VirtualProtect(&vt[idx], sizeof(void*), old, &old); return o;
}
// per-vtable original lookup (a proxy class and a native class may have different vtables)
struct VHook { std::unordered_map<void**, void*> orig; std::mutex mx; };
static bool HookVt(VHook& h, void** vt, int idx, void* hk) {
    std::lock_guard<std::mutex> lk(h.mx);
    if (h.orig.count(vt)) return false;
    void* o_ = Patch(vt, idx, hk); h.orig[vt] = o_; return true;
}
static void* OrigOf(VHook& h, void* obj) {
    std::lock_guard<std::mutex> lk(h.mx);
    auto it = h.orig.find(*(void***)obj); return it != h.orig.end() ? it->second : nullptr;
}

// ------------------------------------------------------------------ Streamline loading
using F_slInit = sl::Result(*)(const sl::Preferences&, uint64_t);
using F_slShutdown = sl::Result(*)();
using F_slIsFeatureSupported = sl::Result(*)(sl::Feature, const sl::AdapterInfo&);
using F_slGetFeatureFunction = sl::Result(*)(sl::Feature, const char*, void*&);
using F_slGetNewFrameToken = sl::Result(*)(sl::FrameToken*&, const uint32_t*);
using F_slSetConstants = sl::Result(*)(const sl::Constants&, const sl::FrameToken&, const sl::ViewportHandle&);
using F_slSetTagForFrame = sl::Result(*)(const sl::FrameToken&, const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);
using F_slSetTag = sl::Result(*)(const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);
using F_slGetNativeInterface = sl::Result(*)(void*, void**);
using F_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using F_CreateDXGIFactory = HRESULT(WINAPI*)(REFIID, void**);
using F_CreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);

static HMODULE g_sl = nullptr;
static F_slInit p_slInit; static F_slShutdown p_slShutdown; static F_slIsFeatureSupported p_slIsFeatureSupported;
static F_slGetFeatureFunction p_slGetFeatureFunction; static F_slGetNewFrameToken p_slGetNewFrameToken;
static F_slSetConstants p_slSetConstants; static F_slSetTagForFrame p_slSetTagForFrame; static F_slSetTag p_slSetTag;
static F_slGetNativeInterface p_slGetNativeInterface;
static F_D3D12CreateDevice pSL_D3D12CreateDevice; static F_CreateDXGIFactory pSL_CreateDXGIFactory, pSL_CreateDXGIFactory1; static F_CreateDXGIFactory2 pSL_CreateDXGIFactory2;
static PFun_slDLSSGSetOptions* p_DLSSGSetOptions; static PFun_slDLSSGGetState* p_DLSSGGetState;
static PFun_slPCLSetMarker* p_PCLSetMarker; static PFun_slReflexSetOptions* p_ReflexSetOptions; 
static bool g_slInitOk = false, g_slRuntimeOk = false, g_useFrameTags = false;

static const char* SlStr(sl::Result r) {
    switch (r) {
    case sl::Result::eOk: return "eOk"; case sl::Result::eErrorIO: return "eErrorIO"; case sl::Result::eErrorDriverOutOfDate: return "eErrorDriverOutOfDate";
    case sl::Result::eErrorOSOutOfDate: return "eErrorOSOutOfDate"; case sl::Result::eErrorOSDisabledHWS: return "eErrorOSDisabledHWS(enable Hardware-accelerated GPU scheduling!)";
    case sl::Result::eErrorDeviceNotCreated: return "eErrorDeviceNotCreated"; case sl::Result::eErrorNoSupportedAdapterFound: return "eErrorNoSupportedAdapterFound";
    case sl::Result::eErrorAdapterNotSupported: return "eErrorAdapterNotSupported"; case sl::Result::eErrorNoPlugins: return "eErrorNoPlugins";
    case sl::Result::eErrorVulkanAPI: return "eErrorVulkanAPI"; case sl::Result::eErrorDXGIAPI: return "eErrorDXGIAPI"; case sl::Result::eErrorD3DAPI: return "eErrorD3DAPI";
    case sl::Result::eErrorNRDAPI: return "eErrorNRDAPI"; case sl::Result::eErrorNVAPI: return "eErrorNVAPI"; case sl::Result::eErrorReflexAPI: return "eErrorReflexAPI";
    case sl::Result::eErrorNGXFailed: return "eErrorNGXFailed"; case sl::Result::eErrorJSONParsing: return "eErrorJSONParsing";
    case sl::Result::eErrorMissingProxy: return "eErrorMissingProxy"; case sl::Result::eErrorMissingResourceState: return "eErrorMissingResourceState";
    case sl::Result::eErrorInvalidIntegration: return "eErrorInvalidIntegration"; case sl::Result::eErrorMissingInputParameter: return "eErrorMissingInputParameter";
    case sl::Result::eErrorNotInitialized: return "eErrorNotInitialized"; case sl::Result::eErrorComputeFailed: return "eErrorComputeFailed";
    case sl::Result::eErrorInitNotCalled: return "eErrorInitNotCalled"; case sl::Result::eErrorExceptionHandler: return "eErrorExceptionHandler";
    case sl::Result::eErrorInvalidParameter: return "eErrorInvalidParameter"; case sl::Result::eErrorMissingConstants: return "eErrorMissingConstants";
    case sl::Result::eErrorDuplicatedConstants: return "eErrorDuplicatedConstants"; case sl::Result::eErrorMissingOrInvalidAPI: return "eErrorMissingOrInvalidAPI";
    case sl::Result::eErrorCommonConstantsMissing: return "eErrorCommonConstantsMissing"; case sl::Result::eErrorUnsupportedInterface: return "eErrorUnsupportedInterface";
    case sl::Result::eErrorFeatureMissing: return "eErrorFeatureMissing"; case sl::Result::eErrorFeatureNotSupported: return "eErrorFeatureNotSupported";
    case sl::Result::eErrorFeatureMissingHooks: return "eErrorFeatureMissingHooks"; case sl::Result::eErrorFeatureFailedToLoad: return "eErrorFeatureFailedToLoad";
    case sl::Result::eErrorFeatureWrongPriority: return "eErrorFeatureWrongPriority"; case sl::Result::eErrorFeatureMissingDependency: return "eErrorFeatureMissingDependency";
    case sl::Result::eErrorFeatureManagerInvalidState: return "eErrorFeatureManagerInvalidState"; case sl::Result::eErrorInvalidState: return "eErrorInvalidState";
    case sl::Result::eWarnOutOfVRAM: return "eWarnOutOfVRAM";
    default: return "(other, see sl_result.h)"; }
}
static void SlLogCb(sl::LogType t, const char* msg) { Log("[SL %d] %s", (int)t, msg ? msg : "(null)"); }

static bool FileExists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static HINSTANCE g_hSelf = nullptr;
static std::atomic<bool> g_compatBlocked{false};   // v25: Streamline says DLSS-G is not supported on this system -> no useless per-frame work
#include "cfgsave.inc"   // v25: write menu changes back into SN_DLSSG_cfg.txt
#include "diag.inc"      // v25: compatibility checklist + debug report

static bool InitStreamline() {
    if (g_cfg.slDir.empty()) g_cfg.slDir = g_dir;
    // v25: cheap pre-flight (GPU vendor, files, OS, HAGS). A PC without an NVIDIA GPU can never run DLSS-G: do not even load Streamline (no risk for AMD / Intel users).
    DiagPreflight();
    if (!DiagHasNvidia()) { Log("no NVIDIA GPU found -> Streamline is not loaded, the game runs unmodified"); return false; }
    LogW((L"Streamline dir: " + g_cfg.slDir).c_str());
    const wchar_t* need[] = { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll" };
    bool all = true;
    for (auto n : need) { bool ok = FileExists(g_cfg.slDir + L"\\" + n); all &= ok; LogW((std::wstring(L"  ") + n + (ok ? L": found" : L": MISSING")).c_str()); }
    if (!FileExists(g_cfg.slDir + L"\\sl.interposer.dll")) { Log("sl.interposer.dll not found -> frame generation disabled (game runs normally)"); DiagFatal("files", "Streamline files", "sl.interposer.dll was not found in " + Narrow(g_cfg.slDir.c_str()), "Copy the Streamline DLLs (README > Installation) next to the game exe or set sldir=."); return false; }
    if (!all) Log("WARNING: some Streamline files are missing, DLSS-G will not load");
    g_sl = LoadLibraryExW((g_cfg.slDir + L"\\sl.interposer.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_sl) { DWORD le = GetLastError(); Log("LoadLibrary sl.interposer.dll failed err=%u", (unsigned)le); DiagFatal("sl_load", "Loading sl.interposer.dll", Fmt("LoadLibrary failed, Windows error %u", (unsigned)le), Win32Hint(le)); return false; }
    auto gp = [&](const char* n) { return (void*)GetProcAddress(g_sl, n); };
    p_slInit = (F_slInit)gp("slInit"); p_slShutdown = (F_slShutdown)gp("slShutdown"); p_slIsFeatureSupported = (F_slIsFeatureSupported)gp("slIsFeatureSupported");
    p_slGetFeatureFunction = (F_slGetFeatureFunction)gp("slGetFeatureFunction"); p_slGetNewFrameToken = (F_slGetNewFrameToken)gp("slGetNewFrameToken");
    p_slSetConstants = (F_slSetConstants)gp("slSetConstants"); p_slSetTagForFrame = (F_slSetTagForFrame)gp("slSetTagForFrame"); p_slSetTag = (F_slSetTag)gp("slSetTag");
    p_slGetNativeInterface = (F_slGetNativeInterface)gp("slGetNativeInterface");
    pSL_D3D12CreateDevice = (F_D3D12CreateDevice)gp("D3D12CreateDevice"); pSL_CreateDXGIFactory = (F_CreateDXGIFactory)gp("CreateDXGIFactory");
    pSL_CreateDXGIFactory1 = (F_CreateDXGIFactory)gp("CreateDXGIFactory1"); pSL_CreateDXGIFactory2 = (F_CreateDXGIFactory2)gp("CreateDXGIFactory2");
    Log("SL exports: slInit=%p slGetFeatureFunction=%p slGetNewFrameToken=%p slSetConstants=%p slSetTagForFrame=%p slSetTag=%p native=%p | D3D12CreateDevice=%p Factory1=%p Factory2=%p",
        (void*)p_slInit, (void*)p_slGetFeatureFunction, (void*)p_slGetNewFrameToken, (void*)p_slSetConstants, (void*)p_slSetTagForFrame, (void*)p_slSetTag, (void*)p_slGetNativeInterface,
        (void*)pSL_D3D12CreateDevice, (void*)pSL_CreateDXGIFactory1, (void*)pSL_CreateDXGIFactory2);
    if (!p_slInit || !p_slGetFeatureFunction || !p_slGetNewFrameToken || !p_slSetConstants || !(p_slSetTagForFrame || p_slSetTag) || !pSL_D3D12CreateDevice || !pSL_CreateDXGIFactory1) {
        Log("interposer is missing required exports (wrong/old Streamline version?)");
        DiagFatal("sl_exports", "sl.interposer.dll exports", "the interposer does not export the functions this injector needs (slInit, slGetFeatureFunction, slSetConstants, slSetTag/slSetTagForFrame, D3D12CreateDevice, CreateDXGIFactory1)", "Wrong or too old Streamline version: use the 2.x production files (tested: 2.14.1) - or this is a development/other build of the interposer.");
        return false; }
    g_useFrameTags = (p_slSetTagForFrame != nullptr);

    sl::Preferences pref{};
    pref.showConsole = g_cfg.showConsole != 0;
    pref.logLevel = (g_cfg.log >= 2) ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;   // verbose SL logging = thousands of lines/second -> stutter + huge files
    static const wchar_t* paths[1]; paths[0] = g_cfg.slDir.c_str();
    pref.pathsToPlugins = paths; pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = g_cfg.log ? g_dir.c_str() : nullptr;
    pref.logMessageCallback = &SlLogCb;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | (g_useFrameTags ? sl::PreferenceFlags::eUseFrameBasedResourceTagging : (sl::PreferenceFlags)0);
    static sl::Feature feats[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
    pref.featuresToLoad = feats; pref.numFeaturesToLoad = 3;
    pref.engine = sl::EngineType::eUnreal; pref.engineVersion = "4.26";
    pref.projectId = "5f0c8c2e-7a39-4b1e-9d6a-2c1b8e4f7d30";
    pref.renderAPI = sl::RenderAPI::eD3D12;
    sl::Result r = p_slInit(pref, sl::kSDKVersion);
    Log("slInit -> %d %s (frame tags: %d)", (int)r, SlStr(r), (int)g_useFrameTags);
    g_slInitOk = (r == sl::Result::eOk);
    if (g_slInitOk) DiagSet("sl_init", DS_OK, "Streamline initialised (slInit)", Fmt("slInit -> eOk, frame tags: %d", (int)g_useFrameTags));
    else DiagFatal("sl_init", "Streamline initialisation (slInit)", Fmt("slInit returned %d = %s", (int)r, SlStr(r)), SlFixText(r));
    return g_slInitOk;
}

// ------------------------------------------------------------------ resource tracking (ported from the DLAA project)
static std::atomic<UINT> g_autoW{0}, g_autoH{0};   // v18: swap chain size, used by renderw=0 (auto) to recognise the internal-resolution buffers
static bool IsInternal(UINT w, UINT h) {
    if (g_cfg.renderW > 0) return abs((int)w - g_cfg.renderW) <= g_cfg.tol && abs((int)h - g_cfg.renderH) <= g_cfg.tol;   // fixed resolution (UE4 default, unchanged)
    // AUTO (v18): same aspect as the swap chain, from 1/4x to 2x of its size (TSR / DLSS-style screen percentage 25%..200%)
    if (w < 320 || h < 180) return false;
    UINT sw = g_autoW.load(std::memory_order_relaxed), sh = g_autoH.load(std::memory_order_relaxed);
    double asp = (double)w / (double)h;
    if (!sw || !sh) return asp > 1.2 && asp < 3.8;                  // swap chain not known yet: any plausible screen aspect
    if (w * 4 < sw || w > sw * 2) return false;
    return fabs(asp - (double)sw / (double)sh) < 0.03;
}
struct ResMeta { ID3D12Resource* res = nullptr; UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE; std::atomic<int> useClear{0}, useSetRT{0}, useCopySrc{0}, useCopyDst{0}, useSRV{0}; int score = 0; bool held = false; bool cand = false; };
static std::unordered_map<void*, ResMeta> g_res;
static std::unordered_map<SIZE_T, void*> g_rtvToRes, g_dsvToRes;
static std::shared_mutex g_resMx; static std::mutex g_stateMx;
// 1.1.0 (hookfast): lock-free pre-filter for g_res. g_res holds only the few depth/velocity candidates, but the hooks below (resource barriers, render-target binds,
// clears, copies) run thousands of times per frame on every worker thread and used to take g_resMx + do a hash lookup for EACH of them. Add() is called under the
// exclusive lock when an entry is inserted, Rebuild() when entries are dropped (PruneRes): a pointer that is in g_res is never reported as "not maybe".
static SnPtrFilter g_resFilter;
static inline bool ResMaybe(const void* p) { return g_resFilter.Maybe(p); }
// 1.1.0 (hookprof): optional CPU-time meter for the injector's own hook code (measured AFTER the game's original function returned, so it is only our cost)
static inline long long NowNs();
struct HookProf { std::atomic<long long> ns{ 0 }, calls{ 0 }; };
static HookProf g_hp[6]; static const char* const kHpName[6] = { "barrier", "omsetrt", "clear", "copydesc", "createview", "copytex" };
struct HpScope { int id; long long t0; explicit HpScope(int i) : id(i), t0(g_cfg.hookProf ? NowNs() : 0) {} ~HpScope() { if (t0) { g_hp[id].ns.fetch_add(NowNs() - t0, std::memory_order_relaxed); g_hp[id].calls.fetch_add(1, std::memory_order_relaxed); } } };
static std::atomic<bool> g_censusOn{ true };   // 1.1.0: the resource census (diagnostic, global mutex) is switched off after frame 3000 when hookfast=1
static UINT g_rtvInc = 0, g_dsvInc = 0;
static ID3D12Device* g_device = nullptr;
static ID3D12CommandQueue* g_queue = nullptr;          // the game's direct queue (the one the swap chain was created with)
static std::atomic<int> g_frame{0};
static std::atomic<int> g_effW{0}, g_effH{0};   // real size of the pinned depth/velocity buffers (0 = not known yet -> cfg renderw/renderh)
static std::atomic<int> g_viewW{0}, g_viewH{0};   // v20: real view rect (top-left, <= pinned buffer size) the game renders into; 0 = unknown -> whole buffer
static inline int EffW() { int vv = g_viewW.load(); if (vv && g_cfg.viewRect) return vv; int v = g_effW.load(); if (v) return v; if (g_cfg.renderW > 0) return g_cfg.renderW; UINT a = g_autoW.load(); return a ? (int)a : 1920; }
static inline int EffH() { int vv = g_viewH.load(); if (vv && g_cfg.viewRect) return vv; int v = g_effH.load(); if (v) return v; if (g_cfg.renderH > 0) return g_cfg.renderH; UINT a = g_autoH.load(); return a ? (int)a : 1080; }
static ID3D12Resource* g_pinVel = nullptr; static ID3D12Resource* g_pinDepth = nullptr;
static ID3D12Resource* g_dummyVel = nullptr; static UINT g_dummyW = 0, g_dummyH = 0;   // v19: all-zero R16G16_UNORM 'no velocity anywhere' texture (owned by us, never in g_res)
static std::atomic<bool> g_forceReset{false};   // next DLSS-G frame is sent with reset=true (pins changed, hitch, MV buffers re-created)
// 1.1.2: is a pinned game resource still alive FOR THE GAME? We hold one reference of our own (RegisterRes); when that is the only one left, the game has destroyed the
// buffer (level change / loading screen / resolution change) and its memory may already be re-used by other resources (UE5 pools + aliases render targets).
// Reading it from the MV compute pass then reads foreign memory in a foreign layout = GPU page fault / hang = driver reset or a blue screen.
// Up to 1.1.1 this was only noticed every 30 frames (PruneRes); during a loading screen (200-500 ms per frame) that is SECONDS of GPU work on dead memory.
// Checked every frame now (two atomic operations). Our own dummy velocity buffer has exactly one reference (ours) by design -> always 'alive'.
static inline bool PinAlive(ID3D12Resource* r) {
    if (!r) return false;
    if (r == g_dummyVel) return true;
    r->AddRef(); ULONG c = r->Release();
    return c > 1;
}

static inline bool IsVelFmt(DXGI_FORMAT f) { return f == DXGI_FORMAT_R16G16_UNORM || f == DXGI_FORMAT_R16G16_TYPELESS || (g_cfg.velFmt && (int)f == g_cfg.velFmt); }   // v18: some UE5 RHI paths create the velocity target typeless (we always view it as R16G16_UNORM)
// v29: a pin (velocity / depth) is later viewed through CreateShaderResourceView (MV pass) as a single-sample, single-slice Texture2D mip 0..0.
// A resource that cannot be viewed that way (DENY_SHADER_RESOURCE, MSAA, array / cube, mip chain) would give a garbage descriptor -> GPU page fault in the MV compute shader.
static bool PinDescOk(const D3D12_RESOURCE_DESC& d, const char** why) {
    const char* w = nullptr;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) w = "not a Texture2D";
    else if (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) w = "DENY_SHADER_RESOURCE";
    else if (d.SampleDesc.Count != 1) w = "multisampled";
    else if (d.DepthOrArraySize != 1) w = "array / cube (DepthOrArraySize != 1)";
    else if (d.MipLevels != 1) w = "MipLevels != 1";
    if (why) *why = w; return w == nullptr;
}
// v19: census of render-target / UAV textures at the internal resolution that are NOT depth and NOT accepted as velocity: tells us what format the game's velocity target really has
struct CensusKey { int fmt; UINT w, h; int flags; bool operator<(const CensusKey& o) const { if (fmt != o.fmt) return fmt < o.fmt; if (w != o.w) return w < o.w; if (h != o.h) return h < o.h; return flags < o.flags; } };
static std::map<CensusKey, int> g_census; static std::mutex g_censusMx;
static void CensusNote(const D3D12_RESOURCE_DESC& d) { std::lock_guard<std::mutex> lk(g_censusMx); if (g_census.size() < 80 || g_census.count({ (int)d.Format, (UINT)d.Width, d.Height, (int)d.Flags })) g_census[{ (int)d.Format, (UINT)d.Width, d.Height, (int)d.Flags }]++; }
static void CensusLog(const char* why) {
    std::lock_guard<std::mutex> lk(g_censusMx); Log("census[%s]: non-depth RT/UAV textures at the internal resolution (DXGI format number, size, resource flags 1=RT 4=UAV, how many views created):", why);
    for (auto& kv : g_census) Log("  census: fmt=%d %ux%u flags=0x%X x%d", kv.first.fmt, kv.first.w, kv.first.h, kv.first.flags, kv.second);
    if (g_census.empty()) Log("  census: (none)");
}
static void RegisterRes(ID3D12Resource* res) {
    if (!res) return;
    D3D12_RESOURCE_DESC d = ResDesc(res);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    bool depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    bool cand = IsInternal((UINT)d.Width, d.Height) && (depth || IsVelFmt(d.Format)) && PinDescOk(d, nullptr);   // v29: unviewable resources are never pin candidates
    if (g_censusOn.load(std::memory_order_relaxed) && !cand && !depth && (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) && IsInternal((UINT)d.Width, d.Height)) CensusNote(d);
    if (!cand) { if (g_cfg.hookFast && !ResMaybe(res)) return; std::shared_lock<std::shared_mutex> sl(g_resMx); if (!g_res.count((void*)res)) return; }   // loading creates thousands of RTV/DSV/SRVs: no exclusive lock for those
    std::lock_guard<std::shared_mutex> lk(g_resMx);
    auto& m = g_res[(void*)res]; g_resFilter.Add((void*)res);
    m.res = res; m.w = (UINT)d.Width; m.h = d.Height; m.fmt = d.Format; m.flags = d.Flags; m.cand = cand;
    if (cand && !m.held) { res->AddRef(); m.held = true; }   // keep alive: we keep raw pointers across frames
}
static inline void NoteUseLocked(void* p, int kind) {   // caller holds g_resMx (shared is enough: atomic counters)
    if (!p || (g_cfg.hookFast && !ResMaybe(p))) return;
    auto it = g_res.find(p); if (it == g_res.end()) return;
    if (kind == 0) it->second.useClear++; else if (kind == 1) it->second.useSetRT++; else if (kind == 2) it->second.useCopySrc++; else if (kind == 3) it->second.useCopyDst++; else it->second.useSRV++;
}
static void NoteUse(void* p, int kind) {   // hot path (every render-target bind / clear / copy on every worker thread): 1.1.0: no lock at all unless the pointer may be a tracked candidate
    if (!p) return;
    if (g_cfg.hookFast && !ResMaybe(p)) return;
    std::shared_lock<std::shared_mutex> lk(g_resMx);
    NoteUseLocked(p, kind);
}
static void* LookupRTV(D3D12_CPU_DESCRIPTOR_HANDLE h) { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_rtvToRes.find(h.ptr); return it != g_rtvToRes.end() ? it->second : nullptr; }
// 1.1.0 (hookfast) helpers: ONE shared lock instead of one per lookup, and exclusive locks only when a descriptor mapping really changes
static void NoteRtvUse(D3D12_CPU_DESCRIPTOR_HANDLE h, int kind) { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_rtvToRes.find(h.ptr); if (it != g_rtvToRes.end()) NoteUseLocked(it->second, kind); }
static void NoteDsvUse(D3D12_CPU_DESCRIPTOR_HANDLE h, int kind) { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_dsvToRes.find(h.ptr); if (it != g_dsvToRes.end()) NoteUseLocked(it->second, kind); }
static void SetDescMap(std::unordered_map<SIZE_T, void*>& m, SIZE_T key, void* val) {
    { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = m.find(key); if (it != m.end() && it->second == val) return; }   // same view re-created in the same slot: nothing to write
    std::lock_guard<std::shared_mutex> lk(g_resMx); m[key] = val;
}
static void CopyDescMap(std::unordered_map<SIZE_T, void*>& m, UINT num, SIZE_T dst, SIZE_T src, UINT inc) {   // CopyDescriptorsSimple: look up under the shared lock, write (rarely) under the exclusive one
    for (UINT base = 0; base < num; base += 32) {
        UINT n = std::min<UINT>(32u, num - base); SIZE_T dk[32]; void* dv[32]; UINT k = 0;
        { std::shared_lock<std::shared_mutex> lk(g_resMx);
          for (UINT i = 0; i < n; i++) { SIZE_T off = (SIZE_T)(base + i) * inc; auto it = m.find(src + off); if (it == m.end()) continue; auto dt = m.find(dst + off); if (dt != m.end() && dt->second == it->second) continue; dk[k] = dst + off; dv[k] = it->second; k++; } }
        if (k) { std::lock_guard<std::shared_mutex> lk(g_resMx); for (UINT j = 0; j < k; j++) m[dk[j]] = dv[j]; }
    }
}

// ---- barrier state tracking (last StateAfter for candidate resources)
using PFN_ResBarrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
static PFN_ResBarrier oResBarrier = nullptr;
struct SubSt { UINT st[2] = { 0, 0 }; bool known[2] = { false, false }; };
static std::unordered_map<void*, SubSt> g_state;
static void STDMETHODCALLTYPE hkResBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    oResBarrier(cl, n, b);
    if (!b || !n) return;   // 1.1.1
    HpScope hp(0);
    if (g_cfg.hookFast) { bool any = false; for (UINT i = 0; i < n; i++) if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && ResMaybe(b[i].Transition.pResource)) { any = true; break; } if (!any) return; }   // 1.1.0: no tracked resource involved -> no lock, no lookup
    std::shared_lock<std::shared_mutex> lk(g_resMx);     // thousands of barriers per frame on many threads: shared lock, exclusive only for the (rare) candidate
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        void* r = b[i].Transition.pResource; UINT sub = b[i].Transition.Subresource;
        if (sub != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && sub > 1) continue;
        auto it = g_res.find(r); if (it == g_res.end() || !it->second.cand) continue;
        std::lock_guard<std::mutex> sl(g_stateMx);
        auto& ss = g_state[r]; UINT st = (UINT)b[i].Transition.StateAfter;
        if (sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) { ss.st[0] = ss.st[1] = st; ss.known[0] = ss.known[1] = true; }
        else { ss.st[sub] = st; ss.known[sub] = true; }
    }
}
static bool GetSubState(void* r, UINT sub, UINT* st) { std::lock_guard<std::mutex> lk(g_stateMx); auto it = g_state.find(r); if (it == g_state.end() || !it->second.known[sub]) return false; *st = it->second.st[sub]; return true; }

// ---- camera / jitter from the UE4 view uniform buffer (upload heap buffers are mapped once and kept)
struct BufInfo { UINT64 size = 0; ID3D12Resource* res = nullptr; BYTE* map = nullptr; std::atomic<int> lastUse{0}; UINT64 seq = 0; };
static std::map<UINT64, BufInfo> g_bufs; static std::shared_mutex g_bufMx;
#include "camtracker.h"   // step 5: ALL camera tracker state (camFrame, locked, camMx, vtcNoAA, c2p, jitter, scan/monitor/cut/hold state) is one object; bodies below between the SN_EXTRACT markers
static CamTracker g_cam;   // v20: g_cam.jitN* = jitter in NDC*0.5 (scaled by the CURRENT view size in BuildConstants, dynamic resolution changes it every frame); v24: g_cam.camRescan = 1: camera lost for a while: relaxed checks + scanning even though the offsets were locked before
// The registry keeps one reference to every upload buffer (>=64 KB) so the mapped pointer stays valid.
// v13 never let go of them: after a long session the 4096-entry cap was full of buffers the game had destroyed long ago,
// NEW constant-buffer pages were no longer registered -> the view buffer was "not found" -> frame generation flapped on/off (stutter + ghosting).
// Now: a buffer whose only remaining reference is ours is dead for the game -> unmap + release it.   (caller holds g_bufMx exclusively)
static UINT64 g_bufBytes = 0; static DWORD g_lastPrune = 0; static int g_regSincePrune = 0; static long g_prunedTotal = 0;
static UINT64 g_pruneCursor = 0;
// v24: the last Release() of a big upload buffer frees real VRAM/system memory: 6-10 ms EACH on the render thread (log: "buffer prune 69.4 / 62.8 / 51.7 ms" in the first minute of Silent Hill Townfall,
// while the registry lock was held and every camera probe of every worker thread had to wait). Dead buffers are now handed to a low-priority worker thread (Unmap + Release there).
static std::mutex g_deadMx; static std::vector<ID3D12Resource*> g_deadQ; static HANDLE g_deadEv = nullptr; static bool g_deadThr = false;
static std::atomic<long> g_evicted{0}, g_regSkipped{0}; static UINT64 g_regSeq = 0;
static DWORD WINAPI DeadBufThread(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_deadEv, INFINITE);
        for (;;) {
            ID3D12Resource* r = nullptr;
            { std::lock_guard<std::mutex> lk(g_deadMx); if (g_deadQ.empty()) break; r = g_deadQ.back(); g_deadQ.pop_back(); }
            try { r->Unmap(0, nullptr); r->Release(); } catch (...) {}
        }
    }
    return 0;
}
static void QueueDeadBuf(ID3D12Resource* r) {   // caller holds g_bufMx; takes only g_deadMx
    if (!r) return;
    { std::lock_guard<std::mutex> lk(g_deadMx);
      if (!g_deadThr) {
          g_deadEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
          HANDLE th = g_deadEv ? CreateThread(nullptr, 0, DeadBufThread, nullptr, 0, nullptr) : nullptr;
          if (th) { SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(th); g_deadThr = true; }
      }
      if (g_deadThr) { g_deadQ.push_back(r); SetEvent(g_deadEv); return; } }
    r->Unmap(0, nullptr); r->Release();   // no worker thread available: old behaviour
}
// v23: releasing a dead upload buffer frees real GPU/VRAM memory (up to ~4 us .. 1 ms each). v22 released ALL dead ones in one go on the render thread ("buffer prune 8.8 ms",
// pruned 1965-3280 buffers at once = visible hitch every ~2600 frames in the Code Vein log). Now a call releases at most maxRelease buffers and continues where it stopped.
static void PruneBuffersLocked(int maxRelease = 0x7fffffff) {
    int rel = 0; auto it = g_bufs.lower_bound(g_pruneCursor); size_t left = g_bufs.size();
    while (left-- > 0) {
        if (it == g_bufs.end()) it = g_bufs.begin();
        if (it == g_bufs.end()) break;
        ID3D12Resource* r = it->second.res; r->AddRef(); ULONG c = r->Release();
        if (c <= 1) { g_bufBytes -= std::min<UINT64>(g_bufBytes, it->second.size); QueueDeadBuf(r); it = g_bufs.erase(it); g_prunedTotal++; if (++rel >= maxRelease) break; } else ++it;
    }
    g_pruneCursor = (it == g_bufs.end()) ? 0 : it->first;
    g_lastPrune = GetTickCount(); g_regSincePrune = 0;
}
static void EvictLruLocked(UINT64 needBytes, size_t needCount);
static void RegisterUploadBuf(ID3D12Resource* r) {
    if (!r) return;
    D3D12_RESOURCE_DESC d = ResDesc(r); if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || d.Width < 65536) return;
    if (d.Width > std::min<UINT64>((UINT64)g_cfg.bufMaxMB * (1ull << 20) / 4, 16ull << 20)) return;   // a camera/constant-buffer page is never this big; these are texture-streaming / mesh staging buffers (v24: hard cap 16 MB, was 48 MB: three of those filled the whole registry)
    D3D12_HEAP_PROPERTIES hp; D3D12_HEAP_FLAGS hf; if (FAILED(r->GetHeapProperties(&hp, &hf)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD) return;
    std::unique_lock<std::shared_mutex> lk(g_bufMx);
    // while the game streams/loads it creates and destroys lots of big upload buffers. Every one we hold keeps its memory alive -> prune by TIME and BYTES, not by frame count
    // (frames are rare during loading screens, so the v14 "every 120 frames" prune could let hundreds of MB of dead staging memory pile up)
    DWORD now = GetTickCount();
    if (g_bufBytes > (UINT64)g_cfg.bufMaxMB * (1ull << 20) || (++g_regSincePrune >= 64 && now - g_lastPrune > 250) || g_bufs.size() >= 6000) PruneBuffersLocked((g_bufBytes > (UINT64)g_cfg.bufMaxMB * (1ull << 20) || g_bufs.size() >= 6000) ? 0x7fffffff : 32);
    // v24: v23 simply REFUSED new buffers while the registry was over its byte cap. A level load (2.4 s hitch at frame 5165 in the Townfall log) fills the registry with live staging buffers the game
    // keeps, the NEW constant-buffer pages (= the view buffer) were then never registered -> "FG not ready: camOk=0 (age 2131)" for the rest of the session. Now the least recently used buffers are dropped instead.
    { UINT64 cap = (UINT64)g_cfg.bufMaxMB * (1ull << 20);
      if (g_bufBytes + d.Width > cap || g_bufs.size() >= 12000) EvictLruLocked((g_bufBytes + d.Width > cap ? g_bufBytes + d.Width - cap : 0) + cap / 4, g_bufs.size() >= 12000 ? 256 : 0);   // free 25% extra so the next registrations do not sort the registry again
      if (g_bufBytes + d.Width > cap || g_bufs.size() >= 12000) { long sk = ++g_regSkipped; if (sk <= 5 || (sk % 500) == 0) Log("upload-buffer registry full (%llu MB, %zu buffers) - could not register a %llu KB buffer (skipped total %ld)", (unsigned long long)(g_bufBytes >> 20), g_bufs.size(), (unsigned long long)(d.Width >> 10), sk); return; } }
    void* ptr = nullptr; if (FAILED(r->Map(0, nullptr, &ptr)) || !ptr) return;
    r->AddRef();
    auto& e = g_bufs[r->GetGPUVirtualAddress()];
    e.size = d.Width; e.res = r; e.map = (BYTE*)ptr; e.lastUse.store(g_frame.load()); e.seq = ++g_regSeq; g_bufBytes += d.Width;
}
static std::atomic<long> g_cbvCalls{0}, g_cbvMiss{0};   // ProbeView statistics (split from the camera state in step 5: they are NOT tracker state)
// DumpViewBuf: file I/O, stays in the host (the tracker calls it through CamEnv::dumpViewBuf)
static void DumpViewBuf(const float* p, int avail, UINT64 off, const char* why) {
    static int nd = 0, lastFr = -100000; int fr = g_frame.load();
    if (nd >= 4 || fr < 300 || fr - lastFr < 300) return;
    nd++; lastFr = fr;
    FILE* f = _wfopen((g_dir + L"\\SN_DLSSG_viewbuf.txt").c_str(), L"a"); if (!f) return;
    fprintf(f, "=== dump %d frame %d bufoffset %llu floats %d (%s) ===\n", nd, fr, (unsigned long long)off, avail, why);
    for (int i = 0; i + 4 <= avail; i += 4) fprintf(f, "%4d: %.8g %.8g %.8g %.8g\n", i, p[i], p[i + 1], p[i + 2], p[i + 3]);
    fclose(f); Log("cam-scan: wrote view-buffer dump %d to SN_DLSSG_viewbuf.txt (move/rotate the camera a bit before the next one)", nd);
}
static const CamEnv& CamHostEnv() { static const CamEnv e = [] { CamEnv x; x.cfg = &g_cfg; x.frame = &g_frame; x.effW = EffW; x.effH = EffH; x.log = Log; x.dumpViewBuf = DumpViewBuf; return x; }(); return e; }
// SN_EXTRACT_BEGIN camera   (tests/camera_seq/extract_camera_code.py cuts this region out; keep the markers when editing)
// Step 5: the 1.1.7 camera tracker, MOVED (not rewritten) into CamTracker::Parse and its helpers. State = members of CamTracker (src/camtracker.h); host globals are reached only
// through `env` (config, g_frame, EffW/EffH, Log, DumpViewBuf); what used to be written to the host (g_forceReset, g_cfg offsets, CfgSetInt) is reported in CamParseResult.
// Pure helpers (no state) stay free functions. The host applies the result right after the call (CamHostApply).
static bool Inv4d(const double* m, double* out) {
    double a[4][8]; for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { a[r][c] = m[r * 4 + c]; a[r][4 + c] = (r == c) ? 1.0 : 0.0; }
    for (int i = 0; i < 4; i++) {
        int piv = i; for (int r = i + 1; r < 4; r++) if (fabs(a[r][i]) > fabs(a[piv][i])) piv = r;
        if (fabs(a[piv][i]) < 1e-30) return false;
        if (piv != i) for (int c = 0; c < 8; c++) std::swap(a[i][c], a[piv][c]);
        double d = 1.0 / a[i][i]; for (int c = 0; c < 8; c++) a[i][c] *= d;
        for (int r = 0; r < 4; r++) if (r != i) { double f = a[r][i]; if (f != 0.0) for (int c = 0; c < 8; c++) a[r][c] -= f * a[i][c]; }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) out[r * 4 + c] = a[r][4 + c];
    return true;
}
static bool C2pInvertible(const float* c) {   // 1.1.4: |det| must be sane - a singular / degenerate matrix cannot be inverted for sl::Constants::prevClipToClip
    for (int i = 0; i < 16; i++) if (!std::isfinite(c[i])) return false;
    double m[16], out[16]; for (int i = 0; i < 16; i++) m[i] = (double)c[i];
    if (!Inv4d(m, out)) return false;
    for (int i = 0; i < 16; i++) if (!std::isfinite(out[i]) || fabs(out[i]) > 1e6) return false;
    return true;
}
static bool C2pPlausible(const float* c) {
    for (int i = 0; i < 16; i++) if (!std::isfinite(c[i])) return false;
    // 1.1.6: the 1.1.5 rule "any entry deviates > 1.0 from identity = garbage" also threw away REAL matrices in narrow-FOV (telephoto) cutscenes (m0=11.4 m5=20.3: a small camera move gives translation entries of 1..300).
    // Now the matrix is judged by its effect: reproject a grid of screen points at several depths (what the MV shader does) - a real matrix moves them by less than half a screen.
    if (!(fabsf(c[0] - 1.f) <= 0.5f && fabsf(c[5] - 1.f) <= 0.5f && fabsf(c[10] - 1.f) <= 0.5f && fabsf(c[15] - 1.f) <= 0.5f)) return false;
    if (!CamC2pReprojOk(c)) return false;
    return C2pInvertible(c);   // 1.1.4
}
static double C2pDev(const float* m) { double d = 0.0; for (int i = 0; i < 16; i++) { double e = fabs((double)m[i] - ((i % 5) == 0 ? 1.0 : 0.0)); if (!(e == e)) return 1e9; if (e > d) d = e; } return d; }
bool CamTracker::IsProj(const CamEnv& env, const float* m, bool loose) const { return CamIsProj(m, loose, (float)env.effW() / (float)env.effH()); }   // v27: pure part lives in camcore.h
// Auto-detect: find ViewToClip (jittered) + ViewToClipNoAA (+16..64 floats later) + ClipToPrevClip (identity-like) in a UE4 view uniform buffer
void CamTracker::Scan(const CamEnv& env, CamParseResult& R, const float* p, int avail, uint64_t bufOff) {   // = ScanViewBuffer
    const Cfg& cfg = *env.cfg; int fr = env.frame->load();
    // (step 6: the v16 per-frame scan budget is gone - its check had sat inside a // comment since v16, so it never ran. Probes are capped upstream: TrackCamera, 24 per frame / 96 while the camera is lost)
    scanRuns++;
    int ji = -1, nj = -1;
    { long ps = 0; CamFindPair(p, avail, &ji, &nj, &ps); projSeen += ps; }   // v27: pure core in camcore.h
    if (ji < 0) {
        unsigned h = 2166136261u; int cnt = 0; char line[900]; int len = 0; line[0] = 0;
        for (int i = 0; i + 16 <= avail; i += 4) if (IsProj(env, p + i, true)) { cnt++; h = (h ^ (unsigned)i) * 16777619u; if (len < 760) len += snprintf(line + len, sizeof line - len, " [%d: m0=%.4f m5=%.4f m8=%.5f m9=%.5f m10=%.3f m11=%.1f m14=%.3f]", i, p[i], p[i + 5], p[i + 8], p[i + 9], p[i + 10], p[i + 11], p[i + 14]); }
        int jc = 0; for (int i = 0; i + 16 <= avail; i += 4) if (IsProj(env, p + i, true) && (p[i + 8] != 0.f || p[i + 9] != 0.f)) jc++;
        if (jc >= 2) env.dumpViewBuf(p, avail, bufOff, "2+ jittered projections, no NoAA pair");
        if (cnt > 0 && lim.nlog < 25) { bool dup = false; for (int q = 0; q < lim.nseen; q++) if (lim.seen[q] == h) dup = true; if (!dup) { if (lim.nseen < 16) lim.seen[lim.nseen++] = h; lim.nlog++; env.log("cam-scan: no jittered/NoAA pair, but %d projection-like matrices (buffer offset %llu, avail %d floats):%s", cnt, (unsigned long long)bufOff, avail, line); } }
        return;
    }
    // v18: collect up to 4 identity-like matrices after ViewToClipNoAA (UE5 has more matrices in front of / behind ClipToPrevClip); c2pidx picks one (default: the first = UE4 behaviour)
    int k = -1; { int cand[4]; int nc = CamCollectC2P(p, avail, nj, cand);   // v21: always collect all 4 (the monitor below needs every candidate)
      if (!lim.listed && nc > 0) { lim.listed = true; char l[700]; int ln = 0; l[0] = 0;
        for (int i = 0; i < nc && ln < 600; i++) { const float* c = p + cand[i]; ln += snprintf(l + ln, sizeof l - ln, " #%d@%d[diag %.4f %.4f %.4f %.4f | z-row xy %.5f %.5f | trans xy %.5f %.5f]", i, cand[i], c[0], c[5], c[10], c[15], c[8], c[9], c[12], c[13]); }
        env.log("cam-scan: identity-like matrices after ViewToClipNoAA:%s  -> c2pidx=%d", l, cfg.c2pIdx); }
      for (int i = 0; i < nc; i++) c2pCand[i] = cand[i]; c2pCandN = nc;
      if (cfg.c2pIdx < nc) k = cand[cfg.c2pIdx]; }
    if (k < 0) { env.dumpViewBuf(p, avail, bufOff, "pair found, no ClipToPrevClip"); if (lim.scanN++ < 10) env.log("cam-scan: projection pair at floats %d/%d (buffer offset %llu, avail %d floats, m0=%.4f m5=%.4f aspect=%.4f) but no identity-like ClipToPrevClip found after it", ji, nj, (unsigned long long)bufOff, avail, p[ji], p[ji + 5], p[ji + 5] / p[ji]); return; }
    if (ji == li && nj == lj && k == lk) hits++; else { li = ji; lj = nj; lk = k; hits = 1; if (lim.scanN++ < 20) env.log("cam-scan: candidate projoff=%d noaaoff=%d mvoff=%d (jitter=%.5f,%.5f aspect=%.4f c2p diag=%.5f %.5f %.5f %.5f)", ji, nj, k, p[ji + 8], p[ji + 9], p[ji + 5] / p[ji], p[k], p[k + 5], p[k + 10], p[k + 15]); }
    if (hits >= 5 && !SnScanMayLock(camFrame.load(), fr, camRescan.load() != 0, 90)) {   // 1.1.7: the current offsets still deliver the camera -> this is some other buffer, do NOT lock / save it
        if (lim.scanIgnoredN++ < 5) env.log("cam-scan: candidate projoff=%d noaaoff=%d mvoff=%d ignored - the current offsets (proj=%d noaa=%d mv=%d) still deliver the camera (age %d)", ji, nj, k, off.proj, off.noaa, off.mv, fr - camFrame.load());
        R.events.Add(CAMEV_CAND_IGNORED, fr, ji, k);
        hits = 0; return; }   // ignored: only the counter restarts (li/lj/lk stay)
    if (hits >= 5) {
        off.proj = ji; off.noaa = nj; off.mv = k; locked = 1; R.offsetsChanged = true; R.offsets = off; if (cfg.autoLearn) R.persist |= (CAMP_PROJOFF | CAMP_NOAAOFF | CAMP_MVOFF);
        li = lj = lk = -1; hits = 0;   // step 6 (behaviour change, was carried over until 1.1.7): a later re-scan must see its candidate 5x again before it locks (hits_cleared_on_lock)
        if (camRescan.exchange(0)) { env.log("camera re-scan: view buffer found again at projoff=%d noaaoff=%d mvoff=%d", ji, nj, k); R.events.Add(CAMEV_RESCAN_FOUND, fr, 0, 0); }
        env.log("cam-scan: LOCKED projoff=%d noaaoff=%d mvoff=%d  -> saved to SN_DLSSG_cfg.txt automatically (autolearn=1) so the next start skips the scan", ji, nj, k);
        R.events.Add(CAMEV_LOCKED, fr, ji, k);
    }
}

// ---- "legacy" UE4 view-buffer layout (CODE VEIN 1; found from the raw dumps): no ClipToPrevClip / ViewToClipNoAA in the buffer.
//   float index: 16 WorldToClip(jittered) | 96 ViewToClip(jittered) | 252 PrevViewProj(prev jitter) | 456 TemporalAAJitter(cur xy, prev xy) | 472 ViewSizeAndInvSize
//   ClipToPrevClip (no-AA) is built here: C = inverse(WorldToClip_noAA) * PrevViewProj_noAA   (row-vector convention like UE)
bool CamTracker::TryLegacy(const CamEnv& env, const float* p, int availF) {   // = TryLegacyLayout
    const Cfg& cfg = *env.cfg;
    if (availF < 480) return false;
    const float* a = p + 96;
    if (!IsProj(env, a, false)) return false;
    if (fabsf(p[456] - a[8]) > 1e-7f || fabsf(p[457] - a[9]) > 1e-7f) return false;                 // TemporalAAJitter must match the projection
    if (!(p[472] >= 320.f && p[473] >= 200.f) || fabsf(p[472] / p[473] - a[5] / a[0]) > 0.05f) return false;   // ViewSizeAndInvSize consistent with the projection aspect
    if (fabsf(p[458]) > 0.02f || fabsf(p[459]) > 0.02f || !std::isfinite(p[458]) || !std::isfinite(p[459])) return false;
    for (int i = 0; i < 16; i++) if (!std::isfinite(p[16 + i]) || !std::isfinite(p[252 + i])) return false;
    // main camera vs. dummy identity view (UI / default view): identity rotation + zero pre-view translation
    static const float kRot[16] = { 0,0,1,0, 1,0,0,0, 0,1,0,0, 0,0,0,1 };
    bool dummy = !memcmp(p + 32, kRot, sizeof kRot) && !memcmp(p, p + 16, 64);
    int fr = env.frame->load();
    if (!dummy) lastRealViewFrame = fr; else if (fr - lastRealViewFrame < 120) return true;   // a real view was seen recently: ignore the dummy view (return true = handled)
    double W[16], Wp[16], Wi[16], C[16];
    double jx = p[456], jy = p[457], pjx = p[458], pjy = p[459];
    for (int i = 0; i < 16; i++) { W[i] = p[16 + i]; Wp[i] = p[252 + i]; }
    for (int r = 0; r < 4; r++) { W[r * 4 + 0] -= W[r * 4 + 3] * jx; W[r * 4 + 1] -= W[r * 4 + 3] * jy; Wp[r * 4 + 0] -= Wp[r * 4 + 3] * pjx; Wp[r * 4 + 1] -= Wp[r * 4 + 3] * pjy; }
    if (!Inv4d(W, Wi)) return true;
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { double v = 0; for (int k = 0; k < 4; k++) v += Wi[r * 4 + k] * Wp[k * 4 + c]; C[r * 4 + c] = v; }
    float c2pM[16], vtc[16]; for (int i = 0; i < 16; i++) { c2pM[i] = (float)C[i]; if (!std::isfinite(c2pM[i]) || fabsf(c2pM[i]) > 1e6f) return true; }
    memcpy(vtc, a, sizeof vtc); vtc[8] = 0.f; vtc[9] = 0.f;   // ViewToClipNoAA = ViewToClip without the jitter
    { std::lock_guard<std::mutex> lk2(camMx);
      memcpy(vtcNoAA, vtc, sizeof vtcNoAA); memcpy(c2p, c2pM, sizeof c2p);
      jitPX = a[8] * 0.5f * (float)env.effW() * (float)cfg.jitSX; jitPY = -a[9] * 0.5f * (float)env.effH() * (float)cfg.jitSY; jitNX = a[8] * 0.5f * (float)cfg.jitSX; jitNY = -a[9] * 0.5f * (float)cfg.jitSY;
      camFrame = fr; }
    if (lastJitFrame < fr) lastJitFrame = fr;
    if (lim.legacyN++ < 8) env.log("camera(legacy layout): frame=%d %s jitter px=(%.4f,%.4f) m0=%.5f m5=%.5f near=%.3f viewsize=%.0fx%.0f c2p diag=%.5f %.5f %.5f %.5f", fr, dummy ? "DUMMY-identity-view" : "main-view", jitPX, jitPY, a[0], a[5], a[14], p[472], p[473], c2pM[0], c2pM[5], c2pM[10], c2pM[15]);
    return true;
}
// ---- v21: c2p monitor. The scan locks onto an identity-like matrix while the camera is still (menu / first frames) - at that moment ALL candidates look identical, so the
// choice is a guess. If the chosen matrix is not the real ClipToPrevClip (e.g. a constant placeholder), frame generation gets zero camera motion for the static scenery and the
// generated frames show the world NOT following the camera (judder / rubber-band / swimming = "the camera does things it should not"). The monitor measures, per candidate,
// how far it is from identity while the game runs. The DLL itself only READS these matrices (it has no way to move the camera).
// v23: a real ClipToPrevClip is ~identity (diagonal ~1) for any sane camera move. The Silent Hill Townfall (UE5) log showed the USED candidate (#0@256, an identity placeholder in the
// menu) turn into a CONSTANT diag(0.136,0.136,0.136,1) matrix in the game -> every motion vector was a zoom towards the screen centre (warped picture around the middle, the rest zeroed by the v22 MV guard).
bool CamTracker::IsBanned(const CamEnv& env, int offF) const { int fr = env.frame->load(); for (int i = 0; i < c2pBannedN && i < 8; i++) if (c2pBanned[i] == offF && fr - c2pBanFrame[i] < 1800) return true; return false; }   // 1.1.6: 1800 frames
void CamTracker::Monitor(const CamEnv& env, CamParseResult& R, const float* p, int availF, int fr) {   // = C2pMonitor
    const Cfg& cfg = *env.cfg;
    if (!locked.load(std::memory_order_relaxed) || c2pCandN <= 0 || fr == c2pLastFrame) return;
    c2pLastFrame = fr;
    if (c2pStFrames == 0) c2pWinStart = fr;
    for (int i = 0; i < c2pCandN && i < 4; i++) {
        int o = c2pCand[i]; if (o < 0 || o + 16 > availF) continue;
        double d = C2pDev(p + o); if (d > 1e-6) c2pSt[i].active++; c2pSt[i].sumDev += d; if (d > c2pSt[i].maxDev) c2pSt[i].maxDev = d; if (d < c2pSt[i].minDev) c2pSt[i].minDev = d; if (!C2pPlausible(p + o)) c2pSt[i].bad++;
    }
    if (++c2pStFrames < ((c2pSwitches == 0 && fr < 1500) ? 120 : 300)) return;   // v24: first verdict after 120 frames (at the 10 fps start of Townfall 300 frames = 25 s with a dead ClipToPrevClip)
    int used = -1; for (int i = 0; i < c2pCandN && i < 4; i++) if (c2pCand[i] == off.mv) used = i;
    if (lim.monN++ < 60) {
        char l[600]; int ln = 0; l[0] = 0;
        for (int i = 0; i < c2pCandN && i < 4; i++) ln += snprintf(l + ln, sizeof l - ln, " #%d@%d active=%d/%d maxdev=%.6f avgdev=%.6f bad=%d%s |", i, c2pCand[i], c2pSt[i].active, c2pStFrames, c2pSt[i].maxDev, c2pSt[i].sumDev / c2pStFrames, c2pSt[i].bad, i == used ? " (USED)" : "");
        env.log("c2p-monitor (frames %d..%d):%s  [a real ClipToPrevClip is exactly identity only while the camera stands still]", c2pWinStart, fr, l);
    }
    if (cfg.c2pAuto && used >= 0 && c2pSwitches < 6) {   // v23: switch when the used matrix is DEAD (never moves) or INVALID (constant non-identity / mostly implausible) and another candidate looks like a real ClipToPrevClip
        const int F = c2pStFrames; const C2pStat& u = c2pSt[used];
        auto isConst = [&](const C2pStat& c) { return c.active * 10 >= F * 9 && (c.maxDev - c.minDev) < 1e-3 && c.minDev > 0.02; };
        bool usedInvalid = u.bad * 2 >= F || isConst(u), usedDead = u.maxDev < 1e-7;
        if (usedInvalid && !IsBanned(env, off.mv)) {   // 1.1.6: temporary ban (1800 frames) instead of "never again"; the slot is reused / refreshed
            int slot = -1; for (int i = 0; i < c2pBannedN && i < 8; i++) if (c2pBanned[i] == off.mv) slot = i;
            if (slot < 0) slot = (c2pBannedN < 8) ? c2pBannedN++ : 0;
            c2pBanned[slot] = off.mv; c2pBanFrame[slot] = fr; env.log("c2p-monitor: float %d is INVALID - not selected for the next 1800 frames", off.mv); R.events.Add(CAMEV_C2P_BANNED, fr, off.mv, 0); }
        if (usedInvalid || usedDead) {
            int best = -1;
            for (int i = 0; i < c2pCandN && i < 4; i++) { if (i == used) continue; const C2pStat& c = c2pSt[i];
                bool ok = !IsBanned(env, c2pCand[i]) && c.bad * 10 <= F && !isConst(c) && c.active >= 5 && c.maxDev > 4e-3 ;   // 1.1.6: (1.1.4/1.1.5 also required maxdev <= 6 or avgdev <= 4 - that rejected real telephoto matrices; "bad" is now reprojection based) 1.1.4: fast camera / cut scenes give a few huge frames (max 14..48) but a small average - those windows were rejected for 15000 frames   // 4e-3 >> TAA jitter ~7e-4; > 6.0 = garbage
                if (ok && (best < 0 || c.active > c2pSt[best].active)) best = i; }
            if (best >= 0) {
                env.log("c2p-monitor: SWITCH ClipToPrevClip from float %d (%s) to float %d (active %d/%d maxdev %.5f) - frame generation history is reset", off.mv, usedInvalid ? "INVALID: constant / implausible matrix" : "never moved", c2pCand[best], c2pSt[best].active, F, c2pSt[best].maxDev);
                const int mvBefore = off.mv;
                off.mv = c2pCand[best]; R.forceReset = true; c2pSwitches++; R.offsetsChanged = true; R.offsets = off; if (cfg.autoLearn) R.persist |= CAMP_MVOFF;
                R.events.Add(CAMEV_SWITCHED, fr, mvBefore, off.mv); }
            else if (usedInvalid) { if (lim.monNoUsableN++ < 6) env.log("c2p-monitor: the USED ClipToPrevClip (float %d) is invalid and no other candidate looks usable - implausible frames are sent as identity (camera-only motion off, optical flow only)", off.mv); }
        }
    }
    if (used >= 0) { bool gb = c2pSt[used].bad * 2 >= c2pStFrames; if (gb != c2pGarbage.load()) { env.log("c2p-monitor: used matrix is %s (bad %d of %d frames) -> camera-cut guard %s", gb ? "GARBAGE" : "plausible again", c2pSt[used].bad, c2pStFrames, gb ? "off, identity sent" : "on"); R.events.Add(gb ? CAMEV_GARBAGE : CAMEV_GARBAGE_CLEARED, fr, c2pSt[used].bad, c2pStFrames); } c2pGarbage = gb; }   // 1.1.5
    for (int i = 0; i < 4; i++) c2pSt[i] = C2pStat(); c2pStFrames = 0;
}
// ---- v22: camera-cut guard. Special Shots / cutscenes switch the camera (or its FOV) from one frame to the next. Frame generation then interpolates between two
// unrelated pictures with motion vectors that describe the wrong camera -> whole image regions get smeared. Detected: ClipToPrevClip far from identity, or a sudden change of the
// projection (FOV). Reaction: reset the DLSS-G history and run a few frames WITHOUT frame generation (clean real frames), then resume.
void CamTracker::CutCheck(const CamEnv& env, CamParseResult& R, const float* b, const float* c, int fr) {   // = CamCutCheck; called with camMx held, once per frame at most
    const Cfg& cfg = *env.cfg;
    if (!cfg.cutDetect || fr == prevCamFrame) return;
    bool cut = false; const char* why = ""; double val = 0.0;
    double dev = C2pDev(c); int rv = 0, rt = 0; float rfar = 0.f; CamC2pReproj(c, &rv, &rt, &rfar);
    if (c2pGarbage.load()) { prevM0 = b[0]; prevM5 = b[5]; prevCamFrame = fr; projHist.Add(b[0], b[5], fr); return; }   // 1.1.5: garbage matrix / UI projection: its jumps are not camera cuts (every one of them reset the DLSS-G history = flicker)
    // 1.1.6: a cut = the matrix does NOT reproject sanely (a fast / telephoto camera move has large entries but reprojects fine: 1.1.5 reset the history on every frame of such a move). cutthresh is no longer used.
    // 1.1.6b: only the FIRST frame of an implausible run is a cut. The log showed 4 consecutive frames with dev 150..167 / 19 of 45 samples ok (frames 2929-2932): one fast, smooth camera move
    // (close geometry fails the 1.0 NDC test, but nothing jumps) that reset the DLSS-G history 4 times in a row. A real hard cut is a single-frame event.
    bool badNow = !C2pPlausible(c);
    bool wasBad = prevBad; prevBad = badNow;   // also catches NaN
    if (badNow) { if (!wasBad) { cut = true; why = "ClipToPrevClip does not reproject sanely (hard camera cut)"; val = dev; } }
    else if (prevCamFrame >= 0 && prevM0 > 0.f && prevM5 > 0.f && fr - prevCamFrame <= 3) {
        double d0 = fabs((double)b[0] - prevM0) / prevM0, d5 = fabs((double)b[5] - prevM5) / prevM5;
        if (d0 > cfg.cutFov / 100.0 || d5 > cfg.cutFov / 100.0) {
            // 1.1.6: a REAL zoom (telephoto cutscene: FOV changes by 0.4..1.0 per frame for many frames) is described by ClipToPrevClip itself: for a pure FOV change its x/y scale is prevM/curM.
            // A true camera cut gives (nearly) identity there. So the jump counts as a cut only if the matrix does NOT move towards the value the FOV change predicts.
            double e0 = prevM0 / (double)b[0], e5 = prevM5 / (double)b[5];
            bool explained = fabs((double)c[0] - e0) <= 0.25 * fabs(e0 - 1.0) && fabs((double)c[5] - e5) <= 0.25 * fabs(e5 - 1.0);
            // 1.1.7: the 1.1.6 log has 40+ "FOV jump" resets with 45/45 samples ok where m0 simply flips between two values (1.0 <-> 1.6406 on consecutive frames): two views alternate.
            // A projection that was seen within the last 8 frames is an alternating view, not a cut.
            bool alt = !explained && projHist.SeenRecently(b[0], b[5], fr, 8);   // (separate flag: the 1.1.7 build set explained=true here and then printed the misleading "explained by ClipToPrevClip (scale 1.0000, expected 1.4239)" line)
            if (alt) { if (lim.cutAltN++ < 10) env.log("camera: projection %.4f/%.4f was seen %s -> alternating views, not a camera cut (no history reset)", b[0], b[5], "within the last 8 frames"); R.events.Add(CAMEV_ALT_VIEW, fr, 0, 0); }
            if (explained && lim.cutExplainedN++ < 20) env.log("camera: FOV change %.4f is explained by ClipToPrevClip (scale %.4f %.4f, expected %.4f %.4f) -> real zoom, no history reset", std::max(d0, d5), c[0], c[5], e0, e5);
            if (!explained && !alt) { cut = true; why = "projection (FOV) jump"; val = std::max(d0, d5); }
        }
    }
    prevM0 = b[0]; prevM5 = b[5]; prevCamFrame = fr; projHist.Add(b[0], b[5], fr);
    if (!cut || fr < cutSuppressUntil) return;
    if (fr - cutWinStart > 120) { cutWinStart = fr; cutWinCount = 0; }
    if (++cutWinCount > 8) {   // the 'cut' keeps firing = this game changes its projection every frame (e.g. two alternating views): stop guarding, never leave FG off permanently
        cutSuppressUntil = fr + 900; cutWinCount = 0; env.log("camera-cut guard: fires too often (%s) -> suspended for 900 frames", why); R.events.Add(CAMEV_CUT_SUSPENDED, fr, 0, 0); return; }
    int cur = cutHold.load(); if (cur < 2) cutHold = 2;   // v23: only the DLSS-G reset flag is raised for these frames; frame generation itself is NOT switched off (every on/off switch = SetMaximumFrameLatency 1<->2 + RSYNC flush = 100+ ms hitch in sl.log)
    R.forceReset = true; cutTotal++;
    R.events.Add(CAMEV_CUT, fr, 0, 0);
    if (cutTotal <= 60) env.log("camera cut at frame %d: %s (%.4f, %d/%d reprojection samples ok) -> DLSS-G history reset (FG stays on)", fr, why, val, rv, rt);
}
// The body of the old ParseViewBuffer (its `return true/false` lines are unchanged; step 5 kept it inside a lambda, step 6 made it this private member). true = recognised as a camera view buffer.
bool CamTracker::ParseBody(const CamEnv& env, CamParseResult& R, const float* p, int availF, uint64_t bufOff) {
    const Cfg& cfg = *env.cfg;
    bool strict = availF >= std::max(off.mv + 16, 148) && off.proj >= 0 && off.noaa >= 0 && off.mv >= 0;
    const float* a = nullptr; const float* b = nullptr; const float* c = nullptr;
    const bool rescanMode = camRescan.load(std::memory_order_relaxed) != 0;   // v24: while the camera is lost the aspect check is relaxed (cinematic bars / a different view aspect after a level load)
    if (strict) { a = p + off.proj; b = p + off.noaa; c = p + off.mv;
        if (!IsProj(env, a, rescanMode) || !IsProj(env, b, rescanMode) || b[8] != 0.f || b[9] != 0.f || a[0] != b[0] || a[5] != b[5]) strict = false; }
    if (strict) { for (int i = 0; i < 16; i++) if (!std::isfinite(c[i])) strict = false; }
    if (!strict) {
        if (cfg.camAuto && TryLegacy(env, p, availF)) return true;
        if (cfg.camAuto && (!locked.load() || rescanMode) && availF >= 64) Scan(env, R, p, availF, bufOff);
        return false;
    }
    int fr = env.frame->load();
    bool jittered = (a[8] != 0.f || a[9] != 0.f);
    if (jittered) lastJitFrame = fr;
    else if (fr - lastJitFrame < 90) return true;   // un-jittered view of a non-TAA pass while TAA is active: keep the last real one (no TAA at all -> accepted after 90 frames)
    Monitor(env, R, p, availF, fr);   // v21 (read-only statistics)
    std::lock_guard<std::mutex> lk2(camMx);
    CutCheck(env, R, b, c, fr);   // v22
    memcpy(vtcNoAA, b, sizeof vtcNoAA); memcpy(c2p, c, sizeof c2p);
    if (!C2pPlausible(c)) {   // v23: never feed garbage / placeholder matrices into the motion-vector pass: send identity (= no camera motion for this frame; DLSS-G optical flow still works)
        for (int i = 0; i < 16; i++) c2p[i] = ((i % 5) == 0) ? 1.f : 0.f;
        int nb = ++c2pBadTotal; if (nb <= 8 || (nb % 2000) == 0) env.log("camera: ClipToPrevClip at float %d is implausible (diag %.4f %.4f %.4f %.4f, total %d) -> identity used for this frame", off.mv, c[0], c[5], c[10], c[15], nb);
    }
    jitPX = a[8] * 0.5f * (float)env.effW() * (float)cfg.jitSX; jitPY = -a[9] * 0.5f * (float)env.effH() * (float)cfg.jitSY; jitNX = a[8] * 0.5f * (float)cfg.jitSX; jitNY = -a[9] * 0.5f * (float)cfg.jitSY;
    camFrame = fr;
    if (rescanMode && camRescan.exchange(0)) { env.log("camera re-scan: view buffer found again at frame %d (relaxed aspect check)", fr); R.events.Add(CAMEV_RESCAN_FOUND, fr, 0, 0); }
    if (lim.parseN++ < 6) env.log("camera: frame=%d jitter px=(%.4f,%.4f) near=%.3f fov-ish m0=%.5f m5=%.5f c2p diag=%.5f %.5f %.5f %.5f%s", fr, jitPX, jitPY, b[14], b[0], b[5], c[0], c[5], c[10], c[15], jittered ? "" : " (NO TAA jitter)");
    return true;
}
// Parses one view-buffer candidate (a COPY in normal memory). recognised = recognised as a camera view buffer.   (= ParseViewBuffer; the result snapshot is taken once, after the body)
CamParseResult CamTracker::Parse(const CamEnv& env, const float* p, int availF, uint64_t bufOff) {
    CamParseResult R;
    R.recognised = ParseBody(env, R, p, availF, bufOff);
    R.cutHold = cutHold.load(); R.c2pGarbage = c2pGarbage.load();
    return R;
}
// SN_EXTRACT_END camera
// SN_EXTRACT_BEGIN camhold   (tests/camera_seq/extract_camera_code.py <src> <out> camhold: per-frame camera age / rescan / camhold / cut-hold decay; keep the markers when editing)
// Step 5: the per-frame bookkeeping that used to sit inline in the frame loop, MOVED into CamTracker::Frame. Inputs come in CamFrameIn, outputs go out in CamFrameResult.
CamFrameResult CamTracker::Frame(const CamEnv& env, const CamFrameIn& in) {
    CamFrameResult R; const Cfg& cfg = *env.cfg; const int fr = in.frame;
    int camAge = fr - camFrame.load(); bool camOk = camFrame.load() >= 0 && camAge <= cfg.camStale;
    // v24: camera tracker lost the view buffer (loading screen, level streaming, tracker blind spot): re-scan with relaxed checks, and - if FG was running - keep it running.
    if (cfg.camRescan > 0 && camFrame.load() >= 0 && !camOk && camAge > cfg.camRescan && !camRescan.load() && fr >= rescanCool) {
        camRescan = 1; rescanStart = fr; env.log("camera lost for %d frames (last view buffer at frame %d) -> re-scanning with relaxed checks (registry %llu MB, evicted %ld, skipped %ld)", camAge, camFrame.load(), (unsigned long long)in.regMB, in.evicted, in.regSkipped);
        R.events.Add(CAMEV_RESCAN, fr, camAge, 0);
    }
    if (camRescan.load() && fr - rescanStart > 1200) { camRescan = 0; rescanCool = fr + 600; env.log("camera re-scan: giving up for 600 frames (no view buffer found in 1200 frames)"); R.events.Add(CAMEV_RESCAN_GIVEUP, fr, fr - rescanStart, 0); }
    if (!camOk && cfg.camHold && camFrame.load() >= 0 && camAge <= cfg.camHoldMax && (in.wasOn || held)) {
        { std::lock_guard<std::mutex> lkh(camMx); for (int i = 0; i < 16; i++) c2p[i] = ((i % 5) == 0) ? 1.f : 0.f; jitPX = jitPY = jitNX = jitNY = 0.f; }
        if (!held) { held = true; heldSince = fr; env.log("camera lost (age %d) while FG is running -> camhold: FG stays ON with the last projection + identity ClipToPrevClip (optical flow only) until the camera is found again", camAge); R.events.Add(CAMEV_LOST, fr, camAge, 0); }
        camOk = true;
    } else if (held && camOk) { held = false; bool longHold = (fr - heldSince) > 240; if (longHold) R.forceReset = true; env.log("camera found again (frame %d) -> camhold released after %d frames%s", fr, fr - heldSince, longHold ? ", DLSS-G history reset" : " (short hold: history kept)"); R.events.Add(CAMEV_HOLD, fr, fr - heldSince, longHold ? 1 : 0); }   // v28: a short hold keeps the history (v27 reset every time = hitch)
    else if (held && (!cfg.camHold || camAge > cfg.camHoldMax)) { held = false; env.log("camhold ended (age %d) -> FG off until the camera is back", camAge); R.events.Add(CAMEV_HOLD_ENDED, fr, camAge, 0); }
    if (camOk) camStreak++; else camStreak = 0;
    bool delayOk = in.wasOn || camStreak >= cfg.fgDelay;       // already running: keep going; (re)starting: wait until the view has been stable for fgdelay frames
    bool cutNow = false; { int hh = cutHold.load(); if (hh > 0) { cutHold = hh - 1; cutNow = true; } }   // v22: camera cut -> this frame goes out without frame generation
    R.camOk = camOk; R.delayOk = delayOk; R.cutNow = cutNow; R.camAge = camAge;
    return R;
}
// SN_EXTRACT_END camhold
// TrackCamera runs on EVERY SetGraphicsRootConstantBufferView / SetComputeRootConstantBufferView of the game, on every worker thread
// (thousands per frame in a busy scene). v13 took a global mutex, did a std::map lookup and read the (write-combined = very slow to read)
// upload memory on each of those calls. Now the common case is a few thread-local compares and an early return:
//   - addresses already recognised as view buffers are re-read at most 3x per thread per frame (only the first ~2.5 KB)
//   - unknown addresses are examined only when bound >=2x in a frame on one thread, max 24 probes per frame, and a rejected address is skipped for 30 frames
struct TcEntry { UINT64 va = 0; int frame = -1; int cnt = 0; };
struct TcTls { TcEntry e[2048]; int readFrame = -1, readCnt = 0; };   // v23: 256 -> 2048 slots (3000+ distinct CBV addresses per frame were thrashing the tables -> endless re-probing)
static thread_local TcTls t_tls;
static std::atomic<UINT64> g_knownVA[16]; static std::atomic<unsigned> g_knownPos{0};
static std::atomic<UINT64> g_negVA[2048]; static std::atomic<int> g_negFrame[2048];
static std::atomic<int> g_probeFrame{-1}, g_probeCnt{0};
static inline unsigned HashVA(UINT64 va) { return (unsigned)(((va >> 8) * 0x9E3779B97F4A7C15ull) >> 53); }
static bool IsKnownVA(UINT64 va) { for (int i = 0; i < 16; i++) if (g_knownVA[i].load(std::memory_order_relaxed) == va) return true; return false; }
static void AddKnownVA(UINT64 va) { if (!IsKnownVA(va)) g_knownVA[g_knownPos.fetch_add(1) & 15].store(va); }
static void DropKnownVA(UINT64 va) { for (int i = 0; i < 16; i++) { UINT64 e = va; g_knownVA[i].compare_exchange_strong(e, 0); } }
static void EvictLruLocked(UINT64 needBytes, size_t needCount) {   // caller holds g_bufMx exclusively
    struct K { int use; UINT64 seq; UINT64 base; };
    std::vector<K> v; v.reserve(g_bufs.size());
    for (auto& kv : g_bufs) v.push_back(K{ kv.second.lastUse.load(std::memory_order_relaxed), kv.second.seq, kv.first });
    std::sort(v.begin(), v.end(), [](const K& a, const K& b) { return a.use != b.use ? a.use < b.use : a.seq < b.seq; });
    UINT64 prot[16]; int np = 0;   // never drop a buffer that holds a recognised view buffer
    for (int i = 0; i < 16; i++) { UINT64 k = g_knownVA[i].load(std::memory_order_relaxed); if (!k) continue; auto it = g_bufs.upper_bound(k); if (it == g_bufs.begin()) continue; --it; if (k - it->first < it->second.size) prot[np++] = it->first; }
    UINT64 freed = 0; size_t n = 0;
    for (const K& e : v) {
        if (freed >= needBytes && n >= needCount) break;
        bool pr = false; for (int i = 0; i < np; i++) if (prot[i] == e.base) pr = true;
        if (pr) continue;
        auto it = g_bufs.find(e.base); if (it == g_bufs.end()) continue;
        freed += it->second.size; g_bufBytes -= std::min<UINT64>(g_bufBytes, it->second.size);
        QueueDeadBuf(it->second.res); g_bufs.erase(it); n++; g_evicted++;
    }
    static int nl = 0; if (n && nl++ < 12) Log("upload-buffer registry: evicted %zu least-recently-used buffers (%llu MB) to make room (now %llu MB / cap %d MB, %zu buffers)", n, (unsigned long long)(freed >> 20), (unsigned long long)(g_bufBytes >> 20), g_cfg.bufMaxMB, g_bufs.size());
}
static __attribute__((noinline)) void ProbeView(UINT64 va, bool known, int fr) {
    float tmp[4096]; int nf = 0; UINT64 off = 0;   // v18: 3072 -> 4096 floats (UE5 view buffers are bigger)
    {   // copy the head of the buffer once into normal memory (never parse straight from the write-combined mapping)
        std::shared_lock<std::shared_mutex> lk(g_bufMx);
        auto it = g_bufs.upper_bound(va); if (it == g_bufs.begin()) { g_cbvMiss++; return; } --it;
        off = va - it->first; if (off >= it->second.size) { g_cbvMiss++; return; }
        int availF = (int)std::min<UINT64>((it->second.size - off) / 4, 4096);
        // v18: a known view buffer is re-read up to the locked ClipToPrevClip (UE4: 492 -> still 640 floats; UE5: it can be far beyond float 640, v17 cut it off there -> camera lost right after the lock)
        int cap = known ? std::max(640, g_cfg.mvOff + 20) : availF;
        if (!known && g_cam.locked.load(std::memory_order_relaxed) && !g_cam.camRescan.load(std::memory_order_relaxed)) cap = std::max(g_cfg.mvOff + 20, 160);   // v19: offsets locked by the scan -> an unknown address only needs the head up to ClipToPrevClip (v18 copied up to 16 KB of write-combined memory per probe = ~2 ms/frame in the UE5 log)
        nf = std::min(availF, cap);
        if (nf < 64) return;
        memcpy(tmp, it->second.map + off, (size_t)nf * 4);
        it->second.lastUse.store(fr, std::memory_order_relaxed);
    }
    CamParseResult camPr = g_cam.Parse(CamHostEnv(), tmp, nf, off); CamHostApply(camPr);   // step 5
    bool ok = camPr.recognised;
    if (ok) { if (!known) AddKnownVA(va); }
    else if (known) DropKnownVA(va);
    else { unsigned h = HashVA(va); g_negVA[h].store(va); g_negFrame[h].store(fr); }
}
static std::atomic<long> g_probeN{0}, g_probeNs{0}, g_cbvPerFrame{0};
static inline long long NowNs() { static LARGE_INTEGER f = {}; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER n; QueryPerformanceCounter(&n); return (long long)((double)n.QuadPart * 1e9 / (double)f.QuadPart); }
static void TrackCamera(UINT64 va) {
    { static thread_local unsigned t_cbvN = 0; if ((++t_cbvN & 15u) == 0) g_cbvCalls.fetch_add(16, std::memory_order_relaxed); }   // 1.0.0: counted in batches of 16 per thread (a shared atomic hit by every worker thread on every call = cache-line ping-pong)
    int fr = g_frame.load(std::memory_order_relaxed);
    TcTls& t = t_tls;
    bool known = IsKnownVA(va);
    if (known) {
        if (t.readFrame != fr) { t.readFrame = fr; t.readCnt = 0; }
        if (t.readCnt >= 3) return;
        t.readCnt++;
        // v23: ... and at most 12 re-reads of known view buffers per frame over ALL threads (each one copies up to ~5 KB from write-combined memory = 30-70 us; the log showed ~38 probes/frame = ~1.1 ms/frame)
        { static std::atomic<int> s_kFrame{-1}, s_kCnt{0}; if (s_kFrame.load(std::memory_order_relaxed) != fr) { s_kFrame.store(fr); s_kCnt.store(0); } if (s_kCnt.fetch_add(1) >= 12) return; }
    } else {
        // 1.0.0 camfast: the camera of THIS frame was already read from a view buffer that matches the offsets (g_cam.camFrame is only set by the strict parse) -> unknown addresses cannot teach us anything new this frame:
        // skip the thread-local table, the negative cache and the probe counters (thousands of draw calls per frame go through here)
        if (g_cfg.camFast && g_cam.camFrame.load(std::memory_order_relaxed) == fr && !g_cam.camRescan.load(std::memory_order_relaxed)) return;
        unsigned h = HashVA(va);
        TcEntry& e = t.e[h];
        if (e.va != va || e.frame != fr) { e.va = va; e.frame = fr; e.cnt = 0; }
        if (++e.cnt != 2) return;                       // only buffers bound >= 2x in one frame on this thread (the view buffer is bound by every pass)
        // v16: while a BUSY 3D scene is rendering but no camera was found for >2 frames, search harder (more probes per frame, short negative cache:
        // the allocator re-uses addresses, so an address rejected earlier may hold the view buffer now). Menus/loading (few CBV calls) are not boosted.
        bool lost = (fr - g_cam.camFrame.load(std::memory_order_relaxed)) > 2 && g_cbvPerFrame.load(std::memory_order_relaxed) > 1000;
        if (g_negVA[h].load(std::memory_order_relaxed) == va && fr - g_negFrame[h].load(std::memory_order_relaxed) < (lost ? 2 : (g_cam.locked.load(std::memory_order_relaxed) ? 120 : 30))) return;   // v23: 120 frames once the offsets are locked
        if (g_probeFrame.load(std::memory_order_relaxed) != fr) { g_probeFrame.store(fr); g_probeCnt.store(0); }
        if (g_probeCnt.fetch_add(1) >= (lost ? 96 : 24)) return;
    }
    long long t0 = NowNs(); ProbeView(va, known, fr); g_probeNs += NowNs() - t0; g_probeN++;
}

// ---- hooks on the native D3D12 vtables
using PFN_CreateRTV = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateDSV = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateSRV = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescSimple = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CreateCommitted = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_CreatePlaced = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_OMSetRT = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_ClearRTV = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using PFN_ClearDSV = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using PFN_CopyTex = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using PFN_SetRootCbv = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_DrawInst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PFN_DrawIdxInst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PFN_Exec = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_RSSetVP = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using PFN_CLReset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
static PFN_CreateRTV oCreateRTV; static PFN_CreateDSV oCreateDSV; static PFN_CreateSRV oCreateSRV; static PFN_CopyDescSimple oCopyDescSimple;
static PFN_CreateCommitted oCreateCommitted; static PFN_CreatePlaced oCreatePlaced; static PFN_OMSetRT oOMSetRT; static PFN_ClearRTV oClearRTV; static PFN_ClearDSV oClearDSV;
static PFN_RSSetVP oRSSetVP; static PFN_CLReset oCLReset;
static PFN_CopyTex oCopyTex; static PFN_SetRootCbv oSetGCbv, oSetCCbv; static PFN_DrawInst oDrawInst; static PFN_DrawIdxInst oDrawIdxInst; static PFN_Exec oExec;

// hudless capture
struct RtTrack { ID3D12GraphicsCommandList* cl = nullptr; void* rt0 = nullptr; };
static thread_local RtTrack t_rt;
static std::atomic<int> g_bbDraws{0}, g_hudStamp{-1};
struct BbEntry { int fr; bool bb; };
static std::unordered_map<void*, BbEntry> g_bbCache;   // v28: entries are valid for ONE frame only (v27 cached by raw pointer forever: a freed UE5 render target whose COM object address was reused kept 'is back buffer = true')
static std::atomic<void*> g_scBuf[8]; static std::atomic<int> g_scBufN{0}; static std::atomic<bool> g_scBufSeen{false};   // v28: the swap chain's real back buffers
static UINT g_dispW = 0, g_dispH = 0; static int g_scFmt = 0;   // v28: g_scFmt declared here (used by IsBackbufferRes)
static void DeferResRelease(ID3D12Resource* r);
static ID3D12Resource* g_hudless = nullptr; static D3D12_RESOURCE_STATES g_hudCur = D3D12_RESOURCE_STATE_COPY_DEST; static UINT g_hudW = 0, g_hudH = 0; static DXGI_FORMAT g_hudFmt = DXGI_FORMAT_UNKNOWN;
static std::mutex g_hudMx;

static void STDMETHODCALLTYPE hkCreateRTV(ID3D12Device* dev, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    if (!g_device) g_device = dev;
    { HpScope hp(4); RegisterRes(res);
      if (res) { if (g_cfg.hookFast) SetDescMap(g_rtvToRes, dest.ptr, (void*)res); else { std::lock_guard<std::shared_mutex> lk(g_resMx); g_rtvToRes[dest.ptr] = (void*)res; } } }
    oCreateRTV(dev, res, desc, dest);
}
static void STDMETHODCALLTYPE hkCreateDSV(ID3D12Device* dev, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    if (!g_device) g_device = dev;
    { HpScope hp(4); RegisterRes(res);
      if (res) { if (g_cfg.hookFast) SetDescMap(g_dsvToRes, dest.ptr, (void*)res); else { std::lock_guard<std::shared_mutex> lk(g_resMx); g_dsvToRes[dest.ptr] = (void*)res; } } }
    oCreateDSV(dev, res, desc, dest);
}
static void STDMETHODCALLTYPE hkCreateSRV(ID3D12Device* dev, ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    if (res) {
        D3D12_RESOURCE_DESC d = ResDesc(res);
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && IsInternal((UINT)d.Width, d.Height)) { RegisterRes(res); NoteUse((void*)res, 4); }
    }
    oCreateSRV(dev, res, desc, dest);
}
static void STDMETHODCALLTYPE hkCopyDescSimple(ID3D12Device* dev, UINT num, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    oCopyDescSimple(dev, num, dest, src, type);
    if (g_cfg.hookFast) {   // 1.1.0: shared lock for the lookups, exclusive lock only when a mapping really changes (v1.0.0 held the EXCLUSIVE lock for every RTV/DSV copy and stalled all render threads)
        HpScope hp(3);
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && g_rtvInc) CopyDescMap(g_rtvToRes, num, dest.ptr, src.ptr, g_rtvInc);
        else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV && g_dsvInc) CopyDescMap(g_dsvToRes, num, dest.ptr, src.ptr, g_dsvInc);
        return;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && g_rtvInc) {
        std::lock_guard<std::shared_mutex> lk(g_resMx);
        for (UINT i = 0; i < num; i++) { auto it = g_rtvToRes.find(src.ptr + i * g_rtvInc); if (it != g_rtvToRes.end()) g_rtvToRes[dest.ptr + i * g_rtvInc] = it->second; }
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV && g_dsvInc) {
        std::lock_guard<std::shared_mutex> lk(g_resMx);
        for (UINT i = 0; i < num; i++) { auto it = g_dsvToRes.find(src.ptr + i * g_dsvInc); if (it != g_dsvToRes.end()) g_dsvToRes[dest.ptr + i * g_dsvInc] = it->second; }
    }
}
static HRESULT STDMETHODCALLTYPE hkCreateCommitted(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    HRESULT hr = oCreateCommitted(d, hp, hf, rd, st, cv, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && hp && hp->Type == D3D12_HEAP_TYPE_UPLOAD && rd && rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        ID3D12Resource* r = nullptr; if (SUCCEEDED(((IUnknown*)*ppv)->QueryInterface(__uuidof(ID3D12Resource), (void**)&r)) && r) { RegisterUploadBuf(r); r->Release(); } }
    return hr;
}
static HRESULT STDMETHODCALLTYPE hkCreatePlaced(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    HRESULT hr = oCreatePlaced(d, h, off, rd, st, cv, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && rd && rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        ID3D12Resource* r = nullptr; if (SUCCEEDED(((IUnknown*)*ppv)->QueryInterface(__uuidof(ID3D12Resource), (void**)&r)) && r) { RegisterUploadBuf(r); r->Release(); } }
    return hr;
}
static void STDMETHODCALLTYPE hkSetGCbv(ID3D12GraphicsCommandList* cl, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { TrackCamera(va); oSetGCbv(cl, i, va); }
static void STDMETHODCALLTYPE hkSetCCbv(ID3D12GraphicsCommandList* cl, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { TrackCamera(va); oSetCCbv(cl, i, va); }

// ---- v20: real view rect. With dynamic resolution (or any screen percentage that changes at run time) the game keeps its depth/velocity buffers at the MAXIMUM size
// and renders into the top-left rectangle of them. The rest of the buffer holds old frames. v19 handed the WHOLE buffer to frame generation -> an L-shaped band along the
// bottom and right edge of the picture (outside the rectangle) was interpolated from stale depth/velocity ("cached" image), and the MV scale was wrong too.
// The view rect is the viewport the game sets while the scene depth buffer is bound: RSSetViewports + OMSetRenderTargets are tracked per thread / command list.
static thread_local ID3D12GraphicsCommandList* t_dsvCl = nullptr; static thread_local void* t_dsvRes = nullptr;
static thread_local ID3D12GraphicsCommandList* t_vpCl = nullptr; static thread_local UINT t_vpW = 0, t_vpH = 0;
static std::atomic<unsigned long long> g_vpAcc{ 0 };   // largest viewport (w<<32 | h) seen on a pinned-size depth buffer since the last Present
static std::atomic<long> g_vpNotes{ 0 };
static void NoteViewport(void* dsvRes, UINT w, UINT h) {
    if (!dsvRes || !w || !h) return;
    int bw = g_effW.load(), bh = g_effH.load(); if (!bw || !bh) return;     // pinned depth size not known yet
    { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_res.find(dsvRes); if (it == g_res.end() || !it->second.cand || (int)it->second.w != bw || (int)it->second.h != bh) return; }
    if ((int)w > bw) w = (UINT)bw; if ((int)h > bh) h = (UINT)bh;
    unsigned long long nv = ((unsigned long long)w << 32) | h, cur = g_vpAcc.load();
    while ((unsigned long long)w * h > (cur >> 32) * (cur & 0xFFFFFFFFull) && !g_vpAcc.compare_exchange_weak(cur, nv)) {}
    g_vpNotes++;
}
static void STDMETHODCALLTYPE hkRSSetVP(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* vp) {
    oRSSetVP(cl, n, vp);
    if (!g_cfg.viewRect || !n || !vp) return;
    if (vp[0].TopLeftX != 0.f || vp[0].TopLeftY != 0.f || !(vp[0].Width >= 1.f) || !(vp[0].Height >= 1.f)) { t_vpCl = nullptr; return; }   // offset viewports (split screen etc.) are not supported -> whole buffer
    t_vpCl = cl; t_vpW = (UINT)(vp[0].Width + 0.5f); t_vpH = (UINT)(vp[0].Height + 0.5f);
    if (t_dsvCl == cl && t_dsvRes) NoteViewport(t_dsvRes, t_vpW, t_vpH);
}
static HRESULT STDMETHODCALLTYPE hkCLReset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* al, ID3D12PipelineState* pso) {
    HRESULT hr = oCLReset(cl, al, pso);
    if (t_dsvCl == cl) { t_dsvCl = nullptr; t_dsvRes = nullptr; }      // a recycled command list starts with no render targets / viewport
    if (t_vpCl == cl) { t_vpCl = nullptr; t_vpW = t_vpH = 0; }
    return hr;
}
// called once per Present: the largest viewport used on the depth buffer = the real view rect
static void UpdateViewRect(int fr) {
    if (!g_cfg.viewRect) return;
    unsigned long long acc = g_vpAcc.exchange(0); int bw = g_effW.load(), bh = g_effH.load();
    if (!acc || !bw || !bh) return;                                  // no viewport seen this frame (menu / loading): keep the last rect
    int w = (int)(acc >> 32), h = (int)(acc & 0xFFFFFFFFull);
    if (w <= 0 || h <= 0 || w > bw || h > bh) return;
    if (w * 4 < bw || h * 4 < bh) return;                            // implausibly small (a shadow / probe pass): ignore
    if (fabs((double)w / h - (double)bw / bh) > 0.08) return;        // the view rect keeps the aspect of the buffer
    if (w != g_viewW.load() || h != g_viewH.load()) {
        static int nl_ = 0;
        if (nl_++ < 300) Log("view rect: %dx%d inside depth/velocity buffer %dx%d at frame %d%s", w, h, bw, bh, fr, (w == bw && h == bh) ? " (= whole buffer)" : "  <- buffer is bigger than the rendered area (dynamic resolution)");
        g_viewW = w; g_viewH = h;
    }
}
static void STDMETHODCALLTYPE hkOMSetRT(ID3D12GraphicsCommandList* cl, UINT num, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    oOMSetRT(cl, num, rts, single, dsv);
    t_rt.cl = cl; t_rt.rt0 = nullptr;
    if (g_cfg.hookFast) {   // 1.1.0: ONE shared lock for all render-target + depth lookups (1.0.0 took up to 2 per render target and 2 for the depth buffer)
        HpScope hp(1); void* dr = nullptr;
        { std::shared_lock<std::shared_mutex> lk(g_resMx);
          if (rts) for (UINT i = 0; i < num && i < 8; i++) {
              D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i]; if (single && i > 0) h.ptr += i * g_rtvInc;
              auto it = g_rtvToRes.find(h.ptr); void* r = it != g_rtvToRes.end() ? it->second : nullptr;
              if (i == 0) t_rt.rt0 = r; NoteUseLocked(r, 1);
          }
          if (dsv) { auto it = g_dsvToRes.find(dsv->ptr); if (it != g_dsvToRes.end()) dr = it->second; NoteUseLocked(dr, 1); } }
        t_dsvCl = cl; t_dsvRes = dsv ? dr : nullptr;
        if (dsv && g_cfg.viewRect && dr && t_vpCl == cl && t_vpW) NoteViewport(dr, t_vpW, t_vpH);   // v20: viewport set BEFORE the depth buffer was bound (outside the lock: NoteViewport takes it itself)
        return;
    }
    if (rts) for (UINT i = 0; i < num && i < 8; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i]; if (single && i > 0) h.ptr += i * g_rtvInc;
        void* r = LookupRTV(h); if (i == 0) t_rt.rt0 = r; NoteUse(r, 1);
    }
    if (dsv) { void* r = nullptr; { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_dsvToRes.find(dsv->ptr); if (it != g_dsvToRes.end()) r = it->second; } NoteUse(r, 1);
        t_dsvCl = cl; t_dsvRes = r; if (g_cfg.viewRect && r && t_vpCl == cl && t_vpW) NoteViewport(r, t_vpW, t_vpH); }   // v20: viewport set BEFORE the depth buffer was bound
    else { t_dsvCl = cl; t_dsvRes = nullptr; }
}
static void STDMETHODCALLTYPE hkClearRTV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT* c, UINT nr, const D3D12_RECT* r) { oClearRTV(cl, rtv, c, nr, r); HpScope hp(2); if (g_cfg.hookFast) NoteRtvUse(rtv, 0); else NoteUse(LookupRTV(rtv), 0); }
static void STDMETHODCALLTYPE hkClearDSV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT nr, const D3D12_RECT* r) {
    oClearDSV(cl, dsv, f, d, s, nr, r);
    if (g_cfg.hookFast) { HpScope hp(2); NoteDsvUse(dsv, 0); return; }
    void* rr = nullptr; { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_dsvToRes.find(dsv.ptr); if (it != g_dsvToRes.end()) rr = it->second; } NoteUse(rr, 0);
}
static void STDMETHODCALLTYPE hkCopyTex(ID3D12GraphicsCommandList* cl, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    { HpScope hp(5);
      if (src && src->pResource) { RegisterRes(src->pResource); NoteUse((void*)src->pResource, 2); }
      if (dst && dst->pResource) { RegisterRes(dst->pResource); NoteUse((void*)dst->pResource, 3); } }
    oCopyTex(cl, dst, x, y, z, src, box);
}

// ---- HUD-less capture: copy of the back buffer right before the Nth draw that targets it
static bool IsBackbufferRes(void* r) {
    if (!r || !g_dispW) return false;
    // v28: 1) identity: the swap chain's own buffers (refreshed every Present). Once one of them has been seen as a render target this is the only criterion.
    int nb = g_scBufN.load(std::memory_order_acquire);
    for (int i = 0; i < nb && i < 8; i++) if (g_scBuf[i].load(std::memory_order_relaxed) == r) { g_scBufSeen.store(true, std::memory_order_relaxed); return true; }
    if (nb > 0 && g_scBufSeen.load(std::memory_order_relaxed)) return false;
    // 2) fallback (identity never matched, e.g. the proxy hands out different pointers): size + format of the swap chain, cached for the current frame only
    int fr = g_frame.load(std::memory_order_relaxed);
    { std::shared_lock<std::shared_mutex> lk(g_resMx); auto it = g_bbCache.find(r); if (it != g_bbCache.end() && it->second.fr == fr) return it->second.bb; }
    D3D12_RESOURCE_DESC d = ResDesc((ID3D12Resource*)r);
    bool bb = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == g_dispW && d.Height == g_dispH && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && d.MipLevels == 1 && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 && (g_scFmt == 0 || (int)d.Format == g_scFmt);
    std::lock_guard<std::shared_mutex> lk(g_resMx); g_bbCache[r] = BbEntry{ fr, bb }; if (g_bbCache.size() > 4096) g_bbCache.clear(); return bb;
}
// v28: remember the swap chain's real back buffers (called from Present; GetBuffer is cheap, done every 120 frames and when the buffer count / size changes)
static void RefreshScBuffers(IDXGISwapChain* sc, int fr) {
    static int s_last = -1000; static UINT s_w = 0, s_h = 0, s_n = 0;
    DXGI_SWAP_CHAIN_DESC d = {}; if (!sc || FAILED(sc->GetDesc(&d))) return;
    if (fr - s_last < 120 && d.BufferDesc.Width == s_w && d.BufferDesc.Height == s_h && d.BufferCount == s_n) return;
    s_last = fr; s_w = d.BufferDesc.Width; s_h = d.BufferDesc.Height; s_n = d.BufferCount;
    void* tmp[8] = {}; int n = 0;
    for (UINT i = 0; i < d.BufferCount && i < 8; i++) { ID3D12Resource* b = nullptr; if (SUCCEEDED(sc->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&b)) && b) { tmp[n++] = (void*)b; b->Release(); } }   // the game keeps its own references: the pointers stay valid
    g_scBufN.store(0, std::memory_order_release); for (int i = 0; i < n; i++) g_scBuf[i].store(tmp[i], std::memory_order_relaxed); g_scBufN.store(n, std::memory_order_release);
    { std::lock_guard<std::shared_mutex> lk(g_resMx); g_bbCache.clear(); }
    static int nl = 0; if (nl++ < 6) Log("back buffers: %d tracked by identity (%ux%u fmt=%d)", n, s_w, s_h, (int)d.BufferDesc.Format);
}
static void TransitionOne(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a; x.Transition.StateAfter = b; oResBarrier(cl, 1, &x);
}
static void CaptureHudless(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb) {
    std::lock_guard<std::mutex> lk(g_hudMx);
    D3D12_RESOURCE_DESC d = ResDesc(bb);
    if (d.Width != g_dispW || d.Height != g_dispH || (g_scFmt != 0 && (int)d.Format != g_scFmt)) return;   // v28: DLSS-G needs the HUD-less image in exactly the back buffer's size + format
    if (!g_hudless || g_hudW != d.Width || g_hudH != d.Height || g_hudFmt != d.Format) {
        if (g_hudless) { DeferResRelease(g_hudless); g_hudless = nullptr; }   // v28: the GPU may still read it (v27 released it at once)
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = d.Width; rd.Height = d.Height; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = d.Format; rd.SampleDesc.Count = 1;
        HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_hudless);
        Log("hudless texture %llux%u fmt=%d -> hr=0x%08X", (unsigned long long)d.Width, d.Height, (int)d.Format, (unsigned)hr);
        if (FAILED(hr)) { g_hudless = nullptr; return; }
        g_hudW = (UINT)d.Width; g_hudH = d.Height; g_hudFmt = d.Format; g_hudCur = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (g_hudCur != D3D12_RESOURCE_STATE_COPY_DEST) TransitionOne(cl, g_hudless, g_hudCur, D3D12_RESOURCE_STATE_COPY_DEST);
    TransitionOne(cl, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyResource(g_hudless, bb);
    TransitionOne(cl, bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    TransitionOne(cl, g_hudless, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g_hudCur = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}
#include "hudcal.inc"   // v27: hudless=2 auto detection of hudlessdraw
static void NoteDraw(ID3D12GraphicsCommandList* cl, const char* kind, UINT count) {
    if (t_rt.cl != cl || !IsBackbufferRes(t_rt.rt0)) return;
    int n = ++g_bbDraws;
    static std::atomic<int> logged{0};
    if (logged.load() < 160 && g_frame.load() > 200 && g_frame.load() < 215) { logged++; Log("bbdraw frame=%d #%d %s count=%u", g_frame.load(), n, kind, count); }
    if (g_cfg.hudless == 2) HudCalOnDraw(cl, (ID3D12Resource*)t_rt.rt0, n, strstr(kind, "Indexed") ? 2 : 1, count);   // kind = "DrawInstanced" / "DrawIndexedInstanced"
    if (g_cfg.hudless == 1 && n == g_cfg.hudlessDraw && g_hudStamp.load() != g_frame.load() && g_device) { CaptureHudless(cl, (ID3D12Resource*)t_rt.rt0); g_hudStamp = g_frame.load(); }
}
static void STDMETHODCALLTYPE hkDrawInst(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, UINT d) { NoteDraw(cl, "DrawInstanced", a); oDrawInst(cl, a, b, c, d); }
static void STDMETHODCALLTYPE hkDrawIdxInst(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, INT d, UINT e) { NoteDraw(cl, "DrawIndexedInstanced", a); oDrawIdxInst(cl, a, b, c, d, e); }

static void STDMETHODCALLTYPE hkExec(ID3D12CommandQueue* q, UINT num, ID3D12CommandList* const* lists) {
    static int nq = 0;
    if (nq < 8) { D3D12_COMMAND_QUEUE_DESC qd = QDesc(q); Log("ExecuteCommandLists queue=%p type=%d (game queue=%p)", (void*)q, (int)qd.Type, (void*)g_queue); nq++; }
    oExec(q, num, lists);
}

// ------------------------------------------------------------------ deferred release of private command lists
struct DeferredCl { ID3D12GraphicsCommandList* cl; ID3D12CommandAllocator* al; int frame; };
static std::vector<DeferredCl> g_deferred; static std::mutex g_deferredMx;
static void DeferRelease(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* al) {
    std::lock_guard<std::mutex> lk(g_deferredMx); int now = g_frame.load();
    for (size_t i = 0; i < g_deferred.size();) { if (now - g_deferred[i].frame >= 8) { g_deferred[i].cl->Release(); g_deferred[i].al->Release(); g_deferred.erase(g_deferred.begin() + i); } else i++; }
    g_deferred.push_back({ cl, al, now });
}

// ------------------------------------------------------------------ MV compute pass: UE4 velocity (R16G16_UNORM, 0 = static) + depth + ClipToPrevClip -> pixel MVs (R16G16_FLOAT) + depth copy (R32_FLOAT)
#include "ezda.h"   // 1.1.9: E.Z.D.A. policy (pure C++): when the pipeline-cache packer / writer may work
#include "brain.h"   // 1.1.8: brain v0 (pure C++): camera-motion sensor + safe adaptive MV falloff; brain v1: learned camera predictor + learned load governor
static brain::Brain g_brain; static brain::Snapshot g_brainSnap; static brain::Sense g_brainIn;   // g_brainIn: per-frame flags filled in OnPresentBegin, the matrix part is added inside RunMvPass
static brain::Governor g_gov; static brain::GovSnapshot g_govSnap;   // brain v1: learned load governor (cadence of the injector's own housekeeping jobs)
#include "mv_shader.inc"   // kMvHlsl (v2: LDS tile, hybrid velocity/reprojection, reverse-Z aware, dilation, hole fill, soft falloff)

// depth = zA + zB / viewZ  (ViewToClip[2][2], [3][2]); zB > 0 <=> reverse-Z. UE (infinite far, reverse-Z): zA = 0, zB = near. Falls back to that when the matrix is unusable.
static void MvDepthParams(const float* vtc, float& A, float& B) {
    A = vtc[10]; B = vtc[14];
    if (!std::isfinite(A) || !std::isfinite(B) || fabsf(B) < 1e-6f) { A = 0.f; B = 10.f; }
    static int s_l = 0; if (s_l++ < 2) Log("MV depth params: zA=%g zB=%g -> %s depth", (double)A, (double)B, B > 0.f ? "reverse-Z" : "standard-Z");
}
static ID3D12RootSignature* g_mvRS = nullptr; static ID3D12PipelineState* g_mvPSO = nullptr; static ID3D12DescriptorHeap* g_mvHeap = nullptr;
static ID3D12Resource* g_mvOut = nullptr; static ID3D12Resource* g_depthOut = nullptr; static UINT g_mvInc = 0; static bool g_mvFailed = false; static int g_mvSlot = 0;
// the MV / depth outputs are rotated over MV_BUFSETS sets: with frame generation the GPU may still be reading frame N's inputs while frame N+1 already writes its own
// (that is exactly what happens in GPU-bound busy scenes) -> one shared set = corrupted inputs = ghosting
static const int MV_BUFSETS = 3;
static ID3D12Resource* g_mvOutA[MV_BUFSETS] = {}; static ID3D12Resource* g_depthOutA[MV_BUFSETS] = {}; static bool g_setFirst[MV_BUFSETS] = {}; static int g_setPos = 0;
// ring of pre-created command allocators/lists + fence (v13 created and destroyed an allocator + list EVERY frame)
static const int MV_RING = 8;
static ID3D12CommandAllocator* g_ringAl[MV_RING] = {}; static ID3D12GraphicsCommandList* g_ringCl[MV_RING] = {}; static UINT64 g_ringVal[MV_RING] = {};
static ID3D12Fence* g_ringFence = nullptr; static UINT64 g_fenceNext = 0; static int g_ringPos = 0;
// 1.1.9 Cortex: quality statistics of the MV shader (u2). ONE cumulative buffer (never reset, UAV state between frames) + a ring of readback buffers that are read a few frames later (fence-checked, never a stall).
static const int MV_DESC = 5;                        // descriptors per slot: t0 t1 u0 u1 u2
static const int ST_RB = 4; static const UINT ST_BYTES = brain::kQBins * 8 * 4;
static ID3D12Resource* g_stBuf = nullptr; static ID3D12Resource* g_stRb[ST_RB] = {}; static UINT64 g_stRbVal[ST_RB] = {}; static unsigned g_stRbSeq[ST_RB] = {}; static unsigned g_stSeq = 0, g_stDone = 0; static int g_stRbPos = 0;
static long g_stHarvested = 0, g_stSkipped = 0;
static std::vector<std::pair<ID3D12Resource*, int>> g_deferredRes; static std::mutex g_deferredResMx;
static void DeferResRelease(ID3D12Resource* r) { if (!r) return; std::lock_guard<std::mutex> lk(g_deferredResMx); g_deferredRes.push_back({ r, g_frame.load() }); }
static void FlushDeferredRes() {
    std::lock_guard<std::mutex> lk(g_deferredResMx); int now = g_frame.load();
    for (size_t i = 0; i < g_deferredRes.size();) { if (now - g_deferredRes[i].second >= 24) { g_deferredRes[i].first->Release(); g_deferredRes.erase(g_deferredRes.begin() + i); } else i++; }
}
static UINT g_mvW = 0, g_mvH = 0;
static const int MV_SETS = 16;
static const D3D12_RESOURCE_STATES kOutState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

#include "shadercache.inc"   // SNSC shader cache, pre-game warm-up + progress window, EnsureMvPipeline()
static F_CreateDXGIFactory GetOrigFactory1() { return oCreateDXGIFactory1; }   // v25: used by diag.inc

static std::mutex g_mvInitMx; static std::atomic<bool> g_mvPreIniting{false};
static bool InitMvPass(UINT W, UINT H) {
    std::lock_guard<std::mutex> imk(g_mvInitMx);
    if (g_mvPSO && g_mvOutA[0] && g_mvW == W && g_mvH == H) return true;
    if (g_mvFailed || !g_device) return false;
    g_mvFailed = true; DWORD tInit = GetTickCount();
    if (!EnsureMvPipeline(g_device)) return false;   // shaders come from the pre-built cache (compiled at run time only if there is none)
    HRESULT hr = S_OK;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = MV_DESC * MV_SETS; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!g_mvHeap && FAILED(g_device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_mvHeap))) { Log("MV: heap failed"); return false; }
    g_mvInc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = W; rd.Height = H; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* nm[MV_BUFSETS] = {}; ID3D12Resource* nd[MV_BUFSETS] = {};
    for (int i = 0; i < MV_BUFSETS; i++) {
        rd.Format = DXGI_FORMAT_R16G16_FLOAT;
        hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&nm[i]);
        if (FAILED(hr)) { Log("MV: mv texture 0x%08X", (unsigned)hr); break; }
        rd.Format = DXGI_FORMAT_R32_FLOAT;
        hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&nd[i]);
        if (FAILED(hr)) { Log("MV: depth texture 0x%08X", (unsigned)hr); break; }
    }
    if (FAILED(hr)) { for (int i = 0; i < MV_BUFSETS; i++) { if (nm[i]) nm[i]->Release(); if (nd[i]) nd[i]->Release(); } return false; }
    if (!g_stBuf) {   // 1.1.9: statistics buffer (independent of the resolution). Failure is not fatal: a NULL UAV is bound instead (shader writes are discarded)
        D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = ST_BYTES; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&g_stBuf))) { g_stBuf = nullptr; Log("Cortex: statistics buffer could not be created (quality statistics off)"); }
        else {
            D3D12_HEAP_PROPERTIES rp = {}; rp.Type = D3D12_HEAP_TYPE_READBACK; D3D12_RESOURCE_DESC rb = bd; rb.Flags = D3D12_RESOURCE_FLAG_NONE;
            for (int i = 0; i < ST_RB; i++) if (FAILED(g_device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_stRb[i]))) g_stRb[i] = nullptr;
            for (int i = 0; i < ST_RB; i++) g_stRbVal[i] = 0;
            g_brain.q.Reset(); Log("Cortex: quality statistics ready (%u bytes on the GPU, %d readback buffers)", (unsigned)ST_BYTES, ST_RB);
        }
    }
    // resolution change: the old buffers may still be in use by the GPU -> released a few frames later (v13 leaked them)
    for (int i = 0; i < MV_BUFSETS; i++) { DeferResRelease(g_mvOutA[i]); DeferResRelease(g_depthOutA[i]); g_mvOutA[i] = nm[i]; g_depthOutA[i] = nd[i]; g_setFirst[i] = true; }
    g_mvOut = g_mvOutA[0]; g_depthOut = g_depthOutA[0];
    g_mvW = W; g_mvH = H; g_mvFailed = false; g_forceReset = true; Log("MV pass ready (%ux%u, MV R16G16_FLOAT + depth R32_FLOAT, %d buffer sets) in %u ms", W, H, MV_BUFSETS, (unsigned)(GetTickCount() - tInit)); return true;
}
static DXGI_FORMAT VelSrvFormat(DXGI_FORMAT f) {   // v19: SRV format for the velocity input (the HLSL reads float2 for every one of these)
    switch (f) { case DXGI_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT; case DXGI_FORMAT_R16G16_SNORM: return DXGI_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT; default: return DXGI_FORMAT_R16G16_UNORM; } }
static DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; }
}
// 1.1.1: a view format that does not belong to the resource's format family leaves an UNDEFINED descriptor in the heap -> "SM Error accessing address 0x00..." (non-canonical VA) in the MV compute shader.
// Only formats the HLSL can really read as the intended data are accepted; anything else skips the MV pass (frame generation stays off for that frame) instead of crashing the GPU.
static bool VelViewOk(DXGI_FORMAT res, DXGI_FORMAT view) {
    if (res == view) return true;
    if (res == DXGI_FORMAT_R16G16_TYPELESS) return view == DXGI_FORMAT_R16G16_UNORM || view == DXGI_FORMAT_R16G16_FLOAT || view == DXGI_FORMAT_R16G16_SNORM;
    if (res == DXGI_FORMAT_R32G32_TYPELESS) return view == DXGI_FORMAT_R32G32_FLOAT;
    return false;
}
static bool DepthViewOk(DXGI_FORMAT res) {
    switch (res) {
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return true;
    default: return false; }
}
// 1.1.9 Cortex: read back every statistics snapshot whose fence has completed (oldest first). Never waits; a slot that is not done yet is simply looked at again next frame.
static void HarvestMvStats() {
    if (!g_stBuf || !g_ringFence) return;
    for (int guard = 0; guard < ST_RB; guard++) {
        int best = -1; const UINT64 done = g_ringFence->GetCompletedValue();
        for (int i = 0; i < ST_RB; i++) if (g_stRb[i] && g_stRbVal[i] != 0 && done >= g_stRbVal[i] && (best < 0 || (int)(g_stRbSeq[i] - g_stRbSeq[best]) < 0)) best = i;
        if (best < 0) return;
        void* ptr = nullptr; D3D12_RANGE rr = { 0, ST_BYTES };
        if (SUCCEEDED(g_stRb[best]->Map(0, &rr, &ptr)) && ptr) {
            uint32_t tmp[brain::kQBins * 8]; memcpy(tmp, ptr, sizeof tmp); D3D12_RANGE wr = { 0, 0 }; g_stRb[best]->Unmap(0, &wr);
            try { if (g_brain.q.Feed(tmp)) g_stHarvested++; } catch (...) {}
        }
        g_stRbVal[best] = 0;
    }
}
// Builds a private command list, runs the MV pass on the game's queue. Returns true if g_mvOut/g_depthOut were refreshed.
static bool RunMvPass(UINT W, UINT H, UINT VW, UINT VH, ID3D12Resource* vel, ID3D12Resource* depth) {   // W/H = size of the game's buffers (allocation), VW/VH = real view rect inside them (v20)
    if (!g_device || !g_queue || !vel || !depth) return false;
    if (!PinAlive(vel) || !PinAlive(depth)) {   // 1.1.2: the game already destroyed a pinned buffer -> never dispatch on it (see PinAlive)
        static int s_dead = 0; if (s_dead++ < 20) Log("MV pass SKIPPED: pinned %s %p was released by the game (stale pin) - waiting for new pins", PinAlive(vel) ? "depth" : "velocity", PinAlive(vel) ? (void*)depth : (void*)vel);
        return false; }
    { const char* w1 = nullptr; const char* w2 = nullptr; D3D12_RESOURCE_DESC vd0 = ResDesc(vel), dd0 = ResDesc(depth);
      if (!PinDescOk(vd0, &w1) || !PinDescOk(dd0, &w2)) {   // v29: never create SRVs on resources that cannot be viewed -> skip the MV pass (frame generation stays off this frame)
          static int s_bad = 0; if (s_bad++ < 20) Log("MV pass SKIPPED: pinned %s %p is not usable as a shader resource (%s) flags=0x%X samples=%u mips=%u array=%u fmt=%d",
              w1 ? "velocity" : "depth", w1 ? (void*)vel : (void*)depth, w1 ? w1 : w2, (unsigned)(w1 ? vd0.Flags : dd0.Flags), (unsigned)(w1 ? vd0.SampleDesc.Count : dd0.SampleDesc.Count),
              (unsigned)(w1 ? vd0.MipLevels : dd0.MipLevels), (unsigned)(w1 ? vd0.DepthOrArraySize : dd0.DepthOrArraySize), (int)(w1 ? vd0.Format : dd0.Format));
          return false; }
      if (!VelViewOk(vd0.Format, VelSrvFormat(vd0.Format)) || !DepthViewOk(dd0.Format)) {   // 1.1.1
          static int s_fb = 0; if (s_fb++ < 20) Log("MV pass SKIPPED: no valid shader-resource view format for velocity fmt=%d / depth fmt=%d (view would be undefined)", (int)vd0.Format, (int)dd0.Format);
          return false; } }
    if (!InitMvPass(W, H)) return false;
    ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; int ringSlot = -1;
    if (!g_ringFence) g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_ringFence);
    if (g_ringFence) {
        int s = g_ringPos % MV_RING;
        if (!g_ringAl[s]) {
            ID3D12CommandAllocator* a2 = nullptr; ID3D12GraphicsCommandList* c2 = nullptr;
            if (SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a2)) &&
                SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&c2))) { c2->Close(); g_ringAl[s] = a2; g_ringCl[s] = c2; g_ringVal[s] = 0; }
            else { if (c2) c2->Release(); if (a2) a2->Release(); }
        }
        if (g_ringAl[s] && g_ringFence->GetCompletedValue() >= g_ringVal[s] && SUCCEEDED(g_ringAl[s]->Reset()) && SUCCEEDED(g_ringCl[s]->Reset(g_ringAl[s], nullptr))) { al = g_ringAl[s]; cl = g_ringCl[s]; ringSlot = s; g_ringPos++; }
    }
    if (!cl) {   // ring slot still busy on the GPU (or ring creation failed): fall back to a one-off list
        if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&al))) return false;
        if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&cl))) { al->Release(); return false; }
    }
    int set = (g_setPos++) % MV_BUFSETS; g_mvOut = g_mvOutA[set]; g_depthOut = g_depthOutA[set]; bool firstUse = g_setFirst[set]; g_setFirst[set] = false;
    // input transitions (tracked states of the game's resources) -> compute-readable, restored afterwards
    D3D12_RESOURCE_BARRIER pre[8], post[8]; UINT nb = 0;
    struct In { ID3D12Resource* r; D3D12_RESOURCE_STATES want; const char* n; UINT planes; } ins[2] = {
        { vel, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "velocity", 1 },
        { depth, (D3D12_RESOURCE_STATES)(D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE), "depth", 2 } };
    auto add = [&](ID3D12Resource* res, UINT sub, UINT from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = res; b.Transition.Subresource = sub;
        b.Transition.StateBefore = (D3D12_RESOURCE_STATES)from; b.Transition.StateAfter = to; pre[nb] = b;
        b.Transition.StateBefore = to; b.Transition.StateAfter = (D3D12_RESOURCE_STATES)from; post[nb] = b; nb++; };
    static int s_log = 0;
    for (auto& in : ins) {
        UINT st[2] = { 0, 0 }; bool k[2] = { false, false };
        for (UINT p = 0; p < in.planes; p++) k[p] = GetSubState(in.r, p, &st[p]);
        if (s_log < 3) Log("barrier: %s tracked state plane0=%s0x%X plane1=%s0x%X", in.n, k[0] ? "" : "?", st[0], k[1] ? "" : "?", st[1]);
        if (in.planes == 1) {
            if (!k[0]) continue;
            if ((st[0] & in.want) == (UINT)in.want) continue;
            add(in.r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st[0], in.want);
        } else {
            if (!k[0] && !k[1]) continue;
            if (k[0] && k[1] && st[0] == st[1]) { if ((st[0] & in.want) != (UINT)in.want) add(in.r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st[0], in.want); }
            else for (UINT p = 0; p < 2; p++) if (k[p] && (st[p] & in.want) != (UINT)in.want) add(in.r, p, st[p], in.want);
        }
    }
    if (nb) oResBarrier(cl, nb, pre);
    if (!firstUse) { D3D12_RESOURCE_BARRIER u[2] = {}; for (int i = 0; i < 2; i++) { u[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; u[i].Transition.pResource = i ? g_depthOut : g_mvOut; u[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; u[i].Transition.StateBefore = kOutState; u[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; } oResBarrier(cl, 2, u); }
    int slot = (g_mvSlot++) % MV_SETS; UINT64 base = (UINT64)slot * MV_DESC * g_mvInc;
    D3D12_CPU_DESCRIPTOR_HANDLE c = CpuStart(g_mvHeap); c.ptr += (SIZE_T)base;
    D3D12_GPU_DESCRIPTOR_HANDLE g = GpuStart(g_mvHeap); g.ptr += base;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {}; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
    sv.Format = VelSrvFormat(ResDesc(vel).Format); g_device->CreateShaderResourceView(vel, &sv, c);
    c.ptr += g_mvInc; sv.Format = DepthSrvFormat(ResDesc(depth).Format); g_device->CreateShaderResourceView(depth, &sv, c);
    c.ptr += g_mvInc; D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {}; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; uv.Format = DXGI_FORMAT_R16G16_FLOAT; g_device->CreateUnorderedAccessView(g_mvOut, nullptr, &uv, c);
    c.ptr += g_mvInc; uv.Format = DXGI_FORMAT_R32_FLOAT; g_device->CreateUnorderedAccessView(g_depthOut, nullptr, &uv, c);
    { c.ptr += g_mvInc; D3D12_UNORDERED_ACCESS_VIEW_DESC su = {}; su.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; su.Format = DXGI_FORMAT_UNKNOWN; su.Buffer.NumElements = brain::kQBins * 8; su.Buffer.StructureByteStride = 4;
      g_device->CreateUnorderedAccessView(g_stBuf, nullptr, &su, c); }   // 1.1.9: statistics (g_stBuf == nullptr -> a NULL UAV: the shader's writes are discarded)
    struct { float m[16]; UINT dimP, fdimP; float sx, sy; float zA, zB; float f0, f1; } k; static_assert(sizeof k == 24 * 4, "24 root dwords");
    { std::lock_guard<std::mutex> lk(g_cam.camMx); memcpy(k.m, g_cam.c2p, sizeof k.m); MvDepthParams(g_cam.vtcNoAA, k.zA, k.zB); }
    k.dimP = VW | (VH << 16); k.fdimP = W | (H << 16); k.sx = (float)g_cfg.mvSX; k.sy = (float)g_cfg.mvSY;   // sizes < 65536
    if (g_cfg.brainStats) HarvestMvStats();   // 1.1.9: quality statistics of earlier frames (the fence says which are complete)
    {   // 1.1.8 brain v0: the falloff window of the shader. try/catch: the brain must never be able to break the MV pass -> any problem = the fixed 1.1.7 values
        k.f0 = 0.35f; k.f1 = 1.0f;
        try {
            brain::Sense bs = g_brainIn; memcpy(bs.c2p, k.m, sizeof bs.c2p); bs.zA = k.zA; bs.zB = k.zB; g_brain.enabled = g_cfg.brain != 0; g_brain.learn = g_cfg.brainLearn != 0;
            const brain::Mode pm = g_brain.mode; brain::Out bo = g_brain.Step(bs); g_brain.Publish(g_brainSnap);
            if (std::isfinite(bo.f0) && std::isfinite(bo.f1) && bo.f1 > bo.f0) { k.f0 = bo.f0; k.f1 = bo.f1; }
            static int s_bn = 0, s_bl = 0;   // log: every mode change (first 40) + one summary line about every 10 s of MV frames
            if ((g_brain.mode != pm && s_bn++ < 40) || (++s_bl % 600) == 0)
                Log("Cortex: %s cam=%.3f fall0=%.3f fall1=%.3f adapted=%d%% safe-holds=%d learn=%d predictor %s rms-error=%.4f (frame %d)", g_brain.mode == brain::MODE_OFF ? "OFF" : g_brain.mode == brain::MODE_SAFE ? "SAFE" : "ADAPT", g_brain.lastCam, k.f0, k.f1, (int)g_brainSnap.adaptedPct, (int)g_brainSnap.troubleHolds, (int)g_brainSnap.learnOn, g_brainSnap.predReady ? "ready" : "learning", (double)g_brainSnap.predErr, bs.frame);
            { static int s_ql = 0; if (g_cfg.brainStats && g_brain.q.Ready() && (++s_ql % 600) == 0)   // 1.1.9: ~10 s of MV frames: what the shader did to the pixels (compare brain=1 against brain=0 in the same scene)
                Log("Cortex quality [cortex=%d]: no-MV %.2f%% unfilled %.2f%% dilated %.2f%% faded %.2f%% faded-away %.2f%% velocity-rejected %.2f%% reprojected %.1f%% | LOST %.2f%% (of %u pixels/frame, %ld samples, %ld skipped)", g_cfg.brain ? 1 : 0,
                    100.0 * g_brainSnap.qHole, 100.0 * g_brainSnap.qUnfill, 100.0 * g_brainSnap.qDil, 100.0 * g_brainSnap.qFaded, 100.0 * g_brainSnap.qKill, 100.0 * g_brainSnap.qRej, 100.0 * g_brainSnap.qReproj, 100.0 * g_brainSnap.qLost, (unsigned)g_brain.q.lastTotal, g_stHarvested, g_stSkipped); }
        } catch (...) { k.f0 = 0.35f; k.f1 = 1.0f; }
    }
    ID3D12DescriptorHeap* hh[1] = { g_mvHeap }; cl->SetDescriptorHeaps(1, hh);
    cl->SetComputeRootSignature(g_mvRS); cl->SetPipelineState(g_mvPSO);
    cl->SetComputeRoot32BitConstants(0, 24, &k, 0); cl->SetComputeRootDescriptorTable(1, g);
    cl->Dispatch((W + 15) / 16, (H + 7) / 8, 1);   // v22: whole buffer (the part outside the view rect is zeroed by the shader)
    D3D12_RESOURCE_BARRIER o[2] = {}; for (int i = 0; i < 2; i++) { o[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; o[i].Transition.pResource = i ? g_depthOut : g_mvOut; o[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; o[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; o[i].Transition.StateAfter = kOutState; }
    oResBarrier(cl, 2, o);
    int rbSlot = -1;   // 1.1.9: snapshot of the cumulative statistics -> a free readback buffer (if none is free the frame is simply not sampled)
    if (g_stBuf && g_cfg.brainStats && g_ringFence) {
        for (int i = 0; i < ST_RB; i++) { const int sx = (g_stRbPos + i) % ST_RB; if (g_stRb[sx] && g_stRbVal[sx] == 0) { rbSlot = sx; break; } }
        if (rbSlot >= 0) {
            D3D12_RESOURCE_BARRIER sb = {}; sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; sb.Transition.pResource = g_stBuf; sb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            sb.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; sb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE; oResBarrier(cl, 1, &sb);
            cl->CopyBufferRegion(g_stRb[rbSlot], 0, g_stBuf, 0, ST_BYTES);
            sb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; sb.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; oResBarrier(cl, 1, &sb);
        } else g_stSkipped++;
    }
    if (nb) oResBarrier(cl, nb, post);
    cl->Close();
    ID3D12CommandList* lists[1] = { cl }; oExec(g_queue, 1, lists);
    UINT64 sigV = 0;
    if (ringSlot >= 0) { g_ringVal[ringSlot] = ++g_fenceNext; sigV = g_ringVal[ringSlot]; g_queue->Signal(g_ringFence, sigV); }
    else { DeferRelease(cl, al); if (rbSlot >= 0) { sigV = ++g_fenceNext; g_queue->Signal(g_ringFence, sigV); } }   // one-off list: a signal only for the statistics readback
    if (rbSlot >= 0) { if (sigV) { g_stRbVal[rbSlot] = sigV; g_stRbSeq[rbSlot] = ++g_stSeq; g_stRbPos = (rbSlot + 1) % ST_RB; } }
    if (s_log++ < 3) Log("MV pass submitted: frame=%d slot=%d buffer %ux%u view %ux%u transitions=%u c2p diag=%.5f %.5f %.5f %.5f", g_frame.load(), slot, W, H, VW, VH, nb, k.m[0], k.m[5], k.m[10], k.m[15]);
    return true;
}

static ID3D12Resource* EnsureDummyVel(UINT w, UINT h) {
    if (g_dummyVel && g_dummyW == w && g_dummyH == h) return g_dummyVel;
    if (!g_device || !w || !h) return nullptr;
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = DXGI_FORMAT_R16G16_UNORM; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = nullptr;   // created directly in the read state the MV pass uses (never transitioned; committed resources are zero-initialised = 'no velocity' for every pixel)
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, __uuidof(ID3D12Resource), (void**)&r);
    if (FAILED(hr) || !r) { static int nf = 0; if (nf++ < 3) Log("dummy velocity %ux%u: CreateCommittedResource failed 0x%08X", w, h, (unsigned)hr); return nullptr; }
    if (g_dummyVel) DeferResRelease(g_dummyVel);
    g_dummyVel = r; g_dummyW = w; g_dummyH = h; Log("dummy velocity created %ux%u (camera-only motion vectors: moving characters will get wrong MVs until a real velocity buffer is found)", w, h);
    return r;
}
// Drops candidate resources the game has already destroyed (only our own reference is left). v13 kept them forever (VRAM leak) and,
// because the use-counters only ever grew, an old dead depth/velocity buffer could stay "the best" forever after a level load / settings change -> stale MVs = ghosting.
static void PruneRes() {
    std::unique_lock<std::shared_mutex> lk(g_resMx); bool erased = false;
    for (auto it = g_res.begin(); it != g_res.end();) {
        auto& m = it->second;
        if (m.held && m.res) {
            m.res->AddRef(); ULONG c = m.res->Release();
            if (c <= 1) {
                void* key = it->first;
                bool wasPin = (g_pinVel == m.res) || (g_pinDepth == m.res);   // 1.1.2: our MV pass of the last frames may still be queued on the GPU with this buffer -> release it a few frames later
                if (g_pinVel == m.res) g_pinVel = nullptr;
                if (g_pinDepth == m.res) g_pinDepth = nullptr;
                for (auto r = g_rtvToRes.begin(); r != g_rtvToRes.end();) { if (r->second == key) r = g_rtvToRes.erase(r); else ++r; }
                for (auto r = g_dsvToRes.begin(); r != g_dsvToRes.end();) { if (r->second == key) r = g_dsvToRes.erase(r); else ++r; }
                { std::lock_guard<std::mutex> sl(g_stateMx); g_state.erase(key); }
                if (wasPin) DeferResRelease(m.res); else m.res->Release();
                it = g_res.erase(it); erased = true; continue;
            }
        }
        ++it;
    }
    if (erased) { std::vector<const void*> keep; keep.reserve(g_res.size()); for (auto& kv : g_res) keep.push_back(kv.first); g_resFilter.Rebuild(keep); }   // 1.1.0
}
static void UpdatePins() {
    int fr = g_frame.load();
    if ((fr % 30) == 0) PruneRes();
    else if ((g_pinVel && !PinAlive(g_pinVel)) || (g_pinDepth && !PinAlive(g_pinDepth))) {   // 1.1.2: a pinned buffer was destroyed by the game: drop it NOW, not up to 29 frames later
        static int s_early = 0; if (s_early++ < 20) Log("pins: velocity %p / depth %p released by the game at frame %d -> pruned immediately", (void*)g_pinVel, (void*)g_pinDepth, fr);
        PruneRes();
        if (g_pinVel && !PinAlive(g_pinVel)) g_pinVel = nullptr; if (g_pinDepth && !PinAlive(g_pinDepth)) g_pinDepth = nullptr;   // (not tracked by PruneRes: never keep a dead pin)
        g_forceReset = true; }
    if (g_pinVel && g_pinDepth && (fr % 8) != 0) return;      // pins are stable: re-evaluate every 8 frames only
    ID3D12Resource* bestVel = nullptr, * bestDep = nullptr, * bestVelT = nullptr; int bv = -1, bd = -1, curV = -1, curD = -1, bvT = -1;
    { std::unique_lock<std::shared_mutex> lk(g_resMx);
      for (auto& kv : g_res) { auto& m = kv.second; if (!m.cand || !IsInternal(m.w, m.h)) continue;
        int window = m.useClear.exchange(0) + m.useSetRT.exchange(0) * 2 + m.useCopySrc.exchange(0) + m.useCopyDst.exchange(0) + m.useSRV.exchange(0);
        m.score = (m.score * 3) / 4 + window;                  // recent activity counts, old activity fades (v13: counters only ever grew)
        if (m.res == g_pinDepth) curD = m.score;
        if (m.res == g_pinVel) curV = m.score;
        if ((m.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && m.score > bd) { bd = m.score; bestDep = m.res; }
        if (m.fmt == DXGI_FORMAT_R16G16_UNORM && m.score > bv) { bv = m.score; bestVel = m.res; }
        else if (m.fmt == DXGI_FORMAT_R16G16_TYPELESS && m.score > bvT) { bvT = m.score; bestVelT = m.res; } } }   // v18: typeless velocity only as a fallback (UE4 behaviour unchanged)
    if (!bestVel && bestVelT) { bestVel = bestVelT; bv = bvT; }
    // hysteresis: keep the current pin unless another resource is clearly (1.5x) busier
    ID3D12Resource* nv = (g_pinVel && curV >= 0 && curV * 3 >= bv * 2) ? g_pinVel : bestVel;
    ID3D12Resource* nd = (g_pinDepth && curD >= 0 && curD * 3 >= bd * 2) ? g_pinDepth : bestDep;
    // v29: last line of defence (hysteresis may keep an old pin): a pin that cannot be viewed as a shader resource is dropped
    { auto bad = [&](ID3D12Resource*& r, const char* n) { if (!r) return; const char* why = nullptr; D3D12_RESOURCE_DESC d = ResDesc(r); if (PinDescOk(d, &why)) return;
          static int s_rj = 0; if (s_rj++ < 20) Log("pins: %s %p rejected (%s) flags=0x%X samples=%u mips=%u array=%u fmt=%d", n, (void*)r, why, (unsigned)d.Flags, (unsigned)d.SampleDesc.Count, (unsigned)d.MipLevels, (unsigned)d.DepthOrArraySize, (int)d.Format); r = nullptr; };
      bad(nv, "velocity"); bad(nd, "depth"); }
    static int s_velSince = -1; static bool s_velCensus = false;
    // v19: a velocity buffer that cannot be paired with the depth buffer (size) counts as 'not found'
    if (nv && nd) { D3D12_RESOURCE_DESC a0 = ResDesc(nv), b0 = ResDesc(nd);
      if (a0.Width != b0.Width || a0.Height != b0.Height) { bool pair = false; std::shared_lock<std::shared_mutex> lk(g_resMx);
        for (auto& kv : g_res) { auto& m = kv.second; if (m.cand && IsVelFmt(m.fmt) && m.w == (UINT)b0.Width && m.h == b0.Height) { pair = true; break; } }
        if (!pair) nv = nullptr; } }
    if (!nv && nd) {
        if (s_velSince < 0) s_velSince = fr;
        if (g_cfg.velFallback && g_cfg.stage >= 2 && fr - s_velSince >= g_cfg.velWait) {
            if (!s_velCensus) { s_velCensus = true; Log("NO velocity buffer found %d frames after the depth buffer (vel format accepted: R16G16_UNORM/TYPELESS%s) -> camera-only fallback", fr - s_velSince, g_cfg.velFmt ? " + velfmt" : ""); CensusLog("no velocity"); }
            D3D12_RESOURCE_DESC dd0 = ResDesc(nd); ID3D12Resource* dm = EnsureDummyVel((UINT)dd0.Width, dd0.Height); if (dm) nv = dm;
        }
    } else if (nv) { if (s_velSince >= 0 && g_pinVel == g_dummyVel && g_dummyVel && nv != g_dummyVel) Log("real velocity buffer %p found -> dummy velocity dropped", (void*)nv); s_velSince = -1; }
    // v18: the MV pass needs velocity and depth of the SAME size (otherwise frame generation silently never starts): if they differ, take the busiest velocity buffer that matches the depth buffer
    if (nv && nd) { D3D12_RESOURCE_DESC a = ResDesc(nv), b = ResDesc(nd);
      if (a.Width != b.Width || a.Height != b.Height) {
        ID3D12Resource* alt = nullptr; int as = -1; std::shared_lock<std::shared_mutex> lk(g_resMx);
        for (auto& kv : g_res) { auto& m = kv.second; if (!m.cand || !IsVelFmt(m.fmt) || m.w != (UINT)b.Width || m.h != b.Height) continue; if (m.score > as) { as = m.score; alt = m.res; } }
        static int s_mm = 0; if (s_mm++ < 10) Log("pins: velocity %llux%u differs from depth %llux%u -> %s", (unsigned long long)a.Width, a.Height, (unsigned long long)b.Width, b.Height, alt ? "using a velocity buffer of the depth size" : "no velocity buffer of that size (yet)");
        if (alt) nv = alt; } }
    if (nv != g_pinVel || nd != g_pinDepth) { static int s_pl = 0; if (s_pl++ < 200) { D3D12_RESOURCE_DESC vv = nv ? ResDesc(nv) : D3D12_RESOURCE_DESC{}, dd2 = nd ? ResDesc(nd) : D3D12_RESOURCE_DESC{};
        Log("pins (frame %d): velocity %p %llux%u fmt=%d flags=0x%X samples=%u mips=%u array=%u | depth %p %llux%u fmt=%d flags=0x%X samples=%u mips=%u array=%u", fr, (void*)nv, (unsigned long long)vv.Width, vv.Height, (int)vv.Format, (unsigned)vv.Flags, (unsigned)vv.SampleDesc.Count, (unsigned)vv.MipLevels, (unsigned)vv.DepthOrArraySize,
            (void*)nd, (unsigned long long)dd2.Width, dd2.Height, (int)dd2.Format, (unsigned)dd2.Flags, (unsigned)dd2.SampleDesc.Count, (unsigned)dd2.MipLevels, (unsigned)dd2.DepthOrArraySize); }
      // v28: swapping the depth buffer for another one of the SAME size does not need a DLSS-G history reset (DLSS-G only ever sees our own copy g_depthOut). v27 reset on every swap:\n      // 44 resets in one session (UE5 rotates its pooled depth targets) = a visible hitch each time. Velocity change / size change / first pin still reset.
      bool needReset = (nv != g_pinVel) || !g_pinDepth || !nd;
      if (!needReset && g_pinDepth && nd) { D3D12_RESOURCE_DESC o = ResDesc(g_pinDepth), n2 = ResDesc(nd); if (o.Width != n2.Width || o.Height != n2.Height) needReset = true; }
      if (g_pinVel || g_pinDepth) Log("pins changed at frame %d: vel %p -> %p, depth %p -> %p (%s)", fr, (void*)g_pinVel, (void*)nv, (void*)g_pinDepth, (void*)nd, needReset ? "frame generation is reset" : "same-size depth swap: no reset");
      if (needReset) g_forceReset = true; }
    g_pinVel = nv; g_pinDepth = nd;
    if (nd) { D3D12_RESOURCE_DESC dd = ResDesc(nd); if ((int)dd.Width != g_effW.load() || (int)dd.Height != g_effH.load()) { g_effW = (int)dd.Width; g_effH = (int)dd.Height; Log("render size from pinned depth buffer: %dx%d", g_effW.load(), g_effH.load()); } }
}

// ------------------------------------------------------------------ 4x4 helpers + constants
static bool Inv4(const float* m, float* out) {
    double a[16], inv[16]; for (int i = 0; i < 16; i++) a[i] = m[i];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (fabs(det) < 1e-30) return false;
    det = 1.0 / det; for (int i = 0; i < 16; i++) out[i] = (float)(inv[i] * det); return true;
}
static void ToSl(const float* m, sl::float4x4& o) { for (int r = 0; r < 4; r++) o.row[r] = sl::float4(m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]); }
static bool BuildConstants(sl::Constants& c, bool reset) {
    float vtc[16], c2p[16], j[2]; { std::lock_guard<std::mutex> lk(g_cam.camMx); memcpy(vtc, g_cam.vtcNoAA, sizeof vtc); memcpy(c2p, g_cam.c2p, sizeof c2p); j[0] = g_cam.jitNX * (float)EffW(); j[1] = g_cam.jitNY * (float)EffH(); }
    float inv1[16], inv2[16];
    if (!Inv4(vtc, inv1)) return false;
    if (!Inv4(c2p, inv2)) {   // 1.1.4: a non-invertible ClipToPrevClip used to make this return false EVERY frame -> frame generation never started (log: 'FG not ready' for 15000+ frames, ON immediately after the candidate switch)
        static int s_sing = 0; if (s_sing++ < 5) Log("BuildConstants: ClipToPrevClip is singular -> identity used (camera-only motion off)");
        for (int i = 0; i < 16; i++) c2p[i] = ((i % 5) == 0) ? 1.f : 0.f;
        if (!Inv4(c2p, inv2)) return false;
    }
    ToSl(vtc, c.cameraViewToClip); ToSl(inv1, c.clipToCameraView); ToSl(c2p, c.clipToPrevClip); ToSl(inv2, c.prevClipToClip);
    c.jitterOffset = sl::float2(j[0], j[1]);
    c.mvecScale = sl::float2(1.0f / (float)EffW(), 1.0f / (float)EffH());
    c.cameraPinholeOffset = sl::float2(0.f, 0.f);
    c.cameraPos = sl::float3(0.f, 0.f, 0.f); c.cameraUp = sl::float3(0.f, 1.f, 0.f); c.cameraRight = sl::float3(1.f, 0.f, 0.f); c.cameraFwd = sl::float3(0.f, 0.f, 1.f);
    float zA, zB; MvDepthParams(vtc, zA, zB); const bool revZ = zB > 0.f;
    float nearP = revZ ? zB / (1.f - zA) : -zB / zA; if (!(nearP > 0.f) || !std::isfinite(nearP)) nearP = 10.f;   // reverse: A + B/n = 1, standard: A + B/n = 0
    c.cameraNear = nearP; c.cameraFar = (float)g_cfg.farPlane;
    c.cameraFOV = 2.0f * atanf(1.0f / vtc[5]); c.cameraAspectRatio = vtc[5] / vtc[0];
    c.depthInverted = revZ ? sl::Boolean::eTrue : sl::Boolean::eFalse; c.cameraMotionIncluded = sl::Boolean::eTrue; c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse; c.orthographicProjection = sl::Boolean::eFalse; c.motionVectorsDilated = sl::Boolean::eTrue;   /* shader dilates silhouettes (SN_DILATE=1) */ c.motionVectorsJittered = sl::Boolean::eFalse;
    return true;
}

// ------------------------------------------------------------------ per-frame logic (runs inside the Present hook)
struct FrameCtx { sl::FrameToken* tok = nullptr; };
static sl::FrameToken* g_nextTok = nullptr;   // reflexplace=1: token that was already used for slReflexSleep/SimulationStart at the end of the previous Present
static std::atomic<bool> g_deviceLost{false};
static bool g_fgSusp = false;   // v24: FG paused by fgminfps (also read by the Reflex sleep gate)
static int g_lastOnFrame = -1; static bool g_wasOn = false; static int g_stateLog = 0; static bool g_loggedSupport = false;
static UINT g_scW = 0, g_scH = 0;
// ---- v25: state shared with the overlay / diagnostics (written by OnPresentBeginCore on the render thread, read for display / reports only)
static bool g_everOn = false;                         // frame generation has been switched on at least once
static std::atomic<double> g_fgRatio{ 1.0 };         // measured: frames presented per game frame (2.0 = 2x frame generation)
static std::atomic<int> g_effMult{ 2 };               // 1.0.0: multiplier in use (= mult, or the one picked by target-fps mode)
static unsigned g_maxGen = 0;                         // numFramesToGenerateMax reported by DLSS-G (0 = not known yet)
static unsigned g_lastStatus = 0, g_stMinWH = 0; static unsigned long long g_stVramMB = 0; static bool g_haveState = false; static std::atomic<bool> g_vramReq{ true };   // v30: VRAM estimate is requested only on demand
static int g_lastTagRes = -1, g_lastConstRes = -1, g_lastOptRes = -1;
static std::atomic<int> g_busyFrames{ 0 }, g_scene3dFrames{ 0 };   // frames that rendered a lot (3D) / frames with a depth buffer pinned
static const char* g_whyNot = "starting";            // why frame generation is not on right now (shown in the menu)
static bool g_slDevSet = false; static int g_slDevTries = 0;
static bool g_swapD3D12 = true; static UINT g_scBufs = 0; static int g_scEffect = 0;
static void ApplyReflexOptions(const char* why);
static int CurMult();   // 1.0.0
static int EffectiveBaseLimit();                                   // v27: Reflex base-fps limit incl. the output fps cap
static void EnsureDrawHooks(); static void HudCalReset(); static int HudCalVotes();
static void BundleStart(); static bool BundlePoll(std::string& msg, bool& bad);   // crash.inc
static std::atomic<int> g_refreshHz{ 0 };                           // refresh rate of the monitor the game window is on (0 = unknown)
#include "overlay.inc"   // v25: in-game overlay + menu (keys, HUD, D3D12 text renderer), DiagRuntimeFill

#include "crash.inc"   // v27: crash mini-dumps + support zip

static void LogSupport() {
    if (g_loggedSupport || !p_slIsFeatureSupported) return; g_loggedSupport = true;
    HMODULE mdx = GetModuleHandleW(L"dxgi.dll"); if (!mdx) return;
    auto pCF = (F_CreateDXGIFactory)GetProcAddress(mdx, "CreateDXGIFactory1"); if (!pCF) return;
    // note: this goes through our hook -> Streamline's proxy factory, which is fine for EnumAdapters/GetDesc
    IDXGIFactory1* f = nullptr; if (FAILED(pCF(__uuidof(IDXGIFactory1), (void**)&f)) || !f) return;
    IDXGIAdapter* ad = nullptr; std::string det; bool any = false, anyChecked = false; sl::Result firstBad = sl::Result::eOk;
    for (UINT i = 0; f->EnumAdapters(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC d = {}; ad->GetDesc(&d);
        sl::AdapterInfo ai{}; ai.deviceLUID = (uint8_t*)&d.AdapterLuid; ai.deviceLUIDSizeInBytes = sizeof(LUID);
        sl::Result r = p_slIsFeatureSupported(sl::kFeatureDLSS_G, ai);
        char nm[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, nm, sizeof nm, nullptr, nullptr);
        Log("DLSS-G supported on adapter %u '%s' -> %d %s", i, nm, (int)r, SlStr(r));
        det += Fmt("  adapter %u '%s' (vendor 0x%04X): %s\n", i, nm, d.VendorId, r == sl::Result::eOk ? "SUPPORTED" : SlStr(r));
        if (d.VendorId == 0x10DE) { anyChecked = true; if (r == sl::Result::eOk) any = true; else if (firstBad == sl::Result::eOk) firstBad = r; }   // only NVIDIA adapters count (WARP / iGPU are always 'not supported')
        ad->Release();
    }
    f->Release();
    // Streamline's own requirement report (OS / driver versions, HAGS, V-Sync)
    if (g_sl) { typedef sl::Result(*F_Req)(sl::Feature, sl::FeatureRequirements&); auto fr = (F_Req)GetProcAddress(g_sl, "slGetFeatureRequirements");
        if (fr) { sl::FeatureRequirements rq{}; sl::Result rr = fr(sl::kFeatureDLSS_G, rq);
            if (rr == sl::Result::eOk) { bool drvLow = rq.driverVersionDetected && rq.driverVersionRequired && rq.driverVersionRequired > rq.driverVersionDetected; bool osLow = rq.osVersionDetected && rq.osVersionRequired && rq.osVersionRequired > rq.osVersionDetected;
                std::string rd = Fmt("flags=0x%X (D3D12=%d, HAGS required=%d, V-Sync must be off=%d) | OS detected %s required %s | driver detected %s required %s", (unsigned)rq.flags, ((uint32_t)rq.flags & (uint32_t)sl::FeatureRequirementFlags::eD3D12Supported) != 0, ((uint32_t)rq.flags & (uint32_t)sl::FeatureRequirementFlags::eHardwareSchedulingRequired) != 0, ((uint32_t)rq.flags & (uint32_t)sl::FeatureRequirementFlags::eVSyncOffRequired) != 0,
                    rq.osVersionDetected.toStr().c_str(), rq.osVersionRequired.toStr().c_str(), rq.driverVersionDetected.toStr().c_str(), rq.driverVersionRequired.toStr().c_str());
                Log("DLSS-G requirements: %s", rd.c_str());
                DiagSet("sl_req", (drvLow || osLow) ? DS_FAIL : DS_OK, "Streamline DLSS-G requirements", rd, drvLow ? SlFixText(sl::Result::eErrorDriverOutOfDate) : osLow ? SlFixText(sl::Result::eErrorOSOutOfDate) : "", false); }
            else DiagSet("sl_req", DS_INFO, "Streamline DLSS-G requirements", Fmt("slGetFeatureRequirements -> %d %s", (int)rr, SlStr(rr))); } }
    if (anyChecked && !any) { g_compatBlocked = true; DiagFatal("support", "DLSS Frame Generation supported by Streamline", det, SlFixText(firstBad)); }
    else if (any) DiagSet("support", DS_OK, "DLSS Frame Generation supported by Streamline", det);
    else DiagSet("support", DS_WARN, "DLSS Frame Generation supported by Streamline", det + "  (no NVIDIA adapter was checked)");
}
// Streamline docs: slGetFeatureFunction needs the device to be set first. In the log the interposer never got it
// (UE4 creates + destroys probe devices), so we hand it the live (proxy) device from the swap chain explicitly, once.
static void EnsureSlDevice(IDXGISwapChain* sc) {
    if (g_slDevSet || g_slDevTries >= 5 || !g_sl || !sc) return; g_slDevTries++;
    typedef sl::Result(*F_slSetD3DDevice)(void*);
    auto fn = (F_slSetD3DDevice)GetProcAddress(g_sl, "slSetD3DDevice");
    if (!fn) { Log("slSetD3DDevice export missing"); g_slDevTries = 99; return; }
    ID3D12Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) { Log("swapchain->GetDevice failed"); return; }
    sl::Result r = fn((void*)dev);
    Log("slSetD3DDevice(%p) -> %d %s", (void*)dev, (int)r, SlStr(r));
    dev->Release();
    if (r == sl::Result::eOk) g_slDevSet = true;
}
// Plugins (incl. DLSS-G) only start once Streamline knows the device, and DLSS-G must see CreateSwapChain to take over the swap chain.
// So hand the device to Streamline from the queue that is passed to CreateSwapChain, BEFORE the swap chain is created.
static void EnsureSlDeviceFromQueue(IUnknown* queueUnk) {
    if (g_slDevSet || !g_sl || !queueUnk) return;
    typedef sl::Result(*F_slSetD3DDevice)(void*);
    auto fn = (F_slSetD3DDevice)GetProcAddress(g_sl, "slSetD3DDevice");
    if (!fn) { Log("slSetD3DDevice export missing"); return; }
    ID3D12CommandQueue* cq = nullptr;
    if (FAILED(queueUnk->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&cq)) || !cq) { Log("EnsureSlDeviceFromQueue: not a D3D12 queue"); return; }
    ID3D12Device* dev = nullptr;
    if (SUCCEEDED(cq->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) && dev) {
        void* nat = nullptr; ID3D12Device* use = dev;
        if (p_slGetNativeInterface && p_slGetNativeInterface((void*)dev, &nat) == sl::Result::eOk && nat) use = (ID3D12Device*)nat;
        sl::Result r = fn((void*)use);
        Log("slSetD3DDevice(%p) BEFORE CreateSwapChain -> %d %s", (void*)use, (int)r, SlStr(r));
        if (r == sl::Result::eOk) g_slDevSet = true;
        dev->Release();
    }
    cq->Release();
}
// 1.0.0: multiplier actually requested from DLSS-G (target-fps mode picks it, otherwise the config value), always clamped to what the GPU supports
static int CurMult() {
    int m = g_cfg.targetFps > 0 ? g_effMult.load() : g_cfg.mult; if (m < 2) m = 2;
    if (g_maxGen && m > (int)g_maxGen + 1) m = (int)g_maxGen + 1;
    return m;
}
static void UpdateAutoMult(int fr) {
    if (g_cfg.targetFps <= 0) { if (g_effMult.load() != g_cfg.mult) g_effMult = std::max(2, g_cfg.mult); return; }
    static int s_last = -100000; static bool s_init = false;
    if (!s_init) { s_init = true; g_effMult = std::max(2, g_cfg.mult); }
    if (!g_maxGen || !g_wasOn || g_fgSusp || fr - s_last < 120) return;   // needs the GPU limit, a running FG and at least ~2 s between changes (every change = a short hitch in DLSS-G)
    double base = g_st.fps; if (!(base > 1.0)) return;
    int cur = g_effMult.load(), nm = SnPickMult(base, g_cfg.targetFps, (int)g_maxGen + 1, cur);
    if (nm != cur) { g_effMult = nm; s_last = fr; Log("target-fps: base %.1f fps, target %d -> multiplier %dx (was %dx)", base, g_cfg.targetFps, nm, cur); if (g_slRuntimeOk) ApplyReflexOptions("target-fps multiplier"); }
}
static int g_appliedLimit = -1;
// v27: base-fps limit for Reflex = user's basefpslimit and/or (output fps cap / frames per game frame)
static int EffectiveBaseLimit() {
    int mult = CurMult();
    return SnBaseLimit(SnResolveOutCap(g_cfg.fpsCap, g_refreshHz.load()), g_cfg.baseFpsLimit, mult, g_wasOn && !g_fgSusp);
}
static void UpdateRefreshRate(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d = {}; if (!sc || FAILED(sc->GetDesc(&d)) || !d.OutputWindow) return;
    HMONITOR mon = MonitorFromWindow(d.OutputWindow, MONITOR_DEFAULTTONEAREST); MONITORINFOEXW mi = {}; mi.cbSize = sizeof mi; if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    DEVMODEW dm = {}; dm.dmSize = sizeof dm; if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return;
    int hz = (int)dm.dmDisplayFrequency; if (hz <= 1) hz = 0;
    if (hz != g_refreshHz.load()) { g_refreshHz = hz; Log("display refresh rate of the game's monitor: %d Hz -> fpscap auto = %d fps output", hz, SnAutoOutCap(hz)); }
}
// v25: also called from the overlay when the base-fps cap is changed in the menu
static void ApplyReflexOptions(const char* why) {
    if (!p_ReflexSetOptions) return;
    sl::ReflexOptions ro{}; ro.mode = g_cfg.reflexMode == 0 ? sl::ReflexMode::eOff : g_cfg.reflexMode == 2 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency; ro.useMarkersToOptimize = true;
    int lim = 0; g_appliedLimit = EffectiveBaseLimit();   // 1.1.3: no frame limiter (it only works through slReflexSleep, which is not called any more)
    sl::Result r = p_ReflexSetOptions(ro); Log("slReflexSetOptions(%s, base cap=%d fps | basefpslimit=%d fpscap=%d refresh=%d) [%s] -> %d %s", SnReflexModeName(g_cfg.reflexMode), lim, g_cfg.baseFpsLimit, g_cfg.fpsCap, g_refreshHz.load(), why, (int)r, SlStr(r));
}
static bool InitSlRuntime() {
    if (g_slRuntimeOk) return true;
    static int tries = 0; if (tries++ > 5) return false;
    auto get = [&](sl::Feature f, const char* n, void*& fn) { sl::Result r = p_slGetFeatureFunction(f, n, fn); if (r != sl::Result::eOk) Log("slGetFeatureFunction(%s) -> %d %s", n, (int)r, SlStr(r)); return r == sl::Result::eOk; };
    bool ok = true;
    ok &= get(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void*&)p_DLSSGSetOptions);
    get(sl::kFeatureDLSS_G, "slDLSSGGetState", (void*&)p_DLSSGGetState);
    ok &= get(sl::kFeaturePCL, "slPCLSetMarker", (void*&)p_PCLSetMarker);
    ok &= get(sl::kFeatureReflex, "slReflexSetOptions", (void*&)p_ReflexSetOptions);
    LogSupport();
    if (!ok) { Log("Streamline runtime init incomplete (try %d)", tries); DiagSet("sl_runtime", tries >= 5 ? DS_FAIL : DS_WARN, "Streamline plugins (DLSS-G / Reflex / PCL)", Fmt("slGetFeatureFunction failed (try %d of 6): DLSS-G options=%p state=%p PCL marker=%p Reflex options=%p", tries, (void*)p_DLSSGSetOptions, (void*)p_DLSSGGetState, (void*)p_PCLSetMarker, (void*)p_ReflexSetOptions), SlFixText(sl::Result::eErrorFeatureFailedToLoad)); return false; }
    ApplyReflexOptions("start-up");
    DiagSet("sl_runtime", DS_OK, "Streamline plugins (DLSS-G / Reflex / PCL)", "all plugin functions resolved");
    g_slRuntimeOk = true; return true;
}
static void Marker(sl::PCLMarker m, const FrameCtx& c) {
    if (!(p_PCLSetMarker && c.tok)) return;
    sl::Result r = p_PCLSetMarker(m, *c.tok);
    static int bad = 0; if (r != sl::Result::eOk && bad++ < 10) Log("slPCLSetMarker(%d) -> %d %s", (int)m, (int)r, SlStr(r));
}

static LARGE_INTEGER g_qf = {};
static inline double NowMs() { if (!g_qf.QuadPart) QueryPerformanceFrequency(&g_qf); LARGE_INTEGER n; QueryPerformanceCounter(&n); return (double)n.QuadPart * 1000.0 / (double)g_qf.QuadPart; }
struct PreInitArg { UINT w, h; };
static DWORD WINAPI MvPreInitThread(LPVOID p) { PreInitArg a = *(PreInitArg*)p; delete (PreInitArg*)p; t_prewarm = true; try { InitMvPass(a.w, a.h); } catch (...) {} t_prewarm = false; g_mvPreIniting = false; return 0; }
static double g_obStart = 0, g_obMs = 0, g_tSleep = 0, g_tPins = 0, g_tMv = 0, g_tPrune = 0;   // time spent in OnPresentBegin (= our own per-frame overhead) of the last frame
static FrameCtx OnPresentBeginCore(IDXGISwapChain* sc) {
    g_obStart = NowMs(); g_obMs = 0; g_tSleep = g_tPins = g_tMv = g_tPrune = 0;
    { static long s_lastCbv = 0; long c = g_cbvCalls.load(); g_cbvPerFrame = c - s_lastCbv; s_lastCbv = c; }
    FrameCtx ctx;
    int cur = g_frame.load(); bool hudOk = g_hudStamp.load() == cur && cur > 0 && g_hudless && g_hudW == g_dispW && g_hudH == g_dispH;   // v28: size must equal the back buffer
    int fr = ++g_frame; int bbd = g_bbDraws.exchange(0);
    RefreshScBuffers(sc, fr);   // v28
    if (g_cbvPerFrame.load() > 500) g_busyFrames++; if (g_pinDepth) g_scene3dFrames++;   // v25: diagnostics (is a 3D scene rendering?)
    // frame time (base fps) + maintenance
    static LARGE_INTEGER s_qf = {}, s_last = {}; static double s_ema = 16.7;
    static int s_stallHold = 0;   // 1.1.2: frames during which frame generation / the MV pass stay off after a long stall (loading screen, level change, device hiccup)
    if (!s_qf.QuadPart) QueryPerformanceFrequency(&s_qf);
    { LARGE_INTEGER n; QueryPerformanceCounter(&n); double dtMs = s_last.QuadPart ? (double)(n.QuadPart - s_last.QuadPart) * 1000.0 / (double)s_qf.QuadPart : 0.0; s_last = n;
      if (dtMs > 0.0 && dtMs < 1000.0) s_ema += (dtMs - s_ema) * 0.05;
      if (dtMs > 200.0) s_stallHold = 10;   // 1.1.2: the game is re-creating its render targets right now: do not touch its (possibly just destroyed / re-used) depth buffer, do not feed DLSS-G a half-built frame
      if (dtMs > 250.0) { g_forceReset = true; static int nh = 0; if (nh++ < 20) Log("hitch %.0f ms at frame %d -> frame generation reset", dtMs, fr); }   // after a long stall the history is useless
      g_gov.enabled = g_cfg.brain != 0 && g_cfg.brainLoad != 0; g_gov.Frame(fr, dtMs, s_ema);
      { if (g_cfg.brain && g_cfg.ezda) ezda::calm.store(g_gov.Calm() ? ezda::calm.load() + 1 : 0);   // 1.1.9 E.Z.D.A.: how calm is the game right now (read by the pipeline-cache thread)
        ezda::frameTick.store(GetTickCount64());
        if (fr > 0 && (fr % 3000) == 0 && g_cfg.brain && g_cfg.ezda) {
            const uint64_t nowT = GetTickCount64(), sinceT = ezda::pendSince.load(); const long n = ezda::storeN.load();
            Log("E.Z.D.A.: archive runs calm %ld idle %ld deadline %ld memory %ld (fixed-cadence runs %ld) | slices %ld | waiting %u KB (oldest %.1f s) | PsoStore on the game thread: %ld stores, avg %.3f ms, max %.3f ms (frame %d)",
                ezda::runs[ezda::R_CALM].load(), ezda::runs[ezda::R_IDLE].load(), ezda::runs[ezda::R_DEADLINE].load(), ezda::runs[ezda::R_MEMORY].load(), ezda::legacy.load(), ezda::slices.load(),
                (unsigned)(ezda::pendBytes.load() >> 10), (ezda::pendBytes.load() && sinceT) ? (double)(nowT - sinceT) / 1000.0 : 0.0, n, n ? (double)ezda::storeUs.load() / 1000.0 / (double)n : 0.0, (double)ezda::storeMaxUs.load() / 1000.0, fr); } }   // brain v1: learned load governor (pure math, a few dozen flops)
      if ((fr % 30) == 0) g_gov.Publish(g_govSnap);
      if (g_gov.enabled && fr > 0 && (fr % 3000) == 0) Log("Governor: pressure=%.2f jitter=%.2f credit=%.2fms own-jobs=%.3f ms/s | learned cost ms prune=%.3f state=%.3f refresh=%.3f rate=%.3f | runs %d/%d/%d/%d deferred %d/%d/%d/%d forced %d/%d/%d/%d (frame %d)", (double)g_govSnap.pressure, (double)g_govSnap.jitter, (double)g_govSnap.credit, (double)g_govSnap.spentMsPerSec, (double)g_govSnap.cost[0], (double)g_govSnap.cost[1], (double)g_govSnap.cost[2], (double)g_govSnap.cost[3], g_govSnap.runs[0], g_govSnap.runs[1], g_govSnap.runs[2], g_govSnap.runs[3], g_govSnap.defers[0], g_govSnap.defers[1], g_govSnap.defers[2], g_govSnap.defers[3], g_govSnap.forced[0], g_govSnap.forced[1], g_govSnap.forced[2], g_govSnap.forced[3], fr); }
    FlushDeferredRes();
    HudCalOnPresent(fr); AcLateCheck(fr); if (fr == 300 || fr == 1800) CrashChain();   // v27
    if (fr == 10 || g_gov.Due(brain::T_REFRESH, fr)) { double tg0 = NowMs(); UpdateRefreshRate(sc); g_gov.Done(brain::T_REFRESH, fr, NowMs() - tg0); }   // brain v1: cadence chosen by the governor (disabled = every 300 frames, as before)
    UpdateViewRect(fr);   // v20
    { const bool pruneUrgent = g_bufBytes > (UINT64)g_cfg.bufMaxMB * (1ull << 20) / 100 * 75;   // brain v1: registry above 75 % of its byte cap -> the governor must not delay the prune (unlocked read of a counter, only used as a hint)
      if (g_gov.Due(brain::T_PRUNE, fr, pruneUrgent)) { double tp0 = NowMs(); { std::unique_lock<std::shared_mutex> lkb(g_bufMx); PruneBuffersLocked(24); } g_tPrune = NowMs() - tp0; g_gov.Done(brain::T_PRUNE, fr, g_tPrune); } }   // v23: small slices (was: everything every 120 frames)
    if (g_cfg.renderW <= 0 && (fr % 60) == 0) { DXGI_SWAP_CHAIN_DESC d = {}; if (SUCCEEDED(sc->GetDesc(&d)) && d.BufferDesc.Width && (d.BufferDesc.Width != g_autoW.load() || d.BufferDesc.Height != g_autoH.load())) { g_autoW = d.BufferDesc.Width; g_autoH = d.BufferDesc.Height; Log("auto render size: swap chain is now %ux%u", g_autoW.load(), g_autoH.load()); } }   // v18: follow resolution changes (renderw=0)
    if (fr == 600 || fr == 3000) CensusLog("periodic");
    if (fr == 3000 && g_cfg.hookFast) g_censusOn = false;   // 1.1.0: the census is only a diagnostic; it took a global mutex on every CreateRTV / CopyTextureRegion of an internal-size texture
    if (fr == 1 || (fr % 600) == 0) {
        DXGI_SWAP_CHAIN_DESC d = {}; if (SUCCEEDED(sc->GetDesc(&d))) { g_dispW = d.BufferDesc.Width; g_dispH = d.BufferDesc.Height; g_scW = g_dispW; g_scH = g_dispH; if (g_dispW) { g_autoW = g_dispW; g_autoH = g_dispH; } }
        size_t nb_; { std::shared_lock<std::shared_mutex> lkb(g_bufMx); nb_ = g_bufs.size(); }
        Log("Present: frame=%d swapchain %ux%u fmt=%d buffers=%u | pins vel=%p depth=%p | camFrame=%d | bbdraws(last)=%d", fr, g_dispW, g_dispH, (int)d.BufferDesc.Format, d.BufferCount, (void*)g_pinVel, (void*)g_pinDepth, g_cam.camFrame.load(), bbd);
        static long s_pn = 0, s_pns = 0; long pn = g_probeN.load(), pns = g_probeNs.load();
        Log("cam-diag: probes +%ld (%.2f ms total, %.1f us each) cbv/frame=%ld", pn - s_pn, (pns - s_pns) / 1e6, pn > s_pn ? (pns - s_pns) / 1e3 / (double)(pn - s_pn) : 0.0, g_cbvPerFrame.load()); s_pn = pn; s_pns = pns;
        Log("cam-diag: upload bufs registered=%zu rootCBV calls=%ld (no-buffer misses=%ld) projection-like matrices seen=%ld scans=%ld locked=%d offsets proj=%d noaa=%d mv=%d render=%dx%d", nb_, g_cbvCalls.load(), g_cbvMiss.load(), g_cam.projSeen.load(), g_cam.scanRuns.load(), g_cam.locked.load(), g_cfg.projOff, g_cfg.noAAOff, g_cfg.mvOff, EffW(), EffH());
        if (g_cfg.hookProf) { char hb[640]; int hl = 0; hb[0] = 0; for (int q = 0; q < 6; q++) { long long hn = g_hp[q].ns.exchange(0), hc = g_hp[q].calls.exchange(0); hl += snprintf(hb + hl, sizeof(hb) - (size_t)hl, " %s=%.3fms/frame(%.2fus x%lld)", kHpName[q], (double)hn / 1e6 / 600.0, hc ? (double)hn / 1e3 / (double)hc : 0.0, hc); if (hl >= (int)sizeof(hb) - 80) break; }
            Log("hook-prof (injector CPU per frame, last ~600 frames, hookfast=%d):%s", g_cfg.hookFast, hb); }
        Log("cam-diag: registry %llu MB / cap %d MB (%zu buffers) evicted=%ld skipped=%ld rescan=%d camAge=%d", (unsigned long long)(g_bufBytes >> 20), g_cfg.bufMaxMB, nb_, g_evicted.load(), g_regSkipped.load(), g_cam.camRescan.load(), fr - g_cam.camFrame.load());
    }
    { double tp0 = NowMs(); UpdatePins(); g_tPins = NowMs() - tp0; }
    // Build the MV pipeline + buffers as soon as the pins are known (long before warm-up ends), on a worker thread: the first frame with frame generation
    // then does not have to create a PSO, 6 textures, a descriptor heap and the command-list ring on the render thread.
    if (g_cfg.stage >= 2 && g_cfg.fg && g_pinVel && g_pinDepth && g_device && !g_mvPreIniting.load()) {
        D3D12_RESOURCE_DESC vd = ResDesc(g_pinVel), dd = ResDesc(g_pinDepth);
        if (vd.Width == dd.Width && vd.Height == dd.Height && !(g_mvPSO && g_mvOutA[0] && g_mvW == (UINT)vd.Width && g_mvH == vd.Height) && !g_mvFailed) {
            g_mvPreIniting = true; auto* a = new PreInitArg{ (UINT)vd.Width, vd.Height };
            HANDLE th = CreateThread(nullptr, 0, MvPreInitThread, a, 0, nullptr); if (th) CloseHandle(th); else { delete a; g_mvPreIniting = false; }
        }
    }
    if (!g_slInitOk || g_cfg.stage < 1) { g_whyNot = !g_slInitOk ? "Streamline not loaded" : "stage<1"; return ctx; }
    if (g_compatBlocked.load()) { g_whyNot = "not supported on this system"; return ctx; }   // v25: Streamline said DLSS-G cannot run here -> skip tokens / Reflex / MV work
    if (!g_slRuntimeOk) { EnsureSlDevice(sc); if (!(g_device && g_slDevSet && InitSlRuntime())) return ctx; }
    if (g_cfg.reflexPlace && g_nextTok) {
        ctx.tok = g_nextTok; g_nextTok = nullptr;   // sleep + SimulationStart were issued at the end of the previous Present = the real start of this game frame
        Marker(sl::PCLMarker::eSimulationEnd, ctx); Marker(sl::PCLMarker::eRenderSubmitStart, ctx); Marker(sl::PCLMarker::eRenderSubmitEnd, ctx);
    } else {
        if (p_slGetNewFrameToken(ctx.tok, nullptr) != sl::Result::eOk || !ctx.tok) { ctx.tok = nullptr; return ctx; }
        // v24: only while FG runs / is about to run. v23 slept ~20 ms per frame during the 9 fps start of the game (markers are issued back-to-back inside Present, so Reflex has nothing real to optimise against)
        // 1.1.3: slReflexSleep is NOT called any more (Reflex mode + markers are still set; the sleep cost real fps and gave no latency gain with synthetic markers)
        Marker(sl::PCLMarker::eSimulationStart, ctx); Marker(sl::PCLMarker::eSimulationEnd, ctx);
        Marker(sl::PCLMarker::eRenderSubmitStart, ctx); Marker(sl::PCLMarker::eRenderSubmitEnd, ctx);
    }
    sl::ViewportHandle vp(0u);
    // DLSS-G requires IDXGISwapChain3::GetCurrentBackBufferIndex to be called through the SL swap chain EVERY frame
    // (UE4 tracks the back buffer index itself and never calls it -> status 0x10 / eFailGetCurrentBackBufferIndexNotCalled).
    { IDXGISwapChain3* s3 = nullptr;
      if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) && s3) { (void)s3->GetCurrentBackBufferIndex(); s3->Release(); }
      else { static int w = 0; if (w++ < 3) Log("swap chain has no IDXGISwapChain3 - cannot call GetCurrentBackBufferIndex"); } }

    // busy-scene protection: frame generation on top of a very low base fps looks bad (ghosting) and costs GPU time itself -> pause it until the base fps recovers
    bool& s_susp = g_fgSusp; static int s_lowN = 0, s_highN = 0, s_flaps = 0, s_goodRun = 0;
    if (g_cfg.fgMinFps > 0 && fr > g_cfg.warmup) {
        double fps = 1000.0 / std::max(s_ema, 1.0);
        if (!s_susp) {
            if (fps < (double)g_cfg.fgMinFps) { s_goodRun = 0; if (++s_lowN >= 45) { s_susp = true; s_highN = 0; s_flaps++; Log("FG paused: base fps %.1f < %d (frame %d, pause #%d)", fps, g_cfg.fgMinFps, fr, s_flaps); } }
            else { s_lowN = 0; if (++s_goodRun >= 1800 && s_flaps) { s_flaps = 0; Log("FG pause back-off reset (base fps stable for 1800 frames)"); } }
        } else {
            // v24: every pause makes the next resume harder (120, 240, 480 ... 1920 good frames). Each FG off/on = SetMaximumFrameLatency 2<->1 + RSYNC flush = a 100+ ms hitch in sl.log;
            // the v23 log shows 15 switches in the first 2400 frames (on ~70 frames, off 140..400 frames, repeat) while the game was still compiling shaders at 12..48 fps.
            int need = g_cfg.fgMinBackoff ? (120 << std::min(std::max(s_flaps - 1, 0), 4)) : 120;
            if (fps >= (double)(g_cfg.fgMinFps + 8)) { if (++s_highN >= need) { s_susp = false; s_lowN = 0; g_forceReset = true; Log("FG resumed: base fps %.1f (frame %d, waited %d good frames)", fps, fr, need); } } else s_highN = 0;
        }
    }
    bool wantOn = g_cfg.fg && !g_acTripped.load() && g_cfg.stage >= 2 && fr >= g_cfg.warmup && !g_deviceLost.load() && !s_susp && !g_compatBlocked.load() && s_stallHold <= 0;
    if (s_stallHold > 0) s_stallHold--;
    CamFrameIn camIn; camIn.frame = fr; camIn.wasOn = g_wasOn; camIn.regMB = (long)(g_bufBytes >> 20); camIn.evicted = g_evicted.load(); camIn.regSkipped = g_regSkipped.load();
    CamFrameResult camR = g_cam.Frame(CamHostEnv(), camIn); CamHostApplyFrame(camR);   // step 5: camera age / rescan / camhold / cut-hold decay live in CamTracker::Frame
    int camAge = camR.camAge; bool camOk = camR.camOk, delayOk = camR.delayOk, cutNow = camR.cutNow;
    bool inputs = false; sl::Constants consts{}; D3D12_RESOURCE_DESC cachedVd = {};
    if (wantOn && camOk && delayOk && g_pinVel && g_pinDepth && g_queue && !g_mvPreIniting.load()) {
        D3D12_RESOURCE_DESC vd = ResDesc(g_pinVel), dd = ResDesc(g_pinDepth); cachedVd = vd;   // v25: reused below (was queried again)
        if (vd.Width == dd.Width && vd.Height == dd.Height) {
            double tm0 = NowMs(); UINT bw = (UINT)vd.Width, bh = vd.Height, vw = bw, vh = bh; { int gw = g_viewW.load(), gh = g_viewH.load(); if (g_cfg.viewRect && gw > 0 && gh > 0 && (UINT)gw <= bw && (UINT)gh <= bh) { vw = (UINT)gw; vh = (UINT)gh; } }
            g_brainIn.frame = fr; g_brainIn.emaMs = s_ema; g_brainIn.cut = cutNow; g_brainIn.stall = s_stallHold > 0; g_brainIn.susp = s_susp; g_brainIn.camOk = camOk; g_brainIn.mvFailed = g_mvFailed;
            bool mvok = RunMvPass(bw, bh, vw, vh, g_pinVel, g_pinDepth); g_tMv = NowMs() - tm0;
            if (mvok) {
                bool reset = g_forceReset.exchange(false) || cutNow || !g_wasOn || (fr - g_lastOnFrame) > 1;   // v23: camera cut -> reset flag instead of FG off
                if (BuildConstants(consts, reset)) inputs = true;
            }
        }
    }
    static int s_why = 0;
    if (wantOn && !inputs && (s_why++ % 300) == 0) Log("FG not ready: camOk=%d(age %d) vel=%p depth=%p queue=%p mv=%p", (int)camOk, camAge, (void*)g_pinVel, (void*)g_pinDepth, (void*)g_queue, (void*)g_mvOut);

    { static int prev = -1; int now = inputs ? 1 : 0;
      if (now != prev) { Log("FG %s at frame=%d (wantOn=%d camOk=%d age=%d vel=%d depth=%d queue=%d)", now ? "ON" : "OFF", fr, (int)wantOn, (int)camOk, camAge, g_pinVel != nullptr, g_pinDepth != nullptr, g_queue != nullptr); prev = now; } }
    sl::DLSSGOptions opt{};
    if (inputs) {
        sl::Extent ext{ 0, 0, (uint32_t)g_cfg.renderW, (uint32_t)g_cfg.renderH };
        const D3D12_RESOURCE_DESC& vd = cachedVd; ext.width = (uint32_t)vd.Width; ext.height = vd.Height;
        const uint32_t bufW = ext.width, bufH = ext.height;   // v20: tagged extent = real view rect (top-left of the buffer); the buffer size itself stays the allocation size
        { int gw = g_viewW.load(), gh = g_viewH.load(); if (g_cfg.viewRect && gw > 0 && gh > 0 && (uint32_t)gw <= bufW && (uint32_t)gh <= bufH) { ext.width = (uint32_t)gw; ext.height = (uint32_t)gh; } }
        static uint32_t s_pw = 0, s_ph = 0; static int s_extChg = 0;   // v30: count real changes of the view extent (dynamic-resolution detection)
        if ((s_pw || s_ph) && (ext.width != s_pw || ext.height != s_ph)) s_extChg++; s_pw = ext.width; s_ph = ext.height;
        sl::Resource rDepth(sl::ResourceType::eTex2d, g_depthOut, (uint32_t)kOutState);
        sl::Resource rMv(sl::ResourceType::eTex2d, g_mvOut, (uint32_t)kOutState);
        sl::Resource rHud(sl::ResourceType::eTex2d, g_hudless, (uint32_t)D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        sl::ResourceTag tags[3] = {
            sl::ResourceTag(&rDepth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &ext),
            sl::ResourceTag(&rMv, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &ext),
            sl::ResourceTag(&rHud, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, nullptr) };
        uint32_t nt = 2; if (g_cfg.hudless == 1 && hudOk && g_hudless) nt = 3;
        sl::Result r1 = g_useFrameTags ? p_slSetTagForFrame(*ctx.tok, vp, tags, nt, nullptr) : p_slSetTag(vp, tags, nt, nullptr);
        sl::Result r2 = p_slSetConstants(consts, *ctx.tok, vp);
        g_lastTagRes = (r1 == sl::Result::eOk) ? 0 : (int)r1; g_lastConstRes = (r2 == sl::Result::eOk) ? 0 : (int)r2;
        static int s_r = 0; if (s_r < 4 || r1 != sl::Result::eOk || r2 != sl::Result::eOk) { if (s_r < 40) Log("frame=%d tags(%u)=%d %s constants=%d %s hud=%d", fr, nt, (int)r1, SlStr(r1), (int)r2, SlStr(r2), (int)(nt == 3)); s_r++; }
        UpdateAutoMult(fr); opt.mode = sl::DLSSGMode::eOn; opt.numFramesToGenerate = (uint32_t)(CurMult() - 1);
        opt.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        if (g_cfg.menuDetect) opt.flags = opt.flags | sl::DLSSGFlags::eEnableFullscreenMenuDetection;                       // v29
        // v30: dynres=1 is automatic - the flag is only sent after the view rect has really changed 3+ times (a fixed-resolution game never gets it: Streamline documents a performance / quality loss then)
        if (g_cfg.dynRes && s_extChg >= 3) { opt.flags = opt.flags | sl::DLSSGFlags::eDynamicResolutionEnabled; opt.dynamicResWidth = ext.width; opt.dynamicResHeight = ext.height;
            static bool s_dl = false; if (!s_dl) { s_dl = true; Log("dynres: view rect keeps changing (%d changes) -> eDynamicResolutionEnabled sent", s_extChg); } }
        { DXGI_SWAP_CHAIN_DESC sd = {}; if (SUCCEEDED(sc->GetDesc(&sd))) { opt.numBackBuffers = sd.BufferCount; opt.colorWidth = sd.BufferDesc.Width; opt.colorHeight = sd.BufferDesc.Height; opt.colorBufferFormat = (uint32_t)sd.BufferDesc.Format; } }
        opt.mvecDepthWidth = bufW; opt.mvecDepthHeight = bufH; opt.mvecBufferFormat = (uint32_t)DXGI_FORMAT_R16G16_FLOAT; opt.depthBufferFormat = (uint32_t)DXGI_FORMAT_R32_FLOAT;
        g_wasOn = true; g_everOn = true; g_lastOnFrame = fr;
    } else { opt.mode = sl::DLSSGMode::eOff; opt.flags = sl::DLSSGFlags::eRetainResourcesWhenOff; g_wasOn = false; }
    // clamp the multiplier to what the GPU supports
    if (g_maxGen && opt.numFramesToGenerate > g_maxGen) opt.numFramesToGenerate = g_maxGen;
    // v25: while frame generation is off (warm-up, menus, paused, switched off) the same 'off' options do not have to be sent every single frame - once a second is plenty
    static bool s_lastOff = false; bool skipOpt = (opt.mode == sl::DLSSGMode::eOff) && s_lastOff && (fr % 60) != 0;
    sl::Result ro = sl::Result::eOk; if (!skipOpt) ro = p_DLSSGSetOptions(vp, opt);
    s_lastOff = (opt.mode == sl::DLSSGMode::eOff); g_lastOptRes = (ro == sl::Result::eOk) ? 0 : (int)ro;
    static int s_o = 0; if (ro != sl::Result::eOk && s_o++ < 20) Log("slDLSSGSetOptions(mode=%d gen=%u) -> %d %s", (int)opt.mode, opt.numFramesToGenerate, (int)ro, SlStr(ro));
    if (p_DLSSGGetState && fr > g_cfg.warmup && (g_stateLog < 6 || g_gov.Due(brain::T_STATE, fr))) {
        const double tgs = NowMs(); sl::DLSSGState st{}; sl::Result rs = p_DLSSGGetState(vp, st, nullptr);
        static unsigned s_lastStatus = 0xFFFFFFFFu; bool chg = rs == sl::Result::eOk && (unsigned)st.status != s_lastStatus; if (rs == sl::Result::eOk) s_lastStatus = (unsigned)st.status;
        if (rs == sl::Result::eOk) {
            g_maxGen = st.numFramesToGenerateMax; g_haveState = true; g_lastStatus = (unsigned)st.status; g_stMinWH = st.minWidthOrHeight; if (st.estimatedVRAMUsageInBytes) g_stVramMB = st.estimatedVRAMUsageInBytes >> 20;
            // v25: numFramesActuallyPresented = frames DLSS-G presented for the latest game frame (1 = base only, 2 = 2x ...; verified against a real log: presented=2 at 98 real fps)
            if (opt.mode == sl::DLSSGMode::eOn && st.status == sl::DLSSGStatus::eOk && st.numFramesActuallyPresented > 0 && g_wasOn && OvForegroundIsUs()) /* unfocused window: Streamline pauses interpolation itself */ { double m = (double)st.numFramesActuallyPresented; if (m > 8.0) m = 8.0; double o = g_fgRatio.load(); g_fgRatio.store(o <= 1.01 ? m : o + (m - o) * 0.5); }
            else if (opt.mode != sl::DLSSGMode::eOn) g_fgRatio.store(1.0);
        }
        if (rs == sl::Result::eOk && !(g_stateLog < 6 || chg || (fr % 600) == 0)) { /* nothing new */ }
        else if (rs == sl::Result::eOk) { Log("DLSS-G state: frame=%d mode=%d status=0x%X (0=ok) maxGen=%u presented=%u minWH=%u vram=%lluMB", fr, (int)opt.mode, (unsigned)st.status, st.numFramesToGenerateMax, st.numFramesActuallyPresented, st.minWidthOrHeight, (unsigned long long)(st.estimatedVRAMUsageInBytes >> 20)); }
        else Log("slDLSSGGetState -> %d %s", (int)rs, SlStr(rs));
        if (rs == sl::Result::eOk && opt.mode == sl::DLSSGMode::eOn && g_wasOn) {   // 1.1.7: the 1.1.6 log silently went from presented=3 to presented=2 at frame ~15500 (ratio 3.0 -> 2.0) with mult=3: say so
            static unsigned s_lastPres = 0; static int s_lastPresFr = -100000; unsigned want = opt.numFramesToGenerate + 1;
            if (st.numFramesActuallyPresented != s_lastPres && st.numFramesActuallyPresented > 0 && fr - s_lastPresFr >= 30) { if (s_lastPres) Log("DLSS-G presents %u frame(s) per game frame (requested %u, GPU max %u) at frame %d, base fps %.1f", st.numFramesActuallyPresented, want, st.numFramesToGenerateMax + 1, fr, g_st.fps); s_lastPres = st.numFramesActuallyPresented; s_lastPresFr = fr; }
        }
        g_stateLog++; g_gov.Done(brain::T_STATE, fr, NowMs() - tgs);
    }
    // v30: the VRAM estimate is expensive (Streamline: "too expensive to do per frame") -> ask for it ONCE per FG start / size change / menu toggle, never every frame
    if (g_cfg.showVram && p_DLSSGGetState && inputs && opt.mode == sl::DLSSGMode::eOn && fr > g_cfg.warmup) {
        static uint64_t s_vk = 0; uint64_t vk = ((uint64_t)opt.colorWidth * 73856093ull) ^ ((uint64_t)opt.colorHeight * 19349663ull) ^ ((uint64_t)opt.mvecDepthWidth * 83492791ull) ^ ((uint64_t)opt.mvecDepthHeight * 2654435761ull) ^ ((uint64_t)opt.numFramesToGenerate << 5) ^ opt.numBackBuffers;
        if (g_vramReq.exchange(false) || vk != s_vk) { s_vk = vk; sl::DLSSGOptions eo = opt; eo.flags = eo.flags | sl::DLSSGFlags::eRequestVRAMEstimate; sl::DLSSGState vs{};
            if (p_DLSSGGetState(vp, vs, &eo) == sl::Result::eOk && vs.estimatedVRAMUsageInBytes) { g_stVramMB = vs.estimatedVRAMUsageInBytes >> 20; Log("DLSS-G VRAM estimate: %llu MB (one-off query)", (unsigned long long)g_stVramMB); } }
    }
    if (!g_wasOn) g_fgRatio.store(1.0);
    if (g_slRuntimeOk && (fr % 30) == 0 && EffectiveBaseLimit() != g_appliedLimit) ApplyReflexOptions("fps cap / state change");   // v27
    // v25: why is frame generation not on right now (menu status line)
    g_whyNot = g_wasOn ? "" : !g_cfg.fg ? "off (switched off)" : g_cfg.stage < 2 ? "stage<2" : fr < g_cfg.warmup ? "warming up" : s_susp ? "paused (base fps below the limit)" : s_stallHold > 0 ? "long frame (loading) - waiting" : !camOk ? "waiting for the camera (3D scene)" : !delayOk ? "camera stabilising" : !g_pinDepth ? "waiting for the depth buffer" : !g_pinVel ? "waiting for the velocity buffer" : g_mvPreIniting.load() ? "building the motion-vector pass" : g_mvFailed ? "motion-vector pass failed" : "starting";
    // Best-effort proof that frames are really being generated: compare the game's Present() rate with the swap chain's own
    // present counter (generated frames are presented by Streamline on the same swap chain). ratio ~2.0 => frame generation works.
    {
        static LARGE_INTEGER s_f = {}, s_t0 = {}; static int s_fr0 = 0; static UINT s_pc0 = 0; static bool s_have = false;
        if (!s_f.QuadPart) QueryPerformanceFrequency(&s_f);
        static bool s_retry = false;   // 1.1.7: GetFrameStatistics fails with DXGI_ERROR_FRAME_STATISTICS_DISJOINT (0x887A000B) right after start-up / a mode change -> try again in 30 frames instead of 300
        if (fr > g_cfg.warmup && (g_gov.Due(brain::T_RATE, fr) || (s_retry && (fr % 30) == 0))) {
            const double tgr = NowMs(); LARGE_INTEGER now; QueryPerformanceCounter(&now);
            DXGI_FRAME_STATISTICS fs = {}; HRESULT hs = sc->GetFrameStatistics(&fs);
            if (s_have && SUCCEEDED(hs)) {
                double dt = (double)(now.QuadPart - s_t0.QuadPart) / (double)s_f.QuadPart; int dFr = fr - s_fr0; UINT dPc = fs.PresentCount - s_pc0;
                Log("RATE: game present %.1f/s | swapchain PresentCount %.1f/s | ratio %.2f (expected about %.1f with the current multiplier, 1.0 = not generating)", dFr / dt, dPc / dt, dFr ? (double)dPc / dFr : 0.0, SnExpectedRatio(g_wasOn ? CurMult() : 1));
            } else if (FAILED(hs)) { static int s_gf = 0; if (s_gf++ < 3) Log("RATE: GetFrameStatistics failed 0x%08X (will retry in 30 frames)", (unsigned)hs); }
            s_retry = FAILED(hs); s_t0 = now; s_fr0 = fr; s_pc0 = SUCCEEDED(hs) ? fs.PresentCount : 0; s_have = SUCCEEDED(hs);
            g_gov.Done(brain::T_RATE, fr, NowMs() - tgr);
        }
    }
    Marker(sl::PCLMarker::ePresentStart, ctx);
    g_obMs = NowMs() - g_obStart;
    return ctx;
}
// v25: the real per-frame entry = the original per-frame logic + overlay / diagnostics (each guarded: they must never be able to break the game or frame generation)
static FrameCtx OnPresentBegin(IDXGISwapChain* sc) {
    FrameCtx c; try { c = OnPresentBeginCore(sc); } catch (...) { static int n = 0; if (n++ < 5) Log("exception in OnPresentBegin"); }
    try { Ov_OnPresent(sc); } catch (...) { static int n = 0; if (n++ < 5) Log("exception in the overlay (overlay disabled)"); g_ovBroken = true; }
    return c;
}
static void OnPresentEnd(const FrameCtx& ctx) {
    Marker(sl::PCLMarker::ePresentEnd, ctx);
    if (g_cfg.reflexPlace && ctx.tok && p_slGetNewFrameToken) {   // the next game frame starts here: sleep BEFORE simulating, not before presenting
        sl::FrameToken* t = nullptr;
        if (p_slGetNewFrameToken(t, nullptr) == sl::Result::eOk && t) {
            FrameCtx nc; nc.tok = t; Marker(sl::PCLMarker::eSimulationStart, nc);
            g_nextTok = t;
        }
    }
}

static void CheckDeviceRemoved() {
    if (g_deviceLost.load() || !g_device) return;
    HRESULT hr = g_device->GetDeviceRemovedReason();
    if (FAILED(hr)) { g_deviceLost = true; Log("DEVICE REMOVED reason=0x%08X (frame=%d)", (unsigned)hr, g_frame.load()); }
}

static size_t bufCount() { std::shared_lock<std::shared_mutex> lk(g_bufMx); return g_bufs.size(); }
static VHook g_hPresent, g_hPresent1, g_hCSC, g_hCSCH;
static thread_local int t_depth = 0;
static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT s, UINT f) {
    auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT))OrigOf(g_hPresent, sc);
    if (!o) return E_FAIL;
    bool outer = (t_depth++ == 0); FrameCtx ctx;
    if (outer) { CheckDeviceRemoved(); ctx = OnPresentBegin(sc); }
    double tp = NowMs();
    HRESULT r = o(sc, s, f);
    if (outer) { double dp = NowMs() - tp; if ((dp > 120.0 || g_obMs > 8.0) && g_frame.load() > 60) { static int ns = 0; if (ns++ < 60) Log("slow frame %d: our work before Present %.1f ms [UpdatePins %.1f | MV pass %.1f | buffer prune %.1f] | inside Present (DLSS-G/driver/GPU wait) %.1f ms | upload bufs held=%zu (%llu MB, pruned %ld) cbv/frame=%ld", g_frame.load(), g_obMs, g_tPins, g_tMv, g_tPrune, dp, bufCount(), (unsigned long long)(g_bufBytes >> 20), g_prunedTotal, g_cbvPerFrame.load()); } }
    if (outer) OnPresentEnd(ctx);
    t_depth--; return r;
}
static HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* sc, UINT s, UINT f, const DXGI_PRESENT_PARAMETERS* p) {
    auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*))OrigOf(g_hPresent1, sc);
    if (!o) return E_FAIL;
    bool outer = (t_depth++ == 0); FrameCtx ctx;
    if (outer) { CheckDeviceRemoved(); ctx = OnPresentBegin(sc); }
    HRESULT r = o(sc, s, f, p);
    if (outer) OnPresentEnd(ctx);
    t_depth--; return r;
}

// ------------------------------------------------------------------ swap chain / factory / device hooks
static ID3D12CommandQueue* NativeQueueOf(IUnknown* q) {
    if (!q) return nullptr;
    ID3D12CommandQueue* cq = nullptr; if (FAILED(q->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&cq)) || !cq) return nullptr;
    void* nat = nullptr;
    if (p_slGetNativeInterface && p_slGetNativeInterface((void*)cq, &nat) == sl::Result::eOk && nat) { cq->Release(); return (ID3D12CommandQueue*)nat; }
    return cq;   // already native (reference intentionally kept)
}
static void OnSwapChainCreated(IUnknown* queueUnk, IDXGISwapChain* sc) {
    if (!sc) return;
    ID3D12CommandQueue* nq = NativeQueueOf(queueUnk);
    if (nq) { D3D12_COMMAND_QUEUE_DESC qd = QDesc(nq); Log("swap chain created: queue proxy/native=%p native=%p type=%d", (void*)queueUnk, (void*)nq, (int)qd.Type); if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) g_queue = nq; g_swapD3D12 = true; }
    else { Log("swap chain created with a non-D3D12 queue (D3D11?) - frame generation will not work"); g_swapD3D12 = false; }
    DXGI_SWAP_CHAIN_DESC d = {}; if (SUCCEEDED(sc->GetDesc(&d))) { g_dispW = d.BufferDesc.Width; g_dispH = d.BufferDesc.Height; g_autoW = g_dispW; g_autoH = g_dispH; g_scBufs = d.BufferCount; g_scFmt = (int)d.BufferDesc.Format; g_scEffect = (int)d.SwapEffect; Log("swap chain %ux%u fmt=%d buffers=%u effect=%d", g_dispW, g_dispH, (int)d.BufferDesc.Format, d.BufferCount, (int)d.SwapEffect);
        DiagGameFacts(g_dispW, g_dispH, (int)d.BufferDesc.Format, d.BufferCount, (int)d.SwapEffect, nq != nullptr); }
    void** vt = *(void***)sc; bool a = HookVt(g_hPresent, vt, 8, (void*)hkPresent);
    IDXGISwapChain1* s1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&s1)) && s1) { HookVt(g_hPresent1, *(void***)s1, 22, (void*)hkPresent1); s1->Release(); }
    Log("Present hooked (new vtable=%d)", (int)a);
}
static HRESULT STDMETHODCALLTYPE hkCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**))OrigOf(g_hCSC, f);
    if (!o) return E_FAIL;
    EnsureSlDeviceFromQueue(dev);
    HRESULT hr = o(f, dev, d, out);
    if (SUCCEEDED(hr) && out && *out) OnSwapChainCreated(dev, *out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hkCreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hw, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* out, IDXGISwapChain1** sc) {
    auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**))OrigOf(g_hCSCH, f);
    if (!o) return E_FAIL;
    EnsureSlDeviceFromQueue(dev);
    HRESULT hr = o(f, dev, hw, d, fd, out, sc);
    if (SUCCEEDED(hr) && sc && *sc) OnSwapChainCreated(dev, (IDXGISwapChain*)*sc);
    return hr;
}
static void PatchFactory(IUnknown* fac) {
    if (!fac) return;
    IDXGIFactory* f1 = nullptr;
    if (SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIFactory), (void**)&f1)) && f1) { if (HookVt(g_hCSC, *(void***)f1, 10, (void*)hkCreateSwapChain)) Log("factory CreateSwapChain hooked"); f1->Release(); }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2)) && f2) { if (HookVt(g_hCSCH, *(void***)f2, 15, (void*)hkCreateSwapChainForHwnd)) Log("factory CreateSwapChainForHwnd hooked"); f2->Release(); }
}

static thread_local bool t_inSL = false;
// Streamline must be initialised BEFORE the game creates its D3D12 device. Doing slInit on a background thread raced with the game
// (the device was created first -> no SL proxy device/queue -> no frame generation). Now the hooks are installed immediately and
// Streamline is initialised lazily, synchronously, inside the first hooked D3D12/DXGI call (outside the loader lock).
static std::once_flag g_slOnce;
static bool EnsureSL() {
    if (t_inSL) return g_slInitOk;   // re-entrant call coming from Streamline itself
    std::call_once(g_slOnce, [] {
        t_inSL = true;
        bool ok = false; try { ok = InitStreamline(); } catch (...) { Log("exception in InitStreamline"); }
        t_inSL = false;
        if (!ok) Log("Streamline init failed -> game runs unmodified (hooks pass through)");
    });
    return g_slInitOk;
}
// true = call the original function (our own warm-up thread, or Streamline calling back into us). Otherwise the game waits here until the shader cache is ready.
static bool PassThrough() { if (t_prewarm) return true; WaitPrewarm(); return t_inSL || !EnsureSL(); }
#include "psocache.inc"   // v26: persistent cache for the game's own pipeline states
#include "pso_hooks.inc"   // v27: PSO creation hooks (diagnostics, retry, persistent cache)
static void** g_vtCLHook = nullptr; static std::atomic<bool> g_drawHooked{ false };
// v27: the draw-call hooks cost a little per draw, so they exist only when hudless != 0 - and can be added at run time (menu). The ORIGINAL pointer is stored BEFORE the patch is visible.
static void EnsureDrawHooks() {
    if (!g_vtCLHook || g_drawHooked.exchange(true)) return;
    oDrawInst = (decltype(oDrawInst))g_vtCLHook[12]; oDrawIdxInst = (decltype(oDrawIdxInst))g_vtCLHook[13];
    Patch(g_vtCLHook, 12, (void*)hkDrawInst); Patch(g_vtCLHook, 13, (void*)hkDrawIdxInst); Log("draw-call hooks installed (hudless)");
}
static bool g_devHooked = false; static std::mutex g_devHookMx;

static void InstallNativeHooks(ID3D12Device* nat) {
    std::lock_guard<std::mutex> lk(g_devHookMx);
    if (g_devHooked) return;
    void** vtDev = *(void***)nat;
    g_rtvInc = nat->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV); g_dsvInc = nat->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    // dummy queue + command list on the native device to read their (shared) vtables
    ID3D12CommandQueue* q = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(nat->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&q)) || FAILED(nat->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&al)) ||
        FAILED(nat->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&cl))) { Log("InstallNativeHooks: dummy objects failed"); return; }
    void** vtQ = *(void***)q; void** vtCL = *(void***)cl; cl->Close();
    oCreateCBVStub:;
    if (g_cfg.psoCache) oCreateRS = (decltype(oCreateRS))Patch(vtDev, 16, (void*)hkCreateRS);   // v26: root signature identity for the pipeline cache key (must be hooked before the pipeline hooks)
    if (g_cfg.psoCache) {   // v26: Device2::CreatePipelineState lives in the same vtable (vtable of the device object itself: it implements ID3D12Device2 on every Windows 10 1607+)
        static const GUID iid2 = { 0x30baa41e, 0xb15b, 0x475c, { 0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28 } };   // IID_ID3D12Device2
        ID3D12Device* d2 = nullptr;
        if (SUCCEEDED(nat->QueryInterface(iid2, (void**)&d2)) && d2) { void** vt2 = *(void***)d2; if (vt2 == vtDev) oCreatePSS = (decltype(oCreatePSS))Patch(vtDev, 47, (void*)hkCreatePSS); else Log("pso-cache: Device2 has a different vtable -> state-stream pipelines are not cached"); d2->Release(); }
        else Log("pso-cache: ID3D12Device2 not available -> state-stream pipelines are not cached");
    }
    if (g_cfg.psoRetry || g_cfg.psoCache) { oCreateGPSO = (decltype(oCreateGPSO))Patch(vtDev, 10, (void*)hkCreateGPSO); oCreateCPSO = (decltype(oCreateCPSO))Patch(vtDev, 11, (void*)hkCreateCPSO); }
    oCreateSRV = (decltype(oCreateSRV))Patch(vtDev, 18, (void*)hkCreateSRV);
    oCreateRTV = (decltype(oCreateRTV))Patch(vtDev, 20, (void*)hkCreateRTV);
    oCreateDSV = (decltype(oCreateDSV))Patch(vtDev, 21, (void*)hkCreateDSV);
    oCopyDescSimple = (decltype(oCopyDescSimple))Patch(vtDev, 24, (void*)hkCopyDescSimple);
    oCreateCommitted = (decltype(oCreateCommitted))Patch(vtDev, 27, (void*)hkCreateCommitted);
    oCreatePlaced = (decltype(oCreatePlaced))Patch(vtDev, 29, (void*)hkCreatePlaced);
    oExec = (decltype(oExec))Patch(vtQ, 10, (void*)hkExec);
    oCopyTex = (decltype(oCopyTex))Patch(vtCL, 16, (void*)hkCopyTex);
    oResBarrier = (decltype(oResBarrier))Patch(vtCL, 26, (void*)hkResBarrier);
    oOMSetRT = (decltype(oOMSetRT))Patch(vtCL, 46, (void*)hkOMSetRT);
    if (g_cfg.viewRect) { oRSSetVP = (decltype(oRSSetVP))Patch(vtCL, 21, (void*)hkRSSetVP); oCLReset = (decltype(oCLReset))Patch(vtCL, 10, (void*)hkCLReset); }   // v20
    oClearDSV = (decltype(oClearDSV))Patch(vtCL, 47, (void*)hkClearDSV);
    oClearRTV = (decltype(oClearRTV))Patch(vtCL, 48, (void*)hkClearRTV);
    oSetCCbv = (decltype(oSetCCbv))Patch(vtCL, 37, (void*)hkSetCCbv);
    oSetGCbv = (decltype(oSetGCbv))Patch(vtCL, 38, (void*)hkSetGCbv);
    g_vtCLHook = vtCL; if (g_cfg.hudless) EnsureDrawHooks();   // v27: also installable later from the menu
    cl->Release(); al->Release(); q->Release();
    g_devHooked = true; Log("native D3D12 hooks installed (device vtable=%p queue vtable=%p cl vtable=%p)", (void*)vtDev, (void*)vtQ, (void*)vtCL);
}
static void OnDeviceCreated(IUnknown* dev) {
    if (!dev) return;
    ID3D12Device* d = nullptr; if (FAILED(dev->QueryInterface(__uuidof(ID3D12Device), (void**)&d)) || !d) return;
    void* nat = nullptr; ID3D12Device* use = d;
    if (p_slGetNativeInterface && p_slGetNativeInterface((void*)d, &nat) == sl::Result::eOk && nat) use = (ID3D12Device*)nat;
    Log("D3D12 device created: returned=%p native=%p", (void*)d, (void*)use);
    InstallNativeHooks(use);
    d->Release();
}
static HRESULT WINAPI hkD3D12CreateDevice(IUnknown* ad, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppDev) {
    if (PassThrough()) return oD3D12CreateDevice(ad, fl, riid, ppDev);
    t_inSL = true; HRESULT hr = pSL_D3D12CreateDevice(ad, fl, riid, ppDev); t_inSL = false;
    Log("D3D12CreateDevice -> 0x%08X (ppDev=%p)", (unsigned)hr, (void*)ppDev);
    if (SUCCEEDED(hr) && ppDev && *ppDev) OnDeviceCreated((IUnknown*)*ppDev);
    return hr;
}
static HRESULT WINAPI hkCreateDXGIFactory(REFIID riid, void** pp) {
    if (PassThrough()) return oCreateDXGIFactory(riid, pp);
    t_inSL = true; HRESULT hr = pSL_CreateDXGIFactory(riid, pp); t_inSL = false;
    if (SUCCEEDED(hr) && pp && *pp) PatchFactory((IUnknown*)*pp); return hr;
}
static HRESULT WINAPI hkCreateDXGIFactory1(REFIID riid, void** pp) {
    if (PassThrough()) return oCreateDXGIFactory1(riid, pp);
    t_inSL = true; HRESULT hr = pSL_CreateDXGIFactory1(riid, pp); t_inSL = false;
    if (SUCCEEDED(hr) && pp && *pp) PatchFactory((IUnknown*)*pp); return hr;
}
static HRESULT WINAPI hkCreateDXGIFactory2(UINT fl, REFIID riid, void** pp) {
    if (PassThrough() || !pSL_CreateDXGIFactory2) return oCreateDXGIFactory2(fl, riid, pp);
    t_inSL = true; HRESULT hr = pSL_CreateDXGIFactory2(fl, riid, pp); t_inSL = false;
    if (SUCCEEDED(hr) && pp && *pp) PatchFactory((IUnknown*)*pp); return hr;
}

static DWORD WINAPI InitThread(LPVOID) {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe; g_dir = g_dir.substr(0, g_dir.find_last_of(L'\\'));
    LoadCfg(); g_cam.Init({ g_cfg.projOff, g_cfg.noAAOff, g_cfg.mvOff });   // step 5: the tracker owns the working offsets from here on (g_cfg.projOff/noAAOff/mvOff = mirror written by CamHostApply)
    if (g_cfg.antiCheat) { std::string lab, wh; if (AcScanFiles(lab, wh) || AcScanModules(lab, wh)) { g_acTripped = true; AcNotice(lab, wh); return 0; } }   // v27: BEFORE anything is hooked
    else Log("anticheat=0: anti-cheat guard skipped");
    CrashInit();   // v27
    if (g_cfg.log) AddVectoredExceptionHandler(1, DiagVEH);
    // v25: fg=0 no longer means 'nothing hooked' - the overlay can switch frame generation on later. stage=0 is the real pass-through switch.
    if (g_cfg.stage < 1) { Log("stage=%d -> pass-through, nothing hooked", g_cfg.stage); return 0; }
    if (!g_cfg.fg) Log("fg=0 in the config: frame generation starts switched OFF (everything is hooked so the in-game menu can switch it on)");
    // make sure the system D3D12/DXGI are loaded before we hook their exports (the game loads the same modules later)
    HMODULE m12 = LoadLibraryW(L"d3d12.dll"), mdx = LoadLibraryW(L"dxgi.dll");
    if (!m12 || !mdx) { Log("d3d12/dxgi load failed"); return 0; }
    // Streamline itself is initialised lazily from the first hooked call (see EnsureSL)
    if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return 0; }
    void* tDev = (void*)GetProcAddress(m12, "D3D12CreateDevice"); void* tF = (void*)GetProcAddress(mdx, "CreateDXGIFactory");
    void* tF1 = (void*)GetProcAddress(mdx, "CreateDXGIFactory1"); void* tF2 = (void*)GetProcAddress(mdx, "CreateDXGIFactory2");
    int ok = 0;
    if (tDev) ok += MH_CreateHook(tDev, (void*)hkD3D12CreateDevice, (void**)&oD3D12CreateDevice) == MH_OK;
    if (tF) ok += MH_CreateHook(tF, (void*)hkCreateDXGIFactory, (void**)&oCreateDXGIFactory) == MH_OK;
    if (tF1) ok += MH_CreateHook(tF1, (void*)hkCreateDXGIFactory1, (void**)&oCreateDXGIFactory1) == MH_OK;
    if (tF2) ok += MH_CreateHook(tF2, (void*)hkCreateDXGIFactory2, (void**)&oCreateDXGIFactory2) == MH_OK;
    PsoCacheStart();   // v26: read the game-pipeline cache in the background BEFORE the game creates its device
    PrewarmInit();   // game's D3D12/DXGI creation calls will wait for the shader warm-up from the moment the hooks are live
    MH_STATUS es = MH_EnableHook(MH_ALL_HOOKS);
    Log("MinHook: %d hooks created, enable -> %d (D3D12CreateDevice=%p CreateDXGIFactory=%p/1=%p/2=%p)", ok, (int)es, tDev, tF, tF1, tF2);
    PrewarmStart();
    // v25: everything below runs AFTER the hooks are live (it must not delay them): static pre-flight checks + keyboard hook for the overlay
    try { DiagPreflight(); } catch (...) {}
    try { Ov_StartInput(); } catch (...) {}
    // if the game already created its device before we got here, we cannot recover (log it so we know)
    return 0;
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { g_hSelf = h; DisableThreadLibraryCalls(h); LoadRealWinmm(); CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr); }
    return TRUE;
}
