#ifndef DATASYSTEM_ALLOCATOR_FACTORY_H
#define DATASYSTEM_ALLOCATOR_FACTORY_H

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "datasystem/buffer_allocator.h"
#include "datasystem/plugin/plugin_loader.h"
#include "datasystem/status.h"
#include "datasystem/storage_allocator.h"

namespace datasystem::v2 {

// Allocator implementations share an initialization convention, not a public base class.
template<class Product>
struct AllocatorFactory : plugin::PluginFactory<Product, uint64_t, const std::string &> {
    /// @param[in] capacity Byte limit, interpreted by the selected allocator.
    /// @param[in] extraArgs JSON object passed unchanged to Initialize.
    /// @param[out] out Empty temporary. A failed instance is destroyed before return.
    /// @return Original initialization status.
    template<class Impl>
    static Status Construct(uint64_t capacity, const std::string &extraArgs, std::unique_ptr<Product> &out)
    {
        auto tmp = std::make_unique<Impl>();
        Status rc = tmp->Initialize(capacity, extraArgs);
        if (rc.IsOk()) {
            out = std::move(tmp);
        }
        return rc;
    }
};

struct BufferAllocatorFactory : AllocatorFactory<BufferAllocator> {
    static constexpr char id[] = "datasystem.buffer_allocator/1";
};

struct StorageAllocatorFactory : AllocatorFactory<StorageAllocator> {
    static constexpr char id[] = "datasystem.storage_allocator/1";
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_ALLOCATOR_FACTORY_H
