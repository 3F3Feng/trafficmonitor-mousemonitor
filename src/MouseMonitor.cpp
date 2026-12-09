// MouseMonitor - TrafficMonitor plugin for SteelSeries Aerox 5 Wireless
// Items: battery percentage (with charging flag) + current DPI
// Plain Win32 + the TrafficMonitor plugin interface. No MFC, no exceptions.
#include "PluginInterface.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cmath>
#include <dwrite.h>
#include <gdiplus.h>
#include <winhttp.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <stdio.h>
#include <string>
#include <vector>

#include "dpi_table.inc"


// ---------------------------------------------------------------- logging ---
static CRITICAL_SECTION g_logCs;
static wchar_t g_logPath[MAX_PATH] = L"";
static bool g_logReady = false;
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static HMODULE g_hInst = NULL;   // set in DllMain

static HANDLE OpenLogAt(const wchar_t* dir)
{
    wchar_t path[MAX_PATH] = L"";
    if (dir && *dir) {
        wcsncpy(path, dir, MAX_PATH - 1);
        size_t n = wcslen(path);
        if (n && path[n - 1] != L'\\' && n + 1 < MAX_PATH) { path[n] = L'\\'; path[n + 1] = 0; }
    }
    wcsncat(path, L"MouseMonitor.log", MAX_PATH - wcslen(path) - 1);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) wcsncpy(g_logPath, path, MAX_PATH - 1);
    return h;
}

static void LogOpen()
{
    if (g_logReady) return;
    wchar_t mod[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(g_hInst, mod, MAX_PATH);
    wchar_t* slash = NULL;
    if (n > 0) slash = wcsrchr(mod, L'\\');
    if (slash) *(slash + 1) = 0; else mod[0] = 0;
    g_logFile = OpenLogAt(mod);
    if (g_logFile == INVALID_HANDLE_VALUE) {
        wchar_t tmp[MAX_PATH] = L"";
        if (GetTempPathW(MAX_PATH, tmp) > 0) g_logFile = OpenLogAt(tmp);
    }
    LARGE_INTEGER sz{};
    if (g_logFile != INVALID_HANDLE_VALUE && GetFileSizeEx(g_logFile, &sz) && sz.QuadPart > 512 * 1024) {
        SetFilePointer(g_logFile, 0, NULL, FILE_BEGIN);
        SetEndOfFile(g_logFile);
    }
    if (g_logFile != INVALID_HANDLE_VALUE) SetFilePointer(g_logFile, 0, NULL, FILE_END);
    g_logReady = true;
}

static void LogW(const wchar_t* fmt, ...)
{
    LogOpen();
    if (g_logFile == INVALID_HANDLE_VALUE) return;
    wchar_t buf[1024];
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = swprintf(buf, 1024, L"%02d:%02d:%02d.%03d [%lu] ", st.wHour, st.wMinute, st.wSecond,
                     st.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vswprintf(buf + n, 1024 - n, fmt, ap);
    va_end(ap);
    std::wstring line(buf);
    line += L"\r\n";
    // convert to UTF-8 for the log file
    int len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), NULL, 0, NULL, NULL);
    std::string u8(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), &u8[0], len, NULL, NULL);
    EnterCriticalSection(&g_logCs);
    DWORD w = 0;
    WriteFile(g_logFile, u8.data(), (DWORD)u8.size(), &w, NULL);
    LeaveCriticalSection(&g_logCs);
}

// ------------------------------------------------------------------- state ---
static CRITICAL_SECTION g_stateCs;
static wchar_t g_battValue[64] = L"--";
static wchar_t g_dpiValue[64] = L"--";
static wchar_t g_tooltip[256] = L"";

// DPI preset table mirrored from GG (sensor codes, same encoding as the 0x6D
// sensitivity packet so a rewrite only has to change the active-index byte).
static long  g_dpiCodes[8] = {0};
static int   g_dpiCodeCount = 0;
static int   g_dpiActiveIdx = -1;   // level we believe the mouse is on
static long  g_dpiGgActive = -1;    // last active_level_index GG reported
static DWORD g_dpiWriteAt = 0;      // when we last wrote a level ourselves
#ifdef MOUSEMON_SELFTEST
static bool  g_selftestDone = false;
#endif
static volatile LONG g_stop = 0;
static HANDLE g_stopEvent = NULL;
static HANDLE g_thread = NULL;
static DWORD g_lastBattOk = 0;
static DWORD g_lastDpiOk = 0;
static int g_battPct = -1;          // -1 = unreachable/unknown
static int g_battCharging = 0;

// ----------------------------------------------------------------- settings ---
// Everything a user may want to tune lives in MouseMonitor.ini beside the DLL
// (a commented template ships with the release).  Values are read once when the
// plugin is loaded, so edits take effect after restarting TrafficMonitor.
struct Settings
{
    // display
    bool     batteryFill = true;
    COLORREF battColor   = RGB(8, 152, 8);
    bool     dpiFill     = true;
    int      dpiMin      = 200;                 // CPI that maps to hue_low
    int      dpiMax      = 3200;                // CPI that maps to hue_high
    double   hueLow      = 140.0;               // degrees, green
    double   hueHigh     = 0.0;                 // degrees, red
    double   sat         = 0.90;
    double   val         = 0.62;
    // optional extra/override rows for models whose sensor uses other DPI codes,
    // written as "code:cpi, code:cpi" in [dpi] table
    std::vector<std::pair<long, int>> dpiOverrides;
    COLORREF textColor   = RGB(255, 255, 255);

    // device
    unsigned vid         = 0x1038;              // SteelSeries
    unsigned usagePage   = 0xFFC0;              // vendor collection, battery reports
    unsigned usage       = 0x01;
    int      pidFilter   = 0;                   // 0 = any SteelSeries device that answers
    std::wstring pathContains;                  // optional substring of the HID device path
    int      ggPort      = 9252;                // SteelSeries GG / Engine REST port
    int      ggDeviceId  = 0;                   // 0 = auto-detect through /device/<id>

    // polling
    int      refreshMs   = 3000;
#ifdef MOUSEMON_SELFTEST
    int      selftestLevel = -1;
#endif
    int      battStaleMs = 8000;
};
static Settings g_cfg;

