// FrameCounter - minimal in-game stats overlay.
// Done: overlay window, tray icon, settings screen, RAM / CPU / GPU usage,
//       GPU temperature, FPS (ETW, needs admin), CPU temperature (needs the
//       optional PawnIO driver + IntelMSR.bin next to the exe; untested without it).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <evntrace.h>
#include <evntcons.h>
#include "resource.h"

namespace {

// ---------------------------------------------------------------- settings

enum Stat : unsigned {
    kFps     = 1 << 0,
    kRam     = 1 << 1,
    kCpu     = 1 << 2,
    kGpu     = 1 << 3,
    kGpuTemp = 1 << 4,
    kCpuTemp = 1 << 5,
    kVram    = 1 << 6,
};
const int kStatCount = 7;   // checkboxes in the settings screen, one per bit above

enum Corner { kTopLeft, kTopRight, kBottomLeft, kBottomRight };

unsigned g_enabled = kFps | kRam | kCpu | kGpu | kGpuTemp | kCpuTemp | kVram;
Corner   g_corner  = kTopLeft;
bool     g_visible = true;

const int  kFontPt    = 9;     // points
const int  kMarginDip = 8;     // distance from the screen edge
const int  kPadXDip   = 5;     // padding inside the strip
const int  kPadYDip   = 2;
const BYTE kBgAlpha   = 120;   // 0 = text only, 255 = solid black strip
const UINT kPeriodMs    = 1000;  // RAM / CPU / GPU / temperatures
const UINT kFpsPeriodMs = 500;   // FPS, when enabled (faster makes the digits flicker)

const unsigned kAllStats = kFps | kRam | kCpu | kGpu | kGpuTemp | kCpuTemp | kVram;

// Settings live in FrameCounter.ini next to the exe.
wchar_t g_ini[MAX_PATH + 4];

void InitIniPath() {
    DWORD n = GetModuleFileNameW(nullptr, g_ini, MAX_PATH);
    for (DWORD i = n; i > 0; --i) {
        if (g_ini[i - 1] == L'.') { lstrcpyW(g_ini + i, L"ini"); return; }
        if (g_ini[i - 1] == L'\\') break;
    }
    lstrcpyW(g_ini + n, L".ini");
}

void LoadSettings() {
    g_enabled = GetPrivateProfileIntW(L"Overlay", L"Stats", kAllStats, g_ini) & kAllStats;
    UINT c = GetPrivateProfileIntW(L"Overlay", L"Corner", kTopLeft, g_ini);
    g_corner = c <= kBottomRight ? static_cast<Corner>(c) : kTopLeft;
}

void SaveSettings() {
    wchar_t v[16];
    wsprintfW(v, L"%u", g_enabled);
    WritePrivateProfileStringW(L"Overlay", L"Stats", v, g_ini);
    wsprintfW(v, L"%u", static_cast<unsigned>(g_corner));
    WritePrivateProfileStringW(L"Overlay", L"Corner", v, g_ini);
}

// ---------------------------------------------------------------- state

const wchar_t kCtlClass[]     = L"FrameCounterCtl";
const wchar_t kOverlayClass[] = L"FrameCounterOverlay";
const wchar_t kSettingsTitle[] = L"FrameCounter settings";   // must match app.rc
const UINT    WM_TRAY         = WM_APP + 1;
const UINT    WM_RELOAD       = WM_APP + 2;   // settings process -> overlay: ini changed
const UINT    WM_QUITREQ      = WM_APP + 3;   // "FrameCounter.exe /quit" -> overlay: exit
const UINT_PTR kTimerId       = 1;
enum { kCmdToggle = 1, kCmdSettings, kCmdExit };

HWND    g_ctl;              // hidden window: owns the tray icon and the timer
HWND    g_overlay;          // the click-through strip
UINT    g_taskbarCreated;
HDC     g_dc;               // memory DC the strip is drawn into
HBITMAP g_bmp;
DWORD*  g_bits;
int     g_bmpW, g_bmpH;
HFONT   g_font;
UINT    g_fontDpi;
wchar_t g_text[128];
int     g_textLen;

// ---------------------------------------------------------------- sampling

const int kNA = -1;   // value not available: shown as "--"

struct Sample {
    int fps, cpu, cpuTemp, gpu, gpuTemp, ramTenthsGb, vramTenthsGb;
};

// Physical memory in use, in tenths of a GB.
int ReadRam() {
    MEMORYSTATUSEX ms = { sizeof(ms) };
    if (!GlobalMemoryStatusEx(&ms)) return kNA;
    return static_cast<int>(((ms.ullTotalPhys - ms.ullAvailPhys) * 10 + (1ull << 29)) >> 30);
}

// Whole-system CPU usage since the previous call, in percent.
int ReadCpu() {
    static ULONGLONG prevIdle, prevTotal;
    FILETIME fi, fk, fu;
    if (!GetSystemTimes(&fi, &fk, &fu)) return kNA;
    auto u64 = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    ULONGLONG idle = u64(fi), total = u64(fk) + u64(fu);   // kernel time includes idle
    ULONGLONG dIdle = idle - prevIdle, dTotal = total - prevTotal;
    bool first = prevTotal == 0;
    prevIdle = idle; prevTotal = total;
    if (first || !dTotal || dIdle > dTotal) return kNA;
    return static_cast<int>(((dTotal - dIdle) * 100 + dTotal / 2) / dTotal);
}

// GPU usage and temperature come straight from the Windows graphics kernel (the
// data Task Manager shows), so no NVIDIA/AMD/Intel SDK is needed.
const UINT kMaxGpuNodes = 64;
struct Gpu {
    bool          tried, ok;
    D3DKMT_HANDLE adapter;
    LUID          luid;
    UINT          nodes;
    UINT          segments;   // memory segments (dedicated VRAM and shared system memory)
    LONGLONG      prevRun[kMaxGpuNodes];
    LONGLONG      prevQpc, qpf;
} g_gpu;

// Picks the adapter with the most dedicated video memory (the gaming GPU).
bool GpuInit() {
    if (g_gpu.tried) return g_gpu.ok;
    g_gpu.tried = true;

    D3DKMT_ADAPTERINFO infos[16];
    D3DKMT_ENUMADAPTERS2 ea = { 16, infos };
    if (D3DKMTEnumAdapters2(&ea) < 0) return false;

    int best = -1;
    ULONGLONG bestMem = 0;
    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        D3DKMT_SEGMENTSIZEINFO seg = {};
        D3DKMT_QUERYADAPTERINFO q = { infos[i].hAdapter, KMTQAITYPE_GETSEGMENTSIZE, &seg, sizeof(seg) };
        if (D3DKMTQueryAdapterInfo(&q) >= 0 && seg.DedicatedVideoMemorySize > bestMem) {
            bestMem = seg.DedicatedVideoMemorySize;
            best = static_cast<int>(i);
        }
    }
    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        if (static_cast<int>(i) == best) continue;
        D3DKMT_CLOSEADAPTER ca = { infos[i].hAdapter };
        D3DKMTCloseAdapter(&ca);
    }
    if (best < 0) return false;
    g_gpu.adapter = infos[best].hAdapter;
    g_gpu.luid    = infos[best].AdapterLuid;

    D3DKMT_QUERYSTATISTICS qs = {};
    qs.Type        = D3DKMT_QUERYSTATISTICS_ADAPTER;
    qs.AdapterLuid = g_gpu.luid;
    if (D3DKMTQueryStatistics(&qs) >= 0) {
        g_gpu.nodes    = qs.QueryResult.AdapterInformation.NodeCount;
        g_gpu.segments = qs.QueryResult.AdapterInformation.NbSegments;
    }
    if (g_gpu.nodes > kMaxGpuNodes) g_gpu.nodes = kMaxGpuNodes;

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_gpu.qpf = f.QuadPart;
    return g_gpu.ok = true;
}

