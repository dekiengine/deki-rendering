// Every blit, of every source layout onto every target format, against a
// reference that does one pixel at a time what QuadBlit.h says a blit does
// (SinkBlit). It knows no fast path, so whatever path a blit takes has to
// give its pixels: the pipeline's readers and writers, the RGB565 row loops,
// and what a source promises about its rows (spans, runs, uniform rows).

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <sstream>
#include <vector>

#include <deki/Engine.h>
#include "BlitPipeline.h"
#include "PixelFormat.h"
#include "QuadBlit.h"
#include "RenderProfiler.h"

namespace
{

using DekiPixel::Div255;
using DekiPixel::SrcKind;
using Deki::ColorFormat;

constexpr int32_t kW = 211, kH = 37;

struct Rgba
{
    uint8_t r, g, b, a;
};

Rgba Read(const QuadBlit::Source& s, int32_t x, int32_t y)
{
    const uint8_t* p = s.pixels + y * QuadBlit::SourceStride(s) + x * s.bytesPerPixel;
    Rgba c;
    switch (QuadBlit::KindOf(s))
    {
        case SrcKind::RGB565: DekiPixel::ReadSrcPixel<SrcKind::RGB565>(p, s.hasAlpha, c.r, c.g, c.b, c.a); break;
        case SrcKind::RGB565A8: DekiPixel::ReadSrcPixel<SrcKind::RGB565A8>(p, s.hasAlpha, c.r, c.g, c.b, c.a); break;
        case SrcKind::RGBA8888: DekiPixel::ReadSrcPixel<SrcKind::RGBA8888>(p, s.hasAlpha, c.r, c.g, c.b, c.a); break;
        case SrcKind::RGB888: DekiPixel::ReadSrcPixel<SrcKind::RGB888>(p, s.hasAlpha, c.r, c.g, c.b, c.a); break;
        case SrcKind::ALPHA8: DekiPixel::ReadSrcPixel<SrcKind::ALPHA8>(p, s.hasAlpha, c.r, c.g, c.b, c.a); break;
        case SrcKind::INDEX8:
        {
            const uint32_t v = s.palette[p[0]];
            c = { static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16), 255 };
            break;
        }
    }
    return c;
}

int32_t BytesOf(ColorFormat f)
{
    return f == ColorFormat::RGB565 ? 2 : f == ColorFormat::ARGB8888 ? 4 : 3;
}

template <ColorFormat F>
void BlendOn(uint8_t* target, size_t i, Rgba c)
{
    if (c.a == 255)
    {
        DekiPixel::WriteDstPixel<F>(target, i, c.r, c.g, c.b, 255);
        return;
    }
    uint8_t r, g, b, a;
    DekiPixel::ReadDstPixel<F>(target, i, r, g, b, a);
    const uint32_t inv = 255u - c.a;
    DekiPixel::WriteDstPixel<F>(target, i, Div255(c.r * c.a + r * inv), Div255(c.g * c.a + g * inv),
                                Div255(c.b * c.a + b * inv), DekiPixel::AlphaUnion(c.a, a));
}

struct Case
{
    uint8_t tint[4] = { 255, 255, 255, 255 };
    bool dither = false;
};

// The pixel of the source at (x, y) of its drawn size onto (px, py).
void DrawPixel(const QuadBlit::Source& s, int32_t x, int32_t y, std::vector<uint8_t>& target, ColorFormat format,
               int32_t px, int32_t py, const Case& c)
{
    if (s.flipV)
    {
        y = s.height - 1 - y;
    }
    if (s.flipH)
    {
        x = s.width - 1 - x;
    }
    if (s.flipD && s.width == s.height)
    {
        std::swap(x, y);
    }
    Rgba v = Read(s, x, y);
    if (v.a == 0 || (s.hasChromaKey && v.r == s.keyR && v.g == s.keyG && v.b == s.keyB))
    {
        return;
    }
    v.r = Div255(v.r * c.tint[0]);
    v.g = Div255(v.g * c.tint[1]);
    v.b = Div255(v.b * c.tint[2]);
    v.a = Div255(v.a * c.tint[3]);
    if (v.a == 0)
    {
        return;
    }
    if (c.dither && s.hasAlpha)
    {
        if (v.a <= DekiPixel::BayerThreshold(px, py))
        {
            return;
        }
        v.a = 255;
    }
    const size_t i = static_cast<size_t>(py) * kW + static_cast<size_t>(px);
    switch (format)
    {
        case ColorFormat::RGB565: BlendOn<ColorFormat::RGB565>(target.data(), i, v); break;
        case ColorFormat::RGB888: BlendOn<ColorFormat::RGB888>(target.data(), i, v); break;
        case ColorFormat::ARGB8888: BlendOn<ColorFormat::ARGB8888>(target.data(), i, v); break;
        case ColorFormat::RGB565A8: BlendOn<ColorFormat::RGB565A8>(target.data(), i, v); break;
    }
}

