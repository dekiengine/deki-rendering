#pragma once

#include <cstdint>

#include <deki/Engine.h>  // ColorFormat
#include <deki/providers/IDisplay.h>
#include <deki/providers/Rect.h>

#include "DekiRenderingPackage.h"  // DEKI_RENDERING_API

namespace DekiRendering
{

/// The order a panel refreshes its pixels in, as the screen sees it. A panel
/// refreshes its own rows one after another; shown turned, its rows are the
/// screen's columns.
enum class ScanOrder : uint8_t
{
    RowsDown,      // top row first: every panel shown the way it is built
    RowsUp,        // bottom row first: a panel shown upside down
    ColumnsRight,  // left column first: a panel shown turned
    ColumnsLeft,   // right column first: a panel shown turned the other way
};

/// One strip of a frame for PresentStrip.
struct ScanStrip
{
    /// The whole strip's pixels: its top-left one first, its rows `stride`
    /// pixels apart.
    const uint8_t* pixels = nullptr;
    int32_t stride = 0;
    /// Where the strip is on the screen (half-open).
    Deki::Rect strip{};
    /// What changed, inside `strip`: what must reach the panel. A display may
    /// send more of the strip than this, never less.
    Deki::Rect changed{};
    Deki::ColorFormat format = Deki::ColorFormat::RGB565;
    /// The first strip sent this frame: a display that waits for its panel's
    /// refresh waits before this one.
    bool firstOfFrame = false;
};

/// A display that wants frames drawn in strips cut along its panel's
/// refresh, so that each strip reaches the panel before the refresh does and
/// the panel never shows part of one frame and part of the next.
///
/// A display offers it with RegisterScanOrderedDisplay. While it does,
/// DekiRenderSystem cuts strips along GetScanOrder() in the order the panel
/// refreshes, and sends each one with PresentStrip instead of
/// IDisplay::PresentRegions. This lives here rather than on Deki::IDisplay so
/// that the engine's interface, which every package is built against, does
/// not change.
class IScanOrderedDisplay
{
public:
    virtual ScanOrder GetScanOrder() const = 0;

    /// Sends what changed of one strip. Strips arrive in the scan order;
    /// those with nothing changed are not sent at all.
    virtual void PresentStrip(const ScanStrip& strip) = 0;

    /// The frame's last strip has been sent (called only when one was): a
    /// display that puts strips together into frames shows the frame now.
    virtual void EndStrips() {}

    /// The most pixels a strip can hold and still go out at full speed, or 0
    /// for any: a display that copies strips into memory it has little of
    /// says what it could get, and strips are cut no bigger from the next
    /// frame on.
    virtual int32_t GetMaxStripPixels() const { return 0; }

    /// Whether the display lends the buffers strips are drawn in
    /// (GetStripBuffer). The default is no.
    virtual bool LendsStripBuffers() const { return false; }

    /// Whether GetStripBuffer may be asked for the next strip's buffer while
    /// the one before is still being drawn, its PresentStrip to come: two are
    /// then lent at once, and come back in the order they were lent. The
    /// default is no.
    virtual bool LendsStripAhead() const { return false; }

    /// Whether the display sends only the part of a strip it is told
    /// (ScanStrip::changed), of any width: a strip that changed in part is
    /// then drawn only there. The default is no: a panel sent whole rows of
    /// it (or whole columns, for strips of columns) is drawn them whole.
    virtual bool SendsPartOfAStrip() const { return false; }

    /// A buffer of `bytes` to draw the next strip in, which that strip's
    /// PresentStrip then takes as it is, with no copy; or null: draw it in
    /// your own. Every one lent comes back through PresentStrip, a strip with
    /// nothing changed included. It holds what was last drawn in it, so a
    /// renderer may clear only that.
    virtual uint8_t* GetStripBuffer(size_t bytes)
    {
        (void)bytes;
        return nullptr;
    }

    /// Takes the memory for the strips GetStripBuffer will lend, of `bytes`
    /// each, now: the renderer calls it as it chooses its strips, before the
    /// game starts, so a package that starts later (a WiFi link takes about
    /// 100 KB of internal RAM) cannot leave too little for them. Lends none.
    virtual void ReserveStripBuffers(size_t bytes) { (void)bytes; }

    /// A frame of `bytes` to draw a whole frame in (one that cannot be drawn
    /// in strips, a 3D scene's), which the next Present or PresentRegions of
    /// it takes as it is, with no copy, one with nothing to send included; or
    /// null: draw it in your own. It holds a frame drawn before, not the last
    /// one, so it is asked for only when every pixel is drawn anew.
    virtual uint8_t* LendFrame(size_t bytes)
    {
        (void)bytes;
        return nullptr;
    }

    /// Whether MovePixels can work: the display keeps the frame it shows and
    /// puts the next one together somewhere else. The default is no.
    virtual bool MovesPixels() const { return false; }

    /// Before a frame's first strip: makes the next frame's pixels of `dest`
    /// the shown frame's pixels of `dest` less (dx, dy), for a block that
    /// only moved (a page sliding in). `dest` and the place it is read from
    /// are inside the screen. The frame has begun: strips that follow are
    /// sent with firstOfFrame false and may draw over the block, and
    /// EndStrips shows it, with or without strips. False when it cannot
    /// (nothing has begun): the block is then drawn as any other change.
    virtual bool MovePixels(const Deki::Rect& dest, int32_t dx, int32_t dy)
    {
        (void)dest;
        (void)dx;
        (void)dy;
        return false;
    }

    /// MovePixels for `count` blocks that all moved by the same (the rows of a
    /// list that scrolls), as one first step of the frame: all of them or, when
    /// it says false, none. They may overlap. The default moves one block and
    /// no more, so a display that knows only MovePixels gets a list drawn.
    virtual bool MoveBlocks(const Deki::Rect* dests, int32_t count, int32_t dx, int32_t dy)
    {
        return count == 1 && MovePixels(dests[0], dx, dy);
    }

    /// Copies the shown frame's pixels of `part` (half-open, on the screen) to
    /// `into`, its rows `strideBytes` apart: a strip that only gets something
    /// new on top starts from them. False when it cannot, the default; the
    /// strip is then drawn from the bottom up.
    virtual bool ReadShown(const Deki::Rect& part, uint8_t* into, size_t strideBytes)
    {
        (void)part;
        (void)into;
        (void)strideBytes;
        return false;
    }

    /// Frames are drawn whole and sent with Present or PresentRegions, not
    /// PresentStrip. Called once rendering is set up, before a scene loads:
    /// a display that sends whole frames through buffers of its own makes them
    /// now, while the memory is still there.
    virtual void WillPresentWholeFrames() {}

protected:
    ~IScanOrderedDisplay() = default;
};

/// Offers `scan` for `display`, or withdraws it (`scan` null). One display at
/// a time; a display withdraws itself before it goes.
DEKI_RENDERING_API void RegisterScanOrderedDisplay(Deki::IDisplay* display, IScanOrderedDisplay* scan);

/// What `display` offers, or null.
DEKI_RENDERING_API IScanOrderedDisplay* FindScanOrderedDisplay(const Deki::IDisplay* display);

}  // namespace DekiRendering