// Busiest GPU engine since the previous call, in percent (3D while gaming).
int ReadGpu() {
    if (!GpuInit() || !g_gpu.nodes) return kNA;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG maxDelta = 0;
    for (UINT n = 0; n < g_gpu.nodes; ++n) {
        D3DKMT_QUERYSTATISTICS qs = {};
        qs.Type             = D3DKMT_QUERYSTATISTICS_NODE;
        qs.AdapterLuid      = g_gpu.luid;
        qs.QueryNode.NodeId = n;
        if (D3DKMTQueryStatistics(&qs) < 0) continue;
        LONGLONG run = qs.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
        LONGLONG d = run - g_gpu.prevRun[n];
        g_gpu.prevRun[n] = run;
        if (d > maxDelta) maxDelta = d;
    }
    LONGLONG prev = g_gpu.prevQpc;
    g_gpu.prevQpc = now.QuadPart;
    if (!prev) return kNA;
    LONGLONG elapsed = (now.QuadPart - prev) * 10000000 / g_gpu.qpf;   // 100 ns units, like RunningTime
    if (elapsed <= 0) return kNA;
    LONGLONG pct = (maxDelta * 100 + elapsed / 2) / elapsed;
    return pct > 100 ? 100 : static_cast<int>(pct);
}

// Dedicated video memory in use by all programs, in tenths of a GB
// (Task Manager's "Dedicated GPU memory").
int ReadVram() {
    if (!GpuInit() || !g_gpu.segments) return kNA;
    ULONGLONG used = 0;
    bool any = false;
    for (UINT i = 0; i < g_gpu.segments; ++i) {
        D3DKMT_QUERYSTATISTICS qs = {};
        qs.Type                   = D3DKMT_QUERYSTATISTICS_SEGMENT;
        qs.AdapterLuid            = g_gpu.luid;
        qs.QuerySegment.SegmentId = i;
        if (D3DKMTQueryStatistics(&qs) < 0) continue;
        const auto& seg = qs.QueryResult.SegmentInformation;
        if (seg.Aperture) continue;   // shared system memory, not VRAM
        used += seg.BytesResident;
        any = true;
    }
    if (!any) return kNA;
    return static_cast<int>((used * 10 + (1ull << 29)) >> 30);
}

