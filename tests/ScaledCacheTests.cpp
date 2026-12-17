// The scaled-blit cache (Source::cacheScaled): a source drawn at the same
// size in two frames is drawn from a copy scaled once, 1:1. The copy must give
// the pixels the scaled blit gives, and must only be made, kept and dropped as
// QuadBlit.h says.

#include <gtest/gtest.h>
#include <cstdint>
#include <vector>

#include <deki/Engine.h>
#include "PixelFormat.h"
#include "QuadBlit.h"

namespace
{

constexpr int kSrcW = 9, kSrcH = 7;
constexpr int kDstW = 48, kDstH = 36;

std::vector<uint8_t> MakePixels(bool withAlpha)
{
    const int bpp = withAlpha ? 3 : 2;
    std::vector<uint8_t> pixels(static_cast<size_t>(kSrcW) * kSrcH * bpp);
    for (int y = 0; y < kSrcH; ++y)
    {
        for (int x = 0; x < kSrcW; ++x)
        {
            uint8_t* p = &pixels[(static_cast<size_t>(y) * kSrcW + x) * bpp];
            DekiPixel::Store565(p, static_cast<uint16_t>(0x2C51u * (x + 1) + 0x1717u * (y + 2)));
            if (withAlpha)
            {
                // Opaque, clear and in between, with opaque and clear runs.
                const int a = (x * 53 + y * 29) % 300;
                p[2] = static_cast<uint8_t>(a > 255 ? 255 : (x < 2 ? 0 : a));
            }
        }
    }
    return pixels;
}

QuadBlit::Source SourceOf(const std::vector<uint8_t>& pixels, bool withAlpha, bool cacheable)
{
    QuadBlit::Source s = QuadBlit::MakeSource(
        pixels.data(), kSrcW, kSrcH, withAlpha ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565());
    s.cacheScaled = cacheable;
    return s;
}

std::vector<uint8_t> Background()
{
    std::vector<uint8_t> target(static_cast<size_t>(kDstW) * kDstH * 2);
    for (size_t i = 0; i < target.size(); ++i)
    {
        target[i] = static_cast<uint8_t>(i * 9 + 1);
    }
    return target;
}

std::vector<uint8_t> Draw(const QuadBlit::Source& s, int destX, int destY, int destW, int destH, uint8_t tr, uint8_t tg,
                          uint8_t tb, uint8_t ta)
{
    std::vector<uint8_t> target = Background();
    QuadBlit::ClearClipStack();
    QuadBlit::BlitScaled(s, target.data(), kDstW, kDstH, Deki::ColorFormat::RGB565, destX, destY, destW, destH, tr, tg,
                         tb, ta);
    return target;
}

class ScaledCache : public ::testing::Test
{
protected:
    void SetUp() override { QuadBlit::ClearScaledCache(); }
    void TearDown() override { QuadBlit::ClearScaledCache(); }
};

}  // namespace

// Drawn from the copy, the pixels are the scaled blit's, for every tint, size
// and clip the scaled path takes.
TEST_F(ScaledCache, CopyGivesTheScaledBlitsPixels)
{
    struct Tint
    {
        uint8_t r, g, b, a;
    };
    const Tint tints[] = {
        { 255, 255, 255, 255 }, { 255, 255, 255, 90 }, { 240, 120, 30, 255 }, { 60, 200, 255, 150 }
    };
    const int rects[][4] = {
        { 4, 3, 18, 14 },    // twice the size
        { 10, 8, 5, 4 },     // shrunk
        { 7, 5, 27, 9 },     // stretched one way
        { -6, -4, 20, 21 },  // clipped top left
        { 38, 30, 16, 12 },  // clipped bottom right
    };
    for (bool withAlpha : { false, true })
    {
        const std::vector<uint8_t> pixels = MakePixels(withAlpha);
        for (const auto& r : rects)
        {
            for (const Tint& t : tints)
            {
                QuadBlit::ClearScaledCache();
                const std::vector<uint8_t> want =
                    Draw(SourceOf(pixels, withAlpha, false), r[0], r[1], r[2], r[3], t.r, t.g, t.b, t.a);
                const QuadBlit::Source cached = SourceOf(pixels, withAlpha, true);
                Draw(cached, r[0], r[1], r[2], r[3], t.r, t.g, t.b, t.a);
                QuadBlit::NextFrame();
                const std::vector<uint8_t> got = Draw(cached, r[0], r[1], r[2], r[3], t.r, t.g, t.b, t.a);
                ASSERT_GT(QuadBlit::ScaledCacheBytes(), 0u) << "no copy made";
                EXPECT_EQ(got, want) << "alpha " << withAlpha << " rect " << r[0] << "," << r[1] << " " << r[2] << "x"
                                     << r[3] << " tint " << int(t.r) << "," << int(t.g) << "," << int(t.b) << ","
                                     << int(t.a);
            }
        }
    }
}

