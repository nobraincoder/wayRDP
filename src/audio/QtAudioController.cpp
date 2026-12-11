#include "audio/QtAudioController.h"
#include <pulse/context.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/stream.h>
#include <pulse/thread-mainloop.h>
#include <QDebug>
#include <QList>
#include <algorithm>
#include <cstring>

namespace {

struct PulseOperationSuccess {
    pa_threaded_mainloop *mainloop{nullptr};
    bool ok{false};
};

void pulseSuccessCallback(pa_context *, int success, void *userdata)
{
    auto *state = static_cast<PulseOperationSuccess *>(userdata);
    state->ok = (success != 0);
    pa_threaded_mainloop_signal(state->mainloop, 0);
}

} // namespace

QtAudioController::QtAudioController(QObject *parent)
    : QObject(parent)
{
}

QtAudioController::~QtAudioController()
{
    stopAudioCapture();
}

void QtAudioController::contextStateCallback(pa_context *c, void *userdata)
{
    Q_UNUSED(c);
    auto *self = static_cast<QtAudioController*>(userdata);
    if (self && self->m_mainloop) {
        pa_threaded_mainloop_signal(self->m_mainloop, 0);
    }
}

void QtAudioController::streamStateCallback(pa_stream *s, void *userdata)
{
    Q_UNUSED(s);
    auto *self = static_cast<QtAudioController*>(userdata);
    if (self && self->m_mainloop) {
        pa_threaded_mainloop_signal(self->m_mainloop, 0);
    }
}

void QtAudioController::streamReadCallback(pa_stream *s, size_t length, void *userdata)
{
    Q_UNUSED(length);
    auto *self = static_cast<QtAudioController*>(userdata);
    if (self && self->m_recording.load()) {
        self->handleStreamRead(s);
    }
}

void QtAudioController::handleStreamRead(pa_stream *s)
{
    while (pa_stream_readable_size(s) > 0) {
        const void *data = nullptr;
        size_t nbytes = 0;
        if (pa_stream_peek(s, &data, &nbytes) < 0) {
            qWarning() << "QtAudioController: pa_stream_peek() failed:"
                       << pa_strerror(pa_context_errno(m_paContext));
            break;
        }
        if (nbytes == 0) {
            break;
        }
        if (data) {
            m_accumBuffer.append(static_cast<const char*>(data), static_cast<qsizetype>(nbytes));
        } else {
            // Hole in stream: pad with silence
            m_accumBuffer.append(static_cast<qsizetype>(nbytes), '\0');
        }
        pa_stream_drop(s);
    }

    // Real-time synchronization: flush stale audio backlog when latency exceeds threshold
    pa_usec_t latency = 0;
    int negative = 0;
    if (pa_stream_get_latency(s, &latency, &negative) >= 0 && !negative) {
        const pa_usec_t maxLatencyUsec = static_cast<pa_usec_t>(m_flushMs) * 1000;
        if (latency > maxLatencyUsec) {
            pa_operation *op = pa_stream_flush(s, nullptr, nullptr);
            if (op) pa_operation_unref(op);
            if (static_cast<uint32_t>(m_accumBuffer.size()) > m_chunkSize) {
                m_accumBuffer.remove(0, m_accumBuffer.size() - static_cast<qsizetype>(m_chunkSize));
            }
        }

        if (m_latencyLogTimer.elapsed() >= 5000) {
            qInfo().noquote() << QString("QtAudioController: Audio latency: %1ms (flush threshold: %2ms)")
                                   .arg(latency / 1000)
                                   .arg(m_flushMs);
            m_latencyLogTimer.restart();
        }
    }

    while (m_recording.load() && m_chunkSize > 0 &&
           static_cast<uint32_t>(m_accumBuffer.size()) >= m_chunkSize) {
        QByteArray chunk = m_accumBuffer.left(static_cast<qsizetype>(m_chunkSize));
        m_accumBuffer.remove(0, static_cast<qsizetype>(m_chunkSize));

        // Apply volume headroom scaling with saturation clamping to prevent digital clipping/distortion
        if (m_volumeScale < 0.99f || m_volumeScale > 1.01f) {
            int16_t* samples = reinterpret_cast<int16_t*>(chunk.data());
            size_t sampleCount = static_cast<size_t>(chunk.size()) / sizeof(int16_t);
            for (size_t i = 0; i < sampleCount; ++i) {
                int32_t val = static_cast<int32_t>(samples[i] * m_volumeScale);
                samples[i] = static_cast<int16_t>(std::clamp(val, -32768, 32767));
            }
        }

        emit audioSamplesReady(chunk);
    }
}

