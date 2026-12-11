// Golden-image gate for the scene renderer (Standard2DRenderer): sort order and
// stability, transparent containers, inactive subtrees, nested clips,
// ignoreClip, renderer and camera pixel snapping, camera pixels-per-meter,
// parent rotation and scale, off-screen culling, alpha blending, on every
// target format.
//
// GoldenBlitTests pins the rasterizer; this pins everything the renderer does
// around it. A performance change to the renderer must keep these hashes: a
// differing hash then is a bug, not a reason to re-pin. DEKI_GOLDEN_PRINT=1
// lists every case's hash so two builds can be compared case by case.

#include <gtest/gtest.h>

#include <deki/reflection/ComponentFactory.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include <deki/Engine.h>
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/ComponentInterfaceAdapters.h>
#include <deki/IClipProvider.h>
#include <deki/ISortableProvider.h>
#include "ScopedArtDensity.h"
#include "CameraComponent.h"
#include "RendererComponent.h"
#include "Standard2DRenderer.h"
#include "DirtyRegion.h"
#include "QuadBlit.h"
#include "PixelFormat.h"

// Tests name the package's types unqualified.
using namespace DekiRendering;

namespace
{

// ---------------------------------------------------------------- test components

// Solid-colour 4x4 sprite, optionally with per-pixel alpha (RGB565A8).
class TestRenderer : public RendererComponent
{
public:
    // Hand-written, not reflected: the class sets its own type info.
    static const Deki::ComponentTypeInfo kTypeInfo;
    TestRenderer() { SetTypeInfo(&kTypeInfo); }

    uint16_t colour = 0xF800;  // RGB565
    uint8_t alpha = 255;       // used when withAlpha
    bool withAlpha = false;
    float pivotX = 0.5f, pivotY = 0.5f;
    float sourcePpm = 16.0f;  // 4 px == 0.25 m at the default camera scale
    Deki::TextureFilter filter = Deki::TextureFilter::Point;

    mutable int extentCalls = 0;

    bool GetContentExtents(float& outW, float& outH) const override
    {
        ++extentCalls;
        outW = 4.0f / sourcePpm;
        outH = 4.0f / sourcePpm;
        return true;
    }

    // The pixels follow these fields only.
    bool GetContentVersion(uint32_t& outVersion) const override
    {
        outVersion = colour | (static_cast<uint32_t>(alpha) << 16) | (static_cast<uint32_t>(withAlpha) << 24);
        return true;
    }

    int contentCalls = 0;

