#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>
#include <datasystem/status.h>

namespace datasystem::plugin {

struct PluginInfo {
    std::string name;                 ///< Implementation name within the requested interface.
    std::vector<std::byte> metadata;   ///< Discovery data interpreted by the owning module.
};

class Loader {
public:
    /// List packaged implementations without opening their libraries.
    /// @tparam F Factory type identifying the requested interface.
    /// @param[out] out Matching entries, empty on failure.
    /// @return K_OK for a valid index, including an empty result.
    template<class F>
    Status List(std::vector<PluginInfo> &out) const;

    /// Obtain a factory for a named implementation.
    /// @param[in] name Implementation name, never a library path.
    /// @param[out] out Verified factory on success, unbound on failure.
    /// Concurrent callers share one attempt. Only successful loads are cached.
    /// @return The original status of this attempt. A later call may try again.
    template<class F>
    Status Load(const std::string &name, F &out) const;
};

template<class Product, class... Args>
class Factory {
public:
    /// Create a distinct instance using the bound implementation.
    /// @param[in] args Inputs defined by the owning module.
    /// @param[out] out Must be empty on entry. Receives ownership on success.
    /// @return K_OK with a non-null instance or the creation error.
    Status Create(Args... args, std::unique_ptr<Product> &out) const;

private:
    friend class Loader;
    std::shared_ptr<const void> binding_;  // Verified factory entry retained by the loader.
};

} // namespace datasystem::plugin
