#pragma once

#include <QCache>
#include <QPixmap>
#include <QString>

#include <algorithm>

namespace rt {

// UI thread only. The media watcher clears the cache on a source revision,
// so rebuilding a board makes no stat calls on a hit. Pool and board images
// use different crops. A missing file must be retried on the next rebuild.
class TierListThumbnailCache {
public:
    explicit TierListThumbnailCache(qsizetype byteLimit = 32 * 1024 * 1024)
        : m_cache(byteLimit) {}

    [[nodiscard]] QPixmap lookup(const QString& key)
    {
        if (const auto* hit = m_cache.object(key)) return *hit;
        return {};
    }

    void insert(const QString& key, const QPixmap& pixmap)
    {
        if (pixmap.isNull()) return;
        const auto cost = qsizetype(pixmap.width()) * pixmap.height()
                        * std::max(4, (pixmap.depth() + 7) / 8);
        if (cost <= m_cache.maxCost()) m_cache.insert(key, new QPixmap(pixmap), cost);
    }

    void clear() { m_cache.clear(); }
    [[nodiscard]] qsizetype bytes() const { return m_cache.totalCost(); }

private:
    QCache<QString, QPixmap> m_cache;
};

inline TierListThumbnailCache& tierListThumbnails()
{
    static TierListThumbnailCache cache;
    return cache;
}

} // namespace rt
