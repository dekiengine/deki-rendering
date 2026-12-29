// Upscale: pictures made of half or a quarter of their pixels.

#include "Upscale.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <vector>

using namespace DekiRendering;
using Deki::ColorFormat;

namespace
{
/// Memory on 16 bytes with a guard behind it.
template <typename T>
struct Guarded
{
    static constexpr size_t kGuard = 64;
    std::vector<uint8_t> memory;
    size_t bytes;
    uint8_t* at;

    explicit Guarded(size_t count, int off = 0) : memory(count * sizeof(T) + kGuard + 32, 0xA5), bytes(count * sizeof(T))
    {
        at = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(memory.data()) + 15) & ~uintptr_t(15)) + off;
    }
    T* data() { return reinterpret_cast<T*>(at); }
    bool Whole() const
    {
        return std::all_of(static_cast<const uint8_t*>(at + bytes), memory.data() + memory.size(), [](uint8_t b) { return b == 0xA5; });
    }
};

/// A set as a chip's is: on to sixteen pixels wherever it may.
void WideRow(const uint32_t* above, const uint32_t* here, const uint32_t* below, bool odd, uint32_t* to, int width)
{
    GetPlainUpscaleLoops().row(above, here, below, odd, to, WholeColumns(width));
}
void WideQuarter(const uint32_t* near, const uint32_t* far, uint32_t* to, int width)
{
    GetPlainUpscaleLoops().quarter(near, far, to, WholeColumns(width));
}

struct WideLoops
{
    WideLoops()
    {
        UpscaleLoops loops;
        loops.row = &WideRow;
        loops.quarter = &WideQuarter;
        SetUpscaleLoops(loops);
    }
    ~WideLoops() { SetUpscaleLoops({}); }
};

uint32_t PixelAt(int x, int y)
{
    return static_cast<uint32_t>((x * 37 + y * 101) & 0xFF) | static_cast<uint32_t>((x * 11 + y * 7) & 0xFF) << 8 |
           static_cast<uint32_t>((x * x + y) & 0xFF) << 16;
}
}  // namespace

TEST(DekiUpscale, AFlatPictureStaysFlat)
{
    const int width = 32, height = 6, columns = HalfColumns(width);
    for (ColorFormat format : { ColorFormat::RGB888, ColorFormat::ARGB8888 })
    {
        const uint32_t colour = format == ColorFormat::RGB888 ? 0x00C08041u : 0xFFC08041u;
        const int bytes = format == ColorFormat::RGB888 ? 3 : 4;
        Guarded<uint32_t> rows(static_cast<size_t>(columns) * HalfRows(height));
        FillWords(rows.data(), colour, columns * HalfRows(height));
        Guarded<uint32_t> scratch(UpscaleWords(width, format));
        for (int way = 0; way < 2; ++way)
        {
            Guarded<uint8_t> to(static_cast<size_t>(width) * bytes * height);
            const auto* from = reinterpret_cast<const uint8_t*>(rows.data());
            way == 0 ? FromCheckerboard(from, columns * 4, to.data(), width * bytes, width, height, format, scratch.data())
                     : FromQuarter(from, columns * 4, to.data(), width * bytes, 0, 0, width, height, format, scratch.data());
            for (int i = 0; i < width * height; ++i)
            {
                ASSERT_EQ(0, std::memcmp(to.data() + i * bytes, &colour, bytes)) << "way " << way << " pixel " << i;
            }
        }
    }
}

