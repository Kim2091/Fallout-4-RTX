#pragma once

// [Replacements] SplitPlacedShapes: baked (precombined) meshes whose vertices
// are already placed (docs/modding-replacements.md, "Pieces of merged objects").
//
// Many baked objects are one plain mesh that holds several plants, each already
// turned and moved to its place. The fingerprint of ShapeKeys covers positions,
// so it finds none of them. What baking leaves alone is the number and order of
// a shape's vertices and their texture coordinates: a shape is found by those,
// and its placement follows from where its vertices ended up.
//
// The files Data\FO4Remix\PlacedShapes\*.txt are written with the ShapeKeys
// lists by tools/shape_keys/make_shape_keys.py. One row per line:
//   vertices|start (16 hex)|all (16 hex)|diffuse|model path|shape name|shape index|vertex,x,y,z;vertex,x,y,z;...
// start and all are hashes of the texture coordinates of the first kStart
// vertices and of every vertex. The last field has some vertices' positions.

#include <array>
#include <cstdint>
#include <istream>
#include <string>
#include <unordered_map>
#include <vector>

namespace PlacedShapes {
    constexpr uint32_t kStart = 6;

    // One shape found in a baked mesh. A vertex p of the shape was baked as
    // scale * (turn * p) + shift, with turn row by row.
    struct Part {
        std::string name;
        uint32_t firstVertex = 0, vertexCount = 0;
        float turn[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        float shift[3] = {};
        float scale = 1.0f;
    };

    // How the vertices of a mesh lie in memory.
    struct Vertices {
        const float* position = nullptr;
        const float* uv = nullptr;
        size_t stride = 0;  // bytes from one vertex to the next, for both
        size_t count = 0;
    };

    uint64_t HashUvs(const Vertices& v, size_t first, size_t count);

    class Table {
    public:
        // Returns the number of rows read. Each bad line adds one to rejected.
        size_t Read(std::istream& in, size_t& rejected);
        bool empty() const { return m_rows == 0; }
        // The listed shapes in a mesh with this diffuse, in vertex order. They do not overlap.
        std::vector<Part> Split(const Vertices& v, const char* diffuse) const;

    private:
        struct Row {
            std::string name;
            uint32_t vertices = 0;
            uint64_t all = 0;
            std::vector<uint32_t> index;
            std::vector<std::array<float, 3>> position;
        };
        std::unordered_map<std::string, std::unordered_map<uint64_t, std::vector<Row>>> m_pictures;
        size_t m_rows = 0;
    };

    // Puts the vertices and normals of a part back into the shape's own space.
    void Unplace(const Part& part, float position[3], float normal[3]);
}
