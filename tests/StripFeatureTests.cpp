// Strips (bandRows) keep every feature whole frames have. Each test runs the
// same scene, frame after frame, through a render system drawing whole
// frames and one drawing in strips, and the display fed by the strips must
// show exactly the whole frame every time:
// - redrawing only what changed: only changed parts are drawn and sent, a
//   strip with nothing changed is not drawn or sent at all;
// - screenshots: a whole frame on request;
// - a camera that does not clear: the last frame is kept;
// - a renderer or pass that cannot draw in strips: whole frames instead.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <deki/Engine.h>
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/providers/IDisplay.h>
#include "CameraComponent.h"
#include "DekiRenderSystem.h"
#include "PixelFormat.h"
#include "RendererComponent.h"
#include "RenderPass.h"
#include "ScopedArtDensity.h"
#include "Standard2DRenderer.h"

// Tests name the package's types unqualified.
using namespace DekiRendering;

namespace
{

constexpr int kW = 64, kH = 48;

const Deki::ColorFormat kFormats[] = { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888,
                                       Deki::ColorFormat::ARGB8888, Deki::ColorFormat::RGB565A8 };

// A solid 4x4 sprite (0.25 m at 16 px/m).
class StripSprite : public RendererComponent
{
public:
    // Hand-written, not reflected: the class sets its own type info.
    static const Deki::ComponentTypeInfo kTypeInfo;
    StripSprite() { SetTypeInfo(&kTypeInfo); }

    uint16_t colour = 0xF800;
    float sourcePpm = 16.0f;
    uint8_t alpha = 255;  // the tint's alpha

    bool GetContentExtents(float& outW, float& outH) const override
    {
        outW = outH = 4.0f / sourcePpm;
        return true;
    }

    bool RenderContent(const Deki::Object*, QuadBlit::Source& outSource, float& outPivotX, float& outPivotY,
                       uint8_t& tr, uint8_t& tg, uint8_t& tb, uint8_t& ta) override
    {
        for (int i = 0; i < 16; ++i)
        {
            DekiPixel::Store565(&m_Pixels[i * 2], colour);
        }
        outSource = QuadBlit::MakeSource(m_Pixels, 4, 4, QuadBlit::PixelLayout::RGB565(), false, nullptr);
        outSource.pixelsPerMeter = sourcePpm;
        outPivotX = outPivotY = 0.5f;
        tr = tg = tb = 255;
        ta = alpha;
        return true;
    }

private:
    uint8_t m_Pixels[16 * 2] = {};
};
const Deki::ComponentTypeInfo StripSprite::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<StripSprite, RendererComponent>(/*declaresUpdate=*/false);

// A picture as the panels draw them: RGB565, or RGB565A8 with alpha from clear
// through every step to opaque, dark tones, a tint and a tint's alpha, kept
// by revision (as a sprite's own pixels are) so the renderer's packed and
// unscaled paths take it.
class PictureSprite : public RendererComponent
{
public:
    static const Deki::ComponentTypeInfo kTypeInfo;
    PictureSprite() { SetTypeInfo(&kTypeInfo); }

    int32_t w = 24, h = 18;
    bool withAlpha = true;
    uint8_t tint[4] = { 255, 255, 255, 255 };
    uint32_t revision = 0;

    void Make(uint32_t seed)
    {
        const int bpp = withAlpha ? 3 : 2;
        m_Pixels.assign(static_cast<size_t>(w) * h * bpp, 0);
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                const uint32_t v = (x * 7 + y * 13 + seed * 31) % 64;
                // Dark blue-greys, as a room at night.
                const uint16_t c = static_cast<uint16_t>(((v / 8) << 11) | ((v / 4 + 8) << 5) | (v / 4 + 6));
                uint8_t* p = &m_Pixels[(static_cast<size_t>(y) * w + x) * bpp];
                DekiPixel::Store565(p, c);
                if (withAlpha)
                {
                    const int edge = std::min({ x, y, w - 1 - x, h - 1 - y });
                    p[2] = static_cast<uint8_t>(edge >= 4 ? 255 : edge * 60 + (x + y) % 7);
                }
            }
        }
        revision = QuadBlit::NextRevision();
    }

    bool GetContentExtents(float& outW, float& outH) const override
    {
        outW = w / 16.0f;
        outH = h / 16.0f;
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
                                         withAlpha ? QuadBlit::PixelLayout::RGB565A8() : QuadBlit::PixelLayout::RGB565(),
                                         false, nullptr);
        outSource.pixelsPerMeter = 16.0f;
        outSource.revision = revision;
        outPivotX = outPivotY = 0.5f;
        tr = tint[0];
        tg = tint[1];
        tb = tint[2];
        ta = tint[3];
        return true;
    }

private:
    std::vector<uint8_t> m_Pixels;
};
const Deki::ComponentTypeInfo PictureSprite::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<PictureSprite, RendererComponent>(/*declaresUpdate=*/false);

// Keeps the frame it is sent, rectangle by rectangle and pixel by pixel, and
// counts what it was sent. Offered as an IScanOrderedDisplay, it is sent
// strips along `order` through PresentStrip.
class FrameDisplay : public Deki::IDisplay, public IScanOrderedDisplay
{
public:
    Deki::ColorFormat format = Deki::ColorFormat::RGB565;
    ScanOrder order = ScanOrder::RowsDown;
    int32_t maxStripPixels = 0;
    // Lending strip buffers, two in turn, as PanelDisplay lends its copies:
    // each comes back through PresentStrip, holding what was drawn in it.
    bool lend = false;
    std::vector<uint8_t> lent[2];
    int nextLent = 0;
    int lentOut = -1;
    int lentBack = 0;
    std::vector<uint8_t> frame;
    int regionCalls = 0;
    int64_t pixelsSent = 0;
    int fullPresents = 0;

    void Reset(Deki::ColorFormat f)
    {
        format = f;
        frame.assign(Deki::FrameBufferBytes(f, kW, kH), 0x5A);  // nothing a frame draws
        Count();
    }
    void Count()
    {
        regionCalls = 0;
        pixelsSent = 0;
        fullPresents = 0;
    }

