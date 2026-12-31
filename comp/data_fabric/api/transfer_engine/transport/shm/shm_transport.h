#ifndef DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_SHM_SHM_TRANSPORT_H
#define DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_SHM_SHM_TRANSPORT_H

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"
#include "datasystem/transfer_engine/transport/transport.h"

namespace datasystem::v2 {

/**
 * @brief Copy authorized host ranges through a shared mapping.
 * @see Transport
 */
class SHMTransport final : public Transport {
public:
    /**
     * @brief Save the shared-memory transport configuration for this engine instance.
     * @param[in] configJson Private configuration copied before Start().
     */
    explicit SHMTransport(const std::string &configJson);

    /**
     * @brief Release instance state after shutdown or rollback, including instances never started.
     */
    ~SHMTransport() override;

    /**
     * @brief Prepare the mapping cache and copy workers without requesting peer descriptors.
     * @return OK when ready, otherwise the startup error.
     * @see Transport::Start
     */
    Status Start() override;

    /**
     * @brief Record the mapping and permitted directions for this local range.
     * @param[in] buffer Stable local range and actual local access rights.
     * @param[in] mode Maximum access granted to remote callers.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     * @see Transport::RegisterBuffer
     */
    Status RegisterBuffer(const BufferDesc &buffer, Permission mode, Bytes *attrs = nullptr) override;

    /**
     * @brief Retire the mapping generation after its active copies finish.
     * @param[in] buffer Original local registration.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     * @see Transport::UnregisterBuffer
     */
    Status UnregisterBuffer(const BufferDesc &buffer) override;

    /**
     * @brief Check local reachability, range coverage and permissions without acquiring a mapping.
     * @param[in] batchId Engine batch. No private batch state is required.
     * @param[in] id Original request index.
     * @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
     * @see Transport::Query
     */
    Status Query(const BatchID &batchId, RequestID id) const override;

    /**
     * @brief Prepare per-request copy state indexed by the original request IDs.
     * @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
     * @param[in] requestCount Size of the original batch, not a capacity reservation.
     * @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
     * @see Transport::AllocateBatch
     */
    Status AllocateBatch(const BatchID &batchId, size_t requestCount) override;

    /**
     * @brief Admit copies for asynchronous mapping and execution without blocking on queue space.
     * @param[in] batchId Prepared batch. Subsequent submissions may add new IDs.
     * @param[in] ids Distinct original indices assigned to this instance for this call.
     * @param[out] accepted One decision per input, in input order. OK transfers responsibility.
     * @return OK for a complete decision vector. A call error means none were accepted
     *         by this call and accepted is empty. Previous calls are unaffected.
     * @see Transport::Submit
     */
    Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                  std::vector<Status> &accepted) override;

    /**
     * @brief Read the stored copy result. An active memory copy must remain pending.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @param[out] out Empty if pending or on query error. Otherwise a stable final result.
     * @return OK for a valid snapshot, including pending or a failed transfer.
     *         A query error never proves that data access has stopped.
     * @see Transport::GetTransferStatus
     */
    Status GetTransferStatus(const BatchID &batchId, RequestID id,
                             std::optional<Completion> &out) override;

    /**
     * @brief Cancel before copying when possible. A running copy must stop before reporting completion.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @return OK acknowledges intent only. Query the actual result separately.
     * @note Return K_NOT_SUPPORTED if this operation cannot be stopped independently.
     * @see Transport::Cancel
     */
    Status Cancel(const BatchID &batchId, RequestID id) override;

    /**
     * @brief Release this batch's task records while preserving mappings still used by other batches.
     * @param[in] batchId Batch successfully prepared on this instance.
     * @see Transport::FreeBatch
     */
    void FreeBatch(const BatchID &batchId) noexcept override;

    /**
     * @brief Close admission and keep mappings and workers available for accepted copies.
     * @return OK once draining has started, otherwise the actual error.
     * @see Transport::Drain
     */
    Status Drain() override;

    /**
     * @brief Join the copy workers and release mappings that are safe to unmap.
     * @return OK if safe to destroy, otherwise the shutdown error.
     * @see Transport::Finalize
     */
    Status Finalize() override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_SHM_SHM_TRANSPORT_H
