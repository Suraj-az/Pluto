// Pluto - Quick Edit video editor: voice-over recording from the microphone.
//
// WASAPI shared mode on its own thread (COM MTA there, nothing on the UI thread): the default capture device in its own
// mix format, polled every 10 ms, converted to 16-bit PCM and streamed into a WAV file (memory stays flat however long
// the take is). Before Arm() the samples only feed the level meter, so the 3-2-1 count-in is not in the file.
// Tests: PLUTO_VO_INJECT=tone:<hz> (a sine) or =<path to a 16-bit / float WAV> replaces the microphone, paced in real time.
#include "edit/edit_av.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <cmath>

namespace glimpse::edit::av {

struct VoiceRecorder::Impl {
    std::thread th;
    std::atomic<bool> stop{false}, armed{false}, running{false};
    std::atomic<float> level{0};
    std::atomic<uint64_t> frames{0};
    std::atomic<int> rate{48000};
    mutable std::mutex mx;
    std::wstring error, path, input;
    HANDLE file = INVALID_HANDLE_VALUE;
    int outCh = 2;
    uint64_t dataBytes = 0;

    void Fail(const std::wstring& e) { std::lock_guard<std::mutex> l(mx); if (error.empty()) error = e; }

    bool WriteHeader() {
        if (file == INVALID_HANDLE_VALUE) return false;
        uint32_t r = (uint32_t)rate.load(), d = (uint32_t)std::min<uint64_t>(dataBytes, 0xFFFFFFF0ull);
        struct { char riff[4]; uint32_t size; char wave[4]; char fmt[4]; uint32_t fmtSize; uint16_t tag, ch; uint32_t rate, bps; uint16_t align, bits;
                 char data[4]; uint32_t dsize; } hd{{'R', 'I', 'F', 'F'}, 36 + d, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 16, 1, (uint16_t)outCh, r,
                                                    r * outCh * 2, (uint16_t)(outCh * 2), 16, {'d', 'a', 't', 'a'}, d};
        LARGE_INTEGER z{};
        if (!SetFilePointerEx(file, z, nullptr, FILE_BEGIN)) return false;
        DWORD w;
        if (!WriteFile(file, &hd, sizeof hd, &w, nullptr) || w != sizeof hd) return false;
        LARGE_INTEGER end{};
        return SetFilePointerEx(file, end, nullptr, FILE_END) != FALSE;
    }

    // interleaved float samples, `ch` channels
    void Feed(const float* p, size_t n, int ch, int r) {
        rate = r;
        float peak = 0;
        for (size_t i = 0; i < n * ch; ++i) peak = std::max(peak, std::fabs(p[i]));
        float old = level.load();
        level = std::max(peak, old * 0.82f);
        if (!armed.load() || file == INVALID_HANDLE_VALUE) return;
        std::vector<int16_t> o(n * outCh);
        for (size_t f = 0; f < n; ++f)
            for (int c = 0; c < outCh; ++c) {
                float v = p[f * ch + std::min(c, ch - 1)];
                o[f * outCh + c] = (int16_t)std::lround(std::clamp(v, -1.f, 1.f) * 32767.f);
            }
        DWORD w = 0;
        const size_t bytes = o.size() * sizeof(int16_t);
        if (bytes > 0xFFFFFFFFull - 36 - dataBytes ||
            !WriteFile(file, o.data(), (DWORD)bytes, &w, nullptr) || w != bytes) {
            Fail(L"Recording stopped. Check free space and the WAV file size.");
            stop = true;
            return;
        }
        dataBytes += w;
        frames += n;
    }

