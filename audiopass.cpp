// audiopass - low-latency replacement for Windows' "Listen to this device".
//
// Plays any capture device (e.g. an Elgato 4K capture card) on any output
// device using event-driven WASAPI shared streams. Where the drivers allow it,
// both streams use the smallest engine period (IAudioClient3, often ~3 ms).
// The two devices run on separate clocks, so the program keeps a tiny buffer
// between them and holds it steady with an adaptive windowed-sinc resampler
// (a few ppm of rate correction; no clicks from dropped/duplicated samples).
//
// One source, two programs: audiopass.exe (small window + tray icon, -DAUDIOPASS_GUI) and
// audiopass-cli.exe (console). Build both with build.sh (MSYS2 MinGW64).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#undef _WIN32_WINNT
#undef WINVER
#define _WIN32_WINNT 0x0A00  // Windows 10+: per-monitor DPI functions
#define WINVER 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#ifdef AUDIOPASS_GUI
#include <uxtheme.h>
#include <dwmapi.h>
#endif
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

// ---------------------------------------------------------------- GUIDs ----
static const CLSID kCLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID kIID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID kIID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID kIID_IAudioClient3 = {0x7ED4EE07, 0x8E67, 0x4CD4, {0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42}};
static const IID kIID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
static const IID kIID_IAudioRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const IID kIID_IMMNotificationClient = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
static const IID kIID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const PROPERTYKEY kPKEY_FriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
static const GUID kSubFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID kSubPCM = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

static const double kPi = 3.14159265358979323846;

// -------------------------------------------------------------- helpers ----
static std::string u8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
template <class T> static void safeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}
static double nowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

// --------------------------------------------------------------- format ----
struct Fmt {
    int ch = 0, rate = 0, bytes = 0;  // bytes = container bytes per sample
    bool isFloat = false;
};

static bool parseFmt(const WAVEFORMATEX* wf, Fmt& f) {
    f.ch = wf->nChannels;
    f.rate = (int)wf->nSamplesPerSec;
    if (!f.ch || !f.rate) return false;
    f.bytes = wf->nBlockAlign / f.ch;
    WORD tag = wf->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        auto* x = (const WAVEFORMATEXTENSIBLE*)wf;
        if (IsEqualGUID(x->SubFormat, kSubFloat)) tag = WAVE_FORMAT_IEEE_FLOAT;
        else if (IsEqualGUID(x->SubFormat, kSubPCM)) tag = WAVE_FORMAT_PCM;
        else return false;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT) { f.isFloat = true; return f.bytes == 4; }
    if (tag == WAVE_FORMAT_PCM) { f.isFloat = false; return f.bytes >= 2 && f.bytes <= 4; }
    return false;
}

static void toFloat(const BYTE* s, float* d, size_t n, const Fmt& f) {
    if (f.isFloat) { memcpy(d, s, n * 4); return; }
    switch (f.bytes) {
    case 2: for (size_t i = 0; i < n; i++) d[i] = ((const int16_t*)s)[i] * (1.0f / 32768.0f); break;
    case 3:
        for (size_t i = 0; i < n; i++) {
            uint32_t v = ((uint32_t)s[3 * i] << 8) | ((uint32_t)s[3 * i + 1] << 16) | ((uint32_t)s[3 * i + 2] << 24);
            d[i] = (float)(int32_t)v * (1.0f / 2147483648.0f);
        }
        break;
    default: for (size_t i = 0; i < n; i++) d[i] = (float)((const int32_t*)s)[i] * (1.0f / 2147483648.0f); break;
    }
}

static inline float clamp1(float v) { return v > 1.f ? 1.f : (v < -1.f ? -1.f : v); }

static void fromFloat(const float* s, BYTE* d, size_t n, const Fmt& f) {
    if (f.isFloat) { memcpy(d, s, n * 4); return; }
    switch (f.bytes) {
    case 2: for (size_t i = 0; i < n; i++) ((int16_t*)d)[i] = (int16_t)lrintf(clamp1(s[i]) * 32767.f); break;
    case 3:
        for (size_t i = 0; i < n; i++) {
            int32_t v = (int32_t)lrint(clamp1(s[i]) * 8388607.0);
            d[3 * i] = (BYTE)v; d[3 * i + 1] = (BYTE)(v >> 8); d[3 * i + 2] = (BYTE)(v >> 16);
        }
        break;
    default: for (size_t i = 0; i < n; i++) ((int32_t*)d)[i] = (int32_t)llrint(clamp1(s[i]) * 2147483647.0); break;
    }
}

// ----------------------------------------------------- lock-free ring ----
struct Ring {
    std::vector<float> data;
    size_t cap = 0, mask = 0, ch = 0;
    std::atomic<uint64_t> w{0}, r{0};

    void init(size_t frames, size_t channels) {
        cap = 1;
        while (cap < frames) cap <<= 1;
        mask = cap - 1;
        ch = channels;
        data.assign(cap * ch, 0.f);
        w = 0; r = 0;
    }
    size_t avail() const { return (size_t)(w.load(std::memory_order_acquire) - r.load(std::memory_order_acquire)); }
    size_t write(const float* src, size_t frames) {  // producer only
        uint64_t w0 = w.load(std::memory_order_relaxed);
        size_t space = cap - (size_t)(w0 - r.load(std::memory_order_acquire));
        size_t n = std::min(frames, space), idx = (size_t)(w0 & mask), first = std::min(n, cap - idx);
        memcpy(&data[idx * ch], src, first * ch * sizeof(float));
        memcpy(&data[0], src + first * ch, (n - first) * ch * sizeof(float));
        w.store(w0 + n, std::memory_order_release);
        return n;
    }
    size_t read(float* dst, size_t frames) {  // consumer only
        uint64_t r0 = r.load(std::memory_order_relaxed);
        size_t n = std::min(frames, (size_t)(w.load(std::memory_order_acquire) - r0));
        size_t idx = (size_t)(r0 & mask), first = std::min(n, cap - idx);
        memcpy(dst, &data[idx * ch], first * ch * sizeof(float));
        memcpy(dst + first * ch, &data[0], (n - first) * ch * sizeof(float));
        r.store(r0 + n, std::memory_order_release);
        return n;
    }
    void skip(size_t frames) {  // consumer only
        uint64_t r0 = r.load(std::memory_order_relaxed);
        size_t n = std::min(frames, (size_t)(w.load(std::memory_order_acquire) - r0));
        r.store(r0 + n, std::memory_order_release);
    }
};

// ------------------------------------------- polyphase sinc resampler ----
static double besselI0(double x) {
    double s = 1, t = 1;
    for (int k = 1; k < 60; k++) {
        double q = x / (2.0 * k);
        t *= q * q;
        s += t;
        if (t < 1e-14 * s) break;
    }
    return s;
}

struct Resampler {
    int N = 64, half = 32, ch = 2;
    static const int P = 512;  // phases (linearly interpolated)
    std::vector<float> table, coef, buf;
    size_t cap = 0, frames = 0;
    double pos = 0;

    void init(int taps, int channels, double fc, size_t capacityFrames) {
        N = taps; half = N / 2; ch = channels;
        const double beta = 8.6, i0b = besselI0(beta);
        table.assign((size_t)(P + 1) * N, 0.f);
        coef.assign(N, 0.f);
        for (int p = 0; p <= P; p++) {
            double frac = (double)p / P, sum = 0;
            std::vector<double> row(N);
            for (int k = 0; k < N; k++) {
                double d = (k - (half - 1)) - frac, x = d / half;
                double win = std::fabs(x) < 1 ? besselI0(beta * std::sqrt(1 - x * x)) / i0b : 0.0;
                double a = 2 * fc * d;
                double sn = std::fabs(a) < 1e-12 ? 1.0 : std::sin(kPi * a) / (kPi * a);
                row[k] = 2 * fc * sn * win;
                sum += row[k];
            }
            for (int k = 0; k < N; k++) table[(size_t)p * N + k] = (float)(row[k] / sum);
        }
        cap = capacityFrames + N;
        buf.assign(cap * ch, 0.f);
        reset();
    }
    void reset() {
        frames = half - 1;
        std::fill(buf.begin(), buf.begin() + frames * ch, 0.f);
        pos = half - 1;
    }
    // Input frames waiting to be played (beyond what the filter needs to look ahead).
    double buffered(const Ring& r) const { return (double)r.avail() + ((double)frames - pos) - half; }

    // Drops `k` input frames: first from what the filter has already pulled in, then from the ring.
    void skip(Ring& r, size_t k) {
        double inBuf = (double)frames - pos - half;
        size_t fromBuf = inBuf > 0 ? std::min(k, (size_t)inBuf) : 0;
        pos += (double)fromBuf;
        r.skip(k - fromBuf);
    }
    void compact() {
        size_t keep = (size_t)pos - (half - 1);
        if (!keep) return;
        memmove(buf.data(), buf.data() + keep * ch, (frames - keep) * ch * sizeof(float));
        frames -= keep;
        pos -= (double)keep;
    }
    // Produces up to outFrames frames; returns fewer on underrun.
    size_t process(Ring& ring, float* out, size_t outFrames, double step) {
        for (size_t o = 0; o < outFrames; o++) {
            size_t i = (size_t)pos;
            if (i + half >= frames) {
                compact();
                i = (size_t)pos;
                size_t need = i + half + 1 - frames;
                if (ring.avail() < need) return o;
                frames += ring.read(&buf[frames * ch], cap - frames);
            }
            double pf = (pos - (double)i) * P;
            int p0 = (int)pf;
            float t = (float)(pf - p0);
            const float* h0 = &table[(size_t)p0 * N];
            const float* h1 = h0 + N;
            for (int k = 0; k < N; k++) coef[k] = h0[k] + t * (h1[k] - h0[k]);
            const float* x = &buf[(i - (half - 1)) * ch];
            for (int c = 0; c < ch; c++) {
                float acc = 0;
                for (int k = 0; k < N; k++) acc += coef[k] * x[(size_t)k * ch + c];
                out[o * ch + c] = acc;
            }
            pos += step;
        }
        compact();
        return outFrames;
    }
};

// ------------------------------------------------------------- devices ----
struct DevInfo { std::wstring id, name; };

static std::vector<DevInfo> listDevices(IMMDeviceEnumerator* en, EDataFlow flow) {
    std::vector<DevInfo> out;
    IMMDeviceCollection* col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        IMMDevice* d = nullptr;
        if (FAILED(col->Item(i, &d))) continue;
        DevInfo info;
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id))) { info.id = id; CoTaskMemFree(id); }
        IPropertyStore* ps = nullptr;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(ps->GetValue(kPKEY_FriendlyName, &v)) && v.vt == VT_LPWSTR) info.name = v.pwszVal;
            PropVariantClear(&v);
            ps->Release();
        }
        if (info.name.empty()) info.name = L"(unnamed)";
        out.push_back(info);
        d->Release();
    }
    col->Release();
    return out;
}

