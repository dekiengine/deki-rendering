// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// shader_cost: what a .shader costs on a GPU (ShaderCost.h), for agents, as
// its Inspector shows it.

#include "../ShaderAsset.h"
#include "ShaderCost.h"

#include <deki-editor/AssetPipeline.h>
#include <deki-editor/CliTool.h>
#include <deki-editor/EditorRegistry.h>
#include <deki-editor/Paths.h>
#include <deki-editor/TargetCards.h>
#include <deki-editor/build/PlatformConfig.h>

#include <nlohmann/json.hpp>

#include <fstream>
#include <iterator>

namespace DekiEditor
{
namespace
{

using json = nlohmann::json;

json PartJson(const DekiRendering::ShaderPartCost& part)
{
    json units = json::object();
    for (const auto& unit : part.units)
    {
        units[unit.first] = unit.second;
    }
    auto cycles = [](float value) { return value < 0.0f ? json(nullptr) : json(value); };
    return json{ { "name", part.name },
                 { "shortest", cycles(part.shortest) },
                 { "longest", cycles(part.longest) },
                 { "total", cycles(part.total) },
                 { "bound", part.bound },
                 { "units", units },
                 { "registers", part.registers },
                 { "occupancy", part.occupancy },
                 { "spilledBytes", part.spilledBytes },
                 { "halfPrecision", part.halfPrecision } };
}

json StageJson(const DekiRendering::ShaderStageCost& stage)
{
    if (!stage.measured)
    {
        return json{ { "error", stage.error } };
    }
    json parts = json::array();
    for (const DekiRendering::ShaderPartCost& part : stage.parts)
    {
        parts.push_back(PartJson(part));
    }
    return json{ { "parts", parts }, { "notes", stage.notes } };
}

class ShaderCostTool : public CliTool
{
public:
    const char* GetToolName() const override { return "shader_cost"; }
    const char* GetToolDescription() const override
    {
        return "What a .shader costs on a GPU, measured by the package that knows it (deki-mali for Mali): for "
               "each program it compiled to, cycles a pixel and a vertex along the cheapest and dearest path "
               "and with every branch, the unit that bounds it, registers, thread occupancy, bytes spilled and "
               "how much of the math is 16-bit. `gpu` defaults to the first of the project's boards that names "
               "one.";
    }
    const char* GetInputSchema() const override
    {
        return R"JSON({"type":"object","properties":{
"shader":{"type":"string","description":"The .shader: its project path (assets/shaders/x.shader) or GUID"},
"gpu":{"type":"string","description":"e.g. Mali-G31; default: the first project board that names its GPU"}},
"required":["shader"]})JSON";
    }

    bool Run(const CliToolContext& context, const std::string& argsJson, std::string& resultJson,
             std::string& error) override
    {
        const json args = json::parse(argsJson, nullptr, false);
        AssetPipeline* pipeline = AssetPipeline::Instance();
        if (!args.is_object() || !args.contains("shader") || !pipeline)
        {
            error = pipeline ? "needs shader" : "no project is open";
            return false;
        }
        const std::string shader = args.value("shader", "");
        const AssetInfo* info = pipeline->GetAssetInfo(shader);
        if (!info)
        {
            info = pipeline->GetAssetInfoByGuid(shader);
        }
        if (!info)
        {
            error = shader + " is not an asset of the project";
            return false;
        }
        std::ifstream in(GetCachePath(pipeline->GetProjectPath(), info->guid), std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        DekiRendering::ShaderAsset asset;
        if (bytes.empty() || !asset.Parse(bytes.data(), bytes.size()))
        {
            error = info->path + " has not compiled (the Console says why)";
            return false;
        }

        std::string gpu = args.value("gpu", "");
        for (const PlatformConfig* platform : ProjectTargets(context.projectPath))
        {
            if (gpu.empty())
            {
                gpu = platform->Option("gpu");
            }
        }
        if (gpu.empty())
        {
            std::vector<std::string> missing;
            const std::vector<std::string> gpus = DekiRendering::ShaderCostGpus(&missing);
            error = "no gpu given and no board of the project names one; measured: " + json(gpus).dump() +
                    (missing.empty() ? "" : "; " + json(missing).dump());
            return false;
        }

        std::vector<DekiRendering::ShaderProgramCost> costs;
        if (!DekiRendering::MeasureShaderCost(gpu, asset.Programs(), costs, error))
        {
            std::vector<std::string> missing;
            DekiRendering::ShaderCostGpus(&missing);
            for (const std::string& why : missing)
            {
                error += "; " + why;
            }
            return false;
        }
        json programs = json::array();
        for (const DekiRendering::ShaderProgramCost& cost : costs)
        {
            programs.push_back(json{
                { "use", cost.use }, { "fragment", StageJson(cost.fragment) }, { "vertex", StageJson(cost.vertex) } });
        }
        resultJson = json{ { "shader", info->path }, { "gpu", gpu }, { "programs", programs } }.dump();
        return true;
    }
};
REGISTER_EDITOR(ShaderCostTool)

}  // namespace
}  // namespace DekiEditor

#endif  // DEKI_EDITOR
