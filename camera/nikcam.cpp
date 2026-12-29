// nikcam: the only program that talks to the camera. One camera, one command at a time.
//
//   nikcam.exe LOG_FILE
//
// stdin   one command per line, tab separated:   ID <tab> COMMAND <tab> ARG ...      (UTF-8)
// stdout  packets: 'N' 'K' type 0, u32 length, payload
//           type 'J'  a JSON object: {"id":..,"ok":..} answers a command, {"event":..} is unsolicited
//           type 'F'  a live view frame: u32 JSON length, JSON (the frame's header), JPEG bytes
// stdin closing ends the program, so it never outlives its parent.
//
//   nikcam.exe mtp OPERATION [PARAMETER ...]        numbers, e.g.  nikcam.exe mtp 0x90C3 0
//
// Sends one command without data to the camera and prints the answer as one line of JSON.
//
// It does NOT use Nikon's SDK. It sends the camera's own commands (MTP, the protocol cameras speak over USB) through
// Windows Portable Devices, which is part of Windows and uses the driver Windows installs for every camera. Nikon's
// SDK crashed and hung at random in its own USB code ("Nikon SDK Crashes.md"); none of that code is loaded here.
// The commands and their numbers are Nikon's, from the Z5 II's command document that comes with the SDK.
//
// Every command to the camera is logged before it starts and after it returns, and each line goes straight to
// Windows, so the log shows what was in progress if this process is ever taken down.
#include <windows.h>
#include <werapi.h>
#include <PortableDeviceApi.h>
#include <PortableDevice.h>
#include <WpdMtpExtensions.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <io.h>
#include <math.h>
#include <fcntl.h>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "PortableDeviceGUIDs.lib")
#pragma comment(lib, "ole32.lib")

using std::string;
using std::vector;

// ---------------------------------------------------------------- log
static HANDLE g_log = INVALID_HANDLE_VALUE;

static void logf(const char* fmt, ...) {
    char line[2048];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = sprintf_s(line, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%5lu] ", t.wYear, t.wMonth, t.wDay,
                      t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    va_list a;
    va_start(a, fmt);
    int m = _vsnprintf_s(line + n, sizeof line - n - 2, _TRUNCATE, fmt, a);
    va_end(a);
    n = m < 0 ? (int)strlen(line) : n + m;
    line[n++] = '\r';
    line[n++] = '\n';
    DWORD w;
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, line, n, &w, NULL);
}

// ---------------------------------------------------------------- output
static HANDLE g_out;
static std::mutex g_outLock;

static void quitNow(UINT code) {
    logf("QUIT  %u", code);
    TerminateProcess(GetCurrentProcess(), code);
}

static void sendAll(const void* p, size_t n) {
    const char* c = (const char*)p;
    while (n) {
        DWORD w = 0;
        if (!WriteFile(g_out, c, (DWORD)n, &w, NULL)) quitNow(3);          // the parent is gone
        c += w;
        n -= w;
    }
}

static void packet(char type, const string& head, const void* body = NULL, size_t bodyLen = 0) {
    std::lock_guard<std::mutex> l(g_outLock);
    char h[8] = {'N', 'K', type, 0};
    uint32_t len = (uint32_t)(head.size() + bodyLen);
    memcpy(h + 4, &len, 4);
    sendAll(h, 8);
    sendAll(head.data(), head.size());
    if (bodyLen) sendAll(body, bodyLen);
}

static string q(const string& s) {
    string o = "\"";
    char b[8];
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 32) { sprintf_s(b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}

static string utf8(const wchar_t* w) {
    if (!w) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    string s(n ? n - 1 : 0, 0);
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, NULL, NULL);
    return s;
}

static std::wstring wide(const string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
    std::wstring w(n ? n - 1 : 0, 0);
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

static string num(double v) { char b[40]; sprintf_s(b, "%.10g", v); return b; }
static string hex(unsigned long v) { char b[20]; sprintf_s(b, "0x%04lx", v); return b; }

struct Fail { int code; string text; };

// ---------------------------------------------------------------- the camera's commands and answers
enum : ULONG {
    OP_GetObjectInfo = 0x1008, OP_GetObject = 0x1009, OP_GetDevicePropDesc = 0x1014, OP_SetDevicePropValue = 0x1016,
    OP_InitiateCaptureRecInSdram = 0x90C0, OP_AfDrive = 0x90C1, OP_DeleteImagesInSdram = 0x90C3, OP_DeviceReady = 0x90C8,
    OP_AfAndCaptureRecInSdram = 0x90CB, OP_StartLiveView = 0x9201, OP_EndLiveView = 0x9202, OP_MfDrive = 0x9204,
    OP_ChangeAfArea = 0x9205, OP_AfDriveCancel = 0x9206, OP_GetEventEx = 0x941C, OP_GetLiveViewImageEx = 0x9428,
    OP_GetDevicePropDescEx = 0x943A, OP_SetDevicePropValueEx = 0x943C,
};
enum : ULONG {
    RC_OK = 0x2001, RC_Busy = 0x2019, RC_OutOfFocus = 0xA002, RC_NotLiveView = 0xA00B, RC_MfDriveEnd = 0xA00C, RC_MfDriveShort = 0xA00E,
    RC_BulbBusy = 0xA200, RC_SilentBusy = 0xA201,
};
enum : ULONG { EV_DevicePropChanged = 0x4006, EV_ObjectAddedInSdram = 0xC101, EV_CaptureCompleteRecInSdram = 0xC102 };

static const char* answerName(ULONG c) {
    switch (c) {
    case 0x2001: return "OK";
    case 0x2002: return "general error";
    case 0x2003: return "the session is not open";
    case 0x2005: return "the camera doesn't support this command";
    case 0x2006: return "the camera doesn't support this parameter";
    case 0x2007: return "the transfer was not completed";
    case 0x2009: return "there is no such picture in the camera";
    case 0x200A: return "the camera doesn't have this setting";
    case 0x200C: return "the memory card is full";
    case 0x200F: return "the camera does not allow this now";
    case 0x2019: return "the camera is busy";
    case 0x201B: return "the value has the wrong format";
    case 0x201C: return "the camera does not accept this value now";
    case 0x201D: return "the parameter is out of range";
    case 0xA001: return "the camera reports a hardware error";
    case 0xA002: return "out of focus";
    case 0xA003: return "the camera could not change its mode";
    case 0xA004: return "the camera is not in a state for this (lens, focus mode, battery or a warning on the camera)";
    case 0xA008: return "the shutter speed is Bulb";
    case 0xA00B: return "live view is not on";
    case 0xA00C: return "the focus reached the end of its travel";
    case 0xA00E: return "the focus could not move that far";
    case 0xA021: return "memory card error";
    case 0xA022: return "the memory card is not formatted";
    case 0xA200: return "a bulb exposure is running";
    case 0xA201: return "a silent exposure is running";
    case 0xA204: return "the shutter speed is Time";
    }
    return "the camera refused";
}

struct Reply { HRESULT hr = S_OK; ULONG code = 0; vector<ULONG> params; vector<BYTE> data; const char* where = ""; };

// ---------------------------------------------------------------- Windows Portable Devices
static IPortableDevice* g_dev = NULL;
static std::recursive_mutex g_mtp;                      // one command to the camera at a time
static std::atomic<unsigned> g_seq{0};
static bool g_connected = false;

static IPortableDeviceValues* wpdCommand(const PROPERTYKEY& k) {
    IPortableDeviceValues* c = NULL;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceValues, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&c)))) throw Fail{-2, "Windows could not prepare a command"};
    c->SetGuidValue(WPD_PROPERTY_COMMON_COMMAND_CATEGORY, k.fmtid);
    c->SetUnsignedIntegerValue(WPD_PROPERTY_COMMON_COMMAND_ID, k.pid);
    return c;
}

