#pragma once

// Changes to a running game, for measuring what its parts cost without
// building it again: a development build (DEKI_DEVELOPMENT) takes them from
// the editor over the Frame Debugger's link (FrameDebugLink.h), or from a
// file a platform reads at start (the RG40XX H's "overrides").
//
// One change a line:
//
//   hide <path>                              the object is made inactive
//   show <path>                              and active again
//   move <path> <x> <y> <z>                  the object is put there in the
//                                            world (a 3D build's, as are
//                                            turn and where)
//   set <path> <Component> <field> <number>  a number, bool (0 or 1) or
//                                            enum (its value) field
//   fps <number>                             the frame rate the main loop
//                                            aims for; 0 for no limit
//
// A path is the object's name and its parents', from the scene's top, with
// '/' between ("Root/Ground/Objects"); a component is its full class name
// ("Deki3D::Mesh3DSettings").

#include "DekiRenderingPackage.h"

#include <string>

namespace DekiRendering
{
namespace DevTweaks
{

enum class Result
{
    Done,
    NotYet,  // the object is not in the scene (yet): try again as the scene loads
    Failed,  // not a change it understands, or not one that can be made
};

#if defined(DEKI_DEVELOPMENT) && !defined(DEKI_EDITOR)
/// Applies one line; `said` gets what was done or why not.
DEKI_RENDERING_API Result Apply(const std::string& line, std::string& said);
#else
inline Result Apply(const std::string&, std::string& said)
{
    said = "changes to a running game are taken by a development build only";
    return Result::Failed;
}
#endif

}  // namespace DevTweaks
}  // namespace DekiRendering
