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
#include <stdio.h>
#include <stdlib.h>
#include <wtsapi32.h>
#include <shlwapi.h>
#include <strsafe.h>

#include <qubes-io.h>
#include <qubesdb-client.h>
#include <utf8-conv.h>
#include <log.h>
#include <config.h>

WCHAR *g_expectedUser;
BOOL g_sessionFound = FALSE;
BOOL g_mismatchSaid = FALSE;

// NotifyUserMismatch, the loud half of a user mismatch, is shared with qrexec-wrapper since 2026-11-28 (owner N1):
// ../common/user-mismatch-notify.c, moved there unchanged but for the reporting program's name.
#include "../common/user-mismatch-notify.h"

BOOL CheckSession(DWORD	sessionId)
{
    WCHAR *userName;
    DWORD cbUserName;

    if (!WTSQuerySessionInformation(WTS_CURRENT_SERVER_HANDLE, sessionId, WTSUserName, &userName, &cbUserName))
    {
        win_perror("WTSQuerySessionInformation");
        return FALSE;
    }

    LogDebug("Found session: %s", userName);

    // THE NAME MUST MATCH - the stock rule, restored (owner, 2026-11-17, reverting 5bf6052): this
    // wait returns only for an active session whose account is EXACTLY the name dom0 sends, its
    // `default_user`. 5bf6052 let any active session end it, after the GWeck report (post 219) that
    // dom0's app menu started nothing on a new 26H2 template - dom0 sent 'user', his only account is
    // 'Weck', and `qvm-run --service` sends qubes.StartApp only after qubes.WaitForSession returns.
    // He has since said he changed the account himself, so a mismatch is a setting to correct in
    // dom0 (qvm-prefs <qube> default_user <account>), not a case to absorb here. What changes from
    // stock is that it is no longer silent: the first mismatched session of this call is said in
    // the log, naming both accounts, and reported to dom0 (NotifyUserMismatch, ../common/user-mismatch-notify.c).
    if (wcscmp(userName, g_expectedUser) == 0)
    {
        g_sessionFound = TRUE;
    }
    else if (userName[0] != L'\0' && !g_mismatchSaid)
    {
        g_mismatchSaid = TRUE;
        LogWarning("requested user '%s' is not the account logged on interactively ('%s') - this wait "
                   "returns only when '%s' signs in, so dom0's app menu starts nothing in this qube "
                   "until its default_user names this guest's account", g_expectedUser, userName,
                   g_expectedUser);
        NotifyUserMismatch(L"wait-for-logon", NULL, QWT_USER_MISMATCH_ID, QWT_USER_MISMATCH_CODE,
            QWT_USER_MISMATCH_HEADER, QWT_USER_MISMATCH_NEXT, QWT_USER_MISMATCH_CAUSE);
    }

    WTSFreeMemory(userName);
    return g_sessionFound;
}

BOOL CheckIfUserLoggedIn(void)
{
    WTS_SESSION_INFO *sessionInfo;
    DWORD sessionCount;
    DWORD sessionIndex;

    if (!WTSEnumerateSessions(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessionInfo, &sessionCount))
    {
        win_perror("WTSEnumerateSessions");
        return FALSE;
    }

    for (sessionIndex = 0; sessionIndex < sessionCount; sessionIndex++)
    {
        if (sessionInfo[sessionIndex].State == WTSActive)
        {
            if (CheckSession(sessionInfo[sessionIndex].SessionId))
            {
                g_sessionFound = TRUE;
            }
        }
    }

    WTSFreeMemory(sessionInfo);
    return g_sessionFound;
}

LRESULT CALLBACK WindowProc(
    HWND window,     // handle to window
    UINT message,    // WM_WTSSESSION_CHANGE
    WPARAM wParam,   // session state change event
    LPARAM lParam    // session ID
    )
{
    switch (message)
    {
    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOGON)
        {
            if (CheckSession((DWORD) lParam))
                g_sessionFound = TRUE;
        }
        return TRUE;

    default:
        return DefWindowProc(window, message, wParam, lParam);
    }
}

HWND CreateMainWindow(HINSTANCE instance)
{
    WNDCLASSEX wc;
    ATOM windowClassAtom;

    wc.cbSize = sizeof(wc);
    wc.style = 0;
    wc.lpfnWndProc = (WNDPROC) WindowProc;
    wc.cbClsExtra = 0;
    wc.cbWndExtra = 0;
    wc.hInstance = instance;
    wc.hIcon = NULL;
    wc.hCursor = NULL;
    wc.hbrBackground = (HBRUSH) COLOR_WINDOW;
    wc.lpszMenuName = NULL;
    wc.lpszClassName = L"MainWindowClass";
    wc.hIconSm = NULL;

    windowClassAtom = RegisterClassEx(&wc);
    if (!windowClassAtom)
    {
        win_perror("RegisterClassEx");
        return NULL;
    }

    return CreateWindow(
        wc.lpszClassName, /* class */
        TEXT("Qubes session wait service"), /* name */
        WS_OVERLAPPEDWINDOW, /* style */
        CW_USEDEFAULT, CW_USEDEFAULT, /* x,y */
        10, 10, /* w, h */
        HWND_MESSAGE, /* parent */
        NULL, /* menu */
        instance, /* instance */
        NULL);
}

