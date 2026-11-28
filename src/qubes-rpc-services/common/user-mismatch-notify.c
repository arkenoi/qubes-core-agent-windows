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
#include <shlwapi.h>
#include <strsafe.h>
#include <stdlib.h>
#include <string.h>

#include <log.h>
#include <config.h>

#include "user-mismatch-notify.h"

#pragma comment(lib, "shlwapi.lib")

// The loud half of a user mismatch (owner, 2026-11-17: "it probably should give a loud warning
// when user does not match"). A log line is not loud: qrexec-wrapper writes the same text on every
// user service of such a guest, and the reporter's 26H2 logs held 118 of them that nobody saw. So
// the mismatch goes to dom0 through the product's ONE error route, qwt-notify-error.ps1 in bin
// (docs/DESIGN-error-notify.md): ACTION, the service.notify-errors gate, one notification per boot
// for this id, the per-boot cap and the redaction all live there and none of it is copied here.
// The text is templated - the route refuses values read from the system - so the two account names
// stay in the reporting program's log line. Started hidden, in bin, and NOT waited for: the caller never
// depends on it. The route's outcome is logged to wait-for-logon-notify-<date>.log via bin\log.ps1,
// as the installer's notices log theirs: an ERROR unless it was sent or is this boot's duplicate.
// No angle-bracket placeholders in the text: dom0's notification server may read them as markup.
// Jev on this transport (0.67) and on once per boot (0.56) was under the floor - not verdicts; the
// route was chosen because it already holds every rule a second copy would have to repeat.
// TWO MESSAGES SHARE IT (2026-11-17): the id, code and three texts are arguments, so the qubesdb
// difference reported from wait-for-logon's wWinMain takes this same route rather than a second copy
// of it (owner: "it means you should not design a new mechanism for it"). Every caller passes
// compile-time constants with no quote or angle bracket, so the command line is built here and nothing
// read from the system reaches it.
// TWO PROGRAMS SHARE IT (2026-11-28, owner N1): moved here unchanged from wait-for-logon.c so that
// qrexec-wrapper's name refusal sends the same default-user-mismatch notice. The Component stays
// 'wait-for-logon' for both, because the route's once-per-boot record is keyed by Component.Id: the
// first sender in a boot gives the one notice and the other is suppressed:duplicate. Only the
// technical line's program and its log pointer follow the reporter.
// TRUE when the route's once-per-boot record for wait-for-logon.<id> carries this boot's token: dom0 was already told
// this boot, and starting the route again would only end in suppressed:duplicate. READ ONLY, and the route's own
// contract, not a copy of its policy: the token is the REG_QWORD Token under the volatile key the route mints
// (qwt-notify-error.ps1 Get-QwtNotifyBootStamp, $script:QwtNotifyBootKey), the record is
// %ProgramData%\Qubes\notify-errors\<Component>.<Id> holding "boot=<token>" (Send-QwtError, the WriteAllText of
// $markerPath). Anything missing or unreadable answers FALSE, so the route is started and decides.
static BOOL UserMismatchSentThisBoot(const WCHAR *id)
{
    HKEY key = NULL;
    LONG64 token = 0;
    DWORD type = 0, cbToken = sizeof(token), got = 0;
    LONG rc;
    WCHAR markerPath[MAX_PATH] = { 0 };
    char marker[128] = { 0 };
    const char *boot;
    HANDLE file;
    BOOL read;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Invisible Things Lab\\Qubes Tools\\NotifyErrBoot", 0,
                      KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return FALSE;
    rc = RegQueryValueExW(key, L"Token", NULL, &type, (LPBYTE)&token, &cbToken);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_QWORD || cbToken != sizeof(token) || token == 0)
        return FALSE;

    if (!ExpandEnvironmentStringsW(L"%ProgramData%\\Qubes\\notify-errors\\wait-for-logon.", markerPath,
                                   RTL_NUMBER_OF(markerPath)) ||
        FAILED(StringCchCatW(markerPath, RTL_NUMBER_OF(markerPath), id)))
        return FALSE;
    file = CreateFileW(markerPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;
    read = ReadFile(file, marker, sizeof(marker) - 1, &got, NULL);
    CloseHandle(file);
    if (!read)
        return FALSE;
    marker[got] = '\0';
    boot = strstr(marker, "boot=");
    if (!boot || (boot != marker && boot[-1] != '\n'))
        return FALSE;
    return _strtoi64(boot + 5, NULL, 10) == token;
}

// The default_user comparison, run in the detached process (never in the caller: a qubesdb daemon that is alive and
// does not answer holds qdb_open with no bound - 87063 ms measured, findings/issues.md QDBWAITBOUNDISINERT... - and the
// refused call must get its answer now). It reads /default-user with the route's own reader
// (Get-QwtNotifyQubesDbValue, qdb P/Invoke) and re-decodes its ANSI string as the UTF-8 qubesdb holds, then trims the
// trailing CR/LF/space as wait-for-logon does. The refused name comes from the environment variable, never from this
// text. Equal: the notice. Read failed (absent and failed are one answer, $null): the notice anyway - the refusal is
// real and a lost notice is worse than generic advice. Different: no notice, an INFO outcome.
#define QWT_REFUSED_USER_ENV L"QWT_REFUSED_USER"
#define QWT_DEFAULT_USER_GATE                                                                                        \
    L"$r = [string]$env:QWT_REFUSED_USER; $du = Get-QwtNotifyQubesDbValue '/default-user'; "                          \
    L"if ($du) { $du = [Text.Encoding]::UTF8.GetString([Text.Encoding]::Default.GetBytes($du)).TrimEnd([char[]]@(13,10,32)) }; " \
    L"if (-not $du) { $g = ' (qubesdb /default-user absent or unread: sent anyway, the refusal is real)' } "          \
    L"elseif ($du -ceq $r) { $g = ' (the refused name is this qube default_user)' } "                                 \
    L"else { $go = $false; $g = ' (the refused name is not this qube default_user: the caller named it, no notice)' }; "

