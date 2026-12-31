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

/** @brief Carry opaque backend attributes for a registered range or storage member. */
using Bytes = std::vector<std::byte>;
/** @brief Identify a storage member within the resolved segment. */
enum class MemberID : uint32_t {};

/**
 * @brief Expose a resolved memory registration and its effective access rights to a transport.
 */
struct BufferDesc {
    /** @brief Identify the memory medium independently of the allocator or transport. */
    enum class Kind { DRAM, HBM };
    uint64_t address, length;
    Kind kind;
    int32_t device;
    bool local, readable, writable;
    uint64_t generation;

    /**
     * @brief Resolve the NUMA hint for a subrange of this registration.
     * @param[in] offset Byte offset within this registration.
     * @param[in] bytes Number of bytes being accessed.
     * @return A host NUMA hint if available.
     */
    std::optional<int32_t> NumaNode(uint64_t offset, uint64_t bytes) const;

    /**
     * @brief Look up the published attributes of one backend without copying them.
     * @param[in] backend Registered backend name.
     * @return Borrowed metadata or nullptr if absent.
     */
    const Bytes *Attributes(const std::string &backend) const;
};

/**
 * @brief Expose a resolved storage member and its effective access rights to a transport.
 */
struct FileDesc {
    /** @brief Distinguish a file member from a block device. */
    enum class Kind { FILE, BLOCK_DEVICE };
    Kind kind;
    SegmentID segmentId;
    MemberID memberId;
    uint64_t capacity, baseOffset, alignment;
    bool local, readable, writable;
    uint64_t generation;

    /**
     * @brief Look up the published attributes of one backend without copying them.
     * @param[in] backend Registered backend name.
     * @return Borrowed metadata or nullptr if absent.
     */
    const Bytes *Attributes(const std::string &backend) const;
};

/** @brief Borrow the resolved target descriptor for the current request. */
using DescRef = std::variant<std::reference_wrapper<const BufferDesc>,
                             std::reference_wrapper<const FileDesc>>;

/**
 * @brief Report a stable result only after the backend has stopped accessing both ranges.
 */
struct Completion {
    /** @brief Describe possible changes to the destination after an operation. */
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    Status status;   /**< The transfer result, including the original error if any. */
    uint64_t bytes;  /**< Confirmed bytes, never greater than Request::length. */
    Effect effect;   /**< Destination effect, independent of READ or WRITE. */
};

/**
 * @brief Implement asynchronous transfers for one engine instance.
 * @note Calls may overlap. Keep exceptions inside the backend. Only Finalize waits for shutdown.
 * @note Query must work before AllocateBatch. After admission, expose stable terminal results
 *       through GetTransferStatus until the engine calls FreeBatch.
 */
class Transport {
public:
    /**
     * @brief Destroy this instance after shutdown, startup rollback or construction without Start.
     */
    virtual ~Transport() = default;

    /**
     * @brief Initialize this instance. Undo partial initialization on failure.
     * @return OK when ready, otherwise the startup error.
     */
    virtual Status Start() = 0;

    /**
     * @brief Register or reuse one local range. Never retain the output pointer.
     * @param[in] buffer Stable local range and actual local access rights.
     * @param[in] mode Maximum access granted to remote callers.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     */
    virtual Status RegisterBuffer(const BufferDesc &buffer, Permission mode,
                                  Bytes *attrs = nullptr) = 0;

    /**
     * @brief Detach this buffer after all accesses through this backend have stopped.
     * @param[in] buffer Original local registration.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     */
    virtual Status UnregisterBuffer(const BufferDesc &buffer) = 0;

    /**
     * @brief Prepare a storage member for I/O if the backend supports file registration.
     * @param[in] file Resolved storage member and effective rights.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     * @note The default implementation returns K_NOT_SUPPORTED.
     */
    virtual Status RegisterFile(const FileDesc &file, Bytes *attrs = nullptr)
    {
        (void)file;
        (void)attrs;
        return Status(K_NOT_SUPPORTED, "File registration is unsupported");
    }

    /**
     * @brief Detach a registered storage member without releasing its space.
     * @param[in] file Original member registration. Preserve the data and space.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     * @note The default implementation returns K_NOT_SUPPORTED.
     */
    virtual Status UnregisterFile(const FileDesc &file)
    {
        (void)file;
        return Status(K_NOT_SUPPORTED, "File unregistration is unsupported");
    }

    /**
     * @brief Test the entire range without registering, connecting, reserving or issuing I/O.
     * @param[in] batchId Engine batch. No private batch state is required.
     * @param[in] id Original request index.
     * @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
     */
    virtual Status Query(const BatchID &batchId, RequestID id) const = 0;

