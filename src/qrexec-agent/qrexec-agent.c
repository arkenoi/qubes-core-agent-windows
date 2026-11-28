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
#include <stdlib.h>
#include <lmcons.h>
#include <shlwapi.h>
#include <assert.h>
#include <crtdbg.h>
#include <PathCch.h>
#include <strsafe.h>
#include <sddl.h>

#include "qrexec-agent.h"

#include <qrexec.h>
#include <libvchan.h>
#include <qubesdb-client.h>

#include <config.h>
#include <log.h>
#include <service.h>
#include <vchan-common.h>
#include <getopt.h>
#include <exec.h>
#include <utf8-conv.h>
#include <pipe-server.h>
#include <qubes-io.h>
#include <list.h>

libvchan_t* g_DaemonVchan;

// ROOM IN THE DAEMON SEND RING, SIGNALLED BY THE MAIN LOOP. Auto-reset, created before the vchan and
// never closed (the service's process exits), so a sender never waits on a handle another thread can
// close. Same change, same reason, as qrexec-wrapper.c's g_VchanRoomEvent - see the comment there.
//
// Short version: libvchan_fd_for_select hands back the vchan's OWN event, which is auto-reset and so
// releases exactly ONE waiter, and it carries incoming data, the daemon's consume and the close all
// on one object. With senders waiting on it directly - the pipe-server threads, the trigger path and
// the hello - the main loop takes wakes meant for them and hands nothing back. Only the main loop
// waits on it now; senders wait here. Auto-reset is required: a manual-reset event nobody resets
// stays signalled and a sender would wake, find no room and spin.
//
// WHICH SENDS GET A RELAY AND WHICH DO NOT, because only a reader that is actually reading can
// relay. PipeClientThread's trigger send (:1945) runs on its own thread and does get one. The other
// two run ON THE MAIN LOOP'S OWN THREAD - VchanSendHello from the daemon-connect arm (:1618) and
// release_connection's MSG_CONNECTION_TERMINATED (:1683) - so while either is blocked the main loop
// is not waiting on the vchan and nothing can signal this event. Those two now always run to a slice
// where the vchan's event could previously have woken them: a latency REGRESSION for them, accepted
// deliberately. Both are a few bytes sent once on a 65536-byte ring, neither has been observed to
// stall, and the fix is bounded by the slice. Teaching a sender to recognise that it is itself the
// reader thread and re-add the vchan's event to its wait set only then is the alternative, and is
// not worth the machinery in a path that has produced two regressions in a week.
static HANDLE g_VchanRoomEvent = NULL;

// Set by the trigger pipe's accept loop (QpsMainLoopEx) once the pipe exists. The hello branch of
// WatchForEvents resumes that loop and waits for this before it starts advertise-tools, whose
// qrexec-client-vm opens the pipe: without the wait that open could arrive first and fail with
// "not found", and the gui-only advertise or qubes.NotifyTools would be lost for the boot
// (AUDIT-qrexec #16/#6, found by its audit).
static HANDLE g_TriggerPipeListening = NULL;

CRITICAL_SECTION g_DaemonCriticalSection;
CRITICAL_SECTION g_RequestCriticalSection;
SRWLOCK g_ConnectionsHandlesLock;

LIST_ENTRY g_RequestList; // pending service requests (local)
// Pipe threads run concurrently (one per qrexec-client-vm connection): ids come from InterlockedIncrement, so two
// simultaneous requests can never share one (replies are matched by id).
volatile LONG g_RequestId = 0;

#ifdef _DEBUG
void DumpRequestList(void)
{
    PLIST_ENTRY entry;

    LogDebug("Dumping requests");
    EnterCriticalSection(&g_RequestCriticalSection);
    entry = g_RequestList.Flink;
    while (entry != &g_RequestList)
    {
        PSERVICE_REQUEST context = (PSERVICE_REQUEST)CONTAINING_RECORD(entry, SERVICE_REQUEST, ListEntry);
        LogDebug("request %S, service %S, domain %S, user %s, cmd %s",
            context->RequestId.ident, context->ServiceName,
            context->TargetDomain, context->UserName, context->CommandLine);
        entry = entry->Flink;
    }
    LeaveCriticalSection(&g_RequestCriticalSection);
}
#endif

struct _connection_info
{
    HANDLE handle;
    int connect_domain;
    int connect_port;
};

// args for pipe client threads
struct CLIENT_CONTEXT
{
    PIPE_SERVER server;
    LONGLONG id;
};

#define MAX_FDS 128
// Windowed-wait tuning. CONN_WAIT_WINDOW_MS is used ONLY when the live connection count exceeds
// the MAXIMUM_WAIT_OBJECTS limit, so the ordinary path keeps its INFINITE wait and costs nothing.
#define CONN_WAIT_WINDOW_MS                 200
#define CONN_WAIT_FAILURE_BACKOFF_MS        50
#define CONN_WAIT_MAX_CONSECUTIVE_FAILURES  200
// Log throttles. Both states below recur every few tens of milliseconds, and the log sweep is a
// release gate that counts warning and error lines - an unthrottled report fails it by itself.
#define CONN_WAIT_WINDOW_LOG_EVERY          150
#define CONN_WAIT_FAILURE_LOG_EVERY         50
static struct _connection_info connection_info[MAX_FDS];

// QdbDaemon reports RUNNING to the SCM before it has its vchan (db-daemon.c: "vchan is
// initialized later, after the service starts and reports to the OS") and only creates its
// client pipe after the full dom0 sync, which it is allowed 5 minutes to reach
// (VchanInitClient(..., 5 * 60 * 1000)). The SCM dependency therefore orders process start,
// not readiness, and QrexecAgent is launched at t~1s against a peer that may not answer until
// t=90s or later on a slow xeniface/xenbus boot. The old 60-second cap here gave up first and
// left the guest Running with no qrexec for the life of the boot. Cover the daemon's whole
// connect window plus its post-connect sync.
#define QDB_WAIT_TIMEOUT_MS ((5 * 60 + 60) * 1000)

// THE WHOLE RETRY LOOP, on one thread, so the waiter below can give up on a qdb_open that never
// returns. ONE thread for the entire wait, not one per attempt: the retry cadence and the deadline
// belong to the thread, so the waiter's own timeout fires ONLY when a call is genuinely stuck, and
// a slow boot does not create a thread a second for six minutes.
// The context is heap-allocated because in the one case where the thread cannot be reclaimed it
// outlives the waiter and writes `handle` into it. Every other path frees it.
struct QDB_OPEN_CALL
{
    HANDLE stopEvent;       // the service stop event, so a shutdown is never held up
    ULONGLONG deadline;     // GetTickCount64() past which this thread gives up by itself
    qdb_handle_t handle;    // written by the thread, read by the waiter after the thread signals
};

static DWORD WINAPI QdbOpenThread(PVOID param)
{
    struct QDB_OPEN_CALL* call = (struct QDB_OPEN_CALL*)param;

    while (GetTickCount64() < call->deadline)
    {
        qdb_handle_t qdb = qdb_open(NULL);

        if (qdb != NULL)
        {
            call->handle = qdb;
            return ERROR_SUCCESS;
        }

        // A multi-minute wait must not hold up a stop request (shutdown), so wait on the stop
        // event instead of sleeping. Unchanged from the inline loop this replaces.
        if (WaitForSingleObject(call->stopEvent, 1000) == WAIT_OBJECT_0)
            return ERROR_CANCELLED;
    }

    return ERROR_TIMEOUT;
}

/**
 * @brief Wait for qubesdb service to start.
 * @param stopEvent Service stop event; the wait aborts when it is signaled.
 * @return ERROR_SUCCESS if a connection could be opened, ERROR_CANCELLED if the service
 *         was asked to stop while waiting, ERROR_TIMEOUT if qubesdb never answered.
 */
// THE BOUND HAS TO COVER THE CALL, NOT ONLY THE GAPS BETWEEN CALLS. This loop used to call
// qdb_open() inline, so QDB_WAIT_TIMEOUT_MS was tested only between calls and an invocation that
// never returned was never interrupted - the documented "ERROR_TIMEOUT if qubesdb never answered"
// could not happen. MEASURED 2026-10-24 on win11r-sup, one qdb_open per leg in a child process
// stamping its own file: daemon running -> returned in 184 ms (and 338/148/67 ms on repeats);
// daemon ABSENT (service Stopped, process gone) -> returned NULL in 156 ms; daemon ALIVE BUT NOT
// ANSWERING (process suspended, its client pipe still there with nobody servicing it) -> did NOT
// return within 90 s, stamped 87063 ms, and came back 67 ms after the resume. So the old bound
// worked in exactly the case it was written for - the boot-order case in the comment above the
// constant, where the pipe does not exist yet and the call fails fast - and was inert in the one
// that matters: supervision cell L10 held the daemon suspended for 421 s against a 360 s bound and
// the service start simply stopped there. Instance pid 7840 logged its QWTBIRTH at 21:49:35.217
// and then nothing at all until 21:56:37.183, one second after the resume, with no timeout line.
// The guest sat in SERVICE_RUNNING (the SCM state is reported before this worker runs) with no
// qrexec at all, nothing logged at W or E, and none of the installer's failure actions could fire
// because nothing had failed. qdb_open is stock qubesdb client code with no timeout of its own, so
// the bound lives here. Jev: thread-with-bound 0.89, ours-to-fix 0.70 (scratchpad/jev-qdbbound-*).
//
// AND IT IS THE SIMPLEST SHAPE THAT DOES THAT, deliberately. A first cut also called
// CancelSynchronousIo on the stuck thread, waited a grace period for it to unwind and mapped its
// exit code, so that every path reclaimed what it allocated: 103 code lines against this one's 86
// and the original's 28. Asked whether that was overengineered, Jev said yes (0.64), rated the
// cancel's value at exactly chance (0.50) and named this shape - one thread owning the retry loop
// and its own deadline, with the one stuck case abandoned - as the simplest sufficient design
// (0.43, against 0.24 for the cancelling version). scratchpad/jev-qdbsimple-out.json. What is NOT
// simplified away: the WAIT_FAILED branch, because reporting a bad handle as a qubesdb timeout
// would name the wrong cause, and the thread's own deadline, because without it a thread the
// waiter has given up on would spin for the life of the process.
static DWORD WaitForQdb(HANDLE stopEvent)
{
    ULONGLONG start = GetTickCount64();
    struct QDB_OPEN_CALL* call;
    HANDLE thread;
    HANDLE waits[2];
    DWORD waited;
    DWORD threadStatus;
    DWORD grace;
    qdb_handle_t qdb;

    LogDebug("start");
    call = (struct QDB_OPEN_CALL*)malloc(sizeof(struct QDB_OPEN_CALL));
    if (!call)
        return win_perror2(ERROR_OUTOFMEMORY, "allocating the qdb_open call context");

    // THE THREAD GIVES UP SLIGHTLY BEFORE THE WAITER DOES, so the TOTAL bound stays exactly
    // QDB_WAIT_TIMEOUT_MS. Waiting the full budget here and giving the thread the same deadline
    // would have made the two race, and the waiter wins: every ordinary no-daemon-yet wait would
    // then come out of the "stuck" branch and be logged as a daemon that is running but not
    // answering, which is a different fact. Adding a grace to the WAITER instead would stretch the
    // documented 360 s to 362 s - a changed timeout, which this fix is not allowed to be. So the
    // head start goes to the thread. It is a quarter of the budget at most, which keeps a
    // small-budget build (the offline test redefines it to 1500 ms) from underflowing.
    grace = QDB_WAIT_TIMEOUT_MS / 4 < 2000 ? QDB_WAIT_TIMEOUT_MS / 4 : 2000;
    call->stopEvent = stopEvent;
    call->deadline = start + QDB_WAIT_TIMEOUT_MS - grace;
    call->handle = NULL;

    thread = CreateThread(NULL, 0, QdbOpenThread, call, 0, NULL);
    if (!thread)
    {
        DWORD status = GetLastError();

        free(call);
        return win_perror2(status, "CreateThread(qdb_open)");
    }

    // The thread owns the retry cadence AND its own (earlier) deadline, so it normally ends by
    // itself - with a handle, with ERROR_CANCELLED on a stop, or with ERROR_TIMEOUT. That head
    // start is what makes this wait's own expiry mean one specific thing: a qdb_open that is
    // genuinely stuck. This is the only bound the caller ever experiences, and it is the
    // documented one, unchanged.
    waits[0] = stopEvent;
    waits[1] = thread;
    waited = WaitForMultipleObjects(2, waits, FALSE, QDB_WAIT_TIMEOUT_MS);

    if (waited == WAIT_OBJECT_0 + 1)
    {
        // The thread ended: its own outcome decides, and nothing is left behind.
        if (!GetExitCodeThread(thread, &threadStatus))
            threadStatus = ERROR_TIMEOUT;
        qdb = call->handle;
        CloseHandle(thread);
        free(call);

        if (qdb != NULL)
        {
            qdb_close(qdb);
            LogDebug("qdb is running after %I64u ms", GetTickCount64() - start);
            return ERROR_SUCCESS;
        }
        if (threadStatus == ERROR_CANCELLED)
        {
            LogDebug("stop requested while waiting for qdb");
            return ERROR_CANCELLED;
        }
        LogError("timed out after %u ms: connect to qdb server", QDB_WAIT_TIMEOUT_MS);
        return ERROR_TIMEOUT;
    }

    if (waited == WAIT_FAILED)
    {
        // Not a qubesdb fact at all, so it is not reported as a timeout: say what failed.
        DWORD status = GetLastError();

        CloseHandle(thread);
        return win_perror2(status, "WaitForMultipleObjects(qdb_open, stop)");
    }

    // A stop request, or a call still stuck past the deadline. Both leave the thread and its
    // context alive ON PURPOSE: a qdb_open that returns later writes the handle into that context,
    // so it must outlive this function, and the process is exiting within seconds either way - on
    // a stop because that is what was asked for, on a timeout because ERROR_TIMEOUT ends the
    // service. Reclaiming them would mean cancelling the stock client library's synchronous I/O,
    // which buys back one thread and 24 bytes from a process that is going away (Jev: the cancel
    // earns its complexity 0.50, this design over that one 0.43 vs 0.24).
    CloseHandle(thread);
    if (waited == WAIT_OBJECT_0)
    {
        LogDebug("stop requested while waiting for qdb");
        return ERROR_CANCELLED;
    }

    LogWarning("a qdb_open has not returned in %u ms: qubesdb is running but not answering",
               QDB_WAIT_TIMEOUT_MS);
    LogError("timed out after %u ms: connect to qdb server", QDB_WAIT_TIMEOUT_MS);
    return ERROR_TIMEOUT;
}

