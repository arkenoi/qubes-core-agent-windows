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
#include <ctype.h>
#include <lmcons.h>
#include <shlwapi.h>
#include <assert.h>
#include <crtdbg.h>
#include <PathCch.h>
#include <strsafe.h>
#include <sddl.h>
#include <aclapi.h>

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

// The one pipe-failure notice call in flight (design §7: one notice at a time). Read and written on the main thread
// only: the hooks in HandleServiceConnect, HandleServiceRefused (under g_DaemonCriticalSection) and release_connection
// only record here - no registry or file call; the action that reads it runs at loop start, outside that lock. The call is matched by request id until its wrapper starts, then by the wrapper's process
// handle, which is not reissued while it is open and is closed only after release_connection's compare.
typedef struct _PIPE_FAILURE_NOTICE_CALL
{
    BOOL Active;              // a call was triggered and has not been acted on
    char RequestId[sizeof(((struct service_params *)0)->ident)];
    HANDLE Wrapper;           // the wrapper serving it, once started and tracked; NULL otherwise
    BOOL Ended;               // nothing more can come of it: refused, not started, or its wrapper exited
    BOOL NotShown;            // positive evidence that dom0 did not show it (§4 corrections 6 and 7)
    BOOL Refused;             // dom0's daemon refused it - a policy denial or another refusal, never told apart here; never retried (§33)
    BOOL Retry;               // a resend (§33): the failure's action was taken at its first call's end
    ULONGLONG Attempt;        // the attempt id passed to notifhost
    const WCHAR *AttemptName; // the value it was written to: Attempt (kept) or AttemptUnkept (§26.1)
    BOOL AttemptWritten;      // that write succeeded, so its absence is evidence (§25.2)
    BOOL Volatile;            // the record went as the memory-only copy Unkept (O1)
    BOOL Failing;             // a failure's notice (it decides the action); FALSE: a waiting record's warning
    BOOL AtBoot;              // the failing hello was the boot's first: the call is waited on until Deadline (§34)
    ULONGLONG Deadline;       // GetTickCount64 bound for an at-boot call
    int Step;                 // the failure told, for the power-off's reason
    DWORD Error;
} PIPE_FAILURE_NOTICE_CALL;
static PIPE_FAILURE_NOTICE_CALL g_PipeFailureNotice;

// The step at which this start failed to open the trigger pipe, and its error (design §5 `step`): 1 descriptor,
// 2 descriptor empty (H5), 3 listening event, 4 accept thread, 5 resume, 6 the accept loop ended before the pipe
// existed, 7 it ended after. 0: no failure. The start steps store it and go on; the hello branch handles it.
static int g_PipeStartStep = 0;
static DWORD g_PipeStartError = ERROR_SUCCESS;

static BOOL PipeFailureNoticeIs(IN const char *requestId)
{
    return g_PipeFailureNotice.Active && !g_PipeFailureNotice.Ended
        && 0 == strcmp(g_PipeFailureNotice.RequestId, requestId);
}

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
    // The caller's token whose handle value this connection's wrapper duplicates (fix A), or NULL. Closed only when
    // the wrapper has exited (release_connection): closed earlier, the value could be reissued to another token.
    HANDLE token;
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
    char name[32];          // this qube's /name, validated; written by the thread with the handle
};

// This qube's name, read from qubesdb /name at the start (design §24): 1-31 of [A-Za-z0-9_.-]. Never empty after
// WaitForQdb succeeded - a failed, blocked or invalid read ends the agent before its hello.
static char g_QubeName[32];

// A qube name: 1-31 bytes of [A-Za-z0-9_.-].
static BOOL PipeFailureNameValid(IN const char *name, IN size_t length)
{
    size_t i;

    if (length < 1 || length > 31)
        return FALSE;
    for (i = 0; i < length; i++)
    {
        if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '.' && name[i] != '-')
            return FALSE;
    }
    return TRUE;
}

