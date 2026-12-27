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

// --- RGB888 targets -----------------------------------------------------------

namespace
{

// The blender on an RGB888 target, red first, as is what it blends.
bool Blend888(const QuadBlit::RectBlend& b)
{
    ++g_Calls;
    g_Last = b;
    if (!b.targetRgb888)
    {
        ADD_FAILURE() << "an RGB565 target";
        return false;
    }
    EXPECT_EQ(b.sourceStrideBytes % 4, 0);
    EXPECT_EQ(b.sourceStrideBytes % b.sourceBytes, 0);
    EXPECT_EQ(b.sourceAlpha, b.sourceBytes == 4);
    for (int32_t y = 0; y < b.height; ++y)
    {
        const uint8_t* sp = b.source + static_cast<size_t>(b.sourceY + y) * b.sourceStrideBytes +
                            static_cast<size_t>(b.sourceX) * b.sourceBytes;
        uint8_t* dp = reinterpret_cast<uint8_t*>(b.target) + (static_cast<size_t>(b.y + y) * b.targetWidth + b.x) * 3;
        for (int32_t x = 0; x < b.width; ++x, dp += 3, sp += b.sourceBytes)
        {
            uint32_t c[3] = { sp[0], sp[1], sp[2] };
            if (b.sourceBytes == 2)
            {
                uint16_t v;
                std::memcpy(&v, sp, 2);
                c[0] = static_cast<uint32_t>(v >> 11) << 3;
                c[1] = static_cast<uint32_t>((v >> 5) & 0x3F) << 2;
                c[2] = static_cast<uint32_t>(v & 0x1F) << 3;
            }
            const uint32_t a = b.sourceAlpha ? (sp[3] * b.alpha + 127) / 255 : b.alpha;
            for (int i = 0; i < 3; ++i)
            {
                dp[i] = static_cast<uint8_t>((c[i] * a + dp[i] * (255 - a) + 127) / 255);
            }
        }
    }
    return true;
}

std::vector<uint8_t> Target888()
{
    std::vector<uint8_t> target(static_cast<size_t>(kTW) * kTH * 3);
    for (size_t i = 0; i < target.size(); ++i)
    {
        target[i] = static_cast<uint8_t>(i * 173u + 5u);
    }
    return target;
}

struct Picture888
{
    const char* name;
    QuadBlit::PixelLayout layout;
    bool alpha;
};
const Picture888 kPictures888[] = { { "RGB565", QuadBlit::PixelLayout::RGB565(), false },
                                    { "RGB565A8", QuadBlit::PixelLayout::RGB565A8(), true },
                                    { "RGB888", QuadBlit::PixelLayout::RGB888(), false },
                                    { "RGBA8888", QuadBlit::PixelLayout::RGBA8888(), true } };

std::vector<uint8_t> Draw888(const std::vector<uint8_t>& src, const Picture888& k, int w, int h, int x, int y, Tint t)
{
    std::vector<uint8_t> target = Target888();
    QuadBlit::Source s = QuadBlit::MakeSource(src.data(), w, h, k.layout);
    QuadBlit::ClearClipStack();
    QuadBlit::BlitScaled(s, target.data(), kTW, kTH, Deki::ColorFormat::RGB888, x, y, w, h, t.r, t.g, t.b, t.a);
    return target;
}

int Apart888(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    int most = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        most = std::max(most, std::abs(a[i] - b[i]));
    }
    return most;
}

}