struct Layout
{
    const char* name;
    QuadBlit::PixelLayout layout;
};
const Layout kLayouts[] = {
    { "RGB565", QuadBlit::PixelLayout::RGB565() },
    { "RGB565A8", QuadBlit::PixelLayout::RGB565A8() },
    { "RGB565A8NoAlpha", QuadBlit::PixelLayout::RGB565A8NoAlpha() },
    { "RGB888", QuadBlit::PixelLayout::RGB888() },
    { "RGBA8888", QuadBlit::PixelLayout::RGBA8888() },
    { "ALPHA8", QuadBlit::PixelLayout::Alpha8() },
    { "INDEX8", QuadBlit::PixelLayout::Index8() },
};
const ColorFormat kFormats[] = { ColorFormat::RGB565, ColorFormat::RGB888, ColorFormat::ARGB8888,
                                 ColorFormat::RGB565A8 };
const char* const kFormatNames[] = { "RGB565", "RGB888", "ARGB8888", "RGB565A8" };

// A picture and what it promises about its rows.
struct Picture
{
    std::vector<uint8_t> bytes;
    std::vector<int16_t> opaque, clear, unkeyed;
    std::vector<QuadBlit::UniformRun> runs;
    std::vector<uint16_t> rowColours;
    QuadBlit::Source source{};
};

class Random
{
public:
    explicit Random(uint32_t seed)
        : m_Engine(seed)
    {
    }
    int32_t Below(int32_t n) { return static_cast<int32_t>(m_Engine() % static_cast<uint32_t>(n)); }
    bool OneIn(int32_t n) { return Below(n) == 0; }
    uint8_t Byte() { return static_cast<uint8_t>(m_Engine()); }
    float Between(float a, float b) { return a + (b - a) * static_cast<float>(Below(10001)) / 10000.0f; }

private:
    std::mt19937 m_Engine;
};

// Colours far apart.
const uint32_t* Palette()
{
    static const std::vector<uint32_t> s_Colours = []
    {
        std::vector<uint32_t> colours(256);
        for (uint32_t i = 0; i < 256; ++i)
        {
            colours[i] = (i * 2654435761u) & 0x00FFFFFFu;
        }
        return colours;
    }();
    return s_Colours.data();
}

