#include "upscaling/super_resolution_backend.hpp"

#include "dlss/dlss_d3d11.hpp"
#include "upscaling/fsr_upscaler.hpp"
#include "upscaling/xess_upscaler.hpp"

namespace fallout76::dlssFrameGen {

std::unique_ptr<SuperResolutionBackend> createSuperResolutionBackend(UpscalingProvider provider)
{
    switch (provider) {
    case UpscalingProvider::fsr: return std::make_unique<FsrUpscaler>();
    case UpscalingProvider::xess: return std::make_unique<XessUpscaler>();
    default: return std::make_unique<DlssD3D11>();
    }
}

}
