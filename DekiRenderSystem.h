#pragma once
#include <cstdint>
#include <vector>

#include <deki/Engine.h>
#include <deki/Color.h>
#include "DirtyRegion.h"
#include "RenderingProjectSettings.h"
#include "ScanOrderedDisplay.h"
#include <deki/providers/IRenderSystem.h>

namespace Deki
{
class Object;
}

namespace DekiRendering
{
class CameraComponent;
class DekiRenderer;

class DekiRenderSystem : public Deki::IRenderSystem
{
private:
    uint8_t* m_RenderBuffer;
    int32_t m_ScreenWidth;
    int32_t m_ScreenHeight;
    Deki::ColorFormat m_ColorFormat;
    bool m_OwnsBuffer = true;
    // The display whose buffer adoption was last tried. Adoption is tried once
    // per display, so Render() does not re-query while it owns its buffer.
    class Deki::IDisplay* m_AdoptionCheckedDisplay = nullptr;

    // Active renderer. Not owned; the caller manages its lifetime.
    DekiRenderer* m_Renderer = nullptr;

    // What the next frame must know of the last: MarkAllDirty, the clear the
    // last frame used, and what this frame sends (GetPresentRects).
    bool m_ForceFull = true;
    Deki::Color m_LastClearColor;
    bool m_LastClearEveryFrame = true;
    bool m_HaveClearColor = false;
    Deki::Color m_ClearColor;
    /// The frame strips made, where the display keeps it to be read: null
    /// but in an editor asked to draw in strips.
    static const uint8_t* FrameOfStrips();
    const DirtyRegion* m_ClearRects = nullptr;
    // The clear of a strip drawn across part of it, all that is looked at:
    // empty for the whole strip.
    Deki::Rect m_ClearStripPart;
    // What the clear writes: a strip's buffer and size while one is drawn,
    // the frame (m_RenderBuffer) when null.
    uint8_t* m_ClearBuffer = nullptr;
    int32_t m_ClearWidth = 0;
    int32_t m_ClearHeight = 0;
    std::vector<Deki::Rect> m_PresentRects;
    int32_t m_PresentCount = -1;
    // Forgets all of it: the next frame is drawn and sent whole.
    void ResetHistory();

    // ---- redrawing only what changed (RenderingProjectSettings::redrawChanges) ----
    // Before anything is drawn, the renderer says where the frame differs
    // from the last (DekiRenderer::FindChanges). Whole frames: only those
    // parts of the buffer are cleared and drawn, and only this frame's
    // changes are sent. A display that alternates buffers hands back one
    // holding an older frame, so each buffer is owed every change since it was
    // last drawn into. Strips: only strips with changes are drawn and sent,
    // each only across them. Past kRedrawWholeAbove of the screen, or when
    // the renderer cannot tell, the frame is drawn whole as usual.
    static constexpr int32_t kRedrawWholeAbove = 75;  // percent of the screen; a policy
    static constexpr int32_t kRedrawAlign = 4;        // part alignment in px: pairs of rows and columns
    // Each part redrawn replays the frame's plan and has each render pass
    // draw again: measured on a board, about what drawing 2000 more pixels
    // costs. Parts closer than that are drawn as one. A policy
    // (SetPartCostPixels).
    static constexpr int64_t kPartCostPixels = 2048;
    int64_t m_PartCostPixels = kPartCostPixels;
    bool m_RedrawChanges = false;
    struct OwedBuffer
    {
        const uint8_t* buffer = nullptr;
        DirtyRegion owed;  // what changed since it was last drawn into
    };
    std::vector<OwedBuffer> m_Owed;
    DirtyRegion m_Changed;        // this frame's changes, from FindChanges
    DirtyRegion m_RedrawScratch;  // what the buffer drawn now needs
    DirtyRegion m_ClearPart;      // the clear of one part
    // The frame's changes, or null when they are unknown (the setting is off,
    // the camera keeps its last frame, the renderer cannot tell).
    const DirtyRegion* FindFrameChanges(Deki::Scene* scene, CameraComponent* camera, bool clearChanged,
                                        bool scrollable = false, bool movable = false);
    // Moves the frame's pixels by (dx, dy), for a camera that only scrolled.
    void ScrollFrame(int32_t dx, int32_t dy);
    std::vector<Deki::Rect> m_ScrollKeep;  // a row's pinned columns, as ScrollFrame copies it
    std::vector<uint8_t> m_ScrollRow;      // a row moved only across goes through this
    bool MostOfScreen(const DirtyRegion& region) const;
    // Whole frames drawn only where they changed. False: draw it as usual.
    bool RenderChanges(Deki::Scene* scene, CameraComponent* camera);