static void wpdParams(IPortableDeviceValues* c, ULONG op, const vector<ULONG>& p) {
    IPortableDevicePropVariantCollection* params = NULL;
    CoCreateInstance(CLSID_PortableDevicePropVariantCollection, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&params));
    c->SetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_OPERATION_CODE, op);
    for (ULONG x : p) {
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = x;
        params->Add(&v);
    }
    c->SetIPortableDevicePropVariantCollectionValue(WPD_PROPERTY_MTP_EXT_OPERATION_PARAMS, params);
    params->Release();
}

// Sends c and releases it. False (with r.hr and r.where) when Windows or the driver refused.
static bool wpdSend(IPortableDeviceValues* c, IPortableDeviceValues** res, Reply& r, const char* where) {
    *res = NULL;
    r.where = where;
    r.hr = g_dev ? g_dev->SendCommand(0, c, res) : E_HANDLE;
    c->Release();
    if (FAILED(r.hr)) return false;
    HRESULT done = E_FAIL;
    (*res)->GetErrorValue(WPD_PROPERTY_COMMON_HRESULT, &done);
    if (FAILED(done)) { r.hr = done; (*res)->Release(); *res = NULL; return false; }
    return true;
}

static void wpdAnswer(IPortableDeviceValues* res, Reply& r) {
    res->GetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_RESPONSE_CODE, &r.code);
    IPortableDevicePropVariantCollection* back = NULL;
    if (SUCCEEDED(res->GetIPortableDevicePropVariantCollectionValue(WPD_PROPERTY_MTP_EXT_RESPONSE_PARAMS, &back)) && back) {
        DWORD k = 0;
        back->GetCount(&k);
        for (DWORD i = 0; i < k; i++) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(back->GetAt(i, &v))) r.params.push_back(v.ulVal);
        }
        back->Release();
    }
}

static void wpdFinish(Reply& r, LPWSTR ctx) {
    IPortableDeviceValues* c = wpdCommand(WPD_COMMAND_MTP_EXT_END_DATA_TRANSFER), *res;
    c->SetStringValue(WPD_PROPERTY_MTP_EXT_TRANSFER_CONTEXT, ctx);
    CoTaskMemFree(ctx);
    if (!wpdSend(c, &res, r, "ending the transfer")) return;
    wpdAnswer(res, r);
    res->Release();
}

enum Phase { NoData, ReadData, WriteData };

// One command to the camera. Never throws: the caller looks at hr and code.
static Reply mtpRaw(Phase phase, ULONG op, const vector<ULONG>& p, const vector<BYTE>* out = NULL) {
    Reply r;
    std::lock_guard<std::recursive_mutex> l(g_mtp);
    IPortableDeviceValues* res;
    if (phase == NoData) {
        IPortableDeviceValues* c = wpdCommand(WPD_COMMAND_MTP_EXT_EXECUTE_COMMAND_WITHOUT_DATA_PHASE);
        wpdParams(c, op, p);
        if (!wpdSend(c, &res, r, "sending the command")) return r;
        wpdAnswer(res, r);
        res->Release();
        return r;
    }
    LPWSTR ctx = NULL;
    if (phase == ReadData) {
        IPortableDeviceValues* c = wpdCommand(WPD_COMMAND_MTP_EXT_EXECUTE_COMMAND_WITH_DATA_TO_READ);
        wpdParams(c, op, p);
        if (!wpdSend(c, &res, r, "sending the command")) return r;
        ULONG total = 0;
        res->GetStringValue(WPD_PROPERTY_MTP_EXT_TRANSFER_CONTEXT, &ctx);
        res->GetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_TRANSFER_TOTAL_DATA_SIZE, &total);
        res->Release();
        r.data.reserve(total);
        while (r.data.size() < total) {
            ULONG want = total - (ULONG)r.data.size();
            vector<BYTE> buf(want);
            c = wpdCommand(WPD_COMMAND_MTP_EXT_READ_DATA);
            c->SetStringValue(WPD_PROPERTY_MTP_EXT_TRANSFER_CONTEXT, ctx);
            c->SetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_TRANSFER_NUM_BYTES_TO_READ, want);
            c->SetBufferValue(WPD_PROPERTY_MTP_EXT_TRANSFER_DATA, buf.data(), want);
            if (!wpdSend(c, &res, r, "reading the data")) { CoTaskMemFree(ctx); return r; }
            BYTE* got = NULL;
            DWORD n = 0;
            res->GetBufferValue(WPD_PROPERTY_MTP_EXT_TRANSFER_DATA, &got, &n);
            ULONG said = n;
            res->GetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_TRANSFER_NUM_BYTES_READ, &said);
            if (said < n) n = said;
            if (got) { r.data.insert(r.data.end(), got, got + n); CoTaskMemFree(got); }
            res->Release();
            if (!n) break;
        }
        ULONG had = total;
        wpdFinish(r, ctx);
        if (SUCCEEDED(r.hr) && r.code == RC_OK && r.data.size() != had) { r.hr = E_FAIL; r.where = "reading the data (it came short)"; }
        return r;
    }
    IPortableDeviceValues* c = wpdCommand(WPD_COMMAND_MTP_EXT_EXECUTE_COMMAND_WITH_DATA_TO_WRITE);
    wpdParams(c, op, p);
    c->SetUnsignedLargeIntegerValue(WPD_PROPERTY_MTP_EXT_TRANSFER_TOTAL_DATA_SIZE, out->size());
    if (!wpdSend(c, &res, r, "sending the command")) return r;
    res->GetStringValue(WPD_PROPERTY_MTP_EXT_TRANSFER_CONTEXT, &ctx);
    res->Release();
    c = wpdCommand(WPD_COMMAND_MTP_EXT_WRITE_DATA);
    c->SetStringValue(WPD_PROPERTY_MTP_EXT_TRANSFER_CONTEXT, ctx);
    c->SetUnsignedIntegerValue(WPD_PROPERTY_MTP_EXT_TRANSFER_NUM_BYTES_TO_WRITE, (ULONG)out->size());
    c->SetBufferValue(WPD_PROPERTY_MTP_EXT_TRANSFER_DATA, (BYTE*)out->data(), (DWORD)out->size());
    if (!wpdSend(c, &res, r, "writing the data")) { CoTaskMemFree(ctx); return r; }
    res->Release();
    wpdFinish(r, ctx);
    return r;
}

