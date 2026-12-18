#pragma once

#include "xscal/plugin_api.h"

namespace fallout76::dlssFrameGen {

#if defined(FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS)
void setHostLog(const XScalHost*) noexcept;
#else
inline void setHostLog(const XScalHost*) noexcept {}
#endif

}
