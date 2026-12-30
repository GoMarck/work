#pragma once

#include "transfer_engine/transport/transport.h"

namespace datasystem::v2 {

/// See Transport for the registration, submission and completion contracts.
class HixlTransport final : public Transport {
public:
    /// @param[in] configJson Private configuration copied before Start().
    explicit HixlTransport(const std::string &configJson);
    ~HixlTransport() override;

    Status Start() override;
    Status RegisterBuffer(const BufferDesc &buffer, Permission mode, Bytes *attrs = nullptr) override;
    Status UnregisterBuffer(const BufferDesc &buffer) override;
    Status Query(const BatchID &batchId, RequestID id) const override;
    Status AllocateBatch(const BatchID &batchId, size_t requestCount) override;
    Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                  std::vector<Status> &accepted) override;
    Status GetTransferStatus(const BatchID &batchId, RequestID id,
                             std::optional<Completion> &out) override;
    Status Cancel(const BatchID &batchId, RequestID id) override;
    void FreeBatch(const BatchID &batchId) noexcept override;
    Status Drain() override;
    Status Finalize() override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace datasystem::v2