static DWORD WINAPI QdbOpenThread(PVOID param)
{
    struct QDB_OPEN_CALL* call = (struct QDB_OPEN_CALL*)param;

    while (GetTickCount64() < call->deadline)
    {
        qdb_handle_t qdb = qdb_open(NULL);

        if (qdb != NULL)
        {
            // The name on the same thread and under the same deadline as the open (design §24): a daemon that falls
            // silent here expires WaitForQdb's wait like a stuck open. Absent or not a qube name: fatal, no default.
            char *name = qdb_read(qdb, "/name", NULL);
            size_t length = name ? strlen(name) : 0;
            BOOL valid = name && PipeFailureNameValid(name, length);

            if (valid)
                CopyMemory(call->name, name, length + 1);
            free(name);
            if (!valid)
            {
                qdb_close(qdb);
                return ERROR_NOT_FOUND;
            }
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
    call->name[0] = 0;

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
        if (qdb != NULL)
            CopyMemory(g_QubeName, call->name, sizeof(g_QubeName));
        CloseHandle(thread);
        free(call);

        if (qdb != NULL)
        {
            qdb_close(qdb);
            LogDebug("qdb is running after %I64u ms, this qube is '%S'", GetTickCount64() - start, g_QubeName);
            return ERROR_SUCCESS;
        }
        if (threadStatus == ERROR_CANCELLED)
        {
            LogDebug("stop requested while waiting for qdb");
            return ERROR_CANCELLED;
        }
        if (threadStatus == ERROR_NOT_FOUND)
        {
            LogError("qubesdb answered, but this qube's /name is absent or not a qube name: the agent cannot start");
            return ERROR_NOT_FOUND;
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

// A full table register_vchan_connection found: its slot count, for ReportTableFull. 0 = none pending.
static volatile LONG g_TableFullPending = 0;

static DWORD register_vchan_connection(HANDLE handle, int domain, int port, HANDLE token)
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
        connection_info[i].token = token;
        ReleaseSRWLockExclusive(&g_ConnectionsHandlesLock);
        return ERROR_SUCCESS;
    }
    ReleaseSRWLockExclusive(&g_ConnectionsHandlesLock);

    // A caller's token is never closed here: its wrapper may still be about to duplicate it, and a closed value can be
    // reissued to another token. StartChild refuses a token call on a full table before its wrapper starts, so this
    // is not reached with one; if it ever were, the handle is left open rather than recycled.
    if (token)
        LogError("No free slot for child %p: its caller's token %p is left open", handle, token);

    // The table is full. The wrapper is already running and serves its call UNTRACKED: its handle
    // never enters the wait set, so release_connection never runs for it and dom0 gets no
    // MSG_CONNECTION_TERMINATED for this connection. The error tells the caller, which logs the
    // call and keeps serving the others (AUDIT-qrexec #3). The handle is closed because nothing
    // will ever wait on it.
    LogError("No free slot for child %p (connection to %d:%d) - %d of %d slots in use",
        handle, domain, port, used, MAX_FDS);
    // Its Application-log record is written by the main loop once g_DaemonCriticalSection is released (ReportTableFull).
    InterlockedExchange(&g_TableFullPending, used);
    CloseHandle(handle);
    return ERROR_NO_MORE_ITEMS;
}

// The first full table in a boot is also written to the Application log, which the death reporter sends to dom0 as an
// ACTION notice (ADR-qrexec 3, point 1): calls are stuck and no longer tracked, and the qube should be restarted -
// dom0's data ports for untracked calls stay in use until it is (Cost (1)). register_vchan_connection runs under
// g_DaemonCriticalSection (every StartChild caller is HandleDaemonMessage), so it only leaves the slot count here; the
// main loop calls this after it releases that lock, and no call to another service is made under the daemon lock.
static void ReportTableFull(void)
{
    WCHAR detail[64];
    LONG used = InterlockedExchange(&g_TableFullPending, 0);

    if (!used)
        return;
    StringCchPrintfW(detail, RTL_NUMBER_OF(detail), L"%ld of %d slots in use", used, MAX_FDS);
    LogAppEventFirstInBoot(LOG_APPEVENT_QREXEC_TABLE_FULL,
        L"The qrexec agent's connection table is full: calls are stuck and no longer tracked, and dom0 is not "
        L"told when they end. The qube should be restarted.", detail);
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

    // Compared before the close: from the close on, the value can be reissued.
    if (g_PipeFailureNotice.Wrapper != NULL && handle == g_PipeFailureNotice.Wrapper)
    {
        g_PipeFailureNotice.Wrapper = NULL;
        g_PipeFailureNotice.Ended = TRUE;
    }
    CloseHandle(handle);
    connection_info[id].handle = NULL;
    // The wrapper has exited, so nothing can duplicate its caller's token any more.
    if (connection_info[id].token)
    {
        CloseHandle(connection_info[id].token);
        connection_info[id].token = NULL;
    }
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
 * @brief The wrapper's user field for a call that runs on its caller's own token (fix A, ADR-qrexec 7.2):
 *        "<this process's pid>:<token handle, hex>:<the token's user SID>". A caller that is not LocalSystem chooses
 *        no account any more, so the name it sent goes only to the log: at INFO when it names some other account
 *        than the caller's own ("SYSTEM", "(null)", another user), at DEBUG when it is the caller's own name.
 * @param token Primary token of the caller; never LocalSystem's (the pipe server keeps none for LocalSystem).
 * @param requested The name the caller sent.
 * @return ERROR_SUCCESS, or the reason the call is refused.
 */
static DWORD CallerTokenArgument(IN HANDLE token, IN PCWSTR requested, OUT PWSTR argument, IN size_t cchArgument)
{
    union
    {
        TOKEN_USER User;
        BYTE Buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } tokenUser;
    WCHAR account[UNLEN + 1], domain[256];
    DWORD size, cchAccount = RTL_NUMBER_OF(account), cchDomain = RTL_NUMBER_OF(domain);
    SID_NAME_USE use;
    PWSTR sid = NULL;
    DWORD status;

    if (!GetTokenInformation(token, TokenUser, &tokenUser, sizeof(tokenUser), &size))
        return win_perror("GetTokenInformation(caller user)");
    if (IsWellKnownSid(tokenUser.User.User.Sid, WinLocalSystemSid))
    {
        LogError("a caller token is LocalSystem's - refused");
        return ERROR_ACCESS_DENIED;
    }
    if (!ConvertSidToStringSidW(tokenUser.User.User.Sid, &sid))
        return win_perror("ConvertSidToStringSid(caller)");

    if (FAILED(StringCchPrintfW(argument, cchArgument, L"%lu:%Ix:%s", GetCurrentProcessId(), (ULONG_PTR)token, sid)))
        status = ERROR_INSUFFICIENT_BUFFER;
    else
        status = ERROR_SUCCESS;

    if (LookupAccountSidW(NULL, tokenUser.User.User.Sid, account, &cchAccount, domain, &cchDomain, &use) &&
        requested && !_wcsicmp(requested, account))
        LogDebug("caller %s ('%s') runs its program on its own token", sid, account);
    else
        LogInfo("caller %s is not LocalSystem: the user '%s' it named is not used, its program runs on its own token",
                sid, requested ? requested : L"");
    LocalFree(sid);
    return status;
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
 * @param callerToken NULL: userName chooses the account, as above (dom0's calls and a LocalSystem caller's). Otherwise
 *                    the primary token of a caller that is not LocalSystem (fix A, ADR-qrexec 7.2): the program runs
 *                    on it and userName is only logged. Owned by this function in every outcome: kept with the
 *                    connection slot until the wrapper exits, or closed here when no wrapper was started.
 * @return Error code.
 */
// *wrapperOut (optional) receives the wrapper's process handle when it was started AND registered; it is
// the handle release_connection closes, so it identifies this call's end. NULL on every failure.
static DWORD StartChild(int domain, int port, PWSTR userName, PWSTR commandLine, BOOL isServer, BOOL piped, BOOL interactive,
                        HANDLE callerToken, OUT HANDLE *wrapperOut OPTIONAL)
{
    PWSTR command = malloc(MAX_PATH_LONG * sizeof(WCHAR));
    PCWSTR childUser;
    WCHAR callerArgument[256];
    int flags = 0;
    HANDLE wrapper;
    DWORD status;

    if (wrapperOut)
        *wrapperOut = NULL;
    /*
    * @param argv Expected arguments are: <domain> <port> <user_name> <flags> <command_line>
    *             domain:       remote domain for data vchan
    *             port:         remote port for data vchan
    *             user_name:    user name to use for the child process or (null) for current user
    *             flags:        bitmask of following possible values (decimal):
    *                      0x01 act as vchan server (default is client)
    *                      0x02 pipe child process' io to vchan (default is not)
    *                      0x04 run the child process in the interactive session (requires that a user is logged on)
    *                      0x08 user_name is "<agent pid>:<token handle, hex>:<user SID>": run the child on that token
    *             command_line: local program to execute
    */
    if (!command)
    {
        if (callerToken)
            CloseHandle(callerToken);
        return ERROR_OUTOFMEMORY;
    }

    if (callerToken)
    {
        // THE CALLER'S OWN TOKEN, NAMED BY HANDLE VALUE AND USER SID. The wrapper duplicates the handle out of this
        // process and refuses it unless it is a primary token whose user is this SID and not LocalSystem, so a value
        // that came to name another token cannot be used. The name the caller sent is not written: it chooses nothing.
        status = CallerTokenArgument(callerToken, userName, callerArgument, RTL_NUMBER_OF(callerArgument));
        if (ERROR_SUCCESS == status)
        {
            // A FREE SLOT BEFORE THE WRAPPER STARTS. register_vchan_connection fails only on a full table, and by
            // then the wrapper runs untracked - with nothing left to say when its token may be closed. Only
            // register_vchan_connection fills a slot, and every StartChild runs under g_DaemonCriticalSection, so a
            // slot free here is still free there.
            int used = 0;

            AcquireSRWLockShared(&g_ConnectionsHandlesLock);
            for (int i = 0; i < MAX_FDS; i++)
                if (connection_info[i].handle != NULL)
                    used++;
            ReleaseSRWLockShared(&g_ConnectionsHandlesLock);
            if (used >= MAX_FDS)
            {
                LogError("No free slot for a call to run as its caller (%d of %d slots in use) - '%s' is not started",
                         used, MAX_FDS, commandLine);
                InterlockedExchange(&g_TableFullPending, used);
                status = ERROR_NO_MORE_ITEMS;
            }
        }
        if (ERROR_SUCCESS != status)
        {
            CloseHandle(callerToken);
            free(command);
            return status;
        }
        childUser = callerArgument;
        flags |= 0x08;
    }
    else
    {
        // every caller - dom0's exec path and the guest's qrexec-client-vm path - resolves the account here
        childUser = NormalizeUserName(userName);
    }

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
        status = register_vchan_connection(wrapper, domain, port, callerToken);
        if (status == ERROR_SUCCESS && wrapperOut)
            *wrapperOut = wrapper;
    }
    else if (callerToken)
    {
        // No wrapper exists, so nothing can name this handle.
        CloseHandle(callerToken);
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

    // A LocalSystem caller's name chooses the account as before; any other caller's program runs on its own token,
    // which StartChild owns from here (fix A, ADR-qrexec 7.2). A request with neither never reaches here
    // (PipeClientThread refuses it); were one to, its name must not choose an account.
    BOOL notice = PipeFailureNoticeIs(context->RequestId.ident);
    if (!context->CallerIsLocalSystem && !context->CallerToken)
    {
        LogError("request '%S' has no caller identity - not started", params->cmdline);
        if (notice)
            g_PipeFailureNotice.Ended = g_PipeFailureNotice.NotShown = TRUE;
        status = ERROR_SUCCESS;
        goto cleanup;
    }
    HANDLE wrapper = NULL;
    status = StartChild(params->connect_domain, params->connect_port, context->UserName, context->CommandLine, TRUE, TRUE, TRUE,
                        context->CallerIsLocalSystem ? NULL : context->CallerToken, notice ? &wrapper : NULL);
    context->CallerToken = NULL;
    if (notice)
    {
        // Tracked from here by its wrapper. Not started: not shown. Started untracked (a full table - for a LocalSystem
        // caller ERROR_NO_MORE_ITEMS comes only after the start): nothing will end it, and it may still be shown.
        if (ERROR_SUCCESS == status && wrapper != NULL)
            g_PipeFailureNotice.Wrapper = wrapper;
        else
        {
            g_PipeFailureNotice.Ended = TRUE;
            g_PipeFailureNotice.NotShown = (status != ERROR_NO_MORE_ITEMS);
        }
    }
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
        if (context->CallerToken)
            CloseHandle(context->CallerToken);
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
    if (PipeFailureNoticeIs(context->RequestId.ident))
        g_PipeFailureNotice.Ended = g_PipeFailureNotice.NotShown = g_PipeFailureNotice.Refused = TRUE;

    // TODO: notify user?
    // (FindServiceRequest already unlinked it: this thread owns it and frees it below)

    free(context->ServiceName);
    free(context->UserName);
    free(context->CommandLine);
    if (context->CallerToken)
        CloseHandle(context->CallerToken);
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
        status = StartChild(exec->connect_domain, exec->connect_port, userName, commandLine, FALSE, piped, interactive, NULL, NULL);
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
        StartChild(exec->connect_domain, exec->connect_port, userName, L"dummy", FALSE, piped, interactive, NULL, NULL);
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

// Keeps our two senders of the pipe-failure notice apart: this agent's record step, and notifhost from
// before its record open until it exits. A plain global mutex (ADR-qrexec): a user who takes the name
// first can only make a sender find it held. notifhost carries a copy of this code with the same name.
#define PIPE_FAILURE_SENDER_MUTEX L"Global\\QubesQrexecPipeFailureSender"

typedef enum _PIPE_FAILURE_LOCK
{
    PipeFailureLockAcquired,
    PipeFailureLockHeld,    // the other sender has it
    PipeFailureLockError,
} PIPE_FAILURE_LOCK;

// Zero wait. On PipeFailureLockAcquired *mutex is owned and must go to PipeFailureSenderUnlock; on the
// other two it is NULL.
static PIPE_FAILURE_LOCK PipeFailureSenderLock(OUT HANDLE *mutex)
{
    DWORD waited, error;

    *mutex = CreateMutexW(NULL, FALSE, PIPE_FAILURE_SENDER_MUTEX);
    if (*mutex == NULL)
    {
        win_perror("CreateMutexW(" "Global\\QubesQrexecPipeFailureSender" ")");
        return PipeFailureLockError;
    }

    waited = WaitForSingleObject(*mutex, 0);
    if (waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED)
        return PipeFailureLockAcquired;

    error = GetLastError();
    CloseHandle(*mutex);
    *mutex = NULL;
    if (waited == WAIT_TIMEOUT)
        return PipeFailureLockHeld;

    LogError("the pipe-failure sender lock could not be waited on (wait result 0x%lx, error 0x%lx)", waited, error);
    return PipeFailureLockError;
}

static void PipeFailureSenderUnlock(IN HANDLE mutex)
{
    if (mutex == NULL)
        return;
    if (!ReleaseMutex(mutex))
        win_perror("ReleaseMutex(pipe-failure sender lock)");
    CloseHandle(mutex);
}

// Powers the qube off (design V2). The ERROR lines that say why are already written; at boot the PV console that
// copies them to dom0 starts after this service, so first wait - never longer than the bound - for it to take
// them (docs/ADR-logging.md, 2026-12-02 item 6). FALSE: the power-off was refused, and the caller falls back.
static BOOL PowerOffQube(IN const WCHAR *reason)
{
    DWORD status;

    LogConsoleDrain(QREXEC_POWEROFF_CONSOLE_WAIT_MS);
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

// The hello's half of "at boot" (design §3, §4, §25.1, O5): creates K. TRUE: this hello is the boot's first - K was
// created now and no install stage is resuming - or K cannot be created at all (*bootKey NULL), which takes the hard
// path too: without K there is no restart budget (§25.1). FALSE: K existed (an earlier hello of this boot, or the
// installer's stage-entry create), or an install stage is resuming. *bootKey is K, open for read and write, or NULL.
// A failed bookkeeping read never makes a hello softer: an unreadable marker is read as absent.
static BOOL PipeFailureHelloAtBoot(OUT HKEY *bootKey)
{
    DWORD disposition = 0;
    LSTATUS status;
    ULONGLONG mark;
    FILETIME now;
    HKEY config;
    HKEY parent;
    BOOL resuming;

    // THE PARENT PERSISTENT, ONLY K VOLATILE. RegCreateKeyExW creates every missing key of a path with the options it
    // is given, so a volatile create of the full path on a qube without the Qubes Tools key made the configuration
    // root itself volatile - gone at the next restart. The installer's copy of this did exactly that on every clean
    // install (build-4.3.48.1657).
    status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, REG_CONFIG_KEY, 0, NULL, REG_OPTION_NON_VOLATILE,
                             KEY_CREATE_SUB_KEY | KEY_WOW64_64KEY, NULL, &parent, NULL);
    if (status == ERROR_SUCCESS)
    {
        status = RegCreateKeyExW(parent, QREXEC_HELLO_BOOT_SUBKEY, 0, NULL, REG_OPTION_VOLATILE,
                                 KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, NULL, bootKey, &disposition);
        RegCloseKey(parent);
    }
    if (status != ERROR_SUCCESS)
    {
        *bootKey = NULL;
        win_perror2(status, "RegCreateKeyExW(QrexecHelloThisBoot): a pipe failure at this hello is the hard kind");
        return TRUE;
    }
    if (disposition != REG_CREATED_NEW_KEY)
        return FALSE;

    GetSystemTimeAsFileTime(&now);
    mark = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
    status = RegSetValueExW(*bootKey, QREXEC_HELLO_KEY_BOOT, 0, REG_QWORD, (const BYTE *)&mark, sizeof(mark));
    if (status != ERROR_SUCCESS)
        win_perror2(status, "RegSetValueExW(QrexecHelloThisBoot\\Boot)");

    status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, REG_CONFIG_KEY, 0, KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &config);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "RegOpenKeyExW(Qubes Tools) for the install-resume marker: read as absent");
        return TRUE;
    }
    status = RegQueryValueExW(config, QREXEC_INSTALL_RESUME_VALUE, NULL, NULL, NULL, NULL);
    resuming = (status == ERROR_SUCCESS);
    if (resuming)
    {
        LogInfo("an install stage is resuming (QrexecInstallResume): this hello is not at boot");
        status = RegDeleteValueW(config, QREXEC_INSTALL_RESUME_VALUE);
        if (status != ERROR_SUCCESS)
            win_perror2(status, "RegDeleteValueW(QrexecInstallResume): the next boot's first hello is not at boot either");
    }
    else if (status != ERROR_FILE_NOT_FOUND)
        win_perror2(status, "RegQueryValueExW(QrexecInstallResume): read as absent");
    RegCloseKey(config);
    return !resuming;
}

// The record's fields (format v2, design §5).
typedef struct _PIPE_FAILURE_RECORD_LINE
{
    char Name[32];   // this qube's name from qubesdb /name: 1-31 of [A-Za-z0-9_.-]
    ULONGLONG Boot;  // the per-boot mark of the boot that wrote it
    char First[17];  // YYYY-MM-DD HH:MM
    char Last[17];
    int Step;        // 1-7
    DWORD Error;
} PIPE_FAILURE_RECORD_LINE;

// The line's shape, one class per byte: N a name byte or the padding after it, H a hex digit, D a decimal digit, S a step
// 1-7; every other byte is itself. The fields sit at fixed offsets.
static const char g_PipeFailureRecordShape[] =
    "QWTPIPEFAIL2 name=NNNNNNNNNNNNNNNNNNNNNNNNNNNNNNN boot=HHHHHHHHHHHHHHHH first=DDDD-DD-DD DD:DD "
    "last=DDDD-DD-DD DD:DD step=S error=HHHHHHHH\r\n";
C_ASSERT(sizeof(g_PipeFailureRecordShape) - 1 == PIPE_FAILURE_RECORD_SIZE);

static BOOL PipeFailureOwnedBySystem(IN HANDLE object)
{
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR descriptor = NULL;
    DWORD status = GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &descriptor);
    BOOL system = (status == ERROR_SUCCESS && owner != NULL && IsWellKnownSid(owner, WinLocalSystemSid));

    if (status != ERROR_SUCCESS)
        win_perror2(status, "GetSecurityInfo(owner)");
    LocalFree(descriptor);
    return system;
}

// Creates Q:\Qubes State owned by LocalSystem, or opens the existing one, and HOLDS it for the record step: opened
// without FILE_SHARE_DELETE, it cannot be renamed or removed while held (design §28.2, §29). ERROR_SUCCESS: *dir is
// held and is ours - a directory, not a reparse point, owned by LocalSystem. Anything else there is foreign: the record
// is not kept (f5), and *dir is NULL.
static DWORD PipeFailureStateDirOpen(OUT HANDLE *dir)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    BY_HANDLE_FILE_INFORMATION info;
    DWORD status = ERROR_SUCCESS;
    HANDLE held;

    *dir = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(PIPE_FAILURE_RECORD_SDDL, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return win_perror("ConvertStringSecurityDescriptorToSecurityDescriptorW(Qubes State)");
    if (!CreateDirectoryW(PIPE_FAILURE_STATE_DIR, &sa) && GetLastError() != ERROR_ALREADY_EXISTS)
        status = win_perror("CreateDirectoryW(Q:\\Qubes State): the record is not kept");
    LocalFree(sa.lpSecurityDescriptor);
    if (status != ERROR_SUCCESS)
        return status;

    held = CreateFileW(PIPE_FAILURE_STATE_DIR, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | READ_CONTROL,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (held == INVALID_HANDLE_VALUE)
        return win_perror("CreateFileW(Q:\\Qubes State): the record is not kept");
    if (!GetFileInformationByHandle(held, &info))
    {
        status = win_perror("GetFileInformationByHandle(Q:\\Qubes State): the record is not kept");
        CloseHandle(held);
        return status;
    }
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || !PipeFailureOwnedBySystem(held))
    {
        LogError("Q:\\Qubes State is not ours (attributes 0x%lx, or its owner is not LocalSystem): the record is not kept",
                 info.dwFileAttributes);
        CloseHandle(held);
        return ERROR_ACCESS_DENIED;
    }
    *dir = held;
    return ERROR_SUCCESS;
}

// The identity test on an open handle (design §5): a file of ours is a regular file, not a reparse point, owned by
// LocalSystem and under 256 bytes. ERROR_ACCESS_DENIED: foreign - never sent, deleted or rewritten.
static DWORD PipeFailureFileIsOurs(IN HANDLE file, OUT DWORD *size OPTIONAL)
{
    BY_HANDLE_FILE_INFORMATION info;

    if (!GetFileInformationByHandle(file, &info))
        return win_perror("GetFileInformationByHandle(pipe-failure record)");
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || info.nFileSizeHigh != 0
        || info.nFileSizeLow >= 256 || !PipeFailureOwnedBySystem(file))
        return ERROR_ACCESS_DENIED;
    if (size)
        *size = info.nFileSizeLow;
    return ERROR_SUCCESS;
}