// The same, logged. quiet: for what repeats many times a second (live view pictures, asking for events).
static Reply mtp(const string& what, Phase phase, ULONG op, const vector<ULONG>& p = {}, const vector<BYTE>* out = NULL, bool quiet = false) {
    unsigned n = ++g_seq;
    if (!quiet) logf("CALL  #%u %s", n, what.c_str());
    ULONGLONG t = GetTickCount64();
    Reply r = mtpRaw(phase, op, p, out);
    if (FAILED(r.hr)) logf("DONE  #%u %s: Windows error 0x%08lx while %s, %llu ms", n, what.c_str(), (unsigned long)r.hr, r.where, GetTickCount64() - t);
    else if (!quiet || (r.code != RC_OK && r.code != RC_Busy && r.code != RC_NotLiveView))
        logf("DONE  #%u %s: answer 0x%04lx, %zu bytes, %llu ms", n, what.c_str(), r.code, r.data.size(), GetTickCount64() - t);
    return r;
}

static void mustBeOk(const Reply& r, const string& what) {
    if (FAILED(r.hr)) { char b[80]; sprintf_s(b, " (Windows error 0x%08lx while %s)", (unsigned long)r.hr, r.where); throw Fail{-2, what + " failed" + b}; }
    if (r.code != RC_OK) throw Fail{(int)r.code, what + " failed: " + answerName(r.code) + " (" + hex(r.code) + ")"};
}

// A command that the camera may refuse for a moment while it is busy with the one before.
static Reply mtpPatient(const string& what, Phase phase, ULONG op, const vector<ULONG>& p = {}, const vector<BYTE>* out = NULL, int patienceMs = 3000) {
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        Reply r = mtp(what, phase, op, p, out);
        if (FAILED(r.hr) || r.code != RC_Busy || GetTickCount64() - t0 > (ULONGLONG)patienceMs) return r;
        Sleep(40);
    }
}

// ---------------------------------------------------------------- finding and opening the camera
struct Found { std::wstring id; string name; };

static vector<Found> findCameras() {
    vector<Found> out;
    IPortableDeviceManager* mgr = NULL;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceManager, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mgr)))) throw Fail{-2, "Windows could not list the connected devices"};
    mgr->RefreshDeviceList();
    DWORD n = 0;
    mgr->GetDevices(NULL, &n);
    vector<PWSTR> ids(n ? n : 1, NULL);
    if (n) mgr->GetDevices(ids.data(), &n);
    for (DWORD i = 0; i < n; i++) {
        std::wstring low = ids[i];
        for (auto& ch : low) ch = towlower(ch);
        if (low.find(L"vid_04b0") != std::wstring::npos) {                      // Nikon's USB vendor number
            wchar_t name[256] = L"";
            DWORD len = 256;
            if (FAILED(mgr->GetDeviceFriendlyName(ids[i], name, &len)) || !name[0]) { len = 256; mgr->GetDeviceDescription(ids[i], name, &len); }
            out.push_back({ids[i], utf8(name)});
        }
        CoTaskMemFree(ids[i]);
    }
    mgr->Release();
    return out;
}

static void openCamera(const std::wstring& id) {
    IPortableDeviceValues* client = NULL;
    IPortableDevice* dev = NULL;
    HRESULT hr;
    if (FAILED(hr = CoCreateInstance(CLSID_PortableDeviceValues, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&client))) ||
        FAILED(hr = CoCreateInstance(CLSID_PortableDeviceFTM, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dev))))
        throw Fail{-2, "Windows could not prepare the connection"};
    client->SetStringValue(WPD_CLIENT_NAME, L"nikcam");
    client->SetUnsignedIntegerValue(WPD_CLIENT_MAJOR_VERSION, 2);
    client->SetUnsignedIntegerValue(WPD_CLIENT_MINOR_VERSION, 0);
    client->SetUnsignedIntegerValue(WPD_CLIENT_REVISION, 0);
    hr = dev->Open(id.c_str(), client);
    client->Release();
    if (FAILED(hr)) { dev->Release(); char b[60]; sprintf_s(b, " (Windows error 0x%08lx)", (unsigned long)hr); throw Fail{-2, string("could not open the camera") + b}; }
    std::lock_guard<std::recursive_mutex> l(g_mtp);
    g_dev = dev;
}

static void closeCamera() {
    std::lock_guard<std::recursive_mutex> l(g_mtp);
    if (g_dev) { g_dev->Close(); g_dev->Release(); g_dev = NULL; }
}

// ---------------------------------------------------------------- reading the camera's data
struct Bytes {
    const BYTE* p;
    const BYTE* end;
    explicit Bytes(const vector<BYTE>& v) : p(v.data()), end(v.data() + v.size()) {}
    uint64_t u(int bytes) {
        if (p + bytes > end) throw Fail{-3, "the camera's answer was shorter than expected"};
        uint64_t v = 0;
        memcpy(&v, p, bytes);
        p += bytes;
        return v;
    }
    string text() {                                    // a count of characters, then 16-bit characters
        int n = (int)u(1);
        std::wstring w;
        for (int i = 0; i < n; i++) { wchar_t ch = (wchar_t)u(2); if (ch) w += ch; }
        return utf8(w.c_str());
    }
};

static int widthOf(int type) {
    switch (type) { case 1: case 2: return 1; case 3: case 4: return 2; case 5: case 6: return 4; case 7: case 8: return 8; }
    return 0;
}

// What the camera says about one of its settings.
struct Desc {
    int type = 0;
    bool canSet = false;
    uint64_t now = 0;
    string nowText;
    int form = 0;                                       // 1: a range, 2: a list of choices
    uint64_t low = 0, high = 0, step = 1;
    vector<uint64_t> values;
    vector<string> texts;
    bool isText() const { return type == 0xFFFF; }
    int index() const {
        for (size_t i = 0; i < (isText() ? texts.size() : values.size()); i++)
            if (isText() ? texts[i] == nowText : values[i] == now) return (int)i;
        return -1;
    }
};