// GPU temperature in degrees Celsius.
int ReadGpuTemp() {
    if (!GpuInit()) return kNA;
    D3DKMT_ADAPTER_PERFDATA pd = {};
    D3DKMT_QUERYADAPTERINFO q = { g_gpu.adapter, KMTQAITYPE_ADAPTERPERFDATA, &pd, sizeof(pd) };
    if (D3DKMTQueryAdapterInfo(&q) < 0 || !pd.Temperature) return kNA;
    return static_cast<int>((pd.Temperature + 5) / 10);   // reported in tenths of a degree
}

// ---------------------------------------------------------------- FPS (ETW)
//
// Windows logs an event every time a program presents a frame. We subscribe to
// just those events (the PresentMon technique) and count the ones coming from
// the foreground program. Nothing is injected into the game. Needs admin rights.

const GUID kDxgi    = { 0xCA11C036, 0x0102, 0x4A2D, { 0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9 } };
const GUID kD3d9    = { 0x783ACA0A, 0x790E, 0x4D7F, { 0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9 } };
const GUID kDxgKrnl = { 0x802EC45A, 0x1E99, 0x4B83, { 0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D } };
const USHORT kDxgiPresentStart = 42;    // DirectX 10/11/12 Present()
const USHORT kD3d9PresentStart = 1;     // DirectX 9 Present()
const USHORT kKrnlPresentInfo  = 184;   // kernel present: also covers Vulkan / OpenGL
const wchar_t kSession[] = L"FrameCounterFps";

struct PresentSrc {
    LONG     count;            // presents after baseTs
    LONGLONG baseTs, lastTs;   // QPC ticks
};

struct Fps {
    bool        running;
    TRACEHANDLE session, trace;
    HANDLE      thread;
    SRWLOCK     lock;
    DWORD       pid;        // foreground process being counted
    PresentSrc  api, krnl;  // DirectX API presents / kernel presents
    bool        apiSeen;    // this process presents through DirectX: prefer that count
    int         last, emptyTicks;
    LONGLONG    qpf;
    LONG        allApi, allKrnl;   // every process; only used by the debug log
} g_fps;

HANDLE g_mutex;
bool   g_elevationAsked;
bool   g_debugLog;

void WINAPI OnEtwEvent(PEVENT_RECORD e) {
    const EVENT_HEADER& h = e->EventHeader;
    USHORT id = h.EventDescriptor.Id;
    PresentSrc* s;
    if (id == kKrnlPresentInfo && h.ProviderId.Data1 == kDxgKrnl.Data1) { s = &g_fps.krnl; ++g_fps.allKrnl; }
    else if ((id == kDxgiPresentStart && h.ProviderId.Data1 == kDxgi.Data1) ||
             (id == kD3d9PresentStart && h.ProviderId.Data1 == kD3d9.Data1)) { s = &g_fps.api; ++g_fps.allApi; }
    else return;
    if (h.ProcessId != g_fps.pid) return;

    AcquireSRWLockExclusive(&g_fps.lock);
    if (h.ProcessId == g_fps.pid) {
        if (!s->baseTs) s->baseTs = h.TimeStamp.QuadPart;
        else ++s->count;
        s->lastTs = h.TimeStamp.QuadPart;
    }
    ReleaseSRWLockExclusive(&g_fps.lock);
}

DWORD WINAPI FpsThread(void*) {
    ProcessTrace(&g_fps.trace, 1, nullptr, nullptr);   // blocks until the session stops
    return 0;
}

struct SessionProps {
    EVENT_TRACE_PROPERTIES p;
    wchar_t name[64];
};

void InitSessionProps(SessionProps& sp) {
    ZeroMemory(&sp, sizeof(sp));
    sp.p.Wnode.BufferSize = sizeof(sp);
    sp.p.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
}

// Enables one provider, asking ETW to deliver only the single event we count.
void EnableProvider(const GUID& provider, ULONGLONG keyword, USHORT eventId) {
    EVENT_FILTER_EVENT_ID ids = {};
    ids.FilterIn  = TRUE;
    ids.Count     = 1;
    ids.Events[0] = eventId;
    EVENT_FILTER_DESCRIPTOR fd = {};
    fd.Ptr  = reinterpret_cast<ULONGLONG>(&ids);
    fd.Size = sizeof(ids);
    fd.Type = EVENT_FILTER_TYPE_EVENT_ID;
    ENABLE_TRACE_PARAMETERS params = {};
    params.Version          = ENABLE_TRACE_PARAMETERS_VERSION_2;
    params.EnableFilterDesc = &fd;
    params.FilterDescCount  = 1;
    if (EnableTraceEx2(g_fps.session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                       TRACE_LEVEL_INFORMATION, keyword, 0, 0, &params) != ERROR_SUCCESS) {
        // Filter not supported: fall back to the keyword only (the callback checks ids anyway).
        EnableTraceEx2(g_fps.session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                       TRACE_LEVEL_INFORMATION, keyword, 0, 0, nullptr);
    }
}

