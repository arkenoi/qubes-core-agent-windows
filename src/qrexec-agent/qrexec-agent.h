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

#include <qrexec.h>
#include "qrexec-v4.h"

#define SERVICE_NAME                    L"QrexecAgent"
// The compiled-in default password is GONE. It was L"userpass", it never matched the account
// our installer creates, and even with the right password the only consumer returned
// ERROR_NOT_SUPPORTED because granting a fresh logon session access to the interactive desktop
// was never implemented. A user-context service now reuses the console session or fails saying so.

#define REG_CONFIG_AUTOSTART_VALUE      L"Autostart"

#define	TRIGGER_PIPE_NAME               L"\\\\.\\pipe\\qrexec_trigger"

#define VCHAN_BUFFER_SIZE 65536

// Make sure this matches the installer. TODO: remove hardcoded value from the installer and here
#define PRIVATE_VOLUME_ROOT  L"Q:\\"

// Directories to be searched for RPC service definitions and handlers.
// Global configuration is under QWT installation dir.
// Overrides can be placed under the root directory of the private volume.
#define QREXEC_RPC_DEFINITION_DIR  L"qubes-rpc"
#define QREXEC_RPC_HANDLER_DIR     L"qubes-rpc-services"

// The service's own exit code for its one self-end per boot after the trigger pipe failed mid-session:
// the SCM restarts it and writes a 7024 carrying this code (windows-utils SvcSetState reports the
// customer range as service-specific). It belongs to the family of the GUI watchdog's QGA_SVC_EXIT_*.
#define QREXEC_SVC_EXIT_PIPE_RECOVERY 0x20514720UL

// The longest the at-boot power-off waits for the PV console to take the ERROR lines that say why
// (docs/ADR-logging.md, 2026-12-02 item 6). Never unbounded (owner 2026-12-02).
#define QREXEC_POWEROFF_CONSOLE_WAIT_MS 10000

// The longest the at-boot power-off waits for its notice call to end (design §34). A choice, not a measurement:
// notifhost's own bounds add up to about 88 s from dom0's data-client connect, and this leaves room for the connect.
#define QREXEC_POWEROFF_CALL_WAIT_MS 120000

// THE PER-BOOT KEY K (design §4). Volatile: Windows discards it at shutdown and never writes it to disk. Under
// HKLM, KEY_WOW64_64KEY, written by LocalSystem only. The agent creates it at its hello; the installer creates it at
// every stage entry, so a hello during an install is not the boot's first. notifhost reads and deletes values in it:
// these names are a contract shared with notifhost.cpp and the installer.
#define QREXEC_HELLO_BOOT_KEY      L"SOFTWARE\\Invisible Things Lab\\Qubes Tools\\QrexecHelloThisBoot"
#define QREXEC_HELLO_BOOT_SUBKEY   L"QrexecHelloThisBoot"  // K under REG_CONFIG_KEY: only K is volatile
#define QREXEC_HELLO_KEY_BOOT      L"Boot"      // QWORD: this boot's mark, written by K's creator
#define QREXEC_HELLO_KEY_TOLD      L"Told"      // DWORD: the failure going on now has been taken in hand
#define QREXEC_HELLO_KEY_RESTARTED L"Restarted" // DWORD: the boot's one restart is used; 2 = its notice was not shown, 1 = may have been (§26.1)
#define QREXEC_HELLO_KEY_ATTEMPT   L"Attempt"   // QWORD: this attempt's notice may have been shown in this boot
#define QREXEC_HELLO_KEY_ACKED     L"Acked"     // QWORD: the record of this attempt was acknowledged in this boot
#define QREXEC_HELLO_KEY_ATTEMPT_UNKEPT L"AttemptUnkept" // QWORD: an unkept send's attempt, only for its power-off evidence
#define QREXEC_HELLO_KEY_UNKEPT    L"Unkept"    // REG_SZ: the record line when no record can be kept; deleted on dom0's ack
// Non-volatile, under REG_CONFIG_KEY: set by the installer while a stage resumes after a reboot (O5). The hello that
// finds it is not at boot, and deletes it.
#define QREXEC_INSTALL_RESUME_VALUE L"QrexecInstallResume"

// THE RECORD (design §5, §29): one fixed-length line telling a later boot about a pipe failure whose notice was not
// acknowledged. Its directory is created by the agent, owned by LocalSystem with a protected DACL, directly under the
// private volume's root; anything there that is not a SYSTEM-owned directory is foreign and never used. Every write
// goes through the temp file and a replacing move. Shared with notifhost.cpp, which deletes the record on dom0's ack.
#define PIPE_FAILURE_STATE_DIR   L"Q:\\Qubes State"
#define PIPE_FAILURE_RECORD      L"Q:\\Qubes State\\qrexec-pipe-failure.txt"
#define PIPE_FAILURE_RECORD_TMP  L"Q:\\Qubes State\\qrexec-pipe-failure.tmp"
#define PIPE_FAILURE_RECORD_SDDL L"O:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)"
// QWTPIPEFAIL2 name=<31> boot=<16 hex> first=<YYYY-MM-DD HH:MM> last=<YYYY-MM-DD HH:MM> step=<1 digit> error=<8 hex>\r\n
#define PIPE_FAILURE_RECORD_SIZE 140

// received from qrexec-client-vm
typedef struct _SERVICE_REQUEST
{
    LIST_ENTRY ListEntry;
    struct service_params RequestId; // assigned here, echoed back by the daemon in MSG_SERVICE_CONNECT/REFUSED
    char TargetDomain[64];           // NUL-terminated
    char *ServiceName;               // NUL-terminated UTF-8, variable length (protocol v4)
    PWSTR UserName; // user name for the service handler
    PWSTR CommandLine; // executable that will be the local service endpoint
    // Who opened the request's pipe (fix A, ADR-qrexec 7.2). A LocalSystem caller keeps UserName's meaning; any other
    // caller's program runs on CallerToken, a primary token of its own, and its UserName is only logged.
    BOOL CallerIsLocalSystem;
    HANDLE CallerToken; // NULL for a LocalSystem caller
} SERVICE_REQUEST, *PSERVICE_REQUEST;