void NotifyUserMismatch(const WCHAR *reporter, const WCHAR *refusedUser, const WCHAR *id, const WCHAR *code,
                        const WCHAR *header, const WCHAR *next, const WCHAR *cause)
{
    WCHAR binDir[MAX_PATH] = { 0 };
    WCHAR powershell[MAX_PATH] = { 0 };
    WCHAR commandLine[4096];
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    // wait-for-logon writes one log a day; qrexec-wrapper writes one per process (qrexec-wrapper-<date>-<time>-<pid>.log).
    const WCHAR *logTail = (wcscmp(reporter, L"wait-for-logon") == 0) ? L".log" : L"-*.log";
    DWORD status;
    HRESULT hr;
    BOOL started;

    // A BURST STARTS ONE ROUTE, NOT ONE PER CALL, once dom0 has been told: a menu or icon sync on a mismatched qube
    // is many refused calls, and each would start a PowerShell that compiles the qubesdb reader. Only for a refused
    // name (qrexec-wrapper); wait-for-logon starts the route as before and gets the route's own answer.
    if (refusedUser && UserMismatchSentThisBoot(id))
    {
        LogInfo("user mismatch: dom0 was already told this boot (the route's record wait-for-logon.%s carries this "
                "boot's token) - the notification route is not started again", id);
        return;
    }

    hr = StringCchPrintfW(commandLine, RTL_NUMBER_OF(commandLine),
        L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \""
        L"try { . .\\log.ps1; $QwtNotifyLog = { param($m) $null = Write-QwtLogLine I $m -Module 'wait-for-logon-notify' } } catch { }; "
        L"$s = 'unavailable:helper-absent'; $g = ''; "
        L"if (Test-Path -LiteralPath .\\qwt-notify-error.ps1) { try { . .\\qwt-notify-error.ps1; "
        L"$ev = 'the %s log'; try { $ev = Join-Path (Get-QwtLogDir) ('%s-' + (Get-Date -Format yyyyMMdd) + '%s') } catch { }; "
        L"$go = $true; %s"
        L"if ($go) { $s = Send-QwtError -Component 'wait-for-logon' -Id '%s' -Severity ACTION "
        L"-Header '%s' "
        L"-Next '%s' "
        L"-Cause '%s' "
        L"-Tech (Format-QwtNotifyTechLine -Subject '%s.exe' -Code '%s' -Count 'reported once per boot' -Evidence $ev) "
        L"} else { $s = 'not-sent:unequal' } "
        L"} catch { $s = 'failed: ' + $_.Exception.Message } }; "
        L"$lv = 'I'; $tail = ''; if ($s -ne 'send' -and $s -ne 'suppressed:duplicate' -and $s -ne 'not-sent:unequal') { $lv = 'E'; $tail = ' - dom0 was NOT notified of the user mismatch; the %s log carries it' }; "
        L"try { $null = Write-QwtLogLine $lv ('dom0 notification wait-for-logon.%s from %s: ' + $s + $g + $tail) -Module 'wait-for-logon-notify' } catch { }\"",
        reporter, reporter, logTail, refusedUser ? QWT_DEFAULT_USER_GATE : L"", id, header, next, cause, reporter, code,
        reporter, id, reporter);
    if (FAILED(hr))
    {
        LogError("the notification command line for '%s' does not fit its buffer (0x%x) - dom0 is NOT notified "
                 "of the user mismatch", id, hr);
        return;
    }

    status = CfgReadString(NULL, L"InstallDir", binDir, RTL_NUMBER_OF(binDir), NULL);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "CfgReadString(InstallDir) - dom0 is NOT notified of the user mismatch");
        return;
    }
    if (!PathAppendW(binDir, L"bin"))
    {
        LogError("the tools bin directory does not fit a path - dom0 is NOT notified of the user mismatch");
        return;
    }
    if (!ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
                                   powershell, RTL_NUMBER_OF(powershell)))
    {
        win_perror("ExpandEnvironmentStrings(powershell) - dom0 is NOT notified of the user mismatch");
        return;
    }
    // The refused name reaches the detached process ONLY as an environment variable it inherits: it comes from dom0
    // or another qube, so it must never become text of the -Command line. Set for this one CreateProcess and cleared.
    if (refusedUser && !SetEnvironmentVariableW(QWT_REFUSED_USER_ENV, refusedUser))
    {
        win_perror("SetEnvironmentVariable(QWT_REFUSED_USER) - dom0 is NOT notified of the user mismatch");
        return;
    }
    started = CreateProcessW(powershell, commandLine, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, binDir, &si, &pi);
    if (refusedUser)
        SetEnvironmentVariableW(QWT_REFUSED_USER_ENV, NULL);
    if (!started)
    {
        win_perror("CreateProcess(powershell) - dom0 is NOT notified of the user mismatch");
        return;
    }
    LogInfo("user mismatch: the dom0 notification route started (powershell pid %lu, not waited for; "
            "its outcome goes to wait-for-logon-notify-<date>.log)", pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}