void StopSession() {
    SessionProps sp;
    InitSessionProps(sp);
    ControlTraceW(0, kSession, &sp.p, EVENT_TRACE_CONTROL_STOP);
}

bool FpsStart() {
    if (g_fps.running) return true;
    StopSession();   // a session left behind by a copy that was killed

    SessionProps sp;
    InitSessionProps(sp);
    sp.p.Wnode.Flags         = WNODE_FLAG_TRACED_GUID;
    sp.p.Wnode.ClientContext = 1;   // QPC timestamps
    sp.p.LogFileMode         = EVENT_TRACE_REAL_TIME_MODE | 0x10;   // 0x10 = EVENT_TRACE_USE_MS_FLUSH_TIMER
    sp.p.BufferSize          = 16;  // KB
    sp.p.MinimumBuffers      = 2;
    sp.p.MaximumBuffers      = 8;
    sp.p.FlushTimer          = 200; // ms: events reach us in batches this often
    if (StartTraceW(&g_fps.session, kSession, &sp.p) != ERROR_SUCCESS) return false;

    EnableProvider(kDxgi,    0x2,       kDxgiPresentStart);
    EnableProvider(kD3d9,    0x2,       kD3d9PresentStart);
    EnableProvider(kDxgKrnl, 0x8000000, kKrnlPresentInfo);

    EVENT_TRACE_LOGFILEW lf = {};
    lf.LoggerName          = const_cast<LPWSTR>(kSession);
    lf.ProcessTraceMode    = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                             PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    lf.EventRecordCallback = OnEtwEvent;
    g_fps.trace = OpenTraceW(&lf);
    if (g_fps.trace == INVALID_PROCESSTRACE_HANDLE) { StopSession(); return false; }

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_fps.qpf  = f.QuadPart;
    g_fps.pid  = 0;
    g_fps.last = kNA;
    g_fps.thread = CreateThread(nullptr, 64 * 1024, FpsThread, nullptr, 0, nullptr);
    if (!g_fps.thread) { CloseTrace(g_fps.trace); StopSession(); return false; }
    return g_fps.running = true;
}

void LogLine(const char* line, DWORD len) {
    wchar_t path[MAX_PATH + 4];
    lstrcpyW(path, g_ini);
    lstrcpyW(path + lstrlenW(path) - 3, L"log");
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, line, len, &len, nullptr);
    CloseHandle(f);
}

void LogStep(const char* what, DWORD code) {
    if (!g_debugLog) return;
    char line[96];
    LogLine(line, wsprintfA(line, "%s rc=%lu\r\n", what, code));
}

void FpsStop() {
    if (!g_fps.running) return;
    g_fps.running = false;
    LogStep("stop: begin", 0);
    LogStep("stop: CloseTrace", CloseTrace(g_fps.trace));
    SessionProps sp;
    InitSessionProps(sp);
    LogStep("stop: ControlTrace", ControlTraceW(0, kSession, &sp.p, EVENT_TRACE_CONTROL_STOP));
    LogStep("stop: thread wait", WaitForSingleObject(g_fps.thread, 3000));
    CloseHandle(g_fps.thread);
    g_fps.thread = nullptr;
}

void DebugLog(DWORD pid, LONG api, LONG krnl, int fps) {
    char line[160];
    DWORD n = wsprintfA(line, "pid=%lu api=%ld krnl=%ld fps=%d all_api=%ld all_krnl=%ld\r\n",
                        pid, api, krnl, fps, g_fps.allApi, g_fps.allKrnl);
    g_fps.allApi = g_fps.allKrnl = 0;
    LogLine(line, n);
}

// Average frame rate of the foreground program since the previous call.
int ReadFps() {
    if (!g_fps.running) return kNA;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);

    AcquireSRWLockExclusive(&g_fps.lock);
    int fps = kNA;
    LONG dbgApi = g_fps.api.count, dbgKrnl = g_fps.krnl.count;
    if (pid != g_fps.pid) {             // focus moved to another program: start over
        g_fps.pid = pid;
        g_fps.api = {}; g_fps.krnl = {};
        g_fps.apiSeen = false;
        g_fps.last = kNA; g_fps.emptyTicks = 0;
    } else {
        if (g_fps.api.count) g_fps.apiSeen = true;
        PresentSrc& s     = g_fps.apiSeen ? g_fps.api  : g_fps.krnl;
        PresentSrc& other = g_fps.apiSeen ? g_fps.krnl : g_fps.api;
        if (s.count > 0 && s.lastTs > s.baseTs) {
            LONGLONG span = s.lastTs - s.baseTs;
            fps = static_cast<int>((s.count * g_fps.qpf + span / 2) / span);
            s.baseTs = s.lastTs; s.count = 0;
            g_fps.last = fps; g_fps.emptyTicks = 0;
        } else if (++g_fps.emptyTicks <= 3) {
            fps = g_fps.last;           // events arrive in batches: ride out an empty tick
        } else {
            g_fps.last = kNA; s = {};   // nothing is being presented
        }
        other.baseTs = other.lastTs; other.count = 0;
    }
    ReleaseSRWLockExclusive(&g_fps.lock);

    if (g_debugLog) DebugLog(pid, dbgApi, dbgKrnl, fps);
    return fps;
}

