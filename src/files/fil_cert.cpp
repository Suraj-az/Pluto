// Pluto "files" module - certificates: whose, from whom, until when. Only what is public: a private key is named and never shown, and a file locked
// with a password isn't opened. Nothing is added to Windows, nothing is fetched, and trust isn't checked.
#include "fil_doc.h"
#include "fil_page.h"
#include <algorithm>
#include <wincrypt.h>
#include <bcrypt.h>
#pragma comment(lib, "crypt32.lib")

namespace glimpse::fil::cert {
namespace {

using doc::Block;
using doc::Doc;
using doc::Table;
using doc::Stop;

constexpr size_t kMost = 300;

std::wstring Name(const CERT_NAME_BLOB& b) {
    wchar_t w[2000] = L"";
    CertNameToStrW(X509_ASN_ENCODING, const_cast<CERT_NAME_BLOB*>(&b), CERT_X500_NAME_STR | CERT_NAME_STR_REVERSE_FLAG, w, 2000);
    return w;
}
std::wstring Simple(const CERT_CONTEXT* c, bool issuer) {
    wchar_t w[500] = L"";
    CertGetNameStringW(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, issuer ? CERT_NAME_ISSUER_FLAG : 0, nullptr, w, 500);
    return w;
}
std::wstring Hex(const uint8_t* p, size_t n, bool back) {
    std::wstring o;
    for (size_t i = 0; i < n && i < 100; ++i) o += Format(i ? L":%02X" : L"%02X", p[back ? n - 1 - i : i]);
    return o;
}
const char* const kNames = szOID_SUBJECT_ALT_NAME2;
std::vector<std::wstring> For(const CERT_EXTENSION* e, size_t count, size_t& all) {   // the sites and addresses it is for
    std::vector<std::wstring> o;
    all = 0;
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(e[i].pszObjId, kNames)) continue;
        CERT_ALT_NAME_INFO* n = nullptr;
        DWORD size = 0;
        if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, e[i].Value.pbData, e[i].Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &n, &size)) continue;
        for (DWORD k = 0; k < n->cAltEntry; ++k) {
            const auto& a = n->rgAltEntry[k];
            std::wstring s;
            if (a.dwAltNameChoice == CERT_ALT_NAME_DNS_NAME) s = a.pwszDNSName;
            else if (a.dwAltNameChoice == CERT_ALT_NAME_RFC822_NAME) s = a.pwszRfc822Name;
            else if (a.dwAltNameChoice == CERT_ALT_NAME_URL) s = a.pwszURL;
            else if (a.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS && a.IPAddress.cbData == 4) s = Format(L"%u.%u.%u.%u", a.IPAddress.pbData[0], a.IPAddress.pbData[1], a.IPAddress.pbData[2], a.IPAddress.pbData[3]);
            else if (a.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS && a.IPAddress.cbData == 16) for (int b = 0; b < 16; b += 2) s += Format(b ? L":%x" : L"%x", a.IPAddress.pbData[b] << 8 | a.IPAddress.pbData[b + 1]);
            if (s.empty()) continue;
            ++all;
            if (o.size() < 60) o.push_back(s);
        }
        LocalFree(n);
    }
    return o;
}
std::wstring Key(CERT_PUBLIC_KEY_INFO& k) {
    const CRYPT_OID_INFO* i = CryptFindOIDInfo(CRYPT_OID_INFO_OID_KEY, k.Algorithm.pszObjId, CRYPT_PUBKEY_ALG_OID_GROUP_ID);
    const std::string oid = k.Algorithm.pszObjId;
    std::wstring name = oid == szOID_RSA_RSA ? L"RSA" : oid == szOID_ECC_PUBLIC_KEY ? L"ECC" : oid == "1.3.101.112" ? L"Ed25519" : oid == "1.3.101.113" ? L"Ed448" : i && i->pwszName ? i->pwszName : Utf8ToWide(oid.c_str(), oid.size());
    const DWORD bits = CertGetPublicKeyLength(X509_ASN_ENCODING, &k);
    return name + (bits ? L", " + std::to_wstring(bits) + L" bits" : L"");
}
std::wstring Algorithm(const char* oid) {
    const CRYPT_OID_INFO* i = CryptFindOIDInfo(CRYPT_OID_INFO_OID_KEY, const_cast<char*>(oid), CRYPT_SIGN_ALG_OID_GROUP_ID);
    return i && i->pwszName ? i->pwszName : Utf8ToWide(oid, strlen(oid));
}
std::wstring Lines(const std::vector<std::wstring>& v, size_t all) {
    std::wstring o;
    for (auto& s : v) o += (o.empty() ? L"" : L"\n") + s;
    if (all > v.size()) o += L"\n… " + std::to_wstring(all - v.size()) + L" more";
    return o;
}

