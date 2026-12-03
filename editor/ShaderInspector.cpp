// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The inspector of a .shader: the programs it compiled to, and what each
// costs on a GPU, for the GPU a package measures (ShaderCost.h). The GPU
// chosen first is the one the project's boards name.
//
// It draws through EditorUI, never ImGui: a package DLL has no ImGui context
// of its own.

#include "../ShaderAsset.h"
#include "ShaderCost.h"

#include <deki-editor/AssetPipeline.h>
#include <deki-editor/EditorExtension.h>
#include <deki-editor/EditorSettings.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/Paths.h>
#include <deki-editor/Localization.h>
#include <deki-editor/TargetCards.h>
#include <deki-editor/build/PlatformConfig.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace DekiRendering
{
namespace
{

using DekiEditor::Tr;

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

/// The programs of the compiled .shader whose GUID is `guid`, read from the
/// cache.
bool ReadPrograms(const std::string& guid, std::vector<ShaderProgram>& programs)
{
    auto* pipeline = DekiEditor::AssetPipeline::Instance();
    if (!pipeline || guid.empty())
    {
        return false;
    }
    std::ifstream in(DekiEditor::GetCachePath(pipeline->GetProjectPath(), guid), std::ios::binary);
    if (!in)
    {
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ShaderAsset asset;
    if (!asset.Parse(bytes.data(), bytes.size()))
    {
        return false;
    }
    programs = asset.Programs();
    return true;
}

class ShaderInspector : public DekiEditor::FileInspector
{
public:
    ~ShaderInspector() override { Wait(); }

    const char** GetExtensions() const override
    {
        static const char* s_Extensions[] = { ".shader" };
        return s_Extensions;
    }
    int GetExtensionCount() const override { return 1; }

    void OnInspectorGUI(const std::string& assetPath, const std::string& assetGuid) override
    {
        auto* pipeline = DekiEditor::AssetPipeline::Instance();
        if (!pipeline)
        {
            return;
        }
        // The cache file changes when the .shader compiles again.
        const std::string cachePath = DekiEditor::GetCachePath(pipeline->GetProjectPath(), assetGuid);
        std::error_code ec;
        const auto written = fs::last_write_time(cachePath, ec);
        if (assetGuid != m_Guid || written != m_Written)
        {
            m_Guid = assetGuid;
            m_Written = written;
            m_Compiled = ReadPrograms(assetGuid, m_Programs);
            m_Measured.clear();
        }
        (void)assetPath;
        DrawPrograms();
        if (m_Compiled)
        {
            DrawCost(pipeline->GetProjectPath());
        }
    }

private:
    void DrawPrograms()
    {
        auto& ui = DekiEditor::EditorUI::Get();
        DekiEditor::FullBleedSeparator();
        if (!DekiEditor::SchematicSectionBegin(Tr("Shader")))
        {
            return;
        }
        ui.PropertyRow(Tr("Programs"));
        if (!m_Compiled)
        {
            ui.ValueText(Tr("Not compiled"));
            if (ui.IsItemHovered())
            {
                ui.SetTooltip(Tr("It has not compiled yet, or it does not compile: the Console says why."));
            }
        }
        else
        {
            std::string uses;
            for (const ShaderProgram& program : m_Programs)
            {
                uses += (uses.empty() ? "" : ", ") + program.use;
            }
            ui.ValueText(uses.c_str());
            if (ui.IsItemHovered())
            {
                ui.SetTooltip(Tr("The programs it compiled to: one for each way a package draws with it, from "
                                 "the functions it defines."));
            }
        }
        DekiEditor::SchematicSectionEnd();
    }

    /// The GPUs to offer: the boards' first, named after their board, then
    /// the others measured. Fills m_Gpus and m_GpuLabels.
    void ListGpus(const std::string& projectPath)
    {
        m_Gpus.clear();
        m_GpuLabels.clear();
        m_Missing.clear();
        const std::vector<std::string> measured = ShaderCostGpus(&m_Missing);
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
        for (const DekiEditor::PlatformConfig* platform : DekiEditor::ProjectTargets(projectPath))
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
        auto& ui = DekiEditor::EditorUI::Get();
        DekiEditor::FullBleedSeparator();
        if (!DekiEditor::SchematicSectionBegin(Tr("Cost on the GPU")))
        {
            return;
        }
        if (m_ListedFor != projectPath)
        {
            m_ListedFor = projectPath;
            ListGpus(projectPath);
            // A board's GPU first; without one, the GPU chosen last time.
            m_Chosen = 0;
            const std::string remembered = DekiEditor::EditorSettings::GetString(kGpuSetting, "");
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
            if (ui.Button(Tr("Look Again")))
            {
                m_ListedFor.clear();
            }
            DekiEditor::SchematicSectionEnd();
            return;
        }

        std::vector<const char*> labels;
        for (const std::string& label : m_GpuLabels)
        {
            labels.push_back(label.c_str());
        }
        ui.PropertyRow(Tr("GPU"));
        if (DekiEditor::SchematicCombo("##gpu", &m_Chosen, labels.data(), static_cast<int>(labels.size())))
        {
            DekiEditor::EditorSettings::SetString(kGpuSetting, m_Gpus[m_Chosen]);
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
        DekiEditor::SchematicSectionEnd();
    }

    void DrawStage(const char* label, const ShaderStageCost& stage, bool fragment)
    {
        auto& ui = DekiEditor::EditorUI::Get();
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
                const ImVec4& amber = DekiEditor::Palette::Amber;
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
        DekiEditor::SchematicSubHeader(cost.use.c_str());
        DrawStage(Tr("Per pixel"), cost.fragment, true);
        DrawStage(Tr("Per vertex"), cost.vertex, false);
    }

    /// Measures `gpu` on a thread of its own, unless one is at it.
    void Request(const std::string& gpu)
    {
        if (m_Busy || (gpu == m_MeasuredGpu && m_Tried == m_Written))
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
                MeasureShaderCost(gpu, programs, measured, error);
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

    std::string m_Guid;
    fs::file_time_type m_Written{};
    fs::file_time_type m_Tried{};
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

// A static initialiser, as the other packages' file inspectors are.
struct ShaderInspectorRegistrar
{
    ShaderInspector inspector;

    ShaderInspectorRegistrar() { DekiEditor::FileInspectorRegistry::Instance().Register(&inspector); }
};

ShaderInspectorRegistrar s_ShaderInspector;

}  // namespace
}  // namespace DekiRendering

#endif  // DEKI_EDITOR
