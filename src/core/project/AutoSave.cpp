#include "NativePath.h"
/*
 * AutoSave.cpp — Folder-based periodic auto-save implementation.
 * Step 29
 *
 * Saves timestamped copies to a "Roundtable Auto-Save" folder next to the
 * project file.  Old copies are pruned to keep at most maxAutoSaves files.
 */

#include "project/AutoSave.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "project/ProjectSerializerInternal.h"

#include "PathUtils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <string_view>
#include <vector>

namespace rt {
namespace {
namespace fs = std::filesystem;

constexpr auto kAutoSaveFolderName = "Roundtable Auto-Save";
constexpr auto kScopeExtension = ".recovery";
constexpr std::string_view kTimestamp = "########T######.######Z";
constexpr std::string_view kLegacyTimestamp = "####-##-## at ##.##.##";

// The wall clock may have coarse resolution or step backwards. Give saves
// from this process a stable chronological tie-breaker on such volumes.
uint64_t nextMicros() noexcept
{
    static std::atomic<uint64_t> last{0};
    const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    uint64_t previous = last.load(std::memory_order_relaxed);
    uint64_t next;
    do {
        next = std::max(now, previous + 1);
    } while (!last.compare_exchange_weak(previous, next, std::memory_order_relaxed));
    return next;
}

// The full canonical project filename (including its extension) is the
// directory key. A stable tag on each file additionally excludes snapshots
// copied in from another project. Never use std::hash for persisted names.
std::string ownedPrefix(const fs::path& folder)
{
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : pathToUtf8(folder))
        hash = (hash ^ byte) * 1099511628211ull;
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "rt-%016llx-", static_cast<unsigned long long>(hash));
    return buf;
}

// Project display names come from the document and may contain path
// separators. Keep one short UTF-8 filename component without splitting a
// multibyte character. The actual project name is preserved in the .rtp.
std::string fileLabel(std::string_view name)
{
    size_t end = std::min<size_t>(name.size(), 40);
    while (end && end < name.size() && (static_cast<unsigned char>(name[end]) & 0xc0) == 0x80)
        --end;
    std::string label(name.substr(0, end));
    for (char& c : label) {
        if (static_cast<unsigned char>(c) < 32 ||
            std::string_view(R"(<>:"/\|?*)").find(c) != std::string_view::npos)
            c = '_';
    }
    return label.empty() ? "Project" : label;
}

bool matchesStamp(std::string_view text, std::string_view pattern)
{
    if (text.size() != pattern.size()) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (pattern[i] == '#' ? (text[i] < '0' || text[i] > '9') : text[i] != pattern[i])
            return false;
    }
    return true;
}

bool isSnapshot(const fs::path& path, std::string_view prefix, bool legacy)
{
    if (path.extension() != ".rtp") return false;
    const auto stem = pathToUtf8(path.stem());
    if (!stem.starts_with(prefix)) return false;
    const auto tail = std::string_view(stem).substr(prefix.size());
    if (legacy) return matchesStamp(tail, kLegacyTimestamp);
    return tail.size() > kTimestamp.size() + 1 && tail[kTimestamp.size()] == ' '
        && matchesStamp(tail.substr(0, kTimestamp.size()), kTimestamp);
}

// Do not follow a recovery folder or a candidate file through a symlink,
// particularly when pruning. A missing directory is valid before first save.
bool realDirectory(const fs::path& path, bool allowMissing = false)
{
    std::error_code ec;
    const auto type = fs::symlink_status(studio2::fileIO(path), ec).type();
    return type == fs::file_type::directory || (allowMissing && type == fs::file_type::not_found);
}

