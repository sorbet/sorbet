#include "doctest/doctest.h"
// has to go first as it violates our requirements
#include "absl/strings/match.h"
#include "absl/strings/str_replace.h"
#include "absl/synchronization/notification.h"
#include "common/FileOps.h"
#include "common/common.h"
#include "common/exception/Exception.h"
#include "common/kvstore/CacheLock.h"
#include "common/kvstore/KeyValueStore.h"
#include "core/ErrorQueue.h"
#include "core/Unfreeze.h"
#include "core/serialize/serialize.h"
#include "main/cache/cache.h"
#include "main/pipeline/pipeline.h"
#include "payload/payload.h"
#include "sorbet_version/sorbet_version.h"
#include "spdlog/sinks/null_sink.h"
#include "test/helpers/CounterStateDatabase.h"
#include "test/helpers/lsp.h"
#include "test/helpers/packages.h"
#include "test/lsp/ProtocolTest.h"
#include <sys/stat.h>
#include <sys/wait.h>

#include <iostream> // for cerr

using namespace std;

namespace sorbet::test::lsp {
using namespace sorbet::realmain::lsp;

namespace {
// Inspired by https://github.com/google/googletest/issues/1153#issuecomment-428247477
int wait_for_child_fork(int pid) {
    int status;
    if (waitpid(pid, &status, 0) < 0) {
        cerr << "[----------]  Waitpid error!" << std::endl;
        return -1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    } else {
        cerr << "[----------]  Non-normal exit from child!" << std::endl;
        return -2;
    }
}

class CacheProtocolTest : public ProtocolTest {
public:
    CacheProtocolTest() : ProtocolTest(/* use multithreading */ true, /* use caching */ true) {}
};

} // namespace

TEST_CASE_FIXTURE(CacheProtocolTest, "SessionCacheValidatesCopiedNameTable") {
    auto opts = lspWrapper->opts;
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, nullptr);
    {
        core::UnfreezeNameTable names(*gs);
        gs->enterNameUTF8("NameFromOriginalCache");
    }
    CHECK_EQ(realmain::cache::SessionCache::make(nullptr, *gs, logger, *opts), nullptr);

    uint32_t cachedUuid = 1;
    uint32_t expectedUuid = 1;
    bool expectEmpty = false;
    bool pendingWrite = false;
    SUBCASE("Matching name table") {}
    SUBCASE("Different name table") {
        cachedUuid = 2;
        expectEmpty = true;
    }
    SUBCASE("Missing name table") {
        cachedUuid = 0;
        expectEmpty = true;
    }
    SUBCASE("Fresh cache") {
        cachedUuid = 0;
        expectedUuid = 0;
    }
    SUBCASE("Validate the committed copy, not uncommitted source writes") {
        pendingWrite = true;
    }

    gs->kvstoreUuid = cachedUuid;
    {
        auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        if (cachedUuid != 0) {
            shared->write(core::serialize::Serializer::NAME_TABLE_UUID_KEY,
                          core::serialize::Serializer::storeUUID(*gs));
        }
        shared->writeString("cached", "value");
        OwnedKeyValueStore::bestEffortCommit(*logger, std::move(shared));
    }

    auto kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    if (pendingWrite) {
        gs->kvstoreUuid = 2;
        kvstore->write(core::serialize::Serializer::NAME_TABLE_UUID_KEY, core::serialize::Serializer::storeUUID(*gs));
    }
    gs->kvstoreUuid = expectedUuid;
    if (expectedUuid != 0) {
        gs->markNameTableAsCached();
        gs->setNameTableDiffCount(3);
    }

    auto sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);
    REQUIRE_NE(sessionCache, nullptr);
    // Creation must leave no open store behind, so the validated snapshot can be opened immediately.
    auto copy = sessionCache->open(logger, *opts);
    REQUIRE_NE(copy, nullptr);
    if (expectEmpty) {
        CHECK_FALSE(copy->readString("cached").has_value());
        CHECK_EQ(copy->read(core::serialize::Serializer::NAME_TABLE_UUID_KEY).data, nullptr);
        CHECK_EQ(gs->kvstoreUuid, 0);
        CHECK_EQ(gs->getNameTableDiffCount(), 0);
        CHECK(gs->wasNameTableModified());

        {
            core::UnfreezeNameTable names(*gs);
            gs->enterNameUTF8("NameAddedAfterReset");
        }
        auto workers = WorkerPool::create(0, *logger);
        vector<ast::ParsedFile> indexed;
        realmain::cache::maybeCacheGlobalStateAndFiles(OwnedKeyValueStore::abort(std::move(copy)), *opts, *gs, *workers,
                                                       indexed);
        CHECK_EQ(gs->getNameTableDiffCount(), 1);
        CHECK_FALSE(gs->wasNameTableModified());

        // The first write to the replacement cache must include names that were already marked as cached.
        unique_ptr<const OwnedKeyValueStore> populated = sessionCache->open(logger, *opts);
        auto reloaded = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
        payload::createInitialGlobalState(*reloaded, *opts, populated);
        CHECK(reloaded->lookupNameUTF8("NameFromOriginalCache").exists());
        CHECK(reloaded->lookupNameUTF8("NameAddedAfterReset").exists());
    } else {
        CHECK_EQ(copy->readString("cached").value_or(""), "value");
        auto uuid = copy->read(core::serialize::Serializer::NAME_TABLE_UUID_KEY);
        if (expectedUuid != 0) {
            REQUIRE_NE(uuid.data, nullptr);
            CHECK_EQ(core::serialize::Serializer::loadGlobalStateUUID(*gs, uuid.data), expectedUuid);
        } else {
            CHECK_EQ(uuid.data, nullptr);
        }
    }
    copy.reset();
    auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    CHECK_EQ(shared->readString("cached").value_or(""), "value");
}

