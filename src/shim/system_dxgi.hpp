#pragma once

#include <Windows.h>
#include <dxgi1_6.h>

#include <mutex>

namespace fallout76::dlssFrameGen {

using CreateDxgiFactory2Proc = HRESULT(WINAPI*)(UINT, REFIID, void**);

class SystemDxgi final {
public:
    static SystemDxgi& instance() noexcept;

    [[nodiscard]] HRESULT createFactory2(UINT flags, REFIID interfaceId, void** factory) noexcept;

private:
    SystemDxgi() = default;

    void load() noexcept;

    std::mutex loadMutex_;
    HMODULE module_ = nullptr;
    CreateDxgiFactory2Proc createFactory2_ = nullptr;
};

}
