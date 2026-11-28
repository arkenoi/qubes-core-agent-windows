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

// THE default-user-mismatch NOTICE, ONE COPY (ADR-windows decision 0). wait-for-logon's session check and
// qrexec-wrapper's name refusal both send it, with these texts, through the same route and under the same
// Component.Id, so the route's once-per-boot record makes the first of them in a boot the one notice and answers
// the other suppressed:duplicate (owner 2026-11-28, N1: «recommendations accepted»).
// The restart sentence (audit F4): qrexec-daemon reads default_user when the qube starts, and qubesdb /default-user
// is set then, so a change made while the qube runs reaches neither until the next start. The composed notice is
// at most 563 bytes (qrexec-wrapper as reporter, a 54-character LogDir) of the route's 600.
#define QWT_USER_MISMATCH_ID     L"default-user-mismatch"
#define QWT_USER_MISMATCH_CODE   L"QWTUSERMISMATCH"
#define QWT_USER_MISMATCH_HEADER L"App menu entries start nothing in this qube"
#define QWT_USER_MISMATCH_NEXT   L"They wait for the account that dom0 names as this qube default_user, and that account is not the one signed in here. Fix it in dom0 with qvm-prefs: set this qube default_user to the name of your Windows account. If you change it while this qube runs, restart the qube."
#define QWT_USER_MISMATCH_CAUSE  L"Cause: default_user does not name the Windows account signed in to this qube."

// Starts the product's error route (bin\qwt-notify-error.ps1, Send-QwtError) hidden and does not wait for it.
// The notice is always sent as Component 'wait-for-logon' (the route's dedupe key is Component.Id); reporter
// names the program in the technical line and the log that holds the detail: L"wait-for-logon" (its
// wait-for-logon-<date>.log) or L"qrexec-wrapper" (its qrexec-wrapper-<date>-*.log). Every argument but refusedUser
// is a compile-time constant with no quote or angle bracket.
// Both callers' processes hold a Global named mutex per id across the route's marker read and write, so two senders
// never both send, and a process that waited for it reads this boot's records again once it holds it and sends nothing
// when they now end its notice; a mutex that cannot be created or opened sends nothing (fail closed). refusedUser:
// NULL from wait-for-logon (started unless its claim cannot be created or this boot's records already end it:
// a window shown for its id by either program, or one of its own outcomes that sent nothing; its process waits its
// turn). From qrexec-wrapper, the name it refused: the route is then not started when dom0 was already told this boot,
// while a notice process for the id AND this name is running, or after this boot's records end it (a window shown for
// the id, or one of the wrapper's own outcomes that sent nothing, for the id or for this exact name when it was not
// default_user), and the detached process sends the notice only when that name is this qube's qubesdb /default-user. An
// absent /default-user sends nothing; an unreadable one is a qubesdb failure and sends nothing.
// The name reaches that process only through its environment, never its command line.
void NotifyUserMismatch(const WCHAR *reporter, const WCHAR *refusedUser, const WCHAR *id, const WCHAR *code,
                        const WCHAR *header, const WCHAR *next, const WCHAR *cause);
