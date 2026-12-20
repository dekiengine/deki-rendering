// A platform's blender (QuadBlit::RegisterRectBlend) draws a faded picture as
// one rectangle: a plain RGB565 picture from its own pixels, a picture in a
// colour, with an alpha of its own, or kept as runs from a copy the blender
// reads, made over the frames after the fade starts. What it draws is what
// the CPU draws, to a step of a channel; a picture it does not take, the CPU
// draws exactly.

#include <gtest/gtest.h>

#include <deki/Engine.h>
#include "PixelFormat.h"
#include "QuadBlit.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{

constexpr int kTW = 320, kTH = 200;

int g_Calls = 0;
bool g_Refuse = false;
QuadBlit::RectBlend g_Last = {};

// The blender, on the CPU: each pixel of the part at its alpha times the
// fade's over the target's, eight bits a channel.
bool Blend(const QuadBlit::RectBlend& b)
{
    ++g_Calls;
    g_Last = b;
    if (g_Refuse)
    {
        return false;
    }
    for (int32_t y = 0; y < b.height; ++y)
    {
        const uint8_t* sp = b.source + static_cast<size_t>(b.sourceY + y) * b.sourceStrideBytes +
                            static_cast<size_t>(b.sourceX) * (b.sourceAlpha ? 4 : 2);
        uint16_t* dp = b.target + static_cast<size_t>(b.y + y) * b.targetWidth + b.x;
        for (int32_t x = 0; x < b.width; ++x, ++dp)
        {
            uint32_t r, g, bl, a = b.alpha;
            if (b.sourceAlpha)
            {
                bl = sp[0];
                g = sp[1];
                r = sp[2];
                a = (sp[3] * a + 127) / 255;
                sp += 4;
            }
            else
            {
                uint16_t c;
                std::memcpy(&c, sp, 2);
                r = (c >> 11) << 3;
                g = ((c >> 5) & 0x3F) << 2;
                bl = (c & 0x1F) << 3;
                sp += 2;
            }
            const uint16_t d = *dp;
            const uint32_t dr = (d >> 11) << 3, dg = ((d >> 5) & 0x3F) << 2, db = (d & 0x1F) << 3;
            const uint32_t orr = (r * a + dr * (255 - a) + 127) / 255;
            const uint32_t og = (g * a + dg * (255 - a) + 127) / 255;
            const uint32_t ob = (bl * a + db * (255 - a) + 127) / 255;
            *dp = static_cast<uint16_t>(((orr >> 3) << 11) | ((og >> 2) << 5) | (ob >> 3));
        }
    }
    return true;
}

std::vector<uint8_t> Picture(int w, int h, bool alpha)
{
    const int bpp = alpha ? 3 : 2;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * bpp);
    for (int i = 0; i < w * h; ++i)
    {
        DekiPixel::Store565(&px[static_cast<size_t>(i) * bpp], static_cast<uint16_t>(0x2C51u * (i + 1)));
        if (alpha)
        {
            const int a = (i / 7) % 4;
            px[static_cast<size_t>(i) * bpp + 2] = static_cast<uint8_t>(a == 0 ? 0 : (a == 1 ? 255 : (a == 2 ? 120 : 33)));
        }
    }
    return px;
}

std::vector<uint16_t> Target()
{
    std::vector<uint16_t> target(static_cast<size_t>(kTW) * kTH);
    for (size_t i = 0; i < target.size(); ++i)
    {
        target[i] = static_cast<uint16_t>(i * 2749u + 5u);
    }
    return target;
}

struct Tint
{
    uint8_t r, g, b, a;
};

std::vector<uint16_t> Draw(const std::vector<uint8_t>& src, int w, int h, bool alpha, int x, int y, Tint t)
{
    std::vector<uint16_t> target = Target();
    QuadBlit::Source s = QuadBlit::MakeSource(src.data(), w, h,
                                              alpha ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565());
    QuadBlit::ClearClipStack();
    QuadBlit::BlitScaled(s, reinterpret_cast<uint8_t*>(target.data()), kTW, kTH, Deki::ColorFormat::RGB565, x, y, w, h,
                         t.r, t.g, t.b, t.a);
    return target;
}

