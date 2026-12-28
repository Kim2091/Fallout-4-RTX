#pragma once

// Reads game data files the engine never loaded: loose files under Data and
// entries of the game's BA2 archives (GNRL and DX10). Loose files win over
// archives. Between archives, the one whose plugin loads later wins
// (plugins.txt order; archives that match no plugin rank lowest).
//
// The archive index holds one 64-bit name hash and a record offset per
// archive entry. It is built once, on the first call that needs it, by
// whichever thread makes that call (HeightMaps builds it on its worker).
// Every function here is thread-safe.

#include <dxgiformat.h>
#include <cstdint>
#include <string>
#include <vector>

namespace GameFiles {
    // A Data-relative path: lowercase, backslashes, no leading "data\", and
    // starting with `root` ("textures\\", "materials\\"). Empty for an empty
    // or unusable input.
    std::string NormalizePath(const char* path, const char* root);

    // The bytes of a loose file or a GNRL archive entry. `from` names where
    // they came from ("loose" or the archive's file name).
    bool ReadFile(const std::string& relPath, std::vector<uint8_t>& out, std::string* from);

    // Whether `from` is an archive of the original game or one of its DLCs, and
    // not a loose file or an archive of a mod.
    bool FromTheGame(const std::string& from);

    struct Texture {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mipLevels = 0;
        std::vector<uint8_t> pixels;  // mip 0, mip 1, ... tightly packed
    };

    // A 2D texture from a loose DDS file, a DX10 archive entry, or a DDS file
    // in a GNRL archive. Cube maps, arrays and volumes are refused. `why`
    // says why a texture that exists was refused.
    bool ReadTexture(const std::string& relPath, Texture& out, std::string* from, std::string* why);

    // Bytes of a full mip chain of `format`, 0 for a format this file does
    // not read.
    uint64_t ChainBytes(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips);

    // Archive index state for the log: archives and entries indexed.
    void IndexStats(uint32_t* archives, uint64_t* entries);
}
