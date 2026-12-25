// A block that only moved (a page sliding in over another, a sheet coming
// up): the display moves its pixels from the frame it shows, and only what
// the move uncovers and what changed besides is drawn.
//
// - Every frame put together that way equals the frame drawn whole: with
//   see-through pictures on the sheet, something that stays put over it,
//   something on it that changes, moves by itself, comes or goes, and a
//   page under it switched off and on.
// - A slide draws little: about the edge that comes into view, not the sheet.
// - What a page covers does not count as changed: switching the page under
//   it off or on draws nothing.
// - A display that cannot move pixels, or says no, gets the block drawn.
// - A list scrolling beside the rail draws the list, never the whole screen.
// - A list of tiles that scrolls moves every tile, also those a clip cuts off
//   at its ends, and draws little more than what comes into view.

#include <gtest/gtest.h>

#include "ScopedArtDensity.h"
#include "deki-rendering/CameraComponent.h"
#include "deki-rendering/DekiRenderSystem.h"
#include "deki-rendering/PixelFormat.h"
#include "deki-rendering/QuadBlit.h"
#include "deki-rendering/RendererComponent.h"
#include "deki-rendering/ScanOrderedDisplay.h"
#include "deki-rendering/Standard2DRenderer.h"

#include <deki/ComponentInterfaceAdapters.h>
#include <deki/Engine.h>
#include <deki/IClipProvider.h>
#include <deki/Object.h>
#include <deki/Scene.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace DekiRendering;

namespace
{

constexpr int kW = 160, kH = 96;

// A picture at 16 px/m: opaque all over, or with soft see-through edges.
class Picture : public RendererComponent
{
public:
    static const Deki::ComponentTypeInfo kTypeInfo;
    Picture() { SetTypeInfo(&kTypeInfo); }

    int32_t w = 16, h = 16;
    bool soft = false;
    uint32_t revision = 0;

    void Make(int32_t width, int32_t height, bool softEdges, uint32_t seed)
    {
        w = width;
        h = height;
        soft = softEdges;
        const int bpp = soft ? 3 : 2;
        m_Pixels.assign(static_cast<size_t>(w) * h * bpp, 0);
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                // No two pixels near each other alike, so a picture moved by
                // one pixel too many or too few shows.
                const uint32_t v = (static_cast<uint32_t>(x) * 37u + static_cast<uint32_t>(y) * 101u + seed * 977u);
                const uint16_t c =
                    static_cast<uint16_t>((((v >> 2) % 32u) << 11) | (((v >> 1) % 64u) << 5) | (v % 32u));
                uint8_t* p = &m_Pixels[(static_cast<size_t>(y) * w + x) * bpp];
                DekiPixel::Store565(p, c);
                if (soft)
                {
                    const int edge = std::min({ x, y, w - 1 - x, h - 1 - y });
                    p[2] = static_cast<uint8_t>(edge >= 3 ? 255 : 40 + edge * 70);
                }
            }
        }
        revision = QuadBlit::NextRevision();
    }

    // One colour all over, as a page's backdrop.
    void MakePlain(int32_t width, int32_t height, uint16_t colour)
    {
        Make(width, height, false, 0);
        for (size_t i = 0; i < m_Pixels.size(); i += 2)
        {
            DekiPixel::Store565(&m_Pixels[i], colour);
        }
    }

    bool GetContentExtents(float& outW, float& outH) const override
    {
        outW = static_cast<float>(w) / 16.0f;
        outH = static_cast<float>(h) / 16.0f;
        return true;
    }
    bool GetContentVersion(uint32_t& outVersion) const override
    {
        outVersion = revision;
        return true;
    }
    bool RenderContent(const Deki::Object*, QuadBlit::Source& outSource, float& outPivotX, float& outPivotY,
                       uint8_t& tr, uint8_t& tg, uint8_t& tb, uint8_t& ta) override
    {
        outSource = QuadBlit::MakeSource(m_Pixels.data(), w, h,
                                         soft ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565(),
                                         false, nullptr);
        outSource.pixelsPerMeter = 16.0f;
        outSource.revision = revision;
        outPivotX = outPivotY = 0.5f;
        tr = tg = tb = ta = 255;
        return true;
    }

private:
    std::vector<uint8_t> m_Pixels;
};
const Deki::ComponentTypeInfo Picture::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<Picture, RendererComponent>(/*declaresUpdate=*/false);

// A panel with frame buffers of its own: it shows whole frames, and puts the
// next one together from the one it shows, the strips it is sent, and the
// blocks it is told to move.
class SheetDisplay : public Deki::IDisplay, public IScanOrderedDisplay
{
public:
    std::vector<uint8_t> shown, next;
    bool assembling = false;
    bool canMove = true;
    bool refuse = false;
    // moves several blocks in a frame, as a panel with frame buffers can
    bool severalBlocks = true;
    int moves = 0;
    int blocksMoved = 0;
    int64_t pixelsMoved = 0;
    int64_t pixelsSent = 0;
    // read back from the frame shown, for what only gets something on top
    int64_t pixelsRead = 0;
    int frames = 0;

    SheetDisplay()
    {
        // nothing a frame draws
        shown.assign(static_cast<size_t>(kW) * kH * 2, 0x5A);
    }
    void Count()
    {
        moves = 0;
        blocksMoved = 0;
        pixelsMoved = 0;
        pixelsSent = 0;
        pixelsRead = 0;
        frames = 0;
    }