void collectSnapshots(std::vector<AutoSave::Entry>& files, const fs::path& folder,
                      std::string_view prefix, bool legacy)
{
    if (!realDirectory(folder)) return;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        if (!fs::is_regular_file(it->symlink_status(entryError)) ||
            !isSnapshot(it->path(), prefix, legacy)) continue;
        const auto size = it->file_size(entryError);
        if (entryError) continue;
        // The current writer emits at most seven sections. Reject giant
        // outliers before a full-file load, and probe just the first 4 KiB
        // for unusual multi-section sizes. Never prune a skipped candidate.
        constexpr auto maxSection = project_detail::kMaxSectionBytes;
        if (size > 32 + 7ull * (8 + maxSection)) continue;
        if (size > maxSection) {
            ProjectSerializer::Metadata metadata;
            if (!ProjectSerializer::readMetadata(it->path(), metadata)) continue;
        }
        const auto time = it->last_write_time(entryError);
        if (!entryError)
            files.push_back({it->path(), time, size, legacy});
    }
}

std::vector<AutoSave::Entry> ownedSnapshots(const fs::path& folder)
{
    std::vector<AutoSave::Entry> files;
    if (folder.extension() == kScopeExtension &&
        folder.parent_path().filename() == kAutoSaveFolderName &&
        realDirectory(folder.parent_path()))
        collectSnapshots(files, folder, ownedPrefix(folder), false);
    return files;
}

bool newestFirst(const AutoSave::Entry& a, const AutoSave::Entry& b)
{
    return a.time != b.time ? a.time > b.time : a.path > b.path;
}
} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// Construction
// ═════════════════════════════════════════════════════════════════════════════

AutoSave::AutoSave()
    : m_lastSave(Clock::now())
{
    m_stats.status = AutoSaveStatus::Idle;
}

AutoSave::~AutoSave() = default;

// ═════════════════════════════════════════════════════════════════════════════
// Configuration
// ═════════════════════════════════════════════════════════════════════════════

void AutoSave::setInterval(Duration interval) noexcept
{
    m_interval = interval;
}

void AutoSave::setEnabled(bool enabled) noexcept
{
    m_enabled = enabled;
    if (!m_enabled) {
        m_stats.status = AutoSaveStatus::Disabled;
    } else if (m_stats.status == AutoSaveStatus::Disabled) {
        m_stats.status = AutoSaveStatus::Idle;
        m_lastSave = Clock::now(); // Reset timer when re-enabling
    }
}

void AutoSave::setProject(Project* project) noexcept
{
    if (m_project != project)
        m_unsavedId = nextMicros();
    m_project = project;
    m_lastSave = Clock::now(); // Reset timer when project changes
}

void AutoSave::setSerializer(ProjectSerializer* serializer) noexcept
{
    m_serializer = serializer;
}

void AutoSave::setStatusCallback(StatusCallback cb)
{
    m_statusCb = std::move(cb);
}

// ═════════════════════════════════════════════════════════════════════════════
// Tick
// ═════════════════════════════════════════════════════════════════════════════

bool AutoSave::tick()
{
    if (!m_enabled || !m_project) return false;

    auto now = Clock::now();
    auto elapsed = std::chrono::duration_cast<Duration>(now - m_lastSave);

    if (elapsed < m_interval) return false;

    // Only save if the project has been modified
    if (!m_project->isModified()) {
        m_lastSave = now; // Reset timer even if not modified
        return false;
    }

    return doSave();
}

bool AutoSave::saveNow()
{
    if (!m_project) return false;
    return doSave();
}

// ═════════════════════════════════════════════════════════════════════════════
// Auto-save folder paths
// ═════════════════════════════════════════════════════════════════════════════

std::filesystem::path AutoSave::autoSaveFolder(const std::filesystem::path& projectPath)
{
    if (projectPath.empty()) return {};
    std::error_code ec;
    auto existing = fs::absolute(projectPath, ec);
    if (ec) return {};

    // An unsaved identity or deleted project need not exist. MSVC's
    // weakly_canonical retries a missing path from the volume root, which
    // can require access to ancestors above the user's permitted directory.
    // Resolve the nearest existing ancestor directly and append the tail.
    fs::path missing;
    while (fs::symlink_status(existing, ec).type() == fs::file_type::not_found) {
        if (!existing.has_filename()) return {};
        missing = missing.empty() ? existing.filename() : existing.filename() / missing;
        existing = existing.parent_path();
    }
    if (ec) return {};
    auto identity = fs::canonical(existing, ec);
    if (ec) return {};
    if (!missing.empty()) identity = (identity / missing).lexically_normal();
    if (!identity.has_filename()) return {};

    auto scope = identity.filename();
    scope += kScopeExtension;
    const auto root = identity.parent_path() / kAutoSaveFolderName;
    auto folder = root / scope;
    if (!realDirectory(root, true) || !realDirectory(folder, true)) return {};
    return studio2::fileIO(folder.make_preferred());
}

