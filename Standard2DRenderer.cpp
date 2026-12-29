#include "Standard2DRenderer.h"
#include "FrameDebug.h"

#include <deki/assets/AssetManager.h>
#include "Fingerprint.h"
#include "RenderProfiler.h"
#include "DekiRendererRegistry.h"
#include <deki/IClipProvider.h>
#include <deki/ISortableProvider.h>
#include <deki/Engine.h>
#include <deki/SceneSystem.h>
#include "CameraComponent.h"
#include "RendererComponent.h"
#include "PixelFormat.h"
#include "QuadBlit.h"
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/LogSystem.h>
#include <deki/providers/Memory.h>
#include <deki/profiling/Profiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

namespace DekiRendering
{

namespace
{
// Blocks that only moved are worth moving from this part of the view up, all
// together (an eighth): less is drawn again sooner than it is copied. One that
// is smaller than a sixty-fourth is not looked at, nor more than there is room
// for with that: each is compared with all that is drawn over it.
constexpr int64_t kMoveAtLeastPart = 8;
constexpr int64_t kMoveBlockAtLeastPart = 64;
constexpr size_t kMostMoves = 64;

int64_t AreaOf(const Deki::Rect& r)
{
    return r.Empty() ? 0 : static_cast<int64_t>(r.Width()) * r.Height();
}

bool Holds(const Deki::Rect& outer, const Deki::Rect& inner)
{
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right &&
           inner.bottom <= outer.bottom;
}

void SubtractRect(const Deki::Rect& a, const Deki::Rect& b, std::vector<Deki::Rect>& out);
}

// Registers this renderer with the renderer registry.
static struct Standard2DRegistrar
{
    Standard2DRegistrar()
    {
        DekiRendererRegistry::Register("standard2d", []() -> DekiRenderer* { return new Standard2DRenderer(); });
    }
} s_Standard2dRegistrar;

// --- Passes and callbacks ---

void Standard2DRenderer::AddPass(RenderPass* pass)
{
    if (pass && std::find(m_Passes.begin(), m_Passes.end(), pass) == m_Passes.end())
    {
        m_Passes.push_back(pass);
    }
}

void Standard2DRenderer::RemovePass(RenderPass* pass)
{
    auto it = std::find(m_Passes.begin(), m_Passes.end(), pass);
    if (it != m_Passes.end())
    {
        m_Passes.erase(it);
    }
}

bool Standard2DRenderer::DrawsInStrips(Deki::Scene* scene) const
{
    for (const RenderPass* pass : m_Passes)
    {
        if (!pass->DrawsInStrips(scene))
        {
            return false;
        }
    }
    return true;
}

bool Standard2DRenderer::DrawsInBlits(Deki::Scene* scene) const
{
    for (const RenderPass* pass : m_Passes)
    {
        if (!pass->DrawsInBlits(scene))
        {
            return false;
        }
    }
    return true;
}

bool Standard2DRenderer::DrawsOnlyInBlits(Deki::Scene* scene) const
{
    return std::all_of(m_Passes.begin(), m_Passes.end(),
                       [&](const RenderPass* pass) { return pass->DrawsOnlyInBlits(scene); });
}

bool Standard2DRenderer::CoversView(const RenderContext& ctx) const
{
    // A later strip replays what the first recorded, cover included. The
    // first strip is not known until it is drawn, so it is cleared.
    if (ctx.contentFrame == 0 || ctx.contentFrame != m_PlanFrame)
    {
        return false;
    }
    return m_PlanCovers || PartIsCovered(ctx);
}

bool Standard2DRenderer::PartIsCovered(const RenderContext& ctx) const
{
    // Only where the occluders are what lies on top: no light cast over the
    // frame, no GPU drawing it, no step of it captured.
    if (m_Occluders.empty() || m_Lighting.On() || m_SinkFrame || FrameDebug::Capturing())
    {
        return false;
    }
    const Deki::Rect local = ctx.redraw.Empty() ? Deki::Rect{ 0, 0, ctx.width, ctx.height } : ctx.redraw;
    const Deki::Rect part{ local.left + ctx.viewLeft, local.top + ctx.viewTop, local.right + ctx.viewLeft,
                           local.bottom + ctx.viewTop };
    // One of them over all of it: a panel or a background.
    return std::any_of(m_Occluders.begin(), m_Occluders.end(),
                       [&](const Occluder& o)
                       {
                           return o.rect.left <= part.left && o.rect.top <= part.top && o.rect.right >= part.right &&
                                  o.rect.bottom >= part.bottom;
                       });
}

void Standard2DRenderer::RunClear()
{
    QuadBlit::RunPendingClear();
}

void Standard2DRenderer::RunClearFor(const std::vector<RenderPass*>& passes)
{
    // A pass that says no writes through QuadBlit, which clears first, or
    // calls QuadBlit::BeforeWriting.
    for (const RenderPass* pass : passes)
    {
        if (pass->WritesBuffer())
        {
            RunClear();
            return;
        }
    }
}

void Standard2DRenderer::AddSortingCallback(SortingCallback cb)
{
    if (cb && std::find(m_SortingCallbacks.begin(), m_SortingCallbacks.end(), cb) == m_SortingCallbacks.end())
    {
        m_SortingCallbacks.push_back(cb);
    }
}

void Standard2DRenderer::RemoveSortingCallback(SortingCallback cb)
{
    auto it = std::find(m_SortingCallbacks.begin(), m_SortingCallbacks.end(), cb);
    if (it != m_SortingCallbacks.end())
    {
        m_SortingCallbacks.erase(it);
    }
}

void Standard2DRenderer::RebuildHookLists()
{
    m_BeginPasses.clear();
    m_PrePasses.clear();
    m_ExecPasses.clear();
    m_PostPasses.clear();
    m_EndPasses.clear();
    for (RenderPass* pass : m_Passes)
    {
        const uint32_t mask = pass->HookMask();
        if (mask & RenderPassHooks::BeginFrame)
        {
            m_BeginPasses.push_back(pass);
        }
        if (mask & RenderPassHooks::PreExecute)
        {
            m_PrePasses.push_back(pass);
        }
        if (mask & RenderPassHooks::Execute)
        {
            m_ExecPasses.push_back(pass);
        }
        if (mask & RenderPassHooks::PostExecute)
        {
            m_PostPasses.push_back(pass);
        }
        if (mask & RenderPassHooks::EndFrame)
        {
            m_EndPasses.push_back(pass);
        }
    }
}

// --- Component classification ---

const Standard2DRenderer::TypeTraits& Standard2DRenderer::TraitsFor(const Deki::Component* comp)
{
    const Deki::ComponentType type = comp->GetType();
    auto it = m_TypeTraits.find(type);
    if (it != m_TypeTraits.end())
    {
        return it->second;
    }

    // Same predicates as Deki::Object::GetComponent<RendererComponent>() and
    // FindInterface<T>() (exact type, then one base level), evaluated once.
    const Deki::ComponentType base = comp->GetBaseType();
    TypeTraits traits;
    traits.isRenderer = (type == ::Deki::TypeId<RendererComponent>() || base == ::Deki::TypeId<RendererComponent>());
    traits.clipAdapter = Deki::ComponentInterfaceAdapters::Find(Deki::IClipProvider::kInterfaceID, type, base);
    traits.sortableAdapter = Deki::ComponentInterfaceAdapters::Find(Deki::ISortableProvider::kInterfaceID, type, base);
    return m_TypeTraits.emplace(type, traits).first->second;
}

Standard2DRenderer::Renderables Standard2DRenderer::ResolveRenderables(Deki::Object* obj)
{
    // One walk of the component list; the first match wins for each role, the
    // same result as separate GetComponent / FindInterface lookups.
    Renderables r{ nullptr, nullptr, nullptr };
    for (Deki::Component* comp : obj->GetComponents())
    {
        const TypeTraits& t = TraitsFor(comp);
        if (t.isRenderer && !r.renderer)
        {
            r.renderer = static_cast<RendererComponent*>(comp);
        }
        if (t.clipAdapter && !r.clip)
        {
            r.clip = static_cast<Deki::IClipProvider*>(t.clipAdapter(comp));
        }
        if (t.sortableAdapter && !r.sortable)
        {
            r.sortable = static_cast<Deki::ISortableProvider*>(t.sortableAdapter(comp));
        }
    }
    return r;
}

// --- Built-in components ---

void Standard2DRenderer::ExecuteBuiltins(const SortItem& item, RenderContext& ctx, BuiltinGeometry* geo)
{
    Deki::Object* obj = item.obj;

    // Positions are worked out in the whole view, exactly as for a whole
    // frame, and only then moved to the strip by whole pixels, so a strip
    // truncates and rounds every edge the way the whole frame does. (ctx.cam
    // is the strip's: the whole view's moved up by viewTop and left by
    // viewLeft, which is exact.)
    FrameCamera cam = ctx.cam;
    cam.halfH += static_cast<float>(ctx.viewTop);
    cam.halfW += static_cast<float>(ctx.viewLeft);
    const int32_t viewTop = ctx.viewTop;
    const int32_t viewLeft = ctx.viewLeft;

    // Measuring a renderer that says what its drawing depends on: what the
    // last measure found of it, when that has not changed (ReuseEntry).
    RendererComponent* const measured = m_PlanMode == PlanMode::Measuring ? item.renderer : nullptr;
    const bool isPiece = item.piece != kNoPiece;
    DrawRecord* record = measured ? &m_Records[RecordKey{ measured, item.piece }] : nullptr;
    uint64_t drawKey = 0;
    bool keyed = false;
    if (measured)
    {
        uint64_t own = 0;
        keyed = isPiece ? measured->GetPieceDrawKey(item.piece, own) : measured->GetDrawKey(own);
        if (keyed)
        {
            // With what this renderer decides from the component's own base.
            Fingerprint k;
            k.Add(static_cast<uint32_t>(own));
            k.Add(static_cast<uint32_t>(own >> 32));
            k.Add(static_cast<uint32_t>(measured->alphaMode) | (static_cast<uint32_t>(measured->ignoreClip) << 9));
            drawKey = k.Value();
        }
    }
    ReuseEntry* kept = nullptr;
    if (keyed && m_ReuseOn && record->reuseSlot != 0)
    {
        ReuseEntry& e = m_Reuse[record->reuseSlot - 1];
        if (e.valid && e.key == drawKey)
        {
            kept = &e;
        }
    }

    // The whole-view geometry: the same in every strip of a frame, so a later
    // strip takes it from the first.
    BuiltinGeometry local;
    BuiltinGeometry& g = geo ? *geo : local;
    if (!g.valid)
    {
        g.wt = obj->GetWorldTransform();  // one dirty check for all five values
        cam.WorldToScreen(g.wt.x, g.wt.y, g.screenX, g.screenY);
        // The object's clip is where the object is, whichever piece this is.
        const float ownerScreenX = g.screenX, ownerScreenY = g.screenY;
        if (isPiece)
        {
            // As Object::RecomputeWorldTransform places a child there.
            float px = 0.0f, py = 0.0f;
            int32_t unusedOrder = 0;
            item.renderer->GetPiecePlace(item.piece, px, py, unusedOrder);
            const float scaledX = px * g.wt.scaleX;
            const float scaledY = py * g.wt.scaleY;
            if (g.wt.rotation == 0.0f)
            {
                g.wt.x += scaledX;
                g.wt.y += scaledY;
            }
            else
            {
                const float cosR = std::cos(g.wt.rotation);
                const float sinR = std::sin(g.wt.rotation);
                g.wt.x += scaledX * cosR - scaledY * sinR;
                g.wt.y += scaledX * sinR + scaledY * cosR;
            }
            cam.WorldToScreen(g.wt.x, g.wt.y, g.screenX, g.screenY);
        }
        if (item.clip)
        {
            const int32_t screenX = static_cast<int32_t>(std::floor(ownerScreenX));
            const int32_t screenY = static_cast<int32_t>(std::floor(ownerScreenY));
            const float scaledW = item.clip->GetClipWidth() * cam.ppm * g.wt.scaleX;
            const float scaledH = item.clip->GetClipHeight() * cam.ppm * g.wt.scaleY;
            g.clipLeft = screenX - static_cast<int32_t>(std::floor(scaledW * 0.5f));
            g.clipTop = screenY - static_cast<int32_t>(std::floor(scaledH * 0.5f));
            g.clipWidth = static_cast<int32_t>(scaledW);
            g.clipHeight = static_cast<int32_t>(scaledH);
        }
        // The cull box is conservative, from the component's world extents:
        // it allows any pivot (the content lies within one full size of the
        // origin) and any rotation (within width + height). Objects of
        // unknown size are drawn.
        float extentW = 0.0f, extentH = 0.0f;
        if (kept)
        {
            g.hasExtents = kept->hasExtents;
            extentW = kept->extentW;
            extentH = kept->extentH;
        }
        else
        {
            g.hasExtents = item.renderer && (isPiece ? item.renderer->GetPieceExtents(item.piece, extentW, extentH)
                                                     : item.renderer->GetContentExtents(extentW, extentH));
        }
        if (measured)
        {
            // Kept for the next measure; the content below when there is one.
            ReuseEntry* e = keyed ? ReuseFor(*record, true) : (record->reuseSlot ? ReuseFor(*record, false) : nullptr);
            if (e && e != kept)
            {
                e->valid = keyed;
                e->key = drawKey;
                e->hasExtents = g.hasExtents;
                e->extentW = extentW;
                e->extentH = extentH;
                e->contentKnown = false;
                e->still = false;
            }
        }
        if (g.hasExtents)
        {
            g.reach = (std::fabs(extentW * g.wt.scaleX) + std::fabs(extentH * g.wt.scaleY)) * cam.ppm + 2.0f;
        }
        g.valid = true;
    }
    // its turn may be changed below, for this draw
    Deki::WorldTransform wt = g.wt;

    // Clip: push a clip rect if the object has an IClipProvider.
    if (item.clip)
    {
        const int32_t left = g.clipLeft - viewLeft;
        const int32_t top = g.clipTop - viewTop;
        QuadBlit::PushClipRect(left, top, left + g.clipWidth, top + g.clipHeight);
    }

    // Renderer (a sprite, say): blit its content. FindChanges' walk
    // (measuring) works out what the blit would be and notes it instead.
    RendererComponent* renderer = item.renderer;
    if (renderer)
    {
        const bool measuring = m_PlanMode == PlanMode::Measuring;
        // The clip it is measured under, for MeasureStill.
        const bool clipOnAtStart = measuring && QuadBlit::IsClipEnabled();
        const QuadBlit::ClipRect clipAtStart = measuring ? QuadBlit::GetCurrentClipRect() : QuadBlit::ClipRect{};
        // A picture drawn sampled last frame, whose smooth copy is made when
        // it is drawn again: measured whole, and found changed below
        const bool smoothOwed = measuring && m_SmoothWaited && kept && kept->contentKnown && record->reuseSlot != 0 &&
                                QuadBlit::SmoothCopyWaits(m_ReuseContent[record->reuseSlot - 1].source.pixels);
        if (measuring && kept && geo && !smoothOwed &&
            (MeasureStill(*kept, *record, g, renderer, clipOnAtStart, clipAtStart) ||
             MeasureMoved(*kept, *record, g, renderer, ctx, clipOnAtStart, clipAtStart)))
        {
            return;
        }
        if (measuring && kept)
        {
            // measured whole below, and kept again if it gets to the end
            kept->still = false;
        }
        const uint32_t drawIndex = measuring ? m_DrawIndex++ : 0;
        const bool useOrderedDither = (renderer->alphaMode == AlphaMode::OrderedDither);

        float fScreenX = g.screenX, fScreenY = g.screenY;

        // A strip, or a part redrawn, outside the pixels an earlier strip (or
        // FindChanges) found the blit writes: nothing to draw here.
        if (g.areaKnown)
        {
            int32_t left = viewLeft, top = viewTop, right = viewLeft + ctx.width, bottom = viewTop + ctx.height;
            if (!ctx.redraw.Empty())
            {
                left = viewLeft + ctx.redraw.left;
                top = viewTop + ctx.redraw.top;
                right = viewLeft + ctx.redraw.right;
                bottom = viewTop + ctx.redraw.bottom;
            }
            if (g.areaBottom <= top || g.areaTop >= bottom || g.areaRight <= left || g.areaLeft >= right)
            {
                return;
            }
            // Its pixels are there already, from the last frame.
            if (ctx.overLast && g.drawIndex < m_AddsFrom)
            {
                return;
            }
        }

        // Cull before RenderContent, which may rasterise text, bake a gradient
        // or copy a frame.
        if (g.hasExtents)
        {
            const float cx = fScreenX - static_cast<float>(viewLeft), cy = fScreenY - static_cast<float>(viewTop);
            const float reach = g.reach;
            float left = 0.0f, top = 0.0f;
            float right = static_cast<float>(ctx.width), bottom = static_cast<float>(ctx.height);
            if (!renderer->ignoreClip && QuadBlit::IsClipEnabled())
            {
                const QuadBlit::ClipRect clip = QuadBlit::GetCurrentClipRect();
                left = std::max(left, static_cast<float>(clip.left));
                top = std::max(top, static_cast<float>(clip.top));
                right = std::min(right, static_cast<float>(clip.right));
                bottom = std::min(bottom, static_cast<float>(clip.bottom));
            }
            if (cx + reach < left || cx - reach > right || cy + reach < top || cy - reach > bottom)
            {
                if (measuring)
                {
                    g.areaKnown = true;  // nothing, in every part drawn
                    NoteDraw(renderer, 0, Deki::Rect{}, Deki::Rect{}, 0, Deki::Rect{}, 0, record);
                }
                else if (geo && ctx.contentFrame != 0 && !g.areaKnown)
                {
                    // Outside this strip: the frame's other strips pass it
                    // over outside its reach (outside the whole view, in
                    // every one), until the strip it draws in finds its pixels.
                    const float viewW = static_cast<float>(ctx.viewWidth > 0 ? ctx.viewWidth : ctx.width);
                    const float viewH = static_cast<float>(ctx.viewHeight > 0 ? ctx.viewHeight : ctx.height);
                    if (fScreenX + reach < 0.0f || fScreenX - reach > viewW || fScreenY + reach < 0.0f ||
                        fScreenY - reach > viewH)
                    {
                        g.areaLeft = g.areaTop = g.areaRight = g.areaBottom = 0;
                    }
                    else
                    {
                        g.areaLeft = static_cast<int32_t>(std::floor(fScreenX - reach)) - 1;
                        g.areaTop = static_cast<int32_t>(std::floor(fScreenY - reach)) - 1;
                        g.areaRight = static_cast<int32_t>(std::ceil(fScreenX + reach)) + 1;
                        g.areaBottom = static_cast<int32_t>(std::ceil(fScreenY + reach)) + 1;
                        g.areaRough = true;
                    }
                    g.areaKnown = true;
                }
                return;
            }
        }

        QuadBlit::Source source;
        float pivotX, pivotY;
        uint8_t tintR, tintG, tintB, tintA;
        const bool profiling = RenderProfiler::IsEnabled();
        bool hasContent = false;

        // Drawn strip by strip, an object across several strips produces its
        // content once (a particle composite, a text bake) and every strip
        // blits that. Content handed over with ownsPixels is freed after its
        // blit, so it is produced again for each strip.
        // The same content as measured last time, at the same scale and turn.
        // The camera's Pixel Snap off: drawn where it is between pixels (below). Within
        // kPart of a whole pixel it is on that pixel, and drawn as any other.
        // Turned, or apart from the pixels, what it writes is measured each
        // frame, not taken as last time.
        constexpr float kPart = 1.0f / 64.0f;
        const bool snapOff = !cam.Snaps();
        const float wholeX = std::floor(g.screenX + kPart), wholeY = std::floor(g.screenY + kPart);
        const float partX = g.screenX - wholeX > kPart ? g.screenX - wholeX : 0.0f;
        const float partY = g.screenY - wholeY > kPart ? g.screenY - wholeY : 0.0f;
        const bool apart = snapOff && (partX != 0.0f || partY != 0.0f);
        const bool betweenPixels = snapOff && (apart || wt.rotation != 0.0f);
        const bool sameShape = !betweenPixels && kept && kept->contentKnown && kept->scaleX == wt.scaleX &&
                               kept->scaleY == wt.scaleY && kept->rotation == wt.rotation;
        if (sameShape && geo && ctx.contentFrame != 0 && !g.contentKnown)
        {
            g.contentAt = static_cast<int32_t>(record->reuseSlot);  // where it is kept: not copied
            g.contentKnown = true;
        }
        const CachedContent* cached = geo && ctx.contentFrame != 0 && g.contentKnown ? &ContentOf(g) : nullptr;
        if (cached)
        {
            hasContent = cached->hasContent;
            source = cached->source;
            pivotX = cached->pivotX;
            pivotY = cached->pivotY;
            tintR = cached->tintR;
            tintG = cached->tintG;
            tintB = cached->tintB;
            tintA = cached->tintA;
        }
        else
        {
            const uint64_t contentStart = profiling ? RenderProfiler::Now() : 0;
            hasContent = isPiece ? renderer->RenderPieceContent(item.piece, obj, source, pivotX, pivotY, tintR, tintG,
                                                                tintB, tintA)
                                 : renderer->RenderContent(obj, source, pivotX, pivotY, tintR, tintG, tintB, tintA);
            if (profiling)
            {
                const Deki::ComponentTypeInfo* info = renderer->GetTypeInfo();
                const uint64_t contentUs = RenderProfiler::Now() - contentStart;
                RenderProfiler::AddContent(renderer->GetType(), contentUs, info ? info->shortName : nullptr);
                // Made while finding what changed, it counts there.
                if (m_PlanMode != PlanMode::Measuring)
                {
                    RenderProfiler::AddObjectDraw(renderer, contentUs, 0, 0);
                }
            }
            if (geo && ctx.contentFrame != 0 && !(hasContent && source.ownsPixels))
            {
                // Kept where the next measure looks for it, when the renderer
                // has a place there; otherwise for this frame only.
                const CachedContent made{ hasContent, source, pivotX, pivotY, tintR, tintG, tintB, tintA };
                ReuseEntry* e = keyed ? ReuseFor(*record, false) : nullptr;
                if (e && e->valid)
                {
                    m_ReuseContent[record->reuseSlot - 1] = made;
                    g.contentAt = static_cast<int32_t>(record->reuseSlot);
                }
                else
                {
                    m_PlanContent.push_back(made);
                    g.contentAt = -static_cast<int32_t>(m_PlanContent.size());
                }
                g.contentKnown = true;
            }
        }
        if (measuring && !hasContent)
        {
            g.areaKnown = true;  // nothing
            NoteDraw(renderer, 0, Deki::Rect{}, Deki::Rect{}, 0, Deki::Rect{}, 0, record);
            return;
        }
        if (measuring && source.ownsPixels)
        {
            // Made again when the frame is drawn, and maybe not the same:
            // where it lands then is unknown, so the whole view is redrawn.
            if (source.pixels)
            {
                Deki::Memory::Free(const_cast<uint8_t*>(source.pixels));
            }
            m_Changes->SetFull();
            m_UnknownPlace = true;
            NoteDraw(renderer, 0, Deki::Rect{}, Deki::Rect{}, 0, Deki::Rect{}, 0, record);
            return;
        }
        if (hasContent)
        {
            // ignoreClip: switch clipping off for this blit.
            bool wasClipEnabled = QuadBlit::IsClipEnabled();
            if (renderer->ignoreClip)
            {
                QuadBlit::SetClipEnabled(false);
            }

            // Units: source pixels -> world meters -> screen pixels.
            //   screen_px = (source_px / source.pixelsPerMeter) * world_scale * camera.pixelsPerMeter
            // QuadBlit applies (source_px * scale), so:
            //   scale = world_scale * camera.pixelsPerMeter / source.pixelsPerMeter
            //
            // World coordinates are always meters. Source art renders 1:1 when
            // the camera's, the sprite's and the project's pixels-per-meter match.
            const float worldToScreen = cam.ppm;
            const float spritePPM = (source.pixelsPerMeter > 0.0f) ? source.pixelsPerMeter : 1.0f;
            const float invSourcePPM = 1.0f / spritePPM;
            float drawScaleX = wt.scaleX * worldToScreen * invSourcePPM;
            float drawScaleY = wt.scaleY * worldToScreen * invSourcePPM;
            // A picture made at the size it is drawn at (a shape's mask, baked
            // at its object's scale) is drawn 1:1. Worked out as above, its
            // scale comes a rounding step under 1 at some sizes, and the blit
            // would then draw it a whole pixel narrower, off to one side.
            constexpr float kSameSize = 1e-5f;
            if (std::fabs(drawScaleX - 1.0f) < kSameSize)
            {
                drawScaleX = 1.0f;
            }
            if (std::fabs(drawScaleY - 1.0f) < kSameSize)
            {
                drawScaleY = 1.0f;
            }

            // Pixel Perfect: snap to the camera's pixel grid. Otherwise the
            // camera's Pixel Snap rounds to the nearest pixel, or off leaves
            // it between pixels (snapOff, below).
            if (cam.snapStep > 0)
            {
                fScreenX = cam.SnapX(fScreenX);
                fScreenY = cam.SnapY(fScreenY);
            }
            const int32_t intScreenX =
                (snapOff ? static_cast<int32_t>(wholeX) : static_cast<int32_t>(std::lround(fScreenX))) - viewLeft;
            const int32_t intScreenY =
                (snapOff ? static_cast<int32_t>(wholeY) : static_cast<int32_t>(std::lround(fScreenY))) - viewTop;

            // Between pixels: the part of a pixel left over moves the pivot,
            // in the picture's own turned axes, so the turned blit reads the
            // source that much further on. A picture not turned takes the
            // turned blit too, with a turn too small to turn anything: the
            // blits for unturned pictures place them on whole pixels. Only a
            // filtered one: a picture read by its nearest pixel would be
            // drawn the same, more slowly.
            if (betweenPixels)
            {
                const float destW = static_cast<float>(QuadBlit::DrawnWidth(source)) * drawScaleX;
                const float destH = static_cast<float>(QuadBlit::DrawnHeight(source)) * drawScaleY;
                if (wt.rotation == 0.0f && apart && source.filter != Deki::TextureFilter::Point && destW > 0.0f &&
                    destH > 0.0f)
                {
                    wt.rotation = 1e-30f;
                    // From where it is drawn on a whole pixel: the pivot on
                    // a whole pixel of it, as the unturned blits take it.
                    pivotX = std::floor(destW * pivotX) / destW;
                    pivotY = std::floor(destH * pivotY) / destH;
                }
                if (wt.rotation != 0.0f && destW > 0.0f && destH > 0.0f)
                {
                    const float c = std::cos(wt.rotation), sn = std::sin(wt.rotation);
                    pivotX -= (partX * c - partY * sn) / destW;
                    pivotY -= (partX * sn + partY * c) / destH;
                }
            }

            // Under the light, the first draw: when it covers everything
            // drawn opaquely, none of the clear colour can show, and the
            // frame is drawn into and lit whole, as before.
            if (m_LitInto == LitInto::Layer && ctx.buffer == m_Layer.Data() && !m_LayerWritten)
            {
                const Deki::Rect cover = ctx.redraw.Empty() ? Deki::Rect{ 0, 0, ctx.width, ctx.height } : ctx.redraw;
                if (QuadBlit::CoversRect(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation, pivotX,
                                         pivotY, tintA, cover.left, cover.top, cover.right, cover.bottom))
                {
                    LightWholeFrame(ctx);
                }
            }

            // Recording a frame's first strip: does this draw cover the whole
            // view? (Content handed over with ownsPixels is produced again in
            // each strip, so it may not be the same there.)
            int8_t coversAsked = -1;
            if (BuildingPlan() && !m_PlanCovers && ctx.buffer == m_FrameBuffer && !source.ownsPixels)
            {
                const int32_t viewWidth = ctx.viewWidth > 0 ? ctx.viewWidth : ctx.width;
                const int32_t viewHeight = ctx.viewHeight > 0 ? ctx.viewHeight : ctx.height;
                m_PlanCovers = QuadBlit::CoversRect(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation,
                                                    pivotX, pivotY, tintA, -viewLeft, -viewTop, viewWidth - viewLeft,
                                                    viewHeight - viewTop);
                coversAsked = m_PlanCovers ? 1 : 0;
            }

            // What it writes, for the frame's other strips (their content is
            // this one: content made again for each strip may not be).
            if (geo && (!g.areaKnown || g.areaRough) && ctx.contentFrame != 0 && !source.ownsPixels)
            {
                g.areaRough = false;
                int32_t left = 0, top = 0, right = 0, bottom = 0;
                if (sameShape)
                {
                    if (!kept->relEmpty)
                    {
                        left = intScreenX + kept->relLeft;
                        top = intScreenY + kept->relTop;
                        right = intScreenX + kept->relRight;
                        bottom = intScreenY + kept->relBottom;
                    }
                }
                else if (!QuadBlit::BlitArea(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation,
                                             pivotX, pivotY, left, top, right, bottom))
                {
                    left = top = right = bottom = 0;
                }
                // Drawn 1:1, only its non-transparent box: an animation
                // frame's empty margin writes nothing.
                Deki::Rect seen;
                if (!sameShape && right > left && drawScaleX == 1.0f && drawScaleY == 1.0f && wt.rotation == 0.0f &&
                    VisibleBoundsOf(source, seen))
                {
                    if (seen.Empty())
                    {
                        right = left;
                        bottom = top;
                    }
                    else
                    {
                        right = left + seen.right;
                        bottom = top + seen.bottom;
                        left += seen.left;
                        top += seen.top;
                    }
                }
                g.areaLeft = left + viewLeft;
                g.areaTop = top + viewTop;
                g.areaRight = right + viewLeft;
                g.areaBottom = bottom + viewTop;
                g.areaKnown = true;
            }

            if (measuring)
            {
                // The pixels it writes: within its clip, if it keeps to it,
                // and within the view.
                Deki::Rect area{ g.areaLeft, g.areaTop, g.areaRight, g.areaBottom };
                // With no clip set the current one still starts at 0, 0: that
                // edge is the view's, cut below, and must not cut the reach.
                const QuadBlit::ClipRect clip = QuadBlit::GetCurrentClipRect();
                if (QuadBlit::IsClipEnabled() && clip.IsSet())
                {
                    area.left = std::max(area.left, clip.left);
                    area.top = std::max(area.top, clip.top);
                    area.right = std::min(area.right, clip.right);
                    area.bottom = std::min(area.bottom, clip.bottom);
                }
                const Deki::Rect reach = area;  // before the view's edges cut it
                area.left = std::max<int32_t>(area.left, 0);
                area.top = std::max<int32_t>(area.top, 0);
                area.right = std::min(area.right, ctx.width);
                area.bottom = std::min(area.bottom, ctx.height);
                if (area.Empty())
                {
                    area = Deki::Rect{};
                }

                // Where it writes the same whole pixels over anything (opaque,
                // 1:1, no alpha tint): what is drawn there before it is only
                // drawn over, and the frame's parts leave it out.
                g.drawIndex = drawIndex;
                Deki::Rect occluder{};
                Deki::Rect opaqueInside{};
                // Pictures, whose rect is found once, and masks that say
                // where they are solid (a filled shape): a mask or text that
                // does not, made again (a new revision), would be walked
                // every frame.
                if (tintA == 255 && drawScaleX == 1.0f && drawScaleY == 1.0f && wt.rotation == 0.0f &&
                    !useOrderedDither && !area.Empty() && ctx.buffer == m_FrameBuffer &&
                    (!QuadBlit::IsAlphaOnly(source) || source.alphaRowSpans))
                {
                    Deki::Rect inside;
                    int32_t blitL = 0, blitT = 0, blitR = 0, blitB = 0;
                    if (OpaqueInteriorOf(source, inside) &&
                        QuadBlit::BlitArea(source, intScreenX, intScreenY, 1.0f, 1.0f, 0.0f, pivotX, pivotY, blitL,
                                           blitT, blitR, blitB))
                    {
                        opaqueInside =
                            Deki::Rect{ blitL + inside.left - intScreenX, blitT + inside.top - intScreenY,
                                        blitL + inside.right - intScreenX, blitT + inside.bottom - intScreenY };
                        const Deki::Rect cover{
                            std::max(area.left, blitL + inside.left), std::max(area.top, blitT + inside.top),
                            std::min(area.right, blitL + inside.right), std::min(area.bottom, blitT + inside.bottom)
                        };
                        // A sliver saves less than it costs to cut around.
                        if (cover.right - cover.left >= 8 && cover.bottom - cover.top >= 4)
                        {
                            m_Occluders.push_back(Occluder{ cover, drawIndex });
                            occluder = cover;
                        }
                    }
                }

                // Everything that decides the pixels, field by field (no
                // padding bytes). A component that cannot say when its pixels
                // change in place gets a signature no other frame repeats.
                Fingerprint sig;
                if (sameShape)
                {
                    sig = kept->partial;
                }
                else
                {
                    uint32_t version = 0;
                    if (!(isPiece ? renderer->GetPieceVersion(item.piece, version)
                                  : renderer->GetContentVersion(version)))
                    {
                        version = ++m_AlwaysChanged;
                    }
                    sig.Add(source.pixels);
                    sig.Add(source.palette);
                    sig.Add(source.width);
                    sig.Add(source.height);
                    sig.Add(source.stride);
                    sig.Add(source.bytesPerPixel);
                    sig.Add(static_cast<uint32_t>(source.hasAlpha) | (static_cast<uint32_t>(source.isRGB565) << 1) |
                            (static_cast<uint32_t>(source.hasChromaKey) << 2) |
                            (static_cast<uint32_t>(source.flipH) << 3) | (static_cast<uint32_t>(source.flipV) << 4) |
                            (static_cast<uint32_t>(source.flipD) << 5) |
                            (static_cast<uint32_t>(useOrderedDither) << 6) |
                            (static_cast<uint32_t>(source.filter) << 8));
                    sig.Add(static_cast<uint32_t>(source.keyR) | (static_cast<uint32_t>(source.keyG) << 8) |
                            (static_cast<uint32_t>(source.keyB) << 16));
                    sig.Add(source.stretchWidth);
                    sig.Add(source.stretchHeight);
                    sig.Add(pivotX);
                    sig.Add(pivotY);
                    sig.Add(static_cast<uint32_t>(tintR) | (static_cast<uint32_t>(tintG) << 8) |
                            (static_cast<uint32_t>(tintB) << 16) | (static_cast<uint32_t>(tintA) << 24));
                    sig.Add(drawScaleX);
                    sig.Add(drawScaleY);
                    sig.Add(wt.rotation);
                    sig.Add(version);
                    // Kept for the next measure, with the content and its area.
                    ReuseEntry* e = keyed ? ReuseFor(*record, false) : nullptr;
                    if (e && e->valid && g.areaKnown && g.contentKnown)
                    {
                        e->contentKnown = true;
                        e->scaleX = wt.scaleX;
                        e->scaleY = wt.scaleY;
                        e->rotation = wt.rotation;
                        if (g.contentAt != static_cast<int32_t>(record->reuseSlot))
                        {
                            m_ReuseContent[record->reuseSlot - 1] = ContentOf(g);
                        }
                        e->partial = sig;
                        e->relEmpty = g.areaRight <= g.areaLeft || g.areaBottom <= g.areaTop;
                        e->relLeft = g.areaLeft - intScreenX;
                        e->relTop = g.areaTop - intScreenY;
                        e->relRight = g.areaRight - intScreenX;
                        e->relBottom = g.areaBottom - intScreenY;
                    }
                }
                // Drawn sampled last frame, and smooth from now on: other pixels
                if (m_SmoothWaited && QuadBlit::SmoothCopyWaits(source.pixels))
                {
                    sig.Add(++m_AlwaysChanged);
                }
                // Not its place in the draw order: one object switched on or off
                // moves every object after it one place. NoteDraw checks the
                // order apart.
                const uint64_t content = sig.Value();
                Fingerprint onScreen = sig;
                sig.Add(intScreenX - m_ScrollOriginX);  // where it is in the world, as the frame scrolls
                sig.Add(intScreenY - m_ScrollOriginY);
                onScreen.Add(intScreenX);  // where it is on screen
                onScreen.Add(intScreenY);

                // Scrolling, a renderer drawn the same at the same place on
                // screen keeps the pixels of its opaque interior (drawn 1:1).
                // Looked up once: the records live in a hash table, and on a
                // board that is a slow read for every renderer every frame.
                Deki::Rect pin{};
                if ((m_ScrollX != 0 || m_ScrollY != 0) && drawScaleX == 1.0f && drawScaleY == 1.0f &&
                    wt.rotation == 0.0f && tintA == 255)
                {
                    Deki::Rect inside;
                    int32_t blitL = 0, blitT = 0, blitR = 0, blitB = 0;
                    if (record->seen != 0 && record->screenSignature == onScreen.Value() &&
                        OpaqueInteriorOf(source, inside) &&
                        QuadBlit::BlitArea(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation, pivotX,
                                           pivotY, blitL, blitT, blitR, blitB))
                    {
                        pin = Deki::Rect{ std::max(area.left, blitL + inside.left),
                                          std::max(area.top, blitT + inside.top),
                                          std::min(area.right, blitL + inside.right),
                                          std::min(area.bottom, blitT + inside.bottom) };
                        if (pin.Empty())
                        {
                            pin = Deki::Rect{};
                        }
                    }
                }
                Placed placed;
                placed.content = content;
                placed.x = intScreenX;
                placed.y = intScreenY;
                placed.cover = occluder;
                // One colour looks the same wherever it is moved to: a list on
                // it moves as one block. A shape's inside is its tint; a
                // picture is read, once, when it is as large as a block.
                if (m_Movable && tintA == 255 && drawScaleX == 1.0f && drawScaleY == 1.0f && wt.rotation == 0.0f &&
                    !useOrderedDither &&
                    AreaOf(area) * kMoveAtLeastPart >= static_cast<int64_t>(ctx.width) * ctx.height)
                {
                    if (QuadBlit::IsAlphaOnly(source))
                    {
                        placed.plain = !occluder.Empty();
                    }
                    else if (!source.hasAlpha && !source.hasChromaKey && PlainPicture(source))
                    {
                        placed.plain = true;
                        placed.cover = area;
                    }
                }
                placed.inFrame = ctx.buffer == m_FrameBuffer;
                NoteDraw(renderer, sig.Value(), area, reach, onScreen.Value(), pin, drawIndex, record, &placed);
                // Kept for MeasureStill: the content and its area are kept,
                // and nothing of this measure depended on the scroll.
                if (keyed && record->reuseSlot != 0 && m_ScrollX == 0 && m_ScrollY == 0 && g.contentKnown &&
                    g.contentAt == static_cast<int32_t>(record->reuseSlot) && g.areaKnown && !g.areaRough)
                {
                    ReuseEntry& e = m_Reuse[record->reuseSlot - 1];
                    if (e.valid && e.contentKnown)
                    {
                        e.still = true;
                        e.stillClipOn = clipOnAtStart;
                        e.stillClip = clipAtStart;
                        e.stillCovers = coversAsked;
                        e.stillOccludes = !occluder.Empty();
                        e.stillPlain = placed.plain;
                        e.stillCover = placed.cover;
                        e.stillMoves = wt.rotation == 0.0f && !snapOff && !g.areaRough && !area.Empty() &&
                                       !placed.plain && placed.inFrame &&
                                       AreaOf(area) * kMoveAtLeastPart < static_cast<int64_t>(ctx.width) * ctx.height;
                        e.stillInside = opaqueInside;
                        e.stillX = g.screenX;
                        e.stillY = g.screenY;
                        e.stillOriginX = m_ScrollOriginX;
                        e.stillOriginY = m_ScrollOriginY;
                        e.stillArea = area;
                        e.stillReach = reach;
                        e.stillAreaLeft = g.areaLeft;
                        e.stillAreaTop = g.areaTop;
                        e.stillAreaRight = g.areaRight;
                        e.stillAreaBottom = g.areaBottom;
                        e.stillSignature = sig.Value();
                        e.stillScreenSignature = onScreen.Value();
                    }
                }
                if (renderer->ignoreClip)
                {
                    QuadBlit::SetClipEnabled(wasClipEnabled);
                }
                return;
            }

            // The frame's first draw: when it covers what is drawn opaquely,
            // the clear would only be drawn over. (A draw into the layer
            // leaves the frame as it is.)
            if (QuadBlit::PendingClear() && ctx.buffer != m_Layer.Data())
            {
                const Deki::Rect cover = ctx.redraw.Empty() ? Deki::Rect{ 0, 0, ctx.width, ctx.height } : ctx.redraw;
                if (ctx.buffer == m_FrameBuffer &&
                    QuadBlit::CoversRect(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation, pivotX,
                                         pivotY, tintA, cover.left, cover.top, cover.right, cover.bottom))
                {
                    QuadBlit::DropPendingClear();
                }
                else
                {
                    RunClear();
                }
            }

            const uint64_t blitStart = profiling ? RenderProfiler::Now() : 0;
            int32_t blitLeft = 0, blitTop = 0, blitRight = 0, blitBottom = 0;
            const bool unscaled =
                !m_SinkFrame && drawScaleX == 1.0f && drawScaleY == 1.0f && wt.rotation == 0.0f &&
                QuadBlit::BlitArea(source, intScreenX, intScreenY, drawScaleX, drawScaleY, wt.rotation, pivotX, pivotY,
                                   blitLeft, blitTop, blitRight, blitBottom);
            auto blit = [&]()
            {
                if (!unscaled ||
                    !BlitUnscaled(source, ctx, blitLeft, blitTop, tintR, tintG, tintB, tintA, useOrderedDither))
                {
                    QuadBlit::Blit(source, ctx.buffer, ctx.width, ctx.height, ctx.format, intScreenX, intScreenY,
                                   drawScaleX, drawScaleY, wt.rotation, pivotX, pivotY, tintR, tintG, tintB, tintA,
                                   useOrderedDither);
                }
            };
            if (geo && UncoveredPieces(*geo, ctx))
            {
                // Only what a later draw does not cover, each piece within
                // the target limit as it was.
                const QuadBlit::ClipRect limit = QuadBlit::GetTargetLimit();
                for (const Deki::Rect& r : m_OccPieces)
                {
                    const QuadBlit::ClipRect piece{ std::max(r.left, limit.left), std::max(r.top, limit.top),
                                                    std::min(r.right, limit.right), std::min(r.bottom, limit.bottom) };
                    if (piece.left < piece.right && piece.top < piece.bottom)
                    {
                        QuadBlit::SetTargetLimit(piece.left, piece.top, piece.right, piece.bottom);
                        blit();
                    }
                }
                if (limit.IsSet())
                {
                    QuadBlit::SetTargetLimit(limit.left, limit.top, limit.right, limit.bottom);
                }
                else
                {
                    QuadBlit::ClearTargetLimit();
                }
            }
            else
            {
                blit();
            }
            if (profiling)
            {
                const Deki::ComponentTypeInfo* info = renderer->GetTypeInfo();
                const uint64_t blitUs = RenderProfiler::Now() - blitStart;
                const uint64_t pixels = static_cast<uint64_t>(source.width) * static_cast<uint64_t>(source.height);
                RenderProfiler::AddBlit(renderer->GetType(), blitUs, pixels, info ? info->shortName : nullptr);
                RenderProfiler::AddObjectDraw(renderer, 0, blitUs, pixels);
            }

            if (renderer->ignoreClip)
            {
                QuadBlit::SetClipEnabled(wasClipEnabled);
            }

            // A component that composed its pixels this frame can hand the
            // buffer over instead of keeping one; freeing it is then our job.
            //
            // Through Deki::Memory, not delete[]: the buffer came from the
            // engine's allocator (Deki::Buffer<T>::Release(), or Allocate),
            // and delete[] would misread its header. Every component in the
            // tree keeps its own buffer, so only third-party ones reach this.
            if (source.ownsPixels && source.pixels)
            {
                Deki::Memory::Free(const_cast<uint8_t*>(source.pixels));
            }
        }
    }
}

void Standard2DRenderer::PostExecuteBuiltins(const SortItem& item)
{
    // Pop the clip rect pushed in ExecuteBuiltins.
    if (item.clip)
    {
        QuadBlit::PopClipRect();
    }
}

// --- Sortable item collection ---

std::vector<Standard2DRenderer::SortItem>& Standard2DRenderer::SortListForDepth(int depth)
{
    while (static_cast<size_t>(depth) >= m_SortScratch.size())
    {
        m_SortScratch.emplace_back();  // deque: existing lists keep their addresses
    }
    std::vector<SortItem>& list = m_SortScratch[depth];
    list.clear();  // keeps capacity, so no allocation once warmed up
    return list;
}

void Standard2DRenderer::SortItems(std::vector<SortItem>& items)
{
    // Lower order draws first; equal orders keep collection order.
    std::sort(items.begin(), items.end(), [](const SortItem& a, const SortItem& b)
              { return a.order != b.order ? a.order < b.order : a.seq < b.seq; });
}

void Standard2DRenderer::CollectSortableItems(Deki::Object* obj, std::vector<SortItem>& items)
{
    // Every object that reaches the sort is active and was reached through
    // active parents (the walk starts at the scene roots), so RenderObject
    // need not check again.
    if (!obj || !obj->IsActive())
    {
        return;
    }

    const Renderables r = ResolveRenderables(obj);

    // Built-in components first: a renderer, then any other sortable
    // (Deki2D::ClipComponent, Deki2D::SortingGroupComponent, ...).
    if (r.renderer)
    {
        const uint32_t pieces = r.renderer->GetPieceCount();
        if (pieces == 0)
        {
            items.push_back({ obj, r.renderer, r.clip, r.renderer->sortingOrder, static_cast<uint32_t>(items.size()) });
            return;
        }
        // Each piece sorted on its own, as a child object would be.
        for (uint32_t i = 0; i < pieces; i++)
        {
            float x = 0.0f, y = 0.0f;
            int32_t order = 0;
            r.renderer->GetPiecePlace(i, x, y, order);
            items.push_back({ obj, r.renderer, r.clip, order, static_cast<uint32_t>(items.size()), i });
        }
        return;
    }
    if (r.sortable)
    {
        items.push_back({ obj, nullptr, r.clip, r.sortable->GetSortingOrder(), static_cast<uint32_t>(items.size()) });
        return;
    }

    // Then the custom sorting callbacks.
    int32_t order;
    for (SortingCallback cb : m_SortingCallbacks)
    {
        if (cb(obj, order))
        {
            items.push_back({ obj, nullptr, r.clip, order, static_cast<uint32_t>(items.size()) });
            return;
        }
    }

    // Nothing claimed it: a transparent container, so its children are
    // sorted at this level.
    for (auto* child : obj->GetChildren())
    {
        CollectSortableItems(child, items);
    }
}

// --- Main render loop ---

namespace
{
DrawView s_CurrentDrawView;
float s_LastDrawnPixelsPerMeter = 0.0f;
}

static bool HasFullColour(Deki::ColorFormat format)
{
    return format == Deki::ColorFormat::RGB888 || format == Deki::ColorFormat::ARGB8888;
}

const DrawView& CurrentDrawView()
{
    return s_CurrentDrawView;
}

void SetCurrentDrawView(const DrawView& view)
{
    s_CurrentDrawView = view;
    if (view.pixelsPerMeter > 0.0f)
    {
        s_LastDrawnPixelsPerMeter = view.pixelsPerMeter;
    }
}

float LastDrawnPixelsPerMeter()
{
    return s_LastDrawnPixelsPerMeter;
}

const Standard2DRenderer::PlanEntry* Standard2DRenderer::FirstDrawn(uint32_t from, uint32_t count) const
{
    // An object, then its children, then the next.
    for (uint32_t i = from; i < from + count && i < m_Plan.size(); ++i)
    {
        const PlanEntry& entry = m_Plan[i];
        const BuiltinGeometry& g = entry.geo;
        // A renderer with nothing of its own (a mesh, a tilemap: a pass draws
        // it) says so in its content.
        const bool nothing = !entry.item.renderer ||
                             (g.areaKnown && !g.areaRough && g.areaRight <= g.areaLeft) ||
                             (g.contentKnown && !ContentOf(g).hasContent);
        if (!nothing || entry.execPasses != 0)
        {
            return nothing ? &entry : nullptr;
        }
        if (entry.childCount > 0)
        {
            return FirstDrawn(entry.firstChild, entry.childCount);
        }
    }
    return nullptr;
}

const RenderPass* Standard2DRenderer::FirstToDraw() const
{
    if (m_Lighting.On() || m_SinkFrame || m_ExecPasses.size() > 32)
    {
        return nullptr;
    }
    const PlanEntry* const entry = FirstDrawn(0, m_PlanRoots);
    const RenderPass* first = nullptr;
    for (size_t i = 0; entry && !first && i < m_ExecPasses.size(); ++i)
    {
        first = entry->execPasses & (1u << i) ? m_ExecPasses[i] : nullptr;
    }
    // Another pass's hook before an object may draw as well.
    for (const RenderPass* pass : m_PrePasses)
    {
        first = pass == first ? first : nullptr;
    }
    return first;
}

void Standard2DRenderer::Render(Deki::Scene* scene, const RenderContext& ctx)
{
    DEKI_PROFILE_SCOPE_C("rendering", "Standard2DRenderer::Render");
    QuadBlit::SetPendingClear(ctx.buffer, ctx.clear && ctx.clear->run ? ctx.clear : nullptr);
    if (!scene || !ctx.camera || !ctx.buffer)
    {
        RunClear();
        return;
    }

    QuadBlit::ClearClipStack();
    m_FrameBuffer = ctx.buffer;
    m_SinkFrame = QuadBlit::SinkTarget() == ctx.buffer;
    // Pictures loaded again are new pictures, and another scene draws
    // others: the runs of the old ones go.
    const Deki::AssetManager* assets = Deki::AssetManager::Get();
    const uint64_t epoch = assets ? assets->GetEpoch() : 0;
    const uint32_t sceneSerial = Deki::Engine::GetInstance().GetSceneSystem().GetRootSceneSerial();
    if (epoch != m_PackedEpoch || sceneSerial != m_PackedScene)
    {
        m_PackedEpoch = epoch;
        m_PackedScene = sceneSerial;
        m_Packed.Clear();
    }
    // Drawing only part of the buffer (FindChanges): nothing writes outside it.
    if (!ctx.redraw.Empty())
    {
        QuadBlit::SetTargetLimit(ctx.redraw.left, ctx.redraw.top, ctx.redraw.right, ctx.redraw.bottom);
    }

    // A package that loaded (or reloaded) since the last frame may have
    // registered adapters for types already classified: start over.
    const uint32_t adapterVersion = Deki::ComponentInterfaceAdapters::Version();
    if (adapterVersion != m_TraitsVersion)
    {
        m_TypeTraits.clear();
        m_TraitsVersion = adapterVersion;
    }
    RebuildHookLists();

    // The frame's own context. Passes can swap frameCtx.buffer in BeginFrame
    // to set the render target for the whole frame; every RenderObject below
    // uses frameCtx, not the original ctx.
    //
    // The clear waits for the frame's first draw, which may cover it. A pass
    // that may write anywhere has it made before its hooks run; an Execute
    // pass only for an object it wants.
    RenderContext frameCtx = ctx;
    frameCtx.clear = nullptr;
    frameCtx.next = nullptr;
    RunClearFor(m_BeginPasses);
    for (RenderPass* pass : m_BeginPasses)
    {
        pass->BeginFrame(frameCtx);
        AfterHook(pass);
    }

    // Capture the camera once for the frame, against the target the passes
    // settled on. Everything below maps world to screen through this. A strip
    // captures it for the whole view, then moves it to the strip's pixels.
    const int32_t viewWidth = frameCtx.viewWidth > 0 ? frameCtx.viewWidth : frameCtx.width;
    const int32_t viewHeight = frameCtx.viewHeight > 0 ? frameCtx.viewHeight : frameCtx.height;
    frameCtx.cam = frameCtx.camera->CaptureFrameCamera(viewWidth, viewHeight);
    m_Lighting.Build(scene, frameCtx.cam, viewWidth, viewHeight, frameCtx.camera->litUpToSortOrder);
    m_Lit = false;
    m_LitInto = LitInto::Nothing;
    if (!m_Lighting.On())
    {
        m_Layer.Reset();  // a scene without lights keeps none of it
    }
    frameCtx.cam.halfW -= static_cast<float>(frameCtx.viewLeft);
    frameCtx.cam.halfH -= static_cast<float>(frameCtx.viewTop);
    SetCurrentDrawView({ frameCtx.cam.ppm, viewWidth, viewHeight, HasFullColour(ctx.format) });

    // The strip after this one, for the pass that may begin it.
    NextStrip next;
    auto giveNext = [this, &ctx, &frameCtx, &next]()
    {
        if (!ctx.next)
        {
            return;
        }
        next = *ctx.next;
        next.pass = FirstToDraw();
        frameCtx.next = next.pass ? &next : nullptr;
    };

    m_SortDepth = 0;
    if (ctx.contentFrame != 0 && ctx.contentFrame == m_PlanFrame)
    {
        // A later strip of the frame: the order and geometry are recorded.
        m_PlanMode = PlanMode::Replaying;
        giveNext();
        if (m_PlanAreas.size() != m_Plan.size())
        {
            FindPlanAreas();
        }
        // What later draws cover in this part (a light, a sink or a capture
        // draws each object as it is: none).
        m_PartOccluders.clear();
        if (!m_Occluders.empty() && !m_Lighting.On() && !m_SinkFrame && !FrameDebug::Capturing() &&
            frameCtx.buffer == m_FrameBuffer)
        {
            const Deki::Rect local =
                frameCtx.redraw.Empty() ? Deki::Rect{ 0, 0, frameCtx.width, frameCtx.height } : frameCtx.redraw;
            m_PartRect = Deki::Rect{ local.left + frameCtx.viewLeft, local.top + frameCtx.viewTop,
                                     local.right + frameCtx.viewLeft, local.bottom + frameCtx.viewTop };
            for (const Occluder& o : m_Occluders)
            {
                const Deki::Rect cut{ std::max(o.rect.left, m_PartRect.left), std::max(o.rect.top, m_PartRect.top),
                                      std::min(o.rect.right, m_PartRect.right),
                                      std::min(o.rect.bottom, m_PartRect.bottom) };
                if (cut.left < cut.right && cut.top < cut.bottom)
                {
                    m_PartOccluders.push_back(Occluder{ cut, o.drawIndex });
                }
            }
        }
        // An object that draws nothing in this part is passed over from the
        // short list, unless a light is still to come: that is cast before
        // the first object above it, drawn here or not.
        const bool passOver = m_Lit || !m_Lighting.On();
        for (uint32_t i = 0; i < m_PlanRoots; i++)
        {
            if (passOver && OutsidePart(m_PlanAreas[i], frameCtx))
            {
                continue;
            }
            RenderObject(m_Plan[i].item, LightBefore(&m_Plan[i].item, frameCtx), static_cast<int32_t>(i));
        }
    }
    else
    {
        // Collect and sort the root objects.
        std::vector<SortItem>& sortableItems = SortListForDepth(0);

        for (Deki::Object* obj : scene->GetObjects())
        {
            CollectSortableItems(obj, sortableItems);
        }

        // And the persistent objects.
        const auto& persistentObjects = Deki::Engine::GetInstance().GetSceneSystem().GetPersistentObjects();
        for (Deki::Object* obj : persistentObjects)
        {
            CollectSortableItems(obj, sortableItems);
        }

        SortItems(sortableItems);

        // The first strip of a frame records it for the others: the roots
        // first, each object's children after it as they are reached.
        m_PlanMode = ctx.contentFrame != 0 ? PlanMode::Recording : PlanMode::Off;
        // measured for another walk
        m_Occluders.clear();
        m_PartOccluders.clear();
        m_Plan.clear();
        m_PlanAreas.clear();
        m_PlanContent.clear();
        m_PlanRoots = 0;
        m_PlanFrame = 0;
        m_PlanCovers = false;
        if (m_PlanMode == PlanMode::Recording)
        {
            for (const SortItem& item : sortableItems)
            {
                PlanEntry entry;
                entry.item = item;
                m_Plan.push_back(entry);
            }
            m_PlanRoots = static_cast<uint32_t>(sortableItems.size());
        }

        // Render in sorted order. An index loop is safe: RenderObject recurses,
        // but deeper levels use their own scratch lists, so this one stays put.
        for (size_t i = 0; i < sortableItems.size(); i++)
        {
            RenderObject(sortableItems[i], LightBefore(&sortableItems[i], frameCtx),
                         m_PlanMode == PlanMode::Recording ? static_cast<int32_t>(i) : -1);
        }

        if (m_PlanMode == PlanMode::Recording)
        {
            m_PlanFrame = ctx.contentFrame;
        }
    }
    m_PlanMode = PlanMode::Off;

    // The light, if nothing above it came: over what was drawn under it.
    // With nothing drawn, the clear colour is all there is.
    LightBefore(nullptr, frameCtx);
    RunClear();
    if (FrameDebug::Capturing())
    {
        DebugStep(frameCtx, "Lights", nullptr, {});
    }

    // Post-frame composites (e.g. screen-space overlays).
    // In the frame's first strip the plan is whole only now.
    giveNext();
    for (auto it = m_EndPasses.rbegin(); it != m_EndPasses.rend(); ++it)
    {
        (*it)->EndFrame(frameCtx);
        AfterHook(*it);
        if (FrameDebug::Capturing())
        {
            DebugStep(frameCtx, (*it)->Name(), nullptr, {});
        }
    }
    SetCurrentDrawView({});

    QuadBlit::ClearTargetLimit();
    m_SinkFrame = false;
}

namespace
{
// What of `r` shows beside the opaque `o` drawn over it, where that is still
// one rect: nothing when `o` covers it, less a side `o` covers from edge to
// edge, and all of it otherwise (cut any other way it would be several).
void LeaveShowing(Deki::Rect& r, const Deki::Rect& o)
{
    if (o.right <= r.left || o.left >= r.right || o.bottom <= r.top || o.top >= r.bottom)
    {
        return;
    }
    const bool tall = o.top <= r.top && o.bottom >= r.bottom;
    const bool wide = o.left <= r.left && o.right >= r.right;
    if (tall && wide)
    {
        r = Deki::Rect{};
    }
    else if (tall)
    {
        if (o.left <= r.left)
        {
            r.left = o.right;
        }
        else if (o.right >= r.right)
        {
            r.right = o.left;
        }
    }
    else if (wide)
    {
        if (o.top <= r.top)
        {
            r.top = o.bottom;
        }
        else if (o.bottom >= r.bottom)
        {
            r.bottom = o.top;
        }
    }
}

// `r` moved by (dx, dy), within `within`.
Deki::Rect MovedInto(const Deki::Rect& r, int32_t dx, int32_t dy, const Deki::Rect& within)
{
    const Deki::Rect cut{ std::max(r.left + dx, within.left), std::max(r.top + dy, within.top),
                          std::min(r.right + dx, within.right), std::min(r.bottom + dy, within.bottom) };
    return cut.left < cut.right && cut.top < cut.bottom ? cut : Deki::Rect{};
}

// `a` less `b`, as up to four rects added to `out`.
void SubtractRect(const Deki::Rect& a, const Deki::Rect& b, std::vector<Deki::Rect>& out)
{
    if (a.Empty())
    {
        return;
    }
    if (b.Empty() || b.right <= a.left || b.left >= a.right || b.bottom <= a.top || b.top >= a.bottom)
    {
        out.push_back(a);
        return;
    }
    const int32_t top = std::max(a.top, b.top), bottom = std::min(a.bottom, b.bottom);
    if (a.top < top)
    {
        out.push_back(Deki::Rect{ a.left, a.top, a.right, top });
    }
    if (bottom < a.bottom)
    {
        out.push_back(Deki::Rect{ a.left, bottom, a.right, a.bottom });
    }
    if (a.left < b.left)
    {
        out.push_back(Deki::Rect{ a.left, top, b.left, bottom });
    }
    if (b.right < a.right)
    {
        out.push_back(Deki::Rect{ b.right, top, a.right, bottom });
    }
}
}  // namespace

bool Standard2DRenderer::FindChanges(Deki::Scene* scene, const RenderContext& ctx, DirtyRegion& changed)
{
    // The frames it is asked about are drawn by replaying its walk, which
    // needs a frame id; and a pass with hooks other than Execute may draw
    // anywhere, into anything, unless it says it does not.
    if (!scene || !ctx.camera || ctx.contentFrame == 0)
    {
        ForgetRecords();
        return false;
    }
    const uint32_t adapterVersion = Deki::ComponentInterfaceAdapters::Version();
    if (adapterVersion != m_TraitsVersion)
    {
        m_TypeTraits.clear();
        m_TraitsVersion = adapterVersion;
    }
    RebuildHookLists();
    for (const RenderPass* pass : m_Passes)
    {
        if (!pass->DrawsParts())
        {
            ForgetRecords();
            return false;
        }
    }

    // The whole view, whatever part of it ctx describes.
    const int32_t viewWidth = ctx.viewWidth > 0 ? ctx.viewWidth : ctx.width;
    const int32_t viewHeight = ctx.viewHeight > 0 ? ctx.viewHeight : ctx.height;
    RenderContext frameCtx = ctx;
    frameCtx.width = viewWidth;
    frameCtx.height = viewHeight;
    frameCtx.viewTop = 0;
    frameCtx.viewLeft = 0;
    frameCtx.viewWidth = viewWidth;
    frameCtx.viewHeight = viewHeight;
    frameCtx.clear = nullptr;
    frameCtx.redraw = Deki::Rect{};
    frameCtx.cam = frameCtx.camera->CaptureFrameCamera(viewWidth, viewHeight);
    SetCurrentDrawView({ frameCtx.cam.ppm, viewWidth, viewHeight, HasFullColour(ctx.format) });

    // Another camera, view or scene moves everything: nothing compares.
    changed.Reset(viewWidth, viewHeight);
    m_SmoothWaited = QuadBlit::SmoothCopyWaited();
    const uint32_t sceneSerial = Deki::Engine::GetInstance().GetSceneSystem().GetRootSceneSerial();
    const FrameCamera& cam = frameCtx.cam;
    const FrameCamera& was = m_RecordCam;
    m_ScrollX = 0;
    m_ScrollY = 0;
    const bool sameView = m_HaveRecords && viewWidth == m_RecordViewWidth && viewHeight == m_RecordViewHeight &&
                          sceneSerial == m_RecordScene && cam.ppm == was.ppm && cam.halfW == was.halfW &&
                          cam.halfH == was.halfH && cam.snapStep == was.snapStep && cam.noSnap == was.noSnap;
    const bool moved = cam.camX != was.camX || cam.camY != was.camY;
    bool scroll = false;
    if (sameView && moved && ctx.scrollable)
    {
        // A camera that moved by whole pixels, and sits on whole pixels,
        // moves every pixel of the view by the same whole amount (Y flipped).
        const float fx = (was.camX - cam.camX) * cam.ppm;
        const float fy = (cam.camY - was.camY) * cam.ppm;
        auto whole = [](float v) { return std::fabs(v - std::round(v)) < 1.0e-3f; };
        const int32_t dx = static_cast<int32_t>(std::lround(fx));
        const int32_t dy = static_cast<int32_t>(std::lround(fy));
        scroll = whole(fx) && whole(fy) && whole(cam.camX * cam.ppm) && whole(cam.camY * cam.ppm) && whole(cam.halfW) &&
                 whole(cam.halfH) && std::abs(dx) < viewWidth / 2 && std::abs(dy) < viewHeight / 2;
        // Every pass that reports its own changes must follow a scroll.
        for (RenderPass* pass : m_ExecPasses)
        {
            if (pass->ReportsChanges() && !pass->FollowsScroll())
            {
                scroll = false;
            }
        }
        if (scroll)
        {
            m_ScrollX = dx;
            m_ScrollY = dy;
        }
    }
    // What the last measure found may be reused only through the same view,
    // and with every asset as it was then (a reload moves the epoch).
    {
        const Deki::AssetManager* assets = Deki::AssetManager::Get();
        const uint64_t epoch = assets ? assets->GetEpoch() : 0;
        m_ReuseOn = sameView && epoch == m_ReuseEpoch;
        m_ReuseEpoch = epoch;
    }
    // Blocks that only moved are looked for through a camera that stayed,
    // with no pass drawing in between (it may draw anywhere, over anything).
    m_Moves.clear();
    m_MoveRects.clear();
    m_MoveNotes.clear();
    m_AddsOnly = false;
    m_UnknownPlace = false;
    m_Noted.clear();
    m_Movable = ctx.movable;
    m_MoveAsked = ctx.movable && sameView && !moved && m_ExecPasses.empty() && !FrameDebug::Capturing();
    if (!sameView || (moved && !scroll))
    {
        m_Records.clear();
        ForgetReuse();
        m_LastOccluders.clear();
        m_ScrollOriginX = 0;
        m_ScrollOriginY = 0;
        changed.SetFull();
    }
    else if (scroll)
    {
        // What each renderer drew moves with the frame; one that does not land
        // there again compares as changed, as usual.
        for (auto& entry : m_Records)
        {
            for (Deki::Rect* r : { &entry.second.area, &entry.second.reach })
            {
                if (!r->Empty())
                {
                    r->left += m_ScrollX;
                    r->right += m_ScrollX;
                    r->top += m_ScrollY;
                    r->bottom += m_ScrollY;
                }
            }
        }
        m_ScrollOriginX += m_ScrollX;
        m_ScrollOriginY += m_ScrollY;
        frameCtx.scrollX = m_ScrollX;
        frameCtx.scrollY = m_ScrollY;
        // What the move uncovers.
        if (m_ScrollX > 0)
        {
            changed.Add(Deki::Rect{ 0, 0, m_ScrollX, viewHeight });
        }
        else if (m_ScrollX < 0)
        {
            changed.Add(Deki::Rect{ viewWidth + m_ScrollX, 0, viewWidth, viewHeight });
        }
        if (m_ScrollY > 0)
        {
            changed.Add(Deki::Rect{ 0, 0, viewWidth, m_ScrollY });
        }
        else if (m_ScrollY < 0)
        {
            changed.Add(Deki::Rect{ 0, viewHeight + m_ScrollY, viewWidth, viewHeight });
        }
    }

    QuadBlit::ClearClipStack();
    QuadBlit::SetPendingClear(nullptr, nullptr);
    m_FrameBuffer = ctx.buffer;
    m_Changes = &changed;
    m_DrawIndex = 0;
    m_OrderHigh = 0;
    m_OrderAny = false;
    m_Pins.clear();
    m_PinRects.clear();
    m_StillChanges.clear();
    if (++m_RecordCall == 0)
    {
        m_RecordCall = 1;  // 0 marks a record never seen
    }

    // The walk Render() makes, recorded as for a frame's first strip, but
    // measuring instead of drawing. Render() calls with this frame id replay it.
    m_SortDepth = 0;
    std::vector<SortItem>& roots = SortListForDepth(0);
    for (Deki::Object* obj : scene->GetObjects())
    {
        CollectSortableItems(obj, roots);
    }
    for (Deki::Object* obj : Deki::Engine::GetInstance().GetSceneSystem().GetPersistentObjects())
    {
        CollectSortableItems(obj, roots);
    }
    SortItems(roots);
    m_PlanMode = PlanMode::Measuring;
    m_Plan.clear();
    m_PlanAreas.clear();
    m_PlanContent.clear();
    m_PlanCovers = false;
    m_Occluders.clear();
    for (const SortItem& item : roots)
    {
        PlanEntry entry;
        entry.item = item;
        m_Plan.push_back(entry);
    }
    m_PlanRoots = static_cast<uint32_t>(roots.size());
    for (size_t i = 0; i < roots.size(); i++)
    {
        RenderObject(roots[i], frameCtx, static_cast<int32_t>(i));
    }
    m_PlanMode = PlanMode::Off;
    m_PlanFrame = ctx.contentFrame;

    for (RenderPass* pass : m_ExecPasses)
    {
        if (pass->ReportsChanges())
        {
            pass->FinishChanges(frameCtx, changed);
        }
    }

    // What stays on screen moved with the frame, but for the pins.
    // Two lists kept from frame to frame, so nothing is allocated; a pin
    // that misses the rect leaves its pieces as they are.
    for (const Deki::Rect& r : m_StillChanges)
    {
        m_StillPieces.clear();
        m_StillPieces.push_back(r);
        for (const Deki::Rect& pin : m_PinRects)
        {
            if (pin.Empty() || pin.right <= r.left || pin.left >= r.right || pin.bottom <= r.top || pin.top >= r.bottom)
            {
                continue;
            }
            m_StillNext.clear();
            for (const Deki::Rect& piece : m_StillPieces)
            {
                SubtractRect(piece, pin, m_StillNext);
            }
            m_StillPieces.swap(m_StillNext);
            if (m_StillPieces.empty())
            {
                break;
            }
        }
        for (const Deki::Rect& piece : m_StillPieces)
        {
            changed.Add(piece);
        }
    }
    m_StillChanges.clear();

    if (m_MoveAsked)
    {
        ResolveMoves(viewWidth, viewHeight, frameCtx.camera->clearEveryFrame);
        FindAdded(static_cast<int64_t>(viewWidth) * viewHeight);
    }

    // Renderers not met this time (destroyed, inactive) leave their pixels.
    for (auto it = m_Records.begin(); it != m_Records.end();)
    {
        if (it->second.seen != m_RecordCall)
        {
            const DrawRecord& gone = it->second;
            Note(gone.area, gone.drawIndex, true);
            if (m_AddsOnly && !gone.area.Empty())
            {
                m_NotOverLast.push_back(gone.area);
            }
            // Drawn over a block last frame: the move takes its pixels along.
            AddTaken(gone.area, gone.drawIndex);
            if (it->second.reuseSlot != 0)
            {
                m_Reuse[it->second.reuseSlot - 1].valid = false;
                m_ReuseFree.push_back(it->second.reuseSlot);
            }
            it = m_Records.erase(it);
        }
        else
        {
            ++it;
        }
    }

    // Where the light changed. Render() works it out again for the frame.
    m_Lighting.Build(scene, cam, viewWidth, viewHeight, frameCtx.camera->litUpToSortOrder);
    m_Lighting.AddChanges(m_LightingRecord, changed);
    if ((m_ScrollX != 0 || m_ScrollY != 0) && m_Lighting.On())
    {
        // Lights are compared on screen: with any on, a moved camera relights
        // the whole frame.
        changed.SetFull();
        m_ScrollX = 0;
        m_ScrollY = 0;
        m_PinRects.clear();
    }
    // What the walk noted, less what does not show. Occluders are what lies
    // on top only with no light cast over the frame and no pass drawing; and
    // a frame that scrolls has last frame's somewhere else.
    const bool occludersHold = m_ExecPasses.empty() && !m_Lighting.On() && !FrameDebug::Capturing();
    // A light is worked out on screen: the blocks are drawn as any other
    // change.
    if (m_Lighting.On())
    {
        DropMoves();
        m_AddsOnly = false;
    }
    for (const MovedPart& block : m_Moves)
    {
        m_MoveRects.push_back(block.dest);
    }
    AddNoted(occludersHold && m_ScrollX == 0 && m_ScrollY == 0);
    if (occludersHold)
    {
        m_LastOccluders.assign(m_Occluders.begin(), m_Occluders.end());
    }
    else
    {
        m_LastOccluders.clear();
    }

    m_Changes = nullptr;
    m_HaveRecords = true;
    m_RecordCam = cam;
    m_RecordViewWidth = viewWidth;
    m_RecordViewHeight = viewHeight;
    m_RecordScene = sceneSerial;
    QuadBlit::ClearClipStack();
    SetCurrentDrawView({});
    return true;
}

void Standard2DRenderer::NoteDraw(const RendererComponent* renderer, uint64_t signature, const Deki::Rect& area,
                                  const Deki::Rect& reach, uint64_t screenSignature, const Deki::Rect& pin,
                                  uint32_t drawIndex, DrawRecord* known, const Placed* placed, const Deki::Rect& plain)
{
    DrawRecord& record = known ? *known : m_Records[RecordKey{ renderer, kNoPiece }];
    const bool met = record.seen != 0;
    const Deki::Rect& old = record.area;
    const uint32_t oldIndex = record.drawIndex;
    // Its order among the renderers drawn both frames. Of two that swap, the
    // one now later had the lower place last frame: it moved back, and is
    // drawn again whole. One switched on or off, or new, or gone, moves no
    // other: its own area is drawn again, and with it whatever lies over it.
    bool movedBack = false;
    if (met && !area.Empty() && record.drawIndex != kNoOrder)
    {
        movedBack = m_OrderAny && record.drawIndex < m_OrderHigh;
        m_OrderHigh = std::max(m_OrderHigh, record.drawIndex);
        m_OrderAny = true;
    }
    auto same = [](const Deki::Rect& a, const Deki::Rect& b)
    { return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom; };
    // While the frame scrolls, a renderer drawn the same, at the same place in
    // the world, is already where it belongs in the moved frame, though the
    // view's edges cut it differently: what the move uncovered of it lies in
    // the uncovered edge, drawn anyway.
    const bool scrolling = m_ScrollX != 0 || m_ScrollY != 0;
    const bool scrolledAlong = scrolling && signature != 0 && !reach.Empty() && same(record.reach, reach);
    // Drawn the same at the same place on screen while the frame moves: its
    // pixels moved with the frame, so both places are drawn again, except the
    // pins, which keep their pixels.
    const bool stillOnScreen = scrolling && met && !movedBack && signature != 0 && screenSignature != 0 &&
                               record.screenSignature == screenSignature;
    // Drawn over a pin met earlier: unless it too is the same on screen, its
    // pixels there are last frame's, where it was then.
    if (scrolling && met && !stillOnScreen)
    {
        const Deki::Rect was{ old.left - m_ScrollX, old.top - m_ScrollY, old.right - m_ScrollX,
                              old.bottom - m_ScrollY };
        for (const Pin& p : m_Pins)
        {
            for (const Deki::Rect& r : { was, area })
            {
                const Deki::Rect cut{ std::max(r.left, p.rect.left), std::max(r.top, p.rect.top),
                                      std::min(r.right, p.rect.right), std::min(r.bottom, p.rect.bottom) };
                if (!r.Empty() && !cut.Empty())
                {
                    RenderProfiler::AddObjectRedraw(renderer, RenderProfiler::Redraw::OverPin);
                    m_Changes->Add(cut);
                }
            }
        }
    }
    // Blocks that only moved (MovedPart). A draw found still is where its
    // record has it; one that draws nothing has no place.
    const bool asRecord = !placed && signature != 0;
    const uint64_t content = placed ? placed->content : (asRecord ? record.content : 0);
    const int32_t placeX = placed ? placed->x : record.screenX;
    const int32_t placeY = placed ? placed->y : record.screenY;
    const bool inFrame = placed ? placed->inFrame : (asRecord && record.inFrame);
    if (m_MoveAsked)
    {
        // What it changed is noted once every draw is known (ResolveMoves).
        MoveNote note;
        note.renderer = renderer;
        note.area = area;
        note.old = old;
        note.drawIndex = drawIndex;
        note.oldDrawIndex = oldIndex;
        note.met = met;
        note.changed = !met || movedBack || record.signature != signature || !same(old, area);
        note.alike = met && !movedBack && content != 0 && content == record.content && inFrame && record.inFrame &&
                     !area.Empty() && !old.Empty();
        note.dx = placeX - record.screenX;
        note.dy = placeY - record.screenY;
        note.cutAlike = same(Deki::Rect{ record.reach.left + note.dx, record.reach.top + note.dy,
                                         record.reach.right + note.dx, record.reach.bottom + note.dy },
                             reach);
        note.cover = placed ? placed->cover : plain;
        note.plain = placed ? placed->plain : !plain.Empty();
        m_MoveNotes.push_back(note);
    }
    else if (stillOnScreen)
    {
        if (!same(old, area) || record.signature != signature)
        {
            RenderProfiler::AddObjectRedraw(renderer, RenderProfiler::Redraw::StillOnScreen);
            // Both places in one: a scroll of a few pixels leaves them
            // overlapping all but a band, and one rect less the pins is
            // fewer pieces than two.
            if (old.Empty() || area.Empty())
            {
                m_StillChanges.push_back(old.Empty() ? area : old);
            }
            else
            {
                m_StillChanges.push_back(Deki::Rect{ std::min(old.left, area.left), std::min(old.top, area.top),
                                                     std::max(old.right, area.right),
                                                     std::max(old.bottom, area.bottom) });
            }
        }
        if (!pin.Empty())
        {
            m_Pins.push_back(Pin{ pin, drawIndex });
            m_PinRects.push_back(pin);
        }
    }
    else if (!met || movedBack || record.signature != signature || (!same(old, area) && !scrolledAlong))
    {
        RenderProfiler::AddObjectRedraw(renderer, met ? RenderProfiler::Redraw::Changed : RenderProfiler::Redraw::New);
        if (scrolling)
        {
            if (met)
            {
                m_Changes->Add(old);
            }
            m_Changes->Add(area);
        }
        else
        {
            if (met)
            {
                Note(old, oldIndex, true);
            }
            Note(area, drawIndex, false);
        }
    }
    if (!asRecord)
    {
        record.content = content;
        record.screenX = placeX;
        record.screenY = placeY;
        record.inFrame = inFrame;
    }
    record.signature = signature;
    record.area = area;
    record.reach = reach;
    record.seen = m_RecordCall;
    record.screenSignature = screenSignature;
    record.drawIndex = area.Empty() ? kNoOrder : drawIndex;
}

namespace
{
// A rect of a source's pixels as drawn with its flips.
Deki::Rect Flipped(const QuadBlit::Source& source, const Deki::Rect& r)
{
    Deki::Rect out = r;
    if (source.flipH)
    {
        out.left = source.width - r.right;
        out.right = source.width - r.left;
    }
    if (source.flipV)
    {
        out.top = source.height - r.bottom;
        out.bottom = source.height - r.top;
    }
    return out;
}
}  // namespace

bool Standard2DRenderer::MeasureStill(ReuseEntry& e, DrawRecord& record, BuiltinGeometry& g,
                                      const RendererComponent* renderer, bool clipOn, const QuadBlit::ClipRect& clip)
{
    // A frame taken apart measures everything whole; a lit frame decides on
    // its first draw; and a scroll moves what lies where. A profiled frame
    // is measured as any other, so its times are the game's own.
    if (!e.still || !e.valid || !e.contentKnown || m_ScrollX != 0 || m_ScrollY != 0 ||
        m_LitInto == LitInto::Layer || FrameDebug::Capturing())
    {
        return false;
    }
    if (e.scaleX != g.wt.scaleX || e.scaleY != g.wt.scaleY || e.rotation != g.wt.rotation || e.stillX != g.screenX ||
        e.stillY != g.screenY || e.stillOriginX != m_ScrollOriginX || e.stillOriginY != m_ScrollOriginY)
    {
        return false;
    }
    if (clipOn != e.stillClipOn ||
        (clipOn && (clip.left != e.stillClip.left || clip.top != e.stillClip.top || clip.right != e.stillClip.right ||
                    clip.bottom != e.stillClip.bottom)))
    {
        return false;
    }
    // Whether it covers the whole view is asked until a draw does.
    if (!m_PlanCovers)
    {
        if (e.stillCovers < 0)
        {
            return false;
        }
        m_PlanCovers = e.stillCovers == 1;
    }
    const uint32_t drawIndex = m_DrawIndex++;
    g.areaKnown = true;
    g.areaRough = false;
    g.areaLeft = e.stillAreaLeft;
    g.areaTop = e.stillAreaTop;
    g.areaRight = e.stillAreaRight;
    g.areaBottom = e.stillAreaBottom;
    g.contentKnown = true;
    g.contentAt = static_cast<int32_t>(record.reuseSlot);
    g.drawIndex = drawIndex;
    if (e.stillOccludes)
    {
        m_Occluders.push_back(Occluder{ e.stillCover, drawIndex });
    }
    NoteDraw(renderer, e.stillSignature, e.stillArea, e.stillReach, e.stillScreenSignature, Deki::Rect{}, drawIndex,
             &record, nullptr, e.stillPlain ? e.stillCover : Deki::Rect{});
    return true;
}

bool Standard2DRenderer::MeasureMoved(ReuseEntry& e, DrawRecord& record, BuiltinGeometry& g,
                                      const RendererComponent* renderer, const RenderContext& ctx, bool clipOn,
                                      const QuadBlit::ClipRect& clip)
{
    if (!e.still || !e.stillMoves || !e.valid || !e.contentKnown || e.relEmpty || m_ScrollX != 0 || m_ScrollY != 0 ||
        m_LitInto == LitInto::Layer || FrameDebug::Capturing() || ctx.buffer != m_FrameBuffer || ctx.viewLeft != 0 ||
        ctx.viewTop != 0)
    {
        return false;
    }
    if (e.scaleX != g.wt.scaleX || e.scaleY != g.wt.scaleY || e.rotation != g.wt.rotation || g.wt.rotation != 0.0f)
    {
        return false;
    }
    // The whole pixel it is drawn at, as a whole measure finds it.
    float screenX = g.screenX, screenY = g.screenY;
    const FrameCamera& cam = ctx.cam;
    if (!cam.Snaps())
    {
        return false;
    }
    if (cam.snapStep > 0)
    {
        screenX = cam.SnapX(screenX);
        screenY = cam.SnapY(screenY);
    }
    const int32_t x = static_cast<int32_t>(std::lround(screenX)), y = static_cast<int32_t>(std::lround(screenY));
    Deki::Rect reach{ x + e.relLeft, y + e.relTop, x + e.relRight, y + e.relBottom };
    g.areaLeft = reach.left;
    g.areaTop = reach.top;
    g.areaRight = reach.right;
    g.areaBottom = reach.bottom;
    if (clipOn && clip.IsSet() && !renderer->ignoreClip)
    {
        reach.left = std::max(reach.left, clip.left);
        reach.top = std::max(reach.top, clip.top);
        reach.right = std::min(reach.right, clip.right);
        reach.bottom = std::min(reach.bottom, clip.bottom);
    }
    const Deki::Rect area{ std::max<int32_t>(reach.left, 0), std::max<int32_t>(reach.top, 0),
                           std::min(reach.right, ctx.width), std::min(reach.bottom, ctx.height) };
    // Out of sight, or large enough for more to be asked of it.
    if (area.Empty() || AreaOf(area) * kMoveAtLeastPart >= static_cast<int64_t>(ctx.width) * ctx.height)
    {
        return false;
    }
    const uint32_t drawIndex = m_DrawIndex++;
    g.areaKnown = true;
    g.areaRough = false;
    g.contentKnown = true;
    g.contentAt = static_cast<int32_t>(record.reuseSlot);
    g.drawIndex = drawIndex;
    Deki::Rect cover{};
    if (!e.stillInside.Empty())
    {
        cover = Deki::Rect{ std::max(area.left, x + e.stillInside.left), std::max(area.top, y + e.stillInside.top),
                            std::min(area.right, x + e.stillInside.right),
                            std::min(area.bottom, y + e.stillInside.bottom) };
        if (cover.right - cover.left >= 8 && cover.bottom - cover.top >= 4)
        {
            m_Occluders.push_back(Occluder{ cover, drawIndex });
        }
        else
        {
            cover = Deki::Rect{};
        }
    }
    Fingerprint sig = e.partial;
    Placed placed;
    placed.content = sig.Value();
    placed.x = x;
    placed.y = y;
    placed.cover = cover;
    placed.inFrame = true;
    Fingerprint onScreen = sig;
    sig.Add(x - m_ScrollOriginX);
    sig.Add(y - m_ScrollOriginY);
    onScreen.Add(x);
    onScreen.Add(y);
    NoteDraw(renderer, sig.Value(), area, reach, onScreen.Value(), Deki::Rect{}, drawIndex, &record, &placed);
    e.stillClipOn = clipOn;
    e.stillClip = clip;
    // smaller than the view
    e.stillCovers = 0;
    e.stillOccludes = !cover.Empty();
    e.stillCover = cover;
    e.stillX = g.screenX;
    e.stillY = g.screenY;
    e.stillOriginX = m_ScrollOriginX;
    e.stillOriginY = m_ScrollOriginY;
    e.stillArea = area;
    e.stillReach = reach;
    e.stillAreaLeft = g.areaLeft;
    e.stillAreaTop = g.areaTop;
    e.stillAreaRight = g.areaRight;
    e.stillAreaBottom = g.areaBottom;
    e.stillSignature = sig.Value();
    e.stillScreenSignature = onScreen.Value();
    return true;
}

Standard2DRenderer::~Standard2DRenderer()
{
    Deki::Memory::Free(m_SourceFacts);  // trivially destructible entries
    Deki::Memory::Free(m_Reuse);
    Deki::Memory::Free(m_ReuseContent);
}

Standard2DRenderer::ReuseEntry* Standard2DRenderer::ReuseFor(DrawRecord& record, bool create)
{
    if (record.reuseSlot != 0)
    {
        return &m_Reuse[record.reuseSlot - 1];
    }
    if (!create)
    {
        return nullptr;
    }
    uint32_t slot = 0;
    if (!m_ReuseFree.empty())
    {
        slot = m_ReuseFree.back();
        m_ReuseFree.pop_back();
    }
    else
    {
        if (m_ReuseUsed == m_ReuseCapacity)
        {
            // Grown by doubling, entries moved as they are (plain values).
            const uint32_t capacity = m_ReuseCapacity ? m_ReuseCapacity * 2 : 64;
            auto* grown =
                static_cast<ReuseEntry*>(Deki::Memory::Allocate(sizeof(ReuseEntry) * capacity, Deki::Memory::External));
            auto* grownContent = static_cast<CachedContent*>(
                Deki::Memory::Allocate(sizeof(CachedContent) * capacity, Deki::Memory::External));
            if (!grown || !grownContent)
            {
                if (grown)
                {
                    Deki::Memory::Free(grown);
                }
                if (grownContent)
                {
                    Deki::Memory::Free(grownContent);
                }
                return nullptr;  // measured in full, as without a key
            }
            if (m_Reuse)
            {
                std::memcpy(static_cast<void*>(grown), m_Reuse, sizeof(ReuseEntry) * m_ReuseUsed);
                std::memcpy(static_cast<void*>(grownContent), m_ReuseContent, sizeof(CachedContent) * m_ReuseUsed);
                Deki::Memory::Free(m_Reuse);
                Deki::Memory::Free(m_ReuseContent);
            }
            m_Reuse = grown;
            m_ReuseContent = grownContent;
            m_ReuseCapacity = capacity;
        }
        slot = ++m_ReuseUsed;
    }
    new (&m_Reuse[slot - 1]) ReuseEntry();
    new (&m_ReuseContent[slot - 1]) CachedContent();
    record.reuseSlot = slot;
    return &m_Reuse[slot - 1];
}

void Standard2DRenderer::ForgetReuse()
{
    m_ReuseUsed = 0;
    m_ReuseFree.clear();
    m_ReuseOn = false;
}

Standard2DRenderer::SourceFacts* Standard2DRenderer::FactsOf(const QuadBlit::Source& source)
{
    if (source.revision == 0 || !source.pixels)
    {
        return nullptr;
    }
    if (!m_SourceFacts)
    {
        m_SourceFacts = static_cast<SourceFacts*>(
            Deki::Memory::Allocate(sizeof(SourceFacts) * kSourceFacts, Deki::Memory::External));
        if (!m_SourceFacts)
        {
            return nullptr;
        }
        for (size_t i = 0; i < kSourceFacts; ++i)
        {
            new (&m_SourceFacts[i]) SourceFacts();
        }
    }
    // A few places for each key: sources that share one (a sheet's frames,
    // a sprite and a frame at its first pixel) would otherwise push each
    // other out every frame, and what is kept is a walk of the pixels to
    // find again.
    // Placed by where the pixels are, not their revision: pixels made again
    // in place (a shape's mask every frame its arc turns) then take the
    // place their last revision had. Placed by revision too, each one took
    // a new place and left the old behind, until the table was full of
    // revisions long gone and pushed out the pictures' facts, found again
    // by a walk of their pixels.
    uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(source.pixels)) * 2654435761u;
    h ^= h >> 15;
    const int32_t stride = source.stride > 0 ? source.stride : source.width * source.bytesPerPixel;
    SourceFacts* empty = nullptr;
    SourceFacts* stale = nullptr;
    for (uint32_t probe = 0; probe < kSourceFactWays; ++probe)
    {
        SourceFacts& f = m_SourceFacts[(h + probe) % kSourceFacts];
        if (f.pixels == source.pixels && f.width == source.width && f.height == source.height && f.stride == stride)
        {
            if (f.revision == source.revision)
            {
                return &f;
            }
            // the same pixels before they were made again
            stale = &f;
        }
        else if (f.pixels == source.pixels && f.revision != source.revision && !stale)
        {
            // The same place made again at another size (a bar's mask as it
            // grows): gone too, and taken before a picture's place is.
            stale = &f;
        }
        if (!f.pixels && !empty)
        {
            empty = &f;
        }
    }
    SourceFacts& f = stale   ? *stale
                     : empty ? *empty
                             : m_SourceFacts[(h + (m_SourceFactTurn++ % kSourceFactWays)) % kSourceFacts];
    f = SourceFacts{};
    f.pixels = source.pixels;
    f.revision = source.revision;
    f.width = source.width;
    f.height = source.height;
    f.stride = stride;
    return &f;
}

