// A frame's blits recorded (BeginRecording) and played back in strips
// (PlayRecording) give the pixels drawing them would: every kind of blit, a
// clip, a fill, in strips of any height, two strips at once on two threads.
// Anything written into the frame other than by a blit gives the recording
// up, and pixels freed after their blit are kept for the playing back.

#include <gtest/gtest.h>

#include <deki/Engine.h>
#include "PixelFormat.h"
#include "QuadBlit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace
{

constexpr int kW = 120, kH = 90;
constexpr uint16_t kClear = 0x1234;

std::vector<uint8_t> Picture(int w, int h, bool alpha, uint16_t seed)
{
    const int bpp = alpha ? 3 : 2;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * bpp);
    for (int i = 0; i < w * h; ++i)
    {
        DekiPixel::Store565(&px[static_cast<size_t>(i) * bpp], static_cast<uint16_t>(seed * (i + 3)));
        if (alpha)
        {
            const int a = (i / 5) % 3;
            px[static_cast<size_t>(i) * bpp + 2] = static_cast<uint8_t>(a == 0 ? 0 : (a == 1 ? 255 : 90));
        }
    }
    return px;
}

struct Pictures
{
    std::vector<uint8_t> opaque = Picture(17, 11, false, 0x2C51);
    std::vector<uint8_t> clear = Picture(23, 19, true, 0x1F3B);
    std::vector<uint8_t> runs;
    std::vector<uint8_t> glyphs;  // one byte a pixel, as baked text
    Pictures()
    {
        glyphs.resize(37 * 13);
        for (size_t i = 0; i < glyphs.size(); ++i)
        {
            glyphs[i] = static_cast<uint8_t>((i * 7) % 5 == 0 ? 0 : ((i * 13) % 3 == 0 ? 255 : 40 + (i * 29) % 200));
        }
        runs.resize(64 * 1024);
        runs.resize(QuadBlit::PackRuns(clear.data(), 23, 19, 23 * 3, false, false, runs.data(), runs.size()));
    }
};

// The frame's blits: a clear, an opaque picture at 2x (and 3x, clipped), one
// with alpha 1:1 and scaled, tinted, turned, and drawn from runs.
void Draw(const Pictures& p, uint8_t* target, bool recording, bool ownsPixels = false)
{
    using QuadBlit::PixelLayout;
    QuadBlit::ClearClipStack();
    uint8_t pixel[4] = {};
    DekiPixel::Store565(pixel, kClear);
    if (recording)
    {
        QuadBlit::RecordFill(0, 0, kW, kH, pixel);
    }
    else
    {
        for (int i = 0; i < kW * kH; ++i)
        {
            std::memcpy(target + i * 2, pixel, 2);
        }
    }
    QuadBlit::Source opaque = QuadBlit::MakeSource(p.opaque.data(), 17, 11, PixelLayout::RGB565());
    QuadBlit::Source clear = QuadBlit::MakeSource(p.clear.data(), 23, 19, PixelLayout::RGB565A8());
    clear.ownsPixels = ownsPixels;
    QuadBlit::BlitScaled(opaque, target, kW, kH, Deki::ColorFormat::RGB565, -5, 3, 34, 22);
    QuadBlit::PushClipRect(10, 20, 90, 61);
    QuadBlit::BlitScaled(opaque, target, kW, kH, Deki::ColorFormat::RGB565, 13, 15, 51, 33);
    QuadBlit::BlitScaled(clear, target, kW, kH, Deki::ColorFormat::RGB565, 40, 30, 23, 19);
    QuadBlit::PopClipRect();
    QuadBlit::BlitScaled(clear, target, kW, kH, Deki::ColorFormat::RGB565, 70, 50, 46, 38, 200, 120, 255, 255);
    QuadBlit::BlitScaled(clear, target, kW, kH, Deki::ColorFormat::RGB565, 5, 60, 31, 25, 255, 255, 255, 140);
    QuadBlit::Blit(clear, target, kW, kH, Deki::ColorFormat::RGB565, 60, 20, 1.5f, 1.5f, 0.6f, 0.5f, 0.5f);
    QuadBlit::BlitRuns(p.runs.data(), 23, 19, target, kW, kH, 95, 2, 255, 255, 255, 255);
    // Text: a one-byte-a-pixel bake in one colour, 1:1, and at a tint's alpha.
    QuadBlit::Source text = QuadBlit::MakeSource(p.glyphs.data(), 37, 13, PixelLayout::Alpha8());
    QuadBlit::BlitScaled(text, target, kW, kH, Deki::ColorFormat::RGB565, 41, 61, 37, 13, 140, 150, 170, 255);
    QuadBlit::BlitScaled(text, target, kW, kH, Deki::ColorFormat::RGB565, 3, 40, 37, 13, 255, 255, 255, 120);
}

