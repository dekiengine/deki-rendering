#include "Upscale.h"

#include "PixelFormat.h"

#include <algorithm>
#include <cstring>

namespace DekiRendering
{
namespace
{
using Deki::ColorFormat;

/// Pixels are handled whole, in a register: a byte a channel, or an RGB565
/// value. Channels that touch are taken apart to be added up, so that each
/// has room for the sum.
template <ColorFormat F>
struct Channels
{
    uint32_t a, b;

    explicit Channels(uint32_t pixel)
    {
        if constexpr (F == ColorFormat::RGB565)
        {
            a = pixel & 0xF81Fu;
            b = pixel & 0x07E0u;
        }
        else
        {
            a = pixel & 0x00FF00FFu;
            b = (pixel >> 8) & 0x00FF00FFu;
        }
    }
    Channels(uint32_t first, uint32_t second) : a(first), b(second) {}
    Channels operator+(const Channels& o) const { return Channels(a + o.a, b + o.b); }
    /// The sum shifted down, as a pixel.
    uint32_t Over(int shift) const
    {
        if constexpr (F == ColorFormat::RGB565)
        {
            return ((a >> shift) & 0xF81Fu) | ((b >> shift) & 0x07E0u);
        }
        else
        {
            return ((a >> shift) & 0x00FF00FFu) | (((b >> shift) & 0x00FF00FFu) << 8);
        }
    }
};

inline void StoreWord(uint8_t* to, uint32_t v)
{
    std::memcpy(__builtin_assume_aligned(to, 4), &v, 4);
}

/// UpscaleLoops::row.
template <ColorFormat F>
inline void Row(const uint32_t* above, const uint32_t* here, const uint32_t* below, bool oddRow, uint32_t* to,
                int width)
{
    using C = Channels<F>;
    auto drawn = [here](int i) { return C(here[i]); };
    auto between = [above, below](int i) { return C((C(above[i]) + C(below[i])).Over(1)); };
    C here0 = drawn(0), between0 = between(0);
    for (int i = 0; i * 2 < width; ++i)
    {
        const C here1 = drawn(i + 1), between1 = between(i + 1);
        const C &even0 = oddRow ? between0 : here0, &even1 = oddRow ? between1 : here1;
        const C &odd0 = oddRow ? here0 : between0, &odd1 = oddRow ? here1 : between1;
        to[i * 2] = (even0 + even0 + odd0 + odd1).Over(2);
        to[i * 2 + 1] = (odd1 + odd1 + even0 + even1).Over(2);
        here0 = here1;
        between0 = between1;
    }
}

/// UpscaleLoops::quarter.
template <ColorFormat F>
inline void QuarterRow(const uint32_t* near, const uint32_t* far, uint32_t* to, int width)
{
    using C = Channels<F>;
    auto between = [near, far](int i)
    {
        const C n(near[i]);
        return C((n + n + n + C(far[i])).Over(2));
    };
    C before = between(0), here = between(1);
    for (int i = 0; i * 2 < width; ++i)
    {
        const C after = between(i + 2);
        const C most = here + here + here;
        to[i * 2] = (most + before).Over(2);
        to[i * 2 + 1] = (most + after).Over(2);
        before = here;
        here = after;
    }
}

/// A row of words to the picture's format.
template <ColorFormat F>
inline void Pack(const uint32_t* from, uint8_t* to, int width)
{
    int x = 0;
    if constexpr (F == ColorFormat::ARGB8888)
    {
        std::memcpy(to, from, static_cast<size_t>(width) * 4);
    }
    else if constexpr (F == ColorFormat::RGB888)
    {
        // Four pixels are three words. The top byte of a word is 0.
        if ((reinterpret_cast<uintptr_t>(to) & 3u) == 0)
        {
            for (; x + 4 <= width; x += 4, from += 4, to += 12)
            {
                const uint32_t b = from[1], c = from[2];
                StoreWord(to, from[0] | (b << 24));
                StoreWord(to + 4, (b >> 8) | (c << 16));
                StoreWord(to + 8, (c >> 16) | (from[3] << 8));
            }
        }
        for (; x < width; ++x, ++from, to += 3)
        {
            to[0] = static_cast<uint8_t>(*from);
            to[1] = static_cast<uint8_t>(*from >> 8);
            to[2] = static_cast<uint8_t>(*from >> 16);
        }
    }
    else
    {
        for (; x < width; ++x, to += 2)
        {
            const uint16_t v = DekiPixel::ToMemory565(static_cast<uint16_t>(from[x]));
            std::memcpy(to, &v, 2);
        }
    }
}

void PackBytes(const uint32_t* from, uint8_t* to, int width)
{
    Pack<ColorFormat::RGB888>(from, to, width);
}

void Fill(uint32_t* to, uint32_t value, int count)
{
    std::fill_n(to, count, value);
}

void Repeat(uint8_t* to, const uint8_t bytes[48], int times)
{
    uint32_t words[12];
    std::memcpy(words, bytes, sizeof(words));
    for (; times > 0; --times)
    {
        for (int i = 0; i < 12; ++i, to += 4)
        {
            StoreWord(to, words[i]);
        }
    }
}

const UpscaleLoops kPlain{ &Row<ColorFormat::RGB888>, &QuarterRow<ColorFormat::RGB888>, &PackBytes, &Fill, &Repeat };
UpscaleLoops s_Loops = kPlain;

/// The drawn rows as words: as they lie, or RGB565 ones taken apart into the
/// three places kept for the rows in use.
template <ColorFormat F>
struct DrawnRows
{
    const uint8_t* rows;
    size_t stride;
    uint32_t* apart;
    int columns;

