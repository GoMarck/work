#ifndef DATASYSTEM_BUFFER_ALLOCATOR_H
#define DATASYSTEM_BUFFER_ALLOCATOR_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

/**
 * @brief Manage local memory blocks. The caller keeps allocations alive through the last access.
 */
class BufferAllocator {
public:
    /** @brief Choose the native source of memory for this allocator. */
    enum class Type { SHM, FABRIC_MEMORY, DEVICE };

    /**
     * @brief Destroy the allocator after all allocations and registrations have been released.
     */
    virtual ~BufferAllocator() = default;

    /**
     * @brief Create and initialize an allocator for local memory.
     * @param[in] type Implementation used to obtain memory.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON object string parsed by the selected implementation.
     * @param[out] out Empty owner receiving the initialized allocator on success.
     * @return K_OK on success, K_INVALID for invalid configuration, or a setup error.
     */
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<BufferAllocator> &out);

    /**
     * @brief Describe the initialized native blocks without allocating object space.
     * @return A snapshot of all initialized blocks and their known attributes.
     */
    virtual MemoryDesc Describe() const = 0;

    /**
     * @brief Allocate one contiguous range from an initialized block.
     * @param[in] size Positive number of requested bytes.
     * @return The allocation base, or nullptr for zero size or insufficient contiguous space.
     */
    virtual void *Allocate(size_t size) = 0;

    /**
     * @brief Return a live allocation to the issuing allocator.
     * @param[in] addr Original allocation base. A null pointer is a no-op.
     * @pre All uses have ended. Return each allocation exactly once.
     */
    virtual void Free(void *addr) = 0;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_BUFFER_ALLOCATOR_H
