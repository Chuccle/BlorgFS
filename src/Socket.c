//
// WSK socket layer: connection/address-resolution setup, a keep-alive
// connection pool, and synchronous and async (callback-driven) send/
// receive/connect/close paths with per-operation timeout watchdogs.
//

#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"

#define SOCKET_TAG 'kSPB'

//
// The WSK client registration and the captured provider dispatch, both
// owned entirely by this file: acquired in BlorgInitialiseWskClient,
// released in BlorgCleanupWskClient, and read by every
// send/receive/connect/close below.
//
// static because nothing outside Socket.c refers to them, and the
// convention is that a name at file scope with external linkage is either
// prefixed and declared in a header or belongs in `global` (Driver.h).
// These are neither -- they are this module's private state, and leaving
// them external published two symbols nobody was allowed to use.
//
static WSK_REGISTRATION SocketWskRegistration;
static WSK_PROVIDER_NPI SocketWskProviderNpi;

typedef struct _SOCKET_POOL_STATE
{
    KSPIN_LOCK Lock;
    LIST_ENTRY List;
    ULONG      Count;
} SOCKET_POOL_STATE;

static SOCKET_POOL_STATE SocketPool;

//
// Keep-alive pool depth: how many warm connections the driver is willing
// to hold idle. Reusing one costs a list pop; replacing one costs a TCP
// handshake and, with TLS enabled, a full ECDH handshake.
//
// This must be at least the driver's PEAK CONCURRENT request count, not
// its average, and that is a stronger requirement than it sounds. The cap
// bites on release: once more sockets exist than the cap allows, the
// surplus is closed rather than pooled, so the pool can never accumulate
// past it. A workload that regularly runs N requests in flight with a cap
// below N therefore never builds N warm connections -- it re-establishes
// the difference forever.
//
// It was a flat 32, on a comment reasoning about "the prefetch pipeline
// depth", which was written when one stream at PREFETCH_DEPTH was the
// whole picture. Sixteen streams put 51-62 fetches in flight, and the
// measured result was 35-47 fresh connects per 25 s run averaging 473-660
// ms each, with a 2.5 s worst case -- SYN loss under a connection burst.
// Those stalls dominated the latency tail (p99 635-704 ms) and collapsed
// fairness to 0.23.
//
// Sized from measured peak concurrency rather than from any internal
// pipeline depth. With Cc's read-ahead as the only lookahead, sixteen
// concurrent streams put 21-28 fetches in flight; a single stream puts 4.
// 64 leaves better than a 2x margin over the worst of that, which is the
// right side to err on: an over-large pool costs idle sockets, while an
// under-sized one closes warm connections and pays a fresh handshake --
// and, with TLS, a full ECDH -- to get them back.
//
// This used to be derived from the prefetch chunk budget, which is gone
// along with the ring. Peer idle-close of pooled connections is handled by
// the reused-connection retry in the HTTP client.
//
#define SOCKET_MAX_POOL_SIZE 64

//
// TLS ciphertext accumulator sizing (see Socket.h). Ciphertext is
// received in bulk and complete records are drained out of this buffer
// without touching the wire again, so this bounds how many on-wire
// records one WSK receive can pick up, not any per-response total. It
// must exceed one max-size record or a drain loop could never make
// progress on a full buffer.
//
// Tiered by machine size, the same coarse MmQuerySystemSize tiering
// fastfat and ntfs use for cache sizing: the worst case is this times
// SOCKET_MAX_POOL_SIZE of NonPagedPoolNx, and a small machine has no
// business reserving that to save receive IRPs. Only sockets that
// actually carry TLS ever allocate one (BlorgEnsureTlsRecvBuffer), so a
// plaintext deployment pays none of it.
//
#define SOCKET_TLS_RECV_RECORDS_LARGE  16
#define SOCKET_TLS_RECV_RECORDS_MEDIUM 8
#define SOCKET_TLS_RECV_RECORDS_SMALL  4

#define SOCKET_TLS_RECORD_MAX_BYTES (5 + TLS_RECORD_CIPHERTEXT_MAX)

ULONG BlorgSocketTlsRecvCapacity = SOCKET_TLS_RECV_RECORDS_LARGE * SOCKET_TLS_RECORD_MAX_BYTES;

// Synchronous (event-wait) IRP context for a single WSK call.
typedef struct _KSOCKET_CONTEXT
{
    PIRP Irp;
    KEVENT CompletionEvent;
} KSOCKET_CONTEXT, * PKSOCKET_CONTEXT;

//
// One async send, receive or connect, with its watchdog. A WSK operation
// that never completes (dead peer, half-open connection, server that
// accepts but never answers) would otherwise leave the issuing IRP -- and
// the user request behind it, up to and including an Explorer thread --
// pending forever. The timer cancels the operation's IRP; WSK then
// completes it with STATUS_CANCELLED, which the completion routine reports
// as STATUS_IO_TIMEOUT.
//
// RefCount settles the race between a real completion and the timer: it
// starts at 2 (completion routine and timeout DPC, each releasing one
// reference at most once), and whichever drives it to zero frees the
// context and its IRP. RefCount/TimedOut need no volatile qualifier -- all
// writes go through Interlocked* ops, which are already full memory
// barriers.
//
typedef struct _KSOCKET_ASYNC_CONTEXT
{
    PIRP Irp;

    // MDL built and locked for this operation; NULL when it borrows its caller's.
    PMDL Mdl;

    // Socket a connect is bringing up; NULL for a send or receive.
    PKSOCKET NewSocket;

    // Acquire for a connect, Transfer for a send or receive.
    union
    {
        PKSOCKET_COMPLETION_ROUTINE Transfer;
        PKSOCKET_ACQUIRE_COMPLETION_ROUTINE Acquire;
    } Completion;

    PVOID CompletionContext;

    KTIMER Timer;
    KDPC Dpc;
    LONG RefCount;    // 2 = completion routine + timeout DPC
    LONG TimedOut;    // set by the DPC before it cancels the IRP
} KSOCKET_ASYNC_CONTEXT, * PKSOCKET_ASYNC_CONTEXT;

