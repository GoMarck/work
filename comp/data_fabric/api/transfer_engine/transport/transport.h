#ifndef DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H
#define DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "datasystem/plugin/plugin_loader.h"
#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"

namespace datasystem::v2 {

using Bytes = std::vector<std::byte>;
enum class MemberID : uint32_t {};

// Only the resolved, authorized ranges are visible to the backend.
struct BufferDesc {
    enum class Kind { DRAM, HBM };
    uint64_t address, length;
    Kind kind;
    int32_t device;
    bool local, readable, writable;
    uint64_t generation;

    /// @param[in] offset Byte offset within this registration.
    /// @param[in] bytes Number of bytes being accessed.
    /// @return A host NUMA hint if available.
    std::optional<int32_t> NumaNode(uint64_t offset, uint64_t bytes) const;
    /// @param[in] backend Registered backend name.
    /// @return Borrowed metadata or nullptr if absent.
    const Bytes *Attributes(const std::string &backend) const;
};

// Existing file and block extension. No storage policy is part of Transport.
struct FileDesc {
    enum class Kind { FILE, BLOCK_DEVICE };
    Kind kind;
    SegmentID segmentId;
    MemberID memberId;
    uint64_t capacity, baseOffset, alignment;
    bool local, readable, writable;
    uint64_t generation;

    /// @param[in] backend Registered backend name.
    /// @return Borrowed metadata or nullptr if absent.
    const Bytes *Attributes(const std::string &backend) const;
};

using DescRef = std::variant<std::reference_wrapper<const BufferDesc>,
                             std::reference_wrapper<const FileDesc>>;

// A stable terminal result. No further access to the two data ranges is possible.
struct Completion {
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    Status status;   // The transfer result, including the original error if any.
    uint64_t bytes;  // Confirmed bytes, never greater than Request::length.
    Effect effect;   // Destination effect, independent of READ or WRITE.
};

// One instance belongs to one engine. All normal operations are thread-safe.
// No plugin exception may cross this boundary. Only Finalize waits for shutdown.
class Transport {
public:
    virtual ~Transport() = default;

    /// Initialize this instance. Undo partial initialization on failure.
    /// @return OK when ready, otherwise the startup error.
    virtual Status Start() = 0;

    /// Register or reuse one local range. Never retain the output pointer.
    /// @param[in] buffer Stable local range and actual local access rights.
    /// @param[in] mode Maximum access granted to remote callers.
    /// @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
    /// @return OK if ready, K_NOT_READY while preparing, or the actual error.
    virtual Status RegisterBuffer(const BufferDesc &buffer, Permission mode,
                                  Bytes *attrs = nullptr) = 0;

    /// @param[in] buffer Original local registration.
    /// @return OK once detached, K_NOT_READY while busy, or the actual error.
    virtual Status UnregisterBuffer(const BufferDesc &buffer) = 0;

    /// @param[in] file Resolved storage member and effective rights.
    /// @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
    /// @return OK if ready, K_NOT_READY while preparing, or the actual error.
    virtual Status RegisterFile(const FileDesc & /*file*/, Bytes * /*attrs*/ = nullptr)
    {
        return Status(K_NOT_SUPPORTED, "File registration is unsupported");
    }

    /// @param[in] file Original member registration. Preserve the data and space.
    /// @return OK once detached, K_NOT_READY while busy, or the actual error.
    virtual Status UnregisterFile(const FileDesc & /*file*/)
    {
        return Status(K_NOT_SUPPORTED, "File unregistration is unsupported");
    }

    /// Test the entire range without registering, connecting, reserving or issuing I/O.
    /// @param[in] batchId Engine batch. No private batch state is required.
    /// @param[in] id Original request index.
    /// @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
    virtual Status Query(const BatchID &batchId, RequestID id) const = 0;

    /// Prepare bookkeeping before the first submission to this instance.
    /// @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
    /// @param[in] requestCount Size of the original batch, not a capacity reservation.
    /// @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
    virtual Status AllocateBatch(const BatchID & /*batchId*/, size_t /*requestCount*/)
    {
        return Status::OK();
    }