    bool Initialize(int32_t, int32_t) override { return true; }
    void Shutdown() override {}
    void Present(const uint8_t* fb, int, int, Deki::ColorFormat) override
    {
        ++fullPresents;
        ASSERT_NE(fb, nullptr);
        std::memcpy(frame.data(), fb, frame.size());
        pixelsSent += static_cast<int64_t>(kW) * kH;
    }
    bool SupportsPartialPresent() const override { return true; }
    void PresentRegions(const uint8_t* fb, int width, int, Deki::ColorFormat, const Deki::Rect* rects,
                        int32_t count) override
    {
        const size_t bpp = Deki::FrameBufferBytes(format, 1, 1);
        for (int32_t i = 0; i < count; ++i)
        {
            const Deki::Rect& r = rects[i];
            ++regionCalls;
            pixelsSent += static_cast<int64_t>(r.Width()) * r.Height();
            for (int32_t y = r.top; y < r.bottom; ++y)
            {
                const size_t at = (static_cast<size_t>(y) * width + r.left) * bpp;
                std::memcpy(&frame[at], fb + at, static_cast<size_t>(r.Width()) * bpp);
            }
        }
    }
    ScanOrder GetScanOrder() const override { return order; }
    int32_t GetMaxStripPixels() const override { return maxStripPixels; }
    bool LendsStripBuffers() const override { return lend; }
    // Sending only the part of a strip it is told, as a DSI panel's frame
    // buffer takes it.
    bool partOfStrip = false;
    bool SendsPartOfAStrip() const override { return partOfStrip; }
    uint8_t* GetStripBuffer(size_t bytes) override
    {
        EXPECT_EQ(lentOut, -1) << "one lent at a time";
        lentOut = nextLent;
        nextLent ^= 1;
        lent[lentOut].resize(std::max(lent[lentOut].size(), bytes));
        return lent[lentOut].data();
    }
    void PresentStrip(const ScanStrip& s) override
    {
        if (lend)
        {
            EXPECT_EQ(s.pixels, lent[lentOut].data()) << "drawn in the buffer lent";
            lentOut = -1;
            ++lentBack;
            if (s.changed.Empty())
            {
                return;  // given back
            }
        }
        const size_t bpp = Deki::FrameBufferBytes(format, 1, 1);
        const Deki::Rect& r = s.changed;
        ++regionCalls;
        pixelsSent += static_cast<int64_t>(r.Width()) * r.Height();
        for (int32_t y = r.top; y < r.bottom; ++y)
        {
            std::memcpy(&frame[(static_cast<size_t>(y) * kW + r.left) * bpp],
                        s.pixels + (static_cast<size_t>(y - s.strip.top) * s.stride + (r.left - s.strip.left)) * bpp,
                        static_cast<size_t>(r.Width()) * bpp);
        }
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
    Deki::ColorFormat GetColorFormat() const override { return format; }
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

// A pass that composites the whole frame in EndFrame, knowing nothing of
// strips: it darkens the middle row of whatever buffer it is given, which in
// a strip is the wrong row.
class MiddleRowPass : public RenderPass
{
public:
    bool stripsOk = false;  // claims to draw in strips
    uint32_t HookMask() const override { return RenderPassHooks::BeginFrame | RenderPassHooks::EndFrame; }
    bool DrawsInStrips(Deki::Scene*) const override { return stripsOk; }
    void EndFrame(RenderContext& ctx) override
    {
        const size_t bpp = Deki::FrameBufferBytes(ctx.format, 1, 1);
        const int32_t row = ctx.height / 2;
        std::memset(ctx.buffer + static_cast<size_t>(row) * ctx.width * bpp, 0, static_cast<size_t>(ctx.width) * bpp);
    }
};

// Remembers what CoversView answered, strip by strip.
class WatchedRenderer : public Standard2DRenderer
{
public:
    mutable std::vector<bool> covers;
    // Of a frame recorded for two cores, what is
    mutable Deki::Rect recorded{};
    bool CoversView(const RenderContext& ctx) const override
    {
        const bool c = Standard2DRenderer::CoversView(ctx);
        covers.push_back(c);
        recorded = ctx.height == kH ? ctx.redraw : recorded;
        return c;
    }
};

// One scene, two render systems: `whole` draws whole frames, `strips` draws
// strips into `display`.
struct Fixture
{
    ScopedArtDensity art;
    FrameDisplay display;
    Deki::IDisplay* previous = nullptr;
    Deki::Scene scene;
    CameraComponent* camera = nullptr;
    Deki::Object* mover = nullptr;
    Deki::Object* still = nullptr;
    Standard2DRenderer wholeRenderer;
    WatchedRenderer stripRenderer;
    DekiRenderSystem whole;
    DekiRenderSystem strips;
    Deki::ColorFormat format;

    // `scan` true: the display offers `order`, and strips run along it.
    explicit Fixture(Deki::ColorFormat f = Deki::ColorFormat::RGB565, int rows = 8, bool redraw = false,
                     bool scan = false, ScanOrder order = ScanOrder::RowsDown)
        : format(f)
    {
        display.Reset(f);
        display.order = order;
        Deki::Engine& engine = Deki::Engine::GetInstance();
        previous = engine.GetDisplay();
        engine.SetDisplay(&display, "strip features");
        if (scan)
        {
            RegisterScanOrderedDisplay(&display, &display);
        }

        auto* camObj = new Deki::Object("Camera");
        camera = camObj->AddComponent<CameraComponent>();
        camera->orthoHeight = 3.0f;  // 16 px/m on 64 x 48
        camera->clearColor = Deki::Color(0, 0, 64);
        scene.AddObject(camObj);
        mover = Sprite("mover", -1.5f, 0.6f, 0x07E0);
        still = Sprite("still", 0.8f, -0.5f, 0xF800);

        EXPECT_TRUE(whole.Setup(kW, kH, f));
        whole.SetRenderer(&wholeRenderer);
        EXPECT_TRUE(strips.Setup(kW, kH, f));
        strips.SetRenderer(&stripRenderer);
        EXPECT_TRUE(strips.SetBandRows(rows));
        strips.SetRedrawChanges(redraw);
    }
    ~Fixture()
    {
        RegisterScanOrderedDisplay(&display, nullptr);
        Deki::Engine::GetInstance().SetDisplay(previous, previous ? "restored" : "");
    }

    Deki::Object* Sprite(const char* name, float x, float y, uint16_t colour)
    {
        auto* o = new Deki::Object(name);
        o->SetX(x);
        o->SetY(y);
        o->AddComponent<StripSprite>()->colour = colour;
        scene.AddObject(o);
        return o;
    }

    // Draws a frame on both systems and presents the strips' one as
    // Engine::PresentFrame would (in strips it has nothing left to send).
    void Frame()
    {
        display.Count();
        whole.Render(&scene);
        strips.Render(&scene);
        int32_t count = -1;
        const Deki::Rect* rects = strips.GetPresentRects(&count);
        if (count < 0)
        {
            display.Present(strips.GetFrameBuffer(), kW, kH, format);
        }
        else
        {
            display.PresentRegions(strips.GetFrameBuffer(), kW, kH, format, rects, count);
        }
    }

    std::vector<uint8_t> WholeFrame() const
    {
        const uint8_t* fb = whole.GetFrameBuffer();
        return std::vector<uint8_t>(fb, fb + Deki::FrameBufferBytes(format, kW, kH));
    }
};

}  // namespace

// Redrawing only what changed, in strips: what reaches the display equals the whole
// frame every frame, while only the rows that changed are sent, and a frame
// where nothing moved sends nothing.
TEST(StripFeatures, RedrawingChangesSendsOnlyChangedRowsAndMatchesWholeFrames)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (int rows : { 2, 8, 14 })
        {
            Fixture f(fmt, rows, /*redraw=*/true);
            f.Frame();
            EXPECT_EQ(f.display.pixelsSent, kW * kH) << "the first frame is sent whole";
            EXPECT_EQ(f.display.frame, f.WholeFrame());

            for (int i = 0; i < 12; ++i)
            {
                f.mover->SetX(-1.5f + 0.23f * i);
                f.mover->SetY(0.6f - 0.09f * i);
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << "frame " << i << ", strips of " << rows;
                EXPECT_LT(f.display.pixelsSent, kW * kH / 2) << "frame " << i << ", strips of " << rows;
                EXPECT_GT(f.display.pixelsSent, 0);
            }

            // Nothing moved: only the strips the sprites are drawn in are
            // sent (drawn again, as with whole frames), the rest are not.
            f.Frame();
            const int strips = (kH + f.strips.GetBandRows() - 1) / f.strips.GetBandRows();
            EXPECT_LT(f.display.regionCalls, strips) << "strips of " << rows;
            EXPECT_EQ(f.display.frame, f.WholeFrame());

            // Gone: their last rectangles are sent once more, cleared, and
            // then nothing is sent at all.
            f.mover->SetActive(false);
            f.still->SetActive(false);
            f.Frame();
            EXPECT_GT(f.display.pixelsSent, 0);
            EXPECT_EQ(f.display.frame, f.WholeFrame());
            f.Frame();
            EXPECT_EQ(f.display.regionCalls, 0) << "strips of " << rows;
            EXPECT_EQ(f.display.frame, f.WholeFrame());
            f.still->SetActive(true);

            // A new clear colour, and MarkAllDirty, send everything.
            f.camera->clearColor = Deki::Color(40, 0, 0);
            f.Frame();
            EXPECT_EQ(f.display.pixelsSent, kW * kH);
            EXPECT_EQ(f.display.frame, f.WholeFrame());
            f.strips.MarkAllDirty();
            f.Frame();
            EXPECT_EQ(f.display.pixelsSent, kW * kH);
            EXPECT_EQ(f.display.frame, f.WholeFrame());
        }
    }
}

