// Compile-only contract. Define a single DS_TEST_* switch to check one plugin translation unit.
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "datasystem/allocator/factory.h"
#include "datasystem/buffer_allocator.h"
#include "datasystem/plugin/plugin_export.h"
#include "datasystem/plugin/plugin_loader.h"
#include "datasystem/resource_desc.h"
#include "datasystem/status.h"
#include "datasystem/storage_allocator.h"
#include "datasystem/transfer_engine/platform/platform.h"
#include "datasystem/transfer_engine/transport/transport.h"
#include "datasystem/transfer_engine/transport/ub/ub_transport.h"

namespace datasystem::v2 {
using plugin::IndexEntry;
using plugin::PluginInfo;
using plugin::PluginLoader;
using plugin::Record;

static_assert(std::is_constructible_v<PluginLoader, const std::string &, const std::array<IndexEntry, 0> &>);
static_assert(std::is_constructible_v<PluginLoader, const std::string &, const std::array<IndexEntry, 2> &>);
static_assert(!std::is_constructible_v<PluginLoader, const std::string &, std::array<IndexEntry, 2> &&>);

template<class F, class Product, class... Args>
constexpr bool CheckFactory =
    std::is_base_of_v<plugin::PluginFactory<Product, Args...>, F> &&
    std::is_same_v<typename F::Creator, Status (*)(Args..., std::unique_ptr<Product> &)> &&
    std::is_same_v<decltype(&PluginLoader::Load<F>), Status (PluginLoader::*)(const std::string &, F &) const> &&
    std::is_same_v<decltype(&PluginLoader::List<F>), Status (PluginLoader::*)(std::vector<PluginInfo> &) const>;

static_assert(CheckFactory<TransportFactory, Transport, const std::string &>);
static_assert(CheckFactory<PlatformFactory, Platform>);
static_assert(CheckFactory<BufferAllocatorFactory, BufferAllocator, uint64_t, const std::string &>);
static_assert(CheckFactory<StorageAllocatorFactory, StorageAllocator, uint64_t, const std::string &>);
static_assert(std::string_view(TransportFactory::id) == "datasystem.transport/1");
static_assert(std::string_view(PlatformFactory::id) == "datasystem.platform/1");
static_assert(std::string_view(BufferAllocatorFactory::id) == "datasystem.buffer_allocator/1");
static_assert(std::string_view(StorageAllocatorFactory::id) == "datasystem.storage_allocator/1");
static_assert(std::is_trivially_copyable_v<Record> && std::is_standard_layout_v<Record>);
static_assert(offsetof(Record, interfaceId) == 4 && offsetof(Record, name) == 68);
static_assert(offsetof(Record, metadata) == 127 && sizeof(Record) == 256);
static_assert(Auto().size == 1 && Auto().data[0] == 1);
static_assert(AutoIfDevice("/dev/uburma/*").size == sizeof("/dev/uburma/*"));
static_assert(AutoIfDevice("/dev/uburma/*").data[0] == 2);

#if defined(DS_TEST_TRANSPORT)
DS_EXPORT_PLUGIN(TransportFactory, "ub", UBTransport, AutoIfDevice("/dev/uburma/*"));
#elif defined(DS_TEST_PLATFORM)
struct ProbeFixture final : Platform {
    Status Probe(const ProbeInput &, ProbeResult &) const override;
};
DS_EXPORT_PLUGIN(PlatformFactory, "ascend", ProbeFixture);
#elif defined(DS_TEST_BUFFER)
struct BufferFixture final : BufferAllocator {
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
    MemoryDesc Describe() const override;
    void *Allocate(size_t size) override;
    void Free(void *addr) override;
};
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", BufferFixture);
#elif defined(DS_TEST_STORAGE)
struct StorageFixture final : StorageAllocator {
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
    StorageDesc Describe() const override;
    Status Allocate(uint64_t size, Allocation &out) override;
    void Free(Allocation &allocation) override;
    Status GetSpaceInfo(SpaceInfo &info) const override;
};
DS_EXPORT_PLUGIN(StorageAllocatorFactory, "local_disk", StorageFixture);
#endif
}  // namespace datasystem::v2
