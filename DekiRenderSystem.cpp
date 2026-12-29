#include "DekiRenderSystem.h"
#include "FrameDebug.h"
#include "RenderProfiler.h"
#include "DekiRenderer.h"
#include "PixelFormat.h"
#include "QuadBlit.h"
#include <deki/Engine.h>
#include <deki/LogSystem.h>
#include <deki/SceneSystem.h>
#include <deki/providers/Memory.h>
#include <deki/providers/IDisplay.h>
#include "CameraComponent.h"
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/ScreenAnchor.h>
#ifdef DEKI_EDITOR
#include "editor/StripKeeper.h"
#endif
#include "RenderingProjectSettings.h"
#include <deki/ProjectSettings.h>
#include <deki/reflection/SettingsRegistry.h>
#include <deki/profiling/Profiler.h>

#include <algorithm>
#include <cstdio>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace DekiRendering
{

namespace
{
// Screenshot requests, counted: each render system takes those it has not
// seen yet (DekiRenderSystem::RequestFrameCapture).
std::atomic<uint32_t> s_CaptureRequests{ 0 };

// Writes one pixel of `format` at p and returns its size in bytes.
inline size_t WritePixel(uint8_t* p, Deki::ColorFormat format, uint8_t r, uint8_t g, uint8_t b)
{
    switch (format)
    {
        case Deki::ColorFormat::RGB565: DekiPixel::Store565(p, DekiPixel::PackRGB565(r, g, b)); return 2;
        case Deki::ColorFormat::RGB888:
            p[0] = r;
            p[1] = g;
            p[2] = b;
            return 3;
        case Deki::ColorFormat::ARGB8888:
        {
            const uint32_t v = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
            memcpy(p, &v, 4);
            return 4;
        }
        case Deki::ColorFormat::RGB565A8:
            DekiPixel::Store565(p, DekiPixel::PackRGB565(r, g, b));
            p[2] = 0xFF;  // opaque
            return 3;
    }
    return 0;
}

// Fills [x, x+w) x [y, y+h) of a buffer of bufW x bufH pixels, clipped,
// with `pixel`, one pixel of `format`.
void FillRect(uint8_t* buffer, int32_t bufW, int32_t bufH, Deki::ColorFormat format, int32_t x, int32_t y, int32_t w,
              int32_t h, const uint8_t* pixel)
{
    int32_t x0 = std::max<int32_t>(x, 0), y0 = std::max<int32_t>(y, 0);
    int32_t x1 = std::min<int32_t>(x + w, bufW), y1 = std::min<int32_t>(y + h, bufH);
    if (x1 <= x0 || y1 <= y0)
    {
        return;
    }

    const size_t bpp = static_cast<size_t>(DekiRenderSystem::GetBytesPerPixelOf(format));
    const size_t pitch = static_cast<size_t>(bufW) * bpp;
    const size_t span = static_cast<size_t>(x1 - x0) * bpp;
    uint8_t* row0 = buffer + static_cast<size_t>(y0) * pitch + static_cast<size_t>(x0) * bpp;

    // Write one pixel, double it across the first row, then copy the row down:
    // all memcpy, no per-pixel loop.
    memcpy(row0, pixel, bpp);
    for (size_t written = bpp; written < span; written *= 2)
    {
        memcpy(row0 + written, row0, std::min(written, span - written));
    }
    for (int32_t yy = y0 + 1; yy < y1; ++yy)
    {
        memcpy(row0 + static_cast<size_t>(yy - y0) * pitch, row0, span);
    }
}

void FillRect(uint8_t* buffer, int32_t bufW, int32_t bufH, Deki::ColorFormat format, int32_t x, int32_t y, int32_t w,
              int32_t h, uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t pixel[4];
    WritePixel(pixel, format, r, g, b);
    FillRect(buffer, bufW, bufH, format, x, y, w, h, pixel);
}
}  // namespace

DekiRenderSystem::DekiRenderSystem()
    : m_RenderBuffer(nullptr),
      m_ScreenWidth(0),
      m_ScreenHeight(0),
      m_ColorFormat(Deki::ColorFormat::RGB565),
      m_CaptureSeen(s_CaptureRequests.load())
{
}

DekiRenderSystem::~DekiRenderSystem()
{
    if (m_RenderBuffer && m_OwnsBuffer)
    {
        Deki::Memory::Free(m_RenderBuffer);
    }
    m_RenderBuffer = nullptr;
    FreeBand();
}

namespace
{
bool IsColumns(ScanOrder order)
{
    return order == ScanOrder::ColumnsRight || order == ScanOrder::ColumnsLeft;
}

bool IsReversed(ScanOrder order)
{
    return order == ScanOrder::RowsUp || order == ScanOrder::ColumnsLeft;
}

// The display frames go to: the engine's, but for an editor asked to draw in
// strips.
Deki::IDisplay* CurrentDisplay()
{
#ifdef DEKI_EDITOR
    if (StripKeeper* const keeper = StripKeeper::Current())
    {
        return keeper;
    }
#endif
    return Deki::Engine::GetInstance().GetDisplay();
}

// The scan order strips are cut along now: the current display's, or rows
// from the top when it offers none.
IScanOrderedDisplay* CurrentScanDisplay()
{
    return FindScanOrderedDisplay(CurrentDisplay());
}

// Copies a w x h rectangle of pixels between buffers of different pitches.
void CopyPixels(uint8_t* dst, size_t dstPitch, const uint8_t* src, size_t srcPitch, size_t rowBytes, int32_t rows)
{
    if (dstPitch == rowBytes && srcPitch == rowBytes)
    {
        memcpy(dst, src, rowBytes * static_cast<size_t>(rows));
        return;
    }
    for (int32_t y = 0; y < rows; ++y)
    {
        memcpy(dst + static_cast<size_t>(y) * dstPitch, src + static_cast<size_t>(y) * srcPitch, rowBytes);
    }
}
}  // namespace

namespace
{
char s_FrameModeNote[160] = "whole frames";
int32_t s_FrameModeRows = 0;
}  // namespace

DekiRenderSystem::FrameChoice DekiRenderSystem::ChooseFrameMode(FrameMode mode, int32_t rows, size_t frameBytes,
                                                                size_t freeInternal, bool displayTakesPartialFrames)
{
    rows = rows > 0 ? rows : 40;
    switch (mode)
    {
        case FrameMode::WholeFrames: return { 0, FrameChoice::Why::Chosen };
        case FrameMode::Strips: return { rows, FrameChoice::Why::Chosen };
        case FrameMode::Auto: break;
    }
    if (!displayTakesPartialFrames)
    {
        return { 0, FrameChoice::Why::WholeDisplay };
    }
    if (frameBytes + kInternalHeadroom <= freeInternal)
    {
        return { 0, FrameChoice::Why::Fits };
    }
    return { rows, FrameChoice::Why::DoesNotFit };
}

void DekiRenderSystem::NoteFrameChoice(const FrameChoice& choice, size_t frameBytes, size_t freeInternal)
{
    const unsigned frameKb = static_cast<unsigned>((frameBytes + 1023) / 1024);
    const unsigned freeKb = static_cast<unsigned>(freeInternal / 1024);
    char mode[32];
    if (choice.rows > 0)
    {
        std::snprintf(mode, sizeof(mode), "strips of %d rows", static_cast<int>(choice.rows));
    }
    else
    {
        std::snprintf(mode, sizeof(mode), "whole frames");
    }
    switch (choice.why)
    {
        case FrameChoice::Why::Chosen:
            std::snprintf(s_FrameModeNote, sizeof(s_FrameModeNote), "%s: chosen in the project's Rendering settings",
                          mode);
            break;
        case FrameChoice::Why::Fits:
            std::snprintf(s_FrameModeNote, sizeof(s_FrameModeNote),
                          "%s: the %u KB framebuffer fits in internal RAM (%u KB free)", mode, frameKb, freeKb);
            break;
        case FrameChoice::Why::DoesNotFit:
            std::snprintf(
                s_FrameModeNote, sizeof(s_FrameModeNote),
                "%s: the %u KB framebuffer does not fit in internal RAM (%u KB free, %u KB kept for the game)", mode,
                frameKb, freeKb, static_cast<unsigned>(kInternalHeadroom / 1024));
            break;
        case FrameChoice::Why::WholeDisplay:
            std::snprintf(s_FrameModeNote, sizeof(s_FrameModeNote), "%s: the display takes only whole frames", mode);
            break;
        case FrameChoice::Why::Editor:
            std::snprintf(s_FrameModeNote, sizeof(s_FrameModeNote), "%s: the editor always draws whole frames", mode);
            break;
    }
    s_FrameModeRows = choice.rows;
    if (choice.why != FrameChoice::Why::Editor)
    {
        DEKI_LOG_INFO("[Rendering] %s", s_FrameModeNote);
    }
}

const char* DekiRenderSystem::LastFrameModeNote()
{
    return s_FrameModeNote;
}

int32_t DekiRenderSystem::LastFrameModeRows()
{
    return s_FrameModeRows;
}

bool DekiRenderSystem::Setup(int32_t width, int32_t height, Deki::ColorFormat format)
{
    // Project-wide rendering settings. In the editor the registry holds the
    // loaded instance; on device there is no registry, so the values come
    // straight from project_data.bin.
    m_RedrawChanges = false;
    int32_t bandRows = 40;
    FrameMode frameMode = FrameMode::Auto;
    if (auto* rs = Deki::SettingsRegistry::Instance().Get<RenderingProjectSettings>())
    {
        bandRows = rs->bandRows;
        frameMode = rs->frameMode;
        m_RedrawChanges = rs->redrawChanges;
        m_TwoCoresForParts = rs->changesOnTwoCores;
    }
    else
    {
        // "Rendering" is RenderingProjectSettings' DEKI_PROJECT_SETTINGS_SECTION.
        bool b = false;
        int32_t a = 0;
        if (Deki::ProjectSettings::ReadPackageSettingInt32("Rendering", "bandRows", a))
        {
            bandRows = a;
        }
        if (Deki::ProjectSettings::ReadPackageSettingEnum("Rendering", "frameMode", sizeof(FrameMode), a))
        {
            frameMode = static_cast<FrameMode>(a);
        }
        if (Deki::ProjectSettings::ReadPackageSettingBool("Rendering", "redrawChanges", b))
        {
            m_RedrawChanges = b;
        }
        if (Deki::ProjectSettings::ReadPackageSettingBool("Rendering", "changesOnTwoCores", b))
        {
            m_TwoCoresForParts = b;
        }
    }
    if (m_RedrawChanges)
    {
        DEKI_LOG_INFO("[Rendering] redrawing only what changed");
    }
    ResetHistory();

    if (width <= 0 || height <= 0)
    {
        DEKI_LOG_ERROR("DekiRenderSystem::Setup: invalid size %dx%d", width, height);
        return false;
    }

    if (m_RenderBuffer && m_OwnsBuffer)
    {
        Deki::Memory::Free(m_RenderBuffer);
    }
    m_RenderBuffer = nullptr;
    m_OwnsBuffer = true;
    m_AdoptionCheckedDisplay = nullptr;

    m_ScreenWidth = width;
    m_ScreenHeight = height;
    m_ColorFormat = format;

    // Whole frames or strips (RenderingProjectSettings::frameMode), said in
    // the log with the reason, and kept for DEKI:STATS.
    const size_t frameBytes =
        static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(GetBytesPerPixel(format));
#ifdef DEKI_EDITOR
    // The editor reads whole frames back (the Play view, captures, the
    // pixel gates), so it renders in strips only to compare the two.
    const size_t freeInternal = 0;
    if (StripKeeper* const keeper = StripKeeper::Current())
    {
        keeper->Resize(width, height, format);
    }
    const FrameChoice choice{ StripKeeper::Asked(),
                              StripKeeper::Asked() > 0 ? FrameChoice::Why::Chosen : FrameChoice::Why::Editor };
#else
    const size_t freeInternal = Deki::Memory::GetAvailableInternal();
    Deki::IDisplay* display = CurrentDisplay();
    // A display that takes strips (IScanOrderedDisplay) takes part of a frame
    // too, though it shows only whole ones (a DSI panel's).
    const FrameChoice choice =
        ChooseFrameMode(frameMode, bandRows, frameBytes, freeInternal,
                        !display || display->SupportsPartialPresent() || FindScanOrderedDisplay(display));
#endif
    NoteFrameChoice(choice, frameBytes, freeInternal);

    // In strips there is no framebuffer at all, which is the point: the
    // whole frame may not fit where drawing is fast.
    FreeBand();
    if (choice.rows > 0)
    {
        if (SetBandRows(choice.rows))
        {
            if (m_BandRows > 0)
            {
                s_FrameModeRows = m_BandRows;  // whole pairs of rows
                return true;
            }
        }
        else
        {
            DEKI_LOG_ERROR("[Rendering] no internal memory for a %d-row strip; drawing whole frames", choice.rows);
            NoteFrameChoice(FrameChoice{ 0, FrameChoice::Why::DoesNotFit }, frameBytes, freeInternal);
        }
    }

    // Prefer a buffer the display provides; it saves a memcpy in Present.
    if (!TryAdoptDisplayBuffer())
    {
        // No display yet, or its buffer does not match: allocate our own now.
        // Setup must leave a usable buffer or fail; returning true with a null
        // buffer would draw nothing and report no error.
        int bytesPerPixel = GetBytesPerPixel(format);
        size_t bufferSize =
            static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(bytesPerPixel);
        m_RenderBuffer = static_cast<uint8_t*>(Deki::Memory::Allocate(bufferSize, Deki::Memory::Internal));
        if (!m_RenderBuffer)
        {
            DEKI_LOG_ERROR("DekiRenderSystem::Setup: failed to allocate %zu-byte framebuffer (%dx%d)", bufferSize,
                           width, height);
            return false;
        }
    }

    // After the framebuffer, which needs the largest block. Made on the first
    // frame instead, the display's buffers would come out of what the scene
    // loaded before it left for drivers: on a T-Deck, 1 KB of DMA memory.
    if (IScanOrderedDisplay* scan = FindScanOrderedDisplay(CurrentDisplay()))
    {
        scan->WillPresentWholeFrames();
    }
    return true;
}

bool DekiRenderSystem::TryAdoptDisplayBuffer()
{
    Deki::IDisplay* display = CurrentDisplay();
    if (!display || display == m_AdoptionCheckedDisplay)
    {
        return false;
    }
    m_AdoptionCheckedDisplay = display;

    int32_t dw = 0, dh = 0;
    uint8_t* directBuf = display->GetRenderBuffer(&dw, &dh);
    if (!directBuf || dw != m_ScreenWidth || dh != m_ScreenHeight)
    {
        return false;
    }

    if (m_RenderBuffer && m_OwnsBuffer)
    {
        Deki::Memory::Free(m_RenderBuffer);
    }
    m_RenderBuffer = directBuf;
    m_OwnsBuffer = false;
    return true;
}

void DekiRenderSystem::Render(Deki::Scene* currentScene)
{
    DEKI_PROFILE_SCOPE_C("rendering", "DekiRenderSystem::Render");
    if (!currentScene || !m_Renderer)
    {
        return;
    }
    // A copy still running into the frame (QuadBlit's rectangle copy, on a
    // board whose DMA does it) has finished when the frame is handed on.
    struct FinishCopiesOnReturn
    {
        ~FinishCopiesOnReturn() { QuadBlit::FinishCopies(); }
    } finishCopies;

    // A display registered after Setup() may offer a direct buffer: adopt it
    // once. When already using the display's buffer, ask for it each frame,
    // since double-buffered displays alternate it in Present. Strips draw
    // into their own buffer.
    if (m_BandRows == 0)
    {
        if (m_OwnsBuffer)
        {
            TryAdoptDisplayBuffer();
        }
        else
        {
            Deki::IDisplay* display = CurrentDisplay();
            if (display)
            {
                int32_t dw = 0, dh = 0;
                uint8_t* buf = display->GetRenderBuffer(&dw, &dh);
                if (buf)
                {
                    m_RenderBuffer = buf;
                }
            }
        }

        if (!m_RenderBuffer)
        {
            return;
        }
    }

    // Find the scene's camera every frame rather than caching it: a cached
    // pointer dangles when the camera is removed at runtime or a new scene
    // reuses the old one's address. The walk is cheap next to a frame of blits.
    CameraComponent* camera = nullptr;
    for (Deki::Object* obj : currentScene->GetObjects())
    {
        Deki::Object* holder =
            FindInSubtree(obj, [](Deki::Object* o) { return o->GetComponent<CameraComponent>() != nullptr; });
        if (holder)
        {
            camera = holder->GetComponent<CameraComponent>();
            break;
        }
    }
    if (!camera)
    {
        // Fall back to persistent objects.
        const auto& persistentObjects = Deki::Engine::GetInstance().GetSceneSystem().GetPersistentObjects();
        for (Deki::Object* obj : persistentObjects)
        {
            camera = obj->GetComponent<CameraComponent>();
            if (camera)
            {
                break;
            }
        }
    }

    if (!camera)
    {
        return;
    }

    // Before anything draws, so a HUD pinned to the screen is where this
    // frame's camera puts the screen.
    Deki::ScreenAnchor::PlaceAll(currentScene, *camera, m_ScreenWidth, m_ScreenHeight);

    const bool capture = TakeCaptureRequest();
    if (m_BandRows > 0)
    {
        // The frame the Frame Debugger asked for is drawn whole, below, in a
        // frame of our own, as if strips could not draw it: each step's
        // picture is the whole frame.
        const bool debugging = FrameDebug::Requested();
        if (m_Renderer->DrawsInStrips(currentScene) && !debugging)
        {
            if (m_WholeFrames)
            {
                DEKI_LOG_INTERNAL("[Rendering] drawing in strips of %d rows again", m_BandRows);
                m_WholeFrames = false;
                m_RenderBuffer = nullptr;
                m_OwnsBuffer = true;
                ResetHistory();
            }
            RenderBands(currentScene, camera, capture);
            return;
        }

        // Something in the frame cannot be drawn strip by strip (a 3D mesh,
        // say): draw whole frames, as with bandRows 0, into a frame of our own
        // until it can. It holds what strips kept, so nothing jumps.
        if (!m_WholeFrames)
        {
            uint8_t* whole = EnsureWholeFrame(camera->clearColor);
            if (!whole)
            {
                m_PresentCount = 0;
                return;
            }
            if (debugging)
            {
                DEKI_LOG_INTERNAL("[Rendering] drawing the frame the Frame Debugger asked for whole");
            }
            else
            {
                DEKI_LOG_WARNING("[Rendering] the renderer or one of its render passes cannot draw in strips: "
                                 "drawing whole frames in %s memory while it cannot",
                                 Deki::Memory::IsExternalAvailable() ? "external" : "internal");
            }
            m_WholeFrames = true;
            m_RenderBuffer = whole;
            m_OwnsBuffer = false;
            ResetHistory();
        }
        m_WholeFrameHolds = true;
        // A display that sends whole frames from copies of its own lends one
        // to draw in, when every pixel of the frame is drawn anew, and sends
        // it with no copy (a frame's copy cost the drawing core 5 ms on a
        // T-Deck). Otherwise the frame is drawn in m_WholeFrame, which holds
        // the last one.
        m_LentFrame = nullptr;
        m_RenderBuffer = m_WholeFrame;
        if (camera->clearEveryFrame && !m_RedrawChanges && !capture)
        {
            if (IScanOrderedDisplay* scan = FindScanOrderedDisplay(CurrentDisplay()))
            {
                m_LentFrame = scan->LendFrame(Deki::FrameBufferBytes(m_ColorFormat, m_ScreenWidth, m_ScreenHeight));
            }
            if (m_LentFrame)
            {
                m_RenderBuffer = m_LentFrame;
                m_WholeFrameHolds = false;
            }
        }
    }

    // The frame the Frame Debugger asked for is drawn whole, on the CPU,
    // and cleared before anything draws, so each step shows on its own.
    const bool debugging = FrameDebug::TakeRequest();

    if (!debugging && RenderOnSink(currentScene, camera))
    {
        return;
    }

    if (!debugging && RenderChanges(currentScene, camera))
    {
        return;
    }

    // The whole frame. A renderer that can tell its first draw covers it
    // clears lazily: then often never. A camera that does not clear keeps
    // the last frame and draws over it.
    ClearChanged(*camera);
    m_ClearColor = camera->clearColor;
    m_ClearRects = nullptr;
    const DeferredClear deferred{ &DekiRenderSystem::ClearFrame, this, &DekiRenderSystem::ClearPixel,
                                  &DekiRenderSystem::ClearColour };
    const bool lazily = camera->clearEveryFrame && m_Renderer->ClearsLazily() && !debugging;
    if (debugging)
    {
        FrameDebug::BeginFrame();
        FrameDebug::AddStep("Frame", m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, "The last frame",
                            nullptr);
    }
    if (camera->clearEveryFrame && !lazily)
    {
        ClearFrame();
        if (debugging)
        {
            char colour[16];
            std::snprintf(colour, sizeof(colour), "#%02X%02X%02X", camera->clearColor.r, camera->clearColor.g,
                          camera->clearColor.b);
            FrameDebug::AddStep("Frame", m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, "Clear",
                                camera->GetOwner(), { { "Colour", colour } }, true);
        }
    }

    RenderProfiler::CountFrame();
    QuadBlit::NextFrame();
    RenderContext ctx{ camera, m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat };
    ctx.clear = lazily ? &deferred : nullptr;
    m_Renderer->Render(currentScene, ctx);
    if (debugging)
    {
        FrameDebug::EndFrame();
    }
    m_PresentCount = -1;
    m_ForceFull = false;
}

bool DekiRenderSystem::RenderOnSink(Deki::Scene* scene, CameraComponent* camera)
{
    DEKI_PROFILE_SCOPE_C("rendering", "Render on the GPU");
    // Whole frames of a camera that clears: the sink's frame starts from the
    // clear and holds nothing of the last. Strips, and a frame kept to draw
    // over, stay on the CPU.
    if (m_BandRows > 0 || !camera->clearEveryFrame || !QuadBlit::GetBlitSink())
    {
        return false;
    }
    const Deki::Color clear = camera->clearColor;
    if (!QuadBlit::BeginSinkFrame(m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, clear.r, clear.g,
                                  clear.b))
    {
        return false;
    }
    // The buffer no longer holds the frame: a frame drawn on the CPU after
    // this one is drawn and sent whole. Redrawing only what changed has
    // nothing to gain here anyway, as the sink's frame starts over each time.
    ResetHistory();
    RenderProfiler::CountFrame();
    QuadBlit::NextFrame();
    // No clear: the sink's frame starts from it, and the buffer from nothing.
    RenderContext ctx{ camera, m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat };
    m_Renderer->Render(scene, ctx);
    QuadBlit::EndSinkFrame();
    return true;
}

const DirtyRegion* DekiRenderSystem::FindFrameChanges(Deki::Scene* scene, CameraComponent* camera, bool clearChanged,
                                                      bool scrollable, bool movable)
{
    // A camera that does not clear draws each frame over the last, so what
    // did not change is drawn again on purpose.
    RenderContext whole{ camera, nullptr, m_ScreenWidth, m_ScreenHeight, m_ColorFormat };
    whole.contentFrame = m_ContentFrame;
    whole.scrollable = scrollable;
    whole.movable = movable;
    if (!m_RedrawChanges || !camera->clearEveryFrame)
    {
        m_Owed.clear();
        return nullptr;
    }
    const uint64_t start = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
    const bool known = m_Renderer->FindChanges(scene, whole, m_Changed);
    if (RenderProfiler::IsEnabled())
    {
        RenderProfiler::AddContent(RenderProfiler::kChanges, RenderProfiler::Now() - start, "Changes");
    }
    if (!known)
    {
        m_Owed.clear();
        return nullptr;
    }
    if (clearChanged || m_ForceFull)
    {
        m_Changed.SetFull();
    }
    m_ForceFull = false;
    m_Changed.Align(kRedrawAlign);
    return &m_Changed;
}

void DekiRenderSystem::ScrollFrame(int32_t dx, int32_t dy)
{
    // Rows moved down are copied bottom first, rows moved up top first, so
    // none is overwritten before it is read. Two rows never overlap, so each
    // is a plain memcpy (memmove's backward copy is a byte loop on some C
    // libraries: 7.7 ms for a 320x240 frame on an ESP32-S3); a row moved
    // only across goes through a copy of itself.
    const size_t bpp = static_cast<size_t>(GetBytesPerPixel(m_ColorFormat));
    const size_t pitch = static_cast<size_t>(m_ScreenWidth) * bpp;
    const int32_t fromX = std::max<int32_t>(0, -dx);
    const int32_t toX = std::max<int32_t>(0, dx);
    const int32_t width = m_ScreenWidth - std::abs(dx);
    if (width <= 0 || std::abs(dy) >= m_ScreenHeight)
    {
        return;
    }
    const size_t rowBytes = static_cast<size_t>(width) * bpp;
    // What stays put on screen keeps its pixels (DekiRenderer::ScrollPins):
    // the row is copied around it.
    const std::vector<Deki::Rect>& pins = m_Renderer->ScrollPins();
    // The pins a row crosses are found again only where a pin starts or ends:
    // the rows between cross the same ones.
    int32_t keepFrom = 0, keepUntil = 0;  // the rows m_ScrollKeep holds for
    auto findKeep = [&](int32_t y)
    {
        keepFrom = 0;
        keepUntil = m_ScreenHeight;
        m_ScrollKeep.clear();
        for (const Deki::Rect& pin : pins)
        {
            const int32_t l = std::max<int32_t>(pin.left, toX) - toX;
            const int32_t r = std::min<int32_t>(pin.right, toX + width) - toX;
            if (l >= r || pin.top >= pin.bottom)
            {
                continue;
            }
            if (pin.top <= y && y < pin.bottom)
            {
                m_ScrollKeep.push_back(Deki::Rect{ l, 0, r, 1 });
                keepFrom = std::max(keepFrom, pin.top);
                keepUntil = std::min(keepUntil, pin.bottom);
            }
            else if (pin.top > y)
            {
                keepUntil = std::min(keepUntil, pin.top);
            }
            else
            {
                keepFrom = std::max(keepFrom, pin.bottom);
            }
        }
        std::sort(m_ScrollKeep.begin(), m_ScrollKeep.end(),
                  [](const Deki::Rect& a, const Deki::Rect& b) { return a.left < b.left; });
    };
    auto moveRow = [&](int32_t y)
    {
        const int32_t from = y - dy;
        uint8_t* to = m_RenderBuffer + static_cast<size_t>(y) * pitch + static_cast<size_t>(toX) * bpp;
        const uint8_t* src = m_RenderBuffer + static_cast<size_t>(from) * pitch + static_cast<size_t>(fromX) * bpp;
        if (from == y)
        {
            m_ScrollRow.resize(rowBytes);
            std::memcpy(m_ScrollRow.data(), src, rowBytes);
            src = m_ScrollRow.data();
        }
        if (y < keepFrom || y >= keepUntil)
        {
            findKeep(y);
        }
        if (m_ScrollKeep.empty())
        {
            std::memcpy(to, src, rowBytes);
            return;
        }
        int32_t x = 0;
        for (const Deki::Rect& keep : m_ScrollKeep)
        {
            if (keep.left > x)
            {
                std::memcpy(to + static_cast<size_t>(x) * bpp, src + static_cast<size_t>(x) * bpp,
                            static_cast<size_t>(keep.left - x) * bpp);
            }
            x = std::max(x, keep.right);
        }
        if (x < width)
        {
            std::memcpy(to + static_cast<size_t>(x) * bpp, src + static_cast<size_t>(x) * bpp,
                        static_cast<size_t>(width - x) * bpp);
        }
    };
    if (dy > 0)
    {
        for (int32_t y = m_ScreenHeight - 1; y >= dy; --y)
        {
            moveRow(y);
        }
    }
    else
    {
        for (int32_t y = 0; y < m_ScreenHeight + dy; ++y)
        {
            moveRow(y);
        }
    }
}

bool DekiRenderSystem::MostOfScreen(const DirtyRegion& region) const
{
    if (region.IsFull())
    {
        return true;
    }
    // The sum of the rectangles first, which costs nothing and is never too
    // little; over the line, what they cover with nothing counted twice.
    const int64_t most = static_cast<int64_t>(m_ScreenWidth) * m_ScreenHeight * kRedrawWholeAbove;
    return region.CoveredArea() * 100 > most && region.UnionArea() * 100 > most;
}

bool DekiRenderSystem::RenderChanges(Deki::Scene* scene, CameraComponent* camera)
{
    DEKI_PROFILE_SCOPE_C("rendering", "Render what changed");
    if (!m_RedrawChanges)
    {
        return false;
    }
    if (++m_ContentFrame == 0)
    {
        m_ContentFrame = 1;  // 0 means "no frame to replay"
    }
    // Checked first, so the usual path still sees a change of clear colour
    // when there is nothing to compare.
    if (!camera->clearEveryFrame)
    {
        m_Owed.clear();
        return false;
    }
    const DirtyRegion* changed = FindFrameChanges(scene, camera, false, true);
    if (!changed)
    {
        return false;
    }
    if (ClearChanged(*camera))
    {
        m_Changed.SetFull();
    }

    // A camera that only scrolled: the last frame's pixels move, and only
    // what that uncovers and what changed besides is drawn. Only a buffer
    // that holds the last frame, owing nothing, can be moved.
    int32_t scrollX = 0, scrollY = 0;
    bool scrolled = m_Renderer->ScrolledBy(scrollX, scrollY);
    if (scrolled)
    {
        if (m_RenderBuffer && m_Owed.size() == 1 && m_Owed[0].buffer == m_RenderBuffer && m_Owed[0].owed.IsEmpty() &&
            !m_Changed.IsFull())
        {
            const uint64_t start = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
            ScrollFrame(scrollX, scrollY);
            if (RenderProfiler::IsEnabled())
            {
                RenderProfiler::AddContent(RenderProfiler::kScroll, RenderProfiler::Now() - start, "Scroll");
            }
        }
        else
        {
            m_Changed.SetFull();
            scrolled = false;
        }
    }

    // Every buffer is owed this frame's changes; the one drawn now is brought
    // up to date. One never drawn into is drawn whole.
    OwedBuffer* mine = nullptr;
    for (OwedBuffer& o : m_Owed)
    {
        o.owed.Union(*changed);
        if (o.buffer == m_RenderBuffer)
        {
            mine = &o;
        }
    }
    DirtyRegion& redraw = m_RedrawScratch;
    if (mine)
    {
        redraw = mine->owed;
    }
    else
    {
        redraw.Reset(m_ScreenWidth, m_ScreenHeight);
        redraw.SetFull();
    }
    redraw.MergeCheaperThan(m_PartCostPixels);
    const bool whole = MostOfScreen(redraw);

    RenderProfiler::CountFrame();
    if (!whole && redraw.IsEmpty())
    {
        // Nothing moved: nothing to draw or send.
        m_PresentCount = 0;
        return true;
    }
    QuadBlit::NextFrame();
    m_ClearColor = camera->clearColor;
    const DeferredClear deferred{ &DekiRenderSystem::ClearFrame, this, &DekiRenderSystem::ClearPixel,
                                  &DekiRenderSystem::ClearColour };
    const bool lazily = m_Renderer->ClearsLazily();
    RenderContext ctx{ camera, m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat };
    ctx.contentFrame = m_ContentFrame;
    if (whole)
    {
        m_ClearRects = nullptr;
        if (!lazily)
        {
            ClearFrame();
        }
        ctx.clear = lazily ? &deferred : nullptr;
        m_Renderer->Render(scene, ctx);
    }
    else
    {
        // Each part cleared and drawn on its own. Parts may overlap; the
        // overlap is drawn twice, the same both times.
        for (const Deki::Rect& part : redraw.Rects())
        {
            m_ClearPart.Reset(m_ScreenWidth, m_ScreenHeight);
            m_ClearPart.Add(part);
            m_ClearRects = &m_ClearPart;
            if (!lazily)
            {
                ClearFrame();
            }
            ctx.redraw = part;
            ctx.clear = lazily ? &deferred : nullptr;
            m_Renderer->Render(scene, ctx);
        }
    }

    // Sent: what this frame changed. The screen shows the rest already, but
    // not where it has moved to.
    if (MostOfScreen(*changed) || scrolled)
    {
        m_PresentCount = -1;
    }
    else
    {
        m_PresentRects = changed->Rects();
        m_PresentCount = static_cast<int32_t>(m_PresentRects.size());
    }

    if (mine)
    {
        mine->owed.Reset(m_ScreenWidth, m_ScreenHeight);
    }
    else
    {
        OwedBuffer fresh;
        fresh.buffer = m_RenderBuffer;
        fresh.owed.Reset(m_ScreenWidth, m_ScreenHeight);
        m_Owed.push_back(fresh);
    }
    return true;
}

void DekiRenderSystem::RenderBands(Deki::Scene* scene, CameraComponent* camera, bool capture)
{
    DEKI_PROFILE_SCOPE_C("rendering", "Render in strips");
    // Every strip is sent here, so Engine::PresentFrame has nothing left.
    m_PresentCount = 0;

    Deki::IDisplay* display = CurrentDisplay();
    // The display's scan order, asked every frame: strips allocated for
    // another one (the display offered it, or stopped) are cut again.
    IScanOrderedDisplay* scan = FindScanOrderedDisplay(display);
    {
        const ScanOrder order = scan ? scan->GetScanOrder() : ScanOrder::RowsDown;
        const int32_t maxPixels = scan ? scan->GetMaxStripPixels() : 0;
        if (IsColumns(order) != m_BandColumns || IsReversed(order) != m_BandReverse || maxPixels != m_BandMaxPixels)
        {
            const int32_t asked = m_BandAsked;
            if (!SetBandRows(asked) || m_BandRows == 0)
            {
                DEKI_LOG_ERROR("[Rendering] the display's scan order changed and %d-pixel strips along it could not be "
                               "made; nothing is drawn",
                               static_cast<int>(asked));
                return;
            }
        }
    }
    if (!display || (!scan && !display->SupportsPartialPresent()))
    {
        if (!m_BandWarned)
        {
            DEKI_LOG_ERROR("[Rendering] bandRows is set, but %s; nothing is drawn",
                           display ? "the display cannot be sent part of a frame" : "there is no display");
            m_BandWarned = true;
        }
        return;
    }

    if (++m_ContentFrame == 0)
    {
        m_ContentFrame = 1;  // 0 means "not in strips"
    }
    RenderProfiler::CountFrame();
    const uint64_t bandsStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
    QuadBlit::NextFrame();

    const Deki::Color clear = camera->clearColor;
    const bool clearChanged = ClearChanged(*camera);

    // A camera that does not clear keeps the last frame, and a screenshot
    // needs this one whole: either way the strips also go to a whole frame.
    const bool keepWanted = !camera->clearEveryFrame;
    uint8_t* whole = (keepWanted || capture) ? EnsureWholeFrame(clear) : nullptr;
    const bool keep = keepWanted && whole;
    if (keepWanted && !whole && !m_WholeFrameWarned)
    {
        DEKI_LOG_ERROR("[Rendering] the camera does not clear, but there is no memory for the frame strips must "
                       "keep for it; every strip is cleared");
        m_WholeFrameWarned = true;
    }

    // Redrawing only what changed: strips with changes are drawn and sent
    // only across them, the others not at all; past most of the screen, every
    // strip whole. Not while the frame is also kept or captured whole.
    const bool canMove = scan && scan->MovesPixels();
    // What is on screen is the frame the changes are told from.
    const bool shownHolds = !m_ForceFull && !clearChanged;
    const DirtyRegion* changes =
        (!keepWanted && !capture) ? FindFrameChanges(scene, camera, clearChanged, false, canMove) : nullptr;
    if (keepWanted || capture)
    {
        m_Owed.clear();
    }
    // Blocks that only moved (a page sliding in, a list's rows): the display
    // moves their pixels from the frame it shows, and only what changed
    // besides is drawn. When most of the screen changed anyway, or the display
    // cannot, they are drawn with the rest.
    bool moved = false;
    if (changes)
    {
        int32_t moveX = 0, moveY = 0;
        const std::vector<Deki::Rect>& blocks = m_Renderer->MovedBlocks(moveX, moveY);
        if (!blocks.empty())
        {
            const uint64_t moveStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
            const bool most = MostOfScreen(*changes);
            moved =
                canMove && !most && scan->MoveBlocks(blocks.data(), static_cast<int32_t>(blocks.size()), moveX, moveY);
            if (RenderProfiler::IsEnabled())
            {
                RenderProfiler::Count(moved  ? "Blocks moved"
                                      : most ? "Blocks drawn, not moved: most of the screen changed"
                                             : "Blocks drawn, not moved: the display could not");
            }
            if (!moved)
            {
                for (const Deki::Rect& block : blocks)
                {
                    m_Changed.Add(block);
                }
                m_Changed.Align(kRedrawAlign);
            }
            else if (RenderProfiler::IsEnabled())
            {
                RenderProfiler::AddContent(RenderProfiler::kScroll, RenderProfiler::Now() - moveStart, "Move");
            }
        }
    }
    const bool partial = changes && !MostOfScreen(*changes);
    // Something new over a frame that is otherwise as it was (a popup): each
    // strip starts from the pixels shown, and only what is new is drawn.
    const std::vector<Deki::Rect>* notOverLast = nullptr;
    const bool addsOnly = changes && !moved && canMove && shownHolds && m_Renderer->OnlyAdds(notOverLast);

    // Where the platform has a core to spare: the frame recorded once and each
    // strip drawn on both cores; redrawn in part, only the rows that changed,
    // once there are enough of them. Strips of rows only, for now.
    if (m_TwoCoresWait > 0)
    {
        --m_TwoCoresWait;
    }
    else if (!moved && (!partial || (m_TwoCoresForParts && PartWorthTwoCores(*changes, scan))) && !whole &&
             !m_BandColumns && !m_TwoCoresOff && QuadBlit::GetParallelRows() && m_Renderer->DrawsInBlits(scene) &&
             DrawStripsOnTwoCores(scene, camera, scan, display, clear, partial ? changes : nullptr, changes != nullptr))
    {
        m_ForceFull = false;
        m_WholeFrameHolds = false;
        FreeWholeFrame();
        return;
    }

    // Strips run along the scan order, in the order the panel refreshes
    // them. A strip's buffer is its own width: the screen's for rows, the
    // strip's for columns.
    const size_t bpp = static_cast<size_t>(GetBytesPerPixel(m_ColorFormat));
    const size_t pitch = static_cast<size_t>(m_ScreenWidth) * bpp;
    const int32_t across = m_BandColumns ? m_ScreenWidth : m_ScreenHeight;
    const int32_t strips = (across + m_BandRows - 1) / m_BandRows;
    // No strip of this frame sent yet; a move has begun the frame already.
    bool firstSent = !moved;
    const DeferredClear stripClear{ &DekiRenderSystem::ClearFrame, this, &DekiRenderSystem::ClearPixel,
                                    &DekiRenderSystem::ClearColour };
    m_FrameParts.clear();
    for (int32_t s = 0; s < strips; ++s)
    {
        const int32_t start = (m_BandReverse ? strips - 1 - s : s) * m_BandRows;
        const int32_t size = std::min(m_BandRows, across - start);
        const Deki::Rect strip = m_BandColumns ? Deki::Rect{ start, 0, start + size, m_ScreenHeight }
                                               : Deki::Rect{ 0, start, m_ScreenWidth, start + size };
        // The parts of the strip to draw and send: all of it, or what changed
        // (StripParts).
        StripParts(partial ? changes : nullptr, strip, scan, m_StripParts);
        if (addsOnly && !m_BandColumns && scan->SendsPartOfAStrip())
        {
            CutOutChanged(*notOverLast, m_StripParts);
        }
        for (const Deki::Rect& part : m_StripParts)
        {
            m_FrameParts.push_back({ strip, part });
        }
    }
    // Where the display lends the next part's buffer early, a pass with cores
    // of its own begins that part while this one is finished and sent
    // (RenderContext::next).
    struct Ahead
    {
        DekiRenderSystem* self;
        IScanOrderedDisplay* scan;
        size_t bpp;
        size_t next;
        uint8_t* buffer;
        static bool Take(void* user, uint8_t*& buffer, int32_t& top, int32_t& rows, Deki::Rect& redraw)
        {
            Ahead& a = *static_cast<Ahead*>(user);
            if (a.buffer || a.next >= a.self->m_FrameParts.size())
            {
                return false;
            }
            const FramePart& p = a.self->m_FrameParts[a.next];
            a.buffer = a.scan->GetStripBuffer(static_cast<size_t>(p.strip.Width()) * a.bpp * p.strip.Height());
            buffer = a.buffer;
            top = p.strip.top;
            rows = p.strip.Height();
            redraw = Deki::Rect{ p.part.left - p.strip.left, p.part.top - p.strip.top, p.part.right - p.strip.left,
                                 p.part.bottom - p.strip.top };
            return buffer != nullptr;
        }
    } ahead{ this, scan, bpp, 0, nullptr };
    const NextStrip next{ &Ahead::Take, &ahead };
    const bool mayBegin = scan && scan->LendsStripBuffers() && scan->LendsStripAhead() && !addsOnly && !keep &&
                          !m_BandColumns && m_Renderer->ClearsLazily()
        ;
    for (size_t p = 0; p < m_FrameParts.size(); ++p)
    {
        {
            const Deki::Rect strip = m_FrameParts[p].strip;
            const Deki::Rect part = m_FrameParts[p].part;
            // Drawn across part of the strip only.
            const bool cut = partial || part.Width() < strip.Width();
            const int32_t sw = strip.Width();
            const int32_t sh = strip.Height();
            const size_t stripPitch = static_cast<size_t>(sw) * bpp;
            uint8_t* const wholeAt =
                whole ? whole + static_cast<size_t>(strip.top) * pitch + static_cast<size_t>(strip.left) * bpp
                      : nullptr;
            // The strip's buffer: one the display lends, which it then sends as
            // it is, or our own.
            uint8_t* buffer = ahead.buffer;
            ahead.buffer = nullptr;
            ahead.next = p + 1;
            if (!buffer && scan && scan->LendsStripBuffers())
            {
                buffer = scan->GetStripBuffer(stripPitch * sh);
            }
            const bool lent = buffer != nullptr;
            if (!lent)
            {
                if (!m_BandBuffer && !AllocateBand())
                {
                    DEKI_LOG_ERROR("[Rendering] no internal memory for a strip; nothing is drawn");
                    return;
                }
                buffer = m_BandBuffer;
            }
            RenderContext ctx{ camera, buffer, sw, sh, m_ColorFormat };
            ctx.viewTop = strip.top;
            ctx.viewHeight = m_ScreenHeight;
            ctx.viewLeft = strip.left;
            ctx.viewWidth = m_ScreenWidth;
            ctx.contentFrame = m_ContentFrame;
            if (cut)
            {
                ctx.redraw = Deki::Rect{ part.left - strip.left, part.top - strip.top, part.right - strip.left,
                                         part.bottom - strip.top };
            }

            // The strip's starting pixels: the kept frame's, or the clear colour
            // across what is drawn, and nothing when the renderer will cover all
            // of it (a full-screen background).
            const uint64_t clearStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
            if (addsOnly && !Touches(*notOverLast, part) &&
                scan->ReadShown(part,
                                buffer + static_cast<size_t>(part.top - strip.top) * stripPitch +
                                    static_cast<size_t>(part.left - strip.left) * bpp,
                                stripPitch))
            {
                ctx.overLast = true;
                if (RenderProfiler::IsEnabled())
                {
                    RenderProfiler::Count("Parts drawn over the frame shown");
                }
            }
            else if (keep)
            {
                CopyPixels(buffer, stripPitch, wholeAt, pitch, stripPitch, sh);
            }
            else if (m_Renderer->CoversView(ctx))
            {
                // Nothing: every pixel is drawn over.
            }
            else if (m_Renderer->ClearsLazily())
            {
                // Left to the renderer, as for a whole frame: run before the
                // first draw that does not cover it, or taken by a pass that
                // draws all of it (a map's view copy).
                m_ClearColor = clear;
                m_ClearBuffer = buffer;
                m_ClearWidth = sw;
                m_ClearHeight = sh;
                m_ClearRects = nullptr;
                m_ClearStripPart = ctx.redraw;
                ctx.clear = &stripClear;
                ctx.next = mayBegin && lent ? &next : nullptr;
            }
            else if (cut)
            {
                FillRect(buffer, sw, sh, m_ColorFormat, ctx.redraw.left, ctx.redraw.top, ctx.redraw.Width(),
                         ctx.redraw.Height(), clear.r, clear.g, clear.b);
            }
            else
            {
                FillRect(buffer, sw, sh, m_ColorFormat, 0, 0, sw, sh, clear.r, clear.g, clear.b);
            }
            if (RenderProfiler::IsEnabled())
            {
                RenderProfiler::AddContent(RenderProfiler::kClear, RenderProfiler::Now() - clearStart);
            }

            m_Renderer->Render(scene, ctx);
            QuadBlit::RunPendingClear();  // a strip nothing drew in still clears
            m_ClearBuffer = nullptr;
            m_ClearRects = nullptr;
            m_ClearStripPart = Deki::Rect{};

            if (whole)
            {
                CopyPixels(wholeAt, pitch, buffer, stripPitch, stripPitch, sh);
            }

            const Deki::Rect send = part;
            // Copies the platform left running into the strip (QuadBlit's
            // RectCopy) end before the display reads it.
            QuadBlit::FinishCopies();
            const uint64_t presentStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
            if (scan)
            {
                ScanStrip out;
                out.pixels = buffer;
                out.stride = sw;
                out.strip = strip;
                out.changed = send;
                out.format = m_ColorFormat;
                out.firstOfFrame = firstSent;
                firstSent = false;
                scan->PresentStrip(out);
            }
            else
            {
                // PresentRegions reads the rectangle's rows out of a whole frame.
                // The strip is exactly those rows, so it is handed over as a frame
                // whose row `top` starts at the strip: the display reads nothing
                // else.
                const auto* frameBase = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(buffer) -
                                                                         static_cast<uintptr_t>(strip.top) * pitch);
                display->PresentRegions(frameBase, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, &send, 1);
            }
            if (RenderProfiler::IsEnabled())
            {
                RenderProfiler::AddContent(RenderProfiler::kPresent, RenderProfiler::Now() - presentStart, "Present");
            }
        }
    }

    if (scan && !firstSent)
    {
        // The frame handed over: what no strip brought is copied in from the
        // frame shown, and the display may wait for a buffer.
        const uint64_t finishStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
        scan->EndStrips();
        if (RenderProfiler::IsEnabled())
        {
            RenderProfiler::AddContent(RenderProfiler::kFinish, RenderProfiler::Now() - finishStart, "Finish frame");
        }
    }
    if (RenderProfiler::IsEnabled())
    {
        RenderProfiler::Count("Drawing a frame, microseconds", RenderProfiler::Now() - bandsStart);
    }
    m_ForceFull = false;

    // Kept for the next frame or read by a screenshot; otherwise nothing
    // needs it any more.
    m_WholeFrameHolds = whole != nullptr;
    if (!whole)
    {
        FreeWholeFrame();
    }
}

