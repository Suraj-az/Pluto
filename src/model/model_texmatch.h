// Pluto "model" module - textures connected by their names ("Wood_BaseColor.png" -> material "M_Wood"). See model_texmatch.cpp.
#pragma once
#include "model/model_common.h"
#include <string>
#include <vector>

namespace glimpse::model {

enum class TexRole { None, Base, Normal, NormalDx, Rough, Gloss, Metal, Ao, Emissive, Opacity, Orm, Rma, Mra, MaskMap, A };   // A: "_A", colour or opacity

// What a file name says: "T_Old_Wood_BaseColor_4K.png" -> key "oldwood", role Base.
struct TexName { std::wstring key; TexRole role = TexRole::None; std::vector<std::wstring> words; };
TexName ParseTexName(const std::wstring& fileName);
std::wstring MaterialKey(const std::wstring& name);   // "M_Old_Wood.001" -> "oldwood"

struct TexMatchResult { int textures = 0, materials = 0; };
// Fills the empty texture slots of the materials from these image files. certain: only unmistakable matches (a folder with
// many unrelated pictures); otherwise a single texture set goes to every material that has none.
TexMatchResult MatchTextures(Scene& s, const std::wstring& modelPath, const std::vector<std::wstring>& images, bool certain);

// For FBX / OBJ / glTF after loading: looks beside the model and in the folder the user chose earlier.
TexMatchResult ConnectTextures(Scene& s, const std::wstring& modelPath, const LoadCtx& ctx);
int UntexturedMaterials(const Scene& s);              // used materials without a colour picture

std::wstring DropCopyNumber(const std::wstring& name);   // "a.jpg.003" -> "a.jpg" (how Blender unpacks same-named images)
bool IsImageFile(const std::wstring& path);
void ListImages(const std::wstring& dir, int depth, size_t max, double ms, std::vector<std::wstring>& out);

} // namespace glimpse::model