TEST_CASE_FIXTURE(CacheProtocolTest, "LSPUsesCache") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\nclass Foo extend T::Sig\nsig {returns(Integer)}\ndef bar\n'hello'\nend\nend\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // Note: We need to introduce a new name, otherwise nametable doesn't change and we don't update the cache.
    auto updatedFileContents = "# typed: true\nclass NewName\nend\n";
    auto updatedKey = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(updatedFileContents), core::File::Type::Normal, 0));

    // Keys don't change with the file contents.
    REQUIRE_EQ(key, updatedKey);

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 4, "Expected `Integer` but found `String(\"hello\")` for method result type"}});

        // Update the file on disk to a different version. This change should not be synced to disk.
        assertErrorDiagnostics(send(*openFile(relativeFilepath, updatedFileContents)), {});
    }

    // LSP should have written cache to disk with file hashes from initialization.
    // It should not include data from file updates made during the editor session.
    {
        auto opts = lspWrapper->opts;

        // Release cache lock.
        lspWrapper = nullptr;

        auto sink = make_shared<spdlog::sinks::null_sink_mt>();
        auto logger = make_shared<spdlog::logger>("null", sink);
        unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        auto updatedContents = kvstore->read(updatedKey);
        REQUIRE_NE(updatedContents.data, nullptr);

        auto contents = kvstore->read(key);
        REQUIRE_NE(contents.data, nullptr);

        // Files only have one slot in the cache, so these should point to the same data. However, we should only be
        // able to deserialize if we provide the file that contains the original contents.
        REQUIRE_EQ(updatedContents.data, contents.data);

        auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
        payload::createInitialGlobalState(*gs, *opts, kvstore);

        // If caching fails, gs gets modified during payload creation.
        CHECK_FALSE(gs->wasNameTableModified());

        core::File file{string(filePath), string(fileContents), core::File::Type::Normal};
        auto tree = core::serialize::Serializer::loadTree(*gs, file, contents.data);
        CHECK_NE(tree, nullptr);
        CHECK_NE(file.getFileHash(), nullptr);

        // Loading should fail if file is too small
        core::File smallFile{"", "", core::File::Type::Normal};
        CHECK_EQ(core::serialize::Serializer::loadTree(*gs, smallFile, contents.data), nullptr);

        // Loading should fail if we use the updated text.
        core::File updatedFile{string(filePath), string(updatedFileContents), core::File::Type::Normal};
        CHECK_EQ(core::serialize::Serializer::loadTree(*gs, updatedFile, contents.data), nullptr);
    }

    // LSP should read from the cache when files on disk match. There should be no cache misses this time since disk
    // state has not changed.
    {
        resetState();
        lspWrapper->opts->inputFileNames.push_back(filePath);
        writeFilesToFS({{relativeFilepath, fileContents}});
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 4, "Expected `Integer` but found `String(\"hello\")` for method result type"}});

        auto counters = getCounters();
        CHECK_EQ(counters.getCounter("types.input.files.kvstore.miss"), 0);
        CHECK_GT(counters.getCounter("types.input.files.kvstore.hit"), 0);
    }

    // LSP should not use the cached file when a file on disk changes.
    {
        resetState();
        lspWrapper->opts->inputFileNames.push_back(filePath);
        writeFilesToFS({{relativeFilepath, updatedFileContents}});
        assertErrorDiagnostics(initializeLSP(), {});

        auto counters = getCounters();
        CHECK_EQ(counters.getCounter("types.input.files.kvstore.miss"), 1);
    }

    // LSP should update the cache when seeing an updated file during initialization.
    {
        auto opts = lspWrapper->opts;

        // Release cache lock.
        lspWrapper = nullptr;
        auto sink = make_shared<spdlog::sinks::null_sink_mt>();
        auto logger = make_shared<spdlog::logger>("null", sink);
        unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        auto updatedFileData = kvstore->read(updatedKey);
        REQUIRE_NE(updatedFileData.data, nullptr);

        auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
        payload::createInitialGlobalState(*gs, *opts, kvstore);

        core::File file{string(filePath), string(updatedFileContents), core::File::Type::Normal};
        auto cachedFile = core::serialize::Serializer::loadTree(*gs, file, updatedFileData.data);
        CHECK_NE(cachedFile, nullptr);
        CHECK_NE(file.getFileHash(), nullptr);
    }
}

