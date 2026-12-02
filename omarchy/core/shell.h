#pragma once

#include <string>

#include "include/cef_browser.h"
#include "include/cef_command_line.h"

namespace qi {

// Shell lifecycle and cross-window coordination (declared in qi.h as well).
void InitShellSystem();
void ShutdownShellSystem();
void BroadcastThemeChange();

}  // namespace qi
