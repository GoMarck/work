#ifndef DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TCP_TCP_TRANSPORT_H
#define DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TCP_TCP_TRANSPORT_H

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
 * @brief Transfer framed requests and payloads over TCP.
 * @see Transport
 */
class TCPTransport final : public Transport {
public:
    /**
     * @brief Save the TCP configuration for this engine instance.
     * @param[in] configJson Private configuration copied before Start().
     */
    explicit TCPTransport(const std::string &configJson);

    /**
     * @brief Release instance state after shutdown or rollback, including instances never started.
     */
    ~TCPTransport() override;

    /**
     * @brief Start this instance's message transport and event loop without eagerly connecting to peers.
     * @return OK when ready, otherwise the startup error.
     * @see Transport::Start
     */
    Status Start() override;

    /**
     * @brief Record the local region, generation and permitted access for incoming requests.
     * @param[in] buffer Stable local range and actual local access rights.
     * @param[in] mode Maximum access granted to remote callers.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     * @see Transport::RegisterBuffer
     */
    Status RegisterBuffer(const BufferDesc &buffer, Permission mode, Bytes *attrs = nullptr) override;

    /**
     * @brief Retire the region only when no local or remote operation can still access it.
     * @param[in] buffer Original local registration.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     * @see Transport::UnregisterBuffer
     */
    Status UnregisterBuffer(const BufferDesc &buffer) override;

    /**
     * @brief Validate host ranges and access rights without opening a connection.
     * @param[in] batchId Engine batch. No private batch state is required.
     * @param[in] id Original request index.
     * @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
     * @see Transport::Query
     */
    Status Query(const BatchID &batchId, RequestID id) const override;

    /**
     * @brief Install TCP request bookkeeping without reserving connections or queue capacity.
     * @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
     * @param[in] requestCount Size of the original batch, not a capacity reservation.
     * @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
     * @see Transport::AllocateBatch
     */
    Status AllocateBatch(const BatchID &batchId, size_t requestCount) override;

    /**
     * @brief Queue accepted requests for the event loop and reject excess work without side effects.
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
     * @brief Read the stored result. A disconnect alone does not establish safe completion.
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
     * @brief Request a stop for one operation without canceling other work on the connection.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @return OK acknowledges intent only. Query the actual result separately.
     * @note Return K_NOT_SUPPORTED if this operation cannot be stopped independently.
     * @see Transport::Cancel
     */
    Status Cancel(const BatchID &batchId, RequestID id) override;

    /**
     * @brief Release request records after all results and outstanding method calls have been settled.
     * @param[in] batchId Batch successfully prepared on this instance.
     * @see Transport::FreeBatch
     */
    void FreeBatch(const BatchID &batchId) noexcept override;

    /**
     * @brief Stop admitting new work while the event loop continues to process in-flight messages.
     * @return OK once draining has started, otherwise the actual error.
     * @see Transport::Drain
     */
    Status Drain() override;

    /**
     * @brief Join the event loop and callbacks before releasing connections and message resources.
     * @return OK if safe to destroy, otherwise the shutdown error.
     * @see Transport::Finalize
     */
    Status Finalize() override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TCP_TCP_TRANSPORT_H
