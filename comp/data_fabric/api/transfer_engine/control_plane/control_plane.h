#ifndef DATASYSTEM_TRANSFER_ENGINE_CONTROL_PLANE_CONTROL_PLANE_H
#define DATASYSTEM_TRANSFER_ENGINE_CONTROL_PLANE_CONTROL_PLANE_H

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"

namespace datasystem::v2 {

enum class CallState { WAITING, FINISHED, ABANDONED };

struct ControlCall {
    std::string peer;
    std::chrono::steady_clock::time_point deadline;
    SegmentDescProvider provider;  // Empty for a P2P call.
    std::string payload;           // Written by the producer alone.
    Status result;                 // Read only after FINISHED.
    std::mutex mutex;
    std::condition_variable ready;
    CallState state = CallState::WAITING;
};

class ControlPlane {
public:
    /// @return K_OK if the selected control channel is ready, or the startup error.
    Status Start();

    /// @param[in] peer Provider address or opaque authenticated host key.
    /// @param[out] out Full encoded snapshot, valid only on success.
    /// @return K_OK on delivery, the original exchange error, or a control timeout.
    Status Fetch(const std::string &peer, std::string &out);

    /// Stop admission and detach pending calls from engine-owned state.
    void Stop();

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_CONTROL_PLANE_CONTROL_PLANE_H