    void RunInjected(const std::wstring& spec) {
        { std::lock_guard<std::mutex> lock(mx); input = L"Test input"; }
        std::vector<float> wav;
        int ch = 2, r = 48000;
        double hz = 0;
        if (spec.rfind(L"tone:", 0) == 0) hz = _wtof(spec.c_str() + 5);
        else {
            HANDLE h = CreateFileW(spec.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) { Fail(L"the test input file is missing"); return; }
            LARGE_INTEGER sz{};
            GetFileSizeEx(h, &sz);
            std::vector<uint8_t> b((size_t)std::min<LONGLONG>(sz.QuadPart, 512ll << 20));
            DWORD got = 0;
            ReadFile(h, b.data(), (DWORD)b.size(), &got, nullptr);
            CloseHandle(h);
            // minimal RIFF walk: fmt + data
            size_t p = 12;
            int bits = 16, tag = 1;
            while (p + 8 <= got) {
                uint32_t id, len;
                memcpy(&id, &b[p], 4); memcpy(&len, &b[p + 4], 4);
                if (id == 0x20746D66 && p + 24 <= got) {   // "fmt "
                    uint16_t t, c; uint32_t rr; uint16_t bb;
                    memcpy(&t, &b[p + 8], 2); memcpy(&c, &b[p + 10], 2); memcpy(&rr, &b[p + 12], 4); memcpy(&bb, &b[p + 22], 2);
                    tag = t; ch = c; r = (int)rr; bits = bb;
                } else if (id == 0x61746164) {              // "data"
                    size_t n = std::min<size_t>(len, got - (p + 8));
                    const uint8_t* d = b.data() + p + 8;
                    if (bits == 16 && tag == 1) { wav.resize(n / 2); for (size_t i = 0; i < wav.size(); ++i) { int16_t v; memcpy(&v, d + i * 2, 2); wav[i] = v / 32768.f; } }
                    else if (bits == 32 && tag == 3 && n >= 4) { wav.resize(n / 4); memcpy(wav.data(), d, wav.size() * 4); }
                    break;
                }
                p += size_t(8) + len + (len & 1);
            }
            if (wav.empty() || r < 1000 || r > 768000 || ch < 1 || ch > 32 || wav.size() % ch) { Fail(L"the test input is not a 16-bit or float WAV"); return; }
        }
        size_t pos = 0;
        double phase = 0, t0 = NowMs(), sent = 0;
        while (!stop.load()) {
            Sleep(10);
            double want = (NowMs() - t0) / 1000.0 * r;
            size_t n = (size_t)std::max(0.0, want - sent);
            if (!n) continue;
            sent += n;
            std::vector<float> blk(n * ch);
            for (size_t f = 0; f < n; ++f) {
                for (int c = 0; c < ch; ++c) {
                    float v;
                    if (hz > 0) v = 0.5f * (float)std::sin(phase);
                    else v = wav.empty() ? 0.f : wav[(pos * ch + c) % wav.size()];
                    blk[f * ch + c] = v;
                }
                phase += 2 * 3.14159265358979 * hz / r;
                ++pos;
            }
            Feed(blk.data(), n, ch, r);
        }
    }

    void RunWasapi() {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> ac;
        ComPtr<IAudioCaptureClient> cap;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev))) { Fail(L"no microphone found"); return; }
        // Ask for the endpoint name only after the user starts a take. Device
        // properties are optional, and never queried on the window thread.
        ComPtr<IPropertyStore> properties;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &properties))) {
            PROPVARIANT name{};
            if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR && name.pwszVal) {
                std::lock_guard<std::mutex> lock(mx);
                input = name.pwszVal;
            }
            PropVariantClear(&name);
        }
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf())))) { Fail(L"the microphone can't be opened"); return; }
        WAVEFORMATEX* wf = nullptr;
        if (FAILED(ac->GetMixFormat(&wf)) || !wf) { Fail(L"the microphone has no format"); return; }
        int ch = wf->nChannels, r = (int)wf->nSamplesPerSec, bits = wf->wBitsPerSample;
        bool isFloat = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        if (ch < 1 || r <= 0 || (bits != 16 && bits != 24 && bits != 32) ||
            wf->nBlockAlign != ch * (bits / 8) ||
            (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
            CoTaskMemFree(wf);
            Fail(L"Unsupported microphone format");
            return;
        }
        if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* x = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wf);
            isFloat = x->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT;   // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {00000003-0000-0010-...}
        }
        HRESULT hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000 /* 200 ms */, 0, wf, nullptr);
        CoTaskMemFree(wf);
        if (FAILED(hr)) { Fail(hr == E_ACCESSDENIED ? L"Windows doesn't let apps use the microphone (Privacy settings)" : L"the microphone can't be started"); return; }
        if (FAILED(ac->GetService(IID_PPV_ARGS(&cap))) || FAILED(ac->Start())) { Fail(L"the microphone can't be started"); return; }
        std::vector<float> f;
        while (!stop.load()) {
            Sleep(10);
            UINT32 packet = 0;
            while (!stop.load()) {
                if (FAILED(cap->GetNextPacketSize(&packet))) { Fail(L"The microphone stopped responding"); stop = true; break; }
                if (!packet) break;
                BYTE* data = nullptr;
                UINT32 n = 0;
                DWORD flags = 0;
                if (FAILED(cap->GetBuffer(&data, &n, &flags, nullptr, nullptr))) {
                    Fail(L"Unable to read from the microphone"); stop = true; break;
                }
                f.assign(size_t(n) * ch, 0.f);
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                    size_t total = size_t(n) * ch;
                    if (isFloat && bits == 32) memcpy(f.data(), data, total * 4);
                    else if (bits == 16) for (size_t i = 0; i < total; ++i) { int16_t v; memcpy(&v, data + i * 2, 2); f[i] = v / 32768.f; }
                    else if (bits == 24) for (size_t i = 0; i < total; ++i) { int32_t v = (data[i * 3] << 8) | (data[i * 3 + 1] << 16) | (data[i * 3 + 2] << 24); f[i] = v / 2147483648.f; }
                    else if (bits == 32) for (size_t i = 0; i < total; ++i) { int32_t v; memcpy(&v, data + i * 4, 4); f[i] = v / 2147483648.f; }
                }
                if (FAILED(cap->ReleaseBuffer(n))) { Fail(L"The microphone disconnected"); stop = true; break; }
                Feed(f.data(), n, ch, r);
            }
        }
        ac->Stop();
    }

    void Run(std::wstring inject) {
        SetThreadDescription(GetCurrentThread(), L"Pluto edit voice-over");
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            // A second editor may start at the same time. Never truncate a take.
            if (size_t sep = path.find_last_of(L"\\/"); sep != std::wstring::npos)
                CreateDirectoryW(path.substr(0, sep).c_str(), nullptr);
            file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE || !WriteHeader()) Fail(L"Unable to create the voice recording");
            else if (!stop.load()) {
                if (inject.empty()) RunWasapi(); else RunInjected(inject);
            }
        } catch (...) { Fail(L"Unable to capture microphone audio"); }
        if (SUCCEEDED(co)) CoUninitialize();
        running = false;
    }
};

