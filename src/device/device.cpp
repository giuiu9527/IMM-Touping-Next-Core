#include <QDir>
#include <QMessageBox>
#include <QTimer>

#include "controller.h"
#include "devicemsg.h"
#include "decoder.h"
#ifdef Q_OS_MACOS
#include "vtdecoder.h"
#endif
#include "device.h"
#include "filehandler.h"
#include "recorder.h"
#include "server.h"
#include "demuxer.h"
#include "audiodemuxer.h"
#include "audioplayer.h"

namespace qsc {

Device::Device(DeviceParams params, QObject *parent) : IDevice(parent), m_params(params)
{
    if (isCameraMode()) {
        // Camera capture has no Android display target. Normalize every
        // display-only option here so all callers (UI, group control, or
        // future APIs) receive the same safety boundary.
        m_params.closeScreen = false;
        m_params.stayAwake = false;
        m_params.crop.clear();
        m_params.displayId = 0;
        m_params.newDisplay.clear();
        m_params.flexDisplay = false;
        m_params.vdDestroyContent = true;
        m_params.vdSystemDecorations = true;
        m_params.displayImePolicy.clear();
        m_params.keepActive = false;
        m_params.startApp.clear();
        m_params.gameScript.clear();
    }

    if (!params.display && !m_params.recordFile) {
        qCritical("not display must be recorded");
        return;
    }

    if (params.display) {
        // 根据 decodeMode 工厂创建解码器
        bool useVT = false;
#ifdef Q_OS_MACOS
        useVT = (m_params.decodeMode == MODE_VT_METAL && VTDecoder::isAvailable());
#endif
        if (useVT) {
#ifdef Q_OS_MACOS
            auto* vt = new VTDecoder(this);
            vt->onFrame = [this](void* cvPixelBuffer, int width, int height) {
                for (const auto& item : m_deviceObservers) {
                    item->onFrameMetal(cvPixelBuffer, width, height);
                }
            };
            m_decoder = vt;
#endif
        } else {
            m_decoder = new Decoder([this](int width, int height, uint8_t* dataY, uint8_t* dataU, uint8_t* dataV, int linesizeY, int linesizeU, int linesizeV) {
                for (const auto& item : m_deviceObservers) {
                    item->onFrame(width, height, dataY, dataU, dataV, linesizeY, linesizeU, linesizeV);
                }
            }, this);
        }
        if (m_decoder) {
            m_decoder->setRenderExpiredFrames(m_params.renderExpiredFrames);
        }

        m_fileHandler = new FileHandler(this);
        m_controller = new Controller([this](const QByteArray& buffer) -> qint64 {
            if (!m_server || !m_server->getControlSocket()) {
                return 0;
            }

            return m_server->getControlSocket()->write(buffer.data(), buffer.length());
        }, m_params.gameScript, this);
        m_controller->setCameraMode(isCameraMode());
    }

    m_stream = new Demuxer(this);
    m_audioStream = new AudioDemuxer(this);
    m_audioPlayer = new AudioPlayer(this);

    m_server = new Server(this);
    if (m_params.recordFile && !m_params.recordPath.trimmed().isEmpty()) {
        QString absFilePath = m_params.recordFilePath;
        QString fileDir(m_params.recordPath);
        if (absFilePath.isEmpty() && !fileDir.isEmpty()) {
            QDateTime dateTime = QDateTime::currentDateTime();
            QString fileName = dateTime.toString("_yyyyMMdd_hhmmss_zzz");
            fileName = m_params.serial + fileName;
            fileName.replace(":", "_");
            fileName.replace(".", "_");
            fileName += ("." + m_params.recordFileFormat);
            QDir dir(fileDir);
            if (!dir.exists()) {
                if (!dir.mkpath(fileDir)) {
                    qCritical() << QString("Failed to create the save folder: %1").arg(fileDir);
                }
            }
            absFilePath = dir.absoluteFilePath(fileName);
        }
        m_recorder = new Recorder(absFilePath, this);
        m_recorder->setFormat(m_params.recordFileFormat.compare("mkv", Qt::CaseInsensitive) == 0
                                  ? Recorder::RECORDER_FORMAT_MKV
                                  : Recorder::RECORDER_FORMAT_MP4);
    }
    initSignals();
}

Device::~Device()
{
    Device::disconnectDevice();
    QMutexLocker locker(&m_recorderMutex);
    if (m_lastConfigPacket) {
        av_packet_free(&m_lastConfigPacket);
    }
    if (m_lastAudioConfigPacket) {
        av_packet_free(&m_lastAudioConfigPacket);
    }
}

void Device::setUserData(void *data)
{
    m_userData = data;
}

void *Device::getUserData()
{
    return m_userData;
}

void Device::registerDeviceObserver(DeviceObserver *observer)
{
    m_deviceObservers.insert(observer);
}

void Device::deRegisterDeviceObserver(DeviceObserver *observer)
{
    m_deviceObservers.erase(observer);
}

const QString &Device::getSerial()
{
    return m_params.serial;
}

bool Device::isCameraMode() const
{
    return m_params.videoSource == VIDEO_SOURCE_CAMERA;
}

bool Device::isFlexDisplay() const
{
    return m_params.flexDisplay;
}

void Device::updateScript(QString script)
{
    if (isCameraMode()) {
        return;
    }
    if (m_controller) {
        m_controller->updateScript(script);
    }
}

void Device::screenshot()
{
    screenshot(QString());
}

void Device::screenshot(const QString &saveDir)
{
    screenshot(saveDir, 0, 0);
}

void Device::screenshot(const QString &saveDir, int cropTop, int cropBottom)
{
    if (!m_decoder) {
        return;
    }

    // screenshot
    m_decoder->peekFrame([this, saveDir, cropTop, cropBottom](int width, int height, uint8_t* dataRGB32) {
       saveFrame(width, height, dataRGB32, saveDir, cropTop, cropBottom);
    });
}

void Device::showTouch(bool show)
{
    if (isCameraMode()) {
        return;
    }
    AdbProcess *adb = new qsc::AdbProcess();
    if (!adb) {
        return;
    }
    connect(adb, &qsc::AdbProcess::adbProcessResult, this, [this](qsc::AdbProcess::ADB_EXEC_RESULT processResult) {
        if (AdbProcess::AER_SUCCESS_START != processResult) {
            sender()->deleteLater();
        }
    });
    adb->setShowTouchesEnabled(getSerial(), show);

    qInfo() << getSerial() << " show touch " << (show ? "enable" : "disable");
}

void Device::setCameraTorch(bool on)
{
    if (!isCameraMode() || !m_controller) {
        return;
    }
    m_controller->setCameraTorch(on);
}

void Device::cameraZoomIn()
{
    if (!isCameraMode() || !m_controller) {
        return;
    }
    m_controller->cameraZoomIn();
}

void Device::cameraZoomOut()
{
    if (!isCameraMode() || !m_controller) {
        return;
    }
    m_controller->cameraZoomOut();
}

bool Device::isReversePort(quint16 port)
{
    // DeviceManage allocates all ports before the asynchronous server startup
    // begins.  Checking Server::isReverse() here races that startup and lets
    // several newly-created devices all claim the same port.
    return m_params.useReverse && port == m_params.localPort;
}

void Device::initSignals()
{
    if (m_audioStream) {
        // AudioDemuxer lives in its own thread.  Use a direct callback so the
        // packet remains valid until it has been copied into the recorder.
        connect(m_audioStream, &AudioDemuxer::getAudioPacket, this, [this](AVPacket *packet, bool config, AVCodecID codec) {
            {
                QMutexLocker locker(&m_recorderMutex);
                m_audioCodec = codec;
                if (config) {
                    m_lastAudioFrame.invalidate();
                    if (m_lastAudioConfigPacket) {
                        av_packet_free(&m_lastAudioConfigPacket);
                    }
                    m_lastAudioConfigPacket = av_packet_clone(packet);
                } else if (packet->size > 0 && m_lastAudioConfigPacket) {
                    m_lastAudioFrame.start();
                }
                if (m_recorder && !m_recorder->pushAudio(packet)) {
                    qCritical("Could not send audio packet to recorder");
                }
            }
            if (m_audioPlayer) {
                m_audioPlayer->pushPacket(packet, config, codec);
            }
        }, Qt::DirectConnection);
        connect(m_audioStream, &AudioDemuxer::onStreamStop, this, [this]() {
            QMutexLocker locker(&m_recorderMutex);
            m_lastAudioFrame.invalidate();
        }, Qt::DirectConnection);
    }

    if (m_controller) {
        connect(m_controller, &Controller::grabCursor, this, [this](bool grab){
            for (const auto& item : m_deviceObservers) {
                item->grabCursor(grab);
            }
        });
    }
    if (m_fileHandler) {
        connect(m_fileHandler, &FileHandler::fileHandlerResult, this, [this](FileHandler::FILE_HANDLER_RESULT processResult, bool isApk) {
            QString tipsType = "";
            if (isApk) {
                tipsType = "install apk";
            } else {
                tipsType = "file transfer";
            }
            QString tips;
            if (FileHandler::FAR_IS_RUNNING == processResult) {
                tips = QString("wait current %1 to complete").arg(tipsType);
            }
            if (FileHandler::FAR_SUCCESS_EXEC == processResult) {
                tips = QString("%1 complete, save in %2").arg(tipsType).arg(m_params.pushFilePath);
            }
            if (FileHandler::FAR_ERROR_EXEC == processResult) {
                tips = QString("%1 failed").arg(tipsType);
            }
            qInfo() << tips;
        });
        connect(m_fileHandler, &FileHandler::mediaScanRequested, this, [this](const QString &directory) {
            if (m_controller && !isCameraMode()) {
                m_controller->scanFile(directory);
            }
        });
    }

    if (m_server) {
        connect(m_server, &Server::serverStarted, this, [this](bool success, const QString &deviceName, const QSize &size) {
            m_serverStartSuccess = success;
            emit deviceConnected(success, m_params.serial, deviceName, size);
            if (success) {
                m_recordFrameSize = size;
                double diff = m_startTimeCount.elapsed() / 1000.0;
                qInfo() << QString("server start finish in %1s").arg(diff).toStdString().c_str();

                // init recorder
                if (m_recorder) {
                    m_recorder->setFrameSize(size);
                    if (!m_recorder->open()) {
                        qCritical("Could not open recorder");
                    }

                    if (!m_recorder->startRecorder()) {
                        qCritical("Could not start recorder");
                    }
                }

                // init decoder
                if (m_decoder) {
                    m_decoder->open();
                }

                // init stream
                m_stream->installVideoSocket(m_server->removeVideoSocket());
                m_stream->setFrameSize(size);
                m_stream->startDecode();
                m_audioStream->installAudioSocket(m_server->removeAudioSocket());
                m_audioStream->startDecode();

                // recv device msg
                connect(m_server->getControlSocket(), &QTcpSocket::readyRead, this, [this](){
                    if (!m_controller) {
                        return;
                    }

                    auto controlSocket = m_server->getControlSocket();
                    while (controlSocket->bytesAvailable()) {
                        QByteArray byteArray = controlSocket->peek(controlSocket->bytesAvailable());
                        DeviceMsg deviceMsg;
                        qint32 consume = deviceMsg.deserialize(byteArray);
                        if (consume == 0) {
                            // Incomplete device message: wait for the next readyRead.
                            break;
                        }
                        if (consume < 0) {
                            qCritical("Unsupported device message; closing control socket");
                            controlSocket->disconnectFromHost();
                            break;
                        }
                        controlSocket->read(consume);
                        m_controller->recvDeviceMsg(&deviceMsg);
                    }
                });

                // 显示界面时才自动息屏（m_params.display）
                if (m_params.videoSource == VIDEO_SOURCE_DISPLAY && m_params.closeScreen && m_params.display && m_controller) {
                    m_controller->setDisplayPower(false);
                }
                // Starting an Android app is only meaningful for display capture.
                // Some bundled server builds do not accept control message type 16
                // while a camera stream is active, which terminates the session.
                if (m_params.videoSource == VIDEO_SOURCE_DISPLAY && !m_params.startApp.isEmpty() && m_controller) {
                    m_controller->startApp(m_params.startApp);
                }
            } else {
                m_server->stop();
            }
        });
        connect(m_server, &Server::serverStoped, this, [this]() {
            disconnectDevice();
            qDebug() << "server process stop";
        });
    }

    if (m_stream) {
        if (m_decoder) {
            // Flush on the demuxer thread, in stream order with getFrame().
            // A queued flush can race avcodec_send_packet() for the next session.
            connect(m_stream, &Demuxer::sessionChanged, m_decoder,
                    &IDecoder::onVideoSessionChanged, Qt::DirectConnection);
        }
        connect(m_stream, &Demuxer::sessionChanged, this, [this](const QSize &size, bool clientResized) {
            qInfo() << "Video session changed to" << size << "client resized:" << clientResized;
            for (const auto& item : m_deviceObservers) {
                item->onVideoSessionChanged(size, clientResized);
            }
            // Match scrcpy: Recorder keeps the initial session dimensions for
            // its single H.264 stream and does not restart on later sessions.
        }, Qt::QueuedConnection);
        connect(m_stream, &Demuxer::onStreamStop, this, [this]() {
            disconnectDevice();
            qDebug() << "stream thread stop";
        });
        connect(m_stream, &Demuxer::getFrame, this, [this](AVPacket *packet) {
            if (m_decoder && !m_decoder->push(packet)) {
                qCritical("Could not send packet to decoder");
            }

            QMutexLocker locker(&m_recorderMutex);
            if (m_recorder && !m_recorder->push(packet)) {
                qCritical("Could not send packet to recorder");
            }
        }, Qt::DirectConnection);
        connect(m_stream, &Demuxer::getConfigFrame, this, [this](AVPacket *packet) {
            QMutexLocker locker(&m_recorderMutex);
            if (m_lastConfigPacket) av_packet_free(&m_lastConfigPacket);
            m_lastConfigPacket = av_packet_clone(packet);
            if (m_recorder && !m_recorder->push(packet)) {
                qCritical("Could not send config packet to recorder");
            }
        }, Qt::DirectConnection);
    }

    if (m_decoder) {
        connect(m_decoder, &IDecoder::updateFPS, this, [this](quint32 fps) {
            for (const auto& item : m_deviceObservers) {
                item->updateFPS(fps);
            }
        });
    }
}

bool Device::connectDevice()
{
    if (!m_server || m_serverStartSuccess) {
        return false;
    }

    if (!m_params.newDisplay.isEmpty() && m_params.displayId > 0) {
        qCritical("new_display and display_id are mutually exclusive");
        return false;
    }
    if (m_params.flexDisplay
        && (m_params.videoSource != VIDEO_SOURCE_DISPLAY || !m_params.display
            || m_params.newDisplay.isEmpty() || !m_params.crop.isEmpty())) {
        qCritical("flex_display requires display video, control, new_display, and no crop");
        return false;
    }

    // fix: macos cant recv finished signel, timer is ok
    QTimer::singleShot(0, this, [this]() {
        m_startTimeCount.start();
        // max size support 480p 720p 1080p 设备原生分辨率
        // support wireless connect, example:
        //m_server->start("192.168.0.174:5555", 27183, m_maxSize, m_bitRate, "");
        // only one devices, serial can be null
        // mark: crop input format: "width:height:x:y" or "" for no crop, for example: "100:200:0:0"
        Server::ServerParams params;
        params.serverLocalPath = m_params.serverLocalPath;
        params.serverRemotePath = m_params.serverRemotePath;
        params.serial = m_params.serial;
        params.localPort = m_params.localPort;
        // scrcpy permits max_size together with flex_display. In that case,
        // the server constrains each requested virtual-display resize to the
        // encoder cap.
        params.maxSize = m_params.maxSize;
        params.bitRate = m_params.bitRate;
        params.maxFps = m_params.maxFps;
        params.videoSource = m_params.videoSource;
        params.cameraFacing = m_params.cameraFacing;
        params.cameraId = m_params.cameraId;
        params.useReverse = m_params.useReverse;
        params.captureOrientationLock = m_params.captureOrientationLock;
        params.captureOrientation = m_params.captureOrientation;
        params.stayAwake = m_params.videoSource == VIDEO_SOURCE_CAMERA ? false : m_params.stayAwake;
        params.serverVersion = m_params.serverVersion;
        params.logLevel = m_params.logLevel;
        params.codecOptions = m_params.codecOptions;
        params.codecName = m_params.codecName;
        params.audio = m_params.recordAudio;
        params.audioCodec = m_params.recordAudioCodec.trimmed().toLower();
        if (params.audioCodec != "aac") {
            params.audioCodec = "aac";
        }
        params.audioSource = m_params.recordAudioSource.trimmed().toLower();
        if (params.audioSource != "output" && params.audioSource != "playback") {
            params.audioSource = "output";
        }
        params.scid = m_params.scid;

        params.crop = m_params.crop;
        params.displayId = m_params.displayId;
        params.newDisplay = m_params.newDisplay;
        params.flexDisplay = m_params.flexDisplay;
        params.vdDestroyContent = m_params.vdDestroyContent;
        params.vdSystemDecorations = m_params.vdSystemDecorations;
        params.displayImePolicy = m_params.displayImePolicy;
        params.keepActive = m_params.keepActive;
        params.control = true;
        m_server->start(params);
    });

    return true;
}

void Device::disconnectDevice()
{
    if (!m_server) {
        return;
    }
    m_server->stop();
    m_server = Q_NULLPTR;

    if (m_stream) {
        m_stream->stopDecode();
    }
    if (m_audioStream) {
        m_audioStream->stopDecode();
    }
    if (m_audioPlayer) {
        m_audioPlayer->close();
    }

    // server must stop before decoder, because decoder block main thread
    if (m_decoder) {
        m_decoder->close();
    }

    QMutexLocker locker(&m_recorderMutex);
    if (m_recorder) {
        if (m_recorder->isRunning()) {
            m_recorder->stopRecorder();
            m_recorder->wait();
        }
        m_recorder->close();
    }

    if (m_serverStartSuccess) {
        emit deviceDisconnected(m_params.serial);
    }
    m_serverStartSuccess = false;
}

bool Device::startRecording(const QString &fileName, const QString &format)
{
    return startRecording(fileName, format, m_params.recordAudio);
}

bool Device::startRecording(const QString &fileName, const QString &format, bool withAudio)
{
    QMutexLocker locker(&m_recorderMutex);
    if (fileName.isEmpty() || m_recorder || m_recordFrameSize.isEmpty() || !m_lastConfigPacket) return false;
    if (withAudio && !audioReadyLocked()) return false;
    auto *recorder = new Recorder(fileName, this);
    recorder->setFrameSize(m_recordFrameSize);
    if (withAudio) {
        recorder->setAudio(m_audioCodec, m_lastAudioConfigPacket);
    }
    recorder->setFormat(format.toLower() == "mkv" ? Recorder::RECORDER_FORMAT_MKV : Recorder::RECORDER_FORMAT_MP4);
    if (!recorder->open() || !recorder->push(m_lastConfigPacket) || !recorder->startRecorder()) {
        recorder->close();
        recorder->deleteLater();
        return false;
    }
    m_lastRecordingHadAudio = false;
    m_recorder = recorder;
    return true;
}

void Device::stopRecording()
{
    QMutexLocker locker(&m_recorderMutex);
    if (!m_recorder) return;
    if (m_recorder->isRunning()) { m_recorder->stopRecorder(); m_recorder->wait(); }
    m_recorder->close();
    m_lastRecordingHadAudio = m_recorder->hasWrittenAudio();
    m_recorder->deleteLater();
    m_recorder = Q_NULLPTR;
}

void Device::postGoBack()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postGoBack();