// Tracking on or off, strips draw the same pixels.
TEST(StripFeatures, RedrawingChangesOffSendsEverything)
{
    Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/false);
    for (int i = 0; i < 3; ++i)
    {
        f.Frame();
        EXPECT_EQ(f.display.pixelsSent, kW * kH);
        EXPECT_EQ(f.display.frame, f.WholeFrame());
    }
}

// A screenshot asked for while drawing in strips gets the next frame whole,
// equal to the whole frame, and only that frame: the frame after has none
// again.
TEST(StripFeatures, ScreenshotGetsTheNextFrameWhole)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (bool redraw : { false, true })
        {
            Fixture f(fmt, 8, redraw);
            f.Frame();
            EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr);

            DekiRenderSystem::RequestFrameCapture();
            f.mover->SetX(0.3f);
            f.Frame();
            ASSERT_NE(f.strips.GetFrameBuffer(), nullptr);
            const uint8_t* shot = f.strips.GetFrameBuffer();
            EXPECT_EQ(std::vector<uint8_t>(shot, shot + Deki::FrameBufferBytes(fmt, kW, kH)), f.WholeFrame());
            EXPECT_EQ(f.display.frame, f.WholeFrame());

            f.Frame();
            EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr) << "the screenshot frame is freed again";
        }
    }
}

// A camera that does not clear keeps the last frame in strips too: a moving
// sprite leaves the same trail.
TEST(StripFeatures, CameraThatDoesNotClearKeepsTheLastFrame)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (bool redraw : { false, true })
        {
            for (int rows : { 2, 10 })
            {
                Fixture f(fmt, rows, redraw);
                f.camera->clearEveryFrame = false;
                // The whole frame starts from the clear colour, as a kept
                // strip frame does.
                f.whole.ClearBuffer(f.camera->clearColor);

                for (int i = 0; i < 10; ++i)
                {
                    f.mover->SetX(-1.5f + 0.31f * i);
                    f.Frame();
                    EXPECT_EQ(f.display.frame, f.WholeFrame())
                        << "frame " << i << ", strips of " << rows << ", redraw " << redraw;
                }
                // What is kept is also what a screenshot reads.
                ASSERT_NE(f.strips.GetFrameBuffer(), nullptr);
                const uint8_t* kept = f.strips.GetFrameBuffer();
                EXPECT_EQ(std::vector<uint8_t>(kept, kept + Deki::FrameBufferBytes(fmt, kW, kH)), f.WholeFrame());

                // Clearing again: back to cleared strips, nothing kept.
                f.camera->clearEveryFrame = true;
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame());
                EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr);
            }
        }
    }
}

// A pass that composites the whole frame and does not say it can draw in
// strips gets whole frames, so it draws what it draws in whole frames; one
// that says it can is drawn in strips.
TEST(StripFeatures, PassThatNeedsWholeFramesGetsThem)
{
    for (bool redraw : { false, true })
    {
        Fixture f(Deki::ColorFormat::RGB565, 8, redraw);
        MiddleRowPass wholePass, stripPass;
        f.wholeRenderer.AddPass(&wholePass);
        f.stripRenderer.AddPass(&stripPass);

        for (int i = 0; i < 4; ++i)
        {
            f.mover->SetX(-1.0f + 0.4f * i);
            f.Frame();
            EXPECT_TRUE(f.strips.IsDrawingWholeFrames());
            EXPECT_NE(f.strips.GetFrameBuffer(), nullptr) << "a whole frame is there to read";
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << "frame " << i;
        }

        // Without the pass, strips again.
        f.wholeRenderer.RemovePass(&wholePass);
        f.stripRenderer.RemovePass(&stripPass);
        f.Frame();
        EXPECT_FALSE(f.strips.IsDrawingWholeFrames());
        EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr);
        EXPECT_EQ(f.display.frame, f.WholeFrame());
        EXPECT_EQ(f.display.fullPresents, 0);
    }
}

TEST(StripFeatures, PassThatCanDrawInStripsKeepsStrips)
{
    Fixture f;
    MiddleRowPass pass;
    pass.stripsOk = true;  // wrongly, but it is believed
    f.stripRenderer.AddPass(&pass);
    f.Frame();
    EXPECT_FALSE(f.strips.IsDrawingWholeFrames());
    EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr);
}

// A pass is asked once a frame whether it wants each object, in the frame's
// first strip, and the other strips run it only for the objects it wants.
TEST(StripFeatures, APassRunsInEveryStripOnlyForTheObjectsItWants)
{
    struct PickyPass : RenderPass
    {
        const Deki::Object* wanted = nullptr;
        int asked = 0;
        int ranWanted = 0;
        int ranOther = 0;
        uint32_t HookMask() const override { return RenderPassHooks::Execute; }
        bool WantsObject(Deki::Object* obj) const override
        {
            ++const_cast<PickyPass*>(this)->asked;
            return obj == wanted;
        }
        void Execute(Deki::Object* obj, RenderContext&) override { ++(obj == wanted ? ranWanted : ranOther); }
    } pass;
    Fixture f;
    pass.wanted = f.mover;
    f.stripRenderer.AddPass(&pass);
    f.Frame();
    const int strips = (kH + f.strips.GetBandRows() - 1) / f.strips.GetBandRows();
    ASSERT_GT(strips, 1);
    EXPECT_EQ(pass.ranWanted, strips) << "every strip";
    EXPECT_EQ(pass.ranOther, 0);
    EXPECT_GT(pass.asked, 1) << "each object, once";
    EXPECT_LT(pass.asked, 2 * strips) << "not in every strip";
    f.stripRenderer.RemovePass(&pass);
}

