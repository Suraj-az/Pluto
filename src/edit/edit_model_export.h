// Model export inputs. Called from edit_model.cpp inside its private namespace.
// The export review and the actual writers use the same texture slots.
struct ExportTexture {
    std::wstring ext;
    EditFileRevision revision;
    std::shared_ptr<const Texture> replacement;

    static std::wstring FormatOf(const uint8_t* p, size_t n) {
        if (n >= 8 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)) return L".png";
        if (n >= 3 && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff) return L".jpg";
        return {};
    }
    void Inspect(const Texture& texture) {
        if (texture.Missing() || texture.failed) return;
        if (!texture.encoded.empty()) {
            ext = FormatOf(texture.encoded.data(), texture.encoded.size());
        } else if (!texture.path.empty()) {
            revision = ReadEditFileRevision(texture.path);
            if (!revision.Valid() || revision.size > (256ll << 20)) return;
            HANDLE f = CreateFileW(texture.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (f == INVALID_HANDLE_VALUE) return;
            uint8_t header[8]{};
            DWORD n = 0;
            if (ReadFile(f, header, sizeof header, &n, nullptr)) ext = FormatOf(header, n);
            CloseHandle(f);
        }
    }
    bool Read(const Texture& source, std::vector<uint8_t>& bytes, std::wstring& error) const {
        const auto& texture = replacement ? *replacement : source;
        if (!texture.encoded.empty()) bytes = texture.encoded;
        else if (!revision.Matches(ReadEditFileRevision(texture.path)) ||
                 !ReadWholeFile(texture.path, bytes, size_t(256) << 20) ||
                 !revision.Matches(ReadEditFileRevision(texture.path))) {
            error = L"A linked texture changed. Reopen the model before exporting."; return false;
        }
        if (ext.empty() || FormatOf(bytes.data(), bytes.size()) != ext) {
            error = L"The texture format changed."; return false;
        }
        return true;
    }
};
using ExportTextures = std::vector<ExportTexture>;

// A map's place on the surface as glTF stores it: offset, rotation and scale. False for a slanted one, which it can't hold.
struct UvPlace {
    float offset[2] = {0, 0}, scale[2] = {1, 1}, rotation = 0;
    bool Plain() const { return !offset[0] && !offset[1] && !rotation && scale[0] == 1 && scale[1] == 1; }
    static bool Of(const TexRef& r, UvPlace& p) {
        const float* x = r.xf;
        p = {};
        p.offset[0] = x[2]; p.offset[1] = x[5];
        if (!x[1] && !x[3]) { p.scale[0] = x[0]; p.scale[1] = x[4]; return true; }
        p.scale[0] = std::hypot(x[0], x[3]);
        if (p.scale[0] < 1e-9f) return false;
        const float c = x[0] / p.scale[0], s = -x[3] / p.scale[0];
        p.rotation = std::atan2(s, c);
        p.scale[1] = s * x[1] + c * x[4];
        const float slack = 1e-4f * std::max(1.f, std::fabs(p.scale[1]));
        return std::fabs(s * p.scale[1] - x[1]) < slack && std::fabs(c * p.scale[1] - x[4]) < slack;
    }
};
bool OneMetalRoughMap(const Material& m) {
    return !m.specGloss && m.map[kTexRough].tex >= 0 && m.map[kTexRough].tex == m.map[kTexMetal].tex && m.map[kTexRough].channel == 1;
}

