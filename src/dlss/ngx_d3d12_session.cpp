#include "dlss/ngx_d3d12_session.hpp"

#include <d3d12.h>

#include <mutex>

namespace fallout76::dlssFrameGen::ngxD3D12Session {
namespace {

struct Session final {
    ID3D12Device* device = nullptr;
    unsigned int users = 0;
};

std::mutex sessionMutex;
// one adapter, so one device in practice; a second device gets its own entry
Session sessions[2];

}

NVSDK_NGX_Result acquire(ID3D12Device* device, const char* projectId,
    const char* engineVersion, const wchar_t* dataDirectory,
    const NVSDK_NGX_FeatureCommonInfo* information) noexcept
{
    if (device == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    std::lock_guard lock(sessionMutex);
    Session* freeSession = nullptr;
    for (Session& session : sessions) {
        if (session.users != 0 && session.device == device) {
            ++session.users;
            return NVSDK_NGX_Result_Success;
        }
        if (session.users == 0 && freeSession == nullptr)
            freeSession = &session;
    }
    if (freeSession == nullptr)
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    const NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(projectId,
        NVSDK_NGX_ENGINE_TYPE_CUSTOM, engineVersion, dataDirectory, device, information,
        NVSDK_NGX_Version_API);
    // NVSDK_NGX_SUCCEED compares an unsigned mask with the enum, which -Wsign-compare rejects
    if ((static_cast<unsigned int>(result) & 0xFFF00000U) != static_cast<unsigned int>(NVSDK_NGX_Result_Fail)) {
        freeSession->device = device;
        freeSession->users = 1;
    }
    return result;
}

void release(ID3D12Device* device) noexcept
{
    if (device == nullptr)
        return;
    std::lock_guard lock(sessionMutex);
    for (Session& session : sessions) {
        if (session.users == 0 || session.device != device)
            continue;
        if (--session.users == 0) {
            static_cast<void>(NVSDK_NGX_D3D12_Shutdown1(device));
            session.device = nullptr;
        }
        return;
    }
}

}
