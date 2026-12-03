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

}  // namespace

Result Apply(const std::string& line, std::string& said)
{
    char word[16] = {}, path[256] = {}, component[128] = {}, field[64] = {};
    double value = 0.0;
    const int words = std::sscanf(line.c_str(), "%15s %255s %127s %63s %lf", word, path, component, field, &value);
    if (words >= 2 && std::strcmp(word, "fps") == 0)
    {
        const long fps = std::strtol(path, nullptr, 10);
        // The engine reads 0 as its default, 30: no limit is a rate no
        // display reaches, so the panel's refresh sets the pace.
        Deki::Engine::GetInstance().SetTargetFPS(fps <= 0 ? 1000u : static_cast<uint32_t>(fps));
        said = fps <= 0 ? std::string("no frame rate limit (the panel's refresh sets the pace)")
                        : "the frame rate aimed for is " + std::to_string(fps);
        return Result::Done;
    }
    // move <path> x y z: puts the object there in the world.
    float to[3] = {};
    if (std::strcmp(word, "move") == 0 && std::sscanf(line.c_str(), "%*15s %*255s %f %f %f", &to[0], &to[1], &to[2]) == 3)
    {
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
    const bool hide = std::strcmp(word, "hide") == 0;
    const bool show = std::strcmp(word, "show") == 0;
    const bool set = std::strcmp(word, "set") == 0 && words == 5;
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
    const Deki::FieldRef* ref = Deki::ComponentRegistry::Instance().FindField(type, Deki::HashString(field));
    if (!ref || !WriteNumber(reinterpret_cast<uint8_t*>(target) + ref->offset, *ref, value))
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
