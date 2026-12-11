#include "RenderProfiler.h"
#include "RendererComponent.h"

#include <deki/Object.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <utility>

namespace DekiRendering
{
namespace RenderProfiler
{

namespace
{
Clock s_Clock = nullptr;
// What the frame being drawn has cost so far (s_Frame...), and the frames
// kept before it together. A frame's are added to the totals when it ends,
// if it is one to keep.
using ObjectKey = std::pair<const void*, const void*>;
std::map<uint32_t, Entry> s_Entries, s_FrameEntries;
std::map<uint32_t, PathEntry> s_Paths, s_FramePaths;
// Keyed by the component (or pass) and its object: a pass draws many.
std::map<ObjectKey, ObjectEntry> s_Objects, s_FrameObjects;
// By name: the same words from two places are one counter.
std::map<std::string, CounterEntry> s_Counters, s_FrameCounters;
uint32_t s_Frames = 0;
uint64_t s_SlowerThanUs = 0;
// the frame being drawn began at a CountFrame
bool s_FrameTimed = false;
uint64_t s_FrameStartUs = 0;
FrameTimes s_Times;
constexpr size_t kSlowFrames = 5;
constexpr size_t kSlowParts = 3;
// slowest first
std::vector<SlowFrame> s_Slow;
uint64_t s_SlowSinceUs = 0;

uint64_t TotalOf(const ObjectEntry& e)
{
    return e.measureUs + e.contentUs + e.blitUs;
}

bool Drawn(const ObjectEntry& e)
{
    if (TotalOf(e) > 0 || e.pixels > 0 || e.draws > 0)
    {
        return true;
    }
    for (uint32_t r : e.redraws)
    {
        if (r > 0)
        {
            return true;
        }
    }
    return false;
}

// The frame just ended among the slowest kept, with its dearest objects,
// when it is one of them.
void NoteSlowFrame(uint64_t us, uint64_t now)
{
    if (s_Slow.size() >= kSlowFrames && us <= s_Slow.back().us)
    {
        return;
    }
    SlowFrame frame;
    frame.us = us;
    frame.atUs = now - s_SlowSinceUs;
    std::vector<const ObjectEntry*> dearest;
    for (const auto& [key, entry] : s_FrameObjects)
    {
        if (TotalOf(entry) > 0)
        {
            dearest.push_back(&entry);
        }
    }
    const size_t parts = std::min(dearest.size(), kSlowParts);
    std::partial_sort(dearest.begin(), dearest.begin() + parts, dearest.end(),
                      [](const ObjectEntry* a, const ObjectEntry* b) { return TotalOf(*a) > TotalOf(*b); });
    for (size_t i = 0; i < parts; ++i)
    {
        frame.parts.push_back({ dearest[i]->path, dearest[i]->type, TotalOf(*dearest[i]) });
    }
    const auto at = std::find_if(s_Slow.begin(), s_Slow.end(), [us](const SlowFrame& f) { return f.us < us; });
    s_Slow.insert(at, std::move(frame));
    if (s_Slow.size() > kSlowFrames)
    {
        s_Slow.pop_back();
    }
}

// The frame's numbers into the totals.
void KeepFrame()
{
    for (const auto& [id, f] : s_FrameEntries)
    {
        Entry& e = s_Entries[id];
        e.typeId = f.typeId;
        if (f.name)
        {
            e.name = f.name;
        }
        e.contentUs += f.contentUs;
        e.blitUs += f.blitUs;
        e.draws += f.draws;
        e.pixels += f.pixels;
    }
    for (const auto& [id, f] : s_FramePaths)
    {
        PathEntry& e = s_Paths[id];
        e.name = f.name;
        e.blits += f.blits;
        e.pixels += f.pixels;
        e.us += f.us;
    }
    for (const auto& [key, f] : s_FrameObjects)
    {
        if (!Drawn(f))
        {
            continue;
        }
        ObjectEntry& e = s_Objects[key];
        if (!e.type)
        {
            e.type = f.type;
            e.path = f.path;
        }
        e.order = f.order;
        e.measureUs += f.measureUs;
        e.contentUs += f.contentUs;
        e.blitUs += f.blitUs;
        e.pixels += f.pixels;
        e.draws += f.draws;
        for (int i = 0; i < kRedrawReasons; ++i)
        {
            e.redraws[i] += f.redraws[i];
        }
    }
    for (const auto& [name, f] : s_FrameCounters)
    {
        s_Counters[name].count += f.count;
    }
}

// Ready for the next frame. An object's row stays, emptied: its path is
// made once, not every frame it is drawn in.
void EmptyFrame()
{
    s_FrameEntries.clear();
    s_FramePaths.clear();
    s_FrameCounters.clear();
    for (auto& [key, e] : s_FrameObjects)
    {
        e.measureUs = e.contentUs = e.blitUs = e.pixels = 0;
        e.draws = 0;
        for (uint32_t& r : e.redraws)
        {
            r = 0;
        }
    }
}

// Where every frame is kept, what the frame being drawn has cost so far is
// in what is taken, as it was before frames were gathered one at a time: a
// frame is counted as it begins. Where only slow frames are, a frame is in
// only once it has ended and is known to be one.
void KeepFrameSoFar()
{
    if (s_SlowerThanUs == 0)
    {
        KeepFrame();
        EmptyFrame();
    }
}
uint32_t s_FrameNumber = 0;
std::map<std::string, uint64_t> s_Gpu;
uint32_t s_GpuFrames = 0;
uint32_t s_LastGpuFrame = 0;
bool s_AnyGpuFrame = false;

std::string PathOf(const Deki::Object* object)
{
    std::string path;
    for (const Deki::Object* o = object; o; o = o->GetParent())
    {
        path = path.empty() ? o->GetName() : o->GetName() + "/" + path;
    }
    return path;
}

// The row for `renderer`, made the first time it is met.
ObjectEntry& RowOf(const RendererComponent* renderer)
{
    const Deki::Object* owner = renderer->GetOwner();
    ObjectEntry& e = s_FrameObjects[{ renderer, owner }];
    if (!e.type)
    {
        const Deki::ComponentTypeInfo* info = renderer->GetTypeInfo();
        e.type = info && info->shortName ? info->shortName : "Renderer";
        e.path = PathOf(owner);
    }
    e.order = renderer->sortingOrder;
    return e;
}
}  // namespace

void Enable(Clock clock)
{
    s_Clock = clock;
    s_Entries.clear();
    s_Paths.clear();
    s_Objects.clear();
    s_Counters.clear();
    s_FrameEntries.clear();
    s_FramePaths.clear();
    s_FrameObjects.clear();
    s_FrameCounters.clear();
    s_Frames = 0;
    s_FrameTimed = false;
    s_Times = FrameTimes{};
    s_Slow.clear();
    s_SlowSinceUs = clock ? clock() : 0;
    s_FrameNumber = 0;
    s_Gpu.clear();
    s_GpuFrames = 0;
    s_AnyGpuFrame = false;
}

bool IsEnabled()
{
    return s_Clock != nullptr;
}

uint64_t Now()
{
    return s_Clock ? s_Clock() : 0;
}

void AddContent(uint32_t typeId, uint64_t us, const char* name)
{
    Entry& e = s_FrameEntries[typeId];
    e.typeId = typeId;
    if (name)
    {
        e.name = name;
    }
    e.contentUs += us;
    ++e.draws;
}

void AddBlit(uint32_t typeId, uint64_t us, uint64_t pixels, const char* name)
{
    Entry& e = s_FrameEntries[typeId];
    e.typeId = typeId;
    if (name)
    {
        e.name = name;
    }
    e.blitUs += us;
    e.pixels += pixels;
}

void CountFrame()
{
    if (!s_Clock)
    {
        return;
    }
    const uint64_t now = s_Clock();
    // The first frame began before anyone was timing: how long it took is
    // not known, so it is kept only when every frame is.
    bool keep = s_SlowerThanUs == 0;
    uint64_t us = 0;
    if (s_FrameTimed)
    {
        us = now - s_FrameStartUs;
        ++s_Times.frames;
        s_Times.totalUs += us;
        s_Times.worstUs = std::max(s_Times.worstUs, us);
        keep = us >= s_SlowerThanUs;
    }
    if (keep)
    {
        if (s_FrameTimed)
        {
            NoteSlowFrame(us, now);
        }
        KeepFrame();
    }
    EmptyFrame();
    if (s_SlowerThanUs == 0 || (keep && s_FrameTimed))
    {
        // every frame as it begins, or a slow one once it has ended
        ++s_Frames;
    }
    s_FrameTimed = true;
    s_FrameStartUs = now;
    ++s_FrameNumber;
}

void OnlyFramesSlowerThan(uint64_t us)
{
    s_SlowerThanUs = us;
}

FrameTimes TakeFrameTimes()
{
    FrameTimes out = s_Times;
    out.slowerThanUs = s_SlowerThanUs;
    s_Times = FrameTimes{};
    // The frame being drawn is not timed: whoever takes these may hold it
    // up (a board sending its report down a serial line), and that is not
    // the game being slow.
    s_FrameTimed = false;
    return out;
}

std::vector<SlowFrame> TakeSlowFrames()
{
    std::vector<SlowFrame> out;
    out.swap(s_Slow);
    s_SlowSinceUs = s_Clock ? s_Clock() : 0;
    return out;
}

void Count(const char* name, uint64_t amount)
{
    if (!s_Clock || !name)
    {
        return;
    }
    s_FrameCounters[name].count += amount;
}

std::vector<CounterEntry> TakeCounters()
{
    KeepFrameSoFar();
    std::vector<CounterEntry> out;
    out.reserve(s_Counters.size());
    for (const auto& [name, entry] : s_Counters)
    {
        out.push_back({ name, entry.count });
    }
    s_Counters.clear();
    return out;
}

uint32_t FrameNumber()
{
    return s_FrameNumber;
}

std::vector<Entry> Take(uint32_t& frames)
{
    KeepFrameSoFar();
    std::vector<Entry> out;
    out.reserve(s_Entries.size());
    for (const auto& [id, entry] : s_Entries)
    {
        out.push_back(entry);
    }
    std::sort(out.begin(), out.end(),
              [](const Entry& a, const Entry& b) { return a.contentUs + a.blitUs > b.contentUs + b.blitUs; });
    frames = s_Frames;
    s_Entries.clear();
    s_Frames = 0;
    return out;
}

void AddPath(uint32_t path, const char* name, uint64_t us, uint64_t pixels, uint32_t blits)
{
    PathEntry& e = s_FramePaths[path];
    e.name = name;
    e.blits += blits;
    e.pixels += pixels;
    e.us += us;
}

std::vector<PathEntry> TakePaths()
{
    KeepFrameSoFar();
    std::vector<PathEntry> out;
    out.reserve(s_Paths.size());
    for (const auto& [id, entry] : s_Paths)
    {
        out.push_back(entry);
    }
    std::sort(out.begin(), out.end(), [](const PathEntry& a, const PathEntry& b) { return a.us > b.us; });
    s_Paths.clear();
    return out;
}

void AddObjectMeasure(const RendererComponent* renderer, uint64_t us)
{
    if (s_Clock && renderer)
    {
        RowOf(renderer).measureUs += us;
    }
}

void AddObjectDraw(const RendererComponent* renderer, uint64_t contentUs, uint64_t blitUs, uint64_t pixels)
{
    if (!s_Clock || !renderer)
    {
        return;
    }
    ObjectEntry& e = RowOf(renderer);
    e.contentUs += contentUs;
    e.blitUs += blitUs;
    e.pixels += pixels;
    if (blitUs > 0 || pixels > 0)
    {
        ++e.draws;
    }
}

void AddObjectRedraw(const RendererComponent* renderer, Redraw why)
{
    if (s_Clock && renderer)
    {
        ++RowOf(renderer).redraws[static_cast<int>(why)];
    }
}

void AddObjectPass(const void* pass, const char* passName, const Deki::Object* object, uint64_t us)
{
    if (!s_Clock || !pass)
    {
        return;
    }
    ObjectEntry& e = s_FrameObjects[{ pass, object }];
    if (!e.type)
    {
        e.type = passName ? passName : "Render pass";
        e.path = PathOf(object);
    }
    e.contentUs += us;
    ++e.draws;
}

std::vector<ObjectEntry> TakeObjects()
{
    KeepFrameSoFar();
    std::vector<ObjectEntry> out;
    out.reserve(s_Objects.size());
    for (auto& [key, entry] : s_Objects)
    {
        out.push_back(std::move(entry));
    }
    std::sort(out.begin(), out.end(),
              [](const ObjectEntry& a, const ObjectEntry& b)
              {
                  return a.measureUs + a.contentUs + a.blitUs > b.measureUs + b.contentUs + b.blitUs;
              });
    s_Objects.clear();
    // The rows kept for the frame being drawn go with them, so one for an
    // object since destroyed is not another's that took its place in memory.
    for (auto it = s_FrameObjects.begin(); it != s_FrameObjects.end();)
    {
        it = Drawn(it->second) ? std::next(it) : s_FrameObjects.erase(it);
    }
    return out;
}

void AddGpu(const char* name, uint64_t us, uint32_t frame)
{
    if (!s_Clock || !name)
    {
        return;
    }
    s_Gpu[name] += us;
    if (!s_AnyGpuFrame || frame != s_LastGpuFrame)
    {
        ++s_GpuFrames;
        s_LastGpuFrame = frame;
        s_AnyGpuFrame = true;
    }
}

std::vector<GpuEntry> TakeGpu(uint32_t& frames)
{
    std::vector<GpuEntry> out;
    out.reserve(s_Gpu.size());
    for (const auto& [name, us] : s_Gpu)
    {
        out.push_back({ name, us });
    }
    std::sort(out.begin(), out.end(), [](const GpuEntry& a, const GpuEntry& b) { return a.us > b.us; });
    frames = s_GpuFrames;
    s_Gpu.clear();
    s_GpuFrames = 0;
    return out;
}

namespace
{
// A C++ library built for one thread (the Pico SDK's) has no std::mutex.
// There is no other thread to keep out there, so the lock does nothing.
#if defined(__STDCPP_THREADS__)
using SpansLock = std::mutex;
#else
struct SpansLock
{
    void lock() {}
    void unlock() {}
};
#endif

// Spans not yet taken; a timeline takes them every frame, so past this many
// nobody is.
constexpr size_t kMostSpans = 4096;
bool s_WantSpans = false;
std::vector<GpuSpan> s_Spans;
SpansLock s_SpansMutex;
}  // namespace

void WantGpuSpans(bool want)
{
    std::lock_guard<SpansLock> lock(s_SpansMutex);
    s_WantSpans = want;
    if (!want)
    {
        s_Spans.clear();
    }
}

bool GpuSpansWanted()
{
    return s_WantSpans;
}

void AddGpuSpan(const char* name, uint64_t startUs, uint64_t endUs)
{
    std::lock_guard<SpansLock> lock(s_SpansMutex);
    if (!s_WantSpans || !name)
    {
        return;
    }
    if (s_Spans.size() >= kMostSpans)
    {
        s_Spans.erase(s_Spans.begin(), s_Spans.begin() + kMostSpans / 2);
    }
    s_Spans.push_back({ name, startUs, endUs });
}

std::vector<GpuSpan> TakeGpuSpans()
{
    std::lock_guard<SpansLock> lock(s_SpansMutex);
    std::vector<GpuSpan> out;
    out.swap(s_Spans);
    return out;
}

}  // namespace RenderProfiler
}  // namespace DekiRendering
