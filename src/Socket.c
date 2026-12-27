#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"

#define SOCKET_TAG 'kSPB'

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
static ULONG SocketMaxPoolSize = 64;

#define SOCKET_TLS_RECV_RECORDS_LARGE  16
#define SOCKET_TLS_RECV_RECORDS_MEDIUM 8
#define SOCKET_TLS_RECV_RECORDS_SMALL  4

#define SOCKET_TLS_RECORD_MAX_BYTES (5 + TLS_RECORD_CIPHERTEXT_MAX)

ULONG BlorgSocketTlsRecvCapacity = SOCKET_TLS_RECV_RECORDS_LARGE * SOCKET_TLS_RECORD_MAX_BYTES;

static NPAGED_LOOKASIDE_LIST SocketAsyncContextLookaside;

static IO_COMPLETION_ROUTINE SocketContextCompletionRoutine;
static IO_COMPLETION_ROUTINE SocketAsyncCompletionRoutine;
static KDEFERRED_ROUTINE SocketAsyncTimeoutDpc;
static IO_WORKITEM_ROUTINE SocketPrewarmStepWorker;
static IO_WORKITEM_ROUTINE SocketPrewarmHandshakeWorker;

static LONG SocketPrewarmRemaining;
static LONG SocketPrewarmInFlight;
static LONG SocketPrewarmShuttingDown;

static PIO_WORKITEM SocketPrewarmWorkItem;

static BOOLEAN SocketPrewarmPumpRunning;
static BOOLEAN SocketPrewarmPumpPending;

static NTSTATUS SocketCloseWskSocket(PKSOCKET Socket);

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

#define SOCKET_CONNECT_TIMEOUT_MS  4000
#define SOCKET_SEND_TIMEOUT_MS     15000
#define SOCKET_RECEIVE_TIMEOUT_MS  30000

static VOID SocketArmTimeout(
    PSOCKET_OP_TIMEOUT Timeout,
    PIRP Irp,
    PKDEFERRED_ROUTINE DpcRoutine,
    PVOID DpcContext,
    ULONG TimeoutMs
)
{
    Timeout->Irp = Irp;
    Timeout->RefCount = 2;
    Timeout->TimedOut = 0;

    KeInitializeTimer(&Timeout->Timer);
    KeInitializeDpc(&Timeout->Dpc, DpcRoutine, DpcContext);

    LARGE_INTEGER dueTime;
    dueTime.QuadPart = -C_CAST(LONGLONG, TimeoutMs) * 10 * 1000;

    KeSetTimer(&Timeout->Timer, dueTime, &Timeout->Dpc);
}

static NTSTATUS SocketDisarmTimeout(PSOCKET_OP_TIMEOUT Timeout, NTSTATUS Status)
{
    if (KeCancelTimer(&Timeout->Timer))
    {
        InterlockedDecrement(&Timeout->RefCount);
    }

    if (ReadNoFence(&Timeout->TimedOut) && (STATUS_CANCELLED == Status))
    {
        return STATUS_IO_TIMEOUT;
    }

    return Status;
}

static BOOLEAN SocketReleaseTimeoutRef(PSOCKET_OP_TIMEOUT Timeout)
{
    return 0 == InterlockedDecrement(&Timeout->RefCount);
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

static PKSOCKET_ASYNC_CONTEXT SocketAllocateAsyncContext(
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
)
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

    asyncContext->CompletionRoutine = CompletionRoutine;
    asyncContext->CompletionContext = CompletionContext;
    asyncContext->Mdl = NULL;

    IoSetCompletionRoutine(
        asyncContext->Irp,
        &SocketAsyncCompletionRoutine,
        asyncContext,
        TRUE,
        TRUE,
        TRUE
    );

    return asyncContext;
}