static Desc describeProp(ULONG prop, const string& name) {
    bool wideCode = prop > 0xFFFF;                      // newer settings have 32-bit numbers and their own commands
    Reply r = mtpPatient("GetDevicePropDesc " + name, ReadData, wideCode ? OP_GetDevicePropDescEx : OP_GetDevicePropDesc, {prop});
    mustBeOk(r, "reading " + name);
    Bytes b(r.data);
    Desc d;
    b.u(wideCode ? 4 : 2);
    d.type = (int)b.u(2);
    d.canSet = b.u(1) != 0;
    int w = widthOf(d.type);
    if (!w && !d.isText()) throw Fail{-3, name + " has a kind of value this program can't read"};
    auto one = [&](uint64_t& v, string& s) { if (d.isText()) s = b.text(); else v = b.u(w); };
    uint64_t skip;
    string skipText;
    one(skip, skipText);                                // the factory default
    one(d.now, d.nowText);
    d.form = (int)b.u(1);
    if (d.form == 1) { string s; one(d.low, s); one(d.high, s); one(d.step, s); }
    if (d.form == 2) {
        int n = (int)b.u(2);
        for (int i = 0; i < n; i++) { uint64_t v = 0; string s; one(v, s); if (d.isText()) d.texts.push_back(s); else d.values.push_back(v); }
    }
    return d;
}

static void setProp(ULONG prop, const string& name, const Desc& d, uint64_t v, const string& text) {
    vector<BYTE> data;
    if (d.isText()) {
        std::wstring w = wide(text);
        data.push_back((BYTE)(w.size() + 1));
        for (wchar_t ch : w) { data.push_back((BYTE)(ch & 0xFF)); data.push_back((BYTE)(ch >> 8)); }
        data.push_back(0); data.push_back(0);
    } else {
        data.resize(widthOf(d.type));
        memcpy(data.data(), &v, data.size());
    }
    Reply r = mtpPatient("SetDevicePropValue " + name + " = " + (d.isText() ? text : std::to_string(v)), WriteData,
                         prop > 0xFFFF ? OP_SetDevicePropValueEx : OP_SetDevicePropValue, {prop}, &data);
    mustBeOk(r, "setting " + name);
}

// ---------------------------------------------------------------- settings, under the names the app has always used
enum Kind { Number, Value, Bool, Shutter, Aperture, Iso, WhiteBalance, Quality, ImageSize, RawKind, Area, ExposureMode, FocusMode, Lens, MfStep, AfArea };

struct Setting { string name; ULONG prop; Kind kind; };

static const Setting SETTINGS[] = {
    {"ShutterSpeed", 0xD100, Shutter},
    {"Aperture", 0x5007, Aperture},
    {"Sensitivity", 0xD0B4, Iso},
    {"ISO Control", 0xD054, Bool},
    {"WBMode", 0x5005, WhiteBalance},
    {"WBTuneColorTempEx", 0xD01E, Number},
    {"CompressionLevel", 0x5004, Quality},
    {"Compress RAW Ex", 0xD016, RawKind},
    {"CCD Data Mode", 0xD030, Area},
    {"Image Size", 0x5003, ImageSize},
    {"Save Media", 0xD10B, Value},
    {"Exposure Mode", 0x500E, ExposureMode},
    {"Focus Mode", 0xD061, FocusMode},
    {"Vibration Reduction", 0xD138, Number},
    {"Silent Mode", 0x1D011, Number},
    {"Battery Level", 0x5001, Number},
    {"LiveViewImageSize", 0xD1AC, Number},
    {"LiveViewZoomArea", 0xD1BD, Number},
    {"LiveViewStatus", 0xD1A2, Number},
    {"LiveViewProhibit", 0xD1A4, Number},
    {"Lens Information", 0, Lens},
    {"MFDriveStep", 0, MfStep},
    {"ContrastAFArea", 0, AfArea},
};

static long g_mfStep = 1;

static string plain(const string& s) {                 // "Shutter Speed" and "ShutterSpeed" are the same name
    string o;
    for (unsigned char c : s) if (isalnum(c)) o += (char)tolower(c);
    return o;
}

static Setting findSetting(const string& s) {
    string want = plain(s);
    for (const Setting& k : SETTINGS) if (plain(k.name) == want) return k;
    char* end = NULL;                                   // any other setting of the camera, by its number: 0xD1A4
    unsigned long code = strtoul(s.c_str(), &end, 0);
    if (code >= 0x5000 && end && !*end) return {hex(code), code, Number};
    throw Fail{-1, "this camera has no setting called " + s};
}

static string settingName(ULONG prop) {
    for (const Setting& k : SETTINGS) if (k.prop == prop) return k.name;
    return hex(prop);
}

struct Pair { uint64_t camera; long app; };
// The camera's numbers -> the numbers the app has always shown for these settings.
static const Pair RAW_KINDS[] = {{0, 2}, {1, 1}, {2, 0}, {3, 3}, {4, 4}};
static const Pair AREAS[] = {{0, 3}, {2, 4}, {4, 8}, {5, 9}};
static const Pair EXPOSURE_MODES[] = {{2, 0}, {3, 1}, {4, 2}, {1, 3}, {0x8010, 5}, {0x8050, 15}, {0x8051, 16}, {0x8052, 18}};
static const Pair FOCUS_MODES[] = {{4, 0}, {0, 1}, {1, 2}, {5, 3}};

template <size_t N> static string mapped(const Pair (&t)[N], uint64_t v) {
    for (const Pair& p : t) if (p.camera == v) return std::to_string(p.app);
    return std::to_string(1000 + v);                    // unknown to this program: still a distinct number
}

static string shutterLabel(uint64_t v) {
    if (v == 0xFFFFFFFF) return "Bulb";
    if (v == 0xFFFFFFFD) return "Time";
    if (v == 0xFFFFFFFE) return "X-sync";
    double top = (double)(v >> 16), bottom = (double)(v & 0xFFFF);
    if (!top || !bottom) return std::to_string(v);
    return top >= bottom ? num(top / bottom) : "1/" + num(bottom / top);
}

static string isoLabel(uint64_t v) {
    switch (v) {
    case 50: return "Lo1.0"; case 64: return "Lo0.7"; case 80: return "Lo0.3";
    case 80000: return "Hi0.3"; case 102400: return "Hi0.7"; case 128000: return "Hi1.0"; case 204800: return "Hi1.7";
    }
    return std::to_string(v);
}

static string whiteBalanceLabel(uint64_t v) {
    switch (v) {
    case 2: return "Auto"; case 4: return "Sunny"; case 5: return "Fluorescent"; case 6: return "Incandescent"; case 7: return "Flash";
    case 0x8010: return "Cloudy"; case 0x8011: return "Shade"; case 0x8012: return "Color Temperature"; case 0x8013: return "Preset";
    case 0x8016: return "Natural";
    }
    return std::to_string(v);
}

static string qualityLabel(uint64_t v) {
    static const char* names[] = {"JPEG Basic", "JPEG Basic*", "JPEG Normal", "JPEG Normal*", "JPEG Fine", "JPEG Fine*", NULL, "RAW",
                                  "RAW + JPEG Basic", "RAW + JPEG Basic*", "RAW + JPEG Normal", "RAW + JPEG Normal*", "RAW + JPEG Fine", "RAW + JPEG Fine*"};
    return v < 14 && names[v] ? names[v] : std::to_string(v);
}

