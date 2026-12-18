#pragma once

#include <api/include/ffx_api.h>

namespace fallout76::dlssFrameGen {

struct FsrApi final {
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

}