const uint8_t* DekiRenderSystem::FrameOfStrips()
{
#ifdef DEKI_EDITOR
    if (const StripKeeper* const keeper = StripKeeper::Current())
    {
        return keeper->Frame();
    }
#endif
    return nullptr;
}

uint8_t* DekiRenderSystem::EnsureWholeFrame(const Deki::Color& clear)
{
    if (m_WholeFrame)
    {
        return m_WholeFrame;
    }
    const size_t bytes = Deki::FrameBufferBytes(m_ColorFormat, m_ScreenWidth, m_ScreenHeight);
    const bool external = Deki::Memory::IsExternalAvailable();
    m_WholeFrame = static_cast<uint8_t*>(
        Deki::Memory::Allocate(bytes, external ? Deki::Memory::External : Deki::Memory::Internal));
    if (!m_WholeFrame)
    {
        if (!m_WholeFrameWarned)
        {
            DEKI_LOG_ERROR("[Rendering] no %s memory for a whole %dx%d frame (%u bytes)",
                           external ? "external" : "internal", static_cast<int>(m_ScreenWidth),
                           static_cast<int>(m_ScreenHeight), static_cast<unsigned>(bytes));
            m_WholeFrameWarned = true;
        }
        return nullptr;
    }
    // Nothing was kept before it: it starts as a cleared frame.
    FillRect(m_WholeFrame, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, 0, 0, m_ScreenWidth, m_ScreenHeight, clear.r,
             clear.g, clear.b);
    m_WholeFrameHolds = false;
    return m_WholeFrame;
}

