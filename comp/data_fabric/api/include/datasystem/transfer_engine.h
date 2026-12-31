#ifndef DATASYSTEM_TRANSFER_ENGINE_H
#define DATASYSTEM_TRANSFER_ENGINE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {
using SegmentID = uint64_t;
inline constexpr SegmentID LOCAL_SEGMENT = 0;  // Resources registered by this engine.

/// @param[in] peer Peer to resolve via the authenticated host channel.
/// @param[in] timeoutUs Positive remaining budget of this control call in microseconds.
/// @param[out] out Complete encoded snapshot, valid only on success.
/// @return K_OK on success or the original exchange error.
using SegmentDescProvider = std::function<Status(
    const std::string &peer, int64_t timeoutUs, std::string &out)>;

struct Request {
    enum class OpCode { READ, WRITE };

    OpCode opcode;           // READ from the target or WRITE to it.
    void *source;            // Initiator buffer. READ fills it. WRITE reads from it.
    SegmentID targetId;      // Segment of the resource provider, even for direct I/O.
    uint64_t targetOffset;   // Published memory address or absolute byte offset in the storage member.
    size_t length;           // Positive byte count valid for both ranges.
    uint64_t timeoutUs = 0;  // Per-task timeout in microseconds. Zero is unlimited.
    std::optional<Location> location = std::nullopt;  // Required for storage. Omit for memory.
};

enum class TransferState {
    kInitial, kPending, kInvalid, kCanceled, kCompleted, kTimeout, kFailed
};

struct TransferTaskStatus {
    TransferState state = TransferState::kInitial; // Terminal when returned by TransferSync.
    Status error;                                // K_OK on complete delivery, otherwise the cause.
};

struct TransferResult {
    Status callStatus;                     // Check acceptance before reading the results.
    TransferTaskStatus overall;            // Final summary of an accepted synchronous batch.
    std::vector<TransferTaskStatus> tasks; // One terminal result per input, empty on rejection.
};

class Transport;

/// Copies share the query record. Destroying a copy never cancels work.
class BatchID {
public:
    BatchID() = default;  // Invalid until assigned by the engine.
private:
    friend class TransferEngine;
    friend class TransferExecutor;  // Engine-internal batch creation and result publication.
    friend class Transport;
    struct Record;
    std::shared_ptr<const Record> record_;
};

/// Zero-based index into the original request vector. Pair with the issuing batch.
enum class RequestID : uint64_t {};

/// Select one peer access mode for a memory batch or a storage instance.
enum class Permission {
    RDONLY,  // Allow READ only.
    WRONLY,  // Allow WRITE only.
    RDWR     // Allow both READ and WRITE.
};

enum class LogSeverity { DEBUG, INFO, WARNING, ERROR, FATAL };

/// @param[in] severity Severity of the message.
/// @param[in] file Original source file. Valid only during this call.
/// @param[in] line Original source line.
/// @param[in] message Log text including component and available correlation IDs.
///                    Copy the text before returning if it will be queued.
using LogProvider = std::function<void(LogSeverity severity, std::string_view file,
                                       int line, std::string_view message)>;

using TraceIdProvider = std::function<std::string()>;

struct HistogramSnapshot {
    std::vector<uint64_t> upperBounds;  // Bucket limits in the metric's unit.
    std::vector<uint64_t> counts;       // Observations per bucket since startup.
    uint64_t sum = 0;                  // Sum of all observed values.
};

struct TransportMetrics {
    uint64_t attempts = 0;             // Operations submitted to this backend by TE.
    std::map<std::string, uint64_t> counters;
    std::map<std::string, int64_t> gauges;
    std::map<std::string, HistogramSnapshot> histograms;
};

struct MetricsSnapshot {
    uint64_t batches = 0;              // Accepted batches.
    uint64_t requests = 0;             // Original requests in accepted batches.
    uint64_t successfulRequests = 0;   // Completed requests, counted once.
    uint64_t successfulBytes = 0;      // Logical payload bytes of completed requests.
    HistogramSnapshot requestLatencyUs;
    std::map<std::string, TransportMetrics> transports;  // Keyed by plugin name.
};

