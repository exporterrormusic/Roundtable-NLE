/*
 * AtomicFile.cpp — see AtomicFile.h.
 */

#include "AtomicFile.h"
#include "PathUtils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace rt {

bool writeFileAtomically(const std::filesystem::path& path, std::string_view data)
{
    // Staged in the same directory, so the final rename never crosses volumes.
    std::filesystem::path staged = path;
    staged += ".tmp";
    std::error_code ignored;

    // Reserve the stage with one exclusive create. A competing writer or
    // unrelated sibling (including a symlink) owns an existing .tmp path.
    // Never truncate it and never run cleanup on a failed reservation.
#ifdef _WIN32
    HANDLE file = ::CreateFileW(staged.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        spdlog::warn("writeFileAtomically: cannot create '{}' (error {})",
                     pathToUtf8(staged), ::GetLastError());
        return false;
    }
    bool written = true;
    while (!data.empty()) {
        const auto chunk = static_cast<DWORD>(std::min<size_t>(data.size(), 1u << 30));
        DWORD count = 0;
        if (!::WriteFile(file, data.data(), chunk, &count, nullptr) || count == 0) {
            written = false;
            break;
        }
        data.remove_prefix(count);
    }
    if (!::CloseHandle(file)) written = false;
#else
    auto* file = std::fopen(staged.c_str(), "wbx");
    if (!file) {
        spdlog::warn("writeFileAtomically: cannot create '{}'", pathToUtf8(staged));
        return false;
    }
    bool written = data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
    if (std::fclose(file) != 0) written = false;
#endif
    if (!written) {
        std::filesystem::remove(staged, ignored);
        spdlog::warn("writeFileAtomically: could not write '{}'", pathToUtf8(staged));
        return false;
    }

#ifdef _WIN32
    if (!::MoveFileExW(staged.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const unsigned long error = ::GetLastError();
        std::filesystem::remove(staged, ignored);
        spdlog::warn("writeFileAtomically: could not replace '{}' (error {})",
                     pathToUtf8(path), error);
        return false;
    }
#else
    std::error_code renameError;
    std::filesystem::rename(staged, path, renameError);
    if (renameError) {
        std::filesystem::remove(staged, ignored);
        spdlog::warn("writeFileAtomically: could not replace '{}': {}",
                     pathToUtf8(path), renameError.message());
        return false;
    }
#endif
    return true;
}

} // namespace rt
