#include "audioplayer.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QDebug>
#include <QIODevice>
#include <QMediaDevices>
#include <cstring>

extern "C" {
#include "libavutil/channel_layout.h"
#include "libavutil/opt.h"
}

class AudioRingDevice : public QIODevice
{
public:
    explicit AudioRingDevice(QObject *parent = nullptr) : QIODevice(parent) {}

    void configure(int sampleRate, int channels, int bytesPerSample)
    {
        QMutexLocker locker(&m_mutex);
        m_frameBytes = qMax(1, channels * bytesPerSample);
        const int bytesPerSec = qMax(1, sampleRate * m_frameBytes);
        // Cap buffered audio to ~120ms; trim back to ~40ms on bursts so
        // Wi-Fi jitter never causes latency to drift upward.
        m_maxBytes = alignDown(bytesPerSec * 120 / 1000);
        m_targetBytes = alignDown(bytesPerSec * 40 / 1000);
        m_buffer.clear();
    }

    void push(const char *data, int size)
    {
        if (!data || size <= 0) {
            return;
        }
        QMutexLocker locker(&m_mutex);
        m_buffer.append(data, size);
        if (m_maxBytes > 0 && m_buffer.size() > m_maxBytes) {
            const int drop = alignDown(m_buffer.size() - m_targetBytes);
            if (drop > 0) {
                m_buffer.remove(0, drop);
            }
        }
    }

    void clear()
    {
        QMutexLocker locker(&m_mutex);
        m_buffer.clear();
    }

    bool isSequential() const override { return true; }

    qint64 bytesAvailable() const override
    {
        QMutexLocker locker(&m_mutex);
        return qMax<qint64>(m_buffer.size(), 4096) + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        if (!data || maxlen <= 0) {
            return 0;
        }
        QMutexLocker locker(&m_mutex);
        const qint64 avail = qMin<qint64>(maxlen, m_buffer.size());
        if (avail > 0) {
            std::memcpy(data, m_buffer.constData(), static_cast<size_t>(avail));
            m_buffer.remove(0, static_cast<int>(avail));
        }
        if (avail < maxlen) {
            // Fill underrun with silence so QAudioSink stays active without stuttering.
            std::memset(data + avail, 0, static_cast<size_t>(maxlen - avail));
        }
        return maxlen;
    }

    qint64 writeData(const char *, qint64) override { return 0; }

private:
    int alignDown(int bytes) const
    {
        return m_frameBytes > 1 ? (bytes / m_frameBytes) * m_frameBytes : bytes;
    }

    mutable QMutex m_mutex;
    QByteArray m_buffer;
    int m_frameBytes = 4;
    int m_maxBytes = 23040;
    int m_targetBytes = 7680;
};

AudioPlayer::AudioPlayer(QObject *parent)
    : QObject(parent)
{
    m_ringDevice = new AudioRingDevice(this);
    m_ringDevice->open(QIODevice::ReadOnly);
}

AudioPlayer::~AudioPlayer()
{
    close();
}

bool AudioPlayer::isEnabled() const
{
    return m_enabled.load(std::memory_order_acquire);
}

qreal AudioPlayer::volume() const
{
    return m_volume;
}

void AudioPlayer::setVolume(qreal volume)
{
    m_volume = qBound<qreal>(0.0, volume, 1.0);
    if (m_audioSink) {
        m_audioSink->setVolume(m_volume);
    }
}