    bool RenderContent(const Deki::Object*, QuadBlit::Source& outSource, float& outPivotX, float& outPivotY,
                       uint8_t& tr, uint8_t& tg, uint8_t& tb, uint8_t& ta) override
    {
        ++contentCalls;
        for (int i = 0; i < 16; ++i)
        {
            DekiPixel::Store565(&m_Pixels[i * 3], colour);  // as a loaded image is
            m_Pixels[i * 3 + 2] = alpha;
        }
        if (withAlpha)
        {
            outSource = QuadBlit::MakeSource(m_Pixels, 4, 4, QuadBlit::PixelLayout::RGB565A8(), false, nullptr);
        }
        else
        {
            for (int i = 0; i < 16; ++i)
            {
                DekiPixel::Store565(&m_Packed[i * 2], colour);
            }
            outSource = QuadBlit::MakeSource(m_Packed, 4, 4, QuadBlit::PixelLayout::RGB565(), false, nullptr);
        }
        outSource.pixelsPerMeter = sourcePpm;
        outSource.filter = filter;
        outPivotX = pivotX;
        outPivotY = pivotY;
        tr = tg = tb = ta = 255;
        return true;
    }

private:
    uint8_t m_Pixels[16 * 3] = {};
    uint8_t m_Packed[16 * 2] = {};
};
const Deki::ComponentTypeInfo TestRenderer::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<TestRenderer, RendererComponent>(/*declaresUpdate=*/false);

// A clip region that also sorts (like ClipComponent).
class TestClip : public Deki::Component, public Deki::IClipProvider, public Deki::ISortableProvider
{
public:
    // Hand-written, not reflected: the class sets its own type info.
    static const Deki::ComponentTypeInfo kTypeInfo;
    TestClip() { SetTypeInfo(&kTypeInfo); }
    float width = 1.0f, height = 1.0f;
    int32_t order = 0;
    float GetClipWidth() const override { return width; }
    float GetClipHeight() const override { return height; }
    int32_t GetSortingOrder() const override { return order; }
};
const Deki::ComponentTypeInfo TestClip::kTypeInfo = Deki::MakeHandWrittenTypeInfo<TestClip>(/*declaresUpdate=*/false);

// A sorting group without any drawing (like SortingGroupComponent).
class TestSortGroup : public Deki::Component, public Deki::ISortableProvider
{
public:
    // Hand-written, not reflected: the class sets its own type info.
    static const Deki::ComponentTypeInfo kTypeInfo;
    TestSortGroup() { SetTypeInfo(&kTypeInfo); }
    int32_t order = 0;
    int32_t GetSortingOrder() const override { return order; }
};
const Deki::ComponentTypeInfo TestSortGroup::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<TestSortGroup>(/*declaresUpdate=*/false);

void RegisterTestAdapters()
{
    static bool s_Done = false;
    if (s_Done)
    {
        return;
    }
    s_Done = true;
    Deki::ComponentInterfaceAdapters::Register(
        Deki::IClipProvider::kInterfaceID, ::Deki::TypeId<TestClip>(),
        [](Deki::Component* c) -> void* { return static_cast<Deki::IClipProvider*>(static_cast<TestClip*>(c)); });
    Deki::ComponentInterfaceAdapters::Register(
        Deki::ISortableProvider::kInterfaceID, ::Deki::TypeId<TestClip>(),
        [](Deki::Component* c) -> void* { return static_cast<Deki::ISortableProvider*>(static_cast<TestClip*>(c)); });
    Deki::ComponentInterfaceAdapters::Register(
        Deki::ISortableProvider::kInterfaceID, ::Deki::TypeId<TestSortGroup>(), [](Deki::Component* c) -> void*
        { return static_cast<Deki::ISortableProvider*>(static_cast<TestSortGroup*>(c)); });
}

// ---------------------------------------------------------------- scene helpers

struct SceneBuilder
{
    // A camera 3 m tall maps the 64 x 48 target at 16 px/m, the scale every
    // case below was pinned at.
    ScopedArtDensity art;
    Deki::Scene scene;
    CameraComponent* camera = nullptr;

    SceneBuilder()
    {
        auto* camObj = new Deki::Object("Camera");
        camera = camObj->AddComponent<CameraComponent>();
        camera->orthoHeight = 3.0f;
        scene.AddObject(camObj);
    }

    Deki::Object* Object(const char* name, float x, float y, Deki::Object* parent = nullptr)
    {
        auto* o = new Deki::Object(name);
        o->SetX(x);
        o->SetY(y);
        if (parent)
        {
            parent->AddChild(o);
        }
        else
        {
            scene.AddObject(o);
        }
        return o;
    }

