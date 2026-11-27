#ifdef DEKI_EDITOR

#include "Etc2Encoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace DekiRendering
{

namespace
{

// As the decoder's (Etc2.cpp).
constexpr int kModifiers[8][2] = { { 2, 8 },   { 5, 17 },  { 9, 29 },   { 13, 42 },
                                   { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
constexpr int kAlphaModifiers[16][8] = {
    { -3, -6, -9, -15, 2, 5, 8, 14 }, { -3, -7, -10, -13, 2, 6, 9, 12 }, { -2, -5, -8, -13, 1, 4, 7, 12 },
    { -2, -4, -6, -13, 1, 3, 5, 12 }, { -3, -6, -8, -12, 2, 5, 7, 11 },  { -3, -7, -9, -11, 2, 6, 8, 10 },
    { -4, -7, -8, -11, 3, 6, 7, 10 }, { -3, -5, -8, -11, 2, 4, 7, 10 },  { -2, -6, -8, -10, 1, 5, 7, 9 },
    { -2, -5, -8, -10, 1, 4, 7, 9 },  { -2, -4, -8, -10, 1, 3, 7, 9 },   { -2, -5, -7, -10, 1, 4, 6, 9 },
    { -3, -4, -7, -10, 2, 3, 6, 9 },  { -1, -2, -3, -10, 0, 1, 2, 9 },   { -4, -6, -8, -9, 3, 5, 7, 8 },
    { -3, -5, -7, -9, 2, 4, 6, 8 },
};

// How much each channel's error counts: about the eye's weights for red,
// green and blue, out of 128.
// Even weights for data (Etc2Weights::Even), out of 128 too. Set for each
// block on the thread encoding it.
constexpr int kEyeWeight[3] = { 38, 75, 15 };
constexpr int kEvenWeight[3] = { 43, 43, 42 };
thread_local const int* kWeight = kEyeWeight;

struct Pixels
{
    int c[16][3];  // pixel y * 4 + x
    int a[16];
};

int Clamp255(int v)
{
    return std::clamp(v, 0, 255);
}

int64_t ColourError(const int (&want)[3], int r, int g, int b)
{
    const int dr = want[0] - r;
    const int dg = want[1] - g;
    const int db = want[2] - b;
    return static_cast<int64_t>(kWeight[0] * dr * dr + kWeight[1] * dg * dg + kWeight[2] * db * db);
}

// The error of a whole decoded block against the picture.
int64_t BlockError(const Pixels& px, const uint8_t (&rgba)[64])
{
    int64_t error = 0;
    for (int p = 0; p < 16; ++p)
    {
        error += ColourError(px.c[p], rgba[p * 4], rgba[p * 4 + 1], rgba[p * 4 + 2]);
    }
    return error;
}

void PutBigEndian(uint64_t value, uint8_t* out)
{
    for (int i = 7; i >= 0; --i)
    {
        out[i] = static_cast<uint8_t>(value);
        value >>= 8;
    }
}

uint64_t SetIndex(uint64_t block, int x, int y, int index)
{
    const int i = x * 4 + y;
    return block | (static_cast<uint64_t>((index >> 1) & 1) << (i + 16)) | (static_cast<uint64_t>(index & 1) << i);
}

// A half of the block: which pixels, by flip and side.
struct Half
{
    int pixels[8];  // y * 4 + x
};

Half HalfOf(bool flip, int side)
{
    Half half{};
    int n = 0;
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            const int s = flip ? (y < 2 ? 0 : 1) : (x < 2 ? 0 : 1);
            if (s == side)
            {
                half.pixels[n++] = y * 4 + x;
            }
        }
    }
    return half;
}

struct HalfFit
{
    int64_t error = INT64_MAX;
    int table = 0;
    int indices[8] = {};
};

// The best table and per-pixel steps for a half around base colour `base`.
HalfFit FitHalf(const Pixels& px, const Half& half, const int (&base)[3])
{
    HalfFit best;
    for (int t = 0; t < 8; ++t)
    {
        HalfFit fit;
        fit.table = t;
        fit.error = 0;
        for (int k = 0; k < 8; ++k)
        {
            const int (&want)[3] = px.c[half.pixels[k]];
            int64_t nearest = INT64_MAX;
            for (int index = 0; index < 4; ++index)
            {
                const int step = (index & 2) ? -kModifiers[t][index & 1] : kModifiers[t][index & 1];
                const int64_t e =
                    ColourError(want, Clamp255(base[0] + step), Clamp255(base[1] + step), Clamp255(base[2] + step));
                if (e < nearest)
                {
                    nearest = e;
                    fit.indices[k] = index;
                }
            }
            fit.error += nearest;
            if (fit.error >= best.error)
            {
                break;
            }
        }
        if (fit.error < best.error)
        {
            best = fit;
        }
    }
    return best;
}

void Average(const Pixels& px, const Half& half, double (&out)[3])
{
    for (int ch = 0; ch < 3; ++ch)
    {
        double sum = 0.0;
        for (int k = 0; k < 8; ++k)
        {
            sum += px.c[half.pixels[k]][ch];
        }
        out[ch] = sum / 8.0;
    }
}

struct Candidate
{
    int q[3];  // quantised colour
    HalfFit fit;
};

// Base colours of `levels` steps near the half's average (each channel the
// nearest and its two neighbours), each with its best table.
std::vector<Candidate> HalfCandidates(const Pixels& px, const Half& half, int levels)
{
    double average[3];
    Average(px, half, average);
    const int top = levels - 1;
    int centre[3];
    for (int ch = 0; ch < 3; ++ch)
    {
        centre[ch] = static_cast<int>(std::lround(average[ch] * top / 255.0));
    }
    std::vector<Candidate> candidates;
    candidates.reserve(27);
    for (int dr = -1; dr <= 1; ++dr)
    {
        for (int dg = -1; dg <= 1; ++dg)
        {
            for (int db = -1; db <= 1; ++db)
            {
                Candidate c{ { centre[0] + dr, centre[1] + dg, centre[2] + db }, {} };
                if (c.q[0] < 0 || c.q[0] > top || c.q[1] < 0 || c.q[1] > top || c.q[2] < 0 || c.q[2] > top)
                {
                    continue;
                }
                int base[3];
                for (int ch = 0; ch < 3; ++ch)
                {
                    base[ch] = levels == 16 ? c.q[ch] * 17 : (c.q[ch] << 3) | (c.q[ch] >> 2);
                }
                c.fit = FitHalf(px, half, base);
                candidates.push_back(c);
            }
        }
    }
    return candidates;
}

uint64_t PackIndices(uint64_t block, const Half (&halves)[2], const HalfFit (&fits)[2])
{
    for (int side = 0; side < 2; ++side)
    {
        for (int k = 0; k < 8; ++k)
        {
            const int p = halves[side].pixels[k];
            block = SetIndex(block, p % 4, p / 4, fits[side].indices[k]);
        }
    }
    return block;
}

// The best ETC1 block (individual or differential, either flip), and its error.
uint64_t EncodeEtc1(const Pixels& px, int64_t& outError)
{
    uint64_t best = 0;
    outError = INT64_MAX;
    for (int f = 0; f < 2; ++f)
    {
        const bool flip = f == 1;
        const Half halves[2] = { HalfOf(flip, 0), HalfOf(flip, 1) };

        // Individual: each half its own 4-bit colour.
        {
            HalfFit fits[2];
            int colours[2][3] = {};
            for (int side = 0; side < 2; ++side)
            {
                for (const Candidate& c : HalfCandidates(px, halves[side], 16))
                {
                    if (c.fit.error < fits[side].error)
                    {
                        fits[side] = c.fit;
                        std::memcpy(colours[side], c.q, sizeof(c.q));
                    }
                }
            }
            if (fits[0].error + fits[1].error < outError)
            {
                outError = fits[0].error + fits[1].error;
                uint64_t block =
                    (static_cast<uint64_t>(colours[0][0]) << 60) | (static_cast<uint64_t>(colours[1][0]) << 56) |
                    (static_cast<uint64_t>(colours[0][1]) << 52) | (static_cast<uint64_t>(colours[1][1]) << 48) |
                    (static_cast<uint64_t>(colours[0][2]) << 44) | (static_cast<uint64_t>(colours[1][2]) << 40) |
                    (static_cast<uint64_t>(fits[0].table) << 37) | (static_cast<uint64_t>(fits[1].table) << 34) |
                    (static_cast<uint64_t>(flip ? 1 : 0) << 32);
                best = PackIndices(block, halves, fits);
            }
        }

        // Differential: a 5-bit colour and the other within -4 to +3 of it.
        {
            const std::vector<Candidate> first = HalfCandidates(px, halves[0], 32);
            const std::vector<Candidate> second = HalfCandidates(px, halves[1], 32);
            const Candidate* pick[2] = { nullptr, nullptr };
            int64_t pickError = INT64_MAX;
            for (const Candidate& a : first)
            {
                for (const Candidate& b : second)
                {
                    bool near = true;
                    for (int ch = 0; ch < 3; ++ch)
                    {
                        const int d = b.q[ch] - a.q[ch];
                        near = near && d >= -4 && d <= 3;
                    }
                    if (near && a.fit.error + b.fit.error < pickError)
                    {
                        pickError = a.fit.error + b.fit.error;
                        pick[0] = &a;
                        pick[1] = &b;
                    }
                }
            }
            if (pick[0] && pickError < outError)
            {
                outError = pickError;
                uint64_t block = (1ull << 33) | (static_cast<uint64_t>(flip ? 1 : 0) << 32) |
                                 (static_cast<uint64_t>(pick[0]->fit.table) << 37) |
                                 (static_cast<uint64_t>(pick[1]->fit.table) << 34);
                const int shift[3] = { 59, 51, 43 };
                for (int ch = 0; ch < 3; ++ch)
                {
                    const int d = pick[1]->q[ch] - pick[0]->q[ch];
                    block |= static_cast<uint64_t>(pick[0]->q[ch]) << shift[ch];
                    block |= static_cast<uint64_t>(d & 7) << (shift[ch] - 3);
                }
                const HalfFit fits[2] = { pick[0]->fit, pick[1]->fit };
                best = PackIndices(block, halves, fits);
            }
        }
    }
    return best;
}

// The colour's mode as the decoder reads it: 0 differential, 1 T, 2 H, 3
// planar (the deltas over- or underflowing in red, green or blue).
int DifferentialMode(uint64_t block)
{
    const auto sum = [&](int base, int delta)
    {
        const int b = static_cast<int>((block >> base) & 31);
        const int d = static_cast<int>((block >> delta) & 7);
        return b + (d >= 4 ? d - 8 : d);
    };
    const int r = sum(59, 56);
    const int g = sum(51, 48);
    const int b = sum(43, 40);
    if (r < 0 || r > 31)
    {
        return 1;
    }
    if (g < 0 || g > 31)
    {
        return 2;
    }
    if (b < 0 || b > 31)
    {
        return 3;
    }
    return 0;
}

// Planar: the gradient across the block fitted by least squares, each
// corner then moved a step where that is nearer, channel by channel.
uint64_t EncodePlanar(const Pixels& px)
{
    int origin[3];
    int across[3];
    int down[3];
    for (int ch = 0; ch < 3; ++ch)
    {
        const int top = ch == 1 ? 127 : 63;
        double mean = 0.0;
        double sx = 0.0;
        double sy = 0.0;
        for (int p = 0; p < 16; ++p)
        {
            mean += px.c[p][ch];
        }
        mean /= 16.0;
        for (int p = 0; p < 16; ++p)
        {
            sx += (p % 4 - 1.5) * (px.c[p][ch] - mean);
            sy += (p / 4 - 1.5) * (px.c[p][ch] - mean);
        }
        // x and y each take 0..3 four times: their variance over the block is 5/4.
        const double perX = sx / 20.0;
        const double perY = sy / 20.0;
        const double o = mean - 1.5 * perX - 1.5 * perY;
        const auto quantise = [top](double v)
        { return std::clamp(static_cast<int>(std::lround(v * top / 255.0)), 0, top); };
        const auto expand = [top](int q) { return top == 127 ? (q << 1) | (q >> 6) : (q << 2) | (q >> 4); };
        const int o0 = quantise(o);
        const int h0 = quantise(o + 4.0 * perX);
        const int v0 = quantise(o + 4.0 * perY);
        int64_t bestError = INT64_MAX;
        for (int dO = -1; dO <= 1; ++dO)
        {
            for (int dH = -1; dH <= 1; ++dH)
            {
                for (int dV = -1; dV <= 1; ++dV)
                {
                    const int qo = std::clamp(o0 + dO, 0, top);
                    const int qh = std::clamp(h0 + dH, 0, top);
                    const int qv = std::clamp(v0 + dV, 0, top);
                    const int eo = expand(qo);
                    const int eh = expand(qh);
                    const int ev = expand(qv);
                    int64_t error = 0;
                    for (int p = 0; p < 16; ++p)
                    {
                        const int x = p % 4;
                        const int y = p / 4;
                        const int value = Clamp255((x * (eh - eo) + y * (ev - eo) + 4 * eo + 2) >> 2);
                        const int d = px.c[p][ch] - value;
                        error += static_cast<int64_t>(d) * d;
                    }
                    if (error < bestError)
                    {
                        bestError = error;
                        origin[ch] = qo;
                        across[ch] = qh;
                        down[ch] = qv;
                    }
                }
            }
        }
    }

    uint64_t block = (1ull << 33);
    block |= static_cast<uint64_t>(origin[0]) << 57;
    block |= static_cast<uint64_t>(origin[1] >> 6) << 56;
    block |= static_cast<uint64_t>(origin[1] & 63) << 49;
    block |= static_cast<uint64_t>(origin[2] >> 5) << 48;
    block |= static_cast<uint64_t>((origin[2] >> 3) & 3) << 43;
    block |= static_cast<uint64_t>(origin[2] & 7) << 39;
    block |= static_cast<uint64_t>(across[0] >> 1) << 34;
    block |= static_cast<uint64_t>(across[0] & 1) << 32;
    block |= static_cast<uint64_t>(across[1]) << 25;
    block |= static_cast<uint64_t>(across[2]) << 19;
    block |= static_cast<uint64_t>(down[0]) << 13;
    block |= static_cast<uint64_t>(down[1]) << 6;
    block |= static_cast<uint64_t>(down[2]);

    // The bits planar leaves free (63, 55, 47..45, 42) are set so the decoder
    // sees red and green in range and blue out of it, which marks planar.
    // One setting always does: red's delta is fixed by the colours, and bit 63
    // puts red's base above 15 when the delta is negative and below 16 when
    // not, so their sum stays in range; green likewise with bit 55. Blue's
    // base keeps its two low bits (x) and its delta its two low bits (y):
    // with x + y >= 4 a base of 28 + x and a delta of +y go past 31, and
    // otherwise a base of x and a delta of y - 4 go below 0.
    constexpr int kFree[6] = { 63, 55, 47, 46, 45, 42 };
    for (int combination = 0; combination < 64; ++combination)
    {
        uint64_t candidate = block;
        for (int i = 0; i < 6; ++i)
        {
            if (combination & (1 << i))
            {
                candidate |= 1ull << kFree[i];
            }
        }
        if (DifferentialMode(candidate) == 3)
        {
            return candidate;
        }
    }
    return 0;  // never, as above
}

// T and H: two colours and a distance, for blocks of two colours with an edge
// between (leaves against sky), which the ETC1 halves and planar cannot draw.

constexpr int kDistances[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

// The block's pixels split into two groups by colour (two passes of k-means
// from its two most different pixels), and each group's average.
void TwoGroups(const Pixels& px, double (&means)[2][3])
{
    int a = 0;
    int b = 0;
    int64_t far = -1;
    for (int p = 0; p < 16; ++p)
    {
        for (int q = p + 1; q < 16; ++q)
        {
            const int64_t d = ColourError(px.c[p], px.c[q][0], px.c[q][1], px.c[q][2]);
            if (d > far)
            {
                far = d;
                a = p;
                b = q;
            }
        }
    }
    for (int ch = 0; ch < 3; ++ch)
    {
        means[0][ch] = px.c[a][ch];
        means[1][ch] = px.c[b][ch];
    }
    for (int pass = 0; pass < 2; ++pass)
    {
        double sum[2][3] = {};
        int count[2] = {};
        for (int p = 0; p < 16; ++p)
        {
            double d0 = 0.0;
            double d1 = 0.0;
            for (int ch = 0; ch < 3; ++ch)
            {
                d0 += kWeight[ch] * (px.c[p][ch] - means[0][ch]) * (px.c[p][ch] - means[0][ch]);
                d1 += kWeight[ch] * (px.c[p][ch] - means[1][ch]) * (px.c[p][ch] - means[1][ch]);
            }
            const int g = d1 < d0 ? 1 : 0;
            ++count[g];
            for (int ch = 0; ch < 3; ++ch)
            {
                sum[g][ch] += px.c[p][ch];
            }
        }
        for (int g = 0; g < 2; ++g)
        {
            for (int ch = 0; ch < 3; ++ch)
            {
                if (count[g] > 0)
                {
                    means[g][ch] = sum[g][ch] / count[g];
                }
            }
        }
    }
}

// 4-bit colours near `mean`: the nearest and its six neighbours, a step along
// one channel.
int Near4(const double (&mean)[3], int (&out)[7][3])
{
    int centre[3];
    for (int ch = 0; ch < 3; ++ch)
    {
        centre[ch] = std::clamp(static_cast<int>(std::lround(mean[ch] * 15.0 / 255.0)), 0, 15);
    }
    int n = 0;
    for (int k = 0; k < 7; ++k)
    {
        int c[3] = { centre[0], centre[1], centre[2] };
        if (k > 0)
        {
            c[(k - 1) / 2] += (k % 2) ? 1 : -1;
        }
        if (c[0] < 0 || c[0] > 15 || c[1] < 0 || c[1] > 15 || c[2] < 0 || c[2] > 15)
        {
            continue;
        }
        std::memcpy(out[n++], c, sizeof(c));
    }
    return n;
}

int64_t PaintError(const Pixels& px, int p, const int (&c)[3], int step)
{
    return ColourError(px.c[p], Clamp255(c[0] * 17 + step), Clamp255(c[1] * 17 + step), Clamp255(c[2] * 17 + step));
}

// Sets the free bits of a T or H block so the decoder reads `mode` (1 T,
// 2 H), as planar's are set; 0 if none does.
uint64_t MarkMode(uint64_t block, const int* free, int count, int mode)
{
    for (int combination = 0; combination < (1 << count); ++combination)
    {
        uint64_t candidate = block;
        for (int i = 0; i < count; ++i)
        {
            if (combination & (1 << i))
            {
                candidate |= 1ull << free[i];
            }
        }
        if (DifferentialMode(candidate) == mode)
        {
            return candidate;
        }
    }
    return 0;
}

// Each pixel's paint colour: the nearest of the four.
uint64_t PaintIndices(const Pixels& px, uint64_t block, const int (&paint)[4][3])
{
    for (int p = 0; p < 16; ++p)
    {
        int64_t nearest = INT64_MAX;
        int index = 0;
        for (int k = 0; k < 4; ++k)
        {
            const int64_t e = ColourError(px.c[p], paint[k][0], paint[k][1], paint[k][2]);
            if (e < nearest)
            {
                nearest = e;
                index = k;
            }
        }
        block = SetIndex(block, p % 4, p / 4, index);
    }
    return block;
}

// T: one colour alone, the other with a step either side.
uint64_t EncodeT(const Pixels& px, const double (&means)[2][3])
{
    int64_t bestError = INT64_MAX;
    int best1[3] = {};
    int best2[3] = {};
    int bestD = 0;
    for (int order = 0; order < 2; ++order)
    {
        int lone[7][3];
        int spread[7][3];
        const int nLone = Near4(means[order], lone);
        const int nSpread = Near4(means[1 - order], spread);
        for (int d = 0; d < 8; ++d)
        {
            const int step = kDistances[d];
            for (int s = 0; s < nSpread; ++s)
            {
                int64_t spreadError[16];
                for (int p = 0; p < 16; ++p)
                {
                    spreadError[p] = std::min({ PaintError(px, p, spread[s], 0), PaintError(px, p, spread[s], step),
                                                PaintError(px, p, spread[s], -step) });
                }
                for (int l = 0; l < nLone; ++l)
                {
                    int64_t error = 0;
                    for (int p = 0; p < 16 && error < bestError; ++p)
                    {
                        error += std::min(spreadError[p], PaintError(px, p, lone[l], 0));
                    }
                    if (error < bestError)
                    {
                        bestError = error;
                        std::memcpy(best1, lone[l], sizeof(best1));
                        std::memcpy(best2, spread[s], sizeof(best2));
                        bestD = d;
                    }
                }
            }
        }
    }
    uint64_t block = (1ull << 33);
    block |= static_cast<uint64_t>(best1[0] >> 2) << 59;
    block |= static_cast<uint64_t>(best1[0] & 3) << 56;
    block |= static_cast<uint64_t>(best1[1]) << 52;
    block |= static_cast<uint64_t>(best1[2]) << 48;
    block |= static_cast<uint64_t>(best2[0]) << 44;
    block |= static_cast<uint64_t>(best2[1]) << 40;
    block |= static_cast<uint64_t>(best2[2]) << 36;
    block |= static_cast<uint64_t>(bestD >> 1) << 34;
    block |= static_cast<uint64_t>(bestD & 1) << 32;
    const int step = kDistances[bestD];
    const int paint[4][3] = {
        { best1[0] * 17, best1[1] * 17, best1[2] * 17 },
        { Clamp255(best2[0] * 17 + step), Clamp255(best2[1] * 17 + step), Clamp255(best2[2] * 17 + step) },
        { best2[0] * 17, best2[1] * 17, best2[2] * 17 },
        { Clamp255(best2[0] * 17 - step), Clamp255(best2[1] * 17 - step), Clamp255(best2[2] * 17 - step) },
    };
    block = PaintIndices(px, block, paint);
    // Red's base (63..59) and delta (58..56) must overflow. Free: 63..61, 58.
    // With the colour's bits as x (60..59) and y (57..56): base 28 + x and a
    // delta of +y pass 31 when x + y >= 4, else base x and y - 4 go below 0.
    constexpr int kFree[4] = { 63, 62, 61, 58 };
    return MarkMode(block, kFree, 4, 1);
}

// H: two colours, each with a step either side.
uint64_t EncodeH(const Pixels& px, const double (&means)[2][3])
{
    int first[7][3];
    int second[7][3];
    const int nFirst = Near4(means[0], first);
    const int nSecond = Near4(means[1], second);
    int64_t bestError = INT64_MAX;
    int best[2][3] = {};
    int bestD = 0;
    for (int d = 0; d < 8; ++d)
    {
        const int step = kDistances[d];
        int64_t around[2][7][16];
        for (int c = 0; c < nFirst; ++c)
        {
            for (int p = 0; p < 16; ++p)
            {
                around[0][c][p] = std::min(PaintError(px, p, first[c], step), PaintError(px, p, first[c], -step));
            }
        }
        for (int c = 0; c < nSecond; ++c)
        {
            for (int p = 0; p < 16; ++p)
            {
                around[1][c][p] = std::min(PaintError(px, p, second[c], step), PaintError(px, p, second[c], -step));
            }
        }
        for (int a = 0; a < nFirst; ++a)
        {
            for (int b = 0; b < nSecond; ++b)
            {
                // The distance's lowest bit is which colour is larger, so an odd
                // distance needs the larger first, an even one the smaller;
                // equal colours can only make odd ones.
                const int ka = (first[a][0] << 8) | (first[a][1] << 4) | first[a][2];
                const int kb = (second[b][0] << 8) | (second[b][1] << 4) | second[b][2];
                if (ka == kb && (d & 1) == 0)
                {
                    continue;
                }
                int64_t error = 0;
                for (int p = 0; p < 16 && error < bestError; ++p)
                {
                    error += std::min(around[0][a][p], around[1][b][p]);
                }
                if (error < bestError)
                {
                    bestError = error;
                    const bool firstLarger = ka >= kb;
                    const bool wantLarger = (d & 1) != 0;
                    const int (&c1)[3] = firstLarger == wantLarger ? first[a] : second[b];
                    const int (&c2)[3] = firstLarger == wantLarger ? second[b] : first[a];
                    std::memcpy(best[0], c1, sizeof(best[0]));
                    std::memcpy(best[1], c2, sizeof(best[1]));
                    bestD = d;
                }
            }
        }
    }
    uint64_t block = (1ull << 33);
    block |= static_cast<uint64_t>(best[0][0]) << 59;
    block |= static_cast<uint64_t>(best[0][1] >> 1) << 56;
    block |= static_cast<uint64_t>(best[0][1] & 1) << 52;
    block |= static_cast<uint64_t>(best[0][2] >> 3) << 51;
    block |= static_cast<uint64_t>(best[0][2] & 7) << 47;
    block |= static_cast<uint64_t>(best[1][0]) << 43;
    block |= static_cast<uint64_t>(best[1][1]) << 39;
    block |= static_cast<uint64_t>(best[1][2]) << 35;
    block |= static_cast<uint64_t>(bestD >> 2) << 34;
    block |= static_cast<uint64_t>((bestD >> 1) & 1) << 32;
    const int step = kDistances[bestD];
    int paint[4][3];
    for (int ch = 0; ch < 3; ++ch)
    {
        paint[0][ch] = Clamp255(best[0][ch] * 17 + step);
        paint[1][ch] = Clamp255(best[0][ch] * 17 - step);
        paint[2][ch] = Clamp255(best[1][ch] * 17 + step);
        paint[3][ch] = Clamp255(best[1][ch] * 17 - step);
    }
    block = PaintIndices(px, block, paint);
    // Red in range (63 by red's delta sign, as planar), green overflowing:
    // its base 55..51 keeps two bits, its delta 50..48 two, as blue in planar.
    constexpr int kFree[5] = { 63, 55, 54, 53, 50 };
    return MarkMode(block, kFree, 5, 2);
}

void EncodeColour(const Pixels& px, uint8_t* out)
{
    int64_t etc1Error = 0;
    const uint64_t etc1 = EncodeEtc1(px, etc1Error);
    uint64_t best = etc1;
    uint8_t bytes[8];
    uint8_t decoded[64];
    PutBigEndian(etc1, bytes);
    DecodeEtc2Block(Etc2Format::RGB8, bytes, decoded);
    int64_t bestError = BlockError(px, decoded);

    const auto consider = [&](uint64_t candidate)
    {
        if (candidate == 0)
        {
            return;
        }
        PutBigEndian(candidate, bytes);
        DecodeEtc2Block(Etc2Format::RGB8, bytes, decoded);
        const int64_t error = BlockError(px, decoded);
        if (error < bestError)
        {
            best = candidate;
            bestError = error;
        }
    };
    consider(EncodePlanar(px));
    // T and H only where the block is not already near: they help where two
    // colours meet, and cost the most to search.
    if (bestError > 16 * 128 * 4)
    {
        double means[2][3];
        TwoGroups(px, means);
        consider(EncodeT(px, means));
        consider(EncodeH(px, means));
    }
    PutBigEndian(best, out);
}

void EncodeAlpha(const Pixels& px, uint8_t* out)
{
    int lowest = 255;
    int highest = 0;
    for (int p = 0; p < 16; ++p)
    {
        lowest = std::min(lowest, px.a[p]);
        highest = std::max(highest, px.a[p]);
    }
    int bestBase = lowest;
    int bestMultiplier = 0;
    int bestTable = 0;
    int bestIndices[16] = {};
    int64_t bestError = INT64_MAX;
    if (lowest == highest)
    {
        // One alpha: the base alone, with no steps.
        bestError = 0;
    }
    for (int t = 0; t < 16 && bestError > 0; ++t)
    {
        const int* steps = kAlphaModifiers[t];
        const int least = steps[3];
        const int most = steps[7];
        const int guess = static_cast<int>(std::lround(static_cast<double>(highest - lowest) / (most - least)));
        for (int m = std::max(1, guess - 1); m <= std::min(15, guess + 1); ++m)
        {
            const int centre = static_cast<int>(std::lround((lowest + highest) / 2.0 - (most + least) * m / 2.0));
            for (int base = std::max(0, centre - 2); base <= std::min(255, centre + 2); ++base)
            {
                int64_t error = 0;
                int indices[16];
                for (int p = 0; p < 16 && error < bestError; ++p)
                {
                    int nearest = INT32_MAX;
                    for (int k = 0; k < 8; ++k)
                    {
                        const int d = px.a[p] - Clamp255(base + steps[k] * m);
                        if (d * d < nearest)
                        {
                            nearest = d * d;
                            indices[p] = k;
                        }
                    }
                    error += nearest;
                }
                if (error < bestError)
                {
                    bestError = error;
                    bestBase = base;
                    bestMultiplier = m;
                    bestTable = t;
                    std::memcpy(bestIndices, indices, sizeof(indices));
                }
            }
        }
    }
    uint64_t block = (static_cast<uint64_t>(bestBase) << 56) | (static_cast<uint64_t>(bestMultiplier) << 52) |
                     (static_cast<uint64_t>(bestTable) << 48);
    for (int x = 0; x < 4; ++x)
    {
        for (int y = 0; y < 4; ++y)
        {
            const int i = x * 4 + y;
            block |= static_cast<uint64_t>(bestIndices[y * 4 + x]) << (45 - 3 * i);
        }
    }
    PutBigEndian(block, out);
}

Pixels Read(const uint8_t (&rgba)[64])
{
    Pixels px{};
    for (int p = 0; p < 16; ++p)
    {
        px.c[p][0] = rgba[p * 4];
        px.c[p][1] = rgba[p * 4 + 1];
        px.c[p][2] = rgba[p * 4 + 2];
        px.a[p] = rgba[p * 4 + 3];
    }
    return px;
}

}  // namespace

void EncodeEtc2Block(Etc2Format format, const uint8_t rgba[64], uint8_t* out, Etc2Weights weights)
{
    kWeight = weights == Etc2Weights::Even ? kEvenWeight : kEyeWeight;
    uint8_t copy[64];
    std::memcpy(copy, rgba, sizeof(copy));
    const Pixels px = Read(copy);
    if (format == Etc2Format::RGBA8)
    {
        EncodeAlpha(px, out);
        EncodeColour(px, out + 8);
        return;
    }
    EncodeColour(px, out);
}

void EncodeEtc2Image(Etc2Format format, const uint8_t* rgba, int width, int height, uint8_t* out, Etc2Weights weights)
{
    const int across = (width + 3) / 4;
    const int down = (height + 3) / 4;
    const size_t blockBytes = Etc2BlockBytes(format);
    const auto encodeRows = [&](int firstRow, int step)
    {
        uint8_t block[64];
        for (int by = firstRow; by < down; by += step)
        {
            for (int bx = 0; bx < across; ++bx)
            {
                for (int y = 0; y < 4; ++y)
                {
                    const int sy = std::min(by * 4 + y, height - 1);
                    for (int x = 0; x < 4; ++x)
                    {
                        const int sx = std::min(bx * 4 + x, width - 1);
                        std::memcpy(block + (y * 4 + x) * 4, rgba + (static_cast<size_t>(sy) * width + sx) * 4, 4);
                    }
                }
                EncodeEtc2Block(format, block, out + (static_cast<size_t>(by) * across + bx) * blockBytes, weights);
            }
        }
    };
    const int threads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 1, std::max(1, down));
    std::vector<std::thread> workers;
    for (int t = 1; t < threads; ++t)
    {
        workers.emplace_back(encodeRows, t, threads);
    }
    encodeRows(0, threads);
    for (std::thread& worker : workers)
    {
        worker.join();
    }
}

}  // namespace DekiRendering

#endif  // DEKI_EDITOR
