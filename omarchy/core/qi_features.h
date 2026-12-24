// Feature-flag merge and ozone platform resolution for Qi's command line.
//
// Chromium crashes if --disable-features is passed twice. Names are
// appended to the single comma list, once each.
#pragma once

#include <string>

namespace qi {

// Adds OverlayScrollbar (and the flash companions) to a comma-separated
// enable-features value. A name already present is left alone.
std::string WithOverlayScrollbars(const std::string& existing);

// Resolves the effective Chromium ozone platform from an explicit CLI/flags
// value (if any), WAYLAND_DISPLAY presence, and QI_X11 override.
std::string ResolveOzonePlatform(const std::string& explicit_platform,
                                 bool has_wayland_display,
                                 bool force_x11);

// Adds WebRTCPipeWireCapturer to enable-features when running on Wayland,
// unless it is already present in enable-features or explicitly listed in
// disable-features.
std::string WithWaylandMediaFeatures(const std::string& existing_enable,
                                     const std::string& existing_disable,
                                     bool is_wayland);

}  // namespace qi
