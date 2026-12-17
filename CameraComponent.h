#pragma once

#include <cstdint>
#include <cmath>
#include <deki/Component.h>
#include <deki/ICamera.h>
#include "FrameCamera.h"
#include <deki/reflection/Property.h>
#include <deki/Color.h>

namespace DekiRendering
{

/// What a Pixel Perfect camera, and everything it draws, snaps to.
enum class PixelGrid : uint8_t
{
    Screen = 0,  // Whole screen pixels
    Art = 1      // The art's own pixels, each several screen pixels on a larger screen
};

/// The scene's camera: what part of the world the player sees.
///
/// Every screen renders at its own native size; the camera decides how much
/// world that shows. It fixes the height and the width follows the screen, so
/// a bigger screen of the same shape shows the same world drawn bigger, and a
/// wider one shows more at the sides:
///
/// Ortho Least Width keeps a layout whole on a narrower one: it is shown smaller.
///
///   Orthographic  screen_px = (world - camera) * ppm + buffer_center
///                 ppm = OrthoPixelsPerMeter(h, orthoHeight, ...)
///   Perspective   3D passes (deki-3d) use fieldOfView, vertical. Sprites
///                 still draw flat through the orthographic mapping.
///
/// With Pixel Perfect on, the scale is a whole multiple of the art density and
/// the camera sits on whole pixels: the screen's, or the art's (Pixel Grid).
DEKI_CATEGORY("Core")
DEKI_DESCRIPTION("The view: position, how much world it shows, and clear color.")
class CameraComponent : public Deki::Component, public Deki::ICamera
{
public:
    DEKI_EXPORT
    DEKI_TOOLTIP("Colour the screen is filled with before anything is drawn. What shows wherever nothing covers it. "
                 "Lights do not change it.")
    Deki::Color clearColor = Deki::Color(49, 77, 121);

    DEKI_TOOLTIP("Orthographic shows a fixed height of world, flat. Perspective shows a field of view in depth, for 3D "
                 "meshes; sprites still draw flat.")
    DEKI_EXPORT
    Deki::ProjectionMode projection = Deki::ProjectionMode::Orthographic;

    DEKI_TOOLTIP(
        "How much world the camera shows top to bottom. Every screen scales it to fill its height (the x beside it).")
    DEKI_UNIT(Distance)
    DEKI_RANGE(0.01f, 100000.0f)
    DEKI_VISIBLE_WHEN(projection, Orthographic)
    DEKI_EXPORT
    float orthoHeight = 15.0f;

    DEKI_TOOLTIP("The least world it shows across. A screen too narrow for that at the Ortho Height shows it all "
                 "smaller, with more above and below, where it would cut the sides off. So one layout fits screens "
                 "of other shapes whole. 0: the width only follows the screen.")
    DEKI_UNIT(Distance)
    DEKI_RANGE(0.0f, 100000.0f)
    DEKI_VISIBLE_WHEN(projection, Orthographic)
    DEKI_EXPORT
    float orthoLeastWidth = 0.0f;

    DEKI_TOOLTIP("For pixel art. Scales by whole numbers only, so every art pixel is the same size on screen, and "
                 "keeps the camera and everything drawn on whole pixels. Rounds down: the camera shows a little more "
                 "than its ortho height, and a screen too small for 1x crops.")
    DEKI_VISIBLE_WHEN(projection, Orthographic)
    DEKI_EXPORT
    bool pixelPerfect = false;

    DEKI_TOOLTIP("What Pixel Perfect snaps the camera and everything drawn to. Screen: whole screen pixels, so "
                 "movement is smooth on a screen that shows the art larger. Art: the art's own pixels, so nothing "
                 "sits between two of them, and on a larger screen things move in steps of that size.")
    DEKI_VISIBLE_WHEN(projection, Orthographic)
    DEKI_EXPORT
    PixelGrid pixelGrid = PixelGrid::Screen;

    DEKI_TOOLTIP("Round what this camera draws to whole pixels, which keeps pixel art crisp. Off: nothing is "
                 "rounded, so things move smoothly at small steps and a filtered picture is drawn between pixels.")
    DEKI_EXPORT
    bool pixelSnap = true;

