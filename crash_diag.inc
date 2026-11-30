// crash_diag.inc -- include from d3d12_proxy.cpp, just before "using PFN_CreateDevice".
//
// Needs (already in your file): Log(), g_iniPath, g_realMod, ComPtr, <vector>, <atomic>.
// Extra link dependency: dxgi.lib
//
// Integration:
//   InitFn():                 call Diag_Init();            (after ResolveFwd())
//   Proxy_D3D12CreateDevice:  call Diag_BeforeCreate();    (before g_realCreateDevice)
//                             call Diag_AfterCreate((IUnknown*)*ppDevice);  (when SUCCEEDED(hr) && *ppDevice)
//
// d3d12_proxy.ini:
//   [Diag]
//   Enable=1
//   Breadcrumbs=1     ; 0 = lower overhead (page-fault tracking only)
//   PageFault=1
//   VramLog=1
//   PollMs=50
//
// On device removal the log gets: removal reason, unfinished command lists with the ops around the
// first op not known to be complete, page-fault VA + nearby allocations, and recent VRAM usage.

#include <dxgi1_4.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include "gpu_telemetry.inc"

static struct DiagCfg {
    int enable = 1, breadcrumbs = 1, pageFault = 1, vramLog = 1, pollMs = 50;
} g_diag;

static wchar_t g_dredPath[MAX_PATH];

static void Diag_Init() {
    wcscpy_s(g_dredPath, g_logPath);                // ...\d3d12_proxy.log -> ...\d3d12_proxy_dred.txt
    size_t pl = wcslen(g_dredPath);
    if (pl > 4 && _wcsicmp(g_dredPath + pl - 4, L".log") == 0) g_dredPath[pl - 4] = 0;
    wcscat_s(g_dredPath, L"_dred.txt");
    g_diag.enable      = GetPrivateProfileIntW(L"Diag", L"Enable",      g_diag.enable,      g_iniPath);
    g_diag.breadcrumbs = GetPrivateProfileIntW(L"Diag", L"Breadcrumbs", g_diag.breadcrumbs, g_iniPath);
    g_diag.pageFault   = GetPrivateProfileIntW(L"Diag", L"PageFault",   g_diag.pageFault,   g_iniPath);
    g_diag.vramLog     = GetPrivateProfileIntW(L"Diag", L"VramLog",     g_diag.vramLog,     g_iniPath);
    g_diag.pollMs      = GetPrivateProfileIntW(L"Diag", L"PollMs",      g_diag.pollMs,      g_iniPath);
    if (g_diag.pollMs < 10) g_diag.pollMs = 10;
    Log("diag: enable=%d breadcrumbs=%d pageFault=%d vramLog=%d pollMs=%d", g_diag.enable, g_diag.breadcrumbs,
        g_diag.pageFault, g_diag.vramLog, g_diag.pollMs);
}

// Must run BEFORE the device is created.
static void Diag_BeforeCreate() {
    if (!g_diag.enable || !g_realMod) return;
    using PFN_GetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    PFN_GetDebugInterface get = (PFN_GetDebugInterface)GetProcAddress(g_realMod, "D3D12GetDebugInterface");
    if (!get) { Log("diag: D3D12GetDebugInterface not found"); return; }
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> s;
    HRESULT hr = get(IID_PPV_ARGS(&s));
    if (FAILED(hr) || !s) { Log("diag: DRED settings unavailable (0x%08lx)", (unsigned long)hr); return; }
    s->SetAutoBreadcrumbsEnablement(g_diag.breadcrumbs ? D3D12_DRED_ENABLEMENT_FORCED_ON
                                                       : D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED);
    s->SetPageFaultEnablement(g_diag.pageFault ? D3D12_DRED_ENABLEMENT_FORCED_ON
                                               : D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED);
    Log("diag: DRED enabled (breadcrumbs=%d pageFault=%d)", g_diag.breadcrumbs, g_diag.pageFault);
}