// The most any channel of any pixel differs by, in its own steps.
int Apart(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b)
{
    int most = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const int dr = std::abs((a[i] >> 11) - (b[i] >> 11));
        const int dg = std::abs(((a[i] >> 5) & 0x3F) - ((b[i] >> 5) & 0x3F));
        const int db = std::abs((a[i] & 0x1F) - (b[i] & 0x1F));
        most = std::max(most, std::max(dr, std::max(dg, db)));
    }
    return most;
}

// The blender reads pixels as the processor stores them: a target kept the
// other way round is the CPU's.
bool TargetIsTheProcessors()
{
    return DekiPixel::ToMemory565(0x1234) == 0x1234;
}

class RectBlendTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        QuadBlit::ClearScaledCache();
        QuadBlit::RegisterRectBlend(nullptr, 0);
        g_Calls = 0;
        g_Refuse = false;
    }
    void TearDown() override
    {
        QuadBlit::RegisterRectBlend(nullptr, 0);
        QuadBlit::ClearScaledCache();
    }
};

}

TEST_F(RectBlendTest, APlainFadeGoesToTheBlenderFromItsOwnPixels)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> src = Picture(300, 180, false);
    const Tint fade{ 255, 255, 255, 117 };
    const std::vector<uint16_t> cpu = Draw(src, 300, 180, false, 40, 50, fade);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    const std::vector<uint16_t> blended = Draw(src, 300, 180, false, 40, 50, fade);
    EXPECT_EQ(g_Calls, 1);
    EXPECT_EQ(g_Last.source, src.data());
    EXPECT_FALSE(g_Last.sourceAlpha);
    EXPECT_EQ(g_Last.sourceStrideBytes, 600);
    EXPECT_EQ(g_Last.x, 40);
    EXPECT_EQ(g_Last.y, 50);
    EXPECT_EQ(g_Last.width, kTW - 40);
    EXPECT_EQ(g_Last.height, kTH - 50);
    EXPECT_EQ(g_Last.alpha, 117);
    EXPECT_LE(Apart(cpu, blended), 1);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 0u);

    // Off the target's left and top, the part starts inside the picture.
    g_Calls = 0;
    const std::vector<uint16_t> cpuCut = [&]
    {
        QuadBlit::RegisterRectBlend(nullptr, 0);
        std::vector<uint16_t> t = Draw(src, 300, 180, false, -30, -20, fade);
        QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
        return t;
    }();
    const std::vector<uint16_t> cut = Draw(src, 300, 180, false, -30, -20, fade);
    EXPECT_EQ(g_Calls, 1);
    EXPECT_EQ(g_Last.sourceX, 30);
    EXPECT_EQ(g_Last.sourceY, 20);
    EXPECT_LE(Apart(cpuCut, cut), 1);
}

TEST_F(RectBlendTest, WhatTheBlenderDoesNotTakeTheCpuDraws)
{
    const std::vector<uint8_t> src = Picture(300, 180, false);
    const Tint fade{ 255, 255, 255, 90 };
    const std::vector<uint16_t> cpu = Draw(src, 300, 180, false, 3, 4, fade);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    g_Refuse = true;
    EXPECT_EQ(Draw(src, 300, 180, false, 3, 4, fade), cpu);

    // Too small to be worth handing over, opaque, or in a colour with
    // nothing to spend on a copy: not offered.
    g_Refuse = false;
    g_Calls = 0;
    const std::vector<uint8_t> small = Picture(20, 20, false);
    Draw(small, 20, 20, false, 0, 0, fade);
    Draw(src, 300, 180, false, 3, 4, Tint{ 255, 255, 255, 255 });
    EXPECT_EQ(g_Calls, 0);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 0);
    for (int frame = 0; frame < 6; ++frame)
    {
        QuadBlit::NextFrame();
        Draw(src, 300, 180, false, 3, 4, Tint{ 255, 200, 150, 90 });
    }
    EXPECT_EQ(g_Calls, 0);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 0u);
}