    TestRenderer* Sprite(const char* name, float x, float y, uint16_t colour, int order, Deki::Object* parent = nullptr)
    {
        auto* o = Object(name, x, y, parent);
        auto* r = o->AddComponent<TestRenderer>();
        r->colour = colour;
        r->sortingOrder = order;
        return r;
    }
};

uint64_t Fnv(const std::vector<uint8_t>& bytes, uint64_t h)
{
    for (uint8_t c : bytes)
    {
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

int TargetBpp(Deki::ColorFormat f)
{
    switch (f)
    {
        case Deki::ColorFormat::RGB565: return 2;
        case Deki::ColorFormat::RGB888: return 3;
        case Deki::ColorFormat::ARGB8888: return 4;
        case Deki::ColorFormat::RGB565A8: return 3;
    }
    return 0;
}

constexpr int kW = 64, kH = 48;

struct Case
{
    const char* name;
    std::function<void(SceneBuilder&)> build;
};

// Camera at the origin showing 3 m top to bottom: 16 px/m on the 64 x 48
// target, screen centre is world (0, 0).
const Case kCases[] = {
    { "sort order",
      [](SceneBuilder& b)
      {
          b.Sprite("back", 0.0f, 0.0f, 0xF800, 10);  // red, drawn last despite insertion order
          b.Sprite("front", 0.05f, 0.05f, 0x07E0, 0);
          b.Sprite("mid", -0.05f, -0.05f, 0x001F, 5);
      } },
    { "sort stability",
      [](SceneBuilder& b)
      {
          b.Sprite("a", 0.0f, 0.0f, 0xF800, 3);
          b.Sprite("b", 0.05f, 0.0f, 0x07E0, 3);
          b.Sprite("c", 0.10f, 0.0f, 0x001F, 3);
      } },
    { "transparent container",
      [](SceneBuilder& b)
      {
          auto* group = b.Object("group", 0.5f, 0.0f);
          b.Sprite("child1", 0.0f, 0.0f, 0xFFE0, 2, group);
          b.Sprite("child2", 0.1f, 0.0f, 0x07FF, 1, group);
          b.Sprite("root", 0.55f, 0.0f, 0xF81F, 0);
      } },
    { "sort group",
      [](SceneBuilder& b)
      {
          auto* g = b.Object("g", -0.5f, 0.0f);
          g->AddComponent<TestSortGroup>()->order = -1;
          b.Sprite("in group", 0.0f, 0.0f, 0xF800, 50, g);
          b.Sprite("root", -0.45f, 0.0f, 0x07E0, 0);
      } },
    { "inactive subtree",
      [](SceneBuilder& b)
      {
          auto* off = b.Object("off", 0.0f, 0.0f);
          off->SetActive(false);
          b.Sprite("hidden", 0.0f, 0.0f, 0xF800, 0, off);
          b.Sprite("shown", 0.3f, 0.0f, 0x07E0, 0);
      } },
    { "nested clips depth 3",
      [](SceneBuilder& b)
      {
          Deki::Object* parent = nullptr;
          for (int i = 0; i < 3; ++i)
          {
              auto* c = b.Object("clip", i == 0 ? 0.0f : 0.05f, 0.0f, parent);
              auto* clip = c->AddComponent<TestClip>();
              clip->width = 0.5f - 0.1f * i;
              clip->height = 0.4f - 0.05f * i;
              parent = c;
          }
          auto* big = b.Sprite("big", 0.0f, 0.0f, 0xF800, 0, parent);
          big->sourcePpm = 4.0f;  // 4 px == 1 m: larger than every clip
      } },
    { "nested clips depth 40",
      [](SceneBuilder& b)
      {
          Deki::Object* parent = nullptr;
          for (int i = 0; i < 40; ++i)
          {
              auto* c = b.Object("clip", 0.0f, 0.0f, parent);
              auto* clip = c->AddComponent<TestClip>();
              clip->width = 2.0f - 0.03f * i;
              clip->height = 1.5f - 0.02f * i;
              parent = c;
          }
          auto* big = b.Sprite("big", 0.0f, 0.0f, 0x07E0, 0, parent);
          big->sourcePpm = 2.0f;
      } },
    { "ignoreClip",
      [](SceneBuilder& b)
      {
          auto* c = b.Object("clip", 0.0f, 0.0f);
          auto* clip = c->AddComponent<TestClip>();
          clip->width = 0.2f;
          clip->height = 0.2f;
          auto* big = b.Sprite("big", 0.0f, 0.0f, 0x001F, 0, c);
          big->sourcePpm = 4.0f;
          big->ignoreClip = true;
      } },
    { "camera pixelSnap off",
      [](SceneBuilder& b)
      {
          // 0.48 px
          b.Sprite("s", 0.03f, 0.03f, 0xF800, 0);
          b.camera->pixelSnap = false;
      } },
    { "camera pixelSnap on",
      [](SceneBuilder& b)
      {
          b.Sprite("s", 0.03f, 0.03f, 0xF800, 0);
          b.camera->pixelSnap = true;
      } },
    { "camera off the pixel grid",
      [](SceneBuilder& b)
      {
          b.camera->GetOwner()->SetX(0.04f);
          b.camera->GetOwner()->SetY(-0.02f);
          b.Sprite("s", 0.0f, 0.0f, 0x07E0, 0);
          // so where the camera sits is what differs
          b.camera->pixelSnap = false;
      } },
    { "pixel perfect snaps the camera",
      [](SceneBuilder& b)
      {
          // Pixel Perfect at 1x snaps the camera to whole pixels, giving the
          // same pixels as a plain camera pixel snap.
          b.camera->pixelPerfect = true;
          b.camera->GetOwner()->SetX(0.04f);
          b.camera->GetOwner()->SetY(-0.02f);
          b.Sprite("s", 0.0f, 0.0f, 0x07E0, 0);
          // so where the camera sits is what differs
          b.camera->pixelSnap = false;
      } },
    { "camera 2 m tall (24 px/m)",
      [](SceneBuilder& b)
      {
          b.camera->orthoHeight = 2.0f;
          b.Sprite("s", 0.2f, 0.1f, 0xFFE0, 0);
      } },
    { "parent rotation and scale",
      [](SceneBuilder& b)
      {
          auto* p = b.Object("p", 0.1f, 0.0f);
          p->SetRotation(0.7f);
          p->SetScale(1.5f, 0.75f);
          b.Sprite("child", 0.3f, 0.1f, 0xF81F, 0, p);
          auto* p2 = b.Object("p2", -0.5f, -0.3f);
          p2->SetScale(3.0f, 3.0f);
          b.Sprite("child2", 0.0f, 0.0f, 0x07FF, 0, p2);
      } },
    { "off-screen culled",
      [](SceneBuilder& b)
      {
          b.Sprite("far", 100.0f, 0.0f, 0xF800, 0);
          b.Sprite("near", 0.0f, 0.0f, 0x07E0, 0);
      } },
    { "alpha blend",
      [](SceneBuilder& b)
      {
          b.Sprite("under", 0.0f, 0.0f, 0xF800, 0);
          auto* over = b.Sprite("over", 0.06f, 0.06f, 0x001F, 1);
          over->withAlpha = true;
          over->alpha = 128;
          auto* edge = b.Sprite("edge", -1.95f, 1.45f, 0x07E0, 2);  // partly off the corner
          edge->withAlpha = true;
          edge->alpha = 200;
      } },
};

const Deki::ColorFormat kDstFmts[] = { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888,
                                       Deki::ColorFormat::ARGB8888, Deki::ColorFormat::RGB565A8 };

uint64_t RunTarget(Deki::ColorFormat fmt, bool print)
{
    RegisterTestAdapters();
    uint64_t hash = 0xcbf29ce484222325ULL;
    const int bpp = TargetBpp(fmt);
    for (const Case& c : kCases)
    {
        SceneBuilder b;
        c.build(b);
        std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * bpp, 0);
        Standard2DRenderer renderer;
        RenderContext ctx{ b.camera, target.data(), kW, kH, fmt };
        renderer.Render(&b.scene, ctx);
        QuadBlit::ClearClipStack();
        // Hashed in the file's byte order, so a big-endian build matches the
        // same hashes.
        if (fmt == Deki::ColorFormat::RGB565 || fmt == Deki::ColorFormat::RGB565A8)
        {
            DekiPixel::FileToMemory565(target.data(), static_cast<size_t>(kW) * kH, bpp);
        }
        const uint64_t caseHash = Fnv(target, 0xcbf29ce484222325ULL);
        hash = (hash ^ caseHash) * 0x100000001b3ULL;
        if (print)
        {
            std::printf("  %-28s %016llx\n", c.name, static_cast<unsigned long long>(caseHash));
        }
    }
    return hash;
}

// 0 means "not captured yet": the test prints the actual value and fails.
struct Expected
{
    Deki::ColorFormat fmt;
    const char* name;
    uint64_t hash;
};
const Expected kExpected[] = {
    { Deki::ColorFormat::RGB565, "RGB565", 0x6c5dd0c706494910ULL },
    { Deki::ColorFormat::RGB888, "RGB888", 0x570e717ce44f36abULL },
    { Deki::ColorFormat::ARGB8888, "ARGB8888", 0xac9a9ddd2f97809cULL },
    { Deki::ColorFormat::RGB565A8, "RGB565A8", 0x55494efe5c70be5fULL },
};

}  // namespace

class RendererGoldenTest : public ::testing::TestWithParam<int>
{
};

TEST_P(RendererGoldenTest, TargetFormatMatchesGolden)
{
    const Expected& e = kExpected[GetParam()];
    const uint64_t actual = RunTarget(e.fmt, std::getenv("DEKI_GOLDEN_PRINT") != nullptr);
    std::printf("RENDERER GOLDEN %s = 0x%016llxULL\n", e.name, static_cast<unsigned long long>(actual));
    if (actual != e.hash)
    {
        std::printf("Per-case hashes for %s:\n", e.name);
        RunTarget(e.fmt, true);
    }
    EXPECT_EQ(actual, e.hash) << "Standard2DRenderer output changed for target " << e.name
                              << ". If intended, update kExpected and say so in the commit.";
}

INSTANTIATE_TEST_SUITE_P(Formats, RendererGoldenTest, ::testing::Values(0, 1, 2, 3));

// The renderer must not leave clip state behind, whatever the nesting depth.
TEST(RendererGoldenTest, ClipStackBalancedAfterDeepNesting)
{
    RegisterTestAdapters();
    SceneBuilder b;
    kCases[6].build(b);  // nested clips depth 40
    std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * 2, 0);
    Standard2DRenderer renderer;
    RenderContext ctx{ b.camera, target.data(), kW, kH, Deki::ColorFormat::RGB565 };
    renderer.Render(&b.scene, ctx);
    EXPECT_EQ(QuadBlit::GetClipStackDepth(), 0);
}

