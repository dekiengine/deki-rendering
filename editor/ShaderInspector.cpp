// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The inspector of a .shader: the programs it compiled to. What they cost on
// a GPU is in the Shader Cost window (ShaderCostWindow.cpp).
//
// It draws through EditorUI, never ImGui: a package DLL has no ImGui context
// of its own.

#include "../ShaderAsset.h"

#include <deki-editor/AssetPipeline.h>
#include <deki-editor/EditorApplication.h>
#include <deki-editor/EditorExtension.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/Localization.h>
#include <deki-editor/Paths.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace DekiRendering
{
namespace
{

using DekiEditor::Tr;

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
        }
        DrawPrograms(assetPath);
    }

private:
    void DrawPrograms(const std::string& assetPath)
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
            if (ui.Button(Tr("Open Shader Cost")))
            {
                DekiEditor::EditorApplication::Get().RequestOpenTool(assetPath, /*cachePath*/ "", "Shader Cost");
            }
            if (ui.IsItemHovered())
            {
                ui.SetTooltip(Tr("What each program costs on a GPU, in the Shader Cost window."));
            }
        }
        DekiEditor::SchematicSectionEnd();
    }

    std::string m_Guid;
    fs::file_time_type m_Written{};
    bool m_Compiled = false;
    std::vector<ShaderProgram> m_Programs;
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
