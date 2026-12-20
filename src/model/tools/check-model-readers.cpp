// Two valid reference cubes, linked with the same objects used by Pluto.
#include "model/model_draco.h"
#include "ufbx/ufbx.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

static std::vector<uint8_t> Read(const char* file) {
    std::ifstream f(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

int main() {
    auto bytes = Read("cube_ascii.fbx");
    if (bytes.empty()) return 1;
    ufbx_error error{};
    ufbx_load_opts opts{};
    ufbx_scene* scene = ufbx_load_memory(bytes.data(), bytes.size(), &opts, &error);
    if (!scene) return 1;
    bool cube = scene->meshes.count == 1 && scene->meshes[0]->num_faces == 6 &&
                scene->meshes[0]->num_triangles == 12 && scene->meshes[0]->num_vertices == 8;
    ufbx_free_scene(scene);
    if (!cube) return 2;
    puts("PASS ufbx cube, six quads and twelve triangles");
    bytes = Read("cube.drc");
    if (bytes.empty()) return 3;
    auto mesh = glimpse::model::DracoMesh::Decode(bytes.data(), bytes.size());
    if (!mesh || mesh->Faces() != 12 || mesh->Points() < 8 || mesh->Points() > 36) return 3;
    std::vector<uint32_t> indices(mesh->Faces() * 3);
    mesh->Indices(indices.data());
    if (*std::max_element(indices.begin(), indices.end()) >= mesh->Points()) return 4;
    std::vector<float> positions(mesh->Points() * 3);
    if (!mesh->Attribute(0, 3, 6, reinterpret_cast<uint8_t*>(positions.data()))) return 5;
    auto bounds = std::minmax_element(positions.begin(), positions.end());
    if (!(*bounds.first < *bounds.second)) return 6;
    puts("PASS Draco cube topology, indices and position attribute");
    return 0;
}
