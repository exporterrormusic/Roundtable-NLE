#include "NativePath.h"
/*
 * ProjectSerializerIO.cpp — File I/O wrappers for ProjectSerializer.
 * Split from ProjectSerializer.cpp for maintainability.
 *
 * Contains: save(), load()
 * (readMetadata stays in ProjectSerializer.cpp because it uses the internal BinaryReader.)
 */

#include "project/ProjectSerializer.h"
#include "project/ProjectSerializerInternal.h"
#include "project/BinaryIO.h"
#include "project/Project.h"
#include "project/Settings.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <random>
#include "PathUtils.h"

#include <spdlog/spdlog.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace rt {

namespace {

std::filesystem::path withSuffix(std::filesystem::path path, const char* suffix)
{
    path += suffix;
    return path;
}

void removeTemporaryFile(const std::filesystem::path& path)
{
    std::error_code cleanupError;
    std::filesystem::remove(path, cleanupError);
    if (cleanupError)
    {
        spdlog::warn("ProjectSerializer: failed to remove temporary file '{}': {}",
                     pathToUtf8(path), cleanupError.message());
    }
}

bool verifyFileContents(const std::filesystem::path& path,
                        const std::vector<uint8_t>& expected,
                        std::string& error)
{
    std::ifstream file(studio2::fileIO(path), std::ios::binary | std::ios::ate);
    if (!file.is_open())
    {
        error = "cannot reopen the finalized file";
        return false;
    }

    const auto end = file.tellg();
    if (end < 0 || static_cast<uint64_t>(end) != expected.size())
    {
        error = "finalized file size does not match the serialized data";
        return false;
    }

    file.seekg(0, std::ios::beg);
    std::array<char, 64 * 1024> buffer{};
    size_t offset = 0;
    while (offset < expected.size())
    {
        const size_t count = std::min(buffer.size(), expected.size() - offset);
        file.read(buffer.data(), static_cast<std::streamsize>(count));
        if (file.gcount() != static_cast<std::streamsize>(count) ||
            std::memcmp(buffer.data(), expected.data() + offset, count) != 0)
        {
            error = "finalized file contents do not match the serialized data";
            return false;
        }
        offset += count;
    }

    return true;
}

#ifdef _WIN32

std::error_code lastWindowsError()
{
    return {static_cast<int>(::GetLastError()), std::system_category()};
}

bool replaceOnWindows(const std::filesystem::path& stagedPath,
                      const std::filesystem::path& destinationPath,
                      const std::filesystem::path& backupPath,
                      bool destinationExists,
                      std::error_code& error)
{
    if (destinationExists)
    {
        // ReplaceFileW performs the destination swap and creation of the backup
        // as one filesystem operation. It never exposes a partially copied
        // project at destinationPath.
        if (::ReplaceFileW(destinationPath.c_str(), stagedPath.c_str(),
                           backupPath.c_str(), 0, nullptr, nullptr))
        {
            error.clear();
            return true;
        }

        error = lastWindowsError();
        return false;
    }

    // There is no file for ReplaceFileW to replace on a first save. The
    // staging file lives beside the destination, so this is a same-volume
    // rename. Do not allow a copy fallback: a copy could expose a partial
    // project if the process or machine stops during finalization.
    if (::MoveFileExW(stagedPath.c_str(), destinationPath.c_str(),
                      MOVEFILE_WRITE_THROUGH))
    {
        error.clear();
        return true;
    }

    error = lastWindowsError();

    // Handle a file created between the existence check and MoveFileExW. It
    // now has to be treated as an existing project and preserved as a backup.
    if (error.value() == ERROR_ALREADY_EXISTS || error.value() == ERROR_FILE_EXISTS)
    {
        if (::ReplaceFileW(destinationPath.c_str(), stagedPath.c_str(),
                           backupPath.c_str(), 0, nullptr, nullptr))
        {
            error.clear();
            return true;
        }
        error = lastWindowsError();
    }

    return false;
}

#else

bool replaceOnPosix(const std::filesystem::path& stagedPath,
                    const std::filesystem::path& destinationPath,
                    const std::filesystem::path& backupPath,
                    bool destinationExists,
                    std::error_code& error)
{
    if (destinationExists)
    {
        auto stagedBackup = withSuffix(backupPath, ".tmp");
        std::filesystem::copy_file(destinationPath, stagedBackup,
            std::filesystem::copy_options::overwrite_existing, error);
        if (error)
        {
            removeTemporaryFile(stagedBackup);
            return false;
        }

        std::filesystem::rename(stagedBackup, backupPath, error);
        if (error)
        {
            removeTemporaryFile(stagedBackup);
            return false;
        }
    }

    // stagedPath is created in the destination directory, so rename is the
    // atomic same-filesystem operation on POSIX. Never fall back to copying.
    std::filesystem::rename(stagedPath, destinationPath, error);
    return !error;
}

#endif

bool replaceStagedFile(const std::filesystem::path& stagedPath,
                       const std::filesystem::path& destinationPath,
                       const std::filesystem::path& backupPath,
                       bool destinationExists,
                       bool overwrite,
                       std::error_code& error)
{
    if (!overwrite)
    {
        // The operation that publishes the file must itself reject a collision.
        // A file may appear after the dialog or even after the existence check.
#ifdef _WIN32
        if (::MoveFileExW(stagedPath.c_str(), destinationPath.c_str(), MOVEFILE_WRITE_THROUGH))
            return true;
        error = lastWindowsError();
        return false;
#else
        // POSIX rename replaces the destination. A hard link instead publishes
        // the complete staged file only if the new name is still available.
        std::filesystem::create_hard_link(stagedPath, destinationPath, error);
        if (error) return false;
        removeTemporaryFile(stagedPath);
        return true;
#endif
    }
#ifdef _WIN32
    return replaceOnWindows(stagedPath, destinationPath, backupPath,
                            destinationExists, error);
#else
    return replaceOnPosix(stagedPath, destinationPath, backupPath,
                          destinationExists, error);
#endif
}

void restoreMissingDestination(const std::filesystem::path& destinationPath,
                               const std::filesystem::path& backupPath)
{
    std::error_code statusError;
    if (std::filesystem::exists(destinationPath, statusError) || statusError)
        return;

    statusError.clear();
    if (!std::filesystem::exists(backupPath, statusError) || statusError)
        return;

    // ReplaceFileW documents rare partial-failure modes in which the old file
    // has already acquired the backup name. Recover a destination copy while
    // retaining that backup. The save still reports failure.
    std::error_code restoreError;
    std::filesystem::copy_file(backupPath, destinationPath,
        std::filesystem::copy_options::none, restoreError);
    if (restoreError)
    {
        spdlog::critical("ProjectSerializer: destination '{}' is missing after failed "
                         "replacement; prior project remains at '{}': {}",
                         pathToUtf8(destinationPath), pathToUtf8(backupPath),
                         restoreError.message());
    }
    else
    {
        spdlog::warn("ProjectSerializer: restored destination '{}' from backup after "
                     "failed replacement", pathToUtf8(destinationPath));
    }
}

} // namespace

