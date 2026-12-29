// Pixel-format arithmetic shared by the rasterizer and the packages that
// prepare data for it: RGB565 pack, unpack and quantisation, exact /255, and
// the ordered-dither threshold matrix.
//
// RGB565 expands to 8 bits by shift, without bit replication: 0x1F -> 0xF8.
// The engine does this everywhere a 565 value meets 8-bit maths (blending,
// tinting, chroma keys), so a key quantised with QuantizeRGB565 compares
// equal to a pixel unpacked with UnpackRGB565.
#pragma once

#include <cstdint>
#include <cstring>
#include <deki/Engine.h>  // Deki::ColorFormat

namespace DekiPixel
{

/// x / 255 for x in [0, 65535], exact. Do not replace it with
/// (x + 128) >> 8: that gives 254 for 255 * 255, so repeated tints and blends
/// drift darker.
inline constexpr uint8_t Div255(uint32_t x)
{
    return static_cast<uint8_t>((x + 1 + (x >> 8)) >> 8);
}

inline constexpr uint16_t PackRGB565(uint8_t r, uint8_t g, uint8_t b)
{
    return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

inline void UnpackRGB565(uint16_t v, uint8_t& r, uint8_t& g, uint8_t& b)
{
    r = static_cast<uint8_t>((v >> 11) << 3);
    g = static_cast<uint8_t>(((v >> 5) & 0x3F) << 2);
    b = static_cast<uint8_t>((v & 0x1F) << 3);
}

/// Drops the bits RGB565 cannot hold, so an 8-bit colour compares equal to the
/// same colour after a round trip through PackRGB565/UnpackRGB565.
inline void QuantizeRGB565(uint8_t& r, uint8_t& g, uint8_t& b)
{
    r = static_cast<uint8_t>((r >> 3) << 3);
    g = static_cast<uint8_t>((g >> 2) << 2);
    b = static_cast<uint8_t>((b >> 3) << 3);
}

/// Standard src-over alpha union for coverage targets (RGB565A8):
/// out.a = src.a + dst.a * (255 - src.a) / 255. On a freshly cleared target
/// (dst.a == 0) this is src.a, as code that checks coverage expects.
inline uint8_t AlphaUnion(uint8_t srcA, uint8_t dstA)
{
    if (srcA == 255)
    {
        return 255;
    }
    if (dstA == 0)
    {
        return srcA;
    }
    return static_cast<uint8_t>(srcA + Div255(static_cast<uint32_t>(dstA) * (255u - srcA)));
}

/// 8x8 Bayer threshold matrix scaled to 0..255 (the recursive definition,
/// mapped to (m + 1) * 256 / 64 - 1). Ordered dithering writes a pixel opaque
/// when its alpha exceeds the threshold at (x & 7, y & 7).
/// https://en.wikipedia.org/wiki/Ordered_dithering
inline constexpr uint8_t kBayer8x8[64] = {
    0,   128, 32,  160, 8,   136, 40,  168, 192, 64,  224, 96,  200, 72,  232, 104, 48,  176, 16,  144, 56,  184,
    24,  152, 240, 112, 208, 80,  248, 120, 216, 88,  12,  140, 44,  172, 4,   132, 36,  164, 204, 76,  236, 108,
    196, 68,  228, 100, 60,  188, 28,  156, 52,  180, 20,  148, 252, 124, 220, 92,  244, 116, 212, 84,
};

inline uint8_t BayerThreshold(int32_t px, int32_t py)
{
    return kBayer8x8[((py & 7) << 3) | (px & 7)];
}

// ---------------------------------------------------------------------------
// 16-bit loads and stores at any address, in the CPU's byte order. An RGB565
// pixel in an RGB565A8 image (3 bytes each) is at an odd address every other
// pixel.
//
// The ESP32's Xtensa cores load and store unaligned 16- and 32-bit values in
// hardware (XCHAL_UNALIGNED_LOAD_HW and _STORE_HW in ESP-IDF's core-isa.h).
// GCC's Xtensa backend still assumes they fault, so a memcpy there becomes
// byte loads or, in the blitter, a call to memcpy per pixel, and two byte
// loads, a shift and an or are four instructions for what the core does in
// one. So on Xtensa the access is direct (may_alias, since the buffer is
// bytes). Elsewhere memcpy, which compilers make one load wherever the target
// allows it.
// ---------------------------------------------------------------------------

#if defined(__XTENSA__)
using UnalignedU16 __attribute__((may_alias)) = uint16_t;
#endif

inline uint16_t LoadU16(const uint8_t* p)
{
#if defined(__XTENSA__)
    return *reinterpret_cast<const UnalignedU16*>(p);
#else
    uint16_t v;
    std::memcpy(&v, p, sizeof v);
    return v;
#endif
}

inline void StoreU16(uint8_t* p, uint16_t v)
{
#if defined(__XTENSA__)
    *reinterpret_cast<UnalignedU16*>(p) = v;
#else
    std::memcpy(p, &v, sizeof v);
#endif
}

// ---------------------------------------------------------------------------
// RGB565 in memory. Pixels are stored in Deki::kRGB565BigEndian's byte order:
// low byte first, or high byte first on a board that defines
// DEKI_RGB565_BIG_ENDIAN, the order its SPI panel takes. Anything that reads
// or writes a 565 value's bits goes through these; a copy of whole pixels
// between two buffers needs nothing, since both are in the same order.
//
// ToMemory565 turns a value (red in the top bits, as PackRGB565 makes it) into
// the bits as stored, FromMemory565 back. A constant, a key or a lookup table
// can be converted once and compared or combined with stored pixels directly:
// the swap distributes over | and &, and keeps == and !=.
// ---------------------------------------------------------------------------

inline constexpr uint16_t ToMemory565(uint16_t v)
{
    if constexpr (Deki::kRGB565BigEndian)
    {
        return static_cast<uint16_t>((v >> 8) | (v << 8));
    }
    else
    {
        return v;
    }
}

inline constexpr uint16_t FromMemory565(uint16_t v)
{
    return ToMemory565(v);  // a byte swap is its own inverse
}

inline uint16_t Load565(const uint8_t* p)
{
    return FromMemory565(LoadU16(p));
}

inline void Store565(uint8_t* p, uint16_t v)
{
    StoreU16(p, ToMemory565(v));
}

/// Converts `pixels` RGB565 values, `stride` bytes apart, from the order files
/// keep them in (low byte first) to the order they are drawn from. Loaders call
/// it once per image; it does nothing unless the board is big-endian.
inline void FileToMemory565([[maybe_unused]] uint8_t* data, [[maybe_unused]] size_t pixels,
                            [[maybe_unused]] size_t stride)
{
    if constexpr (Deki::kRGB565BigEndian)
    {
        for (size_t i = 0; i < pixels; ++i, data += stride)
        {
            const uint8_t lo = data[0];
            data[0] = data[1];
            data[1] = lo;
        }
    }
    else
    {
    }
}

// ---------------------------------------------------------------------------
// Per-format pixel access, shared by the 2D blitter (QuadBlit) and deki-3d's
// rasteriser so both read and write every format the same way. Templates, so
// each format compiles to its own tight loop.
// ---------------------------------------------------------------------------

// Source layouts. RGB565A8 is any isRGB565 source with 3 or more bytes per
// pixel, whether or not it declares alpha (hasAlpha decides whether byte 2 is
// read). RGBA8888 is the 4-byte non-565 layout, RGB888 3 bytes, and ALPHA8 a
// coverage-only byte (a font or icon atlas drawn as a sprite: its colour is
// the tint, white when untinted). INDEX8 is a byte that is one of
// Source::palette's colours; it needs the palette, so ReadSrcPixel, which has
// only the pixel, does not read it.
enum class SrcKind
{
    RGB565,
    RGB565A8,
    RGBA8888,
    RGB888,
    ALPHA8,
    INDEX8
};

template <SrcKind SK>
inline void ReadSrcPixel(const uint8_t* p, [[maybe_unused]] bool hasAlpha, uint8_t& r, uint8_t& g, uint8_t& b,
                         uint8_t& a)
{
    static_assert(SK != SrcKind::INDEX8, "read through the source's palette");
    if constexpr (SK == SrcKind::RGB565 || SK == SrcKind::RGB565A8)
    {
        UnpackRGB565(Load565(p), r, g, b);
        if constexpr (SK == SrcKind::RGB565A8)
        {
            a = hasAlpha ? p[2] : 255;
        }
        else
        {
            a = 255;
        }
    }
    else if constexpr (SK == SrcKind::RGBA8888)
    {
        r = p[0];
        g = p[1];
        b = p[2];
        a = p[3];
    }
    else if constexpr (SK == SrcKind::RGB888)
    {
        r = p[0];
        g = p[1];
        b = p[2];
        a = 255;
    }
    else
    {
        r = g = b = 255;
        a = p[0];
    }
}

// Destination read: colour plus coverage alpha (255 for formats without one).
template <Deki::ColorFormat F>
inline void ReadDstPixel(const uint8_t* target, size_t idx, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a)
{
    if constexpr (F == Deki::ColorFormat::RGB565)
    {
        UnpackRGB565(FromMemory565(reinterpret_cast<const uint16_t*>(target)[idx]), r, g, b);
        a = 255;
    }
    else if constexpr (F == Deki::ColorFormat::RGB888)
    {
        r = target[idx * 3];
        g = target[idx * 3 + 1];
        b = target[idx * 3 + 2];
        a = 255;
    }
    else if constexpr (F == Deki::ColorFormat::ARGB8888)
    {
        const uint32_t v = reinterpret_cast<const uint32_t*>(target)[idx];
        r = (v >> 16) & 0xFF;
        g = (v >> 8) & 0xFF;
        b = v & 0xFF;
        a = 255;
    }
    else  // RGB565A8: [565, alpha]
    {
        UnpackRGB565(Load565(target + idx * 3), r, g, b);
        a = target[idx * 3 + 2];
    }
}

// Destination write, with the coverage alpha for formats that keep one.
template <Deki::ColorFormat F>
inline void WriteDstPixel(uint8_t* target, size_t idx, uint8_t r, uint8_t g, uint8_t b, [[maybe_unused]] uint8_t a)
{
    if constexpr (F == Deki::ColorFormat::RGB565)
    {
        reinterpret_cast<uint16_t*>(target)[idx] = ToMemory565(PackRGB565(r, g, b));
    }
    else if constexpr (F == Deki::ColorFormat::RGB888)
    {
        target[idx * 3] = r;
        target[idx * 3 + 1] = g;
        target[idx * 3 + 2] = b;
    }
    else if constexpr (F == Deki::ColorFormat::ARGB8888)
    {
        reinterpret_cast<uint32_t*>(target)[idx] =
            (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
    }
    else
    {
        Store565(target + idx * 3, PackRGB565(r, g, b));
        target[idx * 3 + 2] = a;
    }
}

}  // namespace DekiPixel
