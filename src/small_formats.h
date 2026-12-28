#pragma once

// Uncompressed picture formats that Remix and our converters have no use for as they are: 8 bit grey, 16 bit colours, 10 and 16
// bits per channel, and the ones without a type. The game draws any of them, so a mod may bring any of them. Each becomes
// plain RGBA8. Formats are DXGI_FORMAT numbers, so that the test needs no Windows headers.

#include <cmath>
#include <cstdint>
#include <cstring>

namespace SmallFormats {

enum : uint32_t {
    kRGBA32F = 2, kRGBA16T = 9, kRGBA16F = 10, kRGBA16 = 11, kRGB10A2T = 23, kRGB10A2 = 24, kRG11B10F = 26, kRGBA8T = 27, kRGBA8 = 28,
    kRG16F = 34, kRG16 = 35, kRG8T = 48, kRG8 = 49, kR16F = 54, kR16 = 56, kR8T = 60, kR8 = 61, kA8 = 65, kB5G6R5 = 85, kB5G5R5A1 = 86,
    kBGRA8 = 87, kBGRA8T = 90, kBGRX8T = 92, kBGRA4 = 115,
};

// Bytes of a pixel, 0 for a format that is not one of these.
constexpr uint32_t PixelBytes(uint32_t format) {
    switch (format) {
    case kRGBA32F:
        return 16;
    case kRGBA16T: case kRGBA16F: case kRGBA16:
        return 8;
    case kRGB10A2T: case kRGB10A2: case kRG11B10F: case kRGBA8T: case kRG16F: case kRG16: case kBGRA8T: case kBGRX8T:
        return 4;
    case kRG8T: case kRG8: case kR16F: case kR16: case kB5G6R5: case kB5G5R5A1: case kBGRA4:
        return 2;
    case kR8T: case kR8: case kA8:
        return 1;
    default:
        return 0;
    }
}

inline float HalfToFloat(uint16_t h) {
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? (m ? 0.0f : 65504.0f) : std::ldexp((float)(m | 1024), e - 25);
    return h & 0x8000 ? -v : v;
}

// `count` pixels of `src` to RGBA8. One channel is grey, as with BC4; two are a normal map without its depth, as with BC5.
inline void ToRgba8(uint32_t format, const uint8_t* src, uint32_t count, uint8_t* dst) {
    const auto unit = [](float v) { return (uint8_t)(v > 0.0f ? (v < 1.0f ? v * 255.0f + 0.5f : 255.0f) : 0.0f); };  // NaN: 0
    const auto depth = [&unit](uint8_t r, uint8_t g) {
        const float x = r / 127.5f - 1.0f, y = g / 127.5f - 1.0f, zz = 1.0f - x * x - y * y;
        return unit((zz > 0.0f ? std::sqrt(zz) : 0.0f) * 0.5f + 0.5f);
    };
    const uint32_t step = PixelBytes(format);
    for (uint32_t i = 0; i < count; ++i, src += step, dst += 4) {
        uint16_t s[4] = {};
        uint32_t u = 0;
        if (step >= 2) std::memcpy(s, src, step < 8 ? step : 8);
        if (step == 4) std::memcpy(&u, src, 4);
        dst[3] = 255;
        switch (format) {
        case kRGBA32F: {
            float f[4];
            std::memcpy(f, src, 16);
            for (int c = 0; c < 4; ++c) dst[c] = unit(f[c]);
            break;
        }
        case kRGBA16T: case kRGBA16:
            for (int c = 0; c < 4; ++c) dst[c] = (uint8_t)(s[c] >> 8);
            break;
        case kRGBA16F:
            for (int c = 0; c < 4; ++c) dst[c] = unit(HalfToFloat(s[c]));
            break;
        case kRGB10A2T: case kRGB10A2:
            for (int c = 0; c < 3; ++c) dst[c] = (uint8_t)((u >> (10 * c) & 1023) >> 2);
            dst[3] = (uint8_t)((u >> 30) * 85);
            break;
        case kRG11B10F:
            dst[0] = unit(HalfToFloat((uint16_t)((u & 2047) << 4)));
            dst[1] = unit(HalfToFloat((uint16_t)((u >> 11 & 2047) << 4)));
            dst[2] = unit(HalfToFloat((uint16_t)((u >> 22) << 5)));
            break;
        case kRGBA8T: case kBGRA8T:
            std::memcpy(dst, src, 4);
            if (format == kBGRA8T) { dst[0] = src[2]; dst[2] = src[0]; }
            break;
        case kBGRX8T:
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0];
            break;
        case kRG16F: case kRG16: case kRG8T: case kRG8:
            for (int c = 0; c < 2; ++c) {
                dst[c] = format == kRG16F ? unit(HalfToFloat(s[c])) : format == kRG16 ? (uint8_t)(s[c] >> 8) : src[c];
            }
            dst[2] = depth(dst[0], dst[1]);
            break;
        case kR16F: case kR16: case kR8T: case kR8:
            dst[0] = dst[1] = dst[2] = format == kR16F ? unit(HalfToFloat(s[0])) : format == kR16 ? (uint8_t)(s[0] >> 8) : src[0];
            break;
        case kA8:
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = src[0];
            break;
        case kB5G6R5:
            dst[0] = (uint8_t)((s[0] >> 11) * 255 / 31);
            dst[1] = (uint8_t)((s[0] >> 5 & 63) * 255 / 63);
            dst[2] = (uint8_t)((s[0] & 31) * 255 / 31);
            break;
        case kB5G5R5A1:
            dst[0] = (uint8_t)((s[0] >> 10 & 31) * 255 / 31);
            dst[1] = (uint8_t)((s[0] >> 5 & 31) * 255 / 31);
            dst[2] = (uint8_t)((s[0] & 31) * 255 / 31);
            dst[3] = s[0] >> 15 ? 255 : 0;
            break;
        case kBGRA4:
            dst[0] = (uint8_t)((s[0] >> 8 & 15) * 17);
            dst[1] = (uint8_t)((s[0] >> 4 & 15) * 17);
            dst[2] = (uint8_t)((s[0] & 15) * 17);
            dst[3] = (uint8_t)((s[0] >> 12) * 17);
            break;
        default:
            dst[0] = dst[1] = dst[2] = 128;
            break;
        }
    }
}

}  // namespace SmallFormats
