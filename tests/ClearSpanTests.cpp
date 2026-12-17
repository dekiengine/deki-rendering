// A source can list each row's run of fully transparent pixels
// (clearRowSpans), and a 1:1 tinted blit then skips it without reading. An
// outline-shaped source must blend to the same pixels with and without the
// runs: tinted or not, faded or not, clipped on every side, with rows that
// have no run.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <vector>

#include <deki/Engine.h>
#include "PixelFormat.h"
#include "QuadBlit.h"

namespace
{

constexpr int kSrcW = 30, kSrcH = 20;
constexpr int kDstW = 44, kDstH = 30;

// A frame 3 px thick with soft alpha, empty inside. Rows 0-2 and the last
// three are all frame (no transparent run); the rest have one inside.
struct Outline
{
    std::vector<uint8_t> pixels = std::vector<uint8_t>(kSrcW * kSrcH * 3, 0);
    std::vector<int16_t> clear = std::vector<int16_t>(kSrcH * 2, 0);

    Outline()
    {
        for (int y = 0; y < kSrcH; ++y)
        {
            for (int x = 0; x < kSrcW; ++x)
            {
                const bool edge = x < 3 || x >= kSrcW - 3 || y < 3 || y >= kSrcH - 3;
                if (!edge)
                {
                    continue;
                }
                uint8_t* p = &pixels[(y * kSrcW + x) * 3];
                DekiPixel::Store565(p, static_cast<uint16_t>(0x4A69u * (x + 1) + 0x0821u * y));
                p[2] = static_cast<uint8_t>(60 + (x * 41 + y * 17) % 196);
            }
            if (y >= 3 && y < kSrcH - 3)
            {
                clear[y * 2] = 3;
                clear[y * 2 + 1] = static_cast<int16_t>(kSrcW - 3);
            }
        }
    }
};

std::vector<uint8_t> Draw(const Outline& o, bool withRuns, int destX, int destY, uint8_t tr, uint8_t tg, uint8_t tb,
                          uint8_t ta, bool clip)
{
    std::vector<uint8_t> target(static_cast<size_t>(kDstW) * kDstH * 2);
    for (size_t i = 0; i < target.size(); ++i)
    {
        target[i] = static_cast<uint8_t>(i * 5 + 11);
    }
    QuadBlit::Source s = QuadBlit::MakeSource(o.pixels.data(), kSrcW, kSrcH, QuadBlit::PixelLayout::RGB565A8());
    s.clearRowSpans = withRuns ? o.clear.data() : nullptr;
    QuadBlit::ClearClipStack();
    if (clip)
    {
        QuadBlit::PushClipRect(destX + 2, destY + 4, destX + 22, destY + 15);
    }
    QuadBlit::BlitScaled(s, target.data(), kDstW, kDstH, Deki::ColorFormat::RGB565, destX, destY, kSrcW, kSrcH, tr, tg,
                         tb, ta);
    QuadBlit::ClearClipStack();
    return target;
}

}  // namespace

TEST(ClearSpans, SkippingTransparentRunsChangesNoPixel)
{
    const Outline o;
    const uint8_t tints[][4] = { { 255, 255, 255, 20 }, { 255, 255, 255, 255 }, { 180, 60, 220, 255 },
                                 { 30, 200, 90, 128 } };
    const int positions[][2] = { { 6, 4 }, { -5, 3 }, { 20, -4 }, { -12, -8 }, { 30, 20 } };
    for (const auto& t : tints)
    {
        for (const auto& pos : positions)
        {
            for (bool clip : { false, true })
            {
                EXPECT_EQ(Draw(o, true, pos[0], pos[1], t[0], t[1], t[2], t[3], clip),
                          Draw(o, false, pos[0], pos[1], t[0], t[1], t[2], t[3], clip))
                    << "tint " << int(t[0]) << "," << int(t[1]) << "," << int(t[2]) << "," << int(t[3]) << " at "
                    << pos[0] << "," << pos[1] << " clip " << clip;
            }
        }
    }
}

