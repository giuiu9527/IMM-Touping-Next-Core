#ifndef AUDIOPLAYER_H
#define AUDIOPLAYER_H

#include <atomic>
#include <QByteArray>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QtGlobal>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
}

class QAudioSink;
class AudioRingDevice;

class AudioPlayer : public QObject
{
    Q_OBJECT
public:
    explicit AudioPlayer(QObject *parent = nullptr);
    ~AudioPlayer() override;

    // Called from AudioDemuxer thread (Qt::DirectConnection).
    void pushPacket(const AVPacket *packet, bool config, AVCodecID codec);

    // Called from GUI thread.
    void setEnabled(bool enabled);
    bool isEnabled() const;
    void setVolume(qreal volume);
    qreal volume() const;
    void close();

private:
    bool ensureDecoderLocked();
    bool ensureResamplerLocked(const AVFrame *frame);
    void closeDecoderLocked();
    void startSink();
    void stopSink();

    std::atomic<bool> m_enabled{false};
    qreal m_volume = 1.0;

    // Decoder state (used under m_decodeMutex on demuxer thread or during close).
    QMutex m_decodeMutex;
    AVCodecID m_codec = AV_CODEC_ID_NONE;
    QByteArray m_configData;
    AVCodecContext *m_codecCtx = nullptr;
    AVFrame *m_frame = nullptr;
    SwrContext *m_swrCtx = nullptr;
    int m_inSampleRate = 0;
    int m_inChannels = 0;
    AVSampleFormat m_inSampleFmt = AV_SAMPLE_FMT_NONE;

    // Output format negotiated with QAudioSink (read under m_decodeMutex).
    int m_outSampleRate = 48000;
    int m_outChannels = 2;
    AVSampleFormat m_outSampleFmt = AV_SAMPLE_FMT_S16;
    int m_outBytesPerSample = 2;

    // Audio output (GUI thread only).
    AudioRingDevice *m_ringDevice = nullptr;
    QAudioSink *m_audioSink = nullptr;
};

#endif // AUDIOPLAYER_H