TEST_CASE_FIXTURE(CacheProtocolTest, "LSPUsesSessionCacheIfSharedCacheModified") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\nclass Foo extend T::Sig\nsig {returns(Integer)}\ndef bar\n'hello'\nend\nend\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // Note: We need to introduce a new name, otherwise nametable doesn't change and we don't update the cache.
    auto updatedFileContents = "# typed: true\nclass NewName\nend\n";

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 4, "Expected `Integer` but found `String(\"hello\")` for method result type"}});
    }

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto nullLogger = make_shared<spdlog::logger>("null", sink);

    // LSP should have written cache to disk with file hashes from initialization.
    {
        auto opts = lspWrapper->opts;

        // Release cache lock.
        lspWrapper = nullptr;

        unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(nullLogger, *opts);
        auto contents = kvstore->read(key);
        REQUIRE_NE(contents.data, nullptr);

        auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*nullLogger, *nullLogger));
        payload::createInitialGlobalState(*gs, *opts, kvstore);

        // If caching fails, gs gets modified during payload creation.
        CHECK_FALSE(gs->wasNameTableModified());

        core::File file{string(filePath), string(fileContents), core::File::Type::Normal};
        auto tree = core::serialize::Serializer::loadTree(*gs, file, contents.data);
        CHECK_NE(tree, nullptr);
        CHECK_NE(file.getFileHash(), nullptr);
    }

    // LSP should retain its initial snapshot when another process updates the shared cache.
    {
        // Note: I had trouble getting signals to work in CI. Even in a loop where the parent process sent a signal
        // to the child, the child never received the signal. So, I'm using a file to communicate instead.
        auto signalFile = cacheDir + "/signal_file";
        // Fork before grabbing DB lock.
        const int child_pid = fork();
        if (child_pid == 0) {
            // Child process; wait for file to exist before writing to cache.
            while (!FileOps::exists(signalFile)) {
                Timer::timedSleep(chrono::microseconds(1000), *nullLogger, "Waiting for signal");
            }

            // Let's update a file and write over the cache.
            resetState();
            writeFilesToFS({{relativeFilepath, updatedFileContents}});

            lspWrapper->opts->inputFileNames.push_back(filePath);
            assertErrorDiagnostics(initializeLSP(), {});

            // File was updated, so no cache hits.
            auto counters = getCounters();
            const uint32_t kvstoreMissCount = counters.getCounter("types.input.files.kvstore.miss");
            const uint32_t kvstoreHitCount = counters.getCounter("types.input.files.kvstore.hit");
            const uint32_t cacheCommitted = counters.getCounter("cache.committed");
            CHECK_GT(kvstoreMissCount, 0);
            CHECK_EQ(kvstoreHitCount, 0);
            CHECK_EQ(cacheCommitted, 1);

            // Exit explicitly here to stop fork from running the rest of the test suite.
            if (kvstoreMissCount > 0 && kvstoreHitCount == 0 && cacheCommitted == 1) {
                exit(0);
            } else {
                exit(-1);
            }
        } else {
            resetState();

            // Tell child process to mutate the cache by writing a file.
            FileOps::write(signalFile, " ");

            // Wait for child process to finish mutating the cache.
            CHECK_EQ(0, wait_for_child_fork(child_pid));

            lspWrapper->opts->inputFileNames.push_back(filePath);
            writeFilesToFS({{relativeFilepath, fileContents}});
            assertErrorDiagnostics(
                initializeLSP(),
                {{relativeFilepath, 4, "Expected `Integer` but found `String(\"hello\")` for method result type"}});

            // The session still contains the original file, despite the shared cache changing.
            auto counters = getCounters();
            CHECK_GT(counters.getCounter("types.input.files.kvstore.hit"), 0);
            CHECK_EQ(counters.getCounter("types.input.files.kvstore.miss"), 0);
            CHECK_EQ(counters.getCounter("cache.committed"), 1);
        }
    }
}

