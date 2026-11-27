// Only where the platform has OpenGL: the build defines DEKI_CAPABILITY_OPENGL
// for one whose platform provides "opengl" (the desktop, a Linux handheld) and
// never for a microcontroller, where this file compiles to nothing.
#ifdef DEKI_CAPABILITY_OPENGL

#include "GLGpuTimer.h"
#include "RenderProfiler.h"

#include <cstring>

namespace DekiGL
{

namespace
{
// Queries waiting for their results. Results normally come within a few
// frames; past this many something is wrong, and timing stops.
constexpr size_t kMostPending = 256;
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

bool GpuTimer::Begin(const char* name)
{
    if (!DekiRendering::RenderProfiler::IsEnabled() || !Supported() || m_Context.IsLost())
    {
        return false;
    }
    Collect();
    if (m_Pending.size() >= kMostPending)
    {
        return false;
    }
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
    if (!m_Stages.empty() && DekiRendering::RenderProfiler::IsEnabled())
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
    if (m_Free.empty())
    {
        GLuint ids[8] = {};
        gl.GenQueries(8, ids);
        m_Free.insert(m_Free.end(), ids, ids + 8);
    }
    m_Open.id = m_Free.back();
    m_Free.pop_back();
    m_Open.name = m_Stages.back();
    m_Open.frame = DekiRendering::RenderProfiler::FrameNumber();
    gl.BeginQuery(gl::TIME_ELAPSED, m_Open.id);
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
        gl.EndQuery(gl::TIME_ELAPSED);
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
        gl.GetQueryObjectuiv(q.id, gl::QUERY_RESULT_AVAILABLE, &available);
        if (!available)
        {
            break;  // in order: the ones after are not in either
        }
        uint64_t ns = 0;
        gl.GetQueryObjectui64v(q.id, gl::QUERY_RESULT, &ns);
        if (!disjoint)
        {
            DekiRendering::RenderProfiler::AddGpu(q.name, (ns + 500u) / 1000u, q.frame);
        }
        m_Free.push_back(q.id);
        m_Pending.pop_front();
    }
}

}  // namespace DekiGL

#endif  // DEKI_CAPABILITY_OPENGL