bool QtAudioController::waitForOperation(pa_operation *op) const
{
    if (!op) {
        return false;
    }
    while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
        if (!m_paContext || !PA_CONTEXT_IS_GOOD(pa_context_get_state(m_paContext))) {
            pa_operation_cancel(op);
            pa_operation_unref(op);
            return false;
        }
        pa_threaded_mainloop_wait(m_mainloop);
    }
    const bool done = (pa_operation_get_state(op) == PA_OPERATION_DONE);
    pa_operation_unref(op);
    return done;
}

void QtAudioController::startAudioCapture(uint32_t sampleRate)
{
    static_assert(kInvalidModuleIndex == PA_INVALID_INDEX,
                  "kInvalidModuleIndex must match PA_INVALID_INDEX");
    stopAudioCapture();

    if (sampleRate == 0) sampleRate = 48000;
    m_sampleRate = sampleRate;

    // Check if virtual sink is enabled (enabled by default unless RDP_AUDIO_VIRTUAL_SINK=0)
    bool useVirtualSink = true;
    if (qEnvironmentVariableIsSet("RDP_AUDIO_VIRTUAL_SINK")) {
        QString v = qEnvironmentVariable("RDP_AUDIO_VIRTUAL_SINK").trimmed().toLower();
        if (v == "0" || v == "false" || v == "no") {
            useVirtualSink = false;
        }
    }

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = m_sampleRate;
    ss.channels = 2;

    const uint32_t bytesPerFrame = ss.channels * sizeof(int16_t);
    m_chunkSize = (m_sampleRate * 20 / 1000) * bytesPerFrame;

    m_flushMs = 120;
    if (qEnvironmentVariableIsSet("RDP_AUDIO_FLUSH_MS")) {
        bool ok = false;
        int envFlush = qEnvironmentVariable("RDP_AUDIO_FLUSH_MS").toInt(&ok);
        if (ok && envFlush >= 40 && envFlush <= 1000) {
            m_flushMs = static_cast<uint32_t>(envFlush);
        }
    }

    m_volumeScale = 1.0f;
    if (qEnvironmentVariableIsSet("RDP_AUDIO_VOLUME")) {
        bool ok = false;
        double v = qEnvironmentVariable("RDP_AUDIO_VOLUME").toDouble(&ok);
        if (ok && v >= 0.0 && v <= 2.0) {
            m_volumeScale = static_cast<float>(v);
        }
    }

    pa_buffer_attr attr;
    attr.maxlength = (m_sampleRate * m_flushMs / 1000) * bytesPerFrame;
    attr.tlength = static_cast<uint32_t>(-1);
    attr.prebuf = static_cast<uint32_t>(-1);
    attr.minreq = static_cast<uint32_t>(-1);
    attr.fragsize = m_chunkSize;

    m_mainloop = pa_threaded_mainloop_new();
    if (!m_mainloop) {
        qWarning() << "QtAudioController: Failed to create pa_threaded_mainloop";
        stopAudioCapture();
        return;
    }

    pa_mainloop_api *api = pa_threaded_mainloop_get_api(m_mainloop);
    m_paContext = pa_context_new(api, "wayrdp");
    if (!m_paContext) {
        qWarning() << "QtAudioController: Failed to create pa_context";
        stopAudioCapture();
        return;
    }

    pa_context_set_state_callback(m_paContext, contextStateCallback, this);
    if (pa_context_connect(m_paContext, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        qWarning() << "QtAudioController: pa_context_connect() failed:"
                   << pa_strerror(pa_context_errno(m_paContext));
        stopAudioCapture();
        return;
    }

    if (pa_threaded_mainloop_start(m_mainloop) < 0) {
        qWarning() << "QtAudioController: Failed to start pa_threaded_mainloop";
        stopAudioCapture();
        return;
    }

    m_accumBuffer.clear();
    m_latencyLogTimer.start();
    m_recording = true;

    pa_threaded_mainloop_lock(m_mainloop);

    while (true) {
        pa_context_state_t state = pa_context_get_state(m_paContext);
        if (state == PA_CONTEXT_READY) {
            break;
        }
        if (!PA_CONTEXT_IS_GOOD(state)) {
            qWarning() << "QtAudioController: PulseAudio context failed:"
                       << pa_strerror(pa_context_errno(m_paContext));
            pa_threaded_mainloop_unlock(m_mainloop);
            stopAudioCapture();
            return;
        }
        pa_threaded_mainloop_wait(m_mainloop);
    }

    if (useVirtualSink) {
        // Ensure any pre-existing wayrdp_sink modules from prior crashes or runs are cleanly removed
        struct ModuleListState {
            pa_threaded_mainloop *mainloop;
            QList<uint32_t> staleModuleIds;
        } moduleListState{m_mainloop, {}};

        auto moduleListCb = [](pa_context *, const pa_module_info *info, int eol, void *userdata) {
            auto *state = static_cast<ModuleListState *>(userdata);
            if (eol > 0) {
                pa_threaded_mainloop_signal(state->mainloop, 0);
                return;
            }
            if (info && info->argument && std::strstr(info->argument, "wayrdp_sink") != nullptr) {
                state->staleModuleIds.append(info->index);
            }
        };
        waitForOperation(pa_context_get_module_info_list(m_paContext, moduleListCb, &moduleListState));

        for (uint32_t staleId : std::as_const(moduleListState.staleModuleIds)) {
            PulseOperationSuccess unloadState{m_mainloop, false};
            waitForOperation(pa_context_unload_module(m_paContext, staleId, pulseSuccessCallback, &unloadState));
        }

        // Save current default sink
        struct ServerInfoState {
            pa_threaded_mainloop *mainloop;
            QString defaultSink;
        } serverInfoState{m_mainloop, {}};

        auto serverInfoCb = [](pa_context *, const pa_server_info *info, void *userdata) {
            auto *state = static_cast<ServerInfoState *>(userdata);
            if (info && info->default_sink_name) {
                state->defaultSink = QString::fromUtf8(info->default_sink_name);
            }
            pa_threaded_mainloop_signal(state->mainloop, 0);
        };
        waitForOperation(pa_context_get_server_info(m_paContext, serverInfoCb, &serverInfoState));

        if (!serverInfoState.defaultSink.isEmpty() && serverInfoState.defaultSink != QStringLiteral("wayrdp_sink")) {
            m_originalDefaultSink = serverInfoState.defaultSink;
        }

        // Load dedicated virtual null-sink for wayRDP in s16le (matching our capture format)
        // to avoid PipeWire float32->s16le conversion that introduces dithering artifacts.
        struct LoadModuleState {
            pa_threaded_mainloop *mainloop;
            uint32_t index;
        } loadState{m_mainloop, PA_INVALID_INDEX};

        auto loadIndexCb = [](pa_context *, uint32_t idx, void *userdata) {
            auto *state = static_cast<LoadModuleState *>(userdata);
            state->index = idx;
            pa_threaded_mainloop_signal(state->mainloop, 0);
        };
        const QByteArray moduleArgs =
            QStringLiteral("sink_name=wayrdp_sink sink_properties=device.description=\"wayRDP_Audio\" "
                           "rate=%1 format=s16le channels=2")
                .arg(sampleRate)
                .toUtf8();
        if (waitForOperation(pa_context_load_module(m_paContext, "module-null-sink",
                                                    moduleArgs.constData(), loadIndexCb, &loadState)) &&
            loadState.index != PA_INVALID_INDEX) {
            m_sinkModuleId = loadState.index;
            PulseOperationSuccess defaultSinkState{m_mainloop, false};
            waitForOperation(pa_context_set_default_sink(m_paContext, "wayrdp_sink",
                                                         pulseSuccessCallback, &defaultSinkState));
            qInfo() << "QtAudioController: Created dedicated virtual audio sink 'wayrdp_sink' (Module ID:"
                    << m_sinkModuleId << ") - desktop audio routed cleanly to remote session";
        }
    }

    QByteArray deviceName;
    const char *dev = nullptr;
    if (qEnvironmentVariableIsSet("RDP_AUDIO_DEVICE")) {
        deviceName = qgetenv("RDP_AUDIO_DEVICE");
        if (!deviceName.isEmpty()) {
            dev = deviceName.constData();
        }
    }
    if (!dev) {
        dev = (m_sinkModuleId != kInvalidModuleIndex) ? "wayrdp_sink.monitor" : "@DEFAULT_MONITOR@";
    }

    auto connectStream = [&](const char *targetDev) -> bool {
        m_paStream = pa_stream_new(m_paContext, "Desktop Audio", &ss, nullptr);
        if (!m_paStream) {
            return false;
        }
        pa_stream_set_state_callback(m_paStream, streamStateCallback, this);
        pa_stream_set_read_callback(m_paStream, streamReadCallback, this);

        if (pa_stream_connect_record(m_paStream, targetDev, &attr, PA_STREAM_ADJUST_LATENCY) < 0) {
            pa_stream_unref(m_paStream);
            m_paStream = nullptr;
            return false;
        }

        while (true) {
            pa_stream_state_t sstate = pa_stream_get_state(m_paStream);
            if (sstate == PA_STREAM_READY) {
                return true;
            }
            if (!PA_STREAM_IS_GOOD(sstate)) {
                pa_stream_disconnect(m_paStream);
                pa_stream_unref(m_paStream);
                m_paStream = nullptr;
                return false;
            }
            pa_threaded_mainloop_wait(m_mainloop);
        }
    };

    bool streamOk = connectStream(dev);
    if (!streamOk && dev != nullptr) {
        qWarning() << "QtAudioController: Failed to open" << dev << ", trying default source:"
                   << pa_strerror(pa_context_errno(m_paContext));
        streamOk = connectStream(nullptr);
    }

    pa_threaded_mainloop_unlock(m_mainloop);

    if (!streamOk) {
        qWarning() << "QtAudioController: Failed to initialize PulseAudio capture:"
                   << pa_strerror(pa_context_errno(m_paContext));
        stopAudioCapture();
        return;
    }

    qInfo() << "QtAudioController: PulseAudio recording started for desktop audio at" << m_sampleRate
            << "Hz 16-bit stereo (20ms buffer:" << m_chunkSize << "bytes, flush threshold:" << m_flushMs
            << "ms, volume headroom scale:" << m_volumeScale << ")";
}

void QtAudioController::stopAudioCapture()
{
    if (m_recording.exchange(false)) {
        qInfo() << "QtAudioController: Stopping audio capture...";
    }

    if (m_mainloop) {
        pa_threaded_mainloop_lock(m_mainloop);
        if (m_paStream) {
            pa_stream_set_read_callback(m_paStream, nullptr, nullptr);
            pa_stream_set_state_callback(m_paStream, nullptr, nullptr);
            pa_stream_disconnect(m_paStream);
            pa_stream_unref(m_paStream);
            m_paStream = nullptr;
        }
        if (m_sinkModuleId != kInvalidModuleIndex) {
            if (m_paContext && PA_CONTEXT_IS_GOOD(pa_context_get_state(m_paContext))) {
                if (!m_originalDefaultSink.isEmpty()) {
                    const QByteArray origSinkUtf8 = m_originalDefaultSink.toUtf8();
                    PulseOperationSuccess restoreState{m_mainloop, false};
                    if (waitForOperation(pa_context_set_default_sink(m_paContext, origSinkUtf8.constData(),
                                                                   pulseSuccessCallback, &restoreState)) &&
                        restoreState.ok) {
                        qInfo() << "QtAudioController: Restored host default audio sink to:" << m_originalDefaultSink;
                    }
                }
                PulseOperationSuccess unloadState{m_mainloop, false};
                waitForOperation(pa_context_unload_module(m_paContext, m_sinkModuleId,
                                                          pulseSuccessCallback, &unloadState));
            }
            m_sinkModuleId = kInvalidModuleIndex;
            m_originalDefaultSink.clear();
        }
        if (m_paContext) {
            pa_context_set_state_callback(m_paContext, nullptr, nullptr);
            pa_context_disconnect(m_paContext);
            pa_context_unref(m_paContext);
            m_paContext = nullptr;
        }
        pa_threaded_mainloop_unlock(m_mainloop);

        pa_threaded_mainloop_stop(m_mainloop);
        pa_threaded_mainloop_free(m_mainloop);
        m_mainloop = nullptr;
        qInfo() << "QtAudioController: PulseAudio recording stopped";
    }

    m_accumBuffer.clear();
    m_sinkModuleId = kInvalidModuleIndex;
    m_originalDefaultSink.clear();
}
