#include "GpuCounters.h"

#include <algorithm>
#include <mutex>

namespace DekiRendering
{
namespace
{

std::mutex& ListMutex()
{
    static std::mutex s_Mutex;
    return s_Mutex;
}

std::vector<GpuCounterSource*>& List()
{
    static std::vector<GpuCounterSource*> s_Sources;
    return s_Sources;
}

}  // namespace

GpuCounterSource::~GpuCounterSource() = default;

void AddGpuCounterSource(GpuCounterSource* source)
{
    std::lock_guard<std::mutex> lock(ListMutex());
    if (source && std::find(List().begin(), List().end(), source) == List().end())
    {
        List().push_back(source);
    }
}

void RemoveGpuCounterSource(GpuCounterSource* source)
{
    std::lock_guard<std::mutex> lock(ListMutex());
    List().erase(std::remove(List().begin(), List().end(), source), List().end());
}

std::vector<GpuCounterSource*> GpuCounterSources()
{
    std::lock_guard<std::mutex> lock(ListMutex());
    return List();
}

}  // namespace DekiRendering
