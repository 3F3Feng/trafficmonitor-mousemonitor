// Probe v4: switch the active DPI preset on the config collection (usage page
// 0xFFC0) and watch the vendor event collection (0xFFC1) for the 0xAD
// notification, which is the mouse's own confirmation that its active CPI level
// changed.  Optionally sends 0x51 0x00 (save to onboard flash) afterwards.
//
// usage: probe_dpi.exe <selected> <count> <code1> [code2 ...] [--save] [--wake]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct Dev { std::wstring path; USHORT pid = 0; };

static std::vector<Dev> Enumerate(USHORT vid)
{
    std::vector<Dev> out;
    GUID hidGuid;
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return out;
    for (DWORD i = 0; i < 64; i++) {
        SP_DEVICE_INTERFACE_DATA ifData{}; ifData.cbSize = sizeof(ifData);
        if (!SetupDiEnumDeviceInterfaces(devInfo, NULL, &hidGuid, i, &ifData)) break;
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, NULL, 0, &needed, NULL);
        if (needed == 0) continue;
        std::vector<BYTE> buf(needed);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, needed, NULL, NULL)) continue;
        HANDLE h = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES attr{}; attr.Size = sizeof(attr);
        if (HidD_GetAttributes(h, &attr) && attr.VendorID == vid) {
            PHIDP_PREPARSED_DATA pp = NULL;
            if (HidD_GetPreparsedData(h, &pp) && pp) {
                HIDP_CAPS caps{};
                if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                    printf("iface usage=%04X/%02X in=%u out=%u %ls\n", caps.UsagePage, caps.Usage,
                           caps.InputReportByteLength, caps.OutputReportByteLength, detail->DevicePath);
                    Dev d; d.path = detail->DevicePath; d.pid = attr.ProductID;
                    out.push_back(d);
                }
                HidD_FreePreparsedData(pp);
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return out;
}

struct EvArg { HANDLE h; HANDLE stop; int* ad; };
static volatile LONG g_evtSeen = 0;

static DWORD WINAPI EventThread(LPVOID p)
{
    EvArg* a = (EvArg*)p;
    a->h = a->h;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (;;) {
        if (WaitForSingleObject(a->stop, 0) == WAIT_OBJECT_0) break;
        OVERLAPPED ov{}; ov.hEvent = ev;
        BYTE in[65] = {0}; DWORD got = 0;
        ResetEvent(ev);
        if (!ReadFile(a->h, in, sizeof(in), &got, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            if (WaitForSingleObject(ev, 300) != WAIT_OBJECT_0) { CancelIo(a->h); continue; }
            if (!GetOverlappedResult(a->h, &ov, &got, FALSE)) break;
        }
        if (got == 0) continue;
        InterlockedIncrement(&g_evtSeen);
        printf("  evt(%lu):", got);
        for (DWORD k = 0; k < got && k < 12; k++) printf(" %02X", in[k]);
        printf("\n");
        fflush(stdout);
        if (in[0] == 0xAD) {
            printf("  >>> CPI LEVEL EVENT: count=%u active=%u\n", in[1], in[2]);
            fflush(stdout);
            if (a->ad) *a->ad = (int)in[2];
        }
    }
    CloseHandle(ev);
    return 0;
}

static bool OverlappedWrite(HANDLE h, HANDLE ev, const BYTE* buf, DWORD len)
{
    DWORD written = 0;
    OVERLAPPED ow{}; ow.hEvent = ev;
    BOOL ok = WriteFile(h, buf, len, &written, &ow);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        WaitForSingleObject(ev, 600);
        ok = GetOverlappedResult(h, &ow, &written, FALSE);
    }
    printf("  write=%d written=%lu err=%lu\n", ok ? 1 : 0, written, ok ? 0UL : GetLastError());
    fflush(stdout);
    return ok != 0;
}