// A clip and a renderer on one object must render like the clip on a parent
// with the renderer on a child at the same world position: the clip is pushed
// before the object's own content is drawn (one component walk finds both).
TEST(RendererGoldenTest, ClipAndRendererOnOneObjectMatchesParentChildForm)
{
    RegisterTestAdapters();
    auto render = [](bool sameObject)
    {
        SceneBuilder b;
        Deki::Object* holder = b.Object("holder", 0.1f, -0.05f);
        auto* clip = holder->AddComponent<TestClip>();
        clip->width = 0.15f;
        clip->height = 0.15f;
        TestRenderer* r =
            sameObject ? holder->AddComponent<TestRenderer>() : b.Sprite("child", 0.0f, 0.0f, 0x001F, 0, holder);
        r->colour = 0x001F;
        r->sourcePpm = 4.0f;  // 1 m square: far larger than the clip
        std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * 2, 0);
        Standard2DRenderer renderer;
        RenderContext ctx{ b.camera, target.data(), kW, kH, Deki::ColorFormat::RGB565 };
        renderer.Render(&b.scene, ctx);
        QuadBlit::ClearClipStack();
        return target;
    };
    const std::vector<uint8_t> same = render(true);
    const std::vector<uint8_t> split = render(false);
    EXPECT_EQ(same, split);
    // ... and the clip really applied: the far corner stays background.
    EXPECT_EQ(same[0], 0u);
    EXPECT_EQ(same[1], 0u);
    // ... while the centre is blue.
    const size_t centre = (static_cast<size_t>(kH / 2) * kW + kW / 2 + 1) * 2;
    EXPECT_EQ(DekiPixel::Load565(&same[centre]), 0x001F);
}