    DEKI_TOOLTIP("Vertical field of view in degrees. A wider screen sees more at the sides. 60 is a common default; "
                 "larger looks wider and more distorted at the edges.")
    DEKI_RANGE(10, 150)
    DEKI_VISIBLE_WHEN(projection, Perspective)
    DEKI_EXPORT
    float fieldOfView = 60.0f;

    DEKI_TOOLTIP("Nothing closer than this is drawn. Raising it costs nothing and buys depth precision, so keep it as "
                 "large as the scene allows.")
    DEKI_VISIBLE_WHEN(projection, Perspective)
    DEKI_EXPORT
    float nearPlane = 0.1f;

    DEKI_TOOLTIP("Nothing further than this is drawn.")
    DEKI_VISIBLE_WHEN(projection, Perspective)
    DEKI_EXPORT
    float farPlane = 100.0f;

    // The clear is a full framebuffer write per frame, so turning it off pays
    // when the first thing drawn covers the whole screen (a full-screen
    // background sprite or tilemap).
    DEKI_TOOLTIP("Clear before each frame. Off, the previous frame stays underneath: faster when a full-screen "
                 "background covers everything, and occasionally what you want for trails.")
    DEKI_EXPORT
    bool clearEveryFrame = true;

    DEKI_TOOLTIP("Lights (the Light component) light what this camera draws up to this sort order; what draws above "
                 "it, such as the UI, keeps its own colours. The default lights everything.")
    DEKI_EXPORT
    int litUpToSortOrder = 2147483647;

    CameraComponent();
    virtual ~CameraComponent() = default;

    // ICamera: scale for a buffer of this size (its height over orthoHeight,
    // or less where orthoLeastWidth would not fit).
    float GetPixelsPerMeter(int bufferWidth, int bufferHeight) const override;
    float GetOrthoHeight() const override { return orthoHeight; }
    void SetOrthoHeight(float meters) override { orthoHeight = meters; }
    void SetFixedPixelsPerMeter(float ppm) override { m_FixedPixelsPerMeter = ppm > 0.0f ? ppm : 0.0f; }

    Deki::ProjectionMode GetProjectionMode() const override { return projection; }
    void SetProjectionMode(Deki::ProjectionMode mode) override { projection = mode; }
    float GetFieldOfView() const override { return fieldOfView; }
    float GetNearPlane() const override { return nearPlane; }
    float GetFarPlane() const override { return farPlane; }
    Deki::Mat4 GetProjectionMatrix(int bufferWidth, int bufferHeight) const override;

    // ICamera: clear colour
    void GetClearColor(uint8_t& r, uint8_t& g, uint8_t& b) const override
    {
        r = clearColor.r;
        g = clearColor.g;
        b = clearColor.b;
    }
    void SetClearColor(uint8_t r, uint8_t g, uint8_t b) override
    {
        clearColor.r = r;
        clearColor.g = g;
        clearColor.b = b;
    }

    // Camera world position in meters, from the owner object's transform.
    float GetPositionX() const;
    float GetPositionY() const;

    // Visible world size in meters on a buffer of this size.
    float GetVisibleWidth(int32_t bufferWidth, int32_t bufferHeight) const;
    float GetVisibleHeight(int32_t bufferWidth, int32_t bufferHeight) const;

    // Snapshot of this camera's world-to-screen mapping for a target of the
    // given size: position (snapped under Pixel Perfect), pixels per meter,
    // centre. WorldToScreen below goes through this snapshot, so the two agree
    // exactly; the renderer captures it once per frame (RenderContext::cam).
    FrameCamera CaptureFrameCamera(int screenWidth, int screenHeight) const;

    // ICamera: coordinate conversion
    void WorldToScreen(float worldX, float worldY, int screenWidth, int screenHeight, float& screenX,
                       float& screenY) const override;

    void ScreenToWorld(float screenX, float screenY, int screenWidth, int screenHeight, float& worldX,
                       float& worldY) const override;

private:
    // Not exported: set by views that are not a screen (the editor's scene
    // view). 0 means "derive from the buffer".
    float m_FixedPixelsPerMeter = 0.0f;
};

}  // namespace DekiRendering
