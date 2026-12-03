// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

#include "ShaderCost.h"

#include <deki-editor/build/PlatformConfig.h>

#include <algorithm>
#include <mutex>
#include <shared_mutex>

namespace DekiRendering
{
namespace
{

std::mutex& ListMutex()
{
    static std::mutex s_Mutex;
    return s_Mutex;
}

/// Held shared while a source is asked anything, and alone while one is
/// removed: a package unloading waits for a measurement to end before its
/// code goes.
std::shared_mutex& UseMutex()
{
    static std::shared_mutex s_Mutex;
    return s_Mutex;
}

std::vector<ShaderCostSource*>& Sources()
{
    static std::vector<ShaderCostSource*> s_Sources;
    return s_Sources;
}

std::vector<ShaderCostSource*> SourcesNow()
{
    std::lock_guard<std::mutex> lock(ListMutex());
    return Sources();
}

}  // namespace

ShaderCostSource::~ShaderCostSource() = default;

void AddShaderCostSource(ShaderCostSource* source)
{
    std::lock_guard<std::mutex> lock(ListMutex());
    if (std::find(Sources().begin(), Sources().end(), source) == Sources().end())
    {
        Sources().push_back(source);
    }
}

void RemoveShaderCostSource(ShaderCostSource* source)
{
    std::unique_lock<std::shared_mutex> use(UseMutex());
    std::lock_guard<std::mutex> lock(ListMutex());
    Sources().erase(std::remove(Sources().begin(), Sources().end(), source), Sources().end());
}

std::vector<std::string> ShaderCostGpus(std::vector<std::string>* missing)
{
    std::shared_lock<std::shared_mutex> use(UseMutex());
    std::vector<std::string> gpus;
    for (ShaderCostSource* source : SourcesNow())
    {
        const std::vector<std::string> its = source->Gpus();
        if (its.empty() && missing)
        {
            missing->push_back(source->Missing());
        }
        for (const std::string& gpu : its)
        {
            if (std::find(gpus.begin(), gpus.end(), gpu) == gpus.end())
            {
                gpus.push_back(gpu);
            }
        }
    }
    return gpus;
}

std::string BoardGpu(const std::string& platformId)
{
    const DekiEditor::PlatformConfig* platform = DekiEditor::PlatformRegistry::Instance().GetPlatform(platformId);
    return platform ? platform->Option("gpu") : std::string();
}

bool MeasureShaderCost(const std::string& gpu, const std::vector<ShaderProgram>& programs,
                       std::vector<ShaderProgramCost>& out, std::string& error)
{
    std::shared_lock<std::shared_mutex> use(UseMutex());
    ShaderCostSource* measurer = nullptr;
    for (ShaderCostSource* source : SourcesNow())
    {
        const std::vector<std::string> gpus = source->Gpus();
        if (std::find(gpus.begin(), gpus.end(), gpu) != gpus.end())
        {
            measurer = source;
            break;
        }
    }
    if (!measurer)
    {
        error = "no package measures shaders on " + (gpu.empty() ? std::string("this GPU") : gpu);
        return false;
    }
    out.clear();
    for (const ShaderProgram& program : programs)
    {
        ShaderProgramCost cost;
        cost.use = program.use;
        cost.vertex = measurer->Measure(gpu, false, program.es.vertex);
        cost.fragment = measurer->Measure(gpu, true, program.es.fragment);
        out.push_back(std::move(cost));
    }
    return true;
}

}  // namespace DekiRendering

#endif  // DEKI_EDITOR
