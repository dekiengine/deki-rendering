// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// Render Profiler: what a game's frames cost to draw, from the Play view or
// from a board on a serial port. How long the frames took, then four tabs:
// each object (one renderer, or one render pass on one object: its share of
// finding what changed, of making and drawing its pixels, and why its area
// was drawn again, per frame; above them, for the Play view, what the GPU
// spent on each stage of the frame, GLGpuTimer.h), the kinds of drawing the
// pixels went through and what each costs a pixel, the slowest frames with
// what cost the most in each, and the game's own counters
// (RenderProfiler::Count). "Only slow frames" measures the frames over a
// length alone: what a fade or a scroll costs in a game otherwise smooth.

#include <deki-editor/DeviceProfile.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/EditorWindow.h>
#include <deki-editor/Localization.h>
#include <deki-editor/SerialPorts.h>
#include <deki/interop/Plugin.h>
#include "../RenderProfiler.h"
#include "imgui_internal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace DekiRendering;

namespace DekiEditor
{

namespace
{
uint64_t SteadyMicros()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool ContainsNoCase(const std::string& text, const std::string& part)
{
    if (part.empty())
    {
        return true;
    }
    auto lower = [](std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    return lower(text).find(lower(part)) != std::string::npos;
}
// What a blitter path does, in plain words: the Drawing tab's first column.
// The path's own name stays beside it, for whoever looks it up in the code.
struct PathWords
{
    const char* path;
    const char* words;
};
constexpr PathWords kPathWords[] = {
    { "CopyRows", TrMark("Opaque picture, copied as it is") },
    { "CopyDma", TrMark("Opaque picture, copied by the chip's hardware") },
    { "ChromaSpans", TrMark("Picture with one colour left out") },
    { "BlendSpans", TrMark("Picture with soft edges") },
    { "TintRows", TrMark("Picture drawn in a colour") },
    { "TintRowsFaded", TrMark("Picture drawn partly see-through (a fade)") },
    { "BlendHardware", TrMark("Picture drawn partly see-through by the chip's hardware") },
    { "TintScaledRows", TrMark("Resized picture") },
    { "ExpandRows", TrMark("Picture in another pixel format") },
    { "Rows565A8", TrMark("Picture drawn into a see-through layer") },
    { "GenericScaledPlain", TrMark("Resized picture, the slow general way") },
    { "GenericScaled", TrMark("Resized picture with effects, the slow general way") },
    { "GenericRotated", TrMark("Rotated picture, the slow general way") },
    { "AlphaRows", TrMark("Text and shapes") },
    { "StretchRows", TrMark("One row or column stretched (a gradient, a bar)") },
    { "TintRotatedRows", TrMark("Rotated picture") },
    { "SmoothRotatedRows", TrMark("Rotated picture, smoothed") },
    { "RunRows", TrMark("Picture with see-through parts") },
    { "RunRowsTinted", TrMark("Picture with see-through parts, in a colour") },
    { "RunRowsFaded", TrMark("Picture with see-through parts, partly see-through (a fade)") },
    { "WholeScaleRows", TrMark("Picture enlarged a whole number of times") },
    { "RepeatRows", TrMark("Picture repeated over an area") },
};

const char* WordsFor(const std::string& path)
{
    for (const PathWords& w : kPathWords)
    {
        if (path == w.path)
        {
            return Tr(w.words);
        }
    }
    return path.c_str();
}

// The last part of an object's path: its own name.
std::string LeafOf(const std::string& path)
{
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}
}  // namespace

class RenderProfilerWindow : public EditorWindow
{
public:
    const char* GetTitle() override { return "Render Profiler"; }
    const char* GetMenuPath() override { return "Rendering/Render Profiler"; }

    void OnOpen() override
    {
        if (!RenderProfiler::IsEnabled())
        {
            RenderProfiler::Enable(&SteadyMicros);
            m_EnabledHere = true;
        }
        ApplySlowFrames();
        m_Ports = EnumerateSerialPorts();
        if (m_Port.empty() && !m_Ports.empty())
        {
            m_Port = m_Ports.front();
        }
    }

    void OnClose() override
    {
        RenderProfiler::OnlyFramesSlowerThan(0);
        if (m_EnabledHere)
        {
            RenderProfiler::Enable(nullptr);
            m_EnabledHere = false;
        }
    }