static std::wstring defaultId(IMMDeviceEnumerator* en, EDataFlow flow) {
    IMMDevice* d = nullptr;
    std::wstring s;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &d))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id))) { s = id; CoTaskMemFree(id); }
        d->Release();
    }
    return s;
}

static int suggestIndex(IMMDeviceEnumerator* en, EDataFlow flow, const std::vector<DevInfo>& list) {
    if (flow == eCapture) {
        for (const wchar_t* key : {L"game capture", L"cam link", L"hd60", L"4k"})
            for (size_t i = 0; i < list.size(); i++)
                if (lower(list[i].name).find(key) != std::wstring::npos) return (int)i;
    }
    std::wstring def = defaultId(en, flow);
    for (size_t i = 0; i < list.size(); i++)
        if (list[i].id == def) return (int)i;
    return list.empty() ? -1 : 0;
}

// spec: empty (auto), 1-based index, exact name, name substring, or endpoint id.
// "default" = whatever Windows' default device is right now (followed when it changes).
static bool isDefaultSpec(const std::wstring& s) { return lower(s) == L"default"; }

static int resolveIndex(IMMDeviceEnumerator* en, EDataFlow flow, const std::vector<DevInfo>& list, const std::wstring& spec) {
    int idx = -1;
    if (isDefaultSpec(spec)) {
        std::wstring def = defaultId(en, flow);
        for (size_t i = 0; i < list.size(); i++)
            if (list[i].id == def) return (int)i;
        return -1;
    }
    if (spec.empty()) {
        idx = suggestIndex(en, flow, list);
    } else if (std::all_of(spec.begin(), spec.end(), iswdigit)) {
        int k = _wtoi(spec.c_str()) - 1;
        if (k >= 0 && k < (int)list.size()) idx = k;
    } else {
        std::wstring ls = lower(spec);
        for (size_t i = 0; i < list.size() && idx < 0; i++)
            if (list[i].id == spec || lower(list[i].name) == ls) idx = (int)i;
        for (size_t i = 0; i < list.size() && idx < 0; i++)
            if (lower(list[i].name).find(ls) != std::wstring::npos) idx = (int)i;
    }
    return idx;
}

static IMMDevice* findDevice(IMMDeviceEnumerator* en, EDataFlow flow, const std::wstring& spec, std::wstring& nameOut) {
    auto list = listDevices(en, flow);
    int idx = resolveIndex(en, flow, list, spec);
    if (idx < 0) return nullptr;
    IMMDevice* d = nullptr;
    if (FAILED(en->GetDevice(list[idx].id.c_str(), &d))) return nullptr;
    nameOut = list[idx].name;
    return d;
}

// ------------------------------------------------------------- streams ----
struct Stream {
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    WAVEFORMATEX* wf = nullptr;
    Fmt fmt;
    UINT32 bufFrames = 0, periodFrames = 0;
    bool lowLatency = false;
    HANDLE ev = nullptr;

    double periodMs() const { return fmt.rate ? 1000.0 * periodFrames / fmt.rate : 0; }
    void close() {
        safeRelease(client);
        if (wf) { CoTaskMemFree(wf); wf = nullptr; }
        if (ev) { CloseHandle(ev); ev = nullptr; }
        safeRelease(dev);
    }
};

static HRESULT openStream(Stream& s, bool wantMinPeriod) {
    HRESULT hr = s.dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&s.client);
    if (FAILED(hr)) return hr;
    hr = s.client->GetMixFormat(&s.wf);
    if (FAILED(hr)) return hr;
    if (!parseFmt(s.wf, s.fmt)) return E_NOTIMPL;

    bool ok = false, triedLow = false;
    if (wantMinPeriod) {
        IAudioClient3* c3 = nullptr;
        if (SUCCEEDED(s.client->QueryInterface(kIID_IAudioClient3, (void**)&c3))) {
            UINT32 def = 0, fund = 0, mn = 0, mx = 0;
            if (SUCCEEDED(c3->GetSharedModeEnginePeriod(s.wf, &def, &fund, &mn, &mx)) && mn && mn < def) {
                triedLow = true;
                if (SUCCEEDED(c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, mn, s.wf, nullptr))) {
                    ok = true;
                    s.lowLatency = true;
                    s.periodFrames = mn;
                    WAVEFORMATEX* cf = nullptr;
                    UINT32 cur = 0;
                    if (SUCCEEDED(c3->GetCurrentSharedModeEnginePeriod(&cf, &cur))) {
                        s.periodFrames = cur;  // another app may already hold a different period
                        CoTaskMemFree(cf);
                    }
                }
            }
            c3->Release();
        }
    }
    if (!ok) {
        if (triedLow) {  // a failed Initialize can leave the client unusable: start fresh
            safeRelease(s.client);
            hr = s.dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&s.client);
            if (FAILED(hr)) return hr;
        }
        REFERENCE_TIME defP = 0, minP = 0;
        s.client->GetDevicePeriod(&defP, &minP);
        hr = s.client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, s.wf, nullptr);
        if (FAILED(hr)) return hr;
        s.periodFrames = (UINT32)((double)defP * s.fmt.rate / 1e7 + 0.5);
    }
    s.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr = s.client->SetEventHandle(s.ev);
    if (FAILED(hr)) return hr;
    return s.client->GetBufferSize(&s.bufFrames);
}

// ------------------------------------------------------------- session ----
struct Options {
    std::wstring in, out;
    double marginMs = -1;  // safety headroom at the worst moment; < 0: automatic
    bool minPeriod = true;
    int taps = 64;
    double gainDb = 0;
    bool quiet = false;
    double seconds = 0;  // 0: run until Ctrl+C
    bool hintShown = false;  // the "still running in the tray" notice was shown once
    bool smooth = true;      // Smooth (more spare audio) or Lowest latency
};

struct Session {
    Options opt;
    Stream cap, ren;
    Ring ring;
    HANDLE stopEv = nullptr;
    std::atomic<bool> failed{false};
    std::atomic<double> targetFrames{0}, levelMs{0}, headMs{0}, ppm{0}, lastCaptureTime{0};
    std::atomic<int> underruns{0}, overflows{0}, drops{0};
    std::atomic<int> outGlitches{0};          // output engine found nothing to play
    std::atomic<double> capGapMs{0};          // longest gap between card packets (reset each second)
    std::atomic<double> outLateMs{0};         // latest output wake-up beyond one period (reset each second)
    std::atomic<double> skippedMs{0};         // backlog skipped after the card caught up
    std::atomic<uint64_t> capFrames{0};       // frames the card delivered (to compare with real time)
    std::atomic<int> capLost{0};              // packets the driver flagged as having lost data
    std::atomic<UINT32> outFill{0};           // frames kept queued in the output device (period + extra)
    double raiseFrames = 48;                  // margin added after a dropout (mode-dependent)
    HRESULT failHr = S_OK;
    double startTime = 0;    // underruns during the first second (device warm-up) are ignored
};

static void atomicMax(std::atomic<double>& a, double v) {
    double c = a.load(std::memory_order_relaxed);
    while (v > c && !a.compare_exchange_weak(c, v)) {}
}

// What audiopass learned about one input -> output pair, kept in audiopass-tuning.ini:
// the input safety margin and the extra audio queued in the output, both in ms.
struct Tuning { double marginMs = 2.0, extraMs = 3.0; };
static const double kMaxExtraMs = 10.0;

// The two modes. Smooth keeps more spare audio so the card's irregular timing never
// empties the buffer (about 7 ms more latency); Lowest latency runs as tight as it can.
struct Profile {
    const char* name;
    double startMargin, minMargin, startExtra, minExtra, raiseMs;
};
static const Profile kSmooth = {"smooth", 8.0, 8.0, 4.0, 3.0, 2.0};
static const Profile kLowLatency = {"low", 2.0, 1.5, 3.0, 1.0, 1.0};
static const Profile& profileFor(bool smooth) { return smooth ? kSmooth : kLowLatency; }
static const double kDecaySec = 600;  // lower a setting by 0.5 ms after 10 minutes without trouble
static Tuning loadTuning(const std::string& key, const Profile& p);
static void saveTuning(const std::string& key, const Tuning& t);

static std::atomic<bool> g_quit{false}, g_paused{false}, g_devicesChanged{false};
static HANDLE g_quitEvent = nullptr;     // manual reset: stop everything
static HANDLE g_restartEvent = nullptr;  // auto reset: reopen the devices with the current options
static HANDLE g_kickEvent = nullptr;     // auto reset: a device appeared/vanished, retry now if waiting
static const wchar_t* kMutexName = L"Local\\audiopass-playing";

static BOOL WINAPI onCtrl(DWORD) {
    g_quit = true;
    SetEvent(g_quitEvent);
    return TRUE;
}

// State shared by the audio engine and the tray icon; the tray also writes it to a log file.
enum class St { Starting, Waiting, Running, Reconnecting, Paused, Error };
struct Status {
    St state = St::Starting;
    std::wstring in, out, msg;
    double latencyMs = 0;
    int dropouts = 0;
};
static SRWLOCK g_lock = SRWLOCK_INIT;
static Status g_status;
static Options g_opt;  // what the engine opens the devices with (the tray menu changes it)
static FILE* g_log = nullptr;

static bool g_logToConsole = false;  // console version: print log lines instead of writing a file

