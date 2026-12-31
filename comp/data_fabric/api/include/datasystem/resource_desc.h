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

struct MemoryDesc {
    enum class Kind { DRAM, HBM };

    struct SharedMapping {
        int fd;           // Borrowed descriptor in the allocating process.
        uint64_t offset;  // Byte offset of addr in the shared object.
    };

    struct Block {
        void *addr;       // Base address of the native block.
        size_t size;      // Contiguous byte count starting at addr.
        Kind kind;        // Physical memory type.
        std::optional<int32_t> deviceId = std::nullopt;  // Allocation device, if applicable.
        std::optional<SharedMapping> shm = std::nullopt; // Shared mapping, if available.
    };

    std::vector<Block> blocks;  // All initialized native blocks of this allocator.
};

using LocationID = uint64_t;
using FileID = uint64_t;

// The member identifies the storage target. Request carries the byte range.
struct Location {
    struct File {
        FileID fileId;    // Nonzero ID in the registered directory.
    };

    struct Object {
        std::string key;  // Complete object key within the registered bucket.
    };

    LocationID locId = 0;
    std::variant<std::monostate, File, Object> member{};
};

// Read-only description of an initialized storage instance.
class StorageDesc {
private:
    StorageDesc() = default;  // Only the allocator supplies initialized descriptors to callers.
    struct State;
    std::shared_ptr<const State> state_;
    friend class StorageAllocator;
    friend class TransferEngine;
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_RESOURCE_DESC_H