TEST_CASE_FIXTURE(CacheProtocolTest, "ReindexingUsesTheCache") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\n"
                        "class Foo\n"
                        "  extend T::Sig\n"
                        "  sig {returns(Integer)}\n"
                        "  def bar\n"
                        "    'hello'\n"
                        "  end\n"
                        "end\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 5, "Expected `Integer` but found `String(\"hello\")` for method result type"}});
    }

    // LSP should have written cache to disk with file hashes from initialization.
    // It should not include data from file updates made during the editor session.
    auto opts = lspWrapper->opts;

    // Release cache lock by dropping the entire LSP wrapper which holds onto a kvstore.
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);

    // The key should exist in the kvstore
    auto contents = kvstore->read(key);
    REQUIRE_NE(contents.data, nullptr);

    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, kvstore);

    // If caching fails, gs gets modified during payload creation.
    CHECK_FALSE(gs->wasNameTableModified());

    core::FileRef fref;
    {
        core::UnfreezeFileTable fileTableAccess(*gs);
        fref = gs->enterFile(filePath, fileContents);
    }

    // The file should now be present in the file table with its contents loaded, meaning that its type is `Normal`
    REQUIRE(fref.exists());
    REQUIRE_EQ(fref.data(*gs).sourceType, core::File::Type::Normal);

    auto workers = WorkerPool::create(0, *logger);
    vector<core::FileRef> frefs{fref};

    // We should be able to reindex the file multiple times, getting a cache hit for each one.
    for (auto i = 0; i < 2; ++i) {
        auto result = realmain::pipeline::index(*gs, absl::MakeSpan(frefs), *opts, *workers, kvstore);
        REQUIRE(result.hasResult());

        auto &asts = result.result();
        REQUIRE_EQ(asts.size(), 1);
        REQUIRE(asts.front().cached());
    }
}

TEST_CASE_FIXTURE(CacheProtocolTest, "CopyCacheAfterInit") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\n"
                        "class Foo\n"
                        "  extend T::Sig\n"
                        "  sig {returns(Integer)}\n"
                        "  def bar\n"
                        "    'hello'\n"
                        "  end\n"
                        "end\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 5, "Expected `Integer` but found `String(\"hello\")` for method result type"}});
    }

    // LSP should have written cache to disk with file hashes from initialization.
    // It should not include data from file updates made during the editor session.
    auto opts = lspWrapper->opts;

    // Release cache lock by dropping the entire LSP wrapper which holds onto a kvstore.
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);

    // The key should exist in the kvstore
    vector<uint8_t> origContent;
    {
        auto contents = kvstore->read(key);
        REQUIRE_NE(contents.data, nullptr);
        origContent.insert(origContent.begin(), contents.data, contents.data + contents.len);
    }

    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, kvstore);

    // Create a session copy of the cache, consuming the original
    auto sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);
    REQUIRE_NE(sessionCache, nullptr);
    auto copy = sessionCache->open(logger, *opts);

    // Make sure that the same key exists
    vector<uint8_t> copyContent;

    {
        auto contents = copy->read(key);
        REQUIRE_NE(contents.data, nullptr);
        copyContent.insert(copyContent.begin(), contents.data, contents.data + contents.len);
    }

    REQUIRE_EQ(origContent, copyContent);

    // Add a new key, and close out the copy.
    vector<uint8_t> value{0, 1, 2, 3, 4, 5, 6, 7};
    copy->write("new key", value);

    {
        auto contents = copy->read("new key");
        REQUIRE_NE(contents.data, nullptr);
        vector<uint8_t> readValue(contents.data, contents.data + contents.len);
        REQUIRE_EQ(value, readValue);
    }

    OwnedKeyValueStore::bestEffortCommit(*logger, std::move(copy));

    // Make sure the copy doesn't exist in the original
    kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    {
        auto contents = kvstore->read("new key");
        REQUIRE_EQ(contents.data, nullptr);
    }

    OwnedKeyValueStore::abort(std::move(kvstore));

    // Reopen the copy, and make sure it still has our new value
    copy = sessionCache->open(logger, *opts);

    {
        auto contents = copy->read("new key");
        REQUIRE_NE(contents.data, nullptr);
        vector<uint8_t> readValue(contents.data, contents.data + contents.len);
        REQUIRE_EQ(value, readValue);
    }

    OwnedKeyValueStore::abort(std::move(copy));

    // Add an entry to the shared cache, to show that committing the session cache will overwrite it.
    {
        auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        shared->writeString("shared only", "not in the session");
        OwnedKeyValueStore::bestEffortCommit(*logger, std::move(shared));
    }

    // Committing will fail while the shared cache still has active shared locks.
    {
        auto sharedLock = CacheLock::acquireShared(opts->cacheDir);
        REQUIRE(sharedLock.has_value());
        auto sharedDataPath = fmt::format("{}/data.mdb", opts->cacheDir);
        auto originalData = FileOps::read(sharedDataPath);
        absl::Notification finished;
        auto publisher = runInAThread("cache-publisher", [&]() {
            CHECK_NOTHROW(sessionCache->commitCopy(*logger, *opts));
            finished.Notify();
        });
        CHECK(finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
        CHECK_EQ(FileOps::read(sharedDataPath), originalData);
        sharedLock.reset();
        publisher.reset();
        CHECK_FALSE(FileOps::exists(fmt::format("{}/data.mdb.staging", opts->cacheDir)));
    }
    sessionCache->commitCopy(*logger, *opts);

    // The staged copy of the kvstore should have been moved over the old db at this point.
    CHECK_FALSE(FileOps::exists(fmt::format("{}/data.mdb.staging", opts->cacheDir)));

    // Verify that committing the session cache overwrites the shared one by checking that the `shared only` key is
    // missing.
    {
        auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        auto contents = shared->read("new key");
        REQUIRE_NE(contents.data, nullptr);
        CHECK_EQ(vector<uint8_t>(contents.data, contents.data + contents.len), value);
        CHECK_FALSE(shared->readString("shared only").has_value());
    }

    // The session cache can still be used after it's been committed back to the shared cache.
    copy = sessionCache->open(logger, *opts);
    auto contents = copy->read("new key");
    REQUIRE_NE(contents.data, nullptr);
    CHECK_EQ(vector<uint8_t>(contents.data, contents.data + contents.len), value);
    OwnedKeyValueStore::abort(std::move(copy));

    // Close the session cache, and make sure that it removes the directory.
    string sessionPath(sessionCache->kvstorePath());
    REQUIRE(FileOps::exists(sessionPath));
    sessionCache.reset();
    REQUIRE(!FileOps::exists(sessionPath));
}

