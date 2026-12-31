#ifndef DATASYSTEM_PLUGIN_PLUGIN_EXPORT_H
#define DATASYSTEM_PLUGIN_PLUGIN_EXPORT_H

// Package-private ABI. This header has no target runtime or device SDK dependencies.
namespace datasystem::plugin {

/**
 * @brief Carry up to 128 discovery bytes interpreted by the module that defines the plugin interface.
 */
struct Metadata {
    unsigned char size = 0;
    unsigned char data[128]{};
};

/**
 * @brief Describe the plugin in a fixed, pointer-free layout for the package index generator.
 */
struct Record {
    unsigned char magic[4] = {'D', 'S', 'P', 1};
    char interfaceId[64]{};
    char name[59]{};
    Metadata metadata{};
};
static_assert(sizeof(Record) == 256 && alignof(Record) == 1);

/**
 * @brief Forward a log record to the permanent host entry point.
 * @param[in] severity Numeric severity defined by the host.
 * @param[in] file Source file name, valid for this call.
 * @param[in] line Source line number.
 * @param[in] message Borrowed message bytes, valid for this call.
 * @param[in] length Number of valid bytes in message.
 */
using LogSink = void (*)(int severity, const char *file, int line, const char *message,
                         decltype(sizeof(0)) length) noexcept;

/**
 * @brief Expose static binding slots to the host. Validate the record and build ID before using the slots.
 */
struct Descriptor {
    unsigned int size;
    const char *buildId;
    const Record *record;
    LogSink *logSlot;         /**< Set once before publishing the factory. */
    const void *creatorSlot;  /**< Address of a static F::Creator object, not a code address. */
};

/**
 * @brief Resolve the versioned plugin entry point without starting a device runtime.
 * @return A static descriptor to validate before binding the factory.
 */
using Entry = const Descriptor *(*)() noexcept;

namespace detail {
__attribute__((visibility("hidden"))) inline LogSink logSink = nullptr;

template<unsigned N, unsigned M>
constexpr void CopyField(char (&dst)[N], const char (&src)[M])
{
    if (M > N || src[M - 1] != '\0') {
        throw "Invalid size or missing terminator in plugin field";
    }
    for (unsigned i = 0; i + 1 < M; ++i) {
        if (src[i] == '\0') {
            throw "Embedded null in plugin field";
        }
        dst[i] = src[i];
    }
}

template<unsigned I, unsigned N>
constexpr Record Describe(const char (&id)[I], const char (&name)[N], Metadata metadata = {})
{
    Record r{};
    CopyField(r.interfaceId, id);
    CopyField(r.name, name);
    if (r.interfaceId[0] == 0 || r.name[0] == 0 || metadata.size > sizeof(metadata.data)) {
        throw "Invalid plugin record";
    }
    r.metadata = metadata;
    return r;
}
}  // namespace detail
}  // namespace datasystem::plugin

#if defined(__APPLE__)  // Local contract tests only.
#define DS_DETAIL_RECORD_SECTION "__TEXT,__ds_plugin"
#else
#define DS_DETAIL_RECORD_SECTION ".ds_plugin"
#endif

// The build supplies the same nonempty DS_PLUGIN_BUILD_ID string to the host and every plugin.
#define DS_DETAIL_EXPORT4(F, Name, Impl, Meta)                                                          \
    static_assert(sizeof(DS_PLUGIN_BUILD_ID) > 1, "Missing package ABI identifier");                    \
    __attribute__((used, section(DS_DETAIL_RECORD_SECTION), aligned(1)))                                \
    static constexpr auto dsPluginRecord = ::datasystem::plugin::detail::Describe(F::id, Name, Meta);   \
    extern "C" __attribute__((visibility("default")))                                                   \
    const ::datasystem::plugin::Descriptor *DsGetPluginV1() noexcept                                    \
    {                                                                                                   \
        using Descriptor = ::datasystem::plugin::Descriptor;                                            \
        static constexpr F::Creator creator = &F::Construct<Impl>;                                      \
        static constexpr Descriptor desc{sizeof(Descriptor), DS_PLUGIN_BUILD_ID, &dsPluginRecord,       \
                                         &::datasystem::plugin::detail::logSink, &creator};             \
        return &desc;                                                                                   \
    }
#define DS_DETAIL_EXPORT3(F, Name, Impl) DS_DETAIL_EXPORT4(F, Name, Impl, ::datasystem::plugin::Metadata{})
#define DS_DETAIL_PICK(_1, _2, _3, _4, Macro, ...) Macro

/**
 * @brief Export exactly one implementation from this shared library.
 * @param[in] ... Factory type, implementation name, concrete class and optional discovery metadata.
 * @note Use a string literal for the name. The build supplies DS_PLUGIN_BUILD_ID.
 * @code
 * DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", ShmAllocator);
 * @endcode
 */
#define DS_EXPORT_PLUGIN(...) \
    DS_DETAIL_PICK(__VA_ARGS__, DS_DETAIL_EXPORT4, DS_DETAIL_EXPORT3, unused)(__VA_ARGS__)

#endif  // DATASYSTEM_PLUGIN_PLUGIN_EXPORT_H
