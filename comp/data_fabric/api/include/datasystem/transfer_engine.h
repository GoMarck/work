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

/**
 * @brief Identify a segment within the engine that opened it.
 */
using SegmentID = uint64_t;
inline constexpr SegmentID LOCAL_SEGMENT = 0;  /**< Resources registered by this engine. */

/**
 * @brief Fetch an authorized segment description through the host control channel.
 * @param[in] peer Peer to resolve via the authenticated host channel.
 * @param[in] timeoutUs Positive remaining budget of this control call in microseconds.
 * @param[out] out Complete encoded snapshot, valid only on success.
 * @return K_OK on success or the original exchange error.
 */
using SegmentDescProvider = std::function<Status(
    const std::string &peer, int64_t timeoutUs, std::string &out)>;

/**
 * @brief Describe one transfer between the initiator buffer and an authorized target range.
 */
struct Request {
    /** @brief READ fills the initiator buffer. WRITE reads from it. */
    enum class OpCode { READ, WRITE };

    OpCode opcode;           /**< READ from the target or WRITE to it. */
    void *source;            /**< Initiator buffer. READ fills it. WRITE reads from it. */
    SegmentID targetId;      /**< Segment of the resource provider, even for direct I/O. */
    uint64_t targetOffset;   /**< Published memory address or absolute byte offset in the storage member. */
    size_t length;           /**< Positive byte count valid for both ranges. */
    uint64_t timeoutUs = 0;  /**< Per-task timeout in microseconds. Zero is unlimited. */
    std::optional<Location> location = std::nullopt;  /**< Required for storage. Omit for memory. */
};

/** @brief Report the progress or terminal outcome of a transfer. */
enum class TransferState {
    kInitial, kPending, kInvalid, kCanceled, kCompleted, kTimeout, kFailed
};

/**
 * @brief Report the state and error of one request or the aggregate state of a batch.
 */
struct TransferTaskStatus {
    TransferState state = TransferState::kInitial; /**< Terminal when returned by TransferSync. */
    Status error;                                /**< K_OK on complete delivery, otherwise the cause. */
};

/**
 * @brief Expose the call status and the ordered results of a synchronous batch.
 */
struct TransferResult {
    Status callStatus;                     /**< Check acceptance before reading the results. */
    TransferTaskStatus overall;            /**< Final summary of an accepted synchronous batch. */
    std::vector<TransferTaskStatus> tasks; /**< One terminal result per input, empty on rejection. */
};

class Transport;

/**
 * @brief Copies share the query record. Destroying a copy never cancels work.
 */
class BatchID {
public:
    /**
     * @brief Create an invalid handle that the engine can assign on submission.
     */
    BatchID() = default;

private:
    friend class TransferEngine;
    friend class TransferExecutor;  // Engine-internal batch creation and result publication.
    friend class Transport;
    struct Record;
    std::shared_ptr<const Record> record_;
};

/**
 * @brief Zero-based index into the original request vector. Pair with the issuing batch.
 */
enum class RequestID : uint64_t {};

/**
 * @brief Select one peer access mode for a memory batch or a storage instance.
 */
enum class Permission {
    RDONLY,  /**< Allow READ only. */
    WRONLY,  /**< Allow WRITE only. */
    RDWR     /**< Allow both READ and WRITE. */
};

/** @brief Indicate the severity of a record delivered to the logging callback. */
enum class LogSeverity { DEBUG, INFO, WARNING, ERROR, FATAL };

/**
 * @brief Receive one log record from the process-wide logging callback.
 * @param[in] severity Severity of the message.
 * @param[in] file Original source file. Valid only during this call.
 * @param[in] line Original source line.
 * @param[in] message Log text including component and available correlation IDs.
 *                    Copy the text before returning if it will be queued.
 */
using LogProvider = std::function<void(LogSeverity severity, std::string_view file,
                                       int line, std::string_view message)>;

/**
 * @brief Supply the trace identifier for one submission.
 * @return The caller's trace ID or an empty string when tracing is inactive.
 */
using TraceIdProvider = std::function<std::string()>;

/**
 * @brief Record cumulative observations per histogram bucket.
 */
struct HistogramSnapshot {
    std::vector<uint64_t> upperBounds;  /**< Bucket limits in the metric's unit. */
    std::vector<uint64_t> counts;       /**< Observations per bucket since startup. */
    uint64_t sum = 0;                  /**< Sum of all observed values. */
};

/**
 * @brief Report the counters, gauges and histograms of one transport instance.
 */
struct TransportMetrics {
    uint64_t attempts = 0;             /**< Operations submitted to this backend by TE. */
    std::map<std::string, uint64_t> counters;
    std::map<std::string, int64_t> gauges;
    std::map<std::string, HistogramSnapshot> histograms;
};

/**
 * @brief Snapshot the cumulative metrics of one engine and its transports.
 */
