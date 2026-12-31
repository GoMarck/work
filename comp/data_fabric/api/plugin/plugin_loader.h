#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include <datasystem/status.h>
#include "plugin/plugin_export.h"

namespace datasystem::plugin {

struct PluginInfo {
    std::string name;
    std::vector<std::byte> metadata;  // Interpreted by the owning module.
};

// Generated once for the host. Entries and file names have static storage duration.
struct IndexEntry {
    Record record;
    const char *fileName;
    std::array<unsigned char, 32> sha256;
};

/// Generated in the host. No plugin needs to call this function.
/// @param[out] count Number of immutable entries.
/// @return Pointer to the first entry, or nullptr for an empty package.
const IndexEntry *PackageEntries(size_t &count) noexcept;

class PluginLoader {
public:
    /// @param[in] directory Trusted directory selected by the hosting library.
    /// @param[in] entries Immutable package index, null only for an empty package.
    /// @param[in] count Number of entries in the index.
    PluginLoader(const std::string &directory, const IndexEntry *entries, size_t count)
        : directory_(directory), entries_(entries), count_(count)
    {
    }

    /// @tparam F Concrete factory type identifying the requested plugin interface.
    /// @param[out] out Matching entries, empty on failure.
    /// @return K_OK for a valid index, including an empty result. No plugin is opened.
    template<class F>
    Status List(std::vector<PluginInfo> &out) const
    {
        out.clear();
        std::vector<PluginInfo> tmp;
        Status rc = ListById(F::id, tmp);
        if (rc.IsOk()) {
            out = std::move(tmp);
        }
        return rc;
    }

    /// @param[in] name Implementation name, never a library path.
    /// @param[out] out Verified factory on success, unbound on failure.
    /// @return Status of this attempt. Concurrent callers share the same attempt.
    template<class F>
    Status Load(const std::string &name, F &out) const
    {
        out.binding_.reset();
        std::shared_ptr<const void> binding;
        auto valid = [](const void *slot) noexcept {
            using Creator = typename F::Creator;
            return slot && *static_cast<const Creator *>(slot) != nullptr;
        };
        Status rc = LoadById(F::id, name, valid, binding);
        if (rc.IsOk()) {
            out.binding_ = std::move(binding);
        }
        return rc;
    }

private:
    // The host implements these two non-template operations and owns the process cache.
    Status ListById(const char *id, std::vector<PluginInfo> &out) const;
    using CreatorCheck = bool (*)(const void *) noexcept;
    Status LoadById(const char *id, const std::string &name, CreatorCheck valid,
                    std::shared_ptr<const void> &out) const;

    const std::string directory_;
    const IndexEntry *const entries_;
    const size_t count_;
};

template<class Product, class... Args>
class PluginFactory {
public:
    using Creator = Status (*)(Args..., std::unique_ptr<Product> &);

    /// @param[in] args Inputs defined by the owning module.
    /// @param[out] out Must be empty on entry. Receives ownership only on success.
    /// @return Original creation error, K_NOT_READY if unbound, or K_OK with an instance.
    Status Create(Args... args, std::unique_ptr<Product> &out) const
    {
        if (out) {
            return Status(K_INVALID, "Expected an empty plugin output");
        }
        if (!binding_) {
            return Status(K_NOT_READY, "Unbound plugin factory");
        }
        try {
            const auto create = *static_cast<const Creator *>(binding_.get());
            std::unique_ptr<Product> tmp;
            Status rc = create(std::forward<Args>(args)..., tmp);
            if (!rc.IsOk()) {
                return rc;
            }
            if (!tmp) {
                return Status(K_RUNTIME_ERROR, "Plugin returned an empty instance");
            }
            out = std::move(tmp);
            return Status::OK();
        } catch (const std::bad_alloc &) {
            return Status(K_OUT_OF_MEMORY, "Plugin allocation failed");
        } catch (...) {
            return Status(K_RUNTIME_ERROR, "Plugin construction threw an exception");
        }
    }

    /// Export adapter instantiated in the plugin. Callers use Create, never Construct.
    /// @param[in] args Constructor arguments for the implementation.
    /// @param[out] out Empty temporary owned by Create.
    /// @return K_OK on successful construction.
    template<class Impl>
    static Status Construct(Args... args, std::unique_ptr<Product> &out)
    {
        out = std::make_unique<Impl>(std::forward<Args>(args)...);
        return Status::OK();
    }

private:
    friend class PluginLoader;
    std::shared_ptr<const void> binding_;  // Aliases the verified, typed creator slot.
};

}  // namespace datasystem::plugin