    // ---- 2D on a GPU (QuadBlit::BlitSink) ----
    // Where a sink is registered and takes the frame, the whole frame is
    // drawn into it: the clear is the sink's, the buffer starts empty
    // (transparent) and collects only what is written into it directly, which
    // the display composes over the sink's frame as it presents. False: draw
    // it on the CPU as usual.
    bool RenderOnSink(Deki::Scene* scene, CameraComponent* camera);

    // ---- strip rendering (RenderingProjectSettings::bandRows) ----
    // With bandRows set there is no framebuffer: each frame is drawn a strip
    // of rows at a time into m_BandBuffer, in internal RAM, and each strip is
    // sent to the display before the next is drawn.
    //
    // A display that offers IScanOrderedDisplay has its strips cut along its
    // panel's refresh instead: strips of columns where the panel is shown
    // turned, in the order the panel refreshes them, each sent with
    // PresentStrip. bandRows is then the strip's width.
    //
    // Everything whole frames do, strips do too:
    // - redrawing only what changed: a strip with nothing changed is neither
    //   drawn nor sent, and one with changes only across them;
    // - a camera that does not clear: the frame is kept in m_WholeFrame,
    //   each strip read from it before drawing and written back after;
    // - screenshots: RequestFrameCapture() copies the next frame's strips
    //   into m_WholeFrame, which GetFrameBuffer() then returns;
    // - a renderer or pass that cannot draw in strips (DrawsInStrips): whole
    //   frames are drawn into m_WholeFrame while it cannot.
    int32_t m_BandRows = 0;       // a strip's rows, or its columns
    bool m_BandColumns = false;   // strips of columns
    bool m_BandReverse = false;   // the last strip first (the panel refreshes from there)
    int32_t m_BandAsked = 0;      // what SetBandRows was asked for, before rounding
    int32_t m_BandMaxPixels = 0;  // the scan-ordered display's GetMaxStripPixels when cut
    uint8_t* m_BandBuffer = nullptr;
    uint32_t m_ContentFrame = 0;
    bool m_BandWarned = false;
    // A whole frame, in external memory where there is some, allocated only
    // while something needs it and freed the first frame nothing does.
    uint8_t* m_WholeFrame = nullptr;
    bool m_WholeFrameHolds = false;  // holds the frame last drawn
    // This frame's buffer, lent by the display (IScanOrderedDisplay::LendFrame)
    // in place of m_WholeFrame, until it is presented.
    uint8_t* m_LentFrame = nullptr;
    bool m_WholeFrames = false;  // drawing whole frames into it (DrawsInStrips said no)
    bool m_WholeFrameWarned = false;
    uint32_t m_CaptureSeen = 0;
    bool AllocateBand();
    void FreeBand();
    // Where the platform has a core to spare (QuadBlit::GetParallelRows): the
    // frame recorded once, walking the scene once, and each strip drawn from
    // the recording on both cores, half its rows each. False, having drawn
    // nothing, when it cannot be (something writes the frame other than by
    // blits); the strips are then drawn as before. With `changes`, a frame
    // redrawn in part: only the rows of each strip that changed are drawn
    // and sent, and strips without changes not at all, and only what lies in
    // them is recorded. `planned` once FindChanges went over this frame.
    bool DrawStripsOnTwoCores(Deki::Scene* scene, CameraComponent* camera, IScanOrderedDisplay* scan,
                              Deki::IDisplay* display, const Deki::Color& clear, const DirtyRegion* changes,
                              bool planned);
    // The part of strip rows [top, bottom) that `changes` touches, as one
    // rect: false when it touches none.
    bool ChangedPart(const DirtyRegion& changes, int32_t top, int32_t bottom, Deki::Rect& part) const;
    // A frame redrawn in part goes to two cores once the rows to draw reach
    // this share of the screen: below it, the walk of the scene recording
    // costs takes more than the second core saves. Where the display takes
    // part of a strip, two cores draw only the parts too, half each, after
    // recording the frame (about kRecordCostPixels of drawing): only when
    // that is less than one core drawing them. Policies.
    static constexpr int32_t kTwoCoresFromRows = 12;  // percent of the screen's rows
    // Frames redrawn in part go to two cores only when asked (off by
    // default): on the Elecrow 9" (ESP32-P4) the second core playing them
    // back, frame after frame while something moves, made the panel's
    // brightness flicker; one core drawing the same pixels did not.
    bool m_TwoCoresForParts = false;
    static constexpr int64_t kRecordCostPixels = 32768;
    int64_t m_RecordCostPixels = kRecordCostPixels;  // SetRecordCostPixels
    bool PartWorthTwoCores(const DirtyRegion& changes, const IScanOrderedDisplay* scan) const;
    // Whether any of `rects` lies on `part`.
    static bool Touches(const std::vector<Deki::Rect>& rects, const Deki::Rect& part);
    // Cuts each of `parts` in up to three across, so that what `rects` hold
    // of it is a part of its own.
    static void CutOutChanged(const std::vector<Deki::Rect>& rects, std::vector<Deki::Rect>& parts);
    // The parts of `strip` to draw and send: the whole strip without
    // `changes`; otherwise what changed in it (nothing: none), as one part,
    // at the strip's whole length unless the display sends only what it is
    // told; and for such a display, what changed apart along the strip as
    // separate parts, at most kMaxStripParts, gaps cheaper to draw than a
    // part (m_PartCostPixels) drawn with them.
    void StripParts(const DirtyRegion* changes, const Deki::Rect& strip, const IScanOrderedDisplay* scan,
                    std::vector<Deki::Rect>& parts) const;
    static constexpr int32_t kMaxStripParts = 4;
    std::vector<Deki::Rect> m_StripParts;            // this strip's, reused
    struct PlayPart
    {
        Deki::Rect strip, part;
    };
    // A frame's on two cores, reused
    std::vector<PlayPart> m_PlayParts;
    // Every part of the frame in the order it is drawn, and the strip it is of.
    struct FramePart
    {
        Deki::Rect strip;
        Deki::Rect part;
    };
    std::vector<FramePart> m_FrameParts;
    mutable std::vector<Deki::Rect> m_PartScratch;   // StripParts' changes in the strip
    mutable std::vector<Deki::Rect> m_PartsScratch2; // PartWorthTwoCores' parts
    uint8_t* m_RecordFrame = nullptr;  // the stand-in frame recorded into, in external memory
    int32_t m_TwoCoresWait = 0;        // frames before recording is tried again, after one could not be
    bool m_TwoCoresOff = false;        // no memory for the recording
    bool m_SaidOneCore = false;
    void RenderBands(Deki::Scene* scene, CameraComponent* camera, bool capture);
    uint8_t* EnsureWholeFrame(const Deki::Color& clear);
    void FreeWholeFrame();
    bool TakeCaptureRequest();
    // True when the camera's clear colour or clearEveryFrame differs from
    // the last frame's (what was not drawn is then something else); notes it.
    bool ClearChanged(const CameraComponent& camera);
    // The whole frame's clear, made here or left to the renderer
    // (DeferredClear): m_ClearRects null clears all of it.
    void ClearFrame();
    static void ClearFrame(void* owner);
    // The same with `pixel`, one pixel of the frame's format.
    void ClearFrameWith(const uint8_t* pixel);
    // The clear's pixel, for a pass that takes it (DeferredClear::pixel).
    static bool ClearPixel(void* owner, uint8_t* out);
    // The same, whatever the clear covers (DeferredClear::colour).
    static bool ClearColour(void* owner, uint8_t* out);

public:
    DekiRenderSystem();
    ~DekiRenderSystem() override;
    bool Setup(int32_t width, int32_t height, Deki::ColorFormat format) override;
    /// Switches to the display's own buffer when it has one of our size.
    /// Returns true when the render buffer now points at the display's.
    bool TryAdoptDisplayBuffer();
    void Render(Deki::Scene* currentScene) override;
    void ClearBuffer(uint8_t r, uint8_t g, uint8_t b);
    void ClearBuffer(const Deki::Color& color);
    /// Fills [x, x+w) x [y, y+h) of the framebuffer, clipped, with a colour.
    void ClearRect(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t r, uint8_t g, uint8_t b);

