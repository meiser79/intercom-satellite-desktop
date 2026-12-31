#pragma once

#include <QAudioSink>
#include <QAudioSource>
#include <QByteArray>
#include <QObject>

#include <memory>

/**
 * The call's sound: the other side through the speakers, the microphone in 80 ms frames of
 * 16 kHz mono PCM16. Without a microphone a call still works, listening only.
 */
class Audio : public QObject {
    Q_OBJECT
public:
    explicit Audio(QObject *parent = nullptr);
    ~Audio() override;

    /**
     * Starts playback, and the microphone when asked; false when nothing can play. Without
     * playback only the microphone, false when it cannot open.
     */
    bool start(bool microphone, bool playback = true);
    void stop();
    void setSending(bool on);
    void play(const QByteArray &frame);

    bool microphoneAvailable() const { return source != nullptr; }
    QString problem() const { return error; }
    /** How loud the other side or the microphone is, 0 to 1, for a level meter. */
    float level() const { return lastLevel; }
    /** For the call's log: frames dropped as the speakers' buffer was full, and gaps as it ran
     * empty, since start(). */
    int dropped() const { return droppedFrames; }
    int gaps() const { return playbackGaps; }

signals:
    void frame(const QByteArray &frame);
    /** The microphone stopped on its own, e.g. it was unplugged. */
    void microphoneFailed();

private:
    bool startMicrophone();
    void captured();
    void measure(const QByteArray &data);

    std::unique_ptr<QAudioSink> sink;
    std::unique_ptr<QAudioSource> source;
    QIODevice *out = nullptr, *in = nullptr;
    QByteArray pending;
    bool sending = false;
    float lastLevel = 0;
    int droppedFrames = 0, playbackGaps = 0;
    bool played = false;
    QString error;
};