void DekiRenderSystem::FreeWholeFrame()
{
    if (m_WholeFrame)
    {
        if (m_RenderBuffer == m_WholeFrame)
        {
            m_RenderBuffer = nullptr;
            m_OwnsBuffer = true;
        }
        Deki::Memory::Free(m_WholeFrame);
        m_WholeFrame = nullptr;
    }
    m_WholeFrameHolds = false;
    m_WholeFrames = false;
}

void DekiRenderSystem::RequestFrameCapture()
{
    s_CaptureRequests.fetch_add(1);
}

bool DekiRenderSystem::TakeCaptureRequest()
{
    const uint32_t requests = s_CaptureRequests.load();
    const bool wanted = requests != m_CaptureSeen;
    m_CaptureSeen = requests;
    return wanted;
}

bool DekiRenderSystem::ClearChanged(const CameraComponent& camera)
{
    const Deki::Color& clear = camera.clearColor;
    if (m_HaveClearColor && clear.r == m_LastClearColor.r && clear.g == m_LastClearColor.g &&
        clear.b == m_LastClearColor.b && camera.clearEveryFrame == m_LastClearEveryFrame)
    {
        return false;
    }
    m_LastClearColor = clear;
    m_LastClearEveryFrame = camera.clearEveryFrame;
    m_HaveClearColor = true;
    return true;
}

