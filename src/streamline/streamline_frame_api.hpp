#pragma once

#include "streamline/streamline_runtime.hpp"

#pragma warning(push, 0)
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#pragma warning(pop)

namespace fallout76::dlssFrameGen {

// module has to stay loaded until all frames are done and FG is off
struct StreamlineFrameApi final {
    StreamlineFeatureSupport support;
    PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
    PFun_slSetTagForFrame* setTagForFrame = nullptr;
    PFun_slSetConstants* setConstants = nullptr;
    PFun_slEvaluateFeature* evaluateFeature = nullptr;
    PFun_slDLSSGSetOptions* setFrameGenerationOptions = nullptr;
    PFun_slDLSSGGetState* getFrameGenerationState = nullptr;
    PFun_slReflexSetOptions* setReflexOptions = nullptr;
    PFun_slReflexGetState* getReflexState = nullptr;
    PFun_slReflexSleep* reflexSleep = nullptr;
    PFun_slPCLSetMarker* setPclMarker = nullptr;
};

}