static void logf(const char* fmt, ...) {
    if (!g_log && !g_logToConsole) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    FILE* f = g_log ? g_log : stdout;
    fprintf(f, g_log ? "%04d-%02d-%02d %02d:%02d:%02d  " : "\n%04d-%02d-%02d %02d:%02d:%02d  ", t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputs(g_log ? "\r\n" : "\n", f);
    fflush(f);
}

// Engine thread only. Logs each new message once, not every 2 s retry.
static void note(St st, const std::wstring& msg) {
    AcquireSRWLockExclusive(&g_lock);
    g_status.state = st;
    g_status.msg = msg;
    ReleaseSRWLockExclusive(&g_lock);
    static std::wstring last;
    if (msg != last) {
        last = msg;
        if (!msg.empty()) logf("%s", u8(msg).c_str());
    }
}

static Options currentOptions() {
    AcquireSRWLockShared(&g_lock);
    Options o = g_opt;
    ReleaseSRWLockShared(&g_lock);
    return o;
}

[[maybe_unused]] static Status currentStatus() {
    AcquireSRWLockShared(&g_lock);
    Status s = g_status;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

static void fail(Session* S, HRESULT hr) {
    S->failHr = hr;
    S->failed = true;
    SetEvent(S->stopEv);
}

static DWORD WINAPI captureThread(LPVOID p) {
    auto* S = (Session*)p;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mm) AvSetMmThreadPriority(mm, AVRT_PRIORITY_CRITICAL);
    IAudioCaptureClient* cc = nullptr;
    HRESULT hr = S->cap.client->GetService(kIID_IAudioCaptureClient, (void**)&cc);
    if (FAILED(hr)) { fail(S, hr); goto done; }
    {
        const Fmt& f = S->cap.fmt;
        std::vector<float> tmp;
        HANDLE hs[2] = {S->stopEv, S->cap.ev};
        for (;;) {
            DWORD w = WaitForMultipleObjects(2, hs, FALSE, 2000);
            if (w == WAIT_OBJECT_0) break;
            UINT32 packet = 0;
            if (FAILED(hr = cc->GetNextPacketSize(&packet))) { fail(S, hr); break; }
            while (packet) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = cc->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (hr == AUDCLNT_S_BUFFER_EMPTY) break;
                if (FAILED(hr)) { fail(S, hr); goto done; }
                tmp.resize((size_t)frames * f.ch);
                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) S->capLost++;
                S->capFrames += frames;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::fill(tmp.begin(), tmp.end(), 0.f);
                else toFloat(data, tmp.data(), tmp.size(), f);
                if (S->ring.write(tmp.data(), frames) < frames) S->overflows++;
                cc->ReleaseBuffer(frames);
                double t = nowSec(), prev = S->lastCaptureTime.load();
                if (prev > 0) atomicMax(S->capGapMs, (t - prev) * 1000.0);
                S->lastCaptureTime = t;
                if (FAILED(hr = cc->GetNextPacketSize(&packet))) { fail(S, hr); goto done; }
            }
        }
    }
done:
    safeRelease(cc);
    if (mm) AvRevertMmThreadCharacteristics(mm);
    CoUninitialize();
    return 0;
}

static DWORD WINAPI renderThread(LPVOID p) {
    auto* S = (Session*)p;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mm) AvSetMmThreadPriority(mm, AVRT_PRIORITY_CRITICAL);
    IAudioRenderClient* rc = nullptr;
    HRESULT hr = S->ren.client->GetService(kIID_IAudioRenderClient, (void**)&rc);
    if (FAILED(hr)) { fail(S, hr); goto done; }
    {
        const int ci = S->cap.fmt.ch, co = S->ren.fmt.ch;
        const double inRate = S->cap.fmt.rate, outRate = S->ren.fmt.rate;
        const double baseStep = inRate / outRate;
        const double periodSec = S->ren.periodFrames / outRate;
        const float gain = (float)std::pow(10.0, S->opt.gainDb / 20.0);
        const bool autoBuf = S->opt.marginMs < 0;
        // Cutoff relative to the input: leave the top ~2 kHz for the filter's transition band.
        const double fc = std::min(1.0, outRate / inRate) * (S->opt.taps >= 64 ? 0.47 : 0.45);
        const double highMargin = std::max(0.020 * inRate, 2.0 * S->cap.periodFrames);
        const double Kp = 0.5, Ki = 0.05, tau = 0.5, maxCorr = 0.005, blockLen = 0.25;
        // Gaps, restarts and skips are faded over 2 ms so they never click.
        const size_t fadeLen = std::max<size_t>(1, (size_t)(0.002 * outRate));

        Resampler rs;
        rs.init(S->opt.taps, ci, fc, S->ring.cap);
        std::vector<float> mid((size_t)S->ren.bufFrames * ci), outF((size_t)S->ren.bufFrames * co);
        std::vector<float> xfade(fadeLen * ci), last(ci, 0.f), rampFrom(ci, 0.f);
        bool priming = true, fadingIn = false, first = true;
        size_t rampLeft = 0, fadeInPos = 0;
        double integ = 0, corr = 0, avgLvl = 0, headEma = 0, curMin = 0, prevMin = 0, blockStart = 0, windowStart = 0;
        double lastWake = 0, lastDropEvent = -10, lastSkip = -10, skippedFrames = 0;

        // mid[from, to): continue the fade from rampFrom down to silence.
        auto ramp = [&](size_t from, size_t to) {
            for (size_t f = from; f < to; f++) {
                float g = rampLeft ? (float)rampLeft / (float)fadeLen : 0.f;
                if (rampLeft) rampLeft--;
                for (int c = 0; c < ci; c++) mid[f * ci + c] = rampFrom[c] * g;
            }
        };
        // Volume, channel layout and sample format for the output device.
        auto emit = [&](BYTE* out, UINT32 n) {
            for (UINT32 f = 0; f < n; f++) {
                const float* src = &mid[(size_t)f * ci];
                float* dst = &outF[(size_t)f * co];
                for (int c = 0; c < co; c++) {
                    float v = c < ci ? src[c] : (ci == 1 && c == 1 ? src[0] : 0.f);
                    dst[c] = v * gain;
                }
            }
            fromFloat(outF.data(), out, (size_t)n * co, S->ren.fmt);
            for (int c = 0; c < ci; c++) last[c] = mid[(size_t)(n - 1) * ci + c];
        };

        HANDLE hs[2] = {S->stopEv, S->ren.ev};
        for (;;) {
            DWORD w = WaitForMultipleObjects(2, hs, FALSE, 2000);
            if (w == WAIT_OBJECT_0) break;
            const double now = nowSec();
            if (lastWake > 0) atomicMax(S->outLateMs, (now - lastWake - periodSec) * 1000.0);
            lastWake = now;
            UINT32 pad = 0;
            if (FAILED(hr = S->ren.client->GetCurrentPadding(&pad))) { fail(S, hr); break; }
            // Nothing left queued when we wake = the engine had nothing to play: an output-side gap.
            if (!first && !priming && pad == 0) S->outGlitches++;
            first = false;
            // Keep only one engine period (+ a little extra) queued instead of the whole buffer.
            const UINT32 fill = S->outFill.load();
            if (pad >= fill) continue;
            UINT32 n = fill - pad;
            BYTE* out = nullptr;
            if (FAILED(hr = rc->GetBuffer(n, &out))) { fail(S, hr); break; }

            // "Headroom" = input left over after this callback. Capture cards often deliver in
            // uneven bursts, so the controller steers the *lowest* headroom seen over the last
            // 0.25-0.5 s to the safety margin, not the average (which bursts make misleading).
            const double margin = S->targetFrames.load();
            double lvl = rs.buffered(S->ring);
            double head = lvl - n * baseStep;
            if (priming) {  // (re)start with one extra capture packet; the controller trims it
                if (head < margin + S->cap.periodFrames) {
                    if (rampLeft) { ramp(0, n); emit(out, n); rc->ReleaseBuffer(n, 0); }
                    else rc->ReleaseBuffer(n, AUDCLNT_BUFFERFLAGS_SILENT);
                    continue;
                }
                priming = false;
                rampLeft = 0;
                fadingIn = true;
                fadeInPos = 0;
                avgLvl = lvl; headEma = curMin = prevMin = head; blockStart = windowStart = now;
            }
            curMin = std::min(curMin, head);
            if (now - blockStart >= blockLen) { prevMin = curMin; curMin = head; blockStart = now; }
            double winMin = std::min(prevMin, curMin);
            size_t xf = 0;
            // Skip only once the low point has been watched for a while: right after a refill or a
            // skip the window holds just a few readings, often taken after a burst, and skipping
            // down to the margin from there would eat the cushion for the card's next gap.
            if (winMin > margin + highMargin && now - windowStart >= 2.5 * blockLen) {
                // Backlog: the card caught up after a stall. Jump back to low latency, crossfading
                // 2 ms of the old position into the new one instead of cutting.
                xf = rs.process(S->ring, xfade.data(), std::min<size_t>(fadeLen, n), baseStep);
                size_t k = (size_t)(winMin - margin);
                rs.skip(S->ring, k);
                skippedFrames += (double)k;
                S->skippedMs = skippedFrames * 1000.0 / inRate;
                lvl = rs.buffered(S->ring);
                head = lvl - n * baseStep;
                avgLvl = lvl; headEma = winMin = curMin = prevMin = head;
                blockStart = windowStart = lastSkip = now;
                S->drops++;
            }
            // Nudge the playback rate (PI controller, at most +-0.5 %) to hold the headroom.
            double dt = n / outRate, a = 1.0 - std::exp(-dt / tau);
            if (winMin < headEma) headEma = winMin;  // react to falling headroom at once
            else headEma += a * (winMin - headEma);  // ...and to rising headroom slowly
            avgLvl += a * (lvl - avgLvl);
            double e = (headEma - margin) / inRate;
            double raw = Kp * e + Ki * integ;
            // The integral only has to learn the clock drift between the two devices (usually
            // < 200 ppm): cap it at 1000 ppm and freeze it while the output is saturated.
            if (std::fabs(raw) < maxCorr || (raw > 0) != (e > 0)) integ = std::clamp(integ + e * dt, -0.02, 0.02);
            corr = std::clamp(Kp * e + Ki * integ, -maxCorr, maxCorr);

            size_t got = rs.process(S->ring, mid.data(), n, baseStep * (1.0 + corr));
            for (size_t f = 0; f < xf && f < got; f++) {  // after a skip: old position -> new
                float t = (float)(f + 1) / (float)(xf + 1);
                for (int c = 0; c < ci; c++) mid[f * ci + c] = xfade[f * ci + c] * (1.f - t) + mid[f * ci + c] * t;
            }
            for (size_t f = 0; f < got && fadingIn; f++) {  // after silence: fade back in
                float g = (float)(++fadeInPos) / (float)fadeLen;
                if (fadeInPos >= fadeLen) { fadingIn = false; g = 1.f; }
                for (int c = 0; c < ci; c++) mid[f * ci + c] *= g;
            }
            if (got < n) {
                // Ran dry: fade from the last sample to silence instead of cutting, then wait
                // for the input to refill (priming).
                for (int c = 0; c < ci; c++) rampFrom[c] = got ? mid[(got - 1) * ci + c] : last[c];
                rampLeft = fadeLen;
                ramp(got, n);
                fadingIn = false;
                priming = true;
                if (now - S->startTime >= 1.0) {  // ignore the capture device warming up
                    // Underruns in a row from one stall count as one dropout and raise the margin once.
                    if (now - lastDropEvent > 1.0) {
                        S->underruns++;
                        // Input still flowing => the buffer was too tight (not just the source pausing).
                        // Right after a skip it's the skip's fault, not the margin's.
                        double capAge = now - S->lastCaptureTime.load();
                        if (autoBuf && capAge < 3.0 * S->cap.periodFrames / inRate + 0.005 && now - lastSkip > 1.0)
                            S->targetFrames = std::min(margin + S->raiseFrames, 0.030 * inRate);
                    }
                    lastDropEvent = now;
                }
            }
            emit(out, n);
            rc->ReleaseBuffer(n, 0);

            S->levelMs = avgLvl / inRate * 1000.0;
            S->headMs = headEma / inRate * 1000.0;
            S->ppm = corr * 1e6;
        }
    }