static std::wstring IniPath()
{
    wchar_t p[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(g_hInst, p, MAX_PATH);
    std::wstring s(p, n ? n : 0);
    size_t pos = s.find_last_of(L"\\/");
    s = (pos == std::wstring::npos) ? std::wstring() : s.substr(0, pos + 1);
    s += L"MouseMonitor.ini";
    return s;
}

static int IniInt(const wchar_t* sec, const wchar_t* key, int def)
{
    return (int)GetPrivateProfileIntW(sec, key, def, IniPath().c_str());
}

static double IniDouble(const wchar_t* sec, const wchar_t* key, double def)
{
    wchar_t buf[64] = L"";
    GetPrivateProfileStringW(sec, key, L"", buf, 64, IniPath().c_str());
    if (!buf[0]) return def;
    return _wtof(buf);
}

// accepts "255,255,255" or "#RRGGBB"
static COLORREF IniColor(const wchar_t* sec, const wchar_t* key, COLORREF def)
{
    wchar_t buf[64] = L"";
    GetPrivateProfileStringW(sec, key, L"", buf, 64, IniPath().c_str());
    if (!buf[0]) return def;
    int r = 0, g = 0, b = 0;
    if (swscanf(buf, L"%d,%d,%d", &r, &g, &b) == 3) return RGB(r, g, b);
    unsigned v = 0;
    if (swscanf(buf[0] == L'#' ? buf + 1 : buf, L"%x", &v) == 1)
        return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return def;
}

// GG writes its live REST address into coreProps.json on every start, e.g.
// {"encryptedAddress":"127.0.0.1:9391","ggEncryptedAddress":"127.0.0.1:6327","address":"127.0.0.1:9377"}
// The port is NOT stable across restarts, so read it instead of trusting a constant.
static int GgPortFromCoreProps()
{
    static const wchar_t* kPaths[] = {
        L"C:\\ProgramData\\SteelSeries\\GG\\coreProps.json",
        L"C:\\ProgramData\\SteelSeries\\SteelSeries Engine 3\\coreProps.json"};
    for (int i = 0; i < 2; i++) {
        HANDLE h = CreateFileW(kPaths[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            LogW(L"coreProps: open %s failed err=%lu", kPaths[i], GetLastError());
            continue;
        }
        char buf[2048] = "";
        DWORD got = 0;
        ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
        CloseHandle(h);
        std::string s(buf, got);
        wchar_t hex[80] = L"";
        int nHex = 0;
        for (int k = 0; k < 24 && k < (int)got; k++) nHex += swprintf(hex + nHex, 80 - nHex, L"%02X ", (unsigned char)buf[k]);
        LogW(L"coreProps[%s]: read=%lu hex=%s", kPaths[i], got, hex);
        size_t p = s.find("\"encryptedAddress\"");
        if (p == std::string::npos) continue;
        size_t q0 = s.find('"', p + 18);            // opening quote of the value
        if (q0 == std::string::npos) continue;
        size_t q1 = s.find('"', q0 + 1);             // closing quote
        if (q1 == std::string::npos) continue;
        std::string addr = s.substr(q0 + 1, q1 - q0 - 1);   // "127.0.0.1:9391"
        size_t colon = addr.rfind(':');
        if (colon == std::string::npos) continue;
        long port = strtol(addr.c_str() + colon + 1, nullptr, 10);
        if (port > 0 && port < 65536) return (int)port;
    }
    return 0;
}

static void LoadSettings()
{
    g_cfg.batteryFill = IniInt(L"display", L"battery_fill", 1) != 0;
    g_cfg.battColor   = IniColor(L"display", L"battery_color", RGB(8, 152, 8));
    g_cfg.dpiFill     = IniInt(L"display", L"dpi_fill", 1) != 0;
    g_cfg.dpiMin      = IniInt(L"display", L"dpi_min", 200);
    g_cfg.dpiMax      = IniInt(L"display", L"dpi_max", 3200);
    if (g_cfg.dpiMax <= g_cfg.dpiMin) { g_cfg.dpiMin = 200; g_cfg.dpiMax = 3200; }
    g_cfg.hueLow      = IniDouble(L"display", L"hue_low", 140.0);
    g_cfg.hueHigh     = IniDouble(L"display", L"hue_high", 0.0);
    g_cfg.sat         = IniDouble(L"display", L"saturation", 0.90);
    g_cfg.val         = IniDouble(L"display", L"brightness", 0.62);
    g_cfg.textColor   = IniColor(L"display", L"text_color", RGB(255, 255, 255));
    g_cfg.vid         = (unsigned)IniInt(L"device", L"vid", 0x1038);
    g_cfg.usagePage   = (unsigned)IniInt(L"device", L"usage_page", 0xFFC0);
    g_cfg.usage       = (unsigned)IniInt(L"device", L"usage", 0x01);
    // 0 = read the live address out of GG's coreProps.json (the port is reassigned on
    // every GG start, so a hard-coded value breaks after a reboot).
    g_cfg.pidFilter   = IniInt(L"device", L"pid", 0);
    {
        wchar_t tmp[512] = L"";
        GetPrivateProfileStringW(L"device", L"path_contains", L"", tmp, 512, IniPath().c_str());
        g_cfg.pathContains = tmp;
    }
    g_cfg.ggPort      = IniInt(L"device", L"gg_port", 0);
    if (g_cfg.ggPort <= 0) {
        int discovered = GgPortFromCoreProps();
        LogW(L"gg port discovery: %d", discovered);
        g_cfg.ggPort = discovered > 0 ? discovered : 9252;
    }
    g_cfg.ggDeviceId  = IniInt(L"device", L"gg_device_id", 0);
    g_cfg.refreshMs   = IniInt(L"poll", L"interval_ms", 3000);
#ifdef MOUSEMON_SELFTEST
    g_cfg.selftestLevel = IniInt(L"dpi", L"selftest_level", -1);
#endif
    if (g_cfg.refreshMs < 1000) g_cfg.refreshMs = 1000;
    g_cfg.battStaleMs = IniInt(L"poll", L"stale_ms", 8000);
    g_cfg.dpiOverrides.clear();
    wchar_t map[512] = L"";
    GetPrivateProfileStringW(L"dpi", L"table", L"", map, 512, IniPath().c_str());
    for (wchar_t* tok = wcstok(map, L",; "); tok; tok = wcstok(nullptr, L",; ")) {
        wchar_t* colon = wcschr(tok, L':');
        if (!colon) continue;
        long code = wcstol(tok, nullptr, 0);
        int cpi = (int)wcstol(colon + 1, nullptr, 0);
        if (cpi > 0) g_cfg.dpiOverrides.push_back(std::make_pair(code, cpi));
    }
    LogW(L"settings: batt_fill=%d dpi_fill=%d dpi=%d..%d hue=%.0f..%.0f sat=%.2f val=%.2f "
         L"vid=%04X port=%d dev=%d every=%dms stale=%dms",
         (int)g_cfg.batteryFill, (int)g_cfg.dpiFill, g_cfg.dpiMin, g_cfg.dpiMax,
         g_cfg.hueLow, g_cfg.hueHigh, g_cfg.sat, g_cfg.val,
         g_cfg.vid, g_cfg.ggPort, g_cfg.ggDeviceId, g_cfg.refreshMs, g_cfg.battStaleMs);
}

static DWORD NowMs()
{
    return GetTickCount();
}

// --------------------------------------------------------------------- HID ---
static const USHORT kVID = 0x1038;
static const USHORT kPidDongle = 0x1852;
static const USHORT kPidWired = 0x1854;

struct HidHandle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    USHORT pid = 0;
    USHORT inLen = 0;
    USHORT outLen = 0;
};

struct HidCand
{
    std::wstring path;
    USHORT pid   = 0;
    USHORT inLen = 0;
    USHORT outLen = 0;
};

static std::wstring ShortHidPath(const std::wstring& p)
{
    size_t i = p.rfind(L'\\');
    return i == std::wstring::npos ? p : p.substr(i + 1);
}

// One SteelSeries machine rarely has exactly one vendor collection: keyboards and other
// peripherals can carry usage page 0xFFC0 as well, and with two mice plugged in nothing in
// the descriptor says which one is the mouse.  So enumerate every candidate, log it, and
// only trust a device that actually answers the battery query.
static std::vector<HidCand> EnumVendorCollections()
{
    std::vector<HidCand> list;
    GUID hidGuid;
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return list;

    for (DWORD i = 0; i < 64; i++) {
        SP_DEVICE_INTERFACE_DATA ifData{};
        ifData.cbSize = sizeof(ifData);
        if (!SetupDiEnumDeviceInterfaces(devInfo, NULL, &hidGuid, i, &ifData)) break;

        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, NULL, 0, &needed, NULL);
        if (needed == 0) continue;
        std::vector<BYTE> buf(needed);
        SP_DEVICE_INTERFACE_DETAIL_DATA_W* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, needed, NULL, NULL)) continue;

        HANDLE h = CreateFileW(detail->DevicePath, 0 /*probe*/, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr{};
        attr.Size = sizeof(attr);
        // Any SteelSeries collection carrying the vendor usage page is a candidate: the
        // PID changes per model (Aerox, Rival, Prime, ...) and per connection (dongle vs
        // cable), so we filter on VID + usage page and let the probe decide.
        bool ok = HidD_GetAttributes(h, &attr) && attr.VendorID == (USHORT)g_cfg.vid;
        if (ok) {
            PHIDP_PREPARSED_DATA pp = NULL;
            if (HidD_GetPreparsedData(h, &pp) && pp) {
                HIDP_CAPS caps{};
                if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS &&
                    caps.UsagePage == (USHORT)g_cfg.usagePage && caps.Usage == (USHORT)g_cfg.usage) {
                    HidCand c;
                    c.path = detail->DevicePath;
                    c.pid = attr.ProductID;
                    c.inLen = caps.InputReportByteLength;
                    c.outLen = caps.OutputReportByteLength;
                    list.push_back(c);
                }
                HidD_FreePreparsedData(pp);
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return list;
}

// Ask this candidate for the battery level and see whether it answers.  The mouse replies
// within a few milliseconds; a keyboard that merely exposes the vendor page stays silent.
static bool CandidateAnswersBattery(const HidCand& c, BYTE* answeredCmd)
{
    if (c.outLen < 65 || c.inLen < 65) return false;
    HANDLE h = CreateFileW(c.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev) { CloseHandle(h); return false; }

    static const BYTE kProbeCmds[] = { 0xD2, 0x92 };
    bool hit = false;
    for (BYTE cmd : kProbeCmds) {
        if (hit) break;
        BYTE outBuf[65] = {0};
        outBuf[0] = 0x00;
        outBuf[1] = cmd;
        OVERLAPPED wov{};
        wov.hEvent = ev;
        ResetEvent(ev);
        DWORD written = 0;
        BOOL w = WriteFile(h, outBuf, sizeof(outBuf), &written, &wov);
        if (!w && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, 300) == WAIT_OBJECT_0)
                w = GetOverlappedResult(h, &wov, &written, FALSE);
        }
        if (!w) { CancelIoEx(h, &wov); continue; }

        DWORD deadline = NowMs() + 500;
        while (NowMs() < deadline && !hit) {
            BYTE inBuf[65] = {0};
            OVERLAPPED rov{};
            rov.hEvent = ev;
            ResetEvent(ev);
            DWORD got = 0;
            BOOL r = ReadFile(h, inBuf, sizeof(inBuf), &got, &rov);
            if (!r) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForSingleObject(ev, 60) != WAIT_OBJECT_0) {
                    CancelIoEx(h, &rov);
                    WaitForSingleObject(ev, 40);
                    continue;
                }
                if (!GetOverlappedResult(h, &rov, &got, FALSE)) continue;
            }
            if (got >= 2 && inBuf[1] == cmd) { hit = true; if (answeredCmd) *answeredCmd = cmd; }
        }
    }
    CloseHandle(ev);
    CloseHandle(h);
    return hit;
}