// Longest a sender sleeps before it re-reads its exit conditions while waiting for ring room. NOT a
// deadline, and nothing here gives up when it expires: the wait still ends only when room appears,
// when the peer closes, or when this component tears down. The slice exists because a peer that dies
// without firing the channel never fires it again, so the per-slice re-check is what notices that; a
// wake that fails to arrive costs one slice. Same value and reasoning as windows-utils'
// vchan-common.c and agent/gui-agent/vchan.c's VCHAN_RESERVE_WAIT_SLICE_MS, where the idiom is proven.
#define VCHAN_SEND_WAIT_SLICE_MS 100

/**
 * @brief Send message to the vchan peer.
 * @param vchan Control vchan.
 * @param messageType Control message
 * @param data Buffer to send.
 * @param cbData Size of the @a data buffer, in bytes.
 * @param what Description of the buffer (for logging).
 * @return TRUE on success.
 */
BOOL VchanSendMessage(
    _Inout_ libvchan_t* vchan,
    _In_ ULONG messageType,
    _In_reads_bytes_opt_(cbData) const void* data,
    _In_ ULONG cbData,
    _In_ const PWSTR what
)
{
    struct msg_header header;
    BOOL status = FALSE;
    PBYTE frame = NULL;
    size_t frameSize;

    // THE RING MUST HOLD THE LARGEST MESSAGE THIS COMPONENT CAN ASK TO SEND. The wait inside
    // VchanSendBuffer has no exit for "the ring can never hold size" - it ends when room appears,
    // when the peer closes, or when we tear down, and for nothing else - so a ring smaller than the
    // biggest ask does not run slowly, it HANGS, with g_DaemonCriticalSection held, which stops the
    // whole agent and not just the send. The biggest ask is the v4 trigger, and its size is not ours
    // to bound: the service name comes off the qrexec_trigger pipe from an in-guest caller and is
    // accepted up to MAX_SERVICE_NAME_LEN_V4 (:1676). 8 + 160 + 65000 = 65168 against 65536, so there
    // are 368 bytes of margin today. Raising this side's send toward dom0's 64 KiB - the stated
    // Linux-parity goal - MUST grow VCHAN_BUFFER_SIZE in the same change, and this makes that a BUILD
    // ERROR instead of a guest that hangs. qrexec-wrapper.c carries the same assertion for its own
    // largest ask; this component had none.
    static_assert(VCHAN_BUFFER_SIZE >= sizeof(struct msg_header)
                                       + sizeof(struct trigger_service_params4_fixed)
                                       + MAX_SERVICE_NAME_LEN_V4,
                  "VCHAN_BUFFER_SIZE cannot hold the largest v4 trigger, which makes this send's wait unsatisfiable");

    assert(vchan);

    LogDebug("msg 0x%x, data %p, size %u (%s)", messageType, data, cbData, what);

    header.type = messageType;
    header.len = cbData;

    // ONE WRITE FOR THE WHOLE MESSAGE, and the reason is the partial commit. Sending the header and
    // then the body as two VchanSendBuffer calls put the header in the ring and THEN waited for the
    // body's room, so a daemon that was slow or gone left a committed header promising bytes that had
    // not been sent, with this lock held for the whole wait. qrexec-wrapper fixed exactly this on
    // 2026-09-30 (1df5a7b) by waiting for the WHOLE message before either send, so "a message goes
    // out whole or not at all" - and that fix was WRAPPER-LOCAL, like g_VchanClosing was. A single
    // write needs no second wait and no shared reservation API to get the same property. The copy is
    // free here: this vchan carries small control frames (hello, connection-terminated, trigger).
    frameSize = sizeof(header) + cbData;
    frame = malloc(frameSize);
    if (!frame)
    {
        LogError("out of memory for a %Iu byte %s frame", frameSize, what);
        return FALSE;   // before the lock: nothing to release yet
    }
    CopyMemory(frame, &header, sizeof(header));
    if (cbData > 0)
        CopyMemory(frame + sizeof(header), data, cbData);

    BOOL blocked = FALSE;
    // HOW THE WAIT ENDED, on the exit line below: a duration cannot separate a wake lost to the main
    // loop from a daemon that really took the slice. Same counters as qrexec-wrapper.c's site, where
    // the measurement that raised the question was taken - and where two of three full-ring stalls
    // in supervision run 20261109T193803Z ended on a slice timeout rather than a wake, which is what
    // g_VchanRoomEvent below exists to stop.
    ULONG wakes = 0;
    ULONG slices = 0;

    for (;;)
    {
        EnterCriticalSection(&g_DaemonCriticalSection);

        // TOCTOU, and the reason ordering the close under this lock is not sufficient by itself: every
        // caller evaluates g_DaemonVchan BEFORE this acquisition (:382, :1774, and VchanSendHello's
        // argument at :1447), so between that read and this line ServiceCleanup can have taken the lock,
        // closed the ring and NULLed the global - leaving `vchan` a dangling NON-NULL pointer that the
        // assert above passes without complaint. The lock protects the global, never a copy taken outside
        // it, so the global is the authority and it is only stable in here. qrexec-wrapper holds the same
        // rule the same way: VchanSendData reads child->Vchan under g_VchanCs instead of trusting a copy.
        // Every call reaches here with g_DaemonVchan, so an inequality means the vchan was torn down under
        // this call and touching it would be the use-after-unmap.
        // BOTH halves are needed. A caller that read the global BEFORE the close holds a stale non-NULL
        // pointer (second half); one that read it AFTER holds NULL, and NULL != NULL is false, so without
        // the first half that caller would pass this check and hand NULL to VchanGetWriteBufferSize. The
        // assert above does not cover it - asserts compile out of the shipped build.
        // IT IS ALSO THE RE-VALIDATION THE WAIT BELOW NEEDS, which is why it is FIRST in this loop and
        // ahead of every ring read: the wait RELEASES this lock, so each later pass re-enters having been
        // away - in exactly the position of a caller that read the global outside the lock.
        if (!g_DaemonVchan || g_DaemonVchan != vchan)
        {
            LogInfo("QGAGOINGDOWN the daemon vchan was closed before %u byte(s) of %s could be sent", cbData, what);
            goto cleanup;
        }

        if (VchanGetWriteBufferSize(vchan) >= (int)frameSize)
            break;      // room, with the lock held and not released since the observation

        if (!libvchan_is_open(vchan))
        {
            LogWarning("the daemon closed the vchan while %Iu byte(s) of %s waited for room - not sent",
                frameSize, what);
            goto cleanup;
        }

        if (!blocked)
        {
            blocked = TRUE;
            // INFO, not WARNING: the wait below releases g_DaemonCriticalSection, so a full ring delays
            // this sender alone. Same reasoning as qrexec-wrapper.c's identical site.
            LogInfo("ring full (need %Iu, free %d) - waiting for the daemon to drain before sending "
                L"%s, WITHOUT g_DaemonCriticalSection", frameSize, VchanGetWriteBufferSize(vchan), what);
        }

        // QRSENDLOCK. This lock orders writes into the ring; it is not what makes the wait correct.
        // Held across the wait - the state the comment above the static_assert describes, "with
        // g_DaemonCriticalSection held, which stops the whole agent and not just the send" - one daemon
        // that stops draining stops every thread in this agent that needs the vchan: every
        // qrexec_trigger service request, the hello, and ServiceCleanup's own close. Releasing it costs
        // nothing here, because the whole message is ONE buffer (see above) and none of it is in the ring
        // yet: a sender admitted meanwhile writes a COMPLETE frame, and this pass re-reads the global,
        // the ring and the peer from scratch when it gets back in.
        LeaveCriticalSection(&g_DaemonCriticalSection);
        {
            // NO WAKE IS LOST BETWEEN THE MAIN LOOP AND A SENDER, which is the fix. This thread no
            // longer waits on the vchan's event at all, so it cannot take a wake meant for the main
            // loop and the main loop cannot take one meant for it.
            //
            // THE CHECK-TO-WAIT WINDOW IS COVERED BY THE EVENT'S STATE, exactly as at
            // qrexec-wrapper.c's site, which carries the full argument: VchanGetWriteBufferSize arms
            // VCHAN_NOTIFY_READ before it reads the space, and a relay that lands between that check
            // and this wait has already left this auto-reset event signalled, so the wait returns at
            // once. A condition variable would not be correct here - it stores nothing, so a WakeAll
            // in that window is lost unless the main loop signals under g_DaemonCriticalSection.
            //
            // WHAT IS STILL NOT COVERED, AND IT IS NOT CLAIMED TO BE: an auto-reset event releases ONE
            // waiter, and this agent can have several senders blocked at once (the pipe-server
            // threads, the trigger path, the hello). One relay frees one of them; the others run to
            // their slice although there is room. Bounded by the slice, measured by the counters
            // below, and strictly better than losing the wake to a reader that never hands it back.
            // Manual-reset is not the answer: a sender would wake, find no room, loop and return
            // instantly on the still-signalled event - the full-speed spin the guard below prevents.
            DWORD w = WaitForSingleObject(g_VchanRoomEvent, VCHAN_SEND_WAIT_SLICE_MS);
            if (w == WAIT_OBJECT_0)
            {
                wakes++;
            }
            else if (w == WAIT_TIMEOUT)
            {
                slices++;
            }
            else
            {
                // A failed wait returns at once, so without this the loop spins at full speed and
                // churns g_DaemonCriticalSection every pass. Guard from agent/gui-agent/vchan.c:305.
                Sleep(VCHAN_SEND_WAIT_SLICE_MS);
            }
        }
    }

    if (blocked)
        LogInfo("ring drained after %lu wake(s) and %lu slice timeout(s), sending %Iu byte(s) of %s",
            wakes, slices, frameSize, what);

    // cbData == 0 is the EOF message: a header and no body, which this sends as the same single
    // frame rather than as a special case.
    if (!VchanSendBuffer(vchan, frame, frameSize, what))
    {
        LogError("VchanSendBuffer(%s, %Iu bytes incl. header) failed", what, frameSize);
        goto cleanup;
    }

    status = TRUE;

cleanup:
    // NOTHING TO UNDO HERE ANY MORE: this used to own a DuplicateHandle of the vchan's event and hand
    // a consumed wake back, because it waited on an object the main loop also waited on and one that
    // libvchan_close could close underneath it. g_VchanRoomEvent has no other waiter and nothing
    // closes it, so there is no borrowed wake to return and no handle to release.
    LeaveCriticalSection(&g_DaemonCriticalSection);
    free(frame);
    return status;
}

static DWORD register_vchan_connection(HANDLE handle, int domain, int port)
{
    int used = 0;

    AcquireSRWLockExclusive(&g_ConnectionsHandlesLock);
    for (int i = 0; i < MAX_FDS; i++)
    {
        if (connection_info[i].handle != NULL)
        {
            used++;
            continue;
        }
        LogVerbose("child %p, %d:%d", handle, domain, port);
        connection_info[i].handle = handle;
        connection_info[i].connect_domain = domain;
        connection_info[i].connect_port = port;
        ReleaseSRWLockExclusive(&g_ConnectionsHandlesLock);
        return ERROR_SUCCESS;
    }
    ReleaseSRWLockExclusive(&g_ConnectionsHandlesLock);

    // The table is full. The wrapper is already running and serves its call UNTRACKED: its handle
    // never enters the wait set, so release_connection never runs for it and dom0 gets no
    // MSG_CONNECTION_TERMINATED for this connection. The error tells the caller, which logs the
    // call and keeps serving the others (AUDIT-qrexec #3). The handle is closed because nothing
    // will ever wait on it.
    LogError("No free slot for child %p (connection to %d:%d) - %d of %d slots in use",
        handle, domain, port, used, MAX_FDS);
    CloseHandle(handle);
    return ERROR_NO_MORE_ITEMS;
}