    bool Initialize(int32_t, int32_t) override { return true; }
    void Shutdown() override {}
    void Present(const uint8_t* fb, int, int, Deki::ColorFormat) override
    {
        ASSERT_NE(fb, nullptr);
        std::memcpy(shown.data(), fb, shown.size());
        pixelsSent += static_cast<int64_t>(kW) * kH;
        ++frames;
    }
    bool SupportsPartialPresent() const override { return true; }
    void PresentRegions(const uint8_t*, int, int, Deki::ColorFormat, const Deki::Rect*, int32_t) override {}
    ScanOrder GetScanOrder() const override { return ScanOrder::RowsDown; }
    bool SendsPartOfAStrip() const override { return true; }
    bool MovesPixels() const override { return canMove; }
    bool MovePixels(const Deki::Rect& dest, int32_t dx, int32_t dy) override
    {
        EXPECT_TRUE(canMove) << "asked to move without offering it";
        EXPECT_FALSE(assembling) << "a move is a frame's first step";
        if (refuse)
        {
            return false;
        }
        next = shown;
        assembling = true;
        MoveOne(dest, dx, dy);
        ++moves;
        return true;
    }
    bool MoveBlocks(const Deki::Rect* dests, int32_t count, int32_t dx, int32_t dy) override
    {
        if (!severalBlocks || count == 1)
        {
            return IScanOrderedDisplay::MoveBlocks(dests, count, dx, dy);
        }
        EXPECT_FALSE(assembling) << "a move is a frame's first step";
        next = shown;
        assembling = true;
        for (int32_t i = 0; i < count; ++i)
        {
            MoveOne(dests[i], dx, dy);
        }
        ++moves;
        blocksMoved += count;
        return true;
    }
    void MoveOne(const Deki::Rect& dest, int32_t dx, int32_t dy)
    {
        ASSERT_TRUE(dest.left >= 0 && dest.top >= 0 && dest.right <= kW && dest.bottom <= kH && !dest.Empty());
        ASSERT_TRUE(dest.left - dx >= 0 && dest.top - dy >= 0 && dest.right - dx <= kW && dest.bottom - dy <= kH)
            << "read from outside the screen";
        for (int32_t y = dest.top; y < dest.bottom; ++y)
        {
            std::memcpy(&next[(static_cast<size_t>(y) * kW + dest.left) * 2],
                        &shown[(static_cast<size_t>(y - dy) * kW + (dest.left - dx)) * 2],
                        static_cast<size_t>(dest.Width()) * 2);
        }
        pixelsMoved += static_cast<int64_t>(dest.Width()) * dest.Height();
    }
    bool ReadShown(const Deki::Rect& part, uint8_t* into, size_t strideBytes) override
    {
        EXPECT_TRUE(part.left >= 0 && part.top >= 0 && part.right <= kW && part.bottom <= kH && !part.Empty());
        for (int32_t y = part.top; y < part.bottom; ++y)
        {
            std::memcpy(into + static_cast<size_t>(y - part.top) * strideBytes,
                        &shown[(static_cast<size_t>(y) * kW + part.left) * 2], static_cast<size_t>(part.Width()) * 2);
        }
        pixelsRead += static_cast<int64_t>(part.Width()) * part.Height();
        return true;
    }
    void PresentStrip(const ScanStrip& s) override
    {
        if (s.firstOfFrame || !assembling)
        {
            EXPECT_TRUE(s.firstOfFrame) << "a frame's first strip says so";
            next = shown;
            assembling = true;
        }
        const Deki::Rect& r = s.changed;
        pixelsSent += static_cast<int64_t>(r.Width()) * r.Height();
        for (int32_t y = r.top; y < r.bottom; ++y)
        {
            std::memcpy(&next[(static_cast<size_t>(y) * kW + r.left) * 2],
                        s.pixels + (static_cast<size_t>(y - s.strip.top) * s.stride + (r.left - s.strip.left)) * 2,
                        static_cast<size_t>(r.Width()) * 2);
        }
    }
    void EndStrips() override
    {
        EXPECT_TRUE(assembling);
        shown.swap(next);
        assembling = false;
        ++frames;
    }
    void GetDisplaySize(int32_t* w, int32_t* h) const override
    {
        if (w)
        {
            *w = kW;
        }
        if (h)
        {
            *h = kH;
        }
    }
    Deki::ColorFormat GetColorFormat() const override { return Deki::ColorFormat::RGB565; }
    bool IsInitialized() const override { return true; }
    void RequestFullRefresh() override {}
    bool ProcessEvents() override { return true; }
    void* CreateUIOverlay(int32_t, int32_t) override { return nullptr; }
    bool UpdateUIOverlay(void*, int32_t, int32_t, int32_t, int32_t, const uint32_t*) override { return false; }
    bool UpdateUIOverlayRGB565A8(void*, int32_t, int32_t, int32_t, int32_t, const uint8_t*) override { return false; }
    void DestroyUIOverlay(void*) override {}
    void SetActiveUIOverlay(void*) override {}
    void ClearActiveUIOverlay() override {}
};

// A panel as a home screen lays it out: a rail on the left that stays, a
// page of tiles beside it, and a sheet as big as the page that slides in
// over it from the right. One scene, two render systems: `whole` draws whole
// frames, `strips` draws what changed, in strips, into the display.
struct Panel
{
    // The page's and the sheet's place when home: beside the rail.
    static constexpr int kPageLeft = 32, kPageW = 128;

