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

#include <windows.h>
#include <strsafe.h>

#include <log.h>
#include <config.h>
#include <exec.h>

#include "qube-fatal.h"

BOOL QubePowerOff(IN const WCHAR *reason)
{
    DWORD status;

    LogConsoleDrain(QUBE_POWEROFF_CONSOLE_WAIT_MS);
    status = EnablePrivilege(SE_SHUTDOWN_NAME);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "EnablePrivilege(SeShutdownPrivilege) for the power-off");
        return FALSE;
    }
    status = InitiateShutdownW(NULL, (LPWSTR)reason, 0,
                               SHUTDOWN_POWEROFF | SHUTDOWN_FORCE_OTHERS | SHUTDOWN_FORCE_SELF | SHUTDOWN_GRACE_OVERRIDE,
                               SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_UNSTABLE);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "InitiateShutdownW(power off)");
        return FALSE;
    }
    LogInfo("power-off initiated: %s", reason);
    return TRUE;
}

// notifhost's one-shot exit codes (tools/notifhost/notifhost.cpp NotifyOnceMain).
static const char *NoticeOutcome(IN DWORD code)
{
    switch (code)
    {
    case 0: return "sent, or handed to the user's session to send";
    case 3: return "LOST - no connection to dom0 and the queue could not be written";
    case 4: return "the send failed";
    case 5: return "queued: the bridge sends it at its next start";
    default: return "an exit code the one-shot does not define";
    }
}

// (a): the notice through notifhost's one-shot, which reads no notify-errors gate. Every failure is an E line and
// returns; (b) follows either way.
static void QubesDbFatalNotice(IN const WCHAR *program)
{
    WCHAR installDir[MAX_PATH] = { 0 };
    WCHAR notifhost[MAX_PATH];
    WCHAR commandLine[1024];
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    DWORD status;
    DWORD waited;
    DWORD code = 0;

    status = CfgReadString(NULL, L"InstallDir", installDir, RTL_NUMBER_OF(installDir), NULL);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "CfgReadString(InstallDir) - dom0 is NOT notified of the qubesdb failure");
        return;
    }
    // No quote in either text: both go inside quoted arguments of the command line, as the pipe-failure notice's do.
    if (FAILED(StringCchPrintfW(notifhost, RTL_NUMBER_OF(notifhost), L"%s\\bin\\notifhost.exe", installDir))
        || FAILED(StringCchPrintfW(commandLine, RTL_NUMBER_OF(commandLine),
                                   L"\"%s\" --severity error --notify \"Qubes Windows Tools lost qubesdb - powering off\" "
                                   L"\"%s could not read qubesdb. The qube is powered off. Start it again; if this repeats, "
                                   L"reinstall Qubes Windows Tools.\"", notifhost, program)))
    {
        LogError("the qubesdb-failure notice does not fit its buffer - dom0 is NOT notified of the qubesdb failure");
        return;
    }
    if (!CreateProcessW(notifhost, commandLine, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    {
        win_perror("CreateProcess(notifhost) - dom0 is NOT notified of the qubesdb failure");
        return;
    }
    CloseHandle(pi.hThread);
    waited = WaitForSingleObject(pi.hProcess, QUBE_FATAL_NOTICE_WAIT_MS);
    if (waited == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code))
    {
        if (code == 0 || code == 5)
            LogInfo("qubesdb-failure notice (notifhost pid %lu): exit %lu, %S", pi.dwProcessId, code, NoticeOutcome(code));
        else
            LogError("qubesdb-failure notice (notifhost pid %lu): exit %lu, %S", pi.dwProcessId, code, NoticeOutcome(code));
    }
    else if (waited == WAIT_TIMEOUT)
        LogError("qubesdb-failure notice (notifhost pid %lu) still running after %lu ms - the qube powers off without "
                 "waiting longer", pi.dwProcessId, (ULONG)QUBE_FATAL_NOTICE_WAIT_MS);
    else
        win_perror("waiting for the qubesdb-failure notice");
    CloseHandle(pi.hProcess);
}

void QubesDbFatal(IN const WCHAR *program)
{
    LogError("QUBESDB-FATAL %s: qubesdb failed - telling dom0, then powering the qube off (owner 2026-11-28)", program);
    QubesDbFatalNotice(program);
    if (!QubePowerOff(L"Qubes Windows Tools: qubesdb failed; the qube is powered off."))
        LogError("QUBESDB-FATAL %s: the power-off was refused - the qube stays up with qubesdb failed", program);
}