// One choice, as JSON: text in quotes, or a number.
static string choice(Kind kind, const Desc& d, size_t i) {
    if (d.isText()) {
        static const char* letters[] = {"L", "M", "S"};
        return q(kind == ImageSize && i < 3 ? string(letters[i]) + "(" + d.texts[i] + ")" : d.texts[i]);
    }
    uint64_t v = d.values[i];
    switch (kind) {
    case Shutter: return q(shutterLabel(v));
    case Aperture: return q(num(v / 100.0));
    case Iso: return q(isoLabel(v));
    case WhiteBalance: return q(whiteBalanceLabel(v));
    case Quality: return q(qualityLabel(v));
    case RawKind: return mapped(RAW_KINDS, v);
    case Area: return mapped(AREAS, v);
    case ExposureMode: return mapped(EXPOSURE_MODES, v);
    case FocusMode: return mapped(FOCUS_MODES, v);
    default: return std::to_string(v);
    }
}

static uint64_t readNumber(ULONG prop, const string& name) { return describeProp(prop, name).now; }

static string lensText() {
    if (!readNumber(0xD0E1, "LensSort")) return "no lens";
    double fa = readNumber(0xD0E3, "LensFocalMin") / 100.0, fb = readNumber(0xD0E4, "LensFocalMax") / 100.0;
    double aa = readNumber(0xD0E5, "LensApatureMin") / 100.0, ab = readNumber(0xD0E6, "LensApatureMax") / 100.0;
    uint64_t f = readNumber(0xD0E2, "LensTypeF");       // only says something for an F-mount lens on the adapter
    return num(fa) + (fb != fa ? "-" + num(fb) : "") + "/F" + num(aa) + (ab != aa ? "-" + num(ab) : "") + (f & 2 ? "G" : f & 1 ? "D" : "");
}

static string getValue(const Setting& s, bool choices) {
    if (s.kind == Lens) return "\"type\":\"string\",\"value\":" + q(lensText());
    if (s.kind == MfStep) return "\"type\":\"range\",\"value\":" + std::to_string(g_mfStep) + ",\"min\":1,\"max\":32767,\"steps\":32767";
    if (s.kind == AfArea) throw Fail{-1, s.name + " can only be set"};
    Desc d = describeProp(s.prop, s.name);
    string out;
    if (s.kind == Bool) out = string("\"type\":\"bool\",\"value\":") + (d.now ? "true" : "false");
    else if (s.kind == Value || (d.form != 1 && d.form != 2)) out = d.isText() ? "\"type\":\"string\",\"value\":" + q(d.nowText) : "\"type\":\"unsigned\",\"value\":" + std::to_string(d.now);
    else if (d.form == 1)
        out = "\"type\":\"range\",\"value\":" + std::to_string(d.now) + ",\"min\":" + std::to_string(d.low) + ",\"max\":" + std::to_string(d.high) +
              ",\"steps\":" + std::to_string(d.step ? (d.high - d.low) / d.step + 1 : 0);
    else {
        size_t n = d.isText() ? d.texts.size() : d.values.size();
        out = "\"type\":\"enum\",\"index\":" + std::to_string(d.index());
        if (choices) {
            out += ",\"choices\":[";
            for (size_t i = 0; i < n; i++) out += (i ? "," : "") + choice(s.kind, d, i);
            out += "]";
        }
    }
    logf("VALUE %s %.300s", s.name.c_str(), out.c_str());
    return out;
}

static void changeAfArea(long x, long y) {
    mustBeOk(mtpPatient("ChangeAfArea " + std::to_string(x) + "," + std::to_string(y), NoData, OP_ChangeAfArea, {(ULONG)x, (ULONG)y}), "moving the focus point");
}

static void setValue(const Setting& s, const string& v) {
    if (s.kind == Lens) throw Fail{-1, s.name + " can't be set"};
    if (s.kind == MfStep) {
        long n = atol(v.c_str());
        if (n < 1 || n > 32767) throw Fail{-1, "MFDriveStep must be 1 to 32767"};
        g_mfStep = n;
        return;
    }
    if (s.kind == AfArea) {                             // "x,y"
        long x = 0, y = 0;
        if (sscanf_s(v.c_str(), "%ld,%ld", &x, &y) != 2) throw Fail{-1, s.name + " needs x,y"};
        changeAfArea(x, y);
        return;
    }
    Desc d = describeProp(s.prop, s.name);
    if (!d.canSet) throw Fail{-1, s.name + " can't be changed from the computer now"};
    if (s.kind == Bool) { setProp(s.prop, s.name, d, v == "1" || v == "true", ""); return; }
    if (s.kind != Value && d.form == 2) {               // a place in the list of choices
        char* end = NULL;
        unsigned long i = strtoul(v.c_str(), &end, 10);
        size_t n = d.isText() ? d.texts.size() : d.values.size();
        if (!end || *end || i >= n) throw Fail{-1, s.name + " needs a place in its list of choices, 0 to " + std::to_string(n ? n - 1 : 0)};
        setProp(s.prop, s.name, d, d.isText() ? 0 : d.values[i], d.isText() ? d.texts[i] : "");
        return;
    }
    if (d.isText()) { setProp(s.prop, s.name, d, 0, v); return; }
    double x = atof(v.c_str());
    if (d.form == 1 && (x < (double)d.low || x > (double)d.high)) throw Fail{-1, s.name + " must be " + std::to_string(d.low) + " to " + std::to_string(d.high)};
    setProp(s.prop, s.name, d, (uint64_t)(x + 0.5), "");
}

// ---------------------------------------------------------------- what the camera reports by itself
static std::mutex g_sigLock;
static vector<ULONG> g_added;                           // pictures waiting in the camera's memory, oldest first
static int g_captureComplete = 0;

// Collects the camera's events. Returns false if it could not ask.
static bool pollEvents() {
    Reply r = mtp("GetEventEx", ReadData, OP_GetEventEx, {}, NULL, true);
    if (FAILED(r.hr) || r.code != RC_OK) return false;
    try {
        Bytes b(r.data);
        ULONG n = (ULONG)b.u(4);
        for (ULONG i = 0; i < n; i++) {
            ULONG code = (ULONG)b.u(2), count = (ULONG)b.u(2), first = 0;
            for (ULONG k = 0; k < count; k++) { ULONG v = (ULONG)b.u(4); if (!k) first = v; }
            if (code == EV_ObjectAddedInSdram) {
                logf("EVENT a picture is ready in the camera's memory, handle 0x%08lx", first);
                std::lock_guard<std::mutex> l(g_sigLock);
                g_added.push_back(first);
            } else if (code == EV_CaptureCompleteRecInSdram) {
                logf("EVENT capture complete");
                std::lock_guard<std::mutex> l(g_sigLock);
                g_captureComplete++;
            } else if (code == EV_DevicePropChanged) {
                string name = settingName(first);
                logf("EVENT value changed: %s", name.c_str());
                packet('J', "{\"event\":\"value\",\"name\":" + q(name) + "}");
            } else {
                logf("EVENT 0x%04lx data %lu", code, first);
                packet('J', "{\"event\":\"camera\",\"code\":" + std::to_string(code) + ",\"data\":" + std::to_string(first) + "}");
            }
        }
    } catch (const Fail&) { return false; }
    return true;
}

