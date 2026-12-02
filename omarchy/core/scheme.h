#pragma once

#include "include/cef_request_context.h"

namespace qi {

// Registers qi:// scheme handler on the given request context (or global context).
// Serves:
//   qi://ui/<asset>                  -> bundled HTML/CSS/JS/SVG from <exe_dir>/ui/
//   qi://favicon?p=<prof>&u=<url>    -> real Chrome favicon bytes from Favicons DB
//   qi://ext-icon/<prof>/<ext_id>    -> real Chrome extension icon PNG
//   qi://avatar/<root_id>/<prof>     -> real Google Profile Picture PNG
void RegisterQiSchemeHandlers(CefRefPtr<CefRequestContext> ctx);

}  // namespace qi