static const char* Diag_OpName(int op) {
    // Order of D3D12_AUTO_BREADCRUMB_OP (written from memory of the SDK enum; 46 = BEGIN_COMMAND_LIST).
    static const char* n[] = {
        "SETMARKER", "BEGINEVENT", "ENDEVENT", "DRAWINSTANCED", "DRAWINDEXEDINSTANCED", "EXECUTEINDIRECT",
        "DISPATCH", "COPYBUFFERREGION", "COPYTEXTUREREGION", "COPYRESOURCE", "COPYTILES", "RESOLVESUBRESOURCE",
        "CLEARRENDERTARGETVIEW", "CLEARUAV", "CLEARDEPTHSTENCILVIEW", "RESOURCEBARRIER", "EXECUTEBUNDLE",
        "PRESENT", "RESOLVEQUERYDATA", "BEGINSUBMISSION", "ENDSUBMISSION", "DECODEFRAME", "PROCESSFRAMES",
        "ATOMICCOPYBUFFERUINT", "ATOMICCOPYBUFFERUINT64", "RESOLVESUBRESOURCEREGION", "WRITEBUFFERIMMEDIATE",
        "DECODEFRAME1", "SETPROTECTEDRESOURCESESSION", "DECODEFRAME2", "PROCESSFRAMES1", "BUILDRTAS",
        "EMITRTASPOSTBUILDINFO", "COPYRTAS", "DISPATCHRAYS", "INITIALIZEMETACOMMAND", "EXECUTEMETACOMMAND",
        "ESTIMATEMOTION", "RESOLVEMOTIONVECTORHEAP", "SETPIPELINESTATE1", "INITIALIZEEXTENSIONCOMMAND",
        "EXECUTEEXTENSIONCOMMAND", "DISPATCHMESH", "ENCODEFRAME", "RESOLVEENCODEROUTPUTMETADATA", "BARRIER",
        "BEGIN_COMMAND_LIST", "DISPATCHGRAPH", "SETPROGRAM"};
    return (op >= 0 && op < (int)(sizeof n / sizeof n[0])) ? n[op] : "OP?";
}

// One line per command list; consecutive identical ops are run-length compressed.
static void Diag_WriteOps(FILE* f, const D3D12_AUTO_BREADCRUMB_NODE1* n, UINT32 done) {
    if (!n->pCommandHistory) return;
    UINT32 cnt = n->BreadcrumbCount, i = 0;
    fprintf(f, "    ");
    while (i < cnt) {
        int op = (int)n->pCommandHistory[i];
        UINT32 j = i;
        while (j + 1 < cnt && (int)n->pCommandHistory[j + 1] == op && j + 1 != done) j++;
        if (i == done && done < cnt) fprintf(f, "[HERE>] ");
        if (j > i) fprintf(f, "%s x%u ", Diag_OpName(op), (unsigned)(j - i + 1));
        else       fprintf(f, "%s ", Diag_OpName(op));
        i = j + 1;
    }
    fprintf(f, "\n");
}

