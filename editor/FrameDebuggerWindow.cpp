// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// Frame Debugger: one frame taken apart (FrameDebug.h), from the Play view
// or from a development build running on a device (FrameDebugLink.h, or a
// board's serial port: SerialFrame.h). The
// steps in the order they drew, and the picture each drew into as it was
// right after the one chosen, with what that step changed outlined; under it,
// what drew it and what it was told. Taking a frame pauses the game on it
// until Continue.

#include <deki-editor/EditorSettings.h>
#include <deki-editor/EditorTexture.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/EditorWindow.h>
#include <deki-editor/IconsTabler.h>
#include <deki-editor/Localization.h>
#include <deki-editor/Motion.h>
#include <deki-editor/ShellCommand.h>
#include <deki/Engine.h>
#include "../FrameDebug.h"
#include "../FrameDebugLink.h"
#include "SerialFrame.h"
#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace DekiRendering;

namespace DekiEditor
{

namespace
{
bool StepMatches(const std::string& text, const std::string& part)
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

// The near end of the SSH tunnel to a device's link.
constexpr uint16_t kTunnelPort = FrameDebugLink::kPort + 1;
constexpr const char* kDeviceSetting = "FrameDebugger.Device";

/// Whether `device` is "user@host" made only of what a user and host name
/// hold: it goes into a command line.
bool DeviceLooksRight(const std::string& device)
{
    const size_t at = device.find('@');
    if (at == std::string::npos || at == 0 || at + 1 >= device.size())
    {
        return false;
    }
    return std::all_of(device.begin(), device.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '@' || c == '.' || c == '-' || c == '_'; });
}

/// The ssh program: Windows' own where it is there, as the device
/// installs use.
std::string SshProgram()
{
#ifdef _WIN32
    const char* own = "C:/Windows/System32/OpenSSH/ssh.exe";
    std::error_code ec;
    if (std::filesystem::exists(own, ec))
    {
        return std::string("\"") + own + "\"";
    }
#endif
    return "ssh";
}
}  // namespace

class FrameDebuggerWindow : public EditorWindow
{
public:
    const char* GetTitle() override { return "Frame Debugger"; }
    const char* GetMenuPath() override { return "Rendering/Frame Debugger"; }

    ~FrameDebuggerWindow() override { Disconnect(); }

    void OnClose() override
    {
        DropTexture();
        Disconnect();
    }

    void OnUpdate(float) override
    {
        FrameDebug::Capture capture;
        bool taken = false;
        if (m_Remote && OnPort())
        {
            taken = TakeSerialResult(capture);
        }
        else if (m_Remote)
        {
            KeepConnected();
            taken = m_Client.TakeCapture(capture);
        }
        else
        {
            taken = FrameDebug::TakeCapture(capture);
        }
        if (taken)
        {
            m_Capture = std::move(capture);
            m_Selected = m_Capture.steps.empty() ? 0 : m_Capture.steps.size() - 1;
            m_Shown = ~size_t(0);
            m_Waiting = false;
        }
    }