    /**
     * @brief Prepare bookkeeping before the first submission to this instance.
     * @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
     * @param[in] requestCount Size of the original batch, not a capacity reservation.
     * @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
     */
    virtual Status AllocateBatch(const BatchID &batchId, size_t requestCount)
    {
        (void)batchId;
        (void)requestCount;
        return Status::OK();
    }

    /**
     * @brief Decide admission without waiting for connections, device progress or queue space.
     * @param[in] batchId Prepared batch. Subsequent submissions may add new IDs.
     * @param[in] ids Distinct original indices assigned to this instance for this call.
     * @param[out] accepted One decision per input, in input order. OK transfers responsibility.
     * @return OK for a complete decision vector. A call error means none were accepted
     *         by this call and accepted is empty. Previous calls are unaffected.
     */
    virtual Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                          std::vector<Status> &accepted) = 0;

    /**
     * @brief Read a snapshot without waiting for completion or consuming the result.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @param[out] out Empty if pending or on query error. Otherwise a stable final result.
     * @return OK for a valid snapshot, including pending or a failed transfer.
     *         A query error never proves that data access has stopped.
     */
    virtual Status GetTransferStatus(const BatchID &batchId, RequestID id,
                                     std::optional<Completion> &out) = 0;

    /**
     * @brief Request cancellation of one accepted item without disrupting other requests.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @return OK acknowledges intent only. Query the actual result separately.
     * @note Return K_NOT_SUPPORTED if the backend cannot stop this request independently.
     */
    virtual Status Cancel(const BatchID &batchId, RequestID id)
    {
        (void)batchId;
        (void)id;
        return Status(K_NOT_SUPPORTED, "Individual cancellation is unsupported");
    }

    /**
     * @brief Release private bookkeeping after all results are collected and calls have left.
     * @param[in] batchId Batch successfully prepared on this instance.
     * @note The engine drops the private data after this hook, even for an empty batch.
     */
    virtual void FreeBatch(const BatchID &batchId) noexcept
    {
        (void)batchId;
    }

    /**
     * @brief Stop admitting new work. Keep progress, status, cancellation and cleanup available.
     * @return OK once draining has started, otherwise the actual error.
     */
    virtual Status Drain() = 0;

    /**
     * @brief Join workers and callbacks after all batch and registration cleanup.
     * @return OK if safe to destroy, otherwise the shutdown error.
     */
    virtual Status Finalize() = 0;

protected:
    /**
     * @brief Borrow the original request and its resolved descriptors without repeating lookup.
     * @param[in] batchId Batch currently being queried or submitted.
     * @param[in] id Original index assigned to this call.
     * @return Borrowed request, optional local registration and required target descriptor.
     * @note Unregistered host memory has no local descriptor. Query must not retain borrowed references.
     */
    static std::tuple<const Request &, const BufferDesc *, DescRef>
    GetRequest(const BatchID &batchId, RequestID id);

    /**
     * @brief Read the absolute deadline assigned by the engine to one request.
     * @param[in] batchId Batch currently being submitted.
     * @param[in] id Original index assigned to this call.
     * @return Local monotonic cutoff fixed at admission. max() means unlimited.
     */
    static std::chrono::steady_clock::time_point GetDeadline(const BatchID &batchId, RequestID id);

    /**
     * @brief Attach backend-specific state to this instance during AllocateBatch.
     * @tparam T Private state type shared by the batch operations of this backend.
     * @param[in] batchId Batch currently being allocated.
     * @param[in] data Non-null private state. Install once with one type per implementation.
     * @note The engine drops its reference after FreeBatch returns. Do not create a strong cycle with batchId.
     */
    template <class T>
    void SetBatchData(const BatchID &batchId, std::shared_ptr<T> data)
    {
        Install(batchId, std::move(data));
    }

    /**
     * @brief Borrow this instance's batch state after successful allocation.
     * @tparam T Exact type installed by SetBatchData for this backend.
     * @param[in] batchId Prepared batch, still valid during FreeBatch.
     * @return Borrowed state of the exact installed type. Never use in Query.
     * @pre SetBatchData has succeeded. Do not retain the reference beyond FreeBatch.
     */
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

/**
 * @brief Mark a transport as a candidate for automatic discovery by the engine.
 * @return The discovery rule for an unconditional candidate.
 */
constexpr plugin::Metadata Auto()
{
    return {1, {1}};
}

/**
 * @brief Limit automatic selection to hosts with a matching device path.
 * @tparam N Pattern size including its terminator.
 * @param[in] pattern Nonempty device pattern with at most 127 payload bytes.
 * @return The discovery rule consumed by the engine before loading this transport.
 */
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

/**
 * @brief Construct a transport from its private JSON configuration. The engine calls Start separately.
 */
struct TransportFactory : plugin::PluginFactory<Transport, const std::string &> {
    static constexpr char id[] = "datasystem.transport/1";
};

} // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H