static void Diag_DumpDred(ID3D12Device* dev) {
    ComPtr<ID3D12DeviceRemovedExtendedData1> d;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d))) || !d) { Log("DRED: interface not available"); return; }

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 ab = {};
    if (SUCCEEDED(d->GetAutoBreadcrumbsOutput1(&ab))) {
        struct QS { const void* q; int total, unfinished, inProgress; };
        std::vector<QS> qs;
        std::vector<FlightDredNode> fnodes;
        FILE* f = _wfopen(g_dredPath, L"w");
        int idx = 0, shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* n = ab.pHeadAutoBreadcrumbNode; n; n = n->pNext, idx++) {
            UINT32 done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;   // ops known complete
            bool unfinished = done < n->BreadcrumbCount;
            bool inProg = unfinished && done > 0;
            QS* s = nullptr;
            for (size_t k = 0; k < qs.size(); k++)
                if (qs[k].q == (const void*)n->pCommandQueue) s = &qs[k];
            if (!s) { qs.push_back(QS{(const void*)n->pCommandQueue, 0, 0, 0}); s = &qs.back(); }
            s->total++;
            if (unfinished) s->unfinished++;
            if (inProg) s->inProgress++;
            {
                uint32_t md = 0;
                if (n->pCommandHistory)
                    for (UINT32 i = 0; i < done && i < n->BreadcrumbCount; i++) {
                        int op = (int)n->pCommandHistory[i];
                        if (op == 0 || op == 1 || op == 2) md++;           // SETMARKER / BEGINEVENT / ENDEVENT
                    }
                fnodes.push_back(FlightDredNode{(const void*)n->pCommandList, (const void*)n->pCommandQueue,
                                                (uint32_t)n->BreadcrumbCount, (uint32_t)done, md, inProg});
            }
            if (f) {
                fprintf(f, "#%d cmdlist=%p queue=%p name='%s' queueName='%s' done=%u/%u%s\n", idx, (void*)n->pCommandList,
                        (void*)n->pCommandQueue, n->pCommandListDebugNameA ? n->pCommandListDebugNameA : "",
                        n->pCommandQueueDebugNameA ? n->pCommandQueueDebugNameA : "", (unsigned)done,
                        (unsigned)n->BreadcrumbCount, inProg ? "  <== IN PROGRESS" : (unfinished ? "  (not started)" : ""));
                Diag_WriteOps(f, n, done);
            }
            if (inProg && shown < 16) {
                shown++;
                Log("DRED: IN PROGRESS #%d cmdlist=%p queue=%p completed %u of %u ops", idx, (void*)n->pCommandList,
                    (void*)n->pCommandQueue, (unsigned)done, (unsigned)n->BreadcrumbCount);
                if (n->pCommandHistory) {
                    UINT32 from = done > 6 ? done - 6 : 0;
                    UINT32 to = done + 6 < n->BreadcrumbCount ? done + 6 : n->BreadcrumbCount - 1;
                    for (UINT32 i = from; i <= to; i++)
                        Log("DRED:   op[%u] = %d %s%s", (unsigned)i, (int)n->pCommandHistory[i],
                            Diag_OpName((int)n->pCommandHistory[i]), i == done ? "   <== first op NOT known complete" : "");
                }
            }
        }
        for (size_t k = 0; k < qs.size(); k++)
            Log("DRED: queue %p: %d lists tracked, %d unfinished, %d in progress", qs[k].q, qs[k].total,
                qs[k].unfinished, qs[k].inProgress);
        if (f) { fclose(f); Log("DRED: full per-list dump written to %ls", g_dredPath); }
        Flight_Report(fnodes);
    } else {
        Log("DRED: no breadcrumb output (breadcrumbs off or not captured)");
    }

    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {};
    if (SUCCEEDED(d->GetPageFaultAllocationOutput1(&pf)) && pf.PageFaultVA) {
        Log("DRED: PAGE FAULT at GPU VA 0x%llx", (unsigned long long)pf.PageFaultVA);
        int k = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1* a = pf.pHeadExistingAllocationNode; a && k < 12; a = a->pNext, k++)
            Log("DRED:   existing alloc type=%d name='%s' obj=%p", (int)a->AllocationType,
                a->ObjectNameA ? a->ObjectNameA : "(unnamed)", (void*)a->pObject);
        k = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1* a = pf.pHeadRecentFreedAllocationNode; a && k < 12; a = a->pNext, k++)
            Log("DRED:   RECENTLY FREED alloc type=%d name='%s' obj=%p", (int)a->AllocationType,
                a->ObjectNameA ? a->ObjectNameA : "(unnamed)", (void*)a->pObject);
    } else {
        Log("DRED: no page fault VA reported");
    }
}

struct DiagVramSample { DWORD tick; UINT64 usage, budget; unsigned pso; };

// Lists modules that are not stock Windows ones (overlays / capture hooks are the interesting ones).
static void Diag_DumpModules() {
    HMODULE mods[1024];
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return;
    int n = (int)(need / sizeof(HMODULE));
    if (n > 1024) n = 1024;
    Log("diag: %d modules loaded; non-Windows ones and nv*/overlay/hook-looking ones follow", n);
    for (int i = 0; i < n; i++) {
        char p[MAX_PATH];
        if (!GetModuleFileNameA(mods[i], p, MAX_PATH)) continue;
        char l[MAX_PATH];
        strcpy_s(l, p);
        _strlwr_s(l);
        const char* base = strrchr(l, '\\');
        base = base ? base + 1 : l;
        bool sys = strstr(l, "\\windows\\") != nullptr;
        if (!sys || strncmp(base, "nv", 2) == 0 || strstr(base, "overlay") || strstr(base, "hook") ||
            strstr(base, "rtss") || strstr(base, "discord") || strstr(base, "steam"))
            Log("diag:   module %s", p);
    }
}

