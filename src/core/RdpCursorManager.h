#pragma once

#include <QImage>
#include <QMutex>
#include <QPoint>
#include <QRect>
#include <QHash>
#include <QSet>
#include <QByteArray>
#include <chrono>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/pointer.h>

class RdpCursorManager
{
public:
    RdpCursorManager() = default;
    ~RdpCursorManager() = default;

    // Updates or activates client-side hardware cursor cache for the given peer
    void updateCursorShape(freerdp_peer* peer, const QImage &image, const QPoint &hotspot);

    // Clears cached cursor entries on disconnect
    void reset();

    static QRect findContentBounds(const QImage &image);
    static QByteArray createXorMask(const QImage &image);
    static QByteArray createAndMask(const QImage &image);

private:
    friend class WayRdpUnitTests;

    struct RawCursorKey {
        qint64 cacheKey{0};
        QPoint hotspot;

        bool operator==(const RawCursorKey &other) const noexcept {
            return cacheKey == other.cacheKey && hotspot == other.hotspot;
        }

        friend size_t qHash(const RawCursorKey &key, size_t seed = 0) noexcept {
            return qHashMulti(seed, key.cacheKey, key.hotspot.x(), key.hotspot.y());
        }
    };

    struct CursorCacheEntry {
        uint32_t cacheId{0};
        QPoint hotspot;
        size_t contentHash{0};
        QImage image;
        QList<RawCursorKey> rawKeys;
        std::chrono::steady_clock::time_point lastUsed;
    };

    void activateCachedCursor(freerdp_peer* peer, uint32_t cacheId, const QImage &rawImage, const QPoint &hotspot);

    mutable QMutex m_mutex;
    QHash<uint32_t, CursorCacheEntry> m_cursorCache;
    QMultiHash<size_t, uint32_t> m_hashToCacheIds;
    QHash<RawCursorKey, uint32_t> m_rawKeyToCacheId;
    bool m_hasLastUsed{false};
    uint32_t m_lastUsedCacheId{0};
    QPoint m_lastHotspot;
    qint64 m_lastCacheKey{0};
    QImage m_lastImage;
};

