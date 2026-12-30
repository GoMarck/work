// Internal declarations must compile without loading or including a vendor SDK.
#include "transfer_engine/control_plane/control_plane.h"
#include "transfer_engine/core/route.h"
#include "transfer_engine/core/segment_manager.h"
#include "transfer_engine/core/transfer_executor.h"
#include "transfer_engine/platform/platform.h"
#include "transfer_engine/transport/hixl/hixl_transport.h"
#include "transfer_engine/transport/shm/shm_transport.h"
#include "transfer_engine/transport/tcp/tcp_transport.h"
#include "transfer_engine/transport/ub/ub_transport.h"
#include <type_traits>

namespace {
namespace v2 = datasystem::v2;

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