// Per-object passes map through ctx.cam and are drawn in strips by default;
// frame passes are not.
TEST(StripFeatures, DefaultPassAnswers)
{
    struct ObjectPass : RenderPass
    {
        uint32_t HookMask() const override { return RenderPassHooks::Execute | RenderPassHooks::PostExecute; }
    } objectPass;
    struct FramePass : RenderPass
    {
        uint32_t HookMask() const override { return RenderPassHooks::BeginFrame | RenderPassHooks::Execute; }
    } framePass;
    RenderPass everything;
    EXPECT_TRUE(objectPass.DrawsInStrips(nullptr));
    EXPECT_FALSE(framePass.DrawsInStrips(nullptr));
    EXPECT_FALSE(everything.DrawsInStrips(nullptr));
}

// Under a full-screen opaque background the first strip of a frame finds it,
// and the later strips are not cleared: it covers them. Redrawing only what
// changed finds it before the first strip, so that one is not cleared either. The display still
// shows the whole frame every frame, also once the background no longer
// covers the view, and once it is gone.
TEST(StripFeatures, StripsUnderAFullScreenBackgroundAreNotCleared)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (bool redraw : { false, true })
        {
            Fixture f(fmt, 8, redraw);
            Deki::Object* back = f.Sprite("back", 0.0f, 0.0f, 0x001F);
            auto* sprite = back->GetComponent<StripSprite>();
            sprite->sourcePpm = 1.0f;   // 4 m: 64 x 64 px over the 64 x 48 view
            sprite->sortingOrder = -1;  // under the other sprites
            const std::vector<bool> covered{ redraw, true, true, true, true, true };
            const std::vector<bool> cleared(6, false);

            auto frame = [&](const std::vector<bool>& expected, const char* what)
            {
                f.stripRenderer.covers.clear();
                f.Frame();
                EXPECT_EQ(f.stripRenderer.covers, expected) << what << ", redraw " << redraw;
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << what << ", redraw " << redraw;
            };

            for (int i = 0; i < 4; ++i)
            {
                f.mover->SetX(-1.5f + 0.4f * i);
                frame(covered, "moving sprite");
            }

            back->SetX(1.0f / 16.0f);
            frame(cleared, "a column short");
            back->SetX(0.0f);
            sprite->alpha = 200;
            frame(cleared, "see-through");
            sprite->alpha = 255;
            back->SetRotation(0.01f);
            frame(cleared, "turned");
            back->SetRotation(0.0f);
            back->SetActive(false);
            frame(cleared, "gone");
            back->SetActive(true);
            frame(covered, "back again");
        }
    }
}

// Whole frames clear lazily: the renderer clears before its first draw, or
// not at all when that draw covers the view. Every frame matches one drawn
// by a renderer that has it cleared first.
namespace
{

class CountedClears : public Standard2DRenderer
{
public:
    int clears = 0;
    void Render(Deki::Scene* scene, const RenderContext& ctx) override
    {
        m_Given = ctx.clear;
        const DeferredClear counted{ &Count, this };
        RenderContext own = ctx;
        own.clear = ctx.clear ? &counted : nullptr;
        Standard2DRenderer::Render(scene, own);
    }

private:
    const DeferredClear* m_Given = nullptr;
    static void Count(void* owner)
    {
        auto* self = static_cast<CountedClears*>(owner);
        ++self->clears;
        self->m_Given->run(self->m_Given->owner);
    }
};

class EagerClears : public Standard2DRenderer
{
public:
    bool ClearsLazily() const override { return false; }
};

}  // namespace

TEST(StripFeatures, WholeFramesUnderAFullScreenBackgroundAreNotCleared)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (bool redraw : { false, true })
        {
            Fixture f(fmt, 8, redraw);
            CountedClears lazy;
            EagerClears eager;
            DekiRenderSystem lazySystem;
            DekiRenderSystem eagerSystem;
            ASSERT_TRUE(lazySystem.Setup(kW, kH, fmt));
            ASSERT_TRUE(eagerSystem.Setup(kW, kH, fmt));
            lazySystem.SetRenderer(&lazy);
            eagerSystem.SetRenderer(&eager);
            lazySystem.SetRedrawChanges(redraw);
            eagerSystem.SetRedrawChanges(redraw);
            lazySystem.SetPartCostPixels(0);  // where each sprite was: two parts
            eagerSystem.SetPartCostPixels(0);

            Deki::Object* back = f.Sprite("back", 0.0f, 0.0f, 0x001F);
            auto* sprite = back->GetComponent<StripSprite>();
            sprite->sourcePpm = 1.0f;   // 4 m: 64 x 64 px over the 64 x 48 view
            sprite->sortingOrder = -1;  // under the other sprites

            auto frame = [&](int clears, const char* what)
            {
                lazy.clears = 0;
                lazySystem.Render(&f.scene);
                eagerSystem.Render(&f.scene);
                EXPECT_EQ(lazy.clears, clears) << what << ", redraw " << redraw;
                EXPECT_EQ(0, std::memcmp(lazySystem.GetFrameBuffer(), eagerSystem.GetFrameBuffer(),
                                         Deki::FrameBufferBytes(fmt, kW, kH)))
                    << what << ", redraw " << redraw;
            };

            for (int i = 0; i < 4; ++i)
            {
                f.mover->SetX(-1.5f + 0.4f * i);
                frame(0, "moving sprite");
            }

            back->SetX(1.0f / 16.0f);
            frame(1, "a column short");
            back->SetX(0.0f);
            sprite->alpha = 200;
            frame(1, "see-through");
            sprite->alpha = 255;
            back->SetRotation(0.01f);
            frame(1, "turned");
            back->SetRotation(0.0f);
            back->SetActive(false);
            frame(1, "gone");
            f.mover->SetActive(false);
            f.still->SetActive(false);
            frame(redraw ? 2 : 1, "nothing drawn");  // redrawn: where each sprite was
            f.mover->SetActive(true);
            f.still->SetActive(true);
            back->SetActive(true);
            frame(0, "back again");

            // A pass may write anywhere: with one, the clear comes first.
            MiddleRowPass lazyPass;
            MiddleRowPass eagerPass;
            lazy.AddPass(&lazyPass);
            eager.AddPass(&eagerPass);
            frame(1, "with a pass");
            lazy.RemovePass(&lazyPass);
            eager.RemovePass(&eagerPass);
            frame(0, "pass gone");
        }
    }
}