    ScopedArtDensity art;
    SheetDisplay display;
    Deki::IDisplay* previous = nullptr;
    Deki::Scene scene;
    CameraComponent* camera = nullptr;
    Deki::Object* page = nullptr;
    Deki::Object* sheet = nullptr;
    Deki::Object* card = nullptr;
    Deki::Object* badge = nullptr;
    Deki::Object* toast = nullptr;
    Picture* cardPicture = nullptr;
    Standard2DRenderer wholeRenderer;
    Standard2DRenderer stripRenderer;
    DekiRenderSystem whole;
    DekiRenderSystem strips;
    // where the sheet's left edge is, in pixels from its home
    int sheetAt = 0;

    Panel()
    {
        Deki::Engine& engine = Deki::Engine::GetInstance();
        previous = engine.GetDisplay();
        engine.SetDisplay(&display, "moved block");
        RegisterScanOrderedDisplay(&display, &display);

        auto* camObj = new Deki::Object("Camera");
        camera = camObj->AddComponent<CameraComponent>();
        // 16 px/m on 160 x 96
        camera->orthoHeight = 6.0f;
        camera->clearColor = Deki::Color(8, 16, 40);
        scene.AddObject(camObj);

        Add(nullptr, "Rail", 16, 48, 32, 96, false, 1, -5);
        page = new Deki::Object("Page");
        scene.AddObject(page);
        Add(page, "Page backdrop", kPageLeft + kPageW / 2, 48, kPageW, 96, false, 2, 0);
        Add(page, "Tile a", 64, 26, 52, 36, true, 3, 1);
        Add(page, "Tile b", 126, 26, 52, 36, true, 4, 1);
        Add(page, "Tile c", 64, 70, 52, 36, true, 5, 1);
        Add(page, "Tile d", 126, 70, 52, 36, true, 6, 1);

        sheet = new Deki::Object("Sheet");
        scene.AddObject(sheet);
        Add(sheet, "Sheet backdrop", kPageLeft + kPageW / 2, 48, kPageW, 96, false, 7, 10);
        card = Add(sheet, "Card", 70, 30, 60, 40, true, 8, 11);
        cardPicture = card->GetComponent<Picture>();
        Add(sheet, "Button", 120, 72, 40, 20, false, 9, 12);
        badge = Add(sheet, "Badge", 60, 74, 14, 14, true, 10, 13);
        // Over everything, where the sheet passes: off until a test wants it.
        toast = Add(nullptr, "Toast", 110, 50, 30, 18, true, 11, 50);
        toast->SetActive(false);
        MoveSheet(kPageW);

        EXPECT_TRUE(whole.Setup(kW, kH, Deki::ColorFormat::RGB565));
        whole.SetRenderer(&wholeRenderer);
        EXPECT_TRUE(strips.Setup(kW, kH, Deki::ColorFormat::RGB565));
        strips.SetRenderer(&stripRenderer);
        EXPECT_TRUE(strips.SetBandRows(8));
        strips.SetRedrawChanges(true);
    }
    ~Panel()
    {
        RegisterScanOrderedDisplay(&display, nullptr);
        Deki::Engine::GetInstance().SetDisplay(previous, previous ? "restored" : "");
    }

    // A picture w x h with its middle at pixel (cx, cy) of the screen, or of
    // its parent's own place.
    Deki::Object* Add(Deki::Object* parent, const char* name, int cx, int cy, int w, int h, bool soft, uint32_t seed,
                      int order)
    {
        auto* o = new Deki::Object(name);
        o->SetX(static_cast<float>(cx - kW / 2) / 16.0f);
        o->SetY(static_cast<float>(kH / 2 - cy) / 16.0f);
        if (parent)
        {
            parent->AddChild(o);
        }
        else
        {
            scene.AddObject(o);
        }
        auto* p = o->AddComponent<Picture>();
        p->Make(w, h, soft, seed);
        p->sortingOrder = order;
        return o;
    }

    // The sheet `pixels` to the right of its home (and `down` below it).
    void MoveSheet(int pixels, int down = 0)
    {
        sheetAt = pixels;
        sheet->SetX(static_cast<float>(pixels) / 16.0f);
        sheet->SetY(static_cast<float>(-down) / 16.0f);
    }
    static void Nudge(Deki::Object* o, int dx, int dy)
    {
        o->SetX(o->GetX() + static_cast<float>(dx) / 16.0f);
        o->SetY(o->GetY() - static_cast<float>(dy) / 16.0f);
    }

    // Draws a frame on both systems; how many pixels of the panel's frame
    // differ from the one drawn whole.
    int Frame()
    {
        display.Count();
        whole.Render(&scene);
        strips.Render(&scene);
        const uint8_t* want = whole.GetFrameBuffer();
        int wrong = 0;
        for (size_t i = 0; i < display.shown.size(); i += 2)
        {
            wrong += (display.shown[i] != want[i] || display.shown[i + 1] != want[i + 1]) ? 1 : 0;
        }
        return wrong;
    }
};

}

