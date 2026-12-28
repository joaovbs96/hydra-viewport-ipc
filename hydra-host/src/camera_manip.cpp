#include "camera_manip.h"

#include <pxr/base/gf/frustum.h>

#include <algorithm>
#include <cmath>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
constexpr double kOrbitRadians = 0.008;   // per logical pixel: a frame pixel over the window's pixel ratio
constexpr double kMaxPitch = 1.55;        // radians; the view straight down has no up direction
constexpr double kDragZoom = 0.01;        // per logical pixel: the distance changes by e to this power
constexpr double kWheelZoom = 0.0015;     // the same, per unit of the wheel's delta
constexpr double kFrameMargin = 1.15;     // a framed scene does not touch the edges of the view
constexpr double kNearOfDistance = 0.01;  // the near plane, a part of the distance: a nearer one costs depth precision
constexpr double kMinSize = 1e-6;         // scene units, for a scene that is a point
// In sizes of the scene, the diagonal of its bounds.
constexpr double kMinNear = 1e-4, kFarBehindTarget = 10.0;
constexpr double kMinDistance = 1e-3, kMaxDistance = 100.0;
constexpr double kMinStartDistance = 0.1;  // the scene's centre can be beside or behind the first camera
}  // namespace

static GfVec3d ToWorld(GfVec3d const &v, bool zUp) { return zUp ? GfVec3d(v[0], -v[2], v[1]) : v; }
static GfVec3d FromWorld(GfVec3d const &v, bool zUp) { return zUp ? GfVec3d(v[0], v[2], -v[1]) : v; }

void CameraManip::Init(GfMatrix4d const &camToWorld, double fovDeg, GfRange3d const &b, bool zUp)
{
    _zUp = zUp;
    _fov = fovDeg > 0 && fovDeg < 180 ? fovDeg : CameraPose().fov;  // a camera without a focal length has no usable one
    _size = b.IsEmpty() ? 1.0 : std::max(b.GetSize().GetLength(), kMinSize);
    GfVec3d eye = camToWorld.ExtractTranslation();
    GfVec3d fwd = camToWorld.TransformDir(GfVec3d(0, 0, -1)).GetNormalized();
    GfVec3d center = b.IsEmpty() ? GfVec3d(0) : b.GetMidpoint();
    _dist = std::max((center - eye) * fwd, _size * kMinStartDistance);
    _target = eye + fwd * _dist;
    GfVec3d o = FromWorld(eye - _target, zUp) / _dist;
    _pitch = std::asin(std::clamp(o[1], -1.0, 1.0));
    _yaw = std::atan2(o[0], o[2]);
}

void CameraManip::FrameAll(GfRange3d const &b)
{
    if (b.IsEmpty()) return;
    _size = std::max(b.GetSize().GetLength(), kMinSize);
    _target = b.GetMidpoint();
    _dist = _size * 0.5 / std::tan(_fov * M_PI / 360.0) * kFrameMargin;
}

GfVec3d CameraManip::Eye() const
{
    GfVec3d o(std::cos(_pitch) * std::sin(_yaw), std::sin(_pitch), std::cos(_pitch) * std::cos(_yaw));
    return _target + ToWorld(o, _zUp) * _dist;
}

GfMatrix4d CameraManip::View() const
{
    GfMatrix4d v;
    v.SetLookAt(Eye(), _target, ToWorld(GfVec3d(0, 1, 0), _zUp));
    return v;
}

GfMatrix4d CameraManip::Proj(double aspect) const
{
    const double nearC = std::max(_dist * kNearOfDistance, _size * kMinNear);
    const double farC = _dist + _size * kFarBehindTarget;
    GfFrustum fr;
    fr.SetPerspective(_fov, aspect, nearC, farC);
    return fr.ComputeProjectionMatrix();
}

bool CameraManip::Handle(hvp::Event const &e, int frameHeight, double dpr)
{
    using K = hvp::InputKind;
    if (e.type != hvp::EventType::Input) return false;
    switch (e.inputKind) {
    case K::PointerDown:
        _lx = e.x; _ly = e.y;
        _mode = e.button == 1 ? Pan : e.button == 2 ? Dolly : (e.mods & 1) ? Pan : Orbit;
        return false;
    case K::PointerUp:
    case K::PointerLeave:
        _mode = None;
        return false;
    case K::PointerMove: {
        if (_mode == None || !e.buttons) { _mode = None; return false; }
        const double dx = e.x - _lx, dy = e.y - _ly;
        _lx = e.x; _ly = e.y;
        if (dx == 0 && dy == 0) return false;
        // A pan follows the picture and counts frame pixels; a turn and a zoom follow the hand at any pixel ratio.
        if (_mode == Orbit) {
            _yaw -= dx / dpr * kOrbitRadians;
            _pitch = std::clamp(_pitch + dy / dpr * kOrbitRadians, -kMaxPitch, kMaxPitch);
        } else if (_mode == Pan) {
            const double s = 2.0 * _dist * std::tan(_fov * M_PI / 360.0) / std::max(frameHeight, 1);
            GfMatrix4d inv = View().GetInverse();
            _target += inv.TransformDir(GfVec3d(-dx * s, dy * s, 0));
        } else {
            _dist = std::clamp(_dist * std::exp(dy / dpr * kDragZoom), _size * kMinDistance, _size * kMaxDistance);
        }
        return true;
    }
    case K::Wheel:
        _dist = std::clamp(_dist * std::exp(e.dy * kWheelZoom), _size * kMinDistance, _size * kMaxDistance);
        return true;
    default: return false;
    }
}