TEST_F(RectBlendTest, AFadeInAColourIsBlendedFromACopyMadeOverTheNextFrames)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    // An odd width: the copy's rows are whole 32-bit words apart all the same.
    const std::vector<uint8_t> src = Picture(321, 180, false);
    const Tint warm{ 255, 226, 188, 140 };
    const std::vector<uint16_t> cpu = Draw(src, 321, 180, false, -5, 7, warm);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);

    // The first frame is the CPU's: the colour may be one step of many.
    EXPECT_EQ(Draw(src, 321, 180, false, -5, 7, warm), cpu);
    EXPECT_EQ(g_Calls, 0);
    // Then the copy is made, a part a frame, the CPU drawing meanwhile.
    int frames = 0;
    while (g_Calls == 0 && frames < 20)
    {
        QuadBlit::NextFrame();
        const std::vector<uint16_t> drawn = Draw(src, 321, 180, false, -5, 7, warm);
        ++frames;
        if (g_Calls == 0)
        {
            EXPECT_EQ(drawn, cpu) << "frame " << frames;
        }
        else
        {
            EXPECT_LE(Apart(cpu, drawn), 1);
        }
    }
    EXPECT_EQ(g_Calls, 1);
    // 57 780 pixels are more than a frame's share
    EXPECT_GT(frames, 1);
    EXPECT_NE(g_Last.source, src.data());
    EXPECT_FALSE(g_Last.sourceAlpha);
    EXPECT_EQ(g_Last.sourceStrideBytes, 322 * 2);
    EXPECT_EQ(g_Last.sourceX, 5);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 1u);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), static_cast<size_t>(322) * 2 * 180);

    // The same picture in another colour is another copy; at another alpha
    // it is the same one.
    QuadBlit::NextFrame();
    g_Calls = 0;
    Draw(src, 321, 180, false, -5, 7, Tint{ 255, 226, 188, 30 });
    EXPECT_EQ(g_Calls, 1);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 1u);
    Draw(src, 321, 180, false, -5, 7, Tint{ 200, 226, 255, 30 });
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 2u);
}

TEST_F(RectBlendTest, APictureWithAlphaIsBlendedFromACopyWithItsAlpha)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> src = Picture(200, 150, true);
    for (const Tint t : { Tint{ 255, 255, 255, 128 }, Tint{ 255, 180, 84, 61 } })
    {
        QuadBlit::RegisterRectBlend(nullptr, 0);
        const std::vector<uint16_t> cpu = Draw(src, 200, 150, true, 60, 20, t);
        QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
        g_Calls = 0;
        std::vector<uint16_t> drawn;
        for (int frame = 0; frame < 6 && g_Calls == 0; ++frame)
        {
            drawn = Draw(src, 200, 150, true, 60, 20, t);
            QuadBlit::NextFrame();
        }
        EXPECT_EQ(g_Calls, 1);
        EXPECT_TRUE(g_Last.sourceAlpha);
        EXPECT_EQ(g_Last.sourceStrideBytes, 200 * 4);
        EXPECT_LE(Apart(cpu, drawn), 1);
    }
}

