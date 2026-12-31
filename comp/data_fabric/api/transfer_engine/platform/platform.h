#ifndef DATASYSTEM_TRANSFER_ENGINE_PLATFORM_PLATFORM_H
#define DATASYSTEM_TRANSFER_ENGINE_PLATFORM_PLATFORM_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "datasystem/plugin/plugin_loader.h"
#include "datasystem/resource_desc.h"
#include "datasystem/status.h"

namespace datasystem::v2 {

/**
 * @brief Identify the borrowed local range and the platform facts that still need verification.
 */
struct ProbeInput {
    void *addr;                         /**< Borrowed local base. */
    size_t size;                        /**< Nonzero byte count. */
    std::optional<MemoryDesc::Kind> kind;
    std::optional<int32_t> deviceId;
    std::optional<MemoryDesc::SharedMapping> shm;
    bool needDevice, needMapping, needNuma; /**< Probe only the requested properties. */
};

/**
 * @brief Describe a run of bytes with one NUMA hint or an unknown placement.
 */
struct NumaRange {
    uint64_t bytes;                     /**< Length in ascending address order. */
    std::optional<int32_t> node;        /**< Unknown is distinct from node zero. */
};

/**
 * @brief Return only the platform attributes established for the requested range.
 */
struct ProbeResult {
    std::string domain;                 /**< Local address domain, if established. */
    std::optional<MemoryDesc::Kind> kind;
    std::optional<int32_t> deviceId;
    std::optional<MemoryDesc::SharedMapping> shm;
    std::vector<NumaRange> ranges;      /**< Empty when no host hint is available. */
};

/**
 * @brief Build a lookup table at registration and serve placement hints during route selection.
 */
class NumaHints {
public:
    /**
     * @brief Build the NUMA lookup table for one registered block.
     * @param[in] size Registered block length in bytes.
     * @param[in] ranges Ordered nonempty ranges covering the entire block.
     * @return K_OK on success or a validation or allocation error.
     */
    Status Build(uint64_t size, const std::vector<NumaRange> &ranges);

    /**
     * @brief Look up the NUMA hint for a validated byte range.
     * @param[in] offset Byte offset from the registered base.
     * @param[in] bytes Length of the operation in bytes.
     * @return Node of the selected bucket, or no hint.
     */
    std::optional<int32_t> Lookup(uint64_t offset, uint64_t bytes) const;

private:
    uint64_t size_ = 0;
    std::vector<NumaRange> buckets_;
};

/**
 * @brief Implement platform-specific probing without taking ownership of external memory.
 */
class Platform {
public:
    /**
     * @brief Release probe state after the last probe returns. The caller owns the probed ranges.
     */
    virtual ~Platform() = default;

    /**
     * @brief Probe the requested attributes of a local range without taking ownership.
     * @param[in] input Borrowed local range, known attributes and requested facts.
     * @param[out] out Confirmed attributes only, valid on success.
     * @return K_OK, K_NOT_SUPPORTED if inapplicable, or the original probe error.
     */
    virtual Status Probe(const ProbeInput &input, ProbeResult &out) const = 0;
};

/**
 * @brief Create a platform probe without starting a transport or allocating user buffers.
 */
struct PlatformFactory : plugin::PluginFactory<Platform> {
    static constexpr char id[] = "datasystem.platform/1";
};

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_PLATFORM_PLATFORM_H
