#ifndef COMMON_FILESYSTEM_H
#define COMMON_FILESYSTEM_H

#include "common/FileOps.h"
#include "common/common.h"
#include "common/concurrency/WorkerPool.h"
#include <memory>
#include <string>
#include <vector>

namespace sorbet {

/**
 * File system interface.
 */
class FileSystem {
public:
    FileSystem() = default;
    virtual ~FileSystem() = default;

    /** Read the file at the given path. Throws a `FileNotFoundException` if not found. */
    virtual std::string readFile(const std::string &path) const = 0;
    virtual void readFileInto(const std::string &path, FileOps::AllocateReadBuffer allocate) const;

    /** Writes the specified data to the given file. */
    virtual void writeFile(const std::string &filename, std::string_view text) = 0;

    /**
     * Returns a list of all files in the given directory. Returns paths that include the path to directory.
     *
     * absoluteIgnorePatterns and relativeIgnorePatterns specify non-regexp strings that indicate if a file
     * should not be included in the results by matching against that file's path relative to the directory.
     * Use sorbet::FileOps::isIgnoredFile to check if a file is a match.
     *
     * Throws FileNotFoundException if path does not exist, and FileNotDirException if path is not a directory.
     */
    virtual std::vector<std::string> listFilesInDir(std::string_view path, const UnorderedSet<std::string> &extensions,
                                                    WorkerPool &workerPool, bool recursive,
                                                    const std::vector<std::string> &absoluteIgnorePatterns,
                                                    const std::vector<std::string> &relativeIgnorePatterns) const = 0;

    virtual std::vector<std::string> listFilesInDir(std::string_view path, const UnorderedSet<std::string> &extensions,
                                                    bool recursive,
                                                    const std::vector<std::string> &absoluteIgnorePatterns,
                                                    const std::vector<std::string> &relativeIgnorePatterns) const;
};

/**
 * An implementation of FileSystem that queries the OS's file system.
 */
class OSFileSystem final : public FileSystem {
public:
    OSFileSystem() = default;

    std::string readFile(const std::string &path) const override;
    void readFileInto(const std::string &path, FileOps::AllocateReadBuffer allocate) const override;
    void writeFile(const std::string &filename, std::string_view text) override;
    std::vector<std::string> listFilesInDir(std::string_view path, const UnorderedSet<std::string> &extensions,
                                            WorkerPool &workerPool, bool recursive,
                                            const std::vector<std::string> &absoluteIgnorePatterns,
                                            const std::vector<std::string> &relativeIgnorePatterns) const override;
};

} // namespace sorbet

#endif // COMMON_FILESYSTEM_H