void AudioPlayer::setEnabled(bool enabled)
{
    if (enabled == m_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (enabled) {
        startSink();
        m_enabled.store(true, std::memory_order_release);
    } else {
        m_enabled.store(false, std::memory_order_release);
        stopSink();
    }
}

void AudioPlayer::close()
{
    m_enabled.store(false, std::memory_order_release);
    stopSink();
    QMutexLocker locker(&m_decodeMutex);
    closeDecoderLocked();
}

void AudioPlayer::startSink()
{
    if (m_audioSink) {
        return;
    }
    const QAudioDevice outDevice = QMediaDevices::defaultAudioOutput();
    if (outDevice.isNull()) {
        qWarning() << "[AudioPlayer] No default audio output device available";
        return;
    }

    QAudioFormat format;
    format.setSampleRate(48000);
    format.setChannelCount(2);
    format.setSampleFormat(QAudioFormat::Int16);
    if (!outDevice.isFormatSupported(format)) {
        format.setSampleRate(44100);
        if (!outDevice.isFormatSupported(format)) {
            format = outDevice.preferredFormat();
            if (format.sampleFormat() != QAudioFormat::Int16 && format.sampleFormat() != QAudioFormat::Float) {
                format.setSampleFormat(QAudioFormat::Int16);
            }
        }
    }

    const int sampleRate = qMax(8000, format.sampleRate());
    const int channels = qBound(1, format.channelCount(), 2);
    const AVSampleFormat outFmt = (format.sampleFormat() == QAudioFormat::Float)
                                      ? AV_SAMPLE_FMT_FLT
                                      : AV_SAMPLE_FMT_S16;
    const int bytesPerSample = (outFmt == AV_SAMPLE_FMT_FLT) ? 4 : 2;

    {
        QMutexLocker locker(&m_decodeMutex);
        if (m_outSampleRate != sampleRate || m_outChannels != channels || m_outSampleFmt != outFmt) {
            m_outSampleRate = sampleRate;
            m_outChannels = channels;
            m_outSampleFmt = outFmt;
            m_outBytesPerSample = bytesPerSample;
            if (m_swrCtx) {
                swr_free(&m_swrCtx);
            }
        }
    }

    m_ringDevice->configure(sampleRate, channels, bytesPerSample);

    m_audioSink = new QAudioSink(outDevice, format, this);
    // ~40ms hardware buffer for low-latency playback.
    const int hwBuffer = (sampleRate * channels * bytesPerSample) / 25;
    m_audioSink->setBufferSize(qMax(4096, hwBuffer));
    m_audioSink->setVolume(m_volume);
    m_audioSink->start(m_ringDevice);
}

void AudioPlayer::stopSink()
{
    if (m_audioSink) {
        m_audioSink->stop();
        delete m_audioSink;
        m_audioSink = nullptr;
    }
    if (m_ringDevice) {
        m_ringDevice->clear();
    }
}

void AudioPlayer::closeDecoderLocked()
{
    if (m_swrCtx) {
        swr_free(&m_swrCtx);
    }
    if (m_frame) {
        av_frame_free(&m_frame);
    }
    if (m_codecCtx) {
        avcodec_free_context(&m_codecCtx);
    }
    m_inSampleRate = 0;
    m_inChannels = 0;
    m_inSampleFmt = AV_SAMPLE_FMT_NONE;
}

bool AudioPlayer::ensureDecoderLocked()
{
    if (m_codecCtx) {
        return true;
    }
    if (m_codec == AV_CODEC_ID_NONE) {
        return false;
    }
    const AVCodec *codec = avcodec_find_decoder(m_codec);
    if (!codec) {
        qWarning() << "[AudioPlayer] Audio decoder not found for codec" << m_codec;
        return false;
    }
    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) {
        return false;
    }
    if (!m_configData.isEmpty()) {
        m_codecCtx->extradata = static_cast<uint8_t *>(
            av_mallocz(static_cast<size_t>(m_configData.size()) + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!m_codecCtx->extradata) {
            closeDecoderLocked();
            return false;
        }
        std::memcpy(m_codecCtx->extradata, m_configData.constData(), static_cast<size_t>(m_configData.size()));
        m_codecCtx->extradata_size = m_configData.size();
    }
    if (avcodec_open2(m_codecCtx, codec, nullptr) < 0) {
        qWarning() << "[AudioPlayer] Failed to open audio decoder";
        closeDecoderLocked();
        return false;
    }
    m_frame = av_frame_alloc();
    if (!m_frame) {
        closeDecoderLocked();
        return false;
    }
    return true;
}

bool AudioPlayer::ensureResamplerLocked(const AVFrame *frame)
{
    const int inRate = frame->sample_rate > 0 ? frame->sample_rate : 48000;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const int inChannels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : 2;
#else
    const int inChannels = frame->channels > 0 ? frame->channels : 2;
#endif
    const AVSampleFormat inFmt = static_cast<AVSampleFormat>(frame->format);

    if (m_swrCtx && m_inSampleRate == inRate && m_inChannels == inChannels && m_inSampleFmt == inFmt) {
        return true;
    }

    if (m_swrCtx) {
        swr_free(&m_swrCtx);
    }

#if LIBAVCODEC_VERSION_MAJOR >= 61
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, m_outChannels);
    AVChannelLayout inLayout;
    if (frame->ch_layout.nb_channels > 0) {
        av_channel_layout_copy(&inLayout, &frame->ch_layout);
    } else {
        av_channel_layout_default(&inLayout, inChannels);
    }
    const int ret = swr_alloc_set_opts2(&m_swrCtx,
                                        &outLayout,
                                        m_outSampleFmt,
                                        m_outSampleRate,
                                        &inLayout,
                                        inFmt,
                                        inRate,
                                        0,
                                        nullptr);
    av_channel_layout_uninit(&outLayout);
    av_channel_layout_uninit(&inLayout);
    if (ret < 0 || !m_swrCtx || swr_init(m_swrCtx) < 0) {
        if (m_swrCtx) {
            swr_free(&m_swrCtx);
        }
        return false;
    }
#else
    const int64_t outLayout = av_get_default_channel_layout(m_outChannels);
    const int64_t inLayout = frame->channel_layout ? static_cast<int64_t>(frame->channel_layout)
                                                   : av_get_default_channel_layout(inChannels);
    m_swrCtx = swr_alloc_set_opts(nullptr,
                                  outLayout,
                                  m_outSampleFmt,
                                  m_outSampleRate,
                                  inLayout,
                                  inFmt,
                                  inRate,
                                  0,
                                  nullptr);
    if (!m_swrCtx || swr_init(m_swrCtx) < 0) {
        if (m_swrCtx) {
            swr_free(&m_swrCtx);
        }
        return false;
    }
#endif

    m_inSampleRate = inRate;
    m_inChannels = inChannels;
    m_inSampleFmt = inFmt;
    return true;
}