// Pick the collection that belongs to the mouse.  `pid` / `path_contains` in [device] force a
// specific device; otherwise every candidate is probed and the one that answers wins.  The
// previous pick is remembered by path so the poll loop does not re-probe every cycle.
static HidCand ChooseVendorCollection()
{
    static std::vector<std::wstring> logged;
    static std::wstring cachedPath;

    std::vector<HidCand> all = EnumVendorCollections();
    std::vector<std::wstring> sig;
    for (const auto& c : all) sig.push_back(c.path + L"|" + std::to_wstring(c.pid));
    if (sig != logged) {
        logged = sig;
        for (size_t i = 0; i < all.size(); i++)
            LogW(L"hid candidate %u: pid=%04X in=%u out=%u %s", (unsigned)i, all[i].pid,
                 all[i].inLen, all[i].outLen, ShortHidPath(all[i].path).c_str());
        if (all.empty())
            LogW(L"hid: no collection matches vid=%04X page=0x%04X usage=0x%02X",
                 g_cfg.vid, g_cfg.usagePage, g_cfg.usage);
    }

    std::vector<HidCand> cands;
    for (const auto& c : all) {
        if (g_cfg.pidFilter && c.pid != (USHORT)g_cfg.pidFilter) continue;
        if (!g_cfg.pathContains.empty() && c.path.find(g_cfg.pathContains) == std::wstring::npos) continue;
        cands.push_back(c);
    }
    if (cands.empty() && !all.empty()) {
        LogW(L"hid: pid/path filter matched nothing, ignoring the filter");
        cands = all;
    }
    if (cands.empty()) { cachedPath.clear(); return HidCand{}; }

    for (const auto& c : cands)
        if (!cachedPath.empty() && c.path == cachedPath) return c;

    if (cands.size() == 1) {
        cachedPath = cands[0].path;
        LogW(L"hid pick: pid=%04X %s (only candidate)", cands[0].pid, ShortHidPath(cands[0].path).c_str());
        return cands[0];
    }

    for (const auto& c : cands) {
        BYTE cmd = 0;
        if (CandidateAnswersBattery(c, &cmd)) {
            cachedPath = c.path;
            LogW(L"hid pick: pid=%04X %s answered 0x%02X", c.pid, ShortHidPath(c.path).c_str(), cmd);
            return c;
        }
        LogW(L"hid skip: pid=%04X %s did not answer the battery query", c.pid, ShortHidPath(c.path).c_str());
    }
    cachedPath = cands[0].path;
    LogW(L"hid pick: nobody answered, falling back to pid=%04X", cands[0].pid);
    return cands[0];
}


static HidHandle OpenHid()
{
    HidHandle r;
    HidCand cand = ChooseVendorCollection();
    if (cand.path.empty()) return r;
    HANDLE h = CreateFileW(cand.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) return r;
    r.h = h;
    r.pid = cand.pid;
    r.inLen = cand.inLen ? cand.inLen : 65;
    r.outLen = cand.outLen ? cand.outLen : 65;
    return r;
}

// Write the sensitivity packet: 0x2D on the cable, 0x6D through the 2.4 GHz
// dongle (same opcode with the 0x40 wireless flag).  Payload is
// [count][active][sensor code per preset]; the device echoes the command byte on
// the config interface, which we treat as the ACK.
static bool SendSensitivity(int selected, const long* codes, int count, char* err, int errCap)
{
    if (count < 1 || count > 5 || selected < 0 || selected >= count) {
        snprintf(err, errCap, "bad table (count=%d selected=%d)", count, selected);
        return false;
    }
    HidHandle dev = OpenHid();
    if (dev.h == INVALID_HANDLE_VALUE) {
        snprintf(err, errCap, "no vendor collection page=0x%04X usage=0x%02X", g_cfg.usagePage, g_cfg.usage);
        return false;
    }
    if (dev.outLen < 65 || dev.inLen < 65) {
        snprintf(err, errCap, "unexpected report lengths in=%u out=%u", dev.inLen, dev.outLen);
        CloseHandle(dev.h);
        return false;
    }

    BYTE outBuf[65] = {0};
    outBuf[0] = 0x00;                                  // report id
    outBuf[1] = (dev.pid == 0x1854) ? 0x2D : 0x6D;     // dongle needs the 0x40 flag
    outBuf[2] = (BYTE)count;
    outBuf[3] = (BYTE)selected;
    for (int i = 0; i < count; i++) outBuf[4 + i] = (BYTE)(codes[i] & 0xFF);

    HANDLE evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!evt) { CloseHandle(dev.h); return false; }

    bool acked = false;
    char lastErr[96] = "no ack";
    for (int attempt = 0; attempt < 3 && !acked; attempt++) {
        OVERLAPPED wov{};
        wov.hEvent = evt;
        ResetEvent(evt);
        DWORD written = 0;
        BOOL w = WriteFile(dev.h, outBuf, sizeof(outBuf), &written, &wov);
        if (!w && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(evt, 400) == WAIT_OBJECT_0)
                w = GetOverlappedResult(dev.h, &wov, &written, FALSE);
            else
                CancelIoEx(dev.h, &wov);
        }
        if (!w) {
            DWORD e = GetLastError();
            snprintf(lastErr, sizeof(lastErr), "write err=%lu", e);
            if (e == ERROR_INVALID_PARAMETER) break;
            Sleep(120);
            continue;
        }

        DWORD readDeadline = NowMs() + 500;
        while (NowMs() < readDeadline) {
            BYTE inBuf[65] = {0};
            OVERLAPPED rov{};
            rov.hEvent = evt;
            ResetEvent(evt);
            DWORD got = 0;
            BOOL r = ReadFile(dev.h, inBuf, sizeof(inBuf), &got, &rov);
            if (!r) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForSingleObject(evt, 60) != WAIT_OBJECT_0) { CancelIoEx(dev.h, &rov); break; }
                if (!GetOverlappedResult(dev.h, &rov, &got, FALSE)) break;
            }
            if (got >= 2 && inBuf[1] == outBuf[1]) {
                acked = true;
                LogW(L"dpi write ack: %02X %02X", inBuf[0], inBuf[1]);
                break;
            }
        }
        if (!acked) Sleep(150);
    }

    // Commit to the onboard flash (rivalcfg save_command, wireless form 0x51 0x00),
    // otherwise the level only lives until the mouse powers down.
    if (acked) {
        BYTE saveBuf[65] = {0};
        saveBuf[0] = 0x00;
        saveBuf[1] = (dev.pid == 0x1854) ? 0x11 : 0x51;
        saveBuf[2] = 0x00;
        OVERLAPPED sov{};
        sov.hEvent = evt;
        ResetEvent(evt);
        DWORD sw = 0;
        BOOL sres = WriteFile(dev.h, saveBuf, sizeof(saveBuf), &sw, &sov);
        if (!sres && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(evt, 400) == WAIT_OBJECT_0)
                sres = GetOverlappedResult(dev.h, &sov, &sw, FALSE);
            else
                CancelIoEx(dev.h, &sov);
        }
        LogW(L"dpi save %02X 00 -> %s", saveBuf[1], sres ? L"sent" : L"failed");
        Sleep(120);
    }

    if (!acked) snprintf(err, errCap, "%s after 3 attempts", lastErr);
    CloseHandle(evt);
    CloseHandle(dev.h);
    return acked;
}

// one bounded attempt cycle: repeatedly issue the battery command until the
// requested reply shows up in the flood of unsolicited reports.
static bool ReadBattery(BYTE cmd, int* percent, bool* charging, char* raw, int rawCap, char* err, int errCap)
{
    HidHandle dev = OpenHid();
    if (dev.h == INVALID_HANDLE_VALUE) {
        snprintf(err, errCap, "no vendor collection page=0x%04X usage=0x%02X vid=0x%04X", g_cfg.usagePage, g_cfg.usage, g_cfg.vid);
        return false;
    }
    if (dev.outLen < 65 || dev.inLen < 65) {
        snprintf(err, errCap, "unexpected report lengths in=%u out=%u", dev.inLen, dev.outLen);
        CloseHandle(dev.h);
        return false;
    }

    BYTE outBuf[65] = {0};
    outBuf[0] = 0x00;   // report ID
    outBuf[1] = cmd;

    HANDLE evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!evt) {
        CloseHandle(dev.h);
        return false;
    }

    bool ok = false;
    DWORD deadline = NowMs() + 1700;
    int attempts = 0;
    char lastErr[128] = "";

    while (NowMs() < deadline && !ok) {
        attempts++;
        OVERLAPPED wov{};
        wov.hEvent = evt;
        ResetEvent(evt);
        DWORD written = 0;
        if (!WriteFile(dev.h, outBuf, sizeof(outBuf), &written, &wov)) {
            if (GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(evt, 300) != WAIT_OBJECT_0) {
                    CancelIoEx(dev.h, &wov);
                    WaitForSingleObject(evt, 200);
                    snprintf(lastErr, sizeof(lastErr), "write timeout");
                    Sleep(120);
                    continue;
                }
                if (!GetOverlappedResult(dev.h, &wov, &written, FALSE)) {
                    snprintf(lastErr, sizeof(lastErr), "write failed err=%lu", GetLastError());
                    Sleep(120);
                    continue;
                }
            } else {
                DWORD e = GetLastError();
                snprintf(lastErr, sizeof(lastErr), "write err=%lu", e);
                if (e == ERROR_IO_PENDING || e == ERROR_INVALID_PARAMETER) {
                    CloseHandle(dev.h);
                    dev.h = INVALID_HANDLE_VALUE;
                    break;
                }
            }
        }

        // drain reports until the reply arrives or ~150 ms pass
        DWORD readDeadline = NowMs() + 150;
        while (NowMs() < readDeadline) {
            BYTE inBuf[65] = {0};
            OVERLAPPED rov{};
            rov.hEvent = evt;
            ResetEvent(evt);
            DWORD got = 0;
            BOOL r = ReadFile(dev.h, inBuf, sizeof(inBuf), &got, &rov);
            if (!r) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForSingleObject(evt, 40) != WAIT_OBJECT_0) {
                    CancelIoEx(dev.h, &rov);
                    WaitForSingleObject(evt, 100);
                    break;  // nothing arrived: re-issue the command
                }
                if (!GetOverlappedResult(dev.h, &rov, &got, FALSE)) break;
            }
            if (got >= 3 && inBuf[1] == cmd) {
                int lvl = inBuf[2] & 0x7F;
                int pct = (lvl - 1) * 5;              // Aerox/Rival: 1..21 steps of 5 %
                if (pct < 0 || pct > 100) pct = lvl;  // other firmwares send the percentage
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                *percent = pct;
                *charging = (inBuf[2] & 0x80) != 0;
                snprintf(raw, rawCap, "%02x %02x %02x", inBuf[0], inBuf[1], inBuf[2]);
                ok = true;
                break;
            }
        }
        if (!ok) Sleep(260);
    }

    if (!ok) snprintf(err, errCap, "no 0x%02X reply in %d attempts (%s)", cmd, attempts, lastErr);

    CloseHandle(evt);
    if (dev.h != INVALID_HANDLE_VALUE) CloseHandle(dev.h);
    return ok;
}

