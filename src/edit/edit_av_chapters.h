// Inside AvEditor. Labels belong to this export session. Tie them to source
// samples so inserting an earlier marker never silently renames another track.
    size_t chapterPage_ = 0;
    std::map<long long, std::wstring> chapterLabels_;
    void SoundExport(bool chapters) {
        if (!SoundSource()) return;
        auto& x = X();
        x.fmt = 19;  // WAV by default, including for compressed inputs
        x.group = (int)FormatGroup::Audio;
        x.preset = -1;
        x.sampleRate = x.pcmBits = 0;
        x.splitMode = chapters ? kSplitMarkers : kSplitOff;
        exportRange_ = !chapters;
        chapterPage_ = 0;
        if (CurrentTool() == kExport) RebuildPanel(); else SetTool(kExport);
    }

    long long ChapterKey(const Edits& e, double start) const {
        // A joint belongs to the next surviving source segment.
        for (const auto& c : e.clips) {
            const double len = c.out - c.in;
            if (start < len - 1e-8) return std::llround((c.in + start) * std::max(1, src_.srate));
            start -= len;
        }
        return -1;
    }

    ChapterNames ChapterList(const Edits& e, const std::vector<double>& points) const {
        if (points.empty() || e.multi || !SoundSource() || chapterLabels_.empty()) return {};
        ChapterNames names(points.size() + 1);
        for (size_t i = 0; i < names.size(); ++i) {
            auto it = chapterLabels_.find(ChapterKey(e, i ? points[i - 1] : 0));
            if (it != chapterLabels_.end()) names[i] = it->second;
        }
        return names;
    }

    void ShowChapter(Panel& p, const ExportFormat& f, const Edits& e, const std::vector<double>& points) {
        chapterPage_ = std::min(chapterPage_, points.size());
        size_t i = chapterPage_;
        double a = i ? points[i - 1] : 0;
        double b = i < points.size() ? points[i] : CutTotal(e);
        double speed = e.speed > 0 ? e.speed : 1;
        auto key = ChapterKey(e, a);
        auto names = ChapterList(e, points);
        p.Section(Format(L"Chapter %zu of %zu", i + 1, points.size() + 1));
        p.Label(L"Output " + TimeText(a / speed) + L" – " + TimeText(b / speed), false);
        p.TextBox(L"Chapter name", names.empty() ? L"" : names[i], [this, key](const std::wstring& v) {
            if (v.empty()) chapterLabels_.erase(key);
            else chapterLabels_[key] = v.substr(0, 48);
            RebuildPanel();
        }, L"Optional for this export");
        p.Label(PartPath(XName(f), int(i), int(points.size() + 1), names), false);
        p.Buttons({{0, L"Previous chapter", [this, i] { if (i) chapterPage_ = i - 1; RebuildPanel(); }, false, i > 0},
                   {0, L"Next chapter", [this, i] { chapterPage_ = i + 1; RebuildPanel(); }, false, i < points.size()}});
    }
