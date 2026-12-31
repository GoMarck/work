// Compile once for the standalone package and in both include orders in the host.
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(TE_V1_FIRST)
#include "datasystem/transfer_engine/transfer_engine.h"
#endif

#include "datasystem/buffer_allocator.h"
#include "datasystem/resource_desc.h"
#include "datasystem/status.h"
#include "datasystem/storage_allocator.h"
#include "datasystem/transfer_engine.h"

#if defined(TE_V1_LAST)
#include "datasystem/transfer_engine/transfer_engine.h"
#endif

#if defined(TE_V1_FIRST) || defined(TE_V1_LAST)
static_assert(!std::is_same_v<datasystem::TransferEngine, datasystem::v2::TransferEngine>);
#endif

namespace {
namespace v2 = datasystem::v2;
using Engine = v2::TransferEngine;
using Requests = const std::vector<v2::Request> &;
using Batch = const v2::BatchID &;
using Ids = std::vector<v2::RequestID> &;
using Ranges = const std::vector<std::pair<void *, size_t>> &;

static_assert(std::is_same_v<datasystem::Status, v2::Status>);
static_assert(std::is_constructible_v<Engine, const Engine::Config &>);
static_assert(std::is_constructible_v<Engine, const std::string &>);
static_assert(!std::is_copy_constructible_v<Engine>);
static_assert(std::is_same_v<decltype(&Engine::TransferSync), v2::TransferResult (Engine::*)(Requests)>);
static_assert(std::is_same_v<decltype(&Engine::TransferAsync), v2::Status (Engine::*)(Requests, v2::BatchID &, Ids)>);
static_assert(std::is_same_v<decltype(&v2::BufferAllocator::Allocate), void *(v2::BufferAllocator::*)(size_t)>);
static_assert(std::is_same_v<decltype(&v2::StorageAllocator::Allocate),
                             v2::Status (v2::StorageAllocator::*)(uint64_t, v2::StorageAllocator::Allocation &)>);

// Validate overloaded functions and their default arguments without running a backend.
using std::declval;
static_assert(std::is_same_v<decltype(declval<Engine &>().Wait(declval<Batch>(), 0)), v2::Status>);
static_assert(std::is_same_v<decltype(declval<Engine &>().Wait(declval<Batch>(), v2::RequestID{})), v2::Status>);
static_assert(std::is_same_v<decltype(declval<Engine &>().RegisterMemory(declval<Ranges>())), v2::Status>);
static_assert(std::is_same_v<decltype(declval<Engine &>().RegisterMemory(
    declval<v2::BufferAllocator &>().Describe())), v2::Status>);
static_assert(std::is_same_v<decltype(declval<Engine &>().RegisterStorage(
    declval<v2::StorageAllocator &>().Describe())), v2::Status>);
}  // namespace