/// Transfer data between existing ranges. Resource ownership stays with the provider.
class TransferEngine {
public:
    struct Config {
        enum class Mode { P2P, EMBEDDED };
        using Transports = std::map<std::string, std::string>;

        /// Construct an instance configuration with the engine defaults.
        Config();

        Mode mode;              // Control channel mode.
        std::string ip;         // P2P control IP. Leave empty for automatic selection.
        Transports transports;  // Backend name to private JSON object text. Empty selects automatic discovery.
    };

    /// Save the default configuration.
    TransferEngine();

    /// @param[in] config Instance configuration copied at construction.
    explicit TransferEngine(const Config &config);

    /// @param[in] configJson JSON configuration copied at construction.
    explicit TransferEngine(const std::string &configJson);

    /// Required in EMBEDDED mode. Set before Initialize().
    /// @param[in] provider Thread-safe callback copied by the engine. The last setting wins.
    void SetSegmentDescProvider(const SegmentDescProvider &provider);

    /// Copy the optional callback before Initialize(). Invoke it once per submission.
    /// @param[in] provider Thread-safe callback returning the caller's trace ID or an empty string.
    void SetTraceIdProvider(const TraceIdProvider &provider);

    /// Set the process-wide log callback. Do not call from inside the callback.
    /// @param[in] provider Thread-safe callback copied by the library.
    ///                     Pass an empty callback to restore built-in logging.
    static void SetLogProvider(const LogProvider &provider);

    /// Initialize this instance once. Create a new instance after a failed attempt.
    /// @return K_OK when ready, K_INVALID for a repeated call, or the startup error.
    [[nodiscard]] Status Initialize();

    /// Stop accepting new work and initiate cleanup without waiting for device completion.
    /// Before calling, unregister external ranges that the application needs to reclaim.
    /// Keep any remaining caller-owned resources alive. Repeated calls are safe.
    void Finalize();

    /// Finalize the engine if the caller has not already done so.
    ~TransferEngine();
    TransferEngine(const TransferEngine &) = delete;
    TransferEngine &operator=(const TransferEngine &) = delete;

    /// Check whether the engine is ready for transfers.
    /// @return True after successful initialization while the engine accepts work.
    bool Available() const;

    /// @pre The engine has successfully initialized in P2P mode.
    /// @return The local control address in ip:port form for a peer to open.
    std::string GetLocalAddress() const;

    /// @return A value snapshot of this instance's metrics. Reading it resets no counters.
    [[nodiscard]] MetricsSnapshot GetMetrics() const;

    /// Register all allocator blocks as one batch. Keep the memory valid until unregistered.
    /// @param[in] desc Unmodified snapshot returned by the allocator.
    /// @param[in] mode Peer access limit for all blocks. Defaults to read and write.
    /// @return K_OK if every block meets the transport requirements, K_INVALID for an invalid mode or descriptor.
    ///         On failure, roll back this batch and isolate any range still in use.
    Status RegisterMemory(const MemoryDesc &desc, Permission mode = Permission::RDWR);

    /// Probe and register external ranges as one batch. Keep them valid until unregistered.
    /// @param[in] ranges Nonempty list of (base address, byte count) pairs.
    /// @param[in] mode Peer access limit for all ranges. Defaults to read and write.
    /// @return K_OK if every range meets the engine's transport requirements,
    ///         K_INVALID for an invalid mode or range, or the original registration error after rollback or isolation.
    Status RegisterMemory(const std::vector<std::pair<void *, size_t>> &ranges,
                          Permission mode = Permission::RDWR);

    /// Stop new accesses and drain a complete allocator batch without freeing its memory.
    /// @param[in] desc Original allocator snapshot or its unchanged equivalent.
    /// @return K_OK when drained, K_INVALID for a mismatch, or K_NOT_READY to retry.
    Status UnregisterMemory(const MemoryDesc &desc);