// THE EXPECTED NAME COMES FROM QUBESDB, AS ON LINUX (owner, 2026-11-17: "did you implement the plan
// for matching linux core-agent to read qubesdb entries?", "write qubesdb parity decision to ADR,
// implement, do not overengineer around dom0 bubble", and, verbatim: "no new bubble" does not mean
// you should not send dom0 notification, it means you should not design a new mechanism for it).
// Linux qubes.WaitForSession (qubes-core-qrexec, qubes-rpc-base/qubes.WaitForSession) waits for
//     user="$(qubesdb-read /default-user || echo 'user')"
// and never looks at what the caller sent. Here the caller's name is still read, exactly as before,
// because it is the thing compared. It is never waited for in place of the qubesdb name.
//
// THE READ ADDS NO VCHAN TRAFFIC: the Windows qubesdb client reaches the LOCAL daemon over a named
// pipe (qdb-client.c connect_to_daemon, QDB_DAEMON_LOCAL_PATH), and the daemon answers a read from
// its own copy (daemon/db-cmds.c handle_read); only a local client's writes and removals are
// duplicated through the vchan to dom0 (handle_write, handle_rm).
//
// A DIFFERENCE IS REPORTED: when the caller sent a name and it is not the qubesdb one, this program
// waits for the qubesdb name, says both in a W line and reports it to dom0 through the existing
// route (NotifyUserMismatch, id default-user-changed) - Jev's verdict, log_and_report 0.85. The
// route already dedupes per id per boot; nothing of that is added here.
//
// NOT JEV VERDICTS, chosen here: ONE qdb_open, no retry, no thread, no bound - Jev leaned unbounded
// (0.53) at confidence 0.30, and the owner's rule is no timeouts as fixes and no retry in hope.
// advertise-tools opens it the same way: both run under qrexec-agent, which serves nothing before
// its own WaitForQdb has seen qubesdb answer. A daemon alive but not answering holds the call
// (measured 2026-10-24 on win11r-sup; the comment above WaitForQdb in qrexec-agent.c).
// NO FALLBACK (ADR-windows decision 0 item 4, amended by the owner 2026-11-28: «qubesdb failures are,
// again, fatal, we do not expect a qube to operate normally when it happens and do not want any
// graceful fallbacks. stop building fallbacks that degrade the state.», and «yes» to making a failed
// read here fatal with the error logged and no wait). The wait used the caller's name, or 'user',
// when qubesdb could not be read; it no longer waits at all. A NULL read is told apart as gui-agent's
// ReadServiceGate does (main.c, the /name probe after a NULL qdb_read), on the same handle:
//   - /name reads: qubesdb answers, so /default-user is ABSENT or empty - an answer, not a failure.
//     It names no account, so there is nothing to wait for: an E line, *qdbFailed stays FALSE.
//     A value that is not UTF-8 is the same kind of answer (qubesdb answered; the name is unusable).
//   - qdb_open fails, or /name fails too: a qubesdb FAILURE. An E line, *qdbFailed is TRUE, and the
//     caller decides the failure at its one site (QUBESDB-FATAL in wWinMain).
// Returns a static buffer, or NULL after an E line that says which step failed.
static WCHAR *ReadQdbDefaultUser(BOOL *qdbFailed)
{
    static WCHAR userName[CONVERT_MAX_BUFFER_LENGTH];
    qdb_handle_t qdb;
    char *value;
    char *probe;
    unsigned int cbValue = 0;
    WCHAR *result = NULL;
    DWORD status;

    *qdbFailed = FALSE;
    qdb = qdb_open(NULL);
    if (!qdb)
    {
        *qdbFailed = TRUE;
        win_perror("qdb_open failed - qubesdb /default-user is not read; a qubesdb failure is fatal: no wait");
        return NULL;
    }

    value = qdb_read(qdb, "/default-user", &cbValue);
    if (value)
    {
        // strip end of line and spaces, as for the name read from stdin
        while (cbValue > 0 &&
            (value[cbValue - 1] == '\n' ||
            value[cbValue - 1] == '\r' ||
            value[cbValue - 1] == ' '))
            cbValue--;
        value[cbValue] = '\0';
    }

    if (!value || cbValue == 0)
    {
        probe = qdb_read(qdb, "/name", NULL);
        if (!probe)
        {
            *qdbFailed = TRUE;
            LogError("qubesdb /default-user and /name could not be read - a qubesdb failure is fatal: no wait");
            goto cleanup;
        }
        free(probe);
        LogError("qubesdb answers and holds no /default-user value (%s) - there is no account to wait for: no wait",
                 value ? L"empty" : L"absent");
        goto cleanup;
    }

    status = ConvertUTF8ToUTF16(value, userName, NULL);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "converting qubesdb /default-user to UTF-16 failed - there is no account to wait for: no wait");
        goto cleanup;
    }
    result = userName;