    // Redrawing only what changed. Setup() reads the project setting; hosts
    // and tests can set it here. The next frame is whole.
    void SetRedrawChanges(bool enabled);
    bool IsRedrawingChanges() const { return m_RedrawChanges; }
    /// Changed parts are drawn as one where that adds no more than this many
    /// pixels (kPartCostPixels unless set); 0 merges only what costs nothing.
    void SetPartCostPixels(int64_t pixels) { m_PartCostPixels = pixels; }
    // What recording a frame for two cores costs, as pixels drawn: a frame
    // redrawn in parts goes to two cores only when that saves more. A policy;
    // tests set it to 0.
    void SetRecordCostPixels(int64_t pixels) { m_RecordCostPixels = pixels; }
    // Whether frames redrawn in part may be drawn on two cores (off by
    // default; see m_TwoCoresForParts). Setup reads it from the project
    // (RenderingProjectSettings::changesOnTwoCores). Whole frames go to two cores where
    // the platform has one either way.
    void SetTwoCoresForParts(bool on) { m_TwoCoresForParts = on; }
    void MarkAllDirty() override { m_ForceFull = true; }

    // Strip rendering. Setup() reads the project setting on a device (the
    // editor ignores it); hosts and tests can set it here, after Setup. 0
    // renders whole frames. Returns false when the strip cannot be allocated.
    // Strips run along the scan order the display offers
    // (FindScanOrderedDisplay), read here: rows, a whole number of pairs of
    // them, or columns, a whole number of eights of them (the ordered
    // dither's tile), so a strip never moves the dither pattern.
    bool SetBandRows(int32_t rows);
    int32_t GetBandRows() const { return m_BandRows; }
    bool IsBandColumns() const { return m_BandColumns; }