static void release_connection(int id)
{
    struct exec_params params;

    HANDLE handle = connection_info[id].handle;
    params.connect_domain = connection_info[id].connect_domain;
    params.connect_port = connection_info[id].connect_port;
    LogVerbose("child %p, %d:%d", handle, params.connect_domain, params.connect_port);

    // data size is just sizeof(struct exec_params) so no command line
    if (!VchanSendMessage(g_DaemonVchan, MSG_CONNECTION_TERMINATED, &params, sizeof(struct exec_params),
        L"terminate connection"))
    {
        LogError("Failed to send MSG_CONNECTION_TERMINATED for %d:%d", params.connect_domain, params.connect_port);
        // FIXME: error
    }

    CloseHandle(handle);
    connection_info[id].handle = NULL;
}

// based on https://stackoverflow.com/a/780024
// Caller must free the returned string.
WCHAR* StrReplace(WCHAR const* const original,
    WCHAR const* const pattern,
    WCHAR const* const replacement
) {
    size_t const replen = wcslen(replacement);
    size_t const patlen = wcslen(pattern);
    size_t const orilen = wcslen(original);

    size_t patcnt = 0;
    const WCHAR* oriptr;
    const WCHAR* patloc;

    WCHAR* returned = NULL;
    WCHAR* retptr = NULL;
    size_t retlen;

    // find how many times the pattern occurs in the original string
    for (oriptr = original; (patloc = wcsstr(oriptr, pattern)) != NULL; oriptr = patloc + patlen)
    {
        patcnt++;
    }

    // allocate memory for the new string
    retlen = orilen + patcnt * (replen - patlen) + 1;
    returned = (WCHAR*)malloc(sizeof(WCHAR) * retlen);

    if (returned == NULL)
        goto fail;

    // copy the original string,
    // replacing all the instances of the pattern
    retptr = returned;
    for (oriptr = original; (patloc = wcsstr(oriptr, pattern)) != NULL; oriptr = patloc + patlen)
    {
        size_t const skplen = patloc - oriptr;
        // copy the section until the occurence of the pattern
        if (FAILED(StringCchCopyN(retptr, retlen, oriptr, skplen)))
            goto fail;
        retptr += skplen;
        retlen -= skplen;
        // copy the replacement
        if (FAILED(StringCchCopyN(retptr, retlen, replacement, replen)))
            goto fail;
        retptr += replen;
        retlen -= replen;
    }
    // copy the rest of the string.
    if (FAILED(StringCchCopy(retptr, retlen, oriptr)))
        goto fail;

    return returned;
fail:
    if (returned)
        free(returned);
    return NULL;
}

/**
 * @brief Parse command line received via control vchan.
 * @param commandUtf8 Received command.
 * @param userName Requested user name. Must be freed by the caller on success.
 * @param commandLine Actual command line. Must be freed by the caller on success.
 * @param runInteractively Determines whether the command should be run interactively.
 * @return Error code.
 */
static DWORD ParseUtf8Command(IN const char* commandUtf8, OUT WCHAR** userName,
    OUT WCHAR** commandLine, OUT BOOL* runInteractively)
{
    DWORD status;
    WCHAR* separator = NULL;
    WCHAR* commandUtf16 = NULL;

    if (!commandUtf8 || !runInteractively)
        return ERROR_INVALID_PARAMETER;

    *userName = NULL;
    *commandLine = NULL;
    *runInteractively = TRUE;

    commandUtf16 = (WCHAR*)malloc(CONVERT_MAX_BUFFER_SIZE_UTF16);
    if (!commandUtf16)
    {
        return win_perror2(ERROR_OUTOFMEMORY, "allocating utf16 conversion buffer");
    }

    status = ConvertUTF8ToUTF16(commandUtf8, commandUtf16, NULL);
    if (ERROR_SUCCESS != status)
    {
        free(commandUtf16);
        return win_perror2(status, "ConvertUTF8ToUTF16(command)");
    }

    // PER-CALL MECHANICS ARE DEBUG. qrexec-wrapper and qrexec-agent run once per qrexec call,
    // and a campaign makes hundreds: measured on acceptance run 39476792836, 2026-10-20, one
    // brief cell logged 149 of this line alone, and the guest session read 2535 INFO against
    // 52 WARN and 2 ERROR. Owner 2026-10-20: "it is NOT normal to have thousands of lines of
    // log during the brief normal run. it is ok for debug purposes but not on a product
    // session." This describes the mechanics of a call, not an event; at LOG_LEVEL_DEBUG it
    // comes back.
    LogDebug("Command: %s", commandUtf16);

    separator = wcschr(commandUtf16, L':');
    if (!separator)
    {
        free(commandUtf16);
        LogWarning("Command line is supposed to be in 'user:[nogui:]command' form");
        return ERROR_INVALID_PARAMETER;
    }

    *separator = L'\0';
    separator++;
    *userName = _wcsdup(commandUtf16);

    if (!wcsncmp(separator, L"nogui:", 6))
    {
        separator = wcschr(separator, L':');
#pragma warning (suppress:28182) // separator can't be NULL here
        * separator = L'\0';
        separator++;

        *runInteractively = FALSE;
    }

    // The requested account is handed on as named: StartChild maps SYSTEM/root to this service's own token
    // for every caller (NormalizeUserName). A copy of that mapping here, on this path only, is how the
    // qrexec-client-vm path came to hand "SYSTEM" to LogonUser (RELAYLOGONSYSTEM).

    *commandLine = _wcsdup(separator);

    free(commandUtf16);
    LogVerbose("success");

    return ERROR_SUCCESS;
}

static BOOL DirExists(IN const WCHAR* dir)
{
    DWORD attrs = GetFileAttributes(dir);
    if (attrs != INVALID_FILE_ATTRIBUTES)
    {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            return TRUE;
    }

    return FALSE;
}

/**
 * @brief Check if a subdirectory exists.
 * @param directory Output buffer for full path to the subdirectory (minimum MAX_PATH_LONG WCHARs).
 * @param parent Parent path of the directory being queried.
 * @param subdir Subdirectory being queried.
 * @returns Error code.
 */
static BOOL SubdirExists(OUT WCHAR* directory, IN const WCHAR* parent, IN const WCHAR* subdir)
{
    DWORD status = StringCchCopy(directory, MAX_PATH_LONG, parent);
    if (FAILED(status))
    {
        win_perror2(status, "Formatting RPC service directory");
        return FALSE;
    }

    status = PathCchAppendEx(directory, MAX_PATH_LONG, subdir, PATHCCH_ALLOW_LONG_PATHS);
    if (FAILED(status))
    {
        win_perror2(status, "Formatting RPC service directory");
        return FALSE;
    }

    if (DirExists(directory))
        return TRUE;

    return FALSE;
}

/**
 * @brief Get the full path to an RPC service definition or handler.
 *        Checks the private volume overrides first, then files under QWT install dir.
 * @param directory Output buffer (minimum MAX_PATH_LONG WCHARs).
 * @param rpcSubdir QREXEC_RPC_DEFINITION_DIR or QREXEC_RPC_HANDLER_DIR
 * @param serviceFile Service name (for QREXEC_RPC_DEFINITION_DIR) or handler file name (for QREXEC_RPC_HANDLER_DIR).
 * @returns Error code.
 */
static DWORD GetRpcFile(OUT WCHAR* path, IN const WCHAR* rpcSubdir, IN const WCHAR* serviceFile)
{
    // try private volume first
    if (SubdirExists(path, PRIVATE_VOLUME_ROOT, rpcSubdir))
    {
        DWORD status = PathCchAppendEx(path, MAX_PATH_LONG, serviceFile, PATHCCH_ALLOW_LONG_PATHS);
        if (FAILED(status))
        {
            win_perror2(status, "Formatting RPC service path");
            return status; // abort, this shouldn't happen
        }

        if (PathFileExists(path))
            return ERROR_SUCCESS;
    }

    // try install dir
    const WCHAR* tools_dir = CfgGetToolsDir();
    if (!tools_dir)
    {
        win_perror("reading QWT install dir");
        return GetLastError();
    }

    if (SubdirExists(path, tools_dir, rpcSubdir))
    {
        DWORD status = PathCchAppendEx(path, MAX_PATH_LONG, serviceFile, PATHCCH_ALLOW_LONG_PATHS);
        if (FAILED(status))
        {
            win_perror2(status, "Formatting RPC service path");
            return status; // abort, this shouldn't happen
        }

        if (PathFileExists(path))
            return ERROR_SUCCESS;
    }

    return ERROR_FILE_NOT_FOUND;
}

/**
 * @brief Find the optional RPC service argument in service name (denoted by '+').
 * @param serviceName Service name with the optional argument.
 *                    If argument is present, plus sign is replaced by the NULL character.
 * @returns Pointer to the service argument or NULL if absent.
 */
static const WCHAR* ExtractRpcArgument(IN OUT WCHAR* serviceName)
{
    WCHAR* plus = wcschr(serviceName, L'+');
    if (plus)
    {
        *plus = L'\0';
        return plus + 1;
    }
    return NULL;
}

/**
 * @brief Recognize magic RPC request command ("QUBESRPC") and replace it with real
 *        command to be executed, after reading RPC service configuration.
 *        If no RPC request is present, do nothing and set output params to NULL.
 * @param commandLine Command line received from vchan, may be modified.
 * @param serviceCommandLine Parsed service handler command if successful. Must be freed by the caller.
 * @param sourceDomainName Source domain (if available) to be set in environment. Must be freed by caller.
 * @return Error code.
 */
static DWORD InterceptRPCRequest(IN OUT WCHAR* commandLine, OUT WCHAR** serviceCommandLine, OUT WCHAR** sourceDomainName)
{
    DWORD status = ERROR_INVALID_PARAMETER;
    HANDLE serviceConfigFile = INVALID_HANDLE_VALUE;
    WCHAR* serviceFilePath = NULL;
    char* serviceConfigContents = NULL;

    LogVerbose("cmd '%s'", commandLine);

    if (!commandLine || !serviceCommandLine || !sourceDomainName)
        goto end;

    *serviceCommandLine = *sourceDomainName = NULL;

    status = ERROR_SUCCESS;
    if (wcsncmp(commandLine, RPC_REQUEST_COMMAND, wcslen(RPC_REQUEST_COMMAND)) != 0)
        goto end;

    status = ERROR_OUTOFMEMORY;
    serviceFilePath = calloc(sizeof(WCHAR), MAX_PATH_LONG);
    if (!serviceFilePath)
        goto end;

    WCHAR* serviceName = NULL;
    WCHAR* separator = wcschr(commandLine, L' ');
    if (!separator)
    {
        LogError("malformed RPC request");
        status = ERROR_INVALID_OPERATION;
        goto end;
    }

    separator++;
    serviceName = separator;
    separator = wcschr(serviceName, L' ');
    if (separator)
    {
        *separator = L'\0';
        separator++;
        status = ERROR_OUTOFMEMORY;
        *sourceDomainName = _wcsdup(separator);
        if (*sourceDomainName == NULL)
            goto end;
    }
    else
    {
        LogDebug("No source domain given");
        // Most qrexec services do not use source domain at all, so do not
        // abort if missing. This can be the case when RPC was triggered
        // manualy using qvm-run (qvm-run -p vmname "QUBESRPC service_name").
    }

    const WCHAR* rpcArgument = ExtractRpcArgument(serviceName);
    if (!rpcArgument)
        rpcArgument = L"";
    // WHICH SERVICE dom0 ASKED FOR, before the lookup can fail. The wrapper sees only the expanded
    // command line, so without this a call that hangs or does nothing cannot be named from the
    // guest's logs - a menu click and a mode switch read the same.
    LogInfo("QREXECCALL service '%s' argument '%s' from '%s'", serviceName, rpcArgument,
        *sourceDomainName ? *sourceDomainName : L"(none)");

    status = GetRpcFile(serviceFilePath, QREXEC_RPC_DEFINITION_DIR, serviceName);
    if (status != ERROR_SUCCESS)
        goto end;

    LogDebug("service config file: %s", serviceFilePath);

    serviceConfigFile = CreateFile(
        serviceFilePath,       // file to open
        GENERIC_READ,          // open for reading
        FILE_SHARE_READ,       // share for reading
        NULL,                  // default security
        OPEN_EXISTING,         // existing file only
        FILE_ATTRIBUTE_NORMAL, // normal file
        NULL);                 // no attr. template

    if (serviceConfigFile == INVALID_HANDLE_VALUE)
    {
        status = win_perror("opening service config file");
        goto end;
    }

    status = ERROR_OUTOFMEMORY;
    serviceConfigContents = calloc(1, MAX_PATH_LONG);
    if (!serviceConfigContents)
        goto end;

    DWORD cbRead = QioReadUntilEof(serviceConfigFile, serviceConfigContents, MAX_PATH_LONG - 1);
    if (cbRead == 0)
    {
        status = win_perror("reading service config");
        goto end;
    }

    WCHAR* rawServiceFilePath = NULL;
    size_t cfg_size;
    status = ConvertUTF8ToUTF16Static(serviceConfigContents, &rawServiceFilePath, &cfg_size);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "ConvertUTF8ToUTF16Static(serviceConfigContents)");
        goto end;
    }

    // strip white chars (especially end-of-line) from string
    DWORD pathLength = (ULONG)wcslen(rawServiceFilePath);
    while (iswspace(rawServiceFilePath[pathLength - 1]))
    {
        pathLength--;
        rawServiceFilePath[pathLength] = L'\0';
    }

    WCHAR* serviceArgs = PathGetArgs(rawServiceFilePath);
    PathRemoveArgs(rawServiceFilePath);
    PathUnquoteSpaces(rawServiceFilePath);

    if (PathIsRelative(rawServiceFilePath))
    {
        status = GetRpcFile(serviceFilePath, QREXEC_RPC_HANDLER_DIR, rawServiceFilePath);
        if (status != ERROR_SUCCESS)
            goto end;
    }
    else
    {
        if (FAILED(status = StringCchCopy(serviceFilePath, MAX_PATH_LONG, rawServiceFilePath)))
            goto end;
    }

    PathQuoteSpaces(serviceFilePath);
    if (serviceArgs && serviceArgs[0] != L'\0')
    {
        if (FAILED(status = StringCchCat(serviceFilePath, MAX_PATH_LONG, L" ")))
            goto end;
        if (FAILED(status = StringCchCat(serviceFilePath, MAX_PATH_LONG, serviceArgs)))
            goto end;
    }

    // replace "%1" with the argument, if there was any, otherwise remove it
    *serviceCommandLine = StrReplace(serviceFilePath, L"%1", rpcArgument);
    if (*serviceCommandLine == NULL)
    {
        LogError("Failed to format service call with arguments");
        status = ERROR_INVALID_DATA;
        goto end;
    }

    LogDebug("RPC '%s' final cmdline: %s\n", serviceName, *serviceCommandLine);

    status = ERROR_SUCCESS;
    LogVerbose("success");

