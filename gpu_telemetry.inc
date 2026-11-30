// gpu_telemetry.inc - optional GPU telemetry through NVML (nvml.dll ships with the NVIDIA driver; loaded dynamically, no
// headers or import library needed). Sampled once per second by the watchdog; the last 5 minutes are printed when the
// device is removed, and a one-line summary goes into every 30 s stats block.
//
// What it is for: the hang hits whatever heavy pass happens to be running, so besides the work itself we want to know
// whether the card was hot, power-capped, down-clocked, or had PCIe trouble (a replay counter that moves means the link
// had to retransmit packets).
//
// Needs: Log() and <windows.h>. Everything is silent if nvml.dll cannot be loaded.
#pragma once
#include <string>
#include <vector>
#include <algorithm>

namespace gt {

struct Sample {
    DWORD tick = 0;
    unsigned temp = 0, powerMw = 0, limitMw = 0, sm = 0, mem = 0, util = 0, memUtil = 0, fan = 0, gen = 0, width = 0, replay = 0;
    int pstate = -1;
    unsigned long long throttle = 0;
    bool haveTemp = false, havePower = false, haveClocks = false, havePcie = false;
};

typedef int (*FnInit)(void);
typedef int (*FnCount)(unsigned*);
typedef int (*FnHandle)(unsigned, void**);
typedef int (*FnName)(void*, char*, unsigned);
typedef int (*FnU32)(void*, unsigned*);
typedef int (*FnTemp)(void*, int, unsigned*);
typedef int (*FnClock)(void*, int, unsigned*);
struct NvmlUtil { unsigned gpu, memory; };
typedef int (*FnUtil)(void*, NvmlUtil*);
typedef int (*FnPstate)(void*, int*);
typedef int (*FnThrottle)(void*, unsigned long long*);

static struct {
    bool tried = false, ok = false;
    void* dev = nullptr;
    char name[96] = {};
    FnU32 power = nullptr, limit = nullptr, fan = nullptr, gen = nullptr, width = nullptr, replay = nullptr;
    FnTemp temp = nullptr;
    FnClock clock = nullptr;
    FnUtil util = nullptr;
    FnPstate pstate = nullptr;
    FnThrottle throttle = nullptr;
} g;

static std::string Lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return s;
}
static std::string StripVendor(std::string s) {
    s = Lower(s);
    const char* v[] = {"nvidia ", "geforce "};
    for (const char* p : v) { size_t n = strlen(p); if (s.compare(0, n, p) == 0) s.erase(0, n); }
    return s;
}