// A component type that gains an IClipProvider adapter after the renderer has
// classified it (a package loading later) must clip from the next frame on:
// the per-type cache is cleared when the adapter registry changes.
class TestLateClip : public Deki::Component, public Deki::IClipProvider
{
public:
    // Hand-written, not reflected: the class sets its own type info.
    static const Deki::ComponentTypeInfo kTypeInfo;
    TestLateClip() { SetTypeInfo(&kTypeInfo); }
    float GetClipWidth() const override { return 0.15f; }
    float GetClipHeight() const override { return 0.15f; }
};
const Deki::ComponentTypeInfo TestLateClip::kTypeInfo =
    Deki::MakeHandWrittenTypeInfo<TestLateClip>(/*declaresUpdate=*/false);

TEST(RendererGoldenTest, AdapterRegisteredAfterFirstFrameTakesEffect)
{
    RegisterTestAdapters();
    SceneBuilder b;
    Deki::Object* holder = b.Object("holder", 0.0f, 0.0f);
    holder->AddComponent<TestLateClip>();
    // Like ClipComponent, a real clip is also sortable so the renderer claims
    // it. An unclaimed container's clip is never pushed, since its children
    // are sorted at its parent's level.
    holder->AddComponent<TestSortGroup>();
    auto* big = b.Sprite("big", 0.0f, 0.0f, 0xF800, 0, holder);
    big->sourcePpm = 4.0f;

    Standard2DRenderer renderer;
    std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * 2, 0);
    RenderContext ctx{ b.camera, target.data(), kW, kH, Deki::ColorFormat::RGB565 };
    renderer.Render(&b.scene, ctx);
    QuadBlit::ClearClipStack();
    // 6 px from the centre: inside the 16 px sprite, outside the 2.4 px clip.
    const size_t corner = (static_cast<size_t>(kH / 2 - 6) * kW + kW / 2 - 6) * 2;
    EXPECT_EQ(DekiPixel::Load565(&target[corner]), 0xF800) << "no adapter yet: unclipped";

    Deki::ComponentInterfaceAdapters::Register(
        Deki::IClipProvider::kInterfaceID, ::Deki::TypeId<TestLateClip>(),
        [](Deki::Component* c) -> void* { return static_cast<Deki::IClipProvider*>(static_cast<TestLateClip*>(c)); });
    std::fill(target.begin(), target.end(), 0);
    renderer.Render(&b.scene, ctx);
    EXPECT_EQ(QuadBlit::GetClipStackDepth(), 0);
    EXPECT_EQ(DekiPixel::Load565(&target[corner]), 0x0000) << "adapter registered: clipped";
    const size_t centre = (static_cast<size_t>(kH / 2) * kW + kW / 2) * 2;
    EXPECT_EQ(DekiPixel::Load565(&target[centre]), 0xF800);
}