// The sheet slides in over the page and out again, at the speeds of an
// eased slide: every frame is right, and once enough of it shows, its pixels
// are moved and little more than the edge coming into view is drawn.
TEST(MovedBlock, ASheetSlidingInMovesItsPixelsAndDrawsItsEdge)
{
    Panel p;
    ASSERT_EQ(p.Frame(), 0);
    const int steps[] = { 2, 5, 9, 14, 18, 20, 18, 16, 12, 8, 4, 2 };
    int at = Panel::kPageW;
    int moved = 0;
    for (int step : steps)
    {
        at -= step;
        p.MoveSheet(at);
        ASSERT_EQ(p.Frame(), 0) << "sliding in, sheet at " << at;
        const int showed = Panel::kPageW - (at + step);
        if (showed * kH * 8 >= kW * kH)
        {
            // An eighth of the screen showed already: moved, not drawn.
            EXPECT_EQ(p.display.moves, 1) << "sheet at " << at;
            EXPECT_EQ(p.display.pixelsMoved, static_cast<int64_t>(showed) * kH) << "sheet at " << at;
            EXPECT_LE(p.display.pixelsSent, static_cast<int64_t>(step + 8) * kH) << "sheet at " << at;
            ++moved;
        }
    }
    EXPECT_EQ(at, 0);
    EXPECT_GE(moved, 8);
    // Home: nothing moves, nothing is drawn.
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.frames, 0);

    for (int step : steps)
    {
        at += step;
        p.MoveSheet(at);
        ASSERT_EQ(p.Frame(), 0) << "sliding out, sheet at " << at;
        const int shows = Panel::kPageW - at;
        if (shows * kH * 8 >= kW * kH)
        {
            EXPECT_EQ(p.display.moves, 1) << "sheet at " << at;
            // The page it uncovers, with its tiles.
            EXPECT_LE(p.display.pixelsSent, static_cast<int64_t>(step + 8) * kH) << "sheet at " << at;
        }
    }
}

// A sheet coming up from below, and one moving both ways at once.
TEST(MovedBlock, ASheetMovingUpOrAcrossAndUpMatchesWholeFrames)
{
    Panel p;
    p.MoveSheet(0, kH);
    ASSERT_EQ(p.Frame(), 0);
    int moves = 0;
    for (int down = kH - 6; down >= 0; down -= 6)
    {
        p.MoveSheet(0, down);
        ASSERT_EQ(p.Frame(), 0) << "coming up, " << down << " below";
        moves += p.display.moves;
    }
    EXPECT_GE(moves, 10);
    moves = 0;
    for (int i = 1; i <= 10; ++i)
    {
        p.MoveSheet(i * 7, i * 5);
        ASSERT_EQ(p.Frame(), 0) << "leaving across and down, step " << i;
        moves += p.display.moves;
    }
    EXPECT_GE(moves, 5);
}

// Something that stays put over the sheet's path: the move takes the sheet's
// pixels under it along, and its own to where it is not; both are drawn again.
TEST(MovedBlock, WhatStaysOverAMovingSheetIsDrawnAgain)
{
    Panel p;
    p.toast->SetActive(true);
    ASSERT_EQ(p.Frame(), 0);
    int moves = 0;
    for (int at = Panel::kPageW - 10; at >= 0; at -= 10)
    {
        p.MoveSheet(at);
        ASSERT_EQ(p.Frame(), 0) << "sheet at " << at;
        moves += p.display.moves;
    }
    EXPECT_GE(moves, 8);
    for (int at = 9; at <= Panel::kPageW; at += 9)
    {
        p.MoveSheet(at);
        ASSERT_EQ(p.Frame(), 0) << "sheet at " << at;
    }
}

// On the moving sheet: a picture that changes, one that moves by itself, one
// that goes and comes back, one that changes its place in the draw order,
// and a toast that appears over it and goes.
TEST(MovedBlock, WhatChangesOnAMovingSheetIsDrawnAgain)
{
    Panel p;
    p.MoveSheet(96);
    ASSERT_EQ(p.Frame(), 0);
    int moves = 0;
    for (int i = 0; i < 12; ++i)
    {
        p.MoveSheet(96 - (i + 1) * 8);
        switch (i % 6)
        {
            case 0: p.cardPicture->Make(60, 40, true, 100 + static_cast<uint32_t>(i)); break;
            case 1: Panel::Nudge(p.badge, 3, -2); break;
            case 2: p.badge->SetActive(false); break;
            case 3:
                p.badge->SetActive(true);
                p.toast->SetActive(true);
                break;
            case 4:
                p.card->GetComponent<Picture>()->sortingOrder = 14;
                p.toast->SetActive(false);
                break;
            default: p.card->GetComponent<Picture>()->sortingOrder = 11; break;
        }
        ASSERT_EQ(p.Frame(), 0) << "step " << i;
        moves += p.display.moves;
        // Still far less than the sheet.
        EXPECT_LT(p.display.pixelsSent, static_cast<int64_t>(kW) * kH / 2) << "step " << i;
    }
    EXPECT_GE(moves, 10);
}

// What an opaque page covers does not show: the page under the sheet
// switched off once the sheet is home, and on again before it leaves, is no
// change at all.
TEST(MovedBlock, APageSwitchedOffOrOnUnderASheetDrawsNothing)
{
    Panel p;
    p.MoveSheet(0);
    ASSERT_EQ(p.Frame(), 0);
    p.page->SetActive(false);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.pixelsSent, 0);
    p.page->SetActive(true);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.pixelsSent, 0);
    // A tile under it that changes, too.
    p.page->GetChildren()[1]->GetComponent<Picture>()->Make(52, 36, true, 77);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.pixelsSent, 0);
}

