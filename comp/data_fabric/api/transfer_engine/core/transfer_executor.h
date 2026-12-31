#ifndef DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H
#define DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H

#include <memory>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"

namespace datasystem::v2 {

/**
 * @brief Select eligible transports and track each accepted request until completion.
 */
class TransferExecutor {
public:
    /**
     * @brief Admit a request batch and assign the identifiers used for later queries.
     * @param[in] requests Immutable input ranges for this submission.
     * @param[out] batchId Shared query handle. Invalid on rejection.
     * @param[out] requestIds Input indices in order. Empty on rejection.
     * @return Acceptance status, including partial acceptance as K_OK.
     */
    Status Submit(const std::vector<Request> &requests, BatchID &batchId,
                  std::vector<RequestID> &requestIds);

    /**
     * @brief Advance one request without blocking and publish its result in the batch record.
     * @param[in] batchId Live batch held by the progress loop.
     * @param[in] id Original index with work to advance.
     */
    void Advance(const BatchID &batchId, RequestID id);

    /**
     * @brief Request cancellation of one item without publishing a terminal result.
     * @param[in] batchId Batch owned by this engine.
     * @param[in] id Original input index within this batch.
     * @return Cancellation acceptance only. Check the result separately.
     */
    Status RequestCancel(const BatchID &batchId, RequestID id);

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_CORE_TRANSFER_EXECUTOR_H
