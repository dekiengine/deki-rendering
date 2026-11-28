// Only where the platform has OpenGL: the build defines DEKI_CAPABILITY_OPENGL
// for one whose platform provides "opengl" (the desktop, a Linux handheld) and
// never for a microcontroller, where this file compiles to nothing.
#ifdef DEKI_CAPABILITY_OPENGL

#include "GLGpuTimer.h"
#include "RenderProfiler.h"

#include <chrono>
#include <cstring>

namespace DekiGL
{

namespace
{
// Queries: results normally come within a few frames, so this many is a
// dozen frames of stages. When all are out, what comes next goes untimed.
constexpr int kQueries = 128;
// On OpenGL ES, the frames before the first timed one (GLGpuTimer.h).
constexpr uint32_t kSettleFrames = 120;
// A stage longer than this is no time (Collect).
constexpr uint64_t kMostNs = 1000000000u;
// How often the GPU's clock is matched to the CPU's, in microseconds.
constexpr uint64_t kSyncUs = 250000u;

int64_t SteadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

GpuTimer::GpuTimer(GLContext& context)
    : m_Context(context)
{
}

bool GpuTimer::Supported()
{
    if (m_Supported < 0)
    {
        const GL& gl = m_Context.Functions();
        bool ok = gl.GenQueries && gl.DeleteQueries && gl.BeginQuery && gl.EndQuery && gl.GetQueryObjectuiv &&
                  gl.GetQueryObjectui64v;
        if (ok && m_Context.IsES())
        {
            // Core on desktop OpenGL 3.3; an extension on OpenGL ES, named in
            // the one string ES 3.0 still has.
            const char* extensions = reinterpret_cast<const char*>(gl.GetString(gl::EXTENSIONS));
            ok = extensions && std::strstr(extensions, "GL_EXT_disjoint_timer_query");
        }
        m_Supported = ok ? 1 : 0;
    }
    return m_Supported == 1;
}

bool GpuTimer::Stamps() const
{
    const GL& gl = m_Context.Functions();
    return !m_Context.IsES() && gl.QueryCounter && gl.GetInteger64v;
}

void GpuTimer::Sync()
{
    const int64_t cpuNs = SteadyNs();
    const uint64_t nowUs = static_cast<uint64_t>(cpuNs / 1000);
    if (m_SyncedUs != 0 && nowUs - m_SyncedUs < kSyncUs)
    {
        return;
    }
    GLint64 gpuNs = 0;
    m_Context.Functions().GetInteger64v(gl::TIMESTAMP, &gpuNs);
    m_OffsetNs = cpuNs - gpuNs;
    m_SyncedUs = nowUs;
}

bool GpuTimer::Begin(const char* name)
{
    const bool profiling = DekiRendering::RenderProfiler::IsEnabled();
    const bool spans = DekiRendering::RenderProfiler::GpuSpansWanted();
    if ((!profiling && !spans) || !Supported() || m_Context.IsLost())
    {
        return false;
    }
    if (!profiling && !Stamps())
    {
        return false;  // a timeline alone, where the GPU cannot tell the time
    }
    if (m_Context.IsES() && DekiRendering::RenderProfiler::FrameNumber() < kSettleFrames)
    {
        return false;
    }
    if (spans && Stamps())
    {
        Sync();
    }
    Collect();
    EndPiece();
    m_Stages.push_back(name);
    StartPiece();
    return true;
}

void GpuTimer::End()
{
    if (m_Stages.empty())
    {
        return;
    }
    EndPiece();
    m_Stages.pop_back();
    if (!m_Stages.empty() &&
        (DekiRendering::RenderProfiler::IsEnabled() || DekiRendering::RenderProfiler::GpuSpansWanted()))
    {
        StartPiece();
    }
}

void GpuTimer::StartPiece()
{
    if (m_Context.IsLost() || m_Stages.empty())
    {
        return;
    }
    const GL& gl = m_Context.Functions();
    if (!m_Made)
    {
        // A fixed number, made the first time: a GPU far behind leaves
        // stages untimed rather than piling up queries.
        m_Made = true;
        GLuint ids[kQueries] = {};
        gl.GenQueries(kQueries, ids);
        m_Free.assign(ids, ids + kQueries);
    }
    const bool stamps = Stamps();
    if (m_Free.size() < (stamps ? 2u : 1u))
    {
        return;  // all out, the GPU far behind: this piece goes untimed
    }
    m_Open.id = m_Free.back();
    m_Free.pop_back();
    if (stamps)
    {
        m_Open.end = m_Free.back();
        m_Free.pop_back();
    }
    m_Open.name = m_Stages.back();
    m_Open.frame = DekiRendering::RenderProfiler::FrameNumber();
    m_Open.span = DekiRendering::RenderProfiler::GpuSpansWanted();
    if (stamps)
    {
        gl.QueryCounter(m_Open.id, gl::TIMESTAMP);
    }
    else
    {
        gl.BeginQuery(gl::TIME_ELAPSED, m_Open.id);
    }
}

void GpuTimer::EndPiece()
{
    if (!m_Open.id)
    {
        return;
    }
    if (!m_Context.IsLost())
    {
        const GL& gl = m_Context.Functions();
        if (m_Open.end)
        {
            gl.QueryCounter(m_Open.end, gl::TIMESTAMP);
        }
        else
        {
            gl.EndQuery(gl::TIME_ELAPSED);
        }
        // The end reaches the GPU now, not with whatever is sent next: a
        // desktop GPU idle in between would count the wait. Not on OpenGL
        // ES, where sending it would split a tiled GPU's pass over the frame.
        if (!m_Context.IsES() && gl.Flush)
        {
            gl.Flush();
        }
        m_Pending.push_back(m_Open);
    }
    m_Open = Query{};
}

void GpuTimer::Collect()
{
    if (m_Pending.empty())
    {
        return;
    }
    const GL& gl = m_Context.Functions();
    // Where the GPU's clock jumped (OpenGL ES: a power change, another
    // program), the results in now say nothing.
    GLint disjoint = 0;
    if (m_Context.IsES())
    {
        gl.GetIntegerv(gl::GPU_DISJOINT, &disjoint);
    }
    while (!m_Pending.empty())
    {
        const Query& q = m_Pending.front();
        GLuint available = 0;
        gl.GetQueryObjectuiv(q.end ? q.end : q.id, gl::QUERY_RESULT_AVAILABLE, &available);
        if (!available)
        {
            break;  // in order: the ones after are not in either
        }
        uint64_t ns = 0;
        uint64_t start = 0;
        if (q.end)
        {
            uint64_t end = 0;
            gl.GetQueryObjectui64v(q.id, gl::QUERY_RESULT, &start);
            gl.GetQueryObjectui64v(q.end, gl::QUERY_RESULT, &end);
            ns = end - start;
        }
        else
        {
            gl.GetQueryObjectui64v(q.id, gl::QUERY_RESULT, &ns);
        }
        // Over a second is no time: on a tiled GPU a stage's end can be
        // written before its start, when the two fall in different passes
        // over the frame, and the difference wraps.
        if (!disjoint && ns <= kMostNs)
        {
            DekiRendering::RenderProfiler::AddGpu(q.name, (ns + 500u) / 1000u, q.frame);
            if (q.end && q.span && m_SyncedUs != 0)
            {
                const int64_t startNs = static_cast<int64_t>(start) + m_OffsetNs;
                const int64_t endNs = startNs + static_cast<int64_t>(ns);
                DekiRendering::RenderProfiler::AddGpuSpan(q.name, static_cast<uint64_t>(startNs / 1000),
                                                          static_cast<uint64_t>(endNs / 1000));
            }
        }
        m_Free.push_back(q.id);
        if (q.end)
        {
            m_Free.push_back(q.end);
        }
        m_Pending.pop_front();
    }
}

}  // namespace DekiGL

#endif  // DEKI_CAPABILITY_OPENGL
