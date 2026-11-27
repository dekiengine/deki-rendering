// What the ETC2 encoder promises, measured through the decoder (which the GPU
// checks, Etc2Tests.cpp): pictures come back near what went in. Each is made
// here, the same every run, and has a floor its peak signal-to-noise ratio
// must stay above. A smooth gradient comes back nearly exact (planar mode),
// cut-out alpha exactly.

#include <gtest/gtest.h>

#include "deki-rendering/Etc2.h"
#include "deki-rendering/editor/Etc2Encoder.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace DekiRendering;

namespace
{

constexpr int kSize = 128;

using Picture = std::vector<uint8_t>;

Picture Make(int size, uint8_t (*pixel)(int x, int y, int channel))
{
    Picture p(static_cast<size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y)
    {
        for (int x = 0; x < size; ++x)
        {
            for (int ch = 0; ch < 4; ++ch)
            {
                p[(static_cast<size_t>(y) * size + x) * 4 + ch] = pixel(x, y, ch);
            }
        }
    }
    return p;
}

Picture RoundTrip(Etc2Format format, const Picture& picture, int size)
{
    std::vector<uint8_t> blocks(Etc2ImageBytes(format, size, size));
    EncodeEtc2Image(format, picture.data(), size, size, blocks.data());
    Picture back(picture.size());
    DecodeEtc2Image(format, blocks.data(), size, size, back.data());
    return back;
}

// Peak signal-to-noise ratio over the channels from `first` to `last`, in dB.
double Psnr(const Picture& a, const Picture& b, int first, int last)
{
    double sum = 0.0;
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i += 4)
    {
        for (int ch = first; ch <= last; ++ch)
        {
            const double d = static_cast<double>(a[i + ch]) - b[i + ch];
            sum += d * d;
            ++n;
        }
    }
    const double mse = sum / static_cast<double>(n);
    return mse <= 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

uint32_t Hash(int x, int y, int salt)
{
    uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u +
                 static_cast<uint32_t>(salt) * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

// Smooth noise in 0..1 at a scale of `cell` pixels.
double Noise(int x, int y, int cell, int salt)
{
    const int ix = x / cell;
    const int iy = y / cell;
    const double fx = static_cast<double>(x % cell) / cell;
    const double fy = static_cast<double>(y % cell) / cell;
    const auto v = [&](int a, int b) { return (Hash(a, b, salt) & 0xFFFF) / 65535.0; };
    const double sx = fx * fx * (3 - 2 * fx);
    const double sy = fy * fy * (3 - 2 * fy);
    const double top = v(ix, iy) + (v(ix + 1, iy) - v(ix, iy)) * sx;
    const double bottom = v(ix, iy + 1) + (v(ix + 1, iy + 1) - v(ix, iy + 1)) * sx;
    return top + (bottom - top) * sy;
}

// Expects at least `floor` dB, and says what it got.
void ExpectPsnrAbove(const char* what, double psnr, double floor)
{
    std::printf("[ INFO     ] %s: %.1f dB (floor %.0f)\n", what, psnr, floor);
    EXPECT_GT(psnr, floor) << what;
}

}  // namespace

TEST(Etc2Encoder, FlatColoursComeBackClose)
{
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               // A different flat colour in each 16x16 tile.
                               const uint32_t h = Hash(x / 16, y / 16, 1);
                               return ch == 3 ? 255 : static_cast<uint8_t>(h >> (ch * 8));
                           });
    ExpectPsnrAbove("flat colours", Psnr(p, RoundTrip(Etc2Format::RGB8, p, kSize), 0, 2), 48.0);
}

TEST(Etc2Encoder, SmoothGradientsComeBackNearlyExact)
{
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               // A sky: three channels each sloping its own way.
                               const int v = ch == 0 ? x * 2 : ch == 1 ? (x + y) : 255 - y;
                               return ch == 3 ? 255 : static_cast<uint8_t>(std::clamp(v, 0, 255));
                           });
    ExpectPsnrAbove("smooth gradients", Psnr(p, RoundTrip(Etc2Format::RGB8, p, kSize), 0, 2), 48.0);
}

TEST(Etc2Encoder, BusyPicturesComeBackRecognisable)
{
    // Grass-like: green, fine noise over coarse, as a photo of ground.
    const Picture p =
        Make(kSize,
             [](int x, int y, int ch) -> uint8_t
             {
                 const double n = 0.6 * Noise(x, y, 2, 3) + 0.4 * Noise(x, y, 11, 4);
                 const double base[3] = { 70, 120, 40 };
                 return ch == 3 ? 255 : static_cast<uint8_t>(std::clamp(base[ch] * (0.5 + n), 0.0, 255.0));
             });
    ExpectPsnrAbove("busy picture", Psnr(p, RoundTrip(Etc2Format::RGB8, p, kSize), 0, 2), 34.0);
}

