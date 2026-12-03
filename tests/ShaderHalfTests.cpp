// HLSL's `half` in a shader: what OpenGL ES calls mediump, which a GPU with
// 16-bit arithmetic runs at it (deki-editor's ShaderCompiler).

#include <deki-editor/ShaderCompiler.h>

#include <gtest/gtest.h>

#include <string>

namespace
{

const char* const kHalfShader = R"(
struct Pixel
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float4 FragmentMain(Pixel i) : SV_Target
{
    half2 a = half2(i.uv);
    half b = a.x * a.y + half(0.25);
    return float4(b, a, 1.0);
}
)";

bool Compile(const char* source, DekiEditor::ShaderStageText& out, std::string& errors)
{
    DekiEditor::ShaderCompileRequest request;
    request.source = source;
    request.fileName = "half.shader";
    request.stage = DekiEditor::ShaderStage::Fragment;
    request.entry = "FragmentMain";
    return DekiEditor::ShaderCompiler::Compile(request, out, errors);
}

}  // namespace

TEST(ShaderHalf, HalfIsMediumPrecisionInGlslEs)
{
    if (!DekiEditor::ShaderCompiler::IsAvailable())
    {
        GTEST_SKIP() << "no HLSL compiler (Slang) beside the tests";
    }
    DekiEditor::ShaderStageText out;
    std::string errors;
    ASSERT_TRUE(Compile(kHalfShader, out, errors)) << errors;
    EXPECT_NE(out.es.find("mediump"), std::string::npos) << out.es;
    EXPECT_EQ(out.es.find("#extension"), std::string::npos) << out.es;
    EXPECT_EQ(out.es.find("float16"), std::string::npos) << out.es;
    // Its constant keeps its value as a 32-bit float.
    EXPECT_NE(out.es.find("0.25"), std::string::npos) << out.es;
    // Desktop OpenGL has no precisions: plain floats.
    EXPECT_EQ(out.gl.find("#extension"), std::string::npos) << out.gl;
}

TEST(ShaderHalf, AShaderWithoutHalfIsAllHighPrecision)
{
    if (!DekiEditor::ShaderCompiler::IsAvailable())
    {
        GTEST_SKIP() << "no HLSL compiler (Slang) beside the tests";
    }
    const char* const source = R"(
float4 FragmentMain(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(uv * 0.5, 0.0, 1.0);
}
)";
    DekiEditor::ShaderStageText out;
    std::string errors;
    ASSERT_TRUE(Compile(source, out, errors)) << errors;
    EXPECT_EQ(out.es.find("mediump"), std::string::npos) << out.es;
}
