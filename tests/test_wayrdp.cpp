#include <QtTest/QtTest>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimeZone>
#include <atomic>
#include <cstring>
#include <linux/input-event-codes.h>
#include <freerdp/codec/audio.h>
#include <freerdp/server/rdpsnd.h>
#include <freerdp/settings.h>
#include <winpr/ntlm.h>

#include "core/AuthManager.h"
#include "core/RdpCursorManager.h"
#include "core/RdpServer.h"
#include "core/SystemInputSettings.h"
#include "channels/RdpCliprdrChannel.h"
#include "channels/RdpGfxChannel.h"
#include "video/CodecHooks.h"

static std::atomic<int> g_keyframeRequestCount{0};

struct MockPointerCounters {
    int newCalls{0};
    int cachedCalls{0};
    int systemCalls{0};
    UINT32 lastCacheIndex{0};
};
static MockPointerCounters g_mockPointerCounters;

static BOOL mockPointerNew(rdpContext*, const POINTER_NEW_UPDATE* update)
{
    g_mockPointerCounters.newCalls++;
    if (update) {
        g_mockPointerCounters.lastCacheIndex = update->colorPtrAttr.cacheIndex;
    }
    return TRUE;
}

static BOOL mockPointerCached(rdpContext*, const POINTER_CACHED_UPDATE* update)
{
    g_mockPointerCounters.cachedCalls++;
    if (update) {
        g_mockPointerCounters.lastCacheIndex = update->cacheIndex;
    }
    return TRUE;
}

static BOOL mockPointerSystem(rdpContext*, const POINTER_SYSTEM_UPDATE*)
{
    g_mockPointerCounters.systemCalls++;
    return TRUE;
}

extern "C" void CodecHooks_requestKeyframe(void)
{
    ++g_keyframeRequestCount;
}

class EnvGuard
{
public:
    EnvGuard(const char *name, const QByteArray &value)
        : m_name(name)
        , m_wasSet(qEnvironmentVariableIsSet(name))
        , m_oldValue(qgetenv(name))
    {
        if (value.isNull()) {
            qunsetenv(name);
        } else {
            qputenv(name, value);
        }
    }
    ~EnvGuard()
    {
        if (m_wasSet) {
            qputenv(m_name, m_oldValue);
        } else {
            qunsetenv(m_name);
        }
    }
private:
    const char *m_name;
    bool m_wasSet;
    QByteArray m_oldValue;
};

class WayRdpUnitTests : public QObject
{
    Q_OBJECT

private slots:
    void testAuthManagerHelpers()
    {
        QVERIFY(AuthManager::constantTimeEquals("secret123", "secret123"));
        QVERIFY(!AuthManager::constantTimeEquals("secret123", "secret124"));
        QVERIFY(!AuthManager::constantTimeEquals("secret", "secret123"));
        QVERIFY(AuthManager::constantTimeEquals("", ""));

        QCOMPARE(AuthManager::normalizeUsername("WORKGROUP\\alice"), QString("alice"));
        QCOMPARE(AuthManager::normalizeUsername("bob@example.com"), QString("bob"));

        const char16_t u16[] = {u'p', u'a', u's', u's', u'\0'};
        QCOMPARE(AuthManager::decodeCredential(reinterpret_cast<const char*>(u16), sizeof(u16), true),
                 QString("pass"));
        QCOMPARE(AuthManager::decodeCredential("ansi", 4, false), QString("ansi"));
        QCOMPARE(AuthManager::decodeCredential(nullptr, 4, true), QString());
    }

