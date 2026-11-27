// The ETC2 decoder against the one that counts: the GPU's. Blocks of every
// mode are uploaded as ETC2, drawn texel for texel into an ordinary texture
// and read back; our decoder must give the same bytes. Skipped where there is
// no OpenGL, or its driver does not read ETC2.

#include <gtest/gtest.h>

#include "deki-rendering/Etc2.h"
#include "deki-rendering/GLApi.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace DekiRendering;
using namespace DekiGL;

namespace
{

constexpr int kSize = 64;  // pixels a side: 256 blocks

// The same blocks every run.
class Bits64
{
public:
    uint64_t Next()
    {
        m_State ^= m_State << 13;
        m_State ^= m_State >> 7;
        m_State ^= m_State << 17;
        return m_State;
    }

private:
    uint64_t m_State = 0x9E3779B97F4A7C15ull;
};

void PutBigEndian(uint64_t value, uint8_t* out)
{
    for (int i = 7; i >= 0; --i)
    {
        out[i] = static_cast<uint8_t>(value);
        value >>= 8;
    }
}

enum class Mode
{
    Individual,
    Differential,
    T,
    H,
    Planar
};

// The mode a colour block is in, as the decoder reads it.
Mode ModeOf(uint64_t block)
{
    if (((block >> 33) & 1) == 0)
    {
        return Mode::Individual;
    }
    const auto in = [](int base, int delta) { return base + (delta >= 4 ? delta - 8 : delta); };
    const int r = in(static_cast<int>((block >> 59) & 31), static_cast<int>((block >> 56) & 7));
    const int g = in(static_cast<int>((block >> 51) & 31), static_cast<int>((block >> 48) & 7));
    const int b = in(static_cast<int>((block >> 43) & 31), static_cast<int>((block >> 40) & 7));
    if (r < 0 || r > 31)
    {
        return Mode::T;
    }
    if (g < 0 || g > 31)
    {
        return Mode::H;
    }
    if (b < 0 || b > 31)
    {
        return Mode::Planar;
    }
    return Mode::Differential;
}

// A colour block of each mode in turn, its other bits random.
uint64_t ColourBlock(Bits64& bits, int i)
{
    uint64_t block = bits.Next();
    switch (i % 5)
    {
        case 0:  // individual
            block &= ~(1ull << 33);
            break;
        case 1:  // differential: no channel overflows
            block |= 1ull << 33;
            block &= ~((7ull << 56) | (7ull << 48) | (7ull << 40));  // deltas of 0
            break;
        case 2:  // T: red 31 + 1
            block |= (1ull << 33) | (31ull << 59);
            block = (block & ~(7ull << 56)) | (1ull << 56);
            break;
        case 3:  // H: red in range, green 31 + 1
            block |= 1ull << 33;
            block &= ~((31ull << 59) | (7ull << 56));
            block |= 31ull << 51;
            block = (block & ~(7ull << 48)) | (1ull << 48);
            break;
        default:  // planar: red and green in range, blue 0 - 1
            block |= 1ull << 33;
            block &= ~((31ull << 59) | (7ull << 56) | (31ull << 51) | (7ull << 48) | (31ull << 43));
            block = (block & ~(7ull << 40)) | (7ull << 40);
            break;
    }
    return block;
}

std::vector<uint8_t> MakeBlocks(Etc2Format format, int (&modes)[5])
{
    Bits64 bits;
    const int blocks = (kSize / 4) * (kSize / 4);
    std::vector<uint8_t> data(Etc2ImageBytes(format, kSize, kSize));
    for (int i = 0; i < blocks; ++i)
    {
        uint8_t* out = data.data() + i * Etc2BlockBytes(format);
        const uint64_t colour = ColourBlock(bits, i);
        ++modes[static_cast<int>(ModeOf(colour))];
        if (format == Etc2Format::RGBA8)
        {
            PutBigEndian(bits.Next(), out);  // any alpha block is valid
            out += 8;
        }
        PutBigEndian(colour, out);
    }
    return data;
}

GLuint Compile(const GL& gl, GLenum type, const std::string& text)
{
    const GLuint shader = gl.CreateShader(type);
    const char* source = text.c_str();
    gl.ShaderSource(shader, 1, &source, nullptr);
    gl.CompileShader(shader);
    GLint ok = 0;
    gl.GetShaderiv(shader, gl::COMPILE_STATUS, &ok);
    return ok ? shader : 0;
}

// What the GPU makes of `data`, read back row by row from the top, or empty
// when it cannot read the format.
std::vector<uint8_t> GpuDecode(const GLContext& context, Etc2Format format, const std::vector<uint8_t>& data)
{
    const GL& gl = context.Functions();
    while (gl.GetError() != 0)
    {
    }
    GLuint source = 0;
    gl.GenTextures(1, &source);
    gl.BindTexture(gl::TEXTURE_2D, source);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::NEAREST));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::NEAREST));
    gl.CompressedTexImage2D(gl::TEXTURE_2D, 0,
                            format == Etc2Format::RGBA8 ? gl::COMPRESSED_RGBA8_ETC2_EAC : gl::COMPRESSED_RGB8_ETC2,
                            kSize, kSize, 0, static_cast<GLsizei>(data.size()), data.data());
    if (gl.GetError() != 0)
    {
        gl.DeleteTextures(1, &source);
        return {};
    }

    GLuint target = 0;
    GLuint framebuffer = 0;
    gl.GenTextures(1, &target);
    gl.BindTexture(gl::TEXTURE_2D, target);
    gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::RGBA8), kSize, kSize, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                  nullptr);
    gl.GenFramebuffers(1, &framebuffer);
    gl.BindFramebuffer(gl::FRAMEBUFFER, framebuffer);
    gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, target, 0);

    const std::string version =
        context.IsES() ? "#version 300 es\nprecision highp float;\nprecision highp int;\n" : "#version 330 core\n";
    const GLuint vertex = Compile(gl, gl::VERTEX_SHADER, version + R"(
void main()
{
    vec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)");
    const GLuint fragment = Compile(gl, gl::FRAGMENT_SHADER, version + R"(
uniform highp sampler2D uBlocks;
out vec4 color;
void main()
{
    color = texelFetch(uBlocks, ivec2(gl_FragCoord.xy), 0);
}
)");
    std::vector<uint8_t> pixels;
    const GLuint program = gl.CreateProgram();
    gl.AttachShader(program, vertex);
    gl.AttachShader(program, fragment);
    gl.LinkProgram(program);
    GLint linked = 0;
    gl.GetProgramiv(program, gl::LINK_STATUS, &linked);
    if (vertex && fragment && linked && gl.CheckFramebufferStatus(gl::FRAMEBUFFER) == gl::FRAMEBUFFER_COMPLETE)
    {
        GLuint vertices = 0;
        gl.GenVertexArrays(1, &vertices);
        gl.BindVertexArray(vertices);
        gl.UseProgram(program);
        gl.ActiveTexture(0x84C0);  // unit 0
        gl.BindTexture(gl::TEXTURE_2D, source);
        gl.Uniform1i(gl.GetUniformLocation(program, "uBlocks"), 0);
        gl.Viewport(0, 0, kSize, kSize);
        gl.Disable(0x0BE2);  // blending
        gl.DrawArrays(gl::TRIANGLES, 0, 3);
        // Texel row y lands in framebuffer row y: read bottom up, it is the
        // image top first.
        pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
        gl.PixelStorei(gl::PACK_ALIGNMENT, 1);
        gl.ReadPixels(0, 0, kSize, kSize, gl::RGBA, gl::UNSIGNED_BYTE, pixels.data());
        gl.BindVertexArray(0);
        gl.DeleteVertexArrays(1, &vertices);
    }
    gl.UseProgram(0);
    gl.DeleteProgram(program);
    gl.DeleteShader(vertex);
    gl.DeleteShader(fragment);
    gl.BindFramebuffer(gl::FRAMEBUFFER, 0);
    gl.DeleteFramebuffers(1, &framebuffer);
    gl.DeleteTextures(1, &target);
    gl.DeleteTextures(1, &source);
    return pixels;
}

