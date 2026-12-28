// Orbit, pan and dolly camera, driven by the viewport surface's input events.
// Left drag orbits, middle drag or shift+left pans, right drag and wheel dolly, F frames everything.
#pragma once
#include "hydra_viewport_producer.h"

#include <pxr/pxr.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/range3d.h>
#include <pxr/base/gf/vec3d.h>

// The manipulator's state: the orbit centre, the angles around it in radians, the look distance and the vertical fov.
struct CameraPose {
    PXR_NS::GfVec3d target{0, 0, 0};
    double yaw = 0, pitch = 0, distance = 1, fov = 40;
};

class CameraManip {
public:
    // Starts from a camera (camera to world), looking at the depth of the bounds' centre.
    void Init(PXR_NS::GfMatrix4d const &camToWorld, double fovVerticalDeg, PXR_NS::GfRange3d const &bounds, bool zUp);
    void FrameAll(PXR_NS::GfRange3d const &bounds);
    // True when the camera changed. `dpr`: the window's device pixel ratio.
    bool Handle(hvp::Event const &e, int frameHeight, double dpr);
    CameraPose Pose() const { return {_target, _yaw, _pitch, _dist, _fov}; }
    // Taken as it is; the stage's up axis and size stay those of Init.
    void SetPose(CameraPose const &p) { _target = p.target; _yaw = p.yaw; _pitch = p.pitch; _dist = p.distance; _fov = p.fov; }
    PXR_NS::GfMatrix4d View() const;
    PXR_NS::GfMatrix4d Proj(double aspect) const;

private:
    PXR_NS::GfVec3d Eye() const;
    PXR_NS::GfVec3d _target{0, 0, 0};
    double _yaw = 0, _pitch = 0.3, _dist = 1, _size = 1, _fov = CameraPose().fov;
    bool _zUp = false;
    // Drag state.
    enum Mode { None, Orbit, Pan, Dolly } _mode = None;
    float _lx = 0, _ly = 0;
};