// ---- Along a display's scan order: the same features in strips of columns,
// and in either direction ----

namespace
{
const ScanOrder kScanOrders[] = { ScanOrder::ColumnsRight, ScanOrder::ColumnsLeft, ScanOrder::RowsUp };
const char* Name(ScanOrder o)
{
    switch (o)
    {
        case ScanOrder::RowsDown: return "rows down";
        case ScanOrder::RowsUp: return "rows up";
        case ScanOrder::ColumnsRight: return "columns right";
        case ScanOrder::ColumnsLeft: return "columns left";
    }
    return "?";
}
}  // namespace

TEST(StripFeatures, RedrawingChangesAlongTheScanOrderMatchesWholeFrames)
{
    for (ScanOrder order : kScanOrders)
    {
        for (Deki::ColorFormat fmt : kFormats)
        {
            for (int size : { 8, 16 })
            {
                Fixture f(fmt, size, /*redraw=*/true, /*scan=*/true, order);
                EXPECT_EQ(f.strips.IsBandColumns(), order != ScanOrder::RowsUp);
                f.Frame();
                EXPECT_EQ(f.display.pixelsSent, kW * kH) << Name(order) << ": the first frame is sent whole";
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);

                for (int i = 0; i < 12; ++i)
                {
                    f.mover->SetX(-1.5f + 0.23f * i);
                    f.mover->SetY(0.6f - 0.09f * i);
                    f.Frame();
                    EXPECT_EQ(f.display.frame, f.WholeFrame())
                        << Name(order) << ", frame " << i << ", strips of " << size;
                    // Strips of columns are redrawn their whole height.
                    EXPECT_LT(f.display.pixelsSent, kW * kH) << Name(order) << ", frame " << i;
                    EXPECT_GT(f.display.pixelsSent, 0);
                }

                f.mover->SetActive(false);
                f.still->SetActive(false);
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
                f.Frame();
                EXPECT_EQ(f.display.regionCalls, 0) << Name(order) << ": nothing drawn, nothing sent";

                f.camera->clearColor = Deki::Color(40, 0, 0);
                f.Frame();
                EXPECT_EQ(f.display.pixelsSent, kW * kH) << Name(order);
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
            }
        }
    }
}

TEST(StripFeatures, ScreenshotAlongTheScanOrderGetsTheNextFrameWhole)
{
    for (ScanOrder order : kScanOrders)
    {
        for (bool redraw : { false, true })
        {
            Fixture f(Deki::ColorFormat::RGB565, 8, redraw, /*scan=*/true, order);
            f.Frame();
            DekiRenderSystem::RequestFrameCapture();
            f.mover->SetX(0.3f);
            f.Frame();
            ASSERT_NE(f.strips.GetFrameBuffer(), nullptr) << Name(order);
            const uint8_t* shot = f.strips.GetFrameBuffer();
            EXPECT_EQ(std::vector<uint8_t>(shot, shot + Deki::FrameBufferBytes(f.format, kW, kH)), f.WholeFrame())
                << Name(order);
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
            f.Frame();
            EXPECT_EQ(f.strips.GetFrameBuffer(), nullptr) << Name(order);
        }
    }
}

TEST(StripFeatures, CameraThatDoesNotClearKeepsTheLastFrameAlongTheScanOrder)
{
    for (ScanOrder order : kScanOrders)
    {
        for (Deki::ColorFormat fmt : kFormats)
        {
            for (bool redraw : { false, true })
            {
                Fixture f(fmt, 8, redraw, /*scan=*/true, order);
                f.camera->clearEveryFrame = false;
                f.whole.ClearBuffer(f.camera->clearColor);
                for (int i = 0; i < 10; ++i)
                {
                    f.mover->SetX(-1.5f + 0.31f * i);
                    f.Frame();
                    EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order) << ", frame " << i;
                }
                f.camera->clearEveryFrame = true;
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
            }
        }
    }
}

TEST(StripFeatures, StripsAlongTheScanOrderUnderAFullScreenBackgroundAreNotCleared)
{
    for (ScanOrder order : kScanOrders)
    {
        for (bool redraw : { false, true })
        {
            Fixture f(Deki::ColorFormat::RGB565, 8, redraw, /*scan=*/true, order);
            Deki::Object* back = f.Sprite("back", 0.0f, 0.0f, 0x001F);
            auto* sprite = back->GetComponent<StripSprite>();
            sprite->sourcePpm = 1.0f;   // 4 m: 64 x 64 px over the 64 x 48 view
            sprite->sortingOrder = -1;  // under the other sprites
            // A strip of columns is as many pixels as 8 rows, in whole eights.
            const int32_t size = f.strips.GetBandRows();
            const size_t strips = static_cast<size_t>(((f.strips.IsBandColumns() ? kW : kH) + size - 1) / size);
            ASSERT_GT(strips, 1u) << Name(order);
            std::vector<bool> covered(strips, true);
            covered[0] = redraw;
            for (int i = 0; i < 3; ++i)
            {
                f.mover->SetX(-1.5f + 0.4f * i);
                f.stripRenderer.covers.clear();
                f.Frame();
                EXPECT_EQ(f.stripRenderer.covers, covered) << Name(order) << ", redraw " << redraw;
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order) << ", redraw " << redraw;
            }
            back->SetX(1.0f / 16.0f);
            f.stripRenderer.covers.clear();
            f.Frame();
            EXPECT_EQ(f.stripRenderer.covers, std::vector<bool>(strips, false)) << Name(order) << ": a column short";
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
        }
    }
}

// A display that cannot send strips that big at full speed says so, and the
// next frame is cut into smaller ones, in the same steps, drawing the same.
TEST(StripFeatures, StripsShrinkToWhatTheDisplayCanSend)
{
    for (ScanOrder order : { ScanOrder::ColumnsRight, ScanOrder::RowsDown })
    {
        Fixture f(Deki::ColorFormat::RGB565, 16, /*redraw=*/true, /*scan=*/true, order);
        f.Frame();
        const bool columns = order == ScanOrder::ColumnsRight;
        const int32_t along = columns ? kH : kW;
        EXPECT_EQ(f.strips.GetBandRows(), 16) << Name(order);

        f.display.maxStripPixels = 9 * along;  // not quite 10 columns or rows
        f.mover->SetX(0.4f);
        f.Frame();
        EXPECT_EQ(f.strips.GetBandRows(), 8) << Name(order);
        EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);

        f.display.maxStripPixels = 0;  // any again
        f.mover->SetX(-0.4f);
        f.Frame();
        EXPECT_EQ(f.strips.GetBandRows(), 16) << Name(order);
        EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
    }
}