// As a slide ends and begins: the page goes off in the frame the sheet gets
// home, and comes on in the frame it starts to leave. Only the edges are drawn.
TEST(MovedBlock, TheLastAndFirstFramesOfASlideDrawOnlyAnEdge)
{
    Panel p;
    p.MoveSheet(6);
    ASSERT_EQ(p.Frame(), 0);
    p.MoveSheet(0);
    p.page->SetActive(false);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.moves, 1);
    EXPECT_LE(p.display.pixelsSent, static_cast<int64_t>(6 + 8) * kH * 2);

    p.page->SetActive(true);
    p.MoveSheet(4);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.moves, 1);
    EXPECT_LE(p.display.pixelsSent, static_cast<int64_t>(4 + 8) * kH * 2);
}

// A display that cannot move pixels, and one that says no when asked: the
// block is drawn as any other change.
TEST(MovedBlock, ADisplayThatCannotMoveGetsTheBlockDrawn)
{
    for (int kind = 0; kind < 2; ++kind)
    {
        Panel p;
        p.display.canMove = kind == 1;
        p.display.refuse = kind == 1;
        ASSERT_EQ(p.Frame(), 0);
        for (int at = Panel::kPageW - 16; at >= 0; at -= 16)
        {
            p.MoveSheet(at);
            ASSERT_EQ(p.Frame(), 0) << "sheet at " << at << (kind ? ", refused" : ", not offered");
            EXPECT_EQ(p.display.moves, 0);
        }
    }
}

// Rows of a list that scroll a few pixels a frame: each row's old and new
// place overlap, and so do the rows' places from one to the next. Counted
// once, they are the list; counted twice they would pass for most of the
// screen, and the rail and all would be drawn again every frame.
TEST(MovedBlock, AListScrollingDrawsTheListAndNotTheWholeScreen)
{
    Panel p;
    p.sheet->SetActive(false);
    for (Deki::Object* tile :
         std::vector<Deki::Object*>(p.page->GetChildren().begin() + 1, p.page->GetChildren().end()))
    {
        tile->SetActive(false);
    }
    // Seven rows, 108 wide, one under the other with two pixels between.
    constexpr int kRows = 7, kRowW = 108, kRowH = 12, kPitch = 14;
    std::vector<Deki::Object*> rows;
    for (int i = 0; i < kRows; ++i)
    {
        rows.push_back(p.Add(p.page, "Row", 100, 8 + i * kPitch, kRowW, kRowH, true, 40 + static_cast<uint32_t>(i), 2));
    }
    ASSERT_EQ(p.Frame(), 0);
    int64_t most = 0;
    for (int frame = 0; frame < 24; ++frame)
    {
        // Up for a while, then back down: 3 pixels a frame.
        for (Deki::Object* row : rows)
        {
            Panel::Nudge(row, 0, frame < 12 ? -3 : 3);
        }
        ASSERT_EQ(p.Frame(), 0) << "frame " << frame;
        most = std::max(most, p.display.pixelsSent);
    }
    // The list's columns, and a little for whole steps of eight; the rail's
    // 32 columns and the page's edges are never sent.
    EXPECT_LE(most, static_cast<int64_t>(kRowW + 8) * kH);
    EXPECT_GT(most, 0);
}

// Anything in any order: the sheet jumps about, things on it and under it
// change, come and go, and every frame equals the one drawn whole.
TEST(MovedBlock, FramesOfRandomMovesAndChangesMatchWholeFrames)
{
    int moves = 0;
    for (uint32_t run = 0; run < 3; ++run)
    {
        Panel p;
        ASSERT_EQ(p.Frame(), 0);
        uint32_t seed = 20261219u + run * 7919u;
        auto rnd = [&](int n)
        {
            seed = seed * 1103515245u + 12345u;
            return static_cast<int>((seed >> 16) % static_cast<uint32_t>(n));
        };
        int at = Panel::kPageW, down = 0;
        for (int frame = 0; frame < 1500; ++frame)
        {
            // Mostly the sheet moves, by a step as a slide's.
            if (rnd(10) < 8)
            {
                at = std::max(-20, std::min(Panel::kPageW + 10, at + rnd(41) - 20));
                if (rnd(6) == 0)
                {
                    down = std::max(-30, std::min(kH, down + rnd(25) - 12));
                }
                p.MoveSheet(at, down);
            }
            switch (rnd(16))
            {
                case 0: p.cardPicture->Make(60, 40, rnd(2) == 0, 200 + static_cast<uint32_t>(frame)); break;
                case 1: Panel::Nudge(p.badge, rnd(9) - 4, rnd(9) - 4); break;
                case 2: p.badge->SetActive(!p.badge->IsActive()); break;
                case 3: p.toast->SetActive(!p.toast->IsActive()); break;
                case 4: Panel::Nudge(p.toast, rnd(13) - 6, rnd(7) - 3); break;
                case 5: p.page->SetActive(!p.page->IsActive()); break;
                case 6:
                    p.page->GetChildren()[1 + rnd(4)]->GetComponent<Picture>()->Make(
                        52, 36, true, 300 + static_cast<uint32_t>(frame));
                    break;
                case 7: p.card->GetComponent<Picture>()->sortingOrder = 11 + rnd(2) * 3; break;
                case 8: p.sheet->SetActive(!p.sheet->IsActive()); break;
                case 9: Panel::Nudge(p.page->GetChildren()[1 + rnd(4)], rnd(7) - 3, rnd(7) - 3); break;
                default: break;
            }
            ASSERT_EQ(p.Frame(), 0) << "run " << run << ", frame " << frame;
            moves += p.display.moves;
        }
    }
    // Many of them were moves (the sheet is off, or off screen, in the others).
    EXPECT_GT(moves, 450);
}