    for (const auto& item : m_deviceObservers) {
        item->postGoBack();
    }
}

void Device::postGoHome()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postGoHome();

    for (const auto& item : m_deviceObservers) {
        item->postGoHome();
    }
}

void Device::postGoMenu()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postGoMenu();

    for (const auto& item : m_deviceObservers) {
        item->postGoMenu();
    }
}

void Device::postAppSwitch()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postAppSwitch();

    for (const auto& item : m_deviceObservers) {
        item->postAppSwitch();
    }
}

void Device::postPower()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postPower();

    for (const auto& item : m_deviceObservers) {
        item->postPower();
    }
}

void Device::postVolumeUp()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postVolumeUp();

    for (const auto& item : m_deviceObservers) {
        item->postVolumeUp();
    }
}

void Device::postVolumeDown()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postVolumeDown();

    for (const auto& item : m_deviceObservers) {
        item->postVolumeDown();
    }
}

void Device::postCopy()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->copy();

    for (const auto& item : m_deviceObservers) {
        item->postCopy();
    }
}

void Device::postCut()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->cut();

    for (const auto& item : m_deviceObservers) {
        item->postCut();
    }
}

void Device::setDisplayPower(bool on)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->setDisplayPower(on);

    for (const auto& item : m_deviceObservers) {
        item->setDisplayPower(on);
    }
}