bool DekiRenderSystem::SetBandRows(int32_t rows)
{
    FreeBand();
    m_BandWarned = false;
    m_BandAsked = rows;
    IScanOrderedDisplay* scan = CurrentScanDisplay();
    const ScanOrder order = scan ? scan->GetScanOrder() : ScanOrder::RowsDown;
    m_BandColumns = IsColumns(order);
    m_BandReverse = IsReversed(order);
    m_BandMaxPixels = scan ? scan->GetMaxStripPixels() : 0;
    const int32_t across = m_BandColumns ? m_ScreenWidth : m_ScreenHeight;
    if (rows <= 0 || across <= 0 || m_ScreenWidth <= 0 || m_ScreenHeight <= 0)
    {
        return true;  // whole frames
    }
    // Rows in whole pairs: some panels take writes only in pairs of rows (the
    // RM67162 AMOLED), and a strip widened to one would be read past. Columns
    // as many pixels as that many rows would be, or fewer (so no more memory:
    // a display keeps copies of its strips, and as many strips: each strip
    // costs a walk of the scene), in whole eights: a column strip starts the
    // ordered dither's 8x8 tile where the whole frame does only at a multiple
    // of 8. (A panel that is sent columns is sent whole panel rows of them;
    // its pairs are its own.)
    if (m_BandColumns)
    {
        const int64_t cols = static_cast<int64_t>(rows) * m_ScreenWidth / m_ScreenHeight;
        m_BandRows = static_cast<int32_t>(std::min<int64_t>(std::max<int64_t>(cols & ~int64_t{ 7 }, 8), across));
    }
    else
    {
        m_BandRows = (rows + 1) & ~1;
    }
    // No bigger than the display can send at full speed, in the same steps.
    const int32_t along = m_BandColumns ? m_ScreenHeight : m_ScreenWidth;
    const int32_t step = m_BandColumns ? 8 : 2;
    while (m_BandMaxPixels > 0 && m_BandRows > step && m_BandRows * along > m_BandMaxPixels)
    {
        m_BandRows -= step;
    }
    if (m_BandRows >= across)
    {
        m_BandRows = 0;
        return true;
    }
    // A display that lends strip buffers draws them in its own memory, taken
    // now; ours is made only if it stops.
    if (scan && scan->LendsStripBuffers())
    {
        const size_t along = static_cast<size_t>(m_BandColumns ? m_ScreenHeight : m_ScreenWidth);
        scan->ReserveStripBuffers(along * static_cast<size_t>(m_BandRows) *
                                  static_cast<size_t>(GetBytesPerPixel(m_ColorFormat)));
    }
    else if (!AllocateBand())
    {
        m_BandRows = 0;
        return false;
    }
    s_FrameModeRows = m_BandRows;  // the strips as cut now, for DEKI:STATS
    if (m_BandColumns || m_BandReverse)
    {
        DEKI_LOG_INFO("[Rendering] strips of %d %s, %s, along the display's refresh", static_cast<int>(m_BandRows),
                      m_BandColumns ? "columns" : "rows",
                      m_BandColumns ? (m_BandReverse ? "right to left" : "left to right") : "bottom to top");
    }
    return true;
}

