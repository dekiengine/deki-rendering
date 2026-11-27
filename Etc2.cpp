#include "Etc2.h"

#include <algorithm>
#include <cstring>

namespace DekiRendering
{

namespace
{

// The ETC1 modifier tables: the small and the large step of each.
constexpr int kModifiers[8][2] = { { 2, 8 },   { 5, 17 },  { 9, 29 },   { 13, 42 },
                                   { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };

// T and H modes: the distance between their colours.
constexpr int kDistances[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

// EAC: the steps of each table, times the block's multiplier.
constexpr int kAlphaModifiers[16][8] = {
    { -3, -6, -9, -15, 2, 5, 8, 14 }, { -3, -7, -10, -13, 2, 6, 9, 12 }, { -2, -5, -8, -13, 1, 4, 7, 12 },
    { -2, -4, -6, -13, 1, 3, 5, 12 }, { -3, -6, -8, -12, 2, 5, 7, 11 },  { -3, -7, -9, -11, 2, 6, 8, 10 },
    { -4, -7, -8, -11, 3, 6, 7, 10 }, { -3, -5, -8, -11, 2, 4, 7, 10 },  { -2, -6, -8, -10, 1, 5, 7, 9 },
    { -2, -5, -8, -10, 1, 4, 7, 9 },  { -2, -4, -8, -10, 1, 3, 7, 9 },   { -2, -5, -7, -10, 1, 4, 6, 9 },
    { -3, -4, -7, -10, 2, 3, 6, 9 },  { -1, -2, -3, -10, 0, 1, 2, 9 },   { -4, -6, -8, -9, 3, 5, 7, 8 },
    { -3, -5, -7, -9, 2, 4, 6, 8 },
};

uint64_t ReadBigEndian(const uint8_t* bytes)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
    {
        value = (value << 8) | bytes[i];
    }
    return value;
}

int Bits(uint64_t block, int lowest, int count)
{
    return static_cast<int>((block >> lowest) & ((1u << count) - 1));
}

uint8_t Clamp255(int value)
{
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

int Expand4(int v)
{
    return (v << 4) | v;
}

int Expand5(int v)
{
    return (v << 3) | (v >> 2);
}

int Expand6(int v)
{
    return (v << 2) | (v >> 4);
}

int Expand7(int v)
{
    return (v << 1) | (v >> 6);
}

// A 3-bit two's complement number.
int Signed3(int v)
{
    return v >= 4 ? v - 8 : v;
}

// Pixel (x, y)'s two index bits: the pixels are numbered down each column.
int PixelIndex(uint64_t block, int x, int y)
{
    const int i = x * 4 + y;
    return static_cast<int>(((block >> (i + 16)) & 1) << 1 | ((block >> i) & 1));
}

struct Rgb
{
    int r;
    int g;
    int b;
};

void Put(uint8_t* rgba, int x, int y, Rgb c)
{
    uint8_t* p = rgba + (y * 4 + x) * 4;
    p[0] = Clamp255(c.r);
    p[1] = Clamp255(c.g);
    p[2] = Clamp255(c.b);
}

// Two colours and the step between them: T mode lays one colour and three
// round the other, H mode two round each.
void DecodePaintColours(uint64_t block, const Rgb (&paint)[4], uint8_t* rgba)
{
    for (int x = 0; x < 4; ++x)
    {
        for (int y = 0; y < 4; ++y)
        {
            Put(rgba, x, y, paint[PixelIndex(block, x, y)]);
        }
    }
}

void DecodeT(uint64_t block, uint8_t* rgba)
{
    const Rgb c1{ Expand4((Bits(block, 59, 2) << 2) | Bits(block, 56, 2)), Expand4(Bits(block, 52, 4)),
                  Expand4(Bits(block, 48, 4)) };
    const Rgb c2{ Expand4(Bits(block, 44, 4)), Expand4(Bits(block, 40, 4)), Expand4(Bits(block, 36, 4)) };
    const int d = kDistances[(Bits(block, 34, 2) << 1) | Bits(block, 32, 1)];
    const Rgb paint[4] = { c1, { c2.r + d, c2.g + d, c2.b + d }, c2, { c2.r - d, c2.g - d, c2.b - d } };
    DecodePaintColours(block, paint, rgba);
}

void DecodeH(uint64_t block, uint8_t* rgba)
{
    const int r1 = Bits(block, 59, 4);
    const int g1 = (Bits(block, 56, 3) << 1) | Bits(block, 52, 1);
    const int b1 = (Bits(block, 51, 1) << 3) | Bits(block, 47, 3);
    const int r2 = Bits(block, 43, 4);
    const int g2 = Bits(block, 39, 4);
    const int b2 = Bits(block, 35, 4);
    // The distance's lowest bit is which colour is the larger, read as a
    // 12-bit number.
    const int order = ((r1 << 8) | (g1 << 4) | b1) >= ((r2 << 8) | (g2 << 4) | b2) ? 1 : 0;
    const int d = kDistances[(Bits(block, 34, 1) << 2) | (Bits(block, 32, 1) << 1) | order];
    const Rgb c1{ Expand4(r1), Expand4(g1), Expand4(b1) };
    const Rgb c2{ Expand4(r2), Expand4(g2), Expand4(b2) };
    const Rgb paint[4] = { { c1.r + d, c1.g + d, c1.b + d },
                           { c1.r - d, c1.g - d, c1.b - d },
                           { c2.r + d, c2.g + d, c2.b + d },
                           { c2.r - d, c2.g - d, c2.b - d } };
    DecodePaintColours(block, paint, rgba);
}

void DecodePlanar(uint64_t block, uint8_t* rgba)
{
    const Rgb o{ Expand6(Bits(block, 57, 6)), Expand7((Bits(block, 56, 1) << 6) | Bits(block, 49, 6)),
                 Expand6((Bits(block, 48, 1) << 5) | (Bits(block, 43, 2) << 3) | Bits(block, 39, 3)) };
    const Rgb h{ Expand6((Bits(block, 34, 5) << 1) | Bits(block, 32, 1)), Expand7(Bits(block, 25, 7)),
                 Expand6(Bits(block, 19, 6)) };
    const Rgb v{ Expand6(Bits(block, 13, 6)), Expand7(Bits(block, 6, 7)), Expand6(Bits(block, 0, 6)) };
    for (int x = 0; x < 4; ++x)
    {
        for (int y = 0; y < 4; ++y)
        {
            Put(rgba, x, y,
                { (x * (h.r - o.r) + y * (v.r - o.r) + 4 * o.r + 2) >> 2,
                  (x * (h.g - o.g) + y * (v.g - o.g) + 4 * o.g + 2) >> 2,
                  (x * (h.b - o.b) + y * (v.b - o.b) + 4 * o.b + 2) >> 2 });
        }
    }
}

// The colour half of a block, into the RGB of `rgba`.
void DecodeColour(const uint8_t* bytes, uint8_t* rgba)
{
    const uint64_t block = ReadBigEndian(bytes);
    const bool differential = Bits(block, 33, 1) != 0;
    const bool flip = Bits(block, 32, 1) != 0;
    Rgb base[2];
    if (!differential)
    {
        base[0] = { Expand4(Bits(block, 60, 4)), Expand4(Bits(block, 52, 4)), Expand4(Bits(block, 44, 4)) };
        base[1] = { Expand4(Bits(block, 56, 4)), Expand4(Bits(block, 48, 4)), Expand4(Bits(block, 40, 4)) };
    }
    else
    {
        const int r = Bits(block, 59, 5);
        const int g = Bits(block, 51, 5);
        const int b = Bits(block, 43, 5);
        const int r2 = r + Signed3(Bits(block, 56, 3));
        const int g2 = g + Signed3(Bits(block, 48, 3));
        const int b2 = b + Signed3(Bits(block, 40, 3));
        // A second colour out of range is how ETC2 marks its own modes.
        if (r2 < 0 || r2 > 31)
        {
            DecodeT(block, rgba);
            return;
        }
        if (g2 < 0 || g2 > 31)
        {
            DecodeH(block, rgba);
            return;
        }
        if (b2 < 0 || b2 > 31)
        {
            DecodePlanar(block, rgba);
            return;
        }
        base[0] = { Expand5(r), Expand5(g), Expand5(b) };
        base[1] = { Expand5(r2), Expand5(g2), Expand5(b2) };
    }
    const int table[2] = { Bits(block, 37, 3), Bits(block, 34, 3) };
    for (int x = 0; x < 4; ++x)
    {
        for (int y = 0; y < 4; ++y)
        {
            const int half = flip ? (y < 2 ? 0 : 1) : (x < 2 ? 0 : 1);
            const int index = PixelIndex(block, x, y);
            const int step = kModifiers[table[half]][index & 1];
            const int modifier = (index & 2) ? -step : step;
            const Rgb& c = base[half];
            Put(rgba, x, y, { c.r + modifier, c.g + modifier, c.b + modifier });
        }
    }
}

// The EAC alpha half of an RGBA block, into the A of `rgba`.
void DecodeAlpha(const uint8_t* bytes, uint8_t* rgba)
{
    const uint64_t block = ReadBigEndian(bytes);
    const int base = Bits(block, 56, 8);
    const int multiplier = Bits(block, 52, 4);
    const int* table = kAlphaModifiers[Bits(block, 48, 4)];
    for (int x = 0; x < 4; ++x)
    {
        for (int y = 0; y < 4; ++y)
        {
            const int i = x * 4 + y;
            const int index = Bits(block, 45 - 3 * i, 3);
            rgba[(y * 4 + x) * 4 + 3] = Clamp255(base + table[index] * multiplier);
        }
    }
}

}  // namespace

void DecodeEtc2Block(Etc2Format format, const uint8_t* block, uint8_t rgba[64])
{
    if (format == Etc2Format::RGBA8)
    {
        DecodeColour(block + 8, rgba);
        DecodeAlpha(block, rgba);
        return;
    }
    DecodeColour(block, rgba);
    for (int i = 0; i < 16; ++i)
    {
        rgba[i * 4 + 3] = 255;
    }
}

void DecodeEtc2Image(Etc2Format format, const uint8_t* data, int width, int height, uint8_t* rgba)
{
    const int blocksAcross = (width + 3) / 4;
    const int blocksDown = (height + 3) / 4;
    const size_t blockBytes = Etc2BlockBytes(format);
    uint8_t pixels[64];
    for (int by = 0; by < blocksDown; ++by)
    {
        for (int bx = 0; bx < blocksAcross; ++bx)
        {
            DecodeEtc2Block(format, data + (static_cast<size_t>(by) * blocksAcross + bx) * blockBytes, pixels);
            const int rows = std::min(4, height - by * 4);
            const int columns = std::min(4, width - bx * 4);
            for (int y = 0; y < rows; ++y)
            {
                std::memcpy(rgba + ((static_cast<size_t>(by) * 4 + y) * width + bx * 4) * 4, pixels + y * 16,
                            static_cast<size_t>(columns) * 4);
            }
        }
    }
}

}  // namespace DekiRendering
