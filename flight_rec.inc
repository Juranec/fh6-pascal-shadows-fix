// flight_rec.inc -- command-list flight recorder.
//
// Why: DRED on this game sees only PIX markers, never the draws/dispatches between them. This records them
// ourselves by hooking the command-list, queue and device vtables, remembers which pipeline (and so which
// shader hashes) every draw/dispatch used, and on device removal prints the work around the point where DRED
// says the GPU stopped.
//
// Include from d3d12_proxy.cpp BEFORE crash_diag.inc (see the integration notes shipped with it).
// Needs from the main file: Log, IsReadable, OrigMap, Patch, ParseStream (with visitor), PsoStreamDesc,
// g_t0, g_logPath, g_iniPath, kDeviceIIDs.
//
// Output: d3d12_proxy_flight.txt (next to the log) + a short summary in d3d12_proxy.log.
//
// ini:  [Flight]  Enable=1

#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <algorithm>
#include <functional>
#ifdef _MSC_VER
#include <intrin.h>
#define FL_RET() _ReturnAddress()
#else
#define FL_RET() __builtin_return_address(0)
#endif
#include <string>
#include <unordered_map>
#include <vector>

// Passed in by Diag_DumpDred for every DRED breadcrumb node.
struct FlightDredNode {
    const void* list;
    const void* queue;
    uint32_t count;          // BreadcrumbCount (ops recorded in the list)
    uint32_t done;           // ops known complete
    uint32_t markersDone;    // marker ops (SETMARKER/BEGINEVENT/ENDEVENT) among the completed ops
    bool inProgress;
};

static int g_flightOn = 1;
static wchar_t g_flightPath[MAX_PATH];

static void ProxyDumpShader(const D3D12_SHADER_BYTECODE& bc);   // defined in d3d12_proxy.cpp (needs DXC)
namespace fl {

// ---------------------------------------------------------------------------------------------
// Data
// ---------------------------------------------------------------------------------------------
struct Hash128 { uint64_t a = 0, b = 0; };
struct PsoInfo {
    uint8_t kind = 0;        // 1 graphics, 2 stream, 3 compute
    uint16_t mask = 0;
    bool skip = false;       // matches SkipDrawsWithShaders: draws/dispatches made with this pipeline are dropped
    Hash128 sh[8];
};
static const char* const kShName[8] = {"VS", "PS", "DS", "HS", "GS", "CS", "AS", "MS"};

// T_EXECIND = ExecuteIndirect whose command signature we never saw; _DRAW/_DISP/_STATE = classified by the signature
// (draw-type args / dispatch-type args / only root-constant, view or buffer-binding args).
enum : uint8_t { T_DRAW = 1, T_DRAWIDX, T_DISPATCH, T_EXECIND, T_RAYS, T_MESH, T_BUNDLE, T_EXECIND_DRAW, T_EXECIND_DISP,
                 T_EXECIND_STATE,
                 // everything else that makes the GPU do something (see the gpu-ops hooks); inserted before T_BEGIN on purpose
                 T_BARRIER_TRANS, T_BARRIER_UAV, T_BARRIER_ALIAS, T_BARRIER_MORE, T_EBARRIER, T_COPY_BUF, T_COPY_TEX, T_COPY_RES,
                 T_RESOLVE, T_CLEAR_DSV, T_CLEAR_RTV, T_CLEAR_UAV, T_DISCARD, T_QUERY, T_WRITEIMM, T_RP_BEGIN, T_RP_END,
                 T_ROOT_CONST, T_ROOT_VA,
                 T_BEGIN, T_END, T_MARK };
static const char* const kTypeName[] = {"?", "DRAW", "DRAW_INDEXED", "DISPATCH", "EXEC_INDIRECT(sig unknown)", "DISPATCH_RAYS",
                                        "DISPATCH_MESH", "BUNDLE", "EXEC_INDIRECT(draw)", "EXEC_INDIRECT(dispatch)",
                                        "EXEC_INDIRECT(state only)", "BARRIER(transition)", "BARRIER(uav)", "BARRIER(aliasing)",
                                        "BARRIER(more)", "BARRIER(enhanced)", "COPY_BUFFER", "COPY_TEXTURE", "COPY_RESOURCE",
                                        "RESOLVE", "CLEAR_DSV", "CLEAR_RTV", "CLEAR_UAV", "DISCARD", "QUERY", "WRITE_BUFFER_IMMEDIATE",
                                        "RENDER_PASS_BEGIN", "RENDER_PASS_END", "ROOT_CONST", "ROOT_VA"};
struct Ev { uint8_t type; uint32_t aux; const void* obj; uint64_t x; };   // aux: repeat count (work) or string id (markers); x: op detail
static inline bool IsMarker(uint8_t t) { return t >= T_BEGIN; }

struct Rec {                       // list currently being recorded
    const void* canon = nullptr;
    const void* curPso = nullptr;
    bool curSkip = false;
    std::vector<Ev> ev;
    int ltype = -1;                // D3D12_COMMAND_LIST_TYPE, resolved lazily (barrier injection)
    bool inRp = false;             // between BeginRenderPass and EndRenderPass (no barriers allowed there)
    uint32_t injCtr = 0;           // draw counter for InjectDrawEvery (per list: restarts at every Reset)
    uint32_t drawCount = 0;        // draws recorded in this list so far (histogram in the stats)
    void* e7 = nullptr;            // ID3D12GraphicsCommandList7 interface pointer (enhanced barriers), if the list has one
    bool e7Tried = false;
    std::vector<uint32_t> mstack;  // names (string ids) of the PIX scopes currently open in this list
    uint32_t dirty = 0xFFu;        // kinds of GPU work recorded since the last injected barrier (see DirtyBit); all set at list start
};
struct Closed {                    // a finished recording
    const void* canon = nullptr;
    const void* queue = nullptr;
    uint64_t closeSeq = 0, submitSeq = 0;
    double tClose = 0, tSubmit = 0;
    std::vector<Ev> ev;
};
struct Sub { uint32_t slot; uint64_t closeSeq, submitSeq; };

static const int kRing = 2048, kSubRing = 4096, kMaxEv = 300000;

static SRWLOCK g_psoLock = SRWLOCK_INIT;
static std::unordered_map<const void*, PsoInfo> g_pso;

static SRWLOCK g_strLock = SRWLOCK_INIT;
static std::unordered_map<uint64_t, uint32_t> g_strByHash;
static std::vector<std::string> g_strings(1, "(unnamed)");

static SRWLOCK g_actLock = SRWLOCK_INIT;
static std::unordered_map<const void*, Rec*> g_active;            // interface pointer -> recording
static std::unordered_map<const void*, const void*> g_alias;      // interface pointer -> canonical (IUnknown) pointer
static std::atomic<uint32_t> g_epoch{1};
static thread_local const void* t_self = nullptr;
static thread_local Rec* t_rec = nullptr;
static thread_local uint32_t t_epoch = 0;

static SRWLOCK g_ringLock = SRWLOCK_INIT;
static Closed* g_ring = nullptr;
static uint32_t g_ringHead = 0;
static std::unordered_map<const void*, uint32_t> g_lastClosed;    // canonical list -> ring slot
static Sub g_sub[kSubRing];
static uint32_t g_subHead = 0;
static uint64_t g_closeSeq = 0, g_submitSeq = 0;
static uint32_t g_unmatched = 0;

static struct Slots {
    int close = -1, reset = -1, clearState = -1, draw = -1, drawIdx = -1, dispatch = -1, setPso = -1, execBundle = -1,
        setMarker = -1, beginEvent = -1, endEvent = -1, execIndirect = -1, setPso1 = -1, dispatchRays = -1,
        dispatchMesh = -1, devCreateList = -1, devCreateList1 = -1, devCreateQueue = -1, devCreateQueue1 = -1,
        devCreateCPS = -1, devCreateSig = -1, qExec = -1,
        barrier = -1, copyBuf = -1, copyTex = -1, copyRes = -1, resolve = -1, clearDsv = -1, clearRtv = -1, clearUavU = -1,
        clearUavF = -1, discard = -1, endQuery = -1, resolveQ = -1, resRegion = -1, writeImm = -1, beginRP = -1, endRP = -1,
        barrierE = -1,
        rcC1 = -1, rcG1 = -1, rcCn = -1, rcGn = -1, rvC = -1, rvG = -1, rsC = -1, rsG = -1, ruC = -1, ruG = -1, setIb = -1, setVb = -1;
} g_s;

static OrigMap g_oClose, g_oReset, g_oClearState, g_oDraw, g_oDrawIdx, g_oDispatch, g_oSetPso, g_oExecBundle,
    g_oSetMarker, g_oBeginEvent, g_oEndEvent, g_oExecInd, g_oSetPso1, g_oRays, g_oMesh, g_oCreateCL, g_oCreateCL1,
    g_oCreateCQ, g_oCreateCQ1, g_oCPS, g_oCreateSig, g_oExecCL,
    g_oBarrier, g_oCopyBuf, g_oCopyTex, g_oCopyRes, g_oResolve, g_oClearDsv, g_oClearRtv, g_oClearUavU, g_oClearUavF, g_oDiscard,
    g_oEndQuery, g_oResolveQ, g_oResRegion, g_oWriteImm, g_oBeginRP, g_oEndRP, g_oBarrierE,
    g_oRcC1, g_oRcG1, g_oRcCn, g_oRcGn, g_oRvC, g_oRvG, g_oRsC, g_oRsG, g_oRuC, g_oRuG, g_oSetIb, g_oSetVb;

// Which parts are active (ini [Flight]); every group can be switched off separately to bisect a problem.
static struct FlightCfg {
    int queue = 1, work = 1, markers = 1, life = 1, createCPS = 1, createQueue = 1, createList = 1, qiAll = 1,
        signatures = 1, clones = 1, gpuOps = 1, opsBarrier = 1, opsCopy = 1, opsClear = 1, opsMisc = 1,
        rootArgs = 0, rpTrack = 0;
} g_fc;

// Experiments (ini [Flight]): force the GPU timeline to be less parallel, to find out whether the hang is a race.
//   SerializeQueues  every ExecuteCommandLists first makes its queue GPU-wait for the last submission of every other
//                    participating queue (removes overlap between queues, i.e. async compute).
//   MaxInFlight=N    after each ExecuteCommandLists the CPU waits until at most N submissions of that queue are still
//                    unfinished (1 = fully synchronous CPU/GPU). Waits are bounded by SerializeTimeoutMs.
static struct SerCfg { int queues = 0, inFlight = 0, timeoutMs = 200, includeCopy = 0; } g_ser;
static std::atomic<uint64_t> g_serWaits{0}, g_serCpuWaits{0}, g_serCpuTimeouts{0}, g_serCpuWaitUs{0};

static void FailLog(const char* what, HRESULT hr) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 60) Log("flight: %s returned 0x%08lx", what, (unsigned long)hr);
}
#define FFIRST(tag) do { static std::atomic<bool> f_{false}; if (!f_.load(std::memory_order_relaxed) && !f_.exchange(true)) Log("flight: first call: %s", tag); } while (0)

// ---- statistics: how often each hook fires, and which object classes (vtables) call into them ----
enum HitId { HI_CLOSE, HI_RESET, HI_CLEAR, HI_DRAW, HI_DRAWIDX, HI_DISPATCH, HI_SETPSO, HI_BUNDLE, HI_MARKER, HI_BEGIN, HI_END,
             HI_EXECIND, HI_SETPSO1, HI_RAYS, HI_MESH, HI_EXECCL, HI_CREATECL, HI_CREATECL1, HI_CREATECQ, HI_CREATECQ1,
             HI_CPS, HI_CREATESIG, HI_BARRIER, HI_COPYBUF, HI_COPYTEX, HI_COPYRES, HI_RESOLVE, HI_CLEARDSV, HI_CLEARRTV,
             HI_CLEARUAVU, HI_CLEARUAVF, HI_DISCARD, HI_ENDQUERY, HI_RESOLVEQ, HI_RESREGION, HI_WRITEIMM, HI_BEGINRP, HI_ENDRP,
             HI_EBARRIER, HI_ROOTCONST, HI_ROOTVA, HI_SETIB, HI_SETVB, HI_COUNT };
static const char* const kHitName[HI_COUNT] = {"Close", "Reset", "ClearState", "DrawInstanced", "DrawIndexedInstanced",
    "Dispatch", "SetPipelineState", "ExecuteBundle", "SetMarker", "BeginEvent", "EndEvent", "ExecuteIndirect",
    "SetPipelineState1", "DispatchRays", "DispatchMesh", "ExecuteCommandLists", "CreateCommandList", "CreateCommandList1",
    "CreateCommandQueue", "CreateCommandQueue1", "CreateComputePipelineState", "CreateCommandSignature",
    "ResourceBarrier", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "ResolveSubresource", "ClearDepthStencilView",
    "ClearRenderTargetView", "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat", "DiscardResource", "EndQuery",
    "ResolveQueryData", "ResolveSubresourceRegion", "WriteBufferImmediate", "BeginRenderPass", "EndRenderPass", "Barrier(enhanced)", "SetRoot32BitConstant(s)", "SetRootCBV/SRV/UAV", "IASetIndexBuffer", "IASetVertexBuffers"};
static std::atomic<uint64_t> g_hit[HI_COUNT];
static std::atomic<uint64_t> g_lazyRecs{0};
static const void* g_unkVt[16];
static int g_unkSlot[16];
static std::atomic<uint64_t> g_unkHits[16];
static std::atomic<int> g_unkN{0};
static SRWLOCK g_unkLock = SRWLOCK_INIT;
// Which module calls each hook (by return address): game exe, an interposer, ...
struct PageEnt { std::atomic<uintptr_t> page{0}; std::atomic<int> mod{-1}; };
static PageEnt g_pages[1024];
static wchar_t g_modName[33][64] = {};
static HMODULE g_modH[32];
static int g_modN = 0;
static SRWLOCK g_modLock = SRWLOCK_INIT;
static std::atomic<uint64_t> g_callerCnt[HI_COUNT][33];
static std::atomic<uint64_t> g_clearNull{0}, g_clearSet{0}, g_execPso{0}, g_execNoPso{0};
static std::atomic<int> g_sampleClear{0}, g_sampleExec{0};

// ---- command signatures: what does each ExecuteIndirect actually do? ----
enum : uint32_t { SF_DRAW = 1, SF_DRAWIDX = 2, SF_DISPATCH = 4, SF_MESH = 8, SF_RAYS = 16, SF_STATE = 32 };
struct SigInfo {
    uint32_t stride = 0, flags = 0;
    bool rootSig = false;
    char desc[120] = {};
    std::atomic<uint64_t> calls{0}, callsPso{0};
    std::atomic<uint32_t> maxCount{0};
};
static SRWLOCK g_sigLock = SRWLOCK_INIT;
static std::unordered_map<const void*, SigInfo*> g_sigMap;       // interface pointer(s) -> info (never freed)
static std::vector<SigInfo*> g_sigList;
static std::atomic<uint64_t> g_sigUnknownCalls{0};
static std::atomic<uint64_t> g_execByCls[4];                     // 0 unknown sig, 1 draw, 2 dispatch, 3 state only

static uint8_t SigEventType(const SigInfo* si) {
    if (!si) return T_EXECIND;
    if (si->flags & (SF_DRAW | SF_DRAWIDX | SF_MESH)) return T_EXECIND_DRAW;
    if (si->flags & (SF_DISPATCH | SF_RAYS)) return T_EXECIND_DISP;
    return T_EXECIND_STATE;
}
static int SigClassIndex(const SigInfo* si) {
    uint8_t t = SigEventType(si);
    return t == T_EXECIND_DRAW ? 1 : t == T_EXECIND_DISP ? 2 : t == T_EXECIND_STATE ? 3 : 0;
}
static const SigInfo* LookupSig(const void* sig) {
    AcquireSRWLockShared(&g_sigLock);
    auto it = g_sigMap.find(sig);
    const SigInfo* r = it == g_sigMap.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_sigLock);
    return r;
}
static SigInfo* RegisterSig(IUnknown* obj, const D3D12_COMMAND_SIGNATURE_DESC* d, bool hasRoot) {
    static const char* const kArg[12] = {"DRAW", "DRAW_INDEXED", "DISPATCH", "VBV", "IBV", "CONST", "CBV", "SRV", "UAV",
                                         "DISPATCH_RAYS", "DISPATCH_MESH", "INCR_CONST"};
    SigInfo* si = new SigInfo();
    si->stride = d->ByteStride;
    si->rootSig = hasRoot;
    int len = 0;
    for (UINT i = 0; i < d->NumArgumentDescs && d->pArgumentDescs; i++) {
        int t = (int)d->pArgumentDescs[i].Type;
        switch (t) {
            case 0: si->flags |= SF_DRAW; break;
            case 1: si->flags |= SF_DRAWIDX; break;
            case 2: si->flags |= SF_DISPATCH; break;
            case 9: si->flags |= SF_RAYS; break;
            case 10: si->flags |= SF_MESH; break;
            default: si->flags |= SF_STATE; break;
        }
        if (len < (int)sizeof si->desc - 20)
            len += snprintf(si->desc + len, sizeof si->desc - len, "%s%s", len ? "," : "", t >= 0 && t < 12 ? kArg[t] : "?");
    }
    IUnknown* canon = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(IUnknown), (void**)&canon))) canon = nullptr;
    AcquireSRWLockExclusive(&g_sigLock);
    g_sigMap[(const void*)obj] = si;
    if (canon) g_sigMap[(const void*)canon] = si;
    g_sigList.push_back(si);
    ReleaseSRWLockExclusive(&g_sigLock);
    if (canon) canon->Release();
    return si;
}

// ---- queues: type, per-queue counters, and the fences used by the serialization experiments ----
struct QState {
    const void* q = nullptr;
    int type = -1, priority = 0;                 // type: D3D12_COMMAND_LIST_TYPE (0 direct, 2 compute, 3 copy), -1 unknown
    ID3D12Fence* fence = nullptr;                // only created when an experiment is on
    const void* devKey = nullptr;                // ID3D12Device pointer the queue belongs to (fences are per device)
    std::atomic<uint64_t> val{0};                // last value we signalled
    std::atomic<uint64_t> batches{0}, lists{0};
    SRWLOCK mu = SRWLOCK_INIT;
};
static SRWLOCK g_qLock = SRWLOCK_INIT;
static std::unordered_map<const void*, QState*> g_qMap;
static std::vector<QState*> g_queues;
static std::atomic<uint64_t> g_listTypeCnt[5];   // lists created, by D3D12_COMMAND_LIST_TYPE (index 4 = other)
static const char* QTypeName(int t) { return t == 0 ? "DIRECT" : t == 1 ? "BUNDLE" : t == 2 ? "COMPUTE" : t == 3 ? "COPY" : "?"; }