bool Standard2DRenderer::OpaqueInteriorOf(const QuadBlit::Source& source, Deki::Rect& rect)
{
    QuadBlit::Source plain = source;
    plain.flipH = plain.flipV = false;
    SourceFacts* f = FactsOf(source);
    if (f && (f->known & 1))
    {
        rect = Flipped(source, f->interior);
        return f->hasInterior;
    }
    int32_t left = 0, top = 0, right = 0, bottom = 0;
    const bool found = QuadBlit::OpaqueInterior(plain, left, top, right, bottom);
    const Deki::Rect r{ left, top, right, bottom };
    if (f)
    {
        f->known |= 1;
        f->hasInterior = found;
        f->interior = r;
    }
    rect = Flipped(source, r);
    return found;
}

bool Standard2DRenderer::PlainPicture(const QuadBlit::Source& source)
{
    // Only pixels kept by revision, read once: up to the first other one.
    SourceFacts* f = FactsOf(source);
    if (!f || QuadBlit::IsAlphaOnly(source))
    {
        return false;
    }
    if (!(f->known & 4))
    {
        const size_t bpp = static_cast<size_t>(source.bytesPerPixel);
        const size_t stride = source.stride > 0 ? static_cast<size_t>(source.stride) : source.width * bpp;
        bool plain = source.width > 0 && source.height > 0;
        for (int32_t y = 0; plain && y < source.height; ++y)
        {
            const uint8_t* const row = source.pixels + static_cast<size_t>(y) * stride;
            plain = std::memcmp(row, source.pixels, bpp) == 0 &&
                    std::memcmp(row, row + bpp, (static_cast<size_t>(source.width) - 1) * bpp) == 0;
        }
        f->known |= 4;
        f->plain = plain;
    }
    return f->plain;
}