class Reader {
public:
    explicit Reader(Doc& d) : d_(d) {}
    size_t certs = 0, requests = 0, lists = 0, privates = 0, publics = 0, seen = 0;
    bool locked = false;
    std::wstring first, until;

    // DER of any public kind.
    bool Add(const uint8_t* p, size_t n) {
        if (!n || n > (64u << 20)) return false;
        CRYPT_DATA_BLOB blob{DWORD(n), const_cast<BYTE*>(p)};
        DWORD kind = 0;
        HCERTSTORE store = nullptr;
        const void* one = nullptr;
        if (!CryptQueryObject(CERT_QUERY_OBJECT_BLOB, &blob, CERT_QUERY_CONTENT_FLAG_CERT | CERT_QUERY_CONTENT_FLAG_CRL | CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED | CERT_QUERY_CONTENT_FLAG_PKCS10,
                              CERT_QUERY_FORMAT_FLAG_BINARY, 0, nullptr, &kind, nullptr, &store, nullptr, &one)) return Request(p, n);
        bool any = false;
        if (kind == CERT_QUERY_CONTENT_CERT && one) { One(static_cast<const CERT_CONTEXT*>(one)); any = true; }
        else if (kind == CERT_QUERY_CONTENT_CRL && one) { List(static_cast<const CRL_CONTEXT*>(one)); any = true; }
        else if (kind == CERT_QUERY_CONTENT_PKCS10) any = Request(p, n);
        else if (store) for (const CERT_CONTEXT* c = nullptr; (c = CertEnumCertificatesInStore(store, c)) != nullptr;) { One(c); any = true; }
        if (one) { if (kind == CERT_QUERY_CONTENT_CERT) CertFreeCertificateContext(static_cast<const CERT_CONTEXT*>(one)); else if (kind == CERT_QUERY_CONTENT_CRL) CertFreeCRLContext(static_cast<const CRL_CONTEXT*>(one)); }
        if (store) CertCloseStore(store, 0);
        return any;
    }

private:
    Doc& d_;