bool IsElevated() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n;
    GetTokenInformation(token, TokenElevation, &e, sizeof(e), &n);
    CloseHandle(token);
    return e.TokenIsElevated != 0;
}

// Starts a new copy of the overlay as administrator (shows the Windows UAC prompt).
bool RelaunchElevated() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); g_mutex = nullptr; }   // let the new copy be "the overlay"
    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask  = SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = path;
    sei.nShow  = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei)) return true;
    g_mutex = CreateMutexW(nullptr, TRUE, L"FrameCounter.SingleInstance");   // declined: carry on without FPS
    return false;
}

// Brings FPS capture in line with the settings. Returns false if this copy
// handed over to an elevated one and must exit.
bool SyncFps() {
    if (!(g_enabled & kFps)) {
        FpsStop();
        g_elevationAsked = false;
        return true;
    }
    if (g_fps.running) return true;
    if (IsElevated()) { FpsStart(); return true; }
    if (g_elevationAsked) return true;   // declined once: FPS stays "--" until re-ticked
    g_elevationAsked = true;
    return !RelaunchElevated();
}

// ---------------------------------------------------------------- CPU temperature (PawnIO)
//
// Windows has no API for the CPU's own temperature sensor; it lives in CPU
// registers (MSRs) that only a kernel driver can read. If the optional PawnIO
// driver is installed, and its signed IntelMSR.bin module sits next to this exe,
// we ask it for two registers. Otherwise the stat shows "--". Intel only.

const DWORD kPawnDeviceType = 41394;
const DWORD kPawnLoadBinary = (kPawnDeviceType << 16) | (0x821 << 2);   // CTL_CODE(.., METHOD_BUFFERED, FILE_ANY_ACCESS)
const DWORD kPawnExecuteFn  = (kPawnDeviceType << 16) | (0x841 << 2);
const DWORD kMsrTemperatureTarget = 0x1A2;   // bits 23:16 = TjMax, the throttle temperature
const DWORD kMsrPackageThermal    = 0x1B1;   // bits 22:16 = degrees below TjMax, whole package
const DWORD kMsrCoreThermal       = 0x19C;   // same, current core only

struct CpuTemp {
    bool   tried, ok;
    HANDLE dev;
    int    tjMax;
} g_cpuTemp;

bool PawnReadMsr(DWORD msr, ULONGLONG& value) {
    struct { char name[32]; ULONGLONG msr; } req = {};
    lstrcpyA(req.name, "ioctl_read_msr");
    req.msr = msr;
    ULONGLONG out = 0;
    DWORD n = 0;
    if (!DeviceIoControl(g_cpuTemp.dev, kPawnExecuteFn, &req, sizeof(req), &out, sizeof(out), &n, nullptr) ||
        n < sizeof(out))
        return false;
    value = out;
    return true;
}

bool CpuTempInit() {
    if (g_cpuTemp.tried) return g_cpuTemp.ok;
    g_cpuTemp.tried = true;

    HANDLE dev = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    LogStep("cputemp: open driver (0 = ok)", dev == INVALID_HANDLE_VALUE ? GetLastError() : 0);
    if (dev == INVALID_HANDLE_VALUE) return false;   // PawnIO not installed, or we are not admin

    // The module is a small signed blob the driver verifies before running it.
    wchar_t path[MAX_PATH + 16];
    lstrcpyW(path, g_ini);
    int slash = lstrlenW(path);
    while (slash > 0 && path[slash - 1] != L'\\') --slash;
    lstrcpyW(path + slash, L"IntelMSR.bin");
    bool loaded = false;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    LogStep("cputemp: open IntelMSR.bin (0 = ok)", f == INVALID_HANDLE_VALUE ? GetLastError() : 0);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD size = GetFileSize(f, nullptr), got = 0, n = 0;
        if (size && size <= 1024 * 1024) {
            void* blob = HeapAlloc(GetProcessHeap(), 0, size);
            if (blob && ReadFile(f, blob, size, &got, nullptr) && got == size) {
                loaded = DeviceIoControl(dev, kPawnLoadBinary, blob, size, nullptr, 0, &n, nullptr) != 0;
                LogStep("cputemp: load module (0 = ok)", loaded ? 0 : GetLastError());
            }
            if (blob) HeapFree(GetProcessHeap(), 0, blob);
        }
        CloseHandle(f);
    }
    if (!loaded) { CloseHandle(dev); return false; }

    g_cpuTemp.dev = dev;
    ULONGLONG v = 0;
    g_cpuTemp.tjMax = PawnReadMsr(kMsrTemperatureTarget, v) ? static_cast<int>((v >> 16) & 0xFF) : 0;
    LogStep("cputemp: TjMax", g_cpuTemp.tjMax);
    if (g_cpuTemp.tjMax < 50 || g_cpuTemp.tjMax > 130) g_cpuTemp.tjMax = 100;   // implausible: Intel's usual value
    return g_cpuTemp.ok = true;
}

