#ifndef DEVICE_H
#define DEVICE_H

#include <set>
#include <QElapsedTimer>
#include <QMutex>
#include <QPointer>
#include <QTime>

extern "C" {
#include "libavcodec/avcodec.h"
}

#include "../../include/QtScrcpyCore.h"

class QMouseEvent;
class QWheelEvent;
class QKeyEvent;
class Recorder;
class Server;
class VideoBuffer;
class IDecoder;
class FileHandler;
class Demuxer;
class AudioDemuxer;
class AudioPlayer;
class VideoForm;
class Controller;
struct AVFrame;
struct AVPacket;

namespace qsc {

class Device : public IDevice
{
    Q_OBJECT
public:
    explicit Device(DeviceParams params, QObject *parent = nullptr);
    virtual ~Device();

    void setUserData(void* data) override;
    void* getUserData() override;

    void registerDeviceObserver(DeviceObserver* observer) override;
    void deRegisterDeviceObserver(DeviceObserver* observer) override;

    bool connectDevice() override;
    void disconnectDevice() override;

    // key map
    void mouseEvent(const QMouseEvent *from, const QSize &frameSize, const QSize &showSize) override;
    void wheelEvent(const QWheelEvent *from, const QSize &frameSize, const QSize &showSize) override;
    void keyEvent(const QKeyEvent *from, const QSize &frameSize, const QSize &showSize) override;

    void postGoBack() override;
    void postGoHome() override;
    void postGoMenu() override;
    void postAppSwitch() override;
    void postPower() override;
    void postVolumeUp() override;
    void postVolumeDown() override;
    void postCopy() override;
    void postCut() override;
    void setDisplayPower(bool on) override;
    void expandNotificationPanel() override;
    void expandSettingsPanel() override;
    void collapsePanel() override;
    void rotateDevice() override;
    void startApp(const QString &name) override;
    void resizeDisplay(const QSize &size) override;
    void postBackOrScreenOn(bool down) override;
    void postTextInput(QString &text) override;
    void requestDeviceClipboard() override;
    void setDeviceClipboard(bool pause = true) override;
    void setDeviceClipboardText(const QString &text, bool paste = true) override;
    void clipboardPaste() override;
    void pushFileRequest(const QString &file, const QString &devicePath = "") override;
    void installApkRequest(const QString &apkFile) override;
    bool startRecording(const QString &fileName, const QString &format = "mp4") override;
    bool startRecording(const QString &fileName, const QString &format, bool withAudio) override;
    void stopRecording() override;
    void setAudioPlaybackEnabled(bool enabled) override;
    bool isAudioPlaybackEnabled() const override;
    void setAudioPlaybackVolume(qreal volume) override;
    bool hasAudioStream() const override;
    QString audioSource() const override;
    bool isAudioStreamReady() const override;
    bool hasRecordedAudio() const override;

    void screenshot() override;
    void screenshot(const QString &saveDir) override;
    void screenshot(const QString &saveDir, int cropTop, int cropBottom) override;
    void requestVideoReset() override;
    void showTouch(bool show) override;
    void setCameraTorch(bool on) override;
    void cameraZoomIn() override;
    void cameraZoomOut() override;

    bool isReversePort(quint16 port) override;
    const QString &getSerial() override;
    bool isCameraMode() const override;
    bool isFlexDisplay() const override;

    void updateScript(QString script) override;
    bool isCurrentCustomKeymap() override;

private:
    void initSignals();
    bool audioReadyLocked() const;
    bool saveFrame(int width, int height, uint8_t* dataRGB32, const QString &saveDir = QString(), int cropTop = 0, int cropBottom = 0);

private:
    // server relevant
    QPointer<Server> m_server;
    bool m_serverStartSuccess = false;
    QPointer<IDecoder> m_decoder;
    QPointer<Controller> m_controller;
    QPointer<FileHandler> m_fileHandler;
    QPointer<Demuxer> m_stream;
    QPointer<AudioDemuxer> m_audioStream;
    QPointer<AudioPlayer> m_audioPlayer;
    QPointer<Recorder> m_recorder;
    // getFrame/getConfigFrame run in the demuxer thread, while the IMM UI/API
    // starts and stops a recorder in the GUI thread.  Keep the hand-off
    // serialized so a packet cannot be queued after stopRecorder().
    mutable QMutex m_recorderMutex;
    QElapsedTimer m_lastAudioFrame;
    bool m_lastRecordingHadAudio = false;
    AVPacket* m_lastConfigPacket = Q_NULLPTR;
    AVPacket* m_lastAudioConfigPacket = Q_NULLPTR;
    AVCodecID m_audioCodec = AV_CODEC_ID_NONE;
    QSize m_recordFrameSize;

    QElapsedTimer m_startTimeCount;
    DeviceParams m_params;
    std::set<DeviceObserver*> m_deviceObservers;
    void* m_userData = nullptr;
};

}

#endif // DEVICE_H