// What this model has that the format can't hold. Looks at the materials in use, not at what a format could lose in general.
std::vector<std::wstring> ExportLosses(const Scene& s, const ExportTextures& slots, bool gltf, bool obj, bool ply) {
    std::vector<std::wstring> lost;
    size_t slanted = 0, placed = 0, rough = 0, specular = 0, occlusion = 0, glow = 0, metal = 0, opacity = 0, cut = 0, normals = 0;
    size_t pictures = 0, coloured = 0, unlit = 0;
    std::set<int> masks, green;
    auto has = [&](const TexRef& r) { return r.tex >= 0 && size_t(r.tex) < slots.size() && !slots[r.tex].ext.empty(); };
    for (const Material& m : s.materials) {
        bool anySlant = false, anyPlace = false, anyPicture = false;
        for (int k = 0; k < kTexSlots; ++k) {
            const TexRef& r = m.map[k];
            if (!has(r)) continue;
            anyPicture = true;
            UvPlace p;
            anySlant |= !UvPlace::Of(r, p);
            if (k == kTexBase || k == kTexNormal) anyPlace |= !p.Plain() || r.wrapU || r.wrapV || r.uv;
            if (!s.textures[r.tex].alphaPath.empty() || !s.textures[r.tex].alphaEncoded.empty()) masks.insert(r.tex);
            if (s.textures[r.tex].flipGreen) green.insert(r.tex);
        }
        slanted += anySlant; placed += anyPlace; pictures += anyPicture;
        rough += (has(m.map[kTexRough]) || has(m.map[kTexMetal])) && !(gltf && OneMetalRoughMap(m));
        specular += m.specGloss || has(m.map[kTexSpecular]);
        occlusion += has(m.map[kTexOcclusion]) && !(gltf && m.map[kTexOcclusion].channel == 0);
        glow += has(m.map[kTexEmissive]);
        metal += !m.specGloss && m.metallic > 0 && !has(m.map[kTexMetal]);
        opacity += m.alpha == AlphaMode::Blend;
        cut += m.alpha == AlphaMode::Mask;
        normals += has(m.map[kTexNormal]);
        unlit += m.unlit;
        coloured += std::fabs(m.base[0] - .7f) + std::fabs(m.base[1] - .7f) + std::fabs(m.base[2] - .7f) + std::fabs(m.base[3] - 1.f) > .01f;
    }
    auto add = [&](size_t n, const wchar_t* what) { if (n) lost.push_back(Format(L"%s (%zu material%s)", what, n, n == 1 ? L"" : L"s")); };
    if (gltf || obj) {
        add(rough, gltf ? L"Separate roughness or metal maps" : L"Roughness and metal maps");
        add(specular, L"Specular colours and maps");
        add(occlusion, L"Occlusion maps");
        if (!masks.empty()) lost.push_back(Format(L"Separate opacity pictures (%zu)", masks.size()));
        if (!green.empty()) lost.push_back(Format(L"The direction of DirectX normal maps, which will look inverted (%zu)", green.size()));
    }
    if (gltf) add(slanted, L"Slanted texture placement");
    if (obj) {
        add(placed, L"Texture placement, repeats or second UV set");
        add(glow, L"Glow maps");
        add(metal, L"Metal and roughness values");
        add(cut, L"Cut-out opacity");
        add(unlit, L"Unlit shading");
    }
    if (!gltf && !obj) {
        add(pictures, L"Texture pictures");
        add(coloured + (pictures ? 0 : opacity), L"Material colours");
        if (!ply && !s.uv.empty()) lost.push_back(L"UV coordinates");
        if (!ply && !s.col.empty()) lost.push_back(L"Vertex colours");
    }
    if (!gltf && !s.uv1.empty()) lost.push_back(L"The second UV set");
    return lost;
}

struct ObjFiles {
    std::wstring material;
    std::map<int, std::wstring> images;
    ObjFiles(const Scene& s, const ExportTextures& textures, const std::wstring& path) {
        auto leaf = NameOf(path);
        auto stem = leaf.substr(0, leaf.find_last_of(L'.'));
        material = stem + L".mtl";
        for (const auto& m : s.materials) for (int index : {m.tex(), m.map[kTexNormal].tex}) {
            if (index < 0 || size_t(index) >= textures.size() || textures[index].ext.empty()) continue;
            images.try_emplace(index, stem + Format(L"_tex%d", index) + textures[index].ext);
        }
    }
};

