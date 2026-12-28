// The free camera's pose through the manipulator and through JSON: what is read back is what was set, exactly.
// The numbers, colours and prim paths of the app channel's messages.
#include "camera_pose.h"

#include <pxr/base/gf/rotation.h>
#include <pxr/base/js/json.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

PXR_NAMESPACE_USING_DIRECTIVE

static int failed = 0;
static void Check(bool ok, char const *what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failed;
}

static hvp::Event Input(hvp::InputKind kind, float x, float y, uint32_t buttons = 0, float dy = 0, uint8_t button = 0)
{
    hvp::Event e{};
    e.type = hvp::EventType::Input;
    e.inputKind = kind;
    e.x = x; e.y = y; e.dy = dy;
    e.button = button; e.buttons = buttons;
    return e;
}

int main()
{
    GfRange3d const bounds(GfVec3d(-3, -1, -2), GfVec3d(5, 4, 7));
    for (bool zUp : {false, true}) {
        GfMatrix4d start(1.0);
        start.SetRotate(GfRotation(GfVec3d(1, 0, 0), zUp ? 90 : 0));
        CameraManip moved;
        moved.Init(start, 40, bounds, zUp);
        moved.FrameAll(bounds);
        // Turned, panned and zoomed, as a user's drags and wheel leave it.
        for (uint8_t button : {0, 1}) {
            moved.Handle(Input(hvp::InputKind::PointerDown, 10, 10, 1, 0, button), 480, 1.25);
            moved.Handle(Input(hvp::InputKind::PointerMove, 137, 61, 1), 480, 1.25);
            moved.Handle(Input(hvp::InputKind::PointerUp, 137, 61), 480, 1.25);
        }
        moved.Handle(Input(hvp::InputKind::Wheel, 0, 0, 0, -73), 480, 1.25);

        std::string const text = JsWriteToString(JsOfPose(moved.Pose()));
        CameraPose read;
        Check(PoseOfJson(JsParseString(text), &read), "the written pose is read");
        CameraManip other;
        other.Init(start, 55, bounds, zUp);
        other.SetPose(read);
        CameraPose const a = moved.Pose(), b = other.Pose();
        Check(a.target == b.target && a.yaw == b.yaw && a.pitch == b.pitch && a.distance == b.distance && a.fov == b.fov,
              "a set pose reads back exactly");
        Check(other.View() == moved.View() && other.Proj(1.5) == moved.Proj(1.5), "and gives the same camera");
    }
    for (double bad : {0.0, 180.0, std::nan("")}) {
        CameraManip cam;
        cam.Init(GfMatrix4d(1.0), bad, bounds, false);
        cam.FrameAll(bounds);
        Check(cam.Pose().fov == 40 && std::isfinite(cam.Pose().distance), "an impossible field of view is not taken over");
    }
    CameraPose kept;
    kept.distance = 3;
    for (char const *bad : {"true", "{}", "{\"target\":[0,0],\"yaw\":0,\"pitch\":0,\"distance\":1,\"fov\":40}",
                            "{\"target\":[0,0,0],\"yaw\":0,\"pitch\":0,\"distance\":0,\"fov\":40}"})
        Check(!PoseOfJson(JsParseString(bad), &kept) && kept.distance == 3, "an incomplete or impossible pose is refused");
    Check(PoseOfJson(JsParseString("{\"target\":[1,2,3],\"yaw\":0,\"pitch\":0,\"distance\":2,\"fov\":40}"), &kept) &&
              kept.target == GfVec3d(1, 2, 3) && kept.distance == 2,
          "whole numbers are numbers");

    GfVec4f color(0.5f);
    Check(ColorOf(JsParseString("[1, 0.25, 0, 1]"), &color) && color == GfVec4f(1, 0.25f, 0, 1), "a colour has whole numbers and decimals");
    for (char const *bad : {"[1, 1, 0]", "[1, 1, 0, \"1\"]", "[1, 1, 0, NaN]", "1", "{}"})
        Check(!ColorOf(JsParseString(bad), &color) && color == GfVec4f(1, 0.25f, 0, 1), "what is no colour is refused");

    SdfPathVector paths;
    Check(PathsOf(JsParseString("[\"/World/Box\", \"\", \"/A\"]"), &paths) && paths == SdfPathVector{SdfPath("/World/Box"), SdfPath("/A")}, "a list of paths");
    for (char const *bad : {"[\"/B\", \"/a b\"]", "[\"Box\"]", "[1]", "\"/Box\"", "null"})
        Check(!PathsOf(JsParseString(bad), &paths) && paths.size() == 2, "what is no list of paths is refused");
    Check(PathsOf(JsParseString("[]"), &paths) && paths.empty(), "an empty list is one too");

    JsObject odd;
    odd["bounds"] = JsValue(JsArray{JsValue(-INFINITY), JsValue(1.5)});
    odd["n"] = JsValue(JsObject{{"nan", JsValue(std::nan(""))}, {"two", JsValue(2)}});
    std::string text = JsWriteToString(Finite(JsValue(odd)));
    text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c); }), text.end());
    Check(text == "{\"bounds\":[null,1.5],\"n\":{\"nan\":null,\"two\":2}}", "a message has no numbers that JSON cannot hold");
    return failed ? 1 : 0;
}
