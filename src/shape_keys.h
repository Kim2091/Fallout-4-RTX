#pragma once

// [Replacements] ShapeKeys: names for meshes that have no model path
// (docs/modding-replacements.md, "Pieces of merged objects").
//
// A piece of a merged (precombined) shape and engine grass come without the
// model they were made from, so their stable key is made from their content.
// The files Data\FO4Remix\ShapeKeys\*.txt, written by
// tools/shape_keys/make_shape_keys.py and shipped with a replacement mod,
// list the fingerprint of each shape a mod replaces, with its model path name.
// A mesh whose fingerprint and diffuse are listed gets that name, and with it
// the same key as the loose object.
//
// One row per line:
//   fingerprint (16 hex)|diffuse|model path|shape name|shape index|band
// band: 0 = the whole shape or its first distance level, which carries the
// replacement. 1 and 2 = its later distance levels. They are drawn together
// with the first one, so they get names of their own
// (<model path>|<shape name>|<shape index>|band1), which the mod hides.

// The files Data\FO4Remix\SolidShapes\*.txt have the same rows ([Materials]
// SolidShapes). They list shapes that the game marks as cutouts although their
// texture is solid wherever the shape uses it, such as tree trunks. They are
// sent without the alpha test, so rays do not read their texture. The list
// comes with the plugin.

#include <cstdint>
#include <istream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace PlacedShapes { class Table; }

namespace ShapeKeys {
    // The texture path after its last "textures\", in lower case.
    std::string DiffusePart(const std::string& path);

    class Table {
    public:
        // Returns the number of rows read. Each bad line adds one to rejected.
        // The first row wins when a fingerprint and diffuse are listed twice.
        size_t Read(std::istream& in, size_t& rejected);
        // The name listed for this mesh, or null.
        const std::string* Find(uint64_t fingerprint, const char* diffuse) const;
        // Whether any row has this texture, whatever its fingerprint.
        bool Lists(const char* diffuse) const;
        bool empty() const { return m_names.empty(); }
        size_t size() const { return m_names.size(); }

    private:
        std::unordered_map<std::string, std::string> m_names;
        std::unordered_set<std::string> m_pictures;
    };

    // Game thread. The listed name of a mesh, or null. Reads the files on
    // first use.
    const std::string* Find(uint64_t fingerprint, const char* diffuse);
    // Game thread. Whether a mod replaces some shape with this texture. A piece
    // with such a texture and no name was probably missed.
    bool Lists(const char* diffuse);
    // Game thread. False when no file lists anything, so callers can skip the
    // fingerprint.
    bool Any();

    // Game thread. Whether SolidShapes lists this mesh.
    bool Solid(uint64_t fingerprint, const char* diffuse);
    bool AnySolid();

    // Game thread. The shapes to look for in baked meshes, or null when there
    // are none or [Replacements] SplitPlacedShapes is off.
    const PlacedShapes::Table* Placed();
}