std::vector<uint8_t> Drawn(const Pictures& p)
{
    std::vector<uint8_t> frame(static_cast<size_t>(kW) * kH * 2, 0xEE);
    Draw(p, frame.data(), false);
    return frame;
}

// Rows [top, top + rows) of the recording, played into a strip of their own
// and copied into `frame`.
void PlayInto(const QuadBlit::RecordedFrame& rec, std::vector<uint8_t>& frame, int top, int rows, int lane)
{
    rows = std::min(rows, kH - top);
    std::vector<uint8_t> strip(static_cast<size_t>(kW) * rows * 2, 0x77);
    QuadBlit::PlayRecording(rec, strip.data(), top, top + rows, lane);
    std::memcpy(&frame[static_cast<size_t>(top) * kW * 2], strip.data(), strip.size());
}

}  // namespace

TEST(RecordedFrames, PlayedBackInStripsTheBlitsMatchDrawingThem)
{
    const Pictures p;
    const std::vector<uint8_t> expected = Drawn(p);
    std::vector<uint8_t> stand(static_cast<size_t>(kW) * kH * 2, 0);
    ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kW, kH, Deki::ColorFormat::RGB565));
    EXPECT_TRUE(QuadBlit::IsRecording(stand.data()));
    Draw(p, stand.data(), true);
    const char* why = nullptr;
    const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording(&why);
    ASSERT_NE(rec, nullptr) << (why ? why : "");
    EXPECT_FALSE(QuadBlit::IsRecording(stand.data()));
    EXPECT_GT(QuadBlit::RecordedCount(*rec), 6u);
    for (uint8_t b : stand)
    {
        ASSERT_EQ(b, 0) << "nothing drawn into the frame recorded";
    }

    for (int rows : { 1, 7, 16, 48, kH })
    {
        std::vector<uint8_t> frame(expected.size(), 0x55);
        for (int top = 0, lane = 0; top < kH; top += rows, lane ^= 1)
        {
            PlayInto(*rec, frame, top, rows, lane);
        }
        EXPECT_EQ(frame, expected) << "strips of " << rows;
    }

    // Two strips at a time, the second on another thread.
    for (int rows : { 5, 12 })
    {
        std::vector<uint8_t> frame(expected.size(), 0x55);
        for (int top = 0; top < kH; top += 2 * rows)
        {
            std::vector<uint8_t> a = frame, b = frame;
            std::thread other([&] {
                if (top + rows < kH)
                {
                    PlayInto(*rec, b, top + rows, rows, 1);
                }
            });
            PlayInto(*rec, a, top, rows, 0);
            other.join();
            const int aRows = std::min(rows, kH - top);
            std::memcpy(&frame[static_cast<size_t>(top) * kW * 2], &a[static_cast<size_t>(top) * kW * 2],
                        static_cast<size_t>(aRows) * kW * 2);
            if (top + rows < kH)
            {
                const int bRows = std::min(rows, kH - top - rows);
                std::memcpy(&frame[static_cast<size_t>(top + rows) * kW * 2],
                            &b[static_cast<size_t>(top + rows) * kW * 2], static_cast<size_t>(bRows) * kW * 2);
            }
        }
        EXPECT_EQ(frame, expected) << "two at a time, strips of " << rows;
    }
    QuadBlit::FlushPlayStats();
}