std::filesystem::path AutoSave::currentAutoSaveFolder() const
{
    if (!m_project) return {};
    if (!m_project->filePath().empty()) return autoSaveFolder(m_project->filePath());

    // A standalone AutoSave instance can protect an unsaved project without
    // sharing storage with other instances or setting the live file path.
    std::error_code ec;
    const auto temp = fs::temp_directory_path(ec);
    if (ec) return {};
    return autoSaveFolder(temp / ("Untitled-" + std::to_string(m_unsavedId) + ".rtp"));
}

std::filesystem::path AutoSave::makeTimestampedPath(
    const std::filesystem::path& folder,
    const std::string& projectName)
{
    if (folder.empty()) return {};
    const auto micros = nextMicros();
    const auto seconds = static_cast<std::time_t>(micros / 1000000);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char stamp[48]{};
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02dT%02d%02d%02d.%06uZ ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                  utc.tm_min, utc.tm_sec, static_cast<unsigned>(micros % 1000000));
    return folder / utf8ToPath(ownedPrefix(folder) + stamp + fileLabel(projectName) + ".rtp");
}

// ═════════════════════════════════════════════════════════════════════════════
// Recovery detection
// ═════════════════════════════════════════════════════════════════════════════

std::vector<AutoSave::Entry> AutoSave::listAutoSaves(
    const std::filesystem::path& projectPath, bool includeLegacy)
{
    const auto folder = autoSaveFolder(projectPath);
    if (folder.empty()) return {};
    auto files = ownedSnapshots(folder);
    if (includeLegacy) {
        const auto projectStem = folder.stem().stem();
        collectSnapshots(files, folder.parent_path(), pathToUtf8(projectStem) + " ", true);
    }
    std::sort(files.begin(), files.end(), newestFirst);
    return files;
}

std::filesystem::path AutoSave::findNewestAutoSave(
    const std::filesystem::path& projectPath)
{
    const auto files = listAutoSaves(projectPath);
    return files.empty() ? fs::path{} : files.front().path;
}

bool AutoSave::hasRecoverableAutoSave(const std::filesystem::path& projectPath)
{
    const auto files = listAutoSaves(projectPath);
    if (files.empty()) return false;
    std::error_code ec;
    const auto saved = fs::last_write_time(studio2::fileIO(projectPath), ec);
    if (ec) return fs::status(projectPath, ec).type() == fs::file_type::not_found;
    return files.front().time > saved;
}

std::unique_ptr<Project> AutoSave::loadLatestAutoSave(
    const std::filesystem::path& projectPath)
{
    ProjectSerializer serializer;
    for (const auto& file : listAutoSaves(projectPath)) {
        try {
            auto project = serializer.load(file.path);
            if (project) {
                project->setFilePath(projectPath);
                project->setModified(true);
                spdlog::info("AutoSave: recovered project from '{}'", pathToUtf8(file.path));
                return project;
            }
        } catch (const std::exception& error) {
            spdlog::warn("AutoSave: read failed for '{}': {}", pathToUtf8(file.path), error.what());
        }
        spdlog::warn("AutoSave: skipping unreadable snapshot '{}'", pathToUtf8(file.path));
    }
    return {};
}

// ═════════════════════════════════════════════════════════════════════════════
// Pruning
// ═════════════════════════════════════════════════════════════════════════════