Picture MakePicture(Random& random, const Layout& layout, int32_t w, int32_t h)
{
    Picture out;
    const int32_t bpp = layout.layout.bytesPerPixel;
    const bool alpha = layout.layout.hasAlpha;
    const size_t alphaAt = bpp == 1 ? 0 : static_cast<size_t>(bpp - 1);
    const int32_t stride = w * bpp + (random.OneIn(3) ? 1 + random.Below(9) : 0);
    // Not always at the start of a word.
    const size_t shift = bpp == 2 ? 2 * static_cast<size_t>(random.Below(2)) : static_cast<size_t>(random.Below(4));
    const int32_t evenStride = bpp == 2 ? (stride + 1) & ~1 : stride;
    out.bytes.resize(shift + static_cast<size_t>(evenStride) * h + 8);
    const bool sameRows = random.OneIn(6), sameColumns = !sameRows && random.OneIn(6);
    for (int32_t y = 0; y < h; ++y)
    {
        uint8_t* const row = out.bytes.data() + shift + static_cast<size_t>(y) * evenStride;
        for (int32_t x = 0; x < w; ++x)
        {
            uint8_t* const p = row + x * bpp;
            if (sameColumns && y > 0)
            {
                std::memcpy(p, p - evenStride, static_cast<size_t>(bpp));
            }
            else if (x > 0 && (sameRows || !random.OneIn(3)))
            {
                std::memcpy(p, p - bpp, static_cast<size_t>(bpp));
            }
            else
            {
                for (int32_t c = 0; c < bpp; ++c)
                {
                    p[c] = random.Byte();
                }
                if (alpha)
                {
                    p[alphaAt] = random.OneIn(3) ? 0 : random.OneIn(2) ? 255 : random.Byte();
                }
            }
        }
    }
    QuadBlit::Source& s = out.source;
    s = QuadBlit::MakeSource(out.bytes.data() + shift, w, h, layout.layout);
    s.stride = evenStride;
    s.palette = bpp == 1 && !alpha ? Palette() : nullptr;
    s.uniformRows = sameRows && random.OneIn(2);
    s.uniformColumns = sameColumns && random.OneIn(2);
    if (s.uniformRows && bpp == 2 && random.OneIn(2))
    {
        for (int32_t y = 0; y < h; ++y)
        {
            out.rowColours.push_back(DekiPixel::LoadU16(s.pixels + static_cast<size_t>(y) * evenStride));
        }
        s.rowColors = out.rowColours.data();
    }
    if (random.OneIn(3))
    {
        // A colour that is in it, sometimes.
        const Rgba key = Read(s, random.Below(w), random.Below(h));
        s.hasChromaKey = true;
        s.keyR = key.r;
        s.keyG = key.g;
        s.keyB = key.b;
        if (random.OneIn(2))
        {
            for (int32_t y = 0; y < h; ++y)
            {
                const auto isKey = [&](int32_t x)
                {
                    const Rgba c = Read(s, x, y);
                    return c.r == key.r && c.g == key.g && c.b == key.b;
                };
                int32_t start = 0, end = w;
                while (start < w && isKey(start))
                {
                    ++start;
                }
                while (end > start && isKey(end - 1))
                {
                    --end;
                }
                bool hole = false;
                for (int32_t x = start; x < end; ++x)
                {
                    hole = hole || isKey(x);
                }
                out.unkeyed.push_back(static_cast<int16_t>(hole ? -1 : start));
                out.unkeyed.push_back(static_cast<int16_t>(hole ? -1 : end));
            }
            s.chromaRowSpans = out.unkeyed.data();
        }
    }
    if (alpha && random.OneIn(2))
    {
        // The longest run of each row at alpha `a`.
        const auto longest = [&](uint8_t a, std::vector<int16_t>& spans)
        {
            for (int32_t y = 0; y < h; ++y)
            {
                int32_t best = 0, bestEnd = 0;
                for (int32_t x = 0; x < w; ++x)
                {
                    const int32_t start = x;
                    while (x < w && Read(s, x, y).a == a)
                    {
                        ++x;
                    }
                    if (x - start > bestEnd - best)
                    {
                        best = start;
                        bestEnd = x;
                    }
                }
                spans.push_back(static_cast<int16_t>(best));
                spans.push_back(static_cast<int16_t>(bestEnd));
            }
        };
        longest(255, out.opaque);
        longest(0, out.clear);
        if (!random.OneIn(3))
        {
            s.alphaRowSpans = out.opaque.data();
        }
        if (!random.OneIn(3))
        {
            s.clearRowSpans = out.clear.data();
        }
        if (bpp == 3 && random.OneIn(2))
        {
            out.runs.resize(static_cast<size_t>(h));
            QuadBlit::FindUniformRuns(s.pixels, w, h, evenStride, out.runs.data());
            s.uniformRuns = out.runs.data();
        }
    }
    return out;
}

std::vector<uint8_t> Noise(Random& random, ColorFormat format)
{
    std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * BytesOf(format));
    for (uint8_t& b : target)
    {
        b = random.Byte();
    }
    if (format == ColorFormat::ARGB8888)
    {
        // The target keeps no alpha: as a cleared one, whatever is written.
        for (size_t i = 3; i < target.size(); i += 4)
        {
            target[i] = 255;
        }
    }
    return target;
}

Case RandomCase(Random& random)
{
    Case c;
    if (random.OneIn(2))
    {
        for (int32_t i = 0; i < 3; ++i)
        {
            c.tint[i] = random.OneIn(3) ? 255 : random.Byte();
        }
    }
    if (random.OneIn(2))
    {
        c.tint[3] = static_cast<uint8_t>(1 + random.Below(255));
    }
    c.dither = random.OneIn(6);
    return c;
}

