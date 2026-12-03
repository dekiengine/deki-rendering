#pragma once

// What a shader costs on a GPU, measured by whichever package knows that
// GPU: deki-mali runs Arm's Mali Offline Compiler, another package could run
// another vendor's tool. deki-rendering only asks, shows the answer in a
// .shader's Inspector and gives it to agents (shader_cost); it knows no GPU.
//
// Editor only.

#ifdef DEKI_EDITOR

#include "../DekiRenderingPackage.h"
#include "../ShaderAsset.h"

#include <string>
#include <vector>

namespace DekiRendering
{

/// A part of a stage the GPU runs on its own: a fragment shader is one, a
/// vertex shader may be two on a tiler (the position, which every vertex
/// runs, and the rest, which only the vertices of triangles that show run).
struct ShaderPartCost
{
    std::string name;  // "Main", "Position", "Varying": the tool's own
    // Cycles a pixel or a vertex in the unit that bounds it, along the
    // cheapest and the dearest path through the code, and with every branch
    // taken. Below 0 when the tool cannot tell (a loop it cannot count).
    float shortest = -1.0f;
    float longest = -1.0f;
    float total = -1.0f;
    std::string bound;  // the unit that bounds `total`: "arithmetic", "texture", ...
    // `total` in each unit, as the tool names them.
    std::vector<std::pair<std::string, float>> units;
    int registers = -1;      // work registers used, -1 unknown
    int occupancy = -1;      // percent of the threads a core can hold that it holds, -1 unknown
    int spilledBytes = 0;    // bytes a thread keeps in memory for want of registers
    int halfPrecision = -1;  // percent of the arithmetic in 16 bits, -1 unknown
};

/// One stage of a program, measured.
struct ShaderStageCost
{
    bool measured = false;
    std::string error;  // why not, when not
    std::vector<ShaderPartCost> parts;
    std::vector<std::string> notes;  // what the tool says besides
};

/// A program (a use of the .shader) measured on a GPU.
struct ShaderProgramCost
{
    std::string use;
    ShaderStageCost vertex;
    ShaderStageCost fragment;
};

/// A package that measures shaders on the GPUs it knows. Added as the package
/// loads and removed before it unloads (AddShaderCostSource).
class DEKI_RENDERING_API ShaderCostSource
{
public:
    virtual ~ShaderCostSource();

    /// What measures: "Mali Offline Compiler".
    virtual const char* Name() const = 0;
    /// The GPUs it measures, as boards name them ("Mali-G31"). Empty while
    /// its tool is missing.
    virtual std::vector<std::string> Gpus() = 0;
    /// Why it measures nothing, when its tool is missing: what to install,
    /// and where it looked. Empty when it works.
    virtual std::string Missing() = 0;
    /// Measures OpenGL ES 3.0 text of one stage on `gpu`. May be slow (it
    /// may run a program) and is called off the main thread.
    virtual ShaderStageCost Measure(const std::string& gpu, bool fragment, const std::string& glslEs) = 0;
};

DEKI_RENDERING_API void AddShaderCostSource(ShaderCostSource* source);
DEKI_RENDERING_API void RemoveShaderCostSource(ShaderCostSource* source);

/// Every GPU some source measures, and every source's Missing() for the ones
/// that measure none.
DEKI_RENDERING_API std::vector<std::string> ShaderCostGpus(std::vector<std::string>* missing = nullptr);

/// The GPU a board names: its platform's "gpu" option (frameworkOptions), or
/// empty.
DEKI_RENDERING_API std::string BoardGpu(const std::string& platformId);

/// Measures every program of `programs` on `gpu`. False, with why in
/// `error`, when no source measures that GPU. Slow: call it off the main
/// thread.
DEKI_RENDERING_API bool MeasureShaderCost(const std::string& gpu, const std::vector<ShaderProgram>& programs,
                                          std::vector<ShaderProgramCost>& out, std::string& error);

}  // namespace DekiRendering

#endif  // DEKI_EDITOR