TEST_CASE_FIXTURE(CacheProtocolTest, "MoveSessionCacheIntoSharedCache") {
    auto opts = lspWrapper->opts;
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    CHECK_NOTHROW(realmain::cache::SessionCache::commitAndConsume(nullptr, *logger, *opts));

    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, kvstore);
    auto sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);
    REQUIRE_NE(sessionCache, nullptr);
    {
        auto session = sessionCache->open(logger, *opts);
        session->writeString("session only", "from session");
        OwnedKeyValueStore::bestEffortCommit(*logger, std::move(session));
    }
    {
        auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        shared->writeString("shared only", "from shared");
        OwnedKeyValueStore::bestEffortCommit(*logger, std::move(shared));
    }

    string sessionPath(sessionCache->kvstorePath());
    auto sessionDataPath = fmt::format("{}/data.mdb", sessionPath);
    auto sharedDataPath = fmt::format("{}/data.mdb", opts->cacheDir);
    auto sharedLockPath = fmt::format("{}/{}", opts->cacheDir, CacheLock::ACCESS_LOCK_FILE);
    auto originalData = FileOps::read(sharedDataPath);
    struct stat sessionDataStat{};
    struct stat sharedLockStat{};
    REQUIRE_EQ(::stat(sessionDataPath.c_str(), &sessionDataStat), 0);
    REQUIRE_EQ(::stat(sharedLockPath.c_str(), &sharedLockStat), 0);

    bool expectPublication = true;
    optional<CacheLock> sharedLock;
    SUBCASE("Move the database") {}
    SUBCASE("Skip publication while the shared cache is in use") {
        sharedLock = CacheLock::acquireShared(opts->cacheDir);
        REQUIRE(sharedLock.has_value());
        expectPublication = false;
    }
    SUBCASE("Caching disabled") {
        opts->cacheDir.clear();
        expectPublication = false;
    }
    SUBCASE("Session directory removed") {
        FileOps::removeFile(sessionDataPath);
        FileOps::removeFile(fmt::format("{}/lock.mdb", sessionPath));
        FileOps::removeFile(fmt::format("{}/{}", sessionPath, CacheLock::ACCESS_LOCK_FILE));
        FileOps::removeDir(sessionPath);
        expectPublication = false;
    }

    absl::Notification finished;
    auto publisher = runInAThread("cache-publisher", [&]() {
        CHECK_NOTHROW(realmain::cache::SessionCache::commitAndConsume(std::move(sessionCache), *logger, *opts));
        finished.Notify();
    });
    CHECK(finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
    sharedLock.reset();
    publisher.reset();

    CHECK_EQ(sessionCache, nullptr);
    CHECK_FALSE(FileOps::exists(sessionPath));
    CHECK_FALSE(FileOps::exists(sharedDataPath + ".staging"));

    // Publication must preserve the shared coordination lock, even when it replaces the database.
    struct stat publishedLockStat{};
    REQUIRE_EQ(::stat(sharedLockPath.c_str(), &publishedLockStat), 0);
    CHECK_EQ(publishedLockStat.st_dev, sharedLockStat.st_dev);
    CHECK_EQ(publishedLockStat.st_ino, sharedLockStat.st_ino);

    if (expectPublication) {
        // The shared database must be the original session file, rather than a copy of its contents.
        struct stat publishedDataStat{};
        REQUIRE_EQ(::stat(sharedDataPath.c_str(), &publishedDataStat), 0);
        CHECK_EQ(publishedDataStat.st_dev, sessionDataStat.st_dev);
        CHECK_EQ(publishedDataStat.st_ino, sessionDataStat.st_ino);

        auto shared = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
        CHECK_EQ(shared->readString("session only").value_or(""), "from session");
        CHECK_FALSE(shared->readString("shared only").has_value());
    } else {
        CHECK_EQ(FileOps::read(sharedDataPath), originalData);
    }
}