    void testAuthManagerSamAndPassword()
    {
        QTemporaryDir tempRuntime;
        QVERIFY(tempRuntime.isValid());
        EnvGuard runtimeGuard("XDG_RUNTIME_DIR", tempRuntime.path().toUtf8());
        EnvGuard userGuard("USER", "testuser");
        EnvGuard rdpUserGuard("RDP_USERNAME", "rdpalias");
        EnvGuard noAuthGuard("RDP_NO_AUTH", QByteArray());
        const QString unicodePass = QString::fromUtf8("pässwörd_123");
        EnvGuard passGuard("RDP_PASSWORD", unicodePass.toUtf8());

        QVERIFY(!AuthManager::isNoAuthEnabled());

        QString samPath = AuthManager::setupSamDatabase();
        QVERIFY(!samPath.isEmpty());
        QVERIFY(QFile::exists(samPath));

        QFileInfo fi(samPath);
        QCOMPARE(fi.permissions() & (QFileDevice::ReadGroup | QFileDevice::WriteGroup |
                                     QFileDevice::ReadOther | QFileDevice::WriteOther),
                 QFileDevice::Permissions());

        QFile f(samPath);
        QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString content = QString::fromUtf8(f.readAll());
        f.close();

        BYTE expectedHash[16] = {0};
        QVector<char16_t> utf16Pass(unicodePass.length());
        memcpy(utf16Pass.data(), unicodePass.utf16(),
               static_cast<size_t>(unicodePass.length()) * sizeof(char16_t));
        QVERIFY(NTOWFv1W(reinterpret_cast<LPWSTR>(utf16Pass.data()),
                         static_cast<UINT32>(utf16Pass.size() * sizeof(char16_t)), expectedHash));
        QString expectedHex;
        for (int i = 0; i < 16; ++i) {
            expectedHex.append(QString::asprintf("%02x", expectedHash[i]));
        }

        QVERIFY(content.contains("testuser:::" + expectedHex + ":::\n"));
        QVERIFY(content.contains("rdpalias:::" + expectedHex + ":::\n"));

        AuthManager::cleanupSamDatabase(samPath);
        QVERIFY(samPath.isEmpty());
        QVERIFY(!QFile::exists(tempRuntime.path() + "/wayrdp/sam"));

        QVERIFY(AuthManager::authenticateUser("testuser", unicodePass));
        QVERIFY(AuthManager::authenticateUser("WORKGROUP\\rdpalias", unicodePass));
        QVERIFY(!AuthManager::authenticateUser("intruder", unicodePass));
        QVERIFY(!AuthManager::authenticateUser("testuser", "wrongpass"));
    }

    void testCursorManagerMasksAndBounds()
    {
        QImage empty(16, 16, QImage::Format_ARGB32);
        empty.fill(Qt::transparent);
        QVERIFY(RdpCursorManager::findContentBounds(empty).isEmpty());

        QImage padded(16, 16, QImage::Format_ARGB32);
        padded.fill(Qt::transparent);
        padded.setPixelColor(4, 3, QColor(255, 0, 0, 255));
        padded.setPixelColor(6, 7, QColor(0, 255, 0, 128));
        QCOMPARE(RdpCursorManager::findContentBounds(padded), QRect(4, 3, 3, 5));

        // 9x2 cursor -> AND mask row stride must pad ceil(9/8)=2 bytes (already multiple of 2)
        QImage cursor9x2(9, 2, QImage::Format_ARGB32);
        cursor9x2.fill(Qt::transparent);
        cursor9x2.setPixelColor(0, 0, QColor(255, 255, 255, 255)); // top row (becomes bottom in RDP)
        cursor9x2.setPixelColor(8, 1, QColor(255, 255, 255, 255)); // bottom row (becomes row 0 in RDP)

        QByteArray andMask = RdpCursorManager::createAndMask(cursor9x2);
        QCOMPARE(andMask.size(), 4);
        // Row 0 of AND mask corresponds to y=1: pixels 0..7 transparent (0xFF), pixel 8 opaque (bit 7 = 0)
        QCOMPARE(static_cast<unsigned char>(andMask[0]), static_cast<unsigned char>(0xFF));
        QCOMPARE(static_cast<unsigned char>(andMask[1]), static_cast<unsigned char>(0x00));
        // Row 1 of AND mask corresponds to y=0: pixel 0 opaque (0x7F), pixel 8 transparent (0x80)
        QCOMPARE(static_cast<unsigned char>(andMask[2]), static_cast<unsigned char>(0x7F));
        QCOMPARE(static_cast<unsigned char>(andMask[3]), static_cast<unsigned char>(0x80));
    }

