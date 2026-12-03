// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The Shader Cost window (Tools > Rendering > Shader Cost): what each program
// of a .shader costs on a GPU, for the GPU a package measures (ShaderCost.h).
// It shows the .shader selected in the Asset Browser, or one picked here; the
// GPU chosen first is the one the project's boards name.
//
// It draws through EditorUI, never ImGui: a package DLL has no ImGui context
// of its own.

#include "../ShaderAsset.h"
#include "ShaderCost.h"

#include <deki-editor/AssetDatabase.h>
#include <deki-editor/AssetPicker.h>
#include <deki-editor/AssetPipeline.h>
#include <deki-editor/EditorApplication.h>
#include <deki-editor/EditorSettings.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/EditorWindow.h>
#include <deki-editor/Localization.h>
#include <deki-editor/Paths.h>
#include <deki-editor/TargetCards.h>
#include <deki-editor/build/PlatformConfig.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DekiEditor
{
namespace
{

namespace fs = std::filesystem;
using DekiRendering::ShaderPartCost;
using DekiRendering::ShaderProgram;
using DekiRendering::ShaderProgramCost;
using DekiRendering::ShaderStageCost;

constexpr const char* kGpuSetting = "ShaderCost.Gpu";

/// "12.5", or "?" for a count the tool could not give.
std::string Cycles(float cycles)
{
    if (cycles < 0.0f)
    {
        return "?";
    }
    char text[32];
    std::snprintf(text, sizeof(text), cycles < 10.0f ? "%.1f" : "%.0f", static_cast<double>(cycles));
    return text;
}

/// What `part` costs, short enough for a row: "4.0 to 92 cycles". The top is
/// the dearest path, or every branch taken where the tool cannot count a
/// loop (the tooltip says which).
std::string PartText(const ShaderPartCost& part)
{
    const float top = part.longest >= 0.0f ? part.longest : part.total;
    char text[64];
    if (part.shortest >= 0.0f && top > part.shortest)
    {
        std::snprintf(text, sizeof(text), Tr("%s to %s cycles"), Cycles(part.shortest).c_str(), Cycles(top).c_str());
    }
    else
    {
        std::snprintf(text, sizeof(text), Tr("%s cycles"), Cycles(top >= 0.0f ? top : part.shortest).c_str());
    }
    return text;
}

bool IsShaderPath(const std::string& path)
{
    return fs::path(path).extension() == ".shader";
}

class ShaderCostWindow : public EditorWindow
{
public:
    ~ShaderCostWindow() override { Wait(); }

    const char* GetTitle() override { return TrMark("Shader Cost"); }
    const char* GetMenuPath() override { return "Rendering/Shader Cost"; }

    bool CanOpenFile(const char* extension) override { return extension && std::strcmp(extension, ".shader") == 0; }

    void OpenFile(const char* filePath, const char* /*cachePath*/) override { Show(filePath); }

    void OnGUI() override
    {
        auto& ui = EditorUI::Get();
        ui.SetNextWindowSize(420, 560, true);
        if (!ui.Begin(Tr("Shader Cost"), &m_IsOpen, 0))
        {
            ui.End();
            return;
        }
        const std::string project = EditorApplication::Get().GetProjectPath();
        FollowSelection();

        ui.BeginToolbar();
        if (ui.ToolbarButton(Tr("Pick Shader")))
        {
            std::string none;
            m_Picker.Open("shaderCostShader", m_Path, AssetFilterType::All, none,
                          DekiRendering::ShaderAsset::kAssetTypeName);
        }
        if (ui.ToolbarButton(Tr("Measure Again"), !m_Path.empty() && !m_Busy))
        {
            m_Measured.clear();
            m_Tried = {};
            m_ListedFor.clear();
        }
        ui.EndToolbar();
        std::string picked;
        if (m_Picker.Draw("shaderCostShader", picked) && !picked.empty())
        {
            Show(picked);
        }

        Reload();
        DrawShader();
        if (m_Compiled)
        {
            DrawCost(project);
        }
        ui.End();
    }

private:
    /// Shows the .shader selected in the Asset Browser when the selection
    /// changes to one.
    void FollowSelection()
    {
        const std::string& selected = EditorApplication::Get().GetSelectedAssetPath();
        if (selected != m_LastSelected)
        {
            m_LastSelected = selected;
            if (IsShaderPath(selected))
            {
                Show(selected);
            }
        }
    }

    /// Shows the .shader at `file`, a project-relative or absolute path (the
    /// Asset Browser's selection is absolute).
    void Show(const std::string& file)
    {
        const fs::path given(file);
        const std::string project = EditorApplication::Get().GetProjectPath();
        const std::string path =
            given.is_absolute() ? given.lexically_relative(project).generic_string() : given.generic_string();
        if (path == m_Path)
        {
            return;
        }
        m_Path = path;
        m_Guid = AssetDatabase::AssetPathToGUID(path);
        m_Written = {};
        m_Tried = {};
        m_Read = false;
        m_Measured.clear();
        m_Error.clear();
    }

    /// Reads the programs again when the .shader compiled again.
    void Reload()
    {
        auto* pipeline = AssetPipeline::Instance();
        if (!pipeline || m_Guid.empty())
        {
            m_Compiled = false;
            return;
        }
        const std::string cachePath = GetCachePath(pipeline->GetProjectPath(), m_Guid);
        std::error_code ec;
        const auto written = fs::last_write_time(cachePath, ec);
        if (written == m_Written && m_Read)
        {
            return;
        }
        m_Written = written;
        m_Read = true;
        m_Compiled = false;
        m_Measured.clear();
        std::ifstream in(cachePath, std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        DekiRendering::ShaderAsset asset;
        if (!bytes.empty() && asset.Parse(bytes.data(), bytes.size()))
        {
            m_Programs = asset.Programs();
            m_Compiled = true;
        }
    }

    void DrawShader()
    {
        auto& ui = EditorUI::Get();
        if (!SchematicSectionBegin(Tr("Shader")))
        {
            return;
        }
        ui.PropertyRow(Tr("File"));
        ui.ValueText(m_Path.empty() ? Tr("(none)") : fs::path(m_Path).filename().string().c_str());
        if (m_Path.empty())
        {
            ui.Hint(Tr("Select a .shader in the Asset Browser, or pick one."));
        }
        else if (!m_Compiled)
        {
            ui.PropertyRow(Tr("Programs"));
            ui.ValueText(Tr("Not compiled"));
            if (ui.IsItemHovered())
            {
                ui.SetTooltip(Tr("It has not compiled yet, or it does not compile: the Console says why."));
            }
        }
        SchematicSectionEnd();
    }

    /// The GPUs to offer: the boards' first, named after their board, then
    /// the others measured. Fills m_Gpus and m_GpuLabels.
    void ListGpus(const std::string& projectPath)
    {
        m_Gpus.clear();
        m_GpuLabels.clear();
        m_Missing.clear();
        const std::vector<std::string> measured = DekiRendering::ShaderCostGpus(&m_Missing);
        auto add = [this, &measured](const std::string& gpu, const std::string& label)
        {
            for (const std::string& known : m_Gpus)
            {
                if (known == gpu)
                {
                    return;
                }
            }
            for (const std::string& known : measured)
            {
                if (known == gpu)
                {
                    m_Gpus.push_back(gpu);
                    m_GpuLabels.push_back(label);
                    return;
                }
            }
        };
        for (const PlatformConfig* platform : ProjectTargets(projectPath))
        {
            const std::string gpu = platform->Option("gpu");
            if (!gpu.empty())
            {
                add(gpu, gpu + " (" + platform->displayName + ")");
            }
        }
        m_BoardGpus = m_Gpus.size();
        for (const std::string& gpu : measured)
        {
            add(gpu, gpu);
        }
    }

    void DrawCost(const std::string& projectPath)
    {
        auto& ui = EditorUI::Get();
        if (!SchematicSectionBegin(Tr("Cost on the GPU")))
        {
            return;
        }
        if (m_ListedFor != projectPath)
        {
            m_ListedFor = projectPath;
            ListGpus(projectPath);
            // A board's GPU first; without one, the GPU chosen last time.
            m_Chosen = 0;
            const std::string remembered = EditorSettings::GetString(kGpuSetting, "");
            for (size_t i = 0; m_BoardGpus == 0 && i < m_Gpus.size(); ++i)
            {
                if (m_Gpus[i] == remembered)
                {
                    m_Chosen = static_cast<int>(i);
                }
            }
        }
        if (m_Gpus.empty())
        {
            if (m_Missing.empty())
            {
                ui.TextWrapped(Tr("No package that measures shaders is loaded. deki-mali measures them for Mali "
                                  "GPUs."));
            }
            for (const std::string& missing : m_Missing)
            {
                ui.TextWrapped(missing.c_str());
            }
            SchematicSectionEnd();
            return;
        }

        std::vector<const char*> labels;
        for (const std::string& label : m_GpuLabels)
        {
            labels.push_back(label.c_str());
        }
        ui.PropertyRow(Tr("GPU"));
        if (SchematicCombo("##gpu", &m_Chosen, labels.data(), static_cast<int>(labels.size())))
        {
            EditorSettings::SetString(kGpuSetting, m_Gpus[m_Chosen]);
        }
        if (ui.IsItemHovered())
        {
            ui.SetTooltip(Tr("The GPU to measure on. The project's boards come first, as their platforms name "
                             "them."));
        }

        const std::string gpu = m_Gpus[m_Chosen];
        if (gpu != m_MeasuredGpu || m_Measured.empty())
        {
            Request(gpu);
        }
        Collect();
        if (m_Busy)
        {
            ui.TextDisabled(Tr("Measuring..."));
        }
        else if (!m_Error.empty())
        {
            ui.TextWrapped(m_Error.c_str());
        }
        for (const ShaderProgramCost& cost : m_Measured)
        {
            DrawProgram(cost);
        }
        SchematicSectionEnd();
    }

    void DrawStage(const char* label, const ShaderStageCost& stage, bool fragment)
    {
        auto& ui = EditorUI::Get();
        if (!stage.measured)
        {
            ui.PropertyRow(label);
            ui.TextWrapped(stage.error.c_str());
            return;
        }
        for (const ShaderPartCost& part : stage.parts)
        {
            const std::string row = stage.parts.size() > 1 ? std::string(label) + " (" + part.name + ")" : label;
            ui.PropertyRow(row.c_str());
            ui.ValueText(PartText(part).c_str());
            if (ui.IsItemHovered())
            {
                std::string tip = fragment ? Tr("Cycles a core spends on each pixel this program draws, in its "
                                                "busiest unit.")
                                           : Tr("Cycles a core spends on each vertex, in its busiest unit.");
                tip += "\n\n";
                tip += part.longest >= 0.0f ? Tr("From the cheapest way through the code to the dearest.")
                                            : Tr("From the cheapest way through the code to every branch taken: "
                                                 "it has a loop the tool cannot count.");
                if (!part.bound.empty())
                {
                    char bound[96];
                    std::snprintf(bound, sizeof(bound), Tr("Bound by %s."), part.bound.c_str());
                    tip += std::string(" ") + bound;
                }
                tip += std::string("\n\n") + Tr("Every branch, by unit:");
                for (const auto& unit : part.units)
                {
                    tip += "\n" + unit.first + ": " + Cycles(unit.second);
                }
                ui.SetTooltip(tip.c_str());
            }
            if (part.registers >= 0)
            {
                char text[96];
                if (part.occupancy >= 0)
                {
                    std::snprintf(text, sizeof(text), Tr("%d, %d%% of the threads"), part.registers, part.occupancy);
                }
                else
                {
                    std::snprintf(text, sizeof(text), "%d", part.registers);
                }
                ui.PropertyRow(Tr("Registers"));
                ui.ValueText(text);
                if (ui.IsItemHovered())
                {
                    ui.SetTooltip(Tr("Work registers each thread uses. A core holds fewer threads when each "
                                     "uses many, so it has fewer to switch to while one waits for memory."));
                }
            }
            if (part.spilledBytes > 0)
            {
                char text[96];
                std::snprintf(text, sizeof(text), Tr("%d bytes a thread"), part.spilledBytes);
                ui.PropertyRow(Tr("Spilled"));
                const ImVec4& amber = Palette::Amber;
                ui.TextColored(amber.x, amber.y, amber.z, 1.0f, text);
                if (ui.IsItemHovered())
                {
                    ui.SetTooltip(Tr("It ran out of registers and keeps this much in memory instead, which is "
                                     "slow. Less live at once (fewer values kept across the code) brings it "
                                     "back."));
                }
            }
            if (part.halfPrecision >= 0)
            {
                char text[32];
                std::snprintf(text, sizeof(text), "%d%%", part.halfPrecision);
                ui.PropertyRow(Tr("16-bit math"));
                ui.ValueText(text);
                if (ui.IsItemHovered())
                {
                    ui.SetTooltip(Tr("How much of the arithmetic runs at half precision, which many GPUs run "
                                     "at twice the rate."));
                }
            }
        }
        for (const std::string& note : stage.notes)
        {
            ui.TextWrapped(note.c_str());
        }
    }

    void DrawProgram(const ShaderProgramCost& cost)
    {
        SchematicSubHeader(cost.use.c_str());
        DrawStage(Tr("Per pixel"), cost.fragment, true);
        DrawStage(Tr("Per vertex"), cost.vertex, false);
    }

    /// Measures `gpu` on a thread of its own, unless one is at it.
    void Request(const std::string& gpu)
    {
        if (m_Busy || (gpu == m_MeasuredGpu && m_Tried == m_Written && m_Tried != fs::file_time_type{}))
        {
            return;
        }
        Wait();
        m_MeasuredGpu = gpu;
        m_Tried = m_Written;
        m_Busy = true;
        m_Error.clear();
        m_Worker = std::thread(
            [this, gpu, programs = m_Programs]
            {
                std::vector<ShaderProgramCost> measured;
                std::string error;
                DekiRendering::MeasureShaderCost(gpu, programs, measured, error);
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Result = std::move(measured);
                m_ResultError = std::move(error);
                m_Done = true;
            });
    }

    /// What the thread measured, once it has.
    void Collect()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Done)
        {
            return;
        }
        m_Done = false;
        m_Busy = false;
        m_Measured = std::move(m_Result);
        m_Error = std::move(m_ResultError);
    }

    void Wait()
    {
        if (m_Worker.joinable())
        {
            m_Worker.join();
        }
    }

    AssetPicker m_Picker;
    std::string m_LastSelected;
    std::string m_Path;  // project-relative .shader
    std::string m_Guid;
    fs::file_time_type m_Written{};
    fs::file_time_type m_Tried{};
    bool m_Read = false;
    bool m_Compiled = false;
    std::vector<ShaderProgram> m_Programs;

    std::string m_ListedFor;
    std::vector<std::string> m_Gpus;
    std::vector<std::string> m_GpuLabels;
    std::vector<std::string> m_Missing;
    size_t m_BoardGpus = 0;
    int m_Chosen = 0;

    std::string m_MeasuredGpu;
    std::vector<ShaderProgramCost> m_Measured;
    std::string m_Error;
    bool m_Busy = false;

    std::thread m_Worker;
    std::mutex m_Mutex;
    bool m_Done = false;
    std::vector<ShaderProgramCost> m_Result;
    std::string m_ResultError;
};

}  // namespace

REGISTER_EDITOR_WINDOW(ShaderCostWindow, "Shader Cost", "Rendering/Shader Cost")

}  // namespace DekiEditor

#endif  // DEKI_EDITOR