void ExpectSameAsGpu(Etc2Format format)
{
    std::shared_ptr<GLContext> context = SharedContext();
    if (!context || !context->MakeCurrent())
    {
        GTEST_SKIP() << "no OpenGL on this machine";
    }
    int modes[5] = {};
    const std::vector<uint8_t> data = MakeBlocks(format, modes);
    for (int m = 0; m < 5; ++m)
    {
        ASSERT_GT(modes[m], 30) << "mode " << m << " is not tried";
    }
    const std::vector<uint8_t> gpu = GpuDecode(*context, format, data);
    if (gpu.empty())
    {
        GTEST_SKIP() << "this GPU does not read ETC2";
    }
    std::vector<uint8_t> ours(static_cast<size_t>(kSize) * kSize * 4);
    DecodeEtc2Image(format, data.data(), kSize, kSize, ours.data());

    int wrong = 0;
    int wrongByMode[5] = {};
    for (int y = 0; y < kSize; ++y)
    {
        for (int x = 0; x < kSize; ++x)
        {
            const size_t at = (static_cast<size_t>(y) * kSize + x) * 4;
            const bool same = ours[at] == gpu[at] && ours[at + 1] == gpu[at + 1] && ours[at + 2] == gpu[at + 2] &&
                              ours[at + 3] == gpu[at + 3];
            if (!same)
            {
                const int block = (y / 4) * (kSize / 4) + (x / 4);
                const uint8_t* colour =
                    data.data() + block * Etc2BlockBytes(format) + (format == Etc2Format::RGBA8 ? 8 : 0);
                uint64_t bits = 0;
                for (int i = 0; i < 8; ++i)
                {
                    bits = (bits << 8) | colour[i];
                }
                const int mode = static_cast<int>(ModeOf(bits));
                if (++wrongByMode[mode] <= 2)
                {
                    ADD_FAILURE() << "pixel " << x << "," << y << " (mode " << mode << "): ours " << int(ours[at])
                                  << "," << int(ours[at + 1]) << "," << int(ours[at + 2]) << "," << int(ours[at + 3])
                                  << ", the GPU's " << int(gpu[at]) << "," << int(gpu[at + 1]) << ","
                                  << int(gpu[at + 2]) << "," << int(gpu[at + 3]);
                }
                ++wrong;
            }
        }
    }
    EXPECT_EQ(wrong, 0) << "by mode (individual, differential, T, H, planar): " << wrongByMode[0] << " "
                        << wrongByMode[1] << " " << wrongByMode[2] << " " << wrongByMode[3] << " " << wrongByMode[4];
}

}  // namespace