    /// Stop new accesses and drain a complete external batch without freeing its memory.
    /// @param[in] ranges All original (base address, byte count) pairs from one registration.
    /// @return K_OK when drained, K_INVALID for a mismatch, or K_NOT_READY to retry.
    Status UnregisterMemory(const std::vector<std::pair<void *, size_t>> &ranges);

    /// Register a storage instance in the local segment without allocating space.
    /// @param[in] desc Snapshot returned by StorageAllocator::Describe().
    /// @param[in] mode Peer access limit for this instance. Defaults to read and write.
    /// @return K_OK for a new or identical registration, K_INVALID for a conflict or invalid mode.
    Status RegisterStorage(const StorageDesc &desc, Permission mode = Permission::RDWR);

    /// Drain and unregister a storage instance without freeing its allocations.
    /// @param[in] desc Original registration snapshot or an equivalent one from the same instance.
    /// @return K_OK when drained, K_INVALID for an unknown or mismatched descriptor,
    ///         or K_NOT_READY while busy. Keep the storage valid and retry after draining.
    Status UnregisterStorage(const StorageDesc &desc);

    /// @param[out] out Encoded snapshot of all peer-accessible registrations, valid on success.
    /// @return K_OK on success or the export error.
    Status ExportSegmentDesc(std::string &out);

    /// Verify and cache the snapshot without a data connection or native import.
    /// @param[in] peer Control address (ip:port) in P2P or a unique host-resolved key in EMBEDDED.
    /// @param[out] out Engine-local handle for this peer, valid on success.
    /// @return K_OK after acquiring one open reference, or the exchange or validation error.
    Status OpenSegment(const std::string &peer, SegmentID &out);

    /// Release this engine's open reference without freeing the provider's data.
    /// @param[in] segment ID returned by OpenSegment. The last successful close invalidates the ID.
    /// @return K_OK on release. K_NOT_READY keeps the last reference usable. Retry after draining.
    Status CloseSegment(SegmentID segment);

    /// Wait for all accesses to end. Each request has its own execution budget.
    /// @param[in] requests Nonempty batch of reads and writes to authorized ranges.
    /// @return Ordered terminal results on acceptance, or a call error and no tasks.
    TransferResult TransferSync(const std::vector<Request> &requests);

    /// Submit a batch. Keep both ranges valid until each request is terminal.
    /// @param[in] requests Nonempty batch. The engine copies the required descriptors.
    /// @param[out] batchId Copyable local query handle, invalid on batch rejection.
    /// @param[out] requestIds One ID per input in order, empty on batch rejection.
    /// @return K_OK on full or partial acceptance. Check individual outcomes with Wait.
    Status TransferAsync(const std::vector<Request> &requests, BatchID &batchId,
                         std::vector<RequestID> &requestIds);

    /// Wait for all requests. Waiting never cancels work or consumes results.
    /// @param[in] batchId Batch returned by this engine.
    /// @param[in] timeoutUs Wait in microseconds. Use -1 to wait indefinitely or 0 to query.
    /// @return K_PENDING while any request remains active, otherwise K_OK or the selected error.
    Status Wait(const BatchID &batchId, int64_t timeoutUs = -1);

    /// Wait for one request independently of the other requests in the batch.
    /// @param[in] batchId Batch returned by this engine.
    /// @param[in] requestId ID issued for the selected request in this batch.
    /// @param[in] timeoutUs Wait in microseconds. Use -1 to wait indefinitely or 0 to query.
    /// @return K_PENDING if still active, otherwise the request status, or a call error.
    Status Wait(const BatchID &batchId, RequestID requestId, int64_t timeoutUs = -1);

    /// Request cancellation of one operation. Use Wait to confirm its final outcome.
    /// @param[in] batchId Batch returned by this engine.
    /// @param[in] requestId ID issued for the selected request in this batch.
    /// @return K_OK if accepted or K_NOT_SUPPORTED if independent cancellation is unavailable.
    Status CancelTransfer(const BatchID &batchId, RequestID requestId);
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_H