    /// Whole frames or strips, as Setup decides it from frameMode. Auto
    /// chooses whole frames when a framebuffer of `frameBytes` fits in
    /// `freeInternal` with kInternalHeadroom to spare for the game, and strips
    /// otherwise; a display that cannot take part of a frame always gets
    /// whole frames. `rows` 0: whole frames.
    struct FrameChoice
    {
        int32_t rows;
        enum class Why : uint8_t
        {
            Chosen,        // WholeFrames or Strips in the project settings
            Fits,          // Auto: the framebuffer fits in internal RAM
            DoesNotFit,    // Auto: it does not
            WholeDisplay,  // Auto: the display takes only whole frames
            Editor,        // the editor always draws whole frames
        } why;
    };
    static constexpr size_t kInternalHeadroom = 64 * 1024;
    static FrameChoice ChooseFrameMode(FrameMode mode, int32_t rows, size_t frameBytes, size_t freeInternal,
                                       bool displayTakesPartialFrames);
    /// The last Setup's choice and its reason, as one line for the log; and
    /// the strip height it chose (0: whole frames), for DEKI:STATS.
    static const char* LastFrameModeNote();
    static int32_t LastFrameModeRows();

private:
    static void NoteFrameChoice(const FrameChoice& choice, size_t frameBytes, size_t freeInternal);

public:
    /// True while strips are set but the renderer cannot draw in them, so
    /// whole frames are drawn instead.
    bool IsDrawingWholeFrames() const { return m_BandRows > 0 && m_WholeFrames; }
    const Deki::Rect* GetPresentRects(int32_t* count) const override;

    /// Asks every render system drawing in strips to also put its next frame
    /// together whole, for a screenshot: GetFrameBuffer() returns it after
    /// that frame, until the frame after. Costs one frame's copy into
    /// external memory, once. Whole frames need nothing: GetFrameBuffer()
    /// always has one. Safe from any task.
    static void RequestFrameCapture();

    void SetRenderer(DekiRenderer* renderer) override { m_Renderer = renderer; }
    DekiRenderer* GetRenderer() const override { return m_Renderer; }

    // For external systems such as the HAL. In strips there is a whole frame
    // only after RequestFrameCapture(), while the camera does not clear, or
    // while whole frames are drawn instead; otherwise null.
    const uint8_t* GetFrameBuffer() const override
    {
        if (m_BandRows > 0)
        {
            if (m_LentFrame)
            {
                return m_LentFrame;
            }
            return m_WholeFrameHolds ? m_WholeFrame : FrameOfStrips();
        }
        return m_RenderBuffer;
    }
    int32_t GetScreenWidth() const override { return m_ScreenWidth; }
    int32_t GetScreenHeight() const override { return m_ScreenHeight; }
    Deki::ColorFormat GetColorFormat() const override { return m_ColorFormat; }

    void GetPixel(int32_t x, int32_t y, uint8_t* r, uint8_t* g, uint8_t* b) const;
    Deki::Color GetPixel(int32_t x, int32_t y) const;

    int GetBytesPerPixel(Deki::ColorFormat format) { return GetBytesPerPixelOf(format); }
    static int GetBytesPerPixelOf(Deki::ColorFormat format);

    // Deki::IRenderSystem: calls RenderToBufferStatic.
    void RenderToBuffer(Deki::Scene* scene, Deki::ICamera* camera, uint8_t* buffer, int32_t width, int32_t height,
                        Deki::ColorFormat format) override;

    // Renders `scene` through `camera` into `buffer` with the engine's active
    // renderer.
    static void RenderToBufferStatic(Deki::Scene* scene, Deki::ICamera* camera, uint8_t* buffer, int32_t width,
                                     int32_t height, Deki::ColorFormat format);
};

}  // namespace DekiRendering