std::string Describe(const Picture& p, const Case& c, int32_t x, int32_t y, int32_t w, int32_t h)
{
    std::ostringstream s;
    const QuadBlit::Source& q = p.source;
    s << q.width << "x" << q.height << " at " << x << "," << y << " as " << w << "x" << h << " tint " << int(c.tint[0])
      << "," << int(c.tint[1]) << "," << int(c.tint[2]) << "," << int(c.tint[3]) << " dither " << c.dither << " flips "
      << q.flipH << q.flipV << q.flipD << " key " << q.hasChromaKey << " rows " << q.uniformRows << q.uniformColumns
      << " spans " << (q.alphaRowSpans != nullptr) << (q.clearRowSpans != nullptr) << (q.uniformRuns != nullptr)
      << (q.chromaRowSpans != nullptr);
    return s.str();
}

struct Clip
{
    int32_t left = 0, top = 0, right = kW, bottom = kH;
};

Clip RandomClip(Random& random)
{
    Clip c;
    QuadBlit::ClearClipStack();
    if (random.OneIn(3))
    {
        c.left = random.Below(kW / 2);
        c.top = random.Below(kH / 2);
        c.right = c.left + 1 + random.Below(kW - c.left);
        c.bottom = c.top + 1 + random.Below(kH - c.top);
        QuadBlit::PushClipRect(c.left, c.top, c.right, c.bottom);
    }
    return c;
}

}  // namespace

class BlitPipelineTest : public ::testing::TestWithParam<std::tuple<int, int>>
{
protected:
    const Layout& TheLayout() const { return kLayouts[std::get<0>(GetParam())]; }
    ColorFormat Format() const { return kFormats[std::get<1>(GetParam())]; }
    uint32_t Seed() const { return static_cast<uint32_t>(std::get<0>(GetParam()) * 16 + std::get<1>(GetParam()) + 1); }
    void TearDown() override { QuadBlit::ClearClipStack(); }
};

TEST_P(BlitPipelineTest, ScaledBlitsMatchTheReference)
{
    Random random(Seed());
    for (int i = 0; i < 1500; ++i)
    {
        const bool square = random.OneIn(5);
        const int32_t w = random.OneIn(8) ? 1 : 1 + random.Below(random.OneIn(3) ? 300 : 24);
        const int32_t h = square ? std::min(w, 40) : 1 + random.Below(24);
        Picture p = MakePicture(random, TheLayout(), square ? h : w, h);
        QuadBlit::Source& s = p.source;
        if (random.OneIn(3))
        {
            s.flipH = random.OneIn(2);
            s.flipV = random.OneIn(2);
            s.flipD = random.OneIn(2);
        }
        int32_t dw = s.width, dh = s.height;
        if (random.OneIn(3))
        {
            dw *= 1 + random.Below(4);
            dh *= 1 + random.Below(4);
        }
        else if (random.OneIn(2))
        {
            dw = 1 + random.Below(260);
            dh = 1 + random.Below(50);
        }
        const int32_t x = random.Below(kW + 20) - std::min(dw, 120), y = random.Below(kH + 10) - std::min(dh, 20);
        const Case c = RandomCase(random);
        std::vector<uint8_t> drawn = Noise(random, Format());
        std::vector<uint8_t> expected = drawn;
        const Clip clip = RandomClip(random);

        QuadBlit::BlitScaled(s, drawn.data(), kW, kH, Format(), x, y, dw, dh, c.tint[0], c.tint[1], c.tint[2],
                             c.tint[3], c.dither);

        const uint32_t dx = (static_cast<uint32_t>(s.width) << 16) / static_cast<uint32_t>(dw);
        const uint32_t dy = (static_cast<uint32_t>(s.height) << 16) / static_cast<uint32_t>(dh);
        for (int32_t py = std::max(clip.top, y); py < std::min(clip.bottom, y + dh); ++py)
        {
            for (int32_t px = std::max(clip.left, x); px < std::min(clip.right, x + dw); ++px)
            {
                DrawPixel(s, static_cast<int32_t>((((dx - 1) >> 1) + static_cast<uint32_t>(px - x) * dx) >> 16),
                          static_cast<int32_t>((((dy - 1) >> 1) + static_cast<uint32_t>(py - y) * dy) >> 16), expected,
                          Format(), px, py, c);
            }
        }
        ASSERT_EQ(drawn, expected) << "blit " << i << ": " << Describe(p, c, x, y, dw, dh);
    }
}