TEST(Etc2, ColourBlocksDecodeAsTheGpuDecodesThem)
{
    ExpectSameAsGpu(Etc2Format::RGB8);
}

TEST(Etc2, ColourAndAlphaBlocksDecodeAsTheGpuDecodesThem)
{
    ExpectSameAsGpu(Etc2Format::RGBA8);
}

// Without a GPU: one block worked out by hand. Individual mode, both halves
// side by side, the left grey 0x88 with table 0, the right 0x44 with table 7;
// every pixel's index 0 (+small step).
TEST(Etc2, AnIndividualBlockByHand)
{
    const uint8_t block[8] = { 0x84, 0x84, 0x84, 0x1C, 0x00, 0x00, 0x00, 0x00 };
    uint8_t rgba[64];
    DecodeEtc2Block(Etc2Format::RGB8, block, rgba);
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            const uint8_t* p = rgba + (y * 4 + x) * 4;
            const int expected = x < 2 ? 0x88 + 2 : 0x44 + 47;
            EXPECT_EQ(p[0], expected) << x << "," << y;
            EXPECT_EQ(p[1], expected);
            EXPECT_EQ(p[2], expected);
            EXPECT_EQ(p[3], 255);
        }
    }
}

TEST(Etc2, ImagesCutAtTheirEdges)
{
    // 6x5 pixels: 2x2 blocks, the right and bottom ones cut.
    EXPECT_EQ(Etc2ImageBytes(Etc2Format::RGB8, 6, 5), 32u);
    EXPECT_EQ(Etc2ImageBytes(Etc2Format::RGBA8, 6, 5), 64u);
    std::vector<uint8_t> blocks(32, 0);
    std::vector<uint8_t> rgba(6 * 5 * 4 + 4, 0xEE);
    DecodeEtc2Image(Etc2Format::RGB8, blocks.data(), 6, 5, rgba.data());
    EXPECT_EQ(rgba[6 * 5 * 4], 0xEE) << "nothing written past the image";
}
