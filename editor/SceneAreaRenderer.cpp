// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The Scene view's area renderer (SceneView.h): draws only some rectangles of
// its picture, the way a device redraws only what changed. Each one is drawn
// through the same camera and buffer as the whole picture, so its pixels are
// the ones a whole render puts there.

#include <deki-editor/SceneView.h>
#include "../CameraComponent.h"
#include "../DekiRenderer.h"

#include <deki/Engine.h>
#include <deki/providers/IRenderSystem.h>

namespace DekiEditor
{

namespace
{
// The frame id of the areas drawn together. The high bit keeps it apart from
// DekiRenderSystem's own count, which shares the renderer.
uint32_t s_AreaFrame = 0;

bool RenderAreas(Deki::Scene* scene, Deki::ICamera* camera, uint8_t* buffer, int32_t width, int32_t height,
                 Deki::ColorFormat format, const Deki::Rect* areas, int32_t areaCount)
{
    Deki::IRenderSystem* system = Deki::Engine::GetInstance().GetRenderSystem();
    DekiRendering::DekiRenderer* renderer = system ? system->GetRenderer() : nullptr;
    if (!scene || !camera || !buffer || !renderer || !renderer->DrawsInStrips(scene))
    {
        return false;
    }

    // Safe cast: every ICamera in this package is a CameraComponent.
    DekiRendering::RenderContext ctx{ static_cast<DekiRendering::CameraComponent*>(camera), buffer, width, height,
                                      format };
    // One id for all the areas: the first walks and sorts the scene, the
    // others replay that and pass over what lies outside them.
    s_AreaFrame = (s_AreaFrame + 1) & 0x7FFFFFFFu;
    ctx.contentFrame = 0x80000000u | s_AreaFrame;
    for (int32_t i = 0; i < areaCount; ++i)
    {
        if (areas[i].Empty())
        {
            continue;
        }
        ctx.redraw = areas[i];
        renderer->Render(scene, ctx);
    }
    return true;
}

// Set as the package loads; cleared before it unloads, so the Scene view
// never calls into a package that is gone.
struct SceneAreaRendererRegistrar
{
    SceneAreaRendererRegistrar() { SetSceneAreaRenderer(&RenderAreas); }
    ~SceneAreaRendererRegistrar()
    {
        if (GetSceneAreaRenderer() == &RenderAreas)
        {
            SetSceneAreaRenderer(nullptr);
        }
    }
};

SceneAreaRendererRegistrar s_SceneAreaRenderer;
}  // namespace

}  // namespace DekiEditor

#endif  // DEKI_EDITOR
