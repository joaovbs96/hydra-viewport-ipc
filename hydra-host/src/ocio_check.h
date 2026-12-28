// OpenColorIO checks for the openColorIO display transform of HdxColorCorrectionTask.
// The task reads the same current config ($OCIO); these say what it can apply before it is asked.
#pragma once
#include <string>
#include <vector>

struct OcioView { std::string name; bool usable = false; std::string why; };
struct OcioDisplayView { std::string display, view; };
struct OcioDisplay { std::string name; std::vector<OcioView> views; };
struct OcioViewNames { std::string name, defaultView; std::vector<std::string> views; };
struct OcioViewList { std::string defaultDisplay; std::vector<OcioViewNames> displays; };
// What to hand to the task, in the config that is current after OcioShow.
struct OcioShown { std::string display, view, colorspace; };

// Makes a view of `config` (a file or URI; empty: the config the process started with) showable for pictures in
// `colorspace` and makes its config current. Empty names mean the config's defaults. A view that needs 1D or 2D
// tables is baked, in memory, into a log shaper and one 3D table. False with a reason when it cannot be shown.
bool OcioShow(std::string const &config, std::string const &display, std::string const &view,
              std::string const &colorspace, OcioShown *out, std::string *why);
// The displays and views of `config` (as for OcioShow), names only. False with a reason when it cannot be read.
bool OcioViews(std::string const &config, OcioViewList *out, std::string *why);
// Makes the config the process started with current again.
void OcioRestore();

// The $OCIO value; empty means HdxColorCorrectionTask ignores the openColorIO mode.
std::string OcioConfigName();
// Every display and view of the current config, each checked with OcioUsable for `colorspace`.
std::vector<OcioDisplay> OcioDisplays(std::string const &colorspace);
// False with a reason when the names are unknown or the transform's GPU shader needs 1D/2D LUT
// textures, which OpenUSD's colour correction does not bind (a Tf coding error and a black frame).
bool OcioUsable(std::string const &display, std::string const &view, std::string const &colorspace, std::string *why);
// A display and view without 1D/2D LUT textures, for the modes other than openColorIO: the task prepares the textures
// of a view in every mode, and OpenUSD 26.11 reads an RGB one beyond its end. Empty without $OCIO.
OcioDisplayView OcioPlainView();