// CPU package temperature in degrees Celsius.
int ReadCpuTemp() {
    if (!CpuTempInit()) return kNA;
    ULONGLONG v = 0;
    if (!PawnReadMsr(kMsrPackageThermal, v) && !PawnReadMsr(kMsrCoreThermal, v)) return kNA;
    return g_cpuTemp.tjMax - static_cast<int>((v >> 16) & 0x7F);
}

// A stat that is not enabled is never read. FPS is read on every tick; the
// rest only on "slow" ticks (once per kPeriodMs) and keep their value in between.
void ReadSample(Sample& s, bool slow) {
    s.fps         = (g_enabled & kFps)     ? ReadFps()     : kNA;
    if (!slow) return;
    s.cpuTemp     = (g_enabled & kCpuTemp) ? ReadCpuTemp() : kNA;
    s.vramTenthsGb = (g_enabled & kVram)   ? ReadVram()    : kNA;
    s.ramTenthsGb = (g_enabled & kRam)     ? ReadRam()     : kNA;
    s.cpu         = (g_enabled & kCpu)     ? ReadCpu()     : kNA;
    s.gpu         = (g_enabled & kGpu)     ? ReadGpu()     : kNA;
    s.gpuTemp     = (g_enabled & kGpuTemp) ? ReadGpuTemp() : kNA;
}

// Builds e.g. "144 FPS  CPU 32% 61°  GPU 87% 70°  RAM 11.2G" from the enabled stats.
int FormatText(const Sample& s, wchar_t* out) {
    int n = 0;
    auto sep = [&] { if (n) n += wsprintfW(out + n, L"  "); };
    auto put = [&](const wchar_t* pre, int v, const wchar_t* suf) {
        n += v < 0 ? wsprintfW(out + n, L"%s--%s", pre, suf)
                   : wsprintfW(out + n, L"%s%d%s", pre, v, suf);
    };

    if (g_enabled & kFps) put(L"", s.fps, L" FPS");
    if (g_enabled & (kCpu | kCpuTemp)) {
        sep();
        n += wsprintfW(out + n, L"CPU");
        if (g_enabled & kCpu)     put(L" ", s.cpu, L"%");
        if (g_enabled & kCpuTemp) put(L" ", s.cpuTemp, L"\x00B0");
    }
    if (g_enabled & (kGpu | kGpuTemp)) {
        sep();
        n += wsprintfW(out + n, L"GPU");
        if (g_enabled & kGpu)     put(L" ", s.gpu, L"%");
        if (g_enabled & kGpuTemp) put(L" ", s.gpuTemp, L"\x00B0");
    }
    if (g_enabled & kVram) {
        sep();
        if (s.vramTenthsGb < 0) n += wsprintfW(out + n, L"VRAM --");
        else n += wsprintfW(out + n, L"VRAM %d.%dG", s.vramTenthsGb / 10, s.vramTenthsGb % 10);
    }
    if (g_enabled & kRam) {
        sep();
        if (s.ramTenthsGb < 0) n += wsprintfW(out + n, L"RAM --");
        else n += wsprintfW(out + n, L"RAM %d.%dG", s.ramTenthsGb / 10, s.ramTenthsGb % 10);
    }
    out[n] = 0;
    return n;
}

// ---------------------------------------------------------------- rendering

bool EnsureBitmap(int w, int h) {
    if (g_bmp && w == g_bmpW && h == g_bmpH) return true;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;   // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return false;
    SelectObject(g_dc, bmp);
    if (g_bmp) DeleteObject(g_bmp);
    g_bmp = bmp; g_bits = static_cast<DWORD*>(bits); g_bmpW = w; g_bmpH = h;
    return true;
}