    /// Row `y` of them, -1 for the one before the picture.
    const uint32_t* Row(int y) const
    {
        const uint8_t* const from = rows + static_cast<size_t>(y + 1) * stride;
        if constexpr (F == ColorFormat::RGB565)
        {
            uint32_t* const line = apart + static_cast<size_t>((y + 1) % 3) * static_cast<size_t>(columns);
            for (int x = 0; x < columns; ++x)
            {
                uint16_t c;
                std::memcpy(&c, from + x * 2, 2);
                line[x] = DekiPixel::FromMemory565(c);
            }
            return line;
        }
        else
        {
            return reinterpret_cast<const uint32_t*>(from);
        }
    }
};

/// A finished row of words into the picture.
template <ColorFormat F>
inline void Store(const uint32_t* whole, uint8_t* to, int width)
{
    int wide = 0;
    if constexpr (F == ColorFormat::RGB888)
    {
        // Sixteen at a time where the row lies right for it.
        if (((reinterpret_cast<uintptr_t>(to) | reinterpret_cast<uintptr_t>(whole)) & 15u) == 0)
        {
            wide = width & ~15;
        }
        if (wide > 0)
        {
            s_Loops.pack(whole, to, wide);
        }
    }
    Pack<F>(whole + wide, to + wide * 3, width - wide);
}

template <ColorFormat F>
void Rows(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int width, int height, uint32_t* scratch)
{
    const int columns = HalfColumns(width);
    const DrawnRows<F> drawn{ rows, stride, scratch + WholeColumns(width), columns };
    const uint32_t* above = drawn.Row(-1);
    const uint32_t* here = drawn.Row(0);
    for (int y = 0; y < height; ++y)
    {
        const uint32_t* const below = drawn.Row(y + 1);
        const bool odd = (y & 1) != 0;
        if constexpr (F == ColorFormat::RGB565)
        {
            Row<F>(above, here, below, odd, scratch, width);
        }
        else
        {
            // A byte a channel is the same whatever the channels are.
            s_Loops.row(above, here, below, odd, scratch, width);
        }
        Store<F>(scratch, to, width);
        to += toStride;
        above = here;
        here = below;
    }
}

template <ColorFormat F>
void QuarterRows(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int left, int top, int width,
                 int height, uint32_t* scratch)
{
    const int columns = HalfColumns(left + width);
    const DrawnRows<F> drawn{ rows, stride, scratch + WholeColumns(left + width), columns };
    const uint32_t* above = drawn.Row(-1);
    const uint32_t* here = drawn.Row(0);
    const uint32_t* below = drawn.Row(1);
    for (int y = top; y < top + height; ++y)
    {
        const uint32_t* const far = (y & 1) != 0 ? below : above;
        if constexpr (F == ColorFormat::RGB565)
        {
            QuarterRow<F>(here, far, scratch, left + width);
        }
        else
        {
            s_Loops.quarter(here, far, scratch, left + width);
        }
        Store<F>(scratch + left, to, width);
        to += toStride;
        if ((y & 1) != 0 && y + 1 < top + height)
        {
            above = here;
            here = below;
            below = drawn.Row(y / 2 + 2);
        }
    }
}
}  // namespace

void SetUpscaleLoops(const UpscaleLoops& loops)
{
    s_Loops.row = loops.row ? loops.row : kPlain.row;
    s_Loops.quarter = loops.quarter ? loops.quarter : kPlain.quarter;
    s_Loops.pack = loops.pack ? loops.pack : kPlain.pack;
    s_Loops.fill = loops.fill ? loops.fill : kPlain.fill;
    s_Loops.repeat = loops.repeat ? loops.repeat : kPlain.repeat;
}

const UpscaleLoops& GetPlainUpscaleLoops()
{
    return kPlain;
}

void FillWords(uint32_t* to, uint32_t value, int count)
{
    s_Loops.fill(to, value, count);
}

void FillPixels888(uint8_t* to, const uint8_t rgb[3], int count)
{
    // One by one to a multiple of 16, then sixteen at a time.
    for (; count > 0 && (reinterpret_cast<uintptr_t>(to) & 15u) != 0; --count, to += 3)
    {
        std::memcpy(to, rgb, 3);
    }
    if (count >= 16)
    {
        alignas(16) uint8_t bytes[48];
        for (int i = 0; i < 48; i += 3)
        {
            std::memcpy(bytes + i, rgb, 3);
        }
        s_Loops.repeat(to, bytes, count / 16);
        to += count / 16 * 48;
        count %= 16;
    }
    for (; count > 0; --count, to += 3)
    {
        std::memcpy(to, rgb, 3);
    }
}

bool CanUpscale(ColorFormat format)
{
    return format != ColorFormat::RGB565A8;
}

void FromCheckerboard(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int width, int height,
                      ColorFormat format, uint32_t* scratch)
{
    switch (format)
    {
        case ColorFormat::RGB565:
            Rows<ColorFormat::RGB565>(rows, stride, to, toStride, width, height, scratch);
            break;
        case ColorFormat::RGB888:
            Rows<ColorFormat::RGB888>(rows, stride, to, toStride, width, height, scratch);
            break;
        case ColorFormat::ARGB8888:
            Rows<ColorFormat::ARGB8888>(rows, stride, to, toStride, width, height, scratch);
            break;
        case ColorFormat::RGB565A8: break;
    }
}

void FromQuarter(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int left, int top, int width,
                 int height, ColorFormat format, uint32_t* scratch)
{
    switch (format)
    {
        case ColorFormat::RGB565:
            QuarterRows<ColorFormat::RGB565>(rows, stride, to, toStride, left, top, width, height, scratch);
            break;
        case ColorFormat::RGB888:
            QuarterRows<ColorFormat::RGB888>(rows, stride, to, toStride, left, top, width, height, scratch);
            break;
        case ColorFormat::ARGB8888:
            QuarterRows<ColorFormat::ARGB8888>(rows, stride, to, toStride, left, top, width, height, scratch);
            break;
        case ColorFormat::RGB565A8: break;
    }
}

}  // namespace DekiRendering