// ═══════════════════════════════════════════════════════════════════════════
// File I/O wrappers
// ═══════════════════════════════════════════════════════════════════════════

bool ProjectSerializer::save(const Project& project, const std::filesystem::path& path) const
{
    std::string error;
    return saveImpl(project, path, nullptr, true, error);
}

bool ProjectSerializer::saveWithState(const Project& project, const std::filesystem::path& path,
                                      const ProjectSaveState& state, bool overwrite,
                                      std::string& error) const
{
    return saveImpl(project, path, &state, overwrite, error);
}

bool ProjectSerializer::saveImpl(const Project& project, const std::filesystem::path& path,
                                 const ProjectSaveState* state, bool overwrite,
                                 std::string& error) const
{
    try
    {
        return saveBytes(serializeImpl(project, state, nullptr), path, overwrite, error);
    }
    catch (const std::exception& ex)
    {
        error = std::string("Could not prepare project data: ") + ex.what();
        spdlog::error("ProjectSerializer: {}", error);
        return false;
    }
}

bool ProjectSerializer::saveSnapshot(const std::vector<uint8_t>& bytes,
                                     const std::filesystem::path& path, std::string& error)
{
    // Reject incomplete buffers before publishing them as recovery candidates.
    // Inspect the framing only, without rebuilding a live project on a worker.
    BinaryReader reader(bytes.data(), bytes.size());
    reader.skip(8);
    const auto version = reader.readU32();
    const auto sections = reader.readCount(project_detail::kMaxProjectSections, 8);
    reader.skip(16);
    if (!reader.ok() || !std::equal(MAGIC, MAGIC + 8, bytes.begin()) ||
        version != FORMAT_VERSION || !sections)
    {
        error = "Invalid project snapshot header.";
        return false;
    }
    for (uint32_t i = 0; i < sections; ++i)
    {
        reader.skip(4);
        const auto size = reader.readU32();
        if (!reader.ok() || size > project_detail::kMaxSectionBytes || !reader.hasRemaining(size))
        {
            error = "Invalid or incomplete project snapshot section.";
            return false;
        }
        reader.skip(size);
    }
    return saveBytes(bytes, path, false, error);
}