// --------------------------------------------------------------------- DPI ---
static bool FindJsonInt(const std::string& s, size_t from, const char* key, long* out, size_t* valueEnd)
{
    std::string pat = "\"";
    pat += key;
    pat += "\"";
    size_t p = s.find(pat, from);
    if (p == std::string::npos) return false;
    p = s.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) p++;
    bool neg = false;
    if (p < s.size() && s[p] == '-') { neg = true; p++; }
    if (p >= s.size() || s[p] < '0' || s[p] > '9') return false;
    long v = 0;
    size_t start = p;
    while (p < s.size() && s[p] >= '0' && s[p] <= '9') { v = v * 10 + (s[p] - '0'); p++; }
    if (p == start) return false;
    *out = neg ? -v : v;
    if (valueEnd) *valueEnd = p;
    return true;
}

// Which command byte a given device answers is a firmware detail: wireless dongles want
// 0xD2, wired mice 0x92, and third-party models differ again.  Remember whichever worked
// and keep trying the other as a fallback.
static BYTE g_battCmd = 0;
static bool ReadBatteryAuto(int* percent, bool* charging, char* raw, int rawCap, char* err, int errCap)
{
    if (g_battCmd && ReadBattery(g_battCmd, percent, charging, raw, rawCap, err, errCap)) return true;
    const BYTE order[2] = { 0xD2, 0x92 };
    for (int i = 0; i < 2; i++) {
        if (order[i] == g_battCmd) continue;
        if (ReadBattery(order[i], percent, charging, raw, rawCap, err, errCap)) {
            if (g_battCmd != order[i]) { g_battCmd = order[i]; LogW(L"battery cmd: 0x%02X", order[i]); }
            return true;
        }
    }
    return false;
}

static int CodeToCpi(long code)
{
    for (size_t i = 0; i < g_cfg.dpiOverrides.size(); i++)
        if (g_cfg.dpiOverrides[i].first == code) return g_cfg.dpiOverrides[i].second;
    for (size_t i = 0; i < sizeof(kDpiTable) / sizeof(kDpiTable[0]); i++) {
        if (kDpiTable[i].code == code) return kDpiTable[i].cpi;
    }
    LogW(L"dpi: unknown code %ld (add \"table = %ld:<cpi>\" to [dpi] in MouseMonitor.ini)", code, code);
    return -1;
}

static bool ReadDpi(int deviceId, int* cpi, long* code, long* level, char* err, int errCap)
{
    bool ok = false;
    HINTERNET sess = WinHttpOpen(L"MouseMonitor/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) { snprintf(err, errCap, "WinHttpOpen err=%lu", GetLastError()); return false; }
    HINTERNET conn = WinHttpConnect(sess, L"127.0.0.1", (INTERNET_PORT)g_cfg.ggPort, 0);
    if (!conn) { snprintf(err, errCap, "connect err=%lu", GetLastError()); WinHttpCloseHandle(sess); return false; }
    wchar_t apiPath[64];
    swprintf(apiPath, 64, L"/device/%d/configurations", deviceId);
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", apiPath, NULL,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { snprintf(err, errCap, "openrequest err=%lu", GetLastError()); WinHttpCloseHandle(conn); WinHttpCloseHandle(sess); return false; }

    DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                     SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
    WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &secFlags, sizeof(secFlags));
    WinHttpSetTimeouts(req, 800, 800, 800, 800);

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        snprintf(err, errCap, "send err=%lu (GG not running?)", GetLastError());
    } else if (!WinHttpReceiveResponse(req, NULL)) {
        snprintf(err, errCap, "recv err=%lu", GetLastError());
    } else {
        std::string body;
        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail)) break;
            if (avail == 0) break;
            if (body.size() + avail > 4 * 1024 * 1024) break;
            size_t old = body.size();
            body.resize(old + avail);
            DWORD read = 0;
            if (!WinHttpReadData(req, &body[old], avail, &read)) { body.resize(old); break; }
            body.resize(old + read);
        } while (avail > 0);

        // The engine returns the configuration as an escaped JSON string, i.e. the
        // keys appear as \"batch_resolution\" inside the body.  Un-escape so the
        // scanner works for both forms.
        std::string text;
        text.reserve(body.size());
        for (size_t i = 0; i < body.size(); i++) {
            if (body[i] == '\\' && i + 1 < body.size() &&
                (body[i + 1] == '"' || body[i + 1] == '\\')) {
                text += body[i + 1];
                i++;
            } else {
                text += body[i];
            }
        }

        size_t br = text.find("\"batch_resolution\"");
        if (br == std::string::npos) {
            snprintf(err, errCap, "no batch_resolution in %u bytes", (unsigned)body.size());
        } else {
            long lvl = 0;
            if (!FindJsonInt(text, br, "active_level_index", &lvl, NULL)) {
                snprintf(err, errCap, "no active_level_index");
            } else {
                char key[32];
                snprintf(key, sizeof(key), "resolution_%ld", lvl + 1);
                long c0 = 0;
                if (!FindJsonInt(text, br, key, &c0, NULL)) {
                    snprintf(err, errCap, "no %s", key);
                } else {
                    int c = CodeToCpi(c0);
                    if (c < 0) {
                        snprintf(err, errCap, "unknown sensor code %ld", c0);
                    } else {
                        *cpi = c;
                        *code = c0;
                        *level = lvl;
                        // Mirror the whole preset table so the right-click menu can
                        // resend it verbatim with a different active index.
                        long codes[8];
                        int cnt = 0;
                        for (int i = 1; i <= 8; i++) {
                            char rk[32];
                            snprintf(rk, sizeof(rk), "resolution_%d", i);
                            long v = 0;
                            if (!FindJsonInt(text, br, rk, &v, NULL)) break;
                            codes[cnt++] = v;
                        }
                        EnterCriticalSection(&g_stateCs);
                        g_dpiCodeCount = cnt;
                        for (int i = 0; i < cnt; i++) g_dpiCodes[i] = codes[i];
                        // Take GG's index only when it really moved: right after our own
                        // HID write GG keeps serving the old value from its cache.
                        if (g_dpiGgActive != lvl) {
                            g_dpiGgActive = lvl;
                            g_dpiActiveIdx = (int)lvl;
                        }
                        LeaveCriticalSection(&g_stateCs);
                        ok = true;
                    }
                }
            }
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(sess);
    return ok;
}

// ------------------------------------------------------------------ worker ---
// Minimal GET against the local GG endpoint (self-signed cert, so the usual flags apply).
static std::string HttpGetLite(int port, const wchar_t* path, bool* ok)
{
    std::string out;
    *ok = false;
    HINTERNET sess = WinHttpOpen(L"MouseMonitor/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) return out;
    HINTERNET conn = WinHttpConnect(sess, L"127.0.0.1", (INTERNET_PORT)port, 0);
    if (!conn) { WinHttpCloseHandle(sess); return out; }
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(sess); return out; }
    DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                     SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
    WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &secFlags, sizeof(secFlags));
    WinHttpSetTimeouts(req, 500, 500, 500, 500);
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, NULL)) {
        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
            if (out.size() + avail > 1024 * 1024) break;
            size_t old = out.size();
            out.resize(old + avail);
            DWORD read = 0;
            if (!WinHttpReadData(req, &out[old], avail, &read)) { out.resize(old); break; }
            out.resize(old + read);
        } while (avail > 0);
        *ok = !out.empty();
    }
    WinHttpCloseHandle(req); WinHttpCloseHandle(conn); WinHttpCloseHandle(sess);
    return out;
}

