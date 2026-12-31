#ifndef DATASYSTEM_STORAGE_ALLOCATOR_H
#define DATASYSTEM_STORAGE_ALLOCATOR_H

#include <cstdint>
#include <memory>
#include <string>

#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

/**
 * @brief Report the current capacity and contiguous allocation limit of one storage scope.
 */
struct SpaceInfo {
    uint64_t capacity;       /**< Total managed bytes, counting each physical range once. */
    uint64_t freeBytes;      /**< Available bytes across the managed ranges. */
    uint64_t maxFreeExtent;  /**< Largest single request currently satisfiable in bytes. */
};

/**
 * @brief Reserve and release storage ranges. The caller coordinates their lifetime with active transfers.
 */
class StorageAllocator {
public:
    /** @brief Select the storage implementation for this allocation scope. */
    enum class Type { LOCAL_DISK, NVME };
    static constexpr uint64_t ALL_CAPACITY = 0;

    /**
     * @brief One complete reservation retained by the caller until Free succeeds.
     */
    struct Allocation {
        Location location;    /**< Storage member selected by this allocator. */
        uint64_t offset = 0;  /**< Byte offset from the file or namespace origin. */
        uint64_t length = 0;  /**< Usable bytes, excluding alignment padding. */
    };

    /**
     * @brief Release runtime handles after all accesses to the storage scope have ended.
     */
    virtual ~StorageAllocator() = default;

    /**
     * @brief Create an allocator for one managed storage scope.
     * @param[in] type Implementation used to manage the scope.
     * @param[in] capacity Aggregate byte limit or ALL_CAPACITY for the entire scope.
     * @param[in] extraArgs JSON object string parsed by the selected implementation.
     * @param[out] out Empty owner receiving the initialized allocator on success.
     * @return K_OK on success, K_INVALID for invalid configuration, or a setup error.
     */
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<StorageAllocator> &out);

    /**
     * @brief Describe the initialized storage scope without reserving space.
     * @return A copyable, read-only snapshot for both registration and unregistration.
     */
    virtual StorageDesc Describe() const = 0;

    /**
     * @brief Reserve a single contiguous range in the managed scope.
     * @param[in] size Positive number of usable bytes requested.
     * @param[out] out Complete allocation on success. Unchanged on failure.
     * @return K_OK on success, K_INVALID for zero size or K_NO_SPACE if unavailable.
     */
    virtual Status Allocate(uint64_t size, Allocation &out) = 0;

    /**
     * @brief Return a complete allocation after all uses have ended.
     * @param[in,out] allocation Original allocation. Reset to Allocation{} on success.
     *                          Unchanged on failure.
     * @pre The owner has verified the current allocation and ended all access.
     * @note Physical reclamation may finish after the allocation is released.
     */
    virtual void Free(Allocation &allocation) = 0;

    /**
     * @brief Inspect available space without reserving it.
     * @param[out] info Consistent snapshot of this instance on success.
     * @return K_OK on success or an error with the output unchanged.
     */
    virtual Status GetSpaceInfo(SpaceInfo &info) const = 0;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_STORAGE_ALLOCATOR_H
