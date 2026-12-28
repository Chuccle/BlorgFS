#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"
#include "TlsRecord.h"

#define SOCKET_TAG 'kSPB'

#define SOCKET_TICKS(Milliseconds) C_CAST(ULONG64, (Milliseconds) * 10000ull)

// Leaves time to issue the IRP before the timer can cancel it.
#define SOCKET_MIN_RECEIVE_MS 1000

static WSK_REGISTRATION SocketWskRegistration;
static WSK_PROVIDER_NPI SocketWskProviderNpi;

typedef struct _SOCKET_POOL_STATE
{
    KSPIN_LOCK Lock;
    LIST_ENTRY List;
    ULONG      Count;
} SOCKET_POOL_STATE;

static SOCKET_POOL_STATE SocketPool;

// At least the peak number of concurrent requests, or the surplus reconnects
// for ever.
#define SOCKET_MAX_POOL_SIZE 64

typedef struct _KSOCKET_CONTEXT
{
    PIRP Irp;
    KEVENT CompletionEvent;
} KSOCKET_CONTEXT, * PKSOCKET_CONTEXT;

// If the timer expired, the DPC and the completion routine each use this once;
// the second frees it.
typedef struct _KSOCKET_ASYNC_CONTEXT
{
    PIRP Irp;

    PMDL Mdl;

    PKSOCKET NewSocket;

    union
    {
        PKSOCKET_COMPLETION_ROUTINE Transfer;
        PKSOCKET_ACQUIRE_COMPLETION_ROUTINE Acquire;
    } Completion;

    PVOID CompletionContext;

    KTIMER Timer;
    KDPC Dpc;
    BOOLEAN OneDone;
} KSOCKET_ASYNC_CONTEXT, * PKSOCKET_ASYNC_CONTEXT;

static NPAGED_LOOKASIDE_LIST SocketAsyncContextLookaside;

static IO_COMPLETION_ROUTINE SocketContextCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketAsyncCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketConnectAsyncCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketCloseAsyncCompletionRoutine;
static KDEFERRED_ROUTINE SocketAsyncTimeoutDpc;
static IO_WORKITEM_ROUTINE SocketPrewarmStepWorker;
static IO_WORKITEM_ROUTINE SocketPrewarmHandshakeWorker;

static LONG SocketPrewarmRemaining;
static LONG SocketPrewarmInFlight;
static BOOLEAN SocketPrewarmShuttingDown;
static BOOLEAN SocketPrewarmPumpRunning;

static PIO_WORKITEM SocketPrewarmWorkItem;

static VOID SocketCloseWskSocket(PKSOCKET Socket);

static VOID SocketFreeKSocket(PKSOCKET Socket)
{
    BlorgTlsDestroyConnectionState(&Socket->Tls);
    BlorgTlsFreeRecvBuffer(Socket);
    IoFreeIrp(Socket->CloseIrp);

    ExFreePool(Socket);
}

static const WSK_CLIENT_DISPATCH WskAppDispatch =
{
    MAKE_WSK_VERSION(1,0),
    0,
    NULL
};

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

static VOID SocketFreeContext(PKSOCKET_CONTEXT SocketContext)
{
    IoFreeIrp(SocketContext->Irp);
}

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
    asyncContext->OneDone = FALSE;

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

static VOID SocketReleaseExpiredContext(PKSOCKET_ASYNC_CONTEXT AsyncContext)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    const BOOLEAN last = AsyncContext->OneDone;
    AsyncContext->OneDone = TRUE;

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    if (last)
    {
        SocketFreeAsyncContext(AsyncContext);
    }
}

// Armed before the operation is issued, so its completion cannot miss it.
static VOID SocketArmTimeout(PKSOCKET_ASYNC_CONTEXT AsyncContext, ULONG64 Timeout)
{
    LARGE_INTEGER dueTime;
    dueTime.QuadPart = -C_CAST(LONGLONG, Timeout);

    KeSetTimer(&AsyncContext->Timer, dueTime, &AsyncContext->Dpc);
}

static NTSTATUS SocketEndAsyncContext(PKSOCKET_ASYNC_CONTEXT AsyncContext, NTSTATUS Status)
{
    if (KeCancelTimer(&AsyncContext->Timer))
    {
        SocketFreeAsyncContext(AsyncContext);
        return Status;
    }

    SocketReleaseExpiredContext(AsyncContext);

    return (STATUS_CANCELLED == Status) ? STATUS_IO_TIMEOUT : Status;
}