//
// Every async send, receive and connect takes a KSOCKET_ASYNC_CONTEXT; the TLS record
// receive path in particular issues them at a high rate. A lookaside
// keeps that per-op allocation off the general pool; entries are handed
// out with every field explicitly initialized (SocketAllocateAsyncContext),
// so no zeroing is needed on reuse.
//
static NPAGED_LOOKASIDE_LIST SocketAsyncContextLookaside;

static IO_COMPLETION_ROUTINE SocketContextCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketAsyncCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketConnectAsyncCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketCloseAsyncCompletionRoutine;
static KDEFERRED_ROUTINE SocketAsyncTimeoutDpc;
static IO_WORKITEM_ROUTINE SocketPrewarmStepWorker;
static IO_WORKITEM_ROUTINE SocketPrewarmHandshakeWorker;

//
// Pre-warm pump and teardown state, declared here because
// BlorgInitialiseWskClient (below) resets it and BlorgDrainWskSocketPrewarm
// waits on it.
//
// Remaining is the steps still owed by a fill, the one in flight included.
// InFlight counts connects issued but not yet settled by SocketPrewarmPump:
// 0 or 1, since the pump keeps exactly one step outstanding. A step whose completion bounced to the work item stays in
// flight until the work item has run, so teardown waits for that too.
// ShuttingDown latches teardown. PumpRunning says an issue loop is live.
//
// SocketPool.Lock is held for every access to all four, which is why they
// are plain rather than interlocked. Whether to issue a step is one
// decision taken over all of them under one hold of that lock.
//
// IRQL is why the lock is the pool spinlock rather than anything APC-ish:
// sockets are released to the pool on WSK completion chains at
// <= DISPATCH_LEVEL, where a push lock or ERESOURCE would be illegal. The
// pump itself runs only at PASSIVE_LEVEL, because the WskSocketConnect it
// issues must (see SocketPrewarmStepFinish).
//
static LONG SocketPrewarmRemaining;
static LONG SocketPrewarmInFlight;
static BOOLEAN SocketPrewarmShuttingDown;
static BOOLEAN SocketPrewarmPumpRunning;

//
// Carries a step completed above PASSIVE_LEVEL to its handshake or to
// SocketPrewarmPump. One is enough: only one step is ever in flight,
// and it queues the item at most once at a time -- the handshake's
// completion can queue it again only after the handshake worker has run.
// Allocated by the first fill, freed by teardown once nothing is in flight.
//
static PIO_WORKITEM SocketPrewarmWorkItem;

static VOID SocketCloseWskSocket(PKSOCKET Socket);

