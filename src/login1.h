// SPDX-FileCopyrightText: 2026 Darrel Griët <dgriet@gmail.com>
// SPDX-License-Identifier: GPL-3.0-only

#ifndef LOGIN1_H
#define LOGIN1_H

namespace SecondDisplay {

// Whether logind lets this session power off without asking anyone.
bool canPowerOff();
bool requestPowerOff();

}

#endif