static VOID SocketAsyncTimeoutDpc(PKDPC Dpc, PVOID Context, PVOID SystemArgument1, PVOID SystemArgument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;

    if (!asyncContext)
    {
        return;
    }

    BLORGFS_STAT_INC(SocketTimeouts);

    InterlockedExchange(&asyncContext->Timeout.TimedOut, 1);
    IoCancelIrp(asyncContext->Timeout.Irp);

    if (SocketReleaseTimeoutRef(&asyncContext->Timeout))
    {
        IoFreeIrp(asyncContext->Irp);
        ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, asyncContext);
    }
}

static NTSTATUS SocketAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_ASYNC_CONTEXT asyncContext = Context;

    if (!asyncContext)
    {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS status = SocketDisarmTimeout(&asyncContext->Timeout, Irp->IoStatus.Status);
    ULONG_PTR bytesTransferred = Irp->IoStatus.Information;

    if (asyncContext->Mdl)
    {
        MmUnlockPages(asyncContext->Mdl);
        IoFreeMdl(asyncContext->Mdl);
        asyncContext->Mdl = NULL;
    }

    if (asyncContext->CompletionRoutine)
    {
        asyncContext->CompletionRoutine(status, bytesTransferred, asyncContext->CompletionContext);
    }

    if (SocketReleaseTimeoutRef(&asyncContext->Timeout))
    {
        IoFreeIrp(asyncContext->Irp);
        ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, asyncContext);
    }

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
    SocketPrewarmShuttingDown = 0;
    SocketPrewarmWorkItem = NULL;
    SocketPrewarmPumpRunning = FALSE;
    SocketPrewarmPumpPending = FALSE;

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

VOID BlorgCleanupWskClient(VOID)
{
    BlorgCleanupWskSocketPool();
    WskReleaseProviderNPI(&SocketWskRegistration);
    WskDeregister(&SocketWskRegistration);
    ExDeleteNPagedLookasideList(&SocketAsyncContextLookaside);
}

VOID BlorgDrainWskSocketPrewarm(VOID)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
    SocketPrewarmShuttingDown = TRUE;
    SocketPrewarmRemaining = 0;
    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    LARGE_INTEGER prewarmInterval = { .QuadPart = -10LL * 10 * 1000 };

    while (ReadNoFence(&SocketPrewarmInFlight))
    {
        KeDelayExecutionThread(KernelMode, FALSE, &prewarmInterval);
    }

    if (SocketPrewarmWorkItem)
    {
        IoFreeWorkItem(SocketPrewarmWorkItem);
        SocketPrewarmWorkItem = NULL;
    }
}

VOID BlorgCleanupWskSocketPool(VOID)
{
    KIRQL oldIrql;

    BlorgDrainWskSocketPrewarm();

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    while (!IsListEmpty(&SocketPool.List))
    {
        PLIST_ENTRY listEntry = RemoveHeadList(&SocketPool.List);
        SocketPool.Count--;
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

        PKSOCKET socket = CONTAINING_RECORD(listEntry, KSOCKET, PoolEntry);
        SocketCloseWskSocket(socket);

        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
    }

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
}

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

VOID BlorgFreeWskAddrInfo(PADDRINFOEXW AddrInfo)
{
    SocketWskProviderNpi.Dispatch->WskFreeAddressInfo(
        SocketWskProviderNpi.Client,
        AddrInfo
    );
}

static NTSTATUS SocketCloseWskSocket(PKSOCKET Socket)
{
    KSOCKET_CONTEXT socketContext;

    NTSTATUS result = SocketInitializeContext(&socketContext);

    if (!NT_SUCCESS(result))
    {
        SocketFreeKSocket(Socket);
        return result;
    }

    result = Socket->WskConnectionDispatch->WskCloseSocket(
        Socket->WskSocket,
        socketContext.Irp
    );

    SocketWaitForContextCompletion(&socketContext, &result);

    SocketFreeContext(&socketContext);

    SocketFreeKSocket(Socket);

    return result;
}

typedef struct _KSOCKET_CLOSE_ASYNC_CONTEXT
{
    PIRP Irp;
    PKSOCKET Socket;
} KSOCKET_CLOSE_ASYNC_CONTEXT, * PKSOCKET_CLOSE_ASYNC_CONTEXT;

