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
#include <sddl.h>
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
// $markerPath). Anything missing or unreadable answers FALSE, so the route is started and decides. token is this
// boot's, read by the caller (never minted here: the route and the agent mint it).
static BOOL UserMismatchSentThisBoot(const WCHAR *id, LONG64 token)
{
    DWORD got = 0;
    WCHAR markerPath[MAX_PATH] = { 0 };
    char marker[128] = { 0 };
    const char *boot;
    HANDLE file;
    BOOL read;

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

// The default_user comparison, run in the detached process (never in the caller: qdb_open is unbounded by reading -
// the one timing on record is a deliberate daemon suspend, findings/issues.md QDBWAITBOUNDISINERT..., and natural
// blocks in the census are 0 in 3674 agent starts - and the refused call must get its answer now). It reads
// /default-user on one qubesdb connection of its own, through the route's QwtQdbNotify type (qdb P/Invoke), decodes it
// as the route's reader does (PtrToStringAnsi) and re-decodes that ANSI string as the UTF-8 qubesdb holds, then trims
// the trailing CR/LF/space as wait-for-logon does. The refused name comes from the environment variable, never from
// this text. Equal: the notice. Different: no notice, an INFO outcome.
// ONE CONNECTION DECIDES (fix A audit F1; the coordinator's call, 2026-11-28). The route's reader returns $null alike
// for a failed open, an absent key, a failed read and a DLL that will not bind, and opens a connection per call, so no
// answer of it tells a failure from an absence, and a decision split between it and a second connection could not
// either: a first open that failed and a second that worked read as absent (F1), and a failed first read on a qube
// with no /default-user still did. So the gate decides on ONE connection it opens itself, a tri-state as gui-agent's
// ReadServiceGate decides on its one handle (main.c, the /name probe after a NULL qdb_read): qdb_open FAILS - a
// failure, as a failed open is fatal on its own in gui-agent's Init; /default-user READS - the value; it does not read
// and /name - present in every guest qubesdb - DOES, on the same handle - ABSENT; NEITHER reads - a failure. A value
// empty after the trim is absent. THE TYPE: the route compiles QwtQdbNotify only inside its reader, on a call
// (qwt-notify-error.ps1 Get-QwtNotifyQubesDbValue), and dot-sourcing the route compiles nothing, so the gate calls the
// reader once ONLY for that compile, on /name, and discards its answer, a failure on that connection included: the
// call decides nothing, and where it failed and the gate's own connection works, the gate's own decides. Two
// connections on every path; no copy of the type is compiled here.
// ABSENT is an answer, not a failure: there is no default_user the refused name could be, so no notice, the INFO
// outcome not-sent:no-default-user, kept for the boot under the wrapper's own record (QWT_TERMINAL_KEY below).
// A FAILURE is FATAL, as every qubesdb failure is in this product (owner, 2026-11-28: «qubesdb failures are, again,
// fatal, we do not expect a qube to operate normally when it happens and do not want any graceful fallbacks. stop
// building fallbacks that degrade the state.»). Handled as the agents handle one - an E line and the process fails
// (gui-agent Init's "qdb_open (Init)", qrexec-agent's WaitForQdb returning an error that ends the service) - so no
// notice is decided from it, nothing is recorded, and the process exits 1; the E line says which failure it was.
// NOT CLOSED (audit F1b, P3): qdb-client reconnects inside a call on ERROR_BROKEN_PIPE, so one handle is not strictly
// one connection - a /default-user read that dies mid-response and a /name probe that reconnects still read as
// absent.
// NOT QUBESDB: the gate's own calls into qubesdb-client.dll throw when the DLL or one of its imports cannot be bound
// (the reader's catch turns that, and its own Add-Type compile failure, into $null). The throw is the outcome
// failed:helper '<exception type>' - the INNER exception's type, because PowerShell wraps a .NET method's exception in
// a MethodInvocationException (audit F7) - and a QwtQdbNotify type that did not compile is failed:helper too: an E
// line, not terminal, never failed:qubesdb. The calls themselves show it, so Marshal.PrelinkAll is no longer asked.
// QUBESDB-FATAL: the gate's one site where a qubesdb failure is decided is the branch that sets $q, marked QUBESDB-FATAL
// where it stands in QWT_DEFAULT_USER_GATE. The owner's action for it («a then b», 2026-11-28: the error to dom0 past
// the notify-errors gate, then the qube powered off) is common/qube-fatal.c QubesDbFatal, a C function; this site runs
// in the detached PowerShell process and does NOT call it yet (register QUBESDBFATALNOTICEUNBUILT): failed:qubesdb,
// exit 1.
// A read that BLOCKS has no emitter at all: the process waits, and nothing reports it.
#define QWT_REFUSED_USER_ENV L"QWT_REFUSED_USER"

// THE CLAIM AND THE IN-FLIGHT GUARD (audits 2026-11-28: ae3629a F1/F2, a0a2fc2 F1/F2/F5). Two Global named mutexes,
// both created by the C side before it spawns, with an explicit DACL (QWT_NOTIFY_MUTEX_SDDL) and duplicated into the
// child, so each object lives at least as long as that process does.
// - THE CLAIM, one per id (QWT_NOTIFY_MUTEX_PREFIX<id>): its OWNERSHIP serialises the senders. The child opens it
//   (OpenExisting, never a create) and takes it (WaitOne, no timeout) after its default_user read, and holds it
//   across Send-QwtError's marker read and marker write, so two senders can no longer both find the marker absent.
//   Once it holds it, it reads this boot's records again before it sends (THE RE-READ, in the -Command).
//   Send-QwtError's own first step, the notify-errors gate, reads qubesdb under it; a blocked holder delays the
//   waiters, and nothing else.
// - THE IN-FLIGHT GUARD, qrexec-wrapper only, one per id AND refused name (<claim name>.n<FNV-1a of the name>): its
//   EXISTENCE says a notice process for that name is alive, so a burst of one name starts one process, and a call
//   naming default_user is never dropped behind a process started for another name. wait-for-logon has no guard: it
//   spawns unless this boot's records end its notice (QWT_TERMINAL_KEY below), and its process waits on the claim
//   and reads them again.
// FAIL CLOSED: a mutex that cannot be created or opened (a DACL that denies this token - the default DACL of the
// creator's token was the reachable case, a user-token wait-for-logon behind a SYSTEM-made object - or a name squatted
// with a DACL of its own) is an E line and no spawn in C, and failed:claim and no send in the child. A name squatted
// with a DACL that admits us is not detected; a squatter that holds the claim holds every sender (no timeout).
#define QWT_NOTIFY_MUTEX_PREFIX L"Global\\QwtNotify.wait-for-logon."
// SYSTEM and INTERACTIVE (S-1-5-4: every console-session token - WTSQueryUserToken's, which the wrapper gives a
// signed-in user's service, filtered or not), full access; protected, so nothing is inherited.
#define QWT_NOTIFY_MUTEX_SDDL L"D:P(A;;GA;;;SY)(A;;GA;;;IU)"

// THE TERMINAL NO-RECORD OUTCOMES, per boot (ae3629a audit F2; a0a2fc2 audit F3, F4, F7; fix A audit F2, F3). The
// route writes its record only on its way to a send, so an outcome that ends without one would otherwise start one
// more process on every refused call. ONLY THE DETERMINISTIC ONES are kept - the same call this boot would end the
// same way: rejected:*, suppressed:cap, gated, failed:transport, not-sent:unequal and not-sent:no-default-user
// (qubesdb serves a local client only after the full sync from dom0 and a resync never clears an entry - upstream
// db-daemon.c:155-180, :476 - and dom0 writes no /default-user while the qube runs, ADR-windows 16 run14).
// failed:transport is kept for the store that cannot be written (a full disk): the route returns it after its
// once-per-PROCESS window and writes no marker, so without a record every refused call showed a new window; kept,
// it is at most one window per boot, within the limit at the end of this block. Where the route's marker was written
// before its transport failed, the next call ends suppressed:duplicate anyway. Send-QwtError's own catch-all returns
// failed:transport too, and shows NO window - with no marker when it fires before the record, as a corrupt marker
// or .count value that will not convert does; kept, that would be nothing at all for the boot. So the notice shows
// the route's window for it itself (the window block after Send-QwtError below): when the route's once-log record
// 'internal' ($QwtNotifyLogged, one of its caller hooks; Write-QwtNotifyOnce 'internal' is called only in that catch)
// says the catch ran, with Show-QwtErrorWindowOnce, the unwritable store's call, on the text Format-QwtNotifyText
// composes and Get-QwtNotifyRedactReason passes - kept, at most one window per boot, as for the store. Every other
// window of the route returns straight after Show-QwtErrorWindow, which does not throw, so the catch never follows one;
// dom0 can have been told only by a throw after notifhost started, which only the log hook could make, and log.ps1's
// line writer catches a failed write and returns $false. failed:qubesdb, failed:helper, failed:claim, failed: <message>
// and unavailable:* are NOT kept: the next refused call tries again.
// WHOSE RECORD (rule R, the coordinator's call, 2026-11-28). BOTH PROGRAMS READ THE RECORDS, and wait-for-logon's
// CheckSession notice shares the wrapper's id, so a record one program writes can end the other's notice. The SHARED
// record - the value named by the id, read by both - holds only an outcome that SHOWED the user something: gated and
// failed:transport, the route's two window statuses (Test-QwtNotifyWindowWanted), and only when the route's shower
// said the window was shown (THE SHOWN WINDOW, in the -Command below). A window the shower could not show (no console
// session, a shower that failed or threw), or one never shown (a text the notice's redactor refused), showed nothing,
// so its record is the writer's own, as below: shared, it would end the other program's notice, and neither program
// would show it. So a window comes at most once per boot for an id, from whichever program shows it first, within the
// limit at the end of this block. Every other kept outcome (rejected:*, suppressed:cap, not-sent:no-default-user,
// not-sent:unequal) sent and showed nothing, and the other program's call can end otherwise: wait-for-logon has no
// gate, so it never ends not-sent:*, and the wrapper's text is 2 bytes longer (its log path ends -*.log), so with a log
// directory of 96 or 97 characters (measured offline) only its text is over the route's 600 bytes. Those go under the
// WRITER'S OWN subkey, named by the reporting program, and only that program reads them. THE ROUTE'S OWN MARKER is not
// one of these records: where the route returned after writing it (gated, the notify file, a missing or failing
// notifhost) and its window was shown, a later call of either program ends in the route as suppressed:duplicate, or in
// the wrapper at its "dom0 was already told" check; where no window was shown, the child removes it
// (QWT_ROUTE_RECORD_UNDO), so the other program's later call can still show the notice.
// Each is a REG_DWORD 1 under a VOLATILE key, and the key IS this boot: the kernel drops it at shutdown - the property
// the route's own per-boot token rests on, NotifyErrBoot being volatile too - and only this child creates it, always
// volatile. So NO TOKEN: the record is written whether or not anything has minted one yet, and nothing here mints
// one. The minters already race each other (the route's Get-QwtNotifyBootStamp, the death reporter's catch-up, the
// agent's PlatBootStamp), and one more would widen the double-notice race R1, which has no fix yet. The shared value
// is named by the id; under the writer's subkey, the value is named by the id, and for not-sent:unequal one under its
// Unequal subkey is named by the refused name in hex (four digits per UTF-16 unit), so the lookup is case-exact as the
// comparisons are. Written by the child before it releases the claim, and read again by a child that waited for the
// claim, once it holds it (THE RE-READ, in the -Command below): a child started while another for its id is in flight
// (wait-for-logon has no in-flight guard) finds the holder's record and sends nothing, and the route's returns before
// its marker (its no-token return, the unwritable store, its internal failure before the record) are covered that way,
// as its other windows are. THE LIMIT of one window per boot: a holder that writes no record lets the next process
// show its own window - one whose write fails (its outcome line says so), or one that dies between its window and its
// record. Both programs write from LocalSystem: the wrapper is LocalSystem, and it runs the installed wait-for-logon on
// its own token whatever name dom0 sent (qrexec-wrapper.c StartChild). A value of another type or data is not a record.
#define QWT_TERMINAL_KEY L"SOFTWARE\\Invisible Things Lab\\Qubes Tools\\UserMismatchNotify"
#define QWT_TERMINAL_MARKER                                                                                           \
    L"if ($s -like 'rejected:*' -or $s -eq 'suppressed:cap' -or $s -eq 'gated' -or $s -eq 'failed:transport' -or $s -eq 'not-sent:unequal' -or $s -eq 'not-sent:no-default-user') { try { " \
    L"$hk = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64); " \
    L"$vk = $hk.CreateSubKey('" QWT_TERMINAL_KEY L"', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [Microsoft.Win32.RegistryOptions]::Volatile); " \
    L"if (($s -eq 'gated' -or $s -eq 'failed:transport') -and $bxw.shown) { $vk.SetValue('%s', 1, [Microsoft.Win32.RegistryValueKind]::DWord) } " \
    L"else { $wk = $vk.CreateSubKey('%s', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [Microsoft.Win32.RegistryOptions]::Volatile); " \
    L"if ($s -eq 'not-sent:unequal') { $hx = -join ([char[]]$r | ForEach-Object { ([int]$_).ToString('x4') }); $uk = $wk.CreateSubKey('Unequal', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [Microsoft.Win32.RegistryOptions]::Volatile); $uk.SetValue($hx, 1, [Microsoft.Win32.RegistryValueKind]::DWord); $uk.Close() } " \
    L"else { $wk.SetValue('%s', 1, [Microsoft.Win32.RegistryValueKind]::DWord) }; $wk.Close() }; $vk.Close(); $hk.Close() } " \
    L"catch { $g += ' (this outcome could not be recorded for this boot: ' + $_.Exception.GetType().Name + ')' } }; "
// THE ROUTE'S MARKER FOR A NOTICE NOBODY RECEIVED: gated or failed:transport after the route wrote its once-per-boot
// record, and its shower showed nothing - dom0 was not told and the user was not shown it. The child removes that
// record, still under the claim, when it holds this boot's token as the route left it in this process (read from the
// route's hook or cache, never minted here), so the other program's later call reaches the route. This program's own
// record (QWT_TERMINAL_MARKER, written next) still ends its own calls for the boot; the route's per-boot count keeps
// the attempt, at most one more per program and boot.
#define QWT_ROUTE_RECORD_UNDO                                                                                         \
    L"if (($s -eq 'gated' -or $s -eq 'failed:transport') -and -not $bxw.shown) { try { "                              \
    L"$bt = $QwtNotifyBootStamp; if ($null -eq $bt) { $bt = $QwtNotifyBootCached }; "                                 \
    L"$rp = Join-Path $QwtNotifyStateDir 'wait-for-logon.%s'; $rb = Get-QwtNotifyKv (Read-QwtNotifySmall $rp) 'boot'; " \
    L"if ($null -ne $bt -and $null -ne $rb -and (Test-QwtNotifyBootMatch $rb $bt)) { Remove-Item -LiteralPath $rp -Force -ErrorAction Stop; " \
    L"$g += ' (no window was shown: the route record of this boot is removed, so the other program can still show it)' } } " \
    L"catch { $g += ' (the route record of this boot could not be removed: ' + $_.Exception.GetType().Name + ')' } }; "
#define QWT_DEFAULT_USER_GATE                                                                                        \
    L"$r = [string]$env:QWT_REFUSED_USER; $null = Get-QwtNotifyQubesDbValue '/name'; "                              \
    L"$st = 'failed'; $fw = 'could not be opened'; $du = $null; $h = [IntPtr]::Zero; "                                 \
    L"if (-not ('QwtQdbNotify' -as [type])) { $hf = 'the qubesdb reader type QwtQdbNotify did not compile' } "         \
    L"else { try { $h = [QwtQdbNotify]::qdb_open([IntPtr]::Zero); if ($h -ne [IntPtr]::Zero) { "                      \
    L"$fw = '/default-user and /name could not be read'; $n = [uint32]0; $p = [QwtQdbNotify]::qdb_read($h, '/default-user', [ref]$n); " \
    L"if ($p -ne [IntPtr]::Zero) { $du = [Runtime.InteropServices.Marshal]::PtrToStringAnsi($p, [int]$n); $st = 'value' } " \
    L"elseif ([QwtQdbNotify]::qdb_read($h, '/name', [ref]$n) -ne [IntPtr]::Zero) { $st = 'absent' } } } "            \
    L"catch { $e = $_.Exception; if ($e.InnerException) { $e = $e.InnerException }; $hf = 'qubesdb-client.dll could not be called: ' + $e.GetType().Name } " \
    L"finally { if ($h -ne [IntPtr]::Zero) { try { [QwtQdbNotify]::qdb_close($h) } catch { } } } }; "               \
    L"if ($du) { $du = [Text.Encoding]::UTF8.GetString([Text.Encoding]::Default.GetBytes($du)).TrimEnd([char[]]@(13,10,32)) }; " \
    L"if ($st -eq 'value' -and -not $du) { $st = 'absent' }; "                                                         \
    L"if ($hf) { $go = $false } "                                                                                      \
    L"elseif ($st -eq 'failed') { $go = $false; $q = $true; $g = ' (qubesdb ' + $fw + ': a qubesdb failure is fatal, and no notice is decided from it)' } " /* QUBESDB-FATAL */ \
    L"elseif ($st -eq 'absent') { $go = $false; $a = $true; $g = ' (qubesdb answers and holds no /default-user value: this qube has no default_user to compare with, no notice)' } " \
    L"elseif ($du -ceq $r) { $g = ' (the refused name is this qube default_user)' } "                                 \
    L"else { $go = $false; $g = ' (the refused name is not this qube default_user: the caller named it, no notice)' }; "

void NotifyUserMismatch(const WCHAR *reporter, const WCHAR *refusedUser, const WCHAR *id, const WCHAR *code,
                        const WCHAR *header, const WCHAR *next, const WCHAR *cause)
{
    WCHAR binDir[MAX_PATH] = { 0 };
    WCHAR powershell[MAX_PATH] = { 0 };
    WCHAR commandLine[8192];   // the composed line: about 7450 characters (computed) with the claim, the gate, the
                               // re-read, the shown-window wrapper, the window, the route-record undo and the records
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    // wait-for-logon writes one log a day; qrexec-wrapper writes one per process (qrexec-wrapper-<date>-<time>-<pid>.log).
    const WCHAR *logTail = (wcscmp(reporter, L"wait-for-logon") == 0) ? L".log" : L"-*.log";
    DWORD status;
    DWORD spawnError = ERROR_SUCCESS;
    HRESULT hr;
    BOOL started;
    HKEY key = NULL;
    LONG64 token = 0;
    WCHAR mutexName[96] = { 0 };
    WCHAR guardName[112] = { 0 };
    HANDLE claim = NULL;
    HANDLE guard = NULL;
    HANDLE childHandle = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    DWORD createError;

    // THIS BOOT'S TOKEN, read only (the route and the agent mint it: HKLM NotifyErrBoot, REG_QWORD Token). The first
    // pre-check below compares the route's on-disk record against it; with no token it cannot match, and the route is
    // started and decides. The terminal records need none: their key is volatile (QWT_TERMINAL_MARKER).
    if (refusedUser && RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Invisible Things Lab\\Qubes Tools\\NotifyErrBoot", 0,
                                     KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS)
    {
        DWORD type = 0, cb = sizeof(token);

        if (RegQueryValueExW(key, L"Token", NULL, &type, (LPBYTE)&token, &cb) != ERROR_SUCCESS || type != REG_QWORD ||
            cb != sizeof(token))
            token = 0;
        RegCloseKey(key);
        key = NULL;
    }

    // A BURST STARTS ONE ROUTE, NOT ONE PER CALL, once dom0 has been told: a menu or icon sync on a mismatched qube
    // is many refused calls, and each would start a PowerShell that compiles the qubesdb reader. Only for a refused
    // name (qrexec-wrapper); after a send wait-for-logon starts the route as before and gets the route's own answer.
    if (refusedUser && token != 0 && UserMismatchSentThisBoot(id, token))
    {
        LogInfo("user mismatch: dom0 was already told this boot (the route's record wait-for-logon.%s carries this "
                "boot's token) - the notification route is not started again", id);
        return;
    }
    // This boot's records (QWT_TERMINAL_MARKER, rule R), under the volatile key - no token needed, the key is the boot:
    // the SHARED value named by the id (a window was shown for it, by either program), then, under this program's OWN
    // subkey named by the reporter, the value named by the id and, for a refused name, the one under its Unequal
    // subkey named by the name in hex (case-exact, as the writer names it): an outcome of this program's that sent
    // and showed nothing. Another program's own outcomes are never read here.
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, QWT_TERMINAL_KEY, 0, KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS)
    {
        DWORD stored = 0;
        DWORD type = 0, cb = sizeof(stored);
        BOOL ended = (RegQueryValueExW(key, id, NULL, &type, (LPBYTE)&stored, &cb) == ERROR_SUCCESS &&
                      type == REG_DWORD && cb == sizeof(stored) && stored == 1);
        HKEY own = NULL;

        if (!ended && RegOpenKeyExW(key, reporter, 0, KEY_READ | KEY_WOW64_64KEY, &own) == ERROR_SUCCESS)
        {
            HKEY unequal = NULL;
            WCHAR hexName[4 * 256 + 1] = { 0 };
            size_t cch = refusedUser ? wcslen(refusedUser) : 0;

            stored = 0;
            cb = sizeof(stored);
            ended = (RegQueryValueExW(own, id, NULL, &type, (LPBYTE)&stored, &cb) == ERROR_SUCCESS &&
                     type == REG_DWORD && cb == sizeof(stored) && stored == 1);
            if (!ended && refusedUser && cch <= 256 &&
                RegOpenKeyExW(own, L"Unequal", 0, KEY_READ | KEY_WOW64_64KEY, &unequal) == ERROR_SUCCESS)
            {
                for (size_t i = 0; i < cch; i++)
                    StringCchPrintfW(hexName + 4 * i, 5, L"%04x", (unsigned)refusedUser[i]);
                stored = 0;
                cb = sizeof(stored);
                ended = (RegQueryValueExW(unequal, hexName, NULL, &type, (LPBYTE)&stored, &cb) == ERROR_SUCCESS &&
                         type == REG_DWORD && cb == sizeof(stored) && stored == 1);
                RegCloseKey(unequal);
            }
            RegCloseKey(own);
        }
        RegCloseKey(key);
        key = NULL;
        if (ended)
        {
            LogInfo("user mismatch: this boot's records end the notice wait-for-logon.%s - a window was shown for it, or "
                    "this program's own process for it, or for this name, ended sending nothing "
                    "(HKLM\\SOFTWARE\\Invisible Things Lab\\Qubes Tools\\UserMismatchNotify; its outcome is in "
                    "wait-for-logon-notify-<date>.log) - the notification route is not started again", id);
            return;
        }
    }

    hr = StringCchPrintfW(commandLine, RTL_NUMBER_OF(commandLine),
        L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \""
        L"try { . .\\log.ps1; $QwtNotifyLog = { param($m) $null = Write-QwtLogLine I $m -Module 'wait-for-logon-notify' } } catch { }; "
        L"$s = 'unavailable:helper-absent'; $g = ''; $m = $null; $held = $false; $q = $false; $a = $false; $hf = ''; $bxw = @{ shown = $false }; "
        // THE CLAIM: one sender at a time per id, around Send-QwtError, so the route's marker read (:423) and write
        // (:437) are never interleaved by a second sender. No timeout: a waiter waits for the holder. The C side made
        // the object and handed this process a handle to it, so it is OPENED, never created here; one that cannot be
        // opened is failed:claim and no send (fail closed, a0a2fc2 audit F1).
        L"try { $m = [Threading.Mutex]::OpenExisting('" QWT_NOTIFY_MUTEX_PREFIX L"%s', [Security.AccessControl.MutexRights]'Synchronize, Modify') } catch { $m = $null }; "
        L"try { "
        L"if (Test-Path -LiteralPath .\\qwt-notify-error.ps1) { try { . .\\qwt-notify-error.ps1; "
        // THE SHOWN WINDOW (the coordinator's call, 2026-11-28, under rule R: the shared record holds only an outcome
        // the user was shown). The route says whether its window was shown only in its log ("could NOT be shown"), so
        // the notice wraps the route's own shower hook, which the route lets a caller override after dot-sourcing it:
        // the route's shower still shows the window, its answer goes back to the route unchanged, and a true answer is
        // noted in $bxw. A window the shower could not show (no console session, a shower that failed or threw), or
        // one never shown (a text the redactor refused), leaves it unset, and the record is then this program's own.
        L"$bxs = $QwtNotifyBoxShower; $QwtNotifyBoxShower = { param($hh, $tt) $bv = [bool](& $bxs $hh $tt); if ($bv) { $bxw.shown = $true }; $bv }; "
        L"$ev = 'the %s log'; try { $ev = Join-Path (Get-QwtLogDir) ('%s-' + (Get-Date -Format yyyyMMdd) + '%s') } catch { }; "
        L"$go = $true; %s"
        L"if ($go -and -not $m) { $s = 'failed:claim (the notice mutex could not be opened)' } "
        L"elseif ($go) { try { $held = $m.WaitOne() } catch [Threading.AbandonedMutexException] { $held = $true }; "
        // THE RE-READ (the coordinator's call, 2026-11-28, on the owner's order for notices, 2026-11-24: «if it is lost
        // or double it is not tolerated»). A process can be started while another for its id is in flight - the C
        // pre-check ran before the holder wrote its record, and wait-for-logon has no in-flight guard - and it waits
        // above. Once it HOLDS the claim it reads this boot's records again, after the acquire so that no holder's
        // write can fall between the read and the send, with the C pre-check's names and test: the shared value named
        // by the id, then the one under this program's own subkey, each a REG_DWORD 1. One that now ends the notice
        // sends nothing: suppressed:recorded, an INFO outcome, not a record itself. A read that throws is said in the
        // outcome line and the send goes on, as the C pre-check goes on for a key it cannot open.
        L"$ro = $false; try { $hk = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64); "
        L"$vk = $hk.OpenSubKey('" QWT_TERMINAL_KEY L"'); if ($vk) { $x = $vk.GetValue('%s'); $ro = ($x -is [int] -and $x -eq 1); "
        L"if (-not $ro) { $wk = $vk.OpenSubKey('%s'); if ($wk) { $x = $wk.GetValue('%s'); $ro = ($x -is [int] -and $x -eq 1); $wk.Close() } }; $vk.Close() }; $hk.Close() } "
        L"catch { $g += ' (the records could not be read again: ' + $_.Exception.GetType().Name + ')' }; "
        L"if ($ro) { $s = 'suppressed:recorded'; $g += ' (the records of this boot, read again once the claim was held, end the notice)' } else { "
        L"$hd = '%s'; $nx = '%s'; $cs = '%s'; "
        L"$tc = Format-QwtNotifyTechLine -Subject '%s.exe' -Code '%s' -Count 'reported once per boot' -Evidence $ev; "
        L"$s = Send-QwtError -Component 'wait-for-logon' -Id '%s' -Severity ACTION -Header $hd -Next $nx -Cause $cs -Tech $tc; "
        // THE ROUTE'S INTERNAL CATCH shows no window (QWT_TERMINAL_MARKER above): its once-log record for it, set only
        // there, says it ran, and the notice then shows the route's window itself, with the route's own calls. A text
        // the redactor refuses shows nothing, and the record is then this program's own (THE SHOWN WINDOW above).
        L"if ($s -eq 'failed:transport' -and $QwtNotifyLogged['internal']) { $tx = Format-QwtNotifyText -Header $hd -Next $nx -Cause $cs -Tech $tc; "
        L"$rr = Get-QwtNotifyRedactReason $tx; if ($rr) { $g += ' (the route failed internally, and its text is refused for the window: ' + $rr + ')' } "
        L"else { Show-QwtErrorWindowOnce -Component 'wait-for-logon' -Id '%s' -Header $hd -Text $tx -Why 'the route failed internally' } } } "
        L"} elseif ($hf) { $s = 'failed:helper ' + $hf } elseif ($q) { $s = 'failed:qubesdb' } elseif ($a) { $s = 'not-sent:no-default-user' } else { $s = 'not-sent:unequal' } "
        L"} catch { $s = 'failed: ' + $_.Exception.Message } }; "
        QWT_ROUTE_RECORD_UNDO
        QWT_TERMINAL_MARKER
        L"} finally { if ($held) { try { $m.ReleaseMutex() } catch { } } }; "
        L"$lv = 'I'; $tail = ''; if ($s -ne 'send' -and $s -ne 'suppressed:duplicate' -and $s -ne 'suppressed:recorded' -and $s -ne 'not-sent:unequal' -and $s -ne 'not-sent:no-default-user') { $lv = 'E'; $tail = ' - dom0 was NOT notified of the user mismatch; the %s log carries it' }; "
        L"try { $null = Write-QwtLogLine $lv ('dom0 notification wait-for-logon.%s from %s: ' + $s + $g + $tail) -Module 'wait-for-logon-notify' } catch { }; "
        L"if ($q) { exit 1 }\"",
        id, reporter, reporter, logTail, refusedUser ? QWT_DEFAULT_USER_GATE : L"", id, reporter, id, header, next, cause,
        reporter, code, id, id, id, id, reporter, id, reporter, id, reporter);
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
    // THE CLAIM AND THE IN-FLIGHT GUARD (QWT_NOTIFY_MUTEX_PREFIX above), created immediately before the spawn so that
    // no return below leaves one open, with the explicit DACL. FAIL CLOSED (a0a2fc2 audit F1): an object that cannot
    // be created or opened is an E line and no spawn - never a process that runs unguarded.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(QWT_NOTIFY_MUTEX_SDDL, SDDL_REVISION_1, &sd, NULL))
    {
        win_perror("ConvertStringSecurityDescriptorToSecurityDescriptor(notice mutex) - dom0 is NOT notified of the "
                   "user mismatch");
        return;
    }
    sa.lpSecurityDescriptor = sd;
    if (FAILED(StringCchPrintfW(mutexName, RTL_NUMBER_OF(mutexName), QWT_NOTIFY_MUTEX_PREFIX L"%s", id)))
    {
        LogError("the notice mutex name for '%s' does not fit its buffer - dom0 is NOT notified of the user mismatch", id);
        goto cleanup;
    }
    claim = CreateMutexW(&sa, FALSE, mutexName);
    if (!claim)
    {
        LogError("the notice claim %s cannot be created or opened (error %lu) - fail closed: dom0 is NOT notified of "
                 "the user mismatch", mutexName, GetLastError());
        goto cleanup;
    }
    if (refusedUser)
    {
        UINT32 fnv = 2166136261u;   // FNV-1a over the name's UTF-16 units: one guard per name, nothing read back

        for (const WCHAR *c = refusedUser; *c; c++)
        {
            fnv ^= (UINT32)*c;
            fnv *= 16777619u;
        }
        if (FAILED(StringCchPrintfW(guardName, RTL_NUMBER_OF(guardName), L"%s.n%08x", mutexName, fnv)))
        {
            LogError("the in-flight guard name for '%s' does not fit its buffer - dom0 is NOT notified of the user "
                     "mismatch", id);
            goto cleanup;
        }
        guard = CreateMutexW(&sa, FALSE, guardName);
        createError = GetLastError();
        if (!guard)
        {
            LogError("the in-flight guard %s cannot be created or opened (error %lu) - fail closed: dom0 is NOT "
                     "notified of the user mismatch", guardName, createError);
            goto cleanup;
        }
        if (createError == ERROR_ALREADY_EXISTS)
        {
            LogInfo("user mismatch: a notice process for wait-for-logon.%s and this name is already running (Global "
                    "mutex %s) - the notification route is not started again", id, guardName);
            goto cleanup;
        }
    }
    // The refused name reaches the detached process ONLY as an environment variable it inherits: it comes from dom0
    // or another qube, so it must never become text of the -Command line. Set for this one CreateProcess and cleared.
    if (refusedUser && !SetEnvironmentVariableW(QWT_REFUSED_USER_ENV, refusedUser))
    {
        win_perror("SetEnvironmentVariable(QWT_REFUSED_USER) - dom0 is NOT notified of the user mismatch");
        goto cleanup;
    }
    // Suspended, so both objects are in the child before it can run and end.
    started = CreateProcessW(powershell, commandLine, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL,
                             binDir, &si, &pi);
    if (!started)
        spawnError = GetLastError();   // saved before SetEnvironmentVariable below can overwrite it (audit F6)
    if (refusedUser)
        SetEnvironmentVariableW(QWT_REFUSED_USER_ENV, NULL);
    if (!started)
    {
        win_perror2(spawnError, "CreateProcess(powershell) - dom0 is NOT notified of the user mismatch");
        goto cleanup;
    }
    // A child that cannot be handed both objects, or cannot be resumed, is terminated: left suspended it would hold
    // the in-flight guard for the rest of the boot, and without the claim it would find nothing to open (F5).
    if (!DuplicateHandle(GetCurrentProcess(), claim, pi.hProcess, &childHandle, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
        (guard && !DuplicateHandle(GetCurrentProcess(), guard, pi.hProcess, &childHandle, 0, FALSE,
                                   DUPLICATE_SAME_ACCESS)) ||
        ResumeThread(pi.hThread) == (DWORD)-1)
    {
        LogError("the notice process (powershell pid %lu) could not be handed its mutexes or resumed (error %lu) - it "
                 "is terminated, and dom0 is NOT notified of the user mismatch", pi.dwProcessId, GetLastError());
        TerminateProcess(pi.hProcess, 1);
    }
    else
    {
        LogInfo("user mismatch: the dom0 notification route started (powershell pid %lu, not waited for; "
                "its outcome goes to wait-for-logon-notify-<date>.log)", pi.dwProcessId);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

cleanup:
    if (guard)
        CloseHandle(guard);
    if (claim)
        CloseHandle(claim);
    LocalFree(sd);
}