// /devices lists every GG device with a numeric id.  Pick the first connected one whose
// deviceTypeName is "Mouse": that id is what /device/<id>/configurations needs.
static int DiscoverGgDeviceId(int port)
{
    bool ok = false;
    std::string body = HttpGetLite(port, L"/devices", &ok);
    if (!ok) return 0;
    int found = 0;
    size_t pos = 0;
    while ((pos = body.find("\"id\":", pos)) != std::string::npos) {
        size_t numStart = pos + 5;
        long id = strtol(body.c_str() + numStart, nullptr, 10);
        size_t segEnd = body.find("\"id\":", numStart + 1);
        if (segEnd == std::string::npos) segEnd = body.size();
        std::string seg = body.substr(numStart, segEnd - numStart);
        bool isMouse = seg.find("\"deviceTypeName\":\"Mouse\"") != std::string::npos ||
                       seg.find("\"type\":1") != std::string::npos;
        bool connected = seg.find("\"connected\":1") != std::string::npos;
        if (id > 0 && isMouse && connected) { found = (int)id; break; }
        pos = numStart;
    }
    if (found) LogW(L"gg discover: device id %d", found);
    return found;
}

// SteelSeries GG exposes one REST device id per connected device and the numbering is not
// stable across machines, so when gg_device_id=0 in the ini we remember the id that worked
// and otherwise sweep the low range until a device answers with a resolution table.
static int g_ggDev = 0;
static bool ReadDpiAuto(int* cpi, long* code, long* level, char* err, int errCap)
{
    // GG reassigns its REST port on every start; re-read it so a GG restart does not
    // require restarting TrafficMonitor.
    int live = GgPortFromCoreProps();
    if (live > 0 && live != g_cfg.ggPort) {
        LogW(L"gg port %d -> %d", g_cfg.ggPort, live);
        g_cfg.ggPort = live;
        g_ggDev = 0;
    }
    int cand[10];
    int n = 0;
    int primary = g_cfg.ggDeviceId > 0 ? g_cfg.ggDeviceId : g_ggDev;
    if (primary <= 0 && g_cfg.ggDeviceId == 0) primary = DiscoverGgDeviceId(g_cfg.ggPort);
    if (primary > 0) cand[n++] = primary;
    if (g_cfg.ggDeviceId == 0)
        for (int id = 1; id <= 8 && n < 10; id++)
            if (id != primary) cand[n++] = id;
    for (int i = 0; i < n; i++) {
        if (ReadDpi(cand[i], cpi, code, level, err, errCap)) {
            if (g_ggDev != cand[i]) { g_ggDev = cand[i]; LogW(L"gg device id: %d", cand[i]); }
            return true;
        }
    }
    return false;
}

static void UpdateTooltip()
{
    EnterCriticalSection(&g_stateCs);
    swprintf(g_tooltip, 256, L"\u9F20\u6807\u7535\u91CF: %s  DPI: %s", g_battValue, g_dpiValue);
    LeaveCriticalSection(&g_stateCs);
}

// Switch the onboard preset: resend the mirrored table with a different active
// index, then keep our own index until GG reports a different one (GG caches the
// last value it pushed and does not notice writes made behind its back).
static bool SetDpiLevel(int idx)
{
    long codes[8];
    int count = 0;
    EnterCriticalSection(&g_stateCs);
    count = g_dpiCodeCount;
    for (int i = 0; i < count && i < 8; i++) codes[i] = g_dpiCodes[i];
    LeaveCriticalSection(&g_stateCs);

    char err[128] = "";
    if (!SendSensitivity(idx, codes, count, err, sizeof(err))) {
        LogW(L"dpi switch %d failed: %S", idx, err);
        return false;
    }

    EnterCriticalSection(&g_stateCs);
    g_dpiActiveIdx = idx;
    g_dpiWriteAt = NowMs();
    int cpi = CodeToCpi(codes[idx]);
    if (cpi > 0) swprintf(g_dpiValue, 64, L"%d", cpi);
    LeaveCriticalSection(&g_stateCs);
    UpdateTooltip();
    LogW(L"dpi switch -> level %d (code=%ld, %d presets)", idx, codes[idx], count);
    return true;
}

static DWORD WINAPI WorkerProc(LPVOID)
{
    LogW(L"worker started");
    DWORD lastBattTry = 0, lastDpiTry = 0;
    while (InterlockedCompareExchange(&g_stop, 0, 0) == 0) {
        DWORD now = NowMs();
        if (now - lastBattTry > (DWORD)g_cfg.refreshMs) {
            lastBattTry = now;
            int percent = 0;
            bool charging = false;
            char raw[32] = "", err[160] = "";
            if (ReadBatteryAuto(&percent, &charging, raw, sizeof(raw), err, sizeof(err))) {
                EnterCriticalSection(&g_stateCs);
                swprintf(g_battValue, 64, L"%d%%%s", percent, charging ? L" \u26A1" : L"");
                g_battPct = percent;
                g_battCharging = charging ? 1 : 0;
                LeaveCriticalSection(&g_stateCs);
                g_lastBattOk = now;
                LogW(L"battery ok: %d%% charging=%d raw=[%S]", percent, charging ? 1 : 0, raw);
            } else {
                if (now - g_lastBattOk > (DWORD)g_cfg.battStaleMs) {
                    EnterCriticalSection(&g_stateCs);
                    wcscpy(g_battValue, L"--");
                    g_battPct = -1;
                    g_battCharging = 0;
                    LeaveCriticalSection(&g_stateCs);
                }
                LogW(L"battery fail: %S", err);
            }
            UpdateTooltip();
        }
        if (now - lastDpiTry > 5000) {
            lastDpiTry = now;
            int cpi = 0;
            long code = 0, level = 0;
            char err[200] = "";
            if (ReadDpiAuto(&cpi, &code, &level, err, sizeof(err))) {
                int shown = cpi;
                EnterCriticalSection(&g_stateCs);
                if (g_dpiActiveIdx >= 0 && g_dpiActiveIdx < g_dpiCodeCount) {
                    int local = CodeToCpi(g_dpiCodes[g_dpiActiveIdx]);
                    if (local > 0) shown = local;
                }
                swprintf(g_dpiValue, 64, L"%d", shown);
                LeaveCriticalSection(&g_stateCs);
                g_lastDpiOk = now;
                LogW(L"dpi ok: %d (code=%ld level=%ld)", shown, code, level);
#ifdef MOUSEMON_SELFTEST
                if (!g_selftestDone && g_cfg.selftestLevel >= 0) {
                    g_selftestDone = true;
                    LogW(L"selftest: switching to level %d", g_cfg.selftestLevel);
                    SetDpiLevel(g_cfg.selftestLevel);
                }
#endif
            } else {
                if (now - g_lastDpiOk > 15000) {
                    EnterCriticalSection(&g_stateCs);
                    wcscpy(g_dpiValue, L"--");
                    LeaveCriticalSection(&g_stateCs);
                }
                LogW(L"dpi fail: %S", err);
            }
            UpdateTooltip();
        }
        WaitForSingleObject(g_stopEvent, 250);
    }
    LogW(L"worker exiting");
    return 0;
}

static void EnsureWorker()
{
    if (g_thread) return;
    EnterCriticalSection(&g_stateCs);
    if (!g_thread) {
        g_stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        g_thread = CreateThread(NULL, 0, WorkerProc, NULL, 0, NULL);
        LogW(L"worker thread created handle=%p", g_thread);
    }
    LeaveCriticalSection(&g_stateCs);
}

static void StopWorker()
{
    if (!g_thread) return;
    InterlockedExchange(&g_stop, 1);
    if (g_stopEvent) SetEvent(g_stopEvent);
    WaitForSingleObject(g_thread, (DWORD)g_cfg.refreshMs);
    CloseHandle(g_thread);
    g_thread = NULL;
    if (g_stopEvent) CloseHandle(g_stopEvent);
    g_stopEvent = NULL;
}

// ------------------------------------------------------------------- items ---
// Both plugin items are custom-drawn.  Sizes below are the 96-DPI reference
// (TM rescales GetItemWidth by the system DPI); GetItemWidthEx refines them
// from the font that is actually selected into the taskbar DC.
static const int kBatteryItemWidth = 44;   // fallback only; GetItemWidthEx measures ⚡100%
static const int kDpiItemWidth = 62;       // "DPI 18000" @ 96 DPI + padding

static int S96(int v, int dpi) { int r = MulDiv(v, dpi, 96); return r > 0 ? r : 1; }

// Native status-bar fill colour.  Sampled from a real taskbar screenshot: the
// CPU/内存/硬盘 status fills render as rgb(8,152,8) over the dark taskbar.
// TM's configured value is RGB(0,192,0), but its native (D2D/alpha) path shows it
// darkened to 8,152,8; the plugin draws through GDI, where colours appear exactly
// as written, so we use the on-screen colour to match the native items 1:1.
static const COLORREF kBatteryFillColor = RGB(8, 152, 8);

// Width of the widest value (⚡100%) measured with the real taskbar font, so the
// item is exactly as wide as its text needs and nothing is clipped at 100%.
static bool MeasureBatteryText(HDC dc, int* pad, int* textW)
{
    // Measure the composed run, NOT the sum of its parts: GDI's per-glyph
    // advances for U+26A1 do not match what DrawText advances.
    SIZE szAll{};
    if (!GetTextExtentPoint32W(dc, L"\u26A1100%", 5, &szAll)) return false;
    TEXTMETRICW tm{};
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    if (dpi <= 0) dpi = 96;
    int s = (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0) ? tm.tmHeight : 12;
    int p = MulDiv(s, S96(2, dpi), 12);   // ~2 px at the default 9 pt taskbar font
    if (p < 1) p = 1;
    *pad = p;
    *textW = szAll.cx;
    return true;
}

