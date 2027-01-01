// A local inventory of torrent metadata. No tracker, peer, filesystem path or URL actions.
#include "fil_doc.h"
#include "fil_page.h"
#include <algorithm>
#include <charconv>
#include <string_view>

namespace glimpse::fil {
namespace {

using namespace doc;
using BytesView = std::string_view;
struct Item { std::wstring path; uint64_t size; };

// Views borrow the bounded input. Even skipped values must have valid bencode
// framing. Skip large binary strings by length without decoding them.
class Inventory {
    BytesView rest;
    const Stop& stop;
    size_t tokens = 0, characters = 0;
    std::wstring title;
    struct Files {
        std::vector<Item> items;
        uint64_t size = 0;
    } v1, v2;
    uint64_t stored = 0, piece = 0, version = 0;
    bool hashes = false, tree = false, files = false, single = false;
    size_t pieces = 0;

    bool Eat(char c) {
        if (rest.empty() || rest.front() != c) return false;
        rest.remove_prefix(1);
        return true;
    }
    bool Number(uint64_t& n, char end) {
        if (++tokens > 500000 || rest.empty() || (tokens % 256 == 0 && stop())) return false;
        const auto [p, err] = std::from_chars(rest.data(), rest.data() + rest.size(), n);
        if (err != std::errc{} || (p - rest.data() > 1 && rest[0] == '0')) return false;
        rest.remove_prefix(size_t(p - rest.data()));
        return Eat(end);
    }
    bool Str(BytesView& v) {
        uint64_t n;
        if (!Number(n, ':') || n > rest.size()) return false;
        v = rest.substr(0, size_t(n));
        rest.remove_prefix(size_t(n));
        return true;
    }
    bool Int(uint64_t& n) { return Eat('i') && Number(n, 'e') && n <= INT64_MAX; }
    template<class Visitor>
    bool Dict(Visitor visit) {
        if (!Eat('d') || ++tokens > 500000) return false;
        BytesView prev;
        bool first = true;
        while (!Eat('e')) {
            BytesView key;
            if (!Str(key) || (!first && key <= prev) || !visit(key)) return false;
            first = false;
            prev = key;
        }
        return true;
    }
    bool Skip(unsigned depth = 0) {
        if (depth >= 40 || ++tokens > 500000 || (tokens % 256 == 0 && stop())) return false;
        if (Eat('l')) {
            while (!Eat('e')) if (!Skip(depth + 1)) return false;
            return true;
        }
        if (rest.starts_with('d')) return Dict([&](BytesView) { return Skip(depth + 1); });
        if (Eat('i')) {
            const bool neg = Eat('-');
            uint64_t v;
            return Number(v, 'e') && (!neg || v);
        }
        BytesView text;
        return Str(text);
    }
    static bool Component(BytesView name, std::wstring& dest) {
        if (name.empty() || name.size() > 1024 || name == "." || name == ".." ||
            name.find_first_of("/\\") != name.npos || dest.size() + name.size() > 4096) return false;
        wchar_t text[1024];
        int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), int(name.size()), text, 1024);
        if (!n) return false;
        for (int i = 0; i < n; ++i)
            if (text[i] < 32 || (text[i] >= 0x202a && text[i] <= 0x202e) ||
                (text[i] >= 0x2066 && text[i] <= 0x2069)) return false;
        if (!dest.empty()) dest += L"/";
        dest.append(text, n);
        return true;
    }
    bool Append(Files& f, const std::wstring& path, uint64_t n) {
        if (path.empty() || n > INT64_MAX - f.size || f.items.size() >= 20000 ||
            (characters += path.size()) > 2000000) return false;
        f.size += n;
        f.items.push_back({path, n});
        return true;
    }
    bool Entry(bool modern, std::wstring path) {
        uint64_t n = UINT64_MAX;
        BytesView attr, root;
        bool valid = Dict([&](BytesView k) {
            if (k == "length") return Int(n);
            if (k == "attr") return Str(attr);
            if (modern && k == "pieces root") return Str(root);
            if (!modern && k == "path") {
                if (!Eat('l')) return false;
                while (!Eat('e')) {
                    BytesView label;
                    if (!Str(label) || !Component(label, path)) return false;
                }
                return true;
            }
            return Skip();
        });
        if (!valid || path.empty() || n == UINT64_MAX) return false;
        if (modern) return (!n || root.size() == 32) && Append(v2, path, n);
        if (n > INT64_MAX - stored) return false;
        stored += n;
        return attr.find('p') != attr.npos || Append(v1, path, n);
    }
    bool Branch(const std::wstring& prefix, unsigned depth) {
        if (depth > 32 || stop()) return false;
        bool leaf = false, children = false;
        return Dict([&](BytesView key) {
            if (key.empty()) {
                leaf = true;
                return !children && depth && Entry(true, prefix);
            }
            children = true;
            auto path = prefix;
            return !leaf && Component(key, path) && Branch(path, depth + 1);
        }) && (leaf || children);
    }
    bool Info() {
        return Dict([&](BytesView k) {
            if (k == "name") { BytesView name; return Str(name) && Component(name, title); }
            if (k == "meta version") return Int(version) && version == 2;
            if (k == "piece length") return Int(piece) && piece > 0;
            if (k == "file tree") { tree = true; return Branch({}, 0); }
            if (k == "length") { single = true; return !files && Int(stored); }
            if (k == "files") {
                files = true;
                if (single || !Eat('l')) return false;
                while (!Eat('e')) if (!Entry(false, {})) return false;
                return true;
            }
            if (k == "pieces") {
                BytesView list;
                if (!Str(list) || list.size() % 20) return false;
                hashes = true;
                pieces = list.size() / 20;
                return true;
            }
            return Skip();
        });
    }
public:
    Inventory(BytesView s, const Stop& cancel) : rest(s), stop(cancel) {}
    bool Show(page::Page& out) {
        if (!Dict([&](BytesView key) { return key == "info" ? Info() : Skip(); }) ||
            !rest.empty() || stop() || title.empty() || !piece || tree != (version == 2)) return false;
        if (single && !Append(v1, title, stored)) return false;
        if (hashes != (single || files) || (hashes && (v1.items.empty() ||
            pieces != stored / piece + (stored % piece != 0)))) return false;
        if (tree && (piece < 16384 || (piece & (piece - 1)) || v2.items.empty())) return false;
        if (!tree && !hashes) return false;
        // The v1 list of a hybrid includes alignment padding. Compare its
        // remaining entries with the v2 tree and show the common list once.
        if (tree && hashes) {
            if (v1.items.size() != v2.items.size()) return false;
            for (size_t i = 0; i < v1.items.size(); ++i)
                if (v1.items[i].size != v2.items[i].size || v1.items[i].path != v2.items[i].path) return false;
        }
        const Files& list = tree ? v2 : v1;
        const auto count = Group(list.items.size()) + (list.items.size() == 1 ? L" file" : L" files");
        const std::wstring kind = tree ? hashes ? L"Hybrid v1 + v2" : L"v2" : L"v1";
        Doc d;
        d.textOnly = false;
        d.status = (tree && hashes ? L"Hybrid torrent (v1 + v2)" : L"Torrent " + kind) + L"  ·  " + count + L"  ·  " + FormatSize(list.size);
        d.info.push_back({L"Torrent", {{L"Format", kind}, {L"Contents", count}, {L"Bytes", std::to_wstring(list.size)}}});
        d.AddW(Block::Heading, title);
        d.AddW(Block::Label, count + L"  ·  " + FormatSize(list.size) + L"  ·  Offline listing");
        for (size_t i = 0; i < list.items.size() && !d.truncated;) {
            if (stop()) return false;
            Table rows;
            rows.cols = 2;
            for (; i < list.items.size() && rows.rows.size() < kMaxRows; ++i) {
                const auto& item = list.items[i];
                if ((d.chars += item.path.size() + 24) > kMaxChars) { d.truncated = true; break; }
                rows.rows.push_back({item.path, FormatSize(item.size)});
            }
            d.AddTable(std::move(rows));
        }
        out = page::FromPlain(std::move(d));
        return true;
    }
};

bool ReadTorrent(const std::wstring& path, const std::wstring&, page::Page& out, std::wstring& err, const Stop& stop) {
    std::string input;
    bool more = false;
    if (ReadAll(path, 16u << 20, input, &more) && !more && !stop() && Inventory(input, stop).Show(out)) return true;
    err = L"Invalid, incomplete or unsupported torrent metadata";
    return false;
}
} // namespace
} // namespace glimpse::fil

namespace glimpse {
void RegisterTorrentPreviewer() {
    AddPreviewer({L"files.torrent", kPrioDocument + 1,
        [](const FileInfo& f) { return !f.isDir && f.ext == L"torrent" && f.size <= (16ull << 20); },
        [](IHost& h) { return fil::page::CreateView(h, fil::ReadTorrent, 900, 760); },
        L"Archives", L"torrent", L"Lists file names and sizes from torrent metadata offline. No trackers or downloads."});
}
} // namespace glimpse
