// Pluto media module - libmpv client API loaded at runtime.
// There is no MSVC import library for libmpv-2.dll, and the DLL is ~120 MB, so it is only
// mapped the first time a media file is previewed (LoadLibraryEx + GetProcAddress).
#pragma once
#include "core/util.h"
#include <mpv/client.h>
#include <string>

namespace glimpse::media {

struct MpvApi {
    HMODULE dll = nullptr;
#define GLIMPSE_MPV_FN(name) decltype(&::name) name = nullptr;
    GLIMPSE_MPV_FN(mpv_client_api_version)
    GLIMPSE_MPV_FN(mpv_error_string)
    GLIMPSE_MPV_FN(mpv_free)
    GLIMPSE_MPV_FN(mpv_create)
    GLIMPSE_MPV_FN(mpv_initialize)
    GLIMPSE_MPV_FN(mpv_destroy)
    GLIMPSE_MPV_FN(mpv_terminate_destroy)
    GLIMPSE_MPV_FN(mpv_set_option_string)
    GLIMPSE_MPV_FN(mpv_set_option)
    GLIMPSE_MPV_FN(mpv_command)
    GLIMPSE_MPV_FN(mpv_command_async)
    GLIMPSE_MPV_FN(mpv_set_property_async)
    GLIMPSE_MPV_FN(mpv_get_property_async)
    GLIMPSE_MPV_FN(mpv_observe_property)
    GLIMPSE_MPV_FN(mpv_request_log_messages)
    GLIMPSE_MPV_FN(mpv_wait_event)
    GLIMPSE_MPV_FN(mpv_set_wakeup_callback)
#undef GLIMPSE_MPV_FN

    // Thread-safe, idempotent. false + err if the DLL or a symbol is missing.
    bool Load(std::wstring& err);
    // Idle policy: unmap libmpv-2.dll once no core exists any more (its writable sections and the CRT / D3D
    // state it pulled in are a few MB). Thread-safe; a later Load maps it again.
    void Unload();
    void CoreCreated();
    void CoreDestroyed();
};

MpvApi& Mpv();

// mpv_node helpers (read-only views into nodes owned by mpv).
const mpv_node* NodeGet(const mpv_node* map, const char* key);
std::string NodeStr(const mpv_node* map, const char* key);
int64_t NodeInt(const mpv_node* map, const char* key, int64_t def = 0);
double NodeDouble(const mpv_node* map, const char* key, double def = 0);
bool NodeFlag(const mpv_node* map, const char* key);

} // namespace glimpse::media