TEST_P(BlitPipelineTest, TurnedBlitsMatchTheReference)
{
    Random random(Seed() + 1000);
    for (int i = 0; i < 600; ++i)
    {
        const int32_t w = 1 + random.Below(40), h = random.OneIn(3) ? w : 1 + random.Below(30);
        Picture p = MakePicture(random, TheLayout(), w, h);
        QuadBlit::Source& s = p.source;
        if (random.OneIn(3))
        {
            s.flipH = random.OneIn(2);
            s.flipV = random.OneIn(2);
            s.flipD = random.OneIn(2);
        }
        if (random.OneIn(5))
        {
            (w == 1 ? s.stretchWidth : h == 1 ? s.stretchHeight : s.stretchWidth) = w == 1 || h == 1 ? 30 : 0;
        }
        const float rotation = random.Between(0.05f, 6.2f);
        const float scale = random.Between(0.4f, 5.0f);
        const int32_t x = random.Below(kW), y = random.Below(kH);
        const float pivotX = random.Between(0.0f, 1.0f), pivotY = random.Between(0.0f, 1.0f);
        const Case c = RandomCase(random);
        std::vector<uint8_t> drawn = Noise(random, Format());
        std::vector<uint8_t> expected = drawn;
        const Clip clip = RandomClip(random);

        QuadBlit::Blit(s, drawn.data(), kW, kH, Format(), x, y, scale, scale, rotation, pivotX, pivotY, c.tint[0],
                       c.tint[1], c.tint[2], c.tint[3], c.dither);

        // The box's corner and the steps, as Blit works them out.
        const float cosR = std::cos(rotation), sinR = -std::sin(rotation);
        const float dw = QuadBlit::DrawnWidth(s) * scale, dh = QuadBlit::DrawnHeight(s) * scale;
        const float left = -dw * pivotX, top = -dh * pivotY, right = dw + left, bottom = dh + top;
        const float xs[4] = { left * cosR - top * sinR, right * cosR - top * sinR, left * cosR - bottom * sinR,
                              right * cosR - bottom * sinR };
        const float ys[4] = { left * sinR + top * cosR, right * sinR + top * cosR, left * sinR + bottom * cosR,
                              right * sinR + bottom * cosR };
        const int32_t x0 = std::max(clip.left, x + static_cast<int32_t>(std::floor(*std::min_element(xs, xs + 4))));
        const int32_t y0 = std::max(clip.top, y + static_cast<int32_t>(std::floor(*std::min_element(ys, ys + 4))));
        const int32_t x1 =
            std::min(clip.right, x + static_cast<int32_t>(std::floor(*std::max_element(xs, xs + 4) + 1)));
        const int32_t y1 =
            std::min(clip.bottom, y + static_cast<int32_t>(std::floor(*std::max_element(ys, ys + 4) + 1)));
        const float sxScale = QuadBlit::DrawnWidth(s) / dw, syScale = QuadBlit::DrawnHeight(s) / dh;
        const float fx = static_cast<float>(x0 - x) + 0.5f, fy = static_cast<float>(y0 - y) + 0.5f;
        const auto fixed = [](float v) { return static_cast<int64_t>(std::lround(v * 65536.0f)); };
        const int64_t sx0 = fixed((fx * cosR + fy * sinR - left) * sxScale);
        const int64_t sy0 = fixed((-fx * sinR + fy * cosR - top) * syScale);
        const int64_t dSxDx = fixed(cosR * sxScale), dSyDx = fixed(-sinR * syScale);
        const int64_t dSxDy = fixed(sinR * sxScale), dSyDy = fixed(cosR * syScale);
        for (int32_t py = y0; py < y1; ++py)
        {
            for (int32_t px = x0; px < x1; ++px)
            {
                const int64_t sx = (sx0 + (px - x0) * dSxDx + (py - y0) * dSxDy) >> 16;
                const int64_t sy = (sy0 + (px - x0) * dSyDx + (py - y0) * dSyDy) >> 16;
                if (sx < 0 || sy < 0 || sx >= QuadBlit::DrawnWidth(s) || sy >= QuadBlit::DrawnHeight(s))
                {
                    continue;
                }
                DrawPixel(s, s.stretchWidth > 0 ? 0 : static_cast<int32_t>(sx),
                          s.stretchHeight > 0 ? 0 : static_cast<int32_t>(sy), expected, Format(), px, py, c);
            }
        }
        ASSERT_EQ(drawn, expected) << "blit " << i << " turned " << rotation << ": " << Describe(p, c, x, y, 0, 0);
    }
}

