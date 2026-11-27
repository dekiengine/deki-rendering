#pragma once

// The ETC2 encoder (editor only): pictures into the blocks Etc2.h decodes, for
// a target whose GPU reads them. Each block tries the modes it has and keeps
// the one whose decoded pixels are nearest the picture, measured as the eye
// weighs red, green and blue:
//
// - individual and differential (ETC1): two halves, side by side or one over
//   the other, each a base colour and a table of steps; every base colour
//   near each half's average and every table is tried;
// - planar: a gradient across the block, fitted by least squares, for skies,
//   distant ground and anything that shades smoothly;
// - T and H: two colours and a distance, for a block where two colours meet
//   (leaves against sky); the pixels are split into two groups and colours
//   near each group's average tried, only where the modes above fall short;
// - EAC alpha, for RGBA: a base, a table and a multiplier, searched round the
//   block's range of alpha.
//
// Blocks are independent, so an image is encoded on every core.

#ifdef DEKI_EDITOR

#include "../DekiRenderingPackage.h"
#include "../Etc2.h"

#include <cstdint>

namespace DekiRendering
{

/// How a block's error is measured. Eye: colours, red, green and blue
/// weighted as the eye sees them. Even: data stored as colours, such as an
/// impostor's normals and depth, where every channel counts the same.
enum class Etc2Weights : uint8_t
{
    Eye = 0,
    Even = 1,
};

/// Encodes one block of 16 pixels (RGBA, row by row) into `out`
/// (Etc2BlockBytes(format) bytes). RGB8 ignores alpha.
DEKI_RENDERING_API void EncodeEtc2Block(Etc2Format format, const uint8_t rgba[64], uint8_t* out,
                                        Etc2Weights weights = Etc2Weights::Eye);

/// Encodes an image (`width` * `height` RGBA pixels, rows top first) into
/// `out` (Etc2ImageBytes(format, width, height) bytes). A block over the edge
/// repeats the edge's pixels.
DEKI_RENDERING_API void EncodeEtc2Image(Etc2Format format, const uint8_t* rgba, int width, int height, uint8_t* out,
                                        Etc2Weights weights = Etc2Weights::Eye);

}  // namespace DekiRendering

#endif  // DEKI_EDITOR
