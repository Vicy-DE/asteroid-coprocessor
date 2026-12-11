// SPDX-FileCopyrightText: 2023-2026 Darrel Griët <dgriet@gmail.com>
// SPDX-License-Identifier: GPL-3.0-only

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDebug>
#include <QSettings>
#include <QSocketNotifier>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

#include "backend.h"
#include "display.h"
#include "display_adaptor.h"
#include "hands.h"
#include "hands_adaptor.h"
#include "login1.h"
#include "propertieschangedrelay.h"
#include "settingsstore.h"

using namespace SecondDisplay;

namespace {

QString machineName()
{
    const QSettings machineConfig("/etc/asteroid/machine.conf", QSettings::IniFormat);
    return machineConfig.value("Identity/MACHINE", "unknown").toString();
}

int signalPipe[2] = {-1, -1};

void onTerminationSignal(int)
{
    const char byte = 0;
    [[maybe_unused]] const ssize_t written = ::write(signalPipe[0], &byte, 1);
}

// Leave the event loop on SIGTERM and SIGINT, so the backends are destroyed
// and can give the panel back, instead of the process just ending.
void quitOnTerminationSignals(QCoreApplication &app)
{
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, signalPipe) != 0) {
        qWarning() << "Unable to watch for termination signals";
        return;
    }
    auto *notifier = new QSocketNotifier(signalPipe[1], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, &QCoreApplication::quit);
    struct sigaction action = {};
    action.sa_handler = onTerminationSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);
}

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    quitOnTerminationSignals(app);

    const auto settings = createSettingsStore();
    const auto backend = createBackend(machineName());
    Display display(backend.get(), settings.get(), requestPowerOff, canPowerOff);
    Hands hands(backend.get());
    new DisplayAdaptor(&display);
    new HandsAdaptor(&hands);

    QDBusConnection bus = QDBusConnection::sessionBus();
    new PropertiesChangedRelay(&display, DisplayPath, DisplayInterface, bus);
    new PropertiesChangedRelay(&hands, HandsPath, HandsInterface, bus);

    if (!bus.registerObject(DisplayPath, &display) || !bus.registerObject(HandsPath, &hands)) {
        qCritical() << "Unable to register objects:" << bus.lastError().message();
        return 1;
    }
    if (!bus.registerService(ServiceName)) {
        qCritical() << "Unable to register" << ServiceName << ":" << bus.lastError().message();
        return 1;
    }

    return app.exec();
}
