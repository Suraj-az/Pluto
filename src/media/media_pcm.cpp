// The isolated viewer cannot start FFmpeg. Decode with the already loaded
// player, with its own audio-only context so seeking never changes the scan.
#include "media_pcm.h"
#include "media_api.h"
#include <objbase.h>

namespace glimpse::media {
namespace {
struct Decoder {
    MpvApi& api;
    mpv_handle* core = nullptr;
    HANDLE input = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;

    explicit Decoder(MpvApi& a) : api(a) { api.CoreCreated(); }
    ~Decoder() {
        // Close the read end first. A cancelled analysis may have a writer
        // waiting on a full pipe when mpv joins its audio thread.
        if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
        if (event) CloseHandle(event);
        if (core) api.mpv_terminate_destroy(core);
        api.CoreDestroyed();
    }

    bool Wait(OVERLAPPED& op, DWORD& count, const std::atomic<bool>& stop) {
        const ULONGLONG start = GetTickCount64();
        while (!stop && GetTickCount64() - start < 15000) {
            if (GetOverlappedResultEx(input, &op, &count, 50, FALSE)) return true;
            if (GetLastError() != WAIT_TIMEOUT) return false;
            while (auto* e = api.mpv_wait_event(core, 0)) {
                if (e->event_id == MPV_EVENT_NONE) break;
                if (e->event_id == MPV_EVENT_SHUTDOWN || e->event_id == MPV_EVENT_END_FILE ||
                    (e->event_id == MPV_EVENT_COMMAND_REPLY && e->error < 0)) goto cancel;
            }
        }
    cancel:
        CancelIoEx(input, &op);
        // A short file may already have completed the pending read.
        return GetOverlappedResult(input, &op, &count, TRUE) && !stop;
    }
};
} // namespace

bool DecodePlayerAudio(const std::wstring& path, const std::atomic<bool>& stop, PcmPipe& pipe) {
    Decoder player(Mpv());
    auto& api = player.api;
    std::wstring why;
    if (stop || !api.Load(why)) return false;
    GUID id{};
    wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, _countof(guid))) return false;
    // The player exposes its PCM output as a filename. This one-shot local
    // pipe only accepts our own process. No helper, temp file or audio device.
    std::wstring name = std::wstring(L"\\\\.\\pipe\\LOCAL\\PlutoAudio-") + guid;
    player.input = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 256 * 1024, 0, nullptr);
    if (player.input == INVALID_HANDLE_VALUE) return false;
    player.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!player.event || !(player.core = api.mpv_create())) return false;
    auto set = [&](const char* key, const char* value) {
        return api.mpv_set_option_string(player.core, key, value) >= 0;
    };
    if (!set("config", "no") || !set("load-scripts", "no") || !set("access-references", "no") ||
        !set("terminal", "no") || !set("input-default-bindings", "no") || !set("input-media-keys", "no") ||
        !set("cache", "no") || !set("demuxer-max-bytes", "4MiB") || !set("demuxer-max-back-bytes", "1MiB") ||
        !set("video", "no") || !set("audio-display", "no") || !set("sub", "no") ||
        !set("audio-file-auto", "no") || !set("sub-auto", "no") || !set("ao", "pcm") ||
        !set("ao-pcm-file", WideToUtf8(name).c_str()) || !set("ao-pcm-waveheader", "yes") ||
        !set("audio-format", "float") || !set("audio-channels", "stereo") ||
        !set("gapless-audio", "no") || !set("idle", "yes")) return false;
    set("ytdl", "no");
    if (stop || api.mpv_initialize(player.core) < 0) return false;
    auto file = WideToUtf8(path);
    const char* args[] = {"loadfile", file.c_str(), nullptr};
    if (api.mpv_command_async(player.core, 1, args) < 0) return false;

    OVERLAPPED connect{};
    connect.hEvent = player.event;
    DWORD count = 0;
    if (!ConnectNamedPipe(player.input, &connect)) {
        DWORD err = GetLastError();
        if (err != ERROR_PIPE_CONNECTED && (err != ERROR_IO_PENDING || !player.Wait(connect, count, stop))) return false;
    }
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(player.input, &pid) || pid != GetCurrentProcessId()) return false;
    bool ended = false;
    auto read = [&](uint8_t* dst, size_t bytes) -> size_t {
        OVERLAPPED op{};
        op.hEvent = player.event;
        DWORD got = 0;
        if (!stop && (ReadFile(player.input, dst, DWORD(bytes), &got, &op) ||
            (GetLastError() == ERROR_IO_PENDING && player.Wait(op, got, stop)))) return got;
        ended = !stop && GetLastError() == ERROR_BROKEN_PIPE;
        return 0;
    };
    return ReadFloatWav(read, stop, pipe) && ended;
}
} // namespace glimpse::media
