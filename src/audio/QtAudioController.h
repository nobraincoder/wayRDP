#ifndef QTAUDIOCONTROLLER_H
#define QTAUDIOCONTROLLER_H

#include <QObject>
#include <QByteArray>
#include <QElapsedTimer>
#include <QString>
#include <atomic>
#include <cstdint>

struct pa_threaded_mainloop;
struct pa_context;
struct pa_stream;

class QtAudioController : public QObject
{
    Q_OBJECT
public:
    explicit QtAudioController(QObject *parent = nullptr);
    ~QtAudioController() override;

public slots:
    void startAudioCapture(uint32_t sampleRate = 48000);
    void stopAudioCapture();

signals:
    void audioSamplesReady(const QByteArray &data);

private:
    static void contextStateCallback(pa_context *c, void *userdata);
    static void streamStateCallback(pa_stream *s, void *userdata);
    static void streamReadCallback(pa_stream *s, size_t length, void *userdata);

    void handleStreamRead(pa_stream *s);
    bool waitForOperation(struct pa_operation *op) const;

    static constexpr uint32_t kInvalidModuleIndex = ~0u;

    std::atomic<bool> m_recording{false};
    uint32_t m_sampleRate{48000};
    uint32_t m_chunkSize{0};
    uint32_t m_flushMs{120};
    float m_volumeScale{1.0f};

    pa_threaded_mainloop *m_mainloop{nullptr};
    pa_context *m_paContext{nullptr};
    pa_stream *m_paStream{nullptr};

    QByteArray m_accumBuffer;
    QElapsedTimer m_latencyLogTimer;

    QString m_originalDefaultSink;
    uint32_t m_sinkModuleId{kInvalidModuleIndex};
};

#endif // QTAUDIOCONTROLLER_H