struct MetricsSnapshot {
    uint64_t batches = 0;              /**< Accepted batches. */
    uint64_t requests = 0;             /**< Original requests in accepted batches. */
    uint64_t successfulRequests = 0;   /**< Completed requests, counted once. */
    uint64_t successfulBytes = 0;      /**< Logical payload bytes of completed requests. */
    HistogramSnapshot requestLatencyUs;
    std::map<std::string, TransportMetrics> transports;  /**< Keyed by plugin name. */
};

/**
 * @brief Transfer data between existing ranges. Resource ownership stays with the provider.
 */
class TransferEngine {
public:
    /**
     * @brief Configure one engine instance before initialization.
     */
    struct Config {
        /** @brief Choose the built-in control service or a host-provided exchange callback. */
        enum class Mode { P2P, EMBEDDED };
        /** @brief Map transport names to private JSON configuration strings. */
        using Transports = std::map<std::string, std::string>;

        /**
         * @brief Construct an instance configuration with the engine defaults.
         */
        Config();

        Mode mode;              /**< Control channel mode. */
        std::string ip;         /**< P2P control IP. Leave empty for automatic selection. */
        Transports transports;  /**< Backend name to private JSON object text. Empty selects automatic discovery. */
    };

    /**
     * @brief Save the default configuration.
     */
    TransferEngine();

    /**
     * @brief Copy a typed configuration for the next Initialize call.
     * @param[in] config Instance configuration copied at construction.
     */
    explicit TransferEngine(const Config &config);

    /**
     * @brief Save the JSON configuration for parsing during Initialize.
     * @param[in] configJson JSON configuration copied at construction.
     */
    explicit TransferEngine(const std::string &configJson);

    /**
     * @brief Install the host callback that resolves peer segment descriptions.
     * @pre Set the callback before Initialize in EMBEDDED mode.
     * @param[in] provider Thread-safe callback copied by the engine. The last setting wins.
     */
    void SetSegmentDescProvider(const SegmentDescProvider &provider);

    /**
     * @brief Copy the optional callback before Initialize(). Invoke it once per submission.
     * @param[in] provider Thread-safe callback returning the caller's trace ID or an empty string.
     */
    void SetTraceIdProvider(const TraceIdProvider &provider);

    /**
     * @brief Set the process-wide log callback. Do not call from inside the callback.
     * @param[in] provider Thread-safe callback copied by the library.
     *                     Pass an empty callback to restore built-in logging.
     */
    static void SetLogProvider(const LogProvider &provider);

    /**
     * @brief Initialize this instance once. Create a new instance after a failed attempt.
     * @return K_OK when ready, K_INVALID for a repeated call, or the startup error.
     */
    [[nodiscard]] Status Initialize();

    /**
     * @brief Stop accepting new work and initiate cleanup without waiting for device completion.
     * @pre Before calling, unregister external ranges that the application needs to reclaim.
     * Keep any remaining caller-owned resources alive. Repeated calls are safe.
     */
    void Finalize();

    /**
     * @brief Finalize the engine if the caller has not already done so.
     */
    ~TransferEngine();

    /** @brief Disallow copying an engine and its instance-owned resources. */
    TransferEngine(const TransferEngine &) = delete;

    /** @brief Disallow assignment between independent engine instances. */
    TransferEngine &operator=(const TransferEngine &) = delete;

    /**
     * @brief Check whether the engine is ready for transfers.
     * @return True after successful initialization while the engine accepts work.
     */
    bool Available() const;

    /**
     * @brief Read the control endpoint assigned to this P2P engine.
     * @pre The engine has successfully initialized in P2P mode.
     * @return The local control address in ip:port form for a peer to open.
     */
    std::string GetLocalAddress() const;

    /**
     * @brief Read cumulative metrics for this engine.
     * @return A value snapshot of this instance's metrics. Reading it resets no counters.
     */
    [[nodiscard]] MetricsSnapshot GetMetrics() const;

    /**
     * @brief Register all allocator blocks as one batch. Keep the memory valid until unregistered.
     * @param[in] desc Unmodified snapshot returned by the allocator.
     * @param[in] mode Peer access limit for all blocks. Defaults to read and write.
     * @return K_OK if every block meets the transport requirements, K_INVALID for an invalid mode or descriptor.
     *         Return the original error after rollback. On K_ROLLBACK_INCOMPLETE keep all blocks alive
     *         and continue cleanup with UnregisterMemory using the original descriptor.
     */
    Status RegisterMemory(const MemoryDesc &desc, Permission mode = Permission::RDWR);

    /**
     * @brief Probe and register external ranges as one batch. Keep them valid until unregistered.
     * @param[in] ranges Nonempty list of (base address, byte count) pairs.
     * @param[in] mode Peer access limit for all ranges. Defaults to read and write.
     * @return K_OK if every range meets the engine's transport requirements,
     *         K_INVALID for an invalid mode or range, or the original error after rollback.
     *         On K_ROLLBACK_INCOMPLETE retain all ranges and pass the full list to UnregisterMemory.
     */
    Status RegisterMemory(const std::vector<std::pair<void *, size_t>> &ranges,
                          Permission mode = Permission::RDWR);