TEST_P(BlitPipelineTest, RunsMatchThePictureTheyWereMadeOf)
{
    if (std::string(TheLayout().name) != "RGB565A8")
    {
        GTEST_SKIP() << "only RGB565A8 pictures are kept as runs";
    }
    Random random(Seed() + 2000);
    for (int i = 0; i < 600; ++i)
    {
        Picture p = MakePicture(random, TheLayout(), 1 + random.Below(300), 1 + random.Below(20));
        QuadBlit::Source s = p.source;
        s.hasChromaKey = false;
        s.flipH = random.OneIn(3);
        s.flipV = random.OneIn(3);
        std::vector<uint8_t> runs(static_cast<size_t>(s.width) * s.height * 6 + 4096);
        ASSERT_NE(QuadBlit::PackRuns(s.pixels, s.width, s.height, s.stride, s.flipH, s.flipV, runs.data(), runs.size()),
                  0u);
        const int32_t x = random.Below(kW) - 60, y = random.Below(kH) - 8;
        Case c = RandomCase(random);
        std::vector<uint8_t> drawn = Noise(random, Format());
        std::vector<uint8_t> expected = drawn;
        RandomClip(random);
        QuadBlit::BlitRuns(runs.data(), s.width, s.height, drawn.data(), kW, kH, Format(), x, y, c.tint[0], c.tint[1],
                           c.tint[2], c.tint[3]);
        QuadBlit::BlitScaled(s, expected.data(), kW, kH, Format(), x, y, s.width, s.height, c.tint[0], c.tint[1],
                             c.tint[2], c.tint[3]);
        ASSERT_EQ(drawn, expected) << "blit " << i << ": " << Describe(p, c, x, y, s.width, s.height);
    }
}

INSTANTIATE_TEST_SUITE_P(
    EveryPair, BlitPipelineTest, ::testing::Combine(::testing::Range(0, static_cast<int>(std::size(kLayouts))), ::testing::Range(0, 4)),
    [](const ::testing::TestParamInfo<std::tuple<int, int>>& info)
    { return std::string(kLayouts[std::get<0>(info.param)].name) + "Onto" + kFormatNames[std::get<1>(info.param)]; });

TEST(BlitPipeline, FillsEveryPixelSizeFromAnyAddress)
{
    for (int32_t bpp = 2; bpp <= 4; ++bpp)
    {
        const uint8_t pixel[4] = { 11, 22, 33, 44 };
        for (int32_t start = 0; start < 5; ++start)
        {
            for (int32_t n = 0; n < 60; ++n)
            {
                alignas(4) uint8_t row[300];
                std::memset(row, 0xEE, sizeof row);
                QuadBlit::FillPixels(row + start * bpp, n, pixel, bpp);
                for (int32_t i = 0; i < static_cast<int32_t>(sizeof row); ++i)
                {
                    const bool in = i >= start * bpp && i < (start + n) * bpp;
                    ASSERT_EQ(row[i], in ? pixel[(i - start * bpp) % bpp] : 0xEE) << bpp << " " << start << " " << n;
                }
            }
        }
    }
}

TEST(BlitPipeline, AWholeScaleIsAWholeNumberOfTimes)
{
    EXPECT_EQ(QuadBlit::WholeScale(7, 14), 2);
    EXPECT_EQ(QuadBlit::WholeScale(7, 7), 1);
    EXPECT_EQ(QuadBlit::WholeScale(7, 15), 0);
    // shrunk
    EXPECT_EQ(QuadBlit::WholeScale(7, 3), 0);
    EXPECT_EQ(QuadBlit::WholeScale(0, 3), 0);
}
