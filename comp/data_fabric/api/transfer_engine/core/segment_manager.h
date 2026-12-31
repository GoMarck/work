#ifndef DATASYSTEM_TRANSFER_ENGINE_CORE_SEGMENT_MANAGER_H
#define DATASYSTEM_TRANSFER_ENGINE_CORE_SEGMENT_MANAGER_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "datasystem/resource_desc.h"
#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"
#include "datasystem/transfer_engine/transport/transport.h"

namespace datasystem::v2 {

/** @brief Track registration readiness, revocation and isolation while access drains. */
enum class RegistrationState { PREPARING, READY, REVOKING, ISOLATED };

/**
 * @brief Track the permissions and cleanup state of one local registration batch.
 * @note Keep the original batch identity and each backend's cleanup progress until revocation completes.
 */
struct LocalRegistration {
    RegistrationState state;
    Permission mode;                 /**< Upper bound on peer access. */
    std::vector<std::shared_ptr<const BufferDesc>> blocks;
};

/**
 * @brief Hold the immutable resources and version of one published peer segment.
 * @note Storage entries keep their original indices and effective permissions.
 */
struct SegmentSnapshot {
    std::string instanceId;           /**< Provider identity, distinct across engine instances. */
    uint64_t version;
    std::vector<std::shared_ptr<const BufferDesc>> buffers;
};

/**
 * @brief Track open references and the latest accepted snapshot for one peer.
 */
struct PeerSegment {
    SegmentID id;
    std::string peer;
    size_t opens;
    uint64_t queryEpoch;              /**< Local refresh round, never exported. */
    std::shared_ptr<const SegmentSnapshot> current;
};

/**
 * @brief Publish registrations and resolve authorized request ranges for one engine.
 */
class SegmentManager {
public:
    /**
     * @brief Prepare and publish all blocks in one allocator snapshot.
     * @param[in] desc Complete allocator snapshot retained by the caller.
     * @param[in] mode Maximum peer access for this batch.
     * @return K_OK after publication, the original error after rollback, or K_ROLLBACK_INCOMPLETE
     *         to retain the original batch and resume cleanup through UnregisterMemory.
     */
    Status RegisterMemory(const MemoryDesc &desc, Permission mode);

    /**
     * @brief Drain and remove the original allocator registration without freeing its memory.
     * @param[in] desc Original batch or its unchanged equivalent.
     * @return K_OK after revocation or rollback, K_NOT_READY while draining, or a validation error.
     */
    Status UnregisterMemory(const MemoryDesc &desc);

    /**
     * @brief Probe and register external memory ranges as a single batch.
     * @param[in] ranges External address and byte count pairs in one batch.
     * @param[in] mode Peer access limit for all ranges.
     * @return K_OK after publication, the original error after rollback, or K_ROLLBACK_INCOMPLETE
     *         to retain all ranges and resume cleanup through UnregisterMemory.
     */
    Status RegisterMemory(const std::vector<std::pair<void *, size_t>> &ranges,
                          Permission mode);

    /**
     * @brief Drain and remove the complete external range registration.
     * @param[in] ranges All original ranges of the same registration.
     * @return K_OK after revocation or rollback, K_NOT_READY while busy, or a validation error.
     */
    Status UnregisterMemory(const std::vector<std::pair<void *, size_t>> &ranges);

    /**
     * @brief Publish the storage members and permissions of one allocator instance.
     * @param[in] desc Immutable snapshot of the storage instance.
     * @param[in] mode Peer access limit subject to member restrictions.
     * @return OK for a new or identical registration, or an error on conflict.
     */
    Status RegisterStorage(const StorageDesc &desc, Permission mode);

    /**
     * @brief Drain and remove the storage registration without freeing its allocations.
     * @param[in] desc Original snapshot or its unchanged equivalent.
     * @return OK after revocation, K_NOT_READY while draining, or an error.
     */
    Status UnregisterStorage(const StorageDesc &desc);

    /**
     * @brief Open a peer snapshot without establishing a data connection.
     * @param[in] peer Provider key resolved through the selected control channel.
     * @param[out] out Local handle valid only on success.
     * @return OK with one more open reference or an exchange or validation error.
     */
    Status OpenSegment(const std::string &peer, SegmentID &out);

    /**
     * @brief Release one open reference to the peer segment.
     * @param[in] segment Local peer handle owned by this engine.
     * @return OK after releasing one open reference or K_NOT_READY if the last is busy.
     */
    Status CloseSegment(SegmentID segment);

    /**
     * @brief Encode the current local segment for the control plane.
     * @param[out] out Full encoded local snapshot on success.
     * @return OK if export succeeded or the original encoding error.
     */
    Status ExportSegmentDesc(std::string &out) const;

    /**
     * @brief Resolve the local and target ranges or request a shared snapshot refresh.
     * @param[in] request One original memory request with a validated byte range.
     * @param[out] source Local access reference, empty for unregistered host memory.
     * @param[out] target Required access reference on success.
     * @param[out] refresh True only if the caller must await a shared refresh.
     * @return OK with both ranges checked or an item-specific status.
     */
    Status ResolveMemory(const Request &request,
                         std::shared_ptr<const BufferDesc> &source,
                         std::shared_ptr<const BufferDesc> &target,
                         bool &refresh);

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_CORE_SEGMENT_MANAGER_H