bool Standard2DRenderer::VisibleBoundsOf(const QuadBlit::Source& source, Deki::Rect& rect)
{
    // Only pixels kept by revision: others may change in place unseen, and
    // walking them every frame would cost more than it saves.
    SourceFacts* f = FactsOf(source);
    if (!f)
    {
        return false;
    }
    if (!(f->known & 2))
    {
        QuadBlit::Source plain = source;
        plain.flipH = plain.flipV = false;
        int32_t left = 0, top = 0, right = 0, bottom = 0;
        f->hasVisible = QuadBlit::VisibleBounds(plain, left, top, right, bottom);
        f->visible = Deki::Rect{ left, top, right, bottom };
        f->known |= 2;
    }
    rect = f->visible.Empty() ? Deki::Rect{} : Flipped(source, f->visible);
    return f->hasVisible;
}

bool Standard2DRenderer::BlitUnscaled(const QuadBlit::Source& source, const RenderContext& ctx, int32_t left,
                                      int32_t top, uint8_t tintR, uint8_t tintG, uint8_t tintB, uint8_t tintA,
                                      bool useOrderedDither)
{
    // Only its box of non-transparent pixels, as only that box counts as its
    // area: the empty margin of an animation frame, a character in the
    // middle of its cell, is then not read at all.
    QuadBlit::Source picture = source;
    int32_t x = 0, y = 0;
    const bool cut = VisiblePartOf(source, picture, x, y);
    if (cut && (picture.width <= 0 || picture.height <= 0))
    {
        return true;  // nothing in it to draw
    }
    // From its runs, when it has them: none of its transparent pixels read.
    if (!useOrderedDither)
    {
        if (const uint8_t* runs = RunsOf(picture))
        {
            QuadBlit::BlitRuns(runs, picture.width, picture.height, ctx.buffer, ctx.width, ctx.height, ctx.format,
                               left + x, top + y, tintR, tintG, tintB, tintA);
            return true;
        }
    }
    if (!cut)
    {
        return false;  // the whole source, the usual way
    }
    QuadBlit::BlitScaled(picture, ctx.buffer, ctx.width, ctx.height, ctx.format, left + x, top + y, picture.width,
                         picture.height, tintR, tintG, tintB, tintA, useOrderedDither);
    return true;
}