done:
    safeRelease(rc);
    if (mm) AvRevertMmThreadCharacteristics(mm);
    CoUninitialize();
    return 0;
}

static const char* hrText(HRESULT hr) {
    switch (hr) {
    case AUDCLNT_E_DEVICE_INVALIDATED: return "device was unplugged or disabled";
    case AUDCLNT_E_DEVICE_IN_USE: return "device is in exclusive use by another app";
    case AUDCLNT_E_UNSUPPORTED_FORMAT: return "unsupported format";
    case E_NOTIMPL: return "unsupported sample format";
    default: return "WASAPI error";
    }
}

enum class Next { Exit, Retry, RetryNow };

static Next runSession(IMMDeviceEnumerator* en, const Options& opt) {
    static bool announcedWait = false;
    auto* S = new Session();
    S->opt = opt;
    std::wstring inName, outName;
    S->cap.dev = findDevice(en, eCapture, opt.in, inName);
    S->ren.dev = findDevice(en, eRender, opt.out, outName);
    if (!S->cap.dev || !S->ren.dev) {
        const wchar_t* which = S->cap.dev ? L"output" : L"input";
        std::wstring spec = S->cap.dev ? opt.out : opt.in;
        if (!announcedWait) {
            printf("Waiting for %s device \"%s\" to appear... (Ctrl+C to quit, --list to see devices)\n",
                   u8(which).c_str(), u8(spec).c_str());
            announcedWait = true;
        }
        note(St::Waiting, spec.empty() ? std::wstring(L"Waiting for an ") + which + L" device"
                                       : std::wstring(L"Waiting for ") + which + L" \"" + spec + L"\"");
        S->cap.close(); S->ren.close();
        delete S;
        return Next::Retry;
    }
    announcedWait = false;

    HRESULT hr;
    if (FAILED(hr = openStream(S->cap, opt.minPeriod))) {
        printf("Could not open input \"%s\": %s (0x%08lX)\n", u8(inName).c_str(), hrText(hr), (unsigned long)hr);
        note(St::Error, L"Could not open input \"" + inName + L"\": " + wide(hrText(hr)));
        S->cap.close(); S->ren.close(); delete S;
        return Next::Retry;
    }
    if (FAILED(hr = openStream(S->ren, opt.minPeriod))) {
        printf("Could not open output \"%s\": %s (0x%08lX)\n", u8(outName).c_str(), hrText(hr), (unsigned long)hr);
        note(St::Error, L"Could not open output \"" + outName + L"\": " + wide(hrText(hr)));
        S->cap.close(); S->ren.close(); delete S;
        return Next::Retry;
    }

    const double inRate = S->cap.fmt.rate, outRate = S->ren.fmt.rate;
    const bool autoBuf = opt.marginMs < 0;
    // Start from what this device pair needed last time in this mode (new pairs: the mode's defaults).
    const Profile& prof = profileFor(opt.smooth);
    const std::string tuneKey = u8(inName) + "|" + u8(outName) + "|" + prof.name;
    Tuning tune = loadTuning(tuneKey, prof);
    double marginMs = autoBuf ? tune.marginMs : opt.marginMs;
    S->targetFrames = marginMs * inRate / 1000.0;
    S->raiseFrames = prof.raiseMs * inRate / 1000.0;
    S->ring.init((size_t)inRate, S->cap.fmt.ch);  // 1 s of headroom
    S->stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto setExtra = [&](double ms) {
        S->outFill = std::min<UINT32>(S->ren.bufFrames, S->ren.periodFrames + (UINT32)(ms * outRate / 1000.0));
    };
    setExtra(tune.extraMs);

    double filterMs = 1000.0 * (opt.taps / 2) / inRate;
    printf("Input : %s  [%d Hz, %d ch, %.2f ms period%s]\n", u8(inName).c_str(), S->cap.fmt.rate, S->cap.fmt.ch,
           S->cap.periodMs(), S->cap.lowLatency ? ", low-latency" : "");
    printf("Output: %s  [%d Hz, %d ch, %.2f ms period%s]\n", u8(outName).c_str(), S->ren.fmt.rate, S->ren.fmt.ch,
           S->ren.periodMs(), S->ren.lowLatency ? ", low-latency" : "");
    printf("Mode: %s. Safety margin %.1f ms%s, output extra %.1f ms (learned per device pair).\n",
           opt.smooth ? "Smooth" : "Lowest latency", marginMs, autoBuf ? " (auto)" : " (fixed)", tune.extraMs);
    printf("Latency = capture %.1f + buffer (adapts to the card's timing) + filter %.1f + output %.1f ms\n",
           S->cap.periodMs(), filterMs, 1000.0 * S->outFill / outRate);
    printf("Press Ctrl+C to stop.\n");

    // Start the output on silence so it never begins with an underrun.
    {
        IAudioRenderClient* rc = nullptr;
        BYTE* p = nullptr;
        if (SUCCEEDED(S->ren.client->GetService(kIID_IAudioRenderClient, (void**)&rc)) &&
            SUCCEEDED(rc->GetBuffer(S->outFill, &p)))
            rc->ReleaseBuffer(S->outFill, AUDCLNT_BUFFERFLAGS_SILENT);
        safeRelease(rc);
    }

    HANDLE th[2];
    S->startTime = nowSec();
    th[0] = CreateThread(nullptr, 0, captureThread, S, 0, nullptr);
    th[1] = CreateThread(nullptr, 0, renderThread, S, 0, nullptr);
    S->cap.client->Start();
    S->ren.client->Start();

    AcquireSRWLockExclusive(&g_lock);
    g_status.in = inName;
    g_status.out = outName;
    g_status.latencyMs = 0;
    g_status.dropouts = 0;
    ReleaseSRWLockExclusive(&g_lock);
    {
        wchar_t b[160];
        swprintf(b, 160, L" (%d Hz %d ch -> %d Hz %d ch, periods %.1f/%.1f ms)", S->cap.fmt.rate, S->cap.fmt.ch,
                 S->ren.fmt.rate, S->ren.fmt.ch, S->cap.periodMs(), S->ren.periodMs());
        note(St::Running, L"Playing \"" + inName + L"\" -> \"" + outName + L"\"" + b);
    }

    // Once a second: publish the status, log trouble with what caused it, and tune the two
    // buffers. Each goes up 1 ms right after trouble and back down 0.5 ms after 10 quiet
    // minutes, so latency settles at what this device pair actually needs.
    const double start = nowSec();
    double lastInChange = start, lastOutChange = start, lastMargin = S->targetFrames.load();
    double extraMs = tune.extraMs, prevGap = 0, prevLate = 0, worstGap = 0, worstLate = 0;
    int loggedDrops = 0, loggedGlitches = 0, loggedSkips = 0;
    bool restart = false;
    auto msOf = [&](double frames) { return frames * 1000.0 / inRate; };
    auto remember = [&]() {
        tune.marginMs = msOf(S->targetFrames.load());
        tune.extraMs = extraMs;
        saveTuning(tuneKey, tune);
    };
    uint64_t frames1sAgo = 0, frames2sAgo = 0;
    double time1sAgo = start, time2sAgo = start;
    int loggedLost = 0;
    HANDLE waitOn[3] = {g_quitEvent, S->stopEv, g_restartEvent};
    while (!g_quit && !S->failed) {
        DWORD w = WaitForMultipleObjects(3, waitOn, FALSE, 1000);
        if (w == WAIT_OBJECT_0 + 2) { restart = true; break; }
        if (w != WAIT_TIMEOUT) break;
        const double now = nowSec();
        // Worst timing over the last two seconds, so a dropout is logged next to its cause.
        double gapNow = S->capGapMs.exchange(0), lateNow = S->outLateMs.exchange(0);
        double gapWin = std::max(gapNow, prevGap), lateWin = std::max(lateNow, prevLate);
        prevGap = gapNow;
        prevLate = lateNow;
        if (now - S->startTime > 2.0) {  // the first packets after starting are irregular
            worstGap = std::max(worstGap, gapNow);
            worstLate = std::max(worstLate, lateNow);
        }

        // How much audio the card delivered over the last ~2 s, against the time that passed:
        // short means it dropped samples (which no timing margin can cover).
        uint64_t framesNow = S->capFrames.load();
        double deliveredMs = msOf((double)(framesNow - frames2sAgo)), elapsedMs = (now - time2sAgo) * 1000.0;
        frames2sAgo = frames1sAgo;
        time2sAgo = time1sAgo;
        frames1sAgo = framesNow;
        time1sAgo = now;
        int lostNow = S->capLost.load();

        int drops = S->underruns.load();
        if (drops != loggedDrops) {
            logf("Dropout: the card's longest gap was %.0f ms (normally %.0f) and it delivered %.0f ms of audio in %.0f ms%s; "
                 "output woke up to %.1f ms late; safety margin %.1f ms",
                 gapWin, S->cap.periodMs(), deliveredMs, elapsedMs,
                 lostNow != loggedLost ? ", flagging lost data" : "", lateWin, msOf(S->targetFrames.load()));
            loggedDrops = drops;
        }
        loggedLost = lostNow;
        double marginNow = S->targetFrames.load();
        if (marginNow != lastMargin) {  // raised after a dropout
            lastMargin = marginNow;
            lastInChange = now;
            remember();
        } else if (autoBuf && now - lastInChange >= kDecaySec && msOf(marginNow) > prof.minMargin) {
            double ms = std::max(prof.minMargin, msOf(marginNow) - 0.5);
            S->targetFrames = ms * inRate / 1000.0;
            lastMargin = S->targetFrames.load();
            lastInChange = now;
            remember();
            logf("10 minutes without dropouts: safety margin lowered to %.1f ms", ms);
        }

        int glitches = S->outGlitches.load();
        if (glitches != loggedGlitches) {
            loggedGlitches = glitches;
            if (extraMs < kMaxExtraMs) extraMs = std::min(kMaxExtraMs, extraMs + 1.0);
            setExtra(extraMs);
            lastOutChange = now;
            remember();
            logf("Output ran dry: output woke up to %.1f ms late; output buffer raised to %.1f ms extra", lateWin, extraMs);
        } else if (now - lastOutChange >= kDecaySec && extraMs > prof.minExtra) {
            extraMs = std::max(prof.minExtra, extraMs - 0.5);
            setExtra(extraMs);
            lastOutChange = now;
            remember();
            logf("10 minutes without output trouble: output buffer lowered to %.1f ms extra", extraMs);
        }

        int skips = S->drops.load();
        if (skips != loggedSkips) {
            loggedSkips = skips;
            logf("Buffer stayed well above the margin: skipped back to low latency (%.0f ms skipped this session)",
                 S->skippedMs.load());
        }

        double latency = S->cap.periodMs() + S->levelMs.load() + filterMs + 1000.0 * S->outFill.load() / outRate;
        AcquireSRWLockExclusive(&g_lock);
        g_status.latencyMs = latency;
        g_status.dropouts = drops;
        ReleaseSRWLockExclusive(&g_lock);
        if (!opt.quiet) {
            printf("\rLatency ~%4.1f ms | buffer %4.1f ms, worst headroom %4.1f (margin %.1f) | out extra %.1f | clock %+5.0f ppm | dropouts %d   ",
                   latency, S->levelMs.load(), S->headMs.load(), msOf(S->targetFrames.load()), extraMs, S->ppm.load(), drops);
            fflush(stdout);
        }
        if (opt.seconds > 0 && now - start >= opt.seconds) { g_quit = true; break; }
    }
    if (nowSec() - start >= 10)
        logf("Session summary (%s): %.1f min, %d dropouts, %d output gaps, %d card lost-data flags; worst card gap %.0f ms, "
             "worst output wake-up %.1f ms late; margin %.1f ms, output extra %.1f ms, latency ~%.0f ms",
             opt.smooth ? "Smooth" : "Lowest latency", (nowSec() - start) / 60.0, S->underruns.load(), S->outGlitches.load(),
             S->capLost.load(), worstGap, worstLate,
             msOf(S->targetFrames.load()), extraMs, S->cap.periodMs() + S->levelMs.load() + filterMs + 1000.0 * S->outFill.load() / outRate);
    SetEvent(S->stopEv);
    WaitForMultipleObjects(2, th, TRUE, 5000);
    CloseHandle(th[0]);
    CloseHandle(th[1]);
    S->cap.client->Stop();
    S->ren.client->Stop();
    bool lost = S->failed && !g_quit;
    if (!opt.quiet) printf("\n");
    if (lost) {
        printf("Stream stopped: %s (0x%08lX). Reconnecting...\n", hrText(S->failHr), (unsigned long)S->failHr);
        note(St::Reconnecting, L"Stream stopped (" + wide(hrText(S->failHr)) + L"), reconnecting");
    }
    S->cap.close();
    S->ren.close();
    CloseHandle(S->stopEv);
    delete S;
    if (g_quit) return Next::Exit;
    if (restart) return Next::RetryNow;
    return lost ? Next::Retry : Next::Exit;
}