    void OnGUI() override
    {
        auto& ui = EditorUI::Get();
        const float dpi = ui.GetDpiScale();
        ui.SetNextWindowSize(1100.0f * dpi, 640.0f * dpi, true);
        ui.Begin(TrLabel(GetTitle()), &m_IsOpen);

        const Totals totals = SumTimes();
        ui.BeginToolbar();
        // Where frames come from.
        if (ui.ToolbarButton(Tr("Play view"), true, !m_Remote) && m_Remote)
        {
            Disconnect();
            m_Remote = false;
            m_Waiting = false;
        }
        if (ui.ToolbarButton(Tr("Device"), true, m_Remote) && !m_Remote)
        {
            m_Remote = true;
            m_Waiting = false;
            if (m_Device.empty())
            {
                m_Device = EditorSettings::GetString(kDeviceSetting, "");
            }
        }
        const bool onPort = m_Remote && OnPort();
        const bool reachable = !m_Remote || (onPort ? !m_SerialBusy : m_Client.Connected());
        const bool paused = !m_Remote ? Deki::Engine::GetInstance().IsPaused()
                                      : (onPort ? m_SerialPaused.load() : m_Client.Paused());
        if (ui.ToolbarButton(Tr("Take a frame"), reachable && !m_Waiting))
        {
            if (onPort)
            {
                StartSerial(true);
            }
            else if (m_Remote)
            {
                m_Client.Send(FrameDebugLink::kTake);
            }
            else
            {
                FrameDebug::Request();
            }
            m_Waiting = true;
        }
        if (ui.ToolbarButton(Tr("Continue"), reachable && paused && !m_Waiting))
        {
            if (onPort)
            {
                StartSerial(false);
            }
            else if (m_Remote)
            {
                m_Client.Send(FrameDebugLink::kContinue);
            }
            else
            {
                FrameDebug::Continue();
            }
        }
        if (ui.ToolbarIconButton("##previous", ICON_TI_CHEVRON_UP, Tr("Previous step"), Has() && m_Selected > 0))
        {
            Select(m_Selected - 1);
        }
        if (ui.ToolbarIconButton("##next", ICON_TI_CHEVRON_DOWN, Tr("Next step"),
                                 Has() && m_Selected + 1 < m_Capture.steps.size()))
        {
            Select(m_Selected + 1);
        }
        if (ui.ToolbarButton(Tr("Costliest first"), totals.gpu || totals.cpu, m_CostliestFirst))
        {
            m_CostliestFirst = !m_CostliestFirst;
        }
        ui.EndToolbar();

        // A thin accent bar while a frame is on its way: how much of a
        // device's frame has come, or a sweep while that is not known.
        if (m_Waiting)
        {
            size_t total = 0;
            const size_t got = m_Remote && !onPort ? m_Client.Receiving(total) : 0;
            BusyBar(total > 0 ? static_cast<float>(static_cast<double>(got) / static_cast<double>(total)) : -1.0f);
        }

        if (m_Remote && SchematicSectionBegin("Device"))
        {
            BeginPropertyContext();
            DrawDevice();
            EndPropertyContext();
            SchematicSectionEnd();
        }

        if (m_Waiting && onPort)
        {
            const size_t got = m_SerialReceived.load();
            if (got > 0)
            {
                char text[200];
                std::snprintf(text, sizeof(text),
                              Tr("Receiving the board's frame, step by step as it draws it: %.1f MB so far."),
                              static_cast<double>(got) / 1048576.0);
                EmptyStateText(text);
            }
            else
            {
                EmptyStateText(Tr("Asking the board for a frame."));
            }
        }
        else if (m_Waiting && m_Remote)
        {
            size_t total = 0;
            const size_t got = m_Client.Receiving(total);
            if (total > 0)
            {
                char text[160];
                std::snprintf(text, sizeof(text), Tr("Receiving the device's frame: %.1f of %.1f MB."),
                              static_cast<double>(got) / 1048576.0, static_cast<double>(total) / 1048576.0);
                EmptyStateText(text);
            }
            else
            {
                EmptyStateText(Tr("Waiting for the device to draw the frame."));
            }
        }
        else if (m_Waiting)
        {
            EmptyStateText(
                Tr("Waiting for the next frame the Play view draws. Press Play if the game is not running."));
        }
        else if (!Has())
        {
            EmptyStateText(Tr("Take a frame while the game runs in the Play view to see it drawn step by step."));
        }
        else
        {
            // Up and down step through the frame.
            if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput)
            {
                if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && m_Selected > 0)
                {
                    Select(m_Selected - 1);
                }
                if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && m_Selected + 1 < m_Capture.steps.size())
                {
                    Select(m_Selected + 1);
                }
            }
            // The step list and the picture, with a hairline between them.
            const float listW = std::max(260.0f * dpi, ImGui::GetContentRegionAvail().x * 0.34f);
            if (ImGui::BeginChild("##steps", ImVec2(listW, 0.0f)))
            {
                DrawSteps(dpi, totals);
            }
            ImGui::EndChild();
            const ImVec2 seamTop(ImGui::GetItemRectMax().x, ImGui::GetItemRectMin().y);
            ImGui::GetWindowDrawList()->AddLine(seamTop, ImVec2(seamTop.x, ImGui::GetItemRectMax().y),
                                                ImGui::ColorConvertFloat4ToU32(Palette::Line2), 1.0f);
            ImGui::SameLine(0.0f, 1.0f);
            if (ImGui::BeginChild("##view", ImVec2(0.0f, 0.0f)))
            {
                DrawView(dpi);
            }
            ImGui::EndChild();
        }
        ui.End();
    }