end:
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "");
        if (sourceDomainName)
        {
            free(*sourceDomainName);
            *sourceDomainName = NULL;
        }
    }
    free(serviceFilePath);
    free(serviceConfigContents);
    if (serviceConfigFile != INVALID_HANDLE_VALUE)
        CloseHandle(serviceConfigFile);
    return status;
}

/**
 * @brief Read exec_params from daemon after one of the EXEC messages has been received.
 * @param bufferSize Size of the exec params (variable, includes command line).
 * @return Exec params on success or NULL. Must be freed by the caller.
 */
struct exec_params* ReceiveExecParams(IN int bufferSize)
{
    struct exec_params* params;

    if (bufferSize == 0)
        return NULL;

    params = (struct exec_params*)malloc(bufferSize);
    if (!params)
        return NULL;

    if (!VchanReceiveBuffer(g_DaemonVchan, params, bufferSize, L"exec_params"))
    {
        free(params);
        return NULL;
    }

    LogDebug("domain %d, port %d, cmd: '%S'", params->connect_domain, params->connect_port, params->cmdline);
    return params;
}

/**
* @brief Send MSG_HELLO to the vchan peer.
* @param vchan Vchan.
* @return TRUE on success.
*/
BOOL VchanSendHello(
    _Inout_ libvchan_t* vchan
)
{
    struct peer_info info;

    assert(vchan);

    // Control vchan: announce v4, as upstream's agent does; guest-initiated calls then go out as MSG_TRIGGER_SERVICE4.
    info.version = QREXEC_PROTOCOL_V4;

    return VchanSendMessage(vchan, MSG_HELLO, &info, sizeof(info), L"hello");
}

/**
 * @brief The account the child runs as, from the account a request names.
 *        "SYSTEM" and "root" (any case: Windows resolves account names case-insensitively, so "system"
 *        can never name a different account) are this service's own account - LocalSystem, and dom0's
 *        Linux-side name for it - which no LogonUser can satisfy. For them the child runs on this
 *        service's own token, which qrexec-wrapper takes as the literal "(null)" user. Every other name,
 *        including an empty one, is passed on verbatim and takes the wrapper's run-as path unchanged.
 *        Applied in StartChild, the one place both the dom0-originated exec path and the guest-originated
 *        qrexec-client-vm path reach, so they agree by construction. RELAYLOGONSYSTEM: the mapping used to
 *        live in ParseUtf8Command, on the dom0 path only, and the client-vm path handed "SYSTEM" to
 *        LogonUser (0x52e), so the dom0 toast relay never started.
 * @param requested The account the request names, or NULL for this service's own token.
 * @return NULL for this service's own token, otherwise requested itself.
 */
static PCWSTR NormalizeUserName(IN PCWSTR requested)
{
    if (requested && (!_wcsicmp(requested, L"SYSTEM") || !_wcsicmp(requested, L"root")))
    {
        // PER-CALL MECHANICS ARE DEBUG. qrexec-wrapper and qrexec-agent run once per qrexec call,
        // and a campaign makes hundreds: measured on acceptance run 39476792836, 2026-10-20, one
        // brief cell logged 149 of this line alone, and the guest session read 2535 INFO against
        // 52 WARN and 2 ERROR. Owner 2026-10-20: "it is NOT normal to have thousands of lines of
        // log during the brief normal run. it is ok for debug purposes but not on a product
        // session." This describes the mechanics of a call, not an event; at LOG_LEVEL_DEBUG it
        // comes back.
        LogDebug("user '%s' is this service's own account: no logon, the child runs on the service's token", requested);
        return NULL;
    }
    return requested;
}

/**
 * @brief Start qrexec-wrapper process that will handle data vchan and child process I/O.
 * @param domain Data vchan domain.
 * @param port Data vchan port.
 * @param userName The account the request names for the local executable; SYSTEM/root mean this
 *                 service's own token (NormalizeUserName).
 * @param commandLine Local executable to connect to data vchan.
 * @param isServer Determines whether qrexec-wrapper should act as a vchan server.
 * @param piped Determines whether the local executable's I/O should be connected to the data vchan.
 * @param interactive Determines whether the local executable should be run in the interactive session.
 * @return Error code.
 */
static DWORD StartChild(int domain, int port, PWSTR userName, PWSTR commandLine, BOOL isServer, BOOL piped, BOOL interactive)
{
    PWSTR command = malloc(MAX_PATH_LONG * sizeof(WCHAR));
    PCWSTR childUser;
    int flags = 0;
    HANDLE wrapper;
    DWORD status;
    /*
    * @param argv Expected arguments are: <domain> <port> <user_name> <flags> <command_line>
    *             domain:       remote domain for data vchan
    *             port:         remote port for data vchan
    *             user_name:    user name to use for the child process or (null) for current user
    *             flags:        bitmask of following possible values (decimal):
    *                      0x01 act as vchan server (default is client)
    *                      0x02 pipe child process' io to vchan (default is not)
    *                      0x04 run the child process in the interactive session (requires that a user is logged on)
    *             command_line: local program to execute
    */
    if (!command)
        return ERROR_OUTOFMEMORY;

    // every caller - dom0's exec path and the guest's qrexec-client-vm path - resolves the account here
    childUser = NormalizeUserName(userName);

    if (isServer)    flags |= 0x01;
    if (piped)       flags |= 0x02;
    if (interactive) flags |= 0x04;

    StringCchPrintf(command, MAX_PATH_LONG, L"qrexec-wrapper.exe %d%c%d%c%s%c%d%c%s",
        domain, QUBES_ARGUMENT_SEPARATOR,
        port, QUBES_ARGUMENT_SEPARATOR,
        childUser, QUBES_ARGUMENT_SEPARATOR,
        flags, QUBES_ARGUMENT_SEPARATOR,
        commandLine);

    LogDebug("domain %d, port %d, user '%s', isServer %d, piped %d, interactive %d, cmd '%s', final command '%s'",
        domain, port, childUser, isServer, piped, interactive, commandLine, command);
    // wrapper will run as current user (SYSTEM, we're a service)
    status = CreateNormalProcessAsCurrentUser(command, &wrapper);
    if (status == ERROR_SUCCESS)
    {
        // Joins the QREXECCALL line above to the wrapper's own log, which names only its pid.
        if (!isServer)
            LogInfo("QREXECCALL wrapper pid %lu", GetProcessId(wrapper));
        // Propagate: a connection we cannot track is a failed exec, not a silent success.
        status = register_vchan_connection(wrapper, domain, port);
    }
    free(command);
    return status;
}

/**
 * @brief Find pending qrexec service request by request id.
 * @param requestId Service request id that was sent to qrexec daemon.
 * @return Service request data on success.
 */
static PSERVICE_REQUEST FindServiceRequest(
    IN  PCHAR requestId
)
{
    PLIST_ENTRY entry;
    PSERVICE_REQUEST returnContext = NULL;

    LogVerbose("%S", requestId);
    EnterCriticalSection(&g_RequestCriticalSection);
    entry = g_RequestList.Flink;
    while (entry != &g_RequestList)
    {
        PSERVICE_REQUEST context = (PSERVICE_REQUEST)CONTAINING_RECORD(entry, SERVICE_REQUEST, ListEntry);
        if (0 == strcmp(context->RequestId.ident, requestId))
        {
            // TAKE it: unlinked under the lock, so from here the caller owns it exclusively - no other thread can
            // find or free it (the pipe thread frees its own request only if it is still queued, see
            // UnqueueServiceRequest).
            RemoveEntryList(&context->ListEntry);
            InitializeListHead(&context->ListEntry);
            returnContext = context;
            break;
        }

        entry = entry->Flink;
    }
    LeaveCriticalSection(&g_RequestCriticalSection);

    if (returnContext)
    {
        LogDebug("found request: domain '%S', service '%S', user '%s', command '%s'",
            returnContext->TargetDomain, returnContext->ServiceName,
            returnContext->UserName, returnContext->CommandLine);
    }
    else
        LogDebug("request for '%S' not found", requestId);

    return returnContext;
}

/**
 * @brief Handle qrexec service connect (allowed).
 * @param header Qrexec header with data connection parameters.
 * @return Error code.
 */
DWORD HandleServiceConnect(IN const struct msg_header* header)
{
    DWORD status;
    struct exec_params* params = NULL;
    PSERVICE_REQUEST context = NULL;

    LogVerbose("msg 0x%x, len %u", header->type, header->len);

    params = ReceiveExecParams(header->len);
    if (!params)
    {
        LogError("ReceiveExecParams failed");
        return ERROR_INVALID_FUNCTION;
    }

    // service request id is passed in the cmdline field
    LogDebug("domain %u, port %u, request id '%S'", params->connect_domain, params->connect_port, params->cmdline);

    context = FindServiceRequest(params->cmdline);
    if (!context)
    {
        LogError("request '%S' not pending", params->cmdline);
        status = ERROR_INVALID_PARAMETER;
        goto cleanup;
    }

    status = StartChild(params->connect_domain, params->connect_port, context->UserName, context->CommandLine, TRUE, TRUE, TRUE);
    if (ERROR_SUCCESS != status)
    {
        win_perror("StartChild");
        // A wrapper that cannot be started fails this call only. One that is started but
        // cannot be tracked serves its call untracked. Either way it is logged and the loop
        // keeps serving; nothing is sent to the daemon for it (AUDIT-qrexec #3).
        status = ERROR_SUCCESS;
    }
    // (FindServiceRequest already unlinked it: this thread owns it and frees it below)

cleanup:
    if (context)
    {
        free(context->ServiceName);
        free(context->UserName);
        free(context->CommandLine);
    }
    free(context);
    free(params);
    return status;
}

/**
* @brief Handle qrexec service connect (refused).
* @param header Qrexec header with refused request id.
* @return Error code.
*/
DWORD HandleServiceRefused(IN const struct msg_header* header)
{
    struct service_params serviceParams;
    PSERVICE_REQUEST context;

    LogDebug("msg 0x%x, len %u", header->type, header->len);

    // Exactly one struct service_params: reading header->len bytes into this 32-byte stack struct unchecked would
    // overflow it on any longer message.
    if (header->len != sizeof(serviceParams))
    {
        LogError("MSG_SERVICE_REFUSED with length %u, expected %Iu", header->len, sizeof(serviceParams));
        return ERROR_INVALID_FUNCTION;
    }
    if (!VchanReceiveBuffer(g_DaemonVchan, &serviceParams, header->len, L"service_params"))
        return ERROR_INVALID_FUNCTION;
    serviceParams.ident[sizeof(serviceParams.ident) - 1] = 0;

    LogDebug("request id '%S'", serviceParams.ident);

    context = FindServiceRequest(serviceParams.ident);
    if (!context)
    {
        LogError("request '%S' not pending", serviceParams.ident);
        return ERROR_INVALID_PARAMETER;
    }

    LogInfo("Qrexec service refused by daemon: domain '%S', service '%S', user '%s', local command '%s'",
        context->TargetDomain, context->ServiceName, context->UserName, context->CommandLine);

    // TODO: notify user?
    // (FindServiceRequest already unlinked it: this thread owns it and frees it below)

    free(context->ServiceName);
    free(context->UserName);
    free(context->CommandLine);
    free(context);

    return ERROR_SUCCESS;
}

