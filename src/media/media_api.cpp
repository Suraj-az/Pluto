#include "media_api.h"
#include <cstring>
#include <mutex>
#include <type_traits>

namespace glimpse::media {

MpvApi& Mpv() {
    static MpvApi api;
    return api;
}

namespace {
std::mutex g_mx;
bool g_tried = false, g_ok = false;
std::wstring g_lastErr;
int g_cores = 0;
} // namespace

void MpvApi::CoreCreated() {
    std::lock_guard<std::mutex> lk(g_mx);
    ++g_cores;
}

void MpvApi::CoreDestroyed() {
    std::lock_guard<std::mutex> lk(g_mx);
    --g_cores;
}

void MpvApi::Unload() {
    std::lock_guard<std::mutex> lk(g_mx);
    // Only with no core alive: mpv_terminate_destroy has joined every thread of the cores it destroyed.
    if (g_cores > 0 || !dll || !g_ok) return;
    FreeLibrary(dll);
    dll = nullptr;
    g_tried = g_ok = false;
    Log(L"media: libmpv unloaded");
}

bool MpvApi::Load(std::wstring& err) {
    bool& tried = g_tried;
    bool& ok = g_ok;
    std::wstring& lastErr = g_lastErr;
    std::lock_guard<std::mutex> lk(g_mx);
    static std::wstring triedIn;   // the protected viewer gets the library with the first file that needs it
    const std::wstring dir = PreviewEngineDir();
    if (tried && (ok || dir == triedIn)) { err = lastErr; return ok; }
    tried = true;
    triedIn = dir;

    std::wstring path = dir + L"\\libmpv-2.dll";
    double t0 = NowMs();
    // ALTERED_SEARCH_PATH: resolve the DLL's own dependencies next to it, not in the CWD.
    dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) {
        lastErr = Format(L"libmpv-2.dll not loaded (error %lu)", GetLastError());
        err = lastErr;
        return false;
    }
    bool all = true;
    auto get = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
        if (!fn) { all = false; lastErr = L"libmpv-2.dll lacks " + Utf8ToWide(name); }
    };
#define GLIMPSE_MPV_GET(name) get(name, #name);
    GLIMPSE_MPV_GET(mpv_client_api_version)
    GLIMPSE_MPV_GET(mpv_error_string)
    GLIMPSE_MPV_GET(mpv_free)
    GLIMPSE_MPV_GET(mpv_create)
    GLIMPSE_MPV_GET(mpv_initialize)
    GLIMPSE_MPV_GET(mpv_destroy)
    GLIMPSE_MPV_GET(mpv_terminate_destroy)
    GLIMPSE_MPV_GET(mpv_set_option_string)
    GLIMPSE_MPV_GET(mpv_set_option)
    GLIMPSE_MPV_GET(mpv_command)
    GLIMPSE_MPV_GET(mpv_command_async)
    GLIMPSE_MPV_GET(mpv_set_property_async)
    GLIMPSE_MPV_GET(mpv_get_property_async)
    GLIMPSE_MPV_GET(mpv_observe_property)
    GLIMPSE_MPV_GET(mpv_request_log_messages)
    GLIMPSE_MPV_GET(mpv_wait_event)
    GLIMPSE_MPV_GET(mpv_set_wakeup_callback)
#undef GLIMPSE_MPV_GET
    if (all && (mpv_client_api_version() >> 16) != MPV_CLIENT_API_VERSION >> 16) {
        all = false;
        lastErr = Format(L"libmpv API version %lu.%lu not supported", mpv_client_api_version() >> 16,
                         mpv_client_api_version() & 0xffff);
    }
    if (!all) {
        FreeLibrary(dll);
        dll = nullptr;
        err = lastErr;
        return false;
    }
    Log(L"media: libmpv loaded in %.1f ms (api %lu.%lu)", NowMs() - t0, mpv_client_api_version() >> 16,
        mpv_client_api_version() & 0xffff);
    ok = true;
    return true;
}

const mpv_node* NodeGet(const mpv_node* map, const char* key) {
    if (!map || map->format != MPV_FORMAT_NODE_MAP || !map->u.list) return nullptr;
    const mpv_node_list* l = map->u.list;
    for (int i = 0; i < l->num; ++i)
        if (l->keys[i] && strcmp(l->keys[i], key) == 0) return &l->values[i];
    return nullptr;
}

std::string NodeStr(const mpv_node* map, const char* key) {
    const mpv_node* n = NodeGet(map, key);
    return n && n->format == MPV_FORMAT_STRING && n->u.string ? std::string(n->u.string) : std::string();
}

int64_t NodeInt(const mpv_node* map, const char* key, int64_t def) {
    const mpv_node* n = NodeGet(map, key);
    if (!n) return def;
    if (n->format == MPV_FORMAT_INT64) return n->u.int64;
    if (n->format == MPV_FORMAT_DOUBLE) return (int64_t)n->u.double_;
    return def;
}

double NodeDouble(const mpv_node* map, const char* key, double def) {
    const mpv_node* n = NodeGet(map, key);
    if (!n) return def;
    if (n->format == MPV_FORMAT_DOUBLE) return n->u.double_;
    if (n->format == MPV_FORMAT_INT64) return (double)n->u.int64;
    return def;
}

bool NodeFlag(const mpv_node* map, const char* key) {
    const mpv_node* n = NodeGet(map, key);
    return n && n->format == MPV_FORMAT_FLAG && n->u.flag;
}

} // namespace glimpse::media
