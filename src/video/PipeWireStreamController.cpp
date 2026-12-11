#include "video/PipeWireStreamController.h"
#include "video/CodecHooks.h"
#include <QDebug>

PipeWireStreamController::PipeWireStreamController(QObject *parent)
    : QObject(parent), m_stream(nullptr), m_framerate(60), m_quality(80), m_baseQuality(80), m_fpsFrameCount(0), m_lastFpsLogTime(0)
{
    if (qEnvironmentVariableIsSet("RDP_QUALITY")) {
        bool ok = false;
        int envQuality = qEnvironmentVariableIntValue("RDP_QUALITY", &ok);
        if (ok && envQuality >= 30 && envQuality <= 100) {
            m_quality = envQuality;
            m_baseQuality = envQuality;
        }
    }

    if (qEnvironmentVariableIsSet("RDP_FPS")) {
        bool ok = false;
        int envFps = qEnvironmentVariableIntValue("RDP_FPS", &ok);
        if (ok && envFps >= 10 && envFps <= 120) {
            m_framerate = envFps;
        }
    }

    if (qEnvironmentVariableIsSet("RDP_MOTION_QUALITY_DELTA")) {
        bool ok = false;
        int delta = qEnvironmentVariableIntValue("RDP_MOTION_QUALITY_DELTA", &ok);
        if (ok && delta >= 0 && delta <= 50) {
            m_motionQualityDelta = delta;
        }
    }

    if (qEnvironmentVariableIsSet("RDP_IDLE_TIMEOUT_SEC")) {
        bool ok = false;
        int sec = qEnvironmentVariableIntValue("RDP_IDLE_TIMEOUT_SEC", &ok);
        if (ok && sec > 0) {
            m_idleTimeoutMs = sec * 1000;
        } else if (ok && sec == 0) {
            m_idleTimeoutMs = 0; // Disabled
        }
    }

    m_activeFramerate = m_framerate;
    m_lastActivityTimer.start();

    m_idleTimer = new QTimer(this);
    m_idleTimer->setInterval(2000);
    connect(m_idleTimer, &QTimer::timeout, this, &PipeWireStreamController::checkIdleTimeout);

    m_motionTimer = new QTimer(this);
    m_motionTimer->setSingleShot(true);
    connect(m_motionTimer, &QTimer::timeout, this, [this]() {
        if (m_isMotionActive) {
            m_isMotionActive = false;
            updateEffectiveQuality();
        }
    });
}

PipeWireStreamController::~PipeWireStreamController()
{
    onStreamStopped();
}

void PipeWireStreamController::updateEffectiveQuality()
{
    int effectiveQuality = m_baseQuality;
    if (m_isMotionActive && m_motionQualityDelta > 0) {
        effectiveQuality = qBound(35, m_baseQuality - m_motionQualityDelta, 85);
    }

    if (m_quality != effectiveQuality) {
        m_quality = effectiveQuality;
        qInfo() << "PipeWireStreamController: Motion state" << (m_isMotionActive ? "active" : "idle")
                << "-> Stream quality set to" << m_quality << "%";
        if (m_stream) {
            m_stream->setQuality(m_quality);
        }
    }
}

void PipeWireStreamController::setEncodingParameters(uint32_t fps, int quality)
{
    if (qEnvironmentVariableIsSet("RDP_FPS")) {
        bool ok = false;
        int envFps = qEnvironmentVariableIntValue("RDP_FPS", &ok);
        if (ok && envFps >= 10 && envFps <= 120) {
            fps = envFps;
        }
    }

    m_activeFramerate = fps;
    if (!m_isIdle) {
        m_framerate = fps;
    }
    int targetQuality = quality;
    if (qEnvironmentVariableIsSet("RDP_QUALITY")) {
        bool ok = false;
        int envQuality = qEnvironmentVariableIntValue("RDP_QUALITY", &ok);
        if (ok && envQuality >= 30 && envQuality <= 100) {
            targetQuality = std::min(quality, envQuality);
        }
    }
    m_baseQuality = targetQuality;
    qInfo() << "PipeWireStreamController: Setting encoding parameters to" << fps << "fps, base quality" << m_baseQuality;
    if (m_stream && !m_isIdle) {
        m_stream->setMaxFramerate(fps);
    }
    updateEffectiveQuality();
}