void Device::expandNotificationPanel()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->expandNotificationPanel();

    for (const auto& item : m_deviceObservers) {
        item->expandNotificationPanel();
    }
}

void Device::expandSettingsPanel()
{
    if (isCameraMode() || !m_controller) {
        return;
    }
    m_controller->expandSettingsPanel();
    for (const auto& item : m_deviceObservers) {
        item->expandSettingsPanel();
    }
}

void Device::collapsePanel()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->collapsePanel();

    for (const auto& item : m_deviceObservers) {
        item->collapsePanel();
    }
}

void Device::rotateDevice()
{
    if (isCameraMode() || !m_controller) {
        return;
    }
    m_controller->rotateDevice();
    for (const auto& item : m_deviceObservers) {
        item->rotateDevice();
    }
}

void Device::startApp(const QString &name)
{
    if (isCameraMode() || !m_controller || name.isEmpty()) {
        return;
    }
    m_controller->startApp(name);
    for (const auto& item : m_deviceObservers) {
        item->startApp(name);
    }
}

void Device::resizeDisplay(const QSize &size)
{
    if (isCameraMode() || !m_controller || !m_params.flexDisplay) {
        return;
    }
    // Resize is intentionally not broadcast to group observers. Each virtual
    // display keeps its own dimensions while group input remains normalized.
    m_controller->resizeDisplay(size);
}