void EnsureFont(UINT dpi) {
    if (g_font && dpi == g_fontDpi) return;
    HFONT f = CreateFontW(-MulDiv(kFontPt, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY,   // greyscale AA: coverage doubles as alpha
                          FIXED_PITCH | FF_MODERN, L"Consolas");
    if (!f) return;
    SelectObject(g_dc, f);
    if (g_font) DeleteObject(g_font);
    g_font = f; g_fontDpi = dpi;
}

// Draws g_text into the strip and pushes it to the screen. No WM_PAINT involved.
void Render() {
    if (!g_visible) return;
    if (!g_textLen) { ShowWindow(g_overlay, SW_HIDE); return; }

    UINT dpi = GetDpiForWindow(g_overlay);
    EnsureFont(dpi);
    auto dip = [dpi](int v) { return MulDiv(v, dpi, 96); };

    SIZE ext;
    GetTextExtentPoint32W(g_dc, g_text, g_textLen, &ext);
    int w = ext.cx + 2 * dip(kPadXDip);
    int h = ext.cy + 2 * dip(kPadYDip);
    if (!EnsureBitmap(w, h)) return;

    // White text on black; the red channel is then the glyph coverage (0..255).
    RECT rc = { 0, 0, w, h };
    FillRect(g_dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    SetBkMode(g_dc, TRANSPARENT);
    SetTextColor(g_dc, RGB(255, 255, 255));
    TextOutW(g_dc, dip(kPadXDip), dip(kPadYDip), g_text, g_textLen);
    GdiFlush();

    // Convert to premultiplied ARGB: translucent black strip, opaque white glyphs.
    for (int i = 0, n = w * h; i < n; ++i) {
        DWORD c = g_bits[i] & 0xFF;
        DWORD a = kBgAlpha + (255 - kBgAlpha) * c / 255;
        g_bits[i] = (a << 24) | (c << 16) | (c << 8) | c;
    }

    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(g_overlay, MONITOR_DEFAULTTOPRIMARY), &mi);
    int m = dip(kMarginDip);
    bool right  = g_corner == kTopRight || g_corner == kBottomRight;
    bool bottom = g_corner == kBottomLeft || g_corner == kBottomRight;
    POINT pos = { right  ? mi.rcMonitor.right - m - w  : mi.rcMonitor.left + m,
                  bottom ? mi.rcMonitor.bottom - m - h : mi.rcMonitor.top + m };
    SIZE  size = { w, h };
    POINT src  = { 0, 0 };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_overlay, nullptr, &pos, &size, g_dc, &src, 0, &bf, ULW_ALPHA);

    if (!IsWindowVisible(g_overlay)) ShowWindow(g_overlay, SW_SHOWNOACTIVATE);
}

UINT TickPeriod() { return (g_enabled & kFps) ? kFpsPeriodMs : kPeriodMs; }

void Tick(bool force) {
    static Sample s = { kNA, kNA, kNA, kNA, kNA, kNA, kNA };
    static UINT sinceSlow = kPeriodMs;   // first tick reads everything
    sinceSlow += TickPeriod();
    bool slow = sinceSlow >= kPeriodMs;
    if (slow) sinceSlow = 0;
    ReadSample(s, slow);
    wchar_t text[128];
    int len = FormatText(s, text);
    if (force || len != g_textLen || lstrcmpW(text, g_text) != 0) {
        lstrcpyW(g_text, text);
        g_textLen = len;
        Render();
    }
    // Games re-assert their own z-order; keep the strip above them.
    SetWindowPos(g_overlay, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
}

void SetVisible(bool on) {
    g_visible = on;
    if (on) {
        SetTimer(g_ctl, kTimerId, TickPeriod(), nullptr);
        Tick(true);
    } else {
        KillTimer(g_ctl, kTimerId);   // hidden = no wake-ups at all
        ShowWindow(g_overlay, SW_HIDE);
    }
}

// ---------------------------------------------------------------- tray

void AddTrayIcon() {
    NOTIFYICONDATAW nid = { sizeof(nid) };
    nid.hWnd             = g_ctl;
    nid.uID              = 1;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon            = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP),
                               IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    lstrcpyW(nid.szTip, L"FrameCounter");
    Shell_NotifyIconW(NIM_ADD, &nid);
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW nid = { sizeof(nid) };
    nid.hWnd = g_ctl;
    nid.uID  = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// The settings screen runs as a second, short-lived copy of this exe, so the
// overlay process never loads any dialog code and the screen costs nothing once closed.
void OpenSettings() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return;
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    if (CreateProcessW(path, nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kCmdSettings, L"Settings...");
    AppendMenuW(menu, MF_STRING | (g_visible ? MF_CHECKED : 0), kCmdToggle, L"Show overlay");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_ctl);   // so the menu closes when clicking elsewhere
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_ctl, nullptr);
    PostMessageW(g_ctl, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK CtlProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        Tick(false);
        return 0;
    case WM_TRAY:
        if (lp == WM_RBUTTONUP) ShowTrayMenu();
        else if (lp == WM_LBUTTONDBLCLK) OpenSettings();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == kCmdToggle) SetVisible(!g_visible);
        else if (LOWORD(wp) == kCmdSettings) OpenSettings();
        else if (LOWORD(wp) == kCmdExit) DestroyWindow(hwnd);
        return 0;
    case WM_RELOAD:
        LoadSettings();
        if (!g_cpuTemp.ok) g_cpuTemp.tried = false;   // PawnIO may have been installed since: look again
        if (!SyncFps()) { DestroyWindow(hwnd); return 0; }   // an elevated copy takes over
        if (g_visible) { SetTimer(hwnd, kTimerId, TickPeriod(), nullptr); Tick(true); }
        return 0;
    case WM_QUITREQ:
        DestroyWindow(hwnd);
        return 0;
    case WM_DISPLAYCHANGE:   // resolution changed: reposition
        if (g_visible) Tick(true);
        return 0;
    case WM_DESTROY:
        LogStep("destroy: begin", 0);
        FpsStop();
        RemoveTrayIcon();
        LogStep("destroy: tray removed", 0);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_taskbarCreated && g_taskbarCreated) {   // Explorer restarted
        AddTrayIcon();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------- settings screen

// Every change is saved and applied to the running overlay immediately.
INT_PTR CALLBACK SettingsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
    case WM_INITDIALOG: {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        SendMessageW(dlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP),
            IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED)));
        SendMessageW(dlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP),
            IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED)));
        for (int i = 0; i < kStatCount; ++i)
            CheckDlgButton(dlg, IDC_STAT0 + i, (g_enabled >> i) & 1 ? BST_CHECKED : BST_UNCHECKED);
        HWND combo = GetDlgItem(dlg, IDC_CORNER);
        static const wchar_t* const names[] = { L"Top left", L"Top right", L"Bottom left", L"Bottom right" };
        for (const wchar_t* name : names)
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
        SendMessageW(combo, CB_SETCURSEL, g_corner, 0);
        return TRUE;
    }
    case WM_COMMAND: {
        UINT id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDOK || id == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        bool stat   = id >= IDC_STAT0 && id < IDC_STAT0 + kStatCount && code == BN_CLICKED;
        bool corner = id == IDC_CORNER && code == CBN_SELCHANGE;
        if (!stat && !corner) return FALSE;
        unsigned mask = 0;
        for (int i = 0; i < kStatCount; ++i)
            if (IsDlgButtonChecked(dlg, IDC_STAT0 + i) == BST_CHECKED) mask |= 1u << i;
        g_enabled = mask;
        LRESULT sel = SendDlgItemMessageW(dlg, IDC_CORNER, CB_GETCURSEL, 0, 0);
        if (sel >= kTopLeft && sel <= kBottomRight) g_corner = static_cast<Corner>(sel);
        SaveSettings();
        if (HWND ctl = FindWindowW(kCtlClass, nullptr)) PostMessageW(ctl, WM_RELOAD, 0, 0);
        return TRUE;
    }
    }
    return FALSE;
}