static IO_COMPLETION_ROUTINE SocketCloseAsyncCompletionRoutine;

static NTSTATUS SocketCloseAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    PKSOCKET_CLOSE_ASYNC_CONTEXT closeCtx = Context;

    if (!closeCtx)
    {
        return STATUS_INVALID_PARAMETER;
    }

    IoFreeIrp(closeCtx->Irp);

    SocketFreeKSocket(closeCtx->Socket);
    ExFreePool(closeCtx);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PKSOCKET_CLOSE_ASYNC_CONTEXT closeCtx = ExAllocatePoolZero(
        NonPagedPoolNx,
        sizeof(KSOCKET_CLOSE_ASYNC_CONTEXT),
        SOCKET_TAG
    );

    if (!closeCtx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    closeCtx->Irp = IoAllocateIrp(1, FALSE);

    if (!closeCtx->Irp)
    {
        ExFreePool(closeCtx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    closeCtx->Socket = Socket;

    IoSetCompletionRoutine(
        closeCtx->Irp,
        &SocketCloseAsyncCompletionRoutine,
        closeCtx,
        TRUE,
        TRUE,
        TRUE
    );

    Socket->WskConnectionDispatch->WskCloseSocket(
        Socket->WskSocket,
        closeCtx->Irp
    );

    return STATUS_PENDING;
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

static VOID SocketPrewarmPump(VOID);

static SOCKADDR_STORAGE SocketPrewarmAddress;

ULONG BlorgPrewarmRemainingForDiagnostics(VOID)
{
    return C_CAST(ULONG, ReadNoFence(&SocketPrewarmRemaining));
}

static VOID SocketPrewarmStepAccount(VOID)
{
    KIRQL oldIrql;
    BOOLEAN chain = FALSE;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    --SocketPrewarmInFlight;

    if (!SocketPrewarmShuttingDown && 0 < SocketPrewarmRemaining)
    {
        SocketPrewarmRemaining--;
        chain = (0 < SocketPrewarmRemaining);
    }

    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    if (chain)
    {
        SocketPrewarmPump();
    }
}

static VOID SocketPrewarmStepWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    SocketPrewarmStepAccount();
}

static VOID SocketPrewarmStepFinish(VOID)
{
    if (PASSIVE_LEVEL < KeGetCurrentIrql())
    {
        IoQueueWorkItem(SocketPrewarmWorkItem, SocketPrewarmStepWorker, DelayedWorkQueue, NULL);
        return;
    }

    SocketPrewarmStepAccount();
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

static VOID SocketPrewarmPump(VOID)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
    SocketPrewarmPumpPending = TRUE;
    KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

    for (;;)
    {
        BOOLEAN run = FALSE;

        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

        if (!SocketPrewarmPumpRunning)
        {
            SocketPrewarmPumpRunning = TRUE;
            run = TRUE;
        }

        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

        if (!run)
        {
            return;
        }

        for (;;)
        {
            BOOLEAN more = FALSE;

            KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
            more = SocketPrewarmPumpPending;
            SocketPrewarmPumpPending = FALSE;
            KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

            if (!more)
            {
                break;
            }

            KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

            BOOLEAN latched = C_CAST(BOOLEAN, SocketPrewarmShuttingDown);

            if (!latched)
            {
                ++SocketPrewarmInFlight;
            }

            KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

            if (latched)
            {
                break;
            }

            NTSTATUS status = BlorgAcquireReusableWskSocketAsync(
                C_CAST(const SOCKADDR*, &SocketPrewarmAddress),
                TRUE,
                SocketPrewarmStepComplete,
                NULL);

            if (STATUS_PENDING != status)
            {
                KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
                --SocketPrewarmInFlight;
                SocketPrewarmRemaining = 0;
                KeReleaseSpinLock(&SocketPool.Lock, oldIrql);
                break;
            }
        }

        KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);
        SocketPrewarmPumpRunning = FALSE;
        BOOLEAN pending = SocketPrewarmPumpPending;
        KeReleaseSpinLock(&SocketPool.Lock, oldIrql);

        if (!pending)
        {
            return;
        }
    }
}

VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count)
{
    if (!RemoteAddress || 0 == Count)
    {
        return;
    }

    ULONG addressLength = (AF_INET6 == RemoteAddress->sa_family)
        ? C_CAST(ULONG, sizeof(SOCKADDR_IN6))
        : C_CAST(ULONG, sizeof(SOCKADDR_IN));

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

    SocketPrewarmPump();
}

