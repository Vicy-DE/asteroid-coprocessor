// SPDX-FileCopyrightText: 2026 Darrel Griët <dgriet@gmail.com>
// SPDX-License-Identifier: GPL-3.0-only

#include "login1.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDebug>

namespace SecondDisplay {

namespace {

QDBusMessage managerCall(const QString &method)
{
    return QDBusMessage::createMethodCall("org.freedesktop.login1", "/org/freedesktop/login1",
                                          "org.freedesktop.login1.Manager", method);
}

}

bool canPowerOff()
{
    const QDBusMessage reply = QDBusConnection::systemBus().call(managerCall("CanPowerOff"));
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "login1 CanPowerOff failed:" << reply.errorMessage();
        return false;
    }
    // "yes", or "no", "challenge" (would ask for authentication) or "na".
    const QString answer = reply.arguments().value(0).toString();
    if (answer != QLatin1String("yes")) {
        qWarning() << "login1 CanPowerOff answered" << answer;
        return false;
    }
    return true;
}

bool requestPowerOff()
{
    QDBusMessage powerOff = managerCall("PowerOff");
    powerOff << false;
    const QDBusMessage reply = QDBusConnection::systemBus().call(powerOff);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "login1 PowerOff failed:" << reply.errorMessage();
        return false;
    }
    return true;
}

}