bool ProjectSerializer::saveBytes(const std::vector<uint8_t>& data,
                                  const std::filesystem::path& destination, bool overwrite,
                                  std::string& error)
{
    const auto path=studio2::fileIO(destination);
    error.clear();
    auto fail = [&](const std::string& reason) {
        error = reason;
        spdlog::error("ProjectSerializer: failed to save '{}': {}", pathToUtf8(path), error);
        return false;
    };

    std::filesystem::path tmpPath;
    try
    {
        // Concurrent saves must never share a staging file. Create it
        // exclusively beside the destination for same-volume promotion.
        tmpPath = path.parent_path() / ("rt-" + std::to_string(std::random_device{}()) + ".tmp");
    }
    catch (const std::exception& ex)
    {
        return fail(std::string("Could not prepare project data: ") + ex.what());
    }

    if (data.size() > static_cast<size_t>(std::numeric_limits<std::streamsize>::max()))
        return fail("Serialized project is too large to write.");

    const auto bakPath = withSuffix(path, ".bak");

#ifdef _WIN32
    std::FILE* file = nullptr;
    const int openError = ::_wfopen_s(&file, tmpPath.c_str(), L"wbx");
#else
    std::FILE* file = std::fopen(tmpPath.c_str(), "wbx");
    const int openError = errno;
#endif
    if (!file)
        return fail("Could not create a temporary file in the destination folder: " +
                    std::error_code(openError, std::generic_category()).message());

    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    const bool closed = std::fclose(file) == 0; // also flushes buffered writes
    if (!written || !closed)
    {
        removeTemporaryFile(tmpPath);
        return fail("Could not write the complete project. Check free disk space and permissions.");
    }

    std::error_code stagingError;
    const auto stagedSize = std::filesystem::file_size(tmpPath, stagingError);
    if (stagingError || stagedSize != data.size())
    {
        removeTemporaryFile(tmpPath);
        return fail("Temporary project file verification failed: " +
                    (stagingError ? stagingError.message() : std::string("size mismatch")));
    }

    // Atomically promote the fully written staging file over the destination.
    std::error_code statusError;
    const bool destinationExists = std::filesystem::exists(path, statusError);
    if (statusError)
    {
        removeTemporaryFile(tmpPath);
        return fail("Could not inspect the destination: " + statusError.message());
    }

    std::error_code promotionError;
    if (!replaceStagedFile(tmpPath, path, bakPath, destinationExists, overwrite, promotionError))
    {
        // Keep the promotion error independent from cleanup. The old code
        // reused one error_code, allowing a successful remove() to turn a
        // failed promotion into a reported success.
        const auto promotionMessage = promotionError.message();
        if (overwrite && destinationExists)
            restoreMissingDestination(path, bakPath);
        removeTemporaryFile(tmpPath);
        if (!overwrite && (destinationExists || promotionError == std::errc::file_exists))
            return fail("The destination already exists. Choose a different file or confirm replacement.");
        return fail("Could not finalize the project save: " + promotionMessage);
    }

    std::string verificationError;
    if (!verifyFileContents(path, data, verificationError))
    {
        return fail("The file was written but could not be verified: " + verificationError);
    }

    spdlog::info("Saved project to '{}' ({} bytes)", pathToUtf8(path), data.size());
    return true;
}

std::unique_ptr<Project> ProjectSerializer::load(const std::filesystem::path& path) const
try
{
    // Recovery may be probing missing files, directories or partial writes.
    // Never size an allocation from a failed tellg or read a special file.
    std::error_code statusError;
    if (!std::filesystem::is_regular_file(studio2::fileIO(path), statusError))
    {
        spdlog::error("ProjectSerializer: not a readable project file: '{}'", pathToUtf8(path));
        return nullptr;
    }

    std::ifstream file(studio2::fileIO(path), std::ios::binary | std::ios::ate);
    if (!file.is_open())
    {
        spdlog::error("ProjectSerializer: cannot open '{}' for reading", pathToUtf8(path));
        return nullptr;
    }

    constexpr uintmax_t maxFileSize = 32 + uintmax_t{project_detail::kMaxProjectSections} *
        (8 + project_detail::kMaxSectionBytes);
    const std::streamoff fileSize = file.tellg();
    std::vector<uint8_t> data;
    if (fileSize < 32 || fileSize > std::numeric_limits<std::streamsize>::max() ||
        static_cast<uintmax_t>(fileSize) > maxFileSize ||
        static_cast<uintmax_t>(fileSize) > data.max_size() || !file.seekg(0, std::ios::beg))
    {
        spdlog::error("ProjectSerializer: invalid size or seek failure for '{}'", pathToUtf8(path));
        return nullptr;
    }

    data.resize(static_cast<size_t>(fileSize));
    const auto count = static_cast<std::streamsize>(fileSize);
    if (!file.read(reinterpret_cast<char*>(data.data()), count) || file.gcount() != count)
    {
        spdlog::error("ProjectSerializer: incomplete read of '{}'", pathToUtf8(path));
        return nullptr;
    }
    file.close();

    auto project = deserialize(data);
    if (project)
    {
        project->setFilePath(path);
        spdlog::info("Loaded project from '{}' ({} bytes)", pathToUtf8(path), static_cast<size_t>(fileSize));
    }
    return project;
}
catch (const std::exception& ex)
{
    spdlog::error("ProjectSerializer: could not load project: {}", ex.what());
    return nullptr;
}
catch (...)
{
    spdlog::error("ProjectSerializer: unknown error loading project");
    return nullptr;
}

} // namespace rt