const uint8_t* Standard2DRenderer::RunsOf(const QuadBlit::Source& picture)
{
    // Pictures of RGB565 with an alpha a pixel, kept by revision, which says
    // their pixels stay as they are; and only where there is external
    // memory, which is where pictures are and where reading them is slow.
    if (!picture.isRGB565 || picture.bytesPerPixel != 3 || !picture.hasAlpha || picture.hasChromaKey || picture.flipD ||
        picture.stretchWidth > 0 || picture.stretchHeight > 0 || picture.revision == 0 ||
        !Deki::Memory::IsExternalAvailable())
    {
        return nullptr;
    }
    PackedPixels::Picture kept;
    kept.first = picture.pixels;
    kept.revision = picture.revision;
    kept.width = picture.width;
    kept.height = picture.height;
    kept.stride = picture.stride > 0 ? picture.stride : picture.width * picture.bytesPerPixel;
    kept.flipH = picture.flipH;
    kept.flipV = picture.flipV;
    return m_Packed.RunsOf(kept);
}

bool Standard2DRenderer::VisiblePartOf(const QuadBlit::Source& source, QuadBlit::Source& part, int32_t& x, int32_t& y)
{
    // Rows that already say what to skip (spans, runs, one colour a row) are
    // left whole: their tables are laid out for the whole source.
    if (!source.hasAlpha || source.alphaRowSpans || source.chromaRowSpans || source.clearRowSpans ||
        source.uniformRuns || source.rowColors || source.uniformRows || source.uniformColumns)
    {
        return false;
    }
    SourceFacts* f = FactsOf(source);
    Deki::Rect drawn;
    if (!f || !VisibleBoundsOf(source, drawn))
    {
        return false;
    }
    if (drawn.Empty())
    {
        part = source;
        part.width = 0;
        part.height = 0;
        x = y = 0;
        return true;
    }
    if (drawn.left == 0 && drawn.top == 0 && drawn.right == source.width && drawn.bottom == source.height)
    {
        return false;  // nothing to leave out
    }
    // The box in the pixels as stored; drawn, a flip mirrors it inside the
    // source, and mirrors the part the same way.
    const Deki::Rect& stored = f->visible;
    const int32_t stride = source.stride > 0 ? source.stride : source.width * source.bytesPerPixel;
    part = source;
    part.pixels = source.pixels + static_cast<size_t>(stored.top) * static_cast<size_t>(stride) +
                  static_cast<size_t>(stored.left) * static_cast<size_t>(source.bytesPerPixel);
    part.width = stored.right - stored.left;
    part.height = stored.bottom - stored.top;
    part.stride = stride;
    part.ownsPixels = false;
    x = drawn.left;
    y = drawn.top;
    return true;
}
namespace
{
// Narrows `area` to the rows and columns in which `layer` (RGB565A8, `width`
// pixels a row) covers anything. False when it covers nothing there.
bool CoveredPart(const uint8_t* layer, int32_t width, Deki::Rect& area)
{
    int32_t left = area.right, top = area.bottom, right = area.left, bottom = area.top;
    for (int32_t y = area.top; y < area.bottom; y++)
    {
        const uint8_t* alpha = layer + (static_cast<size_t>(y) * width + area.left) * 3 + 2;
        int32_t first = -1, last = -1;
        for (int32_t x = area.left; x < area.right; x++, alpha += 3)
        {
            if (*alpha != 0)
            {
                first = first < 0 ? x : first;
                last = x;
            }
        }
        if (first >= 0)
        {
            left = std::min(left, first);
            right = std::max(right, last + 1);
            top = std::min(top, y);
            bottom = y + 1;
        }
    }
    if (top >= bottom)
    {
        return false;
    }
    area = Deki::Rect{ left, top, right, bottom };
    return true;
}

// Lays `area` of `layer` (RGB565A8 holding each pixel's colour times its
// coverage, and the coverage) over the same pixels of `frame`: the layer's
// colour, plus what its coverage leaves of the frame's.
template <Deki::ColorFormat F>
void LayOver(const uint8_t* layer, uint8_t* frame, int32_t width, const Deki::Rect& area)
{
    for (int32_t y = area.top; y < area.bottom; y++)
    {
        size_t at = static_cast<size_t>(y) * width + area.left;
        const uint8_t* p = layer + at * 3;
        for (int32_t x = area.left; x < area.right; x++, at++, p += 3)
        {
            const uint32_t cover = p[2];
            if (cover == 0)
            {
                continue;
            }
            uint8_t r, g, b, a = 255;
            DekiPixel::UnpackRGB565(DekiPixel::Load565(p), r, g, b);
            if (cover != 255)
            {
                uint8_t fr, fg, fb, fa;
                DekiPixel::ReadDstPixel<F>(frame, at, fr, fg, fb, fa);
                const uint32_t rest = 255u - cover;
                // Lit above a colour as it is, the layer's can pass its coverage.
                r = static_cast<uint8_t>(std::min<uint32_t>(255u, r + DekiPixel::Div255(fr * rest)));
                g = static_cast<uint8_t>(std::min<uint32_t>(255u, g + DekiPixel::Div255(fg * rest)));
                b = static_cast<uint8_t>(std::min<uint32_t>(255u, b + DekiPixel::Div255(fb * rest)));
                a = DekiPixel::AlphaUnion(static_cast<uint8_t>(cover), fa);
            }
            DekiPixel::WriteDstPixel<F>(frame, at, r, g, b, a);
        }
    }
}
}  // namespace