// TrafficMonitor paints an item's label/value text itself, with its own font and
// colour, AFTER DrawItem() has run.  Drawing a second copy here (black, because the
// dark_mode flag arrives false for this taskbar window) landed a couple of pixels off
// that white copy and read on screen as a black outline around every glyph.  So the
// item draws ONLY the proportional background fill and lets the host paint the text.
// TM renders its own items through Direct2D, so their glyph edges blend into the fill colour.
// Plain GDI DrawText on the memory DC we get hands blends glyph edges into BLACK instead, which
// reads on screen as a dark "outline" around every white character.  So render the text into a
// private coverage mask (grayscale AA on black) and blend that into the pixels already in the DC.
// DPI colour scale: the sensor can do 18000 CPI, but nobody uses that range, so the hue ramp
// is mapped over kMinCpi..kMaxCpi (typical gaming range) and clamps outside it.

static const int kMinCpi = 200;
static const int kMaxCpi = 3200;
static const double kDpiHueLow = 140.0;    // deg: green at kMinCpi
static const double kDpiHueHigh = 0.0;     // deg: red at kMaxCpi

static COLORREF HsvToRgb(double h, double s, double v)
{
    while (h < 0 || h >= 360) { if (h < 0) h += 360; else h -= 360; }
    double c = v * s;
    double x = c * (1 - fabs(fmod(h / 60.0, 2) - 1));
    double m = v - c;
    double r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; }
    else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; }
    else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; }
    else { r = c; b = x; }
    return RGB((int)((r + m) * 255 + 0.5), (int)((g + m) * 255 + 0.5), (int)((b + m) * 255 + 0.5));
}

// ---------------------------------------------------------------------------
// DirectWrite text path: render the string with the same rasterizer TM's own
// (Direct2D) items use, over the background we already painted, then blit it
// back into TM's DC.  This makes the glyphs pixel-comparable with native items
// instead of GDI's grayscale mask approximation.  Falls back to the mask path.
// ---------------------------------------------------------------------------
static const GUID kIID_IDWriteFactory = {0xb859ee5a, 0xd838, 0x4b5b, {0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48}};

// ---------------------------------------------------------------------------
// GDI+ text path: ClearType grid-fit rasterization drawn straight onto TM's DC.
// This is the same ClearType pipeline Windows uses for its own taskbar text, and
// unlike GDI's DrawText it composites subpixel coverage onto the pixels we
// already painted (so no black fringes).  Preferred path; mask is the fallback.
// ---------------------------------------------------------------------------
static ULONG_PTR g_gdipToken = 0;
static bool g_gdipTried = false;

static bool DrawTextGdiPlus(HDC dc, int x, int y, int w, int h, const wchar_t* txt)
{
    if (!g_gdipTried) {
        g_gdipTried = true;
        Gdiplus::GdiplusStartupInput in;
        if (Gdiplus::GdiplusStartup(&g_gdipToken, &in, nullptr) != Gdiplus::Ok) g_gdipToken = 0;
        LogW(L"gdiplus: token=%d", g_gdipToken ? 1 : 0);
    }
    if (!g_gdipToken || !txt || !*txt || w <= 0 || h <= 0) return false;

    HFONT hf = (HFONT)GetCurrentObject(dc, OBJ_FONT);
    if (!hf) return false;

    Gdiplus::Font font(dc, hf);
    if (!font.IsAvailable()) return false;

    Gdiplus::Graphics g(dc);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    Gdiplus::SolidBrush br(Gdiplus::Color(255, GetRValue(g_cfg.textColor),
                                             GetGValue(g_cfg.textColor),
                                             GetBValue(g_cfg.textColor)));
    Gdiplus::StringFormat sf;
    sf.SetAlignment(Gdiplus::StringAlignmentFar);        // 右对齐
    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter); // 垂直居中
    sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
    Gdiplus::RectF rc((Gdiplus::REAL)x, (Gdiplus::REAL)y, (Gdiplus::REAL)w, (Gdiplus::REAL)h);

    // U+26A1 has no glyph in 微软雅黑 and GDI+ does not font-fallback, so draw the bolt from
    // Segoe UI Symbol ourselves and right-align the rest of the string as usual.
    const wchar_t* body = txt;
    const bool hasBolt = (txt[0] == 0x26A1);
    if (hasBolt) body = txt + 1;
    if (hasBolt) {
        LOGFONTW lf; ZeroMemory(&lf, sizeof(lf));
        if (GetObjectW(hf, sizeof(lf), &lf)) {
            const Gdiplus::REAL em = (Gdiplus::REAL)(lf.lfHeight < 0 ? -lf.lfHeight : lf.lfHeight);
            Gdiplus::FontFamily ff(L"Segoe UI Symbol");
            Gdiplus::Font boltFont(&ff, em, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sfm;
            sfm.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
            Gdiplus::RectF mb, bb;
            g.MeasureString(body, -1, &font, Gdiplus::RectF(0, 0, 1000.0f, (Gdiplus::REAL)h), &sfm, &mb);
            g.MeasureString(L"\u26A1", 1, &boltFont, Gdiplus::RectF(0, 0, 1000.0f, (Gdiplus::REAL)h), &sfm, &bb);
            Gdiplus::REAL numLeft = rc.X + rc.Width - mb.Width;
            Gdiplus::RectF brc(numLeft - bb.Width + 0.5f, rc.Y, bb.Width, rc.Height);
            g.DrawString(body, -1, &font, rc, &sf, &br);
            g.DrawString(L"\u26A1", 1, &boltFont, brc, &sf, &br);
            return true;
        }
    }
    Gdiplus::Status st = g.DrawString(txt, -1, &font, rc, &sf, &br);
    static bool loggedOnce = false;
    if (!loggedOnce) { loggedOnce = true; LogW(L"gdiplus: draw status=%d", (int)st); }
    return st == Gdiplus::Ok;
}

static int g_dwCalls[8] = {0};

class CDwTextRenderer : public IDWriteTextRenderer
{
public:
    CDwTextRenderer(IDWriteBitmapRenderTarget* rt, FLOAT ppd) : m_ref(1), m_rt(rt), m_ppd(ppd) {}

    IFACEMETHOD_(ULONG, AddRef)() { return ++m_ref; }
    IFACEMETHOD_(ULONG, Release)() { ULONG r = --m_ref; if (!r) delete this; return r; }
    IFACEMETHOD(QueryInterface)(REFIID riid, void** ppv)
    {
        ++g_dwCalls[0];
        *ppv = static_cast<IDWriteTextRenderer*>(this); AddRef(); return S_OK;
    }
    IFACEMETHOD(IsPixelSnappingDisabled)(void*, BOOL* disabled) { ++g_dwCalls[1]; *disabled = FALSE; return S_OK; }
    IFACEMETHOD(GetCurrentTransform)(void*, DWRITE_MATRIX* m)
    {
        ZeroMemory(m, sizeof(*m)); m->m11 = 1.0f; m->m22 = 1.0f; return S_OK;
    }
    IFACEMETHOD(GetPixelsPerDip)(void*, FLOAT* ppd) { ++g_dwCalls[2]; *ppd = m_ppd; return S_OK; }
    IFACEMETHOD(DrawGlyphRun)(void*, FLOAT bx, FLOAT by, DWRITE_MEASURING_MODE mode,
                              const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*,
                              IUnknown*)
    {
        RECT bb = {0, 0, 0, 0};
        HRESULT hr = m_rt->DrawGlyphRun(bx, by, mode, run, nullptr, g_cfg.textColor, &bb);
        ++g_dwCalls[3];
        if (FAILED(hr)) { ++g_dwCalls[4]; g_dwCalls[5] = (int)hr; }
        return hr;
    }
    IFACEMETHOD(DrawUnderline)(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) { return S_OK; }
    IFACEMETHOD(DrawStrikethrough)(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) { return S_OK; }
    IFACEMETHOD(DrawInlineObject)(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) { return S_OK; }

private:
    ULONG m_ref;
    IDWriteBitmapRenderTarget* m_rt;
    FLOAT m_ppd;
};

static IDWriteFactory* g_dw = nullptr;
static bool g_dwTried = false;
static void LogW(const wchar_t* fmt, ...);

