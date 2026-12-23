// Part of edit_calc.cpp: the functions, as members of Eval. Whatever isn't here is left to Excel.
    using Args = std::vector<int>;
    using Fn = Val (*)(Eval&, const Args&);

    bool Miss(const Args& a, size_t i) const { return i >= a.size() || ast[size_t(a[i])].op == Ast::Missing; }
    Val One(const Args& a, size_t i) { return i < a.size() ? Single(Run(a[i])) : Val{}; }
    // An error ends the whole function, so it travels as an exception.
    struct Fail { Val v; };
    double Num(const Args& a, size_t i, double missing = 0) {
        if (i >= a.size()) return missing;
        double n = 0;
        Val err;
        if (!Number(One(a, i), n, err)) throw Fail{err};
        return n;
    }
    std::wstring Str(const Args& a, size_t i) { const Val v = One(a, i); if (IsErr(v)) throw Fail{v}; return Words(v); }
    bool Truth(const Val& v) {
        if (IsErr(v)) throw Fail{v};
        if (v.k == Val::Str) { if (!_wcsicmp(v.s.c_str(), L"TRUE")) return true; if (!_wcsicmp(v.s.c_str(), L"FALSE")) return false; throw Fail{E(L"#VALUE!")}; }
        return v.n != 0;
    }
    [[noreturn]] static void Stop(const wchar_t* e) { throw Fail{E(e)}; }
    static void Count(const Args& a, size_t lo, size_t hi) { if (a.size() < lo || a.size() > hi) throw Unsupported{}; }

    // Everything the arguments hold. In a range only numbers count, a number written into the formula counts in any form.
    template <class F> void Numbers(const Args& a, size_t from, F&& fn) {
        for (size_t i = from; i < a.size(); ++i) {
            if (ast[size_t(a[i])].op == Ast::List) { Numbers(Args(ast[size_t(a[i])].kids), 0, fn); continue; }
            const Val v = Run(a[i]);
            if (v.k == Val::Area) Each(v.ref, [&](int, int, const Cell& c) { if (c.kind == Cell::Number) fn(c.num); else if (c.kind == Cell::Error) throw Fail{Of(v.ref.sheet, c)}; });
            else if (v.k == Val::Array) { for (auto& x : *v.m) { if (IsErr(x)) throw Fail{x}; if (x.k == Val::Num) fn(x.n); } }
            else { double n = 0; Val err; if (!Number(v, n, err)) throw Fail{err}; fn(n); }
        }
    }
    std::vector<double> List(const Args& a, size_t from = 0) { std::vector<double> v; Numbers(a, from, [&](double n) { v.push_back(n); }); return v; }

    // ---- conditions: ">=5", "<>", "ab*"
    struct Test { wchar_t op = L'='; Val v; bool wild = false; };
    static bool Like(const wchar_t* p, const wchar_t* s) {   // * ? and ~ before one of them
        const wchar_t *star = nullptr, *back = nullptr;
        while (*s) {
            if (*p == L'~' && p[1]) { if (towlower(p[1]) == towlower(*s)) { p += 2; ++s; continue; } }
            else if (*p == L'*') { star = p++; back = s; continue; }
            else if (*p && (*p == L'?' || towlower(*p) == towlower(*s))) { ++p; ++s; continue; }
            if (!star) return false;
            p = star + 1;
            s = ++back;
        }
        while (*p == L'*') ++p;
        return !*p;
    }
    static bool Wild(const std::wstring& s) { return s.find_first_of(L"*?~") != std::wstring::npos; }
    Test Condition(const Val& v) {
        Test t;
        if (IsErr(v)) throw Unsupported{};
        if (v.k != Val::Str) { t.v = v.k == Val::Blank ? N(0) : v; return t; }
        std::wstring s = v.s;
        for (auto [pre, op] : {std::pair{L"<>", L'n'}, {L"<=", L'l'}, {L">=", L'g'}, {L"=", L'='}, {L"<", L'<'}, {L">", L'>'}}) if (s.starts_with(pre)) { t.op = op; s.erase(0, wcslen(pre)); break; }
        double n = 0;
        if (PlainNumber(s, n)) t.v = N(n);
        else if (!_wcsicmp(s.c_str(), L"TRUE") || !_wcsicmp(s.c_str(), L"FALSE")) t.v = B(towupper(s[0]) == L'T');
        else {
            if (s.size() > 3 && iswdigit(s[0]) && s.find_first_not_of(L"0123456789/-:. %") == std::wstring::npos) throw Unsupported{};   // a date in words
            t.v = T(s);
            t.wild = (t.op == L'=' || t.op == L'n') && Wild(s);
        }
        return t;
    }
    bool Fits(const Test& t, const Val& x) {
        if (t.v.k == Val::Str && t.v.s.empty()) {
            const bool blank = x.k == Val::Blank, empty = blank || (x.k == Val::Str && x.s.empty());
            return t.op == L'=' ? empty : t.op == L'n' ? !blank : false;
        }
        if (t.op == L'n') { Test e = t; e.op = L'='; return !Fits(e, x); }
        if (x.k == Val::Blank || IsErr(x)) return false;
        if (t.v.k == Val::Str) {
            if (x.k != Val::Str) return false;
            if (t.wild) return Like(t.v.s.c_str(), x.s.c_str());
            const int c = CompareText(x.s, t.v.s);
            return t.op == L'=' ? c == 0 : t.op == L'<' ? c < 0 : t.op == L'>' ? c > 0 : t.op == L'l' ? c <= 0 : c >= 0;
        }
        Val y = x;
        if (x.k == Val::Str) { double n = 0; if (t.op != L'=' || t.v.k != Val::Num || !PlainNumber(x.s, n)) return false; y = N(n); }
        if (y.k != t.v.k) return false;
        const int c = Less(y, t.v);
        return t.op == L'=' ? c == 0 : t.op == L'<' ? c < 0 : t.op == L'>' ? c > 0 : t.op == L'l' ? c <= 0 : c >= 0;
    }
    Ref Area(const Args& a, size_t i) { if (i >= a.size()) throw Unsupported{}; const Val v = Run(a[i]); if (v.k != Val::Area) throw Unsupported{}; return v.ref; }
    // The cells of `sum` where every (area, condition) pair fits. fn(value)
    template <class F> void Where(const Ref& sum, const std::vector<std::pair<Ref, Test>>& w, F&& fn) {
        const int rows = w[0].first.a.r1 - w[0].first.a.r0 + 1, cols = w[0].first.a.c1 - w[0].first.a.c0 + 1;
        for (auto& [r, t] : w) if (r.a.r1 - r.a.r0 + 1 != rows || r.a.c1 - r.a.c0 + 1 != cols) Stop(L"#VALUE!");
        int used = 0, wide = 0;
        auto reach = [&](const Ref& r) { const Sheet& s = books()[size_t(r.sheet)]->sheet; used = std::max(used, s.rows - r.a.r0); wide = std::max(wide, s.cols - r.a.c0); };
        reach(sum);
        for (auto& [r, t] : w) reach(r);
        for (int i = 0; i < std::min(rows, used); ++i) for (int j = 0; j < std::min(cols, wide); ++j) {
            bool ok = true;
            for (auto& [r, t] : w) if (!Fits(t, Read(r.sheet, r.a.r0 + i, r.a.c0 + j))) { ok = false; break; }
            if (ok && sum.a.r0 + i < kSheetRows && sum.a.c0 + j < kSheetCols) fn(Read(sum.sheet, sum.a.r0 + i, sum.a.c0 + j));
        }
    }
    std::vector<std::pair<Ref, Test>> Pairs(const Args& a, size_t from) {
        if (a.size() <= from || (a.size() - from) % 2) throw Unsupported{};
        std::vector<std::pair<Ref, Test>> w;
        for (size_t i = from; i < a.size(); i += 2) w.push_back({Area(a, i), Condition(One(a, i + 1))});
        return w;
    }
    struct Stats { double sum = 0, lo = 0, hi = 0; size_t n = 0; void Add(double v) { lo = n ? std::min(lo, v) : v; hi = n ? std::max(hi, v) : v; sum += v; ++n; } };
    Stats If(const Ref& sum, const std::vector<std::pair<Ref, Test>>& w) { Stats s; Where(sum, w, [&](const Val& v) { if (IsErr(v)) throw Fail{v}; if (v.k == Val::Num) s.Add(v.n); }); return s; }

    // ---- looking up
    // The place of `want` in a row or column: mode 0 exact, 1 the last one not greater, -1 the last one not smaller. -1: none.
    int Find(const Val& want, const Val& list, int mode) {
        const int n = int(list.m->size());
        if (mode == 0) {
            const bool wild = want.k == Val::Str && Wild(want.s);
            for (int i = 0; i < n; ++i) {
                const Val& x = (*list.m)[size_t(i)];
                if (x.k != want.k || IsErr(x)) continue;
                if (wild ? Like(want.s.c_str(), x.s.c_str()) : Less(x, want) == 0) return i;
            }
            return -1;
        }
        int best = -1;
        const Val* last = nullptr;
        bool past = false;
        for (int i = 0; i < n; ++i) {
            const Val& x = (*list.m)[size_t(i)];
            if (x.k != want.k) continue;
            if (last && Less(*last, x) * mode > 0) throw Unsupported{};   // not sorted: what Excel finds depends on how it halves the list
            last = &x;
            const int c = Less(x, want);
            if (mode > 0 ? c <= 0 : c >= 0) { if (!past) best = i; } else past = true;
        }
        return best;
    }
    Val Pick(const Val& area, int r, int c) {   // stays a reference, so SUM(INDEX(...)) and INDEX(A:C,2,0) work
        const int rows = area.k == Val::Area ? area.ref.a.r1 - area.ref.a.r0 + 1 : area.rows, cols = area.k == Val::Area ? area.ref.a.c1 - area.ref.a.c0 + 1 : area.cols;
        if (r < 0 || c < 0 || r > rows || c > cols) Stop(L"#REF!");
        if (area.k != Val::Area) { if (!r || !c) throw Unsupported{}; return (*area.m)[size_t(r - 1) * size_t(area.cols) + size_t(c - 1)]; }
        Val v = area;
        if (r) v.ref.a.r0 = v.ref.a.r1 = area.ref.a.r0 + r - 1;
        if (c) v.ref.a.c0 = v.ref.a.c1 = area.ref.a.c0 + c - 1;
        return v;
    }
    static Val Zero(Val v) { return v.k == Val::Blank ? N(0) : v; }   // a formula that only points at an empty cell shows 0

    Val VLook(const Args& a, bool across) {
        Count(a, 3, 4);
        const Val want = One(a, 0);
        if (IsErr(want)) return want;
        Val table = Run(a[1]);
        if (table.k != Val::Area && table.k != Val::Array) throw Unsupported{};
        const int k = int(Num(a, 2));
        const bool sorted = a.size() < 4 || (!Miss(a, 3) && Truth(One(a, 3)));
        const int span = table.k == Val::Array ? (across ? table.rows : table.cols) : across ? table.ref.a.r1 - table.ref.a.r0 + 1 : table.ref.a.c1 - table.ref.a.c0 + 1;
        if (k < 1) Stop(L"#VALUE!");
        if (k > span) Stop(L"#REF!");
        Val line = table;
        if (table.k == Val::Array) {
            line.m = std::make_shared<std::vector<Val>>();
            for (int i = 0; i < (across ? table.cols : table.rows); ++i) line.m->push_back((*table.m)[across ? size_t(i) : size_t(i) * size_t(table.cols)]);
        } else {
            if (across) line.ref.a.r1 = line.ref.a.r0; else line.ref.a.c1 = line.ref.a.c0;
            line = Matrix(line, true);
        }
        const int at = Find(want.k == Val::Blank ? N(0) : want, line, sorted ? 1 : 0);
        if (at < 0) return E(L"#N/A");
        return Zero(Single(across ? Pick(table, k, at + 1) : Pick(table, at + 1, k)));
    }

    // ---- dates
    int64_t Unix(double serial) const { int64_t d = int64_t(std::floor(serial)); if (d1904()) d += 1462; else if (d < 60) ++d; return d + kEpoch; }
    double Serial(int64_t y, int64_t m, int64_t d) const {
        if (y < 1900 && y >= 0) y += 1900;
        y += (m - 1 >= 0 ? (m - 1) / 12 : -((12 - m) / 12));
        m = ((m - 1) % 12 + 12) % 12 + 1;
        const int64_t u = Civil(y, m, 1) - kEpoch;
        return double((d1904() ? u - 1462 : u < 61 ? u - 1 : u) + d - 1);
    }
    void Ymd(double serial, int64_t& y, int64_t& m, int64_t& d) const { if (serial < 0) Stop(L"#NUM!"); if (!d1904() && std::floor(serial) == 60) { y = 1900; m = 2; d = 29; return; } if (!d1904() && serial < 1) { y = 1900; m = 1; d = 0; return; } Days(Unix(serial), y, m, d); }
    double Months(double serial, int by, bool end) const {
        int64_t y, m, d;
        Ymd(serial, y, m, d);
        m += by;
        const double last = Serial(y, m + 1, 0);
        return end ? last : std::min(last, Serial(y, m, d));
    }
    int WeekDay(double serial) const { return int(((Unix(serial) + 4) % 7 + 7) % 7); }   // 0 = Sunday
    static double Seconds(double serial) { const double f = serial - std::floor(serial); return std::floor(f * 86400 + 0.5); }
    std::set<int64_t> Holidays(const Args& a, size_t i) { std::set<int64_t> h; if (!Miss(a, i)) Numbers({a[i]}, 0, [&](double v) { h.insert(int64_t(v)); }); return h; }
    double Now(bool time) const {
        SYSTEMTIME t;
        GetLocalTime(&t);
        return Serial(t.wYear, t.wMonth, t.wDay) + (time ? (t.wHour * 3600 + t.wMinute * 60 + t.wSecond) / 86400.0 : 0);
    }

    Val Logic(const Args& a, int kind) {   // 0 and, 1 or, 2 xor
        size_t n = 0, yes = 0;
        for (int k : a) {
            const Val v = Run(k);
            auto add = [&](const Val& x, bool typed) { if (IsErr(x)) throw Fail{x}; if (x.k == Val::Blank || (x.k == Val::Str && !typed)) return; ++n; yes += Truth(x); };
            if (v.k == Val::Area) Each(v.ref, [&](int, int, const Cell& c) { add(Of(v.ref.sheet, c), false); });
            else if (v.k == Val::Array) for (auto& x : *v.m) add(x, false);
            else add(v.k == Val::Blank ? B(false) : v, true);
        }
        if (!n) return E(L"#VALUE!");
        return B(kind == 0 ? yes == n : kind == 1 ? yes > 0 : yes % 2 == 1);
    }
    Val Total(int f, const Args& a, size_t from) {   // SUM, SUBTOTAL
        if (f == 3) {
            size_t n = 0;
            for (size_t i = from; i < a.size(); ++i) { const Val v = Run(a[i]); if (v.k == Val::Area) Each(v.ref, [&](int, int, const Cell&) { ++n; }); else if (v.k == Val::Array) n += v.m->size(); else if (ast[size_t(a[i])].op != Ast::Missing) ++n; }
            return N(double(n));
        }
        if (f == 2) {
            size_t n = 0;
            for (size_t i = from; i < a.size(); ++i) {
                const Val v = Run(a[i]);
                if (v.k == Val::Area) Each(v.ref, [&](int, int, const Cell& c) { n += c.kind == Cell::Number; });
                else if (v.k == Val::Array) { for (auto& x : *v.m) n += x.k == Val::Num; }
                else { double d = 0; n += v.k == Val::Num || v.k == Val::Bool || (v.k == Val::Str && PlainNumber(v.s, d)); }
            }
            return N(double(n));
        }
        if (f == 6) { double p = 1; size_t n = 0; Numbers(a, from, [&](double v) { p *= v; ++n; }); return N(n ? p : 0); }
        if (f == 7 || f == 8 || f == 10 || f == 11) {
            const auto v = List(a, from);
            const bool all = f == 8 || f == 11;
            if (v.size() < (all ? 1u : 2u)) return E(L"#DIV/0!");
            double mean = 0, q = 0;
            for (double x : v) mean += x;
            mean /= double(v.size());
            for (double x : v) q += (x - mean) * (x - mean);
            q /= double(all ? v.size() : v.size() - 1);
            return N(f < 10 ? std::sqrt(q) : q);
        }
        Stats s;
        Numbers(a, from, [&](double v) { s.Add(v); });
        return f == 1 ? s.n ? N(s.sum / double(s.n)) : E(L"#DIV/0!") : f == 4 ? N(s.hi) : f == 5 ? N(s.lo) : N(s.sum);
    }
    Val Ranked(const Args& a, bool large) {
        Count(a, 2, 2);
        auto v = List({a[0]});
        const double k = std::ceil(Num(a, 1));
        if (k < 1 || k > double(v.size())) return E(L"#NUM!");
        std::sort(v.begin(), v.end());
        return N(large ? v[v.size() - size_t(k)] : v[size_t(k) - 1]);
    }
    Val Percentile(const Args& a, double p) {
        auto v = List({a[0]});
        if (v.empty() || p < 0 || p > 1) return E(L"#NUM!");
        std::sort(v.begin(), v.end());
        const double at = p * double(v.size() - 1);
        const size_t i = size_t(at);
        return N(i + 1 < v.size() ? v[i] + (at - double(i)) * (v[i + 1] - v[i]) : v[i]);
    }
    template <double (*F)(double)> static Val Math(Eval& e, const Args& a) { Count(a, 1, 1); return N(F(e.Num(a, 0))); }
    template <Val::Kind K> static Val Is(Eval& e, const Args& a) { Count(a, 1, 1); return B(e.One(a, 0).k == K); }

    static const std::unordered_map<std::wstring, Fn>& Functions() {
        static const std::unordered_map<std::wstring, Fn> f = [] {
            std::unordered_map<std::wstring, Fn> m;
#define FN(name) m[name] = [](Eval& e, const Args& a) -> Val
            // totals
            FN(L"SUM") { return e.Total(9, a, 0); };
            FN(L"AVERAGE") { return e.Total(1, a, 0); };
            FN(L"COUNT") { return e.Total(2, a, 0); };
            FN(L"COUNTA") { return e.Total(3, a, 0); };
            FN(L"MAX") { return e.Total(4, a, 0); };
            FN(L"MIN") { return e.Total(5, a, 0); };
            FN(L"PRODUCT") { return e.Total(6, a, 0); };
            FN(L"STDEV") { return e.Total(7, a, 0); };
            m[L"STDEV.S"] = m[L"STDEV"];
            FN(L"STDEVP") { return e.Total(8, a, 0); };
            m[L"STDEV.P"] = m[L"STDEVP"];
            FN(L"VAR") { return e.Total(10, a, 0); };
            m[L"VAR.S"] = m[L"VAR"];
            FN(L"VARP") { return e.Total(11, a, 0); };
            m[L"VAR.P"] = m[L"VARP"];
            FN(L"SUBTOTAL") {
                Count(a, 2, 255);
                const int k = int(e.Num(a, 0));
                if (k < 1 || (k > 11 && k < 101) || k > 111) return E(L"#VALUE!");
                // Rows hidden by a filter and other subtotals don't count, and only Excel knows which is which.
                for (size_t i = 1; i < a.size(); ++i) {
                    const Ref r = e.Area(a, i);
                    const Book& b = *e.books()[size_t(r.sheet)];
                    for (auto& [row, h] : b.sheet.rowHeights) if (h == 0 && row >= r.a.r0 && row <= r.a.r1) throw Unsupported{};
                    e.Each(r, [&](int, int, const Cell& c) { if (c.formula && b.Text(c.formula).find(L"SUBTOTAL") != std::wstring::npos) throw Unsupported{}; });
                }
                return e.Total(k % 100, a, 1);
            };
            FN(L"COUNTBLANK") {
                Count(a, 1, 1);
                const Ref r = e.Area(a, 0);
                double n = 0;
                e.Each(r, [&](int, int, const Cell& c) { n += c.kind != Cell::Empty; });
                return N(double(r.a.r1 - r.a.r0 + 1) * double(r.a.c1 - r.a.c0 + 1) - n);
            };
            FN(L"MEDIAN") {
                auto v = e.List(a);
                if (v.empty()) return E(L"#NUM!");
                std::sort(v.begin(), v.end());
                return N(v.size() % 2 ? v[v.size() / 2] : (v[v.size() / 2 - 1] + v[v.size() / 2]) / 2);
            };
            FN(L"LARGE") { return e.Ranked(a, true); };
            FN(L"SMALL") { return e.Ranked(a, false); };
            FN(L"PERCENTILE") { Count(a, 2, 2); return e.Percentile(a, e.Num(a, 1)); };
            m[L"PERCENTILE.INC"] = m[L"PERCENTILE"];
            FN(L"QUARTILE") { Count(a, 2, 2); return e.Percentile(a, std::floor(e.Num(a, 1)) / 4); };
            m[L"QUARTILE.INC"] = m[L"QUARTILE"];
            FN(L"RANK") {
                Count(a, 2, 3);
                const double x = e.Num(a, 0);
                const bool up = !e.Miss(a, 2) && e.Num(a, 2) != 0;
                double r = 1;
                bool there = false;
                for (double v : e.List({a[1]})) { there |= v == x; r += up ? v < x : v > x; }
                return there ? N(r) : E(L"#N/A");
            };
            m[L"RANK.EQ"] = m[L"RANK"];
            FN(L"SUMPRODUCT") {
                if (a.empty()) throw Unsupported{};
                const bool was = e.arrays;
                e.arrays = true;
                std::vector<Val> v;
                for (int k : a) v.push_back(e.Run(k));
                e.arrays = was;
                bool cut = true;
                for (auto& x : v) cut &= x.k == Val::Area && x.ref.a.r0 == v[0].ref.a.r0;
                int rows = 0, cols = 0;
                if (cut) for (auto& x : v) { const Sheet& s = e.books()[size_t(x.ref.sheet)]->sheet; if (x.ref.a.r1 - x.ref.a.r0 != v[0].ref.a.r1 - v[0].ref.a.r0) return E(L"#VALUE!"); rows = std::max(rows, std::max(1, s.rows - x.ref.a.r0)); }
                if (cut) for (auto& x : v) x.ref.a.r1 = std::min(x.ref.a.r1, x.ref.a.r0 + rows - 1);
                for (auto& x : v) x = e.Matrix(x);
                rows = v[0].rows; cols = v[0].cols;
                for (auto& x : v) if (x.rows != rows || x.cols != cols) return E(L"#VALUE!");
                double sum = 0;
                for (size_t i = 0; i < v[0].m->size(); ++i) {
                    double p = 1;
                    for (auto& x : v) { const Val& q = (*x.m)[i]; if (IsErr(q)) return q; p *= q.k == Val::Num ? q.n : 0; }
                    sum += p;
                }
                return N(sum);
            };
            // with conditions
            FN(L"SUMIF") {
                Count(a, 2, 3);
                const Ref r = e.Area(a, 0);
                Ref s = a.size() > 2 && !e.Miss(a, 2) ? e.Area(a, 2) : r;
                return N(e.If(s, {{r, e.Condition(e.One(a, 1))}}).sum);
            };
            FN(L"AVERAGEIF") {
                Count(a, 2, 3);
                const Ref r = e.Area(a, 0);
                const Stats s = e.If(a.size() > 2 && !e.Miss(a, 2) ? e.Area(a, 2) : r, {{r, e.Condition(e.One(a, 1))}});
                return s.n ? N(s.sum / double(s.n)) : E(L"#DIV/0!");
            };
            FN(L"COUNTIF") {
                Count(a, 2, 2);
                const Ref r = e.Area(a, 0);
                const Test t = e.Condition(e.One(a, 1));
                double n = 0, seen = 0;
                e.Each(r, [&](int, int, const Cell& c) { ++seen; n += e.Fits(t, e.Of(r.sheet, c)); });
                if (e.Fits(t, Val{})) n += double(r.a.r1 - r.a.r0 + 1) * double(r.a.c1 - r.a.c0 + 1) - seen;
                return N(n);
            };
            FN(L"COUNTIFS") {
                const auto w = e.Pairs(a, 0);
                bool blank = true;
                for (auto& [r, t] : w) blank &= e.Fits(t, Val{});
                if (blank && w[0].first.a.r1 == kSheetRows - 1) throw Unsupported{};
                double n = 0;
                if (blank) {
                    const Range& q = w[0].first.a;
                    for (auto& [r, t] : w) if (r.a.r1 - r.a.r0 != q.r1 - q.r0 || r.a.c1 - r.a.c0 != q.c1 - q.c0) return E(L"#VALUE!");
                    if (int64_t(q.r1 - q.r0 + 1) * (q.c1 - q.c0 + 1) > 2000000) throw Unsupported{};
                    for (int i = 0; i <= q.r1 - q.r0; ++i) for (int j = 0; j <= q.c1 - q.c0; ++j) { bool ok = true; for (auto& [r, t] : w) ok = ok && e.Fits(t, e.Read(r.sheet, r.a.r0 + i, r.a.c0 + j)); n += ok; }
                    return N(n);
                }
                e.Where(w[0].first, w, [&](const Val&) { ++n; });
                return N(n);
            };
            FN(L"SUMIFS") { Count(a, 3, 255); return N(e.If(e.Area(a, 0), e.Pairs(a, 1)).sum); };
            FN(L"AVERAGEIFS") { Count(a, 3, 255); const Stats s = e.If(e.Area(a, 0), e.Pairs(a, 1)); return s.n ? N(s.sum / double(s.n)) : E(L"#DIV/0!"); };
            FN(L"MAXIFS") { Count(a, 3, 255); return N(e.If(e.Area(a, 0), e.Pairs(a, 1)).hi); };
            FN(L"MINIFS") { Count(a, 3, 255); return N(e.If(e.Area(a, 0), e.Pairs(a, 1)).lo); };
            // choosing
            FN(L"IF") {
                Count(a, 2, 3);
                const Val c = e.Run(a[0]);
                if (c.k == Val::Array) throw Unsupported{};
                const size_t i = e.Truth(e.Single(c)) ? 1 : 2;
                if (i >= a.size()) return B(false);
                return Zero(e.Run(a[i]));
            };
            FN(L"IFS") { if (a.size() % 2) throw Unsupported{}; for (size_t i = 0; i < a.size(); i += 2) if (e.Truth(e.One(a, i))) return Zero(e.Run(a[i + 1])); return E(L"#N/A"); };
            FN(L"SWITCH") {
                Count(a, 3, 255);
                const Val v = e.One(a, 0);
                if (IsErr(v)) return v;
                size_t i = 1;
                for (; i + 1 < a.size(); i += 2) { const Val x = e.One(a, i); if (x.k == v.k && e.Less(x, v) == 0) return Zero(e.Run(a[i + 1])); }
                return i < a.size() ? Zero(e.Run(a[i])) : E(L"#N/A");
            };
            FN(L"CHOOSE") { Count(a, 2, 255); const double k = std::floor(e.Num(a, 0)); return k < 1 || k >= double(a.size()) ? E(L"#VALUE!") : Zero(e.Run(a[size_t(k)])); };
            FN(L"IFERROR") { Count(a, 2, 2); Val v; try { v = e.One(a, 0); } catch (const Fail& f) { v = f.v; } return IsErr(v) ? Zero(e.Run(a[1])) : Zero(v); };
            FN(L"IFNA") { Count(a, 2, 2); Val v; try { v = e.One(a, 0); } catch (const Fail& f) { v = f.v; } return IsErr(v) && v.s == L"#N/A" ? Zero(e.Run(a[1])) : Zero(v); };
            FN(L"AND") { return e.Logic(a, 0); };
            FN(L"OR") { return e.Logic(a, 1); };
            FN(L"XOR") { return e.Logic(a, 2); };
            FN(L"NOT") { Count(a, 1, 1); return B(!e.Truth(e.One(a, 0))); };
            FN(L"TRUE") { return B(true); };
            FN(L"FALSE") { return B(false); };
            FN(L"NA") { return E(L"#N/A"); };
            // looking up
            FN(L"VLOOKUP") { return e.VLook(a, false); };
            FN(L"HLOOKUP") { return e.VLook(a, true); };
            FN(L"MATCH") {
                Count(a, 2, 3);
                const Val want = e.One(a, 0);
                if (IsErr(want)) return want;
                const Val list = e.Matrix(e.Run(a[1]), true);
                if (list.rows > 1 && list.cols > 1) return E(L"#N/A");
                const double mode = a.size() < 3 ? 1 : e.Miss(a, 2) ? 0 : e.Num(a, 2);
                const int at = e.Find(want.k == Val::Blank ? N(0) : want, list, mode > 0 ? 1 : mode < 0 ? -1 : 0);
                return at < 0 ? E(L"#N/A") : N(at + 1);
            };
            FN(L"INDEX") {
                Count(a, 2, 3);
                const Val v = e.Run(a[0]);
                if (v.k != Val::Area && v.k != Val::Array) throw Unsupported{};
                int r = int(e.Num(a, 1)), c = int(e.Num(a, 2, -1));
                const bool line = v.k == Val::Area ? v.ref.a.r0 == v.ref.a.r1 : v.rows == 1, one = v.k == Val::Area ? v.ref.a.c0 == v.ref.a.c1 : v.cols == 1;
                if (a.size() < 3) { if (line) { c = r; r = 1; } else if (one) c = 1; else return E(L"#REF!"); }
                return e.Pick(v, r, c);
            };
            FN(L"LOOKUP") {
                Count(a, 2, 3);
                const Val want = e.One(a, 0);
                const bool was = e.arrays;
                e.arrays = true;
                Val list = e.Matrix(e.Run(a[1]), true), from = a.size() > 2 ? e.Run(a[2]) : list;
                e.arrays = was;
                if (a.size() < 3 && list.rows > 1 && list.cols > 1) throw Unsupported{};
                // Sorted by definition, but LOOKUP(2,1/(...)) counts on errors being skipped.
                const int best = e.Find(want, list, 1);
                if (best < 0) return E(L"#N/A");
                const bool line = from.k == Val::Area ? from.ref.a.r0 == from.ref.a.r1 : from.rows == 1;
                return Zero(e.Single(line ? e.Pick(from, 1, best + 1) : e.Pick(from, best + 1, 1)));
            };
            FN(L"XLOOKUP") {
                Count(a, 3, 5);
                if (!e.Miss(a, 4) && e.Num(a, 4) != 0) throw Unsupported{};
                const Val want = e.One(a, 0), list = e.Matrix(e.Run(a[1]), true), from = e.Run(a[2]);
                if (IsErr(want)) return want;
                if ((list.rows > 1 && list.cols > 1) || from.k != Val::Area || (want.k == Val::Str && Wild(want.s))) throw Unsupported{};
                const int at = e.Find(want, list, 0);
                if (at < 0) return e.Miss(a, 3) ? E(L"#N/A") : e.One(a, 3);
                const bool across = list.rows == 1 && list.cols > 1;
                return Zero(e.Single(across ? e.Pick(from, 0, at + 1) : e.Pick(from, at + 1, 0)));
            };
            FN(L"ROW") { Count(a, 0, 1); if (a.empty()) return N(e.row + 1); const Ref r = e.Area(a, 0); if (r.a.r0 != r.a.r1) throw Unsupported{}; return N(r.a.r0 + 1); };
            FN(L"COLUMN") { Count(a, 0, 1); if (a.empty()) return N(e.col + 1); const Ref r = e.Area(a, 0); if (r.a.c0 != r.a.c1) throw Unsupported{}; return N(r.a.c0 + 1); };
            FN(L"ROWS") { Count(a, 1, 1); const Ref r = e.Area(a, 0); return N(r.a.r1 - r.a.r0 + 1); };
            FN(L"COLUMNS") { Count(a, 1, 1); const Ref r = e.Area(a, 0); return N(r.a.c1 - r.a.c0 + 1); };
            FN(L"HYPERLINK") { Count(a, 1, 2); return e.One(a, a.size() - 1); };
            // numbers
            FN(L"ABS") { Count(a, 1, 1); return N(std::fabs(e.Num(a, 0))); };
            FN(L"SIGN") { Count(a, 1, 1); const double v = e.Num(a, 0); return N(v > 0 ? 1 : v < 0 ? -1 : 0); };
            FN(L"INT") { Count(a, 1, 1); const double v = e.Num(a, 0), r = std::round(v); return N(std::fabs(v - r) < std::fabs(v) * 1e-15 ? r : std::floor(v)); };
            FN(L"TRUNC") { Count(a, 1, 2); return N(Round(e.Num(a, 0), std::trunc(e.Num(a, 1)), -1)); };
            FN(L"ROUND") { Count(a, 2, 2); return N(Round(e.Num(a, 0), std::trunc(e.Num(a, 1)), 0)); };
            FN(L"ROUNDUP") { Count(a, 2, 2); return N(Round(e.Num(a, 0), std::trunc(e.Num(a, 1)), 1)); };
            FN(L"ROUNDDOWN") { Count(a, 2, 2); return N(Round(e.Num(a, 0), std::trunc(e.Num(a, 1)), -1)); };
            FN(L"MROUND") { Count(a, 2, 2); const double v = e.Num(a, 0), s = e.Num(a, 1); if (v == 0 || s == 0) return N(0); if (v * s < 0) return E(L"#NUM!"); return N(Round(v / s, 0, 0) * s); };
            FN(L"CEILING") { Count(a, 2, 2); const double v = e.Num(a, 0), s = e.Num(a, 1); if (v == 0 || s == 0) return N(0); if (v > 0 && s < 0) return E(L"#NUM!"); return N(Round(v / s, 0, v < 0 && s > 0 ? -1 : 1) * s); };
            FN(L"FLOOR") { Count(a, 2, 2); const double v = e.Num(a, 0), s = e.Num(a, 1); if (v == 0) return N(0); if (s == 0) return E(L"#DIV/0!"); if (v > 0 && s < 0) return E(L"#NUM!"); return N(Round(v / s, 0, v < 0 && s > 0 ? 1 : -1) * s); };
            FN(L"MOD") { Count(a, 2, 2); const double x = e.Num(a, 0), y = e.Num(a, 1); if (y == 0) return E(L"#DIV/0!"); const double r = x - y * std::floor(x / y); return N(std::fabs(r) < std::fabs(x) * 1e-15 || std::fabs(r - y) < std::fabs(x) * 1e-15 ? 0 : r); };
            FN(L"QUOTIENT") { Count(a, 2, 2); const double y = e.Num(a, 1); return y == 0 ? E(L"#DIV/0!") : N(std::trunc(e.Num(a, 0) / y)); };
            FN(L"SQRT") { Count(a, 1, 1); return N(std::sqrt(e.Num(a, 0))); };
            FN(L"POWER") { Count(a, 2, 2); return e.Apply(L'^', e.One(a, 0), e.One(a, 1)); };
            FN(L"EXP") { Count(a, 1, 1); return N(std::exp(e.Num(a, 0))); };
            FN(L"LN") { Count(a, 1, 1); const double v = e.Num(a, 0); return v <= 0 ? E(L"#NUM!") : N(std::log(v)); };
            FN(L"LOG10") { Count(a, 1, 1); const double v = e.Num(a, 0); return v <= 0 ? E(L"#NUM!") : N(std::log10(v)); };
            FN(L"LOG") { Count(a, 1, 2); const double v = e.Num(a, 0), b = e.Num(a, 1, 10); return v <= 0 || b <= 0 ? E(L"#NUM!") : b == 1 ? E(L"#DIV/0!") : b == 10 ? N(std::log10(v)) : N(std::log(v) / std::log(b)); };
            FN(L"PI") { Count(a, 0, 0); return N(3.14159265358979323846); };
            m[L"SIN"] = Math<std::sin>; m[L"COS"] = Math<std::cos>; m[L"TAN"] = Math<std::tan>;
            m[L"ASIN"] = Math<std::asin>; m[L"ACOS"] = Math<std::acos>; m[L"ATAN"] = Math<std::atan>;
            FN(L"ATAN2") { Count(a, 2, 2); const double x = e.Num(a, 0), y = e.Num(a, 1); return x == 0 && y == 0 ? E(L"#DIV/0!") : N(std::atan2(y, x)); };
            FN(L"RADIANS") { Count(a, 1, 1); return N(e.Num(a, 0) / 180 * 3.14159265358979323846); };
            FN(L"DEGREES") { Count(a, 1, 1); return N(e.Num(a, 0) * 180 / 3.14159265358979323846); };
            FN(L"ISEVEN") { Count(a, 1, 1); return B(std::fmod(std::trunc(e.Num(a, 0)), 2) == 0); };
            FN(L"ISODD") { Count(a, 1, 1); return B(std::fmod(std::trunc(e.Num(a, 0)), 2) != 0); };
            // words
            FN(L"LEN") { Count(a, 1, 1); return N(double(e.Str(a, 0).size())); };
            FN(L"LEFT") { Count(a, 1, 2); const double n = e.Num(a, 1, 1); if (n < 0) return E(L"#VALUE!"); return T(e.Str(a, 0).substr(0, size_t(std::min(n, 40000.0)))); };
            FN(L"RIGHT") { Count(a, 1, 2); const double n = e.Num(a, 1, 1); if (n < 0) return E(L"#VALUE!"); const auto s = e.Str(a, 0); return T(n >= double(s.size()) ? s : s.substr(s.size() - size_t(n))); };
            FN(L"MID") { Count(a, 3, 3); const auto s = e.Str(a, 0); const double p = std::floor(e.Num(a, 1)), n = std::floor(e.Num(a, 2)); if (p < 1 || n < 0) return E(L"#VALUE!"); return T(p > double(s.size()) ? L"" : s.substr(size_t(p) - 1, size_t(std::min(n, 40000.0)))); };
            FN(L"UPPER") { Count(a, 1, 1); auto s = e.Str(a, 0); if (!s.empty()) CharUpperBuffW(s.data(), DWORD(s.size())); return T(s); };
            FN(L"LOWER") { Count(a, 1, 1); auto s = e.Str(a, 0); if (!s.empty()) CharLowerBuffW(s.data(), DWORD(s.size())); return T(s); };
            FN(L"PROPER") { Count(a, 1, 1); auto s = e.Str(a, 0); bool in = false; for (auto& c : s) { const bool l = IsCharAlphaW(c) != 0; if (l) { if (in) CharLowerBuffW(&c, 1); else CharUpperBuffW(&c, 1); } in = l; } return T(s); };
            FN(L"TRIM") { Count(a, 1, 1); const auto s = e.Str(a, 0); std::wstring o; for (wchar_t c : s) if (c != L' ' || (!o.empty() && o.back() != L' ')) o += c; if (!o.empty() && o.back() == L' ') o.pop_back(); return T(o); };
            FN(L"CLEAN") { Count(a, 1, 1); auto s = e.Str(a, 0); std::erase_if(s, [](wchar_t c) { return c < 32; }); return T(s); };
            FN(L"CONCATENATE") { std::wstring s; for (size_t i = 0; i < a.size(); ++i) s += e.Str(a, i); return T(s); };
            FN(L"CONCAT") { std::wstring s; for (int k : a) { const Val v = e.Matrix(e.Run(k), true); for (auto& x : *v.m) { if (IsErr(x)) return x; s += e.Words(x); } if (s.size() > 32767) return E(L"#VALUE!"); } return T(s); };
            FN(L"TEXTJOIN") {
                Count(a, 3, 255);
                const auto by = e.Str(a, 0);
                const bool skip = e.Truth(e.One(a, 1));
                std::wstring s;
                bool first = true;
                for (size_t i = 2; i < a.size(); ++i) { const Val v = e.Matrix(e.Run(a[i]), true); for (auto& x : *v.m) { if (IsErr(x)) return x; const auto w = e.Words(x); if (w.empty() && skip) continue; if (!first) s += by; first = false; s += w; } if (s.size() > 32767) return E(L"#VALUE!"); }
                return T(s);
            };
            FN(L"REPT") { Count(a, 2, 2); const auto s = e.Str(a, 0); const double n = std::floor(e.Num(a, 1)); if (n < 0 || n * double(s.size()) > 32767) return E(L"#VALUE!"); std::wstring o; for (int i = 0; i < int(n) && !s.empty(); ++i) o += s; return T(o); };
            FN(L"EXACT") { Count(a, 2, 2); return B(e.Str(a, 0) == e.Str(a, 1)); };
            FN(L"FIND") { Count(a, 2, 3); const auto w = e.Str(a, 0), s = e.Str(a, 1); const double p = std::floor(e.Num(a, 2, 1)); if (p < 1 || p > double(s.size()) + 1) return E(L"#VALUE!"); const size_t at = s.find(w, size_t(p) - 1); return at == std::wstring::npos ? E(L"#VALUE!") : N(double(at + 1)); };
            FN(L"SEARCH") {
                Count(a, 2, 3);
                const auto w = e.Str(a, 0), s = e.Str(a, 1);
                const double p = std::floor(e.Num(a, 2, 1));
                if (p < 1 || p > double(s.size()) + 1) return E(L"#VALUE!");
                const std::wstring want = w + L"*";
                for (size_t i = size_t(p) - 1; i <= s.size(); ++i) if (w.empty() || Like(want.c_str(), s.c_str() + i)) return N(double(i + 1));
                return E(L"#VALUE!");
            };
            FN(L"SUBSTITUTE") {
                Count(a, 3, 4);
                auto s = e.Str(a, 0);
                const auto x = e.Str(a, 1), y = e.Str(a, 2);
                const double nth = e.Miss(a, 3) ? 0 : std::floor(e.Num(a, 3));
                if (!e.Miss(a, 3) && nth < 1) return E(L"#VALUE!");
                if (x.empty()) return T(s);
                double n = 0;
                for (size_t p = 0; (p = s.find(x, p)) != std::wstring::npos;) { if (nth && ++n != nth) { p += x.size(); continue; } s.replace(p, x.size(), y); p += y.size(); if (nth) break; if (s.size() > 32767) return E(L"#VALUE!"); }
                return T(s);
            };
            FN(L"REPLACE") { Count(a, 4, 4); auto s = e.Str(a, 0); const double p = std::floor(e.Num(a, 1)), n = std::floor(e.Num(a, 2)); if (p < 1 || n < 0) return E(L"#VALUE!"); const size_t at = std::min(size_t(p) - 1, s.size()); return T(s.replace(at, std::min(size_t(n), s.size() - at), e.Str(a, 3))); };
            FN(L"CHAR") { Count(a, 1, 1); const double c = std::floor(e.Num(a, 0)); if (c < 1 || c > 255) return E(L"#VALUE!"); const char b = char(int(c)); wchar_t w = 0; MultiByteToWideChar(1252, 0, &b, 1, &w, 1); return T(std::wstring(1, w)); };
            FN(L"CODE") { Count(a, 1, 1); const auto s = e.Str(a, 0); if (s.empty()) return E(L"#VALUE!"); char b[4] = {}; WideCharToMultiByte(1252, 0, s.c_str(), 1, b, 4, nullptr, nullptr); return N(double(uint8_t(b[0]))); };
            FN(L"VALUE") { Count(a, 1, 1); return N(e.Num(a, 0)); };
            FN(L"TEXT") {
                Count(a, 2, 2);
                const Val v = e.One(a, 0);
                if (IsErr(v)) return v;
                const auto code = e.Str(a, 1);
                double n = 0;
                if (v.k == Val::Bool) return T(e.Words(v));
                bool quote = false;                 // the everyday codes; Excel knows more about the rest
                for (wchar_t c : code) { if (c == L'"') quote = !quote; else if (!quote && wcschr(L"[]?/eE*_\\gGbB", c)) throw Unsupported{}; }
                if (v.k == Val::Str && !PlainNumber(v.s, n)) return T(FormatText(v.s, code));
                if (v.k != Val::Str) n = v.n;
                return T(code.empty() ? L"" : FormatNumber(n, code, e.d1904()));
            };
            FN(L"T") { Count(a, 1, 1); const Val v = e.One(a, 0); return IsErr(v) || v.k == Val::Str ? v : T(L""); };
            FN(L"N") { Count(a, 1, 1); const Val v = e.One(a, 0); return IsErr(v) ? v : N(v.k == Val::Num || v.k == Val::Bool ? v.n : 0); };
            // what is in a cell
            m[L"ISTEXT"] = Is<Val::Str>; m[L"ISNUMBER"] = Is<Val::Num>; m[L"ISLOGICAL"] = Is<Val::Bool>;
            FN(L"ISBLANK") { Count(a, 1, 1); const Val v = e.One(a, 0); return B(v.k == Val::Blank); };
            FN(L"ISNONTEXT") { Count(a, 1, 1); return B(e.One(a, 0).k != Val::Str); };
            auto safe = [](Eval& e, const Args& a) { Count(a, 1, 1); try { return e.One(a, 0); } catch (const Fail& f) { return f.v; } };
            static const auto test = safe;
            FN(L"ISERROR") { return B(IsErr(test(e, a))); };
            FN(L"ISNA") { const Val v = test(e, a); return B(IsErr(v) && v.s == L"#N/A"); };
            FN(L"ISERR") { const Val v = test(e, a); return B(IsErr(v) && v.s != L"#N/A"); };
            // dates
            FN(L"TODAY") { return N(e.Now(false)); };
            FN(L"NOW") { return N(e.Now(true)); };
            FN(L"DATE") { Count(a, 3, 3); const double d = e.Serial(int64_t(std::floor(e.Num(a, 0))), int64_t(std::floor(e.Num(a, 1))), int64_t(std::floor(e.Num(a, 2)))); return d < 0 ? E(L"#NUM!") : N(d); };
            FN(L"TIME") { Count(a, 3, 3); const double t = std::floor(e.Num(a, 0)) * 3600 + std::floor(e.Num(a, 1)) * 60 + std::floor(e.Num(a, 2)); return t < 0 ? E(L"#NUM!") : N(std::fmod(t, 86400) / 86400); };
            FN(L"YEAR") { Count(a, 1, 1); int64_t y, m, d; e.Ymd(e.Num(a, 0), y, m, d); return N(double(y)); };
            FN(L"MONTH") { Count(a, 1, 1); int64_t y, m, d; e.Ymd(e.Num(a, 0), y, m, d); return N(double(m)); };
            FN(L"DAY") { Count(a, 1, 1); int64_t y, m, d; e.Ymd(e.Num(a, 0), y, m, d); return N(double(d)); };
            FN(L"HOUR") { Count(a, 1, 1); return N(std::fmod(std::floor(Seconds(e.Num(a, 0)) / 3600), 24)); };
            FN(L"MINUTE") { Count(a, 1, 1); return N(std::fmod(std::floor(Seconds(e.Num(a, 0)) / 60), 60)); };
            FN(L"SECOND") { Count(a, 1, 1); return N(std::fmod(Seconds(e.Num(a, 0)), 60)); };
            FN(L"WEEKDAY") { Count(a, 1, 2); const double v = e.Num(a, 0), k = e.Num(a, 1, 1); if (v < 0) return E(L"#NUM!"); const int w = e.WeekDay(v); if (k == 1) return N(w + 1); if (k == 2) return N((w + 6) % 7 + 1); if (k == 3) return N((w + 6) % 7); if (k >= 11 && k <= 17) return N((w - (int(k) - 10) % 7 + 7) % 7 + 1); return E(L"#NUM!"); };
            FN(L"EDATE") { Count(a, 2, 2); return N(e.Months(std::floor(e.Num(a, 0)), int(std::trunc(e.Num(a, 1))), false)); };
            FN(L"EOMONTH") { Count(a, 2, 2); return N(e.Months(std::floor(e.Num(a, 0)), int(std::trunc(e.Num(a, 1))), true)); };
            FN(L"DAYS") { Count(a, 2, 2); return N(std::floor(e.Num(a, 0)) - std::floor(e.Num(a, 1))); };
            FN(L"ISOWEEKNUM") { Count(a, 1, 1); const double v = std::floor(e.Num(a, 0)), th = v - (e.WeekDay(v) + 6) % 7 + 3; int64_t y, m, d; e.Ymd(th, y, m, d); return N(std::floor((th - e.Serial(y, 1, 1)) / 7) + 1); };
            FN(L"WEEKNUM") { Count(a, 1, 2); const double v = std::floor(e.Num(a, 0)), k = e.Num(a, 1, 1); if (k != 1 && k != 2) throw Unsupported{}; int64_t y, m, d; e.Ymd(v, y, m, d); const double j = e.Serial(y, 1, 1); const int w = (e.WeekDay(j) + (k == 2 ? 6 : 0)) % 7; return N(std::floor((v - j + w) / 7) + 1); };
            FN(L"DATEDIF") {
                Count(a, 3, 3);
                const double x = std::floor(e.Num(a, 0)), y = std::floor(e.Num(a, 1));
                auto u = e.Str(a, 2);
                for (auto& c : u) c = wchar_t(towupper(c));
                if (x > y) return E(L"#NUM!");
                int64_t y0, m0, d0, y1, m1, d1;
                e.Ymd(x, y0, m0, d0);
                e.Ymd(y, y1, m1, d1);
                const int64_t months = (y1 - y0) * 12 + m1 - m0 - (d1 < d0);
                if (u == L"D") return N(y - x);
                if (u == L"M") return N(double(months));
                if (u == L"Y") return N(double(months / 12));
                if (u == L"YM") return N(double(months % 12));
                throw Unsupported{};
            };
            FN(L"NETWORKDAYS") {
                Count(a, 2, 3);
                double x = std::floor(e.Num(a, 0)), y = std::floor(e.Num(a, 1));
                const auto off = e.Holidays(a, 2);
                const double s = x > y ? -1 : 1;
                if (x > y) std::swap(x, y);
                if (y - x > 200000) throw Unsupported{};
                double n = 0;
                for (double d = x; d <= y; ++d) { const int w = e.WeekDay(d); n += w != 0 && w != 6 && !off.count(int64_t(d)); }
                return N(s * n);
            };
            FN(L"WORKDAY") {
                Count(a, 2, 3);
                double d = std::floor(e.Num(a, 0)), n = std::trunc(e.Num(a, 1));
                const auto off = e.Holidays(a, 2);
                if (std::fabs(n) > 100000) throw Unsupported{};
                const double s = n < 0 ? -1 : 1;
                while (n != 0) { d += s; if (d < 0) return E(L"#NUM!"); const int w = e.WeekDay(d); if (w != 0 && w != 6 && !off.count(int64_t(d))) n -= s; }
                return N(d);
            };
            // money
            FN(L"PMT") { Count(a, 3, 5); const double r = e.Num(a, 0), n = e.Num(a, 1), pv = e.Num(a, 2), fv = e.Num(a, 3), t = e.Num(a, 4); if (n == 0) return E(L"#NUM!"); if (r == 0) return N(-(pv + fv) / n); const double q = std::pow(1 + r, n); return N(-r * (fv + pv * q) / ((1 + r * (t != 0)) * (q - 1))); };
            FN(L"FV") { Count(a, 3, 5); const double r = e.Num(a, 0), n = e.Num(a, 1), p = e.Num(a, 2), pv = e.Num(a, 3), t = e.Num(a, 4); if (r == 0) return N(-(pv + p * n)); const double q = std::pow(1 + r, n); return N(-(pv * q + p * (1 + r * (t != 0)) * (q - 1) / r)); };
            FN(L"PV") { Count(a, 3, 5); const double r = e.Num(a, 0), n = e.Num(a, 1), p = e.Num(a, 2), fv = e.Num(a, 3), t = e.Num(a, 4); if (r == 0) return N(-(fv + p * n)); const double q = std::pow(1 + r, n); return N(-(fv + p * (1 + r * (t != 0)) * (q - 1) / r) / q); };
            FN(L"NPV") { Count(a, 2, 255); const double r = e.Num(a, 0); double s = 0, k = 1; e.Numbers(a, 1, [&](double v) { k *= 1 + r; s += v / k; }); return N(s); };
#undef FN
            return m;
        }();
        return f;
    }

    Val Call(const std::wstring& name, const Args& a) {
        const auto& f = Functions();
        const auto it = f.find(name);
        if (it == f.end()) throw Unsupported{};
        try { return it->second(*this, a); } catch (const Fail& x) { return x.v; }
    }

public:
    static bool Knows(const std::wstring& name) { return Functions().count(name) != 0; }