bool DekiRenderSystem::Touches(const std::vector<Deki::Rect>& rects, const Deki::Rect& part)
{
    return std::any_of(
        rects.begin(), rects.end(), [&](const Deki::Rect& r)
        { return r.left < part.right && r.right > part.left && r.top < part.bottom && r.bottom > part.top; });
}

void DekiRenderSystem::CutOutChanged(const std::vector<Deki::Rect>& rects, std::vector<Deki::Rect>& parts)
{
    // A side narrower than this is drawn with the middle: a part of its own
    // costs a walk of the scene.
    constexpr int32_t kLeastSide = 64;
    const size_t count = parts.size();
    for (size_t i = 0; i < count; ++i)
    {
        const Deki::Rect part = parts[i];
        int32_t left = part.right, right = part.left;
        for (const Deki::Rect& r : rects)
        {
            if (r.top < part.bottom && r.bottom > part.top && r.left < part.right && r.right > part.left)
            {
                left = std::min(left, std::max(r.left, part.left));
                right = std::max(right, std::min(r.right, part.right));
            }
        }
        if (right <= left)
        {
            continue;
        }
        left = left - part.left >= kLeastSide ? left : part.left;
        right = part.right - right >= kLeastSide ? right : part.right;
        parts[i] = Deki::Rect{ left, part.top, right, part.bottom };
        if (left > part.left)
        {
            parts.push_back(Deki::Rect{ part.left, part.top, left, part.bottom });
        }
        if (right < part.right)
        {
            parts.push_back(Deki::Rect{ right, part.top, part.right, part.bottom });
        }
    }
}