const RenderContext& Standard2DRenderer::LightBefore(const SortItem* next, const RenderContext& ctx)
{
    if (m_Lit || !m_Lighting.On())
    {
        return ctx;
    }
    if (next && next->order <= m_Lighting.LitUpToSortOrder() && !(next->renderer && next->renderer->LightsItself()))
    {
        return UnderLight(ctx);
    }
    m_Lit = true;
    LayLight(ctx);
    return ctx;
}

const RenderContext& Standard2DRenderer::UnderLight(const RenderContext& ctx)
{
    if (m_LitInto == LitInto::Nothing)
    {
        // The first object under the light: where it and the rest go.
        m_LitInto = LitInto::Frame;
        if (m_SinkFrame)
        {
            // A GPU keeps what it draws from here apart from the clear
            // colour, while the frame holds nothing else; otherwise the
            // clear colour is lit with it, as a frame lit whole.
            QuadBlit::BeginLitSinkFrame();
        }
        else if (QuadBlit::IsRecording(ctx.buffer))
        {
            // A frame recorded for two cores is not lit: it is drawn again
            // without them.
            QuadBlit::AbandonRecording("the frame is lit");
        }
        else if (ctx.camera->clearEveryFrame && OpenLayer(ctx))
        {
            m_LitInto = LitInto::Layer;
        }
    }
    if (m_LitInto != LitInto::Layer)
    {
        return ctx;
    }
    GuardFrame();
    return m_LayerCtx;
}