bool WriteObj(const Scene& s, double scale, const std::wstring& path, const ObjFiles& files,
              const ExportTextures& textures, Job& job, std::wstring& err) {
    auto mtl = job.StageCompanion(files.material, err);
    if (mtl.empty()) return false;
    std::map<int, std::wstring> targets;
    for (const auto& [i, name] : files.images) {
        if (job.Cancelled()) return false;
        auto dst = job.StageCompanion(name, err);
        if (dst.empty()) return false;
        targets.emplace(i, std::move(dst));
    }
    for (const auto& [i, dst] : targets) {
        if (job.Cancelled()) return false;
        std::vector<uint8_t> bytes;
        if (!textures[i].Read(s.textures[i], bytes, err)) return false;
        Out image(dst);
        image.Put(bytes.data(), bytes.size());
        image.Flush();
        if (!image.Ok()) { err = L"Could not write " + files.images.at(i); return false; }
    }
    {
        Out m(mtl);
        m.Str("# Pluto Quick Edit\n");
        for (size_t i = 0; i < s.materials.size(); ++i) {
            if (job.Cancelled()) return false;
            const Material& mt = s.materials[i];
            m.Printf("newmtl mat%zu\nKd %.6g %.6g %.6g\nd %.6g\n", i, LinearToSrgb(mt.base[0]), LinearToSrgb(mt.base[1]),
                     LinearToSrgb(mt.base[2]), mt.base[3]);
            if (mt.emissive[0] + mt.emissive[1] + mt.emissive[2] > 0) m.Printf("Ke %.6g %.6g %.6g\n", mt.emissive[0], mt.emissive[1], mt.emissive[2]);
            auto mapLine = [&](int ti, const char* key) {
                auto it = files.images.find(ti);
                if (it != files.images.end()) m.Str(std::string(key) + " " + U8(it->second) + "\n");
            };
            mapLine(mt.tex(), "map_Kd");
            mapLine(mt.map[kTexNormal].tex, "norm");
        }
        m.Flush();
        if (!m.Ok()) { err = L"Could not write the material file."; return false; }
    }
    Out o(path);
    o.Str("# Pluto Quick Edit\nmtllib " + U8(files.material) + "\n");
    size_t nv = s.VertexCount();
    bool hasN = !s.nrm.empty(), hasUv = !s.uv.empty(), hasC = !s.col.empty();
    for (size_t v = 0; v < nv; ++v) {
        if (!(v & 65535) && job.Cancelled()) return false;
        if (hasC) {
            uint32_t c = s.col[v];
            o.Printf("v %.9g %.9g %.9g %.4g %.4g %.4g\n", s.pos[v * 3] * scale, s.pos[v * 3 + 1] * scale, s.pos[v * 3 + 2] * scale,
                     (c & 0xFF) / 255.f, ((c >> 8) & 0xFF) / 255.f, ((c >> 16) & 0xFF) / 255.f);
        } else {
            o.Printf("v %.9g %.9g %.9g\n", s.pos[v * 3] * scale, s.pos[v * 3 + 1] * scale, s.pos[v * 3 + 2] * scale);
        }
    }
    if (hasUv) for (size_t v = 0; v < nv; ++v) o.Printf("vt %.6g %.6g\n", s.uv[v * 2], 1.f - s.uv[v * 2 + 1]);
    if (hasN) for (size_t v = 0; v < nv; ++v) o.Printf("vn %.5g %.5g %.5g\n", s.nrm[v * 4] / 32767.f, s.nrm[v * 4 + 1] / 32767.f, s.nrm[v * 4 + 2] / 32767.f);
    int lastMat = -2;
    ForEachTri(s, [&](uint32_t a, uint32_t b, uint32_t c, int mat) {
        if (mat != lastMat) { if (mat >= 0) o.Printf("usemtl mat%d\n", mat); lastMat = mat; }
        uint32_t t[3] = {a + 1, b + 1, c + 1};
        o.Str("f");
        for (uint32_t k : t) {
            if (hasUv && hasN) o.Printf(" %u/%u/%u", k, k, k);
            else if (hasUv) o.Printf(" %u/%u", k, k);
            else if (hasN) o.Printf(" %u//%u", k, k);
            else o.Printf(" %u", k);
        }
        o.Str("\n");
    });
    o.Flush();
    if (!o.Ok()) err = L"couldn't write the OBJ";
    return o.Ok();
}
