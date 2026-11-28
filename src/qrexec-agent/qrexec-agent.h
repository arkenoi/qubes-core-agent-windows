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