static VOID SocketAsyncTimeoutDpc(PKDPC Dpc, PVOID Context, PVOID SystemArgument1, PVOID SystemArgument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;

    BLORGFS_STAT_INC(SocketTimeouts);

    IoCancelIrp(asyncContext->Irp);

    SocketReleaseExpiredContext(asyncContext);
}

// The callback comes last: it can end the last request teardown waits for.
static NTSTATUS SocketAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;
    ULONG_PTR information = Irp->IoStatus.Information;
    PKSOCKET_COMPLETION_ROUTINE completionRoutine = asyncContext->Completion.Transfer;
    PVOID completionContext = asyncContext->CompletionContext;

    if (asyncContext->Mdl)
    {
        MmUnlockPages(asyncContext->Mdl);
        IoFreeMdl(asyncContext->Mdl);
    }

    const NTSTATUS status = SocketEndAsyncContext(asyncContext, Irp->IoStatus.Status);

    completionRoutine(status, information, completionContext);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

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

    BlorgInitialiseTlsRecord();

    return STATUS_SUCCESS;
}

// After the HTTP drain, so the pool has no other user and needs no lock.
// A late watchdog DPC still uses the lookaside, so DPCs are flushed first.
VOID BlorgCleanupWskClient(VOID)
{
    BlorgDrainWskSocketPrewarm();

    while (!IsListEmpty(&SocketPool.List))
    {
        SocketCloseWskSocket(CONTAINING_RECORD(RemoveHeadList(&SocketPool.List), KSOCKET, PoolEntry));
    }

    WskReleaseProviderNPI(&SocketWskRegistration);
    WskDeregister(&SocketWskRegistration);
    KeFlushQueuedDpcs();
    ExDeleteNPagedLookasideList(&SocketAsyncContextLookaside);
}

// Before the pool is drained: a step in flight may still put a socket in it.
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

// WSK answers in paged memory, and requests are built at DISPATCH_LEVEL.
NTSTATUS BlorgResolveWskAddress(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PSOCKADDR_STORAGE RemoteAddress)
{
    KSOCKET_CONTEXT socketContext;
    PADDRINFOEXW addrInfo = NULL;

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
        &addrInfo,
        NULL,
        NULL,
        socketContext.Irp
    );

    SocketWaitForContextCompletion(&socketContext, &result);

    SocketFreeContext(&socketContext);

    if (NT_SUCCESS(result))
    {
        RtlCopyMemory(RemoteAddress, addrInfo->ai_addr, min(addrInfo->ai_addrlen, sizeof(*RemoteAddress)));

        SocketWskProviderNpi.Dispatch->WskFreeAddressInfo(SocketWskProviderNpi.Client, addrInfo);
    }

    return result;
}

static VOID SocketCloseWskSocket(PKSOCKET Socket)
{
    KEVENT closed;

    KeInitializeEvent(&closed, NotificationEvent, FALSE);
    IoSetCompletionRoutine(Socket->CloseIrp, SocketContextCompletionRoutine, &closed, TRUE, TRUE, TRUE);

    if (STATUS_PENDING == Socket->WskDispatch->WskCloseSocket(Socket->WskSocket, Socket->CloseIrp))
    {
        KeWaitForSingleObject(&closed, Executive, KernelMode, FALSE, NULL);
    }

    SocketFreeKSocket(Socket);
}

static NTSTATUS SocketCloseAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    SocketFreeKSocket(C_CAST(PKSOCKET, Context));

    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    IoSetCompletionRoutine(Socket->CloseIrp, SocketCloseAsyncCompletionRoutine, Socket, TRUE, TRUE, TRUE);

    Socket->WskDispatch->WskCloseSocket(Socket->WskSocket, Socket->CloseIrp);

    return STATUS_PENDING;
}

static SIZE_T SocketAddressLength(const SOCKADDR* Address)
{
    return (AF_INET6 == Address->sa_family) ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN);
}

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

// One at a time: a burst of connects drops SYNs.
static VOID SocketPrewarmPump(LONG StepsFinished);

static SOCKADDR_STORAGE SocketPrewarmAddress;

static VOID SocketPrewarmStepWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    SocketPrewarmPump(1);
}

// WskSocketConnect reaches pageable code.
static VOID SocketPrewarmStepFinish(VOID)
{
    if (PASSIVE_LEVEL < KeGetCurrentIrql())
    {
        IoQueueWorkItem(SocketPrewarmWorkItem, SocketPrewarmStepWorker, DelayedWorkQueue, NULL);
        return;
    }

    SocketPrewarmPump(1);
}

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

static VOID SocketPrewarmHandshakeWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    BlorgTlsStartHandshakeAsync(C_CAST(PKSOCKET, Context), SocketPrewarmHandshakeComplete, Context);
}

