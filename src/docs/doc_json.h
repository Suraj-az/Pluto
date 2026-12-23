// JSON as a list of values with their places in the text: for the tree, for "Copy path" and for notebooks. Nothing is evaluated.
#pragma once
#include "doc_common.h"

namespace glimpse::docs::json {

struct Node {   // in reading order: a container comes right before what is in it
    enum Kind : uint8_t { Object, Array, String, Number, Word, Bad } kind = Bad;
    bool repeated = false;                  // an earlier field of the object has the same name
    uint16_t depth = 0;
    uint32_t key = 0, keyLen = 0;           // as written, with its quotes; 0 = none
    uint32_t at = 0, len = 0;               // the value, as written
    uint32_t up = UINT32_MAX, after = 0;    // its container; the next value that isn't inside this one
    uint32_t count = 0;                     // values right inside
    bool Holds() const { return kind == Object || kind == Array; }
};
struct Tree {
    std::vector<Node> nodes;
    std::wstring error;                     // where reading stopped; what came before is there
    uint32_t errorAt = 0;
    bool lines = false;                     // one value per line (JSON Lines): the first node stands for the file
};

// Comments, trailing commas, single quotes and names without quotes (JSONC, JSON5) are fine.
bool Parse(std::wstring_view text, bool lines, Tree& out, const std::function<bool()>& stop, size_t most = 2000000);
std::wstring Plain(std::wstring_view written);                      // a name or string without quotes and escapes
std::wstring PathOf(std::wstring_view text, const Tree& t, uint32_t node);   // $.orders[3]["unit price"]
uint32_t At(const Tree& t, uint32_t offset);                        // the innermost value there, or UINT32_MAX

bool IsJson(const std::wstring& ext);       // what the tree can show
bool IsLines(const std::wstring& ext);
bool TreeOn();
void SetTreeOn(bool on);

// A notebook opens as its cells. In this session it can be looked at as text or as a tree instead. UI thread.
enum class As { Cells, Text, Tree };
As NotebookAs(const std::wstring& path);
void SetNotebookAs(IHost& h, const std::wstring& path, As as);
bool NotebookAnew(IHost& h, const std::wstring& path);   // opened another time: cells again

// The value to go to when a file changes from one view to the other. UI thread.
void Carry(const std::wstring& path, uint32_t node);
uint32_t Carried(const std::wstring& path);              // UINT32_MAX = none; forgets it

std::shared_ptr<Previewer> CreateTreePreviewer(IHost& h);
bool MatchTree(const FileInfo& f);

} // namespace glimpse::docs::json