static int ModIndexFor(const void* ra) {
    uintptr_t page = (uintptr_t)ra >> 12;
    PageEnt& e = g_pages[(page * 2654435761u) & 1023];
    if (e.page.load(std::memory_order_relaxed) == page) {
        int m = e.mod.load(std::memory_order_relaxed);
        if (m >= 0) return m;
    }
    int idx = 32;                                            // 32 = unknown / not in a module
    HMODULE h = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ra, &h) && h) {
        AcquireSRWLockExclusive(&g_modLock);
        for (int i = 0; i < g_modN; i++) if (g_modH[i] == h) idx = i;
        if (idx == 32 && g_modN < 32) {
            wchar_t full[MAX_PATH];
            GetModuleFileNameW(h, full, MAX_PATH);
            const wchar_t* base = wcsrchr(full, L'\\');
            wcsncpy_s(g_modName[g_modN], 64, base ? base + 1 : full, _TRUNCATE);
            g_modH[g_modN] = h;
            idx = g_modN++;
        }
        ReleaseSRWLockExclusive(&g_modLock);
    }
    e.page.store(0, std::memory_order_relaxed);
    e.mod.store(idx, std::memory_order_relaxed);
    e.page.store(page, std::memory_order_relaxed);
    return idx;
}

static const void* g_classVt[16];
static int g_classN = 0;

static const IID* g_listIid[11];
static int g_listIidN = 0;

void PatchListVtable(void** vt, int level);

static inline double Now() { return (double)(GetTickCount64() - g_t0) / 1000.0; }

// ---------------------------------------------------------------------------------------------
// Slot discovery. The slot numbers are decoded from the SDK headers on the build machine: a pointer to a
// virtual member function in MSVC is a tiny thunk "mov rax,[rcx]; jmp [rax+N*8]". If decoding and my
// hardcoded expectation disagree, that slot is NOT hooked (safer than hooking the wrong function).
// ---------------------------------------------------------------------------------------------
template <class PMF> static int VSlot(PMF pmf) {
    if (sizeof(PMF) != sizeof(void*)) return -1;
    const uint8_t* p = nullptr;
    memcpy(&p, &pmf, sizeof p);
    if (!p || !IsReadable(p, 16)) return -1;
    if (p[0] == 0xE9) {                                     // incremental-link jump stub
        p = p + 5 + *(const int32_t*)(p + 1);
        if (!IsReadable(p, 16)) return -1;
    }
    if (p[0] == 0x48 && p[1] == 0x8B && p[2] == 0x01) {     // mov rax,[rcx]
        if (p[3] == 0xFF && p[4] == 0x20) return 0;                                  // jmp [rax]
        if (p[3] == 0xFF && p[4] == 0x60) return (int)(int8_t)p[5] / 8;              // jmp [rax+d8]
        if (p[3] == 0xFF && p[4] == 0xA0) return *(const int32_t*)(p + 5) / 8;       // jmp [rax+d32]
    }
    return -1;
}
static int Resolve(const char* name, int decoded, int expected) {
    if (decoded >= 0 && expected >= 0 && decoded != expected) {
        Log("flight: slot %s decodes to %d but I expected %d -> NOT hooking it", name, decoded, expected);
        return -1;
    }
    int v = decoded >= 0 ? decoded : expected;
    Log("flight: slot %s = %d (%s)", name, v, decoded >= 0 ? "decoded" : "fallback");
    return v;
}

// ---------------------------------------------------------------------------------------------
// Pipeline registry
// ---------------------------------------------------------------------------------------------
static bool HashOf(const D3D12_SHADER_BYTECODE& bc, Hash128* h) {
    const uint8_t* b = (const uint8_t*)bc.pShaderBytecode;
    if (!b || bc.BytecodeLength < 20 || !IsReadable(b, 20) || memcmp(b, "DXBC", 4) != 0) return false;
    memcpy(h, b + 4, 16);
    return true;
}
static void Hex(const Hash128& h, char* out, int digits) {
    const uint8_t* b = (const uint8_t*)&h;
    for (int i = 0; i < digits / 2; i++) snprintf(out + 2 * i, 3, "%02x", b[i]);
    out[digits] = 0;
}
// ini lists of shader hash prefixes (hex, 6..32 digits, separated by anything that is not a hex digit)
static std::vector<std::string> g_dumpHashes, g_skipHashes;
static bool g_skipActive = false;
static std::atomic<uint64_t> g_skipped{0};
static std::vector<std::string> ParseHashList(const wchar_t* section, const wchar_t* key) {
    std::vector<std::string> out;
    wchar_t buf[2048];
    GetPrivateProfileStringW(section, key, L"", buf, 2048, g_iniPath);
    std::string cur;
    for (const wchar_t* p = buf;; p++) {
        wchar_t c = *p;
        if ((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f')) cur += (char)c;
        else if (c >= L'A' && c <= L'F') cur += (char)(c + 32);
        else { if (cur.size() >= 6) out.push_back(cur); cur.clear(); }
        if (!c) break;
    }
    return out;
}
static bool HashMatches(const Hash128& h, const std::vector<std::string>& list) {
    if (list.empty()) return false;
    char hex[33];
    Hex(h, hex, 32);
    for (const std::string& w : list) if (strncmp(hex, w.c_str(), w.size()) == 0) return true;
    return false;
}
static void StorePso(const void* pso, const PsoInfo& in) {
    PsoInfo pi = in;
    if (g_skipActive)
        for (int i = 0; i < 8; i++)
            if ((pi.mask & (1u << i)) && HashMatches(pi.sh[i], g_skipHashes)) pi.skip = true;
    AcquireSRWLockExclusive(&g_psoLock);
    g_pso[pso] = pi;
    ReleaseSRWLockExclusive(&g_psoLock);
}
static bool PsoSkip(const void* pso) {
    AcquireSRWLockShared(&g_psoLock);
    auto it = g_pso.find(pso);
    bool r = it != g_pso.end() && it->second.skip;
    ReleaseSRWLockShared(&g_psoLock);
    return r;
}
static inline void SetCur(Rec* r, const void* pso) {
    r->curPso = pso;
    r->curSkip = g_skipActive && pso && PsoSkip(pso);
}
struct StreamCtx { PsoInfo* pi; const uint8_t* s; };
static void StreamVisit(uint32_t type, size_t inner, void* c) {
    StreamCtx* x = (StreamCtx*)c;
    int idx;
    switch (type) {
        case 1: idx = 0; break;  case 2: idx = 1; break;  case 3: idx = 2; break;  case 4: idx = 3; break;
        case 5: idx = 4; break;  case 6: idx = 5; break;  case 24: idx = 6; break; case 25: idx = 7; break;
        default: return;
    }
    D3D12_SHADER_BYTECODE bc;
    memcpy(&bc, x->s + inner, sizeof bc);
    if (HashOf(bc, &x->pi->sh[idx])) {
        x->pi->mask |= (uint16_t)(1u << idx);
        if (!g_dumpHashes.empty() && HashMatches(x->pi->sh[idx], g_dumpHashes)) ProxyDumpShader(bc);
    }
}
// "VS=aaaaaaaa PS=bbbbbbbb" (digits = 8 for logs, 32 for the file)
static std::string DescribePso(const void* pso, int digits) {
    PsoInfo pi;
    bool known = false;
    AcquireSRWLockShared(&g_psoLock);
    auto it = g_pso.find(pso);
    if (it != g_pso.end()) { pi = it->second; known = true; }
    ReleaseSRWLockShared(&g_psoLock);
    if (!known) return pso ? "[pso not registered]" : "[no pso set]";
    std::string s = "[";
    for (int i = 0; i < 8; i++) {
        if (!(pi.mask & (1u << i))) continue;
        char hx[40];
        Hex(pi.sh[i], hx, digits);
        if (s.size() > 1) s += ' ';
        s += kShName[i];
        s += '=';
        s += hx;
    }
    return s + "]";
}

// ---------------------------------------------------------------------------------------------
// PIX event strings
// ---------------------------------------------------------------------------------------------
static inline bool Printable(uint8_t c) { return c >= 32 && c < 127; }
static std::string DecodePix(UINT md, const void* data, UINT size) {
    std::string s;
    const uint8_t* b = (const uint8_t*)data;
    if (size > 2048) size = 2048;
    if (md == 0) {                                          // legacy UNICODE
        const wchar_t* w = (const wchar_t*)b;
        for (UINT i = 0; i < size / 2 && w[i] && s.size() < 200; i++) s += (w[i] < 127 && w[i] >= 32) ? (char)w[i] : '?';
        return s;
    }
    if (md == 1) {                                          // legacy ANSI
        for (UINT i = 0; i < size && b[i] && s.size() < 200; i++) s += Printable(b[i]) ? (char)b[i] : '?';
        return s;
    }
    // PIX3 blob: [event info u64][color u64][optional string-info u64][text...]. Find the first printable run.
    for (UINT off = 16; off + 3 <= size; off++) {
        bool wide = off + 5 <= size && Printable(b[off]) && b[off + 1] == 0 && Printable(b[off + 2]) &&
                    b[off + 3] == 0 && Printable(b[off + 4]);
        bool narrow = Printable(b[off]) && Printable(b[off + 1]) && Printable(b[off + 2]);
        if (wide) {
            for (UINT i = off; i + 1 < size && s.size() < 200; i += 2) {
                if (b[i + 1] != 0 || !Printable(b[i])) break;
                s += (char)b[i];
            }
            return s;
        }
        if (narrow) {
            for (UINT i = off; i < size && Printable(b[i]) && s.size() < 200; i++) s += (char)b[i];
            return s;
        }
    }
    char hx[64] = "blob:";
    for (UINT i = 0; i < 12 && i < size; i++) snprintf(hx + strlen(hx), 4, "%02x ", b[i]);
    return hx;
}
static uint32_t Intern(UINT md, const void* data, UINT size) {
    if (!data || !size) return 0;
    UINT n = size < 512 ? size : 512;
    uint64_t h = 1469598103934665603ull ^ md;
    const uint8_t* p = (const uint8_t*)data;
    for (UINT i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    AcquireSRWLockShared(&g_strLock);
    auto it = g_strByHash.find(h);
    uint32_t id = it == g_strByHash.end() ? 0xFFFFFFFFu : it->second;
    ReleaseSRWLockShared(&g_strLock);
    if (id != 0xFFFFFFFFu) return id;
    std::string s = DecodePix(md, data, size);
    AcquireSRWLockExclusive(&g_strLock);
    if (g_strings.size() < 200000) {
        id = (uint32_t)g_strings.size();
        g_strings.push_back(s);
        g_strByHash[h] = id;
    } else {
        id = 0;
    }
    ReleaseSRWLockExclusive(&g_strLock);
    return id;
}
static std::string Str(uint32_t id) {
    std::string s;
    AcquireSRWLockShared(&g_strLock);
    if (id < g_strings.size()) s = g_strings[id];
    ReleaseSRWLockShared(&g_strLock);
    return s;
}

// ---------------------------------------------------------------------------------------------
// Recording
// ---------------------------------------------------------------------------------------------
static Rec* GetRec(const void* self) {
    uint32_t ep = g_epoch.load(std::memory_order_acquire);
    if (t_self == self && t_epoch == ep) return t_rec;
    AcquireSRWLockShared(&g_actLock);
    auto it = g_active.find(self);
    Rec* r = it == g_active.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_actLock);
    if (!r) {                                               // list we never saw being created
        g_lazyRecs.fetch_add(1, std::memory_order_relaxed);
        r = new Rec();
        r->canon = self;
        AcquireSRWLockExclusive(&g_actLock);
        auto ins = g_active.emplace(self, r);
        if (!ins.second) { delete r; r = ins.first->second; }
        g_alias.emplace(self, self);
        ReleaseSRWLockExclusive(&g_actLock);
    }
    t_self = self;
    t_rec = r;
    t_epoch = ep;
    return r;
}
// Bits for ini InjectDrawIf: 1 dispatch, 2 ExecuteIndirect(dispatch), 4 ExecuteIndirect(draw), 8 draw, 16 copy/resolve, 32 clear/discard
static inline uint32_t DirtyBit(uint8_t t) {
    switch (t) {
        case T_DISPATCH: case T_RAYS: return 1;
        case T_EXECIND_DISP: return 2;
        case T_EXECIND_DRAW: return 4;
        case T_EXECIND: return 6;
        case T_DRAW: case T_DRAWIDX: case T_MESH: case T_BUNDLE: return 8;
        case T_COPY_BUF: case T_COPY_TEX: case T_COPY_RES: case T_RESOLVE: return 16;
        case T_CLEAR_DSV: case T_CLEAR_RTV: case T_CLEAR_UAV: case T_DISCARD: return 32;
        default: return 0;
    }
}
static inline void PushWork(Rec* r, uint8_t type) {
    r->dirty |= DirtyBit(type);
    if (type == T_DRAW || type == T_DRAWIDX || type == T_MESH || type == T_EXECIND_DRAW) r->drawCount++;
    if (!r->ev.empty()) {
        Ev& l = r->ev.back();
        if (l.type == type && l.obj == r->curPso) { l.aux++; return; }
    }
    if (r->ev.size() < (size_t)kMaxEv) r->ev.push_back(Ev{type, 1, r->curPso});
}
static inline void PushMarker(Rec* r, uint8_t type, uint32_t id) {
    if (r->ev.size() < (size_t)kMaxEv) r->ev.push_back(Ev{type, id, nullptr});
}

// Direct, compute and copy lists are different runtime classes (barrier, copy and clear handling checks the list type), so a
// forwarded call must go to the original of the SAME class. The first list of each type to be registered tells us its class
// vtable; later (cloned) vtables of lists of that type forward to that class's originals.
static void* g_classByType[5];                               // [list type] -> first vtable seen for that type
static bool IsListHit(int hitId) { return !(hitId >= HI_EXECCL && hitId <= HI_CREATESIG); }
static int ListTypeOf(const void* self) {
    int t = (int)((ID3D12CommandList*)self)->GetType();
    return t >= 0 && t < 5 ? t : 4;
}
static void* ClassOrig(OrigMap& m, const void* self) {
    void** src = (void**)g_classByType[ListTypeOf(self)];
    return src ? m.FindVt(src) : nullptr;
}

static Rec* RegisterList(IUnknown* obj) {
    IUnknown* canon = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(IUnknown), (void**)&canon)) || !canon) return nullptr;
    AcquireSRWLockShared(&g_actLock);
    auto known = g_active.find(canon);
    Rec* existing = known == g_active.end() ? nullptr : known->second;
    ReleaseSRWLockShared(&g_actLock);

    std::vector<const void*> ptrs;
    ptrs.push_back(obj);
    ptrs.push_back(canon);
    for (int l = 0; l < (g_fc.qiAll ? g_listIidN : 0); l++) {
        IUnknown* p = nullptr;
        if (SUCCEEDED(obj->QueryInterface(*g_listIid[l], (void**)&p)) && p) {
            ptrs.push_back(p);
            PatchListVtable(*(void***)p, l);
            p->Release();
        }
    }
    PatchListVtable(*(void***)obj, 0);                      // whatever version the game asked for: base slots at least
    {
        void** vt0 = *(void***)obj;
        int lt = ListTypeOf(obj);
        if (!g_classByType[lt]) {
            g_classByType[lt] = (void*)vt0;
            Log("flight: command-list type %d: reference class vtable %p", lt, (void*)vt0);
        }
        bool fresh = true;
        for (int i = 0; i < g_classN; i++) if (g_classVt[i] == vt0) fresh = false;
        if (fresh && g_classN < 16) {
            g_classVt[g_classN++] = vt0;
            std::vector<const void*> d(ptrs);
            std::sort(d.begin(), d.end());
            d.erase(std::unique(d.begin(), d.end()), d.end());
            wchar_t mod[MAX_PATH + 40];
            ModuleOf(vt0, mod, MAX_PATH + 40);
            Log("flight: new command-list class: object %p, vtable %p [%ls], %zu distinct interface pointers", (void*)obj, (void*)vt0, mod, d.size());
        }
    }
    Rec* r = existing ? existing : new Rec();
    r->canon = canon;
    AcquireSRWLockExclusive(&g_actLock);
    for (const void* p : ptrs) { g_active[p] = r; g_alias[p] = canon; }
    ReleaseSRWLockExclusive(&g_actLock);
    g_epoch.fetch_add(1, std::memory_order_acq_rel);
    canon->Release();
    return r;
}

// draws per closed DIRECT/COMPUTE list: 0 | 1-15 | 16-63 | 64-255 | 256-1023 | 1024-4095 | 4096+
static std::atomic<uint64_t> g_listDrawHist[7];
static std::atomic<uint32_t> g_listDrawMax{0};
static void OnClose(void* self) {
    Rec* r = GetRec(self);
    {
        uint32_t d = r->drawCount;
        int b = d == 0 ? 0 : d < 16 ? 1 : d < 64 ? 2 : d < 256 ? 3 : d < 1024 ? 4 : d < 4096 ? 5 : 6;
        g_listDrawHist[b].fetch_add(1, std::memory_order_relaxed);
        uint32_t m = g_listDrawMax.load(std::memory_order_relaxed);
        while (d > m && !g_listDrawMax.compare_exchange_weak(m, d, std::memory_order_relaxed)) {}
    }
    double t = Now();
    AcquireSRWLockExclusive(&g_ringLock);
    uint32_t slot = g_ringHead++ % kRing;
    Closed& c = g_ring[slot];
    c.canon = r->canon;
    c.queue = nullptr;
    c.closeSeq = ++g_closeSeq;
    c.submitSeq = 0;
    c.tClose = t;
    c.tSubmit = 0;
    c.ev = r->ev;
    g_lastClosed[r->canon] = slot;
    ReleaseSRWLockExclusive(&g_ringLock);
}

static void NoteSubmit(void* queue, UINT n, ID3D12CommandList* const* pp) {
    const void* canon[64];
    UINT m = n < 64 ? n : 64;
    double t = Now();
    AcquireSRWLockShared(&g_actLock);
    for (UINT i = 0; i < m; i++) {
        auto it = g_alias.find((const void*)pp[i]);
        canon[i] = it == g_alias.end() ? (const void*)pp[i] : it->second;
    }
    ReleaseSRWLockShared(&g_actLock);
    AcquireSRWLockExclusive(&g_ringLock);
    for (UINT i = 0; i < m; i++) {
        auto it = g_lastClosed.find(canon[i]);
        if (it == g_lastClosed.end() || g_ring[it->second].canon != canon[i]) { g_unmatched++; continue; }
        Closed& c = g_ring[it->second];
        c.submitSeq = ++g_submitSeq;
        c.queue = queue;
        c.tSubmit = t;
        g_sub[g_subHead++ % kSubRing] = Sub{it->second, c.closeSeq, c.submitSeq};
    }
    ReleaseSRWLockExclusive(&g_ringLock);
}