private:
    /// What the GPU took for the timed steps, each drawn alone, and the CPU
    /// for the others (the 2D, drawn on the CPU in a frame taken).
    struct Totals
    {
        float gpuMs = 0.0f;
        float cpuMs = 0.0f;
        bool gpu = false;
        bool cpu = false;
    };

    Totals SumTimes() const
    {
        Totals t;
        for (const FrameDebug::Step& s : m_Capture.steps)
        {
            if (s.gpuMs >= 0.0f)
            {
                t.gpuMs += s.gpuMs;
                t.gpu = true;
            }
            if (s.cpuMs >= 0.0f)
            {
                t.cpuMs += s.cpuMs;
                t.cpu = true;
            }
        }
        return t;
    }

    bool Has() const { return !m_Capture.steps.empty(); }

    void Select(size_t step)
    {
        m_Selected = step;
        m_ScrollToSelected = true;
    }

    /// The 3px accent bar under the toolbar: `fraction` filled, or a sweep
    /// when it is below 0.
    static void BusyBar(float fraction)
    {
        const float shown = fraction < 0.0f ? -static_cast<float>(ImGui::GetTime())
                                            : Motion::Progress(ImGui::GetID("##frameprogress"), fraction);
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, Palette::Accent);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, Palette::Line);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
        ImGui::ProgressBar(shown, ImVec2(-FLT_MIN, 3.0f * ImGui::GetStyle().FontScaleDpi), "");
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
    }

    void DrawSteps(float dpi, const Totals& totals)
    {
        char filter[256] = {};
        std::snprintf(filter, sizeof(filter), "%s", m_Filter.c_str());
        SearchField("##filter", filter, sizeof(filter), 0.0f, /*bottomBorder*/ true, nullptr, nullptr, nullptr, nullptr,
                    TrMark("Filter by step or object"));
        m_Filter = filter;

        // How many steps, and what they took.
        char summary[256];
        int at = std::snprintf(summary, sizeof(summary), Tr("%d steps%s"), static_cast<int>(m_Capture.steps.size()),
                               m_Capture.full ? Tr(", then it stopped: the frame had too many") : "");
        if (totals.gpu && at > 0 && at < static_cast<int>(sizeof(summary)))
        {
            char gpu[64];
            std::snprintf(gpu, sizeof(gpu), Tr("GPU, each draw alone: %.2f ms"), static_cast<double>(totals.gpuMs));
            at += std::snprintf(summary + at, sizeof(summary) - at, "   %s", gpu);
        }
        if (totals.cpu && at > 0 && at < static_cast<int>(sizeof(summary)))
        {
            char cpu[64];
            std::snprintf(cpu, sizeof(cpu), Tr("CPU: %.2f ms"), static_cast<double>(totals.cpuMs));
            std::snprintf(summary + at, sizeof(summary) - at, "   %s", cpu);
        }
        EmptyStateText(summary);
        ImGui::Dummy(ImVec2(0.0f, 4.0f * dpi));

        // The steps in the frame's order, or the costliest first.
        std::vector<size_t> order(m_Capture.steps.size());
        for (size_t i = 0; i < order.size(); ++i)
        {
            order[i] = i;
        }
        const auto cost = [](const FrameDebug::Step& s) { return std::max(s.gpuMs, 0.0f) + std::max(s.cpuMs, 0.0f); };
        if ((totals.gpu || totals.cpu) && m_CostliestFirst)
        {
            std::stable_sort(order.begin(), order.end(),
                             [&](size_t a, size_t b) { return cost(m_Capture.steps[a]) > cost(m_Capture.steps[b]); });
        }
        const int columns = 3 + (totals.gpu ? 1 : 0) + (totals.cpu ? 1 : 0);
        if (!ImGui::BeginTable("##stepTable", columns,
                               ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV |
                                   ImGuiTableFlags_PadOuterX | ImGuiTableFlags_SizingFixedFit))
        {
            return;
        }
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 34.0f * dpi);
        ImGui::TableSetupColumn(Tr("Step"), ImGuiTableColumnFlags_WidthFixed, 130.0f * dpi);
        ImGui::TableSetupColumn(Tr("Object"), ImGuiTableColumnFlags_WidthStretch);
        if (totals.gpu)
        {
            ImGui::TableSetupColumn(Tr("GPU ms"), ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi);
        }
        if (totals.cpu)
        {
            ImGui::TableSetupColumn(Tr("CPU ms"), ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi);
        }
        ImGui::TableHeadersRow();
        for (const size_t i : order)
        {
            const FrameDebug::Step& s = m_Capture.steps[i];
            if (!StepMatches(s.name, m_Filter) && !StepMatches(s.object, m_Filter))
            {
                continue;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            char index[16];
            std::snprintf(index, sizeof(index), "%d", static_cast<int>(i + 1));
            ImGui::PushStyleColor(ImGuiCol_Text, Palette::Dim);
            if (ImGui::Selectable(index, i == m_Selected, ImGuiSelectableFlags_SpanAllColumns))
            {
                m_Selected = i;
            }
            ImGui::PopStyleColor();
            if (i == m_Selected && m_ScrollToSelected)
            {
                ImGui::SetScrollHereY(0.5f);
                m_ScrollToSelected = false;
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            // A step into a picture of its own is told apart by colour; one
            // with draw calls shows them under it while chosen.
            const bool open = i == m_Selected && !s.draws.empty();
            ImGui::TextColored(s.target == "Frame" ? Palette::Fg : Palette::Accent, "%s%s",
                               s.draws.empty() ? "" : (open ? ICON_TI_CHEVRON_DOWN " " : ICON_TI_CHEVRON_RIGHT " "),
                               s.name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(s.rgba.empty() ? Palette::Dim2 : Palette::Dim, "%s", s.object.c_str());
            if (totals.gpu)
            {
                ImGui::TableNextColumn();
                TimeCell(s.gpuMs, totals.gpuMs);
            }
            if (totals.cpu)
            {
                ImGui::TableNextColumn();
                TimeCell(s.cpuMs, totals.cpuMs);
            }
            if (open)
            {
                DrawCalls(s, totals);
            }
        }
        ImGui::EndTable();
    }

    /// A time with its share of `total` as a faint accent bar behind it, as
    /// the Profiler's tables show a share. Right-aligned.
    static void TimeCell(float ms, float total)
    {
        if (ms < 0.0f)
        {
            return;
        }
        const float share = total > 0.0f ? std::clamp(ms / total, 0.0f, 1.0f) : 0.0f;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImVec4 fill = Palette::Accent;
        fill.w = 0.22f;
        ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + w * share, p.y + ImGui::GetTextLineHeight()),
                                                  ImGui::ColorConvertFloat4ToU32(fill), 2.0f);
        char text[16];
        std::snprintf(text, sizeof(text), "%.2f", static_cast<double>(ms));
        const float textW = ImGui::CalcTextSize(text).x;
        if (w > textW)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + w - textW);
        }
        ImGui::TextUnformatted(text);
    }

    /// The chosen step's draw calls, as rows under it: in the order drawn,
    /// or the costliest first.
    void DrawCalls(const FrameDebug::Step& s, const Totals& totals)
    {
        std::vector<const FrameDebug::DrawCall*> calls;
        for (const FrameDebug::DrawCall& call : s.draws)
        {
            calls.push_back(&call);
        }
        if (m_CostliestFirst)
        {
            std::stable_sort(calls.begin(), calls.end(),
                             [](const FrameDebug::DrawCall* a, const FrameDebug::DrawCall* b)
                             { return a->gpuMs > b->gpuMs; });
        }
        const float indent = ImGui::GetFontSize();
        for (const FrameDebug::DrawCall* call : calls)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
            ImGui::TextColored(Palette::Dim, "%s", call->name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(Palette::Dim2, Tr("%s%s%u triangles"), call->object.c_str(),
                               call->object.empty() ? "" : ", ", static_cast<unsigned>(call->triangles));
            if (totals.gpu)
            {
                ImGui::TableNextColumn();
                TimeCell(call->gpuMs, totals.gpuMs);
            }
            if (totals.cpu)
            {
                ImGui::TableNextColumn();
            }
        }
    }

    void DrawView(float dpi)
    {
        const FrameDebug::Step& step = m_Capture.steps[m_Selected];

        // The pictures the frame drew into; the step's own is shown at first.
        auto& ui = EditorUI::Get();
        if (m_Selected != m_LastSelected)
        {
            m_Target = step.target;
            m_LastSelected = m_Selected;
        }
        ui.BeginTabLinks();
        for (const FrameDebug::Target& t : m_Capture.targets)
        {
            if (ui.TabLink(t.name.c_str(), t.name == m_Target))
            {
                m_Target = t.name;
            }
        }
        ui.EndTabLinks();

        const auto target = std::find_if(m_Capture.targets.begin(), m_Capture.targets.end(),
                                         [&](const FrameDebug::Target& t) { return t.name == m_Target; });
        if (target == m_Capture.targets.end())
        {
            return;
        }
        Refresh(*target);

        // The picture, as large as fits above the step's rows, over a
        // checkerboard where it is clear.
        const float rowH = ImGui::GetFrameHeight() + Metrics::kRowSpacing * dpi;
        // Step, Drew Into and Changed, the object's row and the details, under
        // the section's band.
        const int rows = 3 + static_cast<int>(step.details.size()) + (step.object.empty() ? 0 : 1);
        const float detailsH = rows * rowH + ImGui::GetFrameHeight() + Metrics::kRowSpacing * dpi;
        const float pad = 8.0f * dpi;
        ImGui::Dummy(ImVec2(0.0f, pad));
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const ImVec2 room(avail.x - 2.0f * pad, std::max(80.0f * dpi, avail.y - detailsH - pad));
        const float scale = std::min(room.x / target->width, room.y / target->height);
        const ImVec2 size(target->width * scale, target->height * scale);
        const ImVec2 at(ImGui::GetCursorScreenPos().x + pad + (room.x - size.x) * 0.5f, ImGui::GetCursorScreenPos().y);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cell = 8.0f * dpi;
        const ImU32 dark = ImGui::ColorConvertFloat4ToU32(Palette::Line);
        const ImU32 light = ImGui::ColorConvertFloat4ToU32(Palette::Line2);
        dl->PushClipRect(at, ImVec2(at.x + size.x, at.y + size.y), true);
        for (float y = 0.0f; y < size.y; y += cell)
        {
            for (float x = 0.0f; x < size.x; x += cell)
            {
                const bool even = (static_cast<int>(x / cell) + static_cast<int>(y / cell)) % 2 == 0;
                dl->AddRectFilled(ImVec2(at.x + x, at.y + y), ImVec2(at.x + x + cell, at.y + y + cell),
                                  even ? dark : light);
            }
        }
        dl->PopClipRect();
        if (m_Texture)
        {
            EditorTexture::AddImageNearest(dl, m_Texture, at, ImVec2(at.x + size.x, at.y + size.y));
        }
        // What the chosen step changed, when it drew here.
        if (step.target == m_Target && !step.rgba.empty())
        {
            const ImVec2 a(at.x + step.x * scale, at.y + step.y * scale);
            const ImVec2 b(at.x + (step.x + step.width) * scale, at.y + (step.y + step.height) * scale);
            dl->AddRect(a, b, ImGui::ColorConvertFloat4ToU32(Palette::Accent), 0.0f, 0, 2.0f * dpi);
        }
        ImGui::Dummy(ImVec2(avail.x, room.y));

        // What drew it, and a slider through the steps.
        if (!SchematicSectionBegin("Step"))
        {
            return;
        }
        BeginPropertyContext();
        ui.PropertyRow("Step");
        ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * dpi);
        int chosen = static_cast<int>(m_Selected) + 1;
        // The slider's text is a format: a % in the step's name is doubled.
        std::string shown = "%d / " + std::to_string(m_Capture.steps.size()) + "   ";
        for (const char c : step.name)
        {
            shown += c == '%' ? "%%" : std::string(1, c);
        }
        if (ImGui::SliderInt("##step", &chosen, 1, static_cast<int>(m_Capture.steps.size()), shown.c_str()))
        {
            Select(static_cast<size_t>(chosen - 1));
        }
        if (!step.object.empty())
        {
            ui.PropertyRow("Object");
            ui.ValueText(step.object.c_str());
        }
        ui.PropertyRow("Drew Into");
        ui.ValueText(step.target.c_str());
        char changed[96];
        if (step.rgba.empty())
        {
            std::snprintf(changed, sizeof(changed), "%s", Tr("nothing"));
        }
        else
        {
            std::snprintf(changed, sizeof(changed), Tr("%d x %d at (%d, %d)"), step.width, step.height, step.x, step.y);
        }
        ui.PropertyRow("Changed");
        ui.ValueText(changed);
        for (const FrameDebug::Detail& d : step.details)
        {
            ui.PropertyRow(d.first.c_str());
            ui.ValueText(d.second.c_str());
        }
        EndPropertyContext();
        SchematicSectionEnd();
    }

    // The texture shows `target` after the chosen step.
    void Refresh(const FrameDebug::Target& target)
    {
        if (m_Shown == m_Selected && m_ShownTarget == target.name)
        {
            return;
        }
        if (!FrameDebug::Replay(m_Capture, target.name, m_Selected, m_Pixels))
        {
            return;
        }
        if (m_Texture && (m_TextureW != target.width || m_TextureH != target.height))
        {
            DropTexture();
        }
        if (!m_Texture)
        {
            m_Texture = EditorTexture::Create(target.width, target.height);
            m_TextureW = target.width;
            m_TextureH = target.height;
        }
        if (m_Texture)
        {
            EditorTexture::Update(m_Texture, 0, 0, target.width, target.height, EditorTexture::Format::Rgba8,
                                  m_Pixels.data());
        }
        m_Shown = m_Selected;
        m_ShownTarget = target.name;
    }

    /// The device rows: which device, connecting to it, and how it stands.
    void DrawDevice()
    {
        auto& ui = EditorUI::Get();
        const bool tunnelUp = m_Tunnel.joinable() && !m_TunnelEnded;
        ui.PropertyRow("Address");
        ImGui::SetNextItemWidth(-Metrics::kInspectorRightPad * ui.GetDpiScale());
        char device[128] = {};
        std::snprintf(device, sizeof(device), "%s", m_Device.c_str());
        ImGui::BeginDisabled(tunnelUp || m_SerialBusy || m_SerialPaused);
        if (ImGui::InputTextWithHint("##device", "root@192.168.0.10 or COM7", device, sizeof(device)))
        {
            m_Device = device;
        }
        ImGui::EndDisabled();
        if (OnPort())
        {
            DrawPortStatus();
            return;
        }

        std::string says;
        {
            std::lock_guard<std::mutex> lock(m_TunnelLock);
            says = m_TunnelSays;
        }
        ui.PropertyRow("Status");
        ImGui::AlignTextToFramePadding();
        if (m_Client.Connected())
        {
            ImGui::TextColored(Palette::Green, "%s",
                               m_Client.Paused() ? Tr("Connected: the game is paused on a frame")
                                                 : Tr("Connected: the game is running"));
        }
        else if (tunnelUp)
        {
            ImGui::TextColored(Palette::Amber, "%s",
                               Tr("Connecting. The game must be a development build, and running."));
        }
        else if (!says.empty())
        {
            ImGui::TextColored(Palette::Red, "%s", says.c_str());
        }
        else
        {
            ImGui::TextColored(Palette::Dim, "%s", Tr("Not connected"));
        }

        ui.PropertyRow("");
        if (!tunnelUp)
        {
            ui.BeginDisabled(!DeviceLooksRight(m_Device));
            if (ui.ActionButton(TrLabel("Connect")))
            {
                Connect();
            }
            ui.EndDisabled();
        }
        else if (ui.ActionButton(TrLabel("Disconnect")))
        {
            Disconnect();
        }
        ui.Hint(Tr("A development build on the device, reached over SSH like an install, or a board's serial "
                   "port (COM7, /dev/ttyACM0)."));
    }

    // A board on a serial port: nothing to connect, each frame is asked for.
    bool OnPort() const { return SerialFrame::IsPort(m_Device); }

    void DrawPortStatus()
    {
        auto& ui = EditorUI::Get();
        std::string said;
        {
            std::lock_guard<std::mutex> lock(m_SerialLock);
            said = m_SerialError;
        }
        ui.PropertyRow("Status");
        ImGui::AlignTextToFramePadding();
        if (m_SerialBusy)
        {
            ImGui::TextColored(Palette::Amber, "%s", Tr("Talking to the board"));
        }
        else if (!said.empty())
        {
            ImGui::TextColored(Palette::Red, "%s", said.c_str());
        }
        else if (m_SerialPaused)
        {
            ImGui::TextColored(Palette::Green, "%s", Tr("The board is paused on a frame"));
        }
        else
        {
            ImGui::TextColored(Palette::Dim, "%s", Tr("Ready: take a frame"));
        }
        ui.PropertyRow("");
        ui.Hint(Tr("A development build on a board (build_firmware with development). It draws the frame whole, "
                   "strips or not, and sends it as it draws: the CPU times are the board's own. Close the Serial "
                   "Monitor first."));
    }

    /// Takes a frame from the board on the port, or lets it go on, on a
    /// thread of its own: a frame takes seconds to come.
    void StartSerial(bool take)
    {
        if (m_SerialBusy)
        {
            return;
        }
        if (m_Serial.joinable())
        {
            m_Serial.join();
        }
        EditorSettings::SetString(kDeviceSetting, m_Device);
        m_SerialBusy = true;
        m_SerialReceived = 0;
        {
            std::lock_guard<std::mutex> lock(m_SerialLock);
            m_SerialError.clear();
        }
        const std::string port = m_Device;
        m_Serial = std::thread(
            [this, port, take]
            {
                FrameDebug::Capture capture;
                std::string error;
                bool ok = false;
                if (take)
                {
                    ok = SerialFrame::Take(port, SerialFrame::kFastBaud, 300000, capture, error, &m_SerialReceived);
                }
                else
                {
                    ok = SerialFrame::Continue(port, error);
                }
                std::lock_guard<std::mutex> lock(m_SerialLock);
                m_SerialError = ok ? std::string() : error;
                if (take && ok)
                {
                    m_SerialCapture = std::move(capture);
                    m_SerialHasCapture = true;
                }
                m_SerialPaused = take ? (ok || m_SerialPaused) : (!ok && m_SerialPaused);
                m_SerialDone = true;
                m_SerialBusy = false;
            });
        if (take)
        {
            m_Waiting = true;
        }
    }

    /// The frame the serial thread took, once; ends the wait when it is done.
    bool TakeSerialResult(FrameDebug::Capture& out)
    {
        std::lock_guard<std::mutex> lock(m_SerialLock);
        if (!m_SerialDone)
        {
            return false;
        }
        m_SerialDone = false;
        m_Waiting = false;
        if (!m_SerialHasCapture)
        {
            return false;
        }
        m_SerialHasCapture = false;
        out = std::move(m_SerialCapture);
        m_SerialCapture = FrameDebug::Capture{};
        return true;
    }

    void FinishSerial()
    {
        if (m_Serial.joinable())
        {
            m_Serial.join();
        }
        // A board left paused would wait for an editor that has gone.
        if (m_SerialPaused && OnPort())
        {
            std::string ignored;
            SerialFrame::Continue(m_Device, ignored);
        }
        m_SerialPaused = false;
        m_SerialDone = false;
        m_SerialHasCapture = false;
    }

    /// Opens the SSH tunnel to the device's link; OnUpdate connects through it.
    void Connect()
    {
        if (!DeviceLooksRight(m_Device))
        {
            return;
        }
        Disconnect();
        EditorSettings::SetString(kDeviceSetting, m_Device);
        char command[512];
        std::snprintf(command, sizeof(command),
                      "%s -N -C -o BatchMode=yes -o ExitOnForwardFailure=yes -o ConnectTimeout=8 "
                      "-o ServerAliveInterval=5 -o StrictHostKeyChecking=accept-new -L %u:127.0.0.1:%u %s",
                      SshProgram().c_str(), static_cast<unsigned>(kTunnelPort),
                      static_cast<unsigned>(FrameDebugLink::kPort), m_Device.c_str());
        m_StopTunnel = false;
        m_TunnelEnded = false;
        {
            std::lock_guard<std::mutex> lock(m_TunnelLock);
            m_TunnelSays.clear();
        }
        const std::string line = command;
        m_Tunnel = std::thread(
            [this, line]
            {
                const int code = RunShellCommand(
                    line, std::string(),
                    [this](const std::string& out)
                    {
                        std::lock_guard<std::mutex> lock(m_TunnelLock);
                        m_TunnelSays = out;
                    },
                    &m_StopTunnel);
                if (code != 0 && !m_StopTunnel)
                {
                    std::lock_guard<std::mutex> lock(m_TunnelLock);
                    if (m_TunnelSays.empty())
                    {
                        m_TunnelSays = "The SSH connection to the device ended.";
                    }
                }
                m_TunnelEnded = true;
            });
        m_NextTry = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    }

    void Disconnect()
    {
        FinishSerial();
        if (m_Client.Connected())
        {
            // A game left paused would wait for an editor that has gone.
            m_Client.Send(FrameDebugLink::kContinue);
        }
        m_Client.Close();
        if (m_Tunnel.joinable())
        {
            m_StopTunnel = true;
            m_Tunnel.join();
        }
        m_Waiting = m_Waiting && !m_Remote;
    }

    /// Connects through the tunnel while it is up, and reads what came.
    void KeepConnected()
    {
        if (m_TunnelEnded && m_Tunnel.joinable())
        {
            m_Tunnel.join();
            m_Client.Close();
            m_Waiting = false;
        }
        if (!m_Tunnel.joinable())
        {
            return;
        }
        if (!m_Client.Connected())
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < m_NextTry)
            {
                return;
            }
            m_NextTry = now + std::chrono::milliseconds(800);
            if (!m_Client.Connect(kTunnelPort))
            {
                return;
            }
        }
        if (!m_Client.Poll())
        {
            m_Waiting = false;
        }
    }

    void DropTexture()
    {
        EditorTexture::Destroy(m_Texture);
        m_Texture = 0;
        m_Shown = ~size_t(0);
    }

    FrameDebug::Capture m_Capture;
    size_t m_Selected = 0;
    size_t m_LastSelected = ~size_t(0);
    bool m_ScrollToSelected = false;
    bool m_CostliestFirst = false;  // the steps listed by GPU time, the costliest first
    bool m_Waiting = false;
    // Frames from a device (FrameDebugLink): through an SSH tunnel run on a
    // thread of its own, and a connection through it.
    bool m_Remote = false;
    std::string m_Device;  // user@host
    FrameDebugLink::Client m_Client;
    std::thread m_Tunnel;
    std::atomic<bool> m_StopTunnel{ false };
    std::atomic<bool> m_TunnelEnded{ false };
    std::mutex m_TunnelLock;
    std::string m_TunnelSays;  // ssh's last line, to say why it ended
    std::chrono::steady_clock::time_point m_NextTry;
    // Frames from a board's serial port (SerialFrame.h), on a thread of their
    // own. m_SerialLock guards the error and the capture.
    std::thread m_Serial;
    std::atomic<bool> m_SerialBusy{ false };
    std::atomic<bool> m_SerialPaused{ false };
    std::atomic<size_t> m_SerialReceived{ 0 };
    std::mutex m_SerialLock;
    std::string m_SerialError;
    FrameDebug::Capture m_SerialCapture;
    bool m_SerialHasCapture = false;
    bool m_SerialDone = false;
    std::string m_Filter;
    std::string m_Target;
    std::vector<uint8_t> m_Pixels;
    uint32_t m_Texture = 0;
    int32_t m_TextureW = 0;
    int32_t m_TextureH = 0;
    size_t m_Shown = ~size_t(0);
    std::string m_ShownTarget;
};

REGISTER_EDITOR_WINDOW(FrameDebuggerWindow, "Frame Debugger", "Rendering/Frame Debugger")

}  // namespace DekiEditor

#endif  // DEKI_EDITOR