// Played back only between two columns, the blits draw there what they draw
// in the whole rows, and nothing on either side.
TEST(RecordedFrames, PlayedBackBetweenColumnsOnlyThoseAreDrawn)
{
    const Pictures p;
    const std::vector<uint8_t> expected = Drawn(p);
    std::vector<uint8_t> stand(static_cast<size_t>(kW) * kH * 2, 0);
    ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kW, kH, Deki::ColorFormat::RGB565));
    Draw(p, stand.data(), true);
    const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
    ASSERT_NE(rec, nullptr);
    struct Columns
    {
        int first;
        int last;
    };
    const std::array<Columns, 5> columnRanges = { { { 0, kW }, { 7, 61 }, { 33, 34 }, { 90, kW + 40 }, { -10, 12 } } };
    for (const Columns& cols : columnRanges)
    {
        for (int rows : { 5, kH })
        {
            for (int top = 0; top < kH; top += rows)
            {
                const int n = std::min(rows, kH - top);
                std::vector<uint8_t> strip(static_cast<size_t>(kW) * n * 2, 0x77);
                QuadBlit::PlayRecording(*rec, strip.data(), top, top + n, 0, cols.first, cols.last);
                for (int y = 0; y < n; ++y)
                {
                    for (int x = 0; x < kW; ++x)
                    {
                        const size_t at = (static_cast<size_t>(y) * kW + x) * 2;
                        const size_t whole = (static_cast<size_t>(top + y) * kW + x) * 2;
                        const bool inside = x >= cols.first && x < cols.last;
                        const uint8_t want0 = inside ? expected[whole] : 0x77;
                        const uint8_t want1 = inside ? expected[whole + 1] : 0x77;
                        ASSERT_EQ(strip[at], want0)
                            << "columns " << cols.first << ".." << cols.last << ", x " << x << ", y " << top + y;
                        ASSERT_EQ(strip[at + 1], want1);
                    }
                }
            }
        }
    }
    QuadBlit::FlushPlayStats();
}

TEST(RecordedFrames, WritingTheFrameOtherThanByBlitsGivesTheRecordingUp)
{
    std::vector<uint8_t> stand(static_cast<size_t>(kW) * kH * 2, 0);
    for (int way = 0; way < 3; ++way)
    {
        ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kW, kH, Deki::ColorFormat::RGB565));
        if (way == 0)
        {
            QuadBlit::BeforeWriting(stand.data());
        }
        else if (way == 1)
        {
            QuadBlit::NoteWritten(stand.data());
        }
        else
        {
            QuadBlit::AbandonRecording("asked");
        }
        const char* why = nullptr;
        EXPECT_EQ(QuadBlit::EndRecording(&why), nullptr) << way;
        EXPECT_NE(why, nullptr);
    }
    // Writing another buffer does not.
    std::vector<uint8_t> other(16);
    ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kW, kH, Deki::ColorFormat::RGB565));
    QuadBlit::BeforeWriting(other.data());
    QuadBlit::NoteWritten(other.data());
    EXPECT_NE(QuadBlit::EndRecording(), nullptr);
}

TEST(RecordedFrames, PixelsFreedAfterTheirBlitAreKept)
{
    Pictures p;
    const std::vector<uint8_t> expected = Drawn(p);
    std::vector<uint8_t> stand(static_cast<size_t>(kW) * kH * 2, 0);
    ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kW, kH, Deki::ColorFormat::RGB565));
    Draw(p, stand.data(), true, /*ownsPixels=*/true);
    const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
    ASSERT_NE(rec, nullptr);
    // The renderer frees them; here they are written over instead.
    std::fill(p.clear.begin(), p.clear.end(), uint8_t{ 0x99 });
    std::vector<uint8_t> frame(expected.size(), 0x55);
    for (int top = 0; top < kH; top += 10)
    {
        PlayInto(*rec, frame, top, 10, 0);
    }
    EXPECT_EQ(frame, expected);
}

