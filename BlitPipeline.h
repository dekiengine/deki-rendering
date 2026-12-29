// QuadBlit's one pipeline for every source layout onto every target format,
// and what it shares with the RGB565 row loops in QuadBlit.cpp. Internal to
// deki-rendering: draw through QuadBlit.h.
//
// A row is drawn a span at a time, in three steps: the source's pixels are
// read as 32-bit words (one reader for each layout and way of walking it),
// the key, the tint and the fade are applied to the words, and they are
// written, blended or dithered onto the target (one writer for each format).
// A new layout is a new reader and a new format a new writer, and every pair
// of them is then drawn by a tight loop.
#pragma once

#include <cstddef>
#include <cstdint>

#include "PixelFormat.h"
#include "QuadBlit.h"

namespace QuadBlit
{

struct BlendTables;

struct BlitBounds
{
    int32_t startX, startY, endX, endY;
};

struct BlitParams
{
    // A tint's blend tables at its alpha, for the RGB565 loops that use them,
    // made (BlendTablesFor) before the blit's rows are drawn: on two cores
    // each would otherwise make its own in the one place they are kept.
    const BlendTables* blend = nullptr;
    bool hasTint = false;
    bool hasAlphaTint = false;
    bool hasKey = false;
    // ordered dither instead of alpha blend (alpha sources only)
    bool dither = false;
    bool flips = false;
    uint8_t tintR = 255, tintG = 255, tintB = 255, tintA = 255;
    uint8_t keyR = 0, keyG = 0, keyB = 0;
};

struct RotatedBlitArgs
{
    // destination rows/columns to visit
    int32_t startX, startY, endX, endY;
    // 16.16 source coords of (startX, startY)
    int32_t rowSx, rowSy;
    // per-column source step
    int32_t dSxDx, dSyDx;
    // per-row source step
    int32_t dSxDy, dSyDy;
};

/// The SrcKind of a Source; see SrcKind in PixelFormat.h for the layouts.
inline DekiPixel::SrcKind KindOf(const Source& s)
{
    if (s.isRGB565)
    {
        return s.bytesPerPixel >= 3 ? DekiPixel::SrcKind::RGB565A8 : DekiPixel::SrcKind::RGB565;
    }
    if (s.bytesPerPixel == 4)
    {
        return DekiPixel::SrcKind::RGBA8888;
    }
    if (s.bytesPerPixel == 3)
    {
        return DekiPixel::SrcKind::RGB888;
    }
    return s.palette ? DekiPixel::SrcKind::INDEX8 : DekiPixel::SrcKind::ALPHA8;
}

/// Source rows are `stride` bytes apart. 0 means tightly packed (each row
/// right after the previous); a non-zero stride lets a Source point at a
/// sub-rect of a larger buffer (e.g. a tile in an atlas) without a copy.
inline int32_t SourceStride(const Source& s)
{
    return s.stride ? s.stride : s.width * s.bytesPerPixel;
}

/// The scale `size` source pixels are drawn at to cover `destSize`:
/// destSize / size when that is whole, else 0.
inline int32_t WholeScale(int32_t size, int32_t destSize)
{
    return size > 0 && destSize >= size && destSize % size == 0 ? destSize / size : 0;
}

/// The run of a row's walk, starting at source coords (sx, sy), that lands
/// inside a source of srcW x srcH pixels: the steps [k0, k1) from a.startX.
/// False when there is none.
bool InsideRun(int32_t sx, int32_t sy, const RotatedBlitArgs& a, uint32_t srcW, uint32_t srcH, int32_t& k0,
               int32_t& k1);

/// Where a walk from s is after k steps of d: what k additions give.
inline int32_t StepsAlong(int32_t s, int32_t d, int32_t k)
{
    return static_cast<int32_t>(static_cast<uint32_t>(s) + static_cast<uint32_t>(k) * static_cast<uint32_t>(d));
}

/// Draws rows [b.startY, b.endY) of a blit without rotation, at any scale:
/// 16.16 fixed-point stepping, each pixel reading the source pixel just
/// before its middle ((step - 1) / 2 to start, as Qt and Tiled do). Only
/// reads what it shares, so two cores may each draw some of the rows.
void PipelineScaled(const Source& source, uint8_t* target, int32_t targetWidth, Deki::ColorFormat format, int32_t destX,
                    int32_t destY, int32_t destWidth, int32_t destHeight, const BlitBounds& b, const BlitParams& p);

/// Draws a rotated blit. A source whose filter is not Point is smoothed: each
/// pixel is the four source pixels around where it lands, mixed by how near
/// each is, and past the picture's edge they count as clear.
void PipelineRotated(const Source& source, uint8_t* target, int32_t targetWidth, Deki::ColorFormat format,
                     const RotatedBlitArgs& a, const BlitParams& p);

/// Draws a picture kept as runs (PackRuns), 1:1.
void PipelineRuns(const uint8_t* runs, int32_t width, uint8_t* target, int32_t targetWidth, Deki::ColorFormat format,
                  int32_t destX, int32_t destY, const BlitBounds& b, const BlitParams& p);

/// `n` pixels of `bytesPerPixel` (2 to 4) bytes from `row` on, all the pixel
/// stored at `pixel`.
void FillPixels(uint8_t* row, int32_t n, const uint8_t* pixel, int32_t bytesPerPixel);

}  // namespace QuadBlit