//
// See Socket.h. The MDL is both the last thing built and the guard, so a
// caller that failed partway through leaves nothing a later caller can
// mistake for a finished accumulator. NonPagedPoolNx because the drain
// loops read this at <= DISPATCH_LEVEL, and MmBuildMdlForNonPagedPool
// because that lets every bulk receive skip a fresh IoAllocateMdl plus
// MmProbeAndLockPages.
//
NTSTATUS BlorgEnsureTlsRecvBuffer(PKSOCKET Socket)
{
    if (Socket->TlsRecvMdl)
    {
        return STATUS_SUCCESS;
    }

    if (!Socket->TlsRecvBuffer)
    {
        Socket->TlsRecvBuffer = ExAllocatePoolUninitialized(NonPagedPoolNx, BlorgSocketTlsRecvCapacity, SOCKET_TAG);

        if (!Socket->TlsRecvBuffer)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (!Socket->TlsPlaintextScratch)
    {
        Socket->TlsPlaintextScratch = ExAllocatePoolUninitialized(NonPagedPoolNx, TLS_RECORD_CIPHERTEXT_MAX, SOCKET_TAG);

        if (!Socket->TlsPlaintextScratch)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    Socket->TlsRecvMdl = IoAllocateMdl(Socket->TlsRecvBuffer, BlorgSocketTlsRecvCapacity, FALSE, FALSE, NULL);

    if (!Socket->TlsRecvMdl)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    MmBuildMdlForNonPagedPool(Socket->TlsRecvMdl);

    return STATUS_SUCCESS;
}

//
// Single free point for a KSOCKET and everything riding on it: the TLS
// connection state and the TLS receive accumulator (allocated by the HTTP
// client, freed here because every socket free funnels through this
// file). Safe at <= DISPATCH_LEVEL: the buffers are NonPagedPoolNx and
// the key handles are dispatch-safe (BCRYPT_PROV_DISPATCH).
//
static VOID SocketFreeKSocket(PKSOCKET Socket)
{
    BlorgTlsDestroyConnectionState(&Socket->Tls);

    if (Socket->TlsRecvMdl)
    {
        IoFreeMdl(Socket->TlsRecvMdl);
    }

    if (Socket->TlsRecvBuffer)
    {
        ExFreePool(Socket->TlsRecvBuffer);
    }

    if (Socket->TlsPlaintextScratch)
    {
        ExFreePool(Socket->TlsPlaintextScratch);
    }

    ExFreePool(Socket);
}

static const WSK_CLIENT_DISPATCH WskAppDispatch =
{
    MAKE_WSK_VERSION(1,0), // Use WSK version 1.0
    0,    // Reserved
    NULL  // WskClientEvent callback not required for WSK version 1.0
};

//
// --- Synchronous (event-wait) IRP path -----------------------------------
//
// One KSOCKET_CONTEXT (and its IRP) is allocated per call and freed
// before the call returns -- no reuse across calls.
//

static NTSTATUS SocketContextCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    if (!Context)
    {
        return STATUS_INVALID_PARAMETER;
    }

    KeSetEvent(C_CAST(PKEVENT, Context), EVENT_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

//
// Allocates the IRP for a synchronous WSK op and wires its completion
// routine to signal SocketContext->CompletionEvent.
//
static NTSTATUS SocketInitializeContext(PKSOCKET_CONTEXT SocketContext)
{
    KeInitializeEvent(
        &SocketContext->CompletionEvent,
        NotificationEvent,
        FALSE
    );

    SocketContext->Irp = IoAllocateIrp(1, FALSE);

    if (!SocketContext->Irp)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    IoSetCompletionRoutine(
        SocketContext->Irp,
        &SocketContextCompletionRoutine,
        &SocketContext->CompletionEvent,
        TRUE,
        TRUE,
        TRUE
    );

    return STATUS_SUCCESS;
}

// Releases the IRP allocated by SocketInitializeContext.
static VOID SocketFreeContext(PKSOCKET_CONTEXT SocketContext)
{
    IoFreeIrp(SocketContext->Irp);
}

//
// If the op is still pending, blocks on CompletionEvent and replaces
// *Status with the IRP's final status. No-op if already completed.
//
static VOID SocketWaitForContextCompletion(PKSOCKET_CONTEXT SocketContext, PNTSTATUS Status)
{
    if (*Status == STATUS_PENDING)
    {
        KeWaitForSingleObject(
            &SocketContext->CompletionEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL
        );

        *Status = SocketContext->Irp->IoStatus.Status;
    }
}

//
// --- Asynchronous (callback) IRP path -------------------------------------
//
// Every operation draws its own context and IRP, never reused across
// operations: the timeout DPC may still hold a reference after the
// completion routine has run.
//

//
// Takes a context from the lookaside with its IRP allocated and
// IrpCompletion set on it. The caller sets Completion and, if it has one,
// Mdl or NewSocket.
//
static PKSOCKET_ASYNC_CONTEXT SocketAllocateAsyncContext(PIO_COMPLETION_ROUTINE IrpCompletion, PVOID CompletionContext)
{
    PKSOCKET_ASYNC_CONTEXT asyncContext = ExAllocateFromNPagedLookasideList(&SocketAsyncContextLookaside);

    if (!asyncContext)
    {
        return NULL;
    }

    asyncContext->Irp = IoAllocateIrp(1, FALSE);

    if (!asyncContext->Irp)
    {
        ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, asyncContext);
        return NULL;
    }

    asyncContext->Mdl = NULL;
    asyncContext->NewSocket = NULL;
    asyncContext->CompletionContext = CompletionContext;
    asyncContext->RefCount = 2;
    asyncContext->TimedOut = 0;

    KeInitializeTimer(&asyncContext->Timer);
    KeInitializeDpc(&asyncContext->Dpc, SocketAsyncTimeoutDpc, asyncContext);

    IoSetCompletionRoutine(asyncContext->Irp, IrpCompletion, asyncContext, TRUE, TRUE, TRUE);

    return asyncContext;
}

static VOID SocketFreeAsyncContext(PKSOCKET_ASYNC_CONTEXT AsyncContext)
{
    IoFreeIrp(AsyncContext->Irp);
    ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, AsyncContext);
}

// Drops one of the two references; the last one frees the context.
static VOID SocketReleaseAsyncContext(PKSOCKET_ASYNC_CONTEXT AsyncContext)
{
    if (0 == InterlockedDecrement(&AsyncContext->RefCount))
    {
        SocketFreeAsyncContext(AsyncContext);
    }
}

//
// Arms the watchdog. Must be called *before* the WSK operation is issued,
// so the operation's completion can never observe an un-armed timer.
//
static VOID SocketArmTimeout(PKSOCKET_ASYNC_CONTEXT AsyncContext, ULONG TimeoutMs)
{
    LARGE_INTEGER dueTime;
    dueTime.QuadPart = -C_CAST(LONGLONG, TimeoutMs) * 10 * 1000;

    KeSetTimer(&AsyncContext->Timer, dueTime, &AsyncContext->Dpc);
}

//
// Called once at the top of a completion routine. Cancels the watchdog and,
// if the timer was still pending (so the DPC will never run), releases the
// reference reserved for the DPC. Returns the status the caller should
// report, translating a timeout-induced cancel into STATUS_IO_TIMEOUT.
//
static NTSTATUS SocketDisarmTimeout(PKSOCKET_ASYNC_CONTEXT AsyncContext, NTSTATUS Status)
{
    if (KeCancelTimer(&AsyncContext->Timer))
    {
        InterlockedDecrement(&AsyncContext->RefCount);
    }

    if (ReadNoFence(&AsyncContext->TimedOut) && (STATUS_CANCELLED == Status))
    {
        return STATUS_IO_TIMEOUT;
    }

    return Status;
}

//
// The watchdog's DPC. Cancels the in-flight IRP, which drives its
// completion routine to run with STATUS_CANCELLED, and drops the timer's
// reference.
//
static VOID SocketAsyncTimeoutDpc(PKDPC Dpc, PVOID Context, PVOID SystemArgument1, PVOID SystemArgument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;

    BLORGFS_STAT_INC(SocketTimeouts);

    InterlockedExchange(&asyncContext->TimedOut, 1);
    IoCancelIrp(asyncContext->Irp);

    SocketReleaseAsyncContext(asyncContext);
}

//
// Completion routine for an async send or receive: disarms the watchdog,
// unlocks and frees an owned MDL, then invokes the caller's callback. The
// callback runs at <= DISPATCH_LEVEL and must not block. Returns
// STATUS_MORE_PROCESSING_REQUIRED since this IRP was allocated by
// IoAllocateIrp and is freed here.
//
static NTSTATUS SocketAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;
    NTSTATUS status = SocketDisarmTimeout(asyncContext, Irp->IoStatus.Status);

    if (asyncContext->Mdl)
    {
        MmUnlockPages(asyncContext->Mdl);
        IoFreeMdl(asyncContext->Mdl);
    }

    asyncContext->Completion.Transfer(status, Irp->IoStatus.Information, asyncContext->CompletionContext);

    SocketReleaseAsyncContext(asyncContext);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

///////////////////////////////////////////////////////////////////////////////////////////////

//
// Registers with WSK, captures the provider NPI, and brings up the socket
// pool and its lookaside list.
//
// The pre-warm state is reset with plain stores rather than interlocked
// ones: nothing can be in flight across an initialise, because the previous
// teardown polled until there was not.
//
NTSTATUS BlorgInitialiseWskClient(VOID)
{
    WSK_CLIENT_NPI wskClientNpi =
    {
        .ClientContext = NULL,
        .Dispatch = &WskAppDispatch
    };

    NTSTATUS result = WskRegister(&wskClientNpi, &SocketWskRegistration);

    if (!NT_SUCCESS(result))
    {
        BLORGFS_PRINT("WSK Registration Failed: 0x%X\n", result);
        return result;
    }

    result = WskCaptureProviderNPI(&SocketWskRegistration, WSK_INFINITE_WAIT, &SocketWskProviderNpi);

    if (!NT_SUCCESS(result))
    {
        WskDeregister(&SocketWskRegistration);
        BLORGFS_PRINT("WSK Provider Capture Failed: 0x%X\n", result);
        return result;
    }

    KeInitializeSpinLock(&SocketPool.Lock);
    InitializeListHead(&SocketPool.List);
    SocketPool.Count = 0;

    ExInitializeNPagedLookasideList(&SocketAsyncContextLookaside, NULL, NULL, POOL_NX_ALLOCATION, sizeof(KSOCKET_ASYNC_CONTEXT), SOCKET_TAG, 0);

    SocketPrewarmRemaining = 0;
    SocketPrewarmInFlight = 0;
    SocketPrewarmShuttingDown = FALSE;
    SocketPrewarmPumpRunning = FALSE;
    SocketPrewarmWorkItem = NULL;

    ULONG tlsRecvRecords;

    switch (MmQuerySystemSize())
    {
        case MmSmallSystem:
        {
            tlsRecvRecords = SOCKET_TLS_RECV_RECORDS_SMALL;
            break;
        }
        case MmMediumSystem:
        {
            tlsRecvRecords = SOCKET_TLS_RECV_RECORDS_MEDIUM;
            break;
        }
        default:
        {
            tlsRecvRecords = SOCKET_TLS_RECV_RECORDS_LARGE;
            break;
        }
    }

    BlorgSocketTlsRecvCapacity = tlsRecvRecords * SOCKET_TLS_RECORD_MAX_BYTES;

    return STATUS_SUCCESS;
}

//
// Tears down the WSK client: stops the pre-warm (nothing left to do when
// BlorgDriverUnload already has), closes the pooled sockets, releases the
// provider NPI, then deregisters. Order matters: a step in flight may still
// put its socket in the pool, and sockets must be closed before the
// provider they were obtained from is released. The pool lock is dropped
// around each close, which waits.
//
VOID BlorgCleanupWskClient(VOID)
{
    BlorgDrainWskSocketPrewarm();

    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    while (!IsListEmpty(&SocketPool.List))
    {
        PLIST_ENTRY listEntry = RemoveHeadList(&SocketPool.List);
        SocketPool.Count--;
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

        SocketCloseWskSocket(CONTAINING_RECORD(listEntry, KSOCKET, PoolEntry));

        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
    }

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    WskReleaseProviderNPI(&SocketWskRegistration);
    WskDeregister(&SocketWskRegistration);
    ExDeleteNPagedLookasideList(&SocketAsyncContextLookaside);
}

//
// Stops the pre-warm and waits out the step in flight. Called from
// BlorgDriverUnload, before the device objects are torn down, because
// that step may still queue SocketPrewarmWorkItem against
// global.FileSystemDeviceObject; and again from BlorgCleanupWskClient, for
// a load that failed before there was anything to unload.
//
// A pre-warm connect still in flight owns nothing teardown can see (it is
// not in the pool yet), and its completion would otherwise run after
// WskDeregister -- handing a socket to a pool nobody will drain again,
// against a provider that has been released. Latching stops the chain; the
// poll waits out any step already counted as in flight, whose completion
// may still release a socket into the pool -- which is why this precedes
// the pool drain rather than following it.
//
// The issue loop is waited for as well as its step: a step can complete on
// another processor while the loop that issued it has yet to look again.
//
// The poll itself is KeDelayExecutionThread-backed rather than one blocking
// wait, matching BlorgNodeTableTeardown's poll of Queued: PASSIVE-only,
// legal wherever teardown runs, and needing no cross-thread wakeup
// primitive.
//
VOID BlorgDrainWskSocketPrewarm(VOID)
{
    LARGE_INTEGER interval = { .QuadPart = -10LL * 10 * 1000 };
    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    SocketPrewarmShuttingDown = TRUE;
    SocketPrewarmRemaining = 0;

    while (0 != SocketPrewarmInFlight || SocketPrewarmPumpRunning)
    {
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
    }

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    if (SocketPrewarmWorkItem)
    {
        IoFreeWorkItem(SocketPrewarmWorkItem);
        SocketPrewarmWorkItem = NULL;
    }
}

//
// Synchronous DNS/address resolution via WskGetAddressInfo, using the
// per-call IRP/event pattern to block until the lookup completes.
//
NTSTATUS BlorgGetWskAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo)
{
    KSOCKET_CONTEXT socketContext;

    NTSTATUS result = SocketInitializeContext(&socketContext);

    if (!NT_SUCCESS(result))
    {
        BLORGFS_PRINT("Failed SocketInitializeContext(): 0x%X\n", result);
        return result;
    }

    result = SocketWskProviderNpi.Dispatch->WskGetAddressInfo(
        SocketWskProviderNpi.Client,
        C_CAST(PUNICODE_STRING, NodeName),
        C_CAST(PUNICODE_STRING, ServiceName),
        0,
        NULL,
        C_CAST(PADDRINFOEXW, Hints),
        RemoteAddrInfo,
        NULL,
        NULL,
        socketContext.Irp
    );

    SocketWaitForContextCompletion(&socketContext, &result);

    SocketFreeContext(&socketContext);

    return result;
}

