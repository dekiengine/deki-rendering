#pragma once

// ETC2: the compressed texture format every OpenGL ES 3 GPU reads, and many
// desktop ones. A 4x4 block of pixels is 8 bytes (RGB, 4 bits a pixel) or 16
// (RGBA: 8 bytes of EAC alpha, then the 8 of colour), against 48 and 64
// uncompressed.
//
// This is the decoder: for a GPU that cannot read ETC2, and for the software
// rasteriser, a texture is unpacked to RGBA when it is loaded. It reads every
// mode of the format (Khronos Data Format Specification, ETC2): individual and
// differential, the ETC1 modes; T and H, two colours with a distance between
// them; and planar, a gradient across the block. The editor's encoder writes
// them (editor/Etc2Encoder.h).

#include "DekiRenderingPackage.h"

#include <cstddef>
#include <cstdint>

namespace DekiRendering
{

enum class Etc2Format : uint8_t
{
    RGB8 = 0,   // GL_COMPRESSED_RGB8_ETC2: 8 bytes a block
    RGBA8 = 1,  // GL_COMPRESSED_RGBA8_ETC2_EAC: 16 bytes a block, alpha first
};

/// Bytes a block takes.
constexpr size_t Etc2BlockBytes(Etc2Format format)
{
    return format == Etc2Format::RGBA8 ? 16 : 8;
}

/// Bytes an image `width` by `height` takes: whole blocks, rounded up.
constexpr size_t Etc2ImageBytes(Etc2Format format, int width, int height)
{
    return static_cast<size_t>((width + 3) / 4) * static_cast<size_t>((height + 3) / 4) * Etc2BlockBytes(format);
}

/// Decodes one block into `rgba`: 16 pixels, row by row, 4 bytes each. RGB8
/// blocks give alpha 255.
DEKI_RENDERING_API void DecodeEtc2Block(Etc2Format format, const uint8_t* block, uint8_t rgba[64]);

/// Decodes an image of `width` by `height` pixels, blocks row by row, into
/// `rgba` (width * height * 4 bytes, rows top first). Blocks over the edge are
/// cut to the image.
DEKI_RENDERING_API void DecodeEtc2Image(Etc2Format format, const uint8_t* data, int width, int height, uint8_t* rgba);

}  // namespace DekiRendering