void Device::postBackOrScreenOn(bool down)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postBackOrScreenOn(down);

    for (const auto& item : m_deviceObservers) {
        item->postBackOrScreenOn(down);
    }
}

void Device::postTextInput(QString &text)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->postTextInput(text);

    for (const auto& item : m_deviceObservers) {
        item->postTextInput(text);
    }
}

void Device::requestDeviceClipboard()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->requestDeviceClipboard();

    for (const auto& item : m_deviceObservers) {
        item->requestDeviceClipboard();
    }
}

void Device::setDeviceClipboard(bool pause)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->setDeviceClipboard(pause);

    for (const auto& item : m_deviceObservers) {
        item->setDeviceClipboard(pause);
    }
}

void Device::setDeviceClipboardText(const QString &text, bool paste)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->setDeviceClipboardText(text, paste);

    for (const auto& item : m_deviceObservers) {
        item->setDeviceClipboardText(text, paste);
    }
}

void Device::clipboardPaste()
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->clipboardPaste();

    for (const auto& item : m_deviceObservers) {
        item->clipboardPaste();
    }
}

void Device::pushFileRequest(const QString &file, const QString &devicePath)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_fileHandler) {
        return;
    }
    m_fileHandler->onPushFileRequest(getSerial(), file, devicePath);

    for (const auto& item : m_deviceObservers) {
        item->pushFileRequest(file, devicePath);
    }
}