void DekiRenderSystem::StripParts(const DirtyRegion* changes, const Deki::Rect& strip, const IScanOrderedDisplay* scan,
                                  std::vector<Deki::Rect>& parts) const
{
    parts.clear();
    if (!changes)
    {
        parts.push_back(strip);
        return;
    }
    // What changed in the strip, each change cut to it.
    m_PartScratch.clear();
    Deki::Rect box{ strip.right, strip.bottom, strip.left, strip.top };
    for (const Deki::Rect& r : changes->Rects())
    {
        const Deki::Rect c{ std::max(r.left, strip.left), std::max(r.top, strip.top), std::min(r.right, strip.right),
                            std::min(r.bottom, strip.bottom) };
        if (c.right > c.left && c.bottom > c.top)
        {
            m_PartScratch.push_back(c);
            box = Deki::Rect{ std::min(box.left, c.left), std::min(box.top, c.top), std::max(box.right, c.right),
                              std::max(box.bottom, c.bottom) };
        }
    }
    if (m_PartScratch.empty())
    {
        return;
    }
    if (!(scan && scan->SendsPartOfAStrip()))
    {
        // One part: what changed, at the strip's whole length, since the
        // display may send more of a strip than it is told: a turned panel
        // sends whole panel rows, and a panel sent strips of rows as regions
        // (no scan order: no tear-free sync) sends whole rows of them. What
        // the strip's buffer holds beside the change is another strip's.
        if (scan && m_BandColumns)
        {
            box.top = strip.top;
            box.bottom = strip.bottom;
        }
        else
        {
            box.left = strip.left;
            box.right = strip.right;
        }
        parts.push_back(box);
        return;
    }
    // A display that sends only what it is told: what changed side by side
    // in the strip goes as separate parts, apart along the strip (a widget at
    // one end, a picture at the other), so the space between is not drawn.
    // Changes that overlap along it, or with a gap cheaper to draw than a
    // part costs (m_PartCostPixels), are one part; at most kMaxStripParts.
    const bool columns = m_BandColumns;
    auto from = [columns](const Deki::Rect& r) { return columns ? r.top : r.left; };
    auto to = [columns](const Deki::Rect& r) { return columns ? r.bottom : r.right; };
    std::sort(m_PartScratch.begin(), m_PartScratch.end(),
              [&](const Deki::Rect& x, const Deki::Rect& y) { return from(x) < from(y); });
    const int32_t across = columns ? strip.Width() : strip.Height();
    const int64_t gapCost = across > 0 ? m_PartCostPixels / across : 0;
    for (const Deki::Rect& c : m_PartScratch)
    {
        if (!parts.empty() && from(c) <= to(parts.back()) + gapCost)
        {
            Deki::Rect& p = parts.back();
            p = Deki::Rect{ std::min(p.left, c.left), std::min(p.top, c.top), std::max(p.right, c.right),
                            std::max(p.bottom, c.bottom) };
        }
        else
        {
            parts.push_back(c);
        }
    }
    while (parts.size() > static_cast<size_t>(kMaxStripParts))
    {
        // The two nearest along the strip become one.
        size_t nearest = 0;
        for (size_t n = 1; n + 1 < parts.size(); ++n)
        {
            if (from(parts[n + 1]) - to(parts[n]) < from(parts[nearest + 1]) - to(parts[nearest]))
            {
                nearest = n;
            }
        }
        Deki::Rect& p = parts[nearest];
        const Deki::Rect& q = parts[nearest + 1];
        p = Deki::Rect{ std::min(p.left, q.left), std::min(p.top, q.top), std::max(p.right, q.right),
                        std::max(p.bottom, q.bottom) };
        parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(nearest) + 1);
    }
}