void AudioPlayer::pushPacket(const AVPacket *packet, bool config, AVCodecID codec)
{
    if (!packet || !packet->data || packet->size <= 0) {
        return;
    }

    QMutexLocker locker(&m_decodeMutex);
    if (codec != m_codec) {
        m_codec = codec;
        m_configData.clear();
        closeDecoderLocked();
    }
    if (config) {
        m_configData = QByteArray(reinterpret_cast<const char *>(packet->data), packet->size);
        closeDecoderLocked();
        return;
    }
    if (!m_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!ensureDecoderLocked()) {
        return;
    }

    if (avcodec_send_packet(m_codecCtx, packet) < 0) {
        return;
    }
    while (avcodec_receive_frame(m_codecCtx, m_frame) == 0) {
        if (!ensureResamplerLocked(m_frame)) {
            av_frame_unref(m_frame);
            continue;
        }
        const int maxOutSamples = swr_get_out_samples(m_swrCtx, m_frame->nb_samples);
        if (maxOutSamples <= 0) {
            av_frame_unref(m_frame);
            continue;
        }
        QByteArray pcm(maxOutSamples * m_outChannels * m_outBytesPerSample, Qt::Uninitialized);
        uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(pcm.data())};
        const int converted = swr_convert(m_swrCtx,
                                          outPlanes,
                                          maxOutSamples,
                                          const_cast<const uint8_t **>(m_frame->extended_data),
                                          m_frame->nb_samples);
        if (converted > 0) {
            m_ringDevice->push(pcm.constData(), converted * m_outChannels * m_outBytesPerSample);
        }
        av_frame_unref(m_frame);
    }
}