TEST_F(RectBlendTest, OnAnRgb888TargetEveryPictureIsBlended)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    for (const Picture888& k : kPictures888)
    {
        // A width whose rows are whole words apart in every layout, and one
        // whose rows are in none but RGBA8888.
        for (const int w : { 300, 201 })
        {
            const int h = 120, bpp = k.layout.bytesPerPixel;
            std::vector<uint8_t> src(static_cast<size_t>(w) * h * bpp);
            for (size_t i = 0; i < src.size(); ++i)
            {
                src[i] = static_cast<uint8_t>(i * 91u + (i >> 7));
            }
            for (const Tint t : { Tint{ 255, 255, 255, 117 }, Tint{ 255, 180, 84, 61 }, Tint{ 255, 255, 255, 255 },
                                  Tint{ 90, 180, 255, 255 } })
            {
                SCOPED_TRACE(testing::Message() << k.name << " " << w << " wide, tint " << int(t.r) << " at " << int(t.a));
                QuadBlit::RegisterRectBlend(nullptr, 0);
                const std::vector<uint8_t> cpu = Draw888(src, k, w, h, -15, 30, t);
                QuadBlit::RegisterRectBlend(&Blend888, 1000, 1 << 20, true);
                g_Calls = 0;
                std::vector<uint8_t> drawn;
                for (int frame = 0; frame < 8 && g_Calls == 0; ++frame)
                {
                    drawn = Draw888(src, k, w, h, -15, 30, t);
                    if (g_Calls == 0)
                    {
                        EXPECT_EQ(drawn, cpu) << "frame " << frame;
                    }
                    QuadBlit::NextFrame();
                }
                const bool blends = t.a != 255 || (k.alpha && t.r != 255);
                EXPECT_EQ(g_Calls, blends ? 1 : 0);
                EXPECT_LE(Apart888(cpu, drawn), 2);
                // From its own pixels when it is plain and the blender reads
                // them as they are.
                const bool own = t.g == 255 && bpp * w % 4 == 0 && std::strcmp(k.name, "RGB565A8") != 0;
                if (blends)
                {
                    EXPECT_EQ(g_Last.source == src.data(), own);
                    EXPECT_EQ(g_Last.sourceSerial == 0, own);
                    EXPECT_EQ(g_Last.sourceX, 15);
                }
            }
        }
    }
}

TEST_F(RectBlendTest, OnAnRgb888TargetRunsAreBlendedFromACopy)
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
        std::vector<uint8_t> target = Target888();
        QuadBlit::ClearClipStack();
        QuadBlit::BlitRuns(runs.data(), 120, 90, target.data(), kTW, kTH, Deki::ColorFormat::RGB888, 250, -10, t.r, t.g,
                           t.b, t.a);
        return target;
    };
    const Tint t{ 255, 226, 188, 99 };
    const std::vector<uint8_t> cpu = draw(t);
    QuadBlit::RegisterRectBlend(&Blend888, 1000, 1 << 20, true);
    std::vector<uint8_t> drawn;
    for (int frame = 0; frame < 6 && g_Calls == 0; ++frame)
    {
        drawn = draw(t);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(g_Calls, 1);
    EXPECT_LE(Apart888(cpu, drawn), 2);
}

// A blender that only draws RGB565 is never handed another target, and a
// picture drawn on both kinds of target has a copy for each.
TEST_F(RectBlendTest, AnRgb888TargetIsOnlyForABlenderThatDrawsThere)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    const std::vector<uint8_t> src = Picture(300, 180, false);
    const Tint warm{ 255, 226, 188, 140 };
    QuadBlit::RegisterRectBlend(&Blend, 1000, 1 << 20);
    for (int frame = 0; frame < 6; ++frame)
    {
        Draw888(src, kPictures888[0], 300, 180, 3, 4, warm);
        QuadBlit::NextFrame();
    }
    EXPECT_EQ(g_Calls, 0);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 0u);

    QuadBlit::RegisterRectBlend(&Blend888, 1000, 1 << 20, true);
    Draw888(src, kPictures888[0], 300, 180, 3, 4, warm);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 1u);
    Draw(src, 300, 180, false, 3, 4, warm);
    EXPECT_EQ(QuadBlit::BlendCopyEntries(), 2u);
}