namespace
{
// A platform's fetch: the rows are there only once waited for, two buffers
// taken in turns, each no larger than asked for.
struct Fetcher
{
    std::vector<uint8_t> buffers[2];
    int next = 0;
    const uint8_t* src = nullptr;
    int32_t srcStride = 0, rowBytes = 0, rows = 0;
    int started = 0, waited = 0;
    // Brings zeros, which tells what was drawn from them
    bool blank = false;
};
Fetcher s_Fetcher;

bool Fetch(const uint8_t* src, int32_t srcStride, int32_t rowBytes, int32_t rows, QuadBlit::FetchedRows& out)
{
    Fetcher& f = s_Fetcher;
    EXPECT_EQ(f.started, f.waited) << "one at a time";
    ++f.started;
    f.src = src;
    f.srcStride = srcStride;
    f.rowBytes = rowBytes;
    f.rows = rows;
    f.buffers[f.next].assign(static_cast<size_t>(rowBytes + 5) * static_cast<size_t>(rows), 0xA5);
    out.pixels = f.buffers[f.next].data();
    out.strideBytes = rowBytes + 5;
    return true;
}

void FetchDone()
{
    Fetcher& f = s_Fetcher;
    ++f.waited;
    for (int32_t y = 0; y < f.rows; ++y)
    {
        std::memcpy(&f.buffers[f.next][static_cast<size_t>(y) * static_cast<size_t>(f.rowBytes + 5)],
                    f.src + static_cast<size_t>(y) * static_cast<size_t>(f.srcStride), static_cast<size_t>(f.rowBytes));
    }
    if (f.blank)
    {
        std::fill(f.buffers[f.next].begin(), f.buffers[f.next].end(), uint8_t{ 0 });
    }
    f.next ^= 1;
}

// A platform's sharing: rows go to whichever of two threads asks next.
int s_Shared = 0;
bool ShareOnThread(QuadBlit::SharedRowsJob job, void (*first)(void*), void* context, int32_t startY, int32_t endY)
{
    ++s_Shared;
    std::atomic<int32_t> next{ startY };
    const auto draw = [&](int lane)
    {
        for (int32_t y = next.fetch_add(3); y < endY; y = next.fetch_add(3))
        {
            job(context, lane, y, std::min(y + 3, endY));
        }
    };
    std::thread other(draw, 1);
    if (first)
    {
        first(context);
    }
    draw(0);
    other.join();
    return true;
}
bool ShareNothing(QuadBlit::SharedRowsJob, void (*)(void*), void*, int32_t, int32_t)
{
    return false;
}
}  // namespace

