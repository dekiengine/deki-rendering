#include "DevTweaks.h"

#if defined(DEKI_DEVELOPMENT) && !defined(DEKI_EDITOR)

#include <deki/Component.h>
#include <deki/Engine.h>
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/SceneSystem.h>
#include <deki/TypeId.h>
#include <deki/reflection/ComponentRegistry.h>
#include <deki/reflection/Property.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace DekiRendering
{
namespace DevTweaks
{

namespace
{

Deki::Object* FindByPath(const std::string& path)
{
    const Deki::Scene* scene = Deki::Engine::GetInstance().GetSceneSystem().GetRootScene();
    if (!scene || path.empty())
    {
        return nullptr;
    }
    Deki::Object* at = nullptr;
    size_t start = 0;
    for (;;)
    {
        const size_t slash = path.find('/', start);
        const std::string name = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        Deki::Object* next = nullptr;
        const std::vector<Deki::Object*>& among = at ? at->GetChildren() : scene->GetObjects();
        for (Deki::Object* obj : among)
        {
            if ((at || !obj->GetParent()) && obj->GetName() == name)
            {
                next = obj;
                break;
            }
        }
        if (!next)
        {
            return nullptr;
        }
        at = next;
        if (slash == std::string::npos)
        {
            return at;
        }
        start = slash + 1;
    }
}

/// Writes `value` into the field as its type keeps it; false for a type that
/// is not a number.
bool WriteNumber(uint8_t* at, const Deki::FieldRef& field, double value)
{
    using T = Deki::PropertyType;
    const long long whole = static_cast<long long>(value);
    switch (static_cast<T>(field.type))
    {
        case T::Int8: *reinterpret_cast<int8_t*>(at) = static_cast<int8_t>(whole); return true;
        case T::Int16: *reinterpret_cast<int16_t*>(at) = static_cast<int16_t>(whole); return true;
        case T::Int32: *reinterpret_cast<int32_t*>(at) = static_cast<int32_t>(whole); return true;
        case T::Int64: *reinterpret_cast<int64_t*>(at) = static_cast<int64_t>(whole); return true;
        case T::UInt8: *reinterpret_cast<uint8_t*>(at) = static_cast<uint8_t>(whole); return true;
        case T::UInt16: *reinterpret_cast<uint16_t*>(at) = static_cast<uint16_t>(whole); return true;
        case T::UInt32: *reinterpret_cast<uint32_t*>(at) = static_cast<uint32_t>(whole); return true;
        case T::UInt64: *reinterpret_cast<uint64_t*>(at) = static_cast<uint64_t>(whole); return true;
        case T::Float: *reinterpret_cast<float*>(at) = static_cast<float>(value); return true;
        case T::Double: *reinterpret_cast<double*>(at) = value; return true;
        case T::Bool: *reinterpret_cast<bool*>(at) = whole != 0; return true;
        case T::Enum:
            if (field.enumSize == 1)
            {
                *at = static_cast<uint8_t>(whole);
            }
            else if (field.enumSize == 2)
            {
                *reinterpret_cast<uint16_t*>(at) = static_cast<uint16_t>(whole);
            }
            else
            {
                *reinterpret_cast<uint32_t*>(at) = static_cast<uint32_t>(whole);
            }
            return true;
        default: return false;
    }
}

// The line's words, split at spaces; a word in double quotes keeps its
// spaces, for an object's name ("Root/Time of Day").
std::vector<std::string> WordsOf(const std::string& line)
{
    std::vector<std::string> words;
    size_t at = 0;
    while (at < line.size())
    {
        if (line[at] == ' ' || line[at] == '	')
        {
            ++at;
            continue;
        }
        const bool quoted = line[at] == '"';
        const size_t from = quoted ? at + 1 : at;
        const size_t end = quoted ? line.find('"', from) : line.find_first_of(" 	", from);
        const size_t to = end == std::string::npos ? line.size() : end;
        words.push_back(line.substr(from, to - from));
        at = end == std::string::npos ? line.size() : end + 1;
    }
    return words;
}

}  // namespace

Result Apply(const std::string& line, std::string& said)
{
    const std::vector<std::string> parts = WordsOf(line);
    const size_t words = parts.size();
    const std::string none;
    const std::string& word = words > 0 ? parts[0] : none;
    const char* path = words > 1 ? parts[1].c_str() : "";
    const char* component = words > 2 ? parts[2].c_str() : "";
    const char* field = words > 3 ? parts[3].c_str() : "";
    const double value = words > 4 ? std::strtod(parts[4].c_str(), nullptr) : 0.0;
    if (words >= 2 && word == "fps")
    {
        const long fps = std::strtol(path, nullptr, 10);
        // The engine reads 0 as its default, 30: no limit is a rate no
        // display reaches, so the panel's refresh sets the pace.
        Deki::Engine::GetInstance().SetTargetFPS(fps <= 0 ? 1000u : static_cast<uint32_t>(fps));
        said = fps <= 0 ? std::string("no frame rate limit (the panel's refresh sets the pace)")
                        : "the frame rate aimed for is " + std::to_string(fps);
        return Result::Done;
    }
    // move, turn and where need the third axis: a build without it (a 2D
    // board's) has no z or rotation about x and y to set or say.
#ifdef DEKI_TRANSFORM_3D
    // move <path> x y z: puts the object there in the world.
    if (word == "move" && words == 5)
    {
        const float to[3] = { std::strtof(parts[2].c_str(), nullptr), std::strtof(parts[3].c_str(), nullptr),
                              std::strtof(parts[4].c_str(), nullptr) };
        Deki::Object* obj = FindByPath(path);
        if (!obj)
        {
            said = std::string("no object ") + path;
            return Result::NotYet;
        }
        obj->SetWorldPosition(to[0], to[1]);
        obj->SetZ(to[2]);
        char text[96];
        std::snprintf(text, sizeof(text), "moved %s to %g %g %g", path, to[0], to[1], to[2]);
        said = text;
        return Result::Done;
    }
    // turn <path> x y: its rotation about x and y, in radians (a camera's
    // pitch and yaw).
    if (word == "turn" && words == 4)
    {
        Deki::Object* obj = FindByPath(path);
        if (!obj)
        {
            said = std::string("no object ") + path;
            return Result::NotYet;
        }
        obj->SetRotationX(std::strtof(parts[2].c_str(), nullptr));
        obj->SetRotationY(std::strtof(parts[3].c_str(), nullptr));
        said = std::string("turned ") + path;
        return Result::Done;
    }
    // where <path>: where it is in the world and how it is turned, as the
    // numbers move and turn take, so a view can be found again.
    if (word == "where" && words == 2)
    {
        Deki::Object* obj = FindByPath(path);
        if (!obj)
        {
            said = std::string("no object ") + path;
            return Result::NotYet;
        }
        char text[160];
        std::snprintf(text, sizeof(text), "move %s %.9g %.9g %.9g; turn %s %.9g %.9g", path, obj->GetWorldX(),
                      obj->GetWorldY(), obj->GetWorldZ(), path, obj->GetRotationX(), obj->GetRotationY());
        said = text;
        return Result::Done;
    }
// DEKI_TRANSFORM_3D
#endif
    const bool hide = word == "hide";
    const bool show = word == "show";
    const bool set = word == "set" && words == 5;
    if (words < 2 || (!hide && !show && !set))
    {
        said = "not understood: " + line;
        return Result::Failed;
    }
    Deki::Object* obj = FindByPath(path);
    if (!obj)
    {
        said = std::string("no object ") + path;
        return Result::NotYet;
    }
    if (hide || show)
    {
        obj->SetActive(show);
        said = std::string(show ? "showed " : "hid ") + path;
        return Result::Done;
    }
    const uint32_t type = Deki::HashString(component);
    Deki::Component* target = nullptr;
    for (Deki::Component* comp : obj->GetComponents())
    {
        if (comp->GetType() == type)
        {
            target = comp;
            break;
        }
    }
    if (!target)
    {
        said = std::string(path) + " has no " + component;
        return Result::Failed;
    }
    // A vector's part by its letter: shaderParams.y.
    std::string name = field;
    int part = -1;
    if (name.size() > 2 && name[name.size() - 2] == '.')
    {
        part = name.back() == 'x' ? 0 : (name.back() == 'y' ? 1 : (name.back() == 'z' ? 2 : -1));
        name.resize(name.size() - 2);
    }
    const Deki::FieldRef* ref = Deki::ComponentRegistry::Instance().FindField(type, Deki::HashString(name.c_str()));
    bool written = false;
    if (ref && part >= 0)
    {
        using T = Deki::PropertyType;
        const T kind = static_cast<T>(ref->type);
        if ((kind == T::Vector3 && part < 3) || (kind == T::Vector2 && part < 2))
        {
            reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(target) + ref->offset)[part] =
                static_cast<float>(value);
            written = true;
        }
    }
    else if (ref)
    {
        written = WriteNumber(reinterpret_cast<uint8_t*>(target) + ref->offset, *ref, value);
    }
    if (!written)
    {
        said = std::string(component) + " has no number field " + field;
        return Result::Failed;
    }
    char text[64];
    std::snprintf(text, sizeof(text), " = %g", value);
    said = std::string(path) + " " + component + " " + field + text;
    return Result::Done;
}

}  // namespace DevTweaks
}  // namespace DekiRendering

#endif
