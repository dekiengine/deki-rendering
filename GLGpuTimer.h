#pragma once

// Only where the platform has OpenGL: the build defines DEKI_CAPABILITY_OPENGL
// for one whose platform provides "opengl" (the desktop, a Linux handheld) and
// never for a microcontroller, where this file compiles to nothing.
#ifdef DEKI_CAPABILITY_OPENGL

// What the GPU spends on each stage of a frame: the 2D, the meshes, the
// shadow maps, showing the frame. Timed while the render profiler is on
// (RenderProfiler.h), with timer queries read back a few frames later, so
// nothing waits for the GPU; each stage's time goes to RenderProfiler::AddGpu.
//
// A stage begun inside another is timed apart from it: the outer stage's time
// stops while the inner one runs and starts again after, so the stages of a
// frame add up to what the GPU did in them.
//
// On a tiled GPU (a Mali, most phones and handhelds) the pixels drawn into a
// target are worked out when the GPU moves on from that target, so what
// drawing into one costs can land in the stage that moves on: the stages say
// where a frame's time goes target by target, not draw by draw.
//
// For a timeline (RenderProfiler::WantGpuSpans) it also says where each
// piece ran, on the CPU's steady clock: on desktop OpenGL 3.3 each piece is
// two timestamps rather than a time elapsed, and the GPU's clock is matched to
// the CPU's every quarter second. A timeline alone needs nothing else of the
// render profiler on.
//
// Needs desktop OpenGL 3.3 or OpenGL ES with EXT_disjoint_timer_query; where
// the GPU has neither, it times nothing. On OpenGL ES it starts 120 frames
// after the profiler comes on: the Mali-G31's driver (r20p0) faulted GPU
// jobs when a game's first frames were timed, and timing that started later
// never did.

#include "GLApi.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace DekiGL
{

class DEKI_RENDERING_API GpuTimer
{
public:
    explicit GpuTimer(GLContext& context);

    GpuTimer(const GpuTimer&) = delete;
    GpuTimer& operator=(const GpuTimer&) = delete;

    /// Starts timing `name` (static storage), the context current. False,
    /// with nothing begun, while the render profiler is off or where the GPU
    /// cannot time its work; End only what began.
    bool Begin(const char* name);
    /// Ends the stage begun last.
    void End();

    /// Whether this GPU can time its work. Asked with the context current.
    bool Supported();

    /// On OpenGL ES, the frames the render profiler counts before the first
    /// one timed (see above).
    static constexpr uint32_t kSettleFrames = 120;

private:
    struct Query
    {
        GLuint id = 0;   // the time elapsed, or with `end` the start's timestamp
        GLuint end = 0;  // the end's timestamp, when timestamped
        const char* name = nullptr;
        uint32_t frame = 0;
        bool span = false;  // begun while a timeline was wanted
    };

    /// Starts a query for the stage begun last.
    void StartPiece();
    void EndPiece();
    /// Hands the results that are in to the render profiler.
    void Collect();
    /// Whether pieces are timestamped: desktop OpenGL 3.3.
    bool Stamps() const;
    /// Matches the GPU's clock to the CPU's, if it has not been lately.
    void Sync();

    GLContext& m_Context;
    int m_Supported = -1;  // not asked yet
    std::vector<GLuint> m_Free;
    std::deque<Query> m_Pending;
    std::vector<const char*> m_Stages;  // begun and not ended, innermost last
    bool m_Made = false;                // the queries
    Query m_Open;                       // the query running, if id is not 0
    int64_t m_OffsetNs = 0;             // the CPU's steady clock less the GPU's, in ns
    uint64_t m_SyncedUs = 0;            // when m_OffsetNs was last measured; 0 never
};

/// Times what the GPU does in the scope as `name`.
class GpuStage
{
public:
    GpuStage(GLContext& context, const char* name)
        : m_Timer(context.Timer()),
          m_Begun(m_Timer.Begin(name))
    {
    }
    ~GpuStage()
    {
        if (m_Begun)
        {
            m_Timer.End();
        }
    }

    GpuStage(const GpuStage&) = delete;
    GpuStage& operator=(const GpuStage&) = delete;

private:
    GpuTimer& m_Timer;
    bool m_Begun;
};

}  // namespace DekiGL

#endif  // DEKI_CAPABILITY_OPENGL