// ---------------------------------------------------------------- waiting for the camera to finish
// The camera answers a "start" command as soon as it has begun. This asks until it has finished, and returns how it
// ended. Sleeps first, for about as long as the work should take.
static ULONG waitReady(int firstMs, int timeoutMs, const string& what) {
    ULONGLONG t0 = GetTickCount64();
    Sleep(firstMs);
    for (;;) {
        Reply r = mtp("DeviceReady", NoData, OP_DeviceReady);
        if (FAILED(r.hr)) mustBeOk(r, what);
        if (r.code != RC_Busy) return r.code;
        if (GetTickCount64() - t0 > (ULONGLONG)timeoutMs) throw Fail{(int)RC_Busy, what + ": the camera was still busy after " + std::to_string(timeoutMs) + " ms"};
        Sleep(25);
    }
}

// ---------------------------------------------------------------- live view
static std::atomic<bool> g_live{false}, g_quit{false};
static std::atomic<unsigned> g_frameNo{0}, g_frameSent{0};
static std::atomic<ULONGLONG> g_frameTick{0};

static unsigned be16(const BYTE* p) { return (p[0] << 8) | p[1]; }
static unsigned be32(const BYTE* p) { return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

// A live view picture is 1024 bytes about the picture, big-endian, then a JPEG.
static void sendFrame(const vector<BYTE>& d) {
    if (d.size() < 1026) return;
    const BYTE* h = d.data();
    size_t head = be32(h + 8), len = be32(h + 12);
    if (head < 1024 || head + len > d.size() || len < 4) { head = 1024; len = d.size() - 1024; }
    unsigned no = ++g_frameNo;
    char j[700];
    sprintf_s(j, "{\"n\":%u,\"total\":[%u,%u],\"area\":[%u,%u],\"centre\":[%u,%u],\"jpeg\":[%u,%u],"
              "\"af_size\":[%u,%u],\"af_centre\":[%u,%u],\"focused\":%d,\"af_drive\":%d,\"af_enable\":%d,"
              "\"rotation\":%d,\"temperature\":%d,\"time_left\":%u}", no,
              be16(h + 16), be16(h + 18), be16(h + 20), be16(h + 22), be16(h + 24), be16(h + 26), be16(h + 28), be16(h + 30),
              be16(h + 48), be16(h + 50), be16(h + 52), be16(h + 54), h[42], h[41], h[40], h[839], h[853], be32(h + 816));
    uint32_t jl = (uint32_t)strlen(j);
    packet('F', string((char*)&jl, 4) + j, h + head, len);
    g_frameTick = GetTickCount64();
    g_frameSent++;
}

static void liveViewLoop() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ULONGLONG last = 0, t0 = 0, gap = 0, lastEvents = 0;
    unsigned n = 0;
    while (!g_quit) {
        ULONGLONG now = GetTickCount64();
        if (g_connected && now - lastEvents >= 500) {       // settings changed on the camera itself, and so on
            lastEvents = now;
            pollEvents();
        }
        if (!g_live || !g_connected) { Sleep(40); last = 0; t0 = 0; continue; }
        Reply r = mtp("GetLiveViewImageEx", ReadData, OP_GetLiveViewImageEx, {}, NULL, true);
        if (FAILED(r.hr) || r.code != RC_OK) { Sleep(FAILED(r.hr) ? 500 : 60); continue; }     // busy while a picture is taken
        now = GetTickCount64();
        if (last && now - last > gap) gap = now - last;
        if (!last || now - last > 500) logf("LIVE  frame after %llu ms", last ? now - last : 0);
        last = now;
        n++;
        if (!t0) t0 = now;
        if (now - t0 >= 10000) {
            logf("LIVE  %u frames in %.1f s (%.1f fps), longest gap %llu ms", n, (now - t0) / 1000.0, n * 1000.0 / (now - t0), gap);
            t0 = now; n = 0; gap = 0;
        }
        sendFrame(r.data);
        Sleep(5);                                       // lets a waiting command in
    }
}

static bool remoteLiveViewOn() { return readNumber(0xD1A2, "LiveViewStatus") != 0; }

static void stopLiveView() {
    g_live = false;
    mustBeOk(mtpPatient("EndLiveView", NoData, OP_EndLiveView), "stopping live view");
    waitReady(30, 5000, "stopping live view");
}

static void startLiveView() {
    // After a failure the camera can still be in the old session's live view.
    if (remoteLiveViewOn()) {
        logf("NOTE  live view was already on: stopping it first");
        stopLiveView();
    }
    mustBeOk(mtpPatient("StartLiveView", NoData, OP_StartLiveView), "starting live view");
    ULONG r = waitReady(50, 10000, "starting live view");
    if (r != RC_OK) throw Fail{(int)r, string("starting live view failed: ") + answerName(r) + " (" + hex(r) + ")"};
    g_live = true;
}

// ---------------------------------------------------------------- focus
static string autofocusAt(long x, long y, int timeoutMs) {
    changeAfArea(x, y);
    ULONGLONG t0 = GetTickCount64();
    mustBeOk(mtpPatient("AfDrive", NoData, OP_AfDrive), "starting autofocus");
    ULONG r;
    try { r = waitReady(100, timeoutMs, "autofocus"); }
    catch (const Fail&) {
        mtp("AfDriveCancel", NoData, OP_AfDriveCancel);
        throw Fail{-1, "autofocus did not finish in time"};
    }
    if (r != RC_OK && r != RC_OutOfFocus) throw Fail{(int)r, string("autofocus failed: ") + answerName(r) + " (" + hex(r) + ")"};
    return string("\"focused\":") + (r == RC_OK ? "true" : "false") + ",\"state\":" + std::to_string(r) + ",\"ms\":" + std::to_string(GetTickCount64() - t0);
}

