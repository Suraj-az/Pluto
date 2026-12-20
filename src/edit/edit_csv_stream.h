// Included by edit_csv.cpp after the private table types.
// Worker-only streaming output. Split at scalar boundaries and carry the
// physical newline index across chunks, including breaks inside quoted cells.
class CsvWriter {
public:
    CsvWriter(Job& job, std::wstring& err, Enc enc, bool crlf, const TextLayout& layout, bool keep)
        : job_(job), err_(err), enc_(enc), crlf_(crlf), layout_(layout), keep_(keep) {}
    ~CsvWriter() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    CsvWriter(const CsvWriter&) = delete;
    CsvWriter& operator=(const CsvWriter&) = delete;
    bool Open(const std::wstring& path) {
        file_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) { err_ = SysErrorText(GetLastError()); return false; }
        buffer_.reserve(kChunk + 2);
        return true;
    }
    bool Put(wchar_t ch) {
        if (ch == L'\n') {
            char eol = crlf_ ? 'W' : 'U';
            if (keep_ && line_ < layout_.mixed.size()) eol = layout_.mixed[line_];
            else if (keep_ && layout_.mixed.empty() && layout_.first == 'M') eol = 'M';
            ++line_;
            if (eol != 'U') buffer_ += L'\r';
            if (eol != 'M') buffer_ += L'\n';
        } else buffer_ += ch;
        if (buffer_.size() < kChunk || (buffer_.size() == kChunk && IS_HIGH_SURROGATE(ch))) return true;
        return Flush();
    }
    bool Finish() {
        if (keep_ && !layout_.mixed.empty() && line_ != layout_.mixed.size()) {
            err_ = L"Line count changed. Choose uniform line endings before saving."; return false;
        }
        if ((first_ || !buffer_.empty()) && !Flush()) return false;
        if (!CloseHandle(file_)) { file_ = INVALID_HANDLE_VALUE; err_ = L"Could not finish writing the table."; return false; }
        file_ = INVALID_HANDLE_VALUE;
        Log(L"edit.csv: streamed %zu bytes in %zu chunks, scratch capacity %zu bytes",
            written_, chunks_, buffer_.capacity() * sizeof(wchar_t) + bytes_.capacity());
        return !job_.Cancelled();
    }
private:
    static constexpr size_t kChunk = 32768;
    bool Flush() {
        if (job_.Cancelled()) return false;
        if (!EncodeText(buffer_, enc_, false, bytes_, err_)) return false;
        size_t skip = 0;
        if (enc_ == Enc::Utf8Bom && !first_) skip = 3;
        if ((enc_ == Enc::Utf16LE || enc_ == Enc::Utf16BE) && (!first_ || layout_.bomless16)) skip = 2;
        DWORD n = 0, want = DWORD(bytes_.size() - skip);
        if (want && (!WriteFile(file_, bytes_.data() + skip, want, &n, nullptr) || n != want)) {
            err_ = L"Could not write the entire table. Check free space."; return false;
        }
        first_ = false;
        ++chunks_; written_ += n;
        buffer_.clear();
        return true;
    }
    Job& job_;
    std::wstring& err_;
    Enc enc_;
    bool crlf_;
    const TextLayout& layout_;
    bool keep_, first_ = true;
    size_t line_ = 0, chunks_ = 0, written_ = 0;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::wstring buffer_;
    std::string bytes_;
};

template<class Emit>
bool Serialize(const std::vector<Row>& rows, size_t cols, wchar_t d, bool quoteAll, bool finalNewline, Job& job,
               bool literal, std::wstring& err, Emit emit, const Hits* view = nullptr, bool spreadsheet = false) {
    const size_t count = view ? view->size() : rows.size();
    for (size_t r = 0; r < count; ++r) {
        if (!(r % 256)) {
            if (job.Cancelled()) return false;
            if (count > 4096) job.Progress(.95f * float(r) / count);
        }
        const size_t index = view ? (*view)[r].slot : r;
        if (index >= rows.size() || (view && rows[index].id != (*view)[r].id)) {
            err = L"The table changed. Refresh the filter."; return false;
        }
        const Row& row = rows[index];
        size_t width = row.quoted.empty() ? cols : row.quoted.size();
        for (size_t c = width; c < row.cells.size(); ++c) if (!row.cells[c].empty()) width = c + 1;
        for (size_t c = 0; c < width; ++c) {
            const auto& s = row.cells[c];
            bool separator = s.find(d) != std::wstring::npos || s.find_first_of(L"\n\r") != std::wstring::npos;
            if (literal && separator) {
                err = Format(L"Row %zu, column %zu contains a separator or line break. Remove it or choose another delimiter.", r + 1, c + 1);
                return false;
            }
            bool q = !literal && (quoteAll || (c < row.quoted.size() && row.quoted[c]) || separator || s.find(L'"') != std::wstring::npos);
            if (q && !emit(L'"')) return false;
            if (spreadsheet && FormulaLike(s) && !emit(L'\'')) return false;
            for (wchar_t ch : s) {
                if (q && ch == L'"' && !emit(L'"')) return false;
                if (!emit(ch)) return false;
            }
            if (q && !emit(L'"')) return false;
            if (c + 1 < width && !emit(d)) return false;
        }
        if ((r + 1 < count || finalNewline) && !emit(L'\n')) return false;
    }
    return !job.Cancelled();
}

// A partial source is for inspection only. Never pass it to grid parsing,
// import review or the save pipeline as if it were the entire document.
bool ReadCsvExcerpt(const std::wstring& path, std::wstring& text, std::wstring& err) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) { err = SysErrorText(GetLastError()); return false; }
    std::string bytes(128u << 10, '\0');
    DWORD n = 0;
    bool ok = ReadFile(file, bytes.data(), DWORD(bytes.size()), &n, nullptr) != FALSE;
    CloseHandle(file);
    err = L"The table exceeds 64 MiB. Open the source in a text viewer.";
    if (!ok || n < 4) return false;
    bytes.resize(n);
    bool le = bytes.starts_with("\xff\xfe"), be = bytes.starts_with("\xfe\xff");
    if (le || be) {
        for (size_t i = 2; i + 1 < bytes.size(); i += 2) {
            wchar_t ch = wchar_t(BYTE(bytes[i + be]) | (unsigned(BYTE(bytes[i + !be])) << 8));
            if (!ch) return false;
            text += ch;
        }
        if (!text.empty() && IS_HIGH_SURROGATE(text.back())) text.pop_back();
    } else {
        if (bytes.find('\0') != std::string::npos) return false;
        size_t skip = bytes.starts_with("\xef\xbb\xbf") ? 3 : 0;
        int len = int(bytes.size() - skip), wide = 0;
        for (int tail = 0; tail <= 3 && tail < len; ++tail) {
            wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data() + skip, len-tail, nullptr, 0);
            if (!wide) continue;
            text.resize(wide);
            if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data() + skip, len-tail, text.data(), wide)) return false;
            break;
        }
        if (!wide) return false;
    }
    size_t write = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != L'\r') text[write++] = text[i];
        else {
            text[write++] = L'\n';
            if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
        }
    }
    text.resize(write);
    err.clear();
    return true;
}
