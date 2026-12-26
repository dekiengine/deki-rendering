// Where a fade's blend tables are kept. They go in internal RAM while it has
// room; once it has refused one, it is not asked again and the rest go to
// PSRAM. Each refusal is logged, and on a board a log line over the serial
// port costs more than the tables save, so asking again every time a new tint
// fades stalled the frame.
//
// The tables are kept for the whole process and never given back, so an
// earlier test may already have made every one there is room for. The test
// runs in a process of its own (EXPECT_EXIT starts the test binary again for
// this one test), where none have been made yet.

#include <gtest/gtest.h>

#include <deki/Engine.h>
#include <deki/providers/IMemoryProvider.h>
#include "PixelFormat.h"
#include "QuadBlit.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace
{

// A blend table's size (QuadBlit.cpp's BlendTables), and the most the engine
// adds to it in front and as rounding.
constexpr size_t kTableBytes = 32 * 32 + 64 * 64 + 32 * 32;
constexpr size_t kMostAdded = 128;

// A board with PSRAM whose internal RAM is full: it refuses every blend table
// asked of internal RAM and serves the rest. It counts the tables asked of
// each region.
class FullInternalRam : public Deki::IMemoryProvider
{
public:
    int internalTables = 0;
    int externalTables = 0;
    // What it says is free
    size_t available = 256 * 1024;

    bool Initialize() override { return true; }
    void Shutdown() override {}

    bool Serves(Deki::Memory::Region region) const override
    {
        return region == Deki::Memory::Internal || region == Deki::Memory::External;
    }

    void* Allocate(Deki::Memory::Region region, size_t bytes, [[maybe_unused]] bool needsDma) override
    {
        if (bytes >= kTableBytes && bytes <= kTableBytes + kMostAdded)
        {
            if (region == Deki::Memory::Internal)
            {
                ++internalTables;
                return nullptr;
            }
            ++externalTables;
        }
        return std::malloc(bytes);
    }

    void Free([[maybe_unused]] Deki::Memory::Region region, void* ptr) override { std::free(ptr); }

    size_t GetAvailable([[maybe_unused]] Deki::Memory::Region region) const override { return available; }
};

// Leaves the process with `code` when `ok` is false, saying why.
void Check(bool ok, int code, const char* what, const FullInternalRam& ram)
{
    if (!ok)
    {
        std::fprintf(stderr, "%s (tables asked of internal RAM %d, of PSRAM %d)\n", what, ram.internalTables,
                     ram.externalTables);
        std::exit(code);
    }
}

// A 64x64 RGB565 picture drawn at tint (200, 120, 40) and `alpha` onto a
// screen of its size: 4096 pixels, as many as make blend tables worth making.
void Fade(uint8_t alpha)
{
    constexpr int kSize = 64;
    std::vector<uint16_t> picture(kSize * kSize);
    std::vector<uint16_t> screen(kSize * kSize, DekiPixel::ToMemory565(0x18E3));
    for (int i = 0; i < kSize * kSize; ++i)
    {
        picture[i] = DekiPixel::ToMemory565(static_cast<uint16_t>(0x8410 + i * 37));
    }
    const QuadBlit::Source source = QuadBlit::MakeSource(reinterpret_cast<const uint8_t*>(picture.data()), kSize,
                                                         kSize, QuadBlit::PixelLayout::RGB565());
    QuadBlit::BlitScaled(source, reinterpret_cast<uint8_t*>(screen.data()), kSize, kSize, Deki::ColorFormat::RGB565, 0,
                         0, kSize, kSize, 200, 120, 40, alpha);
}

[[noreturn]] void FadesWithInternalRamFull()
{
    // Deki::Memory takes the provider and asks it at Initialize whether there
    // is PSRAM. The process ends with this test, so neither is undone.
    FullInternalRam* ram = new FullInternalRam;
    Deki::Memory::SetBackend(ram);
    Check(Deki::Memory::Initialize(), 2, "the memory provider did not start", *ram);

    Fade(100);
    Check(ram->internalTables == 1, 3, "the first table was not asked of internal RAM once", *ram);
    Check(ram->externalTables == 1, 4, "the table internal RAM refused did not go to PSRAM", *ram);

    Fade(150);
    Check(ram->internalTables == 1, 5, "internal RAM was asked again after it refused", *ram);
    Check(ram->externalTables == 2, 6, "the next table did not go to PSRAM", *ram);

    Fade(100);
    Check(ram->internalTables == 1 && ram->externalTables == 2, 7, "a fade with tables already made asked for more",
          *ram);
    std::exit(0);
}

// Internal RAM would still serve a table, but a driver needs what is left.
[[noreturn]] void FadesWithInternalRamLow()
{
    FullInternalRam* ram = new FullInternalRam;
    ram->available = 64 * 1024;
    Deki::Memory::SetBackend(ram);
    Check(Deki::Memory::Initialize(), 2, "the memory provider did not start", *ram);

    Fade(100);
    Fade(150);
    Check(ram->internalTables == 0, 3, "a table was asked of internal RAM that is low", *ram);
    Check(ram->externalTables == 2, 4, "the tables did not go to PSRAM", *ram);
    std::exit(0);
}

}

TEST(BlendTablesMemory, TablesLeaveInternalRamThatIsLow)
{
    EXPECT_EXIT(FadesWithInternalRamLow(), ::testing::ExitedWithCode(0), "");
}

TEST(BlendTablesMemory, InternalRamIsAskedOnceThenTablesGoToPsram)
{
    EXPECT_EXIT(FadesWithInternalRamFull(), ::testing::ExitedWithCode(0), "");
}
