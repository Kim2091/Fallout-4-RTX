// Standalone test of src/texture_stamp.h: when the number that names a texture's file changes, and when not.
// Runs with ctest (CMakeLists.txt), or: g++ -std=c++17 -Wall -Wextra -Isrc tests/texture_stamp/texture_stamp_test.cpp
// Not part of the plugin.

#include "texture_stamp.h"

#include <cstdio>

namespace {

using namespace TextureStamp;

int g_failures = 0;

void Check(const char* what, bool ok) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

void TestFile() {
    Check("same file, same number", OfFile(1000, 77) == OfFile(1000, 77));
    Check("another date", OfFile(1000, 77) != OfFile(1000, 78));
    Check("another size", OfFile(1000, 77) != OfFile(1001, 77));
    Check("size and date do not swap", OfFile(1000, 77) != OfFile(77, 1000));
}

void TestRank() {
    const std::vector<std::string> plugins = { "Fallout4.esm", "Big Pack.esp", "Other.esl" };
    Check("the ini's archives come first", RankOf("Fallout4 - Textures1.ba2", plugins) == 0);
    Check("plugin - Main.ba2", RankOf("BIG PACK - MAIN.ba2", plugins) == 2);
    Check("plugin - Textures.ba2", RankOf("Big Pack - Textures.ba2", plugins) == 2);
    Check("a name that only begins alike", RankOf("Big Pack 2.ba2", plugins) == 0);
    Check("light plugin", RankOf("other - main.BA2", plugins) == 3);
}

void TestArchives() {
    const Archive game = { "Fallout4 - Textures1.ba2", 5000, 1 };
    const Archive a = { "PackA - Main.ba2", 100, 10 };
    const Archive b = { "PackB - Textures.ba2", 200, 20 };
    const std::vector<std::string> ab = { "Fallout4.esm", "PackA.esp", "PackB.esp" };
    const std::vector<std::string> ba = { "Fallout4.esm", "PackB.esp", "PackA.esp" };
    const uint64_t h = OfArchives({ game, a, b }, ab);

    Check("the order on disk does not count", h == OfArchives({ b, game, a }, ab));
    Check("the case of a name does not count", h == OfArchives({ game, { "packa - main.BA2", 100, 10 }, b }, ab));
    Check("the load order counts", h != OfArchives({ game, a, b }, ba));
    Check("a plugin without an archive does not count",
          h == OfArchives({ game, a, b }, { "Fallout4.esm", "Quest.esp", "PackA.esp", "PackB.esp" }));
    Check("an archive less", h != OfArchives({ game, a }, ab));
    Check("an update", h != OfArchives({ game, a, { "PackB - Textures.ba2", 200, 21 } }, ab));
    Check("another size", h != OfArchives({ game, a, { "PackB - Textures.ba2", 201, 20 } }, ab));
    Check("no archives", OfArchives({}, ab) == OfArchives({}, ba));
}

}  // namespace

int main() {
    TestFile();
    TestRank();
    TestArchives();
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("texture stamp: all tests pass\n");
    return 0;
}