// ---------------------------------------------------------------------------------------------
// Hooks (self is typed void* on purpose: the object may be any interface version)
// ---------------------------------------------------------------------------------------------
using PFN_Close = HRESULT(STDMETHODCALLTYPE*)(void*);
using PFN_Reset = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PFN_ClearState = void(STDMETHODCALLTYPE*)(void*, ID3D12PipelineState*);
using PFN_Draw = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
using PFN_DrawIdx = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, INT, UINT);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using PFN_SetPso = void(STDMETHODCALLTYPE*)(void*, void*);
using PFN_ExecBundle = void(STDMETHODCALLTYPE*)(void*, void*);
using PFN_Marker = void(STDMETHODCALLTYPE*)(void*, UINT, const void*, UINT);
using PFN_EndEvent = void(STDMETHODCALLTYPE*)(void*);
using PFN_ExecInd = void(STDMETHODCALLTYPE*)(void*, void*, UINT, void*, UINT64, void*, UINT64);
using PFN_Rays = void(STDMETHODCALLTYPE*)(void*, const void*);

// Finds the function to forward to. The per-vtable table is tried first. Some engines cache a function pointer
// read from one object's vtable and call it on objects of another class (whose vtable we never patched); for those,
// the object's own vtable slot still holds the right original, so use that. Last resort: first recorded original.
// ---------------------------------------------------------------------------------------------
// Slot guard. On this driver the D3D12 runtime re-points hot command-list slots (draw, dispatch, SetPipelineState...)
// straight at the user-mode driver (nvwgf2umx.dll) after our patch, so those calls stop reaching us. The guard notices
// when one of our slots was overwritten by the runtime/driver, adopts the new target as the function to forward to,
// and puts the hook back. Entries pointing anywhere else (another hooker chained after us) are left alone to avoid loops.
// ---------------------------------------------------------------------------------------------
struct GuardEnt { void** vt; int slot; void* hook; OrigMap* map; };
static GuardEnt g_guard[1024];
static std::atomic<int> g_guardN{0};
static SRWLOCK g_guardLock = SRWLOCK_INIT;
static std::atomic<uint64_t> g_repatch{0}, g_refused{0};
static bool g_guardTrustAll = false;                        // test hook only

static bool TrustedTarget(const void* p) {
    if (g_guardTrustAll) return true;
    HMODULE h = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &h) || !h)
        return false;
    wchar_t full[MAX_PATH];
    if (!GetModuleFileNameW(h, full, MAX_PATH)) return false;
    wchar_t low[MAX_PATH];
    wcscpy_s(low, full);
    _wcslwr_s(low);
    const wchar_t* base = wcsrchr(low, L'\\');
    base = base ? base + 1 : low;
    return wcscmp(base, L"d3d12core.dll") == 0 || wcsstr(low, L"\\driverstore\\") != nullptr || wcsncmp(base, L"nvwgf2um", 8) == 0;
}

static void PatchG(void** vt, int slot, void* hook, OrigMap& m) {
    Patch(vt, slot, hook, m);
    AcquireSRWLockExclusive(&g_guardLock);
    int n = g_guardN.load();
    bool have = false;
    for (int i = 0; i < n; i++) if (g_guard[i].vt == vt && g_guard[i].slot == slot) have = true;
    if (!have && n < 1024) {
        g_guard[n] = GuardEnt{vt, slot, hook, &m};
        g_guardN.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_guardLock);
}

static void GuardVtable(void** vt) {
    int n = g_guardN.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) {
        GuardEnt& g = g_guard[i];
        if (g.vt != vt) continue;
        void* cur = g.vt[g.slot];
        if (cur == g.hook) continue;
        if (!TrustedTarget(cur)) {
            if (g_refused.fetch_add(1) < 5) {
                wchar_t mod[MAX_PATH + 40];
                ModuleOf(cur, mod, MAX_PATH + 40);
                Log("flight: slot %d of vtable %p was replaced by %p [%ls], not a runtime/driver address: leaving it", g.slot, (void*)vt, cur, mod);
            }
            continue;
        }
        OrigMap& m = *g.map;
        int c = m.n.load(std::memory_order_acquire);
        for (int j = 0; j < c; j++)
            if (m.e[j].vt == vt) { m.e[j].fn = cur; break; }            // forward to the new (driver) target
        DWORD old;
        VirtualProtect(&vt[g.slot], sizeof(void*), PAGE_READWRITE, &old);
        vt[g.slot] = g.hook;
        VirtualProtect(&vt[g.slot], sizeof(void*), old, &old);
        if (g_repatch.fetch_add(1) < 12) {
            wchar_t mod[MAX_PATH + 40];
            ModuleOf(cur, mod, MAX_PATH + 40);
            Log("flight: slot %d of vtable %p had been re-pointed to %p [%ls]; hook restored", g.slot, (void*)vt, cur, mod);
        }
    }
}

static void NoteUnknown(const void* vt, int slot) {
    int n = g_unkN.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (g_unkVt[i] == vt && g_unkSlot[i] == slot) { g_unkHits[i].fetch_add(1, std::memory_order_relaxed); return; }
    AcquireSRWLockExclusive(&g_unkLock);
    n = g_unkN.load();
    for (int i = 0; i < n; i++)
        if (g_unkVt[i] == vt && g_unkSlot[i] == slot) { g_unkHits[i].fetch_add(1); ReleaseSRWLockExclusive(&g_unkLock); return; }
    if (n < 16) {
        g_unkVt[n] = vt; g_unkSlot[n] = slot; g_unkHits[n].store(1);
        g_unkN.store(n + 1, std::memory_order_release);
        wchar_t mod[MAX_PATH + 40];
        ModuleOf(vt, mod, MAX_PATH + 40);
        Log("flight: hook for slot %d called on an unpatched vtable %p [%ls]", slot, vt, mod);
        static std::atomic<int> dumped{0};
        if (dumped.fetch_add(1) < 3) {
            static const int ks[] = {0, 2, 9, 10, 11, 12, 13, 14, 25, 56, 57, 58, 59};
            void* const* tbl = (void* const*)vt;
            for (int k : ks) {
                wchar_t sm[MAX_PATH + 40];
                ModuleOf(tbl[k], sm, MAX_PATH + 40);
                Log("flight:     vt[%d] = %p [%ls]", k, tbl[k], sm);
            }
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery(vt, &mbi, sizeof mbi))
                Log("flight:     vtable memory: base %p size 0x%llx type 0x%lx protect 0x%lx", mbi.AllocationBase,
                    (unsigned long long)mbi.RegionSize, (unsigned long)mbi.Type, (unsigned long)mbi.Protect);
        }
    }
    ReleaseSRWLockExclusive(&g_unkLock);
}

static void AdoptClone(void** vt, const void* self, int hitId);
static std::atomic<uint64_t> g_cloneAdopted{0};

static void* Orig(OrigMap& m, const void* self, int slot, void* hook, int hitId, const void* ra) {
    g_hit[hitId].fetch_add(1, std::memory_order_relaxed);
    g_callerCnt[hitId][ModIndexFor(ra)].fetch_add(1, std::memory_order_relaxed);
    void* o = m.Find(self);
    if (o) return o;
    void** vt = *(void***)self;
    NoteUnknown(vt, slot);
    if (g_fc.clones) {                                      // runtime-cloned list vtable: hook its slots too
        AdoptClone(vt, self, hitId);
        o = m.Find(self);
        if (o) return o;
    }
    if (slot >= 0) {
        void* cur = vt ? vt[slot] : nullptr;
        if (cur && cur != hook) return cur;
    }
    if (IsListHit(hitId)) {
        void* c = ClassOrig(m, self);                       // same list type as the caller, not just "the first one ever"
        if (c) return c;
    }
    int n = m.n.load(std::memory_order_acquire);
    return n > 0 ? m.e[0].fn : nullptr;
}

// ---- barrier injection (ini InjectBarriers...): defined further down, after the barrier hooks ----
enum : int { INJ_DISPATCH = 1, INJ_EXECIND = 2, INJ_DRAW = 4, INJ_MARKER = 8, INJ_CLOSE = 16 };
static int g_injMask = 0;
static void InjectBarrierSlow(void* self, Rec* r, int why);
static inline void Inject(void* self, Rec* r, int why) { if (g_injMask & why) InjectBarrierSlow(self, r, why); }