// returns true when the text was drawn + blitted back
static bool DrawTextDWrite(HDC dc, int x, int y, int w, int h, const wchar_t* txt)
{
    if (!g_dwTried) {
        g_dwTried = true;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, kIID_IDWriteFactory, (IUnknown**)&g_dw))) g_dw = nullptr;
        LogW(L"dwrite: factory=%d", g_dw ? 1 : 0);
    }
    if (!g_dw || w <= 0 || h <= 0 || !txt || !*txt) return false;

    LOGFONTW lf; ZeroMemory(&lf, sizeof(lf));
    HFONT hf = (HFONT)GetCurrentObject(dc, OBJ_FONT);
    if (!hf || GetObjectW(hf, sizeof(lf), &lf) == 0) return false;

    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    if (dpi <= 0) dpi = 96;
    FLOAT ppd = dpi / 96.0f;
    int em = lf.lfHeight < 0 ? -lf.lfHeight : lf.lfHeight;   // lfHeight<0 => em height in px
    if (em <= 0) return false;

    IDWriteGdiInterop* interop = nullptr;
    HRESULT hrI = g_dw->GetGdiInterop(&interop);
    if (FAILED(hrI) || !interop) { LogW(L"dw: interop hr=0x%08x", (unsigned)hrI); return false; }

    IDWriteBitmapRenderTarget* rt = nullptr;
    HRESULT hr = interop->CreateBitmapRenderTarget(dc, (UINT32)w, (UINT32)h, &rt);
    interop->Release();
    if (FAILED(hr) || !rt) { LogW(L"dw: rt hr=0x%08x w=%d h=%d", (unsigned)hr, w, h); return false; }

    bool ok = false;
    IDWriteTextFormat* fmt = nullptr;
    HRESULT hrF = HRESULT_FROM_WIN32(1);
    if (SUCCEEDED(hrF = g_dw->CreateTextFormat(lf.lfFaceName, nullptr,
            lf.lfWeight >= 700 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            (FLOAT)em * 96.0f / (FLOAT)dpi, L"zh-cn", &fmt)) && fmt)
    {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        IDWriteTextLayout* layout = nullptr;
        HRESULT hrL = g_dw->CreateTextLayout(txt, (UINT32)wcslen(txt), fmt, (FLOAT)w, (FLOAT)h, &layout);
        if (FAILED(hrL)) LogW(L"dw: layout hr=0x%08x", (unsigned)hrL);
        if (SUCCEEDED(hrL) && layout)
        {
            DWRITE_TEXT_METRICS tm; ZeroMemory(&tm, sizeof(tm));
            HRESULT hrM = layout->GetMetrics(&tm);
            LogW(L"dw: lm hr=0x%08x maxw=%.1f layw=%.1f layh=%.1f", (unsigned)hrM, layout->GetMaxWidth(), tm.width, tm.height);
            HDC mem = rt->GetMemoryDC();
            BitBlt(mem, 0, 0, w, h, dc, x, y, SRCCOPY);      // 先把已有底色拷进去 -> AA 混的是真实底色
            rt->SetPixelsPerDip(ppd);
            CDwTextRenderer renderer(rt, ppd);
            HRESULT hrD = layout->Draw(&renderer, nullptr, 0.0f, 0.0f);
            int bb2 = mem ? BitBlt(dc, x, y, w, h, mem, 0, 0, SRCCOPY) : 0;
            LogW(L"dw: draw hr=0x%08x bb=%d qi=%d snap=%d ppd=%d glyph=%d fail=%d hr2=0x%08x",
                 (unsigned)hrD, bb2, g_dwCalls[0], g_dwCalls[1], g_dwCalls[2], g_dwCalls[3], g_dwCalls[4], (unsigned)g_dwCalls[5]);
            ok = SUCCEEDED(hrD) && bb2 != 0;
            layout->Release();
        }
        fmt->Release();
    }
    if (!ok) LogW(L"dw: textformat/layout/draw failed hrF=0x%08x face=%ls em=%d", (unsigned)hrF, lf.lfFaceName, em);
    rt->Release();
    return ok;
}

static unsigned char kCovLut[256];
static void InitCovLut()
{
    if (kCovLut[1]) return;
    for (int i = 0; i < 256; ++i) {
        double v = i / 255.0;
        double o = pow(v, 0.72) * 255.0;     // <1 -> thicker/brighter coverage => bolder strokes
        if (o > 255.0) o = 255.0;
        kCovLut[i] = (unsigned char)(i == 0 ? 0 : (i == 255 ? 255 : o));
    }
}

static void DrawBlendedText(HDC dc, int x, int y, int w, int h, const wchar_t* txt)
{
    static int path = -1;   // 0 = gdi+, 1 = dwrite, 2 = mask
    if (path < 0) {
        if (DrawTextGdiPlus(dc, x, y, w, h, txt)) { path = 0; LogW(L"text path: gdiplus"); return; }
        if (DrawTextDWrite(dc, x, y, w, h, txt)) { path = 1; LogW(L"text path: dwrite"); return; }
        path = 2; LogW(L"text path: mask");
    }
    if (path == 0) { DrawTextGdiPlus(dc, x, y, w, h, txt); return; }
    if (path == 1) { DrawTextDWrite(dc, x, y, w, h, txt); return; }
    InitCovLut();
    if (w <= 0 || h <= 0 || !txt || !*txt) return;
    HFONT srcFont = (HFONT)GetCurrentObject(dc, OBJ_FONT);
    LOGFONTW lf; HFONT maskFont = NULL;
    if (srcFont && GetObjectW(srcFont, sizeof(lf), &lf) == (int)sizeof(lf)) {
        static bool loggedFont = false;
        if (!loggedFont) { loggedFont = true;
            LogW(L"dc font: face=%ls h=%d w=%d weight=%d italic=%d quality=%d charset=%d",
                 lf.lfFaceName, lf.lfHeight, lf.lfWidth, lf.lfWeight, lf.lfItalic, lf.lfQuality, lf.lfCharSet); }
        lf.lfQuality = CLEARTYPE_QUALITY;     // ClearType: crisper stems, like TM's D2D text
        maskFont = CreateFontIndirectW(&lf);
    }
    void* bits = NULL;
    BITMAPINFO bi; ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;              // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC mdc = CreateCompatibleDC(dc);
    HBITMAP mbmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (mdc && mbmp && bits) {
        HGDIOBJ oldBmp = SelectObject(mdc, mbmp);
        HGDIOBJ oldFnt = maskFont ? SelectObject(mdc, maskFont) : NULL;
        SetBkMode(mdc, OPAQUE);
        SetBkColor(mdc, RGB(0, 0, 0));
        SetTextColor(mdc, g_cfg.textColor);
        RECT rcm = { 0, 0, w, h };
        DrawTextW(mdc, txt, -1, &rcm, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        const unsigned char* pb = (const unsigned char*)bits;
        for (int yy = 0; yy < h; ++yy) {
            for (int xx = 0; xx < w; ++xx) {
                // ClearType writes subpixel values (B/G/R differ); the strongest channel is the
                // glyph coverage.  Then a mild gamma boost matches the stem weight of TM's text.
                int b2 = pb[(yy * w + xx) * 4], g2 = pb[(yy * w + xx) * 4 + 1], r2 = pb[(yy * w + xx) * 4 + 2];
                int cov = b2 > g2 ? (b2 > r2 ? b2 : r2) : (g2 > r2 ? g2 : r2);
                if (cov < 4) continue;
                cov = kCovLut[cov];                  // gamma: match the stroke weight of TM's D2D text
                COLORREF dst = GetPixel(dc, x + xx, y + yy);
                if (dst == CLR_INVALID) continue;
                int dr = GetRValue(dst), dg = GetGValue(dst), db = GetBValue(dst);
                SetPixel(dc, x + xx, y + yy,
                         RGB(dr + (255 - dr) * cov / 255,
                             dg + (255 - dg) * cov / 255,
                             db + (255 - db) * cov / 255));
            }
        }
        if (oldFnt) SelectObject(mdc, oldFnt);
        SelectObject(mdc, oldBmp);
    }
    if (mbmp) DeleteObject(mbmp);
    if (mdc) DeleteDC(mdc);
    if (maskFont) DeleteObject(maskFont);
}

static const bool kDrawOwnText = true;
static const bool kDrawNothing = false;  // probe switch (false = normal drawing)

class CBatteryItem : public IPluginItem
{
public:
    const wchar_t* GetItemName() const override { return L"\u9F20\u6807\u7535\u91CF"; }
    const wchar_t* GetItemId() const override { return L"mouse_battery"; }
    const wchar_t* GetItemLableText() const override { return L""; }
    const wchar_t* GetItemValueText() const override
    {
        EnterCriticalSection(&g_stateCs);
        if (g_battPct < 0) wcscpy(m_value, L"--");
        else swprintf(m_value, 64, L"%s%d%%", g_battCharging ? L"\u26A1" : L"", g_battPct);
        LeaveCriticalSection(&g_stateCs);
        return m_value;
    }
    const wchar_t* GetItemValueSampleText() const override { return L"\u26A1100%"; }

    bool IsCustomDraw() const override { return true; }
    int GetItemWidth() const override { return kBatteryItemWidth; }

    // tight: measured width of the widest value (⚡100%) + small padding
    int GetItemWidthEx(void* hDC) const override
    {
        HDC dc = (HDC)hDC;
        if (!dc) return 0;
        int pad = 0, textW = 0;
        if (!MeasureBatteryText(dc, &pad, &textW)) return 0;
        return textW + pad * 2;
    }

    void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) override
    {
        HDC dc = (HDC)hDC;
        if (!dc || w <= 0 || h <= 0) return;

        int pct = -1, charging = 0;
        EnterCriticalSection(&g_stateCs);
        pct = g_battPct;
        charging = g_battCharging;
        LeaveCriticalSection(&g_stateCs);
        if (pct > 100) pct = 100;

        if (kDrawNothing) return;
        int dpi = GetDeviceCaps(dc, LOGPIXELSY);
        if (dpi <= 0) dpi = 96;

        // ---- native-style background fill: solid rectangle drawn from the LEFT,
        //      full item height, width proportional to the value.  The unfilled
        //      right part is left untouched so the real taskbar shows through,
        //      exactly like the native CPU/内存/硬盘 status bars (no separate track).
        if (g_cfg.batteryFill && pct > 0) {
            int fillW = (int)((long)w * pct / 100);
            if (fillW > w) fillW = w;
            if (fillW > 0) {
                RECT rcFill = { x, y, x + fillW, y + h };
                HBRUSH br = CreateSolidBrush(g_cfg.battColor);
                if (br) { FillRect(dc, &rcFill, br); DeleteObject(br); }
            }
        }

        // ---- text on top, right-aligned; ⚡ immediately left of the number ----
        wchar_t txt[32];
        if (pct < 0) wcscpy(txt, L"--");
        else if (charging) swprintf(txt, 32, L"\u26A1%d%%", pct);
        else swprintf(txt, 32, L"%d%%", pct);

        static bool loggedOnce = false;
        if (!loggedOnce) {
            loggedOnce = true;
            int pad = 0, textW = 0; MeasureBatteryText(dc, &pad, &textW);
            LogW(L"draw: w=%d h=%d dpi=%d pct=%d charging=%d text=%d", w, h, dpi, pct, charging, textW);
        }

        DrawBlendedText(dc, x, y, w, h, txt);

    }

private:
    mutable wchar_t m_value[64] = L"--";
};

