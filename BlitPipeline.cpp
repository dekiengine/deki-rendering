#include "BlitPipeline.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

namespace QuadBlit
{

namespace
{

using DekiPixel::AlphaUnion;
using DekiPixel::BayerThreshold;
using DekiPixel::Div255;
using DekiPixel::Load565;
using DekiPixel::SrcKind;
using DekiPixel::ToMemory565;
using Deki::ColorFormat;

// A pixel between the steps: red in the lowest byte, then green, blue and
// alpha, which on a little-endian processor is an RGBA8888 pixel as stored.
using Px = uint32_t;

constexpr Px kOpaque = 0xFF000000u;
constexpr Px kColour = 0x00FFFFFFu;

// Pixels read, changed and written at a time: small enough for the stack of
// any task that draws, and for the first cache of the ones that have one.
constexpr int32_t kSpan = 128;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
constexpr bool kLittleEndian = false;
#else
constexpr bool kLittleEndian = true;
#endif

inline bool Aligned4(const void* p)
{
    return (reinterpret_cast<uintptr_t>(p) & 3u) == 0;
}

// Whole words at an address known to be a multiple of four.
inline uint32_t LoadWord(const uint8_t* p)
{
#if defined(__GNUC__)
    p = static_cast<const uint8_t*>(__builtin_assume_aligned(p, 4));
#endif
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline void StoreWord(uint8_t* p, uint32_t v)
{
#if defined(__GNUC__)
    p = static_cast<uint8_t*>(__builtin_assume_aligned(p, 4));
#endif
    std::memcpy(p, &v, 4);
}

inline Px MakePx(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

// ============================================================================
// Reading
// ============================================================================

// SrcKind, with what a reader would otherwise ask of every pixel.
enum class Layout : uint8_t
{
    RGB565,
    RGB565A8,
    // its alpha byte is ignored (Source::hasAlpha is false)
    RGB565A8Opaque,
    RGB888,
    RGBA8888,
    // every pixel at a multiple of four
    RGBA8888Words,
    ALPHA8,
    // one of the palette's colours
    INDEX8,
    Count
};

// How a row walks the source: from `at`, incX bytes a source column and incY
// a source row. Mirrored and transposed sources are other increments.
struct Walk
{
    const uint8_t* at = nullptr;
    int32_t incX = 0;
    int32_t incY = 0;
    // Where the span starts and what each pixel adds, in 16.16.
    int32_t sx = 0, sy = 0;
    int32_t dx = 0, dy = 0;
    // The colour of an alpha-only source's pixels.
    Px colour = kColour;
    // The colours of an INDEX8 source's pixels.
    const uint32_t* palette = nullptr;
};

// What a pixel's bytes do not say: an alpha's colour, or an index's colours.
template <Layout L>
using Given = std::conditional_t<L == Layout::INDEX8, const uint32_t*, Px>;

template <Layout L>
[[gnu::always_inline]] inline Given<L> GivenBy(const Walk& w)
{
    if constexpr (L == Layout::INDEX8)
    {
        return w.palette;
    }
    else
    {
        return w.colour;
    }
}

template <Layout L>
[[gnu::always_inline]] inline Px ReadPx(const uint8_t* p, [[maybe_unused]] Given<L> colour)
{
    if constexpr (L == Layout::INDEX8)
    {
        return colour[p[0]] | kOpaque;
    }
    else if constexpr (L == Layout::RGB565 || L == Layout::RGB565A8 || L == Layout::RGB565A8Opaque)
    {
        uint32_t v;
        if constexpr (L == Layout::RGB565)
        {
            uint16_t stored;
            std::memcpy(&stored, __builtin_assume_aligned(p, 2), 2);
            v = DekiPixel::FromMemory565(stored);
        }
        else
        {
            v = Load565(p);
        }
        const Px c = ((v >> 8) & 0xF8u) | ((v << 5) & 0xFC00u) | ((v << 19) & 0xF80000u);
        if constexpr (L == Layout::RGB565A8)
        {
            return c | (static_cast<uint32_t>(p[2]) << 24);
        }
        else
        {
            return c | kOpaque;
        }
    }
    else if constexpr (L == Layout::RGB888)
    {
        return MakePx(p[0], p[1], p[2], 255);
    }
    else if constexpr (L == Layout::RGBA8888)
    {
        return MakePx(p[0], p[1], p[2], p[3]);
    }
    else if constexpr (L == Layout::RGBA8888Words)
    {
        return LoadWord(p);
    }
    else
    {
        return colour | (static_cast<uint32_t>(p[0]) << 24);
    }
}

using ReadFn = void (*)(const Walk& w, int32_t n, Px* out);

// One source pixel after another, along a row or (transposed) a column.
template <Layout L>
[[gnu::noinline]] void ReadStraight(const Walk& w, int32_t n, Px* out)
{
    const uint8_t* p = w.at;
    const int32_t inc = w.incX;
    const Given<L> colour = GivenBy<L>(w);
    if constexpr (L == Layout::RGB888 && kLittleEndian)
    {
        if (inc == 3)
        {
            for (; n > 0 && !Aligned4(p); --n, p += 3)
            {
                *out++ = ReadPx<L>(p, colour);
            }
            // Four pixels from three words.
            for (; n >= 4; n -= 4, p += 12, out += 4)
            {
                const uint32_t a = LoadWord(p), b = LoadWord(p + 4), c = LoadWord(p + 8);
                out[0] = a | kOpaque;
                out[1] = (a >> 24) | (b << 8) | kOpaque;
                out[2] = (b >> 16) | (c << 16) | kOpaque;
                out[3] = (c >> 8) | kOpaque;
            }
        }
    }
    for (; n > 0; --n, p += inc)
    {
        *out++ = ReadPx<L>(p, colour);
    }
}

// The nearest pixel along a row, at any scale.
template <Layout L>
[[gnu::noinline]] void ReadStepped(const Walk& w, int32_t n, Px* out)
{
    const uint8_t* const at = w.at;
    const int32_t inc = w.incX;
    const Given<L> colour = GivenBy<L>(w);
    const uint32_t step = static_cast<uint32_t>(w.dx);
    uint32_t sx = static_cast<uint32_t>(w.sx);
    for (const Px* const end = out + n; out < end; sx += step)
    {
        *out++ = ReadPx<L>(at + static_cast<int32_t>(sx >> 16) * inc, colour);
    }
}

// The nearest pixel along any straight line through the source.
template <Layout L>
[[gnu::noinline]] void ReadTurned(const Walk& w, int32_t n, Px* out)
{
    const uint8_t* const at = w.at;
    const int32_t incX = w.incX, incY = w.incY;
    const Given<L> colour = GivenBy<L>(w);
    uint32_t sx = static_cast<uint32_t>(w.sx), sy = static_cast<uint32_t>(w.sy);
    const uint32_t dx = static_cast<uint32_t>(w.dx), dy = static_cast<uint32_t>(w.dy);
    for (const Px* const end = out + n; out < end; sx += dx, sy += dy)
    {
        *out++ =
            ReadPx<L>(at + (static_cast<int32_t>(sx) >> 16) * incX + (static_cast<int32_t>(sy) >> 16) * incY, colour);
    }
}

// What a smoothed reader needs besides the walk.
struct SmoothSource
{
    uint32_t width, height;
    bool hasKey;
    Px key;
};

// Four pixels mixed by weights that add up to 65536. The colour is what the
// pixels that are there mix to; how much of them there is, is the alpha.
[[gnu::always_inline]] inline Px Mix4(const Px (&p)[4], uint32_t fx, uint32_t fy)
{
    if (((p[0] | p[1] | p[2] | p[3]) >> 24) == 0)
    {
        return 0;
    }
    if (p[0] == p[1] && p[0] == p[2] && p[0] == p[3])
    {
        return p[0];
    }
    const uint32_t alpha0 = p[0] >> 24;
    if (alpha0 == p[1] >> 24 && alpha0 == p[2] >> 24 && alpha0 == p[3] >> 24)
    {
        // One alpha throughout divides out of the sums below. Across first,
        // two channels to a word (each at most 255 * 256), then down.
        const uint32_t rb0 = p[0] & 0x00FF00FFu, rb2 = p[2] & 0x00FF00FFu;
        const uint32_t g0 = (p[0] >> 8) & 0xFFu, g2 = (p[2] >> 8) & 0xFFu;
        const uint32_t rbTop = (rb0 << 8) + ((p[1] & 0x00FF00FFu) - rb0) * fx;
        const uint32_t rbLow = (rb2 << 8) + ((p[3] & 0x00FF00FFu) - rb2) * fx;
        const uint32_t gTop = (g0 << 8) + (((p[1] >> 8) & 0xFFu) - g0) * fx;
        const uint32_t gLow = (g2 << 8) + (((p[3] >> 8) & 0xFFu) - g2) * fx;
        const uint32_t rTop = rbTop & 0xFFFFu, bTop = rbTop >> 16;
        const uint32_t r = (rTop << 8) + ((rbLow & 0xFFFFu) - rTop) * fy + 0x8000u;
        const uint32_t g = (gTop << 8) + (gLow - gTop) * fy + 0x8000u;
        const uint32_t b = (bTop << 8) + ((rbLow >> 16) - bTop) * fy + 0x8000u;
        return (r >> 16) | ((g >> 8) & 0xFF00u) | (b & 0xFF0000u) | (alpha0 << 24);
    }
    // At most 65536 * 255 * 255 in all, and half the alphas for the rounding.
    const uint32_t w3 = fx * fy, w1 = (fx << 8) - w3, w2 = (fy << 8) - w3, w0 = 65536u - w1 - w2 - w3;
    const uint32_t a0 = w0 * alpha0, a1 = w1 * (p[1] >> 24), a2 = w2 * (p[2] >> 24), a3 = w3 * (p[3] >> 24);
    const uint32_t sumA = a0 + a1 + a2 + a3;
    const auto sum = [&](int32_t shift)
    {
        return a0 * ((p[0] >> shift) & 0xFFu) + a1 * ((p[1] >> shift) & 0xFFu) + a2 * ((p[2] >> shift) & 0xFFu) +
               a3 * ((p[3] >> shift) & 0xFFu);
    };
    const uint32_t sumR = sum(0), sumG = sum(8), sumB = sum(16);
    const uint32_t alpha = (sumA + 0x8000u) >> 16;
    if (alpha == 0)
    {
        return 0;
    }
    // Pixels of one colour mix to it, whatever their weights: a picture drawn
    // in one colour (an icon) is all such pixels, and dividing three times is
    // most of what its edges would cost.
    const Px one = (a0 ? p[0] : a1 ? p[1] : a2 ? p[2] : p[3]) & kColour;
    const auto is = [&](uint32_t amount, Px v) { return amount == 0 || (v & kColour) == one; };
    if (is(a1, p[1]) && is(a2, p[2]) && is(a3, p[3]))
    {
        return one | (alpha << 24);
    }
    const uint32_t half = sumA >> 1;
    return MakePx((sumR + half) / sumA, (sumG + half) / sumA, (sumB + half) / sumA, alpha);
}

using SmoothFn = void (*)(const Walk& w, const SmoothSource& s, int32_t n, Px* out);

// The four pixels around each point of the line, mixed. The walk is in pixel
// centres: from one pixel before the picture to its last. A pixel of the key
// colour counts as clear, so none of the key is mixed in.
template <Layout L>
[[gnu::noinline]] void ReadSmooth(const Walk& w, const SmoothSource& s, int32_t n, Px* out)
{
    const uint8_t* const from = w.at;
    const int32_t incX = w.incX, incY = w.incY;
    const Given<L> colour = GivenBy<L>(w);
    const Px key = s.key;
    const bool hasKey = s.hasKey;
    const uint32_t lastX = s.width - 1, lastY = s.height - 1;
    uint32_t sx = static_cast<uint32_t>(w.sx), sy = static_cast<uint32_t>(w.sy);
    const uint32_t dx = static_cast<uint32_t>(w.dx), dy = static_cast<uint32_t>(w.dy);
    for (const Px* const end = out + n; out < end; sx += dx, sy += dy)
    {
        const int32_t ix = static_cast<int32_t>(sx) >> 16, iy = static_cast<int32_t>(sy) >> 16;
        const uint8_t* const at = from + ix * incX + iy * incY;
        const uint32_t fx = (sx >> 8) & 0xFFu, fy = (sy >> 8) & 0xFFu;
        Px p[4];
        if (static_cast<uint32_t>(ix) < lastX && static_cast<uint32_t>(iy) < lastY)
        {
            if ((fx | fy) == 0)
            {
                // Right on a pixel.
                const Px v = ReadPx<L>(at, colour);
                *out++ = hasKey && (v & kColour) == key ? 0 : v;
                continue;
            }
            if constexpr (L == Layout::RGB565A8 || L == Layout::ALPHA8)
            {
                // All clear, most of an icon, is known from the alphas.
                constexpr int32_t kAt = L == Layout::RGB565A8 ? 2 : 0;
                if ((at[kAt] | at[incX + kAt] | at[incY + kAt] | at[incX + incY + kAt]) == 0)
                {
                    *out++ = 0;
                    continue;
                }
            }
            p[0] = ReadPx<L>(at, colour);
            p[1] = ReadPx<L>(at + incX, colour);
            p[2] = ReadPx<L>(at + incY, colour);
            p[3] = ReadPx<L>(at + incX + incY, colour);
        }
        else
        {
            for (int32_t c = 0; c < 4; ++c)
            {
                const int32_t cx = c & 1, cy = c >> 1;
                const bool there =
                    static_cast<uint32_t>(ix + cx) < s.width && static_cast<uint32_t>(iy + cy) < s.height;
                p[c] = there ? ReadPx<L>(at + cx * incX + cy * incY, colour) : 0;
            }
        }
        if (hasKey)
        {
            for (Px& v : p)
            {
                v = (v & kColour) == key ? 0 : v;
            }
        }
        *out++ = Mix4(p, fx, fy);
    }
}

struct Readers
{
    ReadFn straight, stepped, turned;
    SmoothFn smooth;
};

template <Layout L>
constexpr Readers ReadersOf()
{
    return { &ReadStraight<L>, &ReadStepped<L>, &ReadTurned<L>, &ReadSmooth<L> };
}

// By Layout.
constexpr Readers kReaders[static_cast<size_t>(Layout::Count)] = {
    ReadersOf<Layout::RGB565>(), ReadersOf<Layout::RGB565A8>(), ReadersOf<Layout::RGB565A8Opaque>(),
    ReadersOf<Layout::RGB888>(), ReadersOf<Layout::RGBA8888>(), ReadersOf<Layout::RGBA8888Words>(),
    ReadersOf<Layout::ALPHA8>(), ReadersOf<Layout::INDEX8>(),
};

Layout LayoutOf(const Source& s)
{
    switch (KindOf(s))
    {
        case SrcKind::RGB565: return Layout::RGB565;
        case SrcKind::RGB565A8: return s.hasAlpha ? Layout::RGB565A8 : Layout::RGB565A8Opaque;
        case SrcKind::RGB888: return Layout::RGB888;
        case SrcKind::ALPHA8: return Layout::ALPHA8;
        case SrcKind::INDEX8: return Layout::INDEX8;
        case SrcKind::RGBA8888: break;
    }
    return kLittleEndian && Aligned4(s.pixels) && (SourceStride(s) & 3) == 0 ? Layout::RGBA8888Words : Layout::RGBA8888;
}

bool HasNoAlpha(Layout l)
{
    return l == Layout::RGB565 || l == Layout::RGB565A8Opaque || l == Layout::RGB888 ||
           l == Layout::INDEX8;
}

// The walk of `s` with its flips. They undo Tiled's order (transpose, then H,
// then V), so V applies first, then H, then D. A transpose only makes sense
// for a square source; Tiled sets it only on tiles, which are square.
// Anything else keeps its orientation.
Walk WalkOf(const Source& s)
{
    const int32_t bpp = s.bytesPerPixel, stride = SourceStride(s);
    const bool transposed = s.flipD && s.width == s.height;
    Walk w;
    w.at = s.pixels;
    w.palette = s.palette;
    w.incX = transposed ? stride : bpp;
    w.incY = transposed ? bpp : stride;
    if (s.flipV)
    {
        w.at += static_cast<ptrdiff_t>(s.height - 1) * w.incY;
        w.incY = -w.incY;
    }
    if (s.flipH)
    {
        w.at += static_cast<ptrdiff_t>(s.width - 1) * w.incX;
        w.incX = -w.incX;
    }
    return w;
}

// ============================================================================
// Writing
// ============================================================================

template <ColorFormat F>
constexpr int32_t kBytes = F == ColorFormat::RGB565     ? 2
                           : F == ColorFormat::ARGB8888 ? 4
                                                        : 3;

// Red and blue changed over, as ARGB8888 has them.
inline uint32_t SwapRedBlue(Px v)
{
    return ((v & 0xFFu) << 16) | (v & 0xFF00u) | ((v >> 16) & 0xFFu);
}

inline uint16_t Stored565(Px v)
{
    return ToMemory565(static_cast<uint16_t>(((v << 8) & 0xF800u) | ((v >> 5) & 0x7E0u) | ((v >> 19) & 0x1Fu)));
}

template <ColorFormat F>
[[gnu::always_inline]] inline void PutPx(uint8_t* d, Px v)
{
    if constexpr (F == ColorFormat::RGB565)
    {
        const uint16_t c = Stored565(v);
        std::memcpy(__builtin_assume_aligned(d, 2), &c, 2);
    }
    else if constexpr (F == ColorFormat::RGB888)
    {
        d[0] = static_cast<uint8_t>(v);
        d[1] = static_cast<uint8_t>(v >> 8);
        d[2] = static_cast<uint8_t>(v >> 16);
    }
    else if constexpr (F == ColorFormat::ARGB8888)
    {
        StoreWord(d, SwapRedBlue(v) | kOpaque);
    }
    else
    {
        DekiPixel::StoreU16(d, Stored565(v));
        d[2] = 255;
    }
}

// Div255 of the two 16-bit sums in one word, each at most 255 * 255.
inline uint32_t Div255Pair(uint32_t x)
{
    return ((x + 0x00010001u + ((x >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
}

// A colour to be blended at one alpha, its part of the sum worked out: the
// same for every pixel it is laid on.
struct Laid
{
    // Red and blue (blue and red for ARGB8888) times the alpha, 16 bits each.
    uint32_t rb = 0;
    uint32_t g = 0;
    uint32_t a = 0;
};

template <ColorFormat F>
[[gnu::always_inline]] inline Laid LaidAt(Px v, uint32_t a)
{
    const uint32_t s = F == ColorFormat::ARGB8888 ? SwapRedBlue(v) : v;
    return { (s & 0x00FF00FFu) * a, ((s >> 8) & 0xFFu) * a, a };
}

// It over the target pixel at d, its alpha 1 to 254, each channel
// Div255(source * a + target * (255 - a)). Red and blue go together, 16 bits
// of a word each.
template <ColorFormat F>
[[gnu::always_inline]] inline void LayPx(uint8_t* d, const Laid& s)
{
    const uint32_t inv = 255u - s.a;
    if constexpr (F == ColorFormat::RGB888)
    {
        const uint32_t rb = Div255Pair(s.rb + (d[0] | (static_cast<uint32_t>(d[2]) << 16)) * inv);
        d[1] = Div255(s.g + d[1] * inv);
        d[0] = static_cast<uint8_t>(rb);
        d[2] = static_cast<uint8_t>(rb >> 16);
    }
    else if constexpr (F == ColorFormat::ARGB8888)
    {
        const uint32_t under = LoadWord(d);
        const uint32_t rb = Div255Pair(s.rb + (under & 0x00FF00FFu) * inv);
        const uint32_t g = Div255(s.g + ((under >> 8) & 0xFFu) * inv);
        StoreWord(d, kOpaque | rb | (g << 8));
    }
    else
    {
        // At an even address on RGB565, at any on RGB565A8.
        const Px under = ReadPx<F == ColorFormat::RGB565 ? Layout::RGB565 : Layout::RGB565A8Opaque>(d, 0);
        const uint32_t rb = Div255Pair(s.rb + (under & 0x00FF00FFu) * inv);
        const uint32_t g = Div255(s.g + ((under >> 8) & 0xFFu) * inv);
        const uint16_t stored = Stored565(rb | (g << 8));
        if constexpr (F == ColorFormat::RGB565)
        {
            std::memcpy(__builtin_assume_aligned(d, 2), &stored, 2);
        }
        else
        {
            DekiPixel::StoreU16(d, stored);
            d[2] = AlphaUnion(static_cast<uint8_t>(s.a), d[2]);
        }
    }
}

template <ColorFormat F>
[[gnu::always_inline]] inline void BlendPx(uint8_t* d, Px v, uint32_t a)
{
    LayPx<F>(d, LaidAt<F>(v, a));
}

// Every pixel opaque, whatever its alpha says.
template <ColorFormat F>
[[gnu::noinline]] void WriteOpaque(uint8_t* d, const Px* v, int32_t n)
{
    if constexpr (F == ColorFormat::RGB888 && kLittleEndian)
    {
        for (; n > 0 && !Aligned4(d); --n, d += 3)
        {
            PutPx<F>(d, *v++);
        }
        // Four pixels as three words.
        for (; n >= 4; n -= 4, d += 12, v += 4)
        {
            const Px b = v[1], c = v[2];
            StoreWord(d, (v[0] & kColour) | (b << 24));
            StoreWord(d + 4, ((b >> 8) & 0xFFFFu) | (c << 16));
            StoreWord(d + 8, ((c >> 16) & 0xFFu) | (v[3] << 8));
        }
    }
    for (; n > 0; --n, d += kBytes<F>)
    {
        PutPx<F>(d, *v++);
    }
}

// Each pixel at its own alpha.
template <ColorFormat F>
[[gnu::noinline]] void WriteBlended(uint8_t* d, const Px* v, int32_t n)
{
    for (const Px* const end = v + n; v < end; ++v, d += kBytes<F>)
    {
        const uint32_t a = *v >> 24;
        if (a == 255)
        {
            PutPx<F>(d, *v);
        }
        else if (a != 0)
        {
            BlendPx<F>(d, *v, a);
        }
    }
}

// Every pixel at one alpha (1 to 254), whatever its own says.
template <ColorFormat F>
[[gnu::noinline]] void WriteFaded(uint8_t* d, const Px* v, int32_t n, uint32_t a)
{
    for (const Px* const end = v + n; v < end; ++v, d += kBytes<F>)
    {
        BlendPx<F>(d, *v, a);
    }
}

// Pixels opaque where their alpha exceeds the threshold at (x, y), and not
// drawn elsewhere. 255 always passes: the matrix tops out at 252.
template <ColorFormat F>
[[gnu::noinline]] void WriteDithered(uint8_t* d, const Px* v, int32_t n, int32_t x, int32_t y)
{
    for (const Px* const end = v + n; v < end; ++v, ++x, d += kBytes<F>)
    {
        if ((*v >> 24) > BayerThreshold(x, y))
        {
            PutPx<F>(d, *v);
        }
    }
}

// One opaque colour.
template <ColorFormat F>
void WriteFill(uint8_t* d, Px v, int32_t n)
{
    uint8_t pixel[4] __attribute__((aligned(4)));
    PutPx<F>(pixel, v);
    FillPixels(d, n, pixel, kBytes<F>);
}

// One colour at one alpha (1 to 254).
template <ColorFormat F>
[[gnu::noinline]] void WriteFadedFill(uint8_t* d, Px v, int32_t n, uint32_t a)
{
    const Laid laid = LaidAt<F>(v, a);
    for (const uint8_t* const end = d + static_cast<size_t>(n) * kBytes<F>; d < end; d += kBytes<F>)
    {
        LayPx<F>(d, laid);
    }
}

struct Writers
{
    int32_t bytes;
    void (*opaque)(uint8_t* d, const Px* v, int32_t n);
    void (*blended)(uint8_t* d, const Px* v, int32_t n);
    void (*faded)(uint8_t* d, const Px* v, int32_t n, uint32_t a);
    void (*dithered)(uint8_t* d, const Px* v, int32_t n, int32_t x, int32_t y);
    void (*fill)(uint8_t* d, Px v, int32_t n);
    void (*fadedFill)(uint8_t* d, Px v, int32_t n, uint32_t a);
};

template <ColorFormat F>
constexpr Writers kWritersOf = { kBytes<F>,         &WriteOpaque<F>, &WriteBlended<F>,  &WriteFaded<F>,
                                 &WriteDithered<F>, &WriteFill<F>,   &WriteFadedFill<F> };

const Writers& WritersOf(ColorFormat format)
{
    switch (format)
    {
        case ColorFormat::RGB565: return kWritersOf<ColorFormat::RGB565>;
        case ColorFormat::RGB888: return kWritersOf<ColorFormat::RGB888>;
        case ColorFormat::ARGB8888: return kWritersOf<ColorFormat::ARGB8888>;
        case ColorFormat::RGB565A8: return kWritersOf<ColorFormat::RGB565A8>;
    }
    return kWritersOf<ColorFormat::RGB565>;
}

// ============================================================================
// What happens to a pixel in between
// ============================================================================

[[gnu::noinline]] void DropKey(Px* v, int32_t n, Px key)
{
    for (const Px* const end = v + n; v < end; ++v)
    {
        if ((*v & kColour) == key)
        {
            *v = 0;
        }
    }
}

struct Paint
{
    const Writers& out;
    BlitParams p;
    Px key;

    Paint(ColorFormat format, const BlitParams& params)
        : out(WritersOf(format)),
          p(params),
          key(MakePx(params.keyR, params.keyG, params.keyB, 0))
    {
    }

    Px Tinted(Px v) const
    {
        return MakePx(Div255((v & 0xFFu) * p.tintR), Div255(((v >> 8) & 0xFFu) * p.tintG),
                      Div255(((v >> 16) & 0xFFu) * p.tintB), v >> 24);
    }

    // Whether anything is done to a pixel before it is written.
    bool Changes() const { return p.hasKey || p.hasTint || p.hasAlphaTint; }

    // The last colour tinted is remembered: most pixels are the one before's.
    [[gnu::noinline]] void Tint(Px* v, int32_t n) const
    {
        Px from = 0, to = 0;
        for (const Px* const end = v + n; v < end; ++v)
        {
            const Px c = *v & kColour;
            if (c != from)
            {
                from = c;
                to = Tinted(c);
            }
            *v = to | (*v & kOpaque);
        }
    }

    [[gnu::noinline]] void Fade(Px* v, int32_t n) const
    {
        const uint32_t by = p.tintA;
        for (const Px* const end = v + n; v < end; ++v)
        {
            *v = (*v & kColour) | (static_cast<uint32_t>(Div255((*v >> 24) * by)) << 24);
        }
    }

    // A span read into `v` onto the target at d, its first pixel (x, y).
    // `opaque` when every alpha in it is 255.
    void Draw(uint8_t* d, Px* v, int32_t n, int32_t x, int32_t y, bool opaque) const
    {
        // The key is compared against the untinted colour.
        if (p.hasKey)
        {
            DropKey(v, n, key);
            opaque = false;
        }
        if (p.hasTint)
        {
            Tint(v, n);
        }
        if (opaque && !p.dither)
        {
            if (p.hasAlphaTint)
            {
                out.faded(d, v, n, p.tintA);
            }
            else
            {
                out.opaque(d, v, n);
            }
            return;
        }
        if (p.hasAlphaTint)
        {
            Fade(v, n);
        }
        if (p.dither)
        {
            out.dithered(d, v, n, x, y);
        }
        else
        {
            out.blended(d, v, n);
        }
    }

    // `n` pixels that are all v.
    void DrawSame(uint8_t* d, Px v, int32_t n, int32_t x, int32_t y) const
    {
        uint32_t a = v >> 24;
        if (n <= 0 || a == 0 || (p.hasKey && (v & kColour) == key))
        {
            return;
        }
        if (p.hasTint)
        {
            v = Tinted(v);
        }
        if (p.hasAlphaTint)
        {
            a = Div255(a * p.tintA);
        }
        if (a == 0)
        {
            return;
        }
        if (a == 255)
        {
            out.fill(d, v, n);
        }
        else if (!p.dither)
        {
            out.fadedFill(d, v, n, a);
        }
        else
        {
            Px span[kSpan];
            std::fill_n(span, std::min(n, kSpan), (v & kColour) | (a << 24));
            for (int32_t i = 0; i < n; i += kSpan)
            {
                out.dithered(d + static_cast<size_t>(i) * out.bytes, span, std::min(n - i, kSpan), x + i, y);
            }
        }
    }
};

// An alpha-only source is white, so its colour is the tint itself
// (Div255(255 * t) is t): it is read in that colour, and neither tinted nor
// keyed pixel by pixel. False when its white is the key, and nothing shows.
bool PaintAlphaOnly(Paint& paint, Walk& w)
{
    if (paint.p.hasKey && paint.key == kColour)
    {
        return false;
    }
    w.colour = MakePx(paint.p.tintR, paint.p.tintG, paint.p.tintB, 0);
    paint.p.hasKey = false;
    paint.p.hasTint = false;
    return true;
}

// ============================================================================
// Read and written in one loop
// ============================================================================
//
// The commonest blits skip the span: a pixel goes from the source straight to
// the target, and a clear one is passed over before its colour is looked at.
// One template for every pair of formats and every way of walking the source.

// The ways of walking: Next is the address of the next pixel.
struct StraightWalk
{
    const uint8_t* p;
    int32_t inc;

    [[gnu::always_inline]] const uint8_t* Next()
    {
        const uint8_t* const at = p;
        p += inc;
        return at;
    }
};

struct SteppedWalk
{
    const uint8_t* at;
    int32_t inc;
    uint32_t sx, step;

    [[gnu::always_inline]] const uint8_t* Next()
    {
        const uint8_t* const p = at + static_cast<int32_t>(sx >> 16) * inc;
        sx += step;
        return p;
    }
};

struct TurnedWalk
{
    const uint8_t* at;
    int32_t incX, incY;
    uint32_t sx, sy, dx, dy;

    [[gnu::always_inline]] const uint8_t* Next()
    {
        const uint8_t* const p = at + (static_cast<int32_t>(sx) >> 16) * incX + (static_cast<int32_t>(sy) >> 16) * incY;
        sx += dx;
        sy += dy;
        return p;
    }
};

template <typename W>
[[gnu::always_inline]] inline W WalkAs(const Walk& w)
{
    if constexpr (std::is_same_v<W, StraightWalk>)
    {
        return { w.at, w.incX };
    }
    else if constexpr (std::is_same_v<W, SteppedWalk>)
    {
        return { w.at, w.incX, static_cast<uint32_t>(w.sx), static_cast<uint32_t>(w.dx) };
    }
    else
    {
        return { w.at,
                 w.incX,
                 w.incY,
                 static_cast<uint32_t>(w.sx),
                 static_cast<uint32_t>(w.sy),
                 static_cast<uint32_t>(w.dx),
                 static_cast<uint32_t>(w.dy) };
    }
}

template <Layout L>
constexpr bool kHasAlpha =
    L == Layout::RGB565A8 || L == Layout::RGBA8888 || L == Layout::RGBA8888Words || L == Layout::ALPHA8;

template <Layout L>
[[gnu::always_inline]] inline uint32_t AlphaAt(const uint8_t* p)
{
    return L == Layout::RGB565A8 ? p[2] : L == Layout::ALPHA8 ? p[0] : 255u;
}

// The source pixel at p as an RGB565 target stores it.
template <Layout L>
[[gnu::always_inline]] inline uint16_t StoredAt(const uint8_t* p, [[maybe_unused]] Given<L> colour)
{
    if constexpr (L == Layout::RGB565)
    {
        uint16_t v;
        std::memcpy(&v, __builtin_assume_aligned(p, 2), 2);
        return v;
    }
    else if constexpr (L == Layout::RGB565A8)
    {
        return DekiPixel::LoadU16(p);
    }
    else if constexpr (L == Layout::RGB888)
    {
        return ToMemory565(static_cast<uint16_t>(((p[0] & 0xF8u) << 8) | ((p[1] & 0xFCu) << 3) | (p[2] >> 3)));
    }
    else
    {
        return Stored565(ReadPx<L>(p, colour));
    }
}

// The source pixel at p, opaque, onto the target at d. The same bytes are
// copied, not taken apart and put together again.
template <Layout L, ColorFormat F>
[[gnu::always_inline]] inline void CopyPx(uint8_t* d, const uint8_t* p, [[maybe_unused]] Given<L> colour)
{
    constexpr bool kFrom565 = L == Layout::RGB565 || L == Layout::RGB565A8;
    if constexpr (L == Layout::RGB565 && F == ColorFormat::RGB565)
    {
        std::memcpy(__builtin_assume_aligned(d, 2), __builtin_assume_aligned(p, 2), 2);
    }
    else if constexpr (kFrom565 && F == ColorFormat::RGB565A8)
    {
        d[0] = p[0];
        d[1] = p[1];
        d[2] = 255;
    }
    else if constexpr (L == Layout::RGB565A8 && F == ColorFormat::RGB565)
    {
        const uint16_t v = DekiPixel::LoadU16(p);
        std::memcpy(__builtin_assume_aligned(d, 2), &v, 2);
    }
    else if constexpr (L == Layout::RGB888 && F == ColorFormat::RGB888)
    {
        d[0] = p[0];
        d[1] = p[1];
        d[2] = p[2];
    }
    else if constexpr (L == Layout::RGB565 && F == ColorFormat::ARGB8888)
    {
        uint16_t stored;
        std::memcpy(&stored, __builtin_assume_aligned(p, 2), 2);
        const uint32_t v = DekiPixel::FromMemory565(stored);
        StoreWord(d, kOpaque | ((v << 8) & 0xF80000u) | ((v << 5) & 0xFC00u) | ((v << 3) & 0xF8u));
    }
    else if constexpr (L == Layout::RGB888 && F == ColorFormat::ARGB8888)
    {
        StoreWord(d, kOpaque | (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[2]);
    }
    else if constexpr (F == ColorFormat::RGB565)
    {
        const uint16_t v = StoredAt<L>(p, colour);
        std::memcpy(__builtin_assume_aligned(d, 2), &v, 2);
    }
    else
    {
        PutPx<F>(d, ReadPx<L>(p, colour));
    }
}

// RegisterIndexedRow, for rows at least this long: up to 15 pixels go by before
// one is on 16 bytes.
IndexedRowFn s_IndexedRow = nullptr;
constexpr int32_t kIndexedRowPixels = 48;

// Opaque pixels, nothing done to them.
template <Layout L, ColorFormat F, typename W>
[[gnu::noinline]] void CopyLoop(uint8_t* d, const Walk& walk, int32_t n)
{
    W w = WalkAs<W>(walk);
    const Given<L> colour = GivenBy<L>(walk);
    constexpr bool kSame = L == Layout::RGB888 && F == ColorFormat::RGB888;
    if constexpr (kLittleEndian && L == Layout::INDEX8 && F == ColorFormat::RGB888 && std::is_same_v<W, StraightWalk>)
    {
        // Large pictures are drawn like this out of slow memory: four indexes
        // in one read, as three words.
        if (w.inc == 1)
        {
            // Whole words of the target, wherever in a word the picture is
            // then: one that slides is at any of the four places.
            for (; n > 0 && !Aligned4(d); --n, d += 3)
            {
                CopyPx<L, F>(d, w.Next(), colour);
            }
            if (s_IndexedRow && n >= kIndexedRowPixels)
            {
                for (; (reinterpret_cast<uintptr_t>(d) & 15u) != 0; --n, d += 3)
                {
                    CopyPx<L, F>(d, w.Next(), colour);
                }
                const int32_t drawn = s_IndexedRow(w.p, colour, d, n);
                w.p += drawn;
                d += drawn * 3;
                n -= drawn;
            }
            const uint8_t* p = w.p;
            // The colour an index names, four bytes each, by where the index
            // is in the word: one shift and one mask. Their highest byte is 0
            // (Source::palette), so nothing of it is masked out.
            const uint8_t* const colours = reinterpret_cast<const uint8_t*>(colour);
            const auto four = [colours](uint32_t i, uint8_t* to) __attribute__((always_inline))
            {
                const uint32_t v0 = LoadWord(colours + ((i << 2) & 0x3FCu));
                const uint32_t v1 = LoadWord(colours + ((i >> 6) & 0x3FCu));
                const uint32_t v2 = LoadWord(colours + ((i >> 14) & 0x3FCu));
                const uint32_t v3 = LoadWord(colours + ((i >> 22) & 0x3FCu));
                StoreWord(to, v0 | (v1 << 24));
                StoreWord(to + 4, (v1 >> 8) | (v2 << 16));
                StoreWord(to + 8, (v2 >> 16) | (v3 << 8));
            };
            if (Aligned4(p))
            {
                for (; n >= 16; n -= 16, p += 16, d += 48)
                {
                    four(LoadWord(p), d);
                    four(LoadWord(p + 4), d + 12);
                    four(LoadWord(p + 8), d + 24);
                    four(LoadWord(p + 12), d + 36);
                }
                for (; n >= 4; n -= 4, p += 4, d += 12)
                {
                    four(LoadWord(p), d);
                }
            }
            else if (n >= 4)
            {
                // Four indexes are the end of one word and the start of the
                // next, which is read once.
                const uint32_t past = (reinterpret_cast<uintptr_t>(p) & 3u) * 8u;
                const uint8_t* at = p - past / 8u;
                uint32_t before = LoadWord(at);
                const auto next = [&]() __attribute__((always_inline))
                {
                    at += 4;
                    const uint32_t after = LoadWord(at);
                    const uint32_t i = (before >> past) | (after << (32u - past));
                    before = after;
                    return i;
                };
                for (; n >= 16; n -= 16, p += 16, d += 48)
                {
                    four(next(), d);
                    four(next(), d + 12);
                    four(next(), d + 24);
                    four(next(), d + 36);
                }
                for (; n >= 4; n -= 4, p += 4, d += 12)
                {
                    four(next(), d);
                }
            }
            w.p = p;
        }
    }
    if constexpr (kLittleEndian && !kSame && kBytes<F> == 3)
    {
        for (; n > 0 && !Aligned4(d); --n, d += 3)
        {
            CopyPx<L, F>(d, w.Next(), colour);
        }
        for (; n >= 4; n -= 4, d += 12)
        {
            // Four pixels as three words.
            const uint8_t *const p0 = w.Next(), *const p1 = w.Next(), *const p2 = w.Next(), *const p3 = w.Next();
            if constexpr (F == ColorFormat::RGB565A8)
            {
                const uint32_t v0 = StoredAt<L>(p0, colour), v1 = StoredAt<L>(p1, colour);
                const uint32_t v2 = StoredAt<L>(p2, colour), v3 = StoredAt<L>(p3, colour);
                StoreWord(d, v0 | 0xFF0000u | (v1 << 24));
                StoreWord(d + 4, (v1 >> 8) | 0xFF00u | (v2 << 16));
                StoreWord(d + 8, 0xFFu | (v3 << 8) | kOpaque);
            }
            else
            {
                const Px v0 = ReadPx<L>(p0, colour), v1 = ReadPx<L>(p1, colour);
                const Px v2 = ReadPx<L>(p2, colour), v3 = ReadPx<L>(p3, colour);
                StoreWord(d, (v0 & kColour) | (v1 << 24));
                StoreWord(d + 4, ((v1 >> 8) & 0xFFFFu) | (v2 << 16));
                StoreWord(d + 8, ((v2 >> 16) & 0xFFu) | (v3 << 8));
            }
        }
    }
    for (const uint8_t* const end = d + static_cast<size_t>(n) * kBytes<F>; d != end; d += kBytes<F>)
    {
        CopyPx<L, F>(d, w.Next(), colour);
    }
}

// Each pixel at its own alpha, nothing else done to it.
template <Layout L, ColorFormat F, typename W>
[[gnu::noinline]] void BlendLoop(uint8_t* d, const Walk& walk, int32_t n)
{
    W w = WalkAs<W>(walk);
    const Given<L> colour = GivenBy<L>(walk);
    for (const uint8_t* const end = d + static_cast<size_t>(n) * kBytes<F>; d != end; d += kBytes<F>)
    {
        const uint8_t* const p = w.Next();
        if constexpr (L == Layout::RGBA8888Words)
        {
            const Px v = LoadWord(p);
            const uint32_t a = v >> 24;
            if (a == 255)
            {
                PutPx<F>(d, v);
            }
            else if (a != 0)
            {
                BlendPx<F>(d, v, a);
            }
        }
        else
        {
            const uint32_t a = AlphaAt<L>(p);
            if (a == 255)
            {
                CopyPx<L, F>(d, p, colour);
            }
            else if (a != 0)
            {
                BlendPx<F>(d, ReadPx<L>(p, colour), a);
            }
        }
    }
}

// What PaintLoop does to a pixel.
struct PaintArgs
{
    // No pixel's colour when there is no key.
    Px key;
    bool tints;
    uint32_t tintR, tintG, tintB, tintA;
};

[[gnu::always_inline]] inline Px TintPx(Px v, uint32_t r, uint32_t g, uint32_t b)
{
    return MakePx(Div255((v & 0xFFu) * r), Div255(((v >> 8) & 0xFFu) * g), Div255(((v >> 16) & 0xFFu) * b), 0);
}

// A colour as the target stores it: what PutStored writes.
template <ColorFormat F>
[[gnu::always_inline]] inline uint32_t StoredOf(Px v)
{
    return F == ColorFormat::ARGB8888 ? SwapRedBlue(v) | kOpaque : F == ColorFormat::RGB888 ? v : Stored565(v);
}

template <ColorFormat F>
[[gnu::always_inline]] inline void PutStored(uint8_t* d, uint32_t stored)
{
    if constexpr (F == ColorFormat::RGB565)
    {
        const uint16_t v = static_cast<uint16_t>(stored);
        std::memcpy(__builtin_assume_aligned(d, 2), &v, 2);
    }
    else if constexpr (F == ColorFormat::ARGB8888)
    {
        StoreWord(d, stored);
    }
    else if constexpr (F == ColorFormat::RGB888)
    {
        PutPx<F>(d, stored);
    }
    else
    {
        DekiPixel::StoreU16(d, static_cast<uint16_t>(stored));
        d[2] = 255;
    }
}

// The rows PaintLoop draws in one call, `pitch` target bytes apart: a small
// picture's rows (a particle's) are so short that starting each anew took as
// long as its pixels. A row walks from `at` plus incY bytes a source row.
struct PaintRows
{
    int32_t count = 1;
    size_t pitch = 0;
    const uint8_t* at = nullptr;
    int32_t incY = 0;
    uint32_t sy = 0, step = 0;
};

// Each pixel keyed, tinted and faded. What the last source colour came to is
// remembered: most pixels are the one before's.
template <Layout L, ColorFormat F, typename W>
[[gnu::noinline]] void PaintLoop(uint8_t* d, const Walk& walk, int32_t n, const PaintArgs& args, const PaintRows& rows)
{
    const W first = WalkAs<W>(walk);
    const Given<L> colour = GivenBy<L>(walk);
    const uint32_t fade = args.tintA;
    // The source colour as it is read, never one a pixel has.
    uint32_t from = ~0u;
    Px to = 0;
    uint32_t stored = 0;
    Laid laid;
    bool isKey = false;
    if constexpr (L == Layout::ALPHA8)
    {
        // Every pixel's, its tint in it already (PaintAlphaOnly).
        to = colour;
        stored = StoredOf<F>(to);
    }
    uint8_t* row = d;
    uint32_t sy = rows.sy;
    for (int32_t left = rows.count; left > 0; --left, row += rows.pitch, sy += rows.step)
    {
        W w = first;
        if (rows.at)
        {
            w.at = rows.at + static_cast<int32_t>(sy >> 16) * rows.incY;
        }
        d = row;
        for (const uint8_t* const end = row + static_cast<size_t>(n) * kBytes<F>; d != end; d += kBytes<F>)
        {
            const uint8_t* const p = w.Next();
            uint32_t a = fade, raw = 0;
            if constexpr (L == Layout::RGBA8888Words)
            {
                const Px v = LoadWord(p);
                raw = v & kColour;
                a = Div255((v >> 24) * fade);
            }
            else if constexpr (kHasAlpha<L>)
            {
                a = AlphaAt<L>(p);
                if (a == 0)
                {
                    continue;
                }
                a = Div255(a * fade);
            }
            if (a == 0)
            {
                continue;
            }
            if constexpr (L != Layout::ALPHA8)
            {
                if constexpr (L == Layout::RGB565 || L == Layout::RGB565A8)
                {
                    raw = StoredAt<L>(p, colour);
                }
                else if constexpr (L == Layout::RGB888 || L == Layout::INDEX8)
                {
                    raw = ReadPx<L>(p, colour);
                }
                if (raw != from)
                {
                    from = raw;
                    to = ReadPx<L>(p, colour) & kColour;
                    isKey = to == args.key;
                    if (args.tints)
                    {
                        to = TintPx(to, args.tintR, args.tintG, args.tintB);
                    }
                    stored = StoredOf<F>(to);
                    laid.a = 0;
                }
                if (isKey)
                {
                    continue;
                }
            }
            if (a == 255)
            {
                PutStored<F>(d, stored);
            }
            else
            {
                if (a != laid.a)
                {
                    laid = LaidAt<F>(to, a);
                }
                LayPx<F>(d, laid);
            }
        }
    }
}

// BlendLoop where a source pixel covers two or more of the target's: each is
// read once.
template <Layout L, ColorFormat F>
[[gnu::noinline]] void BlendRepeated(uint8_t* d, const Walk& walk, int32_t n)
{
    const Given<L> colour = GivenBy<L>(walk);
    const uint32_t step = static_cast<uint32_t>(walk.dx);
    uint32_t sx = static_cast<uint32_t>(walk.sx);
    const uint8_t* const end = d + static_cast<size_t>(n) * kBytes<F>;
    while (d != end)
    {
        const uint32_t column = sx >> 16;
        const Px v = ReadPx<L>(walk.at + static_cast<int32_t>(column) * walk.incX, colour);
        const uint32_t a = v >> 24, stored = StoredOf<F>(v);
        const Laid laid = LaidAt<F>(v, a);
        do
        {
            if (a == 255)
            {
                PutStored<F>(d, stored);
            }
            else if (a != 0)
            {
                LayPx<F>(d, laid);
            }
            d += kBytes<F>;
            sx += step;
        } while (d != end && (sx >> 16) == column);
    }
}

using LoopFn = void (*)(uint8_t* d, const Walk& w, int32_t n);
using PaintFn = void (*)(uint8_t* d, const Walk& w, int32_t n, const PaintArgs& args, const PaintRows& rows);

struct Loops
{
    // Every pixel opaque, whatever its alpha says.
    LoopFn copyStraight, copyStepped, copyTurned;
    // At its own alpha; none where the layout has none.
    LoopFn blendStraight, blendStepped, blendRepeated, blendTurned;
    PaintFn paintStepped, paintTurned;
};

template <Layout L, ColorFormat F>
constexpr Loops LoopsOf()
{
    if constexpr (kHasAlpha<L>)
    {
        return { &CopyLoop<L, F, StraightWalk>, &CopyLoop<L, F, SteppedWalk>, nullptr, &BlendLoop<L, F, StraightWalk>,
                 &BlendLoop<L, F, SteppedWalk>,
                 // An alpha is all there is to read of an alpha-only source.
                 L == Layout::ALPHA8 ? &BlendLoop<L, F, SteppedWalk> : &BlendRepeated<L, F>,
                 &BlendLoop<L, F, TurnedWalk>, &PaintLoop<L, F, SteppedWalk>, &PaintLoop<L, F, TurnedWalk> };
    }
    else
    {
        return { &CopyLoop<L, F, StraightWalk>,
                 &CopyLoop<L, F, SteppedWalk>,
                 &CopyLoop<L, F, TurnedWalk>,
                 nullptr,
                 nullptr,
                 nullptr,
                 nullptr,
                 &PaintLoop<L, F, SteppedWalk>,
                 &PaintLoop<L, F, TurnedWalk> };
    }
}

// The loops of a pair, or nullptr for the rare layouts (an RGB565A8 picture
// that says it is opaque, RGBA8888 at an odd address), which go by the span.
template <ColorFormat F>
const Loops* LoopsOnto(Layout layout)
{
    static constexpr Loops k565 = LoopsOf<Layout::RGB565, F>();
    static constexpr Loops k565A8 = LoopsOf<Layout::RGB565A8, F>();
    static constexpr Loops k888 = LoopsOf<Layout::RGB888, F>();
    static constexpr Loops k8888 = LoopsOf<Layout::RGBA8888Words, F>();
    static constexpr Loops kA8 = LoopsOf<Layout::ALPHA8, F>();
    static constexpr Loops kI8 = LoopsOf<Layout::INDEX8, F>();
    switch (layout)
    {
        case Layout::RGB565: return &k565;
        case Layout::RGB565A8: return &k565A8;
        case Layout::RGB888: return &k888;
        case Layout::RGBA8888Words: return &k8888;
        case Layout::ALPHA8: return &kA8;
        case Layout::INDEX8: return &kI8;
        default: return nullptr;
    }
}

const Loops* LoopsFor(Layout layout, ColorFormat format)
{
    switch (format)
    {
        case ColorFormat::RGB565: return LoopsOnto<ColorFormat::RGB565>(layout);
        case ColorFormat::RGB888: return LoopsOnto<ColorFormat::RGB888>(layout);
        case ColorFormat::ARGB8888: return LoopsOnto<ColorFormat::ARGB8888>(layout);
        case ColorFormat::RGB565A8: return LoopsOnto<ColorFormat::RGB565A8>(layout);
    }
    return nullptr;
}

PaintArgs ArgsOf(const Paint& paint)
{
    const BlitParams& p = paint.p;
    return { p.hasKey ? paint.key : ~0u, p.hasTint, p.tintR, p.tintG, p.tintB, p.hasAlphaTint ? p.tintA : 255u };
}

// A part of a row whose pixels are known without reading them.
struct Run
{
    enum class Is : uint8_t
    {
        Clear,
        Opaque,
        OneColour
    };
    int32_t start, end;
    Is is;
    Px colour;
};

}  // namespace

// ============================================================================
// The blits
// ============================================================================

void PipelineScaled(const Source& source, uint8_t* target, int32_t targetWidth, ColorFormat format, int32_t destX,
                    int32_t destY, int32_t destWidth, int32_t destHeight, const BlitBounds& b, const BlitParams& p)
{
    Paint paint(format, p);
    Walk walk = WalkOf(source);
    const Layout layout = LayoutOf(source);
    if (layout == Layout::ALPHA8 && !PaintAlphaOnly(paint, walk))
    {
        return;
    }
    const Readers& read = kReaders[static_cast<size_t>(layout)];
    const bool opaque = HasNoAlpha(layout);
    const bool oneToOne = destWidth == source.width && destHeight == source.height;
    const bool flips = source.flipH || source.flipV || source.flipD;
    const uint32_t xStep = (static_cast<uint32_t>(source.width) << 16) / static_cast<uint32_t>(destWidth);
    const uint32_t yStep = (static_cast<uint32_t>(source.height) << 16) / static_cast<uint32_t>(destHeight);
    const bool straight = xStep == 0x10000u;
    const int32_t bytes = paint.out.bytes;
    const size_t pitch = static_cast<size_t>(targetWidth) * static_cast<size_t>(bytes);
    const uint8_t* const firstRow = walk.at;

    // Every target pixel written, with nothing of what was there: a source
    // row that covers more than one target row is drawn once and copied.
    const bool covers = opaque && !paint.p.hasKey && !paint.p.hasAlphaTint;
    const bool oneRow = source.uniformColumns && !source.flipD;
    // Every source pixel of a row the same: it is read once.
    const bool oneColumn = source.width == 1 || (source.uniformRows && !source.flipD);
    // The source's own bytes are the target's.
    const bool sameBytes = covers && !paint.p.hasTint && straight && layout == Layout::RGB888 &&
                           format == ColorFormat::RGB888 && walk.incX == 3;
    const Loops* const loops = paint.p.dither ? nullptr : LoopsFor(layout, format);

    // What the source says about its rows holds where it is drawn as it is.
    const bool known = oneToOne && !flips;
    const int16_t* const clear = known && !opaque ? source.clearRowSpans : nullptr;
    const UniformRun* const uniform = known && layout == Layout::RGB565A8 ? source.uniformRuns : nullptr;
    const int16_t* const solid = known && !opaque ? source.alphaRowSpans : nullptr;
    const int16_t* const unkeyed = known && paint.p.hasKey ? source.chromaRowSpans : nullptr;

    const int32_t rowPixels = b.endX - b.startX;
    if (rowPixels <= 0 || b.endY <= b.startY)
    {
        return;
    }
    if (loops && paint.Changes() && !covers && !oneColumn && !clear && !uniform && !solid && !unkeyed)
    {
        // Every row drawn the same way: all in one call.
        walk.dx = static_cast<int32_t>(xStep);
        walk.sx = static_cast<int32_t>(static_cast<uint32_t>(b.startX - destX) * xStep + ((xStep - 1) >> 1));
        const PaintRows rows = { b.endY - b.startY,
                                 pitch,
                                 firstRow,
                                 walk.incY,
                                 static_cast<uint32_t>(b.startY - destY) * yStep + ((yStep - 1) >> 1),
                                 yStep };
        loops->paintStepped(target + static_cast<size_t>(b.startY) * pitch +
                                static_cast<size_t>(b.startX) * static_cast<size_t>(bytes),
                            walk, rowPixels, ArgsOf(paint), rows);
        return;
    }
    int32_t lastY = -1;
    for (int32_t y = b.startY; y < b.endY; ++y)
    {
        const int32_t srcY =
            static_cast<int32_t>((static_cast<uint32_t>(y - destY) * yStep + ((yStep - 1) >> 1)) >> 16);
        uint8_t* const row = target + static_cast<size_t>(y) * pitch;
        uint8_t* const first = row + static_cast<size_t>(b.startX) * static_cast<size_t>(bytes);
        if (covers && lastY >= 0 && (oneRow || srcY == lastY))
        {
            std::memcpy(first, first - pitch, static_cast<size_t>(rowPixels) * static_cast<size_t>(bytes));
            continue;
        }
        lastY = srcY;
        const uint8_t* const srcRow = firstRow + static_cast<ptrdiff_t>(srcY) * walk.incY;
        if (oneColumn)
        {
            Walk one = walk;
            one.at = known && source.rowColors && layout == Layout::RGB565
                         ? reinterpret_cast<const uint8_t*>(source.rowColors + srcY)
                         : srcRow;
            Px v;
            read.straight(one, 1, &v);
            paint.DrawSame(first, v, rowPixels, b.startX, y);
            continue;
        }

        // Columns [x0, x1), read and drawn a span at a time.
        const auto pixels = [&](int32_t x0, int32_t x1, bool allOpaque, const Paint& with)
        {
            if (sameBytes)
            {
                std::memcpy(row + static_cast<size_t>(x0) * 3, srcRow + static_cast<ptrdiff_t>(x0 - destX) * 3,
                            static_cast<size_t>(x1 - x0) * 3);
                return;
            }
            if (x0 >= x1)
            {
                return;
            }
            Walk at = walk;
            if (loops)
            {
                uint8_t* const d = row + static_cast<size_t>(x0) * static_cast<size_t>(bytes);
                const bool changes = with.Changes();
                if (straight && !changes)
                {
                    at.at = srcRow + static_cast<ptrdiff_t>(x0 - destX) * walk.incX;
                    (allOpaque ? loops->copyStraight : loops->blendStraight)(d, at, x1 - x0);
                    return;
                }
                at.at = srcRow;
                at.dx = static_cast<int32_t>(xStep);
                at.sx = static_cast<int32_t>(static_cast<uint32_t>(x0 - destX) * xStep + ((xStep - 1) >> 1));
                if (changes)
                {
                    loops->paintStepped(d, at, x1 - x0, ArgsOf(with), PaintRows());
                }
                else
                {
                    (allOpaque          ? loops->copyStepped
                     : xStep <= 0x8000u ? loops->blendRepeated
                                        : loops->blendStepped)(d, at, x1 - x0);
                }
                return;
            }
            Px span[kSpan];
            for (int32_t n; x0 < x1; x0 += n)
            {
                n = std::min(x1 - x0, kSpan);
                uint8_t* const d = row + static_cast<size_t>(x0) * static_cast<size_t>(bytes);
                if (straight)
                {
                    at.at = srcRow + static_cast<ptrdiff_t>(x0 - destX) * walk.incX;
                    read.straight(at, n, span);
                }
                else
                {
                    at.at = srcRow;
                    at.dx = static_cast<int32_t>(xStep);
                    at.sx = static_cast<int32_t>(static_cast<uint32_t>(x0 - destX) * xStep + ((xStep - 1) >> 1));
                    read.stepped(at, n, span);
                }
                with.Draw(d, span, n, x0, y, allOpaque);
            }
        };

        if (unkeyed && unkeyed[srcY * 2] >= 0)
        {
            // Never the key inside the run, always outside it.
            Paint without = paint;
            without.p.hasKey = false;
            const int32_t x0 = std::clamp<int32_t>(destX + unkeyed[srcY * 2], b.startX, b.endX);
            const int32_t x1 = std::clamp<int32_t>(destX + unkeyed[srcY * 2 + 1], x0, b.endX);
            pixels(x0, x1, opaque, without);
            continue;
        }

        // The runs of the row that are known, left to right.
        Run runs[2];
        int32_t count = 0;
        const auto add = [&](int32_t start, int32_t end, Run::Is is, Px colour)
        {
            const int32_t x0 = std::clamp<int32_t>(destX + start, b.startX, b.endX);
            const int32_t x1 = std::clamp<int32_t>(destX + end, x0, b.endX);
            if (x1 > x0)
            {
                runs[count++] = { x0, x1, is, colour };
            }
        };
        if (clear)
        {
            add(clear[srcY * 2], clear[srcY * 2 + 1], Run::Is::Clear, 0);
        }
        if (uniform && uniform[srcY].start < uniform[srcY].end)
        {
            Px v;
            Walk one;
            one.at = reinterpret_cast<const uint8_t*>(&uniform[srcY].color);
            ReadStraight<Layout::RGB565>(one, 1, &v);
            add(uniform[srcY].start, uniform[srcY].end, Run::Is::OneColour, v);
        }
        else if (solid)
        {
            add(solid[srcY * 2], solid[srcY * 2 + 1], layout == Layout::ALPHA8 ? Run::Is::OneColour : Run::Is::Opaque,
                walk.colour | kOpaque);
        }
        if (count == 2 && runs[1].start < runs[0].start)
        {
            std::swap(runs[0], runs[1]);
        }
        int32_t x = b.startX;
        for (int32_t i = 0; i < count; ++i)
        {
            const Run& r = runs[i];
            pixels(x, r.start, opaque, paint);
            if (r.is == Run::Is::Opaque)
            {
                pixels(r.start, r.end, true, paint);
            }
            else if (r.is == Run::Is::OneColour)
            {
                paint.DrawSame(row + static_cast<size_t>(r.start) * static_cast<size_t>(bytes), r.colour,
                               r.end - r.start, r.start, y);
            }
            x = r.end;
        }
        pixels(x, b.endX, opaque, paint);
    }
}

void PipelineRotated(const Source& source, uint8_t* target, int32_t targetWidth, ColorFormat format,
                     const RotatedBlitArgs& a, const BlitParams& p)
{
    Paint paint(format, p);
    Walk walk = WalkOf(source);
    const Layout layout = LayoutOf(source);
    if (layout == Layout::ALPHA8 && !PaintAlphaOnly(paint, walk))
    {
        return;
    }
    // A stretched strip's every column (or row) is its one.
    if (source.stretchWidth > 0)
    {
        walk.incX = 0;
    }
    if (source.stretchHeight > 0)
    {
        walk.incY = 0;
    }
    walk.dx = a.dSxDx;
    walk.dy = a.dSyDx;
    const Readers& read = kReaders[static_cast<size_t>(layout)];
    const bool smooth = source.filter != Deki::TextureFilter::Point;
    SmoothSource around;
    around.width = static_cast<uint32_t>(DrawnWidth(source));
    around.height = static_cast<uint32_t>(DrawnHeight(source));
    around.hasKey = paint.p.hasKey;
    around.key = paint.key;
    if (smooth)
    {
        paint.p.hasKey = false;
    }
    // A smoothed picture fades out at its edges, whatever its layout.
    const bool opaque = !smooth && HasNoAlpha(layout);
    const Loops* const loops = smooth || paint.p.dither ? nullptr : LoopsFor(layout, format);
    const bool changes = paint.Changes();
    const PaintArgs args = ArgsOf(paint);
    // The walk of a smoothed one is in pixel centres, half a pixel in, and
    // starts one pixel before the picture.
    const int32_t half = smooth ? 0x8000 : 0;
    const int32_t before = smooth ? 0x10000 : 0;
    const uint32_t more = smooth ? 1 : 0;

    int32_t rowSx = a.rowSx - half, rowSy = a.rowSy - half;
    for (int32_t y = a.startY; y < a.endY; ++y, rowSx += a.dSxDy, rowSy += a.dSyDy)
    {
        int32_t k0, k1;
        if (!InsideRun(rowSx + before, rowSy + before, a, around.width + more, around.height + more, k0, k1))
        {
            continue;
        }
        uint8_t* const row =
            target + static_cast<size_t>(y) * static_cast<size_t>(targetWidth) * static_cast<size_t>(paint.out.bytes);
        if (loops)
        {
            walk.sx = StepsAlong(rowSx, a.dSxDx, k0);
            walk.sy = StepsAlong(rowSy, a.dSyDx, k0);
            uint8_t* const d = row + static_cast<size_t>(a.startX + k0) * static_cast<size_t>(paint.out.bytes);
            if (changes)
            {
                loops->paintTurned(d, walk, k1 - k0, args, PaintRows());
            }
            else
            {
                (opaque ? loops->copyTurned : loops->blendTurned)(d, walk, k1 - k0);
            }
            continue;
        }
        Px span[kSpan];
        for (int32_t n; k0 < k1; k0 += n)
        {
            n = std::min(k1 - k0, kSpan);
            walk.sx = StepsAlong(rowSx, a.dSxDx, k0);
            walk.sy = StepsAlong(rowSy, a.dSyDx, k0);
            if (smooth)
            {
                read.smooth(walk, around, n, span);
            }
            else
            {
                read.turned(walk, n, span);
            }
            const int32_t x = a.startX + k0;
            paint.Draw(row + static_cast<size_t>(x) * static_cast<size_t>(paint.out.bytes), span, n, x, y, opaque);
        }
    }
}

void PipelineRuns(const uint8_t* runs, int32_t width, uint8_t* target, int32_t targetWidth, ColorFormat format,
                  int32_t destX, int32_t destY, const BlitBounds& b, const BlitParams& p)
{
    const Paint paint(format, p);
    const int32_t rowEnd = std::min(destX + width, b.endX);
    for (int32_t y = b.startY; y < b.endY; ++y)
    {
        const uint8_t* at = runs + DekiPixel::LoadU16(runs + static_cast<size_t>(y - destY) * 2);
        uint8_t* const row =
            target + static_cast<size_t>(y) * static_cast<size_t>(targetWidth) * static_cast<size_t>(paint.out.bytes);
        // `count` pixels of `bpp` bytes from `at`, the first at column x.
        const auto pixels = [&](int32_t x, int32_t count, int32_t bpp)
        {
            int32_t x0 = std::max(x, b.startX);
            const int32_t x1 = std::min(x + count, b.endX);
            Px span[kSpan];
            Walk walk;
            walk.incX = bpp;
            for (int32_t n; x0 < x1; x0 += n)
            {
                n = std::min(x1 - x0, kSpan);
                walk.at = at + static_cast<size_t>(x0 - x) * static_cast<size_t>(bpp);
                if (bpp == 2)
                {
                    // They may be at an odd address.
                    ReadStraight<Layout::RGB565A8Opaque>(walk, n, span);
                }
                else
                {
                    ReadStraight<Layout::RGB565A8>(walk, n, span);
                }
                paint.Draw(row + static_cast<size_t>(x0) * static_cast<size_t>(paint.out.bytes), span, n, x0, y,
                           bpp == 2);
            }
        };
        for (int32_t x = destX; x < rowEnd;)
        {
            // How many to pass over, to copy and to blend.
            x += at[0];
            const int32_t copy = at[1], blend = at[2];
            at += 3;
            pixels(x, copy, 2);
            at += static_cast<size_t>(copy) * 2;
            x += copy;
            pixels(x, blend, 3);
            at += static_cast<size_t>(blend) * 3;
            x += blend;
        }
    }
}

void FillPixels(uint8_t* row, int32_t n, const uint8_t* pixel, int32_t bytesPerPixel)
{
    const size_t bpp = static_cast<size_t>(bytesPerPixel);
    for (; n > 0 && !Aligned4(row); --n, row += bpp)
    {
        std::memcpy(row, pixel, bpp);
    }
    // Twelve bytes are a whole number of pixels, 2, 3 or 4 bytes each.
    uint8_t pattern[12] __attribute__((aligned(4)));
    for (size_t i = 0; i < sizeof pattern; ++i)
    {
        pattern[i] = pixel[i % bpp];
    }
    const uint32_t a = LoadWord(pattern), b = LoadWord(pattern + 4), c = LoadWord(pattern + 8);
    const int32_t inPattern = 12 / bytesPerPixel;
    // Forty-eight bytes a turn, then twelve.
    for (; n >= 4 * inPattern; n -= 4 * inPattern, row += 48)
    {
        StoreWord(row, a);
        StoreWord(row + 4, b);
        StoreWord(row + 8, c);
        StoreWord(row + 12, a);
        StoreWord(row + 16, b);
        StoreWord(row + 20, c);
        StoreWord(row + 24, a);
        StoreWord(row + 28, b);
        StoreWord(row + 32, c);
        StoreWord(row + 36, a);
        StoreWord(row + 40, b);
        StoreWord(row + 44, c);
    }
    for (; n >= inPattern; n -= inPattern, row += 12)
    {
        StoreWord(row, a);
        StoreWord(row + 4, b);
        StoreWord(row + 8, c);
    }
    for (; n > 0; --n, row += bpp)
    {
        std::memcpy(row, pixel, bpp);
    }
}

void RegisterIndexedRow(IndexedRowFn fn)
{
    s_IndexedRow = fn;
}

}  // namespace QuadBlit