void PipeWireStreamController::setMaxFramerate(uint32_t fps)
{
    m_activeFramerate = fps;
    if (!m_isIdle) {
        m_framerate = fps;
        if (m_stream) {
            m_stream->setMaxFramerate(fps);
        }
    }
}

void PipeWireStreamController::setQuality(int quality)
{
    m_baseQuality = quality;
    updateEffectiveQuality();
}

void PipeWireStreamController::setTargetResolution(const QSize &size)
{
    m_targetResolution = size;
}

void PipeWireStreamController::onStreamStarted(uint nodeId, int fd, const QSize &size)
{
    qInfo() << "PipeWireStreamController: Starting encoding for nodeId:" << nodeId << "fd:" << fd << "size:" << size
            << "with fps:" << m_framerate << "quality:" << m_quality;

    m_fpsTimer.restart();
    m_fpsFrameCount = 0;
    m_lastFpsLogTime = 0;

    m_targetResolution = size;
    m_currentStreamResolution = QSize();
    m_consecutiveActiveFrames = 0;
    m_lastPacketTimeMs = 0;
    m_mismatchDropCount = 0;
    m_lastCursorCacheKey = 0;
    m_lastCursorHotspot = QPoint();
    m_lastCursorSize = QSize();

    m_lastActivityTimer.restart();
    m_isIdle = false;
    if (m_idleTimeoutMs > 0 && m_idleTimer) {
        m_idleTimer->start();
    }

    if (m_stream) {
        m_stream->stop();
        m_stream->deleteLater();
        m_stream = nullptr;
    }

    m_stream = new PipeWireEncodedStream(this);
    connect(m_stream, &PipeWireEncodedStream::sizeChanged, this, &PipeWireStreamController::onStreamSizeChanged);
    connect(m_stream, &PipeWireEncodedStream::newPacket, this, &PipeWireStreamController::onNewPacket);
    connect(m_stream, &PipeWireEncodedStream::cursorChanged, this, &PipeWireStreamController::onCursorChanged);
    connect(m_stream, &PipeWireEncodedStream::errorFound, this, &PipeWireStreamController::onErrorFound);

    QString codec = qEnvironmentVariable("RDP_CODEC").trimmed().toLower();
    if (codec == "h264_baseline" || codec == "baseline") {
        m_stream->setEncoder(PipeWireBaseEncodedStream::H264Baseline);
        qInfo() << "PipeWireStreamController: Using H264Baseline profile for minimal latency and universal compatibility";
    } else if (codec.isEmpty() || codec == "h264_main" || codec == "main") {
        m_stream->setEncoder(PipeWireBaseEncodedStream::H264Main);
        qInfo() << "PipeWireStreamController: Using H264Main profile (CABAC & 8x8 transforms)";
    } else {
        qWarning() << "PipeWireStreamController: Unsupported RDP_CODEC '" << codec
                   << "' (RDPGFX requires H.264); defaulting to H264Main";
        m_stream->setEncoder(PipeWireBaseEncodedStream::H264Main);
    }

    QString pref = qEnvironmentVariable("RDP_ENCODER_PREFERENCE").trimmed().toLower();
    if (pref == "quality") {
        m_stream->setEncodingPreference(PipeWireBaseEncodedStream::Quality);
        qInfo() << "PipeWireStreamController: Using Quality encoding preference";
    } else if (pref == "size") {
        m_stream->setEncodingPreference(PipeWireBaseEncodedStream::Size);
        qInfo() << "PipeWireStreamController: Using Size encoding preference";
    } else {
        m_stream->setEncodingPreference(PipeWireBaseEncodedStream::Speed);
        qInfo() << "PipeWireStreamController: Using Speed encoding preference (async_depth=1 / zerolatency) to eliminate trailing frame ghosting";
    }

#ifdef HAVE_KPIPEWIRE_COLOR_RANGE
    m_stream->setColorRange(PipeWireBaseEncodedStream::ColorRange::Full);
#endif
    m_stream->setMaxFramerate(m_framerate);
    m_stream->setQuality(m_quality);

    int maxPending = 8;
    bool okPending = false;
    int envPending = qEnvironmentVariable("RDP_MAX_PENDING_FRAMES").toInt(&okPending);
    if (okPending && envPending >= 3) {
        maxPending = envPending;
    }

    if (maxPending < 5) {
        qWarning() << "PipeWireStreamController: Warning: max pending frames (" << maxPending
                   << ") may be too low for 4K; consider RDP_MAX_PENDING_FRAMES=12+";
    } else if ((size.width() >= 3840 || size.height() >= 2160) && maxPending < 12) {
        qInfo() << "PipeWireStreamController: 4K resolution detected (" << size.width() << "x" << size.height()
                << ") with max pending frames =" << maxPending
                << "; consider RDP_MAX_PENDING_FRAMES=12+ if frame drops occur during high motion";
    }

    m_stream->setMaxPendingFrames(maxPending);
    qInfo() << "PipeWireStreamController: Configured max pending encoder frames:" << maxPending;

    const auto suggested = m_stream->suggestedEncoders();
    qInfo() << "PipeWireStreamController: Video encoder configured with quality:" << m_quality << "% | Suggested encoders:" << suggested;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    m_stream->setNodeId(nodeId);
#pragma GCC diagnostic pop
    m_stream->setFd(fd);

    qInfo() << "PipeWireStreamController: Starting hardware-accelerated GPU stream...";
    m_stream->start();
}

