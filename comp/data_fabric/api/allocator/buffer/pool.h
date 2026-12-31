#ifndef DATASYSTEM_ALLOCATOR_BUFFER_POOL_H
#define DATASYSTEM_ALLOCATOR_BUFFER_POOL_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "datasystem/buffer_allocator.h"
#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

/** @brief Normalized host settings used only during pool creation. */
struct HostOptions {
    enum class NumaPolicy { DEFAULT, BIND, INTERLEAVE };
    enum class PagePolicy { DEFAULT, THP, HUGETLB };

    NumaPolicy numaPolicy = NumaPolicy::DEFAULT;
    PagePolicy pagePolicy = PagePolicy::DEFAULT;
    std::vector<int32_t> numaNodes; /**< Ordered nodes. Repeated entries are meaningful. */
    size_t arenaCount = 1;         /**< Number of disjoint allocation partitions. */
    size_t interleaveBytes = 0;    /**< Required for INTERLEAVE, unused otherwise. */
    size_t alignmentBytes = 64;    /**< Object alignment in bytes. */
    bool populate = false;         /**< Touch pages after installing placement policies. */
    bool fallocate = false;        /**< Reserve file space for SHARED_MEMORY only. */
};

/** @brief Own a single mapping or runtime allocation and its release context. */
struct NativeBlock {
    /** @brief Release the native range after its arenas have been destroyed. */
    virtual ~NativeBlock() = default;
    MemoryDesc::Block desc{}; /**< Borrowed view copied by Describe(). */
};

/** @brief Manage one disjoint subrange of a native block using jemalloc. */
class Arena {
public:
    /** @brief Construct an empty arena before installing its hooks. */
    Arena();
    /** @brief Destroy the arena before releasing its hook storage. */
    ~Arena();

    /**
     * @brief Bind an empty arena to one partition, without acquiring native memory.
     * @param[in] addr First byte of the partition, borrowed until destruction.
     * @param[in] size Length of this partition in bytes.
     * @param[in] kind Memory medium controlling allowed page operations.
     * @param[in] alignmentBytes Validated object alignment.
     * @return K_OK on success or the initialization error.
     */
    Status Initialize(void *addr, size_t size, MemoryDesc::Kind kind, size_t alignmentBytes);

    /**
     * @brief Attempt a single allocation from this arena.
     * @param[in] size Positive request size in bytes.
     * @return Allocation base or nullptr if the request cannot be satisfied.
     */
    void *Allocate(size_t size);

private:
    struct Hooks;
    std::unique_ptr<Hooks> hooks_;
    int flags_ = 0;
};

/** @brief Share object allocation and registration snapshots across native plugins. */
class PooledAllocator : public BufferAllocator {
public:
    /** @brief Destroy initialized arenas before releasing the backing blocks. */
    ~PooledAllocator() override;

    /**
     * @brief Copy the native ranges in creation order.
     * @return A value snapshot that borrows addresses and file descriptors.
     */
    MemoryDesc Describe() const final;

    /**
     * @brief Try the preferred arena and at most one pass over the others.
     * @param[in] size Requested byte count.
     * @return The original base or nullptr on a zero or unsatisfied request.
     */
    void *Allocate(size_t size) final;

    /**
     * @brief Return an allocation to this pool with its original pointer.
     * @param[in] addr Base of an unused live allocation, or nullptr.
     */
    void Free(void *addr) final;

protected:
    /** @brief Start an empty pool for a native plugin to initialize. */
    PooledAllocator() = default;

    /**
     * @brief Adopt one block during initialization and build its disjoint arenas.
     * @param[in] block Exclusive ownership of a prepared range and its release context.
     * @param[in] arenaCount Positive number of equal partitions within this block.
     * @param[in] alignmentBytes Validated object alignment.
     * @return K_OK on success. On error the factory must discard the incomplete instance.
     */
    Status AddBlock(std::unique_ptr<NativeBlock> block, size_t arenaCount, size_t alignmentBytes);

private:
    std::vector<std::unique_ptr<NativeBlock>> blocks_;
    std::vector<std::unique_ptr<Arena>> arenas_;
    std::atomic<size_t> next_{0};
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_ALLOCATOR_BUFFER_POOL_H
