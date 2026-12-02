#include "FrameDebug.h"

// The editor's, and a development build's: any other game compiles nothing
// from here.
#ifdef DEKI_FRAME_DEBUG

#include "PixelFormat.h"

#include <deki/Engine.h>
#include <deki/Object.h>

#include <algorithm>
#include <chrono>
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
#ifdef DEKI_EDITOR
constexpr size_t kMostBytes = 512u * 1024u * 1024u;
#else
// A device: a handheld has a gigabyte or less, the game's own included.
constexpr size_t kMostBytes = 64u * 1024u * 1024u;
#endif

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
// When the last step was kept, and when the one being said started: the
// CPU's time for a step is from one to the other, leaving out what taking
// the steps costs.
using Clock = std::chrono::steady_clock;
Clock::time_point s_LastStepEnd;
Clock::time_point s_StepStart;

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
    struct StepEnds
    {
        ~StepEnds() { s_LastStepEnd = Clock::now(); }
    } stepEnds;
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
    step.cpuMs = std::chrono::duration<float, std::milli>(s_StepStart - s_LastStepEnd).count();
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
    // The game draws this one frame and pauses on it, running or paused
    // already (on a frame taken before, or by hand in the editor).
    Deki::Engine& engine = Deki::Engine::GetInstance();
    engine.SetPaused(true);
    engine.StepFrame();
}

void Continue()
{
    Deki::Engine::GetInstance().SetPaused(false);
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
    s_LastStepEnd = Clock::now();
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
    // The game stays on the frame taken until Continue.
    Deki::Engine::GetInstance().SetPaused(true);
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
    s_StepStart = Clock::now();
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
    s_StepStart = Clock::now();
    s_Now.resize(static_cast<size_t>(width) * height);
    std::memcpy(s_Now.data(), rgba, s_Now.size() * 4);
    Record(target, width, height, name, object, std::move(details), always);
}

void TimeLastStep(float ms, std::vector<DrawCall> draws)
{
    if (s_Capturing && !s_Capture.full && !s_Capture.steps.empty())
    {
        // Its CPU time held the GPU's timing too: the GPU's says it.
        s_Capture.steps.back().gpuMs = ms;
        s_Capture.steps.back().cpuMs = -1.0f;
        s_Capture.steps.back().draws = std::move(draws);
    }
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

namespace
{

// Little-endian, as every Deki target is.
constexpr uint32_t kPackMagic = 0x31444644;  // "DFD1"

struct Writer
{
    std::vector<uint8_t>& out;
    void Bytes(const void* data, size_t size)
    {
        const uint8_t* b = static_cast<const uint8_t*>(data);
        out.insert(out.end(), b, b + size);
    }
    void U32(uint32_t v) { Bytes(&v, 4); }
    void I32(int32_t v) { Bytes(&v, 4); }
    void F32(float v) { Bytes(&v, 4); }
    void Text(const std::string& s)
    {
        U32(static_cast<uint32_t>(s.size()));
        Bytes(s.data(), s.size());
    }
};

struct Reader
{
    const uint8_t* at;
    const uint8_t* end;
    bool ok = true;
    bool Bytes(void* data, size_t size)
    {
        if (!ok || static_cast<size_t>(end - at) < size)
        {
            ok = false;
            return false;
        }
        std::memcpy(data, at, size);
        at += size;
        return true;
    }
    uint32_t U32()
    {
        uint32_t v = 0;
        Bytes(&v, 4);
        return v;
    }
    int32_t I32()
    {
        int32_t v = 0;
        Bytes(&v, 4);
        return v;
    }
    float F32()
    {
        float v = 0.0f;
        Bytes(&v, 4);
        return v;
    }
    std::string Text()
    {
        const uint32_t size = U32();
        if (!ok || static_cast<size_t>(end - at) < size)
        {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(at), size);
        at += size;
        return s;
    }
    // A count of things at least `each` bytes long: no more than are left.
    uint32_t Count(size_t each)
    {
        const uint32_t n = U32();
        if (ok && n > static_cast<size_t>(end - at) / std::max<size_t>(each, 1))
        {
            ok = false;
        }
        return ok ? n : 0;
    }
};

}  // namespace

void Pack(const Capture& capture, std::vector<uint8_t>& out)
{
    out.clear();
    Writer w{ out };
    w.U32(kPackMagic);
    w.U32(capture.full ? 1 : 0);
    w.U32(static_cast<uint32_t>(capture.targets.size()));
    for (const Target& t : capture.targets)
    {
        w.Text(t.name);
        w.I32(t.width);
        w.I32(t.height);
    }
    w.U32(static_cast<uint32_t>(capture.steps.size()));
    for (const Step& s : capture.steps)
    {
        w.Text(s.name);
        w.Text(s.object);
        w.Text(s.target);
        w.U32(static_cast<uint32_t>(s.details.size()));
        for (const Detail& d : s.details)
        {
            w.Text(d.first);
            w.Text(d.second);
        }
        w.F32(s.gpuMs);
        w.F32(s.cpuMs);
        w.U32(static_cast<uint32_t>(s.draws.size()));
        for (const DrawCall& d : s.draws)
        {
            w.Text(d.name);
            w.Text(d.object);
            w.U32(d.triangles);
            w.F32(d.gpuMs);
        }
        w.I32(s.x);
        w.I32(s.y);
        w.I32(s.width);
        w.I32(s.height);
        w.U32(static_cast<uint32_t>(s.rgba.size()));
        w.Bytes(s.rgba.data(), s.rgba.size());
    }
}

bool Unpack(const uint8_t* bytes, size_t size, Capture& out)
{
    out = Capture{};
    if (!bytes)
    {
        return false;
    }
    Reader r{ bytes, bytes + size };
    if (r.U32() != kPackMagic)
    {
        return false;
    }
    out.full = r.U32() != 0;
    const uint32_t targets = r.Count(12);
    for (uint32_t i = 0; i < targets && r.ok; ++i)
    {
        Target& t = out.targets.emplace_back();
        t.name = r.Text();
        t.width = r.I32();
        t.height = r.I32();
    }
    const uint32_t steps = r.Count(48);
    for (uint32_t i = 0; i < steps && r.ok; ++i)
    {
        Step& s = out.steps.emplace_back();
        s.name = r.Text();
        s.object = r.Text();
        s.target = r.Text();
        const uint32_t details = r.Count(8);
        for (uint32_t d = 0; d < details && r.ok; ++d)
        {
            std::string name = r.Text();
            std::string value = r.Text();
            s.details.emplace_back(std::move(name), std::move(value));
        }
        s.gpuMs = r.F32();
        s.cpuMs = r.F32();
        const uint32_t draws = r.Count(16);
        for (uint32_t d = 0; d < draws && r.ok; ++d)
        {
            DrawCall& call = s.draws.emplace_back();
            call.name = r.Text();
            call.object = r.Text();
            call.triangles = r.U32();
            call.gpuMs = r.F32();
        }
        s.x = r.I32();
        s.y = r.I32();
        s.width = r.I32();
        s.height = r.I32();
        const uint32_t pixels = r.Count(1);
        s.rgba.resize(pixels);
        r.Bytes(s.rgba.data(), pixels);
        if (r.ok && (s.width < 0 || s.height < 0 ||
                     static_cast<size_t>(s.width) * static_cast<size_t>(s.height) * 4 != s.rgba.size()))
        {
            r.ok = false;
        }
    }
    return r.ok;
}

}  // namespace FrameDebug
}  // namespace DekiRendering

#endif  // DEKI_FRAME_DEBUG
