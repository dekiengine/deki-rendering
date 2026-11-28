// The editor's side of FrameDebug.h: a game build compiles nothing from here.
#ifdef DEKI_EDITOR

#include "FrameDebug.h"
#include "PixelFormat.h"

#include <deki/Object.h>

#include <algorithm>
#include <cstring>

namespace DekiRendering
{
namespace FrameDebug
{

namespace
{
// Past this many steps, or this many bytes of them, the capture stops
// taking steps: a frame of thousands of little draws stays readable and
// the editor's memory in hand.
constexpr size_t kMostSteps = 4096;
constexpr size_t kMostBytes = 512u * 1024u * 1024u;

// A target as the last step left it.
struct Held
{
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint32_t> pixels;  // RGBA8 as one word a pixel
};

bool s_Requested = false;
bool s_Capturing = false;
bool s_Done = false;
size_t s_Bytes = 0;
Capture s_Capture;
std::vector<Held> s_Held;
std::vector<uint32_t> s_Now;  // reused: a target's pixels as RGBA8

uint32_t Word(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    uint32_t w = 0;
    const uint8_t bytes[4] = { r, g, b, a };
    std::memcpy(&w, bytes, 4);
    return w;
}

template <Deki::ColorFormat F>
void ToWords(const uint8_t* pixels, size_t count, bool opaque, std::vector<uint32_t>& out)
{
    for (size_t i = 0; i < count; ++i)
    {
        uint8_t r = 0, g = 0, b = 0, a = 255;
        DekiPixel::ReadDstPixel<F>(pixels, i, r, g, b, a);
        out[i] = Word(r, g, b, opaque ? 255 : a);
    }
}

Held& HeldFor(const char* name, int32_t width, int32_t height)
{
    for (Held& h : s_Held)
    {
        if (h.name == name && h.width == width && h.height == height)
        {
            return h;
        }
    }
    Held& h = s_Held.emplace_back();
    h.name = name;
    h.width = width;
    h.height = height;
    h.pixels.assign(static_cast<size_t>(width) * height, 0u);
    s_Capture.targets.push_back({ h.name, width, height });
    return h;
}

// Keeps the step if `s_Now` differs from what `target` held, or always.
void Record(const char* target, int32_t width, int32_t height, const char* name, const Deki::Object* object,
            std::vector<Detail>&& details, bool always)
{
    if (s_Capture.full)
    {
        return;
    }
    Held& held = HeldFor(target, width, height);
    // The rectangle that changed.
    int32_t left = width, top = height, right = -1, bottom = -1;
    for (int32_t y = 0; y < height; ++y)
    {
        const uint32_t* now = s_Now.data() + static_cast<size_t>(y) * width;
        const uint32_t* was = held.pixels.data() + static_cast<size_t>(y) * width;
        if (std::memcmp(now, was, static_cast<size_t>(width) * 4) == 0)
        {
            continue;
        }
        int32_t first = 0;
        while (now[first] == was[first])
        {
            ++first;
        }
        int32_t last = width - 1;
        while (now[last] == was[last])
        {
            --last;
        }
        left = std::min(left, first);
        right = std::max(right, last);
        top = std::min(top, y);
        bottom = y;
    }
    if (right < 0 && !always)
    {
        return;
    }

    Step& step = s_Capture.steps.emplace_back();
    step.name = name ? name : "";
    step.object = object ? PathOf(object) : std::string();
    step.target = target;
    step.details = std::move(details);
    if (right >= 0)
    {
        step.x = left;
        step.y = top;
        step.width = right - left + 1;
        step.height = bottom - top + 1;
        step.rgba.resize(static_cast<size_t>(step.width) * step.height * 4);
        for (int32_t y = 0; y < step.height; ++y)
        {
            const size_t from = static_cast<size_t>(top + y) * width + left;
            std::memcpy(step.rgba.data() + static_cast<size_t>(y) * step.width * 4, s_Now.data() + from,
                        static_cast<size_t>(step.width) * 4);
            std::memcpy(held.pixels.data() + from, s_Now.data() + from, static_cast<size_t>(step.width) * 4);
        }
    }
    s_Bytes += step.rgba.size();
    if (s_Capture.steps.size() >= kMostSteps || s_Bytes >= kMostBytes)
    {
        s_Capture.full = true;
    }
}
}  // namespace

void Request()
{
    s_Requested = true;
    s_Done = false;
}

bool Requested()
{
    return s_Requested;
}

bool TakeRequest()
{
    const bool asked = s_Requested;
    s_Requested = false;
    return asked;
}

void BeginFrame()
{
    s_Capture = Capture{};
    s_Held.clear();
    s_Bytes = 0;
    s_Capturing = true;
    s_Done = false;
}

void EndFrame()
{
    if (!s_Capturing)
    {
        return;
    }
    s_Capturing = false;
    s_Done = true;
    s_Held.clear();
    s_Now.clear();
    s_Now.shrink_to_fit();
}

bool Capturing()
{
    return s_Capturing;
}

void AddStep(const char* target, const uint8_t* pixels, int32_t width, int32_t height, Deki::ColorFormat format,
             const char* name, const Deki::Object* object, std::vector<Detail> details, bool always)
{
    if (!s_Capturing || !target || !pixels || width <= 0 || height <= 0)
    {
        return;
    }
    const size_t count = static_cast<size_t>(width) * height;
    s_Now.resize(count);
    // The frame shows opaque, whatever coverage its format keeps.
    const bool opaque = std::strcmp(target, "Frame") == 0;
    switch (format)
    {
        case Deki::ColorFormat::RGB565: ToWords<Deki::ColorFormat::RGB565>(pixels, count, opaque, s_Now); break;
        case Deki::ColorFormat::RGB888: ToWords<Deki::ColorFormat::RGB888>(pixels, count, opaque, s_Now); break;
        case Deki::ColorFormat::ARGB8888: ToWords<Deki::ColorFormat::ARGB8888>(pixels, count, opaque, s_Now); break;
        case Deki::ColorFormat::RGB565A8: ToWords<Deki::ColorFormat::RGB565A8>(pixels, count, opaque, s_Now); break;
    }
    Record(target, width, height, name, object, std::move(details), always);
}

void AddStepRgba(const char* target, const uint8_t* rgba, int32_t width, int32_t height, const char* name,
                 const Deki::Object* object, std::vector<Detail> details, bool always)
{
    if (!s_Capturing || !target || !rgba || width <= 0 || height <= 0)
    {
        return;
    }
    s_Now.resize(static_cast<size_t>(width) * height);
    std::memcpy(s_Now.data(), rgba, s_Now.size() * 4);
    Record(target, width, height, name, object, std::move(details), always);
}

bool TakeCapture(Capture& out)
{
    if (!s_Done)
    {
        return false;
    }
    out = std::move(s_Capture);
    s_Capture = Capture{};
    s_Done = false;
    return true;
}

bool Replay(const Capture& capture, const std::string& target, size_t last, std::vector<uint8_t>& out)
{
    const auto t =
        std::find_if(capture.targets.begin(), capture.targets.end(), [&](const Target& x) { return x.name == target; });
    if (t == capture.targets.end())
    {
        return false;
    }
    out.assign(static_cast<size_t>(t->width) * t->height * 4, 0);
    for (size_t i = 0; i <= last && i < capture.steps.size(); ++i)
    {
        const Step& s = capture.steps[i];
        if (s.target != target || s.rgba.empty() || s.x + s.width > t->width || s.y + s.height > t->height)
        {
            continue;
        }
        for (int32_t y = 0; y < s.height; ++y)
        {
            std::memcpy(out.data() + (static_cast<size_t>(s.y + y) * t->width + s.x) * 4,
                        s.rgba.data() + static_cast<size_t>(y) * s.width * 4, static_cast<size_t>(s.width) * 4);
        }
    }
    return true;
}

std::string PathOf(const Deki::Object* object)
{
    std::string path;
    for (const Deki::Object* o = object; o; o = o->GetParent())
    {
        path = path.empty() ? o->GetName() : o->GetName() + "/" + path;
    }
    return path;
}

}  // namespace FrameDebug
}  // namespace DekiRendering

#endif  // DEKI_EDITOR