    void Rule() { if (seen++) d_.AddW(Block::Rule, L" "); }
    void One(const CERT_CONTEXT* c) {
        if (++certs > kMost) { d_.truncated = true; return; }
        Rule();
        const CERT_INFO& i = *c->pCertInfo;
        const std::wstring who = Simple(c, false);
        d_.AddW(Block::Heading, who.empty() ? L"(no name)" : who);
        Table t;
        t.cols = 2;
        auto row = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) t.rows.push_back({k, v}); };
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        const std::wstring end = ShortDate(i.NotAfter);
        row(L"Valid", ShortDate(i.NotBefore) + L" – " + end);
        row(L"Today", CompareFileTime(&now, &i.NotAfter) > 0 ? L"Expired" : CompareFileTime(&now, &i.NotBefore) < 0 ? L"Not valid yet" : L"Within these dates");
        const bool self = CertCompareCertificateName(X509_ASN_ENCODING, const_cast<CERT_NAME_BLOB*>(&i.Subject), const_cast<CERT_NAME_BLOB*>(&i.Issuer)) != 0;
        row(L"Issued by", self ? L"Itself (self-signed)" : Simple(c, true));
        size_t all = 0;
        const auto names = For(i.rgExtension, i.cExtension, all);
        row(L"For", Lines(names, all));
        CERT_BASIC_CONSTRAINTS2_INFO* b = nullptr;
        DWORD size = 0;
        if (const CERT_EXTENSION* e = CertFindExtension(szOID_BASIC_CONSTRAINTS2, i.cExtension, i.rgExtension); e && CryptDecodeObjectEx(X509_ASN_ENCODING, X509_BASIC_CONSTRAINTS2, e->Value.pbData, e->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &b, &size)) {
            if (b->fCA) row(L"Can issue others", L"Yes, it is an authority's certificate");
            LocalFree(b);
        }
        row(L"Subject", Name(i.Subject));
        if (!self) row(L"Issuer", Name(i.Issuer));
        row(L"Public key", Key(const_cast<CERT_PUBLIC_KEY_INFO&>(i.SubjectPublicKeyInfo)));
        row(L"Signed with", Algorithm(i.SignatureAlgorithm.pszObjId));
        row(L"Serial number", Hex(i.SerialNumber.pbData, i.SerialNumber.cbData, true));
        BYTE h[32];
        DWORD n = 32;
        if (CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr, c->pbCertEncoded, c->cbCertEncoded, h, &n)) row(L"SHA-256", Hex(h, n, false));
        n = 20;
        if (CryptHashCertificate2(BCRYPT_SHA1_ALGORITHM, 0, nullptr, c->pbCertEncoded, c->cbCertEncoded, h, &n)) row(L"SHA-1", Hex(h, n, false));
        d_.AddTable(std::move(t));
        if (certs == 1) { first = who; until = end; }
    }
    void List(const CRL_CONTEXT* c) {
        ++lists;
        Rule();
        d_.AddW(Block::Heading, L"Withdrawn certificates");
        Table t;
        t.cols = 2;
        t.rows = {{L"Issued by", Name(c->pCrlInfo->Issuer)}, {L"From", ShortDate(c->pCrlInfo->ThisUpdate)}, {L"Next list", ShortDate(c->pCrlInfo->NextUpdate)}, {L"Entries", Group(c->pCrlInfo->cCRLEntry)}};
        d_.AddTable(std::move(t));
    }
    bool Request(const uint8_t* p, size_t n) {
        CERT_REQUEST_INFO* r = nullptr;
        DWORD size = 0;
        if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_CERT_REQUEST_TO_BE_SIGNED, p, DWORD(n), CRYPT_DECODE_ALLOC_FLAG, nullptr, &r, &size)) return false;
        ++requests;
        Rule();
        d_.AddW(Block::Heading, L"Certificate request");
        Table t;
        t.cols = 2;
        t.rows = {{L"Subject", Name(r->Subject)}, {L"Public key", Key(r->SubjectPublicKeyInfo)}};
        size_t all = 0;
        for (DWORD i = 0; i < r->cAttribute; ++i) {
            CERT_EXTENSIONS* e = nullptr;
            if (strcmp(r->rgAttribute[i].pszObjId, szOID_RSA_certExtensions) || !r->rgAttribute[i].cValue || !CryptDecodeObjectEx(X509_ASN_ENCODING, X509_EXTENSIONS, r->rgAttribute[i].rgValue[0].pbData, r->rgAttribute[i].rgValue[0].cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &e, &size)) continue;
            if (const auto names = For(e->rgExtension, e->cExtension, all); !names.empty()) t.rows.push_back({L"For", Lines(names, all)});
            LocalFree(e);
        }
        LocalFree(r);
        d_.AddTable(std::move(t));
        return true;
    }
};