// A large picture's rows fetched for each strip while the one before is
// drawn: the same pixels, whether the strips come as announced or not.
TEST(RecordedFrames, StripsDrawnFromFetchedRowsMatchDrawingThem)
{
    constexpr int kWide = 200, kHigh = 150, kPicW = 260, kPicH = 170;
    const std::vector<uint8_t> picture = Picture(kPicW, kPicH, false, 0x2C51);
    const auto draw = [&](uint8_t* target)
    {
        QuadBlit::ClearClipStack();
        const QuadBlit::Source s = QuadBlit::MakeSource(picture.data(), kPicW, kPicH, QuadBlit::PixelLayout::RGB565());
        QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB565, -31, -7, kPicW, kPicH);
        QuadBlit::PushClipRect(20, 11, 150, 140);
        QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB565, 5, 40, kPicW, kPicH);
        QuadBlit::PopClipRect();
    };
    std::vector<uint8_t> expected(static_cast<size_t>(kWide) * kHigh * 2, 0);
    draw(expected.data());

    std::vector<uint8_t> stand(expected.size(), 0);
    ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kWide, kHigh, Deki::ColorFormat::RGB565));
    draw(stand.data());
    const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
    ASSERT_NE(rec, nullptr);

    s_Fetcher = Fetcher{};
    QuadBlit::RegisterFetchRows(&Fetch, &FetchDone, 1000);
    // Drawn here; shared with another core that fetches meanwhile; and with
    // one that is busy.
    for (const QuadBlit::SharedRowsFn share : { QuadBlit::SharedRowsFn{}, &ShareOnThread, &ShareNothing })
    for (const int rows : { 24, 7 })
    {
        QuadBlit::RegisterSharedRows(share);
        s_Shared = 0;
        for (const bool asAnnounced : { true, false })
        {
            const int before = s_Fetcher.started;
            std::vector<uint8_t> frame(expected.size(), 0x55);
            std::vector<Deki::Rect> parts;
            for (int top = 0; top < kHigh; top += rows)
            {
                parts.push_back(Deki::Rect{ 0, top, kWide, std::min(kHigh, top + rows) });
            }
            QuadBlit::FetchStrip(*rec, parts[0]);
            for (size_t i = 0; i < parts.size(); ++i)
            {
                const Deki::Rect& p = parts[i];
                const Deki::Rect other{ 3, p.top, 150, p.bottom };
                const Deki::Rect* next = i + 1 < parts.size() ? (asAnnounced ? &parts[i + 1] : &other) : nullptr;
                int sent = 0;
                QuadBlit::PlayStrip(*rec, &frame[static_cast<size_t>(p.top) * kWide * 2], p.top, p.bottom, 0, kWide,
                                    next, [](void* count) { ++*static_cast<int*>(count); }, &sent);
                EXPECT_EQ(sent, 1) << "what the caller does meanwhile";
            }
            EXPECT_EQ(frame, expected) << "strips of " << rows << (asAnnounced ? "" : ", others than announced");
            EXPECT_EQ(s_Fetcher.started - before, static_cast<int>(parts.size()));
            EXPECT_EQ(s_Fetcher.started, s_Fetcher.waited);
        }
        EXPECT_EQ(s_Shared > 0, share == &ShareOnThread);
    }
    QuadBlit::RegisterSharedRows(nullptr);
    QuadBlit::RegisterFetchRows(nullptr, nullptr, 0);
}