// A display that lends the buffers strips are drawn in gets each one back,
// sent or not, and the frames are the whole frames: what a buffer held from
// the strip drawn in it before is what is cleared, not the strip before's.
TEST(StripFeatures, StripsDrawnInLentBuffersMatchWholeFrames)
{
    for (ScanOrder order : { ScanOrder::ColumnsRight, ScanOrder::RowsDown })
    {
        for (bool redraw : { false, true })
        {
            Fixture f(Deki::ColorFormat::RGB565, 16, redraw, /*scan=*/true, order);
            f.display.lend = true;
            for (int i = 0; i < 10; ++i)
            {
                f.mover->SetX(-1.5f + 0.31f * i);
                f.mover->SetY(0.6f - 0.07f * i);
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order) << ", redraw " << redraw << ", frame " << i;
                EXPECT_EQ(f.display.lentOut, -1) << "every buffer back";
            }
            f.mover->SetActive(false);
            f.still->SetActive(false);
            f.Frame();
            f.Frame();
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
            EXPECT_EQ(f.display.lentOut, -1) << "back, with nothing sent";
            EXPECT_GT(f.display.lentBack, 0);
        }
    }
}

namespace
{
int g_PairSplits = 0;
// The other core, as a thread: the lower half of each strip's rows there.
bool PairOnThread(QuadBlit::RowsJob job, void* context, int32_t startY, int32_t splitY, int32_t endY)
{
    ++g_PairSplits;
    std::thread other([&] { job(context, splitY, endY); });
    job(context, startY, splitY);
    other.join();
    return true;
}
}  // namespace