cleanup:
    free(value);
    qdb_close(qdb);
    return result;
}

int APIENTRY wWinMain(_In_ HINSTANCE hInst, _In_opt_ HINSTANCE hPrevInst, _In_ WCHAR *pszCommandLine, _In_ int nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInst);
    UNREFERENCED_PARAMETER(nCmdShow);

    HWND hMainWindow;
    size_t cbExpectedUserUtf8;
    size_t cchExpectedUser = 0;
    char pszExpectedUserUtf8[USERNAME_LENGTH + 1];
    HANDLE hStdIn;
    WCHAR *qdbUser;
    BOOL qdbFailed = FALSE;

    LogVerbose("start");
    // first try command parameter
    g_expectedUser = PathGetArgs(pszCommandLine);

    // if none was given, read from stdin
    if (!g_expectedUser || g_expectedUser[0] == TEXT('\0'))
    {
        LogDebug("reading user from stdin");
        hStdIn = GetStdHandle(STD_INPUT_HANDLE);
        if (hStdIn == INVALID_HANDLE_VALUE)
        {
            win_perror("GetStdHandle");
            return 1;
        }

        cbExpectedUserUtf8 = QioReadUntilEof(hStdIn, pszExpectedUserUtf8, sizeof(pszExpectedUserUtf8));
        if (cbExpectedUserUtf8 == 0)
        {
            LogError("Failed to read the user name");
            return 1;
        }

        // strip end of line and spaces
        // FIXME: what about multibyte char with one byte '\r'/'\n'/' '?
        while (cbExpectedUserUtf8 > 0 &&
            (pszExpectedUserUtf8[cbExpectedUserUtf8 - 1] == '\n' ||
            pszExpectedUserUtf8[cbExpectedUserUtf8 - 1] == '\r' ||
            pszExpectedUserUtf8[cbExpectedUserUtf8 - 1] == ' '))
            cbExpectedUserUtf8--;
        pszExpectedUserUtf8[cbExpectedUserUtf8] = '\0';

        // this call uses a static output buffer but we only call it here
        if (ERROR_SUCCESS != ConvertUTF8ToUTF16Static(pszExpectedUserUtf8, &g_expectedUser, &cchExpectedUser))
        {
            win_perror("Converting user name to UTF16");
            return 1;
        }
    }

    // the qubesdb name, as Linux waits for (ReadQdbDefaultUser above)
    qdbUser = ReadQdbDefaultUser(&qdbFailed);
    if (!qdbUser && qdbFailed)
    {
        // QUBESDB-FATAL: the one site where wait-for-logon decides a qubesdb failure (the E line above
        // says which read failed). The owner's action for it («a then b», 2026-11-28: the error to dom0
        // past the notify-errors gate, then the qube powered off) is one shared place every component
        // will call, designed elsewhere; this site calls it once it exists. Until then: no wait, exit 1.
        return 1;
    }
    if (!qdbUser)
        return 1;   // qubesdb answered and names no usable account (the E line above): nothing to wait for
    if (g_expectedUser[0] != L'\0' && wcscmp(g_expectedUser, qdbUser) != 0)
    {
        LogWarning("the caller sent user '%s' but this qube's qubesdb /default-user is '%s' - waiting for "
                   "'%s', as Linux qubes.WaitForSession does", g_expectedUser, qdbUser, qdbUser);
        NotifyUserMismatch(L"wait-for-logon", NULL, L"default-user-changed", L"QWTUSERCHANGED",
            L"App menu entries wait for a different account than dom0 named",
            L"This qube waits for the default_user in its own qubesdb, which differs from the name dom0 sent with this call. If default_user was changed in dom0 while this qube runs, restart the qube.",
            L"Cause: the name dom0 sent differs from this qube qubesdb default-user.");
    }
    g_expectedUser = qdbUser;

    LogDebug("creating window");
    hMainWindow = CreateMainWindow(hInst);

    if (hMainWindow == INVALID_HANDLE_VALUE)
    {
        win_perror("Creating main window");
        return 1;
    }

    if (!WTSRegisterSessionNotification(hMainWindow, NOTIFY_FOR_ALL_SESSIONS))
    {
        win_perror("WTSRegisterSessionNotification");
        DestroyWindow(hMainWindow);
        return 1;
    }

    g_sessionFound = FALSE;
    if (!CheckIfUserLoggedIn())
    {
        BOOL bRet;
        MSG msg;

        LogDebug("Waiting for user '%s'", g_expectedUser);
        while ((bRet = GetMessage(&msg, hMainWindow, 0, 0)) != 0)
        {
            if (bRet == -1)
            {
                // handle the error and possibly exit
                break;
            }
            else
            {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            if (g_sessionFound)
                break;
        }
    }

    WTSUnRegisterSessionNotification(hMainWindow);
    DestroyWindow(hMainWindow);

    return 0;
}