class CDpiItem : public IPluginItem
{
public:
    const wchar_t* GetItemName() const override { return L"\u9F20\u6807DPI"; }
    const wchar_t* GetItemId() const override { return L"mouse_dpi"; }
    const wchar_t* GetItemLableText() const override { return L"DPI: "; }
    const wchar_t* GetItemValueText() const override
    {
        EnterCriticalSection(&g_stateCs);
        wcsncpy(m_value, g_dpiValue, 63);
        LeaveCriticalSection(&g_stateCs);
        return m_value;
    }
    const wchar_t* GetItemValueSampleText() const override { return L"18000"; }

    bool IsCustomDraw() const override { return true; }
    int GetItemWidth() const override { return kDpiItemWidth; }

    // Right-clicking the item is left to the host: it opens its own context menu,
    // which already contains one entry per DPI preset (see the command API of
    // CMousePlugin).  Building a popup menu ourselves from inside the host's
    // mouse handler proved fragile, so we only log the event.
    int OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) override
    {
        (void)hWnd; (void)flag;
        if (type == MT_RCLICKED) {
            int count = 0, active = -1;
            EnterCriticalSection(&g_stateCs);
            count = g_dpiCodeCount;
            active = g_dpiActiveIdx;
            LeaveCriticalSection(&g_stateCs);
            LogW(L"rclick dpi item at %d,%d presets=%d active=%d", x, y, count, active);
        }
        return 0;   // host shows its own menu
    }

    // fixed width: widest plausible value, so changing digits never resizes the item
    int GetItemWidthEx(void* hDC) const override
    {
        HDC dc = (HDC)hDC;
        if (!dc) return 0;
        TEXTMETRICW tm{};
        SIZE sz{};
        if (!GetTextMetricsW(dc, &tm)) return 0;
        if (!GetTextExtentPoint32W(dc, L"DPI 18000", 9, &sz)) return 0;
        int s = tm.tmHeight > 0 ? tm.tmHeight : 12;
        int pad = (s + 6) / 12; if (pad < 1) pad = 1;
        return sz.cx + pad * 2;
    }

    void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) override
    {
        HDC dc = (HDC)hDC;
        if (!dc || w <= 0 || h <= 0) return;
        wchar_t val[64];
        EnterCriticalSection(&g_stateCs);
        wcsncpy(val, g_dpiValue, 63);
        val[63] = 0;
        LeaveCriticalSection(&g_stateCs);

        int dpi = GetDeviceCaps(dc, LOGPIXELSY);
        if (dpi <= 0) dpi = 96;
        int padR = S96(1, dpi);

        // one tight run, no colon, right-aligned to the item edge
        wchar_t txt[80];
        swprintf(txt, 80, L"DPI %s", val);

        // full-width background whose HUE encodes the DPI value: green at the low end,
        // through yellow, to red at the top of the range.  (Read-only: we never set DPI.)
        int cur = _wtoi(val);   // "--" -> 0 -> no fill
        if (g_cfg.dpiFill && cur > 0) {
            if (cur > g_cfg.dpiMax) cur = g_cfg.dpiMax;
            double t = (double)(cur - g_cfg.dpiMin) / (double)(g_cfg.dpiMax - g_cfg.dpiMin);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            double hue = g_cfg.hueLow + (g_cfg.hueHigh - g_cfg.hueLow) * t;   // 140 -> 0 (deg)
            COLORREF col = HsvToRgb(hue, g_cfg.sat, g_cfg.val);
            RECT rcFill = { x, y, x + w, y + h };                      // 直接铺满整个项
            HBRUSH br = CreateSolidBrush(col);
            if (br) { FillRect(dc, &rcFill, br); DeleteObject(br); }
            static bool loggedHue = false;
            if (!loggedHue) { loggedHue = true; LogW(L"dpi hue: dpi=%d t=%.2f hue=%.0f rgb=%d,%d,%d", cur, t, hue, GetRValue(col), GetGValue(col), GetBValue(col)); }
        }

        DrawBlendedText(dc, x, y, w - padR, h, txt);
    }

private:
    mutable wchar_t m_value[64] = L"--";
};

class CMousePlugin : public ITMPlugin
{
public:
    static CMousePlugin& Instance()
    {
        static CMousePlugin inst;
        return inst;
    }

    IPluginItem* GetItem(int index) override
    {
        if (index == 0) return &m_battery;
        if (index == 1) return &m_dpi;
        return nullptr;
    }

    void DataRequired() override
    {
        static bool first = true;
        if (first) {
            first = false;
            LogW(L"DataRequired (first call)");
        }
        EnsureWorker();
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override
    {
        switch (index) {
        case TMI_NAME: return L"MouseMonitor";
        case TMI_DESCRIPTION: return L"\u9F20\u6807\u7535\u91CF\u4E0EDPI\uFF08\u8D5B\u777F\u58EB SteelSeries HID + GG\uFF09";
        case TMI_AUTHOR: return L"schaefer";
        case TMI_COPYRIGHT: return L"MIT License";
        case TMI_VERSION: return L"1.2.1";
        case TMI_URL: return L"https://github.com/zhongyang219/TrafficMonitorPlugins";
        default: return L"";
        }
    }

    const wchar_t* GetTooltipInfo() override
    {
        EnterCriticalSection(&g_stateCs);
        wcsncpy(m_tip, g_tooltip, 255);
        LeaveCriticalSection(&g_stateCs);
        return m_tip;
    }

    // ---- plugin commands: one per DPI preset, shown in the host's context menu ----
    int GetCommandCount() override
    {
        EnterCriticalSection(&g_stateCs);
        int n = g_dpiCodeCount;
        LeaveCriticalSection(&g_stateCs);
        return n;
    }

    const wchar_t* GetCommandName(int index) override
    {
        if (index < 0 || index >= 8) return nullptr;
        long code = 0; int count = 0, active = -1;
        EnterCriticalSection(&g_stateCs);
        count = g_dpiCodeCount;
        active = g_dpiActiveIdx;
        if (index < count) code = g_dpiCodes[index];
        LeaveCriticalSection(&g_stateCs);
        if (index >= count || count <= 0) return nullptr;
        int cpi = CodeToCpi(code);
        if (cpi > 0) swprintf(m_cmdName[index], 48, L"DPI %d", cpi);
        else swprintf(m_cmdName[index], 48, L"DPI code %ld", code);
        return m_cmdName[index];
    }

    int IsCommandChecked(int index) override
    {
        EnterCriticalSection(&g_stateCs);
        int active = g_dpiActiveIdx;
        LeaveCriticalSection(&g_stateCs);
        return index == active ? 1 : 0;
    }

    void OnPluginCommand(int index, void* hWnd, void* para) override
    {
        (void)hWnd; (void)para;
        LogW(L"command %d selected", index);
        SetDpiLevel(index);
    }

    void OnInitialize(ITrafficMonitor* app) override
    {
        (void)app;
        LogW(L"OnInitialize called");
    }

private:
    CBatteryItem m_battery;
    CDpiItem m_dpi;
    mutable wchar_t m_tip[256] = L"";
    wchar_t m_cmdName[8][48] = {};
};

// ------------------------------------------------------------------ exports ---
extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance(void)
{
    static bool inited = false;
    if (!inited) {
        InitializeCriticalSection(&g_stateCs);
        InitializeCriticalSection(&g_logCs);
        LoadSettings();
        // Pin our own module so a running worker thread can never run after the
        // host calls FreeLibrary on us (process exit still tears everything down).
        HMODULE self = NULL;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&TMPluginGetInstance, &self);
        inited = true;
    }
    LogW(L"TMPluginGetInstance called");
    return &CMousePlugin::Instance();
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = (HMODULE)hinst;
        DisableThreadLibraryCalls(hinst);
    }
    if (reason == DLL_PROCESS_DETACH) {
        StopWorker();
    }
    return TRUE;
}