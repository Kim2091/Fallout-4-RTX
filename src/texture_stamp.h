#pragma once

// Which file a texture's pixels came from, as one number for the key of the
// converted textures on disk (bs_extraction.cpp, DiskCacheKeyFold). A name, a
// size and a format do not say that: two texture mods often have all three in
// common. The number changes when the player installs, removes, updates or
// reorders what the texture is read from:
//   - a loose file counts with its size and its date;
//   - a texture inside an archive with the names, sizes and dates of all
//     archives, in the order of their plugins (light plugins after the full
//     ones). Which archive a file lies in is not looked up: after a change of
//     archives all textures from archives are converted once more.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace TextureStamp {

struct Archive {
    std::string name;    // file name in any case, with ".ba2"
    uint64_t    size = 0;
    uint64_t    time = 0;  // last write
};

inline uint64_t Fold(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= h >> 31;
    return h * 0xBF58476D1CE4E5B9ull;
}

inline char Lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

inline std::string LowerStem(const std::string& file) {
    const size_t dot = file.rfind('.');
    std::string s = file.substr(0, dot);
    for (char& c : s) c = Lower(c);
    return s;
}

inline uint64_t OfText(uint64_t h, const std::string& s) {
    for (char c : s) h = (h ^ (uint8_t)Lower(c)) * 0x100000001B3ull;
    return Fold(h, s.size());
}

inline uint64_t OfFile(uint64_t size, uint64_t time) { return Fold(Fold(0x100Full, size), time); }

// Where an archive stands: 0 for one that belongs to no plugin (those of the
// game's ini), else 1 + the place of its plugin. The game opens "<plugin> - Main.ba2"
// and "<plugin> - Textures.ba2".
inline size_t RankOf(const std::string& archive, const std::vector<std::string>& plugins) {
    const std::string stem = LowerStem(archive);
    for (size_t i = plugins.size(); i-- > 0;) {
        const std::string p = LowerStem(plugins[i]);
        if (stem == p + " - main" || stem == p + " - textures") return i + 1;
    }
    return 0;
}

// All archives at once. `plugins`: file names in load order. Neither the order
// of `archives` nor plugins without an archive change the number.
inline uint64_t OfArchives(const std::vector<Archive>& archives, const std::vector<std::string>& plugins) {
    struct Row { size_t rank; std::string stem; const Archive* a; };
    std::vector<Row> rows;
    rows.reserve(archives.size());
    for (const Archive& a : archives) rows.push_back({ RankOf(a.name, plugins), LowerStem(a.name), &a });
    std::sort(rows.begin(), rows.end(), [](const Row& l, const Row& r) {
        return l.rank != r.rank ? l.rank < r.rank : l.stem < r.stem;
    });
    uint64_t h = 0xA6C417E5ull;
    for (const Row& r : rows) h = Fold(Fold(OfText(h, r.stem), r.a->size), r.a->time);
    return h;
}

// The number for the texture `name` as the game names it. Game thread.
uint64_t Of(const char* name);

}  // namespace TextureStamp