// Inspect signer references against the message's in-memory store only.
// A certificate in the bag is not necessarily one of the signers.
bool SignedMessage(std::string& data, page::Page& out, const Stop& stop) {
    struct Message {
        HCERTSTORE store = nullptr;
        HCRYPTMSG handle = nullptr;
        ~Message() {
            if (handle) CryptMsgClose(handle);
            if (store) CertCloseStore(store, 0);
        }
    } msg;
    CRYPT_DATA_BLOB blob{DWORD(data.size()), reinterpret_cast<BYTE*>(data.data())};
    if (!CryptQueryObject(CERT_QUERY_OBJECT_BLOB, &blob, CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED,
                          CERT_QUERY_FORMAT_FLAG_BINARY | CERT_QUERY_FORMAT_FLAG_BASE64_ENCODED,
                          0, nullptr, nullptr, nullptr, &msg.store, &msg.handle, nullptr)) return false;
    DWORD count = 0, bytes = sizeof count;
    if (!CryptMsgGetParam(msg.handle, CMSG_SIGNER_COUNT_PARAM, 0, &count, &bytes) || !count) return false;
    Doc doc;
    doc.textOnly = false;
    doc.status = L"Digital signature  ·  Not verified";
    doc.AddW(Block::Heading, L"Digital signature");
    DWORD content = 0;
    const bool readable = CryptMsgGetParam(msg.handle, CMSG_CONTENT_PARAM, 0, nullptr, &content) != FALSE;
    const std::wstring detail = !readable ? L"Content unavailable" : content ? L"Content included" : L"No embedded content";
    doc.AddW(Block::Para, detail + L". Pluto has not verified the signature or the identity of any signer.");
    if (readable && !content) doc.AddW(Block::Para, L"A detached signature needs the original file for verification.");
    doc.info.push_back({L"Signed message", {{L"Signers", std::to_wstring(count)}, {L"Content", detail}, {L"Trust", L"Not checked"}}});
    for (DWORD i = 0; i < count; ++i) {
        if (stop()) return false;
        if (i >= 64) { doc.truncated = true; break; }
        doc.AddW(Block::Sub, L"Signer " + std::to_wstring(i + 1));
        DWORD size = 0;
        if (!CryptMsgGetParam(msg.handle, CMSG_SIGNER_CERT_ID_PARAM, i, nullptr, &size) ||
            size < sizeof(CERT_ID) || size > (256u << 10)) return false;
        std::vector<BYTE> id(size);
        if (!CryptMsgGetParam(msg.handle, CMSG_SIGNER_CERT_ID_PARAM, i, id.data(), &size)) return false;
        auto signer = reinterpret_cast<const CERT_ID*>(id.data());
        Table t;
        t.cols = 2;
        auto cert = msg.store ? CertFindCertificateInStore(msg.store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                           0, CERT_FIND_CERT_ID, signer, nullptr) : nullptr;
        if (cert) {
            t.rows.push_back({L"Name", Simple(cert, false)});
            t.rows.push_back({L"Issued by", Simple(cert, true)});
            t.rows.push_back({L"Valid dates", ShortDate(cert->pCertInfo->NotBefore) + L" – " + ShortDate(cert->pCertInfo->NotAfter)});
            CertFreeCertificateContext(cert);
        } else {
            t.rows.push_back({L"Certificate", L"Not included"});
            if (signer->dwIdChoice == CERT_ID_ISSUER_SERIAL_NUMBER)
                t.rows.push_back({L"Issuer", Name(signer->IssuerSerialNumber.Issuer)});
        }
        if (signer->dwIdChoice == CERT_ID_ISSUER_SERIAL_NUMBER) {
            const auto& serial = signer->IssuerSerialNumber.SerialNumber;
            t.rows.push_back({L"Certificate serial", Hex(serial.pbData, serial.cbData, true)});
        } else if (signer->dwIdChoice == CERT_ID_KEY_IDENTIFIER)
            t.rows.push_back({L"Key identifier", Hex(signer->KeyId.pbData, signer->KeyId.cbData, false)});
        doc.AddTable(std::move(t));
    }
    out = page::FromPlain(std::move(doc));
    return true;
}

} // namespace