int RunSettings(HINSTANCE inst) {
    if (HWND open = FindWindowW(L"#32770", kSettingsTitle)) {   // already open: just focus it
        if (IsIconic(open)) ShowWindow(open, SW_RESTORE);
        SetForegroundWindow(open);
        return 0;
    }
    DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_SETTINGS), nullptr, SettingsProc, 0);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    // "FrameCounter.exe /quit": close the running overlay (works even if it is elevated).
    InitIniPath();
    g_debugLog = GetPrivateProfileIntW(L"Debug", L"Log", 0, g_ini) != 0;
    wchar_t arg[16];
    lstrcpynW(arg, cmdLine, 16);
    for (int i = lstrlenW(arg); i > 0 && arg[i - 1] == L' '; --i) arg[i - 1] = 0;   // launchers may pad with spaces
    if (lstrcmpiW(arg, L"/quit") == 0) {
        HWND ctl = FindWindowW(kCtlClass, nullptr);
        LogStep("quit: ctl found", ctl != nullptr);
        if (ctl) {
            BOOL ok = PostMessageW(ctl, WM_QUITREQ, 0, 0);
            LogStep("quit: posted (0 = ok)", ok ? 0 : GetLastError());
            // Wait until the overlay process is really gone (its mutex disappears), so
            // the caller (e.g. build.bat) can replace the exe straight away.
            for (int i = 0; i < 100; ++i) {
                HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"FrameCounter.SingleInstance");
                if (m) CloseHandle(m);
                else if (GetLastError() == ERROR_FILE_NOT_FOUND) break;
                Sleep(100);
            }
        }
        return 0;
    }

    LoadSettings();

    // First copy is the overlay; starting the exe again opens the settings screen.
    // (Access denied = the overlay is running elevated and this copy is not.)
    g_mutex = CreateMutexW(nullptr, TRUE, L"FrameCounter.SingleInstance");
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_ACCESS_DENIED) return RunSettings(inst);

    InitializeSRWLock(&g_fps.lock);
    if (!SyncFps()) return 0;   // FPS needs admin: an elevated copy was started instead

    WNDCLASSW wc = {};
    wc.hInstance     = inst;
    wc.lpfnWndProc   = CtlProc;
    wc.lpszClassName = kCtlClass;
    RegisterClassW(&wc);
    wc.lpfnWndProc   = DefWindowProcW;
    wc.lpszClassName = kOverlayClass;
    RegisterClassW(&wc);

    g_ctl = CreateWindowExW(0, kCtlClass, L"FrameCounter", WS_OVERLAPPED,
                            0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_overlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kOverlayClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_ctl || !g_overlay) return 1;

    g_dc = CreateCompatibleDC(nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // When elevated, still accept these from non-elevated senders (settings screen, Explorer).
    ChangeWindowMessageFilterEx(g_ctl, WM_RELOAD, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_ctl, WM_QUITREQ, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_ctl, g_taskbarCreated, MSGFLT_ALLOW, nullptr);
    AddTrayIcon();
    SetVisible(true);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    LogStep("exit: loop ended", 0);
    return 0;
}