// A source whose rows are each one colour, with those colours to hand
// (rowColors, as a magnified gradient's), drawn from its copy: the copy's rows
// are not the source's, so its fill must not take the source's row colours.
TEST_F(ScaledCache, CopyOfUniformRowsGivesTheScaledBlitsPixels)
{
    std::vector<uint8_t> pixels(static_cast<size_t>(kSrcW) * kSrcH * 2);
    std::vector<uint16_t> rowColors(kSrcH);
    for (int y = 0; y < kSrcH; ++y)
    {
        rowColors[y] = static_cast<uint16_t>(0x1234u + 0x0841u * y);
        for (int x = 0; x < kSrcW; ++x)
        {
            DekiPixel::StoreU16(&pixels[(static_cast<size_t>(y) * kSrcW + x) * 2], rowColors[y]);
        }
    }
    QuadBlit::Source s = SourceOf(pixels, false, false);
    s.uniformRows = true;
    s.rowColors = rowColors.data();
    const std::vector<uint8_t> want = Draw(s, 4, 3, 18, 28, 255, 255, 255, 255);
    s.cacheScaled = true;
    Draw(s, 4, 3, 18, 28, 255, 255, 255, 255);
    QuadBlit::NextFrame();
    const std::vector<uint8_t> got = Draw(s, 4, 3, 18, 28, 255, 255, 255, 255);
    ASSERT_GT(QuadBlit::ScaledCacheBytes(), 0u) << "no copy made";
    EXPECT_EQ(got, want);
}

// Drawn smaller with a filter: averaged at its first draw, so a line thinner
// than the pixels skipped between samples still shows, as a paler one.
TEST_F(ScaledCache, AFilteredPictureDrawnSmallerIsAveraged)
{
    constexpr int kSize = 32, kSmall = 16;
    std::vector<uint8_t> pixels(static_cast<size_t>(kSize) * kSize * 3, 0);
    for (int y = 0; y < kSize; ++y)
    {
        for (int x = 0; x < kSize; ++x)
        {
            // One white column, the rest transparent: black, and never seen.
            uint8_t* p = &pixels[(static_cast<size_t>(y) * kSize + x) * 3];
            DekiPixel::Store565(p, x == 8 ? 0xFFFFu : 0x0000u);
            p[2] = x == 8 ? 255 : 0;
        }
    }
    QuadBlit::Source s = QuadBlit::MakeSource(pixels.data(), kSize, kSize, QuadBlit::PixelLayout::RGB565A8());
    s.cacheScaled = true;
    s.filter = Deki::TextureFilter::Trilinear;

    std::vector<uint8_t> target(static_cast<size_t>(kDstW) * kDstH * 2, 0);
    QuadBlit::ClearClipStack();
    QuadBlit::BlitScaled(s, target.data(), kDstW, kDstH, Deki::ColorFormat::RGB565, 0, 0, kSmall, kSmall);
    ASSERT_GT(QuadBlit::ScaledCacheBytes(), 0u) << "no copy at the first draw";
    for (int x = 0; x < kSmall; ++x)
    {
        const uint16_t got = DekiPixel::Load565(&target[(static_cast<size_t>(5) * kDstW + x) * 2]);
        if (x == 4)
        {
            // Half the column's light, and white still: no black from beside it.
            EXPECT_NEAR(got >> 11, 16, 1);
            EXPECT_NEAR((got >> 5) & 0x3F, 32, 1);
            EXPECT_NEAR(got & 0x1F, 16, 1);
        }
        else
        {
            EXPECT_EQ(got, 0) << x;
        }
    }
}

// At a size that is not a whole part of its own, all of a plain picture stays
// the colour it is.
TEST_F(ScaledCache, AnAveragedPlainPictureKeepsItsColour)
{
    constexpr int kSize = 32;
    std::vector<uint8_t> pixels(static_cast<size_t>(kSize) * kSize * 2);
    for (size_t i = 0; i < pixels.size(); i += 2)
    {
        DekiPixel::Store565(&pixels[i], 0x2C51u);
    }
    QuadBlit::Source s = QuadBlit::MakeSource(pixels.data(), kSize, kSize, QuadBlit::PixelLayout::RGB565());
    s.cacheScaled = true;
    s.filter = Deki::TextureFilter::Bilinear;
    for (int size : { 31, 23, 18, 14, 7, 1 })
    {
        const std::vector<uint8_t> got = Draw(s, 0, 0, size, size, 255, 255, 255, 255);
        for (int y = 0; y < size; ++y)
        {
            for (int x = 0; x < size; ++x)
            {
                ASSERT_EQ(DekiPixel::Load565(&got[(static_cast<size_t>(y) * kDstW + x) * 2]), 0x2C51u)
                    << size << " at " << x << "," << y;
            }
        }
    }
}