// Call once (from the watchdog thread). adapterName: DXGI description of the adapter the game uses, to pick the right NVML
// device when there are several; may be empty.
static void Init(const char* adapterName) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;       // first caller only (several watchdogs may start)
    g.tried = true;
    HMODULE m = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) {
        wchar_t path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"ProgramW6432", path, MAX_PATH);
        if (n && n < MAX_PATH - 40) {
            wcscat(path, L"\\NVIDIA Corporation\\NVSMI\\nvml.dll");
            m = LoadLibraryW(path);
        }
    }
    if (!m) { Log("gpu: NVML not available (nvml.dll not found): no GPU telemetry"); return; }
    auto init = (FnInit)GetProcAddress(m, "nvmlInit_v2");
    auto count = (FnCount)GetProcAddress(m, "nvmlDeviceGetCount_v2");
    auto handle = (FnHandle)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
    auto name = (FnName)GetProcAddress(m, "nvmlDeviceGetName");
    if (!init || !count || !handle || !name || init() != 0) { Log("gpu: NVML init failed: no GPU telemetry"); return; }
    unsigned n = 0;
    if (count(&n) != 0 || n == 0) { Log("gpu: NVML reports no devices"); return; }
    unsigned pick = 0;
    std::string want = adapterName ? StripVendor(adapterName) : std::string();
    for (unsigned i = 0; i < n; i++) {
        void* h = nullptr;
        char nm[96] = {};
        if (handle(i, &h) != 0 || name(h, nm, sizeof nm) != 0) continue;
        std::string have = StripVendor(nm);
        if (!want.empty() && (want.find(have) != std::string::npos || have.find(want) != std::string::npos)) { pick = i; break; }
    }
    if (handle(pick, &g.dev) != 0) return;
    name(g.dev, g.name, sizeof g.name);
    g.power = (FnU32)GetProcAddress(m, "nvmlDeviceGetPowerUsage");
    g.limit = (FnU32)GetProcAddress(m, "nvmlDeviceGetEnforcedPowerLimit");
    g.fan = (FnU32)GetProcAddress(m, "nvmlDeviceGetFanSpeed");
    g.gen = (FnU32)GetProcAddress(m, "nvmlDeviceGetCurrPcieLinkGeneration");
    g.width = (FnU32)GetProcAddress(m, "nvmlDeviceGetCurrPcieLinkWidth");
    g.replay = (FnU32)GetProcAddress(m, "nvmlDeviceGetPcieReplayCounter");
    g.temp = (FnTemp)GetProcAddress(m, "nvmlDeviceGetTemperature");
    g.clock = (FnClock)GetProcAddress(m, "nvmlDeviceGetClockInfo");
    g.util = (FnUtil)GetProcAddress(m, "nvmlDeviceGetUtilizationRates");
    g.pstate = (FnPstate)GetProcAddress(m, "nvmlDeviceGetPerformanceState");
    g.throttle = (FnThrottle)GetProcAddress(m, "nvmlDeviceGetCurrentClocksThrottleReasons");
    if (!g.throttle) g.throttle = (FnThrottle)GetProcAddress(m, "nvmlDeviceGetCurrentClocksEventReasons");
    g.ok = true;
    Log("gpu: NVML telemetry on for \"%s\" (device %u of %u)", g.name, pick, n);
}

static bool Take(Sample* s) {
    if (!g.ok) return false;
    *s = Sample();
    s->tick = GetTickCount();
    unsigned v = 0;
    if (g.temp && g.temp(g.dev, 0 /*NVML_TEMPERATURE_GPU*/, &v) == 0) { s->temp = v; s->haveTemp = true; }
    if (g.power && g.power(g.dev, &v) == 0) { s->powerMw = v; s->havePower = true; }
    if (g.limit && g.limit(g.dev, &v) == 0) s->limitMw = v;
    if (g.clock) {
        unsigned a = 0, b = 0;
        if (g.clock(g.dev, 1 /*SM*/, &a) == 0 && g.clock(g.dev, 2 /*MEM*/, &b) == 0) { s->sm = a; s->mem = b; s->haveClocks = true; }
    }
    NvmlUtil u = {};
    if (g.util && g.util(g.dev, &u) == 0) { s->util = u.gpu; s->memUtil = u.memory; }
    if (g.fan && g.fan(g.dev, &v) == 0) s->fan = v;
    if (g.pstate) { int p = -1; if (g.pstate(g.dev, &p) == 0) s->pstate = p; }
    if (g.throttle) { unsigned long long t = 0; if (g.throttle(g.dev, &t) == 0) s->throttle = t; }
    unsigned ge = 0, w = 0;
    if (g.gen && g.width && g.gen(g.dev, &ge) == 0 && g.width(g.dev, &w) == 0) { s->gen = ge; s->width = w; s->havePcie = true; }
    if (g.replay && g.replay(g.dev, &v) == 0) s->replay = v;
    return true;
}

static std::string ThrottleNames(unsigned long long t) {
    static const struct { unsigned long long bit; const char* n; } k[] = {
        {0x1, "idle"}, {0x2, "app-clock-setting"}, {0x4, "SW-power-cap"}, {0x8, "HW-slowdown"}, {0x10, "sync-boost"},
        {0x20, "SW-thermal"}, {0x40, "HW-thermal"}, {0x80, "HW-power-brake"}, {0x100, "display-clock-setting"}};
    std::string r;
    for (const auto& e : k) if (t & e.bit) { if (!r.empty()) r += "+"; r += e.n; }
    return r.empty() ? "none" : r;
}