bool Standard2DRenderer::OpenLayer(const RenderContext& ctx)
{
    if (ctx.buffer != m_FrameBuffer || ctx.width <= 0 || ctx.height <= 0)
    {
        return false;  // a pass moved the frame elsewhere: it is lit whole
    }
    // Kept at the largest size asked for: a frame's strips differ in size.
    const size_t bytes = Deki::FrameBufferBytes(Deki::ColorFormat::RGB565A8, ctx.width, ctx.height);
    if (m_Layer.Count() < bytes)
    {
        if (!m_Layer.Allocate(bytes, Deki::Memory::External))
        {
            if (!m_LayerSaid)
            {
                m_LayerSaid = true;
                DEKI_LOG_ERROR("Lights: no memory (%u KB) to light what is drawn apart from the clear colour, so "
                               "the clear colour is lit too",
                               static_cast<unsigned>(bytes / 1024));
            }
            return false;
        }
        std::memset(m_Layer.Data(), 0, bytes);
    }
    m_LayerCtx = ctx;
    m_LayerCtx.buffer = m_Layer.Data();
    m_LayerCtx.format = Deki::ColorFormat::RGB565A8;
    m_LayerOver = ctx.buffer;
    m_FrameFormat = ctx.format;
    m_LayerFirst.run = &Standard2DRenderer::LayLayerFirst;
    m_LayerFirst.owner = this;
    m_ClearUnder = nullptr;
    m_LayerWritten = false;
    QuadBlit::WatchWrites(m_Layer.Data(), &m_LayerWritten);
    return true;
}

