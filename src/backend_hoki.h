// SPDX-FileCopyrightText: 2026 Darrel Griët <dgriet@gmail.com>
// SPDX-License-Identifier: GPL-3.0-only

#ifndef BACKEND_HOKI_H
#define BACKEND_HOKI_H

#include <QElapsedTimer>
#include <QTimer>
#include <optional>

#include "backend.h"
#include "sidekickclient.h"
#include "face.h"

namespace SecondDisplay {

class HokiBackend : public Backend
{
    Q_OBJECT

public:
    explicit HokiBackend(const QString &faceDirectory = QString::fromLatin1(HOKI_FACE_DIR), QObject *parent = nullptr);
    ~HokiBackend() override;

    unsigned int capabilities() const override;
    bool synchronizeTime(TimeFormat format) override;
    bool prepareTimepiece() override;
    bool enterTimepiece() override;
    bool timepiecePrepared() const override;
    bool setAodOffloadEnabled(bool enabled) override;
    void setAmbientEnabled(bool enabled) override;
    void setAmbientLightSensorEnabled(bool enabled) override;
    void displayStateChanged(const QString &state) override;
    bool aodOffloadActive() const override;
    bool releaseAodOffload() override;
    bool setFace(const FaceDescription &description) override;
    void clearFace() override;

private:
    enum class Offload { Idle, Starting, Active };
    // Prepared: the BG runs the time-only firmware. Entered: it also owns
    // the panel. Either lasts until the next boot.
    enum class Timepiece { None, Prepared, Entered };

    void onConnected();
    void onDisconnected();
    bool ensureCapabilities();
    void reclaimDisplay();
    std::optional<Face> buildFace();
    bool uploadFace(const Face &face);
    bool ensureFaceLoaded();
    void loadFaceIfNeeded();
    Sidekick::ColorFormat colorFormat() const;
    void reloadFace();
    bool configureTimepiece();
    bool applyBrightness();
    bool blankDisplay() const;
    bool offloadWanted() const;
    void prepareOffload();
    void startOffload();
    void beginDisplay();
    void stopOffload();
    void setOffload(Offload state);
    void setCpuKeepalive(bool keepalive);
    void setTimepiece(Timepiece state);

    QString m_faceDirectory;
    std::optional<FaceDescription> m_face;
    SidekickClient m_client;
    std::optional<SidekickClient::Capabilities> m_capabilities;
    TimeFormat m_format = TimeFormat::TwentyFourHour;
    Timepiece m_timepiece = Timepiece::None;
    bool m_faceLoaded = false;
    int m_faceLoadFailures = 0;
    bool m_displayReclaimed = false;
    bool m_offloadEnabled = false;
    // Whether the compositor would draw the always-on display, as Display
    // reports it. Off until mce has told.
    bool m_ambientEnabled = false;
    bool m_alsEnabled = false;
    bool m_displayOff = false;
    bool m_released = false;
    Offload m_offload = Offload::Idle;
    QTimer m_faceLoad;
    QTimer m_beginRetry;
    QTimer m_keepaliveRelease;
    QElapsedTimer m_beginStarted;
    bool m_cpuKeepalive = false;
};

}

#endif
