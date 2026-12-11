#pragma once

// One frame taken apart, step by step, for the editor's Frame Debugger: each
// thing drawn, what drew it and into what, and what it changed.
//
// The editor asks for a frame (Request). The render system draws the next
// whole frame as it always does, and as it goes each part that draws says
// what it did (AddStep), with the picture it drew into. A step keeps only the
// rectangle it changed and those pixels after it, so a frame of hundreds of
// steps stays small; replaying a target's steps in order (Replay) shows it as
// it was after any of them.
//
// Pictures are named targets: "Frame" is the frame on its way to the screen;
// a package may draw into a picture of its own first (deki-3d's "3D") and lay
// it over the frame later, as a step of its own.
//
// Taking a frame pauses the game (Deki::Engine::SetPaused) until Continue,
// so it stays on that frame; taking another while paused draws one more.
//
// A development build (DEKI_DEVELOPMENT) keeps it in the game too, and the
// editor takes the device's frames over FrameDebugLink.h, or a board's over
// its serial port, sent as they are taken (StreamTo). In any other game
// none of this is built: Capturing() is false and the rest does nothing.

#if defined(DEKI_EDITOR) || defined(DEKI_DEVELOPMENT)
#define DEKI_FRAME_DEBUG 1
#endif

#include "DekiRenderingPackage.h"

#include <deki/Engine.h>  // Deki::ColorFormat

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Deki
{
class Object;
}

