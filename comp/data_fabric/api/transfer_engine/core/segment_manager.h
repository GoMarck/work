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

enum class RegistrationState { PREPARING, READY, REVOKING, ISOLATED };

struct LocalRegistration {
    RegistrationState state;
    Permission mode;                 // Upper bound on peer access.
    std::vector<std::shared_ptr<const BufferDesc>> blocks;
    // The manager keeps the original batch identity and per-backend cleanup progress.
};

struct SegmentSnapshot {
    std::string instanceId;           // Provider identity, distinct across engine instances.
    uint64_t version;
    std::vector<std::shared_ptr<const BufferDesc>> buffers;
    // Storage entries keep their original indices and effective permissions.
};

struct PeerSegment {
    SegmentID id;
    std::string peer;
    size_t opens;
    uint64_t queryEpoch;              // Local refresh round, never exported.
    std::shared_ptr<const SegmentSnapshot> current;
};

class SegmentManager {
public:
    /// @param[in] desc Complete allocator snapshot retained by the caller.
    /// @param[in] mode Maximum peer access for this batch.
    /// @return OK after atomic publication or the original error after rollback or isolation.
    Status RegisterMemory(const MemoryDesc &desc, Permission mode);

    /// @param[in] desc Original batch or its unchanged equivalent.
    /// @return OK after revocation, K_NOT_READY while draining, or a validation error.
    Status UnregisterMemory(const MemoryDesc &desc);

    /// @param[in] ranges External address and byte count pairs in one batch.
    /// @param[in] mode Peer access limit for all ranges.
    /// @return OK after every range is published, or the registration error.
    Status RegisterMemory(const std::vector<std::pair<void *, size_t>> &ranges,
                          Permission mode);

    /// @param[in] ranges All original ranges of the same registration.
    /// @return OK when drained, K_NOT_READY while busy, or a validation error.
    Status UnregisterMemory(const std::vector<std::pair<void *, size_t>> &ranges);

    /// @param[in] desc Immutable snapshot of the storage instance.
    /// @param[in] mode Peer access limit subject to member restrictions.
    /// @return OK for a new or identical registration, or an error on conflict.
    Status RegisterStorage(const StorageDesc &desc, Permission mode);

    /// @param[in] desc Original snapshot or its unchanged equivalent.
    /// @return OK after revocation, K_NOT_READY while draining, or an error.
    Status UnregisterStorage(const StorageDesc &desc);

    /// @param[in] peer Provider key resolved through the selected control channel.
    /// @param[out] out Local handle valid only on success.
    /// @return OK with one more open reference or an exchange or validation error.
    Status OpenSegment(const std::string &peer, SegmentID &out);

    /// @param[in] segment Local peer handle owned by this engine.
    /// @return OK after releasing one open reference or K_NOT_READY if the last is busy.
    Status CloseSegment(SegmentID segment);

    /// @param[out] out Full encoded local snapshot on success.
    /// @return OK if export succeeded or the original encoding error.
    Status ExportSegmentDesc(std::string &out) const;

    /// @param[in] request One original memory request with a validated byte range.
    /// @param[out] source Local access reference, empty for unregistered host memory.
    /// @param[out] target Required access reference on success.
    /// @param[out] refresh True only if the caller must await a shared refresh.
    /// @return OK with both ranges checked or an item-specific status.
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
