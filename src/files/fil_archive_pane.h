// Inside ArchivePreviewer. Read one bounded entry in memory after the selection
// settles. The tree index is the identity, even when two entries have the same name.
    struct MemberPreview {
        thumbs::Pixels image;
        std::wstring text = L"Double-click for a full preview.";
    };
    std::shared_ptr<MemberPreview> member_;
    ComPtr<ID2D1Bitmap> bitmap_;
    std::atomic<unsigned> generation_{};
    int previewNode_ = -1;
    bool reading_ = false, pending_ = false;
    D2D1_RECT_F pane_{};

    void SelectMember(int node) {
        if (node == previewNode_) return;
        ++generation_;
        previewNode_ = node;
        bitmap_.Reset();
        member_.reset();
        pending_ = false;
        host.StopTimer();
        if (node > 0) host.StartTimer(110);
    }
    void OnTimer() override {
        host.StopTimer();
        if (previewNode_ > 0) {
            pending_ = true;
            ReadMember();
        }
    }
    void ReadMember() {
        if (reading_ || !pending_ || !tree_ || previewNode_ < 1) return;
        pending_ = false;
        const auto& n = tree_->nodes[previewNode_];
        const auto id = generation_.load();
        const int px = std::clamp(int(host.ContentRectPx().right * .45), 200, 960);
        auto result = std::make_shared<MemberPreview>();
        if (!nativeZip_ && n.duplicate) {
            result->text = L"These entries have the same name. Pluto cannot safely tell them apart in this archive.";
            member_ = result;
            host.Invalidate();
            return;
        }
        reading_ = true;
        Async([this, id, result, px, raw = n.raw, size = n.size, index = n.sourceIndex, crc = n.sourceCrc,
               path = file_.path, native = nativeZip_, ext = file_.ext] {
            auto stop = [&] { return Cancelled() || id != generation_; };
            try {
                std::vector<std::wstring> parts;
                auto rel = raw;
                while (rel.starts_with(L"./") || rel.starts_with(L".\\")) rel.erase(0, 2);
                if (!extract::SplitName(rel, false, parts) || stop()) return;
                auto suffix = ToLower(PathFindExtensionW(raw.c_str()));
                bool image = ExtIn(suffix, {L".png", L".jpg", L".jpeg", L".webp", L".gif", L".bmp", L".tif", L".tiff"});
                if (!image && !ExtIn(suffix, {L"", L".md", L".txt", L".csv", L".json", L".log", L".xml", L".ini",
                    L".html", L".cpp", L".h", L".py", L".js", L".css", L".yml", L".yaml", L".tsv"})) return;
                const size_t cap = image ? 8u << 20 : 512u << 10;
                if (size > cap) return;
                std::string bytes;
                if (native) {
                    zip::Archive z;
                    if (!z.Open(path, kMaxEntries, nullptr, 32u << 20) || index >= z.Entries().size()) return;
                    const auto& e = z.Entries()[index];
                    if (stop() || e.name != raw || e.usize != size || e.crc != crc || e.isLink ||
                        e.isDir || (e.flags & 1) || e.csize > (9u << 20) || (e.method != 0 && e.method != 8)) return;
                    if (!z.Stream(e, [&](const char* p, size_t len) {
                        if (len > cap - bytes.size()) return false;
                        bytes.append(p, len);
                        return true;
                    }, stop) || bytes.size() != size) return;
                } else {
                    libarc::Walk reader;
                    std::wstring error;
                    const auto part = ext == L"deb" ? fil::package::DebFiles(path) : libarc::Range{};
                    if (!reader.Open(path, error, part)) return;
                    double start = NowMs();
                    libarc::Item item;
                    for (int i = 0; i < 1024 && !stop() && NowMs() - start < 300 && reader.Next(item) == 1; ++i) {
                        if (item.path != raw) continue;
                        bool cut = false;
                        if (!item.file || item.size > cap || !reader.Read(bytes, cap, stop, &cut) || cut) return;
                        break;
                    }
                }
                if (stop() || bytes.empty()) return;
                if (image) {
                    if (fil::Decode(host.WIC(), reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), px, result->image))
                        result->text.clear();
                } else if (!memchr(bytes.data(), 0, bytes.size())) {
                    auto text = Utf8ToWide(bytes.data(), std::min<size_t>(bytes.size(), 4096));
                    if (!text.empty()) result->text = std::move(text);
                }
            } catch (...) { /* Retain the full preview action. */ }
        }, [this, id, result] {
            reading_ = false;
            if (id == generation_) {
                member_ = result;
                host.Invalidate();
            }
            ReadMember();
        });
    }
    void DrawMember(ID2D1DeviceContext* dc) {
        const auto& th = host.GetTheme();
        ui::Painter p(dc, th, host.DWrite());
        p.FillRound(pane_, 8, th.card);
        p.StrokeRound(pane_, 8, th.cardStroke);
        float l = pane_.left + 14, r = pane_.right - 14, t = pane_.top + 12, b = pane_.bottom - 12;
        const auto& node = tree_->nodes[previewNode_];
        fil::DrawStr(dc, node.name, ui_.h2.Get(), {l,t,r,t+25}, ui_.br.Get(), th.text);
        auto detail = node.raw == node.name ? FormatSize(node.size) : node.raw;
        if (node.duplicate && node.sourceIndex != SIZE_MAX)
            detail = Format(L"Entry %zu  ·  ", node.sourceIndex + 1) + detail;
        fil::DrawStr(dc, detail, ui_.cell.Get(), {l,t+27,r,t+49}, ui_.br.Get(), th.textDim);
        t += 60;
        if (t >= b) return;
        dc->PushAxisAlignedClip({l,t,r,b}, D2D1_ANTIALIAS_MODE_ALIASED);
        if (!member_ || !member_->text.empty()) {
            fil::DrawStr(dc, member_ ? member_->text : L"Loading…", ui_.body.Get(), {l,t,r,b}, ui_.br.Get(), th.text);
        } else {
            const auto& img = member_->image;
            if (!bitmap_ && img.w > 0 && img.h > 0 && img.bgra.size() >= size_t(img.w)*img.h*4) {
                auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
                static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(img.w,img.h), img.bgra.data(), img.w*4, props, &bitmap_);
            }
            if (bitmap_) {
                float scale = std::min((r-l)/img.w, (b-t)/img.h);
                float x = (l+r-scale*img.w)/2, y = (t+b-scale*img.h)/2;
                dc->DrawBitmap(bitmap_.Get(), D2D1::RectF(x,y,x+scale*img.w,y+scale*img.h), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        }
        dc->PopAxisAlignedClip();
    }
