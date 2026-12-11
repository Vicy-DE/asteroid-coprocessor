// SPDX-FileCopyrightText: 2026 Darrel Griët <dgriet@gmail.com>
// SPDX-License-Identifier: GPL-3.0-only

#include "backend_hoki.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>

namespace SecondDisplay {

namespace {

constexpr std::int16_t FixedBrightness = 128;
constexpr std::int16_t FixedBrightnessDim = 40;
constexpr float AlsAlpha = 80;
constexpr float DimScale = 0.6f;
const QList<std::int16_t> AlsThresholdsLux{25, 50, 100, 200, 400, 500, 800, 1000, 1600, 3000, 5000, 10000};
const QList<std::int16_t> AlsBrightness{39, 70, 79, 101, 118, 130, 138, 151, 170, 180, 192, 209, 224};
constexpr std::uint32_t TimepieceBrightMs = 5000;
constexpr bool TimepieceTiltToBright = true;
// mce reports the display as off about a second before the compositor has
// put the panel into DOZE_SUSPEND, and only then does the HAL hand it over.
// Ask often at first, then every second until giving up.
constexpr int BeginDisplayFastRetryMs = 100;
constexpr int BeginDisplayFastPhaseMs = 2000;
constexpr int BeginDisplaySlowRetryMs = 1000;
constexpr int BeginDisplayTimeoutMs = 15000;
// How long the SoC is kept awake after the offload stops with the screen
// off, so that the compositor takes the always-on display back first.
constexpr int KeepaliveReleaseDelayMs = 2000;
constexpr int FaceLoadAttempts = 3;

const char MceService[] = "com.nokia.mce";
const char MceRequestPath[] = "/com/nokia/mce/request";
const char MceRequestInterface[] = "com.nokia.mce.request";
// mce holds a keepalive for 75 s after req_cpu_keepalive_start, longer
// than the daemon ever waits for the BG, so it is not renewed. mce also
// ends it when the daemon leaves the bus.
const char CpuKeepaliveSession[] = "asteroid-seconddisplayd-aod";

// Lives as long as the runtime directory, that is until the next boot,
// just like the time-only firmware on the BG.
QString timepieceMarkerPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/asteroid-seconddisplay/timepiece";
}

}

HokiBackend::HokiBackend(const QString &faceDirectory, QObject *parent)
    : Backend(parent)
    , m_faceDirectory(faceDirectory)
{
    connect(&m_client, &SidekickClient::connected, this, &HokiBackend::onConnected);
    connect(&m_client, &SidekickClient::disconnected, this, &HokiBackend::onDisconnected);
    m_beginRetry.setSingleShot(true);
    connect(&m_beginRetry, &QTimer::timeout, this, &HokiBackend::beginDisplay);
    m_keepaliveRelease.setSingleShot(true);
    m_keepaliveRelease.setInterval(KeepaliveReleaseDelayMs);
    connect(&m_keepaliveRelease, &QTimer::timeout, this, [this]() { setCpuKeepalive(false); });
    // Lets the stored face, time format and AOD offload setting all arrive
    // before the face is uploaded, once.
    m_faceLoad.setSingleShot(true);
    m_faceLoad.setInterval(0);
    connect(&m_faceLoad, &QTimer::timeout, this, &HokiBackend::loadFaceIfNeeded);

    // A previous daemon may have switched the BG to the time-only firmware.
    // Nothing but a reboot brings the regular firmware back, so leave the BG
    // alone until then.
    QFile marker(timepieceMarkerPath());
    if (marker.open(QIODevice::ReadOnly)) {
        m_timepiece = marker.readAll().startsWith("entered") ? Timepiece::Entered : Timepiece::Prepared;
        qInfo().noquote() << "The BG stays on the time-only firmware until the next boot, as recorded in"
                          << marker.fileName();
    }

    m_client.connectToService();
}

HokiBackend::~HokiBackend()
{
    // Do not leave the panel to the BG when the daemon stops, nobody would
    // take it back. After timepiece mode the offload is already stopped.
    stopOffload();
}

// Nothing is sent to the HAL until a feature needs the BG: AOD offload once
// it is enabled, timepiece mode when it is requested. Until then the BG is
// left exactly as the boot left it.
void HokiBackend::onConnected()
{
    emit capabilitiesChanged();
}

void HokiBackend::onDisconnected()
{
    // The BG keeps the time-only firmware until the next boot, so
    // m_timepiece stays set.
    m_capabilities.reset();
    m_faceLoaded = false;
    m_faceLoadFailures = 0;
    m_displayReclaimed = false;
    m_faceLoad.stop();
    m_beginRetry.stop();
    setOffload(Offload::Idle);
    emit capabilitiesChanged();
}