namespace DekiRendering
{
namespace FrameDebug
{

/// A name and a value shown with a step, such as {"Triangles", "1204"}.
using Detail = std::pair<std::string, std::string>;

/// One draw call of a step: a part of a mesh drawn with one material.
struct DrawCall
{
    std::string name;    // what it drew: "part 3"
    std::string object;  // whose, when the step draws several objects' (the mirror image)
    uint32_t triangles = 0;
    float gpuMs = -1.0f;  // what the GPU took to draw it alone; below 0 when not timed
};

/// One step of a frame.
struct Step
{
    std::string name;    // what was drawn: "Clear", a renderer's type, a pass's name
    std::string object;  // the object's path, or empty
    std::string target;  // the picture it drew into: "Frame", "3D", ...
    std::vector<Detail> details;
    // What the GPU took to draw it, each draw alone (deki-3d's draw times),
    // in milliseconds; below 0 when it was not timed. Its draw calls.
    float gpuMs = -1.0f;
    std::vector<DrawCall> draws;
    // What the CPU took for it, in milliseconds (the 2D, drawn on the CPU in
    // a frame taken apart); below 0 when not timed.
    float cpuMs = -1.0f;
    // What it changed: a rectangle of the target and its pixels there after
    // the step, RGBA8, rows packed. Empty when it changed nothing.
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> rgba;
};

/// A picture the frame drew into, and its size.
struct Target
{
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
};

/// A frame taken apart: its pictures, and its steps in the order they ran.
struct Capture
{
    std::vector<Target> targets;
    std::vector<Step> steps;
    bool full = false;  // it grew too big and stopped taking steps
};

#ifdef DEKI_FRAME_DEBUG

/// Takes the next frame drawn whole: the game draws that one frame, running
/// or paused, and pauses on it.
DEKI_RENDERING_API void Request();
/// Lets a game paused on a frame taken go on.
DEKI_RENDERING_API void Continue();
/// Whether a frame has been asked for and not yet taken.
DEKI_RENDERING_API bool Requested();
/// For the render system: whether this frame is the one asked for. It then
/// draws the frame whole and calls BeginFrame and EndFrame around it.
DEKI_RENDERING_API bool TakeRequest();
DEKI_RENDERING_API void BeginFrame();
DEKI_RENDERING_API void EndFrame();
/// Whether a frame is being taken: a step is worth saying only then.
DEKI_RENDERING_API bool Capturing();

/// A step that drew `name` for `object` into `target`, whose pixels are now
/// `pixels`, `width` x `height` in `format`. Kept when it changed them, or
/// always when `always`.
DEKI_RENDERING_API void AddStep(const char* target, const uint8_t* pixels, int32_t width, int32_t height,
                                Deki::ColorFormat format, const char* name, const Deki::Object* object,
                                std::vector<Detail> details = {}, bool always = false);
/// The same for a target held as RGBA8, rows packed.
DEKI_RENDERING_API void AddStepRgba(const char* target, const uint8_t* rgba, int32_t width, int32_t height,
                                    const char* name, const Deki::Object* object, std::vector<Detail> details = {},
                                    bool always = false);

/// What the GPU took for the step just added (Step::gpuMs), and its draw
/// calls.
DEKI_RENDERING_API void TimeLastStep(float ms, std::vector<DrawCall> draws = {});

/// The frame taken, once it is done; false until then. Taking it clears it.
DEKI_RENDERING_API bool TakeCapture(Capture& out);

/// `target` after `last` and every step before it, into `out` (RGBA8, the
/// target's size, rows packed). False when the capture has no such target.
DEKI_RENDERING_API bool Replay(const Capture& capture, const std::string& target, size_t last,
                               std::vector<uint8_t>& out);

/// An object's path from its root, "Camera/Counter".
DEKI_RENDERING_API std::string PathOf(const Deki::Object* object);

/// A capture as bytes, to send over a connection (FrameDebugLink), and
/// back. Unpack is false for bytes that are not one.
DEKI_RENDERING_API void Pack(const Capture& capture, std::vector<uint8_t>& out);
DEKI_RENDERING_API bool Unpack(const uint8_t* bytes, size_t size, Capture& out);

/// Where a frame taken goes as it is taken, for a device that cannot keep
/// it whole or wait to send it (a board on a serial port): each picture and
/// step is handed on as bytes as soon as it is known, its pixels compressed,
/// and nothing of it is kept (TakeCapture has nothing). `end` is true on the
/// last piece, once the frame is done. UnpackStream reads the bytes back.
using StreamSink = void (*)(const uint8_t* bytes, size_t size, bool end, void* user);
/// Sends the frames taken from now on to `sink`; null keeps them again.
DEKI_RENDERING_API void StreamTo(StreamSink sink, void* user);
/// A frame StreamTo sent, all its bytes in order. False when they are not
/// one or are cut short.
DEKI_RENDERING_API bool UnpackStream(const uint8_t* bytes, size_t size, Capture& out);

/// Pixels compressed without loss, as a stream carries them: `width` x
/// `height` RGBA8 pixels, rows `stride` pixels apart, appended to `out`.
/// DecodePixels reads `width` x `height` of them into `out` (RGBA8, rows
/// packed), and says how many bytes it read; 0 when they are cut short.
DEKI_RENDERING_API void EncodePixels(const uint8_t* rgba, int32_t width, int32_t height, size_t stride,
                                     std::vector<uint8_t>& out);
DEKI_RENDERING_API size_t DecodePixels(const uint8_t* bytes, size_t size, int32_t width, int32_t height,
                                       std::vector<uint8_t>& out);

#else

inline void Request()
{
}
inline void Continue()
{
}
inline bool Requested()
{
    return false;
}
inline bool TakeRequest()
{
    return false;
}
inline void BeginFrame()
{
}
inline void EndFrame()
{
}
inline bool Capturing()
{
    return false;
}
inline void AddStep(const char*, const uint8_t*, int32_t, int32_t, Deki::ColorFormat, const char*, const Deki::Object*,
                    std::vector<Detail> = {}, bool = false)
{
}
inline void AddStepRgba(const char*, const uint8_t*, int32_t, int32_t, const char*, const Deki::Object*,
                        std::vector<Detail> = {}, bool = false)
{
}
inline void TimeLastStep(float, std::vector<DrawCall> = {})
{
}
using StreamSink = void (*)(const uint8_t* bytes, size_t size, bool end, void* user);
inline void StreamTo(StreamSink, void*)
{
}

#endif

}  // namespace FrameDebug
}  // namespace DekiRendering