TEST(Etc2Encoder, HardEdgesComeBackClose)
{
    // Leaves against sky: two colours with a ragged edge between.
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               const bool leaf = Noise(x, y, 6, 7) > 0.5;
                               const uint8_t sky[3] = { 140, 190, 235 };
                               const uint8_t green[3] = { 40, 90, 35 };
                               return ch == 3 ? 255 : (leaf ? green[ch] : sky[ch]);
                           });
    ExpectPsnrAbove("hard edges", Psnr(p, RoundTrip(Etc2Format::RGB8, p, kSize), 0, 2), 39.0);
}

TEST(Etc2Encoder, CutOutAlphaComesBackExact)
{
    // A picture's holes: alpha 0 or 255 in rough shapes, colour beneath.
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               if (ch == 3)
                               {
                                   return Noise(x, y, 5, 9) > 0.45 ? 255 : 0;
                               }
                               return static_cast<uint8_t>(60 + ch * 40);
                           });
    const Picture back = RoundTrip(Etc2Format::RGBA8, p, kSize);
    int wrong = 0;
    for (size_t i = 3; i < p.size(); i += 4)
    {
        wrong += p[i] != back[i] ? 1 : 0;
    }
    EXPECT_EQ(wrong, 0);
}

TEST(Etc2Encoder, SoftAlphaComesBackClose)
{
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               if (ch == 3)
                               {
                                   return static_cast<uint8_t>(std::clamp(255.0 * Noise(x, y, 9, 2), 0.0, 255.0));
                               }
                               return 128;
                           });
    ExpectPsnrAbove("soft alpha", Psnr(p, RoundTrip(Etc2Format::RGBA8, p, kSize), 3, 3), 41.0);
}

TEST(Etc2Encoder, OddSizesRepeatTheirEdge)
{
    // 6x5: the blocks over the edge repeat it rather than fill with black.
    const Picture p =
        Make(8, [](int, int, int ch) -> uint8_t { return ch == 3 ? 255 : static_cast<uint8_t>(100 + ch * 50); });
    Picture small(6 * 5 * 4);
    for (int y = 0; y < 5; ++y)
    {
        for (int x = 0; x < 6; ++x)
        {
            for (int ch = 0; ch < 4; ++ch)
            {
                small[(y * 6 + x) * 4 + ch] = p[(y * 8 + x) * 4 + ch];
            }
        }
    }
    std::vector<uint8_t> blocks(Etc2ImageBytes(Etc2Format::RGB8, 6, 5));
    EncodeEtc2Image(Etc2Format::RGB8, small.data(), 6, 5, blocks.data());
    Picture back(small.size());
    DecodeEtc2Image(Etc2Format::RGB8, blocks.data(), 6, 5, back.data());
    ExpectPsnrAbove("odd size", Psnr(small, back, 0, 2), 50.0);
}

TEST(Etc2Encoder, HowFast)
{
    constexpr int kBig = 512;
    const Picture p = Make(kBig, [](int x, int y, int ch) -> uint8_t
                           { return static_cast<uint8_t>(255.0 * Noise(x, y, 3 + ch * 4, ch)); });
    std::vector<uint8_t> blocks(Etc2ImageBytes(Etc2Format::RGBA8, kBig, kBig));
    const auto start = std::chrono::steady_clock::now();
    EncodeEtc2Image(Etc2Format::RGBA8, p.data(), kBig, kBig, blocks.data());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("[ INFO     ] a 512x512 RGBA picture encoded in %.0f ms on this computer\n", ms);
    EXPECT_LT(ms, 20000.0);
}

// Two-colour blocks are what T and H are for: some must be chosen there.
TEST(Etc2Encoder, TwoColourBlocksUseTAndH)
{
    const Picture p = Make(kSize,
                           [](int x, int y, int ch) -> uint8_t
                           {
                               const bool leaf = Noise(x, y, 6, 7) > 0.5;
                               const uint8_t sky[3] = { 140, 190, 235 };
                               const uint8_t green[3] = { 40, 90, 35 };
                               return ch == 3 ? 255 : (leaf ? green[ch] : sky[ch]);
                           });
    std::vector<uint8_t> blocks(Etc2ImageBytes(Etc2Format::RGB8, kSize, kSize));
    EncodeEtc2Image(Etc2Format::RGB8, p.data(), kSize, kSize, blocks.data());
    int t = 0;
    int h = 0;
    for (size_t i = 0; i < blocks.size(); i += 8)
    {
        uint64_t b = 0;
        for (int k = 0; k < 8; ++k)
        {
            b = (b << 8) | blocks[i + k];
        }
        if (((b >> 33) & 1) == 0)
        {
            continue;
        }
        const auto sum = [&](int base, int delta)
        {
            const int d = static_cast<int>((b >> delta) & 7);
            return static_cast<int>((b >> base) & 31) + (d >= 4 ? d - 8 : d);
        };
        const int r = sum(59, 56);
        const int g = sum(51, 48);
        t += (r < 0 || r > 31) ? 1 : 0;
        h += !(r < 0 || r > 31) && (g < 0 || g > 31) ? 1 : 0;
    }
    std::printf("[ INFO     ] of %zu blocks: %d in T mode, %d in H\n", blocks.size() / 8, t, h);
    EXPECT_GT(t + h, 20);
}