// Frees an ADDRINFOEXW chain returned by BlorgGetWskAddrInfo.
VOID BlorgFreeWskAddrInfo(PADDRINFOEXW AddrInfo)
{
    SocketWskProviderNpi.Dispatch->WskFreeAddressInfo(
        SocketWskProviderNpi.Client,
        AddrInfo
    );
}

//
// Closes a socket and frees its KSOCKET, waiting for the close.
// PASSIVE_LEVEL only, for teardown; completion chains use
// BlorgCloseWskSocketAsync. With no IRP for the close the KSOCKET is still
// freed: nothing is left that could retry it.
//
static VOID SocketCloseWskSocket(PKSOCKET Socket)
{
    KSOCKET_CONTEXT socketContext;

    if (NT_SUCCESS(SocketInitializeContext(&socketContext)))
    {
        NTSTATUS result = Socket->WskDispatch->WskCloseSocket(Socket->WskSocket, socketContext.Irp);

        SocketWaitForContextCompletion(&socketContext, &result);
        SocketFreeContext(&socketContext);
    }

    SocketFreeKSocket(Socket);
}

//
// Completion for an async socket close: frees the IRP and the KSOCKET with
// the TLS state on it. Returns STATUS_MORE_PROCESSING_REQUIRED since this
// IRP was allocated by IoAllocateIrp and is freed here.
//
static NTSTATUS SocketCloseAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    IoFreeIrp(Irp);
    SocketFreeKSocket(C_CAST(PKSOCKET, Context));

    return STATUS_MORE_PROCESSING_REQUIRED;
}

