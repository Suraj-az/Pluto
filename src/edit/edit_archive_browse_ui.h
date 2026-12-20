// Inside ArchiveEditor. This view is a projection. Packing and Extract all
// always read the complete archive roots, even with empty search results.
    struct Browser {
        std::wstring folder, query;
        int sort = 0;
        bool deep = false;
        std::vector<Node> rows;
    };
    std::shared_ptr<Browser> browser_;
    std::wstring search_;
    bool deep_ = false;
    int sort_ = 0;
    std::vector<Node> folded_;

    const std::vector<Node>& Shown() const { return browser_ ? browser_->rows : collapsed_.empty() ? nodes_ : folded_; }
    static std::wstring ParentRel(const std::wstring& rel) {
        auto sep = rel.rfind(L'\\');
        return sep == rel.npos ? L"" : rel.substr(0, sep);
    }
    void ResetNavigation() {
        browser_.reset();
        search_.clear(); deep_ = false;
        hover_ = anchor_ = SIZE_MAX;
        pendingClick_.clear();
    }
    void Browse(std::wstring folder, bool search = false) {
        if (JobRunning() || failed_ || !renaming_.empty()) return;
        collapsed_.clear(); folded_.clear();
        auto result = std::make_shared<Browser>();
        result->folder = std::move(folder);
        result->query = search ? search_ : L"";
        result->deep = search && deep_;
        result->sort = sort_;
        RunJob(L"Finding archive items", [result, items = catalog_](Job& job, std::wstring& error) {
            auto prefix = result->folder.empty() ? L"" : result->folder + L"\\";
            auto term = ToLower(result->query);
            std::replace(term.begin(), term.end(), L'/', L'\\');
            bool exists = prefix.empty();
            auto& list = result->rows;
            for (const auto& item : *items) {
                if (job.Cancelled()) return false;
                if (item.dir && item.rel == result->folder) exists = true;
                if (!item.rel.starts_with(prefix)) continue;
                if (!result->deep && item.rel.find(L'\\', prefix.size()) != std::wstring::npos) continue;
                if (!term.empty() && ToLower(result->deep ? item.rel.substr(prefix.size()) : item.name).find(term) == term.npos) continue;
                list.push_back(item);
                list.back().depth = 0;
            }
            if (!exists) { error = L"Folder unavailable. Return to the archive root."; return false; }
            std::sort(list.begin(), list.end(), [sort = result->sort](const Node& a, const Node& b) {
                if (a.dir != b.dir) return a.dir;
                if (sort >= 2 && a.size != b.size) return sort == 2 ? a.size > b.size : a.size < b.size;
                int c = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                if (!c) return a.rel < b.rel;
                return sort == 1 ? c > 0 : c < 0;
            });
            return !job.Cancelled();
        }, [this, result](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            browser_ = result;
            search_ = result->query; deep_ = result->deep;
            sel_.clear(); hover_ = anchor_ = SIZE_MAX; scroll_ = 0; pendingClick_.clear();
            RebuildPanel(); Invalidate();
        });
    }
    void NavigationPanel(Panel& p) {
        if (!browser_) {
            p.Buttons({{ui::Icon::Search, L"Browse and search", [this] { Browse(L""); }}});
        } else {
            auto folder = browser_->folder;
            std::vector<std::wstring> parts{L"Archive root"};
            std::vector<std::wstring> paths{L""};
            for (size_t i = 0; i < folder.size(); ) {
                auto end = folder.find(L'\\', i);
                parts.push_back(folder.substr(i, end - i));
                paths.push_back(folder.substr(0, end));
                if (end == folder.npos) break;
                i = end + 1;
            }
            p.Dropdown(L"Location", parts, int(parts.size()) - 1, [this, paths](int i) { Browse(paths[i]); });
            if (!folder.empty()) p.Label(L"Root › " + folder);
            p.Buttons({{ui::Icon::Up, L"Up", [this, folder] { Browse(ParentRel(folder)); }, false, !folder.empty()},
                       {ui::Icon::Folder, L"Tree view", [this] {
                           ResetNavigation(); sel_.clear(); scroll_ = 0;
                           RebuildPanel(); Invalidate();
                       }}});
            p.TextBox(L"Search folder", search_, [this](const auto& term) { search_ = term; }, L"File or folder name");
            p.Toggle(L"Include subfolders", deep_, [this](bool on) { deep_ = on; });
            p.Buttons({{ui::Icon::Search, L"Search", [this, folder] { Browse(folder, true); }, true},
                       {0, L"Clear search", [this, folder] { Browse(folder); }}});
            p.Dropdown(L"Order", {L"Name A–Z", L"Name Z–A", L"Largest first", L"Smallest first"}, sort_,
                [this, folder](int i) { sort_ = i; Browse(folder, true); });
            p.Label(Format(L"%zu items here", Shown().size()));
            if (sel_.size() == 1) p.Label(*sel_.begin(), false);
        }
        ChangesPanel(p);
    }
    std::wstring BrowserState() const {
        std::wstring result = Format(L"shown=%zu changes=%zu folder=%s", Shown().size(), changes_.size(),
                                     browser_ ? browser_->folder.c_str() : L"(tree)");
        for (size_t i = 0; i < std::min<size_t>(Shown().size(), 8); ++i) result += L" | " + Shown()[i].rel;
        return result;
    }