TEST(DekiUpscale, NoWidthWritesPastItsScratchOrPicture)
{
    WideLoops wide;
    const int height = 4;
    for (ColorFormat format : { ColorFormat::RGB888, ColorFormat::ARGB8888, ColorFormat::RGB565 })
    {
        const int bytes = format == ColorFormat::RGB888 ? 3 : format == ColorFormat::RGB565 ? 2 : 4;
        for (int width = 1; width <= 70; ++width)
        {
            for (int left = 0; left < 2; ++left)
            {
                // The loops read on as far as they write.
                const int columns = HalfColumns(left + width) + 8;
                Guarded<uint32_t> rows(static_cast<size_t>(columns) * HalfRows(height));
                Guarded<uint32_t> scratch(UpscaleWords(left + width, format));
                Guarded<uint8_t> to(static_cast<size_t>(width) * bytes * height);
                const auto* from = reinterpret_cast<const uint8_t*>(rows.data());
                FromQuarter(from, columns * 4, to.data(), width * bytes, left, 0, width, height, format, scratch.data());
                ASSERT_TRUE(scratch.Whole()) << "scratch, " << width << " from " << left;
                ASSERT_TRUE(to.Whole()) << "picture, " << width << " from " << left;
                if (left == 0 && width % 2 == 0)
                {
                    FromCheckerboard(from, columns * 4, to.data(), width * bytes, width, height, format, scratch.data());
                    ASSERT_TRUE(scratch.Whole()) << "half's scratch, " << width;
                    ASSERT_TRUE(to.Whole()) << "half's picture, " << width;
                }
            }
        }
    }
}

// A part of a picture is the same as that part cut out of the whole: what
// lets strips, tiles and redrawn parts meet unseen.
TEST(DekiUpscale, APartOfAQuarterPictureIsThatOfTheWhole)
{
    const int width = 48, height = 16, columns = HalfColumns(width);
    Guarded<uint32_t> rows(static_cast<size_t>(columns) * (height / 2 + 2));
    for (int y = 0; y < height / 2 + 2; ++y)
    {
        for (int x = 0; x < columns; ++x)
        {
            rows.data()[y * columns + x] = PixelAt(x, y);
        }
    }
    const auto* from = reinterpret_cast<const uint8_t*>(rows.data());
    Guarded<uint32_t> scratch(UpscaleWords(width, ColorFormat::RGB888));
    std::vector<uint8_t> whole(static_cast<size_t>(width) * 3 * height);
    FromQuarter(from, columns * 4, whole.data(), width * 3, 0, 0, width, height, ColorFormat::RGB888, scratch.data());
    for (int y0 = 0; y0 < 5; ++y0)
    {
        for (int x0 = 0; x0 < 8; x0 += (x0 & 1) != 0 ? 7 : 1)
        {
            const int w = 23, h = 9;
            std::vector<uint8_t> part(static_cast<size_t>(w) * 3 * h);
            // From the drawn pixel before the part's first: rows of 16 bytes,
            // so whole fours of them.
            const uint8_t* const at = from + (y0 / 2) * columns * 4 + (x0 / 2) * 4;
            Guarded<uint32_t> own(static_cast<size_t>(columns) * (h / 2 + 4));
            for (int r = 0; r < h / 2 + 3 && y0 / 2 + r < height / 2 + 2; ++r)
            {
                std::memcpy(own.data() + r * columns, at + r * columns * 4, static_cast<size_t>(columns - x0 / 2) * 4);
            }
            FromQuarter(reinterpret_cast<const uint8_t*>(own.data()), columns * 4, part.data(), w * 3, x0 & 1, y0 & 1, w,
                        h, ColorFormat::RGB888, scratch.data());
            for (int y = 0; y < h; ++y)
            {
                ASSERT_EQ(0, std::memcmp(&part[y * w * 3], &whole[((y0 + y) * width + x0) * 3], w * 3))
                    << "row " << y << " of the part at " << x0 << ", " << y0;
            }
        }
    }
}

TEST(DekiUpscale, FillsPixelsOfThreeBytesAnywhere)
{
    const uint8_t rgb[3] = { 11, 17, 32 };
    for (int off = 0; off < 16; ++off)
    {
        for (int count : { 0, 1, 5, 15, 16, 17, 40, 100 })
        {
            Guarded<uint8_t> to(static_cast<size_t>(count) * 3, off);
            FillPixels888(to.data(), rgb, count);
            ASSERT_TRUE(to.Whole()) << count << " at " << off;
            for (int i = 0; i < count; ++i)
            {
                ASSERT_EQ(0, std::memcmp(to.data() + i * 3, rgb, 3)) << i << " of " << count << " at " << off;
            }
        }
    }
}