//
// Issues WskCloseSocket without waiting; the socket and the IRP belong to
// SocketCloseAsyncCompletionRoutine once it is issued. Safe to call at
// DISPATCH_LEVEL. If the IRP can't be allocated, the socket is deliberately
// leaked rather than closed with a wait, which would be a fatal IRQL
// violation on this rare path.
//
NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PIRP irp = IoAllocateIrp(1, FALSE);

    if (!irp)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    IoSetCompletionRoutine(irp, &SocketCloseAsyncCompletionRoutine, Socket, TRUE, TRUE, TRUE);

    Socket->WskDispatch->WskCloseSocket(Socket->WskSocket, irp);

    return STATUS_PENDING;
}

// Bytes of an AF_INET or AF_INET6 address: what may be read of a caller's.
static SIZE_T SocketAddressLength(const SOCKADDR* Address)
{
    return (AF_INET6 == Address->sa_family) ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN);
}

//
// restrict: the one call site always passes two distinct SOCKADDR_STORAGE
// objects (a pooled socket's own RemoteAddress vs. the caller's), never
// the same memory -- this is a kernel-only C TU (no C++ consumers, unlike
// Tls.h), so plain `restrict` applies directly, no portability macro needed.
//
static BOOLEAN SocketAddressEqual(const SOCKADDR* restrict A, const SOCKADDR* restrict B)
{
    if (A->sa_family != B->sa_family)
    {
        return FALSE;
    }

    if (A->sa_family == AF_INET)
    {
        PSOCKADDR_IN a4 = C_CAST(PSOCKADDR_IN, A);
        PSOCKADDR_IN b4 = C_CAST(PSOCKADDR_IN, B);
        return (a4->sin_port == b4->sin_port) &&
            (a4->sin_addr.s_addr == b4->sin_addr.s_addr);
    }

    if (A->sa_family == AF_INET6)
    {
        PSOCKADDR_IN6 a6 = C_CAST(PSOCKADDR_IN6, A);
        PSOCKADDR_IN6 b6 = C_CAST(PSOCKADDR_IN6, B);
        return (a6->sin6_port == b6->sin6_port) &&
            (RtlCompareMemory(&a6->sin6_addr, &b6->sin6_addr, sizeof(IN6_ADDR)) == sizeof(IN6_ADDR));
    }

    return FALSE;
}

//
// Opens connections into the pool ahead of anyone needing them.
//
// The pool fills only from released sockets, so it starts empty and the
// first burst of concurrent reads each pay a TCP connect while a reader
// waits on them. Measured, those connects cost about 1.02 SECONDS each --
// mean 1,023,109 us across a run, max 1,075,165, a five percent spread
// around a flat second. Network variance does not cluster that tightly; a
// retransmit timer does. That is a dropped SYN, and the burst of
// simultaneous connects at stream startup is what drops it.
//
// The cost lands entirely in the latency tail rather than in throughput:
// fourteen one-second stalls across thirteen thousand reads moved the
// aggregate not at all, and moved the worst-case read from ~500 ms to
// 1438 ms. For a volume that should feel local, the tail is the experience.
//
// Deliberately fire-and-forget, and deliberately not all at once: each
// connect is issued only after the previous one has completed, so
// pre-warming cannot itself create the SYN burst it exists to avoid.
// Nothing on this path waits -- the one exception is teardown
// (BlorgDrainWskSocketPrewarm), which waits for the step already in flight,
// because a connect that outlives WskDeregister completes into an unloaded
// image. A fill refused by that latch is dropped whole: DriverEntry runs
// long before any unload, and a pre-warm that loses the race leaves exactly
// the behaviour that existed before pre-warming.
//
static VOID SocketPrewarmPump(LONG StepsFinished);

static SOCKADDR_STORAGE SocketPrewarmAddress;

//
// PASSIVE-level target for SocketPrewarmStepFinish's bounce.
//
static VOID SocketPrewarmStepWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    SocketPrewarmPump(1);
}

