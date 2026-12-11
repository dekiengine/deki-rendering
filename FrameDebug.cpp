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
// Little-endian, as every Deki target is.
// "DFD1"
constexpr uint32_t kPackMagic = 0x31444644;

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
// A target as the last step left it, in the format it is drawn in, so a
// step compares its bytes as they are and converts only what changed: a
// board's frame is a megabyte or more, and a frame a few hundred steps.
struct Held
{
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    // bytes a pixel
    size_t bpp = 0;
    // width x height pixels, rows packed
    std::vector<uint8_t> bytes;
    // nothing taken yet: its first step is all of it
    bool fresh = true;
};

// Turns `count` pixels of a row into RGBA8 words.
using ToWordsFn = void (*)(const uint8_t* row, size_t count, bool opaque, uint32_t* out);

bool s_Requested = false;
bool s_Capturing = false;
bool s_Done = false;
size_t s_Bytes = 0;
size_t s_Steps = 0;
Capture s_Capture;
std::vector<Held> s_Held;
// reused: the rectangle a step changed, as RGBA8, rows packed
std::vector<uint32_t> s_Now;
// When the last step was kept, and when the one being said started: the
// CPU's time for a step is from one to the other, leaving out what taking
// the steps costs.
using Clock = std::chrono::steady_clock;
Clock::time_point s_LastStepEnd;
Clock::time_point s_StepStart;

// A frame streamed (StreamTo): where it goes, and its last step, held back
// until the next one comes so TimeLastStep can still add to it.
// "DFS1"
constexpr uint32_t kStreamMagic = 0x31534644;
constexpr uint8_t kTargetPiece = 'T';
constexpr uint8_t kStepPiece = 'S';
constexpr uint8_t kEndPiece = 'E';
StreamSink s_Sink = nullptr;
void* s_SinkUser = nullptr;
// the frame being taken goes to s_Sink
bool s_Streaming = false;
// reused: a piece on its way
std::vector<uint8_t> s_Out;
// its pixels in s_PendingPixels, encoded
Step s_Pending;
bool s_HasPending = false;
std::vector<uint8_t> s_PendingPixels;

void Send(bool end)
{
    s_Sink(s_Out.data(), s_Out.size(), end, s_SinkUser);
    s_Out.clear();
}

// What a step says but its pixels, as Pack and a stream write it.
void WriteStepHead(Writer& w, const Step& s)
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
}

void ReadStepHead(Reader& r, Step& s)
{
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
    if (r.ok && (s.width < 0 || s.height < 0))
    {
        r.ok = false;
    }
}

// Sends the step held back, its pixels apart so they are not copied again.
void SendPending()
{
    if (!s_HasPending)
    {
        return;
    }
    s_HasPending = false;
    Writer w{ s_Out };
    w.Bytes(&kStepPiece, 1);
    WriteStepHead(w, s_Pending);
    w.U32(static_cast<uint32_t>(s_PendingPixels.size()));
    Send(false);
    if (!s_PendingPixels.empty())
    {
        s_Sink(s_PendingPixels.data(), s_PendingPixels.size(), false, s_SinkUser);
    }
}

uint32_t Word(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    uint32_t w = 0;
    const uint8_t bytes[4] = { r, g, b, a };
    std::memcpy(&w, bytes, 4);
    return w;
}

template <Deki::ColorFormat F>
void ToWords(const uint8_t* row, size_t count, bool opaque, uint32_t* out)
{
    for (size_t i = 0; i < count; ++i)
    {
        uint8_t r = 0, g = 0, b = 0, a = 255;
        DekiPixel::ReadDstPixel<F>(row, i, r, g, b, a);
        out[i] = Word(r, g, b, opaque ? 255 : a);
    }
}

void CopyWords(const uint8_t* row, size_t count, bool, uint32_t* out)
{
    std::memcpy(out, row, count * 4);
}

Held& HeldFor(const char* name, int32_t width, int32_t height, size_t bpp)
{
    for (Held& h : s_Held)
    {
        if (h.name == name && h.width == width && h.height == height)
        {
            // drawn in another format now: all of it again
            if (h.bpp != bpp)
            {
                h.bpp = bpp;
                h.bytes.assign(static_cast<size_t>(width) * height * bpp, 0);
                h.fresh = true;
            }
            return h;
        }
    }
    Held& h = s_Held.emplace_back();
    h.name = name;
    h.width = width;
    h.height = height;
    h.bpp = bpp;
    h.bytes.assign(static_cast<size_t>(width) * height * bpp, 0);
    if (s_Streaming)
    {
        Writer w{ s_Out };
        w.Bytes(&kTargetPiece, 1);
        w.Text(h.name);
        w.I32(width);
        w.I32(height);
        Send(false);
    }
    else
    {
        s_Capture.targets.push_back({ h.name, width, height });
    }
    return h;
}