// FindChanges' walk, then the frame drawn by replaying it, gives every case's
// pixels exactly; and a second look, with nothing changed, finds nothing.
TEST(RendererGoldenTest, AFrameDrawnFromFindChangesIsPixelIdentical)
{
    RegisterTestAdapters();
    for (const Case& c : kCases)
    {
        SceneBuilder b;
        c.build(b);
        std::vector<uint8_t> plain(static_cast<size_t>(kW) * kH * 2, 0);
        std::vector<uint8_t> replayed(static_cast<size_t>(kW) * kH * 2, 0);

        Standard2DRenderer r1;
        RenderContext c1{ b.camera, plain.data(), kW, kH, Deki::ColorFormat::RGB565 };
        r1.Render(&b.scene, c1);
        QuadBlit::ClearClipStack();

        Standard2DRenderer r2;
        RenderContext c2{ b.camera, replayed.data(), kW, kH, Deki::ColorFormat::RGB565 };
        c2.contentFrame = 1;
        DirtyRegion changed;
        ASSERT_TRUE(r2.FindChanges(&b.scene, c2, changed)) << c.name;
        EXPECT_TRUE(changed.IsFull()) << c.name << ": the first look compares with nothing";
        r2.Render(&b.scene, c2);
        QuadBlit::ClearClipStack();
        EXPECT_EQ(plain, replayed) << c.name;

        c2.contentFrame = 2;
        ASSERT_TRUE(r2.FindChanges(&b.scene, c2, changed)) << c.name;
        EXPECT_TRUE(changed.IsEmpty()) << c.name << ": nothing moved";
    }
}

// A picture with Pixel Snap off is drawn where it is between pixels: moved by
// part of a pixel it is drawn differently, and found changed. Turned, or not
// turned and filtered. With Pixel Snap on it stays on its whole pixel, and so
// does one not turned that is read by its nearest pixel.
TEST(RendererGoldenTest, APictureWithPixelSnapOffIsDrawnBetweenPixels)
{
    RegisterTestAdapters();
    struct Way
    {
        bool snap, turned, filtered, stays;
    };
    for (const Way way : { Way{ false, true, false, false }, Way{ true, true, false, true },
                           Way{ false, false, true, false }, Way{ true, false, true, true },
                           Way{ false, false, false, true } })
    {
        const bool snap = way.stays;
        SceneBuilder b;
        b.camera->pixelSnap = way.snap;
        TestRenderer* s = b.Sprite("s", 0.1f / 16.0f, 0.1f / 16.0f, 0xF800, 0);
        s->filter = way.filtered ? Deki::TextureFilter::Bilinear : Deki::TextureFilter::Point;
        s->GetOwner()->SetRotation(way.turned ? 0.5f : 0.0f);
        s->GetOwner()->SetScale(3.0f, 3.0f);

        Standard2DRenderer r;
        std::vector<uint8_t> first(static_cast<size_t>(kW) * kH * 2, 0), second(first);
        RenderContext c{ b.camera, first.data(), kW, kH, Deki::ColorFormat::RGB565 };
        c.contentFrame = 1;
        DirtyRegion changed;
        ASSERT_TRUE(r.FindChanges(&b.scene, c, changed));
        r.Render(&b.scene, c);
        QuadBlit::ClearClipStack();

        // A third of a pixel on, on the same whole pixel either way.
        s->GetOwner()->SetX(0.4f / 16.0f);
        c.buffer = second.data();
        c.contentFrame = 2;
        ASSERT_TRUE(r.FindChanges(&b.scene, c, changed));
        EXPECT_EQ(changed.IsEmpty(), snap) << "snap " << way.snap << " turned " << way.turned << " filtered " << way.filtered;
        Standard2DRenderer whole;
        RenderContext c2{ b.camera, second.data(), kW, kH, Deki::ColorFormat::RGB565 };
        whole.Render(&b.scene, c2);
        QuadBlit::ClearClipStack();
        EXPECT_EQ(first == second, snap) << "snap " << way.snap << " turned " << way.turned << " filtered " << way.filtered;
    }
}