NTSTATUS BlorgReleaseReusableWskSocket(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&SocketPool.Lock, &oldIrql);

    if (SocketPool.Count >= SocketMaxPoolSize)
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

NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return BlorgSendRecvWskAsync(Socket, C_CAST(PVOID, Buffer), Length, Flags, TRUE, CompletionRoutine, CompletionContext);
}

NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return BlorgSendRecvWskAsync(Socket, Buffer, Length, Flags, FALSE, CompletionRoutine, CompletionContext);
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
    PKSOCKET_ASYNC_CONTEXT asyncContext = SocketAllocateAsyncContext(CompletionRoutine, CompletionContext);

    if (!asyncContext)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WSK_BUF wskBuffer =
    {
        .Offset = Offset,
        .Length = Length,
        .Mdl = Mdl
    };

    SocketArmTimeout(
        &asyncContext->Timeout,
        asyncContext->Irp,
        SocketAsyncTimeoutDpc,
        asyncContext,
        SOCKET_RECEIVE_TIMEOUT_MS);

    Socket->WskConnectionDispatch->WskReceive(
        Socket->WskSocket,
        &wskBuffer,
        Flags,
        asyncContext->Irp
    );

    return STATUS_PENDING;
}

NTSTATUS BlorgSendRecvWskAsync(
    PKSOCKET Socket,
    PVOID Buffer,
    ULONG Length,
    ULONG Flags,
    BOOLEAN Send,
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
)
{
    PKSOCKET_ASYNC_CONTEXT asyncContext = SocketAllocateAsyncContext(CompletionRoutine, CompletionContext);

    if (!asyncContext)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    asyncContext->Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, NULL);

    if (!asyncContext->Mdl)
    {
        IoFreeIrp(asyncContext->Irp);
        ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, asyncContext);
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
        IoFreeIrp(asyncContext->Irp);
        ExFreeToNPagedLookasideList(&SocketAsyncContextLookaside, asyncContext);
        return exceptionCode;
    }

    WSK_BUF wskBuffer =
    {
        .Offset = 0,
        .Length = Length,
        .Mdl = asyncContext->Mdl
    };

    SocketArmTimeout(
        &asyncContext->Timeout,
        asyncContext->Irp,
        SocketAsyncTimeoutDpc,
        asyncContext,
        Send ? SOCKET_SEND_TIMEOUT_MS : SOCKET_RECEIVE_TIMEOUT_MS);

    if (Send)
    {
        Socket->WskConnectionDispatch->WskSend(
            Socket->WskSocket,
            &wskBuffer,
            Flags,
            asyncContext->Irp
        );
    }
    else
    {
        Socket->WskConnectionDispatch->WskReceive(
            Socket->WskSocket,
            &wskBuffer,
            Flags,
            asyncContext->Irp
        );
    }

    return STATUS_PENDING;
}

typedef struct _KSOCKET_CONNECT_ASYNC_CONTEXT
{
    PIRP Irp;
    PKSOCKET NewSocket;
    SOCKADDR_STORAGE RemoteAddress;
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine;
    PVOID CompletionContext;
    SOCKET_OP_TIMEOUT Timeout;
} KSOCKET_CONNECT_ASYNC_CONTEXT, * PKSOCKET_CONNECT_ASYNC_CONTEXT;