void PipeWireStreamController::onStreamStopped()
{
    if (m_idleTimer) {
        m_idleTimer->stop();
    }
    m_isIdle = false;
    m_consecutiveActiveFrames = 0;
    m_lastPacketTimeMs = 0;
    m_mismatchDropCount = 0;
    m_lastCursorCacheKey = 0;
    m_lastCursorHotspot = QPoint();
    m_lastCursorSize = QSize();

    if (m_stream) {
        qInfo() << "PipeWireStreamController: Stopping stream...";
        m_stream->stop();
        m_stream->deleteLater();
        m_stream = nullptr;
    }
    m_currentStreamResolution = QSize();
}

static bool isResolutionMatching(const QSize &actual, const QSize &target)
{
    if (target.isEmpty() || actual == target) {
        return true;
    }
    return std::abs(actual.width() - target.width()) <= 8 && actual.height() == target.height();
}

void PipeWireStreamController::onStreamSizeChanged(const QSize &size)
{
    qInfo() << "PipeWireStreamController: Stream size changed to" << size
            << "(target resolution is:" << m_targetResolution << ")";
    m_currentStreamResolution = size;

    if (isResolutionMatching(size, m_targetResolution)) {
        if (!m_targetResolution.isEmpty() && size != m_targetResolution) {
            qInfo() << "PipeWireStreamController: Accepting CVT-aligned stream size" << size
                    << "(target resolution was" << m_targetResolution << ")";
            m_targetResolution = size;
        }
        emit streamSizeChanged(size);
    } else {
        qWarning() << "PipeWireStreamController: Stream size" << size
                   << "does not match target resolution" << m_targetResolution
                   << "- waiting for compositor mode to stabilize...";
    }
}