TEST_CASE_FIXTURE(CacheProtocolTest, "RemoveSessionCacheDirectory") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\n"
                        "class Foo\n"
                        "  extend T::Sig\n"
                        "  sig {returns(Integer)}\n"
                        "  def bar\n"
                        "    'hello'\n"
                        "  end\n"
                        "end\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 5, "Expected `Integer` but found `String(\"hello\")` for method result type"}});
    }

    // LSP should have written cache to disk with file hashes from initialization.
    // It should not include data from file updates made during the editor session.
    auto opts = lspWrapper->opts;

    // Release cache lock by dropping the entire LSP wrapper which holds onto a kvstore.
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);

    // The key should exist in the kvstore
    vector<uint8_t> origContent;
    {
        auto contents = kvstore->read(key);
        REQUIRE_NE(contents.data, nullptr);
        origContent.insert(origContent.begin(), contents.data, contents.data + contents.len);
    }

    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, kvstore);

    // Create a session copy of the cache, consuming the original
    auto sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);
    REQUIRE_NE(sessionCache, nullptr);

    // Verify that we can get a handle to the kvstore
    {
        auto copy = sessionCache->open(logger, *opts);
        REQUIRE_NE(copy, nullptr);
    }

    auto workers = WorkerPool::create(0, *logger);
    vector<string> toRemove;
    string needle = fmt::format("/{}", realmain::cache::SessionCache::SESSION_DIR_PREFIX);
    for (auto &path : FileOps::listFilesInDir(opts->cacheDir, {".mdb"}, *workers, true, {}, {})) {
        fmt::println(stderr, "path = {}", path);
        if (path.find(needle) != string::npos) {
            toRemove.emplace_back(std::move(path));
        }
    }

    // We'll find at least `data.mdb`, and `lock.mdb` as well if the copy has ever been opened
    REQUIRE(!toRemove.empty());

    auto start = toRemove.front().rfind('/');
    string sessionCacheDir = toRemove.front().substr(0, start);

    // Removing the database files leaves an empty cache that can be reopened.
    for (auto &file : toRemove) {
        FileOps::removeFile(file);
    }

    {
        auto copy = sessionCache->open(logger, *opts);
        REQUIRE_NE(copy, nullptr);
        CHECK_EQ(copy->read(key).data, nullptr);
    }

    // Removing the entire session directory prevents reopening the cache.
    for (auto &file : toRemove) {
        FileOps::removeFile(file);
    }
    FileOps::removeFile(fmt::format("{}/{}", sessionCacheDir, CacheLock::ACCESS_LOCK_FILE));
    FileOps::removeDir(sessionCacheDir);

    {
        auto copy = sessionCache->open(logger, *opts);
        REQUIRE_EQ(copy, nullptr);
    }
}