namespace
{

// Cuts off what its children draw outside it.
class Window : public Deki::Component, public Deki::IClipProvider
{
public:
    static const Deki::ComponentTypeInfo kTypeInfo;
    Window() { SetTypeInfo(&kTypeInfo); }

    float width = 1.0f, height = 1.0f;

    float GetClipWidth() const override { return width; }
    float GetClipHeight() const override { return height; }
};
const Deki::ComponentTypeInfo Window::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<Window, Deki::Component>(/*declaresUpdate=*/false);
const bool s_WindowClips = []()
{
    Deki::ComponentInterfaceAdapters::Register(Deki::IClipProvider::kInterfaceID, Deki::TypeId<Window>(),
                                               [](Deki::Component* c) -> void*
                                               { return static_cast<Deki::IClipProvider*>(static_cast<Window*>(c)); });
    return true;
}();

// Two columns of tiles in a clip of their own, as a page of a home screen
// that scrolls: every tile opaque, with a soft picture on it, and one of the
// columns longer than what shows.
struct TileList
{
    static constexpr int kLeft = 36, kTop = 12, kWide = 120, kHigh = 80;
    static constexpr int kTileW = 56, kTileH = 28, kPitch = 32, kRows = 6;

    Panel p;
    Deki::Object* view = nullptr;
    Deki::Object* list = nullptr;
    std::vector<Deki::Object*> tiles;
    std::vector<Deki::Object*> marks;
    int at = 0;

    // On a page of one colour, or on one with a picture all over it
    explicit TileList(bool plain = false)
    {
        if (plain)
        {
            Backdrop()->MakePlain(Panel::kPageW, kH, 0x39C7);
        }
        p.sheet->SetActive(false);
        for (Deki::Object* tile :
             std::vector<Deki::Object*>(p.page->GetChildren().begin() + 1, p.page->GetChildren().end()))
        {
            tile->SetActive(false);
        }
        // Over the list and still: a header it passes under would be drawn so.
        p.toast->SetX(static_cast<float>(140 - kW / 2) / 16.0f);
        view = new Deki::Object("View");
        view->SetX(static_cast<float>(kLeft + kWide / 2 - kW / 2) / 16.0f);
        view->SetY(static_cast<float>(kH / 2 - (kTop + kHigh / 2)) / 16.0f);
        auto* clip = view->AddComponent<Window>();
        clip->width = static_cast<float>(kWide) / 16.0f;
        clip->height = static_cast<float>(kHigh) / 16.0f;
        p.scene.AddObject(view);
        list = new Deki::Object("List");
        view->AddChild(list);
        for (int i = 0; i < kRows * 2; ++i)
        {
            auto* tile = new Deki::Object("Tile");
            const int x = (i % 2 == 0 ? kTileW / 2 : kWide - kTileW / 2) - kWide / 2;
            const int y = kTileH / 2 + (i / 2) * kPitch - kHigh / 2;
            tile->SetX(static_cast<float>(x) / 16.0f);
            tile->SetY(static_cast<float>(-y) / 16.0f);
            list->AddChild(tile);
            tile->AddComponent<Picture>()->Make(kTileW, kTileH, false, 60 + static_cast<uint32_t>(i));
            auto* mark = new Deki::Object("Mark");
            tile->AddChild(mark);
            auto* picture = mark->AddComponent<Picture>();
            picture->Make(20, 14, true, 90 + static_cast<uint32_t>(i));
            picture->sortingOrder = 1;
            tiles.push_back(tile);
            marks.push_back(mark);
        }
    }
    Picture* Backdrop() { return p.page->GetChildren()[0]->GetComponent<Picture>(); }
    void Scroll(int to)
    {
        at = to;
        list->SetY(static_cast<float>(to) / 16.0f);
    }
};

}  // namespace

// Up and down through the whole list: all that shows is moved, and what is
// drawn is the gaps and what comes into view, not the tiles.
TEST(MovedBlock, AListOfTilesScrollingMovesTheTiles)
{
    TileList t;
    ASSERT_EQ(t.p.Frame(), 0);
    ASSERT_EQ(t.p.Frame(), 0);
    int64_t most = 0;
    int moved = 0, blocks = 0;
    for (int frame = 0; frame < 48; ++frame)
    {
        t.Scroll(frame < 24 ? (frame + 1) * 4 : (47 - frame) * 4);
        ASSERT_EQ(t.p.Frame(), 0) << "frame " << frame;
        moved += t.p.display.moves;
        blocks += t.p.display.blocksMoved;
        most = std::max(most, t.p.display.pixelsSent);
    }
    EXPECT_EQ(moved, 48);
    EXPECT_GT(blocks, 48 * 4);
    EXPECT_LE(most, static_cast<int64_t>(TileList::kWide) * TileList::kHigh / 2);
}

