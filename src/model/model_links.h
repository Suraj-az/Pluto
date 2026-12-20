// Pluto "model" module - finding the files a model refers to (see model_links.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace glimpse::model {

std::wstring LinkName(const std::wstring& ref);   // bare file name of a reference
// Files found (or picked) earlier for models in this folder.
std::wstring FindLinkHint(const std::wstring& dir, const std::wstring& ref);
void AddLinkHints(const std::wstring& dir, const std::vector<std::pair<std::wstring, std::wstring>>& found);   // {ref, file}

class LinkIndex {
public:
    // depth: levels below root. Stops after 6 s / 60 000 files.
    void Add(const std::wstring& path);
    void Scan(const std::wstring& root, int depth, const std::function<bool()>& cancelled);
    std::wstring Find(const std::wstring& ref) const;   // empty = not there
    size_t Files() const { return files_; }

private:
    std::unordered_map<std::wstring, std::wstring> byName_, byStem_, byKey_;   // byKey_: what the name says (model_texmatch)
    size_t files_ = 0;
};

bool DecodeTga(const std::vector<uint8_t>& data, std::vector<uint8_t>& rgba, int& w, int& h);

} // namespace glimpse::model