TEST_CASE_FIXTURE(CacheProtocolTest, "ReopenExistingSessionCacheDir") {
    // Write a file to disk.
    auto relativeFilepath = "test.rb";
    auto filePath = fmt::format("{}/{}", rootPath, relativeFilepath);
    // This file has an error to indirectly assert that LSP is actually typechecking the file during initialization.
    auto fileContents = "# typed: true\n"
                        "class Foo\n"
                        "  extend T::Sig\n"
                        "  sig {returns(Integer)}\n"
                        "  def bar\n"
                        "    'hello'\n"
                        "  end\n"
                        "end\n";
    auto key = core::serialize::Serializer::fileKey(
        core::File(string(filePath), string(fileContents), core::File::Type::Normal, 0));

    // LSP should write a cache to disk corresponding to initialization state.
    {
        writeFilesToFS({{relativeFilepath, fileContents}});

        lspWrapper->opts->inputFileNames.push_back(filePath);
        assertErrorDiagnostics(
            initializeLSP(),
            {{relativeFilepath, 5, "Expected `Integer` but found `String(\"hello\")` for method result type"}});
    }

    // LSP should have written cache to disk with file hashes from initialization.
    // It should not include data from file updates made during the editor session.
    auto opts = lspWrapper->opts;

    // Release cache lock by dropping the entire LSP wrapper which holds onto a kvstore.
    lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);

    auto gs = make_unique<core::GlobalState>(make_shared<core::ErrorQueue>(*logger, *logger));
    payload::createInitialGlobalState(*gs, *opts, kvstore);

    // Create a session copy of the cache, consuming the original
    auto sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);
    REQUIRE_NE(sessionCache, nullptr);

    // Ensure that we can open it
    auto copy = sessionCache->open(logger, *opts);
    REQUIRE(copy != nullptr);
    OwnedKeyValueStore::abort(std::move(copy));

    // Add another file into the session cache directory, to ensure that it sticks around
    string sessionPath(sessionCache->kvstorePath());
    auto emptyFilePath = fmt::format("{}/empty", sessionPath);
    sorbet::FileOps::write(emptyFilePath, "");
    REQUIRE(sorbet::FileOps::exists(emptyFilePath));

    // Close the session cache, checking that the directory still exists because of the empty file
    REQUIRE(FileOps::exists(sessionPath));
    sessionCache.reset();
    REQUIRE(FileOps::exists(sessionPath));

    // Refuse to reuse the directory when an old database entry cannot be removed.
    auto blockedDataPath = fmt::format("{}/data.mdb", sessionPath);
    FileOps::createDir(blockedDataPath);
    auto blockerPath = fmt::format("{}/keep-around", blockedDataPath);
    FileOps::write(blockerPath, "");
    kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    CHECK_THROWS_AS(realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts), RemoveDirException);
    REQUIRE(FileOps::exists(blockerPath));
    FileOps::removeFile(blockerPath);
    FileOps::removeDir(blockedDataPath);

    // Write empty lock and data files to simulate an existing cache, and remove the temp file that was used to persist
    // the directory.
    sorbet::FileOps::write(fmt::format("{}/data.mdb", sessionPath), "");
    sorbet::FileOps::write(fmt::format("{}/lock.mdb", sessionPath), "");
    sorbet::FileOps::removeFile(emptyFilePath);

    // Reopen the cache, and write it to a new session cache.
    kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);
    sessionCache = realmain::cache::SessionCache::make(std::move(kvstore), *gs, logger, *opts);

    // That new cache should be in the old directory, as our PID hasn't changed
    REQUIRE_EQ(sessionPath, sessionCache->kvstorePath());

    // Ensure that we can still open this copy
    copy = sessionCache->open(logger, *opts);
    REQUIRE(copy != nullptr);
    OwnedKeyValueStore::abort(std::move(copy));

    // Close the session cache, and check that the directory does get cleaned up this time.
    REQUIRE(FileOps::exists(sessionPath));
    sessionCache.reset();
    REQUIRE(!FileOps::exists(sessionPath));
}