// Windows tells us when devices come and go and when the default device changes. When the
// output (or input) is set to "default", a new default device restarts the stream on it.
struct DeviceWatcher : IMMNotificationClient {
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // static object: no ref counting
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pp) override {
        if (IsEqualIID(iid, kIID_IUnknown) || IsEqualIID(iid, kIID_IMMNotificationClient)) { *pp = this; return S_OK; }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (role != eConsole) return S_OK;  // one call per role: react once
        g_devicesChanged = true;
        Options o = currentOptions();
        bool follows = flow == eRender ? (o.out.empty() || isDefaultSpec(o.out)) : isDefaultSpec(o.in);
        if (follows) SetEvent(g_restartEvent);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return kick(); }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return kick(); }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return kick(); }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    HRESULT kick() {
        g_devicesChanged = true;
        SetEvent(g_kickEvent);
        return S_OK;
    }
};

// Runs sessions until quit: waits for missing devices, reconnects lost ones, and reopens
// the devices whenever g_restartEvent is set (new device chosen, default changed, pause/resume).
static DWORD WINAPI engineThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&en))) {
        printf("Could not start Windows audio (MMDeviceEnumerator).\n");
        note(St::Error, L"Could not start Windows audio");
        CoUninitialize();
        return 1;
    }
    static DeviceWatcher watcher;
    bool watching = SUCCEEDED(en->RegisterEndpointNotificationCallback(&watcher));
    HANDLE wake[3] = {g_quitEvent, g_restartEvent, g_kickEvent};
    while (!g_quit) {
        if (g_paused) {
            note(St::Paused, L"Paused");
            WaitForMultipleObjects(2, wake, FALSE, INFINITE);
            continue;
        }
        ResetEvent(g_kickEvent);  // only device changes from now on should cut the retry wait short
        Next n = runSession(en, currentOptions());
        if (n == Next::Exit) break;
        if (n == Next::Retry) WaitForMultipleObjects(3, wake, FALSE, 2000);
    }
    if (watching) en->UnregisterEndpointNotificationCallback(&watcher);
    en->Release();
    CoUninitialize();
    return 0;
}

// -------------------------------------------------------------- config ----
static std::wstring exePath() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return std::wstring(path, n);
}
static std::wstring exeDir() {
    std::wstring s = exePath();
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}
static std::wstring configPath() { return exeDir() + L"audiopass.ini"; }

// audiopass-tuning.ini: one line per device pair, "<input>|<output>=<margin ms> <output extra ms>".
// Kept apart from audiopass.ini so that learning never rewrites your own settings.
static std::wstring tuningPath() { return exeDir() + L"audiopass-tuning.ini"; }

static std::vector<std::string> readLines(const std::wstring& path) {
    std::vector<std::string> out;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return out;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        if (!l.empty()) out.push_back(l);
    }
    fclose(f);
    return out;
}

static Tuning loadTuning(const std::string& key, const Profile& p) {
    Tuning t;
    t.marginMs = p.startMargin;
    t.extraMs = p.startExtra;
    for (auto& l : readLines(tuningPath())) {
        size_t eq = l.rfind('=');
        if (eq != std::string::npos && l.compare(0, eq, key) == 0 && eq == key.size())
            sscanf(l.c_str() + eq + 1, "%lf %lf", &t.marginMs, &t.extraMs);
    }
    t.marginMs = std::clamp(t.marginMs, p.minMargin, 30.0);
    t.extraMs = std::clamp(t.extraMs, p.minExtra, kMaxExtraMs);
    return t;
}

static void saveTuning(const std::string& key, const Tuning& t) {
    std::vector<std::string> lines;
    for (auto& l : readLines(tuningPath()))
        if (l.compare(0, key.size() + 1, key + "=") != 0) lines.push_back(l);
    char v[64];
    snprintf(v, sizeof v, "=%.1f %.1f", t.marginMs, t.extraMs);
    lines.push_back(key + v);
    FILE* f = _wfopen(tuningPath().c_str(), L"wb");
    if (!f) return;
    for (auto& l : lines) fprintf(f, "%s\r\n", l.c_str());
    fclose(f);
}

static bool loadConfig(Options& o) {
    FILE* f = _wfopen(configPath().c_str(), L"rb");
    if (!f) return false;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "input") o.in = wide(v);
        else if (k == "output") o.out = wide(v);
        else if (k == "margin_ms") o.marginMs = v == "auto" ? -1 : atof(v.c_str());
        else if (k == "period") o.minPeriod = v != "default";
        else if (k == "taps") o.taps = atoi(v.c_str()) <= 32 ? 32 : 64;
        else if (k == "gain_db") o.gainDb = atof(v.c_str());
        else if (k == "hint_shown") o.hintShown = v == "1";
        else if (k == "mode") o.smooth = v != "low";
    }
    fclose(f);
    return true;
}

static void saveConfig(const Options& o) {
    FILE* f = _wfopen(configPath().c_str(), L"wb");
    if (!f) { printf("(could not save audiopass.ini)\n"); return; }
    fprintf(f, "input=%s\noutput=%s\n", u8(o.in).c_str(), u8(o.out).c_str());
    if (o.marginMs < 0) fprintf(f, "margin_ms=auto\n"); else fprintf(f, "margin_ms=%g\n", o.marginMs);
    fprintf(f, "period=%s\ntaps=%d\ngain_db=%g\n", o.minPeriod ? "min" : "default", o.taps, o.gainDb);
    fprintf(f, "mode=%s\n", o.smooth ? "smooth" : "low");
    if (o.hintShown) fprintf(f, "hint_shown=1\n");
    fclose(f);
    printf("Saved to %s\n\n", u8(configPath()).c_str());
}

static std::wstring pick(IMMDeviceEnumerator* en, EDataFlow flow, const char* what) {
    auto list = listDevices(en, flow);
    if (list.empty()) { printf("No %s devices found.\n", what); return {}; }
    int sug = suggestIndex(en, flow, list);
    printf("%s devices:\n", what);
    for (size_t i = 0; i < list.size(); i++)
        printf("  [%zu] %s%s\n", i + 1, u8(list[i].name).c_str(), (int)i == sug ? "   <- suggested" : "");
    printf("Choose %s [Enter = %d]: ", what, sug + 1);
    fflush(stdout);
    char buf[64] = {0};
    if (!fgets(buf, sizeof buf, stdin)) buf[0] = 0;
    int k = atoi(buf) - 1;
    if (k < 0 || k >= (int)list.size()) k = sug;
    printf("\n");
    return list[k].name;
}

static void printDevices(IMMDeviceEnumerator* en) {
    for (EDataFlow flow : {eCapture, eRender}) {
        printf("%s devices:\n", flow == eCapture ? "Input" : "Output");
        auto list = listDevices(en, flow);
        for (size_t i = 0; i < list.size(); i++) {
            std::string extra;
            IMMDevice* d = nullptr;
            IAudioClient* c = nullptr;
            if (SUCCEEDED(en->GetDevice(list[i].id.c_str(), &d)) &&
                SUCCEEDED(d->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&c))) {
                WAVEFORMATEX* wf = nullptr;
                Fmt f;
                if (SUCCEEDED(c->GetMixFormat(&wf)) && parseFmt(wf, f)) {
                    char b[128];
                    snprintf(b, sizeof b, "%d Hz, %d ch", f.rate, f.ch);
                    extra = b;
                    IAudioClient3* c3 = nullptr;
                    UINT32 def = 0, fund = 0, mn = 0, mx = 0;
                    if (SUCCEEDED(c->QueryInterface(kIID_IAudioClient3, (void**)&c3)) &&
                        SUCCEEDED(c3->GetSharedModeEnginePeriod(wf, &def, &fund, &mn, &mx))) {
                        snprintf(b, sizeof b, ", period %.2f ms (min %.2f)", 1000.0 * def / f.rate, 1000.0 * mn / f.rate);
                        extra += b;
                    }
                    safeRelease(c3);
                }
                if (wf) CoTaskMemFree(wf);
            }
            safeRelease(c);
            safeRelease(d);
            printf("  [%zu] %s  (%s)\n", i + 1, u8(list[i].name).c_str(), extra.c_str());
        }
        printf("\n");
    }
}