void Device::installApkRequest(const QString &apkFile)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_fileHandler) {
        return;
    }
    m_fileHandler->onInstallApkRequest(getSerial(), apkFile);

    for (const auto& item : m_deviceObservers) {
        item->installApkRequest(apkFile);
    }
}

void Device::mouseEvent(const QMouseEvent *from, const QSize &frameSize, const QSize &showSize)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->mouseEvent(from, frameSize, showSize);

    for (const auto& item : m_deviceObservers) {
        item->mouseEvent(from, frameSize, showSize);
    }
}

void Device::wheelEvent(const QWheelEvent *from, const QSize &frameSize, const QSize &showSize)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->wheelEvent(from, frameSize, showSize);

    for (const auto& item : m_deviceObservers) {
        item->wheelEvent(from, frameSize, showSize);
    }
}

void Device::keyEvent(const QKeyEvent *from, const QSize &frameSize, const QSize &showSize)
{
    if (isCameraMode()) {
        return;
    }
    if (!m_controller) {
        return;
    }
    m_controller->keyEvent(from, frameSize, showSize);

    for (const auto& item : m_deviceObservers) {
        item->keyEvent(from, frameSize, showSize);
    }
}

bool Device::isCurrentCustomKeymap()
{
    if (isCameraMode()) {
        return false;
    }
    if (!m_controller) {
        return false;
    }
    return m_controller->isCurrentCustomKeymap();
}