    /**
     * @brief Stop new accesses and drain a complete allocator batch without freeing its memory.
     * @param[in] desc Original allocator snapshot or its unchanged equivalent.
     * @return K_OK after revocation or completed rollback, K_INVALID for a mismatch,
     *         or K_NOT_READY to retain all ranges and retry the same input.
     */
    Status UnregisterMemory(const MemoryDesc &desc);

    /**
     * @brief Stop new accesses and drain a complete external batch without freeing its memory.
     * @param[in] ranges All original (base address, byte count) pairs from one registration.
     * @return K_OK after revocation or completed rollback, K_INVALID for a mismatch,
     *         or K_NOT_READY to retain all ranges and retry the same input.
     */
    Status UnregisterMemory(const std::vector<std::pair<void *, size_t>> &ranges);

    /**
     * @brief Register a storage instance in the local segment without allocating space.
     * @param[in] desc Snapshot returned by StorageAllocator::Describe().
     * @param[in] mode Peer access limit for this instance. Defaults to read and write.
     * @return K_OK for a new or identical registration, K_INVALID for a conflict or invalid mode.
     */
    Status RegisterStorage(const StorageDesc &desc, Permission mode = Permission::RDWR);

    /**
     * @brief Drain and unregister a storage instance without freeing its allocations.
     * @param[in] desc Original registration snapshot or an equivalent one from the same instance.
     * @return K_OK when drained, K_INVALID for an unknown or mismatched descriptor,
     *         or K_NOT_READY while busy. Keep the storage valid and retry after draining.
     */
    Status UnregisterStorage(const StorageDesc &desc);

    /**
     * @brief Encode the current local segment for an authorized peer.
     * @param[out] out Encoded snapshot of all peer-accessible registrations, valid on success.
     * @return K_OK on success or the export error.
     */
    Status ExportSegmentDesc(std::string &out);

    /**
     * @brief Verify and cache the snapshot without a data connection or native import.
     * @param[in] peer Control address (ip:port) in P2P or a unique host-resolved key in EMBEDDED.
     * @param[out] out Engine-local handle for this peer, valid on success.
     * @return K_OK after acquiring one open reference, or the exchange or validation error.
     */
    Status OpenSegment(const std::string &peer, SegmentID &out);

    /**
     * @brief Release this engine's open reference without freeing the provider's data.
     * @param[in] segment ID returned by OpenSegment. The last successful close invalidates the ID.
     * @return K_OK on release. K_NOT_READY keeps the last reference usable. Retry after draining.
     */
    Status CloseSegment(SegmentID segment);

    /**
     * @brief Wait for all accesses to end. Each request has its own execution budget.
     * @param[in] requests Nonempty batch of reads and writes to authorized ranges.
     * @return Ordered terminal results on acceptance, or a call error and no tasks.
     */
    TransferResult TransferSync(const std::vector<Request> &requests);

    /**
     * @brief Submit a batch. Keep both ranges valid until each request is terminal.
     * @param[in] requests Nonempty batch. The engine copies the required descriptors.
     * @param[out] batchId Copyable local query handle, invalid on batch rejection.
     * @param[out] requestIds One ID per input in order, empty on batch rejection.
     * @return K_OK on full or partial acceptance. Check individual outcomes with Wait.
     */
    Status TransferAsync(const std::vector<Request> &requests, BatchID &batchId,
                         std::vector<RequestID> &requestIds);

    /**
     * @brief Wait for all requests. Waiting never cancels work or consumes results.
     * @param[in] batchId Batch returned by this engine.
     * @param[in] timeoutUs Wait in microseconds. Use -1 to wait indefinitely or 0 to query.
     * @return K_PENDING while any request remains active, otherwise K_OK or the selected error.
     */
    Status Wait(const BatchID &batchId, int64_t timeoutUs = -1);

    /**
     * @brief Wait for one request independently of the other requests in the batch.
     * @param[in] batchId Batch returned by this engine.
     * @param[in] requestId ID issued for the selected request in this batch.
     * @param[in] timeoutUs Wait in microseconds. Use -1 to wait indefinitely or 0 to query.
     * @return K_PENDING if still active, otherwise the request status, or a call error.
     */
    Status Wait(const BatchID &batchId, RequestID requestId, int64_t timeoutUs = -1);

    /**
     * @brief Request cancellation of one operation. Use Wait to confirm its final outcome.
     * @param[in] batchId Batch returned by this engine.
     * @param[in] requestId ID issued for the selected request in this batch.
     * @return K_OK if accepted or K_NOT_SUPPORTED if independent cancellation is unavailable.
     */
    Status CancelTransfer(const BatchID &batchId, RequestID requestId);

private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_H