static HRESULT STDMETHODCALLTYPE H_Close(void* self) {
    PFN_Close o = (PFN_Close)Orig(g_oClose, self, g_s.close, (void*)H_Close, HI_CLOSE, FL_RET());
    if (!o) { FailLog("Close: no original", E_FAIL); return E_FAIL; }
    FFIRST("Close");
    GuardVtable(*(void***)self);
    if (g_injMask & INJ_CLOSE) Inject(self, GetRec(self), INJ_CLOSE);     // drain the GPU at the end of every list
    HRESULT hr = o(self);
    if (SUCCEEDED(hr)) OnClose(self); else FailLog("Close", hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_Reset(void* self, ID3D12CommandAllocator* a, ID3D12PipelineState* ps) {
    PFN_Reset o = (PFN_Reset)Orig(g_oReset, self, g_s.reset, (void*)H_Reset, HI_RESET, FL_RET());
    if (!o) { FailLog("Reset: no original", E_FAIL); return E_FAIL; }
    FFIRST("Reset");
    HRESULT hr = o(self, a, ps);
    GuardVtable(*(void***)self);
    if (SUCCEEDED(hr)) {
        Rec* r = GetRec(self);
        r->ev.clear();
        r->mstack.clear();
        r->inRp = false;
        r->ltype = -1;
        r->e7 = nullptr;
        r->e7Tried = false;
        r->injCtr = 0;
        r->drawCount = 0;
        r->dirty = 0xFFu;
        SetCur(r, ps);
    } else {
        FailLog("Reset", hr);
    }
    return hr;
}
static void STDMETHODCALLTYPE H_ClearState(void* self, ID3D12PipelineState* ps) {
    PFN_ClearState o = (PFN_ClearState)Orig(g_oClearState, self, g_s.clearState, (void*)H_ClearState, HI_CLEAR, FL_RET());
    if (!o) return;
    GuardVtable(*(void***)self);
    SetCur(GetRec(self), ps);
    (ps ? g_clearSet : g_clearNull).fetch_add(1, std::memory_order_relaxed);
    if (g_sampleClear.fetch_add(1) < 12) Log("flight: sample ClearState(pso=%p) on list %p", (void*)ps, self);
    o(self, ps);
}
static void STDMETHODCALLTYPE H_Draw(void* self, UINT a, UINT b, UINT c, UINT d) {
    PFN_Draw o = (PFN_Draw)Orig(g_oDraw, self, g_s.draw, (void*)H_Draw, HI_DRAW, FL_RET());
    if (!o) return;
    FFIRST("DrawInstanced");
    Rec* r = GetRec(self);
    if (r->curSkip) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    Inject(self, r, INJ_DRAW);
    PushWork(r, T_DRAW);
    o(self, a, b, c, d);
}
static void STDMETHODCALLTYPE H_DrawIdx(void* self, UINT a, UINT b, UINT c, INT d, UINT e) {
    PFN_DrawIdx o = (PFN_DrawIdx)Orig(g_oDrawIdx, self, g_s.drawIdx, (void*)H_DrawIdx, HI_DRAWIDX, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    if (r->curSkip) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    Inject(self, r, INJ_DRAW);
    PushWork(r, T_DRAWIDX);
    o(self, a, b, c, d, e);
}
static void STDMETHODCALLTYPE H_Dispatch(void* self, UINT x, UINT y, UINT z) {
    PFN_Dispatch o = (PFN_Dispatch)Orig(g_oDispatch, self, g_s.dispatch, (void*)H_Dispatch, HI_DISPATCH, FL_RET());
    if (!o) return;
    FFIRST("Dispatch");
    Rec* r = GetRec(self);
    if (r->curSkip) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    Inject(self, r, INJ_DISPATCH);
    PushWork(r, T_DISPATCH);
    o(self, x, y, z);
}
static void STDMETHODCALLTYPE H_SetPso(void* self, void* pso) {
    PFN_SetPso o = (PFN_SetPso)Orig(g_oSetPso, self, g_s.setPso, (void*)H_SetPso, HI_SETPSO, FL_RET());
    if (!o) return;
    SetCur(GetRec(self), pso);
    o(self, pso);
}
static void STDMETHODCALLTYPE H_SetPso1(void* self, void* so) {
    PFN_SetPso o = (PFN_SetPso)Orig(g_oSetPso1, self, g_s.setPso1, (void*)H_SetPso1, HI_SETPSO1, FL_RET());
    if (!o) return;
    SetCur(GetRec(self), so);
    o(self, so);
}
static void STDMETHODCALLTYPE H_ExecBundle(void* self, void* bundle) {
    PFN_ExecBundle o = (PFN_ExecBundle)Orig(g_oExecBundle, self, g_s.execBundle, (void*)H_ExecBundle, HI_BUNDLE, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    Inject(self, r, INJ_DRAW);
    r->dirty |= 8;
    if (r->ev.size() < (size_t)kMaxEv) r->ev.push_back(Ev{T_BUNDLE, 1, bundle});
    o(self, bundle);
}
static void STDMETHODCALLTYPE H_SetMarker(void* self, UINT md, const void* data, UINT size) {
    PFN_Marker o = (PFN_Marker)Orig(g_oSetMarker, self, g_s.setMarker, (void*)H_SetMarker, HI_MARKER, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    PushMarker(r, T_MARK, Intern(md, data, size));
    Inject(self, r, INJ_MARKER);
    o(self, md, data, size);
}
static void STDMETHODCALLTYPE H_BeginEvent(void* self, UINT md, const void* data, UINT size) {
    PFN_Marker o = (PFN_Marker)Orig(g_oBeginEvent, self, g_s.beginEvent, (void*)H_BeginEvent, HI_BEGIN, FL_RET());
    if (!o) return;
    FFIRST("BeginEvent");
    Rec* r = GetRec(self);
    uint32_t sid = Intern(md, data, size);
    PushMarker(r, T_BEGIN, sid);
    if (r->mstack.size() < 64) r->mstack.push_back(sid);
    Inject(self, r, INJ_MARKER);
    o(self, md, data, size);
}
static void STDMETHODCALLTYPE H_EndEvent(void* self) {
    PFN_EndEvent o = (PFN_EndEvent)Orig(g_oEndEvent, self, g_s.endEvent, (void*)H_EndEvent, HI_END, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    PushMarker(r, T_END, 0);
    Inject(self, r, INJ_MARKER);
    if (!r->mstack.empty()) r->mstack.pop_back();
    o(self);
}
static void STDMETHODCALLTYPE H_ExecInd(void* self, void* sig, UINT n, void* a, UINT64 ao, void* c, UINT64 co) {
    PFN_ExecInd o = (PFN_ExecInd)Orig(g_oExecInd, self, g_s.execIndirect, (void*)H_ExecInd, HI_EXECIND, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    const SigInfo* si = LookupSig(sig);
    if (si) {
        SigInfo* m = const_cast<SigInfo*>(si);
        m->calls.fetch_add(1, std::memory_order_relaxed);
        if (r->curPso) m->callsPso.fetch_add(1, std::memory_order_relaxed);
        uint32_t cur = m->maxCount.load(std::memory_order_relaxed);
        while (n > cur && !m->maxCount.compare_exchange_weak(cur, n, std::memory_order_relaxed)) {}
    } else {
        g_sigUnknownCalls.fetch_add(1, std::memory_order_relaxed);
    }
    if (r->curSkip && si && (si->flags & (SF_DRAW | SF_DRAWIDX | SF_MESH | SF_DISPATCH))) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    g_execByCls[SigClassIndex(si)].fetch_add(1, std::memory_order_relaxed);
    Inject(self, r, INJ_EXECIND);
    PushWork(r, SigEventType(si));
    (r->curPso ? g_execPso : g_execNoPso).fetch_add(1, std::memory_order_relaxed);
    if (g_sampleExec.fetch_add(1) < 12)
        Log("flight: sample ExecuteIndirect(sig=%p [%s] max=%u args=%p+%llu count=%p+%llu) on list %p, current pso %p", sig,
            si ? si->desc : "signature never seen", n, a, (unsigned long long)ao, c, (unsigned long long)co, self, r->curPso);
    o(self, sig, n, a, ao, c, co);
}
static void STDMETHODCALLTYPE H_Rays(void* self, const void* desc) {
    PFN_Rays o = (PFN_Rays)Orig(g_oRays, self, g_s.dispatchRays, (void*)H_Rays, HI_RAYS, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    Inject(self, r, INJ_DISPATCH);
    PushWork(r, T_RAYS);
    o(self, desc);
}
static void STDMETHODCALLTYPE H_Mesh(void* self, UINT x, UINT y, UINT z) {
    PFN_Dispatch o = (PFN_Dispatch)Orig(g_oMesh, self, g_s.dispatchMesh, (void*)H_Mesh, HI_MESH, FL_RET());
    if (!o) return;
    Rec* r = GetRec(self);
    Inject(self, r, INJ_DRAW);
    PushWork(r, T_MESH);
    o(self, x, y, z);
}

// ---------------------------------------------------------------------------------------------------------------
// "GPU ops": everything besides draws/dispatches that makes the GPU do something and could therefore be what a stuck
// marker is really waiting for: resource barriers, copies, resolves, clears, discards, queries, render passes.
// ---------------------------------------------------------------------------------------------------------------
static inline void PushOp(Rec* r, uint8_t type, const void* obj, uint64_t x = 0, uint32_t aux = 1) {
    r->dirty |= DirtyBit(type);
    if (r->ev.size() < (size_t)kMaxEv) r->ev.push_back(Ev{type, aux, obj, x});
}
static const UINT kMaxBarrierEv = 8;                               // events recorded per barrier call (rest summarised)

using PFN_Barrier = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
static void STDMETHODCALLTYPE H_Barrier(void* self, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    PFN_Barrier o = (PFN_Barrier)Orig(g_oBarrier, self, g_s.barrier, (void*)H_Barrier, HI_BARRIER, FL_RET());
    if (!o) return;
    FFIRST("ResourceBarrier");
    if (b && n) {
        Rec* r = GetRec(self);
        UINT lim = n < kMaxBarrierEv ? n : kMaxBarrierEv;
        for (UINT i = 0; i < lim; i++) {
            const D3D12_RESOURCE_BARRIER& x = b[i];
            if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                uint32_t sub = x.Transition.Subresource > 0x3FFFFFFFu ? 0x3FFFFFFFu : x.Transition.Subresource;
                PushOp(r, T_BARRIER_TRANS, x.Transition.pResource,
                       ((uint64_t)x.Transition.StateBefore << 32) | (uint32_t)x.Transition.StateAfter, ((uint32_t)x.Flags & 3u) | (sub << 2));
            } else if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                PushOp(r, T_BARRIER_UAV, x.UAV.pResource, 0, (uint32_t)x.Flags & 3u);
            } else {
                PushOp(r, T_BARRIER_ALIAS, x.Aliasing.pResourceBefore, (uint64_t)(uintptr_t)x.Aliasing.pResourceAfter, (uint32_t)x.Flags & 3u);
            }
        }
        if (n > lim) PushOp(r, T_BARRIER_MORE, nullptr, 0, n - lim);
    }
    o(self, n, b);
}

using PFN_CopyBuf = void(STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
static void STDMETHODCALLTYPE H_CopyBuf(void* self, ID3D12Resource* d, UINT64 dOff, ID3D12Resource* s, UINT64 sOff, UINT64 n) {
    PFN_CopyBuf o = (PFN_CopyBuf)Orig(g_oCopyBuf, self, g_s.copyBuf, (void*)H_CopyBuf, HI_COPYBUF, FL_RET());
    if (!o) return;
    FFIRST("CopyBufferRegion");
    PushOp(GetRec(self), T_COPY_BUF, d, n, 1);
    o(self, d, dOff, s, sOff, n);
}
using PFN_CopyTex = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
static void STDMETHODCALLTYPE H_CopyTex(void* self, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* box) {
    PFN_CopyTex o = (PFN_CopyTex)Orig(g_oCopyTex, self, g_s.copyTex, (void*)H_CopyTex, HI_COPYTEX, FL_RET());
    if (!o) return;
    FFIRST("CopyTextureRegion");
    PushOp(GetRec(self), T_COPY_TEX, d ? d->pResource : nullptr, s ? (uint64_t)(uintptr_t)s->pResource : 0, 1);
    o(self, d, x, y, z, s, box);
}
using PFN_CopyRes = void(STDMETHODCALLTYPE*)(void*, ID3D12Resource*, ID3D12Resource*);
static void STDMETHODCALLTYPE H_CopyRes(void* self, ID3D12Resource* d, ID3D12Resource* s) {
    PFN_CopyRes o = (PFN_CopyRes)Orig(g_oCopyRes, self, g_s.copyRes, (void*)H_CopyRes, HI_COPYRES, FL_RET());
    if (!o) return;
    FFIRST("CopyResource");
    PushOp(GetRec(self), T_COPY_RES, d, (uint64_t)(uintptr_t)s, 1);
    o(self, d, s);
}
using PFN_Resolve = void(STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
static void STDMETHODCALLTYPE H_Resolve(void* self, ID3D12Resource* d, UINT ds, ID3D12Resource* s, UINT ss, DXGI_FORMAT f) {
    PFN_Resolve o = (PFN_Resolve)Orig(g_oResolve, self, g_s.resolve, (void*)H_Resolve, HI_RESOLVE, FL_RET());
    if (!o) return;
    FFIRST("ResolveSubresource");
    PushOp(GetRec(self), T_RESOLVE, d, (uint64_t)(uintptr_t)s, (uint32_t)f);
    o(self, d, ds, s, ss, f);
}
using PFN_ClearDsv = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
static void STDMETHODCALLTYPE H_ClearDsv(void* self, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS cf, FLOAT d, UINT8 st, UINT nr, const D3D12_RECT* rc) {
    PFN_ClearDsv o = (PFN_ClearDsv)Orig(g_oClearDsv, self, g_s.clearDsv, (void*)H_ClearDsv, HI_CLEARDSV, FL_RET());
    if (!o) return;
    FFIRST("ClearDepthStencilView");
    PushOp(GetRec(self), T_CLEAR_DSV, nullptr, (uint64_t)h.ptr, (uint32_t)cf);
    o(self, h, cf, d, st, nr, rc);
}
using PFN_ClearRtv = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
static void STDMETHODCALLTYPE H_ClearRtv(void* self, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT nr, const D3D12_RECT* rc) {
    PFN_ClearRtv o = (PFN_ClearRtv)Orig(g_oClearRtv, self, g_s.clearRtv, (void*)H_ClearRtv, HI_CLEARRTV, FL_RET());
    if (!o) return;
    FFIRST("ClearRenderTargetView");
    PushOp(GetRec(self), T_CLEAR_RTV, nullptr, (uint64_t)h.ptr, 1);
    o(self, h, c, nr, rc);
}
using PFN_ClearUavU = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const UINT*, UINT, const D3D12_RECT*);
static void STDMETHODCALLTYPE H_ClearUavU(void* self, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const UINT* v, UINT nr, const D3D12_RECT* rc) {
    PFN_ClearUavU o = (PFN_ClearUavU)Orig(g_oClearUavU, self, g_s.clearUavU, (void*)H_ClearUavU, HI_CLEARUAVU, FL_RET());
    if (!o) return;
    FFIRST("ClearUnorderedAccessViewUint");
    PushOp(GetRec(self), T_CLEAR_UAV, r, 0, 1);
    o(self, g, c, r, v, nr, rc);
}
using PFN_ClearUavF = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const FLOAT*, UINT, const D3D12_RECT*);
static void STDMETHODCALLTYPE H_ClearUavF(void* self, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const FLOAT* v, UINT nr, const D3D12_RECT* rc) {
    PFN_ClearUavF o = (PFN_ClearUavF)Orig(g_oClearUavF, self, g_s.clearUavF, (void*)H_ClearUavF, HI_CLEARUAVF, FL_RET());
    if (!o) return;
    FFIRST("ClearUnorderedAccessViewFloat");
    PushOp(GetRec(self), T_CLEAR_UAV, r, 0, 2);
    o(self, g, c, r, v, nr, rc);
}
using PFN_Discard = void(STDMETHODCALLTYPE*)(void*, ID3D12Resource*, const D3D12_DISCARD_REGION*);
static void STDMETHODCALLTYPE H_Discard(void* self, ID3D12Resource* r, const D3D12_DISCARD_REGION* reg) {
    PFN_Discard o = (PFN_Discard)Orig(g_oDiscard, self, g_s.discard, (void*)H_Discard, HI_DISCARD, FL_RET());
    if (!o) return;
    FFIRST("DiscardResource");
    PushOp(GetRec(self), T_DISCARD, r, 0, 1);
    o(self, r, reg);
}
using PFN_EndQuery = void(STDMETHODCALLTYPE*)(void*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
static void STDMETHODCALLTYPE H_EndQuery(void* self, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    PFN_EndQuery o = (PFN_EndQuery)Orig(g_oEndQuery, self, g_s.endQuery, (void*)H_EndQuery, HI_ENDQUERY, FL_RET());
    if (!o) return;
    FFIRST("EndQuery");
    PushOp(GetRec(self), T_QUERY, h, ((uint64_t)t << 32) | i, 1);
    o(self, h, t, i);
}
using PFN_ResolveQ = void(STDMETHODCALLTYPE*)(void*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64);
static void STDMETHODCALLTYPE H_ResolveQ(void* self, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT st, UINT n, ID3D12Resource* d, UINT64 off) {
    PFN_ResolveQ o = (PFN_ResolveQ)Orig(g_oResolveQ, self, g_s.resolveQ, (void*)H_ResolveQ, HI_RESOLVEQ, FL_RET());
    if (!o) return;
    FFIRST("ResolveQueryData");
    PushOp(GetRec(self), T_QUERY, d, ((uint64_t)t << 32) | n, 2);
    o(self, h, t, st, n, d, off);
}
#ifdef __ID3D12GraphicsCommandList1_INTERFACE_DEFINED__
using PFN_ResRegion = void(STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT, UINT, UINT, ID3D12Resource*, UINT, D3D12_RECT*, DXGI_FORMAT, D3D12_RESOLVE_MODE);
static void STDMETHODCALLTYPE H_ResRegion(void* self, ID3D12Resource* d, UINT ds, UINT dx, UINT dy, ID3D12Resource* s, UINT ss, D3D12_RECT* rc, DXGI_FORMAT f, D3D12_RESOLVE_MODE m) {
    PFN_ResRegion o = (PFN_ResRegion)Orig(g_oResRegion, self, g_s.resRegion, (void*)H_ResRegion, HI_RESREGION, FL_RET());
    if (!o) return;
    FFIRST("ResolveSubresourceRegion");
    PushOp(GetRec(self), T_RESOLVE, d, (uint64_t)(uintptr_t)s, (uint32_t)f);
    o(self, d, ds, dx, dy, s, ss, rc, f, m);
}
#endif
#ifdef __ID3D12GraphicsCommandList2_INTERFACE_DEFINED__
using PFN_WriteImm = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER*, const D3D12_WRITEBUFFERIMMEDIATE_MODE*);
static void STDMETHODCALLTYPE H_WriteImm(void* self, UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE* m) {
    PFN_WriteImm o = (PFN_WriteImm)Orig(g_oWriteImm, self, g_s.writeImm, (void*)H_WriteImm, HI_WRITEIMM, FL_RET());
    if (!o) return;
    FFIRST("WriteBufferImmediate");
    PushOp(GetRec(self), T_WRITEIMM, nullptr, (p && n) ? (uint64_t)p[0].Dest : 0, n);
    o(self, n, p, m);
}
#endif
// ID3D12GraphicsCommandList4::BeginRenderPass / EndRenderPass: only the call itself is recorded (pointers kept opaque).
using PFN_BeginRP = void(STDMETHODCALLTYPE*)(void*, UINT, const void*, const void*, UINT);
static void STDMETHODCALLTYPE H_BeginRP(void* self, UINT nrt, const void* rts, const void* ds, UINT flags) {
    PFN_BeginRP o = (PFN_BeginRP)Orig(g_oBeginRP, self, g_s.beginRP, (void*)H_BeginRP, HI_BEGINRP, FL_RET());
    if (!o) return;
    FFIRST("BeginRenderPass");
    Rec* r = GetRec(self);
    r->inRp = true;
    PushOp(r, T_RP_BEGIN, nullptr, ((uint64_t)flags << 32) | nrt, ds ? 1u : 0u);
    o(self, nrt, rts, ds, flags);
}
using PFN_EndRP = void(STDMETHODCALLTYPE*)(void*);
static void STDMETHODCALLTYPE H_EndRP(void* self) {
    PFN_EndRP o = (PFN_EndRP)Orig(g_oEndRP, self, g_s.endRP, (void*)H_EndRP, HI_ENDRP, FL_RET());
    if (!o) return;
    FFIRST("EndRenderPass");
    Rec* r = GetRec(self);
    r->inRp = false;
    PushOp(r, T_RP_END, nullptr, 0, 1);
    o(self);
}
// ID3D12GraphicsCommandList7::Barrier (enhanced barriers). Layouts mirrored from the Agility SDK so that this builds with
// older headers too; the slot is only hooked if it resolves.
struct FlBarrierGroup { uint32_t type, num; const void* p; };
struct FlGlobalBarrier { uint32_t syncB, syncA, accB, accA; };
struct FlTextureBarrier { uint32_t syncB, syncA, accB, accA, layB, layA; void* res; uint32_t sub[6]; uint32_t flags; };
struct FlBufferBarrier { uint32_t syncB, syncA, accB, accA; void* res; uint64_t off, size; };
using PFN_BarrierE = void(STDMETHODCALLTYPE*)(void*, UINT, const FlBarrierGroup*);
static void STDMETHODCALLTYPE H_BarrierE(void* self, UINT ng, const FlBarrierGroup* g) {
    PFN_BarrierE o = (PFN_BarrierE)Orig(g_oBarrierE, self, g_s.barrierE, (void*)H_BarrierE, HI_EBARRIER, FL_RET());
    if (!o) return;
    FFIRST("Barrier(enhanced)");
    if (g && ng) {
        Rec* r = GetRec(self);
        UINT used = 0;
        for (UINT i = 0; i < ng && used < kMaxBarrierEv; i++) {
            const FlBarrierGroup& grp = g[i];
            for (uint32_t k = 0; k < grp.num && used < kMaxBarrierEv && grp.p; k++, used++) {
                if (grp.type == 1) {                         // texture
                    const FlTextureBarrier& t = ((const FlTextureBarrier*)grp.p)[k];
                    PushOp(r, T_EBARRIER, t.res, ((uint64_t)t.layB << 32) | t.layA, ((t.accB & 0xFFFFu) << 16) | (t.accA & 0xFFFFu));
                } else if (grp.type == 2) {                  // buffer
                    const FlBufferBarrier& b = ((const FlBufferBarrier*)grp.p)[k];
                    PushOp(r, T_EBARRIER, b.res, 0xFFFFFFFFFFFFFFFFull, ((b.accB & 0xFFFFu) << 16) | (b.accA & 0xFFFFu));
                } else {                                     // global
                    const FlGlobalBarrier& b = ((const FlGlobalBarrier*)grp.p)[k];
                    PushOp(r, T_EBARRIER, nullptr, 0xFFFFFFFFFFFFFFFEull, ((b.accB & 0xFFFFu) << 16) | (b.accA & 0xFFFFu));
                }
            }
        }
    }
    o(self, ng, g);
}

// ---------------------------------------------------------------------------------------------------------------
// Root arguments (ini [Flight] RootLog / RootWatch / RootWatchNear / RootSanity).
// The Aftermath dumps show a vertex shader reading an impossible address (0x00600000043f0078). If that value is ever set by
// the CPU (root constants, root CBV/SRV/UAV addresses, vertex/index buffer views) these hooks find it and log the pass that
// set it. RootLog=1: only hits are logged/recorded (cheap). RootLog=2: every root argument is recorded into the flight
// record as well (heavy; lets the crash report show what was bound before the stuck draws).
// ---------------------------------------------------------------------------------------------------------------
struct WatchEnt { uint64_t v; bool wide; };            // wide = 9..16 hex digits: a 64-bit value; else a 32-bit value
static struct RootCfg {
    int mode = 0;                                      // 0 off, 1 watch/sanity hits only, 2 record everything
    std::vector<WatchEnt> watch;
    uint64_t nearWin = 0;                              // a VA within [watch - nearWin, watch] also counts (finds the buffer holding a faulting address)
    int sanity = 1;                                    // flag root VAs with bits above 48 set (not a possible GPU address)
} g_root;
static std::atomic<uint64_t> g_rootConsts{0}, g_rootVas{0}, g_rootHits{0}, g_rootSane{0};

static inline bool WatchWord(uint32_t w) {
    for (const WatchEnt& e : g_root.watch) if (!e.wide && e.v == w) return true;
    return false;
}
static inline bool WatchVa(uint64_t va) {
    for (const WatchEnt& e : g_root.watch) {
        if (e.v == va) return true;
        if (!e.wide && ((uint32_t)va == (uint32_t)e.v || (uint32_t)(va >> 32) == (uint32_t)e.v)) return true;
        if (g_root.nearWin && va <= e.v && e.v - va < g_root.nearWin) return true;
    }
    return false;
}
static std::string MarkerPath(const Rec* r) {
    std::string s;
    size_t n = r->mstack.size(), from = n > 4 ? n - 4 : 0;
    if (from) s = "... > ";
    for (size_t i = from; i < n; i++) { if (i > from) s += " > "; s += "\"" + Str(r->mstack[i]) + "\""; }
    return s.empty() ? "(no scope open)" : s;
}
static void RootHit(Rec* r, bool compute, const char* kind, UINT idx, uint64_t value, const char* why) {
    uint64_t n = g_rootHits.fetch_add(1) + 1;
    if (n > 400 && (n % 1000) != 0) return;
    std::string d = DescribePso(r->curPso, 8);
    std::string mp = MarkerPath(r);
    Log("flight: ROOT HIT #%llu: %s = 0x%llx (%s) in %s %s %u, list %p (type %d), pso %p %s, scopes: %s", (unsigned long long)n, kind,
        (unsigned long long)value, why, compute ? "compute" : "graphics", idx == 0xFFFFFFFFu ? "-" : "root param/slot", idx, (void*)r->canon,
        r->ltype, r->curPso, d.c_str(), mp.c_str());
}
static void RootConstants(Rec* r, bool compute, UINT idx, UINT num, const UINT* w, UINT dest) {
    g_rootConsts.fetch_add(1, std::memory_order_relaxed);
    bool hit = false;
    uint64_t hv = 0;
    if (!g_root.watch.empty() && w && num && num <= 64) {
        for (UINT i = 0; i < num && !hit; i++) if (WatchWord(w[i])) { hit = true; hv = w[i]; }
        for (UINT i = 0; i + 1 < num && !hit; i++) {
            uint64_t pair = ((uint64_t)w[i + 1] << 32) | w[i];
            for (const WatchEnt& e : g_root.watch) if (e.wide && e.v == pair) { hit = true; hv = pair; }
        }
    }
    if (hit) RootHit(r, compute, "root constant", idx, hv, "matches RootWatch");
    if ((g_root.mode >= 2 || hit) && w && num && r->ev.size() < (size_t)kMaxEv) {
        uint64_t x = w[0] | (num > 1 ? (uint64_t)w[1] << 32 : 0);
        uint32_t aux = (idx & 0xFF) | ((compute ? 1u : 0u) << 8) | ((num > 0x3FF ? 0x3FF : num) << 9) | ((dest & 0x1FF) << 19) | ((hit ? 1u : 0u) << 31);
        r->ev.push_back(Ev{T_ROOT_CONST, aux, nullptr, x});
    }
}
static void RootVa(Rec* r, bool compute, uint32_t kind, UINT idx, uint64_t va) {   // kind: 0 CBV, 1 SRV, 2 UAV, 3 VB, 4 IB
    static const char* const kK[] = {"root CBV address", "root SRV address", "root UAV address", "vertex buffer address", "index buffer address"};
    g_rootVas.fetch_add(1, std::memory_order_relaxed);
    const char* why = nullptr;
    if (!g_root.watch.empty() && WatchVa(va)) why = "matches RootWatch";
    else if (g_root.sanity && va && (va >> 49) != 0) { why = "impossible GPU address: bits above 48 set"; g_rootSane.fetch_add(1, std::memory_order_relaxed); }
    if (why) RootHit(r, compute, kK[kind], idx, va, why);
    if ((g_root.mode >= 2 || why) && r->ev.size() < (size_t)kMaxEv) {
        uint32_t aux = (idx & 0xFF) | ((compute ? 1u : 0u) << 8) | (kind << 9) | ((why ? 1u : 0u) << 31);
        r->ev.push_back(Ev{T_ROOT_VA, aux, nullptr, va});
    }
}

using PFN_RC1 = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using PFN_RCn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT);
using PFN_RVa = void(STDMETHODCALLTYPE*)(void*, UINT, UINT64);
#define ROOT_C1_HOOK(NAME, MAP, SLOT, COMPUTE) \
    static void STDMETHODCALLTYPE NAME(void* self, UINT idx, UINT val, UINT dest) { \
        PFN_RC1 o = (PFN_RC1)Orig(MAP, self, g_s.SLOT, (void*)NAME, HI_ROOTCONST, FL_RET()); \
        if (!o) return; \
        FFIRST(#NAME); \
        RootConstants(GetRec(self), COMPUTE, idx, 1, &val, dest); \
        o(self, idx, val, dest); \
    }
#define ROOT_CN_HOOK(NAME, MAP, SLOT, COMPUTE) \
    static void STDMETHODCALLTYPE NAME(void* self, UINT idx, UINT num, const void* data, UINT dest) { \
        PFN_RCn o = (PFN_RCn)Orig(MAP, self, g_s.SLOT, (void*)NAME, HI_ROOTCONST, FL_RET()); \
        if (!o) return; \
        FFIRST(#NAME); \
        RootConstants(GetRec(self), COMPUTE, idx, num, (const UINT*)data, dest); \
        o(self, idx, num, data, dest); \
    }
#define ROOT_VA_HOOK(NAME, MAP, SLOT, KIND, COMPUTE) \
    static void STDMETHODCALLTYPE NAME(void* self, UINT idx, UINT64 va) { \
        PFN_RVa o = (PFN_RVa)Orig(MAP, self, g_s.SLOT, (void*)NAME, HI_ROOTVA, FL_RET()); \
        if (!o) return; \
        FFIRST(#NAME); \
        RootVa(GetRec(self), COMPUTE, KIND, idx, va); \
        o(self, idx, va); \
    }
ROOT_C1_HOOK(H_RcC1, g_oRcC1, rcC1, true)
ROOT_C1_HOOK(H_RcG1, g_oRcG1, rcG1, false)
ROOT_CN_HOOK(H_RcCn, g_oRcCn, rcCn, true)
ROOT_CN_HOOK(H_RcGn, g_oRcGn, rcGn, false)
ROOT_VA_HOOK(H_RvC, g_oRvC, rvC, 0, true)
ROOT_VA_HOOK(H_RvG, g_oRvG, rvG, 0, false)
ROOT_VA_HOOK(H_RsC, g_oRsC, rsC, 1, true)
ROOT_VA_HOOK(H_RsG, g_oRsG, rsG, 1, false)
ROOT_VA_HOOK(H_RuC, g_oRuC, ruC, 2, true)
ROOT_VA_HOOK(H_RuG, g_oRuG, ruG, 2, false)
using PFN_SetIb = void(STDMETHODCALLTYPE*)(void*, const D3D12_INDEX_BUFFER_VIEW*);
static void STDMETHODCALLTYPE H_SetIb(void* self, const D3D12_INDEX_BUFFER_VIEW* v) {
    PFN_SetIb o = (PFN_SetIb)Orig(g_oSetIb, self, g_s.setIb, (void*)H_SetIb, HI_SETIB, FL_RET());
    if (!o) return;
    FFIRST("IASetIndexBuffer");
    if (v) RootVa(GetRec(self), false, 4, 0, v->BufferLocation);
    o(self, v);
}
using PFN_SetVb = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
static void STDMETHODCALLTYPE H_SetVb(void* self, UINT start, UINT num, const D3D12_VERTEX_BUFFER_VIEW* v) {
    PFN_SetVb o = (PFN_SetVb)Orig(g_oSetVb, self, g_s.setVb, (void*)H_SetVb, HI_SETVB, FL_RET());
    if (!o) return;
    FFIRST("IASetVertexBuffers");
    if (v && num) {
        Rec* r = GetRec(self);
        for (UINT i = 0; i < num && i < 16; i++) RootVa(r, false, 3, start + i, v[i].BufferLocation);
    }
    o(self, start, num, v);
}

// ---------------------------------------------------------------------------------------------------------------
// Barrier injection (ini [Flight] InjectBarriers = bitmask: 1 before Dispatch, 2 before ExecuteIndirect, 4 before draws,
// 8 at PIX scope boundaries, 16 before Close). A barrier that waits for all prior GPU work is inserted before each selected
// operation on DIRECT and COMPUTE lists (never copy lists, bundles, or inside a render pass). If the hang disappears, the
// game is missing a synchronisation that Pascal's ordering exposes, and the injection can then be narrowed down.
//   InjectMode: 1 = legacy UAV barrier with a null resource, 2 = enhanced global barrier SYNC_ALL->SYNC_ALL, 3 = both
// ---------------------------------------------------------------------------------------------------------------
static struct InjCfg { int mode = 1; int drawEvery = 1; int delaySec = 0; int enhAcc = 1; uint32_t drawIf = 0; std::vector<std::string> scopes; } g_inj;
// InjectScopes: injection happens only while one of the open PIX scopes of the list contains one of these substrings.
static SRWLOCK g_scopeLock = SRWLOCK_INIT;
static std::vector<uint8_t> g_scopeOk;                  // per string id: 0 unknown, 1 no match, 2 match
static bool ScopeMatches(uint32_t id) {
    AcquireSRWLockShared(&g_scopeLock);
    uint8_t v = id < g_scopeOk.size() ? g_scopeOk[id] : 0;
    ReleaseSRWLockShared(&g_scopeLock);
    if (v) return v == 2;
    std::string name = Str(id);
    bool m = false;
    for (const std::string& sub : g_inj.scopes) if (name.find(sub) != std::string::npos) { m = true; break; }
    AcquireSRWLockExclusive(&g_scopeLock);
    if (g_scopeOk.size() <= id) g_scopeOk.resize((size_t)id + 1024, 0);
    g_scopeOk[id] = m ? 2 : 1;
    ReleaseSRWLockExclusive(&g_scopeLock);
    return m;
}
static std::atomic<uint64_t> g_injLegacy{0}, g_injEnh{0}, g_injSkipRp{0}, g_injSkipType{0};

static void* InjOrig(OrigMap& m, void* self, int slot, void* hook, bool classFallback) {
    void* o = m.Find(self);
    if (o) return o;
    if (classFallback) { o = ClassOrig(m, self); if (o) return o; }
    if (slot >= 0) {
        void** vt = *(void***)self;
        void* cur = vt ? vt[slot] : nullptr;
        if (cur && cur != hook) return cur;
    }
    return nullptr;
}
// D3D12_BARRIER_ACCESS_* values (numeric so this builds with older SDKs). Direct: everything that can legally be combined;
// compute lists: only what a compute list may use.
static const uint32_t kAccDirect = 0x3EFF, kAccCompute = 0x0E92;
static void InjectBarrierSlow(void* self, Rec* r, int why) {
    if (r->ltype < 0) r->ltype = ListTypeOf(self);
    if (r->ltype != 0 && r->ltype != 2) { g_injSkipType.fetch_add(1, std::memory_order_relaxed); return; }
    if (r->inRp) { g_injSkipRp.fetch_add(1, std::memory_order_relaxed); return; }
    if (g_inj.delaySec > 0 && Now() < (double)g_inj.delaySec) return;
    if (why != INJ_CLOSE && !g_inj.scopes.empty()) {
        bool in = false;
        for (uint32_t id : r->mstack) if (ScopeMatches(id)) { in = true; break; }
        if (!in) return;
    }
    if (why == INJ_DRAW && g_inj.drawIf && !(r->dirty & g_inj.drawIf)) return;
    if (why == INJ_DRAW && g_inj.drawEvery > 1 && (++r->injCtr % (uint32_t)g_inj.drawEvery) != 0) return;
    if ((g_inj.mode & 2) && g_s.barrierE >= 0) {
        if (!r->e7Tried) {
            r->e7Tried = true;
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
            ID3D12GraphicsCommandList7* p = nullptr;
            if (SUCCEEDED(((IUnknown*)self)->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), (void**)&p)) && p) { r->e7 = (void*)p; p->Release(); }
#endif
        }
        if (r->e7) {
            void* o = InjOrig(g_oBarrierE, r->e7, g_s.barrierE, (void*)H_BarrierE, false);
            if (o) {
                // enhAcc 0: broad access masks (the runtime rejected these: Close returned E_INVALIDARG), 1: UAV only, 2: COMMON (0)
                uint32_t acc = g_inj.enhAcc == 0 ? (r->ltype == 2 ? kAccCompute : kAccDirect) : g_inj.enhAcc == 1 ? 0x10u : 0u;
                FlGlobalBarrier gb{1u /*SYNC_ALL*/, 1u /*SYNC_ALL*/, acc, acc};
                FlBarrierGroup grp{0u /*GLOBAL*/, 1u, &gb};
                ((PFN_BarrierE)o)(r->e7, 1, &grp);
                g_injEnh.fetch_add(1, std::memory_order_relaxed);
                r->dirty = 0;
            }
        }
    }
    if (g_inj.mode & 1) {
        void* o = InjOrig(g_oBarrier, self, g_s.barrier, (void*)H_Barrier, true);
        if (o) {
            D3D12_RESOURCE_BARRIER b;
            memset(&b, 0, sizeof b);
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            b.UAV.pResource = nullptr;                      // null = all UAV accesses
            ((PFN_Barrier)o)(self, 1, &b);
            g_injLegacy.fetch_add(1, std::memory_order_relaxed);
            r->dirty = 0;
        }
    }
}

struct LHook { int level; const int* slot; void* fn; OrigMap* map; const int* group; };
static LHook g_lhooks[] = {
    {0, &g_s.close, (void*)H_Close, &g_oClose, &g_fc.life},
    {0, &g_s.reset, (void*)H_Reset, &g_oReset, &g_fc.life},
    {0, &g_s.clearState, (void*)H_ClearState, &g_oClearState, &g_fc.work},
    {0, &g_s.draw, (void*)H_Draw, &g_oDraw, &g_fc.work},
    {0, &g_s.drawIdx, (void*)H_DrawIdx, &g_oDrawIdx, &g_fc.work},
    {0, &g_s.dispatch, (void*)H_Dispatch, &g_oDispatch, &g_fc.work},
    {0, &g_s.setPso, (void*)H_SetPso, &g_oSetPso, &g_fc.work},
    {0, &g_s.execBundle, (void*)H_ExecBundle, &g_oExecBundle, &g_fc.work},
    {0, &g_s.setMarker, (void*)H_SetMarker, &g_oSetMarker, &g_fc.markers},
    {0, &g_s.beginEvent, (void*)H_BeginEvent, &g_oBeginEvent, &g_fc.markers},
    {0, &g_s.endEvent, (void*)H_EndEvent, &g_oEndEvent, &g_fc.markers},
    {0, &g_s.execIndirect, (void*)H_ExecInd, &g_oExecInd, &g_fc.work},
    {4, &g_s.setPso1, (void*)H_SetPso1, &g_oSetPso1, &g_fc.work},
    {4, &g_s.dispatchRays, (void*)H_Rays, &g_oRays, &g_fc.work},
    {6, &g_s.dispatchMesh, (void*)H_Mesh, &g_oMesh, &g_fc.work},
    {0, &g_s.barrier, (void*)H_Barrier, &g_oBarrier, &g_fc.opsBarrier},
    {0, &g_s.copyBuf, (void*)H_CopyBuf, &g_oCopyBuf, &g_fc.opsCopy},
    {0, &g_s.copyTex, (void*)H_CopyTex, &g_oCopyTex, &g_fc.opsCopy},
    {0, &g_s.copyRes, (void*)H_CopyRes, &g_oCopyRes, &g_fc.opsCopy},
    {0, &g_s.resolve, (void*)H_Resolve, &g_oResolve, &g_fc.opsCopy},
    {0, &g_s.clearDsv, (void*)H_ClearDsv, &g_oClearDsv, &g_fc.opsClear},
    {0, &g_s.clearRtv, (void*)H_ClearRtv, &g_oClearRtv, &g_fc.opsClear},
    {0, &g_s.clearUavU, (void*)H_ClearUavU, &g_oClearUavU, &g_fc.opsClear},
    {0, &g_s.clearUavF, (void*)H_ClearUavF, &g_oClearUavF, &g_fc.opsClear},
    {0, &g_s.discard, (void*)H_Discard, &g_oDiscard, &g_fc.opsClear},
    {0, &g_s.endQuery, (void*)H_EndQuery, &g_oEndQuery, &g_fc.opsMisc},
    {0, &g_s.resolveQ, (void*)H_ResolveQ, &g_oResolveQ, &g_fc.opsMisc},
#ifdef __ID3D12GraphicsCommandList1_INTERFACE_DEFINED__
    {1, &g_s.resRegion, (void*)H_ResRegion, &g_oResRegion, &g_fc.opsCopy},
#endif
#ifdef __ID3D12GraphicsCommandList2_INTERFACE_DEFINED__
    {2, &g_s.writeImm, (void*)H_WriteImm, &g_oWriteImm, &g_fc.opsMisc},
#endif
    {4, &g_s.beginRP, (void*)H_BeginRP, &g_oBeginRP, &g_fc.rpTrack},
    {4, &g_s.endRP, (void*)H_EndRP, &g_oEndRP, &g_fc.rpTrack},
    {0, &g_s.rcC1, (void*)H_RcC1, &g_oRcC1, &g_fc.rootArgs},
    {0, &g_s.rcG1, (void*)H_RcG1, &g_oRcG1, &g_fc.rootArgs},
    {0, &g_s.rcCn, (void*)H_RcCn, &g_oRcCn, &g_fc.rootArgs},
    {0, &g_s.rcGn, (void*)H_RcGn, &g_oRcGn, &g_fc.rootArgs},
    {0, &g_s.rvC, (void*)H_RvC, &g_oRvC, &g_fc.rootArgs},
    {0, &g_s.rvG, (void*)H_RvG, &g_oRvG, &g_fc.rootArgs},
    {0, &g_s.rsC, (void*)H_RsC, &g_oRsC, &g_fc.rootArgs},
    {0, &g_s.rsG, (void*)H_RsG, &g_oRsG, &g_fc.rootArgs},
    {0, &g_s.ruC, (void*)H_RuC, &g_oRuC, &g_fc.rootArgs},
    {0, &g_s.ruG, (void*)H_RuG, &g_oRuG, &g_fc.rootArgs},
    {0, &g_s.setIb, (void*)H_SetIb, &g_oSetIb, &g_fc.rootArgs},
    {0, &g_s.setVb, (void*)H_SetVb, &g_oSetVb, &g_fc.rootArgs},
    {7, &g_s.barrierE, (void*)H_BarrierE, &g_oBarrierE, &g_fc.opsBarrier},
};

// level = index of the command-list interface: 0 = ID3D12GraphicsCommandList, n = ID3D12GraphicsCommandListN
void PatchListVtable(void** vt, int level) {
    for (LHook& h : g_lhooks)
        if (h.level <= level && *h.slot >= 0 && *h.group) PatchG(vt, *h.slot, h.fn, *h.map);
}

// A vtable we never patched is being used by a list that calls one of our hooks (so the runtime copied our patched
// vtable into a private heap clone). The slots we did NOT see called there (draw, dispatch, SetPipelineState, ...)
// may point straight at the driver, which is why the game's real work never reached the recorder. Log where every
// interesting slot points, then hook the clone's slots the same way as the class vtables.
static void AliasOrig(OrigMap& m, void** vt, void* fn) {   // clone slot already holds our hook: forward to the original of its class
    AcquireSRWLockExclusive(&g_patchLock);
    if (fn && !m.FindVt(vt)) m.Add(vt, fn);
    ReleaseSRWLockExclusive(&g_patchLock);
}
static void AdoptClone(void** vt, const void* self, int hitId) {
    static SRWLOCK lk = SRWLOCK_INIT;
    static void** done[8192];
    static int nDone = 0;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < nDone; i++) if (done[i] == vt) { ReleaseSRWLockExclusive(&lk); return; }
    if (nDone >= 8192) { ReleaseSRWLockExclusive(&lk); return; }
    done[nDone++] = vt;
    int idx = nDone;
    ReleaseSRWLockExclusive(&lk);

    // Only ever touch a vtable that belongs to a command list: queue/device hooks (ExecuteCommandLists, Create*) can miss
    // too, and writing list hooks into their vtables would corrupt them.
    if (hitId >= HI_EXECCL && hitId <= HI_CREATESIG) return;
    int maxLevel = -1;
    {
        IUnknown* u = (IUnknown*)self;
        for (int l = g_listIidN - 1; l >= 0; l--) {           // highest ID3D12GraphicsCommandList(N) the object supports
            IUnknown* p = nullptr;
            if (SUCCEEDED(u->QueryInterface(*g_listIid[l], (void**)&p)) && p) { p->Release(); maxLevel = l; break; }
        }
    }
    if (maxLevel < 0) return;                                 // not a command list after all

    uint64_t n = g_cloneAdopted.fetch_add(1) + 1;
    if (idx <= 6) {                                         // where do the hot slots of a clone point? (first few only)
        static const int ks[] = {9, 10, 11, 12, 13, 14, 25, 27, 56, 57, 58, 59};
        for (int k : ks) {
            wchar_t mod[MAX_PATH + 40];
            ModuleOf(vt[k], mod, MAX_PATH + 40);
            const char* ours = "";
            for (const LHook& h : g_lhooks) if (*h.slot == k && vt[k] == h.fn) ours = "OURS ";
            Log("flight: clone %p before adoption: vt[%d] = %p %s[%ls]", (void*)vt, k, vt[k], ours, mod);
        }
    }
    int patched = 0, aliased = 0, unresolved = 0;
    t_patchQuiet = true;
    for (LHook& h : g_lhooks) {
        if (h.level > maxLevel || *h.slot < 0 || !*h.group) continue;
        if (vt[*h.slot] == h.fn) {
            void* fn = ClassOrig(*h.map, self);              // original of the clone's own list type
            if (fn) { AliasOrig(*h.map, vt, fn); aliased++; }
            else unresolved++;
        }
        else if (Patch(vt, *h.slot, h.fn, *h.map)) patched++;
    }
    t_patchQuiet = false;
    Log("flight: adopted cloned vtable %p (#%llu, list type %d, interface level %d): %d slots hooked, %d already ours, %d already ours but class unknown", (void*)vt, (unsigned long long)n, ListTypeOf(self), maxLevel, patched, aliased, unresolved);
}

// --- queue / device hooks ---
using PFN_ExecCL = void(STDMETHODCALLTYPE*)(void*, UINT, ID3D12CommandList* const*);
static bool Participates(const QState* q) {            // does this queue take part in the serialization experiments?
    return q->type != 3 || g_ser.includeCopy;               // copy queues only when asked (streaming would stall)
}
// devKey: the queue's device (only known/needed when an experiment is on). The game creates several devices (probe
// devices at startup) and queue addresses can be reused after a queue is destroyed, so an entry whose device no longer
// matches is replaced instead of reused; cross-queue waits only ever involve queues of the same device.
static QState* GetQ(void* self, const void* devKey, bool needFence) {
    AcquireSRWLockShared(&g_qLock);
    auto it = g_qMap.find(self);
    QState* q = it == g_qMap.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_qLock);
    if (q && (!needFence || (q->fence && q->devKey == devKey))) return q;
    AcquireSRWLockExclusive(&g_qLock);
    it = g_qMap.find(self);
    q = it == g_qMap.end() ? nullptr : it->second;
    if (q && needFence && q->devKey && q->devKey != devKey) {          // stale: queue address reused on another device
        for (size_t i = 0; i < g_queues.size(); i++) if (g_queues[i] == q) { g_queues.erase(g_queues.begin() + i); break; }
        g_qMap.erase(self);                                              // old state leaks on purpose (other threads may hold it)
        Log("flight: queue address %p reused (device changed): state reset", self);
        q = nullptr;
    }
    if (!q) {
        q = new QState();
        q->q = self;
#ifdef _MSC_VER
        D3D12_COMMAND_QUEUE_DESC d = ((ID3D12CommandQueue*)self)->GetDesc();
        q->type = (int)d.Type;
        q->priority = d.Priority;
#endif
        g_qMap[self] = q;
        g_queues.push_back(q);
        Log("flight: queue %p first seen: type=%s priority=%d (queue #%zu)", self, QTypeName(q->type), q->priority, g_queues.size());
    }
    if (needFence && !q->fence) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(((ID3D12CommandQueue*)self)->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) && dev) {
            HRESULT hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&q->fence);
            if (FAILED(hr)) { q->fence = nullptr; FailLog("CreateFence for serialization", hr); }
            else q->devKey = devKey;
            dev->Release();
        }
    }
    ReleaseSRWLockExclusive(&g_qLock);
    return q;
}
static const void* DeviceKeyOf(void* queue) {               // pointer identity of the queue's ID3D12Device
    ID3D12Device* dev = nullptr;
    if (FAILED(((ID3D12CommandQueue*)queue)->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return nullptr;
    const void* k = (const void*)dev;
    dev->Release();
    return k;
}

// CPU-side wait until `fence` reaches `target`, bounded by the timeout so a cross-queue dependency that needs a
// later submission from this very thread degrades into a delay instead of a deadlock.
static void CpuWait(ID3D12Fence* f, uint64_t target) {
    if (!f || target == 0 || f->GetCompletedValue() >= target) return;
    static thread_local HANDLE t_ev = nullptr;
    if (!t_ev) t_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!t_ev) return;
    ULONGLONG t0 = GetTickCount64();
    if (FAILED(f->SetEventOnCompletion(target, t_ev))) return;
    g_serCpuWaits.fetch_add(1, std::memory_order_relaxed);
    DWORD w = WaitForSingleObject(t_ev, (DWORD)g_ser.timeoutMs);
    if (w == WAIT_TIMEOUT) {
        g_serCpuTimeouts.fetch_add(1, std::memory_order_relaxed);
        t_ev = nullptr;                                     // may still be signalled later: never reuse (leak on purpose)
        static std::atomic<int> n{0};
        if (n.fetch_add(1) < 20)
            Log("flight: serialize: CPU wait timed out after %d ms (fence %p target %llu completed %llu) - GPU slow, hung, or a cross-queue dependency", g_ser.timeoutMs, (void*)f, (unsigned long long)target, (unsigned long long)f->GetCompletedValue());
    }
    g_serCpuWaitUs.fetch_add((GetTickCount64() - t0) * 1000, std::memory_order_relaxed);
}

static void STDMETHODCALLTYPE H_ExecCL(void* self, UINT n, ID3D12CommandList* const* pp) {
    PFN_ExecCL o = (PFN_ExecCL)Orig(g_oExecCL, self, g_s.qExec, (void*)H_ExecCL, HI_EXECCL, FL_RET());
    if (!o) return;
    FFIRST("ExecuteCommandLists");
    if (pp && n) NoteSubmit(self, n, pp);                   // recorded before forwarding: survives a hang inside the call
    const bool ser = g_ser.queues || g_ser.inFlight > 0;
    QState* qs = GetQ(self, ser ? DeviceKeyOf(self) : nullptr, ser);
    if (qs) { qs->batches.fetch_add(1, std::memory_order_relaxed); qs->lists.fetch_add(n, std::memory_order_relaxed); }
    if (!ser || !qs || !qs->fence || !Participates(qs)) { o(self, n, pp); return; }

    uint64_t myVal = 0;
    ID3D12CommandQueue* cq = (ID3D12CommandQueue*)self;
    AcquireSRWLockExclusive(&qs->mu);                       // keeps "waits, execute, signal" of one batch together
    if (g_ser.queues) {
        AcquireSRWLockShared(&g_qLock);
        for (QState* p : g_queues) {
            if (p == qs || !p->fence || p->devKey != qs->devKey || !Participates(p)) continue;
            uint64_t v = p->val.load(std::memory_order_acquire);
            if (v) { cq->Wait(p->fence, v); g_serWaits.fetch_add(1, std::memory_order_relaxed); }
        }
        ReleaseSRWLockShared(&g_qLock);
    }
    o(self, n, pp);
    myVal = qs->val.fetch_add(1, std::memory_order_acq_rel) + 1;
    cq->Signal(qs->fence, myVal);
    ReleaseSRWLockExclusive(&qs->mu);
    if (g_ser.inFlight > 0 && myVal >= (uint64_t)g_ser.inFlight) CpuWait(qs->fence, myVal - (uint64_t)(g_ser.inFlight - 1));
}
static void PatchQueue(IUnknown* q) {
    IUnknown* cq = nullptr;
    if (g_fc.queue && g_s.qExec >= 0 && SUCCEEDED(q->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&cq)) && cq) {
        PatchG(*(void***)cq, g_s.qExec, (void*)H_ExecCL, g_oExecCL);
        cq->Release();
    }
}

static void NoteListType(D3D12_COMMAND_LIST_TYPE t) {
    int i = (int)t >= 0 && (int)t <= 3 ? (int)t : 4;
    uint64_t before = g_listTypeCnt[i].fetch_add(1, std::memory_order_relaxed);
    if (before == 0) Log("flight: first command list of type %s created", QTypeName(i));
}
using PFN_CreateCL = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                 ID3D12PipelineState*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateCL(void* self, UINT nm, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* a,
                                            ID3D12PipelineState* ps, REFIID riid, void** pp) {
    PFN_CreateCL o = (PFN_CreateCL)Orig(g_oCreateCL, self, g_s.devCreateList, (void*)H_CreateCL, HI_CREATECL, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateCommandList");
    NoteListType(t);
    HRESULT hr = o(self, nm, t, a, ps, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) {
        Rec* r = RegisterList((IUnknown*)*pp);
        if (r) r->curPso = ps;
    } else if (FAILED(hr)) {
        FailLog("CreateCommandList", hr);
    }
    return hr;
}
using PFN_CreateCL1 = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, UINT, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateCL1(void* self, UINT nm, D3D12_COMMAND_LIST_TYPE t, UINT flags, REFIID riid,
                                             void** pp) {
    PFN_CreateCL1 o = (PFN_CreateCL1)Orig(g_oCreateCL1, self, g_s.devCreateList1, (void*)H_CreateCL1, HI_CREATECL1, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateCommandList1");
    NoteListType(t);
    HRESULT hr = o(self, nm, t, flags, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) RegisterList((IUnknown*)*pp); else if (FAILED(hr)) FailLog("CreateCommandList1", hr);
    return hr;
}
using PFN_CreateCQ = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateCQ(void* self, const D3D12_COMMAND_QUEUE_DESC* d, REFIID riid, void** pp) {
    PFN_CreateCQ o = (PFN_CreateCQ)Orig(g_oCreateCQ, self, g_s.devCreateQueue, (void*)H_CreateCQ, HI_CREATECQ, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateCommandQueue");
    HRESULT hr = o(self, d, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) PatchQueue((IUnknown*)*pp); else if (FAILED(hr)) FailLog("CreateCommandQueue", hr);
    return hr;
}
using PFN_CreateCQ1 = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateCQ1(void* self, const D3D12_COMMAND_QUEUE_DESC* d, REFIID creator, REFIID riid,
                                             void** pp) {
    PFN_CreateCQ1 o = (PFN_CreateCQ1)Orig(g_oCreateCQ1, self, g_s.devCreateQueue1, (void*)H_CreateCQ1, HI_CREATECQ1, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateCommandQueue1");
    HRESULT hr = o(self, d, creator, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) PatchQueue((IUnknown*)*pp); else if (FAILED(hr)) FailLog("CreateCommandQueue1", hr);
    return hr;
}
using PFN_CreateCPS = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateCPS(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid,
                                             void** pp) {
    PFN_CreateCPS o = (PFN_CreateCPS)Orig(g_oCPS, self, g_s.devCreateCPS, (void*)H_CreateCPS, HI_CPS, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateComputePipelineState");
    HRESULT hr = o(self, d, riid, pp);
    if (FAILED(hr)) FailLog("CreateComputePipelineState", hr);
    if (SUCCEEDED(hr) && pp && *pp && d) {
        PsoInfo pi;
        pi.kind = 3;
        if (HashOf(d->CS, &pi.sh[5])) {
            pi.mask |= 1u << 5;
            if (!g_dumpHashes.empty() && HashMatches(pi.sh[5], g_dumpHashes)) ProxyDumpShader(d->CS);
        }
        StorePso(*pp, pi);
    }
    return hr;
}

using PFN_CreateSig = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE H_CreateSig(void* self, const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature* rs,
                                             REFIID riid, void** pp) {
    PFN_CreateSig o = (PFN_CreateSig)Orig(g_oCreateSig, self, g_s.devCreateSig, (void*)H_CreateSig, HI_CREATESIG, FL_RET());
    if (!o) return E_FAIL;
    FFIRST("CreateCommandSignature");
    HRESULT hr = o(self, d, rs, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp && d) {
        SigInfo* si = RegisterSig((IUnknown*)*pp, d, rs != nullptr);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 80)
            Log("flight: command signature %p: stride=%u args=[%s]%s -> %s", *pp, si->stride, si->desc, rs ? " +rootsig" : "",
                (si->flags & (SF_DRAW | SF_DRAWIDX | SF_MESH)) ? "DRAW" : (si->flags & (SF_DISPATCH | SF_RAYS)) ? "DISPATCH" : "state only");
    } else if (FAILED(hr)) {
        FailLog("CreateCommandSignature", hr);
    }
    return hr;
}

static void PatchDevice(void** vt, int ver) {               // ver: 0 = ID3D12Device, n = ID3D12DeviceN
    if (g_fc.createQueue && g_fc.queue && g_s.devCreateQueue >= 0) PatchG(vt, g_s.devCreateQueue, (void*)H_CreateCQ, g_oCreateCQ);
    if (g_fc.createCPS && g_s.devCreateCPS >= 0) PatchG(vt, g_s.devCreateCPS, (void*)H_CreateCPS, g_oCPS);
    if (g_fc.signatures && g_s.devCreateSig >= 0) PatchG(vt, g_s.devCreateSig, (void*)H_CreateSig, g_oCreateSig);
    if (g_fc.createList && g_s.devCreateList >= 0) PatchG(vt, g_s.devCreateList, (void*)H_CreateCL, g_oCreateCL);
    if (g_fc.createList && ver >= 4 && g_s.devCreateList1 >= 0) PatchG(vt, g_s.devCreateList1, (void*)H_CreateCL1, g_oCreateCL1);
    if (g_fc.createQueue && g_fc.queue && ver >= 9 && g_s.devCreateQueue1 >= 0) PatchG(vt, g_s.devCreateQueue1, (void*)H_CreateCQ1, g_oCreateCQ1);
}

// ---------------------------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------------------------
using Sink = std::function<void(const char*)>;

#ifdef _MSC_VER
static bool ResDescSafe(const void* p, D3D12_RESOURCE_DESC* d) {
    __try { *d = ((ID3D12Resource*)p)->GetDesc(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
#endif
// "[Texture2D 2048x2048 fmt=87 mips=1 arr=1 samples=4 flags=0x5]" for a resource pointer taken from a recorded event.
// Only used when printing the crash report; guarded because the object may be gone.
static std::string ResInfo(const void* p) {
    if (!p) return "";
#ifdef _MSC_VER
    D3D12_RESOURCE_DESC d;
    if (!IsReadable(p, 8) || !ResDescSafe(p, &d)) return "[resource info unavailable]";
    char b[200];
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        snprintf(b, sizeof b, "[buffer %llu B flags=0x%x]", (unsigned long long)d.Width, (unsigned)d.Flags);
    else
        snprintf(b, sizeof b, "[tex%dD %llux%u fmt=%d mips=%u arr=%u samples=%u flags=0x%x]", (int)d.Dimension - 1,
                 (unsigned long long)d.Width, (unsigned)d.Height, (int)d.Format, (unsigned)d.MipLevels,
                 (unsigned)d.DepthOrArraySize, (unsigned)d.SampleDesc.Count, (unsigned)d.Flags);
    return b;
#else
    return "";
#endif
}
static std::string StateNames(uint32_t s) {
    if (s == 0) return "COMMON/PRESENT";
    static const struct { uint32_t bit; const char* n; } k[] = {
        {0x1, "VB/CB"}, {0x2, "IB"}, {0x4, "RT"}, {0x8, "UAV"}, {0x10, "DEPTH_WRITE"}, {0x20, "DEPTH_READ"}, {0x40, "NONPIXEL_SRV"},
        {0x80, "PIXEL_SRV"}, {0x100, "STREAM_OUT"}, {0x200, "INDIRECT_ARG"}, {0x400, "COPY_DEST"}, {0x800, "COPY_SRC"},
        {0x1000, "RESOLVE_DEST"}, {0x2000, "RESOLVE_SRC"}, {0x400000, "RT_ACCEL_STRUCT"}, {0x1000000, "SHADING_RATE_SRC"}};
    std::string r;
    for (const auto& e : k) if (s & e.bit) { if (!r.empty()) r += "|"; r += e.n; }
    char b[24];
    snprintf(b, sizeof b, "%s0x%x", r.empty() ? "" : " ", s);
    return r + b;
}
static std::string LayoutName(uint32_t l) {
    static const char* const n[] = {"COMMON/PRESENT", "GENERIC_READ", "RENDER_TARGET", "UNORDERED_ACCESS", "DEPTH_STENCIL_WRITE",
                                    "DEPTH_STENCIL_READ", "SHADER_RESOURCE", "COPY_SOURCE", "COPY_DEST", "RESOLVE_SOURCE",
                                    "RESOLVE_DEST", "SHADING_RATE_SOURCE"};
    if (l == 0xFFFFFFFFu) return "UNDEFINED";
    char b[24];
    if (l < sizeof(n) / sizeof(n[0])) return n[l];
    snprintf(b, sizeof b, "layout 0x%x", l);
    return b;
}
static void DescribeOp(const Ev& e, char* o, size_t n) {
    std::string a = ResInfo(e.obj);
    switch (e.type) {
        case T_BARRIER_TRANS: {
            uint32_t sub = e.aux >> 2;
            char ss[16];
            if (sub == 0x3FFFFFFFu) snprintf(ss, sizeof ss, "all"); else snprintf(ss, sizeof ss, "%u", sub);
            snprintf(o, n, "BARRIER transition res=%p %s: %s -> %s  subresource=%s%s%s", e.obj, a.c_str(),
                     StateNames((uint32_t)(e.x >> 32)).c_str(), StateNames((uint32_t)e.x).c_str(), ss,
                     (e.aux & 1) ? " BEGIN_ONLY" : "", (e.aux & 2) ? " END_ONLY" : "");
            break;
        }
        case T_BARRIER_UAV: snprintf(o, n, "BARRIER uav res=%p %s", e.obj, a.c_str()); break;
        case T_BARRIER_ALIAS: snprintf(o, n, "BARRIER aliasing before=%p %s after=%p", e.obj, a.c_str(), (void*)(uintptr_t)e.x); break;
        case T_BARRIER_MORE: snprintf(o, n, "BARRIER ... %u more barriers in this call not listed", e.aux); break;
        case T_EBARRIER:
            if (e.x == 0xFFFFFFFFFFFFFFFEull) snprintf(o, n, "BARRIER(enhanced) global access 0x%x -> 0x%x (low 16 bits)", e.aux >> 16, e.aux & 0xFFFF);
            else if (e.x == 0xFFFFFFFFFFFFFFFFull) snprintf(o, n, "BARRIER(enhanced) buffer res=%p %s access 0x%x -> 0x%x (low 16 bits)", e.obj, a.c_str(), e.aux >> 16, e.aux & 0xFFFF);
            else snprintf(o, n, "BARRIER(enhanced) texture res=%p %s layout %s -> %s, access 0x%x -> 0x%x (low 16 bits)", e.obj, a.c_str(),
                          LayoutName((uint32_t)(e.x >> 32)).c_str(), LayoutName((uint32_t)e.x).c_str(), e.aux >> 16, e.aux & 0xFFFF);
            break;
        case T_COPY_BUF: snprintf(o, n, "COPY_BUFFER dst=%p %s bytes=%llu", e.obj, a.c_str(), (unsigned long long)e.x); break;
        case T_COPY_TEX: case T_COPY_RES: case T_RESOLVE: {
            std::string b = ResInfo((const void*)(uintptr_t)e.x);
            snprintf(o, n, "%s dst=%p %s  src=%p %s", kTypeName[e.type], e.obj, a.c_str(), (void*)(uintptr_t)e.x, b.c_str());
            break;
        }
        case T_CLEAR_DSV: snprintf(o, n, "CLEAR_DSV handle=0x%llx flags=0x%x", (unsigned long long)e.x, e.aux); break;
        case T_CLEAR_RTV: snprintf(o, n, "CLEAR_RTV handle=0x%llx", (unsigned long long)e.x); break;
        case T_CLEAR_UAV: snprintf(o, n, "CLEAR_UAV(%s) res=%p %s", e.aux == 2 ? "float" : "uint", e.obj, a.c_str()); break;
        case T_DISCARD: snprintf(o, n, "DISCARD res=%p %s", e.obj, a.c_str()); break;
        case T_QUERY:
            if (e.aux == 2) snprintf(o, n, "RESOLVE_QUERY_DATA type=%u count=%u dst=%p %s", (unsigned)(e.x >> 32), (unsigned)e.x, e.obj, a.c_str());
            else snprintf(o, n, "END_QUERY heap=%p type=%u index=%u", e.obj, (unsigned)(e.x >> 32), (unsigned)e.x);
            break;
        case T_WRITEIMM: snprintf(o, n, "WRITE_BUFFER_IMMEDIATE x%u first dest gpu va=0x%llx", e.aux, (unsigned long long)e.x); break;
        case T_RP_BEGIN: snprintf(o, n, "RENDER_PASS_BEGIN rts=%u flags=0x%x depth=%s", (unsigned)e.x, (unsigned)(e.x >> 32), e.aux ? "yes" : "no"); break;
        case T_RP_END: snprintf(o, n, "RENDER_PASS_END"); break;
        case T_ROOT_CONST: {
            uint32_t idx = e.aux & 0xFF, comp = (e.aux >> 8) & 1, num = (e.aux >> 9) & 0x3FF, dest = (e.aux >> 19) & 0x1FF;
            snprintf(o, n, "ROOT_CONST %s param %u dest %u count %u, first words 0x%08x 0x%08x%s", comp ? "compute" : "graphics", idx, dest, num,
                     (uint32_t)e.x, (uint32_t)(e.x >> 32), (e.aux >> 31) ? "   <<< WATCH HIT" : "");
            break;
        }
        case T_ROOT_VA: {
            static const char* const kK[] = {"CBV", "SRV", "UAV", "VERTEX_BUFFER", "INDEX_BUFFER"};
            uint32_t idx = e.aux & 0xFF, comp = (e.aux >> 8) & 1, kind = (e.aux >> 9) & 7;
            snprintf(o, n, "ROOT_VA %s %s %s %u = 0x%016llx%s", kind <= 2 ? (comp ? "compute" : "graphics") : "IA", kind < 5 ? kK[kind] : "?",
                     kind <= 2 ? "param" : "slot", idx, (unsigned long long)e.x, (e.aux >> 31) ? "   <<< WATCH/SANITY HIT" : "");
            break;
        }
        default: snprintf(o, n, "%s", kTypeName[e.type]); break;
    }
}

static void PrintEvents(const Sink& out, const Closed& c, int mLo, int mHi, int here, int digits, int maxLines, bool work = true) {
    int depth = 0, seg = 0, lines = 0;
    uint64_t skippedEv = 0, skippedCalls = 0;
    char buf[640];
    for (const Ev& e : c.ev) {
        bool marker = IsMarker(e.type);
        if (!marker && !work) { skippedEv++; skippedCalls += e.aux; continue; }
        int ord = seg;                                          // a marker's ordinal = markers already passed
        if (ord >= mLo && ord <= mHi) {
            if (lines++ >= maxLines) { out("  ... (line limit)"); return; }
            int ind = depth * 2 + 2;
            if (e.type == T_BEGIN) {
                snprintf(buf, sizeof buf, "%*sBEGIN \"%s\"  (marker #%d)%s", ind, "", Str(e.aux).c_str(), ord,
                         ord == here ? "   <== DRED: first marker NOT known complete" : "");
            } else if (e.type == T_END) {
                snprintf(buf, sizeof buf, "%*sEND  (marker #%d)%s", ind > 2 ? ind - 2 : 2, "", ord,
                         ord == here ? "   <== DRED: first marker NOT known complete" : "");
            } else if (e.type == T_MARK) {
                snprintf(buf, sizeof buf, "%*sMARK \"%s\"  (marker #%d)%s", ind, "", Str(e.aux).c_str(), ord,
                         ord == here ? "   <== DRED: first marker NOT known complete" : "");
            } else if (e.type == T_BUNDLE) {
                snprintf(buf, sizeof buf, "%*sEXECUTE_BUNDLE %p", ind, "", e.obj);
            } else if (e.type >= T_BARRIER_TRANS && e.type < T_BEGIN) {
                char d[420];
                DescribeOp(e, d, sizeof d);
                snprintf(buf, sizeof buf, "%*s%s", ind, "", d);
            } else {
                std::string d = DescribePso(e.obj, digits);
                snprintf(buf, sizeof buf, "%*s%s x%u  pso=%p %s", ind, "", kTypeName[e.type < sizeof(kTypeName) / sizeof(kTypeName[0]) ? e.type : 0], e.aux,
                         e.obj, d.c_str());
            }
            out(buf);
        }
        if (e.type == T_BEGIN) depth++;
        if (e.type == T_END && depth > 0) depth--;
        if (marker) seg++;
    }
    if (skippedEv) {
        snprintf(buf, sizeof buf, "  (work not listed: %llu events, %llu calls)", (unsigned long long)skippedEv,
                 (unsigned long long)skippedCalls);
        out(buf);
    }
}

static uint32_t CountMarkers(const std::vector<Ev>& ev) {
    uint32_t n = 0;
    for (const Ev& e : ev) if (IsMarker(e.type)) n++;
    return n;
}

}  // namespace fl

// ---------------------------------------------------------------------------------------------
// Statistics (also logged every 30 s by the watchdog)
// ---------------------------------------------------------------------------------------------
// System commit (limit = RAM + pagefile) and this process's memory. Logged with every stats block, i.e. every 30 s and
// once more at device removal, to show whether the machine was near its commit limit when the GPU hang happened.
static void Flight_LogMem() {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    PROCESS_MEMORY_COUNTERS_EX pc;
    memset(&pc, 0, sizeof pc);
    pc.cb = sizeof pc;
    if (!GlobalMemoryStatusEx(&ms) || !GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pc, sizeof pc)) return;
    const double G = 1024.0 * 1024.0 * 1024.0;
    Log("mem: system commit %.2f of %.2f GiB (%.2f GiB commit left; limit = RAM + pagefile); physical free %.2f of %.2f GiB; "
        "process private %.2f GiB, working set %.2f GiB, peak commit %.2f GiB",
        (double)(ms.ullTotalPageFile - ms.ullAvailPageFile) / G, (double)ms.ullTotalPageFile / G, (double)ms.ullAvailPageFile / G,
        (double)ms.ullAvailPhys / G, (double)ms.ullTotalPhys / G, (double)pc.PrivateUsage / G, (double)pc.WorkingSetSize / G,
        (double)pc.PeakPagefileUsage / G);
}

static void Flight_LogStats() {
    Flight_LogMem();
    if (!g_flightOn || !fl::g_ring) return;
    char line[900];
    int len = snprintf(line, sizeof line, "stats:");
    for (int i = 0; i < fl::HI_COUNT; i++) {
        unsigned long long v = fl::g_hit[i].load();
        if (v && len < 760) len += snprintf(line + len, sizeof line - len, " %s=%llu", fl::kHitName[i], v);
    }
    Log("flight: %s lazyRecs=%llu closes=%llu submits=%llu", line, (unsigned long long)fl::g_lazyRecs.load(),
        (unsigned long long)fl::g_closeSeq, (unsigned long long)fl::g_submitSeq);
    Log("flight: ClearState with pso=%llu, with null=%llu; ExecuteIndirect with a pso bound=%llu, without=%llu",
        (unsigned long long)fl::g_clearSet.load(), (unsigned long long)fl::g_clearNull.load(),
        (unsigned long long)fl::g_execPso.load(), (unsigned long long)fl::g_execNoPso.load());
    Log("flight: ExecuteIndirect by command-signature class: draw=%llu dispatch=%llu state-only=%llu signature-unknown=%llu",
        (unsigned long long)fl::g_execByCls[1].load(), (unsigned long long)fl::g_execByCls[2].load(),
        (unsigned long long)fl::g_execByCls[3].load(), (unsigned long long)fl::g_execByCls[0].load());
    {
        std::vector<fl::SigInfo*> sigs;
        AcquireSRWLockShared(&fl::g_sigLock);
        sigs = fl::g_sigList;
        ReleaseSRWLockShared(&fl::g_sigLock);
        std::sort(sigs.begin(), sigs.end(), [](const fl::SigInfo* x, const fl::SigInfo* y) { return x->calls.load() > y->calls.load(); });
        int shown = 0;
        for (fl::SigInfo* si : sigs) {
            if (!si->calls.load() || shown++ >= 12) break;
            Log("flight: signature stride=%u args=[%s]%s calls=%llu (pso bound at hook: %llu) max count=%u", si->stride, si->desc,
                si->rootSig ? " +rootsig" : "", (unsigned long long)si->calls.load(), (unsigned long long)si->callsPso.load(), si->maxCount.load());
        }
        Log("flight: %zu command signatures created in total", sigs.size());
    }
    Log("flight: command lists created by type: direct=%llu bundle=%llu compute=%llu copy=%llu other=%llu",
        (unsigned long long)fl::g_listTypeCnt[0].load(), (unsigned long long)fl::g_listTypeCnt[1].load(),
        (unsigned long long)fl::g_listTypeCnt[2].load(), (unsigned long long)fl::g_listTypeCnt[3].load(),
        (unsigned long long)fl::g_listTypeCnt[4].load());
    {
        AcquireSRWLockShared(&fl::g_qLock);
        for (fl::QState* q : fl::g_queues)
            Log("flight: queue %p type=%s priority=%d: %llu ExecuteCommandLists calls, %llu lists, %llu serialization signals", (void*)q->q,
                fl::QTypeName(q->type), q->priority, (unsigned long long)q->batches.load(), (unsigned long long)q->lists.load(),
                (unsigned long long)q->val.load());
        ReleaseSRWLockShared(&fl::g_qLock);
    }
    if (fl::g_ser.queues || fl::g_ser.inFlight)
        Log("flight: serialization: queues=%d maxInFlight=%d: %llu cross-queue GPU waits inserted, %llu CPU waits (%llu timed out, %.1f ms total)",
            fl::g_ser.queues, fl::g_ser.inFlight, (unsigned long long)fl::g_serWaits.load(), (unsigned long long)fl::g_serCpuWaits.load(),
            (unsigned long long)fl::g_serCpuTimeouts.load(), (double)fl::g_serCpuWaitUs.load() / 1000.0);
    for (int h = 0; h < fl::HI_COUNT; h++) {
        char cl[700];
        int cn = 0;
        cl[0] = 0;
        for (int m = 0; m < 33; m++) {
            unsigned long long v = fl::g_callerCnt[h][m].load();
            if (!v) continue;
            char nm[64];
            if (m < 32) snprintf(nm, sizeof nm, "%ls", fl::g_modName[m]); else snprintf(nm, sizeof nm, "(unknown)");
            if (cn < 600) cn += snprintf(cl + cn, sizeof cl - cn, " %s=%llu", nm, v);
        }
        if (cn) Log("flight: callers of %s:%s", fl::kHitName[h], cl);
    }
    Log("flight: slot guard: %llu hooks restored after being re-pointed, %llu replacements left alone",
        (unsigned long long)fl::g_repatch.load(), (unsigned long long)fl::g_refused.load());
    Log("flight: draws per closed list: 0:%llu  1-15:%llu  16-63:%llu  64-255:%llu  256-1023:%llu  1024-4095:%llu  4096+:%llu  (max %u)",
        (unsigned long long)fl::g_listDrawHist[0].load(), (unsigned long long)fl::g_listDrawHist[1].load(), (unsigned long long)fl::g_listDrawHist[2].load(),
        (unsigned long long)fl::g_listDrawHist[3].load(), (unsigned long long)fl::g_listDrawHist[4].load(), (unsigned long long)fl::g_listDrawHist[5].load(),
        (unsigned long long)fl::g_listDrawHist[6].load(), fl::g_listDrawMax.load());
    if (fl::g_fc.rootArgs)
        Log("flight: root args: %llu constant sets, %llu buffer-address sets; %llu hits (%llu impossible addresses); watch entries=%zu mode=%d",
            (unsigned long long)fl::g_rootConsts.load(), (unsigned long long)fl::g_rootVas.load(), (unsigned long long)fl::g_rootHits.load(),
            (unsigned long long)fl::g_rootSane.load(), fl::g_root.watch.size(), fl::g_root.mode);
    if (fl::g_injMask)
        Log("flight: barrier injection mask=%d mode=%d: %llu legacy UAV + %llu enhanced global barriers inserted; skipped %llu inside render passes, %llu on copy/bundle lists",
            fl::g_injMask, fl::g_inj.mode, (unsigned long long)fl::g_injLegacy.load(), (unsigned long long)fl::g_injEnh.load(),
            (unsigned long long)fl::g_injSkipRp.load(), (unsigned long long)fl::g_injSkipType.load());
    if (fl::g_skipActive) Log("flight: skip experiment: %llu draws/dispatches dropped so far", (unsigned long long)fl::g_skipped.load());
    Log("flight: cloned vtables adopted: %llu", (unsigned long long)fl::g_cloneAdopted.load());
    for (int i = 0, c = fl::g_oClose.n.load() < 6 ? fl::g_oClose.n.load() : 6; i < c; i++) {
        void** vt = fl::g_oClose.e[i].vt;
        char row[600];
        int rn = snprintf(row, sizeof row, "flight: class vtable %p:", (void*)vt);
        for (int sl : {12, 13, 14, 25, 59}) {
            bool ours = false;
            for (const fl::LHook& h : fl::g_lhooks) if (*h.slot == sl && vt[sl] == h.fn) ours = true;
            wchar_t mod[MAX_PATH + 40];
            ModuleOf(vt[sl], mod, MAX_PATH + 40);
            if (rn < 480) rn += snprintf(row + rn, sizeof row - rn, " [%d]=%s%ls", sl, ours ? "OURS " : "", ours ? L"" : mod);
        }
        Log("%s", row);
    }
    for (int i = 0, n = fl::g_unkN.load(); i < n; i++) {
        wchar_t mod[MAX_PATH + 40];
        ModuleOf(fl::g_unkVt[i], mod, MAX_PATH + 40);
        Log("flight: unpatched vtable %p [%ls] slot %d hit %llu times", fl::g_unkVt[i], mod, fl::g_unkSlot[i],
            (unsigned long long)fl::g_unkHits[i].load());
    }
}

// ---------------------------------------------------------------------------------------------
// Public entry points (declared/used from d3d12_proxy.cpp and crash_diag.inc)
// ---------------------------------------------------------------------------------------------
static void Flight_NoteGraphics(void* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d) {
    if (!g_flightOn || !pso || !d) return;
    fl::PsoInfo pi;
    pi.kind = 1;
    const D3D12_SHADER_BYTECODE* sh[5] = {&d->VS, &d->PS, &d->DS, &d->HS, &d->GS};
    for (int i = 0; i < 5; i++)
        if (fl::HashOf(*sh[i], &pi.sh[i])) {
            pi.mask |= (uint16_t)(1u << i);
            if (!fl::g_dumpHashes.empty() && fl::HashMatches(pi.sh[i], fl::g_dumpHashes)) ProxyDumpShader(*sh[i]);
        }
    fl::StorePso(pso, pi);
}

static void Flight_NoteStream(void* pso, const PsoStreamDesc* d) {
    if (!g_flightOn || !pso || !d || !d->pPipelineStateSubobjectStream || d->SizeInBytes < 24) return;
    fl::PsoInfo pi;
    pi.kind = 2;
    fl::StreamCtx ctx{&pi, (const uint8_t*)d->pPipelineStateSubobjectStream};
    size_t a, b;
    ParseStream(ctx.s, d->SizeInBytes, &a, &b, fl::StreamVisit, &ctx);
    fl::StorePso(pso, pi);
}

static void Flight_Init() {
    g_flightOn = GetPrivateProfileIntW(L"Flight", L"Enable", 1, g_iniPath);
    wcscpy_s(g_flightPath, g_logPath);
    size_t n = wcslen(g_flightPath);
    if (n > 4 && _wcsicmp(g_flightPath + n - 4, L".log") == 0) g_flightPath[n - 4] = 0;
    wcscat_s(g_flightPath, L"_flight.txt");
    if (!g_flightOn) { Log("flight: disabled by ini"); return; }
    fl::g_fc.queue = GetPrivateProfileIntW(L"Flight", L"HookQueue", 1, g_iniPath);
    fl::g_fc.work = GetPrivateProfileIntW(L"Flight", L"HookWork", 1, g_iniPath);
    fl::g_fc.markers = GetPrivateProfileIntW(L"Flight", L"HookMarkers", 1, g_iniPath);
    fl::g_fc.life = GetPrivateProfileIntW(L"Flight", L"HookClose", 1, g_iniPath);
    fl::g_fc.createCPS = GetPrivateProfileIntW(L"Flight", L"HookCreateCompute", 1, g_iniPath);
    fl::g_fc.createQueue = GetPrivateProfileIntW(L"Flight", L"HookCreateQueue", 1, g_iniPath);
    fl::g_fc.createList = GetPrivateProfileIntW(L"Flight", L"HookCreateList", 1, g_iniPath);
    fl::g_fc.qiAll = GetPrivateProfileIntW(L"Flight", L"QueryAllInterfaces", 1, g_iniPath);
    fl::g_fc.signatures = GetPrivateProfileIntW(L"Flight", L"HookSignatures", 1, g_iniPath);
    fl::g_fc.clones = GetPrivateProfileIntW(L"Flight", L"HookClones", 1, g_iniPath);
    fl::g_fc.gpuOps = GetPrivateProfileIntW(L"Flight", L"HookGpuOps", 1, g_iniPath);
    fl::g_fc.opsBarrier = fl::g_fc.gpuOps && GetPrivateProfileIntW(L"Flight", L"HookGpuOpsBarriers", 1, g_iniPath);
    fl::g_fc.opsCopy = fl::g_fc.gpuOps && GetPrivateProfileIntW(L"Flight", L"HookGpuOpsCopies", 1, g_iniPath);
    fl::g_fc.opsClear = fl::g_fc.gpuOps && GetPrivateProfileIntW(L"Flight", L"HookGpuOpsClears", 1, g_iniPath);
    fl::g_fc.opsMisc = fl::g_fc.gpuOps && GetPrivateProfileIntW(L"Flight", L"HookGpuOpsMisc", 1, g_iniPath);
    // root-argument logging and barrier injection
    {
        fl::g_root.mode = GetPrivateProfileIntW(L"Flight", L"RootLog", 0, g_iniPath);
        fl::g_root.sanity = GetPrivateProfileIntW(L"Flight", L"RootSanity", 1, g_iniPath);
        wchar_t nb[64];
        GetPrivateProfileStringW(L"Flight", L"RootWatchNear", L"0", nb, 64, g_iniPath);
        fl::g_root.nearWin = wcstoull(nb, nullptr, 16);
        wchar_t wb[1024];
        GetPrivateProfileStringW(L"Flight", L"RootWatch", L"", wb, 1024, g_iniPath);
        std::string cur;
        auto flush = [&]() {
            if (cur.size() >= 6 && cur.size() <= 16) {
                uint64_t v = strtoull(cur.c_str(), nullptr, 16);
                if (v) fl::g_root.watch.push_back(fl::WatchEnt{v, cur.size() > 8});
            }
            cur.clear();
        };
        for (const wchar_t* p = wb;; p++) {
            wchar_t c = *p;
            bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
            if (hex) cur += (char)c;
            else if ((c == L'x' || c == L'X') && cur == "0") cur.clear();
            else flush();
            if (!c) break;
        }
        fl::g_fc.rootArgs = fl::g_root.mode > 0;
        for (const fl::WatchEnt& e : fl::g_root.watch) Log("flight: root watch: %s value 0x%llx", e.wide ? "64-bit" : "32-bit", (unsigned long long)e.v);
        Log("flight: root-argument logging mode=%d (0 off, 1 hits only, 2 record all) sanity=%d near-window=0x%llx", fl::g_root.mode, fl::g_root.sanity, (unsigned long long)fl::g_root.nearWin);
        fl::g_injMask = GetPrivateProfileIntW(L"Flight", L"InjectBarriers", 0, g_iniPath) & 31;
        fl::g_inj.mode = GetPrivateProfileIntW(L"Flight", L"InjectMode", 1, g_iniPath) & 3;
        fl::g_inj.enhAcc = GetPrivateProfileIntW(L"Flight", L"InjectEnhAccess", 1, g_iniPath);
        fl::g_inj.drawEvery = GetPrivateProfileIntW(L"Flight", L"InjectDrawEvery", 1, g_iniPath);
        fl::g_inj.delaySec = GetPrivateProfileIntW(L"Flight", L"InjectDelaySec", 0, g_iniPath);
        fl::g_inj.drawIf = (uint32_t)GetPrivateProfileIntW(L"Flight", L"InjectDrawIf", 0, g_iniPath) & 63u;
        {
            wchar_t sb[512];
            GetPrivateProfileStringW(L"Flight", L"InjectScopes", L"", sb, 512, g_iniPath);
            std::string cur;
            auto flushS = [&]() {
                size_t a = cur.find_first_not_of(" \t"), b = cur.find_last_not_of(" \t");
                if (a != std::string::npos) fl::g_inj.scopes.push_back(cur.substr(a, b - a + 1));
                cur.clear();
            };
            for (const wchar_t* q = sb;; q++) {
                if (*q == L',' || !*q) flushS(); else cur += (*q < 128 ? (char)*q : '?');
                if (!*q) break;
            }
        }
        if (fl::g_inj.mode == 0) fl::g_injMask = 0;
        if (fl::g_inj.drawEvery < 1) fl::g_inj.drawEvery = 1;
        fl::g_fc.rpTrack = fl::g_fc.opsMisc || fl::g_injMask;
        if (fl::g_injMask && (fl::g_inj.drawIf || !fl::g_inj.scopes.empty())) {
            Log("flight: injection filters: draw barrier only if work of kind mask %u happened since the last barrier (0 = always); scopes (%zu):", fl::g_inj.drawIf, fl::g_inj.scopes.size());
            for (const std::string& sc : fl::g_inj.scopes) Log("flight:   scope filter \"%s\"", sc.c_str());
        }
        if (fl::g_injMask) {
            Log("flight: EXPERIMENT: barrier injection mask=%d (1=dispatch 2=execindirect 4=draw 8=scopes 16=close) mode=%d (1 legacy UAV, 2 enhanced global, access set %d) drawEvery=%d delay=%d s",
                fl::g_injMask, fl::g_inj.mode, fl::g_inj.enhAcc, fl::g_inj.drawEvery, fl::g_inj.delaySec);
            if (((fl::g_injMask & 7) && !fl::g_fc.work) || ((fl::g_injMask & 8) && !fl::g_fc.markers) || ((fl::g_injMask & 16) && !fl::g_fc.life))
                Log("flight: WARNING: injection points need HookWork / HookMarkers / HookClose = 1; some of the selected points will do nothing");
        }
    }
    Log("flight: gpu ops: barriers=%d copies=%d clears=%d misc=%d", fl::g_fc.opsBarrier, fl::g_fc.opsCopy, fl::g_fc.opsClear, fl::g_fc.opsMisc);
    fl::g_ser.queues = GetPrivateProfileIntW(L"Flight", L"SerializeQueues", 0, g_iniPath);
    fl::g_ser.inFlight = GetPrivateProfileIntW(L"Flight", L"MaxInFlight", 0, g_iniPath);
    fl::g_ser.timeoutMs = GetPrivateProfileIntW(L"Flight", L"SerializeTimeoutMs", 200, g_iniPath);
    fl::g_ser.includeCopy = GetPrivateProfileIntW(L"Flight", L"SerializeIncludeCopy", 0, g_iniPath);
    fl::g_dumpHashes = fl::ParseHashList(L"Flight", L"DumpShaderHashes");
    fl::g_skipHashes = fl::ParseHashList(L"Flight", L"SkipDrawsWithShaders");
    fl::g_skipActive = !fl::g_skipHashes.empty();
    for (const std::string& h : fl::g_dumpHashes) Log("flight: will dump shaders with hash prefix %s", h.c_str());
    for (const std::string& h : fl::g_skipHashes) Log("flight: EXPERIMENT: will SKIP draws/dispatches of pipelines using shader hash prefix %s", h.c_str());
    if (fl::g_ser.inFlight < 0) fl::g_ser.inFlight = 0;
    if (fl::g_ser.timeoutMs < 1) fl::g_ser.timeoutMs = 1;
    Log("flight: config gpuOps=%d signatures=%d clones=%d; EXPERIMENT serializeQueues=%d maxInFlight=%d timeoutMs=%d includeCopyQueues=%d", fl::g_fc.gpuOps, fl::g_fc.signatures, fl::g_fc.clones,
        fl::g_ser.queues, fl::g_ser.inFlight, fl::g_ser.timeoutMs, fl::g_ser.includeCopy);
    if ((fl::g_ser.queues || fl::g_ser.inFlight) && !fl::g_fc.queue)
        Log("flight: WARNING: serialization needs HookQueue=1; it will do nothing");
    Log("flight: config queue=%d work=%d markers=%d close/reset=%d createCompute=%d createQueue=%d createList=%d queryAll=%d",
        fl::g_fc.queue, fl::g_fc.work, fl::g_fc.markers, fl::g_fc.life, fl::g_fc.createCPS, fl::g_fc.createQueue,
        fl::g_fc.createList, fl::g_fc.qiAll);
    fl::g_ring = new fl::Closed[fl::kRing];

#define RS(field, pmf, expected) fl::g_s.field = fl::Resolve(#field, fl::VSlot(pmf), expected)
    RS(close, &ID3D12GraphicsCommandList::Close, 9);
    RS(reset, &ID3D12GraphicsCommandList::Reset, 10);
    RS(clearState, &ID3D12GraphicsCommandList::ClearState, 11);
    RS(draw, &ID3D12GraphicsCommandList::DrawInstanced, 12);
    RS(drawIdx, &ID3D12GraphicsCommandList::DrawIndexedInstanced, 13);
    RS(dispatch, &ID3D12GraphicsCommandList::Dispatch, 14);
    RS(setPso, &ID3D12GraphicsCommandList::SetPipelineState, 25);
    RS(execBundle, &ID3D12GraphicsCommandList::ExecuteBundle, 27);
    RS(setMarker, &ID3D12GraphicsCommandList::SetMarker, 56);
    RS(beginEvent, &ID3D12GraphicsCommandList::BeginEvent, 57);
    RS(endEvent, &ID3D12GraphicsCommandList::EndEvent, 58);
    RS(execIndirect, &ID3D12GraphicsCommandList::ExecuteIndirect, 59);
    RS(copyBuf, &ID3D12GraphicsCommandList::CopyBufferRegion, 15);
    RS(copyTex, &ID3D12GraphicsCommandList::CopyTextureRegion, 16);
    RS(copyRes, &ID3D12GraphicsCommandList::CopyResource, 17);
    RS(resolve, &ID3D12GraphicsCommandList::ResolveSubresource, 19);
    RS(barrier, &ID3D12GraphicsCommandList::ResourceBarrier, 26);
    RS(clearDsv, &ID3D12GraphicsCommandList::ClearDepthStencilView, 47);
    RS(clearRtv, &ID3D12GraphicsCommandList::ClearRenderTargetView, 48);
    RS(clearUavU, &ID3D12GraphicsCommandList::ClearUnorderedAccessViewUint, 49);
    RS(clearUavF, &ID3D12GraphicsCommandList::ClearUnorderedAccessViewFloat, 50);
    RS(discard, &ID3D12GraphicsCommandList::DiscardResource, 51);
    RS(endQuery, &ID3D12GraphicsCommandList::EndQuery, 53);
    RS(resolveQ, &ID3D12GraphicsCommandList::ResolveQueryData, 54);
    RS(rcC1, &ID3D12GraphicsCommandList::SetComputeRoot32BitConstant, 33);
    RS(rcG1, &ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant, 34);
    RS(rcCn, &ID3D12GraphicsCommandList::SetComputeRoot32BitConstants, 35);
    RS(rcGn, &ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants, 36);
    RS(rvC, &ID3D12GraphicsCommandList::SetComputeRootConstantBufferView, 37);
    RS(rvG, &ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView, 38);
    RS(rsC, &ID3D12GraphicsCommandList::SetComputeRootShaderResourceView, 39);
    RS(rsG, &ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView, 40);
    RS(ruC, &ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView, 41);
    RS(ruG, &ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView, 42);
    RS(setIb, &ID3D12GraphicsCommandList::IASetIndexBuffer, 43);
    RS(setVb, &ID3D12GraphicsCommandList::IASetVertexBuffers, 44);
#ifdef __ID3D12GraphicsCommandList1_INTERFACE_DEFINED__
    RS(resRegion, &ID3D12GraphicsCommandList1::ResolveSubresourceRegion, 64);
#endif
#ifdef __ID3D12GraphicsCommandList2_INTERFACE_DEFINED__
    RS(writeImm, &ID3D12GraphicsCommandList2::WriteBufferImmediate, 66);
#endif
#ifdef __ID3D12GraphicsCommandList4_INTERFACE_DEFINED__
    RS(setPso1, &ID3D12GraphicsCommandList4::SetPipelineState1, 75);
    RS(dispatchRays, &ID3D12GraphicsCommandList4::DispatchRays, 76);
    RS(beginRP, &ID3D12GraphicsCommandList4::BeginRenderPass, 68);
    RS(endRP, &ID3D12GraphicsCommandList4::EndRenderPass, 69);
#endif
#ifdef __ID3D12GraphicsCommandList6_INTERFACE_DEFINED__
    RS(dispatchMesh, &ID3D12GraphicsCommandList6::DispatchMesh, 79);
#endif
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
    RS(barrierE, &ID3D12GraphicsCommandList7::Barrier, 80);
#else
    Log("flight: this SDK has no ID3D12GraphicsCommandList7: enhanced barriers (Barrier) are not hooked");
#endif
    RS(devCreateQueue, &ID3D12Device::CreateCommandQueue, 8);
    RS(devCreateCPS, &ID3D12Device::CreateComputePipelineState, 11);
    RS(devCreateSig, &ID3D12Device::CreateCommandSignature, 41);
    RS(devCreateList, &ID3D12Device::CreateCommandList, 12);
#ifdef __ID3D12Device4_INTERFACE_DEFINED__
    RS(devCreateList1, &ID3D12Device4::CreateCommandList1, 51);
#endif
#ifdef __ID3D12Device9_INTERFACE_DEFINED__
    RS(devCreateQueue1, &ID3D12Device9::CreateCommandQueue1, -1);
#endif
    RS(qExec, &ID3D12CommandQueue::ExecuteCommandLists, 10);
#undef RS

    int n2 = 0;
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList);
#ifdef __ID3D12GraphicsCommandList1_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList1);
#endif
#ifdef __ID3D12GraphicsCommandList2_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList2);
#endif
#ifdef __ID3D12GraphicsCommandList3_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList3);
#endif
#ifdef __ID3D12GraphicsCommandList4_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList4);
#endif
#ifdef __ID3D12GraphicsCommandList5_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList5);
#endif
#ifdef __ID3D12GraphicsCommandList6_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList6);
#endif
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList7);
#endif
#ifdef __ID3D12GraphicsCommandList8_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList8);
#endif
#ifdef __ID3D12GraphicsCommandList9_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList9);
#endif
#ifdef __ID3D12GraphicsCommandList10_INTERFACE_DEFINED__
    fl::g_listIid[n2++] = &__uuidof(ID3D12GraphicsCommandList10);
#endif
    fl::g_listIidN = n2;
    Log("flight: recorder armed (%d command-list interface versions known)", n2);
}

// Call after the device exists (any number of times; idempotent).
static void Flight_InstallDevice(IUnknown* unk) {
    if (!g_flightOn || !unk) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return;
    fl::PatchDevice(*(void***)dev, 0);
    for (size_t i = 0; i < sizeof(kDeviceIIDs) / sizeof(kDeviceIIDs[0]); i++) {   // kDeviceIIDs[i] = ID3D12Device(i+1)
        IUnknown* p = nullptr;
        if (SUCCEEDED(unk->QueryInterface(kDeviceIIDs[i], (void**)&p)) && p) {
            fl::PatchDevice(*(void***)p, (int)i + 1);
            p->Release();
        }
    }
    fl::PatchDevice(*(void***)unk, 0);
    Log("flight: device hooks installed (device %p)", (void*)dev);
    dev->Release();
}

// Called by Diag_DumpDred with every DRED node, in DRED's order.
static void Flight_Report(const std::vector<FlightDredNode>& nodes) {
    if (!g_flightOn || !fl::g_ring) return;
    using namespace fl;
    double now = Now();
    Flight_LogStats();

    // 1. Snapshot recent submissions (chronological); fall back to close order if the queue was never hooked.
    std::vector<Closed> snap;
    std::vector<uint64_t> snapSub;
    bool bySubmit;
    uint64_t closes, submits;
    uint32_t unmatched;
    AcquireSRWLockShared(&g_ringLock);
    closes = g_closeSeq; submits = g_submitSeq; unmatched = g_unmatched;
    bySubmit = g_subHead > 0;
    if (bySubmit) {
        uint32_t head = g_subHead, cnt = head < (uint32_t)kSubRing ? head : (uint32_t)kSubRing;
        if (cnt > 400) cnt = 400;
        for (uint32_t i = cnt; i >= 1; i--) {
            const Sub& s = g_sub[(head - i) % kSubRing];
            const Closed& c = g_ring[s.slot];
            if (c.closeSeq != s.closeSeq) continue;
            snap.push_back(c);
            snapSub.push_back(s.submitSeq);
        }
    } else {
        uint32_t head = g_ringHead, cnt = head < (uint32_t)kRing ? head : (uint32_t)kRing;
        if (cnt > 400) cnt = 400;
        for (uint32_t i = cnt; i >= 1; i--) {
            const Closed& c = g_ring[(head - i) % kRing];
            if (!c.closeSeq) continue;
            snap.push_back(c);
            snapSub.push_back(c.closeSeq);
        }
    }
    ReleaseSRWLockShared(&g_ringLock);

    // 2. Align DRED's node list with our submission order (direction and offset unknown: try all).
    int m = (int)nodes.size(), k = (int)snap.size();
    std::vector<const void*> nodeCanon(m);
    AcquireSRWLockShared(&g_actLock);
    for (int i = 0; i < m; i++) {
        auto it = g_alias.find(nodes[i].list);
        nodeCanon[i] = it == g_alias.end() ? nodes[i].list : it->second;
    }
    ReleaseSRWLockShared(&g_actLock);
    std::vector<uint32_t> snapMk(k);
    for (int j = 0; j < k; j++) snapMk[j] = CountMarkers(snap[j].ev);

    int bestDir = 0, bestOff = 0, bestMatch = -1;
    for (int dir = 0; dir < 2; dir++)
        for (int off = -m; off <= k; off++) {
            int match = 0;
            for (int i = 0; i < m; i++) {
                int j = i + off;
                if (j < 0 || j >= k) continue;
                int jj = dir == 0 ? j : k - 1 - j;
                if (snap[jj].canon == nodeCanon[i] && snapMk[jj] + 1 == nodes[i].count) match++;
            }
            if (match > bestMatch) { bestMatch = match; bestDir = dir; bestOff = off; }
        }
    bool aligned = bestMatch >= 5 && bestMatch * 4 >= m;
    auto snapFor = [&](int nodeIdx) -> int {                    // index into snap, or -1
        if (aligned) {
            int j = nodeIdx + bestOff;
            if (j >= 0 && j < k) {
                int jj = bestDir == 0 ? j : k - 1 - j;
                if (snap[jj].canon == nodeCanon[nodeIdx] && snapMk[jj] + 1 == nodes[nodeIdx].count) return jj;
            }
        }
        for (int jj = k - 1; jj >= 0; jj--)                     // fallback: newest recording with same list + op count
            if (snap[jj].canon == nodeCanon[nodeIdx] && snapMk[jj] + 1 == nodes[nodeIdx].count) return jj;
        return -1;
    };

    // 3. Write the file + a short log summary.
    FILE* f = _wfopen(g_flightPath, L"w");
    Sink toFile = [&](const char* s) { if (f) fprintf(f, "%s\n", s); };
    Sink toLog = [&](const char* s) { Log("FLIGHT: %s", s); };
    char buf[512];
    snprintf(buf, sizeof buf, "removal noticed at t=%.2f s; closes=%llu submits=%llu (unmatched submits %u); snapshot %d lists, ordered by %s",
             now, (unsigned long long)closes, (unsigned long long)submits, unmatched, k, bySubmit ? "submission" : "close (queue not hooked)");
    toFile(buf); toLog(buf);
    snprintf(buf, sizeof buf, "DRED<->recorder alignment: %s (dir=%s offset=%d, %d of %d DRED lists matched by pointer and op count)",
             aligned ? "OK" : "WEAK/FAILED", bestDir ? "reversed" : "forward", bestOff, bestMatch, m);
    toFile(buf); toLog(buf);

    for (int i = 0; i < m; i++) {
        if (!nodes[i].inProgress) continue;
        int j = snapFor(i);
        snprintf(buf, sizeof buf, "== DRED in-progress node #%d: list=%p done=%u/%u ops, %u markers completed", i, nodes[i].list,
                 nodes[i].done, nodes[i].count, nodes[i].markersDone);
        toFile(buf); toLog(buf);
        if (j < 0) {
            toFile("   no matching recording found (list never hooked, or ring too short)");
            toLog("no matching recording found for the in-progress list");
            continue;
        }
        const Closed& c = snap[j];
        snprintf(buf, sizeof buf, "   matched recording: closed t=%.2f, submitted t=%.2f (%.2f s before removal noticed), %zu events",
                 c.tClose, c.tSubmit, now - c.tSubmit, c.ev.size());
        toFile(buf); toLog(buf);
        int here = (int)nodes[i].markersDone;
        toFile("   --- window around the stuck point (short hashes in the log, full here) ---");
        PrintEvents(toFile, c, here - 3 < 0 ? 0 : here - 3, here + 1, here, 32, 400);
        PrintEvents(toLog, c, here - 2 < 0 ? 0 : here - 2, here + 1, here, 8, 60);
        toFile("   --- whole list ---");
        PrintEvents(toFile, c, 0, 1 << 30, here, 32, 3000);
        for (int q = 0; q < k; q++)                             // submission neighbours, for context
            if (&snap[q] == &c) {
                for (int d = -3; d <= 3; d++) {
                    if (d == 0 || q + d < 0 || q + d >= k) continue;
                    snprintf(buf, sizeof buf, "   neighbour %+d in submission order: list=%p submitted t=%.2f, %zu events", d,
                             snap[q + d].canon, snap[q + d].tSubmit, snap[q + d].ev.size());
                    toFile(buf);
                }
            }
    }

    std::vector<char> showWork(k > 0 ? k : 1, 0);
    for (int i = 0; i < m; i++)
        if (nodes[i].inProgress) {
            int jj = snapFor(i);
            for (int d = -3; d <= 3; d++) if (jj >= 0 && jj + d >= 0 && jj + d < k) showWork[jj + d] = 1;
        }
    toFile("");
    toFile("== recent submissions, oldest first (draw/dispatch lines only for the hung list and its neighbours) ==");
    for (int j = 0; j < k; j++) {
        int nodeIdx = -1;
        for (int i = 0; i < m && nodeIdx < 0; i++)
            if (snapFor(i) == j) nodeIdx = i;
        snprintf(buf, sizeof buf, "[#%llu] list=%p queue=%p closed t=%.2f submitted t=%.2f  DRED node %d%s",
                 (unsigned long long)snapSub[j], snap[j].canon, snap[j].queue, snap[j].tClose, snap[j].tSubmit, nodeIdx,
                 nodeIdx >= 0 && nodes[nodeIdx].inProgress ? "  <== IN PROGRESS" : "");
        toFile(buf);
        PrintEvents(toFile, snap[j], 0, 1 << 30, -1, 32, 1200, showWork[j] != 0);
    }
    if (f) { fclose(f); Log("FLIGHT: full report written to %ls", g_flightPath); }
}