// Keeps the step if `pixels` (`bpp` bytes each, rows packed) differ from
// what `target` held, or always: the rectangle that changed, turned into
// RGBA8 by `toWords`.
void Record(const char* target, const uint8_t* pixels, int32_t width, int32_t height, size_t bpp, ToWordsFn toWords,
            bool opaque, const char* name, const Deki::Object* object, std::vector<Detail>&& details, bool always)
{
    struct StepEnds
    {
        ~StepEnds() { s_LastStepEnd = Clock::now(); }
    } stepEnds;
    if (s_Capture.full)
    {
        return;
    }
    Held& held = HeldFor(target, width, height, bpp);
    const size_t rowBytes = static_cast<size_t>(width) * bpp;
    // The rectangle that changed; all of it the first time.
    int32_t left = width, top = height, right = -1, bottom = -1;
    if (held.fresh)
    {
        left = 0;
        top = 0;
        right = width - 1;
        bottom = height - 1;
        held.fresh = false;
    }
    else
    {
        for (int32_t y = 0; y < height; ++y)
        {
            const uint8_t* now = pixels + static_cast<size_t>(y) * rowBytes;
            const uint8_t* was = held.bytes.data() + static_cast<size_t>(y) * rowBytes;
            if (std::memcmp(now, was, rowBytes) == 0)
            {
                continue;
            }
            size_t first = 0;
            while (now[first] == was[first])
            {
                ++first;
            }
            size_t last = rowBytes - 1;
            while (now[last] == was[last])
            {
                --last;
            }
            left = std::min(left, static_cast<int32_t>(first / bpp));
            right = std::max(right, static_cast<int32_t>(last / bpp));
            top = std::min(top, y);
            bottom = y;
        }
    }
    if (right < 0 && !always)
    {
        return;
    }

    // Streamed: the step before goes now, and this one waits for the next.
    if (s_Streaming)
    {
        SendPending();
        s_Pending = Step{};
        s_PendingPixels.clear();
        s_HasPending = true;
    }
    Step& step = s_Streaming ? s_Pending : s_Capture.steps.emplace_back();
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
        // Only the rectangle is turned into RGBA8, and kept as held.
        const size_t span = static_cast<size_t>(step.width);
        s_Now.resize(span * static_cast<size_t>(step.height));
        for (int32_t y = 0; y < step.height; ++y)
        {
            const size_t from = static_cast<size_t>(top + y) * rowBytes + static_cast<size_t>(left) * bpp;
            toWords(pixels + from, span, opaque, s_Now.data() + static_cast<size_t>(y) * span);
            std::memcpy(held.bytes.data() + from, pixels + from, span * bpp);
        }
        if (s_Streaming)
        {
            EncodePixels(reinterpret_cast<const uint8_t*>(s_Now.data()), step.width, step.height, span,
                         s_PendingPixels);
        }
        else
        {
            step.rgba.resize(s_Now.size() * 4);
            std::memcpy(step.rgba.data(), s_Now.data(), step.rgba.size());
        }
    }
    s_Bytes += s_Streaming ? s_PendingPixels.size() : step.rgba.size();
    if (++s_Steps >= kMostSteps || s_Bytes >= kMostBytes)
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
    s_Steps = 0;
    s_Capturing = true;
    s_Done = false;
    s_Streaming = s_Sink != nullptr;
    s_HasPending = false;
    if (s_Streaming)
    {
        Writer w{ s_Out };
        w.U32(kStreamMagic);
        Send(false);
    }
    s_LastStepEnd = Clock::now();
}

void EndFrame()
{
    if (!s_Capturing)
    {
        return;
    }
    s_Capturing = false;
    s_Held.clear();
    s_Now.clear();
    s_Now.shrink_to_fit();
    if (s_Streaming)
    {
        SendPending();
        Writer w{ s_Out };
        w.Bytes(&kEndPiece, 1);
        w.U32(s_Capture.full ? 1 : 0);
        Send(true);
        s_Streaming = false;
        s_Capture = Capture{};
        s_Pending = Step{};
        s_PendingPixels.clear();
        s_PendingPixels.shrink_to_fit();
        s_Out.shrink_to_fit();
    }
    else
    {
        s_Done = true;
    }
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
    // The frame shows opaque, whatever coverage its format keeps.
    const bool opaque = std::strcmp(target, "Frame") == 0;
    ToWordsFn toWords = &ToWords<Deki::ColorFormat::RGB565>;
    size_t bpp = 2;
    switch (format)
    {
        case Deki::ColorFormat::RGB565: break;
        case Deki::ColorFormat::RGB888:
            toWords = &ToWords<Deki::ColorFormat::RGB888>;
            bpp = 3;
            break;
        case Deki::ColorFormat::ARGB8888:
            toWords = &ToWords<Deki::ColorFormat::ARGB8888>;
            bpp = 4;
            break;
        case Deki::ColorFormat::RGB565A8:
            toWords = &ToWords<Deki::ColorFormat::RGB565A8>;
            bpp = 3;
            break;
    }
    Record(target, pixels, width, height, bpp, toWords, opaque, name, object, std::move(details), always);
}