    void OnUpdate(float deltaTime) override
    {
        // The Play view's numbers, once a second, per frame. Kept while the
        // board's are shown.
        m_Since += deltaTime;
        if (m_Source != Source::PlayView || m_Since < 1.0f || !RenderProfiler::IsEnabled())
        {
            return;
        }
        m_Since = 0.0f;
        uint32_t gpuFrames = 0;
        std::vector<RenderProfiler::GpuEntry> gpu = RenderProfiler::TakeGpu(gpuFrames);
        m_Gpu.clear();
        m_GpuFrames = gpuFrames;
        for (const RenderProfiler::GpuEntry& g : gpu)
        {
            m_Gpu.push_back({ g.name, gpuFrames > 0 ? g.us / 1000.0 / gpuFrames : 0.0 });
        }
        uint32_t frames = 0;
        const std::vector<RenderProfiler::PathEntry> paths = RenderProfiler::TakePaths();
        std::vector<RenderProfiler::ObjectEntry> objects = RenderProfiler::TakeObjects();
        const std::vector<RenderProfiler::CounterEntry> counters = RenderProfiler::TakeCounters();
        const std::vector<RenderProfiler::SlowFrame> slow = RenderProfiler::TakeSlowFrames();
        const RenderProfiler::FrameTimes times = RenderProfiler::TakeFrameTimes();
        RenderProfiler::Take(frames);
        if (times.frames > 0)
        {
            m_Times.known = true;
            m_Times.seen = times.frames;
            m_Times.averageMs = times.totalUs / 1000.0 / times.frames;
            m_Times.worstMs = times.worstUs / 1000.0;
            m_Times.slowerThanMs = times.slowerThanUs / 1000.0;
        }
        if (frames == 0)
        {
            // Nothing drawn, or no frame slow enough: keep the last numbers,
            // but say how many frames they are of.
            if (times.slowerThanUs > 0)
            {
                m_Frames = 0;
            }
            return;
        }
        const double per = 1.0 / frames;
        m_Rows.clear();
        for (const RenderProfiler::ObjectEntry& o : objects)
        {
            Row r;
            r.path = o.path;
            r.type = o.type ? o.type : "";
            r.order = o.order;
            r.measureUs = o.measureUs * per;
            r.contentUs = o.contentUs * per;
            r.blitUs = o.blitUs * per;
            r.pixels = o.pixels * per;
            r.draws = o.draws * per;
            for (int i = 0; i < RenderProfiler::kRedrawReasons; ++i)
            {
                r.redraws[i] = o.redraws[i] * per;
            }
            m_Rows.push_back(std::move(r));
        }
        m_Paths.clear();
        for (const RenderProfiler::PathEntry& p : paths)
        {
            m_Paths.push_back({ p.name ? p.name : "?", p.pixels * per, p.us * per,
                                p.pixels ? 1000.0 * static_cast<double>(p.us) / static_cast<double>(p.pixels) : 0.0 });
        }
        m_Counters.clear();
        for (const RenderProfiler::CounterEntry& c : counters)
        {
            m_Counters.push_back({ c.name, c.count * per, static_cast<double>(c.count) });
        }
        if (!slow.empty())
        {
            m_Slow.clear();
            for (const RenderProfiler::SlowFrame& f : slow)
            {
                SlowRow row;
                row.ms = f.us / 1000.0;
                // the Play view's are of the last second
                row.atSeconds = -1.0;
                for (const RenderProfiler::SlowFrame::Part& part : f.parts)
                {
                    row.parts.push_back({ part.path, part.us / 1000.0 });
                }
                m_Slow.push_back(std::move(row));
            }
        }
        m_Frames = frames;
        m_Total = static_cast<int>(objects.size());
        m_Sorted = false;
    }