// A size is only copied once it has been drawn in an earlier frame too: the
// strips of one frame draw it several times, and that is not twice.
TEST_F(ScaledCache, CopiesASizeOnlyInItsSecondFrame)
{
    const std::vector<uint8_t> pixels = MakePixels(true);
    const QuadBlit::Source s = SourceOf(pixels, true, true);
    Draw(s, 4, 3, 18, 14, 255, 255, 255, 255);
    Draw(s, 4, 3, 18, 14, 255, 255, 255, 255);
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 1u);
    QuadBlit::NextFrame();
    Draw(s, 4, 3, 18, 14, 255, 255, 255, 255);
    EXPECT_GT(QuadBlit::ScaledCacheBytes(), 0u);
}

// Limits a platform sets: lower ones drop the copies past them at once, and
// a size that does not fit them is not tracked or copied; the defaults back.
TEST_F(ScaledCache, LimitsLowerDropCopiesAndRaisedKeepMore)
{
    const std::vector<uint8_t> pixels = MakePixels(true);
    const QuadBlit::Source s = SourceOf(pixels, true, true);
    for (int frame = 0; frame < 2; ++frame)
    {
        Draw(s, 4, 3, 18, 14, 255, 255, 255, 255);
        Draw(s, 1, 1, 27, 21, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    Draw(s, 4, 3, 18, 14, 255, 255, 255, 255);
    Draw(s, 1, 1, 27, 21, 255, 255, 255, 255);
    const size_t both = QuadBlit::ScaledCacheBytes();
    EXPECT_GT(both, 0u);
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 2u);

    QuadBlit::SetScaledCacheLimits(256 * 1024, 1);
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 1u);
    QuadBlit::SetScaledCacheLimits(0, 64);
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
    // Nothing fits: drawn scaled as before, the same pixels.
    const std::vector<uint8_t> scaled = Draw(SourceOf(pixels, true, false), 4, 3, 18, 14, 255, 255, 255, 255);
    for (int frame = 0; frame < 3; ++frame)
    {
        EXPECT_EQ(Draw(s, 4, 3, 18, 14, 255, 255, 255, 255), scaled);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
    QuadBlit::SetScaledCacheLimits(256 * 1024, 64);
}

// A size that changes every frame (an animated scale) is never copied.
TEST_F(ScaledCache, AnimatedSizeIsNotCopied)
{
    const std::vector<uint8_t> pixels = MakePixels(true);
    const QuadBlit::Source s = SourceOf(pixels, true, true);
    for (int f = 0; f < 10; ++f)
    {
        Draw(s, 2, 2, 12 + f, 10 + f, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
}

// Only sources that ask, at a size other than their own, are copied.
TEST_F(ScaledCache, OnlyCacheableScaledSourcesAreCopied)
{
    const std::vector<uint8_t> pixels = MakePixels(true);
    for (int f = 0; f < 3; ++f)
    {
        Draw(SourceOf(pixels, true, false), 4, 3, 18, 14, 255, 255, 255, 255);
        Draw(SourceOf(pixels, true, true), 4, 3, kSrcW, kSrcH, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 0u);
}

// ForgetScaled drops the copies of the pixels it is given, and only those.
TEST_F(ScaledCache, ForgetDropsThatSourcesCopies)
{
    const std::vector<uint8_t> a = MakePixels(true);
    const std::vector<uint8_t> b = MakePixels(true);
    for (int f = 0; f < 2; ++f)
    {
        Draw(SourceOf(a, true, true), 4, 3, 18, 14, 255, 255, 255, 255);
        Draw(SourceOf(b, true, true), 4, 3, 18, 14, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    ASSERT_EQ(QuadBlit::ScaledCacheEntries(), 2u);
    QuadBlit::ForgetScaled(a.data(), a.size());
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 1u);
    QuadBlit::ForgetScaled(b.data(), b.size());
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 0u);
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
}

// A copy not drawn for a while is dropped; one still drawn is kept.
TEST_F(ScaledCache, IdleCopiesAreDropped)
{
    const std::vector<uint8_t> kept = MakePixels(true);
    const std::vector<uint8_t> idle = MakePixels(false);
    for (int f = 0; f < 2; ++f)
    {
        Draw(SourceOf(kept, true, true), 4, 3, 18, 14, 255, 255, 255, 255);
        Draw(SourceOf(idle, false, true), 4, 3, 18, 14, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    ASSERT_EQ(QuadBlit::ScaledCacheEntries(), 2u);
    for (int f = 0; f < 200; ++f)
    {
        Draw(SourceOf(kept, true, true), 4, 3, 18, 14, 255, 255, 255, 255);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::ScaledCacheEntries(), 1u);
}