// drain whatever is queued so an old reply cannot be mistaken for the new ACK
static void Drain(HANDLE h, HANDLE ev, DWORD ms)
{
    DWORD deadline = GetTickCount() + ms;
    while (GetTickCount() < deadline) {
        OVERLAPPED ov{}; ov.hEvent = ev;
        BYTE in[65] = {0}; DWORD got = 0;
        ResetEvent(ev);
        if (!ReadFile(h, in, sizeof(in), &got, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            if (WaitForSingleObject(ev, 60) != WAIT_OBJECT_0) { CancelIo(h); continue; }
            if (!GetOverlappedResult(h, &ov, &got, FALSE)) break;
        }
        if (got == 0) continue;
        printf("  drain:");
        for (DWORD k = 0; k < got && k < 10; k++) printf(" %02X", in[k]);
        printf("\n");
    }
    fflush(stdout);
}

static void ListenBoth(const std::wstring& cfgPath, const std::wstring& evtPath, int seconds)
{
    HANDLE hc = CreateFileW(cfgPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    HANDLE he = INVALID_HANDLE_VALUE;
    if (!evtPath.empty())
        he = CreateFileW(evtPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    printf("listening %d s on cfg + evt...\n", seconds);
    fflush(stdout);
    DWORD end = GetTickCount() + (DWORD)seconds * 1000;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    while (GetTickCount() < end) {
        HANDLE hs[2] = { hc, he };
        for (int i = 0; i < 2; i++) {
            HANDLE h = hs[i];
            if (h == INVALID_HANDLE_VALUE) continue;
            OVERLAPPED ov{}; ov.hEvent = ev;
            BYTE in[65] = {0}; DWORD got = 0;
            ResetEvent(ev);
            if (!ReadFile(h, in, sizeof(in), &got, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) continue;
                if (WaitForSingleObject(ev, 20) != WAIT_OBJECT_0) { CancelIo(h); continue; }
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) continue;
            }
            if (got == 0) continue;
            printf("  %s:", i == 0 ? "cfg" : "evt");
            for (DWORD k = 0; k < got && k < 12; k++) printf(" %02X", in[k]);
            printf("\n");
            fflush(stdout);
        }
    }
    CloseHandle(ev);
    if (hc != INVALID_HANDLE_VALUE) CloseHandle(hc);
    if (he != INVALID_HANDLE_VALUE) CloseHandle(he);
}

int main(int argc, char** argv)
{
    if (argc >= 3 && strcmp(argv[1], "--listen") == 0) {
        int secs = atoi(argv[2]);
        std::vector<Dev> devs = Enumerate(0x1038);
        std::wstring cfgPath, evtPath;
        for (auto& d : devs) {
            HANDLE h = CreateFileW(d.path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h == INVALID_HANDLE_VALUE) continue;
            PHIDP_PREPARSED_DATA pp = NULL;
            if (HidD_GetPreparsedData(h, &pp) && pp) {
                HIDP_CAPS caps{};
                if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                    if (caps.UsagePage == 0xFFC0) cfgPath = d.path;
                    if (caps.UsagePage == 0xFFC1) evtPath = d.path;
                }
                HidD_FreePreparsedData(pp);
            }
            CloseHandle(h);
        }
        if (cfgPath.empty()) { printf("config collection not found\n"); return 1; }
        ListenBoth(cfgPath, evtPath, secs);
        printf("done\n");
        return 0;
    }
    if (argc < 4) {
        printf("usage: probe_dpi.exe <selected> <count> <code1> [code2...] [--save] [--wake]\n");
        return 2;
    }
    int selected = atoi(argv[1]);
    int count = atoi(argv[2]);
    if (count < 1 || count > 5 || selected < 0 || selected >= count) { printf("bad args\n"); return 2; }
    std::vector<int> codes;
    for (int i = 0; i < count; i++) codes.push_back(atoi(argv[3 + i]));
    bool save = false, wake = false;
    for (int i = 3 + count; i < argc; i++) {
        if (strcmp(argv[i], "--save") == 0) save = true;
        if (strcmp(argv[i], "--wake") == 0) wake = true;
    }

    std::vector<Dev> devs = Enumerate(0x1038);
    std::wstring cfgPath, evtPath;
    USHORT pid = 0;
    for (auto& d : devs) {
        HANDLE h = CreateFileW(d.path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        PHIDP_PREPARSED_DATA pp = NULL;
        if (HidD_GetPreparsedData(h, &pp) && pp) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                if (caps.UsagePage == 0xFFC0) { cfgPath = d.path; pid = d.pid; }
                if (caps.UsagePage == 0xFFC1) evtPath = d.path;
            }
            HidD_FreePreparsedData(pp);
        }
        CloseHandle(h);
    }
    if (cfgPath.empty()) { printf("config collection not found\n"); return 1; }
    printf("pid=0x%04X cfg=%ls\nevt=%ls\n", pid, cfgPath.c_str(), evtPath.empty() ? L"(none)" : evtPath.c_str());

    HANDLE hEvt = INVALID_HANDLE_VALUE, stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE th = NULL; EvArg arg{}; static int adLevel = -1;
    if (!evtPath.empty()) {
        hEvt = CreateFileW(evtPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (hEvt != INVALID_HANDLE_VALUE) {
            arg.h = hEvt; arg.stop = stop; arg.ad = &adLevel;
            th = CreateThread(NULL, 0, EventThread, &arg, 0, NULL);
        }
    }

    HANDLE h = CreateFileW(cfgPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) { printf("open cfg err=%lu\n", GetLastError()); return 1; }
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);

    Drain(h, ev, 250);

    if (wake) {
        BYTE w[65] = {0};
        w[0] = 0x00;
        w[1] = (pid == 0x1854) ? 0x92 : 0xD2;
        printf("wake (battery query %02X):\n", w[1]);
        OverlappedWrite(h, ev, w, sizeof(w));
        Drain(h, ev, 300);
    }

    BYTE buf[65] = {0};
    buf[0] = 0x00;
    buf[1] = (pid == 0x1854) ? 0x2D : 0x6D;
    buf[2] = (BYTE)count;
    buf[3] = (BYTE)selected;
    for (int i = 0; i < count; i++) buf[4 + i] = (BYTE)codes[i];
    printf("tx:");
    for (int i = 0; i < 4 + count; i++) printf(" %02X", buf[i]);
    printf("\n");
    fflush(stdout);

    bool acked = false;
    for (int attempt = 0; attempt < 3 && !acked; attempt++) {
        printf("attempt %d:\n", attempt);
        OverlappedWrite(h, ev, buf, sizeof(buf));
        DWORD deadline = GetTickCount() + 400;
        while (GetTickCount() < deadline) {
            OVERLAPPED ov{}; ov.hEvent = ev;
            BYTE in[65] = {0}; DWORD got = 0;
            ResetEvent(ev);
            if (!ReadFile(h, in, sizeof(in), &got, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForSingleObject(ev, 80) != WAIT_OBJECT_0) { CancelIo(h); break; }
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) break;
            }
            if (got == 0) continue;
            printf("  ack:");
            for (DWORD k = 0; k < got && k < 10; k++) printf(" %02X", in[k]);
            printf("\n");
            fflush(stdout);
            if (got >= 2 && in[1] == buf[1]) { acked = true; break; }
        }
        if (!acked) Sleep(200);
    }
    printf("acked=%d\n", acked ? 1 : 0);

    if (save) {
        BYTE s[65] = {0};
        s[0] = 0x00;
        s[1] = (pid == 0x1854) ? 0x11 : 0x51;
        s[2] = 0x00;
        printf("save (0x%02X 0x00):\n", s[1]);
        OverlappedWrite(h, ev, s, sizeof(s));
        Drain(h, ev, 300);
    }

    // let the event interface report anything the mouse sends back
    Sleep(2500);
    if (th) { SetEvent(stop); WaitForSingleObject(th, 600); CloseHandle(th); }
    printf("event reports seen=%ld ad_level=%d\n", (long)g_evtSeen, adLevel);
    CloseHandle(stop);
    CloseHandle(ev);
    CloseHandle(h);
    if (hEvt != INVALID_HANDLE_VALUE) CloseHandle(hEvt);
    return 0;
}
