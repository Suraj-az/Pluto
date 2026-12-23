// Inside PdfEditor. "Remove covered parts for good": a new file whose pages are pictures of what is on screen.
//   A cover box in an ordinary save hides what is below it, no more. Keeping the other pages as they are isn't safe either:
//   pages often share one list of fonts and pictures, so a covered picture can come along with a page that never shows it.
//   So every page becomes one picture and nothing else is taken over. The finished file is opened again and checked before
//   it gets its name: only pictures, no text, notes, links, fields, attachments or properties, and the covers are solid.
    static bool RedactedPageOk(Source& src, int i, const PageRef& page, int w, int h, std::wstring& why) {   // engine
        auto& a = g_opt;
        FPDF_PAGE pg = g_api.FPDF_LoadPage(src.doc, i);
        if (!pg) { why = L"it can't be opened"; return false; }
        bool ok = a.FPDFPage_CountObjects(pg) == 1 && a.FPDFPageObj_GetType(a.FPDFPage_GetObject(pg, 0)) == FPDF_PAGEOBJ_IMAGE;
        if (!ok) why = L"it holds more than a picture";
        if (ok && a.FPDFPage_GetAnnotCount(pg) != 0) { ok = false; why = L"it holds notes or links"; }
        if (ok) {
            auto text = a.FPDFText_LoadPage(pg);
            ok = text && a.FPDFText_CountChars(text) == 0;
            if (text) a.FPDFText_ClosePage(text);
            if (!ok) why = L"it holds text";
        }
        if (ok) {
            std::vector<BYTE> px(size_t(w) * h * 4);
            auto bmp = g_api.FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, px.data(), w * 4);
            ok = bmp != nullptr;
            if (bmp) {
                g_api.FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xffffffff);
                g_api.FPDF_RenderPageBitmap(bmp, pg, 0, 0, w, h, 0, FPDF_ANNOT);
                g_api.FPDFBitmap_Destroy(bmp);
            }
            for (const auto& mark : page.annots) {
                if (!ok || mark.kind != Kind::Cover || mark.pts.size() < 2) continue;
                const int want = mark.color.r < .5f ? 0 : 255;
                auto r = CoverPixels(mark, page, w, h);
                // JPEG softens the outermost pixels, and a later mark can lie on top of a cover: only covers left alone count.
                bool alone = true;
                for (const auto& other : page.annots) if (&other > &mark && Overlaps(Bounds(other), Bounds(mark))) alone = false;
                for (int y = r.top + 8; alone && ok && y < r.bottom - 8; ++y)
                    for (int x = r.left + 8; ok && x < r.right - 8; ++x)
                        for (int c = 0; c < 3; ++c) ok = ok && std::abs(int(px[(size_t(y) * w + x) * 4 + c]) - want) <= 10;
            }
            if (!ok) why = L"a cover isn't solid";
        }
        g_api.FPDF_ClosePage(pg);
        return ok;
    }
    static bool Overlaps(const D2D1_RECT_F& a, const D2D1_RECT_F& b) { return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom; }
    // Whole pixels, rounded outwards: no soft edge that still shows a little of what was there.
    static RECT CoverPixels(const Annot& a, const PageRef& page, int w, int h) {
        const auto [x0, x1] = std::minmax(a.pts.front().x, a.pts.back().x);
        const auto [y0, y1] = std::minmax(a.pts.front().y, a.pts.back().y);
        const double kx = w / double(page.DW()), ky = h / double(page.DH());
        return {std::clamp(int(std::floor(x0 * kx)), 0, w), std::clamp(int(std::floor(y0 * ky)), 0, h),
                std::clamp(int(std::ceil(x1 * kx)), 0, w), std::clamp(int(std::ceil(y1 * ky)), 0, h)};
    }

    static bool WriteRedacted(Engine& engine, const Model& pages, const std::wstring& source, std::wstring& out, Job& job, std::wstring& err, int fault) {
        auto& a = g_opt;
        if (pages.empty() || pages.size() > 500) { err = L"This works for up to 500 pages. Split the file first."; return false; }
        const auto revision = ReadEditFileRevision(source);
        bool ready = false;
        OnEngineAndWait([&] {
            ready = !engine.closed && a.Images() && a.FPDFPageObj_Destroy && a.FPDFPage_GetAnnotCount && a.FPDFPage_CountObjects && a.FPDFPage_GetObject &&
                    a.FPDFPageObj_GetType && a.FPDFText_LoadPage && a.FPDFText_CountChars && a.FPDFText_ClosePage;
            for (const auto& p : pages) ready = ready && p.src >= 0 && p.src < int(engine.sources.size()) && SameInput(*engine.sources[p.src]);
        });
        if (!ready || !revision.Valid()) { err = L"The file changed, or this PDF engine can't check the result. Reopen the file and try again."; return false; }
        ComPtr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"Windows Imaging is unavailable."; return false; }

        // The pages as an ordinary save would write them, in the temporary folder. It still holds everything: gone when this ends.
        PdfMeta none;
        none.remove = true;
        Review flat, check;
        {
            wchar_t dir[MAX_PATH + 1]{};
            const DWORD n = GetTempPathW(MAX_PATH + 1, dir);
            auto temp = std::make_unique<EditSaveStage>();
            if (!n || n > MAX_PATH || temp->Create(std::wstring(dir) + L"pages.pdf")) { err = L"Can't open the temporary folder."; return false; }
            bool ok = false;
            OnEngineAndWait([&] {
                int idx = -1;
                std::vector<D2D1_SIZE_F> sizes;
                if (!BuildAndSave(engine, pages, temp->File(), err, job, &none, 0, .2f) || job.Cancelled()) return;
                if (!OpenSource(*flat.engine, temp->File(), &idx, sizes, err, &job, true)) return;
                flat.engine->sources[idx]->picture = std::move(temp);
                ok = sizes.size() == pages.size();
                if (!ok) err = L"Page count changed.";
            });
            if (!ok) return false;
        }

        ScanDocument result;
        OnEngineAndWait([&] { result.doc = g_api.FPDF_CreateNewDocument(); });
        if (!result.doc) { err = L"Could not start the copy."; return false; }
        std::vector<SIZE> sizes;
        uint64_t total = 0;
        for (size_t i = 0; i < pages.size(); ++i) {
            if (job.Cancelled()) return false;
            const auto& p = pages[i];
            const double fit = std::min(200 / 72., std::min(std::sqrt(8e6 / (double(p.DW()) * p.DH())), 6000. / std::max(p.DW(), p.DH())));
            const int w = std::max(1, int(std::round(p.DW() * fit))), h = std::max(1, int(std::round(p.DH() * fit)));
            std::vector<BYTE> px(size_t(w) * h * 4);
            bool ok = false;
            OnEngineAndWait([&] {
                FPDF_PAGE pg = g_api.FPDF_LoadPage(flat.engine->sources[0]->doc, int(i));
                if (!pg) return;
                if (auto bmp = g_api.FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, px.data(), w * 4)) {
                    g_api.FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xffffffff);
                    g_api.FPDF_RenderPageBitmap(bmp, pg, 0, 0, w, h, 0, FPDF_ANNOT);
                    // Again on the finished picture: fields and notes of the page are drawn over the page's own content.
                    for (const auto& mark : p.annots) if (mark.kind == Kind::Cover && mark.pts.size() >= 2) {
                        auto r = CoverPixels(mark, p, w, h);
                        bool under = false;   // something was drawn on the cover afterwards: that stays
                        for (const auto& other : p.annots) under = under || (&other > &mark && Overlaps(Bounds(other), Bounds(mark)));
                        if (!under || a.FPDFPage_GetAnnotCount(pg) > 0) g_api.FPDFBitmap_FillRect(bmp, r.left, r.top, r.right - r.left, r.bottom - r.top, mark.color.r < .5f ? 0xff000000 : 0xffffffff);
                    }
                    g_api.FPDFBitmap_Destroy(bmp);
                    ok = true;
                }
                g_api.FPDF_ClosePage(pg);
            });
            std::string jpeg;
            if (!ok || !ScanJpeg(wic.Get(), px, w, h, .86f, jpeg, nullptr)) { err = Format(L"Could not make a picture of page %zu.", i + 1); return false; }
            if ((total += jpeg.size()) > (400u << 20)) { err = L"The copy would be over 400 MB. Split the file first."; return false; }
            PageRef flatPage;
            flatPage.w = p.DW(); flatPage.h = p.DH();
            OnEngineAndWait([&] {
                int first = int(i);   // tests: a page that slipped through as it was must be caught by the check
                ok = fault && !i ? g_api.FPDF_ImportPagesByIndex(result.doc, flat.engine->sources[0]->doc, &first, 1, 0) != 0 : AppendScan(result.doc, first, flatPage, jpeg);
            });
            if (!ok) { err = Format(L"Could not write page %zu.", i + 1); return false; }
            sizes.push_back({w, h});
            job.Progress(.2f + .5f * (i + 1) / pages.size(), L"Making pictures of the pages");
        }

        if (out == L"*") out = PartPath(source, L"", L"redacted", L"pdf");
        const auto expected = ReadEditFileRevision(out);
        if (!expected.Missing()) { err = L"Choose a new name. No file was replaced."; return false; }
        EditSaveStage stage;
        if (DWORD code = stage.Create(out)) { err = SysErrorText(code); return false; }
        bool saved = false;
        OnEngineAndWait([&] {
            FileWriter writer;
            if (!writer.Create(stage.File(), true)) return;
            saved = g_api.FPDF_SaveAsCopy(result.doc, &writer, FPDF_NO_INCREMENTAL) && !writer.failed && RewriteInfo(writer, none, err);
        });
        if (!saved) { if (err.empty()) err = L"Could not write the copy. Check disk space."; return false; }

        // The proof, on the file itself.
        std::wstring why;
        {
            HANDLE f = CreateFileW(stage.File().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            std::string tail, block(1 << 20, 0);
            DWORD got = 0;
            bool whole = f != INVALID_HANDLE_VALUE;
            while (whole && why.empty() && ReadFile(f, block.data(), DWORD(block.size()), &got, nullptr) && got) {
                tail.append(block.data(), got);
                for (const char* key : {"/Annots", "/AcroForm", "/EmbeddedFile", "/JavaScript", "/Metadata", "/StructTreeRoot", "/ToUnicode", "/FontFile", "/Outlines"})
                    if (tail.find(key) != std::string::npos) why = L"it still holds more than pictures";
                if (tail.size() > 32) tail.erase(0, tail.size() - 32);
            }
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            if (!whole) why = L"it can't be read";
        }
        std::vector<D2D1_SIZE_F> written;
        int idx = -1;
        OnEngineAndWait([&] {
            if (!why.empty()) return;
            std::wstring e;
            if (!OpenSource(*check.engine, stage.File(), &idx, written, e, &job)) why = e;
            else if (written.size() != pages.size() || check.engine->sources[idx]->risks) why = L"it still holds more than pictures";
            else if (auto m = ReadMeta(check.engine->sources[idx]->doc); !m.title.empty() || !m.author.empty() || !m.subject.empty() || !m.keywords.empty()) why = L"it still holds properties";
        });
        for (size_t i = 0; why.empty() && i < pages.size(); ++i) {
            if (job.Cancelled()) return false;
            OnEngineAndWait([&] {
                std::wstring w;
                if (std::abs(written[i].width - pages[i].DW()) > .5f || std::abs(written[i].height - pages[i].DH()) > .5f) why = Format(L"page %zu has another size", i + 1);
                else if (!RedactedPageOk(*check.engine->sources[idx], int(i), pages[i], sizes[i].cx, sizes[i].cy, w)) why = Format(L"page %zu: ", i + 1) + w;
            });
            job.Progress(.72f + .25f * (i + 1) / pages.size(), L"Checking the new file");
        }
        OnEngineAndWait([&] {   // let go of the file: it is about to be renamed
            for (auto& src : check.engine->sources) { g_api.FPDF_CloseDocument(src->doc); CloseHandle(src->file); }
            check.engine->sources.clear();
        });
        if (job.Cancelled()) return false;
        if (!why.empty()) { err = L"The new file didn't pass the check (" + why + L"). Nothing was saved."; return false; }
        if (!revision.Matches(ReadEditFileRevision(source))) { err = L"The file changed meanwhile. Nothing was saved."; return false; }
        EditFileRevision published;
        if (DWORD code = stage.Publish(out, expected, job, published)) { err = SysErrorText(code); return false; }
        return true;
    }

    std::wstring redactResult_;
    void SaveRedacted() {
        if (!loaded_ || JobRunning() || SaveBlockedReason() || !HasCover(model_)) return;
        FinishText();
        auto out = std::make_shared<std::wstring>(L"*");
        const int fault = TestMode() ? int(GetEnvironmentVariableW(L"PLUTO_TEST_REDACT_FAULT", nullptr, 0) > 0) : 0;
        RunJob(L"Removing covered parts", [eng = eng_, pages = model_, source = Path(), out, fault](Job& job, std::wstring& err) {
            return WriteRedacted(*eng, pages, source, *out, job, err, fault);
        }, [this, out](bool ok, bool cancelled, const std::wstring& err) {
            redactResult_ = cancelled ? L"Stopped. No file saved." : ok ? L"Saved and checked: " + NameOf(*out) : err;
            Note(redactResult_, !ok && !cancelled);
            RebuildPanel(); Invalidate();
        });
    }
    void RedactPanel(Panel& p) {
        p.Section(L"Remove covered parts");
        p.Label(L"A cover box only hides. In a normal save the text below can still be searched and copied.", false);
        p.Buttons({{0, L"Save with covered parts removed", [this] { SaveRedacted(); }, false, !JobRunning(), L"Makes a new file beside this one. The original stays as it is"}});
        p.Label(L"Every page of the new file becomes a picture. Text, links, fields, notes, attachments and properties are left out, and Pluto checks the file before saving it.");
        if (!redactResult_.empty()) p.Label(redactResult_, false);
    }
