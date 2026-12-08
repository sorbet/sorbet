#include "main/cache/cache.h"
#include "absl/cleanup/cleanup.h"
#include "common/FileOps.h"
#include "common/concurrency/ConcurrentQueue.h"
#include "common/exception/Exception.h"
#include "common/kvstore/CacheLock.h"
#include "common/kvstore/KeyValueStore.h"
#include "core/serialize/serialize.h"
#include "main/options/options.h"
#include "sorbet_version/sorbet_version.h"
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <unistd.h>

using namespace std;

namespace sorbet::realmain::cache {

namespace {
unique_ptr<KeyValueStore> openCache(shared_ptr<::spdlog::logger> logger, string cacheDir,
                                    const options::Options &opts) {
    // We currently only support one flavor of cache: "default". Each flavor is a separate database in the LMDB
    // environment, and we'll write all cached trees to that database during indexing. This means that supporting
    // multiple populated flavors in a single environment will increase the size of the environment proportionally to
    // the number of files stored * the number of flavors used. For this reason, we need to be very careful when
    // considering adding a new cache flavor.
    auto flavor = "default";
    auto version = fmt::format("{}|{}|tree-name-dictionary-v1", sorbet::full_version_string,
                               opts.cacheSensitiveOptions.serialize());
    return make_unique<KeyValueStore>(std::move(logger), version, std::move(cacheDir), flavor, opts.maxCacheSizeBytes);
}
} // namespace

unique_ptr<OwnedKeyValueStore> maybeCreateKeyValueStore(shared_ptr<::spdlog::logger> logger,
                                                        const options::Options &opts) {
    if (opts.cacheDir.empty()) {
        return nullptr;
    }
    auto ownedKvstore = make_unique<OwnedKeyValueStore>(openCache(logger, opts.cacheDir, opts));
    auto kvstore = OwnedKeyValueStore::bestEffortCommit(*logger, move(ownedKvstore));
    return make_unique<OwnedKeyValueStore>(move(kvstore));
}

namespace {

bool cacheTreesAndFiles(const core::GlobalState &gs, WorkerPool &workers, absl::Span<const ast::ParsedFile> parsedFiles,
                        const unique_ptr<OwnedKeyValueStore> &kvstore) {
    if (kvstore == nullptr) {
        return false;
    }

    Timer timeit(gs.tracer(), "pipeline::cacheTreesAndFiles");

    // Compress files in parallel.
    auto fileq = make_shared<ConcurrentBoundedQueue<const ast::ParsedFile *>>(parsedFiles.size());
    for (auto &parsedFile : parsedFiles) {
        fileq->push(&parsedFile, 1);
    }

    auto resultq = make_shared<BlockingBoundedQueue<vector<pair<string, vector<uint8_t>>>>>(parsedFiles.size());
    workers.multiplexJob("compressTreesAndFiles", [fileq, resultq, &gs]() {
        vector<pair<string, vector<uint8_t>>> threadResult;
        int processedByThread = 0;
        const ast::ParsedFile *job = nullptr;
        unique_ptr<Timer> timeit;
        {
            for (auto result = fileq->try_pop(job); !result.done(); result = fileq->try_pop(job)) {
                if (result.gotItem()) {
                    processedByThread++;
                    if (timeit == nullptr) {
                        timeit = make_unique<Timer>(gs.tracer(), "cacheTreesAndFilesWorker");
                    }

                    if (!job->file.exists()) {
                        continue;
                    }

                    auto &file = job->file.data(gs);
                    if (!job->cached() && !file.hasIndexErrors()) {
                        auto data = core::serialize::Serializer::storeTree(file, *job, gs);
                        if (!data.empty()) {
                            threadResult.emplace_back(core::serialize::Serializer::fileKey(file), std::move(data));
                        }
                        // Stream out compressed files so that writes happen in parallel with processing.
                        if (processedByThread > 100) {
                            resultq->push(move(threadResult), processedByThread);
                            processedByThread = 0;
                        }
                    }
                }
            }
        }

        if (processedByThread > 0) {
            resultq->push(move(threadResult), processedByThread);
        }
    });

    size_t written = 0;
    {
        vector<pair<string, vector<uint8_t>>> threadResult;
        for (auto result = resultq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer());
             !result.done();
             result = resultq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer())) {
            if (result.gotItem()) {
                for (auto &a : threadResult) {
                    kvstore->write(move(a.first), move(a.second));
                    written++;
                }
            }
        }
    }
    prodCounterAdd("types.input.files.kvstore.write", written);
    return written != 0;
}

} // namespace