//
// Settling a step, and with it the next connect, runs at PASSIVE_LEVEL.
// WskSocketConnect reaches pageable code in tcpip (it captures the caller's
// security context), and a connect completion can arrive at
// DISPATCH_LEVEL, so a completion above PASSIVE hands the step to the work
// item, and the step stays in flight until it has run.
//
static VOID SocketPrewarmStepFinish(VOID)
{
    if (PASSIVE_LEVEL < KeGetCurrentIrql())
    {
        IoQueueWorkItem(SocketPrewarmWorkItem, SocketPrewarmStepWorker, DelayedWorkQueue, NULL);
        return;
    }

    SocketPrewarmPump(1);
}

//
// A handshake that fails leaves the socket unusable (TlsHandshake.h), so it
// is closed rather than pooled; the step is finished either way.
//
static VOID SocketPrewarmHandshakeComplete(NTSTATUS Status, PVOID CallerContext)
{
    PKSOCKET socket = C_CAST(PKSOCKET, CallerContext);

    if (NT_SUCCESS(Status))
    {
        BlorgReleaseReusableWskSocket(socket);
    }
    else
    {
        BlorgCloseWskSocketAsync(socket);
    }

    SocketPrewarmStepFinish();
}

//
// PASSIVE-level target for a handshake whose connect completed above it:
// the handshake's CNG key generation is PASSIVE-only.
//
static VOID SocketPrewarmHandshakeWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    BlorgTlsStartHandshakeAsync(C_CAST(PKSOCKET, Context), SocketPrewarmHandshakeComplete, Context);
}

//
// Completion for a pre-warm connect. The socket is not wanted by anyone --
// it exists to be in the pool -- so success releases it straight there and
// failure drops it. Either way nothing is reported: a pre-warm that fails
// leaves exactly the behaviour that existed before pre-warming.
//
// With TLS enabled the handshake runs here, before the release. A pooled
// socket that has not handshaken is one the server is waiting to hear from,
// and the guest's terminator drops a client that stays silent for 15 s, so
// the first reader to take one after that paid a failed handshake and a
// fresh connect. The step stays in flight through the handshake.
//
// The socket handoff precedes the in-flight drop (SocketPrewarmPump) so that a teardown which
// observes InFlight == 0 knows the step's socket is already in the pool its
// drain loop is about to walk -- drop first and the poll could exit in the
// gap, resurrecting exactly the post-teardown release this whole protocol
// exists to prevent.
//
static VOID SocketPrewarmStepComplete(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID CompletionContext)
{
    UNREFERENCED_PARAMETER(Reused);
    UNREFERENCED_PARAMETER(CompletionContext);

    if (NT_SUCCESS(Status) && Socket)
    {
        if (global.TlsEnabled)
        {
            if (PASSIVE_LEVEL < KeGetCurrentIrql())
            {
                IoQueueWorkItem(SocketPrewarmWorkItem, SocketPrewarmHandshakeWorker, DelayedWorkQueue, Socket);
                return;
            }

            BlorgTlsStartHandshakeAsync(Socket, SocketPrewarmHandshakeComplete, Socket);
            return;
        }

        BlorgReleaseReusableWskSocket(Socket);
    }

    SocketPrewarmStepFinish();
}

//
// Settles StepsFinished steps, one for a completion and none for a fill
// that is starting, then issues the next if one is owed and none is in
// flight. One loop issues every step.
//
// Every path in BlorgAcquireReusableWskSocketAsync that starts an operation
// returns STATUS_PENDING, including the ones that finish it synchronously
// and call the completion routine inline. WskSocketConnect completes its
// IRP inline whenever the connect fails immediately -- an unreachable host,
// or a provider that is not ready -- so there the completion runs on the
// issuing thread's own stack. A completion that issued the next step itself
// would nest one WSK dispatch frame inside the previous one,
// BLORGFS_SOCKET_PREWARM_COUNT deep, and driver load against an unreachable
// backend is exactly the case where every step fails that way.
//
// So a completion that finds a loop running -- on this stack or on another
// processor -- only settles its step. The running loop decides again under
// the lock before it exits, so it sees that step settled and issues the
// next; a completion that arrives after it cleared PumpRunning becomes the
// loop itself. Either way exactly one of them issues.
//
// Settling a step and raising the count for the next are one locked
// section, so teardown never sees a fill between two steps as finished.
//
// A step that could not be issued at all ends the fill.
//
static VOID SocketPrewarmPump(LONG StepsFinished)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    SocketPrewarmInFlight -= StepsFinished;

    if (!SocketPrewarmShuttingDown)
    {
        SocketPrewarmRemaining -= StepsFinished;
    }

    if (SocketPrewarmPumpRunning)
    {
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
        return;
    }

    SocketPrewarmPumpRunning = TRUE;

    while (0 < SocketPrewarmRemaining && 0 == SocketPrewarmInFlight)
    {
        ++SocketPrewarmInFlight;

        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

        NTSTATUS status = BlorgAcquireReusableWskSocketAsync(
            C_CAST(const SOCKADDR*, &SocketPrewarmAddress),
            TRUE,
            SocketPrewarmStepComplete,
            NULL);

        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

        if (STATUS_PENDING != status)
        {
            --SocketPrewarmInFlight;
            SocketPrewarmRemaining = 0;
        }
    }

    SocketPrewarmPumpRunning = FALSE;

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
}

//
// Starts filling the pool. Safe to call more than once: a second call while
// a fill is running is ignored rather than doubling the rate.
//
// Admission is one locked decision: not while teardown has latched, and not
// while another fill's steps are owed or one it gave up on is in flight.
//
// Only the family-sized address is copied. The caller hands a PSOCKADDR at
// an object sized for its family -- DriverEntry passes ai_addr, the sandbox
// tests a stack SOCKADDR_IN -- so copying a full SOCKADDR_STORAGE would
// read past its end. Every consumer of SocketPrewarmAddress
// (SocketAddressEqual, WskSocketConnect, the per-socket RemoteAddress copy)
// honours the family size too.
//
// The copy is taken before the lock, onto the stack: ai_addr comes back from
// WskGetAddressInfo in paged pool, so it cannot be read at DISPATCH_LEVEL
// under the spinlock.
//
VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count)
{
    if (!RemoteAddress || 0 == Count)
    {
        return;
    }

    const SIZE_T addressLength = SocketAddressLength(RemoteAddress);

    SOCKADDR_STORAGE address;
    RtlCopyMemory(&address, RemoteAddress, addressLength);

    if (!SocketPrewarmWorkItem)
    {
        SocketPrewarmWorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

        if (!SocketPrewarmWorkItem)
        {
            return;
        }
    }

    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    if (SocketPrewarmShuttingDown ||
        0 != SocketPrewarmRemaining ||
        0 != SocketPrewarmInFlight)
    {
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
        return;
    }

    SocketPrewarmRemaining = C_CAST(LONG, Count);

    RtlCopyMemory(&SocketPrewarmAddress, &address, addressLength);

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    SocketPrewarmPump(0);
}