VoiceRecorder::VoiceRecorder() : m_(std::make_shared<Impl>()) {}
VoiceRecorder::~VoiceRecorder() { if (m_ && (m_->th.joinable() || m_->file != INVALID_HANDLE_VALUE)) Cancel(); }

bool VoiceRecorder::Start(const std::wstring& wavPath, std::wstring& err) {
    if (m_->th.joinable()) { err = L"already recording"; return false; }
    m_ = std::make_shared<Impl>();
    Impl& m = *m_;
    m.path = wavPath;
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(L"PLUTO_VO_INJECT", buf, 1024);
    std::wstring inject = n > 0 && n < 1024 ? std::wstring(buf, n) : std::wstring();
    m.running = true;
    auto self = m_;
    try { m.th = std::thread([self, inject] { self->Run(inject); }); }
    catch (...) { m.running = false; err = L"Unable to start audio capture"; return false; }
    return true;
}

void VoiceRecorder::Arm() { m_->armed = true; }

void VoiceRecorder::RequestStop() { m_->stop = true; }

bool VoiceRecorder::Stop(double& seconds) {
    Impl& m = *m_;
    m.stop = true;
    if (m.th.joinable()) m.th.join();
    seconds = m.rate.load() > 0 ? double(m.frames.load()) / m.rate.load() : 0;
    if (m.file == INVALID_HANDLE_VALUE) return false;  // no owned file to remove
    bool finalized = m.WriteHeader();
    CloseHandle(m.file);
    m.file = INVALID_HANDLE_VALUE;
    if (seconds < 0.05) { DeleteFileW(m.path.c_str()); m.path.clear(); return false; }
    if (!finalized) { m.Fail(L"Unable to finish writing the WAV header"); return false; }
    return true;
}

void VoiceRecorder::Cancel() {
    if (!m_) return;
    double seconds = 0;
    if (Stop(seconds) && !m_->path.empty()) DeleteFileW(m_->path.c_str());
    m_->path.clear();
}

float VoiceRecorder::Level() const { return m_->level.load(); }
double VoiceRecorder::Seconds() const { int r = m_->rate.load(); return r > 0 ? double(m_->frames.load()) / r : 0; }
bool VoiceRecorder::Running() const { return m_->running.load(); }
std::wstring VoiceRecorder::InputName() const { std::lock_guard<std::mutex> l(m_->mx); return m_->input; }
std::wstring VoiceRecorder::Error() const { std::lock_guard<std::mutex> l(m_->mx); return m_->error; }

} // namespace glimpse::edit::av