namespace
{
// Renders a case strip by strip, `rows` rows at a time, into one whole-frame
// buffer, as DekiRenderSystem does with bandRows set.
std::vector<uint8_t> RenderInStrips(SceneBuilder& b, Deki::ColorFormat fmt, int rows, uint32_t frame,
                                    Standard2DRenderer& renderer)
{
    const size_t pitch = static_cast<size_t>(kW) * TargetBpp(fmt);
    std::vector<uint8_t> whole(pitch * kH, 0);
    for (int top = 0; top < kH; top += rows)
    {
        const int n = std::min(rows, kH - top);
        std::vector<uint8_t> strip(pitch * n, 0);
        RenderContext ctx{ b.camera, strip.data(), kW, n, fmt };
        ctx.viewTop = top;
        ctx.viewHeight = kH;
        ctx.contentFrame = frame;
        renderer.Render(&b.scene, ctx);
        EXPECT_EQ(QuadBlit::GetClipStackDepth(), 0);
        QuadBlit::ClearClipStack();
        std::copy(strip.begin(), strip.end(), whole.begin() + static_cast<std::ptrdiff_t>(pitch * top));
    }
    return whole;
}

// Renders a case in strips of `cols` columns, the last first when `reverse`,
// into one whole-frame buffer, as DekiRenderSystem does for a panel shown
// turned.
std::vector<uint8_t> RenderInColumnStrips(SceneBuilder& b, Deki::ColorFormat fmt, int cols, bool reverse,
                                          uint32_t frame, Standard2DRenderer& renderer)
{
    const size_t bpp = TargetBpp(fmt);
    const size_t pitch = static_cast<size_t>(kW) * bpp;
    std::vector<uint8_t> whole(pitch * kH, 0);
    const int strips = (kW + cols - 1) / cols;
    for (int i = 0; i < strips; ++i)
    {
        const int left = (reverse ? strips - 1 - i : i) * cols;
        const int n = std::min(cols, kW - left);
        std::vector<uint8_t> strip(static_cast<size_t>(n) * kH * bpp, 0);
        RenderContext ctx{ b.camera, strip.data(), n, kH, fmt };
        ctx.viewLeft = left;
        ctx.viewWidth = kW;
        ctx.viewHeight = kH;
        ctx.contentFrame = frame;
        renderer.Render(&b.scene, ctx);
        EXPECT_EQ(QuadBlit::GetClipStackDepth(), 0);
        QuadBlit::ClearClipStack();
        for (int y = 0; y < kH; ++y)
        {
            std::copy(strip.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(y) * n * bpp),
                      strip.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(y + 1) * n * bpp),
                      whole.begin() + static_cast<std::ptrdiff_t>(y * pitch + left * bpp));
        }
    }
    return whole;
}
}  // namespace

// Drawn in strips of columns (a panel shown turned), every case on every
// target gives the whole frame's pixels too, in either order. Widths are
// whole eights, as DekiRenderSystem makes them, so the ordered dither's tile
// starts where the whole frame's does.
TEST(RendererGoldenTest, ColumnStripsArePixelIdenticalToWholeFrames)
{
    RegisterTestAdapters();
    for (Deki::ColorFormat fmt : kDstFmts)
    {
        for (const Case& c : kCases)
        {
            for (int cols : { 8, 16, 24, 40 })
            {
                for (bool reverse : { false, true })
                {
                    SceneBuilder b;
                    c.build(b);
                    std::vector<uint8_t> plain(static_cast<size_t>(kW) * kH * TargetBpp(fmt), 0);
                    Standard2DRenderer whole;
                    RenderContext ctx{ b.camera, plain.data(), kW, kH, fmt };
                    whole.Render(&b.scene, ctx);
                    QuadBlit::ClearClipStack();

                    Standard2DRenderer strips;
                    EXPECT_EQ(RenderInColumnStrips(b, fmt, cols, reverse, 1, strips), plain)
                        << c.name << ", strips of " << cols << " columns" << (reverse ? ", right to left" : "")
                        << ", format " << static_cast<int>(fmt);
                }
            }
        }
    }
}