//
// Pool ownership model: a KSOCKET handed out by
// BlorgAcquireReusableWskSocketAsync belongs exclusively to that caller
// until it is passed back to BlorgReleaseReusableWskSocket (or closed on
// failure). It should not be used concurrently from more than one
// thread/operation at a time -- each send/receive/close allocates its own
// IRP per call, so concurrent use on one socket is a correctness issue
// (interleaved writes/reads on the wire) rather than a kernel-memory
// hazard, but it's still not a supported usage pattern. The pool itself
// does not need its own busy-tracking beyond list membership: a socket is
// either "in the list" (idle, owned by the pool) or "out" (owned by exactly
// one caller), and the spinlock only ever protects list membership
// transitions, never an in-flight I/O operation.
//
// LIFO: the most recently used connection goes back on the head,
// where BlorgAcquireReusableWskSocketAsync's RemoveHeadList will hand it
// out next. A FIFO here cycles through all pooled connections,
// maximizing each one's idle time (and with it the peer idle-close
// races the retry path exists for); LIFO keeps a hot working set
// sized by actual concurrency and lets the tail go cold.
//
// Called from the async HTTP pipeline at DISPATCH_LEVEL, so a socket that
// doesn't fit in the pool is closed via the non-blocking
// BlorgCloseWskSocketAsync rather than the synchronous
// SocketCloseWskSocket.
//
NTSTATUS BlorgReleaseReusableWskSocket(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    if (SocketPool.Count >= SOCKET_MAX_POOL_SIZE)
    {
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
        BLORGFS_STAT_INC(ConnectionsClosedPoolFull);
        return BlorgCloseWskSocketAsync(Socket);
    }

    InsertHeadList(&SocketPool.List, &Socket->PoolEntry);
    SocketPool.Count++;
    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    BLORGFS_STAT_INC(ConnectionsReleasedToPool);

    return STATUS_SUCCESS;
}

//
// Arms the watchdog and issues the send or receive. From here on
// AsyncContext, its IRP and its MDL belong to the completion routine and
// the timeout DPC, and are never touched by the issuer again. WSK always
// completes the IRP, so the caller's CompletionRoutine is guaranteed to run
// and STATUS_PENDING is the only answer.
//
static NTSTATUS SocketIssueTransfer(PKSOCKET Socket, PKSOCKET_ASYNC_CONTEXT AsyncContext, PWSK_BUF Buffer, ULONG Flags, BOOLEAN Send)
{
    if (Send)
    {
        SocketArmTimeout(AsyncContext, SOCKET_SEND_TIMEOUT_MS);
        Socket->WskDispatch->WskSend(Socket->WskSocket, Buffer, Flags, AsyncContext->Irp);
    }
    else
    {
        SocketArmTimeout(AsyncContext, SOCKET_RECEIVE_TIMEOUT_MS);
        Socket->WskDispatch->WskReceive(Socket->WskSocket, Buffer, Flags, AsyncContext->Irp);
    }

    return STATUS_PENDING;
}

//
// Sends or receives through an MDL built and locked over Buffer for this
// operation. An error other than STATUS_PENDING (no memory, a probe fault)
// comes back only before the operation is issued, when CompletionRoutine
// will not run, so the caller's one rule is: if the return is not
// STATUS_PENDING, fail the request with it.
//
static NTSTATUS SocketTransferBuffer(
    PKSOCKET Socket,
    PVOID Buffer,
    ULONG Length,
    ULONG Flags,
    BOOLEAN Send,
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
)
{
    PKSOCKET_ASYNC_CONTEXT asyncContext = SocketAllocateAsyncContext(SocketAsyncCompletionRoutine, CompletionContext);

    if (!asyncContext)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    asyncContext->Completion.Transfer = CompletionRoutine;
    asyncContext->Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, NULL);

    if (!asyncContext->Mdl)
    {
        SocketFreeAsyncContext(asyncContext);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try
    {
        MmProbeAndLockPages(asyncContext->Mdl, KernelMode, Send ? IoReadAccess : IoWriteAccess);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        NTSTATUS exceptionCode = GetExceptionCode();
        IoFreeMdl(asyncContext->Mdl);
        SocketFreeAsyncContext(asyncContext);
        return exceptionCode;
    }

    WSK_BUF wskBuffer =
    {
        .Offset = 0,
        .Length = Length,
        .Mdl = asyncContext->Mdl
    };

    return SocketIssueTransfer(Socket, asyncContext, &wskBuffer, Flags, Send);
}

NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return SocketTransferBuffer(Socket, C_CAST(PVOID, Buffer), Length, Flags, TRUE, CompletionRoutine, CompletionContext);
}

NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return SocketTransferBuffer(Socket, Buffer, Length, Flags, FALSE, CompletionRoutine, CompletionContext);
}