    void OnGUI() override
    {
        auto& ui = EditorUI::Get();
        const float dpi = ui.GetDpiScale();
        ui.SetNextWindowSize(980.0f * dpi, 560.0f * dpi, true);
        ui.Begin(TrLabel(GetTitle()), &m_IsOpen);

        TakeDeviceResult();

        // Where the numbers come from.
        ui.BeginToolbar();
        if (ui.ToolbarButton(Tr("Play view"), true, m_Source == Source::PlayView) && m_Source != Source::PlayView)
        {
            m_Source = Source::PlayView;
            ClearNumbers();
            m_Since = 1.0f;
            ApplySlowFrames();
        }
        if (ui.ToolbarButton(Tr("Board"), true, m_Source == Source::Device) && m_Source != Source::Device)
        {
            m_Source = Source::Device;
            ClearNumbers();
            ApplySlowFrames();
        }
        if (m_Source == Source::Device &&
            ui.ToolbarButton(m_Measuring ? Tr("Measuring...") : Tr("Measure"), !m_Measuring && !m_Port.empty()))
        {
            StartDeviceMeasure();
        }
        ui.EndToolbar();

        // A thin accent bar while a board is measured.
        if (m_Measuring)
        {
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, Palette::Accent);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, Palette::Line);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
            ImGui::ProgressBar(-static_cast<float>(ImGui::GetTime()), ImVec2(-FLT_MIN, 3.0f * dpi), "");
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }

        if (SchematicSectionBegin("Measure"))
        {
            BeginPropertyContext();
            ImGui::BeginDisabled(m_Measuring);
            if (m_Source == Source::Device)
            {
                ui.PropertyRow("Port");
                ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * dpi);
                if (SchematicBeginCombo("##port", m_Port.empty() ? Tr("No port") : m_Port.c_str()))
                {
                    m_Ports = EnumerateSerialPorts();
                    for (const std::string& p : m_Ports)
                    {
                        if (ImGui::Selectable(p.c_str(), p == m_Port))
                        {
                            m_Port = p;
                        }
                    }
                    SchematicEndCombo();
                }
                ui.PropertyRow("For");
                ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * dpi);
                char preview[32];
                std::snprintf(preview, sizeof(preview), Tr("%d seconds"), m_Seconds);
                if (SchematicBeginCombo("##seconds", preview))
                {
                    for (int seconds : { 3, 10, 30 })
                    {
                        char label[32];
                        std::snprintf(label, sizeof(label), Tr("%d seconds"), seconds);
                        if (ImGui::Selectable(label, seconds == m_Seconds))
                        {
                            m_Seconds = seconds;
                        }
                    }
                    SchematicEndCombo();
                }
            }
            // Every frame, or only the ones that stutter.
            ui.PropertyRow("Frames");
            ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * dpi);
            if (SchematicBeginCombo("##frames", m_OnlySlow ? Tr("Only slow frames") : Tr("Every frame")))
            {
                if (ImGui::Selectable(Tr("Every frame"), !m_OnlySlow) && m_OnlySlow)
                {
                    m_OnlySlow = false;
                    ApplySlowFrames();
                }
                if (ImGui::Selectable(Tr("Only slow frames"), m_OnlySlow) && !m_OnlySlow)
                {
                    m_OnlySlow = true;
                    if (m_SlowerThanMs <= 0.0f)
                    {
                        m_SlowerThanMs = SuggestedSlowMs();
                    }
                    ApplySlowFrames();
                }
                SchematicEndCombo();
            }
            if (m_OnlySlow)
            {
                ui.PropertyRow("Slower Than");
                ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * dpi);
                if (SchematicDragFloat("##slower", &m_SlowerThanMs, 0.1f, 1.0f, 2000.0f, "%.1f ms"))
                {
                    m_SlowerThanMs = std::clamp(m_SlowerThanMs, 1.0f, 2000.0f);
                    ApplySlowFrames();
                }
            }
            ImGui::EndDisabled();
            if (m_Source == Source::Device && !m_Error.empty())
            {
                ui.PropertyRow("Status");
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, Palette::Red);
                ImGui::TextWrapped("%s", m_Error.c_str());
                ImGui::PopStyleColor();
            }
            EndPropertyContext();
            if (m_OnlySlow)
            {
                ui.Hint(Tr("Shows what only the slow frames cost: a fade or a scroll that stutters in a game "
                           "that is otherwise smooth."));
            }
            SchematicSectionEnd();
        }

        // How the frames went, in a sentence.
        char summary[320];
        if (m_Times.known && m_Times.seen > 0)
        {
            std::snprintf(summary, sizeof(summary),
                          Tr("%.0f frames: %.1f ms each on average (%.1f a second), the slowest %.1f ms."),
                          m_Times.seen, m_Times.averageMs, m_Times.averageMs > 0 ? 1000.0 / m_Times.averageMs : 0.0,
                          m_Times.worstMs);
            SummaryLine(summary);
        }
        if (m_Times.known && m_Times.slowerThanMs > 0)
        {
            if (m_Frames > 0)
            {
                std::snprintf(summary, sizeof(summary),
                              Tr("Below: what the %.0f frames slower than %.1f ms cost, per frame."), m_Frames,
                              m_Times.slowerThanMs);
            }
            else
            {
                std::snprintf(summary, sizeof(summary),
                              Tr("No frame took longer than %.1f ms. Lower \"Slower Than\", or measure every frame."),
                              m_Times.slowerThanMs);
            }
            SummaryLine(summary);
        }

        if (ui.BeginTabBar("##profilerTabs"))
        {
            if (ui.BeginTabItem(TrLabel("Objects")))
            {
                DrawObjects(dpi);
                ui.EndTabItem();
            }
            if (ui.BeginTabItem(TrLabel("Drawing")))
            {
                DrawPaths(dpi);
                ui.EndTabItem();
            }
            if (ui.BeginTabItem(TrLabel("Slowest Frames")))
            {
                DrawSlowFrames(dpi);
                ui.EndTabItem();
            }
            if (ui.BeginTabItem(TrLabel("Counters")))
            {
                DrawCounters(dpi);
                ui.EndTabItem();
            }
            ui.EndTabBar();
        }
        ui.End();
    }