    void testSystemInputSettingsParsing()
    {
        QTemporaryDir cfgDir;
        QVERIFY(cfgDir.isValid());

        {
            QFile kcm(cfgDir.path() + "/kcminputrc");
            QVERIFY(kcm.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream out(&kcm);
            out << "[Libinput][1234][5678][Touchpad]\n"
                << "NaturalScroll=true\n"
                << "ScrollFactor=1.5\n"
                << "[Mouse]\n"
                << "LeftHanded=true\n"
                << "cursorTheme=Bibata\n"
                << "cursorSize=32\n";
        }
        {
            QFile globals(cfgDir.path() + "/kdeglobals");
            QVERIFY(globals.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream out(&globals);
            out << "[KDE]\n"
                << "cursorSize=48\n"
                << "[Icons]\n"
                << "cursorTheme=FallbackTheme\n";
        }

        EnvGuard nsGuard("RDP_NATURAL_SCROLL", QByteArray());
        EnvGuard lhGuard("RDP_LEFT_HANDED", QByteArray());
        EnvGuard ssGuard("RDP_SCROLL_SCALE", QByteArray());
        EnvGuard wsGuard("RDP_WINDOWS_SCROLL_SCALE", QByteArray());
        EnvGuard invGuard("RDP_INVERT_SCROLL", QByteArray());
        EnvGuard invHGuard("RDP_INVERT_HSCROLL", QByteArray());
        EnvGuard invVGuard("RDP_INVERT_VSCROLL", QByteArray());

        SystemInputSettings settings;
        settings.reloadFromDirectory(cfgDir.path(), false);

        QVERIFY(settings.isNaturalScroll());
        QCOMPARE(settings.scrollFactor(), 1.5);
        QVERIFY(settings.isLeftHanded());
        QCOMPARE(settings.cursorTheme(), QString("Bibata"));
        QCOMPARE(settings.cursorSize(), 32);
        QCOMPARE(settings.mapPointerButton(BTN_LEFT), static_cast<uint32_t>(BTN_RIGHT));
        QCOMPARE(settings.mapPointerButton(BTN_RIGHT), static_cast<uint32_t>(BTN_LEFT));
        QCOMPARE(settings.mapPointerButton(BTN_MIDDLE), static_cast<uint32_t>(BTN_MIDDLE));

        // Natural scroll on: rawDelta > 0 -> dy < 0, dx > 0
        QVERIFY(settings.computeVerticalDelta(120) < 0.0);
        QVERIFY(settings.computeHorizontalDelta(120) > 0.0);
    }

    void testCliprdrSanitizationAndFgd()
    {
        QCOMPARE(RdpCliprdrChannel::sanitizeClipboardFileName("..\\..\\evil.txt", 0), QString("evil.txt"));
        QCOMPARE(RdpCliprdrChannel::sanitizeClipboardFileName("/etc/passwd", 1), QString("passwd"));
        QCOMPARE(RdpCliprdrChannel::sanitizeClipboardFileName("..", 2), QString("clipboard_file_2"));
        QCOMPARE(RdpCliprdrChannel::sanitizeClipboardFileName(".", 3), QString("clipboard_file_3"));
        QCOMPARE(RdpCliprdrChannel::sanitizeClipboardFileName("", 4), QString("clipboard_file_4"));

        const char16_t unterminated[4] = {u'a', u'b', u'c', u'd'};
        QCOMPARE(RdpCliprdrChannel::decodeBoundedUtf16(unterminated, 4), QString("abcd"));

        RdpCliprdrChannel::OutgoingFileEntry f1;
        f1.fullPath = "/tmp/demo.txt";
        f1.relativePath = "demo.txt";
        f1.isDirectory = false;
        f1.fileSize = 1234;
        f1.lastModified = QDateTime::fromMSecsSinceEpoch(1700000000000LL, QTimeZone::utc());

        QByteArray fgd = RdpCliprdrChannel::buildFileGroupDescriptorW({f1});
        QCOMPARE(fgd.size(), static_cast<qsizetype>(sizeof(UINT32) + sizeof(FILEDESCRIPTORW)));
        UINT32 count = 0;
        memcpy(&count, fgd.constData(), sizeof(UINT32));
        QCOMPARE(count, 1u);
    }

    void testRdpServerHelpers()
    {
        QCOMPARE(RdpServer::decodeWheelDelta(PTR_FLAGS_WHEEL | 120), static_cast<int16_t>(120));
        // -120 in 9-bit two's complement = 0x188 (PTR_FLAGS_WHEEL_NEGATIVE | 0x88)
        QCOMPARE(RdpServer::decodeWheelDelta(PTR_FLAGS_WHEEL | 0x0188), static_cast<int16_t>(-120));
        QCOMPARE(RdpServer::decodeWheelDelta(PTR_FLAGS_WHEEL | 0x0100), static_cast<int16_t>(-256));

        QCOMPARE(RdpServer::assembleSurrogatePair(0xD83D, 0xDE00), 0x1F600u);
        QCOMPARE(RdpServer::assembleSurrogatePair(0x0041, 0xDE00), 0u);

        QCOMPARE(RdpServer::sanitizeDesktopSize(1919, 1079), QSize(1918, 1078));
        QCOMPARE(RdpServer::sanitizeDesktopSize(10, 12), QSize(64, 64));
        QCOMPARE(RdpServer::sanitizeDesktopSize(20000, 17000), QSize(16384, 16384));
    }

    void testGfxChannelQueueAndPurge()
    {
        QCOMPARE(RdpGfxChannel::encodeTimestamp(0), 0u);
        const uint64_t tMs = (14ULL * 3600000ULL) + (35ULL * 60000ULL) + (42ULL * 1000ULL) + 789ULL;
        const UINT32 expectedTs = (14u << 22) | (35u << 16) | (42u << 10) | 789u;
        QCOMPARE(RdpGfxChannel::encodeTimestamp(tMs), expectedTs);
        QCOMPARE(RdpGfxChannel::encodeTimestamp(86400000ULL), 0u);

        RdpGfxChannel gfx;
        gfx.stopSubmissionThread();
        g_keyframeRequestCount = 0;

        // Without active surface, sendFrame drops safely
        gfx.sendFrame(QByteArray("frame0"), true);
        QCOMPARE(g_keyframeRequestCount.load(), 0);
        QCOMPARE(gfx.m_frameQueue.size(), size_t(0));

        // Enable ready state to verify deduplication without spawning submission thread
        gfx.m_gfxReady = true;
        gfx.m_outputSuppressed = false;
        gfx.sendFrame(QByteArray("AAAA"), false);
        gfx.sendFrame(QByteArray("AAAA"), false); // back-to-back duplicate dropped
        QCOMPARE(gfx.m_frameQueue.size(), size_t(1));

        gfx.sendFrame(QByteArray("AAAA"), true);  // keyframe flag differs -> kept
        gfx.sendFrame(QByteArray("BBBB"), false); // content differs -> kept
        QCOMPARE(gfx.m_frameQueue.size(), size_t(3));

        // Verify hasInFlightCapacity prunes only expired front entries, preserving recent ones
        {
            std::lock_guard<std::mutex> lock(gfx.m_pendingFramesMutex);
            const auto now = std::chrono::steady_clock::now();
            for (uint32_t i = 0; i < 16; ++i) {
                gfx.m_pendingFrames.insert(i);
                const auto ts = (i < 2) ? (now - std::chrono::milliseconds(500)) : now;
                gfx.m_pendingFrameTimestamps.push_back({i, ts});
            }
        }
        QVERIFY(gfx.hasInFlightCapacity());
        {
            std::lock_guard<std::mutex> lock(gfx.m_pendingFramesMutex);
            QCOMPARE(gfx.m_pendingFrames.size(), qsizetype(14));
            QVERIFY(!gfx.m_pendingFrames.contains(0));
            QVERIFY(!gfx.m_pendingFrames.contains(1));
            QVERIFY(gfx.m_pendingFrames.contains(2));
        }

        // purgeStaleFrames always requests a keyframe
        gfx.purgeStaleFrames();
        QCOMPARE(g_keyframeRequestCount.load(), 1);
    }

    void testCursorManagerCacheAndEviction()
    {
        rdpSettings* settings = freerdp_settings_new(0);
        QVERIFY(settings != nullptr);
        QVERIFY(freerdp_settings_set_uint32(settings, FreeRDP_PointerCacheSize, 2));
        QVERIFY(freerdp_settings_set_uint32(settings, FreeRDP_LargePointerFlag, 0));

        rdpPointerUpdate pointerUpdate{};
        pointerUpdate.PointerNew = mockPointerNew;
        pointerUpdate.PointerCached = mockPointerCached;
        pointerUpdate.PointerSystem = mockPointerSystem;

        rdpUpdate update{};
        update.pointer = &pointerUpdate;

        rdpContext ctx{};
        ctx.settings = settings;
        ctx.update = &update;

        freerdp_peer peer{};
        peer.context = &ctx;

        g_mockPointerCounters = MockPointerCounters{};

        QImage cursorA(8, 8, QImage::Format_ARGB32);
        cursorA.fill(Qt::transparent);
        cursorA.setPixelColor(1, 1, QColor(255, 0, 0, 255));

        QImage cursorB(8, 8, QImage::Format_ARGB32);
        cursorB.fill(Qt::transparent);
        cursorB.setPixelColor(2, 2, QColor(0, 255, 0, 255));

        QImage cursorC(8, 8, QImage::Format_ARGB32);
        cursorC.fill(Qt::transparent);
        cursorC.setPixelColor(3, 3, QColor(0, 0, 255, 255));

        RdpCursorManager mgr;
        mgr.updateCursorShape(&peer, cursorA, QPoint(1, 1));
        QCOMPARE(g_mockPointerCounters.newCalls, 1);
        QCOMPARE(g_mockPointerCounters.lastCacheIndex, 0u);

        // Identical immediately repeated cursor short-circuits before calling PointerCached
        mgr.updateCursorShape(&peer, cursorA, QPoint(1, 1));
        QCOMPARE(g_mockPointerCounters.newCalls, 1);
        QCOMPARE(g_mockPointerCounters.cachedCalls, 0);

        mgr.updateCursorShape(&peer, cursorB, QPoint(2, 2));
        QCOMPARE(g_mockPointerCounters.newCalls, 2);
        QCOMPARE(g_mockPointerCounters.lastCacheIndex, 1u);

        // Raw-key fast-path hit back to cursorA (id 0)
        mgr.updateCursorShape(&peer, cursorA, QPoint(1, 1));
        QCOMPARE(g_mockPointerCounters.cachedCalls, 1);
        QCOMPARE(g_mockPointerCounters.lastCacheIndex, 0u);

        // Switch to cursorB, then feed a detached copy of cursorA (new cacheKey, same contentHash)
        mgr.updateCursorShape(&peer, cursorB, QPoint(2, 2));
        QCOMPARE(g_mockPointerCounters.cachedCalls, 2);
        QImage cursorACopy = cursorA.copy();
        QVERIFY(cursorACopy.cacheKey() != cursorA.cacheKey());
        mgr.updateCursorShape(&peer, cursorACopy, QPoint(1, 1));
        QCOMPARE(g_mockPointerCounters.cachedCalls, 3);
        QCOMPARE(g_mockPointerCounters.lastCacheIndex, 0u);

        // Cache capacity is 2: inserting cursorC should evict LRU (cursorB = id 1)
        mgr.updateCursorShape(&peer, cursorC, QPoint(3, 3));
        QCOMPARE(g_mockPointerCounters.newCalls, 3);
        QCOMPARE(g_mockPointerCounters.lastCacheIndex, 1u);
        QCOMPARE(mgr.m_cursorCache.size(), qsizetype(2));
        QCOMPARE(mgr.m_hashToCacheIds.size(), qsizetype(2));

        mgr.reset();
        QCOMPARE(mgr.m_cursorCache.size(), qsizetype(0));
        QCOMPARE(mgr.m_hashToCacheIds.size(), qsizetype(0));
        QCOMPARE(mgr.m_rawKeyToCacheId.size(), qsizetype(0));

        freerdp_settings_free(settings);
    }

    void testRdpsndHeapFormatsFree()
    {
        AUDIO_FORMAT* formats = audio_formats_new(2);
        QVERIFY(formats != nullptr);
        formats[0].wFormatTag = WAVE_FORMAT_PCM;
        formats[0].nChannels = 2;
        formats[0].nSamplesPerSec = 48000;
        formats[0].wBitsPerSample = 16;

        RdpsndServerContext* snd = rdpsnd_server_context_new(nullptr);
        if (snd) {
            snd->server_formats = formats;
            snd->num_server_formats = 2;
            snd->src_format = &formats[0];
            rdpsnd_server_context_free(snd);
        } else {
            audio_formats_free(formats, 2);
        }
    }
};

QTEST_MAIN(WayRdpUnitTests)
#include "test_wayrdp.moc"
