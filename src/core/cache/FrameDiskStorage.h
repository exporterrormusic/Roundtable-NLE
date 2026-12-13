#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>

namespace rt::frame_disk {

constexpr uint64_t maxFrameBytes = 256ull << 20;
constexpr size_t maxQueueBytes = 256ull << 20;

// Both formats store packed BGRA with optional row padding. Validate before
// allocating, including the bytes actually available on this open handle.
inline bool validLayout(uint32_t width, uint32_t height, uint32_t stride, uint64_t bytes)
{
    return width && height && width <= 65536 && height <= 65536
        && stride >= uint64_t(width) * 4 && stride % 4 == 0
        && bytes == uint64_t(stride) * height && bytes <= maxFrameBytes;
}

inline bool completePayload(std::ifstream& file, uint64_t bytes)
{
    const auto start = file.tellg();
    if (start < 0 || !file.seekg(0, std::ios::end)
        || file.tellg() - start != static_cast<std::streamoff>(bytes))
        return false;
    return static_cast<bool>(file.seekg(start));
}

// Stream straight to a sibling so even a full drive or interrupted write
// leaves either the previous complete frame or a cache miss.
class StagedFrame {
public:
    explicit StagedFrame(const std::filesystem::path& target) : m_path(target)
    {
        static const auto salt = std::random_device{}();
        static std::atomic<uint64_t> serial{0};
        m_path += "." + std::to_string(salt) + "." + std::to_string(++serial) + ".tmp";
    }
    StagedFrame(const StagedFrame&) = delete;
    ~StagedFrame()
    {
        if (m_path.empty()) return;
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }
    const std::filesystem::path& path() const { return m_path; }
    bool commit(const std::filesystem::path& dest)
    {
        std::error_code ec;
        std::filesystem::rename(m_path, dest, ec);
        if (!ec) m_path.clear();
        return !ec;
    }
private:
    std::filesystem::path m_path;
};

// Keep oldest-first byte accounting incrementally. Only startup walks disk.
// Callers collect victims under their index lock and unlink outside that lock.
template<class Key, class Hash>
class Index {
    using Time = std::filesystem::file_time_type;
    using ByAge = std::multimap<Time, Key>;
    struct Entry {
        size_t size;
        bool readable;
        typename ByAge::iterator age;
    };
    ByAge m_byAge;
    std::unordered_map<Key, Entry, Hash> m_data;
    size_t m_bytes = 0;
    size_t m_unreadable = 0;
public:
    bool contains(const Key& k) const
    {
        const auto it = m_data.find(k);
        return it != m_data.end() && it->second.readable;
    }
    // Retain the byte charge until eviction or atomic replacement succeeds.
    void invalidate(const Key& k)
    {
        if (!contains(k)) return;
        m_data.at(k).readable = false;
        ++m_unreadable;
    }
    size_t bytes() const { return m_bytes; }
    size_t size() const { return m_data.size() - m_unreadable; }
    bool insert(const Key& k, size_t size, Time time = Time::clock::now())
    {
        if (contains(k)) return false;
        erase(k);
        m_data.emplace(k, Entry{size, true, m_byAge.emplace(time, k)});
        m_bytes += size;
        return true;
    }
    bool erase(const Key& key)
    {
        auto it = m_data.find(key);
        if (it == m_data.end()) return false;
        if (!it->second.readable) --m_unreadable;
        m_bytes -= it->second.size;
        m_byAge.erase(it->second.age);
        m_data.erase(it);
        return true;
    }
    std::vector<Key> oldestOverBudget(size_t budget) const
    {
        std::vector<Key> result;
        if (m_bytes <= budget) return result;
        // Include alternates so a locked oldest file cannot block eviction.
        result.reserve(m_byAge.size());
        for (const auto& item : m_byAge) result.push_back(item.second);
        return result;
    }
    template<class Match>
    std::vector<Key> matching(Match match) const
    {
        std::vector<Key> result;
        for (const auto& [key, entry] : m_data)
            if (match(key)) result.push_back(key);
        return result;
    }
};
} // namespace rt::frame_disk