static void usage() {
    printf(
        "audiopass - low-latency \"Listen to this device\" replacement\n\n"
        "  audiopass                 run with saved settings (asks for devices the first time)\n"
        "  audiopass --setup         choose input and output again and save them\n"
        "  audiopass --list          list devices with their formats and engine periods\n\n"
        "Options (override the saved settings for this run):\n"
        "  --in <n|name>             input device: number from --list, or part of its name\n"
        "  --out <n|name|default>    output device; default = follow Windows' default output\n"
        "  --margin <ms|auto>        spare audio kept at the worst moment (auto: starts at 2,\n"
        "                            +1 ms each time it runs dry). Lower = less latency\n"
        "  --period <min|default>    min = smallest engine period the driver allows (default)\n"
        "  --taps <32|64>            resampler length: 64 = best quality, 32 = 0.3 ms less delay\n"
        "  --gain <dB>               volume adjustment, e.g. --gain -6\n"
        "  --mode <smooth|low>       smooth = extra spare audio, avoids dropouts (default);\n"
        "                            low = lowest latency, runs tighter\n"
        "  --quiet                   no status line\n"
        "  --save                    save these options as the new defaults\n");
}

// ----------------------------------------------------------------- icon ----
// The app and status icon: a speaker on a coloured disc, with sound waves while playing.
// Returns s*s straight-alpha BGRA pixels, top row first.
static std::vector<uint32_t> drawIcon(int s, BYTE r, BYTE g, BYTE b, bool waves) {
    std::vector<uint32_t> px((size_t)s * s, 0);
    auto glyph = [waves](double x, double y) {
        if (x >= 0.20 && x <= 0.33 && std::fabs(y - 0.5) <= 0.11) return true;  // speaker body
        if (x >= 0.33 && x <= 0.50 && std::fabs(y - 0.5) <= 0.11 + (x - 0.33) / 0.17 * 0.15) return true;  // cone
        if (!waves) return false;
        double dx = x - 0.47, dy = y - 0.5, rr = std::hypot(dx, dy);
        return dx > 0 && std::fabs(dy) <= dx * 1.2 && (std::fabs(rr - 0.18) <= 0.04 || std::fabs(rr - 0.31) <= 0.04);
    };
    const int SS = 4;  // 4x4 supersampling for smooth edges
    for (int py = 0; py < s; py++)
        for (int pxl = 0; pxl < s; pxl++) {
            int disc = 0, mark = 0;
            for (int sy = 0; sy < SS; sy++)
                for (int sx = 0; sx < SS; sx++) {
                    double x = (pxl + (sx + 0.5) / SS) / s, y = (py + (sy + 0.5) / SS) / s;
                    if (std::hypot(x - 0.5, y - 0.5) <= 0.5) {
                        disc++;
                        if (glyph(x, y)) mark++;
                    }
                }
            if (!disc) continue;
            double t = (double)mark / disc;
            auto mix = [t](BYTE c) { return (uint32_t)(c + (255 - c) * t + 0.5); };
            uint32_t a = (uint32_t)(255.0 * disc / (SS * SS) + 0.5);
            px[(size_t)py * s + pxl] = (a << 24) | (mix(r) << 16) | (mix(g) << 8) | mix(b);
        }
    return px;
}

// Writes the app icon (for the exe, built in from audiopass.rc) at the sizes Windows asks for.
static bool writeIcoFile(const std::wstring& path) {
    const int sizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128};
    const int n = (int)(sizeof sizes / sizeof sizes[0]);
    std::vector<std::vector<BYTE>> imgs;
    for (int s : sizes) {
        auto px = drawIcon(s, 0x2E, 0x9E, 0x5B, true);
        BITMAPINFOHEADER h = {};
        h.biSize = sizeof h;
        h.biWidth = s;
        h.biHeight = 2 * s;  // colour + mask
        h.biPlanes = 1;
        h.biBitCount = 32;
        h.biCompression = BI_RGB;
        size_t maskRow = (size_t)((s + 31) / 32) * 4;
        h.biSizeImage = (DWORD)((size_t)s * s * 4 + maskRow * s);
        std::vector<BYTE> img(sizeof h + h.biSizeImage, 0);  // the mask stays zero: alpha decides
        memcpy(img.data(), &h, sizeof h);
        BYTE* p = img.data() + sizeof h;
        for (int y = 0; y < s; y++) memcpy(p + (size_t)y * s * 4, &px[(size_t)(s - 1 - y) * s], (size_t)s * 4);
        imgs.push_back(std::move(img));
    }
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    auto put16 = [f](uint16_t v) { fwrite(&v, 2, 1, f); };
    auto put32 = [f](uint32_t v) { fwrite(&v, 4, 1, f); };
    put16(0); put16(1); put16((uint16_t)n);
    uint32_t off = 6 + 16 * n;
    for (int i = 0; i < n; i++) {
        BYTE wh = (BYTE)(sizes[i] >= 256 ? 0 : sizes[i]);
        fputc(wh, f); fputc(wh, f); fputc(0, f); fputc(0, f);
        put16(1); put16(32); put32((uint32_t)imgs[i].size()); put32(off);
        off += (uint32_t)imgs[i].size();
    }
    for (auto& img : imgs) fwrite(img.data(), 1, img.size(), f);
    return fclose(f) == 0;
}

// ------------------------------------------------------------ window UI ----
#ifdef AUDIOPASS_GUI
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
static const UINT WM_TRAY = WM_APP + 1, WM_SHOWUI = WM_APP + 2;
enum { IDC_IN = 101, IDC_OUT, IDC_STARTUP, IDC_MODE, ID_OPEN = 1, ID_PAUSE, ID_EXIT };
static const wchar_t* kWndClass = L"audiopass-window";
static const DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kApprovedKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static const wchar_t* kValueName = L"audiopass";
static const BYTE kStateRgb[4][3] = {{0x2E, 0x9E, 0x5B}, {0xD8, 0x9B, 0x1A}, {0x80, 0x80, 0x80}, {0xC8, 0x3C, 0x3C}};

static IMMDeviceEnumerator* g_uiEn = nullptr;
static HANDLE g_engine = nullptr;
static HWND g_wnd, g_cbIn, g_cbOut, g_cbMode, g_chk;
static HICON g_trayIcons[4], g_statusIcons[4];
static NOTIFYICONDATAW g_nid;
static bool g_iconAdded = false, g_dark = false;
static UINT g_wmTaskbarCreated = 0;
static int g_dpi = 96;
static HFONT g_font, g_fontBold;
static HBRUSH g_bg, g_listBg;
static RECT g_rcStatus, g_rcInLabel, g_rcOutLabel, g_rcModeLabel, g_rcChkLabel;
static std::vector<DevInfo> g_inList, g_outList;

static int S(int v) { return MulDiv(v, g_dpi, 96); }
static COLORREF textColor() { return g_dark ? RGB(255, 255, 255) : RGB(26, 26, 26); }
static COLORREF subColor() { return g_dark ? RGB(160, 160, 160) : RGB(96, 96, 96); }
static COLORREF bgColor() { return g_dark ? RGB(32, 32, 32) : RGB(243, 243, 243); }

// 0 running, 1 waiting/reconnecting, 2 paused, 3 error
static int stateIcon(St st) {
    switch (st) {
    case St::Running: return 0;
    case St::Paused: return 2;
    case St::Error: return 3;
    default: return 1;
    }
}

static HICON makeIcon(int s, int state) {
    auto px = drawIcon(s, kStateRgb[state][0], kStateRgb[state][1], kStateRgb[state][2], state == 0);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    std::vector<BYTE> zeros((size_t)((s + 15) / 16 * 2) * s, 0);
    HBITMAP mask = CreateBitmap(s, s, 1, 1, zeros.data());
    HICON h = nullptr;
    if (color && mask) {
        memcpy(bits, px.data(), px.size() * 4);
        ICONINFO ii = {TRUE, 0, 0, mask, color};
        h = CreateIconIndirect(&ii);
    }
    if (color) DeleteObject(color);
    if (mask) DeleteObject(mask);
    return h ? h : LoadIcon(nullptr, IDI_APPLICATION);
}

static std::wstring statusText(const Status& s) {
    if (s.state == St::Running) {
        wchar_t b[96];
        swprintf(b, 96, L"Playing  \u00B7  ~%.0f ms  \u00B7  %d dropout%ls", s.latencyMs, s.dropouts, s.dropouts == 1 ? L"" : L"s");
        return b;
    }
    if (s.state == St::Paused) return L"Paused";
    return s.msg.empty() ? L"Starting" : s.msg;
}

// --- Start with Windows. The same switch as Task Manager > Startup apps: a Run entry that is
// always there, plus Windows' own on/off value for it (StartupApproved: 02 on, 03 off).
static std::wstring startupCommand() { return L"\"" + exePath() + L"\" --background"; }
static bool runEntry(std::wstring* value) {
    wchar_t buf[1024];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return false;
    if (value) *value = buf;
    return true;
}
static bool writeRunEntry() {
    std::wstring cmd = startupCommand();
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kValueName, REG_SZ, cmd.c_str(),
                           (DWORD)((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
static bool setApproved(bool on) {
    BYTE b[12] = {};
    b[0] = on ? 2 : 3;
    if (!on) {  // Task Manager stores when it was turned off
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        memcpy(b + 4, &ft, sizeof ft);
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, kApprovedKey, kValueName, REG_BINARY, b, sizeof b) == ERROR_SUCCESS;
}
static bool startupEnabled() {
    if (!runEntry(nullptr)) return false;
    BYTE b[16];
    DWORD size = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, kValueName, RRF_RT_REG_BINARY, nullptr, b, &size) == ERROR_SUCCESS && size >= 1)
        return !(b[0] & 1);
    return true;
}
static bool setStartup(bool on) { return writeRunEntry() && setApproved(on); }
// Keeps audiopass listed in Task Manager > Startup apps: added switched off the first time, and
// pointed at this exe if the folder moved. Never flips it on or off by itself.
static void ensureStartupListed() {
    std::wstring run;
    if (!runEntry(&run)) {
        if (writeRunEntry() && setApproved(false)) logf("Added to Startup apps (off; turn it on here or in Task Manager)");
        return;
    }
    if (lower(run) != lower(startupCommand()) && writeRunEntry()) logf("Startup entry now points to %s", u8(exePath()).c_str());
}

// --- Theme: follows Windows' light/dark app setting.
static bool systemDark() {
    DWORD v = 1, size = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &size);
    return v == 0;
}
// Dark context menus need uxtheme's unnamed exports (SetPreferredAppMode & co, Windows 10 1903+).
static void allowDarkMenus(HWND h) {
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    auto setMode = (int(WINAPI*)(int))(void*)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    auto allowWnd = (BOOL(WINAPI*)(HWND, BOOL))(void*)GetProcAddress(ux, MAKEINTRESOURCEA(133));
    auto flush = (void(WINAPI*)())(void*)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (setMode) setMode(1);  // AllowDark: menus follow the system theme
    if (allowWnd) allowWnd(h, TRUE);
    if (flush) flush();
}
static void applyTheme() {
    g_dark = systemDark();
    if (g_bg) DeleteObject(g_bg);
    if (g_listBg) DeleteObject(g_listBg);
    g_bg = CreateSolidBrush(bgColor());
    g_listBg = CreateSolidBrush(RGB(43, 43, 43));
    BOOL d = g_dark;
    DwmSetWindowAttribute(g_wnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof d);
    for (HWND cb : {g_cbIn, g_cbOut, g_cbMode}) {
        SetWindowTheme(cb, g_dark ? L"DarkMode_CFD" : nullptr, nullptr);
        COMBOBOXINFO ci = {};
        ci.cbSize = sizeof ci;
        if (GetComboBoxInfo(cb, &ci)) SetWindowTheme(ci.hwndList, g_dark ? L"DarkMode_Explorer" : nullptr, nullptr);
    }
    SetWindowTheme(g_chk, g_dark ? L"DarkMode_Explorer" : nullptr, nullptr);
    RedrawWindow(g_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static void makeFonts() {
    if (g_font) DeleteObject(g_font);
    if (g_fontBold) DeleteObject(g_fontBold);
    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, g_dpi);
    LOGFONTW lf = ncm.lfMessageFont;
    g_font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD;
    lf.lfHeight = lf.lfHeight * 8 / 7;
    g_fontBold = CreateFontIndirectW(&lf);
    for (HWND c : {g_cbIn, g_cbOut, g_cbMode, g_chk}) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, FALSE);
    for (int i = 0; i < 4; i++) {
        if (g_statusIcons[i]) DestroyIcon(g_statusIcons[i]);
        g_statusIcons[i] = makeIcon(S(16), i);
    }
}

