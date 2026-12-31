#include "datasystem/allocator/buffer/allocators.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>

#include "datasystem/allocator/factory.h"
#include "datasystem/buffer_allocator.h"
#include "datasystem/plugin/plugin_export.h"
#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

using CreatePool = Status (*)(BufferAllocator::Type, uint64_t, const std::string &, std::unique_ptr<BufferAllocator> &);
static_assert(std::is_same_v<decltype(&BufferAllocator::Create), CreatePool>);
static_assert(std::is_same_v<decltype(&BufferAllocator::Describe), MemoryDesc (BufferAllocator::*)() const>);
static_assert(std::is_same_v<decltype(&BufferAllocator::Allocate), void *(BufferAllocator::*)(size_t)>);
static_assert(std::is_same_v<decltype(&BufferAllocator::Free), void (BufferAllocator::*)(void *)>);
static_assert(std::has_virtual_destructor_v<BufferAllocator>);

template <class T>
constexpr bool IsPlugin = std::is_base_of_v<PooledAllocator, T> && std::is_default_constructible_v<T> &&
    std::is_same_v<decltype(&T::Initialize), Status (T::*)(uint64_t, const std::string &)>;

static_assert(IsPlugin<PrivateMemoryAllocator> && IsPlugin<ShmAllocator> && IsPlugin<FabricMemoryAllocator>);
static_assert(IsPlugin<AscendDeviceAllocator> && IsPlugin<CudaDeviceAllocator>);

constexpr BufferAllocator::Type TYPES[] = {
    BufferAllocator::Type::PRIVATE_MEMORY, BufferAllocator::Type::SHARED_MEMORY,
    BufferAllocator::Type::FABRIC_MEMORY, BufferAllocator::Type::DEVICE
};
static_assert(TYPES[0] != TYPES[1] && TYPES[0] != TYPES[2] && TYPES[0] != TYPES[3]);
static_assert(TYPES[1] != TYPES[2] && TYPES[1] != TYPES[3] && TYPES[2] != TYPES[3]);

#if defined(DS_TEST_PRIVATE)
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "private", PrivateMemoryAllocator);
#elif defined(DS_TEST_SHM)
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", ShmAllocator);
#elif defined(DS_TEST_FABRIC)
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "fabric", FabricMemoryAllocator);
#elif defined(DS_TEST_ASCEND)
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "ascend", AscendDeviceAllocator);
#elif defined(DS_TEST_CUDA)
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "cuda", CudaDeviceAllocator);
#else
#error "Select one buffer allocator plugin"
#endif

}  // namespace datasystem::v2
