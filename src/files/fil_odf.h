// Pluto "files" module - OpenDocument: styles and formatted text, shared by the readers of odt, ods and odp.
#pragma once
#include "fil_page.h"

namespace glimpse::fil::odf {

using namespace opc;
using page::Block;
using page::Look;

float Length(const std::string& v, float missing = 0);     // "2.54cm" -> DIPs; "50%" is missing
uint32_t Color(const std::string& v);                      // "#rrggbb"; anything else is kNone
struct Border { bool set = false; uint32_t color = kNone; float width = 0; };
Border Line(const std::string& v);                         // "0.5pt solid #000000"

// A style is a chain of nodes in content.xml and styles.xml, from the oldest ancestor down.
struct Ref { const Tree* t = nullptr; uint32_t n = 0; explicit operator bool() const { return n != 0; } };
class Document {
public:
    explicit Document(Package& p) : p_(p) {}
    // kind: the element that has to be in office:body ("text", "spreadsheet", "presentation", "drawing"; "" = any).
    bool Open(std::string_view kind);
    const Tree& Content() const { return *content_; }
    const Tree* Styles() const { return styles_.get(); }
    uint32_t Body() const { return body_; }                // office:text, office:spreadsheet ...
    bool cut = false;

    std::vector<Ref> Chain(std::string_view family, const std::string& name, bool fallback = true) const;
    // The last value the chain gives an attribute of one of the style's property elements.
    std::string Prop(const std::vector<Ref>& chain, std::string_view element, std::string_view attr) const;
    Ref ListLevel(const std::string& list, int level) const;
    Ref Named(std::string_view element, const std::string& name) const;   // page-layout, master-page, gradient ...
    void Chars(const std::vector<Ref>& chain, Look& l) const;
    void Para(const std::vector<Ref>& chain, Block& b) const;
    std::wstring FontOf(const std::string& name) const;

private:
    void Collect(const Tree& t);
    Package& p_;
    std::unique_ptr<Tree> content_, styles_;
    uint32_t body_ = 0;
    std::map<std::string, Ref> named_;                     // "family/name" and "<element>/name"
    std::map<std::string, Ref> defaults_;
    std::map<std::string, std::wstring> fonts_;
};

// Paragraphs, lists, tables and pictures into a page. One per document: it counts lists and notes.
class Writer {
public:
    Writer(Package& p, Document& d, page::Page& out) : p_(p), d_(d), out_(out) {}
    // The children of an element, one after the other. t: the tree it is in.
    void Blocks(const Tree& t, uint32_t n, std::vector<Block>& to, int depth = 0);
    void Notes();                                          // what the marks in the text refer to
    bool Full() const { return full_; }
    // Under every paragraph's own style (slides: the style of the shape).
    std::vector<Ref> shape;
    Look base;
    bool frames = true;                                    // draw:frame inside the text
    std::map<std::string, std::wstring> fields;            // what a field says here instead of the words saved in it, by its element

private:
    struct Text { Block* b; int link = -1; std::vector<std::pair<const Tree*, uint32_t>> boxes; int depth = 0; };
    void Paragraph(const Tree& t, uint32_t n, std::vector<Block>& to, int depth);
    void Spans(const Tree& t, uint32_t n, Text& x, const Look& l);
    void Put(Text& x, const Look& l, std::wstring s);
    void List(const Tree& t, uint32_t n, std::vector<Block>& to, int depth, const std::string& style, int level);
    void Table(const Tree& t, uint32_t n, std::vector<Block>& to, int depth);
    void Frame(const Tree& t, uint32_t n, Text& x, const Look& l);
    void Label(Block& b, const std::string& list, int level, const Look& l, bool count);
    int Link(const std::string& to);
    Package& p_;
    Document& d_;
    page::Page& out_;
    std::map<std::string, std::map<int, int>> counts_;
    std::vector<std::pair<const Tree*, uint32_t>> notes_;
    std::vector<std::wstring> marks_;
    size_t steps_ = 0;
    bool full_ = false;
};

std::wstring Count(int n, const std::string& format);      // "1", "a", "I"

} // namespace glimpse::fil::odf