bool HokiBackend::ensureCapabilities()
{
    if (m_capabilities)
        return true;
    m_capabilities = m_client.getCapabilities();
    if (!m_capabilities)
        return false;
    qInfo().nospace() << "Sidekick capabilities 0x" << Qt::hex << m_capabilities->capabilities << Qt::dec << ", "
                      << m_capabilities->displayWidth << "x" << m_capabilities->displayHeight << ", "
                      << m_capabilities->bytesAvailable << " bytes available";
    return true;
}

void HokiBackend::reclaimDisplay()
{
    // A previous daemon or HAL instance may have left the BG drawing on the
    // panel. Take it back once per connection, before the BG is used again.
    // The time-only firmware is not touched.
    if (m_displayReclaimed || !m_client.isConnected() || m_timepiece != Timepiece::None)
        return;
    m_displayReclaimed = true;
    m_client.endDisplay(Sidekick::DisplayPowerState::Full);
}

unsigned int HokiBackend::capabilities() const
{
    if (!m_client.isConnected())
        return 0;
    unsigned int capabilities = Capability::TimeSync;
    if (QDir(m_faceDirectory).exists("digits.png"))
        capabilities |= Capability::TimepieceMode | Capability::AodOffload;
    return capabilities;
}

bool HokiBackend::synchronizeTime(TimeFormat format)
{
    const bool formatChanged = format != m_format;
    m_format = format;
    if (formatChanged)
        reloadFace();
    // Only the AOD offload and timepiece mode show the time on the BG.
    // Both sync it before they hand the panel over, so there is nothing
    // to do while the AOD offload is off. The time-only firmware is left
    // alone.
    if (!m_offloadEnabled || m_timepiece != Timepiece::None)
        return true;
    return m_client.updateDisplayTime().ok();
}

std::optional<Face> HokiBackend::buildFace()
{
    if (!ensureCapabilities())
        return std::nullopt;
    const int displayWidth = static_cast<int>(m_capabilities->displayWidth);
    const auto description = m_face ? m_face : defaultFaceDescription(m_faceDirectory, displayWidth);
    if (!description)
        return std::nullopt;
    return loadFace(*description, m_format == TimeFormat::TwelveHour);
}

bool HokiBackend::setFace(const FaceDescription &description)
{
    if (!loadFace(description, m_format == TimeFormat::TwelveHour))
        return false;
    m_face = description;
    reloadFace();
    return true;
}

void HokiBackend::clearFace()
{
    if (!m_face)
        return;
    m_face.reset();
    reloadFace();
}

void HokiBackend::reloadFace()
{
    m_faceLoadFailures = 0;
    if (m_faceLoaded) {
        stopOffload();
        m_faceLoaded = false;
    }
    if (m_offloadEnabled)
        m_faceLoad.start();
}

Sidekick::ColorFormat HokiBackend::colorFormat() const
{
    return m_face && m_face->color ? Sidekick::ColorFormat::Rgb565 : Sidekick::ColorFormat::Gray;
}

bool HokiBackend::ensureFaceLoaded()
{
    if (m_faceLoaded)
        return true;
    if (m_timepiece != Timepiece::None)
        return false;
    const auto face = buildFace();
    if (!face)
        return false;
    if (!m_client.reset().ok() || !m_client.setColorFormat(colorFormat()).ok() || !uploadFace(*face))
        return false;
    if (!applyBrightness())
        return false;
    m_faceLoaded = true;
    return true;
}

// Uploading the face takes a series of synchronous HAL calls. Do it while the
// screen is on, when the AOD offload is enabled, the HAL (re)appears or the
// face changes, so that turning the screen off only hands the panel over and
// a wake-up never waits for an upload. With the screen off it is done at the
// next display-on.
void HokiBackend::loadFaceIfNeeded()
{
    if (m_faceLoaded || !m_offloadEnabled || !m_ambientEnabled || m_displayOff || m_timepiece != Timepiece::None
        || !m_client.isConnected() || m_faceLoadFailures >= FaceLoadAttempts)
        return;
    if (ensureFaceLoaded()) {
        m_faceLoadFailures = 0;
        return;
    }
    if (++m_faceLoadFailures < FaceLoadAttempts)
        qWarning() << "Unable to load the AOD face, trying again when the screen turns on";
    else
        qWarning() << "Unable to load the AOD face, the compositor keeps drawing the always-on display";
}