bool DekiRenderSystem::ChangedPart(const DirtyRegion& changes, int32_t top, int32_t bottom, Deki::Rect& part) const
{
    part = Deki::Rect{ m_ScreenWidth, bottom, 0, top };
    for (const Deki::Rect& r : changes.Rects())
    {
        const int32_t l = std::max<int32_t>(r.left, 0), rr = std::min(r.right, m_ScreenWidth);
        if (rr > l && r.bottom > top && r.top < bottom)
        {
            part.left = std::min(part.left, l);
            part.right = std::max(part.right, rr);
            part.top = std::min(part.top, std::max(r.top, top));
            part.bottom = std::max(part.bottom, std::min(r.bottom, bottom));
        }
    }
    return part.right > part.left && part.bottom > part.top;
}

bool DekiRenderSystem::PartWorthTwoCores(const DirtyRegion& changes, const IScanOrderedDisplay* scan) const
{
    if (m_BandRows <= 0)
    {
        return false;
    }
    int64_t rows = 0, area = 0;
    for (int32_t top = 0; top < m_ScreenHeight; top += m_BandRows)
    {
        const Deki::Rect strip{ 0, top, m_ScreenWidth, std::min(m_ScreenHeight, top + m_BandRows) };
        Deki::Rect part;
        if (ChangedPart(changes, strip.top, strip.bottom, part))
        {
            rows += part.Height();
        }
        if (scan && scan->SendsPartOfAStrip())
        {
            StripParts(&changes, strip, scan, m_PartsScratch2);
            for (const Deki::Rect& p : m_PartsScratch2)
            {
                area += static_cast<int64_t>(p.Width()) * p.Height();
            }
        }
    }
    if (rows * 100 < static_cast<int64_t>(m_ScreenHeight) * kTwoCoresFromRows)
    {
        return false;
    }
    // Where the display takes parts of strips, two cores draw the parts one
    // would, half each, after recording the frame: worth it only when that
    // saves more than the recording costs. Otherwise both draw whole rows.
    return !(scan && scan->SendsPartOfAStrip()) || area / 2 + m_RecordCostPixels < area;
}

namespace
{
// Where a recorded frame is said to be that has no memory: not null, which
// is no target at all, and nothing can be read or written there.
constexpr uintptr_t kNoFrame = 64;
}  // namespace

bool DekiRenderSystem::DrawStripsOnTwoCores(Deki::Scene* scene, CameraComponent* camera, IScanOrderedDisplay* scan,
                                            Deki::IDisplay* display, const Deki::Color& clear,
                                            const DirtyRegion* changes, bool planned)
{
    const size_t bpp = static_cast<size_t>(GetBytesPerPixel(m_ColorFormat));
    const size_t pitch = static_cast<size_t>(m_ScreenWidth) * bpp;
    // Nothing writes into the frame recorded, or only what does not blit (and
    // gives the recording up): that needs a whole frame's room, in external
    // memory where there is some. Otherwise an address nothing is ever at, so
    // that a pass that said it would not, and does, stops right there.
    const bool onlyBlits = m_Renderer->DrawsOnlyInBlits(scene);
    if (!onlyBlits && !m_RecordFrame)
    {
        const bool external = Deki::Memory::IsExternalAvailable();
        m_RecordFrame = static_cast<uint8_t*>(Deki::Memory::Allocate(
            pitch * static_cast<size_t>(m_ScreenHeight), external ? Deki::Memory::External : Deki::Memory::Internal));
        if (!m_RecordFrame)
        {
            m_TwoCoresOff = true;
            DEKI_LOG_INFO("[Rendering] strips are drawn one at a time: no memory to record a frame in");
            return false;
        }
    }

    const int32_t strips = (m_ScreenHeight + m_BandRows - 1) / m_BandRows;
    const bool columnsToo = scan && scan->SendsPartOfAStrip();
    // All of its parts first (StripParts): the whole strip, or what changed;
    // strips without changes are neither drawn nor sent. Only a display that
    // takes parts of strips is drawn just their columns.
    m_PlayParts.clear();
    for (int32_t s = 0; s < strips; ++s)
    {
        const int32_t index = m_BandReverse ? strips - 1 - s : s;
        const int32_t top = index * m_BandRows;
        const Deki::Rect strip{ 0, top, m_ScreenWidth, std::min(m_ScreenHeight, top + m_BandRows) };
        StripParts(changes, strip, scan, m_StripParts);
        for (const Deki::Rect& part : m_StripParts)
        {
            m_PlayParts.push_back({ strip, Deki::Rect{ columnsToo ? part.left : 0, part.top,
                                                       columnsToo ? part.right : m_ScreenWidth, part.bottom } });
        }
    }
    // What they cover together: nothing outside it is drawn, so none of it
    // need be recorded.
    Deki::Rect covered{};
    for (const PlayPart& p : m_PlayParts)
    {
        covered = covered.Empty()
                      ? p.part
                      : Deki::Rect{ std::min(covered.left, p.part.left), std::min(covered.top, p.part.top),
                                    std::max(covered.right, p.part.right), std::max(covered.bottom, p.part.bottom) };
    }

    // The frame, recorded: one walk of the scene.
    const bool profiling = RenderProfiler::IsEnabled();
    const uint64_t recordStart = profiling ? RenderProfiler::Now() : 0;
    uint8_t* const target = onlyBlits ? reinterpret_cast<uint8_t*>(kNoFrame) : m_RecordFrame;
    if (!QuadBlit::BeginRecording(target, m_ScreenWidth, m_ScreenHeight, m_ColorFormat))
    {
        return false;
    }
    // One walk of the frame, by the plan made while looking for what changed
    // if there is one: no plan is made for a single walk.
    RenderContext ctx{ camera, target, m_ScreenWidth, m_ScreenHeight, m_ColorFormat };
    if (planned)
    {
        ctx.contentFrame = m_ContentFrame;
    }
    if (covered.Width() < m_ScreenWidth || covered.Height() < m_ScreenHeight)
    {
        ctx.redraw = covered;
    }
    const DeferredClear deferred{ &DekiRenderSystem::ClearFrame, this, &DekiRenderSystem::ClearPixel,
                                  &DekiRenderSystem::ClearColour };
    m_ClearColor = clear;
    m_ClearRects = nullptr;
    m_ClearBuffer = target;
    m_ClearWidth = m_ScreenWidth;
    m_ClearHeight = m_ScreenHeight;
    m_ClearStripPart = ctx.redraw;
    if (m_Renderer->CoversView(ctx))
    {
        // Nothing: every pixel is drawn over.
    }
    else if (m_Renderer->ClearsLazily())
    {
        ctx.clear = &deferred;
    }
    else
    {
        ClearFrame();
    }
    m_Renderer->Render(scene, ctx);
    QuadBlit::RunPendingClear();
    m_ClearBuffer = nullptr;
    m_ClearStripPart = Deki::Rect{};
    const char* why = nullptr;
    const QuadBlit::RecordedFrame* frame = QuadBlit::EndRecording(&why);
    if (profiling)
    {
        RenderProfiler::AddContent(RenderProfiler::kRecord, RenderProfiler::Now() - recordStart, "Record");
    }
    if (!frame)
    {
        if (!m_SaidOneCore)
        {
            m_SaidOneCore = true;
            DEKI_LOG_INFO("[Rendering] strips drawn one at a time for now: %s", why ? why : "?");
        }
        m_TwoCoresWait = 120;  // tried again in a while
        if (++m_ContentFrame == 0)
        {
            m_ContentFrame = 1;  // the strips walk the scene afresh
        }
        return false;
    }

    // Its strips, each on both cores: the upper half of its rows here, the
    // lower half on the other core, into the one buffer, sent as one strip.
    // Redrawn in part, only the rows of a strip that changed.
    const size_t stripBytes = pitch * static_cast<size_t>(m_BandRows);
    if (!m_PlayParts.empty())
    {
        QuadBlit::FetchStrip(*frame, m_PlayParts[0].part);
    }
    bool firstSent = true;
    uint64_t playUs = 0, presentUs = 0;
    // A strip drawn, to be sent once the next one is being drawn: the other
    // core need not wait for that, where the display lends that one's buffer
    // already.
    struct Drawn
    {
        IScanOrderedDisplay* scan;
        ScanStrip strip;
        uint64_t us;
        bool waits;
    } drawn{ scan, {}, 0, false };
    const auto sendDrawn = [](void* context)
    {
        Drawn& d = *static_cast<Drawn*>(context);
        if (!d.waits)
        {
            return;
        }
        const uint64_t start = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
        d.scan->PresentStrip(d.strip);
        d.waits = false;
        d.us += start ? RenderProfiler::Now() - start : 0;
    };
    const bool sendsLater = scan && scan->LendsStripBuffers() && scan->LendsStripAhead();
    for (size_t n = 0; n < m_PlayParts.size(); ++n)
    {
        const Deki::Rect& strip = m_PlayParts[n].strip;
        const Deki::Rect& part = m_PlayParts[n].part;
        const Deki::Rect* const next = n + 1 < m_PlayParts.size() ? &m_PlayParts[n + 1].part : nullptr;
        uint8_t* buffer = scan && scan->LendsStripBuffers() ? scan->GetStripBuffer(stripBytes) : nullptr;
        if (!buffer)
        {
            sendDrawn(&drawn);
            if (!m_BandBuffer && !AllocateBand())
            {
                DEKI_LOG_ERROR("[Rendering] no internal memory for a strip; nothing is drawn");
                return true;
            }
            buffer = m_BandBuffer;
        }
        const uint64_t playStart = profiling ? RenderProfiler::Now() : 0;
        const uint64_t sentBefore = drawn.us;
        QuadBlit::PlayStrip(*frame, buffer + static_cast<size_t>(part.top - strip.top) * pitch, part.top, part.bottom,
                            part.left, part.right, next, sendDrawn, &drawn);
        const uint64_t presentStart = profiling ? RenderProfiler::Now() : 0;
        playUs += presentStart - playStart - (drawn.us - sentBefore);
        if (scan)
        {
            drawn.strip.pixels = buffer;
            drawn.strip.stride = m_ScreenWidth;
            drawn.strip.strip = strip;
            drawn.strip.changed = part;
            drawn.strip.format = m_ColorFormat;
            drawn.strip.firstOfFrame = firstSent;
            drawn.waits = true;
            if (!sendsLater || !next || buffer == m_BandBuffer)
            {
                sendDrawn(&drawn);
            }
        }
        else
        {
            const auto* frameBase = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(buffer) -
                                                                     static_cast<uintptr_t>(strip.top) * pitch);
            display->PresentRegions(frameBase, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, &part, 1);
            presentUs += profiling ? RenderProfiler::Now() - presentStart : 0;
        }
        firstSent = false;
    }
    presentUs += drawn.us;
    QuadBlit::FlushPlayStats();
    if (scan && !firstSent)
    {
        scan->EndStrips();
    }
    if (profiling)
    {
        RenderProfiler::AddContent(RenderProfiler::kPlay, playUs, "Strips, on two cores");
        RenderProfiler::AddContent(RenderProfiler::kPresent, presentUs, "Present");
    }
    return true;
}

