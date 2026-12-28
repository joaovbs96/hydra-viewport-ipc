// Numbers, colours and prim paths in the app channel's messages. A whole number arrives as an integer, any other as a real.
#pragma once
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/js/value.h>
#include <pxr/usd/sdf/path.h>

#include <cmath>

// False, and *out untouched, for anything but a finite number.
inline bool NumberOf(PXR_NS::JsValue const &v, double *out)
{
    if (!v.IsReal() && !v.IsInt()) return false;
    double const d = v.IsReal() ? v.GetReal() : static_cast<double>(v.GetInt64());
    if (!std::isfinite(d)) return false;
    *out = d;
    return true;
}

// [r, g, b, a]. False, and *out untouched, for anything else.
inline bool ColorOf(PXR_NS::JsValue const &v, PXR_NS::GfVec4f *out)
{
    if (!v.IsArray() || v.GetJsArray().size() != 4) return false;
    PXR_NS::GfVec4f c;
    for (int i = 0; i < 4; ++i) {
        double d = 0;
        if (!NumberOf(v.GetJsArray()[i], &d)) return false;
        c[i] = static_cast<float>(d);
    }
    *out = c;
    return true;
}

// A list of full paths; an empty text names no prim and is left out. False, and *out untouched, for anything else.
inline bool PathsOf(PXR_NS::JsValue const &v, PXR_NS::SdfPathVector *out)
{
    if (!v.IsArray()) return false;
    PXR_NS::SdfPathVector paths;
    for (PXR_NS::JsValue const &e : v.GetJsArray()) {
        if (!e.IsString()) return false;
        std::string const &text = e.GetString();
        if (text.empty()) continue;
        if (text[0] != '/' || !PXR_NS::SdfPath::IsValidPathString(text)) return false;
        paths.push_back(PXR_NS::SdfPath(text));
    }
    *out = paths;
    return true;
}

// The value as JSON can hold it: null for NaN and infinity, which OpenUSD would write as they are.
inline PXR_NS::JsValue Finite(PXR_NS::JsValue const &v)
{
    if (v.IsReal() && !std::isfinite(v.GetReal())) return PXR_NS::JsValue();
    if (v.IsArray()) {
        PXR_NS::JsArray a = v.GetJsArray();
        for (PXR_NS::JsValue &e : a) e = Finite(e);
        return PXR_NS::JsValue(a);
    }
    if (v.IsObject()) {
        PXR_NS::JsObject o = v.GetJsObject();
        for (auto &member : o) member.second = Finite(member.second);
        return PXR_NS::JsValue(o);
    }
    return v;
}