/**
 * @brief Handle common prologue for exec messages. Header is already processed.
 * @param bufferSize Size of the exec_params buffer.
 * @param userName Requested user name. Must be freed by the caller.
 * @param commandLine Actual command line to execute locally. Set to NULL if command line parsing fails. Must be freed by the caller.
 * @param runInteractively Determines whether the local command should be run in the interactive session.
 * @return Exec params on success (even if parsing command line fails). Must be freed by the caller.
 */
struct exec_params* HandleExecCommon(IN int bufferSize, OUT WCHAR** userName, OUT WCHAR** commandLine, OUT BOOL* runInteractively)
{
    struct exec_params* exec = NULL;
    DWORD status;
    WCHAR* remoteDomainName = NULL;
    WCHAR* serviceCommandLine = NULL;

    exec = ReceiveExecParams(bufferSize);
    if (!exec)
    {
        LogError("ReceiveExecParams failed");
        return NULL;
    }

    *runInteractively = TRUE;

    status = ParseUtf8Command(exec->cmdline, userName, commandLine, runInteractively);
    if (ERROR_SUCCESS != status)
    {
        LogError("ParseUtf8Command failed");
        return exec;
    }

    LogDebug("user: '%s', interactive: %d, parsed: '%s'", *userName, *runInteractively, *commandLine);

    // serviceCommandLine and remoteDomainName are allocated in the call
    status = InterceptRPCRequest(*commandLine, &serviceCommandLine, &remoteDomainName);
    if (ERROR_SUCCESS != status)
    {
        LogWarning("InterceptRPCRequest failed");
        free(*commandLine);
        *commandLine = NULL;
        return exec;
    }

    if (remoteDomainName)
    {
        // FIXME: this should be done by qrexec-wrapper as the target executable might be in another session etc.
        LogDebug("RPC domain: '%s'", remoteDomainName);
        SetEnvironmentVariableW(L"QREXEC_REMOTE_DOMAIN", remoteDomainName);
        free(remoteDomainName);
    }

    if (serviceCommandLine)
    {
        LogDebug("service command: '%s'", serviceCommandLine);
        free(*commandLine);
        *commandLine = serviceCommandLine;
    }
    else
    {
        // A plain command carries whatever the caller typed, so its text stays out of the log.
        LogInfo("QREXECCALL a plain command, not an RPC service (%Iu characters, text not logged)", wcslen(*commandLine));
    }

    LogDebug("success: cmd '%s', user '%s'", *commandLine, *userName);

    return exec;
}

/**
 * @brief Handle EXEC command from control vchan.
 * @param header Qrexec header.
 * @param piped Determines whether the local executable's I/O should be connected to data vchan.
 * @return Error code.
 */
static DWORD HandleExec(IN const struct msg_header* header, BOOL piped)
{
    DWORD status;
    WCHAR* userName = NULL;
    WCHAR* commandLine = NULL;
    BOOL interactive;
    struct exec_params* exec;

    LogVerbose("msg 0x%x, len %u", header->type, header->len);

    exec = HandleExecCommon(header->len, &userName, &commandLine, &interactive);
    if (!exec)
        return ERROR_INVALID_FUNCTION;

    if (commandLine)
    {
        // Start the wrapper that will take care of data vchan, launch the child and redirect child's IO to data vchan if piped==TRUE.
        status = StartChild(exec->connect_domain, exec->connect_port, userName, commandLine, FALSE, piped, interactive);
        if (ERROR_SUCCESS != status)
        {
            LogError("StartChild(%s) failed", commandLine);
            // A wrapper that cannot be started fails this call only. One that is started but
            // cannot be tracked serves its call untracked. Either way it is logged and the loop
            // keeps serving; nothing is sent to the daemon for it (AUDIT-qrexec #3).
            status = ERROR_SUCCESS;
        }
    }
    else
    {
        LogDebug("Parsing the command line failed");
        // parsing failed, most likely unknown service - start the wrapper with dummy command line to send non-zero exit code through data vchan
        StartChild(exec->connect_domain, exec->connect_port, userName, L"dummy", FALSE, piped, interactive);
        status = ERROR_SUCCESS;
    }

    // QREXEC_REMOTE_DOMAIN is in this process's environment only for the launch above, which is
    // how the wrapper inherits it. It is removed again here, so that no later wrapper carries
    // the source domain of this call (AUDIT-qrexec 7.5).
    SetEnvironmentVariableW(L"QREXEC_REMOTE_DOMAIN", NULL);

    free(commandLine);
    free(userName);
    free(exec);
    return status;
}

/**
 * @brief Handle HELLO from control vchan.
 * @param header Qrexec header.
 * @return Error code.
 */
static DWORD HandleDaemonHello(struct msg_header* header)
{
    struct peer_info info;

    if (header->len != sizeof(info))
    {
        LogError("header->len != sizeof(peer_info), protocol incompatible");
        return ERROR_INVALID_FUNCTION;
    }

    // read protocol version
    if (!VchanReceiveBuffer(g_DaemonVchan, &info, sizeof(info), L"peer info"))
        return ERROR_INVALID_FUNCTION;

    if (info.version < QREXEC_PROTOCOL_VERSION)
    {
        LogWarning("incompatible protocol version (%d instead of %d)",
            info.version, QREXEC_PROTOCOL_VERSION);
        return ERROR_INVALID_FUNCTION;
    }

    LogDebug("received protocol version %d", info.version);

    return ERROR_SUCCESS;
}

/**
 * @brief Handle control message from vchan.
 * @return Error code.
 */
static DWORD HandleDaemonMessage(void)
{
    struct msg_header header;

    LogVerbose("start");

    if (!VchanReceiveBuffer(g_DaemonVchan, &header, sizeof header, L"daemon header"))
        return win_perror2(ERROR_INVALID_FUNCTION, "VchanReceiveBuffer");

    switch (header.type)
    {
    case MSG_HELLO:
        return HandleDaemonHello(&header);

    case MSG_EXEC_CMDLINE:
        return HandleExec(&header, TRUE);

    case MSG_JUST_EXEC:
        return HandleExec(&header, FALSE);

    case MSG_SERVICE_CONNECT:
        return HandleServiceConnect(&header);

    case MSG_SERVICE_REFUSED:
        return HandleServiceRefused(&header);

    default:
        LogWarning("unknown message type: 0x%x", header.type);
        return ERROR_INVALID_PARAMETER;
    }
}

static DWORD WINAPI ServiceCleanup(void);
DWORD ProcessAutostarts(void);

// THE TRIGGER PIPE SERVER'S HARD FAILURE (ADR-qrexec §2 and §3 point 5; owner 2026-11-28: «fail loudly, send error
// once dom0 connection is available», «shutting down the qube recording this reason», «this deserves a hard failure,
// given the error is not going to happen during regular resource exhaustion»). Called when the server cannot be
// created at start, when its resume fails at the hello, or when its accept loop ends before the pipe's first
// instance exists. Without that pipe no call made inside the qube reaches dom0 for the rest of the boot. This early
// the server's creation fails only on an allocation. The accept loop's first CreateNamedPipe can also fail when a
// process inside the qube already holds the pipe's name with settings that refuse a second instance.
// 1. The reason, at ERROR.
// 2. One notice in the notification store: the toast bridge's deferred queue. Its writer, NotifyDeferWrite, is a
//    static function of notifhost.exe, so its file contract is followed here, not called: a deferred-*.txt in
//    %ProgramData%\qubes-toast-bridge, UTF-16LE with a BOM, the summary on line 1 and the body after it (as
//    ReadNotifyFile parses it), SYSTEM and Administrators full, INTERACTIVE read and delete (as
//    WriteSmallForSession creates it, so the user's one-shot can delete it once read), "-error" at the end of the
//    name (DeferredKind: an error stays until dismissed). It cannot be sent now - notifhost's one-shot rides
//    qrexec-client-vm, which needs this very pipe - so the session bridge sends it at its next start
//    (NotifyDeferDrain), when dom0 can be reached. Written through, because the power-off follows at once.
//    ONE NAME, NOT A TICK: a refused power-off ends the service, the SCM's recovery restarts it
//    (docs/ADR-supervision.md §4, measured for QrexecAgent), and a qube that is broken fails here again; a qube
//    that powers off before any logon fails here at every start. A rename onto one name, which refuses an existing
//    target, keeps that to one notice until the bridge has taken it. The name is trusted, not the content:
//    ProgramData's defaults let any process in the qube create a file there, so one holding this name suppresses
//    the notice (logged as already queued).
//    The store is on the system volume: an AppVM's is discarded at its power-off, and a template's is every
//    AppVM's next root (the commit message declares both).
// 3. A power-off at once, with the reason as its comment, which Windows records as event 1074 ("Application:
//    Unstable", unplanned).
// Returns `error`, which the caller returns, so the service ends with it.
static DWORD PipeServerHardFailure(const WCHAR* step, DWORD error)
{
    WCHAR reason[384];
    WCHAR dir[MAX_PATH];
    WCHAR file[MAX_PATH];
    WCHAR part[MAX_PATH];
    WCHAR text[640];
    PSECURITY_DESCRIPTOR fileSd = NULL;
    SECURITY_ATTRIBUTES fileSa = { sizeof(fileSa), NULL, FALSE };
    DWORD n, written, status;
    BOOL wrote;
    HANDLE h;

    // An exit code of 0 would make the service's end look like a clean one, and the SCM's recovery never fires.
    if (error == ERROR_SUCCESS)
        error = ERROR_INVALID_FUNCTION;

    StringCchPrintfW(reason, RTL_NUMBER_OF(reason),
        L"The qrexec agent could not open the pipe that carries calls made inside the qube to dom0 (%s, error 0x%lx). "
        L"The qube is not fully functional without it, so the agent powers it off.", step, error);
    LogError("HARD FAILURE (ADR-qrexec 3.5): %s", reason);

    n = ExpandEnvironmentStringsW(L"%ProgramData%\\qubes-toast-bridge", dir, RTL_NUMBER_OF(dir));
    if (n == 0 || n > RTL_NUMBER_OF(dir))
    {
        LogError("HARD FAILURE: the notice for dom0 is not queued - %%ProgramData%% could not be expanded (error 0x%lx)",
            GetLastError());
    }
    else
    {
        CreateDirectoryW(dir, NULL);   // as notifhost's StateDir(): the installer normally made it already
        StringCchPrintfW(file, RTL_NUMBER_OF(file), L"%s\\deferred-qrexec-agent-pipe-error.txt", dir);
        // Written under a name the drain does not read (it reads deferred-*.txt), then renamed into place, so the
        // queue's name never holds a short or empty file, whatever ends this process in between; the rename refuses
        // an existing target, which is the one-notice rule.
        StringCchPrintfW(part, RTL_NUMBER_OF(part), L"%s\\qrexec-agent-pipe-error.part", dir);
        // The notice is read at a later start, when the pipe works: it says what happened, not what is happening.
        StringCchPrintfW(text, RTL_NUMBER_OF(text), L"%cQubes Tools: calls inside this qube could not reach dom0\n"
            L"The qrexec agent could not open the pipe that carries calls made inside the qube to dom0 (%s, error 0x%lx), "
            L"and asked Windows to power the qube off. The qrexec-agent log names the step. If this happens again, the "
            L"qube is broken.", (WCHAR)0xFEFF, step, error);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRSD;;;IU)",
            SDDL_REVISION_1, &fileSd, NULL))
        {
            LogError("HARD FAILURE: the notice for dom0 is not queued - its descriptor could not be built (error 0x%lx)",
                GetLastError());
        }
        else
        {
            fileSa.lpSecurityDescriptor = fileSd;
            DeleteFileW(part);   // one an interrupted attempt left
            h = CreateFileW(part, GENERIC_WRITE, 0, &fileSa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                NULL);
            if (h == INVALID_HANDLE_VALUE)
            {
                LogError("HARD FAILURE: the notice for dom0 is not queued - %s could not be created (error 0x%lx)",
                    part, GetLastError());
            }
            else
            {
                n = (DWORD)(wcslen(text) * sizeof(WCHAR));
                written = 0;
                wrote = WriteFile(h, text, n, &written, NULL);
                status = !wrote ? GetLastError() : (written != n ? ERROR_WRITE_FAULT : ERROR_SUCCESS);
                CloseHandle(h);
                if (status == ERROR_SUCCESS && !MoveFileExW(part, file, MOVEFILE_WRITE_THROUGH))
                    status = GetLastError();
                if (status == ERROR_SUCCESS)
                    LogInfo("HARD FAILURE: the notice for dom0 is queued as %s; the toast bridge sends it at its next start",
                        file);
                else if (status == ERROR_ALREADY_EXISTS || status == ERROR_FILE_EXISTS)
                    LogInfo("HARD FAILURE: the notice for dom0 is already queued as %s and not sent yet - not queued again",
                        file);
                else
                    LogError("HARD FAILURE: the notice for dom0 is not queued - writing %s (%lu of %lu bytes) or renaming "
                        "it onto %s failed (error 0x%lx)", part, written, n, file, status);
                if (status != ERROR_SUCCESS)
                    DeleteFileW(part);
            }
            LocalFree(fileSd);
        }
    }

    status = EnablePrivilege(SE_SHUTDOWN_NAME);
    if (status != ERROR_SUCCESS)
        LogError("HARD FAILURE: %s could not be enabled (error 0x%lx)", SE_SHUTDOWN_NAME, status);
    // SHUTDOWN_GRACE_OVERRIDE: «at once» also when a shutdown with a grace period is already scheduled, which
    // InitiateShutdownW otherwise refuses (ERROR_SHUTDOWN_IS_SCHEDULED).
    status = InitiateShutdownW(NULL, reason, 0,
        SHUTDOWN_POWEROFF | SHUTDOWN_FORCE_OTHERS | SHUTDOWN_FORCE_SELF | SHUTDOWN_GRACE_OVERRIDE,
        SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_UNSTABLE);
    if (status == ERROR_SUCCESS)
        LogInfo("HARD FAILURE: Windows accepted the power-off; it records the reason as event 1074");
    else if (status == ERROR_SHUTDOWN_IN_PROGRESS)
        LogInfo("HARD FAILURE: a shutdown or restart is already in progress (error 0x%lx); the qube goes down with it",
            status);
    else
        LogError("HARD FAILURE: the power-off was refused (error 0x%lx); the service ends with error 0x%lx, and the "
            "SCM's recovery restarts it unless a stop was asked for", status, error);
    return error;
}