bool HokiBackend::applyBrightness()
{
    if (m_alsEnabled) {
        QList<std::int16_t> dim;
        for (std::int16_t level : AlsBrightness)
            dim.append(static_cast<std::int16_t>(level * DimScale));
        if (!m_client.setBrightness(true, AlsThresholdsLux, AlsThresholdsLux, AlsBrightness, dim).ok())
            return false;
        return m_client.setAlsMode(Sidekick::AlsMode::On, AlsAlpha, AlsAlpha).ok();
    }
    if (!m_client.setBrightness(true, {}, {}, {FixedBrightness}, {FixedBrightnessDim}).ok())
        return false;
    return m_client.setAlsMode(Sidekick::AlsMode::Off, AlsAlpha, AlsAlpha).ok();
}

void HokiBackend::setAmbientLightSensorEnabled(bool enabled)
{
    if (m_alsEnabled == enabled)
        return;
    m_alsEnabled = enabled;
    if (m_faceLoaded)
        applyBrightness();
}

bool HokiBackend::setAodOffloadEnabled(bool enabled)
{
    m_offloadEnabled = enabled;
    if (enabled)
        prepareOffload();
    else
        stopOffload();
    return true;
}

// Takes the panel back from an earlier BG session and uploads the face, but
// only once the offload can be used: with the always-on display off the BG
// is left alone.
void HokiBackend::prepareOffload()
{
    if (!m_offloadEnabled || !m_ambientEnabled)
        return;
    reclaimDisplay();
    m_faceLoadFailures = 0;
    m_faceLoad.start();
    startOffload();
}

void HokiBackend::setAmbientEnabled(bool enabled)
{
    m_ambientEnabled = enabled;
    if (enabled)
        prepareOffload();
    else
        stopOffload();
}

void HokiBackend::displayStateChanged(const QString &state)
{
    m_displayOff = state == QLatin1String("off");
    if (m_displayOff) {
        startOffload();
    } else {
        m_released = false;
        stopOffload();
        loadFaceIfNeeded();
    }
}

bool HokiBackend::aodOffloadActive() const
{
    return m_offload != Offload::Idle;
}

bool HokiBackend::releaseAodOffload()
{
    // The compositor calls this right before it turns the panel on, which
    // mce reports a moment later. Do not take the panel again before that.
    if (m_displayOff)
        m_released = true;
    stopOffload();
    return m_offload == Offload::Idle;
}

bool HokiBackend::offloadWanted() const
{
    return m_offloadEnabled && m_ambientEnabled && m_displayOff && !m_released && m_faceLoaded
        && m_timepiece == Timepiece::None && m_client.isConnected();
}

void HokiBackend::startOffload()
{
    if (m_offload != Offload::Idle || !offloadWanted())
        return;
    // Report the offload as active while waiting for the BG, so that the
    // compositor stops its ambient updates and releases the BG before it
    // turns the panel on. This also holds a CPU keepalive, as nothing else
    // keeps the SoC awake until the BG shows the time.
    setOffload(Offload::Starting);
    m_client.updateDisplayTime();
    m_beginStarted.start();
    beginDisplay();
}

// mce reports the display as off before the compositor has put the panel
// into DOZE_SUSPEND, and the HAL refuses to hand the panel over until then.
// Retry from the event loop, so the daemon keeps answering in between.
void HokiBackend::beginDisplay()
{
    if (m_offload != Offload::Starting)
        return;
    if (!offloadWanted()) {
        stopOffload();
        return;
    }
    const qint64 elapsed = m_beginStarted.elapsed();
    const int retryMs = elapsed < BeginDisplayFastPhaseMs ? BeginDisplayFastRetryMs : BeginDisplaySlowRetryMs;
    const bool lastAttempt = elapsed + retryMs > BeginDisplayTimeoutMs;
    if (m_client.beginDisplay(Sidekick::DisplayPowerState::Full, lastAttempt).ok()) {
        setOffload(Offload::Active);
    } else if (lastAttempt) {
        qWarning() << "The BG did not take the display over within" << elapsed << "ms";
        setOffload(Offload::Idle);
    } else {
        m_beginRetry.start(retryMs);
    }
}

void HokiBackend::stopOffload()
{
    m_beginRetry.stop();
    if (m_offload == Offload::Active)
        m_client.endDisplay(Sidekick::DisplayPowerState::Full);
    setOffload(Offload::Idle);
}