//
// Async receive directly into a caller-owned MDL. The MDL is borrowed, so
// the context's own stays NULL and the completion routine leaves it alone.
// Same return contract as SocketTransferBuffer.
//
NTSTATUS BlorgReceiveWskAsyncMdl(
    PKSOCKET Socket,
    PMDL Mdl,
    ULONG Offset,
    ULONG Length,
    ULONG Flags,
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
)
{
    PKSOCKET_ASYNC_CONTEXT asyncContext = SocketAllocateAsyncContext(SocketAsyncCompletionRoutine, CompletionContext);

    if (!asyncContext)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    asyncContext->Completion.Transfer = CompletionRoutine;

    WSK_BUF wskBuffer =
    {
        .Offset = Offset,
        .Length = Length,
        .Mdl = Mdl
    };

    return SocketIssueTransfer(Socket, asyncContext, &wskBuffer, Flags, FALSE);
}

//
// Completion for an async connect: on success, fills in the new KSOCKET's
// WSK socket and hands it to the caller's callback; on failure, frees the
// half-built socket instead. Returns STATUS_MORE_PROCESSING_REQUIRED since
// this IRP was allocated via IoAllocateIrp and is freed here.
//
static NTSTATUS SocketConnectAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;
    PKSOCKET newSocket = asyncContext->NewSocket;
    NTSTATUS status = SocketDisarmTimeout(asyncContext, Irp->IoStatus.Status);

    if (NT_SUCCESS(status))
    {
        newSocket->WskSocket = C_CAST(PWSK_SOCKET, Irp->IoStatus.Information);
        newSocket->WskDispatch = newSocket->WskSocket->Dispatch;

        BLORGFS_STAT_INC(ConnectionsFresh);
        asyncContext->Completion.Acquire(STATUS_SUCCESS, newSocket, FALSE, asyncContext->CompletionContext);
    }
    else
    {
        BLORGFS_STAT_INC(ConnectionsFailed);
        SocketFreeKSocket(newSocket);
        asyncContext->Completion.Acquire(status, NULL, FALSE, asyncContext->CompletionContext);
    }

    SocketReleaseAsyncContext(asyncContext);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

//
// Fast path: a pooled socket is checked out and handed back synchronously
// (list manipulation under a spinlock, no I/O), which is fine because it's
// bounded, unlike the WSK connect path -- this matches how every other
// "instant" success is handled elsewhere (e.g. cache hits don't get
// bounced through a trampoline either). ForceFresh skips the pool
// entirely: the caller is retrying after a pooled connection turned out
// to be dead, and must not be handed another possibly-stale one. A pooled
// socket connected to the wrong target is closed asynchronously (this
// path is reachable at DISPATCH_LEVEL, so the close must not block) and
// falls through to the slow path below; this is rare, hit only when the
// configured remote address changes.
//
// Slow path: connects a brand-new socket, fully async. The connect
// watchdog is armed before WskSocketConnect is issued -- a dead/unreachable
// peer is exactly the case where the connect would otherwise never
// complete -- after which the context belongs to the completion routine and
// the timeout DPC and is never touched here again.
// WskSocketConnect normally returns STATUS_PENDING; the completion routine
// set above handles every outcome, including one that comes back
// already-completed (WSK/IoCompletion still guarantees it runs).
//
// The local address is what fixes the socket's address family -- WSK takes
// it from there, not from the remote -- so it is built to match
// RemoteAddress rather than being a fixed AF_INET wildcard. It used to be
// the latter, which made every IPv6 backend unreachable no matter what the
// resolver returned: DriverEntry resolves AF_UNSPEC and everything from the
// pool comparison down handles AF_INET6, and then the connect asked for an
// IPv4 socket. A zeroed SOCKADDR_STORAGE carrying only the family is the
// wildcard for either one -- INADDR_ANY and in6addr_any are both all-zero,
// as are port, flowinfo and scope id -- so there is no per-family branch to
// keep in step.
//
NTSTATUS BlorgAcquireReusableWskSocketAsync(
    const SOCKADDR* RemoteAddress,
    BOOLEAN ForceFresh,
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
)
{
    if (!RemoteAddress || !CompletionRoutine)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (!ForceFresh)
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

        if (!IsListEmpty(&SocketPool.List))
        {
            PLIST_ENTRY listEntry = RemoveHeadList(&SocketPool.List);
            SocketPool.Count--;
            KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

            PKSOCKET pooledSocket = CONTAINING_RECORD(listEntry, KSOCKET, PoolEntry);

            if (SocketAddressEqual(C_CAST(const SOCKADDR*, &pooledSocket->RemoteAddress), RemoteAddress))
            {
                BLORGFS_STAT_INC(ConnectionsPooled);
                CompletionRoutine(STATUS_SUCCESS, pooledSocket, TRUE, CompletionContext);
                return STATUS_PENDING;
            }

            BlorgCloseWskSocketAsync(pooledSocket);
        }
        else
        {
            KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
        }
    }

    PKSOCKET newSocket = ExAllocatePoolZero(NonPagedPoolNx, sizeof(KSOCKET), SOCKET_TAG);

    if (!newSocket)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    BlorgTlsInitializeConnectionState(&newSocket->Tls);

    RtlCopyMemory(&newSocket->RemoteAddress, RemoteAddress, SocketAddressLength(RemoteAddress));

    PKSOCKET_ASYNC_CONTEXT asyncContext = SocketAllocateAsyncContext(SocketConnectAsyncCompletionRoutine, CompletionContext);

    if (!asyncContext)
    {
        SocketFreeKSocket(newSocket);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    asyncContext->NewSocket = newSocket;
    asyncContext->Completion.Acquire = CompletionRoutine;

    SOCKADDR_STORAGE localAddress = { 0 };

    localAddress.ss_family = RemoteAddress->sa_family;

    SocketArmTimeout(asyncContext, SOCKET_CONNECT_TIMEOUT_MS);

    SocketWskProviderNpi.Dispatch->WskSocketConnect(
        SocketWskProviderNpi.Client,
        SOCK_STREAM,
        IPPROTO_TCP,
        C_CAST(PSOCKADDR, &localAddress),
        C_CAST(PSOCKADDR, RemoteAddress),
        0,
        NULL,
        NULL,
        NULL,
        NULL,
        NULL,
        asyncContext->Irp
    );

    return STATUS_PENDING;
}
