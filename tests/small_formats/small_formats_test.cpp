// Standalone test of src/small_formats.h: unusual uncompressed picture formats become plain RGBA8.
// Runs with ctest (CMakeLists.txt), or: g++ -std=c++17 -Wall -Wextra -Isrc tests/small_formats/small_formats_test.cpp
// Not part of the plugin.

#include "small_formats.h"

#include <cstdio>
#include <initializer_list>
#include <vector>

namespace {

using namespace SmallFormats;

int g_failures = 0;

template <class T>
void Expect(const char* what, uint32_t format, std::initializer_list<T> pixel, int r, int g, int b, int a) {
    std::vector<uint8_t> in(pixel.size() * sizeof(T));
    std::memcpy(in.data(), pixel.begin(), in.size());
    // Twice, to see that the second pixel is found where it is.
    in.insert(in.end(), in.begin(), in.end());
    uint8_t out[8] = {};
    if (in.size() != 2 * PixelBytes(format)) {
        std::printf("FAIL %s: %zu bytes in, %u a pixel\n", what, in.size() / 2, PixelBytes(format));
        ++g_failures;
        return;
    }
    ToRgba8(format, in.data(), 2, out);
    for (int p = 0; p < 2; ++p) {
        const uint8_t* o = out + 4 * p;
        if (o[0] == r && o[1] == g && o[2] == b && o[3] == a) continue;
        std::printf("FAIL %s: got %d %d %d %d, want %d %d %d %d\n", what, o[0], o[1], o[2], o[3], r, g, b, a);
        ++g_failures;
        return;
    }
}

}  // namespace

int main() {
    using u8 = uint8_t;
    using u16 = uint16_t;
    using u32 = uint32_t;
    Expect<u8>("8 bit grey", kR8, { 90 }, 90, 90, 90, 255);
    Expect<u8>("8 bit grey without a type", kR8T, { 7 }, 7, 7, 7, 255);
    Expect<u8>("opacity alone", kA8, { 40 }, 0, 0, 0, 40);
    Expect<u16>("16 bit grey", kR16, { 0x8012 }, 128, 128, 128, 255);
    Expect<u16>("half float grey", kR16F, { 0x3800 }, 128, 128, 128, 255);  // 0.5
    Expect<u8>("a flat normal of two channels", kRG8, { 128, 128 }, 128, 128, 255, 255);
    Expect<u8>("a steep normal of two channels", kRG8, { 255, 128 }, 255, 128, 128, 255);
    Expect<u8>("two channels past the unit circle", kRG8T, { 255, 255 }, 255, 255, 128, 255);
    Expect<u16>("two channels of 16 bits", kRG16, { 0x8000, 0x8000 }, 128, 128, 255, 255);
    Expect<u16>("5 6 5: red", kB5G6R5, { 0xF800 }, 255, 0, 0, 255);
    Expect<u16>("5 6 5: green", kB5G6R5, { 0x07E0 }, 0, 255, 0, 255);
    Expect<u16>("5 6 5: blue", kB5G6R5, { 0x001F }, 0, 0, 255, 255);
    Expect<u16>("5 5 5 1: see-through red", kB5G5R5A1, { 0x7C00 }, 255, 0, 0, 0);
    Expect<u16>("5 5 5 1: solid blue", kB5G5R5A1, { 0x801F }, 0, 0, 255, 255);
    Expect<u16>("4 4 4 4", kBGRA4, { 0x8421 }, 68, 34, 17, 136);
    Expect<u32>("10 10 10 2", kRGB10A2, { 0xC0000000u | 1023u | 512u << 10 }, 255, 128, 0, 255);
    Expect<u32>("11 11 10 float", kRG11B10F, { 0x3C0u | 0x380u << 11 }, 255, 128, 0, 255);  // 1, 0.5, 0
    Expect<u8>("RGBA without a type", kRGBA8T, { 1, 2, 3, 4 }, 1, 2, 3, 4);
    Expect<u8>("BGRA without a type", kBGRA8T, { 1, 2, 3, 4 }, 3, 2, 1, 4);
    Expect<u8>("BGRX without a type", kBGRX8T, { 1, 2, 3, 4 }, 3, 2, 1, 255);
    Expect<u16>("16 bits a channel", kRGBA16, { 0xFFFF, 0x8000, 0, 0x4000 }, 255, 128, 0, 64);
    Expect<u16>("half floats", kRGBA16F, { 0x3C00, 0x3800, 0xBC00, 0x7E00 }, 255, 128, 0, 0);  // 1, 0.5, -1, not a number
    Expect<u16>("half floats past 1", kRGBA16F, { 0x4400, 0x7C00, 0x0001, 0x3C00 }, 255, 255, 0, 255);
    Expect<float>("floats", kRGBA32F, { 1.0f, 0.5f, -3.0f, 9.0f }, 255, 128, 0, 255);
    for (const u32 f : { 0u, 28u, 29u, 71u, 80u, 83u, 87u, 88u, 98u }) {  // handled elsewhere, or no picture format
        if (PixelBytes(f) == 0 || f == kRGBA8) continue;
        std::printf("FAIL format %u is taken here\n", f);
        ++g_failures;
    }
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("small formats: all tests pass\n");
    return 0;
}