bool DekiRenderSystem::AllocateBand()
{
    // A strip of rows is the screen's width; a strip of columns its height.
    const size_t pixels = m_BandColumns ? static_cast<size_t>(m_ScreenHeight) * static_cast<size_t>(m_BandRows)
                                        : static_cast<size_t>(m_ScreenWidth) * static_cast<size_t>(m_BandRows);
    const size_t bytes = pixels * static_cast<size_t>(GetBytesPerPixel(m_ColorFormat));
    m_BandBuffer = static_cast<uint8_t*>(Deki::Memory::Allocate(bytes, Deki::Memory::Internal));
    return m_BandBuffer != nullptr;
}

void DekiRenderSystem::FreeBand()
{
    if (m_BandBuffer)
    {
        Deki::Memory::Free(m_BandBuffer);
        m_BandBuffer = nullptr;
    }
    if (m_RecordFrame)
    {
        Deki::Memory::Free(m_RecordFrame);
        m_RecordFrame = nullptr;
    }
    m_BandRows = 0;
    FreeWholeFrame();
}

void DekiRenderSystem::ResetHistory()
{
    m_Owed.clear();
    m_HaveClearColor = false;
    m_ForceFull = true;
    m_PresentCount = -1;
}

void DekiRenderSystem::SetRedrawChanges(bool enabled)
{
    m_RedrawChanges = enabled;
    ResetHistory();
}

const Deki::Rect* DekiRenderSystem::GetPresentRects(int32_t* count) const
{
    if (count)
    {
        *count = m_PresentCount;
    }
    return m_PresentCount > 0 ? m_PresentRects.data() : nullptr;
}

void DekiRenderSystem::RenderToBuffer(Deki::Scene* scene, Deki::ICamera* camera, uint8_t* buffer, int32_t width,
                                      int32_t height, Deki::ColorFormat format)
{
    RenderToBufferStatic(scene, camera, buffer, width, height, format);
}

void DekiRenderSystem::RenderToBufferStatic(Deki::Scene* scene, Deki::ICamera* camera, uint8_t* buffer, int32_t width,
                                            int32_t height, Deki::ColorFormat format)
{
    if (!scene || !camera || !buffer)
    {
        return;
    }

    DekiRenderer* renderer = Deki::Engine::GetInstance().GetRenderSystem()->GetRenderer();
    if (!renderer)
    {
        return;
    }

    // Safe cast: every ICamera in this package is a CameraComponent.
    RenderContext ctx{ static_cast<CameraComponent*>(camera), buffer, width, height, format };
    renderer->Render(scene, ctx);
}

void DekiRenderSystem::ClearRect(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t r, uint8_t g, uint8_t b)
{
    if (!m_RenderBuffer)
    {
        return;
    }
    FillRect(m_RenderBuffer, m_ScreenWidth, m_ScreenHeight, m_ColorFormat, x, y, w, h, r, g, b);
}

void DekiRenderSystem::ClearFrame()
{
    uint8_t pixel[4];
    WritePixel(pixel, m_ColorFormat, m_ClearColor.r, m_ClearColor.g, m_ClearColor.b);
    ClearFrameWith(pixel);
}

void DekiRenderSystem::ClearFrameWith(const uint8_t* pixel)
{
    const uint64_t clearStart = RenderProfiler::IsEnabled() ? RenderProfiler::Now() : 0;
    uint8_t* const target = m_ClearBuffer ? m_ClearBuffer : m_RenderBuffer;
    const int32_t w = m_ClearBuffer ? m_ClearWidth : m_ScreenWidth;
    const int32_t h = m_ClearBuffer ? m_ClearHeight : m_ScreenHeight;
    // One rectangle, unless a region lists them.
    const Deki::Rect all =
        m_ClearBuffer && !m_ClearStripPart.Empty() ? m_ClearStripPart : Deki::Rect{ 0, 0, w, h };
    if (target && QuadBlit::IsRecording(target))
    {
        // Kept among the frame's blits, drawn when its strips are.
        if (!m_ClearRects)
        {
            QuadBlit::RecordFill(all.left, all.top, all.right, all.bottom, pixel);
        }
        else
        {
            for (const Deki::Rect& r : m_ClearRects->Rects())
            {
                QuadBlit::RecordFill(r.left, r.top, r.right, r.bottom, pixel);
            }
        }
    }
    else if (target)
    {
        if (!m_ClearRects)
        {
            FillRect(target, w, h, m_ColorFormat, all.left, all.top, all.Width(), all.Height(), pixel);
        }
        else
        {
            for (const Deki::Rect& r : m_ClearRects->Rects())
            {
                FillRect(target, w, h, m_ColorFormat, r.left, r.top, r.Width(), r.Height(), pixel);
            }
        }
    }
    if (RenderProfiler::IsEnabled())
    {
        RenderProfiler::AddContent(RenderProfiler::kClear, RenderProfiler::Now() - clearStart);
    }
}

void DekiRenderSystem::ClearFrame(void* owner)
{
    static_cast<DekiRenderSystem*>(owner)->ClearFrame();
}

bool DekiRenderSystem::ClearPixel(void* owner, uint8_t* out)
{
    // Only a clear of the whole frame, or of a strip's part, which a pass
    // that takes it writes all of: nothing else of the strip is looked at.
    const DekiRenderSystem* self = static_cast<const DekiRenderSystem*>(owner);
    if ((!self->m_RenderBuffer && !self->m_ClearBuffer) || self->m_ClearRects)
    {
        return false;
    }
    WritePixel(out, self->m_ColorFormat, self->m_ClearColor.r, self->m_ClearColor.g, self->m_ClearColor.b);
    return true;
}

bool DekiRenderSystem::ClearColour(void* owner, uint8_t* out)
{
    const DekiRenderSystem* self = static_cast<const DekiRenderSystem*>(owner);
    if (!self->m_RenderBuffer && !self->m_ClearBuffer)
    {
        return false;
    }
    WritePixel(out, self->m_ColorFormat, self->m_ClearColor.r, self->m_ClearColor.g, self->m_ClearColor.b);
    return true;
}

void DekiRenderSystem::ClearBuffer(uint8_t r, uint8_t g, uint8_t b)
{
    ClearRect(0, 0, m_ScreenWidth, m_ScreenHeight, r, g, b);
}

void DekiRenderSystem::ClearBuffer(const Deki::Color& color)
{
    ClearBuffer(color.r, color.g, color.b);
}

DEKI_FAST_ATTR void DekiRenderSystem::GetPixel(int32_t x, int32_t y, uint8_t* r, uint8_t* g, uint8_t* b) const
{
    const uint8_t* frame = GetFrameBuffer();
    if (!frame || !r || !g || !b)
    {
        if (r)
        {
            *r = 0;
        }
        if (g)
        {
            *g = 0;
        }
        if (b)
        {
            *b = 0;
        }
        return;
    }

    if (x < 0 || x >= m_ScreenWidth || y < 0 || y >= m_ScreenHeight)
    {
        *r = *g = *b = 0;
        return;
    }

    switch (m_ColorFormat)
    {
        case Deki::ColorFormat::RGB565:
        {
            size_t pixel_index = (y * m_ScreenWidth + x) * 2;
            DekiPixel::UnpackRGB565(DekiPixel::Load565(frame + pixel_index), *r, *g, *b);
            break;
        }
        case Deki::ColorFormat::RGB888:
        {
            size_t pixel_index = (y * m_ScreenWidth + x) * 3;
            *r = frame[pixel_index];
            *g = frame[pixel_index + 1];
            *b = frame[pixel_index + 2];
            break;
        }
        case Deki::ColorFormat::ARGB8888:
        {
            size_t pixel_index = (y * m_ScreenWidth + x) * 4;
            uint32_t pixel = *reinterpret_cast<const uint32_t*>(frame + pixel_index);
            *r = (pixel >> 16) & 0xFF;
            *g = (pixel >> 8) & 0xFF;
            *b = pixel & 0xFF;
            break;
        }
        case Deki::ColorFormat::RGB565A8:
        {
            size_t pixel_index = (y * m_ScreenWidth + x) * 3;
            DekiPixel::UnpackRGB565(DekiPixel::Load565(frame + pixel_index), *r, *g, *b);
            break;
        }
    }
}

DEKI_FAST_ATTR Deki::Color DekiRenderSystem::GetPixel(int32_t x, int32_t y) const
{
    uint8_t r, g, b;
    GetPixel(x, y, &r, &g, &b);
    return Deki::Color(r, g, b);
}

int DekiRenderSystem::GetBytesPerPixelOf(Deki::ColorFormat format)
{
    switch (format)
    {
        case Deki::ColorFormat::RGB565: return 2;
        case Deki::ColorFormat::RGB888: return 3;
        case Deki::ColorFormat::ARGB8888: return 4;
        case Deki::ColorFormat::RGB565A8: return 3;
    }
    return 2;
}

}  // namespace DekiRendering
