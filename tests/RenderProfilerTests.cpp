// The render profiler's own bookkeeping: frames gathered one at a time, only
// the slow ones kept when asked, the slowest few remembered, and counters.

#include "RenderProfiler.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace DekiRendering;

namespace
{
uint64_t s_Now = 0;
uint64_t Clock()
{
    return s_Now;
}

// A frame that takes `us`: what it draws, then the CountFrame that ends it.
void Frame(uint64_t us, uint32_t path, const char* pathName, uint64_t pixels, const char* counter = nullptr)
{
    RenderProfiler::AddPath(path, pathName, us / 2, pixels);
    RenderProfiler::AddBlit(RenderProfiler::kClear, us / 4, pixels);
    if (counter)
    {
        RenderProfiler::Count(counter);
    }
    s_Now += us;
    RenderProfiler::CountFrame();
}

struct Profiling
{
    explicit Profiling(uint64_t slowerThanUs = 0)
    {
        s_Now = 1000;
        RenderProfiler::OnlyFramesSlowerThan(slowerThanUs);
        RenderProfiler::Enable(&Clock);
        // the first frame begins
        RenderProfiler::CountFrame();
    }
    ~Profiling()
    {
        RenderProfiler::Enable(nullptr);
        RenderProfiler::OnlyFramesSlowerThan(0);
    }
};
}

TEST(RenderProfiler, EveryFrameIsKeptUnlessAsked)
{
    Profiling on;
    Frame(10000, 1, "Fast", 100);
    Frame(30000, 2, "Slow", 500);
    Frame(10000, 1, "Fast", 100);

    const std::vector<RenderProfiler::PathEntry> paths = RenderProfiler::TakePaths();
    ASSERT_EQ(paths.size(), 2u);
    EXPECT_STREQ(paths[0].name, "Slow");
    EXPECT_EQ(paths[0].pixels, 500u);
    EXPECT_STREQ(paths[1].name, "Fast");
    EXPECT_EQ(paths[1].pixels, 200u);
    EXPECT_EQ(paths[1].blits, 2u);

    const RenderProfiler::FrameTimes times = RenderProfiler::TakeFrameTimes();
    EXPECT_EQ(times.frames, 3u);
    EXPECT_EQ(times.totalUs, 50000u);
    EXPECT_EQ(times.worstUs, 30000u);
    EXPECT_EQ(times.slowerThanUs, 0u);
}

TEST(RenderProfiler, OnlySlowFramesAreKeptWhenAsked)
{
    Profiling on(20000);
    Frame(10000, 1, "Fast", 100, "fast frames");
    Frame(30000, 2, "Slow", 500, "slow frames");
    Frame(10000, 1, "Fast", 100, "fast frames");
    Frame(25000, 2, "Slow", 400, "slow frames");
    // A frame still being drawn is not one yet.
    RenderProfiler::AddPath(1, "Fast", 5, 7);

    const std::vector<RenderProfiler::PathEntry> paths = RenderProfiler::TakePaths();
    ASSERT_EQ(paths.size(), 1u);
    EXPECT_STREQ(paths[0].name, "Slow");
    EXPECT_EQ(paths[0].pixels, 900u);

    const std::vector<RenderProfiler::CounterEntry> counters = RenderProfiler::TakeCounters();
    ASSERT_EQ(counters.size(), 1u);
    EXPECT_EQ(counters[0].name, "slow frames");
    EXPECT_EQ(counters[0].count, 2u);

    uint32_t frames = 0;
    const std::vector<RenderProfiler::Entry> kinds = RenderProfiler::Take(frames);
    EXPECT_EQ(frames, 2u);
    ASSERT_EQ(kinds.size(), 1u);
    EXPECT_EQ(kinds[0].pixels, 900u);

    // The frames' lengths are of all four.
    const RenderProfiler::FrameTimes times = RenderProfiler::TakeFrameTimes();
    EXPECT_EQ(times.frames, 4u);
    EXPECT_EQ(times.worstUs, 30000u);
    EXPECT_EQ(times.slowerThanUs, 20000u);
}

TEST(RenderProfiler, TheSlowestFramesAreRemembered)
{
    Profiling on;
    for (uint64_t us : { 10000u, 40000u, 12000u, 11000u, 35000u, 13000u, 14000u, 15000u })
    {
        Frame(us, 1, "Rows", 10);
    }
    const std::vector<RenderProfiler::SlowFrame> slow = RenderProfiler::TakeSlowFrames();
    ASSERT_EQ(slow.size(), 5u);
    EXPECT_EQ(slow[0].us, 40000u);
    EXPECT_EQ(slow[1].us, 35000u);
    EXPECT_EQ(slow[2].us, 15000u);
    EXPECT_EQ(slow[4].us, 13000u);
    // when it ended, from when measuring began
    EXPECT_EQ(slow[0].atUs, 50000u);
    EXPECT_TRUE(RenderProfiler::TakeSlowFrames().empty());
}

TEST(RenderProfiler, CountersOfOneNameAreOne)
{
    Profiling on;
    // the same words from elsewhere
    const std::string made = std::string("tables ") + "built";
    RenderProfiler::Count("tables built");
    RenderProfiler::Count(made.c_str(), 4);
    RenderProfiler::Count("cache misses", 2);
    s_Now += 100;
    RenderProfiler::CountFrame();
    const std::vector<RenderProfiler::CounterEntry> counters = RenderProfiler::TakeCounters();
    ASSERT_EQ(counters.size(), 2u);
    EXPECT_EQ(counters[0].name, "cache misses");
    EXPECT_EQ(counters[0].count, 2u);
    EXPECT_EQ(counters[1].name, "tables built");
    EXPECT_EQ(counters[1].count, 5u);
    EXPECT_TRUE(RenderProfiler::TakeCounters().empty());
}

TEST(RenderProfiler, NothingIsCountedWhileOff)
{
    RenderProfiler::Enable(nullptr);
    RenderProfiler::Count("ignored");
    RenderProfiler::CountFrame();
    EXPECT_TRUE(RenderProfiler::TakeCounters().empty());
    EXPECT_EQ(RenderProfiler::TakeFrameTimes().frames, 0u);
}
