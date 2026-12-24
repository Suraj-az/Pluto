#pragma once
#include "doc_common.h"

// Shared inert representation. Parsing never loads a link or an image.
// A view decides whether to offer navigation. Quick Edit keeps links inert.
namespace glimpse::docs::markdown {
enum : uint8_t { S_Bold = 1, S_Italic = 2, S_Code = 4, S_Link = 8, S_Strike = 16, S_Dim = 32 };

struct Link {
    uint32_t start, len;   // range in Block::text
    std::wstring url;      // as written ("\x01label" = unresolved reference link)
};

// GitHub-style table. The cells live in Block::text as "cell\tcell\tcell\nrow2..." (so find, selection and Copy
// work on one flat string - copying a table gives TSV); each cell knows its range in that string.
struct TableCell { uint32_t start = 0, len = 0; };
struct LongTable;
struct TableData {
    size_t cols = 0;
    std::vector<uint8_t> align;                  // per column: 0 left, 1 center, 2 right
    std::vector<std::vector<TableCell>> rows;    // rows[0] = header
    // The previewer shows a long table as several blocks, so that only the rows on screen are laid out.
    std::shared_ptr<LongTable> whole;
    bool goesOn = false, continues = false;      // rows of the same table: in the next block, in the one before (then rows[0] is no header)
};

struct Block {
    size_t sourceLine = 0;       // zero-based TextBuf display line
    std::shared_ptr<TableData> table;   // Table blocks
    enum Kind : uint8_t { Para, Heading, Code, Item, Quote, Rule, Table } kind = Para;
    int level = 0;              // heading level / list depth / quote depth
    std::wstring marker;        // list marker
    std::wstring text;
    std::vector<uint8_t> styles;   // per character (empty = all plain)
    const LangInfo* lang = nullptr;
    std::vector<Token> toks;    // code blocks: absolute offsets
    std::vector<Link> links;
};

struct LongTable {               // what the blocks of a long table share: one set of column widths
    Block sample;                // its first rows and the longest cells, to measure
    std::vector<float> widths;
    float width = -1, zoom = 0;  // what they were measured for
};

std::vector<Block> Parse(const TextBuf& buf, const std::function<bool()>& cancelled);
} // namespace glimpse::docs::markdown