private:
    enum class Source
    {
        PlayView,
        Device
    };
    struct Row
    {
        std::string path, type;
        double order = 0, measureUs = 0, contentUs = 0, blitUs = 0, pixels = 0, draws = 0;
        double redraws[RenderProfiler::kRedrawReasons] = {};
        double Total() const { return measureUs + contentUs + blitUs; }
    };
    struct PathRow
    {
        std::string name;
        // a frame
        double pixels = 0, us = 0, nsPerPixel = 0;
    };
    struct CounterRow
    {
        std::string name;
        double perFrame = 0, total = 0;
    };
    struct SlowPart
    {
        std::string path;
        double ms = 0;
    };
    struct SlowRow
    {
        double ms = 0;
        // below 0 when not known
        double atSeconds = 0;
        std::vector<SlowPart> parts;
    };
    struct Times
    {
        bool known = false;
        double seen = 0, averageMs = 0, worstMs = 0, slowerThanMs = 0;
    };
    struct DeviceJob
    {
        std::mutex mutex;
        bool done = false;
        bool ok = false;
        std::string error;
        DeviceProfile profile;
    };

    void ClearNumbers()
    {
        m_Rows.clear();
        m_Paths.clear();
        m_Counters.clear();
        m_Slow.clear();
        m_Times = Times{};
        m_Frames = 0;
        m_Total = 0;
    }

    // A frame is slow when it takes clearly longer than most: a little over
    // the average of the last measure, or over a 60 Hz frame before any.
    float SuggestedSlowMs() const
    {
        const double ms = m_Times.known && m_Times.averageMs > 0 ? m_Times.averageMs * 1.1 : 18.0;
        return static_cast<float>(std::clamp(ms, 1.0, 2000.0));
    }

    // The Play view's frames are measured here, in the editor: which of
    // them, as the Frames row says. A board is told with each measure.
    void ApplySlowFrames()
    {
        const bool here = m_Source == Source::PlayView && m_OnlySlow;
        RenderProfiler::OnlyFramesSlowerThan(here ? static_cast<uint64_t>(m_SlowerThanMs * 1000.0f) : 0);
    }

    void StartDeviceMeasure()
    {
        m_Measuring = true;
        m_Error.clear();
        auto job = std::make_shared<DeviceJob>();
        m_Job = job;
        const std::string port = m_Port;
        const int seconds = m_Seconds;
        const double slowerThanMs = m_OnlySlow ? m_SlowerThanMs : 0.0;
        std::thread(
            [job, port, seconds, slowerThanMs]()
            {
                DeviceProfile profile;
                std::string error;
                const bool ok = QueryDeviceProfile(port, seconds, profile, error, slowerThanMs);
                std::lock_guard<std::mutex> lock(job->mutex);
                job->ok = ok;
                job->error = error;
                job->profile = std::move(profile);
                job->done = true;
            })
            .detach();
    }

    void TakeDeviceResult()
    {
        if (!m_Job)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(m_Job->mutex);
        if (!m_Job->done)
        {
            return;
        }
        m_Measuring = false;
        if (!m_Job->ok)
        {
            m_Error = m_Job->error;
        }
        else if (m_Source == Source::Device)
        {
            const DeviceProfile& profile = m_Job->profile;
            auto valueOf = [](const DeviceProfileRow& d, const char* key)
            {
                const auto it = d.values.find(key);
                return it == d.values.end() ? 0.0 : it->second;
            };
            m_Rows.clear();
            for (const DeviceProfileRow& d : profile.objects)
            {
                Row r;
                r.path = d.name;
                r.type = d.type;
                r.order = valueOf(d, "order");
                r.measureUs = valueOf(d, "measureUs");
                r.contentUs = valueOf(d, "contentUs");
                r.blitUs = valueOf(d, "blitUs");
                r.pixels = valueOf(d, "pixels");
                r.draws = valueOf(d, "draws");
                r.redraws[0] = valueOf(d, "new");
                r.redraws[1] = valueOf(d, "changed");
                r.redraws[2] = valueOf(d, "still");
                r.redraws[3] = valueOf(d, "overPin");
                m_Rows.push_back(std::move(r));
            }
            m_Paths.clear();
            for (const DeviceProfileRow& d : profile.paths)
            {
                m_Paths.push_back({ d.name, valueOf(d, "pixels"), valueOf(d, "us"), valueOf(d, "nsPerPixel") });
            }
            m_Counters.clear();
            for (const DeviceProfileRow& d : profile.counters)
            {
                m_Counters.push_back({ d.name, valueOf(d, "perFrame"), valueOf(d, "total") });
            }
            m_Slow.clear();
            for (const DeviceSlowFrame& f : profile.slowFrames)
            {
                SlowRow row;
                row.ms = f.ms;
                row.atSeconds = f.atSeconds;
                for (const DeviceProfileRow& part : f.parts)
                {
                    row.parts.push_back({ part.name, valueOf(part, "ms") });
                }
                m_Slow.push_back(std::move(row));
            }
            m_Times.known = profile.averageMs > 0 || profile.slowerThanMs > 0;
            m_Times.seen = profile.framesSeen;
            m_Times.averageMs = profile.averageMs;
            m_Times.worstMs = profile.worstMs;
            m_Times.slowerThanMs = profile.slowerThanMs;
            m_Frames = profile.frames;
            m_Total = profile.objectsTotal;
            m_Sorted = false;
        }
        m_Job.reset();
    }

    /// A dim line of numbers over a list, inset like the rows under it.
    static void SummaryLine(const char* text)
    {
        const float dpi = ImGui::GetStyle().FontScaleDpi;
        const float inset = 12.0f * dpi;
        ImGui::Dummy(ImVec2(0.0f, 2.0f * dpi));
        ImGui::Indent(inset);
        ImGui::PushStyleColor(ImGuiCol_Text, Palette::Dim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - inset);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Unindent(inset);
        ImGui::Dummy(ImVec2(0.0f, 2.0f * dpi));
    }

    /// A table cell's number, right-aligned like a spreadsheet's.
    static void NumberCell(const char* format, double value)
    {
        char text[32];
        std::snprintf(text, sizeof(text), format, value);
        const float w = ImGui::CalcTextSize(text).x;
        const float avail = ImGui::GetContentRegionAvail().x;
        if (avail > w)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - w);
        }
        ImGui::TextUnformatted(text);
    }

    /// A share as a faint accent bar across the cell, its percent on it, as
    /// the Profiler shows a share.
    static void ShareCell(float share)
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImVec4 fill = Palette::Accent;
        fill.w = 0.22f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            p, ImVec2(p.x + w * std::clamp(share, 0.0f, 1.0f), p.y + ImGui::GetTextLineHeight()),
            ImGui::ColorConvertFloat4ToU32(fill), 2.0f);
        NumberCell("%.0f%%", share * 100.0);
    }

    // What the GPU spent on each stage of a frame, most first.
    void DrawGpu(float dpi)
    {
        if (m_Gpu.empty())
        {
            SummaryLine(Tr("No GPU times: nothing was drawn on the GPU, or this GPU cannot time its work."));
            return;
        }
        double total = 0;
        for (const GpuRow& g : m_Gpu)
        {
            total += g.ms;
        }
        char summary[128];
        std::snprintf(summary, sizeof(summary), Tr("GPU, per frame: %.2f ms, over %u frames."), total, m_GpuFrames);
        SummaryLine(summary);
        const float rowHeight = ImGui::GetTextLineHeightWithSpacing();
        const float height = rowHeight * (static_cast<float>(m_Gpu.size()) + 1.5f);
        if (!ImGui::BeginTable("RenderProfilerGpu", 3,
                               ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_PadOuterX,
                               ImVec2(0.0f, height)))
        {
            return;
        }
        ImGui::TableSetupColumn(TrLabel("GPU stage"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(TrLabel("GPU (ms)"), ImGuiTableColumnFlags_WidthFixed, 74.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Share"), ImGuiTableColumnFlags_WidthFixed, 160.0f * dpi);
        ImGui::TableHeadersRow();
        for (const GpuRow& g : m_Gpu)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(g.name.c_str());
            ImGui::TableNextColumn();
            NumberCell("%.2f", g.ms);
            ImGui::TableNextColumn();
            ShareCell(total > 0 ? static_cast<float>(g.ms / total) : 0.0f);
        }
        ImGui::EndTable();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * dpi));
    }

    // Each object: the totals, the filter, the GPU's stages and the table.
    void DrawObjects(float dpi)
    {
        double measure = 0, content = 0, blit = 0;
        for (const Row& r : m_Rows)
        {
            measure += r.measureUs;
            content += r.contentUs;
            blit += r.blitUs;
        }
        char summary[256];
        std::snprintf(summary, sizeof(summary),
                      Tr("%d objects over %.0f frames. Per frame: finding changes %.2f ms, making pixels %.2f ms, "
                         "drawing %.2f ms."),
                      m_Total, m_Frames, measure / 1000.0, content / 1000.0, blit / 1000.0);
        SummaryLine(summary);
        char filter[256] = {};
        std::snprintf(filter, sizeof(filter), "%s", m_Filter.c_str());
        SearchField("##filter", filter, sizeof(filter), 0.0f, /*bottomBorder*/ true, nullptr, nullptr, nullptr, nullptr,
                    TrMark("Filter by object or type"));
        m_Filter = filter;

        if (m_Source == Source::PlayView)
        {
            DrawGpu(dpi);
        }
        DrawTable(dpi);
    }

    // The ways pixels were put on screen, and what each cost: which kind of
    // drawing the time goes to, and how dear a pixel of it is.
    void DrawPaths(float dpi)
    {
        if (m_Paths.empty())
        {
            SummaryLine(m_Source == Source::Device ? Tr("Nothing measured yet. Press Measure.")
                                                   : Tr("Nothing drawn on the CPU yet."));
            return;
        }
        double total = 0;
        for (const PathRow& p : m_Paths)
        {
            total += p.us;
        }
        char summary[256];
        std::snprintf(summary, sizeof(summary),
                      Tr("How the pixels were drawn: %.2f ms a frame in all. A kind of drawing that costs many "
                         "nanoseconds a pixel is the one to use less of."),
                      total / 1000.0);
        SummaryLine(summary);
        if (!ImGui::BeginTable("RenderProfilerPaths", 6,
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_PadOuterX))
        {
            return;
        }
        const float num = 86.0f * dpi;
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(TrLabel("What Was Drawn"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(TrLabel("Method"), ImGuiTableColumnFlags_WidthFixed, 150.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Pixels"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Time (ms)"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("A Pixel (ns)"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Share"), ImGuiTableColumnFlags_WidthFixed, 140.0f * dpi);
        ImGui::TableHeadersRow();
        for (const PathRow& p : m_Paths)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(WordsFor(p.name));
            ImGui::TableNextColumn();
            ImGui::TextColored(Palette::Dim, "%s", p.name.c_str());
            ImGui::TableNextColumn();
            NumberCell("%.0f", p.pixels);
            ImGui::TableNextColumn();
            NumberCell("%.2f", p.us / 1000.0);
            ImGui::TableNextColumn();
            NumberCell("%.1f", p.nsPerPixel);
            ImGui::TableNextColumn();
            ShareCell(total > 0 ? static_cast<float>(p.us / total) : 0.0f);
        }
        ImGui::EndTable();
    }

    // The slowest frames, and what cost the most in each.
    void DrawSlowFrames(float dpi)
    {
        if (m_Slow.empty())
        {
            SummaryLine(m_Source == Source::Device ? Tr("Nothing measured yet. Press Measure.")
                                                   : Tr("No frames measured yet."));
            return;
        }
        SummaryLine(Tr("The slowest frames, and the objects that cost the most in each."));
        // One click from "these frames are slow" to "what do only they cost".
        if (!m_OnlySlow && m_Times.known && m_Times.worstMs > m_Times.averageMs * 1.2)
        {
            char label[96];
            std::snprintf(label, sizeof(label), Tr("Measure only frames slower than %.1f ms"),
                          static_cast<double>(SuggestedSlowMs()));
            ImGui::Indent(12.0f * dpi);
            ImGui::BeginDisabled(m_Measuring);
            if (ImGui::SmallButton(label))
            {
                m_OnlySlow = true;
                m_SlowerThanMs = SuggestedSlowMs();
                ApplySlowFrames();
                if (m_Source == Source::Device && !m_Port.empty())
                {
                    StartDeviceMeasure();
                }
            }
            ImGui::EndDisabled();
            ImGui::Unindent(12.0f * dpi);
            ImGui::Dummy(ImVec2(0.0f, 4.0f * dpi));
        }
        const bool timed = m_Slow.front().atSeconds >= 0.0;
        if (!ImGui::BeginTable("RenderProfilerSlow", timed ? 3 : 2,
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_PadOuterX))
        {
            return;
        }
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(TrLabel("Frame Took (ms)"), ImGuiTableColumnFlags_WidthFixed, 110.0f * dpi);
        if (timed)
        {
            ImGui::TableSetupColumn(TrLabel("At (s)"), ImGuiTableColumnFlags_WidthFixed, 70.0f * dpi);
        }
        ImGui::TableSetupColumn(TrLabel("Cost The Most"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const SlowRow& f : m_Slow)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            NumberCell("%.1f", f.ms);
            if (timed)
            {
                ImGui::TableNextColumn();
                NumberCell("%.1f", f.atSeconds);
            }
            ImGui::TableNextColumn();
            std::string parts;
            std::string full;
            for (const SlowPart& part : f.parts)
            {
                char ms[32];
                std::snprintf(ms, sizeof(ms), " %.2f ms", part.ms);
                parts += (parts.empty() ? "" : ",  ") + LeafOf(part.path) + ms;
                full += (full.empty() ? "" : "\n") + part.path + ms;
            }
            ImGui::TextUnformatted(parts.empty() ? "-" : parts.c_str());
            if (!full.empty() && ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", full.c_str());
            }
        }
        ImGui::EndTable();
    }

    // What the game counts itself (RenderProfiler::Count).
    void DrawCounters(float dpi)
    {
        if (m_Counters.empty())
        {
            SummaryLine(Tr("No counters. Code counts how often something happens with "
                           "RenderProfiler::Count(\"a name\"), and it shows here beside the times."));
            return;
        }
        SummaryLine(Tr("What the code counted with RenderProfiler::Count, in the frames measured."));
        if (!ImGui::BeginTable("RenderProfilerCounters", 3,
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_PadOuterX))
        {
            return;
        }
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(TrLabel("Counter"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(TrLabel("A Frame"), ImGuiTableColumnFlags_WidthFixed, 100.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("In All"), ImGuiTableColumnFlags_WidthFixed, 110.0f * dpi);
        ImGui::TableHeadersRow();
        for (const CounterRow& c : m_Counters)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(c.name.c_str());
            ImGui::TableNextColumn();
            NumberCell("%.2f", c.perFrame);
            ImGui::TableNextColumn();
            NumberCell("%.0f", c.total);
        }
        ImGui::EndTable();
    }

    void DrawTable(float dpi)
    {
        enum Column
        {
            kObject,
            kType,
            kOrder,
            kMeasure,
            kContent,
            kBlit,
            kTotal,
            kPixels,
            kDraws,
            kNew,
            kChanged,
            kStill,
            kOverPin,
            kColumns
        };
        if (!ImGui::BeginTable("RenderProfilerRows", kColumns,
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_BordersInnerV |
                                   ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                                   ImGuiTableFlags_PadOuterX))
        {
            return;
        }
        const float num = 74.0f * dpi;
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn(TrLabel("Object"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(TrLabel("Type"), ImGuiTableColumnFlags_WidthFixed, 130.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Order"), ImGuiTableColumnFlags_WidthFixed, 50.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Changes (us)"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Make (us)"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Draw (us)"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Total (us)"),
                                ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort |
                                    ImGuiTableColumnFlags_PreferSortDescending,
                                num);
        ImGui::TableSetupColumn(TrLabel("Pixels"), ImGuiTableColumnFlags_WidthFixed, num);
        ImGui::TableSetupColumn(TrLabel("Draws"), ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("New"), ImGuiTableColumnFlags_WidthFixed, 50.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Changed"), ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Still"), ImGuiTableColumnFlags_WidthFixed, 50.0f * dpi);
        ImGui::TableSetupColumn(TrLabel("Over pin"), ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi);
        ImGui::TableHeadersRow();

        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs())
        {
            if (specs->SpecsCount > 0 && (specs->SpecsDirty || !m_Sorted))
            {
                const ImGuiTableColumnSortSpecs& s = specs->Specs[0];
                const bool up = s.SortDirection == ImGuiSortDirection_Ascending;
                auto key = [&](const Row& r) -> double
                {
                    switch (s.ColumnIndex)
                    {
                        case kOrder: return r.order;
                        case kMeasure: return r.measureUs;
                        case kContent: return r.contentUs;
                        case kBlit: return r.blitUs;
                        case kPixels: return r.pixels;
                        case kDraws: return r.draws;
                        case kNew: return r.redraws[0];
                        case kChanged: return r.redraws[1];
                        case kStill: return r.redraws[2];
                        case kOverPin: return r.redraws[3];
                        default: return r.Total();
                    }
                };
                std::stable_sort(m_Rows.begin(), m_Rows.end(),
                                 [&](const Row& a, const Row& b)
                                 {
                                     if (s.ColumnIndex == kObject)
                                     {
                                         return up ? a.path < b.path : b.path < a.path;
                                     }
                                     if (s.ColumnIndex == kType)
                                     {
                                         return up ? a.type < b.type : b.type < a.type;
                                     }
                                     return up ? key(a) < key(b) : key(b) < key(a);
                                 });
                specs->SpecsDirty = false;
                m_Sorted = true;
            }
        }

        for (const Row& r : m_Rows)
        {
            if (!ContainsNoCase(r.path, m_Filter) && !ContainsNoCase(r.type, m_Filter))
            {
                continue;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.path.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(Palette::Dim, "%s", r.type.c_str());
            ImGui::TableNextColumn();
            NumberCell("%.0f", r.order);
            for (double v : { r.measureUs, r.contentUs, r.blitUs, r.Total() })
            {
                ImGui::TableNextColumn();
                NumberCell("%.1f", v);
            }
            ImGui::TableNextColumn();
            NumberCell("%.0f", r.pixels);
            ImGui::TableNextColumn();
            NumberCell("%.2f", r.draws);
            for (double v : r.redraws)
            {
                ImGui::TableNextColumn();
                NumberCell("%.2f", v);
            }
        }
        ImGui::EndTable();
    }

    struct GpuRow
    {
        std::string name;
        double ms = 0;  // a frame
    };

    Source m_Source = Source::PlayView;
    bool m_EnabledHere = false;
    // how long a board is measured
    int m_Seconds = 3;
    // the Frames row: only frames over m_SlowerThanMs
    bool m_OnlySlow = false;
    // 0 until first wanted: then suggested from the last measure
    float m_SlowerThanMs = 0.0f;
    Times m_Times;
    std::vector<PathRow> m_Paths;
    std::vector<CounterRow> m_Counters;
    std::vector<SlowRow> m_Slow;
    std::vector<GpuRow> m_Gpu;
    unsigned m_GpuFrames = 0;
    float m_Since = 0.0f;
    std::vector<Row> m_Rows;
    bool m_Sorted = false;
    double m_Frames = 0;
    int m_Total = 0;
    std::string m_Filter;
    std::vector<std::string> m_Ports;
    std::string m_Port;
    bool m_Measuring = false;
    std::string m_Error;
    std::shared_ptr<DeviceJob> m_Job;
};

REGISTER_EDITOR_WINDOW(RenderProfilerWindow, "Render Profiler", "Rendering/Render Profiler")

}  // namespace DekiEditor

// This window calls ImGui directly, which runs on this DLL's own copy of it.
// The editor hands that copy its context here; without these the first call
// reads through a null context.
extern "C"
{
    DEKI_PLUGIN_API void DekiPluginSetImGuiContext(void* context)
    {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context));
        if (context != nullptr)
        {
            ImTextInitClassifiers();
        }
    }

    DEKI_PLUGIN_API unsigned int DekiPluginGetImGuiContextSize(void)
    {
        return sizeof(ImGuiContext);
    }
}

#endif  // DEKI_EDITOR