void Standard2DRenderer::GuardFrame()
{
    if (m_LayerWritten && QuadBlit::PendingClear() != &m_LayerFirst)
    {
        m_ClearUnder = QuadBlit::PendingClear();
        QuadBlit::SetPendingClear(m_FrameBuffer, &m_LayerFirst);
    }
}

void Standard2DRenderer::UnguardFrame()
{
    if (QuadBlit::PendingClear() == &m_LayerFirst)
    {
        // The clear it stood for waits again.
        QuadBlit::SetPendingClear(m_ClearUnder ? m_FrameBuffer : nullptr, m_ClearUnder);
    }
    m_ClearUnder = nullptr;
}

void Standard2DRenderer::LayLayerFirst(void* owner)
{
    // Something is about to write into the frame itself: the clear, then
    // what the layer holds, go under it.
    Standard2DRenderer* self = static_cast<Standard2DRenderer*>(owner);
    const DeferredClear* clear = self->m_ClearUnder;
    self->m_ClearUnder = nullptr;
    if (clear && clear->run)
    {
        clear->run(clear->owner);
    }
    self->LayLayer();
}

void Standard2DRenderer::LayLayer()
{
    if (!m_LayerWritten)
    {
        return;
    }
    const RenderContext& ctx = m_LayerCtx;
    Deki::Rect area = ctx.redraw.Empty() ? Deki::Rect{ 0, 0, ctx.width, ctx.height } : ctx.redraw;
    if (CoveredPart(ctx.buffer, ctx.width, area))
    {
        m_Lighting.Apply(ctx.buffer, ctx.width, ctx.height, ctx.format, area, ctx.viewLeft, ctx.viewTop);
        switch (m_FrameFormat)
        {
            case Deki::ColorFormat::RGB565:
                LayOver<Deki::ColorFormat::RGB565>(ctx.buffer, m_LayerOver, ctx.width, area);
                break;
            case Deki::ColorFormat::RGB565A8:
                LayOver<Deki::ColorFormat::RGB565A8>(ctx.buffer, m_LayerOver, ctx.width, area);
                break;
            case Deki::ColorFormat::RGB888:
                LayOver<Deki::ColorFormat::RGB888>(ctx.buffer, m_LayerOver, ctx.width, area);
                break;
            case Deki::ColorFormat::ARGB8888:
                LayOver<Deki::ColorFormat::ARGB8888>(ctx.buffer, m_LayerOver, ctx.width, area);
                break;
        }
        // Transparent again, for what is drawn under the light next.
        const size_t rowBytes = static_cast<size_t>(area.right - area.left) * 3;
        for (int32_t y = area.top; y < area.bottom; y++)
        {
            std::memset(ctx.buffer + (static_cast<size_t>(y) * ctx.width + area.left) * 3, 0, rowBytes);
        }
    }
    m_LayerWritten = false;
    QuadBlit::WatchWrites(ctx.buffer, &m_LayerWritten);
}

void Standard2DRenderer::LightWholeFrame(RenderContext& ctx)
{
    m_LitInto = LitInto::Frame;
    QuadBlit::WatchWrites(nullptr, nullptr);
    UnguardFrame();
    ctx.buffer = m_LayerOver;
    ctx.format = m_FrameFormat;
}

void Standard2DRenderer::LayLight(const RenderContext& ctx)
{
    const LitInto into = m_LitInto;
    m_LitInto = LitInto::Nothing;
    if (into == LitInto::Nothing)
    {
        // Nothing is drawn under the light: every object lights itself or
        // draws above it. The clear colour is not lit.
        return;
    }
    if (into == LitInto::Layer)
    {
        QuadBlit::WatchWrites(nullptr, nullptr);
        UnguardFrame();
        if (m_LayerWritten)
        {
            QuadBlit::BeforeWriting(m_FrameBuffer);  // the clear, under the layer
            LayLayer();
            QuadBlit::WatchWrites(nullptr, nullptr);
        }
        return;
    }
    if (m_SinkFrame)
    {
        // The frame is on the GPU: the CPU's buffer holds none of it.
        static bool s_Told = false;
        if (!QuadBlit::LightSinkFrame(m_Lighting) && !s_Told)
        {
            s_Told = true;
            DEKI_LOG_ERROR("Lights: the GPU drawing this frame cannot light it, so it is drawn unlit");
        }
        return;
    }
    if (QuadBlit::IsRecording(ctx.buffer))
    {
        QuadBlit::AbandonRecording("the frame is lit");
        return;
    }
    if (QuadBlit::PendingClear())
    {
        return;  // nothing has been drawn, and the clear colour is not lit
    }
    m_Lighting.Apply(ctx.buffer, ctx.width, ctx.height, ctx.format, ctx.redraw, ctx.viewLeft, ctx.viewTop);
}

void Standard2DRenderer::ForgetRecords()
{
    m_Records.clear();
    ForgetReuse();
    m_HaveRecords = false;
    m_ScrollX = 0;
    m_ScrollY = 0;
    m_ScrollOriginX = 0;
    m_ScrollOriginY = 0;
    m_Pins.clear();
    m_PinRects.clear();
    m_Moves.clear();
    m_MoveRects.clear();
    m_LastOccluders.clear();
}

const std::vector<Deki::Rect>& Standard2DRenderer::MovedBlocks(int32_t& dx, int32_t& dy) const
{
    dx = m_MoveX;
    dy = m_MoveY;
    return m_MoveRects;
}

bool Standard2DRenderer::OnlyAdds(const std::vector<Deki::Rect>*& except) const
{
    except = &m_NotOverLast;
    return m_AddsOnly;
}

void Standard2DRenderer::FindAdded(int64_t view)
{
    // Of the screen, all that is new together: less is drawn soon enough as it
    // is. A shade may come in pieces, each of them at least this part.
    constexpr int64_t kAtLeastPart = 4;
    constexpr int64_t kPieceAtLeastPart = 32;
    int64_t together = 0;
    m_AddsOnly = false;
    m_NotOverLast.clear();
    if (!m_Moves.empty() || m_UnknownPlace)
    {
        return;
    }
    for (const MoveNote& n : m_MoveNotes)
    {
        const bool isNew = n.changed && n.old.Empty() && !n.area.Empty();
        if (isNew && AreaOf(n.area) * kPieceAtLeastPart >= view)
        {
            m_AddsFrom = together == 0 ? n.drawIndex : std::min(m_AddsFrom, n.drawIndex);
            together += AreaOf(n.area);
        }
    }
    m_AddsOnly = together * kAtLeastPart >= view;
    if (!m_AddsOnly)
    {
        return;
    }
    for (const MoveNote& n : m_MoveNotes)
    {
        const bool under = n.drawIndex < m_AddsFrom;
        // The last frame's pixels show what it was.
        if (n.changed && !n.old.Empty())
        {
            m_NotOverLast.push_back(n.old);
        }
        // Changed under what is new, or over it and already in those pixels.
        if (n.changed == under && !n.area.Empty())
        {
            m_NotOverLast.push_back(n.area);
        }
    }
}

void Standard2DRenderer::ResolveMoves(int32_t viewWidth, int32_t viewHeight, bool clears)
{
    const int64_t view = static_cast<int64_t>(viewWidth) * viewHeight;
    // Which way most moved, by what could carry a block.
    struct Way
    {
        int32_t dx, dy;
        int64_t area;
    };
    constexpr size_t kMostWays = 8;
    Way ways[kMostWays];
    size_t count = 0;
    for (const MoveNote& n : m_MoveNotes)
    {
        if (!n.alike || n.cover.Empty() || (n.dx == 0 && n.dy == 0))
        {
            continue;
        }
        const int64_t area = AreaOf(MovedInto(n.old, n.dx, n.dy, n.cover));
        if (area * kMoveBlockAtLeastPart < view)
        {
            continue;
        }
        size_t w = 0;
        while (w < count && (ways[w].dx != n.dx || ways[w].dy != n.dy))
        {
            ++w;
        }
        if (w == count)
        {
            if (count == kMostWays)
            {
                continue;
            }
            ways[count++] = Way{ n.dx, n.dy, 0 };
        }
        ways[w].area += area;
    }
    const Way* most = nullptr;
    for (size_t w = 0; w < count; ++w)
    {
        most = !most || ways[w].area > most->area ? &ways[w] : most;
    }
    if (most && most->area * kMoveAtLeastPart >= view)
    {
        m_MoveX = most->dx;
        m_MoveY = most->dy;
        int64_t together = 0;
        for (const MoveNote& n : m_MoveNotes)
        {
            if (!n.alike || n.cover.Empty() || n.dx != m_MoveX || n.dy != m_MoveY || m_Moves.size() >= kMostMoves)
            {
                continue;
            }
            const Deki::Rect dest = MovedInto(n.old, n.dx, n.dy, n.cover);
            // One on a block that moves already moved with it.
            if (AreaOf(dest) * kMoveBlockAtLeastPart < view ||
                std::any_of(m_Moves.begin(), m_Moves.end(), [&](const MovedPart& b) { return Holds(b.dest, dest); }))
            {
                continue;
            }
            together += AreaOf(dest);
            m_Moves.push_back(MovedPart{ dest, n.drawIndex, n.oldDrawIndex });
        }
        if (together * kMoveAtLeastPart < view)
        {
            m_Moves.clear();
        }
        else if (m_Moves.size() > 1 && clears)
        {
            MoveAsOne();
        }
    }

    for (const MoveNote& n : m_MoveNotes)
    {
        if (MovedAlong(n))
        {
            // Only what lies outside the blocks is drawn again: where it was
            // and no block is (AddNoted takes the blocks out of every old
            // place), and where it is and was not when its pixels moved with
            // a block's.
            Note(n.old, n.oldDrawIndex, true);
            m_MovePieces.clear();
            m_MovePieces.push_back(n.area);
            for (const MovedPart& block : m_Moves)
            {
                const Deki::Rect brought = MovedInto(n.old, m_MoveX, m_MoveY, block.dest);
                if (brought.Empty())
                {
                    continue;
                }
                m_MoveNext.clear();
                for (const Deki::Rect& piece : m_MovePieces)
                {
                    SubtractRect(piece, brought, m_MoveNext);
                }
                m_MovePieces.swap(m_MoveNext);
                if (!n.cutAlike)
                {
                    // A clip that stayed cuts it off here now; the move brings
                    // what it showed of it before.
                    m_MoveNext.clear();
                    SubtractRect(brought, n.area, m_MoveNext);
                    for (const Deki::Rect& gone : m_MoveNext)
                    {
                        m_Changes->Add(gone);
                    }
                }
            }
            if (!m_MovePieces.empty())
            {
                RenderProfiler::AddObjectRedraw(n.renderer, RenderProfiler::Redraw::Changed);
            }
            for (const Deki::Rect& piece : m_MovePieces)
            {
                Note(piece, n.drawIndex, false);
            }
            continue;
        }
        if (n.changed)
        {
            RenderProfiler::AddObjectRedraw(n.renderer,
                                            n.met ? RenderProfiler::Redraw::Changed : RenderProfiler::Redraw::New);
            if (n.met)
            {
                Note(n.old, n.oldDrawIndex, true);
            }
            Note(n.area, n.drawIndex, false);
        }
        else
        {
            // Drawn as it was, over a block that moved under it: the move put
            // the block's old pixels there.
            bool redrawn = false;
            for (const MovedPart& block : m_Moves)
            {
                const Deki::Rect over = MovedInto(n.area, 0, 0, block.dest);
                if (!over.Empty() && n.drawIndex > block.drawIndex)
                {
                    redrawn = true;
                    Note(over, n.drawIndex, false);
                }
            }
            if (redrawn)
            {
                RenderProfiler::AddObjectRedraw(n.renderer, RenderProfiler::Redraw::Changed);
            }
        }
        // And where the move puts the pixels it had last frame.
        if (n.met)
        {
            AddTaken(n.old, n.oldDrawIndex);
        }
    }
}

bool Standard2DRenderer::MoveAsOne()
{
    Deki::Rect box = m_Moves[0].dest;
    for (const MovedPart& b : m_Moves)
    {
        box = Deki::Rect{ std::min(box.left, b.dest.left), std::min(box.top, b.dest.top),
                          std::max(box.right, b.dest.right), std::max(box.bottom, b.dest.bottom) };
    }
    const Deki::Rect from{ box.left - m_MoveX, box.top - m_MoveY, box.right - m_MoveX, box.bottom - m_MoveY };
    // What it lies on: the last thing of one colour under all of it, here and
    // where it comes from, that is drawn as it was; or the clear colour.
    size_t first = 0;
    int64_t index = -1, oldIndex = -1;
    for (size_t i = 0; i < m_MoveNotes.size(); ++i)
    {
        const MoveNote& n = m_MoveNotes[i];
        if (n.plain && !n.changed && Holds(n.cover, box) && Holds(n.cover, from))
        {
            first = i + 1;
            index = n.drawIndex;
            oldIndex = n.oldDrawIndex;
        }
    }
    // What would be drawn again between the blocks, against what lies there:
    // all of it is, as blocks of their own.
    int64_t between = AreaOf(box);
    for (const MovedPart& b : m_Moves)
    {
        between -= AreaOf(b.dest);
    }
    int64_t again = 0;
    auto add = [&](const Deki::Rect& r)
    {
        if (!r.Empty())
        {
            SubtractBlocks(r, m_MovePieces);
            for (const Deki::Rect& piece : m_MovePieces)
            {
                again += AreaOf(piece);
            }
        }
    };
    for (size_t i = first; i < m_MoveNotes.size() && again <= between; ++i)
    {
        const MoveNote& n = m_MoveNotes[i];
        const Deki::Rect brought = MovedInto(n.old, m_MoveX, m_MoveY, box);
        const Deki::Rect here = MovedInto(n.area, 0, 0, box);
        if (MovedAlong(n))
        {
            m_MoveSpare.clear();
            SubtractRect(here, brought, m_MoveSpare);
            SubtractRect(brought, here, m_MoveSpare);
            for (const Deki::Rect& r : m_MoveSpare)
            {
                add(r);
            }
        }
        else
        {
            add(here);
            add(brought);
        }
    }
    if (again > between)
    {
        return false;
    }
    m_Moves.clear();
    m_Moves.push_back(MovedPart{ box, index, oldIndex });
    return true;
}