// The same for a picture drawn larger or smaller, whose strips read rows of
// their own number and size. At half its size or less it is read where it is,
// and so are strips that read little of it.
TEST(RecordedFrames, StripsOfAScaledPictureDrawFromFetchedRows)
{
    constexpr int kWide = 200, kHigh = 150, kPicW = 260, kPicH = 170;
    const std::vector<uint8_t> bytes = Picture(kPicW, kPicH, false, 0x2C51);
    uint32_t colours[256];
    for (uint32_t i = 0; i < 256; ++i)
    {
        colours[i] = (i * 0x10305u) & 0xFFFFFFu;
    }
    struct Case
    {
        bool indexed;
        int x, y, w, h;
        bool fetched;
    };
    for (const Case& c : { Case{ false, -31, -7, 431, 290, true }, Case{ false, 0, 0, 199, 131, true },
                           Case{ true, -31, -7, 431, 290, true }, Case{ true, -3, -9, 183, 120, true },
                           Case{ true, -200, -90, 777, 509, false }, Case{ false, 0, 0, 130, 85, false } })
    {
        const auto draw = [&](uint8_t* target)
        {
            QuadBlit::ClearClipStack();
            QuadBlit::Source s = QuadBlit::MakeSource(
                bytes.data(), kPicW, kPicH, c.indexed ? QuadBlit::PixelLayout::Index8() : QuadBlit::PixelLayout::RGB565());
            s.palette = c.indexed ? colours : nullptr;
            QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB888, c.x, c.y, c.w, c.h);
            // A part of it over it again, as bright as it is.
            QuadBlit::PushClipRect(40, 30, 90, 75);
            QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB888, c.x, c.y, c.w, c.h, 200, 90, 255);
            QuadBlit::PopClipRect();
        };
        std::vector<uint8_t> expected(static_cast<size_t>(kWide) * kHigh * 3, 0);
        draw(expected.data());
        std::vector<uint8_t> stand(expected.size(), 0);
        ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kWide, kHigh, Deki::ColorFormat::RGB888));
        draw(stand.data());
        const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
        ASSERT_NE(rec, nullptr);
        for (const bool blank : { false, true })
        {
            s_Fetcher = Fetcher{};
            s_Fetcher.blank = blank;
            QuadBlit::RegisterFetchRows(&Fetch, &FetchDone, 1000);
            std::vector<uint8_t> frame(expected.size(), 0);
            constexpr int kRows = 16;
            QuadBlit::FetchStrip(*rec, Deki::Rect{ 0, 0, kWide, kRows });
            for (int top = 0; top < kHigh; top += kRows)
            {
                const Deki::Rect next{ 0, top + kRows, kWide, std::min(kHigh, top + 2 * kRows) };
                QuadBlit::PlayStrip(*rec, &frame[static_cast<size_t>(top) * kWide * 3], top, std::min(kHigh, top + kRows),
                                    0, kWide, next.Empty() ? nullptr : &next, nullptr, nullptr);
            }
            QuadBlit::RegisterFetchRows(nullptr, nullptr, 0);
            EXPECT_EQ(s_Fetcher.started > 0, c.fetched) << c.w << " wide";
            // Zeros brought instead show that it is them that are drawn.
            EXPECT_EQ(frame == expected, !blank || !c.fetched) << c.w << " wide" << (blank ? ", blank" : "");
        }
    }
}

// Rows fetched for one blit serve any other that reads the same ones: a part
// of the picture drawn over it again, larger too. One that reads past them and
// another picture read their own.
TEST(RecordedFrames, FetchedRowsServeEveryBlitThatReadsThem)
{
    constexpr int kWide = 120, kHigh = 24, kPicW = 200, kPicH = 60;
    const std::vector<uint8_t> picture(static_cast<size_t>(kPicW) * kPicH * 2, 0x11);
    const std::vector<uint8_t> other(static_cast<size_t>(kPicW) * kPicH * 2, 0x22);
    // A part of `from`, at its (l, t), drawn at (x, y).
    const auto part = [&](uint8_t* target, const std::vector<uint8_t>& from, int l, int t, int w, int h, int x, int y,
                          int scale)
    {
        QuadBlit::Source s = QuadBlit::MakeSource(from.data() + (static_cast<size_t>(t) * kPicW + l) * 2, w, h,
                                                  QuadBlit::PixelLayout::RGB565());
        s.stride = kPicW * 2;
        QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB565, x, y, w * scale, h * scale);
    };
    struct Case
    {
        const char* name;
        bool same;
        int l, t, w, h, x, y, scale;
        bool fromFetched;
    };
    // The picture is drawn from its (40, 10), so (l, t) lies at (l - 40, t - 10).
    for (const Case& c : { Case{ "the part under it", true, 60, 15, 30, 8, 20, 5, 1, true },
                           Case{ "from elsewhere in what is shown", true, 60, 15, 30, 8, 50, 9, 1, true },
                           Case{ "left of what is shown", true, 20, 15, 30, 8, 20, 5, 1, false },
                           Case{ "below what is shown", true, 60, 30, 30, 8, 20, 5, 1, false },
                           Case{ "another picture", false, 60, 15, 30, 8, 20, 5, 1, false },
                           Case{ "twice as large", true, 60, 15, 30, 8, 20, 5, 2, true } })
    {
        std::vector<uint8_t> stand(static_cast<size_t>(kWide) * kHigh * 2, 0);
        ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kWide, kHigh, Deki::ColorFormat::RGB565));
        part(stand.data(), picture, 40, 10, kWide, kHigh, 0, 0, 1);
        part(stand.data(), c.same ? picture : other, c.l, c.t, c.w, c.h, c.x, c.y, c.scale);
        const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
        ASSERT_NE(rec, nullptr);
        s_Fetcher = Fetcher{};
        s_Fetcher.blank = true;
        QuadBlit::RegisterFetchRows(&Fetch, &FetchDone, 1000);
        std::vector<uint8_t> frame(stand.size(), 0x55);
        QuadBlit::FetchStrip(*rec, Deki::Rect{ 0, 0, kWide, kHigh });
        QuadBlit::PlayStrip(*rec, frame.data(), 0, kHigh, 0, kWide, nullptr, nullptr, nullptr);
        QuadBlit::RegisterFetchRows(nullptr, nullptr, 0);
        const uint8_t own = c.same ? 0x11 : 0x22;
        for (int y = 0; y < kHigh; ++y)
        {
            for (int x = 0; x < kWide; ++x)
            {
                const bool over = x >= c.x && y >= c.y && x < c.x + c.w * c.scale && y < c.y + c.h * c.scale;
                ASSERT_EQ(frame[(static_cast<size_t>(y) * kWide + x) * 2], over && !c.fromFetched ? own : 0)
                    << c.name << " at " << x << ", " << y;
            }
        }
    }
}

