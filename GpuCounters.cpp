#include "GpuCounters.h"

#include <algorithm>
#include <mutex>

namespace DekiRendering
{
namespace
{

// A C++ library built for one thread (the Pico SDK's) has no std::mutex.
// There is no other thread to keep out there, so the lock does nothing.
#if defined(__STDCPP_THREADS__)
using ListLock = std::mutex;
#else
struct ListLock
{
    void lock() {}
    void unlock() {}
};
#endif

ListLock& ListMutex()
{
    static ListLock s_Mutex;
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
    std::lock_guard<ListLock> lock(ListMutex());
    if (source && std::find(List().begin(), List().end(), source) == List().end())
    {
        List().push_back(source);
    }
}

void RemoveGpuCounterSource(GpuCounterSource* source)
{
    std::lock_guard<ListLock> lock(ListMutex());
    List().erase(std::remove(List().begin(), List().end(), source), List().end());
}

std::vector<GpuCounterSource*> GpuCounterSources()
{
    std::lock_guard<ListLock> lock(ListMutex());
    return List();
}

}  // namespace DekiRendering