unique_ptr<KeyValueStore> maybeCacheFiles(unique_ptr<KeyValueStore> kvstore, const options::Options &opts,
                                          const core::GlobalState &gs, WorkerPool &workers,
                                          const vector<ast::ParsedFile> &indexed) {
    if (kvstore == nullptr) {
        return kvstore;
    }
    auto ownedKvstore = make_unique<OwnedKeyValueStore>(move(kvstore));
    if (!gs.hadCriticalError()) {
        cacheTreesAndFiles(gs, workers, indexed, ownedKvstore);
        auto sizeBytes = ownedKvstore->cacheSize();
        kvstore = OwnedKeyValueStore::bestEffortCommit(gs.tracer(), move(ownedKvstore));
        prodCounterInc("cache.committed");

        size_t usedPercent = round((sizeBytes * 100.0) / opts.maxCacheSizeBytes);
        prodCounterSet("cache.used_bytes", sizeBytes);
        prodCounterSet("cache.used_percent", usedPercent);
        gs.tracer().debug("sorbet_version={} cache_used_bytes={} cache_used_percent={}", sorbet::full_version_string,
                          sizeBytes, usedPercent);
    } else {
        prodCounterInc("cache.aborted");
        kvstore = OwnedKeyValueStore::abort(move(ownedKvstore));
    }

    return kvstore;
}

namespace {
// Missing files and directories containing unrelated files are acceptable.
bool removeCacheDir(const string &path) noexcept {
    auto dataMdb = fmt::format("{}/data.mdb", path);
    if (0 != remove(dataMdb.c_str())) {
        switch (errno) {
            // Another process may have already removed the database.
            case ENOENT:
                break;

            default:
                return false;
        }
    }

    auto lockMdb = fmt::format("{}/lock.mdb", path);
    if (0 != remove(lockMdb.c_str())) {
        switch (errno) {
            // Another process may have already removed the lock file.
            case ENOENT:
                break;

            default:
                return false;
        }
    }

    auto accessLock = fmt::format("{}/{}", path, CacheLock::ACCESS_LOCK_FILE);
    if (0 != remove(accessLock.c_str()) && errno != ENOENT) {
        return false;
    }

    // Leave directories containing unrelated files intact.
    if (0 != rmdir(path.c_str())) {
        switch (errno) {
            // It's fine if the directory is missing, isn't actually a directory, or wasn't empty.
            case ENOENT:
            case ENOTDIR:
            case ENOTEMPTY:
                break;

            default:
                return false;
        }
    }

    return true;
}
} // namespace

const string_view SessionCache::SESSION_DIR_PREFIX = "sorbet-session-";
const string_view SessionCache::STAGING_DIR_PREFIX = "sorbet-publish-";

SessionCache::SessionCache(string path) : path{std::move(path)} {}

SessionCache::~SessionCache() noexcept(false) {
    removeCacheDir(this->path);
}