/**
 * @brief Vchan event loop.
 * @param stopEvent When this event is signaled, the function should exit.
 * @param pipeServerThread The trigger pipe's accept thread, created suspended. It is resumed once
 *                         the control channel is connected and the hello is sent.
 * @return Error code.
 */
static DWORD WatchForEvents(HANDLE stopEvent, HANDLE pipeServerThread)
{
    DWORD signaledEvent;
    DWORD status = ERROR_INVALID_FUNCTION;
    BOOL run = TRUE;
    BOOL daemonConnected = FALSE;
    HANDLE waitObjects[2 + MAX_FDS];
    // Rotation cursor for the windowed wait below, and the consecutive-failure counter that keeps
    // a persistent wait failure from becoming a tight spin.
    int   waitScanStart = 0;
    DWORD consecutiveWaitFailures = 0;
    // Both noisy states are rate-limited: this loop can spin every CONN_WAIT_WINDOW_MS while
    // windowed, and the log sweep is a release gate that counts [WE] lines. An unthrottled
    // warning here would emit several per second and fail the gate on its own.
    DWORD windowedPasses = 0;
    BOOL  wasWindowed = FALSE;
    HANDLE advertiseToolsProcess;
    WCHAR advertiseCommand[] = L"advertise-tools.exe 1"; // must be non-const

    LogVerbose("start");

    // Don't do anything before qdb is available, otherwise advertise-tools may fail.
    status = WaitForQdb(stopEvent);
    if (status == ERROR_CANCELLED)
        return ERROR_SUCCESS; // normal stop, not a failure
    if (status != ERROR_SUCCESS)
    {
        // Explicit code: GetLastError() after a failed qdb_open + wait is unspecified and can be
        // 0, which would make this a "successful" exit the SCM's failure actions never see.
        return win_perror2(status, "WaitForQdb");
    }

    // Autostart entries were launched at service start, before this wait: they went into a
    // guest whose qubesdb was not yet up, and a launch failure at that point was dropped for
    // the boot. Launch them only once qubesdb is known to answer.
    ProcessAutostarts();

    // BEFORE THE VCHAN EXISTS, because every send on it waits here and the hello is already a sender.
    // Fatal, not degraded: keeping the branch out of the send path is half the point of the change,
    // and a process that cannot create one event at startup is out of handles anyway.
    g_VchanRoomEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!g_VchanRoomEvent)
        return win_perror("CreateEvent(send-room)");

    // We give a 5 minute timeout here because xeniface can take some time
    // to load the first time after reboot after pvdrivers installation.
    g_DaemonVchan = VchanInitServer(0, VCHAN_BASE_PORT, VCHAN_BUFFER_SIZE, 5 * 60 * 1000);

    if (!g_DaemonVchan)
        return win_perror2(ERROR_INVALID_FUNCTION, "VchanInitServer");

    LogDebug("port %d: daemon vchan = %p", VCHAN_BASE_PORT, g_DaemonVchan);
    LogDebug("Waiting for qrexec daemon connection, write buffer size: %d", VchanGetWriteBufferSize(g_DaemonVchan));

    waitObjects[0] = stopEvent;
    waitObjects[1] = libvchan_fd_for_select(g_DaemonVchan);

    while (run)
    {
        LogVerbose("loop start");

        status = ERROR_SUCCESS;

        // THE WAIT SET IS CAPPED AT THE API LIMIT. WaitForMultipleObjects fails outright with
        // ERROR_INVALID_PARAMETER when nCount exceeds MAXIMUM_WAIT_OBJECTS (64), and this array is
        // 2 + MAX_FDS = 130 entries: every connection handle was added unconditionally, so from the
        // 63rd simultaneously-registered connection onward the call COULD NOT SUCCEED, and the
        // WAIT_FAILED arm below then broke out of this loop - the agent stopped servicing qrexec
        // for the life of the service, on a guest that was otherwise healthy. A wedged wrapper
        // makes that reachable by accumulation rather than concurrency: release_connection is the
        // only writer that clears a handle and it runs when the wrapper PROCESS exits, so a wrapper
        // blocked in libvchan_close holds its slot forever.
        //
        // Below the limit NOTHING CHANGES - same handles, same INFINITE wait. Only when the set
        // would overflow do we wait on a rotating window with a bounded timeout, advancing the
        // cursor each pass so no connection is starved of attention.
        int liveConnections = 0;
        for (int i = 0; i < MAX_FDS; i++)
        {
            if (connection_info[i].handle != NULL)
                liveConnections++;
        }

        DWORD waitObjectsIndex = 2;
        int slotsExamined = 0;
        // add registered processes's handles to watch
        for (int n = 0; n < MAX_FDS && waitObjectsIndex < MAXIMUM_WAIT_OBJECTS; n++)
        {
            int i = (waitScanStart + n) % MAX_FDS;
            slotsExamined = n + 1;
            if (connection_info[i].handle != NULL)
            {
                waitObjects[waitObjectsIndex++] = connection_info[i].handle;
            }
        }

        const BOOL windowed = (liveConnections > (int)(MAXIMUM_WAIT_OBJECTS - 2));
        if (windowed)
        {
            // ON ENTRY, then at most once per CONN_WAIT_WINDOW_LOG_EVERY passes. This is a state
            // the guest should never be in and it is the only visible sign that connections are
            // accumulating toward the ceiling - but it recurs every CONN_WAIT_WINDOW_MS, so an
            // unthrottled line would be several warnings a second and would fail the log sweep.
            if (!wasWindowed || (windowedPasses % CONN_WAIT_WINDOW_LOG_EVERY) == 0)
            {
                LogWarning("connection wait set windowed: %d live connections exceed the %d-handle wait limit",
                    liveConnections, (int)MAXIMUM_WAIT_OBJECTS - 2);
            }
            windowedPasses++;
            // ADVANCE BY THE SLOTS ACTUALLY EXAMINED, not by the handle capacity. The table is
            // sparse - 128 slots holding however many live connections - so collecting 62 handles
            // can span far more than 62 slots. Advancing by the capacity would re-cover ground
            // this pass already walked and leave connections at the far end of the table never
            // waited on. Starting the next pass where this one stopped makes the rotation cover
            // the whole table exactly once per cycle whatever the occupancy.
            waitScanStart = (waitScanStart + slotsExamined) % MAX_FDS;
        }
        else
        {
            windowedPasses = 0;
        }
        wasWindowed = windowed;

        LogVerbose("waiting for event");

        signaledEvent = WaitForMultipleObjects(waitObjectsIndex, waitObjects, FALSE,
                                               windowed ? CONN_WAIT_WINDOW_MS : INFINITE) - WAIT_OBJECT_0;

        LogVerbose("event %d", signaledEvent);

        if (WAIT_TIMEOUT == signaledEvent)
        {
            // Only reachable in the windowed case: rotate to the next slice of the handle set.
            continue;
        }

        if (WAIT_FAILED == signaledEvent)
        {
            // DO NOT BREAK. This used to exit the loop on ANY wait failure, which turned a single
            // bad or stale handle - and, before the cap above, simply having too many connections -
            // into a permanently unresponsive qrexec on a healthy guest. Degrade instead: report
            // it, back off briefly so a persistent failure cannot spin a core, and re-derive the
            // wait set on the next pass, which is what drops a handle that has gone bad.
            // First failure loudly, then throttled: the backoff is CONN_WAIT_FAILURE_BACKOFF_MS,
            // so reporting every pass would put hundreds of ERROR lines into the sweep budget for
            // one stuck condition. The give-up line below always prints.
            if (consecutiveWaitFailures == 0 ||
                (consecutiveWaitFailures % CONN_WAIT_FAILURE_LOG_EVERY) == 0)
            {
                win_perror("WaitForMultipleObjects");
            }
            consecutiveWaitFailures++;
            if (consecutiveWaitFailures >= CONN_WAIT_MAX_CONSECUTIVE_FAILURES)
            {
                // Still bounded: if it never recovers, fail the service for real rather than
                // logging forever, so the SCM's failure actions can restart us.
                LogError("WaitForMultipleObjects failed %lu times in a row, giving up",
                    consecutiveWaitFailures);
                status = ERROR_INVALID_FUNCTION;
                break;
            }
            Sleep(CONN_WAIT_FAILURE_BACKOFF_MS);
            continue;
        }
        consecutiveWaitFailures = 0;

        if (0 == signaledEvent) // stop event
        {
            LogDebug("stopping");
            status = ERROR_SUCCESS;
            break;
        }

        if (1 == signaledEvent) // control vchan event
        {
            // RELAY THE WAKE TO ANY BLOCKED SENDER, FIRST AND UNCONDITIONALLY. This loop is the only
            // waiter on the daemon vchan's event, and that single auto-reset object carries incoming
            // data, the daemon having consumed (so send room appeared) and the close alike. A
            // data-less wake is routine here and is usually exactly the room notify a sender armed
            // through VchanGetWriteBufferSize, so the relay must not be conditional on there being
            // data to read. This loop never waits on g_VchanRoomEvent, so signalling it cannot wake
            // this thread. SetEvent needs no lock, so it goes ahead of the critical section.
            SetEvent(g_VchanRoomEvent);

            EnterCriticalSection(&g_DaemonCriticalSection);
            if (!daemonConnected)
            {
                libvchan_cleanup(g_DaemonVchan); // needed to cleanup xenstore entry
                LogDebug("qrexec-daemon has connected");

                if (!VchanSendHello(g_DaemonVchan))
                {
                    LogError("failed to send hello to daemon");
                    goto out;
                }

                daemonConnected = TRUE;
                LeaveCriticalSection(&g_DaemonCriticalSection);

                // The trigger pipe opens here and not earlier (AUDIT-qrexec #16, #6): the control channel
                // is connected and the hello is in its ring, so a request made inside the qube can neither
                // precede the hello nor find no channel to be forwarded on. Until this point the pipe does
                // not exist and a caller's connect fails with ERROR_FILE_NOT_FOUND. A resume that fails, or an
                // accept loop that ends before the pipe's first instance exists, is a hard failure (ADR-qrexec §2
                // and §3 point 5): the loop ends with its error and advertise-tools is not started.
                // daemonConnected is never cleared, so this runs once.
                if (ResumeThread(pipeServerThread) == (DWORD)-1)
                {
                    status = PipeServerHardFailure(L"resume the pipe's accept thread", GetLastError());
                    run = FALSE;
                    continue;
                }
                else
                {
                    // advertise-tools, started below, opens this pipe through qrexec-client-vm. It is
                    // started only once the pipe exists, the wait for it fails or a stop is asked for.
                    // No time limit: the loop creates the pipe as its first step.
                    HANDLE pipeWait[3] = { g_TriggerPipeListening, pipeServerThread, stopEvent };
                    DWORD pipeWaited = WaitForMultipleObjects(stopEvent ? 3 : 2, pipeWait, FALSE, INFINITE);
                    if (pipeWaited == WAIT_OBJECT_0)
                        LogInfo("hello sent to the daemon: the trigger pipe is open for calls made inside the qube");
                    else if (pipeWaited == WAIT_OBJECT_0 + 1)
                    {
                        // The thread's exit code is the accept loop's own error (PipeServerThread returns it).
                        DWORD loopError = ERROR_INVALID_FUNCTION;
                        if (!GetExitCodeThread(pipeServerThread, &loopError))
                            loopError = GetLastError();
                        status = PipeServerHardFailure(L"the pipe's accept loop ended before the pipe existed", loopError);
                        run = FALSE;
                        continue;
                    }
                    else if (pipeWaited == WAIT_OBJECT_0 + 2)
                        LogInfo("stop requested before the trigger pipe opened");
                    else
                        LogError("the wait for the trigger pipe failed (wait result 0x%lx, error 0x%lx); advertise-tools is started anyway",
                            pipeWaited, GetLastError());
                }

                // advertise tools presence to dom0 by writing appropriate entries to qubesdb
                // it waits for user logon (event-driven, WTSRegisterSessionNotification).
                // Launched HERE, on daemon connect, and not from a SERVICE_CONTROL_SESSIONCHANGE
                // handler: the logon can precede the daemon connect (autologon vs. slow xeniface),
                // and the SCM does not replay a logon that happened before the service accepted
                // the control, so a handler would still need the initial-check-plus-wait the child
                // already does - only split across the SCM thread and this loop. This launch needs
                // only the console SESSION to exist, not a logged-on user (exec.c uses our own
                // token, session id = console).
                status = CreateNormalProcessAsCurrentUser(advertiseCommand, &advertiseToolsProcess);
                if (status == ERROR_SUCCESS)
                {
                    CloseHandle(advertiseToolsProcess);
                }
                else
                {
                    // Not retried this boot: nothing else writes /qubes-tools/*, so dom0 never
                    // sees qrexec=1 for this guest: the tools' presence is advertised by that helper
                    // alone. Name the consequence; GetLastError() after
                    // the helper's own cleanup is not the cause, `status` is.
                    win_perror2(status, "Failed to create advertise-tools process");
                    LogError("tools not reported to dom0 this boot (console session %lu), /qubes-tools/qrexec=1 stays unset",
                        WTSGetActiveConsoleSessionId());
                }
                continue;
            }

            if (!libvchan_is_open(g_DaemonVchan)) // vchan broken
            {
                LogWarning("daemon disconnected");
                LeaveCriticalSection(&g_DaemonCriticalSection);
                break;
            }

            // handle data from daemon
            while (VchanGetReadBufferSize(g_DaemonVchan) > 0)
            {
                status = HandleDaemonMessage();
                if (ERROR_SUCCESS != status)
                {
                    run = FALSE;
                    win_perror2(status, "HandleDaemonMessage");
                    goto out;
                }
            }
        out:
            LeaveCriticalSection(&g_DaemonCriticalSection);
            continue;
        }

        if (signaledEvent < waitObjectsIndex) // wrapped processes
        {
            for (int i = 0; i < MAX_FDS; i++)
            {
                if (connection_info[i].handle == waitObjects[signaledEvent])
                {
                    release_connection(i);
                    break;
                }
            }
        }
    }

    LogVerbose("loop finished");

    ServiceCleanup();

    return status;
}