static std::string Line(const Sample& s) {
    char b[400];
    snprintf(b, sizeof b,
             "temp %uC, power %.0f/%.0f W, SM %u MHz, mem %u MHz, util %u%%/%u%%, fan %u%%, P%d, throttle 0x%llx (%s), PCIe gen%u x%u, replays %u",
             s.temp, s.powerMw / 1000.0, s.limitMw / 1000.0, s.sm, s.mem, s.util, s.memUtil, s.fan, s.pstate, s.throttle,
             ThrottleNames(s.throttle).c_str(), s.gen, s.width, s.replay);
    return b;
}

struct Ring {
    static const int N = 300;                       // 300 samples * 1 s = last 5 minutes
    std::vector<Sample> v = std::vector<Sample>(N);
    int head = 0, cnt = 0;
    DWORD next = 0;

    void Poll(DWORD now) {                          // call from the watchdog loop
        if (!g.ok || (int)(now - next) < 0) return;
        next = now + 1000;
        Sample s;
        if (!Take(&s)) return;
        v[head] = s;
        head = (head + 1) % N;
        if (cnt < N) cnt++;
    }
    void LogNow(const char* what) const {           // one line, e.g. into the 30 s stats block
        if (!cnt) return;
        Log("gpu: %s: %s", what, Line(v[(head - 1 + N) % N]).c_str());
    }
    void Report(DWORD now) const {                  // at device removal
        if (!cnt) { if (g.ok) Log("gpu: no telemetry samples were taken"); return; }
        Log("gpu: telemetry for \"%s\", samples before removal:", g.name);
        int show = cnt < 20 ? cnt : 20;
        for (int i = show; i >= 1; i -= (show > 8 ? 3 : 1)) {
            const Sample& s = v[(head - i + N) % N];
            Log("gpu:   t-%.0fs %s", (double)(now - s.tick) / 1000.0, Line(s).c_str());
        }
        unsigned tMax = 0, pMax = 0, lim = 0, smMin = ~0u, smMax = 0, memMin = ~0u, memMax = 0, genMin = ~0u, wMin = ~0u;
        unsigned long long thr = 0;
        for (int i = 0; i < cnt; i++) {
            const Sample& s = v[(head - 1 - i + N) % N];
            if (s.haveTemp) tMax = std::max(tMax, s.temp);
            if (s.havePower) pMax = std::max(pMax, s.powerMw);
            lim = std::max(lim, s.limitMw);
            if (s.haveClocks && s.util > 20) { smMin = std::min(smMin, s.sm); smMax = std::max(smMax, s.sm); memMin = std::min(memMin, s.mem); memMax = std::max(memMax, s.mem); }
            if (s.havePcie) { genMin = std::min(genMin, s.gen); wMin = std::min(wMin, s.width); }
            thr |= s.throttle;
        }
        const Sample& first = v[(head - cnt + N) % N];
        const Sample& last = v[(head - 1 + N) % N];
        Log("gpu: summary over the last %d s: max temp %uC, max power %.0f W (limit %.0f W), SM clock under load %u-%u MHz, mem clock %u-%u MHz, "
            "throttle reasons seen: %s, lowest PCIe link gen%u x%u, PCIe replay counter %u -> %u",
            cnt, tMax, pMax / 1000.0, lim / 1000.0, smMin == ~0u ? 0 : smMin, smMax, memMin == ~0u ? 0 : memMin, memMax,
            ThrottleNames(thr).c_str(), genMin == ~0u ? 0 : genMin, wMin == ~0u ? 0 : wMin, first.replay, last.replay);
    }
};

}  // namespace gt
