// A CameraPose as the app channel carries it: {target: [x, y, z], yaw, pitch, distance, fov}.
#pragma once
#include "camera_manip.h"
#include "js_values.h"

inline PXR_NS::JsValue JsOfPose(CameraPose const &p)
{
    using PXR_NS::JsValue;
    PXR_NS::JsObject o;
    o["target"] = JsValue(PXR_NS::JsArray{JsValue(p.target[0]), JsValue(p.target[1]), JsValue(p.target[2])});
    o["yaw"] = JsValue(p.yaw);
    o["pitch"] = JsValue(p.pitch);
    o["distance"] = JsValue(p.distance);
    o["fov"] = JsValue(p.fov);
    return JsValue(o);
}

// False, and *out untouched, when a part is missing or no camera can have it.
inline bool PoseOfJson(PXR_NS::JsValue const &v, CameraPose *out)
{
    if (!v.IsObject()) return false;
    PXR_NS::JsObject const &o = v.GetJsObject();
    auto part = [&](char const *key, double *d) {
        auto const it = o.find(key);
        return it != o.end() && NumberOf(it->second, d);
    };
    CameraPose p;
    auto const t = o.find("target");
    if (t == o.end() || !t->second.IsArray() || t->second.GetJsArray().size() != 3) return false;
    for (int i = 0; i < 3; ++i)
        if (!NumberOf(t->second.GetJsArray()[i], &p.target[i])) return false;
    if (!part("yaw", &p.yaw) || !part("pitch", &p.pitch) || !part("distance", &p.distance) || !part("fov", &p.fov)) return false;
    if (!(p.distance > 0 && p.fov > 0 && p.fov < 180)) return false;
    *out = p;
    return true;
}