// A strip played back from a recording is drawn by the two cores and the
// blender in turns: what each draws lands over what came before it.
TEST_F(RectBlendTest, AStripPlayedBackIsDrawnInOrderByTheCoresAndTheBlender)
{
    if (!TargetIsTheProcessors())
    {
        GTEST_SKIP();
    }
    constexpr int kFW = 320, kFH = 240, kRows = 20;
    const std::vector<uint8_t> back = Picture(kFW, kFH, false);
    const std::vector<uint8_t> panel = Picture(300, 100, true);
    const std::vector<uint8_t> icon = Picture(40, 40, true);
    std::vector<uint8_t> runs(static_cast<size_t>(120) * 90 * 5 + 90 * 2 + 16);
    ASSERT_GT(QuadBlit::PackRuns(Picture(120, 90, true).data(), 120, 90, 120 * 3, false, false, runs.data(), runs.size()),
              0u);
    static int s_Splits = 0;
    const QuadBlit::ParallelRowsFn before = QuadBlit::GetParallelRows();
    for (const Deki::ColorFormat format : { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888 })
    {
        const bool rgb888 = format == Deki::ColorFormat::RGB888;
        SCOPED_TRACE(rgb888 ? "RGB888" : "RGB565");
        const size_t bpp = rgb888 ? 3 : 2;
        const auto draw = [&](uint8_t* to)
        {
            const auto blit = [&](const std::vector<uint8_t>& px, int w, int h, bool alpha, int x, int y, Tint t,
                                  bool owned = false)
            {
                QuadBlit::Source s = QuadBlit::MakeSource(
                    px.data(), w, h, alpha ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565());
                s.ownsPixels = owned;
                QuadBlit::BlitScaled(s, to, kFW, kFH, format, x, y, w, h, t.r, t.g, t.b, t.a);
            };
            QuadBlit::ClearClipStack();
            // A background as it is, things on it, a fade over those, and
            // more over the fade.
            blit(back, kFW, kFH, false, 0, 0, Tint{ 255, 255, 255, 255 });
            blit(icon, 40, 40, true, 30, 60, Tint{ 255, 255, 255, 255 });
            QuadBlit::PushClipRect(10, 33, 290, 170);
            blit(panel, 300, 100, true, -7, 51, Tint{ 255, 255, 255, 140 });
            QuadBlit::PopClipRect();
            QuadBlit::BlitRuns(runs.data(), 120, 90, to, kFW, kFH, format, 180, 70, 255, 200, 90, 101);
            blit(icon, 40, 40, true, 60, 80, Tint{ 90, 255, 255, 255 });
            blit(panel, 300, 100, true, 5, 130, Tint{ 255, 255, 255, 90 }, true);
        };
        QuadBlit::RegisterRectBlend(nullptr, 0);
        std::vector<uint8_t> cpu(static_cast<size_t>(kFW) * kFH * bpp, 0);
        draw(cpu.data());

        QuadBlit::RegisterRectBlend(rgb888 ? &Blend888 : &Blend, 256, 1 << 20, true);
        QuadBlit::RegisterParallelRows(
            [](QuadBlit::RowsJob job, void* context, int32_t startY, int32_t splitY, int32_t endY)
            {
                ++s_Splits;
                // The lower half first: neither may lean on the other.
                job(context, splitY, endY);
                job(context, startY, splitY);
                return true;
            },
            256);
        std::vector<uint8_t> recorded(cpu.size());
        std::vector<uint8_t> drawn(cpu.size(), 0);
        for (int frame = 0; frame < 6; ++frame)
        {
            QuadBlit::NextFrame();
            g_Calls = 0;
            s_Splits = 0;
            ASSERT_TRUE(QuadBlit::BeginRecording(recorded.data(), kFW, kFH, format));
            draw(recorded.data());
            const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
            ASSERT_NE(rec, nullptr);
            for (int top = 0; top < kFH; top += kRows)
            {
                // In two parts across: the columns asked for only.
                uint8_t* const rows = drawn.data() + static_cast<size_t>(top) * kFW * bpp;
                QuadBlit::PlayStrip(*rec, rows, top, top + kRows, 0, 200);
                QuadBlit::PlayStrip(*rec, rows, top, top + kRows, 200, kFW);
            }
            int most = 0;
            if (rgb888)
            {
                most = Apart888(cpu, drawn);
            }
            else
            {
                std::vector<uint16_t> a(cpu.size() / 2), b(cpu.size() / 2);
                std::memcpy(a.data(), cpu.data(), cpu.size());
                std::memcpy(b.data(), drawn.data(), drawn.size());
                most = Apart(a, b);
            }
            EXPECT_LE(most, rgb888 ? 4 : 2) << "frame " << frame;
        }
        EXPECT_GT(g_Calls, 10);
        EXPECT_GT(s_Splits, 10);
        // The panel and the runs have a copy; the picture that goes away
        // after the frame has none.
        EXPECT_EQ(QuadBlit::BlendCopyEntries(), 2u);
    }
    QuadBlit::RegisterParallelRows(before, 0);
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