    /// Decide admission without waiting for connections, device progress or queue space.
    /// @param[in] batchId Prepared batch. Subsequent submissions may add new IDs.
    /// @param[in] ids Distinct original indices assigned to this instance for this call.
    /// @param[out] accepted One decision per input, in input order. OK transfers responsibility.
    /// @return OK for a complete decision vector. A call error means none were accepted
    ///         by this call and accepted is empty. Previous calls are unaffected.
    virtual Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                          std::vector<Status> &accepted) = 0;

    /// Read a non-consuming snapshot. Never wait for completion.
    /// @param[in] batchId Prepared batch.
    /// @param[in] id Original index accepted by this instance.
    /// @param[out] out Empty if pending or on query error. Otherwise a stable final result.
    /// @return OK for a valid snapshot, including pending or a failed transfer.
    ///         A query error never proves that data access has stopped.
    virtual Status GetTransferStatus(const BatchID &batchId, RequestID id,
                                     std::optional<Completion> &out) = 0;

    /// @param[in] batchId Prepared batch.
    /// @param[in] id Original index accepted by this instance.
    /// @return OK acknowledges intent only. Query the actual result separately.
    virtual Status Cancel(const BatchID & /*batchId*/, RequestID /*id*/)
    {
        return Status(K_NOT_SUPPORTED, "Individual cancellation is unsupported");
    }

    /// Release private bookkeeping after all results are collected and calls have left.
    /// @param[in] batchId Batch successfully prepared on this instance.
    /// The engine drops the private data after this hook, even for an empty batch.
    virtual void FreeBatch(const BatchID & /*batchId*/) noexcept {}

    /// Stop admitting new work. Keep progress, status, cancellation and cleanup available.
    /// @return OK once draining has started, otherwise the actual error.
    virtual Status Drain() = 0;

    /// Join workers and callbacks after all batch and registration cleanup.
    /// @return OK if safe to destroy, otherwise the shutdown error.
    virtual Status Finalize() = 0;

protected:
    /// @param[in] batchId Batch currently being queried or submitted.
    /// @param[in] id Original index assigned to this call.
    /// @return Borrowed request, optional local registration and required target descriptor.
    static std::tuple<const Request &, const BufferDesc *, DescRef>
    GetRequest(const BatchID &batchId, RequestID id);

    /// @param[in] batchId Batch currently being submitted.
    /// @param[in] id Original index assigned to this call.
    /// @return Local monotonic cutoff fixed at admission. max() means unlimited.
    static std::chrono::steady_clock::time_point GetDeadline(const BatchID &batchId, RequestID id);

    /// @param[in] batchId Batch currently being allocated.
    /// @param[in] data Non-null private state. Install once with one type per implementation.
    template <class T>
    void SetBatchData(const BatchID &batchId, std::shared_ptr<T> data)
    {
        Install(batchId, std::move(data));
    }

    /// @param[in] batchId Prepared batch, still valid during FreeBatch.
    /// @return Borrowed state of the exact installed type. Never use in Query.
    template <class T>
    T &GetBatchData(const BatchID &batchId) const
    {
        return *static_cast<T *>(Lookup(batchId));
    }

private:
    friend class ::datasystem::v2::TransferEngine;
    // One dense index per engine-owned instance. Data lives only in the execution record.
    size_t slot_ = static_cast<size_t>(-1);
    void Install(const BatchID &, std::shared_ptr<void>);
    void *Lookup(const BatchID &) const;
};

// Only TE interprets discovery metadata. An empty payload means explicit selection.
constexpr plugin::Metadata Auto()
{
    return {1, {1}};
}

template<size_t N>
constexpr plugin::Metadata AutoIfDevice(const char (&pattern)[N])
{
    static_assert(N >= 2 && N <= sizeof(plugin::Metadata::data), "Invalid device pattern length");
    plugin::Metadata rule{static_cast<unsigned char>(N), {2}};
    for (size_t i = 0; i + 1 < N; ++i) {
        rule.data[i + 1] = static_cast<unsigned char>(pattern[i]);
    }
    return rule;
}

struct TransportFactory : plugin::PluginFactory<Transport, const std::string &> {
    static constexpr char id[] = "datasystem.transport/1";
};

} // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H
