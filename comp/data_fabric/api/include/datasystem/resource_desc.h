#ifndef DATASYSTEM_RESOURCE_DESC_H
#define DATASYSTEM_RESOURCE_DESC_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace datasystem::v2 {

/**
 * @brief Describe all native blocks in one allocator registration without transferring ownership.
 */
struct MemoryDesc {
    /** @brief Identify the memory medium independently of the allocator or transport. */
    enum class Kind { DRAM, HBM };

    /**
     * @brief Identify the backing object and offset of a local shared-memory mapping.
     */
    struct SharedMapping {
        int fd;           /**< Borrowed descriptor in the allocating process. */
        uint64_t offset;  /**< Byte offset of addr in the shared object. */
    };

    /**
     * @brief Describe a single contiguous memory range and its known placement.
     */
    struct Block {
        void *addr;       /**< Base address of the native block. */
        size_t size;      /**< Contiguous byte count starting at addr. */
        Kind kind;        /**< Physical memory type. */
        std::optional<int32_t> deviceId = std::nullopt;  /**< Runtime-local allocation device, if known. */
        std::optional<SharedMapping> shm = std::nullopt; /**< Shared mapping, if available. */
    };

    std::vector<Block> blocks;  /**< One entry per registration range, independent of arena count. */
};

/** @brief Identify the storage entry using the encoding defined by its allocator. */
using LocationID = uint64_t;
/** @brief Identify a file within the storage entry selected by Location. */
using FileID = uint64_t;

/**
 * @brief Identify one storage member. The request supplies the byte range.
 */
struct Location {
    /**
     * @brief Identify a file within the selected storage entry.
     */
    struct File {
        FileID fileId;    /**< Nonzero ID in the registered directory. */
    };

    /**
     * @brief Identify an object within the selected storage entry.
     */
    struct Object {
        std::string key;  /**< Complete object key within the registered bucket. */
    };

    LocationID locId = 0;
    std::variant<std::monostate, File, Object> member{};
};

/**
 * @brief Share an immutable storage registration snapshot with the transfer engine.
 */
class StorageDesc {
private:
    StorageDesc() = default;  /**< Only the allocator supplies initialized descriptors to callers. */
    struct State;
    std::shared_ptr<const State> state_;
    friend class StorageAllocator;
    friend class TransferEngine;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_RESOURCE_DESC_H