static IO_COMPLETION_ROUTINE SocketConnectAsyncCompletionRoutine;
static KDEFERRED_ROUTINE SocketConnectTimeoutDpc;

static VOID SocketConnectTimeoutDpc(PKDPC Dpc, PVOID Context, PVOID SystemArgument1, PVOID SystemArgument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PKSOCKET_CONNECT_ASYNC_CONTEXT connectCtx = Context;

    if (!connectCtx)
    {
        return;
    }

    BLORGFS_STAT_INC(SocketTimeouts);

    InterlockedExchange(&connectCtx->Timeout.TimedOut, 1);
    IoCancelIrp(connectCtx->Timeout.Irp);

    if (SocketReleaseTimeoutRef(&connectCtx->Timeout))
    {
        IoFreeIrp(connectCtx->Irp);
        ExFreePool(connectCtx);
    }
}

static NTSTATUS SocketConnectAsyncCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PKSOCKET_CONNECT_ASYNC_CONTEXT connectCtx = Context;

    if (!connectCtx)
    {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS status = SocketDisarmTimeout(&connectCtx->Timeout, Irp->IoStatus.Status);

    if (NT_SUCCESS(status))
    {
        connectCtx->NewSocket->WskSocket = C_CAST(PWSK_SOCKET, Irp->IoStatus.Information);
        connectCtx->NewSocket->WskDispatch = C_CAST(PVOID, connectCtx->NewSocket->WskSocket->Dispatch);

        RtlCopyMemory(
            &connectCtx->NewSocket->RemoteAddress,
            &connectCtx->RemoteAddress,
            (connectCtx->RemoteAddress.ss_family == AF_INET6) ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN)
        );

        BLORGFS_STAT_INC(ConnectionsFresh);
        connectCtx->CompletionRoutine(STATUS_SUCCESS, connectCtx->NewSocket, FALSE, connectCtx->CompletionContext);
    }
    else
    {
        BLORGFS_STAT_INC(ConnectionsFailed);
        ExFreePool(connectCtx->NewSocket);
        connectCtx->CompletionRoutine(status, NULL, FALSE, connectCtx->CompletionContext);
    }

    if (SocketReleaseTimeoutRef(&connectCtx->Timeout))
    {
        IoFreeIrp(connectCtx->Irp);
        ExFreePool(connectCtx);
    }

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
            RtlZeroMemory(&pooledSocket->PoolEntry, sizeof(pooledSocket->PoolEntry));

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

    PKSOCKET_CONNECT_ASYNC_CONTEXT connectCtx = ExAllocatePoolZero(
        NonPagedPoolNx,
        sizeof(KSOCKET_CONNECT_ASYNC_CONTEXT),
        SOCKET_TAG
    );

    if (!connectCtx)
    {
        ExFreePool(newSocket);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    connectCtx->Irp = IoAllocateIrp(1, FALSE);

    if (!connectCtx->Irp)
    {
        ExFreePool(connectCtx);
        ExFreePool(newSocket);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    connectCtx->NewSocket = newSocket;
    connectCtx->CompletionRoutine = CompletionRoutine;
    connectCtx->CompletionContext = CompletionContext;

    RtlCopyMemory(
        &connectCtx->RemoteAddress,
        RemoteAddress,
        (RemoteAddress->sa_family == AF_INET6) ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN)
    );

    IoSetCompletionRoutine(
        connectCtx->Irp,
        &SocketConnectAsyncCompletionRoutine,
        connectCtx,
        TRUE,
        TRUE,
        TRUE
    );

    SOCKADDR_STORAGE localAddress = { 0 };

    localAddress.ss_family = RemoteAddress->sa_family;

    SocketArmTimeout(
        &connectCtx->Timeout,
        connectCtx->Irp,
        SocketConnectTimeoutDpc,
        connectCtx,
        SOCKET_CONNECT_TIMEOUT_MS);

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
        connectCtx->Irp
    );

    return STATUS_PENDING;
}
