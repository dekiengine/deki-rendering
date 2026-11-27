// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The GPU's stages, where they ran (GLGpuTimer.h), for the editor's Profiler
// timeline: timed while the Profiler records, in the GPU lane under the
// CPU's work.

#include <deki-editor/ProfilerSources.h>
#include "../RenderProfiler.h"

#include <vector>

namespace DekiEditor
{

namespace
{
class GpuProfilerSource : public ProfilerSource
{
public:
    const char* Lane() const override { return "GPU"; }

    void SetRecording(bool recording) override { DekiRendering::RenderProfiler::WantGpuSpans(recording); }

    void Collect(std::vector<ProfilerSpan>& out) override
    {
        for (const DekiRendering::RenderProfiler::GpuSpan& span : DekiRendering::RenderProfiler::TakeGpuSpans())
        {
            ProfilerSpan s;
            s.name = span.name;
            s.startUs = span.startUs;
            s.endUs = span.endUs;
            out.push_back(std::move(s));
        }
    }
};

// Added as the package loads; removed before it unloads, so the Profiler
// never calls into a package that is gone.
struct GpuProfilerSourceRegistrar
{
    GpuProfilerSource source;

    GpuProfilerSourceRegistrar() { AddProfilerSource(&source); }
    ~GpuProfilerSourceRegistrar()
    {
        RemoveProfilerSource(&source);
        DekiRendering::RenderProfiler::WantGpuSpans(false);
    }
};

GpuProfilerSourceRegistrar s_GpuProfilerSource;
}  // namespace

}  // namespace DekiEditor

#endif  // DEKI_EDITOR
