#ifndef RUBY_TYPER_CACHE_CACHE_H
#define RUBY_TYPER_CACHE_CACHE_H

#include <memory>
#include <string>
#include <vector>

namespace spdlog {
class logger;
}

namespace sorbet {
class KeyValueStore;
class OwnedKeyValueStore;
class WorkerPool;
namespace ast {
struct ParsedFile;
}
namespace core {
class GlobalState;
}
namespace realmain::options {
struct Options;
}
} // namespace sorbet

namespace sorbet::realmain::cache {
// If cacheDir is specified, creates a KeyValueStore. Otherwise, returns nullptr.
std::unique_ptr<OwnedKeyValueStore> maybeCreateKeyValueStore(std::shared_ptr<::spdlog::logger> logger,
                                                             const options::Options &opts);

// Returns an owned key value store if kvstore is unchanged since gs was created, or false otherwise.
std::unique_ptr<OwnedKeyValueStore> ownIfUnchanged(const core::GlobalState &gs, std::unique_ptr<KeyValueStore> kvstore);

// If kvstore is not null, caches global state and the given files to disk if they have changed. Can silently fail to
// cache
std::unique_ptr<KeyValueStore> maybeCacheGlobalStateAndFiles(std::unique_ptr<KeyValueStore> kvstore,
                                                             const options::Options &opts, core::GlobalState &gs,
                                                             WorkerPool &workers,
                                                             const std::vector<ast::ParsedFile> &indexed);

// For situations where it's necessary to have unique ownership of the cache for the duration of the session, the
// `SessionCache` is a good option. It makes a copy of an existing `KeyValueStore`, and provides a mechanism for
// reopening that unique copy. This ensures that the name table present in the kvstore will not change unless it's by
// something with access to the `SessionCache`, making it easier to coexist with other processes that might want to use
// and mutate the cache directory specified by `--cache-dir`.
class SessionCache {
    // The path to the session-unique copy of the cache that was created during initialization.
    std::string path;

    SessionCache() = delete;
    explicit SessionCache(std::string path);

    // WARNING: Only use moveCache=true when consuming the session, as commitAndConsume does. Commit all writes,
    // close all session and shared-cache handles in this process, and ensure exclusive ownership of the session.
    // Destroy the session afterward, even if publication fails or is skipped.
    void commit(::spdlog::logger &logger, const options::Options &opts, bool moveCache) const;

public:
    static const std::string_view SESSION_DIR_PREFIX;

    // Retained to clean up staging directories created by older versions.
    static const std::string_view STAGING_DIR_PREFIX;

    // Removes the session cache.
    ~SessionCache() noexcept(false);

    // The path to the unique copy.
    std::string_view kvstorePath() const;

    // Remove old session caches and publication staging directories whose Sorbet process is no longer active.
    static void reapOldCaches(const options::Options &opts);

    // Copy kvstore into a private session and close the original. Returns nullptr if caching is disabled or kvstore
    // is null. If the copied name table does not match gs, clear the session kvstore and reset gs's cache bookkeeping
    // so subsequent writes populate the entire name table. A non-null result can be reopened for use with gs.
    static std::unique_ptr<SessionCache> make(std::unique_ptr<const OwnedKeyValueStore> kvstore, core::GlobalState &gs,
                                              std::shared_ptr<::spdlog::logger> logger, const options::Options &opts);

    // Open the session cache, acquiring ownership on the calling thread.
    std::unique_ptr<OwnedKeyValueStore> open(std::shared_ptr<::spdlog::logger> logger,
                                             const options::Options &opts) const;

    // Copy the committed session contents back to opts.cacheDir without consuming the session cache.
    // All handles to the session and shared cache in this process must be closed before calling this method.
    // Attempts a nonblocking exclusive lock on the shared cache before replacement.
    // Does nothing if caching is disabled or the session cache is gone. Skips publication if lock acquisition fails,
    // incrementing cache.publish_failed. Throws on other failures.
    void commitCopy(::spdlog::logger &logger, const options::Options &opts) const;

    // Move the committed session database over the shared cache, consuming and cleaning up the session even if
    // publication is skipped. Accepts nullptr. The same handle and locking requirements as the copy variant apply.
    static void commitAndConsume(std::unique_ptr<SessionCache> sessionCache, ::spdlog::logger &logger,
                                 const options::Options &opts);
};

} // namespace sorbet::realmain::cache

#endif