void Standard2DRenderer::SubtractBlocks(const Deki::Rect& from, std::vector<Deki::Rect>& out)
{
    out.clear();
    out.push_back(from);
    for (const MovedPart& block : m_Moves)
    {
        m_MoveNext.clear();
        for (const Deki::Rect& piece : out)
        {
            SubtractRect(piece, block.dest, m_MoveNext);
        }
        out.swap(m_MoveNext);
    }
}

void Standard2DRenderer::DropMoves()
{
    // What moved along was taken out of what changed only where a block lies.
    for (const MovedPart& block : m_Moves)
    {
        m_Changes->Add(block.dest);
    }
    m_Moves.clear();
}

void Standard2DRenderer::AddTaken(const Deki::Rect& r, uint32_t oldDrawIndex)
{
    if (r.Empty() || oldDrawIndex == kNoOrder)
    {
        return;
    }
    for (const MovedPart& block : m_Moves)
    {
        const Deki::Rect taken = MovedInto(r, m_MoveX, m_MoveY, block.dest);
        if (!taken.Empty() && oldDrawIndex > block.oldDrawIndex)
        {
            m_Changes->Add(taken);
        }
    }
}

void Standard2DRenderer::Note(const Deki::Rect& rect, uint32_t drawIndex, bool old)
{
    if (!rect.Empty())
    {
        m_Noted.push_back(NotedChange{ rect, drawIndex, old });
    }
}

void Standard2DRenderer::AddNoted(bool hide)
{
    for (const NotedChange& noted : m_Noted)
    {
        // A block that moved brings its own pixels: where anything was drawn
        // last frame, they are the block's now, and what is drawn under the
        // carrier does not show there.
        m_MovePieces.clear();
        m_MovePieces.push_back(noted.rect);
        for (const MovedPart& block : m_Moves)
        {
            if (noted.old || noted.drawIndex < block.drawIndex)
            {
                m_MoveNext.clear();
                for (const Deki::Rect& piece : m_MovePieces)
                {
                    SubtractRect(piece, block.dest, m_MoveNext);
                }
                m_MovePieces.swap(m_MoveNext);
            }
        }
        for (Deki::Rect r : m_MovePieces)
        {
            if (hide)
            {
                for (const Occluder& o : noted.old ? m_LastOccluders : m_Occluders)
                {
                    if (o.drawIndex > noted.drawIndex)
                    {
                        LeaveShowing(r, o.rect);
                        if (r.Empty())
                        {
                            break;
                        }
                    }
                }
            }
            if (!r.Empty())
            {
                m_Changes->Add(r);
            }
        }
    }
    m_Noted.clear();
}

bool Standard2DRenderer::ScrolledBy(int32_t& dx, int32_t& dy) const
{
    dx = m_ScrollX;
    dy = m_ScrollY;
    return m_ScrollX != 0 || m_ScrollY != 0;
}

Deki::Rect Standard2DRenderer::PlanAreaOf(const PlanEntry& entry) const
{
    // The pixels of the view the object and its children can draw in, or
    // everywhere when that takes more than their renderers' areas to know:
    // a clip, a render pass that wants it, an area not yet found. A group
    // none of whose children draws in a strip is then passed over whole,
    // rather than set up and each child asked.
    const Deki::Rect everywhere{ INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX };
    const bool plain = m_PrePasses.empty() && m_PostPasses.empty() && m_ExecPasses.size() <= 32;
    const uint32_t passBits = m_ExecPasses.size() >= 32 ? 0xFFFFFFFFu : ((1u << m_ExecPasses.size()) - 1u);
    if (!plain || entry.item.clip || (entry.execPasses & passBits) != 0)
    {
        return everywhere;
    }
    Deki::Rect area{};
    if (entry.item.renderer)
    {
        const BuiltinGeometry& g = entry.geo;
        if (!g.areaKnown)
        {
            return everywhere;
        }
        area = Deki::Rect{ g.areaLeft, g.areaTop, g.areaRight, g.areaBottom };
    }
    if (entry.childCount == 0)
    {
        return area;
    }
    // Its children's, found before its own: they come after it in the plan.
    if (static_cast<size_t>(entry.firstChild) + entry.childCount > m_PlanAreas.size())
    {
        return everywhere;
    }
    for (uint32_t i = 0; i < entry.childCount; i++)
    {
        const Deki::Rect& child = m_PlanAreas[entry.firstChild + i];
        if (child.left >= child.right || child.top >= child.bottom)
        {
            // draws nothing
            continue;
        }
        if (child.left == INT32_MIN)
        {
            return everywhere;
        }
        if (area.left >= area.right || area.top >= area.bottom)
        {
            area = child;
            continue;
        }
        area.left = std::min(area.left, child.left);
        area.top = std::min(area.top, child.top);
        area.right = std::max(area.right, child.right);
        area.bottom = std::max(area.bottom, child.bottom);
    }
    return area;
}

void Standard2DRenderer::FindPlanAreas()
{
    m_PlanAreas.resize(m_Plan.size());
    // From the last: an object's children come after it.
    for (size_t i = m_Plan.size(); i-- > 0;)
    {
        m_PlanAreas[i] = PlanAreaOf(m_Plan[i]);
    }
}

bool Standard2DRenderer::UncoveredPieces(const BuiltinGeometry& g, const RenderContext& ctx)
{
    if (m_PartOccluders.empty() || m_PlanMode != PlanMode::Replaying || !g.areaKnown || ctx.buffer != m_FrameBuffer)
    {
        return false;
    }
    // What it writes in the part, in the view's pixels.
    const Deki::Rect mine{ std::max(g.areaLeft, m_PartRect.left), std::max(g.areaTop, m_PartRect.top),
                           std::min(g.areaRight, m_PartRect.right), std::min(g.areaBottom, m_PartRect.bottom) };
    if (mine.left >= mine.right || mine.top >= mine.bottom)
    {
        return false;
    }
    // A few pieces at most: each is a blit of its own.
    constexpr size_t kMostPieces = 12;
    m_OccPieces.clear();
    m_OccPieces.push_back(mine);
    bool covered = false;
    for (const Occluder& o : m_PartOccluders)
    {
        if (o.drawIndex <= g.drawIndex || o.rect.right <= mine.left || o.rect.left >= mine.right ||
            o.rect.bottom <= mine.top || o.rect.top >= mine.bottom)
        {
            continue;
        }
        covered = true;
        m_OccNext.clear();
        for (const Deki::Rect& piece : m_OccPieces)
        {
            SubtractRect(piece, o.rect, m_OccNext);
        }
        m_OccPieces.swap(m_OccNext);
        if (m_OccPieces.empty())
        {
            // all of it drawn over
            return true;
        }
        if (m_OccPieces.size() > kMostPieces)
        {
            return false;
        }
    }
    if (!covered)
    {
        return false;
    }
    for (Deki::Rect& r : m_OccPieces)
    {
        r.left -= ctx.viewLeft;
        r.right -= ctx.viewLeft;
        r.top -= ctx.viewTop;
        r.bottom -= ctx.viewTop;
    }
    return true;
}

bool Standard2DRenderer::OutsidePart(const Deki::Rect& area, const RenderContext& ctx)
{
    int32_t left = ctx.viewLeft, top = ctx.viewTop;
    int32_t right = ctx.viewLeft + ctx.width, bottom = ctx.viewTop + ctx.height;
    if (!ctx.redraw.Empty())
    {
        left = ctx.viewLeft + ctx.redraw.left;
        top = ctx.viewTop + ctx.redraw.top;
        right = ctx.viewLeft + ctx.redraw.right;
        bottom = ctx.viewTop + ctx.redraw.bottom;
    }
    return area.bottom <= top || area.top >= bottom || area.right <= left || area.left >= right;
}

void Standard2DRenderer::DebugStep(const RenderContext& ctx, const char* name, const Deki::Object* obj,
                                   std::vector<FrameDebug::Detail> details)
{
    // Only a whole picture: a strip or a part of one cannot be shown alone.
    if (ctx.viewHeight != 0 && ctx.viewHeight != ctx.height)
    {
        return;
    }
    const char* target = ctx.buffer == m_FrameBuffer ? "Frame" : ctx.buffer == m_Layer.Data() ? "Lit layer" : "Picture";
    FrameDebug::AddStep(target, ctx.buffer, ctx.width, ctx.height, ctx.format, name, obj, std::move(details));
}

void Standard2DRenderer::RenderObject(const SortItem& item, const RenderContext& ctx, int32_t planIndex)
{
    // Replaying a part of the frame (or a strip), an object whose only
    // drawing is its own renderer, outside that part, draws nothing: it is
    // passed over before anything is set up for it. On a board the plan is in
    // external memory, and a frame redrawn in parts replays it once a part.
    if (m_PlanMode == PlanMode::Replaying && m_PrePasses.empty() && m_PostPasses.empty() && m_ExecPasses.size() <= 32)
    {
        const PlanEntry& entry = m_Plan[planIndex];
        const uint32_t passBits = m_ExecPasses.size() == 32 ? 0xFFFFFFFFu : ((1u << m_ExecPasses.size()) - 1u);
        if (entry.childCount == 0 && !item.clip && (entry.execPasses & passBits) == 0)
        {
            if (!item.renderer)
            {
                return;
            }
            const BuiltinGeometry& g = entry.geo;
            if (g.areaKnown)
            {
                int32_t left = ctx.viewLeft, top = ctx.viewTop;
                int32_t right = ctx.viewLeft + ctx.width, bottom = ctx.viewTop + ctx.height;
                if (!ctx.redraw.Empty())
                {
                    left = ctx.viewLeft + ctx.redraw.left;
                    top = ctx.viewTop + ctx.redraw.top;
                    right = ctx.viewLeft + ctx.redraw.right;
                    bottom = ctx.viewTop + ctx.redraw.bottom;
                }
                if (g.areaBottom <= top || g.areaTop >= bottom || g.areaRight <= left || g.areaLeft >= right)
                {
                    return;
                }
            }
        }
    }

    Deki::Object* obj = item.obj;
    RenderContext objCtx = ctx;
    if (objCtx.buffer == m_Layer.Data() && objCtx.buffer)
    {
        if (m_LitInto == LitInto::Layer)
        {
            GuardFrame();
        }
        else
        {
            // The layer was given up (LightWholeFrame) after the parent got it.
            objCtx.buffer = m_LayerOver;
            objCtx.format = m_FrameFormat;
        }
    }

    // Phase 1: PreExecute passes, which may redirect ctx.buffer for this object.
    RunClearFor(m_PrePasses);
    for (RenderPass* pass : m_PrePasses)
    {
        BeforeHook(pass, objCtx);
        pass->PreExecute(obj, objCtx);
        AfterHook(pass);
    }

    // Phase 2: built-ins (sprite blit), into any target PreExecute redirected
    // to. Recording, the entry's geometry is filled in; replaying, reused.
    // (Taken by index here: m_Plan only grows below, after this call.)
    if (m_PlanMode == PlanMode::Measuring && item.renderer && RenderProfiler::IsEnabled())
    {
        const uint64_t start = RenderProfiler::Now();
        ExecuteBuiltins(item, objCtx, planIndex >= 0 ? &m_Plan[planIndex].geo : nullptr);
        RenderProfiler::AddObjectMeasure(item.renderer, RenderProfiler::Now() - start);
    }
    else
    {
        ExecuteBuiltins(item, objCtx, planIndex >= 0 ? &m_Plan[planIndex].geo : nullptr);
    }
    if (FrameDebug::Capturing() && item.renderer)
    {
        const Deki::ComponentTypeInfo* info = item.renderer->GetTypeInfo();
        std::vector<FrameDebug::Detail> details = { { "Sorting order", std::to_string(item.order) } };
        if (item.piece != kNoPiece)
        {
            details.push_back({ "Piece", std::to_string(item.piece) });
        }
        DebugStep(objCtx, info && info->shortName ? info->shortName : "Renderer", obj, std::move(details));
    }

    // Phase 3: Execute passes (tilemap draw, etc.). Recording, each says
    // whether it wants the object; replaying, only those that did run.
    for (size_t i = 0; i < m_ExecPasses.size(); i++)
    {
        RenderPass* pass = m_ExecPasses[i];
        if (i < 32)
        {
            const uint32_t bit = 1u << i;
            if (m_PlanMode == PlanMode::Replaying && !(m_Plan[planIndex].execPasses & bit))
            {
                continue;
            }
            if (BuildingPlan() && !pass->WantsObject(obj))
            {
                m_Plan[planIndex].execPasses &= ~bit;
                continue;
            }
        }
        if (m_PlanMode == PlanMode::Measuring)
        {
            // Where the pass's drawing changed, if it can say; otherwise
            // anywhere.
            if (i < 32 || pass->WantsObject(obj))
            {
                if (pass->ReportsChanges())
                {
                    pass->AddChanges(obj, objCtx, *m_Changes);
                    // Drawn after a pin, it may draw over it without saying.
                    for (const Pin& p : m_Pins)
                    {
                        m_Changes->Add(p.rect);
                    }
                }
                else
                {
                    m_Changes->SetFull();
                }
            }
            continue;
        }
        if (QuadBlit::PendingClear() && pass->WritesBuffer() && pass->WantsObject(obj))
        {
            RunClear();
        }
        BeforeHook(pass, objCtx);
        DEKI_PROFILE_SCOPE_C("rendering", pass->Name());
        if (RenderProfiler::IsEnabled())
        {
            const uint64_t start = RenderProfiler::Now();
            pass->Execute(obj, objCtx);
            const uint64_t us = RenderProfiler::Now() - start;
            RenderProfiler::AddContent(RenderProfiler::kPasses, us, "Render passes");
            RenderProfiler::AddObjectPass(pass, pass->Name(), obj, us);
        }
        else
        {
            pass->Execute(obj, objCtx);
        }
        AfterHook(pass);
        if (FrameDebug::Capturing())
        {
            DebugStep(objCtx, pass->Name(), obj, {});
        }
    }

    // Phase 4: the sorted children, with objCtx, so they inherit any buffer
    // redirect this object's PreExecute or Execute hooks applied.
    if (m_PlanMode == PlanMode::Replaying)
    {
        // m_Plan does not change while replaying, so entries stay put.
        const uint32_t first = m_Plan[planIndex].firstChild;
        const uint32_t count = m_Plan[planIndex].childCount;
        for (uint32_t i = 0; i < count; i++)
        {
            if (OutsidePart(m_PlanAreas[first + i], objCtx))
            {
                continue;
            }
            RenderObject(m_Plan[first + i].item, objCtx, static_cast<int32_t>(first + i));
        }
    }
    else
    {
        ++m_SortDepth;
        std::vector<SortItem>& childItems = SortListForDepth(m_SortDepth);
        for (auto* child : obj->GetChildren())
        {
            CollectSortableItems(child, childItems);
        }

        SortItems(childItems);

        // Recording: the children's entries go in one block, and each child
        // records its own children after it. Indices, not references: the
        // plan grows as the recursion goes.
        uint32_t first = 0;
        if (BuildingPlan())
        {
            first = static_cast<uint32_t>(m_Plan.size());
            for (const SortItem& child : childItems)
            {
                PlanEntry entry;
                entry.item = child;
                m_Plan.push_back(entry);
            }
            m_Plan[planIndex].firstChild = first;
            m_Plan[planIndex].childCount = static_cast<uint32_t>(childItems.size());
        }

        for (size_t i = 0; i < childItems.size(); i++)
        {
            RenderObject(childItems[i], objCtx, BuildingPlan() ? static_cast<int32_t>(first + i) : -1);
        }
        --m_SortDepth;
    }

    // Phase 5: PostExecute passes, in reverse order.
    RunClearFor(m_PostPasses);
    for (auto it = m_PostPasses.rbegin(); it != m_PostPasses.rend(); ++it)
    {
        BeforeHook(*it, objCtx);
        (*it)->PostExecute(obj, objCtx);
        AfterHook(*it);
    }

    // Phase 6: built-ins again (clip pop).
    PostExecuteBuiltins(item);

    // The plan's short list (m_PlanAreas), while the entry is at hand.
    if (BuildingPlan() && planIndex >= 0)
    {
        if (m_PlanAreas.size() < m_Plan.size())
        {
            m_PlanAreas.resize(m_Plan.size(), Deki::Rect{ INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX });
        }
        m_PlanAreas[static_cast<size_t>(planIndex)] = PlanAreaOf(m_Plan[static_cast<size_t>(planIndex)]);
    }
}

}  // namespace DekiRendering