bool Device::saveFrame(int width, int height, uint8_t* dataRGB32, const QString &saveDir, int cropTop, int cropBottom)
{
    if (!dataRGB32) {
        return false;
    }

    QImage rgbImage(dataRGB32, width, height, QImage::Format_RGB32);
    // Trim the status / navigation bar rows if asked and the numbers are sane.
    cropTop = qMax(0, cropTop); cropBottom = qMax(0, cropBottom);
    if ((cropTop || cropBottom) && cropTop + cropBottom < height) {
        rgbImage = rgbImage.copy(0, cropTop, width, height - cropTop - cropBottom);
    }

    // save
    QString absFilePath;
    QString fileDir(saveDir.isEmpty() ? m_params.recordPath : saveDir);
    if (fileDir.isEmpty()) {
        qWarning() << "please select record save path!!!";
        return false;
    }
    QDateTime dateTime = QDateTime::currentDateTime();
    QString fileName = dateTime.toString("_yyyyMMdd_hhmmss_zzz");
    fileName = m_params.serial + fileName;
    fileName.replace(":", "_");
    fileName.replace(".", "_");
    fileName += ".png";
    QDir dir(fileDir);
    absFilePath = dir.absoluteFilePath(fileName);
    int ret = rgbImage.save(absFilePath, "PNG", 100);
    if (!ret) {
        return false;
    }

    qInfo() << "screenshot save to " << absFilePath;
    return true;
}