/**
 * @brief Print usage.
 */
void Usage(void)
{
    wprintf(L"qrexec agent service\n\nUsage: qrexec-agent <-i|-u>\n");
}

/**
 * @brief Log callback for xencontrol/libxenvchan.
 * @param level Message level.
 * @param function Function name.
 * @param format Message format.
 * @param args Message arguments.
 */
static void XifLogger(int level, const char* function, const WCHAR* format, va_list args)
{
    WCHAR buf[1024];

    StringCbVPrintfW(buf, sizeof(buf), format, args);
    // "%s", buf - NEVER buf as the format. _LogFormat is printf-style and buf is ALREADY formatted
    // by the line above, so a library message carrying a literal '%' would read garbage off
    // varargs that do not exist. The wrapper carried the identical defect and fixed it
    // (qrexec-wrapper.c XifLogger); this is the sibling in the LONG-LIVED service, where the cost
    // is worse - the agent dying takes qrexec out for the whole boot. Latent today (this sink is
    // registered for the control-vchan connect only, whose text is device paths, xenstore key
    // names built from local domain/port numbers, and numeric codes), which is why it survived.
    _LogFormat(level, FALSE, function, L"%s", buf);
}

/**
 * @brief Unlink a request the pipe thread queued, if it is still queued.
 * @return TRUE if this call unlinked it (the caller now owns and frees it); FALSE if the main thread already took it
 *         (then the main thread owns it and the caller must not touch it).
 */
static BOOL UnqueueServiceRequest(PSERVICE_REQUEST request)
{
    BOOL found = FALSE;
    EnterCriticalSection(&g_RequestCriticalSection);
    for (PLIST_ENTRY entry = g_RequestList.Flink; entry != &g_RequestList; entry = entry->Flink)
    {
        if (entry == &request->ListEntry)
        {
            RemoveEntryList(entry);
            found = TRUE;
            break;
        }
    }
    LeaveCriticalSection(&g_RequestCriticalSection);
    return found;
}

/**
 * @brief Thread servicing a single qrexec-client-vm
 * @param param CLIENT_CONTEXT*.
 */
DWORD WINAPI PipeClientThread(PVOID param)
{
    struct CLIENT_CONTEXT* ctx = (struct CLIENT_CONTEXT*)param;
    DWORD status = ERROR_OUTOFMEMORY;
    PSERVICE_REQUEST context;
    size_t stringSize;
    BOOL clientDisconnected = FALSE;

    context = malloc(sizeof(SERVICE_REQUEST));
    if (!context)
        goto cleanup;

    context->CommandLine = NULL;
    context->UserName = NULL;
    context->ServiceName = NULL;
    ZeroMemory(&context->RequestId, sizeof(context->RequestId));
    ZeroMemory(context->TargetDomain, sizeof(context->TargetDomain));

    // v4 request from qrexec-client-vm (see qrexec-v4.h): magic, target, service name (variable length), then as before
    UINT32 magic = 0;
    status = QpsRead(ctx->server, ctx->id, &magic, sizeof(magic));
    if (ERROR_SUCCESS != status)
    {
        // A PEER THAT HUNG UP BEFORE ASKING FOR ANYTHING IS NOT AN ERROR OF OURS, and this is the
        // ONLY read in this function where that is true: nothing has been requested yet, so
        // nothing was dispatched and nothing is lost. win_perror2 convicted us of it anyway.
        // MEASURED, supervision run 20261108T101227Z-2516195 (win11r-sup, 2 cycles): one line,
        // `PipeClientThread: QpsRead(magic) failed with error 0x6d: The pipe has been ended.`,
        // breaching error_lines_undeclared (max 0) and counted again by signatures_unclassified.
        // The harness's own --tolerate-error text had already named this half an unfixed product
        // defect NOT excused by the declaration. Owner 2026-10-07, carried in that gate's `why`:
        // an error line our own code wrote and that the run did not declare is "a defect to fix at
        // its cause (never to hide)"; 2026-10-23, on growing the dictionary instead: "regexes are
        // fine, but if none matches it should be acted on". The cause is this CLASSIFICATION.
        // The pipe library already decided the same thing for itself: QpsRead logs `peer gone,
        // nothing pending` at DEBUG when no bytes were buffered and an ERROR carrying both counts
        // when a message was truncated, and QpsWrite's sibling branch writes the contract out -
        // "the ERROR_BROKEN_PIPE return is unchanged, so a caller whose DATA MATTERED still
        // decides and can be as loud as it likes - only this library's duplicate line goes quiet"
        // (pipe-server.c:989-996). Here the caller's data did not matter, so this is that
        // duplicate line, and this is it going quiet.
        // ONE LEVEL ABOVE the library's two siblings deliberately: LOG_LEVEL_DEFAULT is
        // LOG_LEVEL_INFO (log.h:73), so DEBUG leaves no trace in a field log, and this is the only
        // line that can say the request header never arrived. It stays visible and names the fact;
        // it stops claiming a fault.
        // EVERY LATER READ IS UNCHANGED: past here a v4 magic has arrived, so a departure is a
        // request lost in flight, and that keeps its ERROR - as does the library's truncation branch.
        if (ERROR_BROKEN_PIPE == status || ERROR_PIPE_NOT_CONNECTED == status || ERROR_NOT_CONNECTED == status)
            LogInfo("client %lld departed before sending its request header (0x%x) - nothing was dispatched", ctx->id, status);
        else
            win_perror2(status, "QpsRead(magic)");
        goto cleanup;
    }
    if (magic != QREXEC_CLIENT_PIPE_MAGIC_V4)
    {
        LogError("qrexec-client-vm sent pipe format 0x%x, expected 0x%x (v4) - is it from the same package? request refused",
                 magic, QREXEC_CLIENT_PIPE_MAGIC_V4);
        status = ERROR_INVALID_DATA;
        goto cleanup;
    }

    status = QpsRead(ctx->server, ctx->id, context->TargetDomain, sizeof(context->TargetDomain));
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(target)");
        goto cleanup;
    }
    context->TargetDomain[sizeof(context->TargetDomain) - 1] = 0;

    // service name size, including the NUL terminator
    status = QpsRead(ctx->server, ctx->id, &stringSize, sizeof(stringSize));
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(service size)");
        goto cleanup;
    }
    if (stringSize < 2 || stringSize > MAX_SERVICE_NAME_LEN_V4)
    {
        LogError("service name size %Iu out of range (2..%u) - request refused", stringSize, MAX_SERVICE_NAME_LEN_V4);
        status = ERROR_INVALID_DATA;
        goto cleanup;
    }
    context->ServiceName = malloc(stringSize);
    if (!context->ServiceName)
    {
        status = ERROR_OUTOFMEMORY;
        goto cleanup;
    }
    status = QpsRead(ctx->server, ctx->id, context->ServiceName, (DWORD)stringSize);
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(service)");
        goto cleanup;
    }
    // exactly one NUL, at the end: the daemon refuses anything else (and must never see a malformed trigger)
    if (context->ServiceName[stringSize - 1] != 0 || strlen(context->ServiceName) != stringSize - 1)
    {
        LogError("service name is not a single NUL-terminated string - request refused");
        status = ERROR_INVALID_DATA;
        goto cleanup;
    }

    // user size, including null terminator
    status = QpsRead(ctx->server, ctx->id, &stringSize, sizeof(stringSize));
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(user size)");
        goto cleanup;
    }
    // a non-empty WCHAR string that fits the path limits we use: at least the terminator, whole WCHARs, bounded
    if (stringSize < sizeof(WCHAR) || stringSize % sizeof(WCHAR) != 0 || stringSize > 32768 * sizeof(WCHAR))
    {
        LogError("user size %Iu out of range - request refused", stringSize);
        status = ERROR_INVALID_DATA;
        goto cleanup;
    }

    context->UserName = malloc(stringSize);
    if (!context->UserName)
    {
        status = ERROR_OUTOFMEMORY; // status still held the previous read's ERROR_SUCCESS: cleanup would not free
        goto cleanup;
    }

    status = QpsRead(ctx->server, ctx->id, context->UserName, (DWORD)stringSize);
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(user)");
        goto cleanup;
    }
    context->UserName[stringSize / sizeof(WCHAR) - 1] = L'\0'; // guarantee the terminator before any use

    // command line size, including null terminator
    status = QpsRead(ctx->server, ctx->id, &stringSize, sizeof(stringSize));
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(cmd size)");
        goto cleanup;
    }
    // a non-empty WCHAR string that fits the path limits we use: at least the terminator, whole WCHARs, bounded
    if (stringSize < sizeof(WCHAR) || stringSize % sizeof(WCHAR) != 0 || stringSize > 32768 * sizeof(WCHAR))
    {
        LogError("cmd size %Iu out of range - request refused", stringSize);
        status = ERROR_INVALID_DATA;
        goto cleanup;
    }

    context->CommandLine = malloc(stringSize);
    if (!context->CommandLine)
    {
        status = ERROR_OUTOFMEMORY; // as above
        goto cleanup;
    }

    status = QpsRead(ctx->server, ctx->id, context->CommandLine, (DWORD)stringSize);
    if (ERROR_SUCCESS != status)
    {
        win_perror2(status, "QpsRead(cmd)");
        goto cleanup;
    }
    context->CommandLine[stringSize / sizeof(WCHAR) - 1] = L'\0'; // guarantee the terminator before any use

    ULONG requestId = (ULONG)InterlockedIncrement(&g_RequestId); // unique across concurrent pipe threads
    StringCbPrintfA(context->RequestId.ident, sizeof(context->RequestId.ident), "%lu", requestId);
    LogInfo("Received request from client %lld: domain '%S', service '%S', user '%s', local command '%s', request id %lu",
        ctx->id, context->TargetDomain, context->ServiceName,
        context->UserName, context->CommandLine, requestId);

    QpsDisconnectClient(ctx->server, ctx->id);
    clientDisconnected = TRUE;

    // MSG_TRIGGER_SERVICE4: fixed part + NUL-terminated service name. The source domain stays EMPTY, exactly as
    // upstream's qrexec-client-vm sends it unless a source qube is given.
    size_t nameSize = strlen(context->ServiceName) + 1;
    size_t triggerSize = sizeof(struct trigger_service_params4_fixed) + nameSize;
    PBYTE trigger = calloc(1, triggerSize);
    if (!trigger)
    {
        status = ERROR_OUTOFMEMORY;
        goto cleanup;
    }
    struct trigger_service_params4_fixed *fixed = (struct trigger_service_params4_fixed *)trigger;
    CopyMemory(fixed->target_domain, context->TargetDomain, sizeof(fixed->target_domain));
    fixed->target_domain[sizeof(fixed->target_domain) - 1] = 0;
    fixed->request_id = context->RequestId;
    CopyMemory(trigger + sizeof(*fixed), context->ServiceName, nameSize);
    // Queue the request BEFORE the trigger goes out: the daemon's MSG_SERVICE_CONNECT/REFUSED is matched on the main
    // thread, and a reply that arrives before the insert found nothing pending ("request not pending") and failed a
    // legitimate call. If the send fails, take it back out before cleanup frees it.
    EnterCriticalSection(&g_RequestCriticalSection);
    InsertTailList(&g_RequestList, &context->ListEntry);
    LeaveCriticalSection(&g_RequestCriticalSection);

    BOOL sent = VchanSendMessage(g_DaemonVchan, MSG_TRIGGER_SERVICE4_ID, trigger, (ULONG)triggerSize, L"trigger_service_params4");
    free(trigger);
    if (!sent)
    {
        LogError("sending trigger params to daemon failed");
        status = ERROR_INVALID_FUNCTION;
        if (!UnqueueServiceRequest(context))
        {
            // the main thread already took it (a reply to a partly sent trigger): it owns and frees it now
            context = NULL;
        }
        goto cleanup;
    }

    status = ERROR_SUCCESS;
    // context and user/command line will be freed in HandleService*