void AddStepRgba(const char* target, const uint8_t* rgba, int32_t width, int32_t height, const char* name,
                 const Deki::Object* object, std::vector<Detail> details, bool always)
{
    if (!s_Capturing || !target || !rgba || width <= 0 || height <= 0)
    {
        return;
    }
    s_StepStart = Clock::now();
    Record(target, rgba, width, height, 4, &CopyWords, false, name, object, std::move(details), always);
}

void TimeLastStep(float ms, std::vector<DrawCall> draws)
{
    Step* last = nullptr;
    if (s_Streaming)
    {
        last = s_HasPending ? &s_Pending : nullptr;
    }
    else if (!s_Capture.steps.empty())
    {
        last = &s_Capture.steps.back();
    }
    if (s_Capturing && !s_Capture.full && last)
    {
        // Its CPU time held the GPU's timing too: the GPU's says it.
        last->gpuMs = ms;
        last->cpuMs = -1.0f;
        last->draws = std::move(draws);
    }
}

void StreamTo(StreamSink sink, void* user)
{
    s_Sink = sink;
    s_SinkUser = user;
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
        WriteStepHead(w, s);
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
        ReadStepHead(r, s);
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

// The pixels of a stream, compressed without loss in the manner of QOI: each
// pixel is a run of the one before, one of the last 64 colours seen (by a
// hash), a small step from the one before, or itself. A frame's flat fills
// and gradients take a byte or two a pixel, or less, instead of four.
// Unlike QOI's, both ends note every pixel among the 64.
namespace
{
// 00iiiiii: colour i of the 64
constexpr uint8_t kOpIndex = 0x00;
// 01rrggbb: each channel -2..1 off the last
constexpr uint8_t kOpDiff = 0x40;
// 10gggggg, rrrrbbbb: green -32..31, red and blue -8..7 off it
constexpr uint8_t kOpLuma = 0x80;
// 11nnnnnn: the last pixel n+1 times, n up to 61
constexpr uint8_t kOpRun = 0xC0;
// then r, g, b
constexpr uint8_t kOpRgb = 0xFE;
// then r, g, b, a
constexpr uint8_t kOpRgba = 0xFF;
constexpr uint32_t kLongestRun = 62;

struct Pixel
{
    uint8_t r = 0, g = 0, b = 0, a = 255;
    bool operator==(const Pixel& o) const { return r == o.r && g == o.g && b == o.b && a == o.a; }
};

uint32_t Slot(const Pixel& p)
{
    return (p.r * 3u + p.g * 5u + p.b * 7u + p.a * 11u) & 63u;
}
}

void EncodePixels(const uint8_t* rgba, int32_t width, int32_t height, size_t stride, std::vector<uint8_t>& out)
{
    if (!rgba || width <= 0 || height <= 0)
    {
        return;
    }
    Pixel seen[64] = {};
    Pixel last;
    uint32_t run = 0;
    for (int32_t y = 0; y < height; ++y)
    {
        const uint8_t* row = rgba + static_cast<size_t>(y) * stride * 4;
        for (int32_t x = 0; x < width; ++x)
        {
            const uint8_t* q = row + static_cast<size_t>(x) * 4;
            const Pixel p{ q[0], q[1], q[2], q[3] };
            if (p == last)
            {
                if (++run == kLongestRun)
                {
                    out.push_back(static_cast<uint8_t>(kOpRun | (run - 1)));
                    run = 0;
                }
                continue;
            }
            if (run > 0)
            {
                out.push_back(static_cast<uint8_t>(kOpRun | (run - 1)));
                run = 0;
            }
            const uint32_t slot = Slot(p);
            if (seen[slot] == p)
            {
                out.push_back(static_cast<uint8_t>(kOpIndex | slot));
            }
            else if (p.a == last.a)
            {
                const int dr = static_cast<int8_t>(static_cast<uint8_t>(p.r - last.r));
                const int dg = static_cast<int8_t>(static_cast<uint8_t>(p.g - last.g));
                const int db = static_cast<int8_t>(static_cast<uint8_t>(p.b - last.b));
                const int rg = dr - dg;
                const int bg = db - dg;
                if (dr >= -2 && dr <= 1 && dg >= -2 && dg <= 1 && db >= -2 && db <= 1)
                {
                    out.push_back(static_cast<uint8_t>(kOpDiff | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2)));
                }
                else if (dg >= -32 && dg <= 31 && rg >= -8 && rg <= 7 && bg >= -8 && bg <= 7)
                {
                    out.push_back(static_cast<uint8_t>(kOpLuma | (dg + 32)));
                    out.push_back(static_cast<uint8_t>(((rg + 8) << 4) | (bg + 8)));
                }
                else
                {
                    out.insert(out.end(), { kOpRgb, p.r, p.g, p.b });
                }
            }
            else
            {
                out.insert(out.end(), { kOpRgba, p.r, p.g, p.b, p.a });
            }
            seen[slot] = p;
            last = p;
        }
    }
    if (run > 0)
    {
        out.push_back(static_cast<uint8_t>(kOpRun | (run - 1)));
    }
}