void AutoSave::pruneAutoSaves(const std::filesystem::path& folder, size_t maxKeep,
                              const std::filesystem::path& justSaved)
{
    auto files = ownedSnapshots(folder);
    if (maxKeep == 0) maxKeep = 1;
    if (files.size() <= maxKeep) return;

    // Never lose the verified recovery copy to timestamp ties, a clock
    // change, or a newer but corrupted file. If ownership can't be confirmed,
    // leave the whole set untouched.
    if (!justSaved.empty()) {
        const auto erased = std::erase_if(files, [&](const Entry& f) { return f.path == justSaved; });
        if (erased != 1) return;
        --maxKeep;
    }
    std::sort(files.begin(), files.end(), newestFirst);
    for (size_t i = maxKeep; i < files.size(); ++i) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(files[i].path, ec))) continue;
        fs::remove(files[i].path, ec);
        if (ec) spdlog::warn("AutoSave: failed to prune '{}': {}", pathToUtf8(files[i].path), ec.message());
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// Statistics
// ═════════════════════════════════════════════════════════════════════════════

AutoSave::Duration AutoSave::timeUntilNextSave() const noexcept
{
    if (!m_enabled) return Duration::max();

    auto now = Clock::now();
    auto elapsed = std::chrono::duration_cast<Duration>(now - m_lastSave);

    if (elapsed >= m_interval) return Duration::zero();
    return std::chrono::duration_cast<Duration>(m_interval - elapsed);
}

void AutoSave::resetTimer() noexcept
{
    m_lastSave = Clock::now();
}

// ═════════════════════════════════════════════════════════════════════════════
// Internal save implementation
// ═════════════════════════════════════════════════════════════════════════════

bool AutoSave::doSave()
{
    if (!m_project) return false;

    const auto folder = currentAutoSaveFolder();

    // Ensure the auto-save folder exists
    std::error_code ec;
    if (folder.empty()) ec = std::make_error_code(std::errc::invalid_argument);
    else std::filesystem::create_directories(folder, ec);
    if (ec) {
        spdlog::warn("AutoSave: failed to create folder '{}': {}",
                     pathToUtf8(folder.empty() ? m_project->filePath() : folder), ec.message());
        m_lastSave = Clock::now();
        m_stats.failCount++;
        m_stats.status = AutoSaveStatus::Failed;
        if (m_statusCb)
            m_statusCb(AutoSaveStatus::Failed, "Failed to create auto-save folder");
        return false;
    }

    m_stats.status = AutoSaveStatus::Saving;

    // Get or create a serializer
    ProjectSerializer* ser = m_serializer;
    if (!ser) {
        if (!m_ownedSerializer)
            m_ownedSerializer = std::make_unique<ProjectSerializer>();
        ser = m_ownedSerializer.get();
    }

    // Match the UI writer: immutable bytes, framing validation, verified
    // publication with no replacement, then retention only after success.
    auto savePath = folder;
    std::string error;
    bool success = false;
    try {
        savePath = makeTimestampedPath(folder, m_project->name());
        success = ProjectSerializer::saveSnapshot(ser->serialize(*m_project), savePath, error);
    } catch (const std::exception& ex) {
        error = ex.what();
    }

    // Update stats
    m_lastSave = Clock::now();

    if (success) {
        m_stats.saveCount++;
        m_stats.lastSaveTime = m_lastSave;
        m_stats.status = AutoSaveStatus::Saved;
        spdlog::info("AutoSave: saved to '{}'", pathToUtf8(savePath));

        // Prune old auto-saves
        pruneAutoSaves(folder, m_maxAutoSaves, savePath);

        if (m_statusCb)
            m_statusCb(AutoSaveStatus::Saved, "Auto-saved successfully");
    } else {
        m_stats.failCount++;
        m_stats.status = AutoSaveStatus::Failed;
        spdlog::warn("AutoSave: failed to save to '{}': {}", pathToUtf8(savePath), error);

        if (m_statusCb)
            m_statusCb(AutoSaveStatus::Failed, "Auto-save failed: " + error);
    }

    return success;
}

} // namespace rt