cleanup:
    if (status != ERROR_SUCCESS)
    {
        if (context)
        {
            free(context->ServiceName);
            free(context->UserName);
            free(context->CommandLine);
        }
        free(context);

    }

    // The pipe client is released on every path (AUDIT-qrexec 7.3): a request that fails before it
    // is forwarded does not leave its client object, queues and lock behind, nor - once the reader
    // only takes what its queue has room for (#20) - a reader that waits for room for ever.
    if (!clientDisconnected)
        QpsDisconnectClient(ctx->server, ctx->id);

    free(ctx);
    return status;
}

/**
 * @brief Pipe server callback: client connected.
 * @param server Pipe server.
 * @param id Client id.
 * @param context User context (unused).
 */
void ClientConnectedCallback(PIPE_SERVER server, LONGLONG id, PVOID context)
{
    UNREFERENCED_PARAMETER(context);

    HANDLE clientThread;

    struct CLIENT_CONTEXT* ctx = malloc(sizeof(struct CLIENT_CONTEXT));
    if (!ctx)
        exit(ERROR_OUTOFMEMORY);

    ctx->server = server;
    ctx->id = id;

    clientThread = CreateThread(NULL, 0, PipeClientThread, ctx, 0, NULL);
    if (!clientThread)
    {
        win_perror("create client thread");
        // No thread will serve or release this client, so it is released here (AUDIT-qrexec 7.3).
        // This runs on the pipe server's per-client handshake thread, not its accept loop, and outside
        // the server lock, as every connect callback does.
        QpsDisconnectClient(server, id);
        free(ctx);
        return;
    }
    CloseHandle(clientThread);
    // the client thread will take care of processing client's data
}

/**
 * @brief Main pipe server processing loop.
 * @param param PIPE_SERVER.
 */
DWORD WINAPI PipeServerThread(PVOID param)
{
    // only returns on error
    LogVerbose("start");
    return QpsMainLoopEx((PIPE_SERVER)param, g_TriggerPipeListening);
}

/**
 * @brief Launch QWT-specific autostart entries from the registry config.
 */
DWORD ProcessAutostarts()
{
    WCHAR* autostarts = NULL;
    WCHAR moduleName[CFG_MODULE_MAX];
    DWORD status = CfgGetModuleName(moduleName, RTL_NUMBER_OF(moduleName));
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "Failed to get self module name");
        goto cleanup;
    }

    DWORD buffer_length = 10 * MAX_PATH_LONG;
    autostarts = malloc(buffer_length * sizeof(WCHAR)); // arbitrary limit
    if (!autostarts)
    {
        status = ERROR_OUTOFMEMORY;
        goto cleanup;
    }

    status = CfgReadMultiString(moduleName, REG_CONFIG_AUTOSTART_VALUE, autostarts, buffer_length, NULL);
    if (ERROR_SUCCESS != status)
    {
        // THE VALUE IS OPTIONAL, and not having it is the normal configuration: ERROR_FILE_NOT_FOUND here
        // means "no autostart entries", not "the read failed". It went through win_perror2, which logs at
        // ERROR, so every boot of every guest wrote an error line about a value nobody had set - two of the
        // eleven error lines a fresh boot of our own guest carried on 2026-10-07. A REAL read failure
        // (access denied, the wrong value type, a buffer too small) is still an error and still says so.
        if (ERROR_FILE_NOT_FOUND == status)
            LogInfo("no " REG_CONFIG_AUTOSTART_VALUE L" configured - nothing to autostart");
        else
            win_perror2(status, "CfgReadMultiString(" REG_CONFIG_AUTOSTART_VALUE L")");
        status = ERROR_SUCCESS; // this is non-fatal
        goto cleanup;
    }

    for (WCHAR* entry = autostarts; *entry; entry += wcslen(entry))
    {
        LogDebug("running autostart: %s", entry);
        HANDLE process;
        status = CreateNormalProcessAsCurrentUser(entry, &process);
        if (status == ERROR_SUCCESS)
            CloseHandle(process);
        else
            // Not retried this boot, so a dropped entry is a real loss, not a warning.
            LogError("Failed to start autostart entry (dropped for this boot): %s, error %u", entry, status);
    }

    status = ERROR_SUCCESS;
cleanup:
    free(autostarts);
    return status;
}

/**
 * @brief Service worker thread.
 * @param param Worker context.
 * @return Error code.
 */
DWORD WINAPI ServiceExecutionThread(void* param)
{
    DWORD status;
    HANDLE pipeServerThread;
    PSERVICE_WORKER_CONTEXT ctx = param; // supplied by the common service code.
    PSECURITY_DESCRIPTOR sd;
    PACL acl;
    SECURITY_ATTRIBUTES sa = { 0 };

    LogInfo("Service started");

    libvchan_register_logger(XifLogger, LogGetLevel());

    // ProcessAutostarts() is called from WatchForEvents after qubesdb is reachable, not here.

    // Each failure below is the trigger pipe server not created at start, a hard failure (ADR-qrexec §3 point 5): every
    // one is an allocation (the Everyone SID, the ACL, the descriptor, the server's own block, the event, the thread).
    // winutils' CreatePublicPipeSecurityDescriptor returns ERROR_SUCCESS with no descriptor when the descriptor's own
    // LocalAlloc fails (exec.c), and the pipe would then be created with the default DACL, so that is caught here.
    status = CreatePublicPipeSecurityDescriptor(&sd, &acl);
    if (status == ERROR_SUCCESS && !sd)
        status = ERROR_OUTOFMEMORY;
    if (status != ERROR_SUCCESS)
        return PipeServerHardFailure(L"create pipe security descriptor", status);

    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    sa.lpSecurityDescriptor = sd;

    // initialize pipe server for local clients
    PIPE_SERVER pipeServer = NULL;
    status = QpsCreate(TRIGGER_PIPE_NAME,
        4096, // pipe buffers
        4096, // read buffer
        1000, // write timeout
        ClientConnectedCallback,
        NULL,
        NULL,
        NULL,
        &sa,
        &pipeServer);

    // This used to be logged and passed by: the accept thread then ran on a NULL server.
    if (ERROR_SUCCESS != status)
        return PipeServerHardFailure(L"create pipe server", status);

    LogVerbose("pipe server: %p", pipeServer);

    // The accept thread is created suspended, so the trigger pipe does not exist yet: a caller
    // inside the qube is not accepted before the control channel is connected and the hello is
    // sent. WatchForEvents resumes the thread at that point. A stop before then ends it with the
    // wait and the kill below, as it ends a running one.
    // The accept loop sets g_TriggerPipeListening once the pipe exists; WatchForEvents waits for it
    // before starting advertise-tools. Manual reset: it stays set once the pipe exists.
    g_TriggerPipeListening = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!g_TriggerPipeListening)
    {
        status = GetLastError();
        return PipeServerHardFailure(L"create trigger pipe event", status);
    }
    pipeServerThread = CreateThread(NULL, 0, PipeServerThread, pipeServer, CREATE_SUSPENDED, NULL);
    if (!pipeServerThread)
    {
        status = GetLastError();
        return PipeServerHardFailure(L"create pipe server thread", status);
    }

    LogVerbose("pipe thread: %p, entering loop", pipeServerThread);

    status = WatchForEvents(ctx->StopEvent, pipeServerThread);
    if (ERROR_SUCCESS != status)
        LogDebug("WatchForEvents failed");

    ServiceCleanup();
    // FIXME: pipe server doesn't have the ability for graceful stop

    LogDebug("Waiting for the pipe server thread to exit");
    if (WaitForSingleObject(pipeServerThread, 1000) != WAIT_OBJECT_0)
        TerminateThread(pipeServerThread, 0);
    CloseHandle(pipeServerThread);

    LocalFree(acl);
    LocalFree(sd);

    LogInfo("Shutting down, status %u", status);

    // Propagate the worker's outcome. Returning ERROR_SUCCESS after a WaitForQdb timeout (or a
    // VchanInitServer / HandleDaemonMessage failure) made the service stop with exit code 0, so
    // the SCM failure actions armed by the installer never fired and QrexecAgent stayed Stopped
    // for the rest of the boot. A stop request and a daemon disconnect still return 0 (unchanged).
    // (service.c must forward this code to SetServiceStatus for the restart to actually happen.)
    return status;
}

static DWORD WINAPI ServiceCleanup(void)
{
    // THE ORDER IS THE WHOLE FIX. This closed and cleared g_DaemonVchan under NO lock, while a pipe
    // thread can be inside VchanSendMessage holding g_DaemonCriticalSection across the send (:311-334)
    // and parked in winutils' wait for ring room. It runs on the service thread BEFORE the pipe server
    // is joined - ServiceExecutionThread calls this, and only then waits 1 s and TerminateThread()s,
    // with its own FIXME that the pipe server has no graceful stop - so the close races a live sender
    // by construction, not by luck. That is the use-after-unmap qrexec-wrapper fixed for itself in
    // 1df5a7b (2026-09-30) and this component never got.
    //
    // Announce the teardown FIRST and UNLOCKED: that is what releases a sender parked in the shared
    // wait (it returns FALSE and leaves the critical section), so taking the lock below cannot block
    // on it. Taking the lock without announcing first would merely trade a use-after-unmap for a
    // service that never stops. Jev scored this shape both_legs 0.95.
    VchanBeginTeardown();

    EnterCriticalSection(&g_DaemonCriticalSection);
    if (g_DaemonVchan)
    {
        libvchan_close(g_DaemonVchan);
        g_DaemonVchan = NULL;
    }
    LeaveCriticalSection(&g_DaemonCriticalSection);
    return ERROR_SUCCESS;
}

int wmain(int argc, WCHAR* argv[])
{
    UNREFERENCED_PARAMETER(argc);
    UNREFERENCED_PARAMETER(argv);

    DWORD status;

#ifdef _DEBUG
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_CHECK_ALWAYS_DF | _CRTDBG_CHECK_CRT_DF);
#endif
    LogVerbose("start");

    // ONE CPU FOR QREXEC'S VCHAN WORK (2026-09-27). Every qrexec call spawns a qrexec-wrapper from
    // this process, and each wrapper opens and closes a vchan and an event channel. A child inherits
    // its parent's affinity mask, so pinning HERE keeps all of that event-channel open/close work on
    // one CPU: no two of our qrexec processes can update the PV bus driver's channel table from
    // different CPUs at the same moment. The stall has been caught at bursts of exactly this work
    // (the install launch; post-install qrexec checks ~30 s after a boot). qrexec-wrapper gives the
    // service payload it starts the full mask back, so user work is not confined to this CPU.
    {
        // Every wrapper this process starts inherits the pin; the line says only what this process did.
        DWORD_PTR procMask = 0, sysMask = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) && sysMask)
        {
            DWORD_PTR one = sysMask & (~sysMask + 1); // the lowest CPU the system has
            if (SetProcessAffinityMask(GetCurrentProcess(), one))
                LogInfo("QREXECPIN qrexec pinned to CPU mask 0x%Ix (system 0x%Ix)", one, sysMask);
            else
                LogWarning("QREXECPIN could not pin qrexec to one CPU (error 0x%x) - running UNPINNED", GetLastError());
        }
        else
        {
            LogWarning("QREXECPIN could not read the affinity masks (error 0x%x) - running UNPINNED", GetLastError());
        }
    }

    InitializeCriticalSection(&g_DaemonCriticalSection);
    InitializeCriticalSection(&g_RequestCriticalSection);
    InitializeSRWLock(&g_ConnectionsHandlesLock);
    InitializeListHead(&g_RequestList);

    status = SvcMainLoop(
        SERVICE_NAME,
        0,
        ServiceExecutionThread,
        NULL,
        NULL,
        NULL);

    LogVerbose("exiting");
    return status;
}