size_t DecodePixels(const uint8_t* bytes, size_t size, int32_t width, int32_t height, std::vector<uint8_t>& out)
{
    const size_t count = width > 0 && height > 0 ? static_cast<size_t>(width) * static_cast<size_t>(height) : 0;
    out.assign(count * 4, 0);
    if (count == 0)
    {
        return 0;
    }
    if (!bytes)
    {
        return 0;
    }
    Pixel seen[64] = {};
    Pixel last;
    size_t at = 0;
    size_t done = 0;
    auto put = [&](const Pixel& p)
    {
        uint8_t* d = out.data() + done * 4;
        d[0] = p.r;
        d[1] = p.g;
        d[2] = p.b;
        d[3] = p.a;
        ++done;
    };
    while (done < count)
    {
        if (at >= size)
        {
            return 0;
        }
        const uint8_t op = bytes[at++];
        Pixel p = last;
        if (op == kOpRgb || op == kOpRgba)
        {
            const size_t need = op == kOpRgb ? 3 : 4;
            if (size - at < need)
            {
                return 0;
            }
            p.r = bytes[at];
            p.g = bytes[at + 1];
            p.b = bytes[at + 2];
            if (op == kOpRgba)
            {
                p.a = bytes[at + 3];
            }
            at += need;
        }
        else if ((op & 0xC0) == kOpRun)
        {
            const size_t n = (op & 0x3Fu) + 1u;
            if (n > count - done)
            {
                return 0;
            }
            for (size_t i = 0; i < n; ++i)
            {
                put(last);
            }
            continue;
        }
        else if ((op & 0xC0) == kOpIndex)
        {
            p = seen[op & 0x3Fu];
        }
        else if ((op & 0xC0) == kOpDiff)
        {
            p.r = static_cast<uint8_t>(last.r + ((op >> 4) & 3) - 2);
            p.g = static_cast<uint8_t>(last.g + ((op >> 2) & 3) - 2);
            p.b = static_cast<uint8_t>(last.b + (op & 3) - 2);
        }
        // kOpLuma
        else
        {
            if (at >= size)
            {
                return 0;
            }
            const uint8_t next = bytes[at++];
            const int dg = static_cast<int>(op & 0x3Fu) - 32;
            p.r = static_cast<uint8_t>(last.r + dg + (next >> 4) - 8);
            p.g = static_cast<uint8_t>(last.g + dg);
            p.b = static_cast<uint8_t>(last.b + dg + (next & 15) - 8);
        }
        seen[Slot(p)] = p;
        last = p;
        put(p);
    }
    return at;
}

bool UnpackStream(const uint8_t* bytes, size_t size, Capture& out)
{
    out = Capture{};
    if (!bytes)
    {
        return false;
    }
    Reader r{ bytes, bytes + size };
    if (r.U32() != kStreamMagic)
    {
        return false;
    }
    while (r.ok)
    {
        uint8_t kind = 0;
        if (!r.Bytes(&kind, 1))
        {
            // cut short: no end
            return false;
        }
        if (kind == kTargetPiece)
        {
            Target& t = out.targets.emplace_back();
            t.name = r.Text();
            t.width = r.I32();
            t.height = r.I32();
        }
        else if (kind == kStepPiece)
        {
            Step& s = out.steps.emplace_back();
            ReadStepHead(r, s);
            const uint32_t encoded = r.Count(1);
            if (!r.ok)
            {
                return false;
            }
            if (s.width > 0 && s.height > 0)
            {
                if (DecodePixels(r.at, encoded, s.width, s.height, s.rgba) != encoded)
                {
                    return false;
                }
            }
            else if (encoded != 0)
            {
                return false;
            }
            r.at += encoded;
        }
        else if (kind == kEndPiece)
        {
            out.full = r.U32() != 0;
            return r.ok;
        }
        else
        {
            return false;
        }
    }
    return false;
}

}  // namespace FrameDebug
}  // namespace DekiRendering

#endif  // DEKI_FRAME_DEBUG