void Device::setAudioPlaybackEnabled(bool enabled)
{
    if (m_audioPlayer) {
        m_audioPlayer->setEnabled(enabled);
    }
}

bool Device::isAudioPlaybackEnabled() const
{
    return m_audioPlayer && m_audioPlayer->isEnabled();
}

void Device::setAudioPlaybackVolume(qreal volume)
{
    if (m_audioPlayer) {
        m_audioPlayer->setVolume(volume);
    }
}

bool Device::hasAudioStream() const
{
    return m_params.recordAudio;
}

QString Device::audioSource() const
{
    return m_params.recordAudio ? m_params.recordAudioSource : QString();
}

bool Device::audioReadyLocked() const
{
    // Opening a socket (or receiving only the AAC header) does not mean
    // Android is still sending media. Also detect a stalled TCP connection.
    return m_params.recordAudio && m_audioCodec == AV_CODEC_ID_AAC
           && m_lastAudioConfigPacket && m_lastAudioConfigPacket->size >= 2
           && m_lastAudioFrame.isValid() && m_lastAudioFrame.elapsed() < 5000;
}

bool Device::isAudioStreamReady() const
{
    QMutexLocker locker(&m_recorderMutex);
    return audioReadyLocked();
}

bool Device::hasRecordedAudio() const
{
    QMutexLocker locker(&m_recorderMutex);
    return m_recorder ? m_recorder->hasWrittenAudio() : m_lastRecordingHadAudio;
}

void Device::requestVideoReset()
{
    if (m_controller) {
        m_controller->postControlMsg(new ControlMsg(ControlMsg::CMT_RESET_VIDEO));
    }
}

}