TEST_CASE_FIXTURE(CacheProtocolTest, "ReapOldCacheDirectories") {
    string_view prefix;
    SUBCASE("Session caches") {
        prefix = realmain::cache::SessionCache::SESSION_DIR_PREFIX;
    }
    SUBCASE("Legacy publication staging directories") {
        prefix = realmain::cache::SessionCache::STAGING_DIR_PREFIX;
    }

    auto opts = lspWrapper->opts;
    REQUIRE(!opts->cacheDir.empty());

    // We don't need any additional LSP behavior here
    lspWrapper = nullptr;

    // We should start in a state where there are no cache directories.
    REQUIRE(FileOps::listSubdirs(opts->cacheDir).empty());

    // Create a few fake cache directories to simulate crashes. We test for existing pids to avoid faking a directory
    // for an unrelated pid.
    vector<string> caches;
    {
        auto needed = 5;
        auto pid = getpid();
        while (needed > 0) {
            // Handle wrap around, as pid_t is a signed type and we don't know where we're starting with `getpid()`.
            pid = std::max(pid + 1, 2);

            if (sorbet::processExists(pid) != ProcessStatus::Missing) {
                continue;
            }

            --needed;

            const auto &path = caches.emplace_back(fmt::format("{}/{}{}", opts->cacheDir, prefix, pid));
            FileOps::createDir(path);

            // Create data and lock files to simulate a fully populated cache
            FileOps::write(fmt::format("{}/data.mdb", path), "");
            FileOps::write(fmt::format("{}/lock.mdb", path), "");
            FileOps::write(fmt::format("{}/{}", path, CacheLock::ACCESS_LOCK_FILE), "");
        }
    }

    // We require that we created at least one cache
    REQUIRE(!caches.empty());
    REQUIRE(!FileOps::listSubdirs(opts->cacheDir).empty());

    realmain::cache::SessionCache::reapOldCaches(*opts);

    // We should reap all of the directories that we created.
    REQUIRE(FileOps::listSubdirs(opts->cacheDir).empty());

    // Pick one of the caches to re-populate with a file that would cause it to survive the reaping
    auto &path = caches.front();
    FileOps::createDir(path);
    FileOps::write(fmt::format("{}/data.mdb", path), "");
    FileOps::write(fmt::format("{}/lock.mdb", path), "");
    FileOps::write(fmt::format("{}/keep-around", path), "");

    REQUIRE(!FileOps::listSubdirs(opts->cacheDir).empty());

    realmain::cache::SessionCache::reapOldCaches(*opts);

    // We should not reap directories that had additional files in them, but the mdb files should get removed.
    REQUIRE(!FileOps::exists(fmt::format("{}/data.mdb", path)));
    REQUIRE(!FileOps::exists(fmt::format("{}/lock.mdb", path)));
    REQUIRE(FileOps::exists(fmt::format("{}/keep-around", path)));

    // Reaping caches again should be fine, and should leave the cache dir in the same state.
    realmain::cache::SessionCache::reapOldCaches(*opts);
    REQUIRE(!FileOps::exists(fmt::format("{}/data.mdb", path)));
    REQUIRE(!FileOps::exists(fmt::format("{}/lock.mdb", path)));
    REQUIRE(FileOps::exists(fmt::format("{}/keep-around", path)));

    // Clean up
    FileOps::removeFile(fmt::format("{}/keep-around", path));
    FileOps::removeDir(path);

    // Leave caches belonging to active processes alone.
    auto activePath = fmt::format("{}/{}{}", opts->cacheDir, prefix, getpid());
    FileOps::createDir(activePath);
    auto dataPath = fmt::format("{}/data.mdb", activePath);
    FileOps::write(dataPath, "");
    realmain::cache::SessionCache::reapOldCaches(*opts);
    CHECK(FileOps::exists(dataPath));
    FileOps::removeFile(dataPath);
    FileOps::removeDir(activePath);
}

TEST_CASE_FIXTURE(CacheProtocolTest, "CachePopulationWithPackages") {
    // We're re-initializing everything for sorbet-packages, so we have to release the initial cache.
    this->lspWrapper = nullptr;

    {
        auto opts = make_shared<realmain::options::Options>();
        opts->cacheSensitiveOptions.sorbetPackages = true;
        SUBCASE("Monolithic") {
            opts->packageDirected = false;
            resetState(opts);
        }
        SUBCASE("PackageDirected") {
            opts->packageDirected = true;
            resetState(opts);
        }
    }

    REQUIRE_NE(this->lspWrapper, nullptr);

    vector<pair<string, string>> files = {
        {"__package.rb", PackageTextBuilder().withName("Root").build()},
        {"a.rb", "# typed: true\n"
                 "module Root\n"
                 "  class A\n"
                 "    def fun\n"
                 "    end\n"
                 "  end\n"
                 "end\n"},
        {"foo/__package.rb", PackageTextBuilder().withName("Root::Foo").withImports({"Root"}).build()},
        {"foo/a.rb", "# typed: true\n"
                     "module Root::Foo\n"
                     "  class A\n"
                     "    def foo\n"
                     "      Root::A.new()\n"
                     "    end\n"
                     "  end\n"
                     "end\n"},
    };

    writeFilesToFS(files);

    for (auto &[path, _] : files) {
        this->lspWrapper->opts->inputFileNames.emplace_back(fmt::format("{}/{}", this->rootPath, path));
    }

    // LSP should write a cache to disk corresponding to initialization state.
    assertErrorDiagnostics(initializeLSP(), {});

    auto opts = lspWrapper->opts;

    // Close our handle to the cache.
    this->lspWrapper = nullptr;

    auto sink = make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = make_shared<spdlog::logger>("null", sink);
    unique_ptr<const OwnedKeyValueStore> kvstore = realmain::cache::maybeCreateKeyValueStore(logger, *opts);

    // The files should all exist in the cache
    for (auto &[path, _] : files) {
        auto fullPath = fmt::format("{}/{}", this->rootPath, path);
        INFO("Checking ", fullPath);
        auto val = kvstore->read(fullPath);
        CHECK_NE(val.len, 0);
        CHECK_NE(val.data, nullptr);
    }
}

} // namespace sorbet::test::lsp
