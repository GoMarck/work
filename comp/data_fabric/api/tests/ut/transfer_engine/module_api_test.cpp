// Internal declarations must compile without loading or including a vendor SDK.
#include <cstddef>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"
#include "datasystem/transfer_engine/control_plane/control_plane.h"
#include "datasystem/transfer_engine/core/route.h"
#include "datasystem/transfer_engine/core/segment_manager.h"
#include "datasystem/transfer_engine/core/transfer_executor.h"
#include "datasystem/transfer_engine/platform/platform.h"
#include "datasystem/transfer_engine/transport/hixl/hixl_transport.h"
#include "datasystem/transfer_engine/transport/shm/shm_transport.h"
#include "datasystem/transfer_engine/transport/tcp/tcp_transport.h"
#include "datasystem/transfer_engine/transport/transport.h"
#include "datasystem/transfer_engine/transport/ub/ub_transport.h"

namespace {
namespace v2 = datasystem::v2;

using Candidates = std::vector<std::reference_wrapper<v2::Transport>>;
static_assert(std::is_same_v<decltype(&v2::SelectRoute),
                             v2::Status (*)(const v2::BatchID &, v2::RequestID, const Candidates &, size_t &)>);

template <typename T>
constexpr bool HasTransportApi = std::is_convertible_v<T *, v2::Transport *> &&
                                 std::is_constructible_v<T, const std::string &> && !std::is_abstract_v<T>;

static_assert(HasTransportApi<v2::HixlTransport>);
static_assert(HasTransportApi<v2::SHMTransport>);
static_assert(HasTransportApi<v2::TCPTransport>);
static_assert(HasTransportApi<v2::UBTransport>);
static_assert(std::is_abstract_v<v2::Platform>);
static_assert(std::is_abstract_v<v2::Transport>);
}  // namespace
