#pragma once

#include "../ScanOrderedDisplay.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deki/providers/IDisplay.h>
#include <vector>

namespace DekiRendering
{

/// The display of an editor asked to draw in strips (DEKI_RENDER_STRIPS=<rows>
/// with --render-scenes), as a device with little fast memory does: it takes
/// part of a strip, lends the buffer strips are drawn in and keeps the frame
/// they make. A frame drawn in strips, or only where it changed, can then be
/// compared with the same frame drawn whole. What a strip's buffer holds
/// where nothing was drawn is garbage, and shows if it is ever sent.
class StripKeeper final : public Deki::IDisplay, public IScanOrderedDisplay
{
public:
    /// How many rows were asked for: 0 for none.
    static int32_t Asked()
    {
        static const int32_t s_Rows = []
        {
            const char* const rows = std::getenv("DEKI_RENDER_STRIPS");
            return rows ? static_cast<int32_t>(std::max(0, std::atoi(rows))) : 0;
        }();
        return s_Rows;
    }
    /// The display, or null when no strips were asked for.
    static StripKeeper* Current()
    {
        if (Asked() <= 0)
        {
            // Not even made: it would take the place of the display strips
            // are registered for.
            return nullptr;
        }
        static StripKeeper s_Keeper;
        return &s_Keeper;
    }

    void Resize(int32_t width, int32_t height, Deki::ColorFormat format)
    {
        m_Width = width;
        m_Height = height;
        m_Format = format;
        m_PixelBytes = Deki::FrameBufferBytes(format, 1, 1);
        m_Frame.assign(static_cast<size_t>(width) * height * m_PixelBytes, 0);
    }
    const uint8_t* Frame() const { return m_Frame.empty() ? nullptr : m_Frame.data(); }
    /// Pixels sent since the last call.
    int64_t TakeSent()
    {
        const int64_t sent = m_Sent;
        m_Sent = 0;
        return sent;
    }

    ScanOrder GetScanOrder() const override { return ScanOrder::RowsDown; }
    bool SendsPartOfAStrip() const override { return true; }
    bool LendsStripBuffers() const override { return true; }
    bool LendsStripAhead() const override { return true; }
    uint8_t* GetStripBuffer(size_t bytes) override
    {
        std::vector<uint8_t>& strip = m_Strips[m_NextStrip];
        m_NextStrip ^= 1;
        strip.resize(bytes);
        std::memset(strip.data(), 0xA5, bytes);
        return strip.data();
    }
    void PresentStrip(const ScanStrip& s) override
    {
        const int32_t width = s.changed.right - s.changed.left;
        for (int32_t y = s.changed.top; y < s.changed.bottom && width > 0; ++y)
        {
            const size_t from = static_cast<size_t>(y - s.strip.top) * s.stride + (s.changed.left - s.strip.left);
            const size_t to = static_cast<size_t>(y) * m_Width + s.changed.left;
            std::memcpy(m_Frame.data() + to * m_PixelBytes, s.pixels + from * m_PixelBytes,
                        static_cast<size_t>(width) * m_PixelBytes);
            m_Sent += width;
        }
    }

    bool Initialize(int32_t, int32_t) override { return true; }
    void Shutdown() override {}
    void Present(const uint8_t*, int, int, Deki::ColorFormat) override {}
    void GetDisplaySize(int32_t* width, int32_t* height) const override
    {
        if (width)
        {
            *width = m_Width;
        }
        if (height)
        {
            *height = m_Height;
        }
    }
    Deki::ColorFormat GetColorFormat() const override { return m_Format; }
    bool IsInitialized() const override { return true; }
    void RequestFullRefresh() override {}
    bool ProcessEvents() override { return true; }
    void* CreateUIOverlay(int32_t, int32_t) override { return nullptr; }
    bool UpdateUIOverlay(void*, int32_t, int32_t, int32_t, int32_t, const uint32_t*) override { return false; }
    bool UpdateUIOverlayRGB565A8(void*, int32_t, int32_t, int32_t, int32_t, const uint8_t*) override { return false; }
    void DestroyUIOverlay(void*) override {}
    void SetActiveUIOverlay(void*) override {}
    void ClearActiveUIOverlay() override {}

private:
    StripKeeper() { RegisterScanOrderedDisplay(this, this); }

    int32_t m_Width = 0, m_Height = 0;
    Deki::ColorFormat m_Format = Deki::ColorFormat::RGB565;
    size_t m_PixelBytes = 2;
    std::vector<uint8_t> m_Frame, m_Strips[2];
    int m_NextStrip = 0;
    int64_t m_Sent = 0;
};

}  // namespace DekiRendering