void PipeWireStreamController::onNewPacket(const PipeWireEncodedStream::Packet &packet)
{
    const QByteArray &data = packet.data();
    if (!m_targetResolution.isEmpty() && !m_currentStreamResolution.isEmpty() && !isResolutionMatching(m_currentStreamResolution, m_targetResolution)) {
        if (m_mismatchDropCount++ < 15) {
            return;
        }
        qWarning() << "PipeWireStreamController: Host-side resolution change confirmed to"
                   << m_currentStreamResolution << "(was" << m_targetResolution << ")";
        m_targetResolution = m_currentStreamResolution;
        m_mismatchDropCount = 0;
        emit streamSizeChanged(m_targetResolution);
    } else {
        m_mismatchDropCount = 0;
    }

    qint64 nowMs = m_fpsTimer.elapsed();
    if (m_lastPacketTimeMs > 0 && (nowMs - m_lastPacketTimeMs) <= 150) {
        m_consecutiveActiveFrames++;
    } else {
        m_consecutiveActiveFrames = 0;
    }
    m_lastPacketTimeMs = nowMs;

    m_lastActivityTimer.restart();
    if (m_isIdle && m_consecutiveActiveFrames >= 2) {
        m_isIdle = false;
        m_consecutiveActiveFrames = 0;
        qInfo() << "PipeWireStreamController: Screen animation detected, restoring framerate to" << m_activeFramerate << "FPS";
        if (m_stream) {
            m_stream->setMaxFramerate(m_activeFramerate);
        }
    }

    if (m_motionQualityDelta > 0 && !packet.isKeyFrame() && data.size() > 40 * 1024) {
        onMotionActivity();
    }

    m_fpsFrameCount++;
    qint64 elapsed = m_fpsTimer.elapsed();
    if (elapsed - m_lastFpsLogTime >= 10000) {
        double fps = (m_fpsFrameCount * 1000.0) / (elapsed - m_lastFpsLogTime);
        qInfo().noquote() << QString("PipeWireStreamController: Video stream running at %1 FPS | packet: %2 KB | keyframe: %3")
                                .arg(fps, 0, 'f', 1)
                                .arg(data.size() / 1024.0, 0, 'f', 1)
                                .arg(packet.isKeyFrame() ? "true" : "false");
        m_fpsFrameCount = 0;
        m_lastFpsLogTime = elapsed;
    }

    emit videoPacketEncoded(data, packet.isKeyFrame());
}

void PipeWireStreamController::onCursorChanged(const PipeWireCursor &cursor)
{
    if (!cursor.texture.isNull()) {
        const qint64 key = cursor.texture.cacheKey();
        if (key == m_lastCursorCacheKey && cursor.hotspot == m_lastCursorHotspot) {
            return;
        }

        m_lastCursorCacheKey = key;
        m_lastCursorHotspot = cursor.hotspot;
        m_lastCursorSize = cursor.texture.size();

        qInfo() << "PipeWireStreamController: Cursor shape changed | size:" << cursor.texture.size()
                << "hotspot:" << cursor.hotspot << "pos:" << cursor.position;

        emit cursorShapeChanged(cursor.texture, cursor.hotspot);
    }
}

void PipeWireStreamController::onErrorFound(const QString &error)
{
    qWarning() << "PipeWireStreamController error:" << error;
}

void PipeWireStreamController::onClientActivity()
{
    m_lastActivityTimer.restart();
    if (m_isIdle) {
        m_isIdle = false;
        qInfo() << "PipeWireStreamController: Client activity detected, restoring framerate to" << m_activeFramerate << "FPS";
        if (m_stream) {
            m_stream->setMaxFramerate(m_activeFramerate);
        }
    }
}

void PipeWireStreamController::onMotionActivity()
{
    onClientActivity();

    if (m_motionQualityDelta <= 0) {
        return;
    }

    if (!m_isMotionActive) {
        m_isMotionActive = true;
        updateEffectiveQuality();
    }
    if (m_motionTimer) {
        m_motionTimer->start(350);
    }
}

void PipeWireStreamController::checkIdleTimeout()
{
    if (m_idleTimeoutMs <= 0 || m_isIdle) {
        return;
    }

    if (m_lastActivityTimer.elapsed() >= m_idleTimeoutMs) {
        m_isIdle = true;
        qInfo() << "PipeWireStreamController: Idle timeout reached (" << (m_idleTimeoutMs / 1000)
                << "s without client input), throttling framerate to 5 FPS to conserve power";
        if (m_stream) {
            m_stream->setMaxFramerate(5);
        }
    }
}