void SessionCache::reapOldCaches(const options::Options &opts) {
    if (opts.cacheDir.empty() || !FileOps::dirExists(opts.cacheDir)) {
        return;
    }

    for (const auto &dir : FileOps::listSubdirs(opts.cacheDir)) {
        string_view pidStr;
        if (dir.find(SESSION_DIR_PREFIX) == 0) {
            pidStr = string_view(dir).substr(SESSION_DIR_PREFIX.size());
        } else if (dir.find(STAGING_DIR_PREFIX) == 0) {
            pidStr = string_view(dir).substr(STAGING_DIR_PREFIX.size());
        } else {
            continue;
        }

        pid_t pid = -1;
        auto res = std::from_chars(pidStr.begin(), pidStr.end(), pid);
        if (res.ec != std::errc{} || res.ptr != pidStr.end() || pid <= 0) {
            continue;
        }

        if (processExists(pid) != ProcessStatus::Missing) {
            continue;
        }

        removeCacheDir(fmt::format("{}/{}", opts.cacheDir, dir));
    }
}

unique_ptr<SessionCache> SessionCache::make(unique_ptr<const OwnedKeyValueStore> kvstore,
                                            shared_ptr<::spdlog::logger> logger, const options::Options &opts) {
    if (kvstore == nullptr || opts.cacheDir.empty()) {
        return nullptr;
    }

    auto pid = getpid();
    auto path = fmt::format("{}/{}{}", opts.cacheDir, SESSION_DIR_PREFIX, pid);

    // If the directory already exists, we're reusing a PID from a previous run of Sorbet.
    if (FileOps::dirExists(path) && !removeCacheDir(path)) {
        throw RemoveDirException(fmt::format("Failed to remove existing session cache '{}': {}", path, errno));
    }

    kvstore->copyTo(path);

    OwnedKeyValueStore::abort(std::move(kvstore));

    // Explicit construction because the constructor is private.
    auto sessionCache = unique_ptr<SessionCache>(new SessionCache{std::move(path)});
    // The copy can observe a newer database because copyTo releases the original transaction. Opening the
    // copy checks its format. Each entry is self-contained, so no name table needs to be reconciled.
    auto copy = sessionCache->open(logger, opts);
    if (copy == nullptr) [[unlikely]] {
        ENFORCE(false, "Session cache directory disappeared");
        return nullptr;
    }

    return sessionCache;
}

string_view SessionCache::kvstorePath() const {
    return string_view(this->path);
}

unique_ptr<OwnedKeyValueStore> SessionCache::open(shared_ptr<::spdlog::logger> logger,
                                                  const options::Options &opts) const {
    // If the session copy has disappeared, we return a nullptr to force downstream consumers to explicitly handle the
    // empty cache. If only the database has been removed, we'll create a new one in the openCache call below.
    if (!FileOps::dirExists(this->path)) {
        return nullptr;
    }

    return make_unique<OwnedKeyValueStore>(openCache(std::move(logger), this->path, opts));
}

void SessionCache::commit(spdlog::logger &logger, const options::Options &opts) const {
    if (opts.cacheDir.empty()) {
        return;
    }

    if (!FileOps::dirExists(this->path)) {
        return;
    }

    Timer timeit(logger, "session_cache.commit");

    // Skip publication if the shared cache is still in use.
    auto accessLock = CacheLock::acquireExclusive(opts.cacheDir, /* blocking */ false);
    if (!accessLock.has_value()) {
        prodCounterInc("cache.publish_failed");
        return;
    }

    auto sourceDb = fmt::format("{}/data.mdb", this->path);
    auto stagedCopy = fmt::format("{}/data.mdb.staging", opts.cacheDir);
    absl::Cleanup cleanup = [&stagedCopy] { ::unlink(stagedCopy.c_str()); };

    error_code ec;
    if (!std::filesystem::copy_file(sourceDb, stagedCopy, filesystem::copy_options::overwrite_existing, ec)) {
        prodCounterInc("cache.publish_failed");
        return;
    }

    filesystem::rename(stagedCopy, fmt::format("{}/data.mdb", opts.cacheDir));
    prodCounterInc("cache.publish_success");
}

} // namespace sorbet::realmain::cache