bool Read(const std::wstring& path, const std::wstring& ext, page::Page& out, std::wstring& err, const Stop& stop) {
    std::string s;
    bool more = false;
    if (!doc::ReadAll(path, 16u << 20, s, &more)) { err = L"couldn't read the file"; return false; }
    if (s.size() > 2 && uint8_t(s[0]) == 0xFF && uint8_t(s[1]) == 0xFE) s = WideToUtf8(std::wstring(reinterpret_cast<const wchar_t*>(s.data()) + 1, s.size() / 2 - 1));
    if (ext == L"p7s") {
        if (more) { err = L"Signed message exceeds 16 MiB"; return false; }
        if (SignedMessage(s, out, stop)) return true;
        err = L"Cannot read a signed message from this file";
        return false;
    }
    Doc d;
    Reader r(d);
    const bool box = ext == L"pfx" || ext == L"p12";
    bool text = false;
    std::string open;   // public keys, which are for giving away
    if (!box)
        for (size_t p = 0; (p = s.find("-----BEGIN ", p)) != s.npos && !stop();) {
            const size_t e = s.find("-----", p + 11), end = e == s.npos ? s.npos : s.find("-----END ", e);
            if (e == s.npos || e - p > 80) { p += 11; continue; }
            text = true;
            const std::string kind = s.substr(p + 11, e - p - 11);
            const size_t stopAt = end == s.npos ? s.size() : end;
            if (kind.find("PRIVATE KEY") != kind.npos) {   // counted and left alone
                ++r.privates;
                r.locked |= kind.find("ENCRYPTED") != kind.npos || std::string_view(s).substr(e, std::min<size_t>(200, stopAt - e)).find("ENCRYPTED") != std::string_view::npos;
            } else if (kind.find("PUBLIC KEY") != kind.npos) { if (++r.publics <= 50) open += (open.empty() ? "" : "\n") + s.substr(p, std::min<size_t>(stopAt + 14 + kind.size(), s.size()) - p); }
            else if (r.certs < kMost) {
                std::vector<uint8_t> b;
                DWORD n = 0;
                const DWORD len = DWORD(stopAt - e - 5);
                if (len && CryptStringToBinaryA(s.data() + e + 5, len, CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr)) { b.resize(n); if (CryptStringToBinaryA(s.data() + e + 5, len, CRYPT_STRING_BASE64, b.data(), &n, nullptr, nullptr)) r.Add(b.data(), n); }
            }
            p = stopAt == s.size() ? s.size() : stopAt + 9;
        }
    const bool putty = s.compare(0, 21, "PuTTY-User-Key-File-") == 0 || s.compare(0, 20, "PuTTY-User-Key-File-") == 0;
    if (putty) { ++r.privates; r.locked = s.find("Encryption: none") == s.npos; }
    if (!text && !putty && !box) {
        const bool der = s.size() > 4 && uint8_t(s[0]) == 0x30 && uint8_t(s[1]) != 0x30;
        if (!der || !r.Add(reinterpret_cast<const uint8_t*>(s.data()), s.size())) {
            std::vector<uint8_t> b;   // base64 without the lines around it
            DWORD n = 0;
            if (!der && s.size() < (4u << 20) && s.compare(0, 2, "MI") == 0 && CryptStringToBinaryA(s.data(), DWORD(s.size()), CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr)) { b.resize(n); if (!CryptStringToBinaryA(s.data(), DWORD(s.size()), CRYPT_STRING_BASE64, b.data(), &n, nullptr, nullptr)) b.clear(); }
            if (b.empty() || !r.Add(b.data(), b.size())) {
                if (!der && b.empty()) { err = L"not a certificate"; return false; }
                d.AddW(Block::Heading, L"No certificate in this file");
                d.AddW(Block::Para, L"It holds something else in the same form, which may be a private key. Its contents aren't shown.");
            }
        }
    }
    if (box) {
        if (s.empty() || uint8_t(s[0]) != 0x30) { err = L"not a certificate file"; return false; }
        d.AddW(Block::Heading, L"Certificate with its private key");
        d.AddW(Block::Para, L"This file is made to carry a certificate together with its private key, usually locked with a password. Pluto doesn't open it. Keep it to yourself: whoever has the key can act in your name.");
    } else if (r.privates) {
        if (r.seen) d.AddW(Block::Rule, L" ");
        d.AddW(r.seen ? Block::Sub : Block::Heading, r.privates == 1 ? L"Private key" : L"Private keys: " + std::to_wstring(r.privates));
        d.AddW(Block::Para, std::wstring(L"It isn't shown here. ") + (r.locked ? L"It is locked with a password." : L"It isn't marked as locked with a password.") + L" Keep this file to yourself: whoever has the key can act in your name.");
    }
    if (r.publics) { if (r.seen || r.privates) d.AddW(Block::Rule, L" "); d.AddW(r.seen || r.privates ? Block::Sub : Block::Heading, L"Public key"); d.AddW(Block::Para, L"A public key is made to be given away. It holds no name or date."); d.AddW(Block::Para, Utf8ToWide(open.data(), std::min<size_t>(open.size(), 100000))); }
    if (d.blocks.empty()) { err = L"nothing in it that can be read"; return false; }
    d.textOnly = false;
    d.status = box ? L"Certificate with a private key" : r.certs > 1 ? std::to_wstring(r.certs) + L" certificates" : r.certs ? L"Certificate  ·  until " + r.until : r.requests ? L"Certificate request" : r.lists ? L"Certificate list" : r.privates ? L"Private key" : r.publics ? L"Public key" : L"Certificate file";
    if (r.certs && r.privates) d.status += L"  ·  with a private key";
    if (r.certs) d.info.push_back({L"Certificate", {{L"Name", r.first}, {L"Valid until", r.until}, {L"Trust", L"Not checked"}}});
    out = page::FromPlain(std::move(d));
    return true;
}

} // namespace glimpse::fil::cert