// The clear under a large opaque picture is left out where the picture
// covers it, and only there.
TEST(RecordedFrames, AClearIsNotDrawnUnderAPictureThatCoversIt)
{
    constexpr int kWide = 240, kHigh = 160;
    const std::vector<uint8_t> opaque = Picture(200, 120, false, 0x2C51);
    const std::vector<uint8_t> clear = Picture(200, 120, true, 0x1F3B);
    uint8_t pixel[4] = {};
    DekiPixel::Store565(pixel, kClear);
    struct Case
    {
        const char* name;
        bool alpha;
        int x, y;
        uint8_t strength;
        size_t blits;
    };
    for (const Case& c : { Case{ "in the middle", false, 20, 20, 255, 5 }, Case{ "at a corner", false, -10, -10, 255, 3 },
                           Case{ "with alpha", true, 20, 20, 255, 2 }, Case{ "faded", false, 20, 20, 128, 2 } })
    {
        const auto draw = [&](uint8_t* target)
        {
            const QuadBlit::Source s =
                QuadBlit::MakeSource(c.alpha ? clear.data() : opaque.data(), 200, 120,
                                     c.alpha ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565());
            QuadBlit::BlitScaled(s, target, kWide, kHigh, Deki::ColorFormat::RGB565, c.x, c.y, 200, 120, 255, 255, 255,
                                 c.strength);
        };
        std::vector<uint8_t> expected(static_cast<size_t>(kWide) * kHigh * 2);
        for (size_t i = 0; i < expected.size(); i += 2)
        {
            std::memcpy(&expected[i], pixel, 2);
        }
        draw(expected.data());
        std::vector<uint8_t> stand(expected.size(), 0);
        ASSERT_TRUE(QuadBlit::BeginRecording(stand.data(), kWide, kHigh, Deki::ColorFormat::RGB565));
        QuadBlit::RecordFill(0, 0, kWide, kHigh, pixel);
        draw(stand.data());
        const QuadBlit::RecordedFrame* rec = QuadBlit::EndRecording();
        ASSERT_NE(rec, nullptr);
        EXPECT_EQ(QuadBlit::RecordedCount(*rec), c.blits) << c.name;
        std::vector<uint8_t> frame(expected.size(), 0x55);
        for (int top = 0; top < kHigh; top += 16)
        {
            QuadBlit::PlayRecording(*rec, &frame[static_cast<size_t>(top) * kWide * 2], top, top + 16, 0);
        }
        EXPECT_EQ(frame, expected) << c.name;
    }
}
