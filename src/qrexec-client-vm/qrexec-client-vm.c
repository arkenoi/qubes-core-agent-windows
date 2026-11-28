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

// This program is used to trigger qrexec services in remote domains.
// It connects to local qrexec agent and sends it:
// the protocol v4 request described in qrexec-agent/qrexec-v4.h: magic, target domain, full service name
// (variable length), then user name and local handler command line (WCHARs), each size-prefixed.
// Local handler will be launched as the local endpoint for the triggered service.

#include <windows.h>
#include <strsafe.h>

#include <qrexec.h>
#include <log.h>
#include <qubes-io.h>
#include <utf8-conv.h>
#include <pipe-server.h>
#include <exec.h>
#include "../qrexec-agent/qrexec-v4.h"

int wmain(int argc, WCHAR *argv[])
{
    UNREFERENCED_PARAMETER(argc);

    HANDLE readPipe, writePipe;
    PWSTR pipeName = L"\\\\.\\pipe\\qrexec_trigger"; // FIXME hardcoded path
    char targetDomain[64] = { 0 };
    char *serviceNameUtf8 = NULL;
    size_t serviceNameSize = 0;
    UINT32 magic = QREXEC_CLIENT_PIPE_MAGIC_V4;
    ULONG status;
    char* argumentUtf8;
    HRESULT hresult;
    size_t size;
    PWSTR domainName, serviceName, userName, commandLine;

    domainName = GetArgument();
    serviceName = GetArgument();
    userName = GetArgument();
    commandLine = GetArgument();

    if (!domainName || !serviceName || !userName || !commandLine)
    {
        LogError("Usage: %s domain name%cqrexec service name%clocal user name%clocal program [local program arguments]\n",
            argv[0], QUBES_ARGUMENT_SEPARATOR, QUBES_ARGUMENT_SEPARATOR, QUBES_ARGUMENT_SEPARATOR);
        return ERROR_INVALID_PARAMETER;
    }

    LogDebug("domain '%s', service '%s', user '%s', local command '%s'",
        domainName, serviceName, userName, commandLine);

    // Prepare the parameter structure containing the first two arguments.
    argumentUtf8 = NULL;
    status = ConvertUTF16ToUTF8Static(serviceName, &argumentUtf8, NULL);
    if (ERROR_SUCCESS != status)
        return win_perror2(status, "ConvertUTF16ToUTF8Static(serviceName)");

    // v4: the full service name (with its +argument), up to upstream's limit - no longer cut to 63 characters.
    // Copied out at once: the conversion buffer is static and the next conversion reuses it.
    serviceNameSize = strlen(argumentUtf8) + 1;
    if (serviceNameSize > MAX_SERVICE_NAME_LEN_V4)
    {
        LogError("service name is %Iu bytes, the protocol limit is %u", serviceNameSize, MAX_SERVICE_NAME_LEN_V4);
        return ERROR_INVALID_PARAMETER;
    }
    serviceNameUtf8 = malloc(serviceNameSize);
    if (!serviceNameUtf8)
        return ERROR_OUTOFMEMORY;
    CopyMemory(serviceNameUtf8, argumentUtf8, serviceNameSize);

    argumentUtf8 = NULL;

    status = ConvertUTF16ToUTF8Static(domainName, &argumentUtf8, NULL);
    if (ERROR_SUCCESS != status)
        return win_perror2(status, "ConvertUTF16ToUTF8Static(domainName)");

    hresult = StringCchCopyA(targetDomain, sizeof(targetDomain), argumentUtf8);
    if (FAILED(hresult))
        return win_perror2(hresult, "StringCchCopyA(target domain)");

    argumentUtf8 = NULL;

    LogDebug("Connecting to qrexec-agent");

    if (ERROR_SUCCESS != QpsConnect(pipeName, &readPipe, &writePipe))
        return (int)win_perror("open agent pipe");

    // readPipe stays open until the agent is done with the request (below).
    LogDebug("Sending the parameters to qrexec-agent");

    if (!QioWriteBuffer(writePipe, &magic, sizeof(magic)))
        return win_perror("write request magic to agent");

    if (!QioWriteBuffer(writePipe, targetDomain, sizeof(targetDomain)))
        return win_perror("write target domain to agent");

    if (!QioWriteBuffer(writePipe, &serviceNameSize, sizeof(serviceNameSize)))
        return win_perror("write service name size to agent");

    if (!QioWriteBuffer(writePipe, serviceNameUtf8, (DWORD)serviceNameSize))
        return win_perror("write service name to agent");
    free(serviceNameUtf8);

    size = (wcslen(userName) + 1) * sizeof(WCHAR);
    if (!QioWriteBuffer(writePipe, &size, sizeof(size)))
        return win_perror("write user name size to agent");

    if (!QioWriteBuffer(writePipe, userName, (DWORD)size))
        return win_perror("write user name to agent");

    size = (wcslen(commandLine) + 1) * sizeof(WCHAR);
    if (!QioWriteBuffer(writePipe, &size, sizeof(size)))
        return win_perror("write command size to agent");

    if (!QioWriteBuffer(writePipe, commandLine, (DWORD)size))
        return win_perror("write command to agent");

    // STILL CONNECTED WHILE THE AGENT TAKES WHO WE ARE (fix A, ADR-qrexec 7.2). The agent runs this call's program on
    // our own token, which its pipe server takes at its first read from writePipe's pipe - and a pipe server gets its
    // client's security context only from data it has read, while that client is connected. Closing at once, as this
    // used to, could leave the agent's first read after our exit, and the call refused. So both handles stay open
    // until the agent has read the whole request and disconnected us: it closes its end of readPipe then (also when
    // it refuses the request or drops us), and that ends this read. The agent writes nothing on that pipe.
    {
        BYTE ignored;
        DWORD got = 0;

        while (ReadFile(readPipe, &ignored, sizeof(ignored), &got, NULL) && got > 0)
            ;
    }
    CloseHandle(writePipe);
    CloseHandle(readPipe);

    LogVerbose("exiting");

    return ERROR_SUCCESS;
}
