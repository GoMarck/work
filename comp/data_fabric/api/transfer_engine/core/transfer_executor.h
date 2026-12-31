#ifndef DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H
#define DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H

#include <memory>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"

namespace datasystem::v2 {

class TransferExecutor {
public:
    /// @param[in] requests Immutable input ranges for this submission.
    /// @param[out] batchId Shared query handle. Invalid on rejection.
    /// @param[out] requestIds Input indices in order. Empty on rejection.
    /// @return Acceptance status, including partial acceptance as K_OK.
    Status Submit(const std::vector<Request> &requests, BatchID &batchId,
                  std::vector<RequestID> &requestIds);

    /// @param[in] batchId Live batch held by the progress loop.
    /// @param[in] id Original index with work to advance.
    /// @brief Perform one non-blocking progress step. Publish results in the record.
    void Advance(const BatchID &batchId, RequestID id);

    /// @param[in] batchId Batch owned by this engine.
    /// @param[in] id Original input index within this batch.
    /// @return Cancellation acceptance only. Check the result separately.
    Status RequestCancel(const BatchID &batchId, RequestID id);

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H