// Drawn strip by strip, every case on every target gives the pixels of the
// whole frame drawn at once, whatever the strip height: sprites across strip
// edges, clips, snapping and culling all land on the same pixels.
TEST(RendererGoldenTest, StripsArePixelIdenticalToWholeFrames)
{
    RegisterTestAdapters();
    for (Deki::ColorFormat fmt : kDstFmts)
    {
        for (const Case& c : kCases)
        {
            for (int rows : { 1, 2, 5, 16, 47 })
            {
                SceneBuilder b;
                c.build(b);
                std::vector<uint8_t> plain(static_cast<size_t>(kW) * kH * TargetBpp(fmt), 0);
                Standard2DRenderer whole;
                RenderContext ctx{ b.camera, plain.data(), kW, kH, fmt };
                whole.Render(&b.scene, ctx);
                QuadBlit::ClearClipStack();

                Standard2DRenderer strips;
                EXPECT_EQ(RenderInStrips(b, fmt, rows, 1, strips), plain)
                    << c.name << ", strips of " << rows << " rows, format " << static_cast<int>(fmt);
            }
        }
    }
}

// An object across several strips produces its content once per frame, and
// again on the next frame.
TEST(RendererGoldenTest, StripsProduceContentOncePerFrame)
{
    RegisterTestAdapters();
    SceneBuilder b;
    TestRenderer* big = b.Sprite("big", 0.0f, 0.0f, 0xF800, 0);
    big->sourcePpm = 2.0f;  // 2 m square: 32 px, across every 8-row strip but the edges
    Standard2DRenderer renderer;

    RenderInStrips(b, Deki::ColorFormat::RGB565, 8, 1, renderer);
    EXPECT_EQ(big->contentCalls, 1);
    RenderInStrips(b, Deki::ColorFormat::RGB565, 8, 2, renderer);
    EXPECT_EQ(big->contentCalls, 2);

    // A whole frame (contentFrame 0) never reuses content.
    std::vector<uint8_t> target(static_cast<size_t>(kW) * kH * 2, 0);
    RenderContext ctx{ b.camera, target.data(), kW, kH, Deki::ColorFormat::RGB565 };
    renderer.Render(&b.scene, ctx);
    renderer.Render(&b.scene, ctx);
    EXPECT_EQ(big->contentCalls, 4);
}

// A frame drawn in strips is walked once: the first strip records the order
// and each object's whole-view geometry, and the other strips replay them. An
// object's extents are asked for once per frame, not once per strip, and a
// child added between frames is drawn from the next frame on.
TEST(RendererGoldenTest, StripsWalkTheSceneOncePerFrame)
{
    RegisterTestAdapters();
    SceneBuilder b;
    TestRenderer* parentSprite = b.Sprite("parent", 0.0f, 0.0f, 0xF800, 0);
    Standard2DRenderer renderer;

    RenderInStrips(b, Deki::ColorFormat::RGB565, 8, 1, renderer);  // 6 strips
    EXPECT_EQ(parentSprite->extentCalls, 1);
    RenderInStrips(b, Deki::ColorFormat::RGB565, 8, 2, renderer);
    EXPECT_EQ(parentSprite->extentCalls, 2);

    // The scene changes between frames: the next frame walks it again.
    TestRenderer* child = b.Sprite("child", 0.4f, 0.3f, 0x001F, 1, parentSprite->GetOwner());
    const std::vector<uint8_t> strips = RenderInStrips(b, Deki::ColorFormat::RGB565, 8, 3, renderer);
    EXPECT_EQ(child->extentCalls, 1);

    std::vector<uint8_t> whole(static_cast<size_t>(kW) * kH * 2, 0);
    Standard2DRenderer reference;
    RenderContext ctx{ b.camera, whole.data(), kW, kH, Deki::ColorFormat::RGB565 };
    reference.Render(&b.scene, ctx);
    QuadBlit::ClearClipStack();
    EXPECT_EQ(strips, whole);
}
