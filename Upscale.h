#pragma once

#include "DekiRenderingPackage.h"  // DEKI_RENDERING_API

#include <deki/Engine.h>  // Deki::ColorFormat

#include <cstddef>
#include <cstdint>

namespace DekiRendering
{

// Pictures drawn as half or a quarter of their pixels, for a processor that
// cannot draw them all in time, and the rest worked out from those.

/// Whether pictures in `format` can be: any but RGB565 with alpha, whose
/// halves lie across bytes.
DEKI_RENDERING_API bool CanUpscale(Deki::ColorFormat format);

/// Bytes a drawn pixel takes until the picture is made of them: a word, red in its
/// low byte for RGB888, or RGB565 as it is.
constexpr int HeldBytes(Deki::ColorFormat format)
{
    return format == Deki::ColorFormat::RGB565 ? 2 : 4;
}

/// Pixels from one row to the next, and the rows, of half a picture `width`
/// by `height`; a quarter has room there too.
constexpr int HalfColumns(int width)
{
    return (width / 2 + 2 + 3) / 4 * 4;
}
constexpr int HalfRows(int height)
{
    return height + 2;
}

/// Words the loops below may write of a finished row of `width` pixels: they
/// go on to a multiple of sixteen.
constexpr int WholeColumns(int width)
{
    return (width + 15) / 16 * 16;
}

/// Words of scratch FromCheckerboard and FromQuarter need for `width` pixels:
/// a finished row, and three drawn ones where they are not held as words.
constexpr size_t UpscaleWords(int width, Deki::ColorFormat format)
{
    return static_cast<size_t>(WholeColumns(width)) +
           (HeldBytes(format) == 4 ? 0 : 3) * static_cast<size_t>(HalfColumns(width));
}

/// Makes a picture out of half its pixels, those of one colour of a
/// chessboard. `rows` holds them from the row before the picture to the one
/// after it, each width / 2 + 1 pixels: pixel k of row y is that at
/// 2k - (y & 1), so an odd row, the first among them, begins one before the
/// picture. A pixel not drawn is the average of the four beside it, and one
/// drawn half itself and half the four drawn ones nearest: every pixel is
/// smoothed alike, so edges are too and nothing of the chessboard shows.
///
/// `width` and `height` are even, strides in bytes; `rows`, `scratch` and
/// `stride` are multiples of 16, and `scratch` holds UpscaleWords(width,
/// format).
DEKI_RENDERING_API void FromCheckerboard(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int width,
                                         int height, Deki::ColorFormat format, uint32_t* scratch);

/// Makes a picture out of a quarter of its pixels: each drawn one is the
/// middle of two by two. `rows` holds them from the row before the picture to
/// the one after it, each from the column before it to the one after it. A
/// pixel is what lies between the four drawn ones around it, nearest one
/// first: 9, 3, 3 and 1 sixteenths of them.
///
/// The picture may start inside a two by two, `left` and `top` (0 or 1)
/// pixels in, and end inside one. Strides in bytes; `rows`, `scratch` and
/// `stride` are multiples of 16, and `scratch` holds UpscaleWords(left +
/// width, format).
DEKI_RENDERING_API void FromQuarter(const uint8_t* rows, size_t stride, uint8_t* to, size_t toStride, int left,
                                    int top, int width, int height, Deki::ColorFormat format, uint32_t* scratch);

/// Fills `count` words, a multiple of 4, at a multiple of 16: what the drawn
/// pixels and their depth start from.
DEKI_RENDERING_API void FillWords(uint32_t* to, uint32_t value, int count);

/// Fills `count` pixels of three bytes at `to`, which may lie anywhere:
/// what a picture nothing is drawn in is left as.
DEKI_RENDERING_API void FillPixels888(uint8_t* to, const uint8_t rgb[3], int count);

/// The loops the functions above spend their time in, for pixels of a byte a channel, a word each. A chip that works on
/// several at once has its own set here by the package that knows it; they
/// must give the same bits. All pointers are multiples of 16.
struct UpscaleLoops
{
    /// One row of the picture out of the drawn pixels of its own row and
    /// those above and below. With m[i] the average of above[i] and below[i],
    /// even = here and odd = m, or in an odd row the other way round:
    /// to[2i] = (2 even[i] + odd[i] + odd[i + 1]) / 4
    /// to[2i + 1] = (2 odd[i + 1] + even[i] + even[i + 1]) / 4
    /// each rounded down. `width` may be rounded up to a multiple of 16
    /// (there is room).
    void (*row)(const uint32_t* above, const uint32_t* here, const uint32_t* below, bool oddRow, uint32_t* to,
                int width) = nullptr;
    /// One row of the picture out of a quarter of its pixels: `near` is the
    /// drawn row it is in and `far` the one on its other side. With
    /// v[i] = (3 near[i] + far[i]) / 4,
    /// to[2i] = (3 v[i + 1] + v[i]) / 4
    /// to[2i + 1] = (3 v[i + 1] + v[i + 2]) / 4
    /// each rounded down. `width` as for `row`.
    void (*quarter)(const uint32_t* near, const uint32_t* far, uint32_t* to, int width) = nullptr;
    /// Three bytes a pixel out of words whose top byte is 0. `width` is a
    /// multiple of 16 and nothing past it may be written.
    void (*pack)(const uint32_t* from, uint8_t* to, int width) = nullptr;
    /// FillWords; `count` is not rounded up.
    void (*fill)(uint32_t* to, uint32_t value, int count) = nullptr;
    /// The same 48 bytes `times` over.
    void (*repeat)(uint8_t* to, const uint8_t bytes[48], int times) = nullptr;
};

/// Takes the place of those above; one left null is the plain loop. Set
/// before anything draws.
DEKI_RENDERING_API void SetUpscaleLoops(const UpscaleLoops& loops);

/// The plain loops, for a set of a chip's own to hand on what it can't do.
DEKI_RENDERING_API const UpscaleLoops& GetPlainUpscaleLoops();

}  // namespace DekiRendering