// Moves the focus by a number of drive steps. Reaching the end of the lens's travel isn't an error: "end" says so.
static string moveFocus(bool nearer, long steps) {
    ULONGLONG t0 = GetTickCount64();
    Reply s = mtpPatient(string("MfDrive ") + (nearer ? "nearer " : "further ") + std::to_string(steps), NoData, OP_MfDrive, {nearer ? 1UL : 2UL, (ULONG)steps});
    ULONG r = s.code;
    if (FAILED(s.hr)) mustBeOk(s, "moving the focus");
    if (r == RC_OK) r = waitReady(min(200, 30 + (int)(5 * sqrt((double)steps))), 15000, "moving the focus");   // measured: 10 steps 47 ms, 200 120 ms, 500 160 ms
    bool end = r == RC_MfDriveEnd || r == RC_MfDriveShort;
    if (r != RC_OK && !end) throw Fail{(int)r, string("moving the focus failed: ") + answerName(r) + " (" + hex(r) + ")"};
    return string("\"end\":") + (end ? "true" : "false") + ",\"ms\":" + std::to_string(GetTickCount64() - t0);
}

// ---------------------------------------------------------------- pictures
// Fetches one picture from the camera's memory into folder, under the camera's own file name. Returns the name.
static string fetchPicture(ULONG handle, const std::wstring& folder) {
    Reply info = mtpPatient("GetObjectInfo " + hex(handle), ReadData, OP_GetObjectInfo, {handle});
    mustBeOk(info, "asking about the picture");
    if (info.data.size() < 54) throw Fail{-3, "the camera's description of the picture is too short"};
    uint32_t size = 0;
    memcpy(&size, info.data.data() + 8, 4);
    vector<BYTE> rest(info.data.begin() + 52, info.data.end());
    Bytes b(rest);
    string name = b.text();
    if (name.empty() || name.find_first_of("\\/:*?\"<>|") != string::npos) name = "picture.nef";
    Reply pic = mtp("GetObject " + hex(handle) + " " + name + ", " + std::to_string(size) + " bytes", ReadData, OP_GetObject, {handle});
    mustBeOk(pic, "fetching the picture");
    if (size && pic.data.size() != size) throw Fail{-3, "the picture arrived with " + std::to_string(pic.data.size()) + " bytes instead of " + std::to_string(size)};
    std::wstring path = folder + L"\\" + wide(name);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) throw Fail{-4, "could not create " + utf8(path.c_str()) + " (Windows error " + std::to_string(GetLastError()) + ")"};
    DWORD w = 0;
    BOOL ok = WriteFile(f, pic.data.data(), (DWORD)pic.data.size(), &w, NULL) && w == pic.data.size();
    DWORD err = GetLastError();
    CloseHandle(f);
    if (!ok) { DeleteFileW(path.c_str()); throw Fail{-4, "could not write " + utf8(path.c_str()) + " (Windows error " + std::to_string(err) + ")"}; }
    logf("SAVED %s", utf8(path.c_str()).c_str());
    packet('J', "{\"event\":\"saved\",\"path\":" + q(name) + "}");
    return name;
}

// Takes one exposure into the camera's memory and fetches what it made (two files for RAW + JPEG).
static string capture(const string& folder, bool af, int timeoutMs) {
    std::wstring w = wide(folder);
    DWORD attr = GetFileAttributesW(w.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) throw Fail{-1, "there is no folder " + folder};
    pollEvents();
    { std::lock_guard<std::mutex> l(g_sigLock); g_added.clear(); g_captureComplete = 0; }
    ULONGLONG t0 = GetTickCount64();
    Reply s = af ? mtpPatient("AfAndCaptureRecInSdram", NoData, OP_AfAndCaptureRecInSdram)
                 : mtpPatient("InitiateCaptureRecInSdram", NoData, OP_InitiateCaptureRecInSdram, {0xFFFFFFFF});
    mustBeOk(s, "taking the picture");
    vector<string> files;
    ULONGLONG completeAt = 0;
    for (;;) {
        // The whole command list stays locked here, so no live view picture is asked for in between.
        if (!pollEvents()) Sleep(100);
        ULONG handle = 0;
        bool complete;
        {
            std::lock_guard<std::mutex> l(g_sigLock);
            if (!g_added.empty()) { handle = g_added.front(); g_added.erase(g_added.begin()); }
            complete = g_captureComplete > 0;
        }
        if (handle) { files.push_back(fetchPicture(handle, w)); continue; }
        if (complete && !files.empty()) break;
        if (complete && !completeAt) completeAt = GetTickCount64();
        if (complete && GetTickCount64() - completeAt > 2000) throw Fail{-1, "the camera finished the exposure but offered no picture"};
        if (GetTickCount64() - t0 > (ULONGLONG)timeoutMs) {
            if (!files.empty()) { logf("NOTE  the camera did not report that the capture was complete"); break; }
            Reply r = mtp("DeviceReady", NoData, OP_DeviceReady);
            throw Fail{(int)r.code, string("no picture arrived in time; the camera says: ") + answerName(r.code) + " (" + hex(r.code) + ")"};
        }
        Reply r = mtp("DeviceReady", NoData, OP_DeviceReady, {}, NULL, true);
        if (SUCCEEDED(r.hr) && r.code != RC_OK && r.code != RC_Busy && r.code != RC_SilentBusy && r.code != RC_BulbBusy)
            throw Fail{(int)r.code, string("taking the picture failed: ") + answerName(r.code) + " (" + hex(r.code) + ")"};
        Sleep(20);
    }
    string o = "\"files\":[";
    for (size_t i = 0; i < files.size(); i++) o += (i ? "," : "") + q(files[i]);
    return o + "],\"ms\":" + std::to_string(GetTickCount64() - t0);
}

// ---------------------------------------------------------------- commands
static vector<Found> g_found;

