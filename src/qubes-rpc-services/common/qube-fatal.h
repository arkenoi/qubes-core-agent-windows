/*
 * The Qubes OS Project, http://www.qubes-os.org
 *
 * Copyright (c) Invisible Things Lab
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 */

#pragma once
#include <windows.h>

// THE QUBE'S FATAL END, ONE PLACE. A program that decides the qube must stop calls this file, never its own copy.

// The longest the power-off waits for the PV console to take the ERROR lines that say why (docs/ADR-logging.md,
// 2026-12-02 item 6). Never unbounded (owner 2026-12-02).
#define QUBE_POWEROFF_CONSOLE_WAIT_MS 10000

// The longest QubesDbFatal waits for its notice process before the power-off. The same choice as qrexec-agent's
// QREXEC_POWEROFF_CALL_WAIT_MS (notifhost's own connect bounds plus room), not a measurement.
#define QUBE_FATAL_NOTICE_WAIT_MS 120000

// Powers the qube off. The ERROR lines that say why are already written; every ERROR line is also copied to the PV
// console, which dom0 logs outside the qube (windows-utils log.c), and at boot that console starts after our services,
// so first wait - never longer than QUBE_POWEROFF_CONSOLE_WAIT_MS - for it to take them. Then the InitiateShutdownW
// power-off with every program forced. FALSE: the power-off was refused (an E line says why).
BOOL QubePowerOff(IN const WCHAR *reason);

// A QUBESDB FAILURE IS FATAL (owner 2026-11-28: «qubesdb failures are, again, fatal ... do not want any graceful
// fallbacks»), and its action is the owner's «a then b» (E10, 2026-11-28):
//   (a) «Always send the error about a qubesdb failure, skipping the qubesdb check for this one notice»: notifhost's
//       one-shot, which reads no notify-errors gate, waited for up to QUBE_FATAL_NOTICE_WAIT_MS;
//   (b) «Power the qube off»: QubePowerOff.
// The caller has written the E line that says which read failed; both E lines are copied to dom0's console log, but
// that copy is NOT guaranteed here: from 2 s after QdbDaemon was killed every open of the console pipe failed busy and
// the copy was lost, cause not established (measured 2026-12-07, findings/issues.md CONSOLEPIPEBUSYAFTERQDBKILL). From a process with no user session the
// one-shot hands the notice to the session, or queues it for the bridge's next start, so the power-off can come before
// dom0 shows it. program: the caller's name, a constant with no quote in it. Returns only when the power-off was refused.
void QubesDbFatal(IN const WCHAR *program);