// Handshaken before pooling: the server drops a silent client. The socket is
// pooled before the step is counted finished.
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

// Called once, by DriverEntry: no step runs before the pump starts one, so no
// lock is needed. Only the family's size is readable.
VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count)
{
    if (!RemoteAddress || 0 == Count)
    {
        return;
    }

    SocketPrewarmWorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

    if (!SocketPrewarmWorkItem)
    {
        return;
    }

    RtlCopyMemory(&SocketPrewarmAddress, RemoteAddress, SocketAddressLength(RemoteAddress));
    SocketPrewarmRemaining = C_CAST(LONG, Count);

    SocketPrewarmPump(0);
}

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

VOID BlorgStartWskReceiveDeadline(PKSOCKET Socket)
{
    Socket->ReceiveDeadline = KeQueryInterruptTime() + SOCKET_TICKS(SOCKET_RECEIVE_TIMEOUT_MS);
}

// Zero once the deadline has passed.
static ULONG64 SocketReceiveTimeLeft(const KSOCKET* Socket)
{
    const ULONG64 now = KeQueryInterruptTime();

    return (now >= Socket->ReceiveDeadline)
        ? 0
        : max(Socket->ReceiveDeadline - now, SOCKET_TICKS(SOCKET_MIN_RECEIVE_MS));
}

static NTSTATUS SocketIssueTransfer(PKSOCKET Socket, PKSOCKET_ASYNC_CONTEXT AsyncContext, PWSK_BUF Buffer, ULONG Flags, ULONG64 Timeout, BOOLEAN Send)
{
    SocketArmTimeout(AsyncContext, Timeout);

    if (Send)
    {
        Socket->WskDispatch->WskSend(Socket->WskSocket, Buffer, Flags, AsyncContext->Irp);
    }
    else
    {
        Socket->WskDispatch->WskReceive(Socket->WskSocket, Buffer, Flags, AsyncContext->Irp);
    }

    return STATUS_PENDING;
}

// Only STATUS_PENDING means CompletionRoutine will run.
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
    const ULONG64 timeout = Send ? SOCKET_TICKS(SOCKET_SEND_TIMEOUT_MS) : SocketReceiveTimeLeft(Socket);

    if (0 == timeout)
    {
        return STATUS_IO_TIMEOUT;
    }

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

    return SocketIssueTransfer(Socket, asyncContext, &wskBuffer, Flags, timeout, Send);
}

NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return SocketTransferBuffer(Socket, C_CAST(PVOID, Buffer), Length, Flags, TRUE, CompletionRoutine, CompletionContext);
}

NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return SocketTransferBuffer(Socket, Buffer, Length, Flags, FALSE, CompletionRoutine, CompletionContext);
}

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
    const ULONG64 timeout = SocketReceiveTimeLeft(Socket);

    if (0 == timeout)
    {
        return STATUS_IO_TIMEOUT;
    }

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

    return SocketIssueTransfer(Socket, asyncContext, &wskBuffer, Flags, timeout, FALSE);
}

static NTSTATUS SocketConnectAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;
    PKSOCKET newSocket = asyncContext->NewSocket;
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE completionRoutine = asyncContext->Completion.Acquire;
    PVOID completionContext = asyncContext->CompletionContext;
    const ULONG_PTR information = Irp->IoStatus.Information;
    const NTSTATUS status = SocketEndAsyncContext(asyncContext, Irp->IoStatus.Status);

    if (NT_SUCCESS(status))
    {
        newSocket->WskSocket = C_CAST(PWSK_SOCKET, information);
        newSocket->WskDispatch = newSocket->WskSocket->Dispatch;

        BLORGFS_STAT_INC(ConnectionsFresh);
    }
    else
    {
        BLORGFS_STAT_INC(ConnectionsFailed);
        SocketFreeKSocket(newSocket);
        newSocket = NULL;
    }

    completionRoutine(status, newSocket, FALSE, completionContext);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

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

    if (DISPATCH_LEVEL <= KeGetCurrentIrql())
    {
        return STATUS_RETRY;
    }

    PKSOCKET newSocket = ExAllocatePoolZero(NonPagedPoolNx, sizeof(KSOCKET), SOCKET_TAG);

    if (!newSocket)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    newSocket->CloseIrp = IoAllocateIrp(1, FALSE);

    if (!newSocket->CloseIrp)
    {
        ExFreePool(newSocket);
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

    SocketArmTimeout(asyncContext, SOCKET_TICKS(SOCKET_CONNECT_TIMEOUT_MS));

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