void HokiBackend::setOffload(Offload state)
{
    if (m_offload == state)
        return;
    const bool wasActive = aodOffloadActive();
    m_offload = state;
    if (state == Offload::Starting) {
        // Nothing else keeps the SoC awake until the BG shows the time.
        m_keepaliveRelease.stop();
        setCpuKeepalive(true);
    } else if (m_cpuKeepalive || (wasActive && m_displayOff)) {
        // Every way out of Starting passes here. When the offload ends with
        // the screen off, the compositor draws the always-on display again:
        // keep the SoC awake until it has seen the change and armed its own
        // alarm, then let it sleep.
        setCpuKeepalive(true);
        m_keepaliveRelease.start();
    }
    if (state == Offload::Active)
        qInfo() << "AOD offload active";
    else if (state == Offload::Idle)
        qInfo() << "AOD offload stopped";
    if (aodOffloadActive() != wasActive)
        emit aodOffloadActiveChanged();
}

// Keeps mce from suspending the SoC while the daemon waits for the BG: the
// compositor no longer draws the always-on display by then, and a suspend
// in between would leave its last frame on the panel.
void HokiBackend::setCpuKeepalive(bool keepalive)
{
    if (m_cpuKeepalive == keepalive)
        return;
    m_cpuKeepalive = keepalive;
    const char *method = keepalive ? "req_cpu_keepalive_start" : "req_cpu_keepalive_stop";
    QDBusMessage request = QDBusMessage::createMethodCall(MceService, MceRequestPath, MceRequestInterface, method);
    request << QString::fromLatin1(CpuKeepaliveSession);
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(request), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [method](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<bool> reply = *watcher;
        if (reply.isError())
            qWarning() << "mce" << method << "failed:" << reply.error().message();
    });
}

bool HokiBackend::uploadFace(const Face &face)
{
    if (!m_client.beginResources().ok())
        return false;
    const bool sent = m_client.sendFontPng8888(face.font.info, face.font.png).ok()
        && (!face.minuteFont || m_client.sendFontPng8888(face.minuteFont->info, face.minuteFont->png).ok())
        && m_client.sendBitmapPng8888(face.background.drawable, face.background.png).ok()
        && (!face.colon || m_client.sendBitmapPng8888(face.colon->drawable, face.colon->png).ok())
        && m_client.sendNumberResource(face.hours.drawable, face.hours.number).ok()
        && m_client.sendNumberResource(face.minutes.drawable, face.minutes.number).ok();
    const bool ok = m_client.endResources().ok() && sent;
    if (!ok)
        m_client.reset();
    return ok;
}

bool HokiBackend::configureTimepiece()
{
    if (!applyBrightness())
        return false;
    return m_client.setTwmConfig(TimepieceBrightMs, TimepieceTiltToBright).ok();
}

bool HokiBackend::prepareTimepiece()
{
    if (m_timepiece != Timepiece::None) {
        qInfo() << "The BG is already on the time-only firmware";
        return true;
    }
    const auto face = buildFace();
    if (!face)
        return false;
    stopOffload();
    m_faceLoaded = false;
    // The time is not kept in sync while the AOD offload is off.
    m_client.updateDisplayTime();
    if (!m_client.reset().ok() || !m_client.setColorFormat(colorFormat()).ok() || !uploadFace(*face)
        || !configureTimepiece() || !m_client.prepareTwm().ok())
        return false;
    setTimepiece(Timepiece::Prepared);
    return true;
}

bool HokiBackend::timepiecePrepared() const
{
    return m_timepiece != Timepiece::None;
}

void HokiBackend::setTimepiece(Timepiece state)
{
    if (m_timepiece == state)
        return;
    const bool wasPrepared = timepiecePrepared();
    m_timepiece = state;
    QFile marker(timepieceMarkerPath());
    QDir().mkpath(QFileInfo(marker).path());
    if (!marker.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || marker.write(state == Timepiece::Entered ? "entered\n" : "prepared\n") < 0)
        qWarning() << "Unable to record the timepiece state in" << marker.fileName() << ":" << marker.errorString();
    if (timepiecePrepared() != wasPrepared)
        emit timepiecePreparedChanged();
}

bool HokiBackend::blankDisplay() const
{
    QDBusMessage request = QDBusMessage::createMethodCall("com.nokia.mce", "/com/nokia/mce/request",
                                                          "com.nokia.mce.request", "req_display_state_off");
    const QDBusMessage reply = QDBusConnection::systemBus().call(request);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "mce req_display_state_off failed:" << reply.errorMessage();
        return false;
    }
    return true;
}

bool HokiBackend::enterTimepiece()
{
    if (m_timepiece == Timepiece::None)
        return false;
    // Only powering off is left to do.
    if (m_timepiece == Timepiece::Entered)
        return true;
    blankDisplay();
    if (!m_client.enterTwm().ok()) {
        qWarning() << "enterTwm failed, the BG stays on the time-only firmware until the next boot";
        return false;
    }
    setTimepiece(Timepiece::Entered);
    return true;
}

}
