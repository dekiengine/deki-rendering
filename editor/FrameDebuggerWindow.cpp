// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// Frame Debugger: one frame of the Play view taken apart (FrameDebug.h). The
// steps in the order they drew, and the picture each drew into as it was
// right after the one chosen, with what that step changed outlined; under it,
// what drew it and what it was told.

#include <deki-editor/EditorTexture.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/EditorWindow.h>
#include <deki-editor/Localization.h>
#include "../FrameDebug.h"
#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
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
}  // namespace

class FrameDebuggerWindow : public EditorWindow
{
public:
    const char* GetTitle() override { return "Frame Debugger"; }
    const char* GetMenuPath() override { return "Rendering/Frame Debugger"; }

    void OnClose() override { DropTexture(); }

    void OnUpdate(float) override
    {
        FrameDebug::Capture capture;
        if (FrameDebug::TakeCapture(capture))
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

        ui.BeginToolbar();
        if (ui.ToolbarButton(Tr("Take a frame"), !m_Waiting))
        {
            FrameDebug::Request();
            m_Waiting = true;
        }
        if (ui.ToolbarButton(Tr("Previous"), Has() && m_Selected > 0))
        {
            Select(m_Selected - 1);
        }
        if (ui.ToolbarButton(Tr("Next"), Has() && m_Selected + 1 < m_Capture.steps.size()))
        {
            Select(m_Selected + 1);
        }
        ui.EndToolbar();

        if (m_Waiting)
        {
            DekiEditor::EmptyStateText(
                Tr("Waiting for the next frame the Play view draws. Press Play if the game is not running."));
        }
        else if (!Has())
        {
            DekiEditor::EmptyStateText(Tr("Take a frame while the game runs in the Play view to see it drawn step "
                                          "by step."));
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
            const float listW = std::max(260.0f * dpi, ImGui::GetContentRegionAvail().x * 0.34f);
            if (ImGui::BeginChild("##steps", ImVec2(listW, 0.0f), ImGuiChildFlags_Borders))
            {
                DrawSteps(dpi);
            }
            ImGui::EndChild();
            ImGui::SameLine();
            if (ImGui::BeginChild("##view", ImVec2(0.0f, 0.0f)))
            {
                DrawView(dpi);
            }
            ImGui::EndChild();
        }
        ui.End();
    }

private:
    bool Has() const { return !m_Capture.steps.empty(); }

    void Select(size_t step)
    {
        m_Selected = step;
        m_ScrollToSelected = true;
    }

    void DrawSteps(float dpi)
    {
        ImGui::SetNextItemWidth(-1.0f);
        char filter[256] = {};
        std::snprintf(filter, sizeof(filter), "%s", m_Filter.c_str());
        if (ImGui::InputTextWithHint("##filter", Tr("Filter by step or object"), filter, sizeof(filter)))
        {
            m_Filter = filter;
        }
        ImGui::TextColored(Palette::Dim, Tr("%d steps%s"), static_cast<int>(m_Capture.steps.size()),
                           m_Capture.full ? Tr(", then it stopped: the frame had too many") : "");
        if (!ImGui::BeginTable("##stepTable", 3,
                               ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit))
        {
            return;
        }
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 34.0f * dpi);
        ImGui::TableSetupColumn(Tr("Step"), ImGuiTableColumnFlags_WidthFixed, 120.0f * dpi);
        ImGui::TableSetupColumn(Tr("Object"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < m_Capture.steps.size(); ++i)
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
            if (ImGui::Selectable(index, i == m_Selected, ImGuiSelectableFlags_SpanAllColumns))
            {
                m_Selected = i;
            }
            if (i == m_Selected && m_ScrollToSelected)
            {
                ImGui::SetScrollHereY(0.5f);
                m_ScrollToSelected = false;
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            // A step into a picture of its own is told apart by colour.
            ImGui::TextColored(s.target == "Frame" ? Palette::Fg : Palette::Accent, "%s", s.name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(s.rgba.empty() ? Palette::Dim2 : Palette::Dim, "%s", s.object.c_str());
        }
        ImGui::EndTable();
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

        // The picture, as large as fits, over a checkerboard where it is clear.
        const float detailsH = 170.0f * dpi;
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const ImVec2 room(avail.x, std::max(80.0f * dpi, avail.y - detailsH));
        const float scale = std::min(room.x / target->width, room.y / target->height);
        const ImVec2 size(target->width * scale, target->height * scale);
        const ImVec2 at(ImGui::GetCursorScreenPos().x + (room.x - size.x) * 0.5f, ImGui::GetCursorScreenPos().y);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cell = 8.0f * dpi;
        dl->PushClipRect(at, ImVec2(at.x + size.x, at.y + size.y), true);
        for (float y = 0.0f; y < size.y; y += cell)
        {
            for (float x = 0.0f; x < size.x; x += cell)
            {
                const bool dark = (static_cast<int>(x / cell) + static_cast<int>(y / cell)) % 2 == 0;
                dl->AddRectFilled(ImVec2(at.x + x, at.y + y), ImVec2(at.x + x + cell, at.y + y + cell),
                                  dark ? IM_COL32(40, 40, 44, 255) : IM_COL32(56, 56, 60, 255));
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
        ImGui::Dummy(room);

        // Scrub through the steps.
        ImGui::SetNextItemWidth(-1.0f);
        int chosen = static_cast<int>(m_Selected) + 1;
        if (ImGui::SliderInt("##step", &chosen, 1, static_cast<int>(m_Capture.steps.size()), Tr("Step %d")))
        {
            Select(static_cast<size_t>(chosen - 1));
        }

        // What drew it.
        if (ImGui::BeginTable("##details", 2, ImGuiTableFlags_SizingFixedFit))
        {
            ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthFixed, 120.0f * dpi);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
            const auto row = [](const char* name, const std::string& value)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(Palette::Dim, "%s", name);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(value.c_str());
            };
            row(Tr("Step"), step.name);
            if (!step.object.empty())
            {
                row(Tr("Object"), step.object);
            }
            row(Tr("Drew into"), step.target);
            char changed[96];
            if (step.rgba.empty())
            {
                std::snprintf(changed, sizeof(changed), "%s", Tr("nothing"));
            }
            else
            {
                std::snprintf(changed, sizeof(changed), Tr("%d x %d at (%d, %d)"), step.width, step.height, step.x,
                              step.y);
            }
            row(Tr("Changed"), changed);
            for (const FrameDebug::Detail& d : step.details)
            {
                row(d.first.c_str(), d.second);
            }
            ImGui::EndTable();
        }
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
    bool m_Waiting = false;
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