namespace glimpse {

void RegisterCertPreviewer() {
    // Above the text view, so a private key isn't shown as text. A Keynote file has the same ending as a key and goes on to its own view.
    PreviewerDesc d{L"files.certificate", kPrioDocument + 1, [](const FileInfo& f) {
                        return !f.isDir && f.size < (64ull << 20) && (ExtIn(f.ext, {L"cer", L"crt", L"der", L"pem", L"p7b", L"p7c", L"p7s", L"crl", L"csr", L"pfx", L"p12", L"ppk"}) ||
                                                                      (f.ext.empty() && ToLower(f.name).starts_with(L"id_")));
                    }, [](IHost& h) { return fil::page::CreateView(h, fil::cert::Read, 860, 760); }};
    d.category = L"Programs & certificates";
    d.exts = L"cer crt der pem p7b p7c p7s crl csr pfx p12 ppk";
    d.about = L"Signed messages list signers without verifying them. Certificates in words: whose, from whom, for which sites and until when, with their fingerprints. A private key is named but never shown, "
              L"and a file that carries one behind a password isn't opened. Nothing is added to Windows, and whether to trust a certificate isn't checked.";
    AddPreviewer(d);
    PreviewerDesc k{L"files.key", 101, [](const FileInfo& f) { return !f.isDir && f.ext == L"key" && f.size < (1ull << 20); }, d.create};
    k.category = d.category;
    k.exts = L"key";
    AddPreviewer(k);
}

} // namespace glimpse