// Status line, Input, Output, Start with Windows. Sizes in 96-dpi units, scaled to the monitor.
static void layout(const RECT* suggested) {
    const int m = S(20), w = S(400);
    int y = S(18);
    g_rcStatus = {m, y, w - m, y + S(24)};
    y += S(24) + S(16);
    g_rcInLabel = {m, y, w - m, y + S(18)};
    y += S(22);
    MoveWindow(g_cbIn, m, y, w - 2 * m, S(300), FALSE);
    RECT r;
    GetWindowRect(g_cbIn, &r);
    int ch = r.bottom - r.top;
    y += ch + S(14);
    g_rcOutLabel = {m, y, w - m, y + S(18)};
    y += S(22);
    MoveWindow(g_cbOut, m, y, w - 2 * m, S(300), FALSE);
    y += ch + S(14);
    g_rcModeLabel = {m, y, w - m, y + S(18)};
    y += S(22);
    MoveWindow(g_cbMode, m, y, w - 2 * m, S(120), FALSE);
    y += ch + S(18);
    int box = S(20);
    MoveWindow(g_chk, m, y, box, box, FALSE);
    g_rcChkLabel = {m + box + S(4), y, w - m, y + box};
    y += box + S(20);

    RECT wr = {0, 0, w, y};
    AdjustWindowRectExForDpi(&wr, kStyle, FALSE, 0, g_dpi);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (suggested) {
        SetWindowPos(g_wnd, nullptr, suggested->left, suggested->top, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        SetWindowPos(g_wnd, nullptr, wa.left + (wa.right - wa.left - ww) / 2, wa.top + (wa.bottom - wa.top - wh) / 2, ww, wh,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static void fillCombo(HWND cb, const std::vector<std::wstring>& items, int sel) {
    SendMessageW(cb, WM_SETREDRAW, FALSE, 0);
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    for (auto& s : items) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)s.c_str());
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
    SendMessageW(cb, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(cb, nullptr, TRUE);
}

// Output list: "Default playback device (name)" first, then every device. A chosen device that
// is unplugged stays listed as "(not connected)" so you can see what audiopass is waiting for.
static void populateDevices() {
    Options o = currentOptions();
    g_inList = listDevices(g_uiEn, eCapture);
    g_outList = listDevices(g_uiEn, eRender);

    std::vector<std::wstring> items;
    for (auto& d : g_inList) items.push_back(d.name);
    int sel = resolveIndex(g_uiEn, eCapture, g_inList, o.in);
    if (sel < 0 && !o.in.empty()) {
        items.push_back(o.in + L"  (not connected)");
        sel = (int)items.size() - 1;
    }
    fillCombo(g_cbIn, items, sel);

    items.clear();
    std::wstring def = defaultId(g_uiEn, eRender), defName;
    for (auto& d : g_outList)
        if (d.id == def) defName = d.name;
    items.push_back(defName.empty() ? std::wstring(L"Default playback device")
                                    : L"Default playback device  (" + defName + L")");
    for (auto& d : g_outList) items.push_back(d.name);
    if (o.out.empty() || isDefaultSpec(o.out)) {
        sel = 0;
    } else {
        sel = resolveIndex(g_uiEn, eRender, g_outList, o.out);
        if (sel >= 0) sel++;
        else {
            items.push_back(o.out + L"  (not connected)");
            sel = (int)items.size() - 1;
        }
    }
    fillCombo(g_cbOut, items, sel);
}

static void chooseDevice(bool input, const std::wstring& value) {
    Options copy;
    AcquireSRWLockExclusive(&g_lock);
    std::wstring& slot = input ? g_opt.in : g_opt.out;
    bool same = lower(slot) == lower(value);
    slot = value;
    copy = g_opt;
    ReleaseSRWLockExclusive(&g_lock);
    if (same) return;
    saveConfig(copy);
    logf("%s set to \"%s\"", input ? "Input" : "Output", u8(value).c_str());
    SetEvent(g_restartEvent);
}

// --- Tray icon
static std::wstring menuText(std::wstring s) {  // '&' would underline the next letter
    for (size_t i = 0; (i = s.find(L'&', i)) != std::wstring::npos; i += 2) s.insert(i, 1, L'&');
    return s;
}

static void refreshTray() {
    Status s = currentStatus();
    int icon = stateIcon(s.state);
    std::wstring t;
    if (s.state == St::Running) {
        wchar_t b[256];
        swprintf(b, 256, L"audiopass  ~%.0f ms\n%ls \u2192 %ls", s.latencyMs, s.in.c_str(), s.out.c_str());
        t = b;
    } else {
        t = L"audiopass\n" + statusText(s);
    }
    size_t cap = sizeof g_nid.szTip / sizeof(wchar_t);
    if (t.size() >= cap) t = t.substr(0, cap - 4) + L"...";
    bool changed = g_nid.hIcon != g_trayIcons[icon] || t != g_nid.szTip;
    g_nid.hIcon = g_trayIcons[icon];
    wcsncpy(g_nid.szTip, t.c_str(), cap - 1);
    g_nid.szTip[cap - 1] = 0;
    if (!g_iconAdded) {  // retried every second: Explorer may not be up yet at sign-in
        if (Shell_NotifyIconW(NIM_ADD, &g_nid)) {
            g_iconAdded = true;
            g_nid.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
        }
    } else if (changed) {
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void showUi() {
    populateDevices();
    SendMessageW(g_cbMode, CB_SETCURSEL, currentOptions().smooth ? 0 : 1, 0);
    SendMessageW(g_chk, BM_SETCHECK, startupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    InvalidateRect(g_wnd, nullptr, FALSE);
    ShowWindow(g_wnd, IsIconic(g_wnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_wnd);
}

// Closing the window only hides it; audio keeps playing. Says so once.
static void hideUi() {
    ShowWindow(g_wnd, SW_HIDE);
    Options copy;
    AcquireSRWLockExclusive(&g_lock);
    bool first = !g_opt.hintShown;
    g_opt.hintShown = true;
    copy = g_opt;
    ReleaseSRWLockExclusive(&g_lock);
    if (!first || !g_iconAdded) return;
    saveConfig(copy);
    g_nid.uFlags |= NIF_INFO;
    wcscpy(g_nid.szInfoTitle, L"audiopass is still playing");
    wcscpy(g_nid.szInfo, L"It keeps running in the tray. Click the icon to open it, right-click to exit.");
    g_nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    g_nid.uFlags &= ~NIF_INFO;
}

static void togglePause() {
    g_paused = !g_paused;
    if (!g_paused) logf("Resumed");
    SetEvent(g_restartEvent);
}

static void trayMenu(int x, int y) {
    std::wstring head = statusText(currentStatus());
    if (head.size() > 70) head = head.substr(0, 67) + L"...";
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, menuText(head).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_OPEN, L"Open audiopass");
    AppendMenuW(m, MF_STRING, ID_PAUSE, g_paused ? L"Resume" : L"Pause");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    SetMenuDefaultItem(m, ID_OPEN, FALSE);
    SetForegroundWindow(g_wnd);  // so the menu closes when you click elsewhere
    UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    UINT cmd = (UINT)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | align, x, y, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd == ID_OPEN) showUi();
    else if (cmd == ID_PAUSE) togglePause();
    else if (cmd == ID_EXIT) DestroyWindow(g_wnd);
    refreshTray();
}

static void stopEngine() {
    if (!g_engine) return;
    g_quit = true;
    SetEvent(g_quitEvent);
    WaitForSingleObject(g_engine, 5000);
    CloseHandle(g_engine);
    g_engine = nullptr;
}

static void paint() {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(g_wnd, &ps);
    RECT rc;
    GetClientRect(g_wnd, &rc);
    FillRect(dc, &rc, g_bg);
    SetBkMode(dc, TRANSPARENT);
    Status s = currentStatus();
    int is = S(16);
    DrawIconEx(dc, g_rcStatus.left, g_rcStatus.top + (g_rcStatus.bottom - g_rcStatus.top - is) / 2,
               g_statusIcons[stateIcon(s.state)], is, is, 0, nullptr, DI_NORMAL);
    RECT tr = g_rcStatus;
    tr.left += is + S(10);
    HGDIOBJ old = SelectObject(dc, g_fontBold);
    SetTextColor(dc, textColor());
    DrawTextW(dc, statusText(s).c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, g_font);
    SetTextColor(dc, subColor());
    DrawTextW(dc, L"Input", -1, &g_rcInLabel, DT_SINGLELINE | DT_BOTTOM | DT_NOPREFIX);
    DrawTextW(dc, L"Output", -1, &g_rcOutLabel, DT_SINGLELINE | DT_BOTTOM | DT_NOPREFIX);
    DrawTextW(dc, L"Mode", -1, &g_rcModeLabel, DT_SINGLELINE | DT_BOTTOM | DT_NOPREFIX);
    SetTextColor(dc, textColor());
    DrawTextW(dc, L"Start with Windows", -1, &g_rcChkLabel, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, old);
    EndPaint(g_wnd, &ps);
}

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (g_wmTaskbarCreated && msg == g_wmTaskbarCreated) {  // Explorer restarted: add the icon again
        g_iconAdded = false;
        refreshTray();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        switch (LOWORD(l)) {
        case NIN_SELECT: case NIN_KEYSELECT: showUi(); break;
        case WM_CONTEXTMENU: trayMenu(GET_X_LPARAM(w), GET_Y_LPARAM(w)); break;
        }
        return 0;
    case WM_SHOWUI:  // a second launch asks the running copy to show itself
        showUi();
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (g_quit || !IsWindowVisible(h)) return 0;  // controls send notifications while being destroyed
        if (id == IDCANCEL) hideUi();  // Esc
        else if (id == IDC_STARTUP && code == BN_CLICKED) {
            bool on = SendMessageW(g_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (setStartup(on)) logf("Start with Windows: %s", on ? "on" : "off");
            else {
                SendMessageW(g_chk, BM_SETCHECK, on ? BST_UNCHECKED : BST_CHECKED, 0);
                MessageBoxW(h, L"Could not change the Windows startup setting.", L"audiopass", MB_ICONWARNING);
            }
        } else if ((id == IDC_IN || id == IDC_OUT) && code == CBN_DROPDOWN) {
            populateDevices();
        } else if (code == CBN_SELENDOK && id == IDC_MODE) {
            bool smooth = SendMessageW(g_cbMode, CB_GETCURSEL, 0, 0) == 0;
            Options copy;
            AcquireSRWLockExclusive(&g_lock);
            bool changed = g_opt.smooth != smooth;
            g_opt.smooth = smooth;
            copy = g_opt;
            ReleaseSRWLockExclusive(&g_lock);
            if (changed) {
                saveConfig(copy);
                logf("Mode set to %s", smooth ? "Smooth" : "Lowest latency");
                SetEvent(g_restartEvent);
            }
        } else if (code == CBN_SELENDOK && (id == IDC_IN || id == IDC_OUT)) {
            // Act only on a real choice, and only if it names a different device than the
            // current setting resolves to (the setting may be a short or partial name).
            Options o = currentOptions();
            if (id == IDC_IN) {
                int i = (int)SendMessageW(g_cbIn, CB_GETCURSEL, 0, 0);
                if (i >= 0 && i < (int)g_inList.size() && i != resolveIndex(g_uiEn, eCapture, g_inList, o.in))
                    chooseDevice(true, g_inList[i].name);
            } else {
                int i = (int)SendMessageW(g_cbOut, CB_GETCURSEL, 0, 0);
                bool curDefault = o.out.empty() || isDefaultSpec(o.out);
                if (i == 0 && !curDefault) chooseDevice(false, L"default");
                else if (i > 0 && i <= (int)g_outList.size() &&
                         (curDefault || i - 1 != resolveIndex(g_uiEn, eRender, g_outList, o.out)))
                    chooseDevice(false, g_outList[i - 1].name);
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {  // the "Start with Windows" text toggles the box too
        POINT p = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (PtInRect(&g_rcChkLabel, p)) SendMessageW(g_chk, BM_CLICK, 0, 0);
        return 0;
    }
    case WM_ACTIVATE:  // it may have been switched in Task Manager meanwhile
        if (LOWORD(w) != WA_INACTIVE) SendMessageW(g_chk, BM_SETCHECK, startupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    case WM_TIMER:
        if (w == 2) {  // --seconds elapsed
            DestroyWindow(h);
            return 0;
        }
        refreshTray();
        if (IsWindowVisible(h)) {
            InvalidateRect(h, &g_rcStatus, FALSE);
            if (g_devicesChanged.exchange(false) && !SendMessageW(g_cbIn, CB_GETDROPPEDSTATE, 0, 0) &&
                !SendMessageW(g_cbOut, CB_GETDROPPEDSTATE, 0, 0))
                populateDevices();
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;  // WM_PAINT fills the background
    case WM_PAINT:
        paint();
        return 0;
    case WM_CTLCOLORSTATIC: {  // the checkbox
        HDC dc = (HDC)w;
        SetTextColor(dc, textColor());
        SetBkColor(dc, bgColor());
        return (LRESULT)g_bg;
    }
    case WM_CTLCOLORLISTBOX:  // the open drop-down lists
        if (g_dark) {
            HDC dc = (HDC)w;
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkColor(dc, RGB(43, 43, 43));
            return (LRESULT)g_listBg;
        }
        break;
    case WM_SETTINGCHANGE:
        if (l && !wcscmp((const wchar_t*)l, L"ImmersiveColorSet")) applyTheme();
        break;
    case WM_DPICHANGED:
        g_dpi = HIWORD(w);
        makeFonts();
        layout((const RECT*)l);
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    case WM_CLOSE:
        hideUi();
        return 0;
    case WM_ENDSESSION:
        if (w) {
            stopEngine();
            logf("Windows is shutting down");
        }
        return 0;
    case WM_DESTROY:
        if (g_iconAdded) Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}

static void openLog() {
    std::wstring path = exeDir() + L"audiopass.log";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > 512 * 1024))
        MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_log = _wfopen(path.c_str(), L"ab");
}

static int guiMain(const Options& o, bool background) {
    HANDLE single = CreateMutexW(nullptr, FALSE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kWndClass, nullptr);
        if (other) {
            if (!background) {
                DWORD pid = 0;
                GetWindowThreadProcessId(other, &pid);
                AllowSetForegroundWindow(pid);
                PostMessageW(other, WM_SHOWUI, 0, 0);
            }
        } else if (!background) {
            MessageBoxW(nullptr, L"audiopass is already playing in a console window.\nClose that first, or you'd hear the audio twice.",
                        L"audiopass", MB_ICONINFORMATION);
        }
        return 0;
    }
    openLog();
    logf("audiopass started%s", background ? " at sign-in" : "");
    g_opt = o;
    g_opt.quiet = true;
    g_opt.seconds = 0;  // --seconds is a window timer here
    g_quitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_restartEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_kickEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&g_uiEn))) {
        MessageBoxW(nullptr, L"Could not start Windows audio.", L"audiopass", MB_ICONERROR);
        return 1;
    }
    ensureStartupListed();

    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hi;
    wc.hIcon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);
    g_wnd = CreateWindowExW(0, kWndClass, L"audiopass", kStyle, 0, 0, 100, 100, nullptr, nullptr, hi, nullptr);
    allowDarkMenus(g_wnd);
    g_dpi = (int)GetDpiForWindow(g_wnd);
    DWORD comboStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST;
    g_cbIn = CreateWindowExW(0, L"COMBOBOX", nullptr, comboStyle, 0, 0, 10, 300, g_wnd, (HMENU)(INT_PTR)IDC_IN, hi, nullptr);
    g_cbOut = CreateWindowExW(0, L"COMBOBOX", nullptr, comboStyle, 0, 0, 10, 300, g_wnd, (HMENU)(INT_PTR)IDC_OUT, hi, nullptr);
    g_cbMode = CreateWindowExW(0, L"COMBOBOX", nullptr, comboStyle, 0, 0, 10, 120, g_wnd, (HMENU)(INT_PTR)IDC_MODE, hi, nullptr);
    SendMessageW(g_cbMode, CB_ADDSTRING, 0, (LPARAM)L"Smooth: avoids dropouts (a few ms more delay)");
    SendMessageW(g_cbMode, CB_ADDSTRING, 0, (LPARAM)L"Lowest latency: tighter timing, may drop out");
    g_chk = CreateWindowExW(0, L"BUTTON", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 10, 10, g_wnd,
                            (HMENU)(INT_PTR)IDC_STARTUP, hi, nullptr);
    makeFonts();
    applyTheme();
    layout(nullptr);

    int ts = GetSystemMetrics(SM_CXSMICON);
    for (int i = 0; i < 4; i++) g_trayIcons[i] = makeIcon(ts, i);
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAY;
    refreshTray();
    SetTimer(g_wnd, 1, 1000, nullptr);
    if (o.seconds > 0) SetTimer(g_wnd, 2, (UINT)(o.seconds * 1000), nullptr);

    g_engine = CreateThread(nullptr, 0, engineThread, nullptr, 0, nullptr);
    if (!background) showUi();
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_wnd, &m)) continue;  // Tab between controls, Esc hides
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    stopEngine();
    logf("audiopass stopped");
    g_uiEn->Release();
    CoUninitialize();
    CloseHandle(single);
    return 0;
}
#endif

int main() {
    SetConsoleOutputCP(CP_UTF8);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    Options o;
    bool haveConfig = loadConfig(o);
    bool list = false, setup = false, save = false, chose = false, background = false;
    std::wstring iconOut;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
        if (a == L"--list" || a == L"-l") list = true;
        else if (a == L"--setup") setup = true;
        else if (a == L"--save") save = true;
        else if (a == L"--in") { o.in = next(); chose = true; }
        else if (a == L"--out") { o.out = next(); chose = true; }
        else if (a == L"--margin") { std::wstring v = next(); o.marginMs = v == L"auto" ? -1 : _wtof(v.c_str()); }
        else if (a == L"--period") o.minPeriod = next() != L"default";
        else if (a == L"--taps") o.taps = _wtoi(next().c_str()) <= 32 ? 32 : 64;
        else if (a == L"--gain") o.gainDb = _wtof(next().c_str());
        else if (a == L"--quiet") o.quiet = true;
        else if (a == L"--mode") o.smooth = next() != L"low";
        else if (a == L"--seconds") o.seconds = _wtof(next().c_str());
        else if (a == L"--background") background = true;  // started at sign-in: tray only
        else if (a == L"--write-icon") iconOut = next();     // build step: writes audiopass.ico
        else { usage(); return a == L"--help" || a == L"-h" || a == L"/?" ? 0 : 1; }
    }
    LocalFree(argv);

    if (!iconOut.empty()) return writeIcoFile(iconOut) ? 0 : 1;
#ifdef AUDIOPASS_GUI
    (void)list; (void)setup; (void)save; (void)chose; (void)haveConfig;
    return guiMain(o, background);
#endif
    (void)background;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&en))) {
        printf("Could not start Windows audio (MMDeviceEnumerator).\n");
        return 1;
    }
    if (list) { printDevices(en); return 0; }

    if (setup || (!haveConfig && !chose)) {
        o.in = pick(en, eCapture, "Input");
        o.out = pick(en, eRender, "Output");
        if (o.in.empty() || o.out.empty()) return 1;
        save = true;
    }
    if (save) saveConfig(o);
    en->Release();

    HANDLE single = CreateMutexW(nullptr, FALSE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("audiopass is already playing (look for its tray icon). Stop it first, or you'd hear the audio twice.\n");
        return 1;
    }
    g_opt = o;
    g_logToConsole = !o.quiet;
    g_quitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_restartEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_kickEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    SetConsoleCtrlHandler(onCtrl, TRUE);
    engineThread(nullptr);
    CloseHandle(single);
    CoUninitialize();
    return 0;
}