// A mask (a shape's, one byte a pixel) can list each row's solid run
// (alphaRowSpans): the blit fills it without reading it, and draws the same
// pixels, opaque or see-through, cut on every side.
TEST(SolidSpans, FillingSolidRunsChangesNoPixel)
{
    // Round: a row a run of its own, the first and last with none.
    std::vector<uint8_t> mask(kSrcW * kSrcH, 0);
    std::vector<int16_t> solid(kSrcH * 2, 0);
    for (int y = 1; y < kSrcH - 1; ++y)
    {
        const int inset = y < 6 ? 8 - y : y > kSrcH - 7 ? y - (kSrcH - 9) : 2;
        for (int x = inset; x < kSrcW - inset; ++x)
        {
            const bool edge = x == inset || x == kSrcW - inset - 1;
            mask[y * kSrcW + x] = static_cast<uint8_t>(edge ? 40 + y * 9 : 255);
        }
        solid[y * 2] = static_cast<int16_t>(inset + 1);
        solid[y * 2 + 1] = static_cast<int16_t>(kSrcW - inset - 1);
    }
    // Where it says solid, something else: never read.
    std::vector<uint8_t> unread = mask;
    for (int y = 0; y < kSrcH; ++y)
    {
        for (int x = solid[y * 2]; x < solid[y * 2 + 1]; ++x)
        {
            unread[y * kSrcW + x] = 7;
        }
    }
    const auto draw = [&](bool spans, int destX, int destY, uint8_t alpha, bool clip)
    {
        std::vector<uint8_t> target(static_cast<size_t>(kDstW) * kDstH * 2);
        for (size_t i = 0; i < target.size(); ++i)
        {
            target[i] = static_cast<uint8_t>(i * 5 + 11);
        }
        const QuadBlit::Source s =
            QuadBlit::MakeSource(spans ? unread.data() : mask.data(), kSrcW, kSrcH, QuadBlit::PixelLayout::Alpha8(),
                                 false, spans ? solid.data() : nullptr);
        QuadBlit::ClearClipStack();
        if (clip)
        {
            QuadBlit::PushClipRect(destX + 5, destY + 3, destX + 19, destY + 14);
        }
        QuadBlit::BlitScaled(s, target.data(), kDstW, kDstH, Deki::ColorFormat::RGB565, destX, destY, kSrcW, kSrcH, 28,
                             137, 252, alpha);
        QuadBlit::ClearClipStack();
        return target;
    };
    const int positions[][2] = { { 6, 4 }, { -5, 3 }, { 20, -4 }, { -12, -8 }, { 30, 20 } };
    for (const auto& pos : positions)
    {
        for (int alpha : { 255, 128, 1 })
        {
            for (bool clip : { false, true })
            {
                EXPECT_EQ(draw(true, pos[0], pos[1], static_cast<uint8_t>(alpha), clip),
                          draw(false, pos[0], pos[1], static_cast<uint8_t>(alpha), clip))
                    << "alpha " << alpha << " at " << pos[0] << "," << pos[1] << " clip " << clip;
            }
        }
    }
}

// The biggest solid block is the same read from the runs as from the pixels.
TEST(SolidSpans, TheInteriorIsTheSameFromTheRuns)
{
    for (int corner : { 0, 3, 9 })
    {
        std::vector<uint8_t> mask(kSrcW * kSrcH, 0);
        std::vector<int16_t> solid(kSrcH * 2, 0);
        for (int y = 0; y < kSrcH; ++y)
        {
            const int inset = std::max({ 0, corner - y, corner - (kSrcH - 1 - y) });
            std::fill(mask.begin() + y * kSrcW + inset, mask.begin() + (y + 1) * kSrcW - inset, uint8_t{ 255 });
            solid[y * 2] = static_cast<int16_t>(inset);
            solid[y * 2 + 1] = static_cast<int16_t>(kSrcW - inset);
        }
        int32_t a[4] = {}, b[4] = {};
        const auto plain = QuadBlit::MakeSource(mask.data(), kSrcW, kSrcH, QuadBlit::PixelLayout::Alpha8());
        const auto told =
            QuadBlit::MakeSource(mask.data(), kSrcW, kSrcH, QuadBlit::PixelLayout::Alpha8(), false, solid.data());
        ASSERT_TRUE(QuadBlit::OpaqueInterior(plain, a[0], a[1], a[2], a[3]));
        ASSERT_TRUE(QuadBlit::OpaqueInterior(told, b[0], b[1], b[2], b[3]));
        for (int i = 0; i < 4; ++i)
        {
            EXPECT_EQ(a[i], b[i]) << "corner " << corner << ", edge " << i;
        }
        EXPECT_GE((a[2] - a[0]) * (a[3] - a[1]), (kSrcW - 2 * corner) * kSrcH) << "corner " << corner;
    }
}