// With a core to spare, the frame is recorded once and each strip drawn on
// both cores, half its rows each: the same frames as drawn whole, redrawing
// changes or not, in either direction, strips of an odd height and a last
// strip shorter than the others included.
TEST(StripFeatures, StripsDrawnOnTwoCoresMatchWholeFrames)
{
    // Only strips go to the other core: no blit here is that large.
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    for (ScanOrder order : { ScanOrder::RowsDown, ScanOrder::RowsUp })
    {
        for (int rows : { 7, 8, 10 })
        {
            for (bool redraw : { false, true })
            {
                g_PairSplits = 0;
                Fixture f(Deki::ColorFormat::RGB565, rows, redraw, /*scan=*/true, order);
                for (int i = 0; i < 8; ++i)
                {
                    f.mover->SetX(-1.5f + 0.31f * i);
                    f.mover->SetY(0.6f - 0.07f * i);
                    f.Frame();
                    EXPECT_EQ(f.display.frame, f.WholeFrame())
                        << Name(order) << ", strips of " << rows << ", redraw " << redraw << ", frame " << i;
                }
                EXPECT_GT(g_PairSplits, 0) << "strips were drawn on two cores";
            }
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

// Redrawn in part, a frame goes to both cores too once enough rows changed:
// only those rows are drawn and sent, and the frames are still the whole
// frames. A strip with nothing changed is neither drawn nor sent.
TEST(StripFeatures, FramesRedrawnInPartAreDrawnOnTwoCores)
{
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    for (ScanOrder order : { ScanOrder::RowsDown, ScanOrder::RowsUp })
    {
        for (bool lend : { false, true })
        {
            Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, order);
            f.display.lend = lend;
            f.strips.SetTwoCoresForParts(true);
            f.Frame();
            for (int i = 0; i < 8; ++i)
            {
                g_PairSplits = 0;
                f.mover->SetX(-1.5f + 0.31f * i);
                f.mover->SetY(0.6f - 0.07f * i);
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order) << ", lend " << lend << ", frame " << i;
                EXPECT_GT(g_PairSplits, 0) << Name(order) << ", frame " << i << ": drawn on two cores";
                EXPECT_LT(f.display.pixelsSent, kW * kH / 2) << Name(order) << ", frame " << i;
                EXPECT_EQ(f.display.pixelsSent % kW, 0) << "whole rows";
                EXPECT_EQ(f.display.lentOut, -1) << "every buffer back";
            }
            // Nothing changed: nothing drawn, nothing sent.
            f.mover->SetActive(false);
            f.still->SetActive(false);
            f.Frame();
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
            g_PairSplits = 0;
            f.Frame();
            EXPECT_EQ(f.display.regionCalls, 0) << Name(order);
            EXPECT_EQ(g_PairSplits, 0) << Name(order);
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << Name(order);
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}


// A display that sends only the part of a strip it is told gets only the part
// that changed drawn, not the strip's whole rows: fewer pixels, the same
// frames, on one core or two, in buffers of its own or the renderer's.
TEST(StripFeatures, ADisplayThatSendsPartOfAStripGetsOnlyThatDrawn)
{
    for (bool twoCores : { false, true })
    {
        QuadBlit::RegisterParallelRows(twoCores ? &PairOnThread : nullptr, twoCores ? INT32_MAX : 0);
        for (bool lend : { false, true })
        {
            int64_t sent[2] = {};
            for (bool partOfStrip : { false, true })
            {
                // One at a time: a scan-ordered display is registered for all.
                Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, ScanOrder::RowsDown);
                f.display.lend = lend;
                f.display.partOfStrip = partOfStrip;
                f.strips.SetRecordCostPixels(0);  // two cores for any part, so they are tested
                f.strips.SetTwoCoresForParts(true);
                f.Frame();
                g_PairSplits = 0;
                for (int i = 0; i < 10; ++i)
                {
                    f.mover->SetX(-1.5f + 0.31f * i);
                    f.mover->SetY(0.6f - 0.07f * i);
                    f.Frame();
                    EXPECT_EQ(f.display.frame, f.WholeFrame()) << "two cores " << twoCores << ", lend " << lend
                                                                << ", part of strip " << partOfStrip << ", frame " << i;
                    EXPECT_EQ(f.display.lentOut, -1) << "every buffer back";
                    sent[partOfStrip] += f.display.pixelsSent;
                }
            }
            EXPECT_LT(sent[1], sent[0]) << "two cores " << twoCores << ", lend " << lend;
            if (twoCores)
            {
                EXPECT_GT(g_PairSplits, 0) << "lend " << lend << ": parts drawn on two cores";
            }
            EXPECT_GT(sent[1], 0);
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

// Two things changing at either end of the same rows go to a display that
// takes parts of strips as two parts, not one across the space between: fewer
// pixels, the same frames, on one core or two, lent buffers or not.
TEST(StripFeatures, ChangesApartInAStripAreSentAsSeparateParts)
{
    for (bool twoCores : { false, true })
    {
        QuadBlit::RegisterParallelRows(twoCores ? &PairOnThread : nullptr, twoCores ? INT32_MAX : 0);
        for (bool lend : { false, true })
        {
            Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, ScanOrder::RowsDown);
            f.display.lend = lend;
            f.display.partOfStrip = true;
            f.strips.SetRecordCostPixels(0);
            f.strips.SetTwoCoresForParts(true);
            f.strips.SetPartCostPixels(0);
            // Both on the same rows, at the screen's two ends (64 px is 4 m).
            f.mover->SetX(-1.7f);
            f.mover->SetY(0.0f);
            f.still->SetX(1.7f);
            f.still->SetY(0.0f);
            f.Frame();
            for (int i = 0; i < 8; ++i)
            {
                f.mover->SetY(0.05f * i);
                f.still->SetY(-0.05f * i);
                f.Frame();
                EXPECT_EQ(f.display.frame, f.WholeFrame()) << "two cores " << twoCores << ", lend " << lend
                                                            << ", frame " << i;
                EXPECT_EQ(f.display.lentOut, -1) << "every buffer back";
                // Each square is 4 px wide: two parts of about that, never the
                // 60 px between them.
                EXPECT_LT(f.display.pixelsSent, 16 * 24) << "frame " << i;
                EXPECT_GT(f.display.pixelsSent, 0);
            }
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

// What two cores draw from a recording is exactly what one core draws: dark
// pictures with alpha, tinted and see-through, over one another, redrawn in
// parts as something moves over them. Two ways of drawing that differ by one
// step of a colour would make a dark area shimmer as it is redrawn by one
// and then the other.
TEST(StripFeatures, TwoCoresDrawWhatOneCoreDraws)
{
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    for (bool partOfStrip : { false, true })
    {
        Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, ScanOrder::RowsDown);
        f.display.partOfStrip = partOfStrip;
        f.strips.SetRecordCostPixels(0);
        f.strips.SetTwoCoresForParts(true);
        f.strips.SetPartCostPixels(0);
        struct Spec
        {
            float x, y;
            int32_t w, h;
            bool alpha;
            uint8_t r, g, b, a;
        };
        const Spec specs[] = {
            { 0.0f, 0.0f, 64, 48, false, 255, 255, 255, 255 },    // the night plan, under everything
            { -0.6f, 0.2f, 30, 22, false, 255, 226, 188, 140 },   // a room's light, warm, fading in
            { 0.7f, -0.3f, 26, 20, false, 212, 230, 255, 255 },   // a room lit, cool, opaque
            { -0.9f, -0.4f, 20, 14, true, 255, 255, 255, 255 },   // furniture with soft edges
            { 0.4f, 0.5f, 18, 12, true, 255, 226, 188, 170 },     // its lit body fading in
        };
        uint32_t seed = 1;
        for (const Spec& s : specs)
        {
            auto* o = new Deki::Object("picture");
            o->SetX(s.x);
            o->SetY(s.y);
            auto* p = o->AddComponent<PictureSprite>();
            p->w = s.w;
            p->h = s.h;
            p->withAlpha = s.alpha;
            p->tint[0] = s.r;
            p->tint[1] = s.g;
            p->tint[2] = s.b;
            p->tint[3] = s.a;
            p->Make(seed++);
            f.scene.AddObject(o);
        }
        f.Frame();
        for (int i = 0; i < 16; ++i)
        {
            f.mover->SetX(-1.6f + 0.21f * i);
            f.mover->SetY(0.5f - 0.06f * i);
            f.Frame();
            ASSERT_EQ(f.display.frame, f.WholeFrame()) << "part of strip " << partOfStrip << ", frame " << i;
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

namespace
{
// Darkens the frame's first rows by hand once an object is drawn, and says it
// draws through QuadBlit only, or not.
class HandPass : public DekiRendering::RenderPass
{
public:
    bool onlyBlits = false;
    int frames = 0;
    // Where the frames it was given are: an address with nothing behind it,
    // or memory.
    bool sawMemory = false;

    uint32_t HookMask() const override { return DekiRendering::RenderPassHooks::PostExecute; }
    bool DrawsParts() const override { return true; }
    bool WritesBuffer() const override { return false; }
    bool DrawsOnlyInBlits(Deki::Scene*) const override { return onlyBlits; }
    void PostExecute(Deki::Object*, DekiRendering::RenderContext& ctx) override
    {
        ++frames;
        sawMemory = sawMemory || (ctx.height == kH && reinterpret_cast<uintptr_t>(ctx.buffer) > 4096);
        if (onlyBlits || ctx.viewTop > 0)
        {
            return;
        }
        QuadBlit::BeforeWriting(ctx.buffer);
        std::memset(ctx.buffer, 0x21, static_cast<size_t>(ctx.width) * 2 * 3);
        QuadBlit::NoteWritten(ctx.buffer);
    }
};
}  // namespace

// A frame recorded has no memory of its own while every pass keeps to blits,
// and has it for one that writes pixels itself: that frame is given up and
// drawn a strip at a time, as it would have been.
TEST(StripFeatures, ARecordedFrameHasMemoryOnlyForAPassThatWritesIt)
{
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    for (bool onlyBlits : { false, true })
    {
        Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/false, /*scan=*/true, ScanOrder::RowsDown);
        HandPass whole, strips;
        whole.onlyBlits = strips.onlyBlits = onlyBlits;
        f.wholeRenderer.AddPass(&whole);
        f.stripRenderer.AddPass(&strips);
        g_PairSplits = 0;
        for (int i = 0; i < 4; ++i)
        {
            f.mover->SetX(-1.5f + 0.31f * i);
            f.Frame();
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << "only blits " << onlyBlits << ", frame " << i;
        }
        EXPECT_GT(strips.frames, 0);
        EXPECT_EQ(strips.sawMemory, !onlyBlits);
        EXPECT_EQ(g_PairSplits > 0, onlyBlits) << "on two cores";
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

// Redrawn in part, only what lies where something changed is recorded, from
// what was found while looking for the changes: the rest of a full screen
// costs that frame nothing.
TEST(StripFeatures, OnlyWhatIsRedrawnIsRecorded)
{
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    for (bool partOfStrip : { false, true })
    {
        Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, ScanOrder::RowsDown);
        f.display.partOfStrip = partOfStrip;
        f.strips.SetRecordCostPixels(0);
        f.strips.SetTwoCoresForParts(true);
        f.strips.SetPartCostPixels(0);
        // Those without a revision are drawn again each frame.
        f.mover->SetActive(false);
        f.still->SetActive(false);
        const auto picture = [&](float x, float y, uint32_t seed)
        {
            auto* o = new Deki::Object("picture");
            o->SetX(x);
            o->SetY(y);
            auto* p = o->AddComponent<PictureSprite>();
            p->w = p->h = 6;
            p->withAlpha = false;
            p->Make(seed);
            f.scene.AddObject(o);
            return o;
        };
        picture(-1.5f, -1.2f, 1);
        picture(1.5f, 1.0f, 2);
        Deki::Object* const mover = picture(-1.6f, 1.0f, 3);
        f.Frame();
        for (int i = 0; i < 6; ++i)
        {
            mover->SetX(-1.6f + 0.13f * i);
            g_PairSplits = 0;
            f.Frame();
            EXPECT_EQ(f.display.frame, f.WholeFrame()) << "part of strip " << partOfStrip << ", frame " << i;
            if (i == 0)
            {
                continue;
            }
            EXPECT_GT(g_PairSplits, 0) << "on two cores";
            const Deki::Rect& recorded = f.stripRenderer.recorded;
            EXPECT_GT(recorded.Height(), 0);
            EXPECT_LT(recorded.Height(), kH / 2) << "the rows of the one that moved";
            EXPECT_EQ(recorded.Width() < kW / 2, partOfStrip) << "and its columns, where parts of rows are taken";
        }
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

// Unless asked, a frame redrawn in part stays on one core (a whole frame goes
// to two): the second core playing them back, frame after frame, made a
// panel's brightness flicker.
TEST(StripFeatures, FramesRedrawnInPartStayOnOneCoreUnlessAsked)
{
    QuadBlit::RegisterParallelRows(&PairOnThread, INT32_MAX);
    Fixture f(Deki::ColorFormat::RGB565, 8, /*redraw=*/true, /*scan=*/true, ScanOrder::RowsDown);
    f.display.partOfStrip = true;
    f.strips.SetRecordCostPixels(0);
    g_PairSplits = 0;
    f.Frame();
    EXPECT_GT(g_PairSplits, 0) << "the first frame, whole, on two cores";
    for (int i = 0; i < 6; ++i)
    {
        g_PairSplits = 0;
        f.mover->SetX(-1.5f + 0.31f * i);
        f.Frame();
        EXPECT_EQ(f.display.frame, f.WholeFrame()) << "frame " << i;
        EXPECT_EQ(g_PairSplits, 0) << "frame " << i << ": in part, on one core";
    }
    QuadBlit::RegisterParallelRows(nullptr, 0);
}

namespace
{

// A panel with cut corners as a shape draws one: a mask in one colour that
// says where its rows are solid.
class MaskPanel : public RendererComponent
{
public:
    static const Deki::ComponentTypeInfo kTypeInfo;
    MaskPanel() { SetTypeInfo(&kTypeInfo); }

    uint8_t colour[4] = { 30, 60, 120, 255 };
    bool saysSolid = true;

    void Make(int32_t newW, int32_t newH)
    {
        w = newW;
        h = newH;
        m_Mask.assign(static_cast<size_t>(w) * h, 0);
        m_Solid.assign(static_cast<size_t>(h) * 2, 0);
        for (int32_t y = 0; y < h; ++y)
        {
            const int32_t inset = std::max({ 0, 4 - y, 4 - (h - 1 - y) });
            for (int32_t x = inset; x < w - inset; ++x)
            {
                const bool edge = x == inset || x == w - inset - 1;
                m_Mask[static_cast<size_t>(y) * w + x] = edge ? 130 : 255;
            }
            m_Solid[y * 2] = static_cast<int16_t>(inset + 1);
            m_Solid[y * 2 + 1] = static_cast<int16_t>(w - inset - 1);
        }
        m_Revision = QuadBlit::NextRevision();
    }
    bool GetContentExtents(float& outW, float& outH) const override
    {
        outW = w / 16.0f;
        outH = h / 16.0f;
        return true;
    }
    bool GetContentVersion(uint32_t& outVersion) const override
    {
        outVersion = m_Revision;
        return true;
    }
    bool RenderContent(const Deki::Object*, QuadBlit::Source& outSource, float& outPivotX, float& outPivotY,
                       uint8_t& tr, uint8_t& tg, uint8_t& tb, uint8_t& ta) override
    {
        outSource = QuadBlit::MakeSource(m_Mask.data(), w, h, QuadBlit::PixelLayout::Alpha8(), false,
                                         saysSolid ? m_Solid.data() : nullptr);
        outSource.pixelsPerMeter = 16.0f;
        outSource.revision = m_Revision;
        outPivotX = outPivotY = 0.5f;
        tr = colour[0];
        tg = colour[1];
        tb = colour[2];
        ta = colour[3];
        return true;
    }

private:
    int32_t w = 0, h = 0;
    uint32_t m_Revision = 0;
    std::vector<uint8_t> m_Mask;
    std::vector<int16_t> m_Solid;
};
const Deki::ComponentTypeInfo MaskPanel::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<MaskPanel, RendererComponent>(/*declaresUpdate=*/false);

}  // namespace

// Rows of a list scrolling over a picture, each a panel that says where it is
// solid: what lies behind that is not drawn, nor cleared, and the display
// shows what drawing everything shows. Fading or growing, it hides nothing.
TEST(StripFeatures, ASolidPanelHidesWhatLiesBehindItAndNothingElse)
{
    for (Deki::ColorFormat fmt : kFormats)
    {
        for (bool part : { false, true })
        {
            Fixture f(fmt, 8, true, part);
            f.display.partOfStrip = part;
            auto* back = new Deki::Object("back");
            f.scene.AddObject(back);
            auto* picture = back->AddComponent<PictureSprite>();
            picture->w = 64;
            picture->h = 44;
            picture->Make(3);
            picture->sortingOrder = -5;
            std::vector<Deki::Object*> rows;
            for (int i = 0; i < 4; ++i)
            {
                auto* o = new Deki::Object("row");
                auto* panel = o->AddComponent<MaskPanel>();
                panel->Make(56, 12);
                panel->colour[0] = static_cast<uint8_t>(30 + 50 * i);
                panel->sortingOrder = -2;
                o->SetY(1.2f - 0.8f * static_cast<float>(i));
                f.scene.AddObject(o);
                rows.push_back(o);
            }
            for (int frame = 0; frame < 30; ++frame)
            {
                for (Deki::Object* o : rows)
                {
                    o->SetY(o->GetY() + (frame % 7 < 4 ? 1.0f : -2.0f) / 16.0f);
                }
                f.mover->SetX(-1.5f + 0.1f * static_cast<float>(frame));
                if (frame == 12)
                {
                    rows[1]->GetComponent<MaskPanel>()->colour[3] = 140;
                }
                if (frame == 18)
                {
                    rows[2]->SetScaleX(1.1f);
                }
                if (frame == 24)
                {
                    rows[0]->GetComponent<MaskPanel>()->Make(40, 20);
                }
                f.Frame();
                ASSERT_EQ(f.display.frame, f.WholeFrame()) << "frame " << frame << ", parts " << part;
            }
        }
    }
}

// A part of the frame wholly under a solid panel is not cleared first.
TEST(StripFeatures, APartUnderAPanelIsNotCleared)
{
    for (bool says : { true, false })
    {
        Fixture f(Deki::ColorFormat::RGB565, 8, true, true);
        f.display.partOfStrip = true;
        auto* o = new Deki::Object("panel");
        auto* panel = o->AddComponent<MaskPanel>();
        panel->saysSolid = says;
        panel->Make(64, 44);
        panel->sortingOrder = -2;
        f.scene.AddObject(o);
        f.Frame();
        f.mover->SetX(-1.0f);
        f.mover->SetY(-0.2f);
        f.Frame();
        f.stripRenderer.covers.clear();
        f.mover->SetX(-0.5f);
        f.Frame();
        ASSERT_FALSE(f.stripRenderer.covers.empty());
        EXPECT_EQ(f.stripRenderer.covers.back(), says);
        EXPECT_EQ(f.display.frame, f.WholeFrame());
    }
}