static string run(const vector<string>& a) {
    const string& c = a[1];
    auto arg = [&](size_t i) -> string { if (a.size() <= i + 1) throw Fail{-1, c + ": missing argument"}; return a[i + 1]; };
    if (c == "ping") return "\"pid\":" + std::to_string(GetCurrentProcessId()) + ",\"connected\":" + (g_connected ? "true" : "false");
    if (c == "devices") {
        g_found = findCameras();
        string o = "\"devices\":[";
        for (size_t i = 0; i < g_found.size(); i++)
            o += string(i ? "," : "") + "{\"id\":" + std::to_string(i) + ",\"name\":" + q(g_found[i].name) + ",\"available\":true,\"used_by_pid\":0,\"version\":\"\"}";
        return o + "]";
    }
    if (c == "connect") {
        size_t i = strtoul(arg(1).c_str(), NULL, 10);
        if (g_found.empty()) g_found = findCameras();
        if (i >= g_found.size()) throw Fail{-1, "no camera found"};
        if (g_connected) throw Fail{-1, "already connected"};
        openCamera(g_found[i].id);
        // A picture left in the camera's memory by a session that ended badly would be offered again now: delete it.
        Reply r = mtpPatient("DeleteImagesInSdram all", NoData, OP_DeleteImagesInSdram, {0});
        if (FAILED(r.hr)) { closeCamera(); mustBeOk(r, "talking to the camera"); }
        pollEvents();
        { std::lock_guard<std::mutex> l(g_sigLock); g_added.clear(); g_captureComplete = 0; }
        g_connected = true;
        return "\"settings\":" + std::to_string(sizeof SETTINGS / sizeof *SETTINGS) + ",\"memory_cleared\":" + q(hex(r.code));
    }
    if (c == "disconnect") {
        g_live = false;
        g_connected = false;
        closeCamera();
        return "";
    }
    if (!g_connected && c != "test-crash" && c != "test-hang") throw Fail{-1, "not connected to a camera"};
    if (c == "caps") {
        string o = "\"caps\":[";
        bool first = true;
        for (const Setting& k : SETTINGS) {
            o += string(first ? "" : ",") + "{\"id\":" + std::to_string(k.prop) + ",\"name\":" + q(k.name) + ",\"type\":" + std::to_string((int)k.kind) + ",\"ops\":6}";
            first = false;
        }
        return o + "]";
    }
    if (c == "get") return getValue(findSetting(arg(1)), false);
    if (c == "choices") return getValue(findSetting(arg(1)), true);
    if (c == "set") { setValue(findSetting(arg(1)), arg(2)); return ""; }
    if (c == "lvstart") { startLiveView(); return ""; }
    if (c == "lvstop") { stopLiveView(); return ""; }
    if (c == "lvstatus") {
        ULONGLONG tick = g_frameTick;
        return "\"status\":" + std::to_string(remoteLiveViewOn() ? 1 : 0) + ",\"frames\":" + std::to_string(g_frameNo.load()) + ",\"sent\":" + std::to_string(g_frameSent.load()) +
               ",\"since_last_ms\":" + std::to_string(tick ? (long long)(GetTickCount64() - tick) : -1);
    }
    if (c == "af") return autofocusAt(atol(arg(1).c_str()), atol(arg(2).c_str()), 10000);
    if (c == "focus") {                                 // focus near|far STEPS
        long n = atol(arg(2).c_str());
        if ((arg(1) != "near" && arg(1) != "far") || n < 1 || n > 32767) throw Fail{-1, "focus needs near or far, and 1 to 32767 steps"};
        return moveFocus(arg(1) == "near", n);
    }
    if (c == "capture") return capture(arg(1), arg(2) == "1", 60000);
    if (c == "mtp") {                                   // mtp OPERATION [PARAMETER ...]: any command without data
        vector<ULONG> p;
        for (size_t i = 2; i + 1 < a.size(); i++) p.push_back(strtoul(a[i + 1].c_str(), NULL, 0));
        ULONG op = strtoul(arg(1).c_str(), NULL, 0);
        Reply r = mtp("raw " + hex(op), NoData, op, p);
        if (FAILED(r.hr)) mustBeOk(r, "the command");
        return "\"response\":" + q(hex(r.code));
    }
    // For testing recovery without waiting for a real failure:
    if (c == "test-crash") { logf("TEST  crash requested"); abort(); }
    if (c == "test-hang") { logf("TEST  hang requested"); Sleep(INFINITE); }
    throw Fail{-1, "unknown command " + c};
}

static void fatal(const string& s) {
    logf("FATAL %s", s.c_str());
    packet('J', "{\"event\":\"fatal\",\"error\":" + q(s) + "}");
    quitNow(2);
}

// ---------------------------------------------------------------- one command from the command line
static int mtpCommand(int argc, wchar_t** argv) {
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) { printf("{\"ok\":false,\"error\":\"starting COM\"}\n"); return 1; }
    try {
        vector<Found> cams = findCameras();
        if (cams.empty()) throw Fail{-1, "no Nikon camera found"};
        openCamera(cams[0].id);
        ULONG op = wcstoul(argv[2], NULL, 0);
        vector<ULONG> p;
        for (int i = 3; i < argc; i++) p.push_back(wcstoul(argv[i], NULL, 0));
        Reply r = mtpRaw(NoData, op, p);
        if (FAILED(r.hr)) { char b[120]; sprintf_s(b, "%s (Windows error 0x%08lx)", r.where, (unsigned long)r.hr); throw Fail{-2, b}; }
        string vals;
        for (size_t i = 0; i < r.params.size(); i++) vals += (i ? "," : "") + std::to_string(r.params[i]);
        // 0x2001 is "OK"; 0x2019 "busy". The others are in the camera's command document.
        printf("{\"ok\":%s,\"operation\":\"0x%04lx\",\"response\":\"0x%04lx\",\"values\":[%s]}\n", r.code == RC_OK ? "true" : "false", op, r.code, vals.c_str());
        closeCamera();
        return r.code == RC_OK ? 0 : 1;
    } catch (const Fail& f) {
        printf("{\"ok\":false,\"error\":%s}\n", q(f.text).c_str());
        return 1;
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && !wcscmp(argv[1], L"mtp")) return mtpCommand(argc, argv);
    if (argc < 2) { fwprintf(stderr, L"usage: nikcam LOG_FILE\n"); return 2; }
    // Keep the real stdout for packets only.
    DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &g_out, 0, FALSE, DUPLICATE_SAME_ACCESS);
    FILE* nul;
    freopen_s(&nul, "NUL", "w", stdout);
    SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(_fileno(stdout)));
    _set_abort_behavior(0, _WRITE_ABORT_MSG);
    // Let Windows save a memory dump if we crash, even if the program that started us had turned that off.
    SetErrorMode(0);
    WerSetFlags(WER_FAULT_REPORTING_NO_UI);
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);

    g_log = CreateFileW(argv[argc - 1], FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    logf("START nikcam (direct MTP, no Nikon SDK) pid %lu, built " __DATE__ " " __TIME__, GetCurrentProcessId());
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) fatal("Windows could not start COM, error " + std::to_string(hr));

    std::thread live(liveViewLoop);
    packet('J', "{\"event\":\"ready\",\"pid\":" + std::to_string(GetCurrentProcessId()) + "}");

    char line[8192];
    while (fgets(line, sizeof line, stdin)) {
        string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        vector<string> a(1);
        for (char ch : s) if (ch == '\t') a.emplace_back(); else a.back() += ch;
        if (a.size() < 2) continue;
        logf("CMD   %s", s.c_str());
        string id = "{\"id\":" + q(a[0]);
        if (a[1] == "quit") { packet('J', id + ",\"ok\":true}"); break; }
        try {
            std::lock_guard<std::recursive_mutex> l(g_mtp);    // a command runs whole, without live view pictures in between
            string x = run(a);
            packet('J', id + ",\"ok\":true" + (x.empty() ? "" : "," + x) + "}");
        } catch (const Fail& f) {
            logf("FAIL  %s (%d)", f.text.c_str(), f.code);
            packet('J', id + ",\"ok\":false,\"code\":" + std::to_string(f.code) + ",\"error\":" + q(f.text) + "}");
        }
    }
    g_quit = true;
    live.join();
    if (g_live && g_connected) mtp("EndLiveView", NoData, OP_EndLiveView);
    closeCamera();
    logf("END");
    return 0;
}