// On one colour the whole list is one block, its gaps too: next to nothing but
// what comes into view is drawn, by a display that moves one block as well. The
// colour is the page's, or the clear colour where there is no page.
TEST(MovedBlock, AListOnOneColourMovesAsOneBlock)
{
    for (const bool page : { true, false })
    {
        TileList t(true);
        t.p.display.severalBlocks = false;
        t.p.page->GetChildren()[0]->SetActive(page);
        ASSERT_EQ(t.p.Frame(), 0);
        ASSERT_EQ(t.p.Frame(), 0);
        int64_t most = 0;
        for (int frame = 0; frame < 48; ++frame)
        {
            t.Scroll(frame < 24 ? (frame + 1) * 4 : (47 - frame) * 4);
            ASSERT_EQ(t.p.Frame(), 0) << "frame " << frame;
            EXPECT_EQ(t.p.display.moves, 1) << "frame " << frame;
            most = std::max(most, t.p.display.pixelsSent);
        }
        EXPECT_LE(most, static_cast<int64_t>(TileList::kWide) * TileList::kHigh / 5);
    }
}

// The page changes its colour, or gets a picture, as the list moves.
TEST(MovedBlock, APageThatChangesUnderAListIsDrawn)
{
    TileList t(true);
    ASSERT_EQ(t.p.Frame(), 0);
    for (int frame = 0; frame < 30; ++frame)
    {
        t.Scroll((frame % 10) * 3);
        if (frame % 3 == 1)
        {
            t.Backdrop()->MakePlain(Panel::kPageW, kH, static_cast<uint16_t>(0x1000 + frame * 77));
        }
        if (frame % 7 == 5)
        {
            t.Backdrop()->Make(Panel::kPageW, kH, false, 40 + static_cast<uint32_t>(frame));
        }
        ASSERT_EQ(t.p.Frame(), 0) << "frame " << frame;
    }
}

// A display that moves one block and no more gets the list drawn.
TEST(MovedBlock, ADisplayThatMovesOneBlockGetsTheListDrawn)
{
    TileList t;
    t.p.display.severalBlocks = false;
    ASSERT_EQ(t.p.Frame(), 0);
    for (int frame = 0; frame < 24; ++frame)
    {
        t.Scroll((frame + 1) * 3);
        ASSERT_EQ(t.p.Frame(), 0) << "frame " << frame;
        EXPECT_EQ(t.p.display.moves, 0);
        EXPECT_GT(t.p.display.pixelsSent, 0);
    }
}

// Anything while it scrolls: tiles and what is on them change, come and go,
// move on their own (one held under a finger), something lies over the list,
// and every frame equals the one drawn whole.
TEST(MovedBlock, FramesOfAListWithRandomChangesMatchWholeFrames)
{
    int moves = 0, several = 0;
    for (uint32_t run = 0; run < 6; ++run)
    {
        TileList t(run % 2 == 1);
        t.p.display.severalBlocks = run != 3;
        t.p.page->GetChildren()[0]->SetActive(run != 5);
        ASSERT_EQ(t.p.Frame(), 0);
        uint32_t seed = 20261225u + run * 7919u;
        auto rnd = [&](int n)
        {
            seed = seed * 1103515245u + 12345u;
            return static_cast<int>((seed >> 16) % static_cast<uint32_t>(n));
        };
        for (int frame = 0; frame < 1500; ++frame)
        {
            if (rnd(10) < 8)
            {
                t.Scroll(std::max(-20, std::min(130, t.at + rnd(31) - 15)));
            }
            const size_t one = static_cast<size_t>(rnd(static_cast<int>(t.tiles.size())));
            switch (rnd(20))
            {
                case 0: t.tiles[one]->SetActive(!t.tiles[one]->IsActive()); break;
                case 1: Panel::Nudge(t.tiles[one], rnd(21) - 10, rnd(21) - 10); break;
                case 2:
                    t.tiles[one]->GetComponent<Picture>()->Make(TileList::kTileW, TileList::kTileH, rnd(3) == 0,
                                                                500 + static_cast<uint32_t>(frame));
                    break;
                case 3: t.marks[one]->SetActive(!t.marks[one]->IsActive()); break;
                case 4: Panel::Nudge(t.marks[one], rnd(9) - 4, rnd(9) - 4); break;
                case 5:
                    t.marks[one]->GetComponent<Picture>()->Make(20, 14, rnd(2) == 0,
                                                                700 + static_cast<uint32_t>(frame));
                    break;
                case 6: t.p.toast->SetActive(!t.p.toast->IsActive()); break;
                case 7: Panel::Nudge(t.p.toast, rnd(13) - 6, rnd(7) - 3); break;
                case 8: t.tiles[one]->GetComponent<Picture>()->sortingOrder = rnd(3) - 1; break;
                case 9:
                    t.view->SetX(static_cast<float>(TileList::kLeft + TileList::kWide / 2 - kW / 2 + rnd(9) - 4) /
                                 16.0f);
                    break;
                case 10: t.view->GetComponent<Window>()->height = static_cast<float>(60 + rnd(24)) / 16.0f; break;
                case 11: t.p.page->GetChildren()[0]->SetActive(!t.p.page->GetChildren()[0]->IsActive()); break;
                case 12:
                    if (run % 2 == 1)
                    {
                        t.Backdrop()->MakePlain(Panel::kPageW, kH, static_cast<uint16_t>(rnd(65536)));
                    }
                    break;
                default: break;
            }
            ASSERT_EQ(t.p.Frame(), 0) << "run " << run << ", frame " << frame;
            moves += t.p.display.moves;
            several += t.p.display.blocksMoved > 1 ? 1 : 0;
        }
    }
    EXPECT_GT(moves, 2500);
    EXPECT_GT(several, 500);
}

