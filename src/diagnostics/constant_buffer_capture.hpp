#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <span>

namespace fallout76::dlssFrameGen::diagnostics {

// only bytes written during this capture are reported; COM refs stop a released
// buffer's address being reused for something else
class ConstantBufferCapture final {
public:
    static constexpr std::size_t maximumBytes = 4096;

    void clear() noexcept
    {
        for (CachedBuffer& cached : cached_) {
            cached.resource.Reset();
            cached.byteCount = 0;
        }
        mapped_ = {};
        next_ = 0;
    }

    void rememberMap(ID3D11Resource* resource, UINT subresource,
        const void* bytes, std::size_t byteCount) noexcept
    {
        if (resource == nullptr || bytes == nullptr || byteCount == 0 || byteCount > maximumBytes)
            return;
        for (MappedBuffer& entry : mapped_) {
            if (entry.resource != nullptr &&
                (entry.resource.Get() != resource || entry.subresource != subresource))
                continue;
            entry.resource = resource;
            entry.subresource = subresource;
            entry.bytes = bytes;
            entry.byteCount = byteCount;
            return;
        }
    }

    void saveMap(ID3D11Resource* resource, UINT subresource) noexcept
    {
        for (MappedBuffer& mapped : mapped_) {
            if (mapped.resource.Get() != resource || mapped.subresource != subresource)
                continue;
            CachedBuffer* destination = nullptr;
            for (CachedBuffer& cached : cached_) {
                if (cached.resource.Get() == resource) {
                    destination = &cached;
                    break;
                }
            }
            if (destination == nullptr)
                destination = &cached_[next_++ % cached_.size()];
            destination->resource = resource;
            destination->byteCount = mapped.byteCount;
            std::memcpy(destination->bytes.data(), mapped.bytes, mapped.byteCount);
            mapped = {};
            return;
        }
    }

    [[nodiscard]] std::span<const std::byte> bytes(ID3D11Resource* resource) const noexcept
    {
        for (const CachedBuffer& cached : cached_) {
            if (cached.resource.Get() == resource && cached.byteCount != 0)
                return {cached.bytes.data(), cached.byteCount};
        }
        return {};
    }

private:
    struct CachedBuffer {
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        std::array<std::byte, maximumBytes> bytes{};
        std::size_t byteCount = 0;
    };
    struct MappedBuffer {
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        UINT subresource = 0;
        const void* bytes = nullptr;
        std::size_t byteCount = 0;
    };
    std::array<CachedBuffer, 64> cached_{};
    std::array<MappedBuffer, 16> mapped_{};
    std::size_t next_ = 0;
};

}