TEST_F(RectBlendTest, APictureWithAlphaAtFullStrengthIsBlendedToo)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> src = Picture(200, 150, true);
    const Tint full{ 255, 255, 255, 255 };
    const std::vector<uint16_t> cpu = Draw(src, 200, 150, true, 60, 20, full);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    std::vector<uint16_t> drawn;
    for (int frame = 0; frame < 6 && g_Calls == 0; ++frame)
    {
        drawn = Draw(src, 200, 150, true, 60, 20, full);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(g_Calls, 1);
    EXPECT_TRUE(g_Last.sourceAlpha);
    EXPECT_EQ(g_Last.alpha, 255);
    EXPECT_LE(Apart(cpu, drawn), 1);

    // A picture with no alpha of its own at full strength is a plain copy:
    // nothing to blend.
    g_Calls = 0;
    const std::vector<uint8_t> opaque = Picture(200, 150, false);
    for (int frame = 0; frame < 4; ++frame)
    {
        Draw(opaque, 200, 150, false, 60, 20, full);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(g_Calls, 0);
}

TEST_F(RectBlendTest, RunsAreBlendedFromACopy)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> src = Picture(120, 90, true);
    std::vector<uint8_t> runs(static_cast<size_t>(120) * 90 * 5 + 90 * 2 + 16);
    ASSERT_GT(QuadBlit::PackRuns(src.data(), 120, 90, 120 * 3, false, false, runs.data(), runs.size()), 0u);
    auto draw = [&runs](Tint t)
    {
        std::vector<uint16_t> target = Target();
        QuadBlit::ClearClipStack();
        QuadBlit::BlitRuns(runs.data(), 120, 90, reinterpret_cast<uint8_t*>(target.data()), kTW, kTH, 250, -10, t.r, t.g,
                           t.b, t.a);
        return target;
    };
    const Tint t{ 255, 226, 188, 99 };
    const std::vector<uint16_t> cpu = draw(t);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    std::vector<uint16_t> drawn;
    for (int frame = 0; frame < 6 && g_Calls == 0; ++frame)
    {
        drawn = draw(t);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(g_Calls, 1);
    EXPECT_TRUE(g_Last.sourceAlpha);
    EXPECT_EQ(g_Last.sourceY, 10);
    EXPECT_EQ(g_Last.width, kTW - 250);
    EXPECT_LE(Apart(cpu, drawn), 1);
}

TEST_F(RectBlendTest, AColourThatChangesEveryFrameGetsNoCopy)
{
    const std::vector<uint8_t> src = Picture(200, 150, false);
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    for (int frame = 0; frame < 300; ++frame)
    {
        QuadBlit::NextFrame();
        Draw(src, 200, 150, false, 10, 10, Tint{ static_cast<uint8_t>(frame), 200, 100, 128 });
    }
    EXPECT_EQ(g_Calls, 0);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 0u);
    EXPECT_LE(QuadBlit::BlendCopyEntries(), 384u);
}

// A picture drawn scaled is blended from a copy of its scaled copy. That one
// goes half an hour after it is last drawn, and its memory to another picture's: the
// blender's copy must go with it, or the other picture shows this one.
TEST_F(RectBlendTest, ACopyOfAScaledCopyGoesWithIt)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> icon = Picture(48, 48, true);
    QuadBlit::RegisterRectBlend(&Blend, 100, 100000);
    for (int frame = 0; frame < 6; ++frame)
    {
        std::vector<uint16_t> target = Target();
        QuadBlit::Source s = QuadBlit::MakeSource(icon.data(), 48, 48, QuadBlit::PixelLayout::RGB565A8());
        s.cacheScaled = true;
        QuadBlit::ClearClipStack();
        QuadBlit::BlitScaled(s, reinterpret_cast<uint8_t*>(target.data()), kTW, kTH, Deki::ColorFormat::RGB565, 10, 10,
                             28, 28, 120, 140, 160, 255);
        QuadBlit::NextFrame();
    }
    ASSERT_GT(QuadBlit::ScaledCacheBytes(), 0u);
    ASSERT_GT(QuadBlit::BlendCopyBytes(), 0u);
    for (int frame = 0; frame < 108100; ++frame)
    {
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::ScaledCacheBytes(), 0u);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 0u);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 0u);
}

TEST_F(RectBlendTest, CopiesGoWithTheirPictureWithTheirBudgetAndWhenNotDrawn)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> a = Picture(100, 100, false);
    const std::vector<uint8_t> b = Picture(100, 100, false);
    const std::vector<uint8_t> c = Picture(100, 100, false);
    const Tint t{ 255, 226, 188, 99 };
    // Room for two copies of 20 000 bytes, not three.
    QuadBlit::RegisterRectBlend(&Blend, 1000, 50000);
    auto fade = [&t](const std::vector<uint8_t>& src)
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            Draw(src, 100, 100, false, 0, 0, t);
            QuadBlit::NextFrame();
        }
    };
    fade(a);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 20000u);
    fade(b);
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 40000u);
    fade(c);
    // a's made way for c's
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 40000u);

    // The picture's pixels go away: so does its copy.
    QuadBlit::ForgetScaled(b.data(), b.size());
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 20000u);

    // Kept for the next time it fades; not faded for half an hour: dropped.
    for (int frame = 0; frame < 3000; ++frame)
    {
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 20000u);
    for (int frame = 0; frame < 105200; ++frame)
    {
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(QuadBlit::BlendCopyBytes(), 0u);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 0u);
}
