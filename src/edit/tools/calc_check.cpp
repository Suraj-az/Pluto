// Recalculates every formula of real workbooks and compares the results with the values the file holds.
// calc_check.exe <xlsx>...   Linked with Pluto's own objects (tools/test-sheet-editor.py builds it).
#include "edit/edit_calc.h"
#include "files/fil_sheet.h"
#include <cstdio>
#include <map>
using namespace glimpse;
int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    size_t same = 0, other = 0, left = 0;
    for (int i = 1; i < argc; ++i) {
        edit::calc::Engine::Books books;
        std::wstring err;
        size_t n = 1;
        bool ok = true;
        for (size_t s = 0; s < n && s < 200; ++s) {
            auto b = std::make_shared<fil::sheet::Book>();
            b->edit = true;
            if (!fil::sheet::ReadXlsx(argv[i], s, *b, err, [] { return false; })) { ok = false; break; }
            n = b->names.size();
            books.push_back(b);
        }
        const wchar_t* name = wcsrchr(argv[i], L'\\') ? wcsrchr(argv[i], L'\\') + 1 : argv[i];
        if (!ok) { printf("skip %ls: %ls\n", name, err.c_str()); continue; }
        edit::calc::Engine e;
        const ULONGLONG t0 = GetTickCount64();
        e.Build(books, [] { return false; });
        size_t a = 0, b = 0, c = 0;
        int shown = 0;
        for (size_t s = 0; s < books.size(); ++s) {
            const auto& sh = books[s]->sheet;
            for (int r = 0; r < sh.rows; ++r) for (auto x = sh.RowBegin(r); x != sh.RowEnd(r); ++x) {
                if (!x->formula) continue;
                std::wstring got;
                const int k = e.Compare(int(s), r, x->col, &got);
                if (k == 1) ++a; else if (k < 0) ++c;
                else { ++b; if (++shown <= 6) printf("  %ls!%ls%d %.150ls -> %.60ls, file %.60ls\n", books[s]->names[s].c_str(), fil::sheet::ColName(x->col).c_str(), r + 1, books[s]->Text(x->formula).c_str(), got.c_str(), x->kind == fil::sheet::Cell::Number ? Format(L"%.15g", x->num).c_str() : books[s]->Value(*x).c_str()); }
            }
        }
        if (a + b + c) printf("%ls: %zu same, %zu different, %zu left to Excel, %llu ms\n", name, a, b, c, GetTickCount64() - t0);
        same += a; other += b; left += c;
    }
    printf("total: %zu same, %zu different, %zu left to Excel\n", same, other, left);
    return 0;
}