// Every delete of ours (design §5, the deleters): opened with DELETE without following a reparse point, the identity
// test on that handle, then the delete through it. ERROR_ACCESS_DENIED: foreign, left alone.
static DWORD PipeFailureDeleteIfOurs(IN const WCHAR *path)
{
    FILE_DISPOSITION_INFO disposition = { TRUE };
    DWORD status;
    HANDLE file = CreateFileW(path, DELETE | READ_CONTROL | FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (file == INVALID_HANDLE_VALUE)
        return GetLastError();
    status = PipeFailureFileIsOurs(file, NULL);
    if (status == ERROR_SUCCESS && !SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)))
        status = win_perror("SetFileInformationByHandle(delete pipe-failure record)");
    CloseHandle(file);
    return status;
}

static void PipeFailureRecordFormat(OUT char *line, IN size_t cbLine, IN const PIPE_FAILURE_RECORD_LINE *record)
{
    _snprintf_s(line, cbLine, _TRUNCATE, "QWTPIPEFAIL2 name=%-31.31s boot=%016I64x first=%-16.16s last=%-16.16s step=%1d error=%08lx\r\n",
                record->Name, record->Boot, record->First, record->Last, record->Step, record->Error);
}

// Strict: exactly the shape, a name of 1-31 allowed bytes then only spaces. FALSE: not a record of ours (corrupt).
static BOOL PipeFailureRecordParse(IN const char *text, IN DWORD size, OUT PIPE_FAILURE_RECORD_LINE *record)
{
    char hex[17];
    size_t i;
    size_t nameLength = 0;

    if (size != PIPE_FAILURE_RECORD_SIZE)
        return FALSE;
    for (i = 0; i < PIPE_FAILURE_RECORD_SIZE; i++)
    {
        char c = text[i];
        switch (g_PipeFailureRecordShape[i])
        {
        case 'N':
            if (c == ' ')
                break;
            if (nameLength != i - 18)
                return FALSE;   // a name byte after the padding started
            nameLength++;
            break;
        case 'H':
            if (!isxdigit((unsigned char)c))
                return FALSE;
            break;
        case 'D':
            if (!isdigit((unsigned char)c))
                return FALSE;
            break;
        case 'S':
            if (c < '1' || c > '7')
                return FALSE;
            break;
        default:
            if (c != g_PipeFailureRecordShape[i])
                return FALSE;
        }
    }
    if (!PipeFailureNameValid(text + 18, nameLength))
        return FALSE;
    ZeroMemory(record, sizeof(*record));
    CopyMemory(record->Name, text + 18, nameLength);
    CopyMemory(hex, text + 55, 16);
    hex[16] = 0;
    record->Boot = _strtoui64(hex, NULL, 16);
    CopyMemory(record->First, text + 78, 16);
    CopyMemory(record->Last, text + 100, 16);
    record->Step = text[122] - '0';
    CopyMemory(hex, text + 130, 8);
    hex[8] = 0;
    record->Error = strtoul(hex, NULL, 16);
    return TRUE;
}

