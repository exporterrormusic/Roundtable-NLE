/*
 * AssetDatabase.cpp — In-memory asset catalog implementation.
 * Step 5: Project Serialization
 *
 * This is the in-memory implementation. When SQLite is available as a
 * dependency, we'll add a persistent backing store behind the same API.
 */

#include "project/AssetDatabase.h"

#include <algorithm>
#include "PathUtils.h"

#include <spdlog/spdlog.h>

namespace rt {

AssetDatabase::AssetDatabase()  = default;
AssetDatabase::~AssetDatabase() = default;

// ── Lookup ──────────────────────────────────────────────────────────────────

const AssetEntry* AssetDatabase::findById(uint64_t id) const
{
    auto it = m_idIndex.find(id);
    if (it == m_idIndex.end()) return nullptr;
    return &m_assets[it->second];
}

AssetEntry* AssetDatabase::findById(uint64_t id)
{
    auto it = m_idIndex.find(id);
    if (it == m_idIndex.end()) return nullptr;
    return &m_assets[it->second];
}

AssetEntry* AssetDatabase::findByPath(const std::filesystem::path& p)
{
    for (auto& a : m_assets) {
        if (a.path == p || a.absolutePath == p)
            return &a;
    }
    return nullptr;
}

std::vector<const AssetEntry*> AssetDatabase::findByType(AssetType type) const
{
    std::vector<const AssetEntry*> result;
    for (const auto& a : m_assets)
    {
        if (a.type == type)
            result.push_back(&a);
    }
    return result;
}

const std::vector<CharacterAsset>& AssetDatabase::characters() const noexcept
{
    return m_characters;
}

// ── Mutation ────────────────────────────────────────────────────────────────

uint64_t AssetDatabase::addAsset(AssetEntry entry)
{
    entry.id = m_nextId++;
    uint64_t id = entry.id;
    size_t idx = m_assets.size();
    m_assets.push_back(std::move(entry));
    m_idIndex[id] = idx;
    return id;
}

void AssetDatabase::removeAsset(uint64_t id)
{
    auto it = m_idIndex.find(id);
    if (it == m_idIndex.end()) return;

    size_t idx = it->second;

    // Swap-remove: move last element into the deleted slot
    if (idx < m_assets.size() - 1)
    {
        m_assets[idx] = std::move(m_assets.back());
        m_idIndex[m_assets[idx].id] = idx;
    }
    m_assets.pop_back();
    m_idIndex.erase(it);
}

size_t AssetDatabase::assetCount() const noexcept
{
    return m_assets.size();
}

std::vector<uint64_t> AssetDatabase::findOfflineAssets() const
{
    std::vector<uint64_t> offline;
    for (const auto& asset : m_assets) {
        if (asset.absolutePath.empty()) continue;
        if (asset.type == AssetType::Character) continue; // Folders checked separately
        if (!std::filesystem::exists(asset.absolutePath)) {
            offline.push_back(asset.id);
            spdlog::warn("AssetDatabase: offline media — id={} name='{}' path='{}'",
                         asset.id, asset.name, pathToUtf8(asset.absolutePath));
        }
    }
    return offline;
}

bool AssetDatabase::relinkAsset(uint64_t id, const std::filesystem::path& newPath)
{
    auto it = m_idIndex.find(id);
    if (it == m_idIndex.end()) return false;

    if (!std::filesystem::exists(newPath)) return false;

    auto& asset = m_assets[it->second];
    asset.absolutePath = std::filesystem::absolute(newPath);
    spdlog::info("AssetDatabase: relinked asset id={} name='{}' -> '{}'",
                 id, asset.name, pathToUtf8(asset.absolutePath));
    return true;
}

} // namespace rt
