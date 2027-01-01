// Pluto "files" module - what the readers of Outlook messages and of e-mail files have in common.
#pragma once
#include "fil_doc.h"

namespace glimpse::fil::doc {

constexpr uint64_t kAttachmentBytes = 12u << 20, kTextAttachmentBytes = 1u << 20;
bool CanPreview(const Attachment& a);
bool ReadAttachment(const std::wstring& path, const Attachment& a, std::string& data, const Stop& stop);
bool ReadMsgPart(const std::wstring& path, const Attachment& a, std::string& data);
std::wstring Decode(const char* s, size_t n, UINT cp);
bool IsUtf8(const std::string& s);
void Trim(std::wstring& s);
void AddLines(Doc& d, const std::wstring& t);        // the paragraphs of a plain text body
std::wstring HtmlText(const std::wstring& h);        // the words of an HTML body: no styles, scripts, pictures or addresses behind links
std::string Quoted(const std::string& s);            // quoted-printable, its lines already joined
UINT CodePage(std::string name);                     // of a charset by the name messages and web pages use, 0 = unknown

} // namespace glimpse::fil::doc