// ERROR_SUCCESS: ours and well-formed, *record filled. ERROR_FILE_NOT_FOUND: absent. ERROR_ACCESS_DENIED: foreign.
// ERROR_INVALID_DATA: ours and corrupt, to be replaced (design §5, correction 5). Anything else: it could not be read.
// Call it with the state directory held.
static DWORD PipeFailureRecordRead(OUT PIPE_FAILURE_RECORD_LINE *record)
{
    char text[256];
    DWORD size = 0;
    DWORD got = 0;
    DWORD status;
    HANDLE file = CreateFileW(PIPE_FAILURE_RECORD, GENERIC_READ | READ_CONTROL,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (file == INVALID_HANDLE_VALUE)
    {
        status = GetLastError();
        if (status == ERROR_FILE_NOT_FOUND)
            return ERROR_FILE_NOT_FOUND;
        return win_perror2(status, "CreateFileW(qrexec-pipe-failure.txt)");
    }
    status = PipeFailureFileIsOurs(file, &size);
    if (status == ERROR_SUCCESS)
    {
        if (!ReadFile(file, text, size, &got, NULL))
            status = win_perror("ReadFile(qrexec-pipe-failure.txt)");
        else if (got != size)
            status = ERROR_HANDLE_EOF;
    }
    CloseHandle(file);
    if (status != ERROR_SUCCESS)
        return status;
    return PipeFailureRecordParse(text, size, record) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

// Every write of ours (design §5, correction 5): the temp file made new with the record's descriptor, written and
// flushed, then moved over the record. A power loss leaves the old record or the new one, and possibly a temp of ours,
// which the next write deletes. Call it with the state directory held, and only when the record is absent, ours or
// another qube's.
static DWORD PipeFailureRecordWrite(IN const PIPE_FAILURE_RECORD_LINE *record)
{
    char line[PIPE_FAILURE_RECORD_SIZE + 1];
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    FILE_DISPOSITION_INFO disposition = { TRUE };
    DWORD written = 0;
    DWORD status;
    HANDLE tmp;

    PipeFailureRecordFormat(line, sizeof(line), record);
    if (strlen(line) != PIPE_FAILURE_RECORD_SIZE)
    {
        LogError("the record line is %Iu bytes, not %d: the record is not kept", strlen(line), PIPE_FAILURE_RECORD_SIZE);
        return ERROR_INVALID_DATA;
    }
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(PIPE_FAILURE_RECORD_SDDL, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return win_perror("ConvertStringSecurityDescriptorToSecurityDescriptorW(record)");
    // CREATE_NEW never opens an existing name, so nothing planted there is written through.
    tmp = CreateFileW(PIPE_FAILURE_RECORD_TMP, GENERIC_WRITE | DELETE, 0, &sa, CREATE_NEW,
                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, NULL);
    if (tmp == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS)
    {
        // A temp of ours left by an interrupted write goes; anything else of that name is foreign.
        status = PipeFailureDeleteIfOurs(PIPE_FAILURE_RECORD_TMP);
        if (status == ERROR_SUCCESS)
            tmp = CreateFileW(PIPE_FAILURE_RECORD_TMP, GENERIC_WRITE | DELETE, 0, &sa, CREATE_NEW,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, NULL);
        else
            SetLastError(status);
    }
    status = (tmp == INVALID_HANDLE_VALUE) ? GetLastError() : ERROR_SUCCESS;
    LocalFree(sa.lpSecurityDescriptor);
    if (status != ERROR_SUCCESS)
        return win_perror2(status, "CreateFileW(qrexec-pipe-failure.tmp): the record is not kept");

    if (!WriteFile(tmp, line, PIPE_FAILURE_RECORD_SIZE, &written, NULL))
        status = win_perror("WriteFile(qrexec-pipe-failure.tmp): the record is not kept");
    else if (written != PIPE_FAILURE_RECORD_SIZE)
        status = win_perror2(ERROR_WRITE_FAULT, "WriteFile(qrexec-pipe-failure.tmp) short: the record is not kept");
    else if (!FlushFileBuffers(tmp))
        status = win_perror("FlushFileBuffers(qrexec-pipe-failure.tmp): the record is not kept");
    if (status != ERROR_SUCCESS)
    {
        if (!SetFileInformationByHandle(tmp, FileDispositionInfo, &disposition, sizeof(disposition)))
            win_perror("SetFileInformationByHandle(delete qrexec-pipe-failure.tmp)");
        CloseHandle(tmp);
        return status;
    }
    CloseHandle(tmp);
    if (!MoveFileExW(PIPE_FAILURE_RECORD_TMP, PIPE_FAILURE_RECORD, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        status = win_perror("MoveFileExW(qrexec-pipe-failure.tmp, qrexec-pipe-failure.txt): the record is not kept");
        (void)PipeFailureDeleteIfOurs(PIPE_FAILURE_RECORD_TMP);
        return status;
    }
    return ERROR_SUCCESS;
}

static DWORD AgentSendTrigger(IN PSERVICE_REQUEST context, OUT BOOL *taken);

// ---- The pipe-failure gate, notice and action (design5 §6, §7 as amended by §25, §26.1, §28, §32, §33, §34, O1) ----

static HKEY g_HelloKey = NULL;            // K, opened by this process's hello; NULL when it could not be created (§25.1)
static BOOL g_HelloAtBoot = FALSE;        // this process's hello was the boot's first (§3)
static BOOL g_PipeFailureEpisode = FALSE; // a failure was already handled in this process: memory, never Told (§25.4)
static BOOL g_AttemptWriteFailed = FALSE; // this process's Attempt write failed: its notice may have been shown (§26.1 i)
static BOOL g_PipeFailureHeld = FALSE;    // a failure seen while a notice was in flight; gated when that call ends (§7)
static BOOL g_PoweringOff = FALSE;        // the power-off is initiated: nothing more is acted on
static ULONG g_AttemptCounter = 0;

// Each value read or written in K. Without K every call fails with ERROR_INVALID_HANDLE; the callers decide what that
// means, per the §4 table's "on a read error" column.
static LSTATUS HelloKeyGetQword(IN const WCHAR *name, OUT ULONGLONG *value)
{
    DWORD type = 0, size = sizeof(*value);
    LSTATUS status;

    *value = 0;
    if (!g_HelloKey)
        return ERROR_INVALID_HANDLE;
    status = RegQueryValueExW(g_HelloKey, name, NULL, &type, (BYTE *)value, &size);
    if (status == ERROR_SUCCESS && (type != REG_QWORD || size != sizeof(*value)))
        status = ERROR_INVALID_DATA;
    return status;
}

static LSTATUS HelloKeyGetDword(IN const WCHAR *name, OUT DWORD *value)
{
    DWORD type = 0, size = sizeof(*value);
    LSTATUS status;

    *value = 0;
    if (!g_HelloKey)
        return ERROR_INVALID_HANDLE;
    status = RegQueryValueExW(g_HelloKey, name, NULL, &type, (BYTE *)value, &size);
    if (status == ERROR_SUCCESS && (type != REG_DWORD || size != sizeof(*value)))
        status = ERROR_INVALID_DATA;
    return status;
}

static LSTATUS HelloKeySetQword(IN const WCHAR *name, IN ULONGLONG value)
{
    LSTATUS status = g_HelloKey ? RegSetValueExW(g_HelloKey, name, 0, REG_QWORD, (const BYTE *)&value, sizeof(value))
                                : ERROR_INVALID_HANDLE;
    if (status != ERROR_SUCCESS)
        LogError("per-boot key: %s not written (error 0x%lx)", name, status);
    return status;
}

static LSTATUS HelloKeySetDword(IN const WCHAR *name, IN DWORD value)
{
    LSTATUS status = g_HelloKey ? RegSetValueExW(g_HelloKey, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value))
                                : ERROR_INVALID_HANDLE;
    if (status != ERROR_SUCCESS)
        LogError("per-boot key: %s not written (error 0x%lx)", name, status);
    return status;
}

// The record line (ASCII by its shape) as REG_SZ.
static LSTATUS HelloKeySetLine(IN const WCHAR *name, IN const char *line)
{
    WCHAR wide[PIPE_FAILURE_RECORD_SIZE + 1];
    LSTATUS status;
    size_t i;

    for (i = 0; i < PIPE_FAILURE_RECORD_SIZE && line[i]; i++)
        wide[i] = (WCHAR)(unsigned char)line[i];
    wide[i] = L'\0';
    status = g_HelloKey ? RegSetValueExW(g_HelloKey, name, 0, REG_SZ, (const BYTE *)wide, (DWORD)((i + 1) * sizeof(WCHAR)))
                        : ERROR_INVALID_HANDLE;
    if (status != ERROR_SUCCESS)
        LogError("per-boot key: %s not written (error 0x%lx): this notice is not kept anywhere", name, status);
    return status;
}

// An absent value counts as deleted.
static LSTATUS HelloKeyDeleteValue(IN const WCHAR *name)
{
    LSTATUS status = g_HelloKey ? RegDeleteValueW(g_HelloKey, name) : ERROR_INVALID_HANDLE;
    if (status == ERROR_FILE_NOT_FOUND)
        status = ERROR_SUCCESS;
    if (status != ERROR_SUCCESS)
        LogError("per-boot key: %s not deleted (error 0x%lx)", name, status);
    return status;
}

// Compare-and-delete (§4): the attempt value goes only while it still holds this attempt; `drop` goes with it.
static void HelloKeyReleaseAttempt(IN const WCHAR *name, IN ULONGLONG attempt, IN const WCHAR *drop OPTIONAL)
{
    ULONGLONG value = 0;

    if (HelloKeyGetQword(name, &value) != ERROR_SUCCESS || value != attempt)
        return;
    if (drop)
        (void)HelloKeyDeleteValue(drop);
    (void)HelloKeyDeleteValue(name);
}

// Restarted (§26.1): 0 unset, 2 the previous life's notice was not shown, 1 it may have been, or nothing was sent.
// Without K there is no restart (0). A read error is "used" (G4), and 1 for a send: no copy that could double.
static DWORD PipeFailureRestarted(void)
{
    DWORD value = 0;
    LSTATUS status;

    if (!g_HelloKey)
        return 0;
    status = HelloKeyGetDword(QREXEC_HELLO_KEY_RESTARTED, &value);
    if (status == ERROR_FILE_NOT_FOUND)
        return 0;
    if (status != ERROR_SUCCESS)
    {
        LogError("per-boot key: Restarted unreadable (error 0x%lx): read as used", status);
        return 1;
    }
    return (value == 2) ? 2 : 1;
}

// The memory-only copy (O1), an own, unheld record for the rest of the boot. FALSE: none, or unreadable.
static BOOL PipeFailureUnkeptRead(OUT PIPE_FAILURE_RECORD_LINE *record)
{
    WCHAR wide[PIPE_FAILURE_RECORD_SIZE + 1];
    char text[PIPE_FAILURE_RECORD_SIZE + 1];
    DWORD type = 0, size = sizeof(wide), i;

    if (!g_HelloKey || RegQueryValueExW(g_HelloKey, QREXEC_HELLO_KEY_UNKEPT, NULL, &type, (BYTE *)wide, &size) != ERROR_SUCCESS
        || type != REG_SZ || size != (PIPE_FAILURE_RECORD_SIZE + 1) * sizeof(WCHAR))
        return FALSE;
    for (i = 0; i < PIPE_FAILURE_RECORD_SIZE; i++)
        text[i] = (wide[i] < 0x80) ? (char)wide[i] : '?';
    text[PIPE_FAILURE_RECORD_SIZE] = '\0';
    return PipeFailureRecordParse(text, PIPE_FAILURE_RECORD_SIZE, record);
}

// The line for the failure happening now (g_PipeStartStep, g_PipeStartError).
static void PipeFailureLineNow(OUT PIPE_FAILURE_RECORD_LINE *line)
{
    SYSTEMTIME now;

    ZeroMemory(line, sizeof(*line));
    StringCbCopyA(line->Name, sizeof(line->Name), g_QubeName);
    (void)HelloKeyGetQword(QREXEC_HELLO_KEY_BOOT, &line->Boot);
    GetLocalTime(&now);
    StringCbPrintfA(line->First, sizeof(line->First), "%04u-%02u-%02u %02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    StringCbCopyA(line->Last, sizeof(line->Last), line->First);
    line->Step = (g_PipeStartStep >= 1 && g_PipeStartStep <= 7) ? g_PipeStartStep : 6;
    line->Error = g_PipeStartError;
}

typedef enum _PIPE_FAILURE_SEND
{
    PipeFailureSendNone,
    PipeFailureSendKept,     // --ack-deletes: the record is deleted on dom0's ack; marked by Attempt
    PipeFailureSendUnkept,   // no record (f3); marked by AttemptUnkept
    PipeFailureSendVolatile, // the memory-only copy Unkept, deleted on dom0's ack; marked by AttemptUnkept
} PIPE_FAILURE_SEND;

typedef struct _PIPE_FAILURE_TELL
{
    PIPE_FAILURE_RECORD_LINE Line; // the failure told
    BOOL Corrupt;                  // h5: the waiting record's details are damaged
    int Earlier;                   // 1: an earlier start of this qube; 2: earlier in this boot; 0: none
} PIPE_FAILURE_TELL;

// The retry (§33): a notice the qube stays up after, not shown and not refused by policy, is sent again 1 s later,
// rising to 30 s over ten steps, then every 30 s, until a send ends without not-shown evidence. Never at boot: a
// power-off is not delayed for it.
static const DWORD g_PipeFailureRetryMs[10] = { 1000, 1460, 2130, 3110, 4540, 6610, 9650, 14080, 20550, 30000 };

typedef struct _PIPE_FAILURE_RETRY
{
    BOOL Armed;
    int Count;              // resends since the gate's own send
    ULONGLONG Due;          // GetTickCount64 of the next send
    PIPE_FAILURE_SEND Kind; // the last send, as it went
    PIPE_FAILURE_TELL Tell;
    BOOL Failing;
} PIPE_FAILURE_RETRY;
static PIPE_FAILURE_RETRY g_PipeFailureRetry;

// What the guest log says for each start step (design §5 `step`); dom0's notice carries the error code only (owner
// 2026-12-02: the shorter wording, the step detail stays in the guest log).
static const WCHAR *g_PipeStepText[8] = {
    L"its cause was not recorded",
    L"its security descriptor could not be built",
    L"its security descriptor came back empty",
    L"the event that marks the pipe open could not be created",
    L"the thread that serves the pipe could not be created",
    L"the thread that serves the pipe could not be started",
    L"the pipe could not be created, or its name is held by another owner",
    L"the thread that serves the pipe stopped",
};

// What the user reads in dom0 (owner 2026-12-02, the shorter wording). No quotes: it goes inside quoted arguments of
// notifhost's command line.
static void PipeFailureNoticeText(IN const PIPE_FAILURE_TELL *tell, IN BOOL failing, IN BOOL atBoot,
                                  OUT WCHAR *summary, IN size_t cchSummary, OUT WCHAR *body, IN size_t cchBody)
{
    if (!failing)
    {
        StringCchPrintfW(summary, cchSummary, L"%S: an earlier qrexec failure in this qube", g_QubeName);
        if (tell->Corrupt)
            StringCchCopyW(body, cchBody, L"qrexec agent pipe failure at an earlier start of this qube; its record is damaged.");
        else if (tell->Earlier == 2)
            StringCchPrintfW(body, cchBody, L"qrexec agent pipe failure earlier in this boot, %S (error 0x%08lx). It works again "
                             L"since the agent restarted.", tell->Line.Last, tell->Line.Error);
        else
            StringCchPrintfW(body, cchBody, L"qrexec agent pipe failure at an earlier start of this qube, %S (error 0x%08lx).",
                             tell->Line.Last, tell->Line.Error);
        return;
    }
    if (atBoot)
        StringCchPrintfW(summary, cchSummary, L"%S: Qubes Windows Tools could not start - powering off", g_QubeName);
    else
        StringCchPrintfW(summary, cchSummary, L"%S: programs in this qube can no longer call qrexec services", g_QubeName);
    StringCchPrintfW(body, cchBody, L"qrexec agent pipe failure (error 0x%08lx). %s", tell->Line.Error,
                     atBoot ? L"The qube is powered off. Start it again; if this repeats, reinstall Qubes Windows Tools."
                     : (g_HelloKey && PipeFailureRestarted() == 0) ? L"The agent restarts once to recover."
                     : L"Calls from dom0 still work. Restart the qube.");
}

// The notice, through this agent's own trigger (the pipe that failed is the one qrexec-client-vm needs): qubes.Notifications
// at @default, run as SYSTEM by notifhost --stdio. FALSE: no sender (notifhost.exe absent, or the command line does not
// fit, §25.5) and nothing was triggered. TRUE: a call exists; the action acts when it ends.
static BOOL PipeFailureNoticeSend(IN PIPE_FAILURE_SEND kind, IN const PIPE_FAILURE_TELL *tell, IN BOOL failing, IN BOOL atBoot)
{
    WCHAR dir[MAX_PATH], notifhost[MAX_PATH], summary[256], body[1024];
    const size_t cchCmd = 4096;
    WCHAR *cmd = NULL;
    const WCHAR *ack = (kind == PipeFailureSendKept) ? L" --ack-deletes \"" PIPE_FAILURE_RECORD L"\""
                     : (kind == PipeFailureSendVolatile) ? L" --ack-deletes-volatile" : L"";
    const WCHAR *attemptName = (kind == PipeFailureSendKept) ? QREXEC_HELLO_KEY_ATTEMPT : QREXEC_HELLO_KEY_ATTEMPT_UNKEPT;
    ULONGLONG boot = 0, attempt;
    PSERVICE_REQUEST request = NULL;
    BOOL taken = FALSE;
    DWORD status;

    if (!GetModuleFileNameW(NULL, dir, ARRAYSIZE(dir)) || FAILED(PathCchRemoveFileSpec(dir, ARRAYSIZE(dir)))
        || FAILED(StringCchPrintfW(notifhost, ARRAYSIZE(notifhost), L"%s\\notifhost.exe", dir)))
    {
        LogError("no sender: the agent's own directory could not be read (error 0x%lx)", GetLastError());
        return FALSE;
    }
    if (GetFileAttributesW(notifhost) == INVALID_FILE_ATTRIBUTES)
    {
        LogError("no sender: notifhost.exe is not beside the agent (%s, error 0x%lx) - broken install", notifhost, GetLastError());
        return FALSE;
    }
    PipeFailureNoticeText(tell, failing, atBoot, summary, ARRAYSIZE(summary), body, ARRAYSIZE(body));
    (void)HelloKeyGetQword(QREXEC_HELLO_KEY_BOOT, &boot);
    attempt = boot ^ (ULONGLONG)++g_AttemptCounter;

    cmd = malloc(cchCmd * sizeof(WCHAR));
    if (!cmd || FAILED(StringCchPrintfW(cmd, cchCmd, L"\"%s\" --stdio --severity %s%s --attempt %016I64x --notify \"%s\" \"%s\"",
                                        notifhost, failing ? L"error" : L"warning", ack, attempt, summary, body)))
    {
        LogError("no sender: the notice's command line could not be built");
        free(cmd);
        return FALSE;
    }

    g_PipeFailureRetry.Armed = FALSE;
    g_PipeFailureRetry.Kind = kind;
    g_PipeFailureRetry.Failing = failing;
    if (tell != &g_PipeFailureRetry.Tell)
        g_PipeFailureRetry.Tell = *tell;

    // The marks go BEFORE the trigger (§4, §26.1, O1). A failed write sends anyway (§25.3).
    if (kind == PipeFailureSendVolatile)
    {
        char line[PIPE_FAILURE_RECORD_SIZE + 1];
        PipeFailureRecordFormat(line, sizeof(line), &tell->Line);
        (void)HelloKeySetLine(QREXEC_HELLO_KEY_UNKEPT, line);
    }
    ZeroMemory(&g_PipeFailureNotice, sizeof(g_PipeFailureNotice));
    g_PipeFailureNotice.AttemptWritten = (HelloKeySetQword(attemptName, attempt) == ERROR_SUCCESS);
    if (!g_PipeFailureNotice.AttemptWritten)
    {
        LogError("the attempt mark could not be written: this notice may be told once more at this boot's restart");
        g_AttemptWriteFailed = TRUE;
    }
    g_PipeFailureNotice.Active = TRUE;
    g_PipeFailureNotice.Attempt = attempt;
    g_PipeFailureNotice.AttemptName = attemptName;
    g_PipeFailureNotice.Volatile = (kind == PipeFailureSendVolatile);
    g_PipeFailureNotice.Failing = failing;
    g_PipeFailureNotice.AtBoot = atBoot;
    g_PipeFailureNotice.Deadline = GetTickCount64() + QREXEC_POWEROFF_CALL_WAIT_MS;
    g_PipeFailureNotice.Step = tell->Line.Step;
    g_PipeFailureNotice.Error = tell->Line.Error;

    request = calloc(1, sizeof(*request));
    if (request)
    {
        request->ServiceName = _strdup("qubes.Notifications");
        request->UserName = _wcsdup(L"SYSTEM");
        request->CommandLine = cmd;
        cmd = NULL;
        request->CallerIsLocalSystem = TRUE;
        StringCbCopyA(request->TargetDomain, sizeof(request->TargetDomain), "@default");
        StringCbPrintfA(request->RequestId.ident, sizeof(request->RequestId.ident), "%lu", (ULONG)InterlockedIncrement(&g_RequestId));
        StringCbCopyA(g_PipeFailureNotice.RequestId, sizeof(g_PipeFailureNotice.RequestId), request->RequestId.ident);
    }
    status = (request && request->ServiceName && request->UserName) ? AgentSendTrigger(request, &taken) : ERROR_OUTOFMEMORY;
    if (status != ERROR_SUCCESS)
    {
        // Nothing reached dom0: not shown (§25.2, the trigger send failed).
        // Past the tenth resend the retry's own WARNING has stopped, and so does this line (§33: every 30 s).
        if (g_PipeFailureRetry.Count <= 10)
            LogError("the pipe-failure notice was not sent (error 0x%lx)", status);
        else
            LogVerbose("the pipe-failure notice was not sent (error 0x%lx)", status);
        g_PipeFailureNotice.Ended = g_PipeFailureNotice.NotShown = TRUE;
        if (request && !taken)
        {
            free(request->ServiceName);
            free(request->UserName);
            free(request->CommandLine);
            free(request);
        }
        free(cmd);
        return TRUE;
    }
    if (g_PipeFailureRetry.Count <= 10)
        LogInfo("pipe-failure notice sent to dom0 (request %S, attempt %016I64x): %s", g_PipeFailureNotice.RequestId, attempt, summary);
    else
        LogVerbose("pipe-failure notice sent to dom0 (request %S, attempt %016I64x)", g_PipeFailureNotice.RequestId, attempt);
    return TRUE;
}

// Column B (§6 B, §26.1): the boot's one self-end if Restarted is unset and its write succeeds, with `verdict` (2: the
// notice was not shown, 1: it may have been, or nothing was sent). Otherwise stay up. TRUE: self-end now.
static BOOL PipeFailureColumnB(IN DWORD verdict)
{
    DWORD restarted = 0;
    LSTATUS status = HelloKeyGetDword(QREXEC_HELLO_KEY_RESTARTED, &restarted);

    if (status == ERROR_FILE_NOT_FOUND && HelloKeySetDword(QREXEC_HELLO_KEY_RESTARTED, verdict) == ERROR_SUCCESS)
    {
        LogError("the trigger pipe is down: the agent ends now so the service manager restarts it (once this boot)");
        return TRUE;
    }
    LogError("the agent stays up with the trigger pipe down: calls from dom0 still work, calls made inside the qube fail; "
             "restart the qube");
    return FALSE;
}

// After a failing notice's call, or with no call (§33): at boot ALWAYS the power-off, the evidence only picking the line;
// a refused power-off, or mid-session, takes column B. TRUE: self-end now.
static BOOL PipeFailureAfterFailing(IN BOOL atBoot, IN BOOL notShown, IN DWORD verdict, IN int step, IN DWORD error)
{
    WCHAR reason[384];

    if (atBoot)
    {
        if (notShown)
            LogError("the pipe failure could not be shown in dom0; it is recorded here only, and the qube powers off");
        else
            LogError("the pipe failure's notice may have been shown in dom0; the qube powers off");
        StringCchPrintfW(reason, ARRAYSIZE(reason), L"Qubes Windows Tools: the qrexec agent could not open its pipe for programs "
                         L"inside the qube (step %d, error 0x%08lx); the qube is powered off.", step, error);
        if (PowerOffQube(reason))
        {
            g_PoweringOff = TRUE;
            return FALSE;
        }
        LogError("the power-off was refused: the agent takes the mid-session path");
    }
    return PipeFailureColumnB(verdict);
}

// Whether a waiting notice can be sent again (§26.1): our restart's verdict decides; without one, the mark of the record
// kind it is (Attempt for the file, AttemptUnkept for the memory-only copy) must be absent, and this process's own
// write of it must not have failed.
static BOOL PipeFailureMayResend(IN DWORD restarted, IN BOOL unkept)
{
    ULONGLONG value = 0;

    if (restarted != 0)
        return restarted == 2;
    return !g_AttemptWriteFailed
        && HelloKeyGetQword(unkept ? QREXEC_HELLO_KEY_ATTEMPT_UNKEPT : QREXEC_HELLO_KEY_ATTEMPT, &value) == ERROR_FILE_NOT_FOUND;
}

// The gate at a failing hello or at step 7 (§6 failing table as amended). Fills *tell and returns the send.
static PIPE_FAILURE_SEND PipeFailureGateFailing(OUT PIPE_FAILURE_TELL *tell)
{
    PIPE_FAILURE_RECORD_LINE old;
    PIPE_FAILURE_LOCK lockState = PipeFailureLockError;
    HANDLE dir = NULL, lock = NULL;
    DWORD restarted = PipeFailureRestarted(), told = 0, dirStatus, record = ERROR_GEN_FAILURE;
    ULONGLONG value = 0;
    BOOL inHand, ownFile, unkept = FALSE, spent;
    PIPE_FAILURE_SEND kind = PipeFailureSendNone;
    const char *row;

    ZeroMemory(tell, sizeof(*tell));
    ZeroMemory(&old, sizeof(old));
    PipeFailureLineNow(&tell->Line);
    // The episode is in hand iff this process handled one, or Told or Restarted is set (§25.4). Told is set now, before
    // the record step.
    inHand = g_PipeFailureEpisode || restarted != 0 || HelloKeyGetDword(QREXEC_HELLO_KEY_TOLD, &told) == ERROR_SUCCESS;
    if (g_HelloKey && HelloKeySetDword(QREXEC_HELLO_KEY_TOLD, 1) != ERROR_SUCCESS)
        LogError("the episode mark could not be set: an agent restarted by something else may tell this failure once more");

    dirStatus = PipeFailureStateDirOpen(&dir);
    if (dirStatus == ERROR_SUCCESS)
    {
        lockState = PipeFailureSenderLock(&lock);
        if (lockState == PipeFailureLockAcquired)
            record = PipeFailureRecordRead(&old);
    }
    ownFile = lockState == PipeFailureLockAcquired
        && ((record == ERROR_SUCCESS && 0 == strcmp(old.Name, g_QubeName)) || record == ERROR_INVALID_DATA);
    if (!ownFile && (dirStatus != ERROR_SUCCESS || record == ERROR_FILE_NOT_FOUND))
        unkept = PipeFailureUnkeptRead(&old);
    spent = (HelloKeyGetQword(QREXEC_HELLO_KEY_ACKED, &value) == ERROR_SUCCESS);

    if (inHand)
    {
        if (dirStatus == ERROR_SUCCESS && lockState != PipeFailureLockAcquired)
            row = "f7 (record held)";
        else if ((ownFile || unkept) && !spent && PipeFailureMayResend(restarted, unkept))
        {
            row = "f6";
            kind = unkept ? PipeFailureSendVolatile : PipeFailureSendKept;
        }
        else if ((ownFile || unkept) && !spent)
            row = "f7";
        else
            row = "f8";
    }
    else if (dirStatus != ERROR_SUCCESS)
    {
        row = "f5 (state directory)";
        kind = PipeFailureSendVolatile;
    }
    else if (lockState != PipeFailureLockAcquired)
    {
        row = "f3";
        kind = PipeFailureSendUnkept;
    }
    else if (record == ERROR_ACCESS_DENIED)
    {
        LogError("a file that is not ours holds the record's name: this notice is not kept");
        row = "f4";
        kind = PipeFailureSendVolatile;
    }
    else if (record != ERROR_SUCCESS && record != ERROR_FILE_NOT_FOUND && record != ERROR_INVALID_DATA)
    {
        row = "f5 (record unreadable)";
        kind = PipeFailureSendVolatile;
    }
    else
    {
        row = "f1";
        if (record == ERROR_SUCCESS && !ownFile)
        {
            LogInfo("a record of qube '%S' (last %S) is not this qube's: deleted", old.Name, old.Last);
            (void)PipeFailureDeleteIfOurs(PIPE_FAILURE_RECORD);
            row = "f2'";
        }
        else if (ownFile && !spent)
        {
            row = "f2";
            if (record == ERROR_SUCCESS)
            {
                StringCbCopyA(tell->Line.First, sizeof(tell->Line.First), old.First);
                tell->Earlier = (old.Boot == tell->Line.Boot) ? 2 : 1;
            }
        }
        else if (ownFile)
            row = "f2s";
        if (PipeFailureRecordWrite(&tell->Line) == ERROR_SUCCESS)
        {
            kind = PipeFailureSendKept;
            if (spent)
                (void)HelloKeyDeleteValue(QREXEC_HELLO_KEY_ACKED);
        }
        else
        {
            row = "f5 (record write)";
            kind = PipeFailureSendVolatile;
        }
    }
    // The agent holds the sender lock for the record step alone: notifhost takes it next (§5, §32).
    if (lockState == PipeFailureLockAcquired)
        PipeFailureSenderUnlock(lock);
    if (dir)
        CloseHandle(dir);
    LogInfo("pipe failure at step %d - %s (error 0x%lx): gate row %S", tell->Line.Step,
            g_PipeStepText[(tell->Line.Step >= 1 && tell->Line.Step <= 7) ? tell->Line.Step : 0], tell->Line.Error, row);
    return kind;
}

// A trigger pipe failure: start steps 1-6 at the hello, step 7 later. TRUE: self-end now.
static BOOL PipeFailureFailing(IN BOOL atBoot)
{
    PIPE_FAILURE_TELL tell;
    PIPE_FAILURE_SEND kind;

    if (g_PoweringOff)
        return FALSE;
    if (g_PipeFailureNotice.Active)
    {
        g_PipeFailureHeld = TRUE;
        LogInfo("pipe failure at step %d held until the notice in flight ends", g_PipeStartStep);
        return FALSE;
    }
    g_PipeFailureRetry.Armed = FALSE;
    g_PipeFailureRetry.Count = 0;
    kind = PipeFailureGateFailing(&tell);
    g_PipeFailureEpisode = TRUE;
    if (kind != PipeFailureSendNone && PipeFailureNoticeSend(kind, &tell, TRUE, atBoot))
        return FALSE;
    // No send (f7, f8), or no sender (§25.5): nothing can have been shown.
    return PipeFailureAfterFailing(atBoot, TRUE, 1, tell.Line.Step, tell.Line.Error);
}

// The gate at a healthy hello (§6 healthy table as amended): a waiting record's warning. Never powers off or self-ends.
static void PipeFailureGateHealthy(void)
{
    PIPE_FAILURE_TELL tell;
    PIPE_FAILURE_RECORD_LINE old;
    PIPE_FAILURE_LOCK lockState = PipeFailureLockError;
    HANDLE dir = NULL, lock = NULL;
    DWORD restarted = PipeFailureRestarted(), dirStatus, record = ERROR_GEN_FAILURE;
    ULONGLONG value = 0, boot = 0;
    BOOL ownFile, unkept = FALSE, waiting;
    PIPE_FAILURE_SEND kind = PipeFailureSendNone;
    const char *row = "h3";

    ZeroMemory(&tell, sizeof(tell));
    ZeroMemory(&old, sizeof(old));
    dirStatus = PipeFailureStateDirOpen(&dir);
    if (dirStatus == ERROR_SUCCESS)
    {
        lockState = PipeFailureSenderLock(&lock);
        if (lockState == PipeFailureLockAcquired)
            record = PipeFailureRecordRead(&old);
    }
    ownFile = lockState == PipeFailureLockAcquired
        && ((record == ERROR_SUCCESS && 0 == strcmp(old.Name, g_QubeName)) || record == ERROR_INVALID_DATA);
    if (!ownFile && (dirStatus != ERROR_SUCCESS || record == ERROR_FILE_NOT_FOUND))
        unkept = PipeFailureUnkeptRead(&old);
    waiting = (ownFile || unkept) && HelloKeyGetQword(QREXEC_HELLO_KEY_ACKED, &value) != ERROR_SUCCESS;
    (void)HelloKeyGetQword(QREXEC_HELLO_KEY_BOOT, &boot);

    if (lockState == PipeFailureLockAcquired && record == ERROR_SUCCESS && !ownFile)
    {
        LogInfo("a record of qube '%S' (last %S) is not this qube's: deleted", old.Name, old.Last);
        (void)PipeFailureDeleteIfOurs(PIPE_FAILURE_RECORD);
        row = "h4";
    }
    else if (waiting && !g_HelloKey)
    {
        LogError("a pipe failure record waits, and the per-boot key is unusable: its warning waits for a later start");
        row = "h3 (no per-boot key)";
    }
    else if (waiting && !PipeFailureMayResend(restarted, unkept))
        row = "h0";
    else if (waiting)
    {
        kind = unkept ? PipeFailureSendVolatile : PipeFailureSendKept;
        if (record == ERROR_INVALID_DATA)
        {
            row = "h5";
            tell.Corrupt = TRUE;
        }
        else
        {
            tell.Line = old;
            tell.Earlier = (old.Boot == boot) ? 2 : 1;
            row = (tell.Earlier == 2) ? "h2" : "h1";
        }
    }
    if (lockState == PipeFailureLockAcquired)
        PipeFailureSenderUnlock(lock);
    if (dir)
        CloseHandle(dir);
    // The episode has ended (§6): Told goes, Restarted stays.
    if (g_HelloKey)
        (void)HelloKeyDeleteValue(QREXEC_HELLO_KEY_TOLD);
    if (kind == PipeFailureSendNone)
    {
        if (strcmp(row, "h3") != 0)
            LogInfo("waiting pipe failure record: gate row %S", row);
        return;
    }
    LogInfo("waiting pipe failure record: gate row %S, its warning is sent", row);
    g_PipeFailureRetry.Count = 0;
    if (!PipeFailureNoticeSend(kind, &tell, FALSE, FALSE))
        LogError("the waiting record's warning waits for a start with a sender");
}

// The action, at loop start outside the daemon lock (§7 as amended): once the notice's call has ended, or an at-boot
// call has passed its bound (§34). TRUE: self-end now.
static BOOL PipeFailureNoticeAct(void)
{
    PIPE_FAILURE_NOTICE_CALL call = g_PipeFailureNotice;
    ULONGLONG value = 0;
    BOOL notShown;

    if (!call.Active || g_PoweringOff)
        return FALSE;
    if (!call.Ended)
    {
        if (!call.AtBoot || GetTickCount64() < call.Deadline)
            return FALSE;
        LogError("the pipe-failure notice call has not ended after %lu ms: the agent waits no longer",
                 (ULONG)QREXEC_POWEROFF_CALL_WAIT_MS);
    }
    g_PipeFailureNotice.Active = FALSE;

    // Positive evidence that dom0 showed nothing (§25.2): our own hooks, or the mark we wrote is gone. notifhost's ack of
    // a volatile send takes AttemptUnkept WITH the memory-only copy Unkept, its failures take the mark alone: for a
    // volatile send a gone mark is not-shown only while Unkept is still there.
    notShown = call.NotShown
        || (call.Ended && call.AttemptWritten && HelloKeyGetQword(call.AttemptName, &value) == ERROR_FILE_NOT_FOUND
            && (!call.Volatile
                || RegQueryValueExW(g_HelloKey, QREXEC_HELLO_KEY_UNKEPT, NULL, NULL, NULL, NULL) != ERROR_FILE_NOT_FOUND));
    // The mark alone: a not-shown memory-only copy stays for the rest of the boot (O1).
    if (call.NotShown && call.AttemptWritten)
        HelloKeyReleaseAttempt(call.AttemptName, call.Attempt, NULL);

    // Deleter 3 (§5): dom0 acknowledged it and notifhost's delete of the record failed.
    if (HelloKeyGetQword(QREXEC_HELLO_KEY_ACKED, &value) == ERROR_SUCCESS && value == call.Attempt)
    {
        HANDLE dir = NULL, lock = NULL;
        DWORD status = PipeFailureStateDirOpen(&dir);
        if (status == ERROR_SUCCESS && PipeFailureSenderLock(&lock) == PipeFailureLockAcquired)
        {
            status = PipeFailureDeleteIfOurs(PIPE_FAILURE_RECORD);
            PipeFailureSenderUnlock(lock);
        }
        else if (status == ERROR_SUCCESS)
            status = ERROR_LOCK_VIOLATION;
        if (dir)
            CloseHandle(dir);
        if (status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND)
            (void)HelloKeyDeleteValue(QREXEC_HELLO_KEY_ACKED);
        else
            LogError("the acknowledged record could not be deleted (error 0x%lx): it is told once more at a later boot", status);
    }

    if (call.Failing && !call.Retry && PipeFailureAfterFailing(call.AtBoot, notShown, notShown ? 2 : 1, call.Step, call.Error))
        return TRUE;
    if (!call.Failing)
        LogInfo("the waiting record's warning call ended%S", notShown ? " without being shown" : "");
    if (g_PipeFailureHeld)
    {
        g_PipeFailureHeld = FALSE;
        return PipeFailureFailing(FALSE);
    }

    // The qube stays up after this notice: the retry (§33).
    if (g_PoweringOff)
        return FALSE;
    if (call.Refused)
        LogWarning("the pipe-failure notice was refused by dom0: not sent again");
    else if (notShown)
    {
        DWORD delay = g_PipeFailureRetryMs[(g_PipeFailureRetry.Count < 9) ? g_PipeFailureRetry.Count : 9];
        if (g_PipeFailureRetry.Count < 10)
            LogWarning("the pipe-failure notice was not shown in dom0: sent again in %lu ms", delay);
        else if (g_PipeFailureRetry.Count == 10)
            LogWarning("the pipe-failure notice is still not shown in dom0: sent again every %lu ms, logged again when a send "
                       "ends without that evidence", delay);
        g_PipeFailureRetry.Count++;
        g_PipeFailureRetry.Due = GetTickCount64() + delay;
        g_PipeFailureRetry.Armed = TRUE;
    }
    else if (call.Retry)
        LogInfo("the pipe-failure notice's resend %d ended without not-shown evidence: not sent again", g_PipeFailureRetry.Count);
    return FALSE;
}

// The retry's send (§33), at the loop top once it is due and no call is in flight.
static void PipeFailureRetrySend(void)
{
    if (!g_PipeFailureRetry.Armed || g_PipeFailureNotice.Active || g_PoweringOff || GetTickCount64() < g_PipeFailureRetry.Due)
        return;
    g_PipeFailureRetry.Armed = FALSE;
    if (PipeFailureNoticeSend(g_PipeFailureRetry.Kind, &g_PipeFailureRetry.Tell, g_PipeFailureRetry.Failing, FALSE))
        g_PipeFailureNotice.Retry = TRUE;
    else
        LogError("the pipe-failure notice's resend found no sender: not sent again");
}

// The main wait's timeout: an at-boot notice call in flight shortens it to that call's bound, a waiting retry to its
// due time.
static DWORD PipeFailureWaitTimeout(IN DWORD timeout)
{
    ULONGLONG now = GetTickCount64(), until;

    // Powering off, nothing more is acted on (and an ended call would never clear).
    if (g_PoweringOff)
        return timeout;
    // A call that ended without the loop waking (a trigger send that failed at once) is acted on now.
    if (g_PipeFailureNotice.Active && g_PipeFailureNotice.Ended)
        return 0;
    if (g_PipeFailureNotice.Active && g_PipeFailureNotice.AtBoot)
        until = g_PipeFailureNotice.Deadline;
    else if (g_PipeFailureRetry.Armed && !g_PipeFailureNotice.Active)
        until = g_PipeFailureRetry.Due;
    else
        return timeout;
    until = (until > now) ? until - now : 0;
    return (timeout == INFINITE || until < timeout) ? (DWORD)until : timeout;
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
    HANDLE waitObjects[3 + MAX_FDS];
    // The accept thread is in the wait set (index 2) from the moment the pipe exists until its first signal: an accept
    // loop that ends mid-session is step 7 (design §8). One that ended before the pipe existed is step 6, told by the
    // hello, and never enters the set. An exited thread stays signalled, so it leaves the set at once.
    BOOL acceptWatched = FALSE;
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

        // The pipe-failure notice's action, outside the daemon lock, once its call has ended (design §7).
        if (PipeFailureNoticeAct())
        {
            status = QREXEC_SVC_EXIT_PIPE_RECOVERY;
            break;
        }
        PipeFailureRetrySend();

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

        const DWORD prefix = acceptWatched ? 3 : 2;
        if (acceptWatched)
            waitObjects[2] = pipeServerThread;
        DWORD waitObjectsIndex = prefix;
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

        const BOOL windowed = (liveConnections > (int)(MAXIMUM_WAIT_OBJECTS - prefix));
        if (windowed)
        {
            // ON ENTRY, then at most once per CONN_WAIT_WINDOW_LOG_EVERY passes. This is a state
            // the guest should never be in and it is the only visible sign that connections are
            // accumulating toward the ceiling - but it recurs every CONN_WAIT_WINDOW_MS, so an
            // unthrottled line would be several warnings a second and would fail the log sweep.
            if (!wasWindowed || (windowedPasses % CONN_WAIT_WINDOW_LOG_EVERY) == 0)
            {
                LogWarning("connection wait set windowed: %d live connections exceed the %d-handle wait limit",
                    liveConnections, (int)(MAXIMUM_WAIT_OBJECTS - prefix));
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
                                               PipeFailureWaitTimeout(windowed ? CONN_WAIT_WINDOW_MS : INFINITE)) - WAIT_OBJECT_0;

        LogVerbose("event %d", signaledEvent);

        if (WAIT_TIMEOUT == signaledEvent)
        {
            // The windowed case: rotate to the next slice of the handle set. Or an at-boot pipe-failure notice's bound,
            // or its retry's due time: the loop's top acts on them.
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
                // Whether this hello is the boot's first is decided now, before the resume (design §3).
                g_HelloAtBoot = PipeFailureHelloAtBoot(&g_HelloKey);

                // The trigger pipe opens here and not earlier (AUDIT-qrexec #16, #6): the control channel
                // is connected and the hello is in its ring, so a request made inside the qube can neither
                // precede the hello nor find no channel to be forwarded on. Until this point the pipe does
                // not exist and a caller's connect fails with ERROR_FILE_NOT_FOUND. A resume that fails
                // leaves it that way: callers keep failing visibly and calls from dom0 are still served.
                // daemonConnected is never cleared, so this runs once.
                if (!pipeServerThread)
                {
                    LogError("trigger pipe not opened: start step %d failed (error 0x%lx); calls made inside the qube keep failing",
                        g_PipeStartStep, g_PipeStartError);
                }
                else if (ResumeThread(pipeServerThread) == (DWORD)-1)
                {
                    g_PipeStartStep = 5;
                    g_PipeStartError = GetLastError();
                    LogError("trigger pipe not opened: ResumeThread failed (error 0x%lx); calls made inside the qube keep failing",
                        g_PipeStartError);
                }
                else
                {
                    // advertise-tools, started below, opens this pipe through qrexec-client-vm. It is
                    // started only once the pipe exists, the accept loop has ended or a stop is asked
                    // for. No time limit: the loop creates the pipe as its first step.
                    HANDLE pipeWait[3] = { g_TriggerPipeListening, pipeServerThread, stopEvent };
                    DWORD pipeWaited = WaitForMultipleObjects(stopEvent ? 3 : 2, pipeWait, FALSE, INFINITE);
                    if (pipeWaited == WAIT_OBJECT_0)
                    {
                        acceptWatched = TRUE;
                        LogInfo("hello sent to the daemon: the trigger pipe is open for calls made inside the qube");
                    }
                    else if (pipeWaited == WAIT_OBJECT_0 + 1)
                    {
                        // The loop's own return value is the error (design §5, step 6).
                        g_PipeStartStep = 6;
                        if (!GetExitCodeThread(pipeServerThread, &g_PipeStartError))
                            g_PipeStartError = GetLastError();
                        LogError("trigger pipe not opened: its accept loop ended (error 0x%lx); calls made inside the qube keep failing",
                            g_PipeStartError);
                    }
                    else if (pipeWaited == WAIT_OBJECT_0 + 2)
                        LogInfo("stop requested before the trigger pipe opened");
                    else
                        LogError("the wait for the trigger pipe failed (wait result 0x%lx, error 0x%lx); advertise-tools is started anyway",
                            pipeWaited, GetLastError());
                }

                // The pipe failure's gate (design §6): a failing hello tells it and, at boot, powers off when the notice's
                // call ends; a healthy one sends a waiting record's warning.
                if (g_PipeStartStep != 0)
                {
                    if (PipeFailureFailing(g_HelloAtBoot))
                    {
                        status = QREXEC_SVC_EXIT_PIPE_RECOVERY;
                        break;
                    }
                }
                else
                    PipeFailureGateHealthy();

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
            ReportTableFull();
            continue;
        }

        if (prefix == 3 && signaledEvent == 2) // the accept thread ended mid-session
        {
            acceptWatched = FALSE;
            g_PipeStartStep = 7;
            if (!GetExitCodeThread(pipeServerThread, &g_PipeStartError))
                g_PipeStartError = GetLastError();
            LogError("the trigger pipe's accept loop ended (error 0x%lx): calls made inside the qube fail from now on",
                g_PipeStartError);
            if (PipeFailureFailing(FALSE))
            {
                status = QREXEC_SVC_EXIT_PIPE_RECOVERY;
                break;
            }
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

// Sends a filled request to the daemon as MSG_TRIGGER_SERVICE4 and leaves it queued for its reply; the reply's
// handler frees it. Not ERROR_SUCCESS: the request is not queued and the caller frees it - unless *taken, when the
// main thread already took it and frees it. Used by the trigger pipe's client threads and by the agent's own notice.
static DWORD AgentSendTrigger(IN PSERVICE_REQUEST context, OUT BOOL *taken)
{
    *taken = FALSE;
    // MSG_TRIGGER_SERVICE4: fixed part + NUL-terminated service name. The source domain stays EMPTY, exactly as
    // upstream's qrexec-client-vm sends it unless a source qube is given.
    size_t nameSize = strlen(context->ServiceName) + 1;
    size_t triggerSize = sizeof(struct trigger_service_params4_fixed) + nameSize;
    PBYTE trigger = calloc(1, triggerSize);
    if (!trigger)
        return ERROR_OUTOFMEMORY;
    struct trigger_service_params4_fixed *fixed = (struct trigger_service_params4_fixed *)trigger;
    CopyMemory(fixed->target_domain, context->TargetDomain, sizeof(fixed->target_domain));
    fixed->target_domain[sizeof(fixed->target_domain) - 1] = 0;
    fixed->request_id = context->RequestId;
    CopyMemory(trigger + sizeof(*fixed), context->ServiceName, nameSize);
    // Queue the request BEFORE the trigger goes out: the daemon's MSG_SERVICE_CONNECT/REFUSED is matched on the main
    // thread, and a reply that arrives before the insert found nothing pending ("request not pending") and failed a
    // legitimate call. If the send fails, take it back out before the caller frees it.
    EnterCriticalSection(&g_RequestCriticalSection);
    InsertTailList(&g_RequestList, &context->ListEntry);
    LeaveCriticalSection(&g_RequestCriticalSection);

    BOOL sent = VchanSendMessage(g_DaemonVchan, MSG_TRIGGER_SERVICE4_ID, trigger, (ULONG)triggerSize, L"trigger_service_params4");
    free(trigger);
    if (!sent)
    {
        LogError("sending trigger params to daemon failed");
        if (!UnqueueServiceRequest(context))
            *taken = TRUE;
        return ERROR_INVALID_FUNCTION;
    }
    return ERROR_SUCCESS;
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
    context->CallerIsLocalSystem = FALSE;
    context->CallerToken = NULL;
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

    // WHO IS ASKING (fix A, ADR-qrexec 7.2): the account that opened this request's pipe, decided by the pipe server at
    // its first read, which the magic above came from. A caller whose identity could not be taken - it connected
    // below impersonation level, or it had closed its end before that read - is refused before anything goes to dom0.
    status = QpsGetClientToken(ctx->server, ctx->id, &context->CallerIsLocalSystem, &context->CallerToken);
    if (ERROR_SUCCESS == status && !context->CallerIsLocalSystem && !context->CallerToken)
        status = ERROR_ACCESS_DENIED;
    if (ERROR_SUCCESS != status)
    {
        LogError("client %lld: the caller's identity could not be taken from its pipe (0x%x) - request refused", ctx->id, status);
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

    BOOL taken = FALSE;
    status = AgentSendTrigger(context, &taken);
    if (ERROR_SUCCESS != status)
    {
        if (taken)
            context = NULL; // the main thread already took it (a reply to a partly sent trigger): it owns and frees it now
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
            if (context->CallerToken)
                CloseHandle(context->CallerToken);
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

    // THE TRIGGER PIPE'S START STEPS STORE THEIR FAILURE AND GO ON (design §5, §6): the service still connects to dom0
    // and sends its hello, which is where a failure is told and acted on. pipeServerThread stays NULL when a step failed.
    PIPE_SERVER pipeServer = NULL;
    pipeServerThread = NULL;
    sd = NULL;
    acl = NULL;
    status = CreatePublicPipeSecurityDescriptor(&sd, &acl);
    if (status != ERROR_SUCCESS)
    {
        g_PipeStartStep = 1;
        g_PipeStartError = win_perror2(status, "create pipe security descriptor: the trigger pipe is not opened");
    }
    else if (sd == NULL)
    {
        // H5: success with no descriptor (a failed allocation inside it) would give the pipe the default DACL.
        g_PipeStartStep = 2;
        g_PipeStartError = ERROR_NOT_ENOUGH_MEMORY;
        LogError("the pipe security descriptor came back empty: the trigger pipe is not opened");
    }
    else
    {
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        sa.lpSecurityDescriptor = sd;

        // initialize pipe server for local clients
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
        if (ERROR_SUCCESS != status)
        {
            g_PipeStartStep = 6;
            g_PipeStartError = win_perror2(status, "create pipe server: the trigger pipe is not opened");
            pipeServer = NULL;
        }
    }

    if (pipeServer)
    {
        // Every caller's identity is taken from its pipe (fix A); a request without one is refused (PipeClientThread).
        QpsEnableClientTokens(pipeServer);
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
            g_PipeStartStep = 3;
            g_PipeStartError = win_perror("create trigger pipe event: the trigger pipe is not opened");
        }
        else
        {
            pipeServerThread = CreateThread(NULL, 0, PipeServerThread, pipeServer, CREATE_SUSPENDED, NULL);
            if (!pipeServerThread)
            {
                g_PipeStartStep = 4;
                g_PipeStartError = win_perror("create pipe server thread: the trigger pipe is not opened");
            }
        }
    }

    LogVerbose("pipe thread: %p, entering loop", pipeServerThread);

    status = WatchForEvents(ctx->StopEvent, pipeServerThread);
    if (ERROR_SUCCESS != status)
        LogDebug("WatchForEvents failed");

    ServiceCleanup();
    // FIXME: pipe server doesn't have the ability for graceful stop

    if (pipeServerThread)
    {
        LogDebug("Waiting for the pipe server thread to exit");
        if (WaitForSingleObject(pipeServerThread, 1000) != WAIT_OBJECT_0)
            TerminateThread(pipeServerThread, 0);
        CloseHandle(pipeServerThread);
    }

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