// A popup with a see-through shade over the whole screen: the page under it is
// not drawn again, its pixels are read from the frame shown.
TEST(MovedBlock, APopupIsDrawnOverTheFrameShown)
{
    Panel p;
    Deki::Object* shade = p.Add(nullptr, "Shade", kW / 2, kH / 2, kW, kH, true, 21, 60);
    Deki::Object* popup = p.Add(nullptr, "Popup", kW / 2, kH / 2, 80, 50, false, 22, 61);
    shade->SetActive(false);
    popup->SetActive(false);
    ASSERT_EQ(p.Frame(), 0);
    for (int turn = 0; turn < 3; ++turn)
    {
        shade->SetActive(true);
        popup->SetActive(true);
        ASSERT_EQ(p.Frame(), 0) << "opening, turn " << turn;
        EXPECT_EQ(p.display.pixelsRead, static_cast<int64_t>(kW) * kH);
        shade->SetActive(false);
        popup->SetActive(false);
        ASSERT_EQ(p.Frame(), 0) << "closing, turn " << turn;
        EXPECT_EQ(p.display.pixelsRead, 0);
    }
}

// The same with a shade in pieces, one under the other.
TEST(MovedBlock, AShadeInPiecesIsDrawnOverTheFrameShown)
{
    Panel p;
    auto* shade = new Deki::Object("Shade");
    p.scene.AddObject(shade);
    constexpr int kPieces = 8, kTall = kH / kPieces;
    for (int i = 0; i < kPieces; ++i)
    {
        p.Add(shade, "Shade piece", kW / 2, i * kTall + kTall / 2, kW, kTall, true, 30 + static_cast<uint32_t>(i), 60);
    }
    shade->SetActive(false);
    ASSERT_EQ(p.Frame(), 0);
    shade->SetActive(true);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_EQ(p.display.pixelsRead, static_cast<int64_t>(kW) * kH);
}

// The same, while a tile under it changes and something stays above it: only
// there is the page drawn again.
TEST(MovedBlock, WhatChangesUnderAPopupIsDrawnAgain)
{
    Panel p;
    Deki::Object* shade = p.Add(nullptr, "Shade", kW / 2, kH / 2, kW, kH, true, 21, 40);
    shade->SetActive(false);
    p.toast->SetActive(true);
    ASSERT_EQ(p.Frame(), 0);
    shade->SetActive(true);
    p.page->GetChildren()[1]->GetComponent<Picture>()->Make(52, 36, true, 77);
    ASSERT_EQ(p.Frame(), 0);
    EXPECT_GT(p.display.pixelsRead, static_cast<int64_t>(kW) * kH / 4);
    EXPECT_LT(p.display.pixelsRead, static_cast<int64_t>(kW) * kH);
}

// Popups that come and go in any order while things under and over them change:
// every frame equals the one drawn whole.
TEST(MovedBlock, FramesOfRandomPopupsMatchWholeFrames)
{
    int read = 0;
    for (uint32_t run = 0; run < 3; ++run)
    {
        Panel p;
        Deki::Object* shade = p.Add(nullptr, "Shade", kW / 2, kH / 2, kW, kH, true, 21, 40);
        Deki::Object* popup = p.Add(nullptr, "Popup", kW / 2, kH / 2, 80, 50, false, 22, 41);
        Deki::Object* half = p.Add(nullptr, "Half", kW / 4, kH / 2, kW / 2, kH, true, 23, 8);
        ASSERT_EQ(p.Frame(), 0);
        uint32_t seed = 20261225u + run * 7919u;
        auto rnd = [&](int n)
        {
            seed = seed * 1103515245u + 12345u;
            return static_cast<int>((seed >> 16) % static_cast<uint32_t>(n));
        };
        const std::vector<Deki::Object*> tiles(p.page->GetChildren().begin() + 1, p.page->GetChildren().end());
        for (int frame = 0; frame < 1500; ++frame)
        {
            for (Deki::Object* o : { shade, popup, half, p.toast, p.badge, tiles[0] })
            {
                if (rnd(5) == 0)
                {
                    o->SetActive(!o->IsActive());
                }
            }
            if (rnd(4) == 0)
            {
                tiles[1]->GetComponent<Picture>()->Make(52, 36, true, 100 + static_cast<uint32_t>(frame));
            }
            if (rnd(4) == 0)
            {
                Panel::Nudge(tiles[2], rnd(5) - 2, rnd(5) - 2);
            }
            if (rnd(9) == 0)
            {
                shade->GetComponent<Picture>()->sortingOrder = rnd(2) ? 40 : 7;
            }
            if (rnd(6) == 0)
            {
                p.MoveSheet(rnd(Panel::kPageW));
            }
            ASSERT_EQ(p.Frame(), 0) << "run " << run << ", frame " << frame;
            read += p.display.pixelsRead > 0 ? 1 : 0;
        }
    }
    EXPECT_GT(read, 300);
}
