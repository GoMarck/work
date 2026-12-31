#ifndef DATASYSTEM_ALLOCATOR_BUFFER_ALLOCATORS_H
#define DATASYSTEM_ALLOCATOR_BUFFER_ALLOCATORS_H

#include <cstdint>
#include <string>

#include "datasystem/allocator/buffer/pool.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

/** @brief Manage a private host mapping in the private plugin. */
class PrivateMemoryAllocator final : public PooledAllocator {
public:
    /**
     * @brief Prepare a private host mapping before publishing the pool.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON settings borrowed only for this initialization.
     * @return K_OK on success, K_INVALID for bad options, or the native setup error.
     */
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
};

/** @brief Manage a single shared host mapping in the shm plugin. */
class ShmAllocator final : public PooledAllocator {
public:
    /**
     * @brief Prepare a single shared host mapping before publishing the pool.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON settings borrowed only for this initialization.
     * @return K_OK on success, K_INVALID for bad options, or the native setup error.
     */
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
};

/** @brief Manage one host block per Ascend device in the fabric plugin. */
class FabricMemoryAllocator final : public PooledAllocator {
public:
    /**
     * @brief Prepare one host block per Ascend device before publishing the pool.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON settings borrowed only for this initialization.
     * @return K_OK on success, K_INVALID for bad options, or the native setup error.
     */
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
};

/** @brief Manage memory on one Ascend device in the ascend plugin. */
class AscendDeviceAllocator final : public PooledAllocator {
public:
    /**
     * @brief Prepare memory on one Ascend device before publishing the pool.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON settings borrowed only for this initialization.
     * @return K_OK on success, K_INVALID for bad options, or the native setup error.
     */
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
};

/** @brief Manage memory on one CUDA device in the cuda plugin. */
class CudaDeviceAllocator final : public PooledAllocator {
public:
    /**
     * @brief Prepare memory on one CUDA device before publishing the pool.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON settings borrowed only for this initialization.
     * @return K_OK on success, K_INVALID for bad options, or the native setup error.
     */
    Status Initialize(uint64_t capacity, const std::string &extraArgs);
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_ALLOCATOR_BUFFER_ALLOCATORS_H