static DWORD WINAPI Diag_Watchdog(LPVOID param) {
    ID3D12Device* dev = (ID3D12Device*)param;      // we own one reference

    ComPtr<IDXGIAdapter3> adapter;
    if (g_diag.vramLog) {
        ComPtr<IDXGIFactory4> f;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && f)
            f->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    }

    gt::Ring gpu;                                   // NVML telemetry (temperature, power, clocks, PCIe), optional
    {
        char an[256] = {};
        DXGI_ADAPTER_DESC ad = {};
        if (adapter && SUCCEEDED(adapter->GetDesc(&ad))) WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, an, sizeof an, nullptr, nullptr);
        gt::Init(an);
    }

    const int N = 600;                              // 600 samples * 500 ms = last 5 minutes
    std::vector<DiagVramSample> ring(N);
    int head = 0, cnt = 0;
    DWORD nextVram = 0, nextAlive = 0, nextStats = GetTickCount() + 30000;
    Log("diag: watchdog started for device %p (vram sampling %s)", (void*)dev, adapter ? "on" : "off");

    for (;;) {
        Sleep((DWORD)g_diag.pollMs);
        DWORD now = GetTickCount();

        HRESULT r = dev->GetDeviceRemovedReason();
        if (r != S_OK) {
            Log("diag: DEVICE REMOVED, reason 0x%08lx (887A0005=REMOVED 887A0006=HUNG 887A0007=RESET 887A0020=DRIVER_INTERNAL_ERROR 887A0001=INVALID_CALL)",
                (unsigned long)r);
            {
                ULONGLONG lastPso = g_psoLastTick.load();
                char since[64] = "never";
                if (lastPso) snprintf(since, sizeof since, "%.2f s before removal was noticed", (double)(GetTickCount64() - lastPso) / 1000.0);
                Log("diag: pipeline creates/loads so far: %u, most recent one %s", g_psoCount.load(), since);
            }
            if (cnt) {
                UINT64 peak = 0, peakBudget = 0;
                for (int i = 0; i < cnt; i++) {
                    const DiagVramSample& s = ring[i];
                    if (s.usage > peak) { peak = s.usage; peakBudget = s.budget; }
                }
                Log("diag: VRAM peak in window %llu MiB (budget then %llu MiB)",
                    (unsigned long long)(peak >> 20), (unsigned long long)(peakBudget >> 20));
                int show = cnt < 40 ? cnt : 40;
                for (int i = show; i >= 1; i -= (show > 12 ? 4 : 1)) {
                    const DiagVramSample& s = ring[(head - i + N) % N];
                    Log("diag: t-%.1fs VRAM %llu/%llu MiB, pipelines created so far %u", (double)(now - s.tick) / 1000.0,
                        (unsigned long long)(s.usage >> 20), (unsigned long long)(s.budget >> 20), s.pso);
                }
                if (cnt > 20) {
                    const DiagVramSample& old = ring[(head - 20 + N) % N];
                    Log("diag: pipelines created in the last ~10 s before removal: %u", g_psoCount.load() - old.pso);
                }
            }
            gpu.Report(now);
            Diag_DumpModules();
            Diag_DumpDred(dev);
            dev->Release();
            return 0;
        }

        if ((int)(now - nextStats) >= 0) {
            nextStats = now + 30000;
            gpu.LogNow("now");
            Flight_LogStats();
        }

        gpu.Poll(now);

        if ((int)(now - nextVram) >= 0) {
            nextVram = now + 500;
            DXGI_QUERY_VIDEO_MEMORY_INFO mi = {};
            if (adapter) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
            ring[head] = {now, mi.CurrentUsage, mi.Budget, g_psoCount.load()};
            head = (head + 1) % N;
            if (cnt < N) cnt++;
        }

        // Exit quietly once the game has released the device (we are the only holder left).
        if ((int)(now - nextAlive) >= 0) {
            nextAlive = now + 1000;
            dev->AddRef();
            ULONG rc = dev->Release();              // count including our own reference
            if (rc <= 1) {
                Log("diag: device %p released by game, watchdog exiting", (void*)dev);
                dev->Release();
                return 0;
            }
        }
    }
}

static void Diag_AfterCreate(IUnknown* unk) {
    if (!g_diag.enable || !unk) return;
    static std::atomic<int> started{0};
    if (started.load() >= 4) return;                // game may create short-lived probe devices
    ID3D12Device* dev = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return;
    // D3D12 hands back the same device object for repeated creation on one adapter: one watchdog per device.
    static SRWLOCK lk = SRWLOCK_INIT;
    static void* seen[8];
    static int nseen = 0;
    bool dup = false;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < nseen; i++) if (seen[i] == (void*)dev) dup = true;
    if (!dup && nseen < 8) seen[nseen++] = (void*)dev;
    ReleaseSRWLockExclusive(&lk);
    if (dup) { dev->Release(); return; }
    started++;
    HANDLE h = CreateThread(nullptr, 0, Diag_Watchdog, dev, 0, nullptr);
    if (h) CloseHandle(h);
    else dev->Release();
}
