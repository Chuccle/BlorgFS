#define BLORGFS_SHIM_INTERNAL

#include "SandboxSocket.h"

ULONG BlorgSocketTlsRecvCapacity = 16 * (5 + TLS_RECORD_CIPHERTEXT_MAX);

static const SANDBOX_STEP* ScriptSteps = NULL;
static SIZE_T ScriptStepCount = 0;

static ULONG SocketsCreated = 0;
static ULONG SocketsClosed = 0;
static ULONG SocketsPooled = 0;
static ULONG SocketsLive = 0;
static ULONG AcquireFailuresPending = 0;
static NTSTATUS AcquireFailureStatus = STATUS_CONNECTION_DISCONNECTED;

static SANDBOX_PEER LastPeer;

static PKSOCKET PooledSocket = NULL;

typedef struct _SANDBOX_SOCKET_STATE
{
    PKSOCKET Socket;
    SANDBOX_PEER* Peer;
    BOOLEAN Closed;
    BOOLEAN Pooled;
    struct _SANDBOX_SOCKET_STATE* Next;
} SANDBOX_SOCKET_STATE;

static SANDBOX_SOCKET_STATE* SocketStates = NULL;

static SANDBOX_SOCKET_STATE* SocketState(PKSOCKET Socket)
{
    for (SANDBOX_SOCKET_STATE* state = SocketStates; state; state = state->Next)
    {
        if (state->Socket == Socket)
        {
            return state;
        }
    }

    SANDBOX_SOCKET_STATE* state = (SANDBOX_SOCKET_STATE*)calloc(1, sizeof(SANDBOX_SOCKET_STATE));

    if (state)
    {
        state->Socket = Socket;
        state->Next = SocketStates;
        SocketStates = state;
    }

    return state;
}

static VOID SocketStateForget(PKSOCKET Socket)
{
    SANDBOX_SOCKET_STATE** link = &SocketStates;

    while (*link)
    {
        if ((*link)->Socket == Socket)
        {
            SANDBOX_SOCKET_STATE* dead = *link;
            *link = dead->Next;
            free(dead);
            return;
        }

        link = &(*link)->Next;
    }
}

typedef struct _SANDBOX_DEFERRED
{
    PKSOCKET_COMPLETION_ROUTINE Routine;
    PVOID Context;
    NTSTATUS Status;
    SIZE_T Bytes;
    struct _SANDBOX_DEFERRED* Next;
} SANDBOX_DEFERRED;

static SANDBOX_DEFERRED* DeferredHead = NULL;
static SANDBOX_DEFERRED* DeferredTail = NULL;

typedef struct _SANDBOX_ACQUIRE_DEFERRED
{
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE Routine;
    PVOID Context;
    NTSTATUS Status;
    PKSOCKET Socket;
    BOOLEAN Reused;
    struct _SANDBOX_ACQUIRE_DEFERRED* Next;
} SANDBOX_ACQUIRE_DEFERRED;

static SANDBOX_ACQUIRE_DEFERRED* AcquireDeferredHead = NULL;

typedef struct _SANDBOX_PARKED
{
    PKSOCKET Socket;
    unsigned char* Destination;
    ULONG Length;
    ULONG Flags;
    PKSOCKET_COMPLETION_ROUTINE Routine;
    PVOID Context;
    struct _SANDBOX_PARKED* Next;
} SANDBOX_PARKED;

static SANDBOX_PARKED* ParkedHead = NULL;

VOID SandboxSetPeerScript(const SANDBOX_STEP* Steps, SIZE_T StepCount)
{
    ScriptSteps = Steps;
    ScriptStepCount = StepCount;
}

VOID SandboxFailNextAcquires(ULONG Count)
{
    SandboxFailNextAcquiresWith(Count, STATUS_CONNECTION_DISCONNECTED);
}

VOID SandboxFailNextAcquiresWith(ULONG Count, NTSTATUS Status)
{
    AcquireFailuresPending = Count;
    AcquireFailureStatus = Status;
}

ULONG SandboxSocketsCreated(VOID) { return SocketsCreated; }
ULONG SandboxSocketsClosed(VOID) { return SocketsClosed; }
ULONG SandboxSocketsPooled(VOID) { return SocketsPooled; }
ULONG SandboxSocketsLive(VOID) { return SocketsLive; }

const unsigned char* SandboxLastRequest(SIZE_T* Length)
{
    if (Length)
    {
        *Length = LastPeer.SentLength;
    }

    return LastPeer.SentBuffer;
}

VOID SandboxSocketsReset(VOID)
{
    SocketsCreated = 0;
    SocketsClosed = 0;
    SocketsPooled = 0;
    SocketsLive = 0;
    AcquireFailuresPending = 0;
    AcquireFailureStatus = STATUS_CONNECTION_DISCONNECTED;

    memset(&LastPeer, 0, sizeof(LastPeer));

    while (DeferredHead)
    {
        SANDBOX_DEFERRED* next = DeferredHead->Next;
        free(DeferredHead);
        DeferredHead = next;
    }

    DeferredTail = NULL;

    while (ParkedHead)
    {
        SANDBOX_PARKED* next = ParkedHead->Next;
        free(ParkedHead);
        ParkedHead = next;
    }

    while (AcquireDeferredHead)
    {
        SANDBOX_ACQUIRE_DEFERRED* next = AcquireDeferredHead->Next;
        free(AcquireDeferredHead);
        AcquireDeferredHead = next;
    }

    if (PooledSocket)
    {
        free(SocketState(PooledSocket)->Peer);
        SocketStateForget(PooledSocket);
        free(PooledSocket);
        PooledSocket = NULL;
    }
}

static VOID QueueDeferred(PKSOCKET_COMPLETION_ROUTINE Routine, PVOID Context, NTSTATUS Status, SIZE_T Bytes)
{
    SANDBOX_DEFERRED* node = (SANDBOX_DEFERRED*)calloc(1, sizeof(SANDBOX_DEFERRED));

    node->Routine = Routine;
    node->Context = Context;
    node->Status = Status;
    node->Bytes = Bytes;

    if (DeferredTail)
    {
        DeferredTail->Next = node;
    }
    else
    {
        DeferredHead = node;
    }

    DeferredTail = node;
}

VOID SandboxDrainCompletions(VOID)
{
    for (;;)
    {
        while (AcquireDeferredHead)
        {
            SANDBOX_ACQUIRE_DEFERRED* node = AcquireDeferredHead;
            AcquireDeferredHead = node->Next;

            KIRQL saved = KmGetIrql();
            KmSetIrql(DISPATCH_LEVEL);

            node->Routine(node->Status, node->Socket, node->Reused, node->Context);

            KmSetIrql(saved);
            free(node);
        }

        if (!DeferredHead)
        {
            return;
        }

        SANDBOX_DEFERRED* node = DeferredHead;
        DeferredHead = node->Next;

        if (!DeferredHead)
        {
            DeferredTail = NULL;
        }

        KIRQL saved = KmGetIrql();
        KmSetIrql(DISPATCH_LEVEL);

        node->Routine(node->Status, (ULONG_PTR)node->Bytes, node->Context);

        KmSetIrql(saved);
        free(node);
    }
}

NTSTATUS BlorgEnsureTlsRecvBuffer(PKSOCKET Socket)
{
    if (Socket->TlsRecvMdl)
    {
        return STATUS_SUCCESS;
    }

    if (!Socket->TlsRecvBuffer)
    {
        Socket->TlsRecvBuffer = (PUCHAR)ExAllocatePoolUninitialized(NonPagedPoolNx, BlorgSocketTlsRecvCapacity, 'TSKS');

        if (!Socket->TlsRecvBuffer)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (!Socket->TlsPlaintextScratch)
    {
        Socket->TlsPlaintextScratch = (PUCHAR)ExAllocatePoolUninitialized(NonPagedPoolNx, TLS_RECORD_CIPHERTEXT_MAX, 'TSKS');

        if (!Socket->TlsPlaintextScratch)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    Socket->TlsRecvMdl = ShimCreateMdl(Socket->TlsRecvBuffer, BlorgSocketTlsRecvCapacity);

    if (!Socket->TlsRecvMdl)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return STATUS_SUCCESS;
}

NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    (void)Flags;

    SANDBOX_PEER* peer = SocketState(Socket)->Peer;

    SIZE_T room = sizeof(peer->SentBuffer) - peer->SentLength;
    SIZE_T copy = (Length < room) ? Length : room;

    memcpy(peer->SentBuffer + peer->SentLength, Buffer, copy);
    peer->SentLength += copy;

    memcpy(&LastPeer, peer, sizeof(LastPeer));

    CompletionRoutine(STATUS_SUCCESS, Length, CompletionContext);

    return STATUS_PENDING;
}

static NTSTATUS SandboxConsume(
    SANDBOX_PEER* Peer,
    unsigned char* Destination,
    ULONG Length,
    BOOLEAN WaitAll,
    SIZE_T* BytesOut,
    BOOLEAN* InlineOut)
{
    SIZE_T produced = 0;

    *InlineOut = TRUE;

    while (produced < Length)
    {
        if (Peer->StepIndex >= Peer->StepCount)
        {
            break;
        }

        const SANDBOX_STEP* step = &Peer->Steps[Peer->StepIndex];

        if (SandboxStepDeliver != step->Kind)
        {
            *InlineOut = step->Inline;

            if (produced > 0)
            {
                break;
            }

            Peer->StepIndex++;

            if (SandboxStepClose == step->Kind)
            {
                *BytesOut = 0;
                return STATUS_SUCCESS;
            }

            if (SandboxStepStall == step->Kind)
            {
                Peer->Stalled = TRUE;
                *BytesOut = 0;
                return STATUS_PENDING;
            }

            *BytesOut = 0;
            return step->Status;
        }

        SIZE_T available = step->Length - Peer->StepOffset;
        SIZE_T want = Length - produced;
        SIZE_T take = (available < want) ? available : want;

        memcpy(Destination + produced, step->Data + Peer->StepOffset, take);

        produced += take;
        Peer->StepOffset += take;
        *InlineOut = step->Inline;

        if (Peer->StepOffset >= step->Length)
        {
            Peer->StepIndex++;
            Peer->StepOffset = 0;
        }

        if (!WaitAll)
        {
            break;
        }
    }

    *BytesOut = produced;

    return STATUS_SUCCESS;
}

static NTSTATUS SandboxReceiveCommon(
    PKSOCKET Socket,
    unsigned char* Destination,
    ULONG Length,
    ULONG Flags,
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext)
{
    SIZE_T bytes = 0;
    BOOLEAN completeInline = TRUE;

    NTSTATUS status = SandboxConsume(
        SocketState(Socket)->Peer,
        Destination,
        Length,
        (Flags & WSK_FLAG_WAITALL) ? TRUE : FALSE,
        &bytes,
        &completeInline);

    if (STATUS_PENDING == status)
    {
        SANDBOX_PARKED* parked = (SANDBOX_PARKED*)calloc(1, sizeof(SANDBOX_PARKED));

        parked->Socket = Socket;
        parked->Destination = Destination;
        parked->Length = Length;
        parked->Flags = Flags;
        parked->Routine = CompletionRoutine;
        parked->Context = CompletionContext;

        SANDBOX_PARKED** link = &ParkedHead;

        while (*link)
        {
            link = &(*link)->Next;
        }

        *link = parked;

        return STATUS_PENDING;
    }

    if (completeInline)
    {
        KIRQL saved = KmGetIrql();
        KmSetIrql(DISPATCH_LEVEL);

        CompletionRoutine(status, (ULONG_PTR)bytes, CompletionContext);

        KmSetIrql(saved);
    }
    else
    {
        QueueDeferred(CompletionRoutine, CompletionContext, status, bytes);
    }

    return STATUS_PENDING;
}

VOID SandboxResumeStalled(VOID)
{
    SANDBOX_PARKED* parked = ParkedHead;
    ParkedHead = NULL;

    while (parked)
    {
        SANDBOX_PARKED* next = parked->Next;

        SocketState(parked->Socket)->Peer->Stalled = FALSE;
        SandboxReceiveCommon(parked->Socket, parked->Destination, parked->Length, parked->Flags, parked->Routine, parked->Context);

        free(parked);
        parked = next;
    }
}

ULONG SandboxSocketsParked(VOID)
{
    ULONG count = 0;

    for (SANDBOX_PARKED* parked = ParkedHead; parked; parked = parked->Next)
    {
        count++;
    }

    return count;
}

NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    return SandboxReceiveCommon(Socket, (unsigned char*)Buffer, Length, Flags, CompletionRoutine, CompletionContext);
}

NTSTATUS BlorgReceiveWskAsyncMdl(PKSOCKET Socket, PMDL Mdl, ULONG Offset, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    if (Offset + Length > Mdl->Length)
    {
        fprintf(stderr, "[sandbox] MDL receive window %lu+%lu exceeds MDL length %zu\n",
            Offset, Length, Mdl->Length);
        abort();
    }

    return SandboxReceiveCommon(
        Socket,
        ((unsigned char*)Mdl->Base) + Offset,
        Length,
        Flags,
        CompletionRoutine,
        CompletionContext);
}

static PKSOCKET SandboxCreateSocket(void)
{
    PKSOCKET socket = (PKSOCKET)calloc(1, sizeof(KSOCKET));

    if (!socket)
    {
        return NULL;
    }

    SocketState(socket)->Peer = (SANDBOX_PEER*)calloc(1, sizeof(SANDBOX_PEER));

    if (!SocketState(socket)->Peer)
    {
        free(socket);
        return NULL;
    }

    SocketState(socket)->Peer->Steps = ScriptSteps;
    SocketState(socket)->Peer->StepCount = ScriptStepCount;

    BlorgTlsInitializeConnectionState(&socket->Tls);

    SocketsCreated++;
    SocketsLive++;

    return socket;
}

static VOID SandboxDestroySocket(PKSOCKET Socket)
{
    if (Socket->TlsRecvMdl)
    {
        ShimFreeMdl(Socket->TlsRecvMdl);
    }

    if (Socket->TlsRecvBuffer)
    {
        ExFreePool(Socket->TlsRecvBuffer);
    }

    if (Socket->TlsPlaintextScratch)
    {
        ExFreePool(Socket->TlsPlaintextScratch);
    }

    BlorgTlsDestroyConnectionState(&Socket->Tls);

    free(SocketState(Socket)->Peer);
    SocketStateForget(Socket);
    free(Socket);

    SocketsLive--;
}

NTSTATUS BlorgAcquireReusableWskSocketAsync(
    const SOCKADDR* RemoteAddress,
    BOOLEAN ForceFresh,
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext)
{
    (void)RemoteAddress;

    if (AcquireFailuresPending > 0)
    {
        AcquireFailuresPending--;
        CompletionRoutine(AcquireFailureStatus, NULL, FALSE, CompletionContext);
        return STATUS_PENDING;
    }

    if (!ForceFresh && PooledSocket)
    {
        PKSOCKET reused = PooledSocket;
        PooledSocket = NULL;
        SocketState(reused)->Pooled = FALSE;

        CompletionRoutine(STATUS_SUCCESS, reused, TRUE, CompletionContext);
        return STATUS_PENDING;
    }

    KmRequireIrqlAtMost(APC_LEVEL, "WskSocketConnect");

    PKSOCKET fresh = SandboxCreateSocket();

    if (!fresh)
    {
        CompletionRoutine(STATUS_INSUFFICIENT_RESOURCES, NULL, FALSE, CompletionContext);
        return STATUS_PENDING;
    }

    CompletionRoutine(STATUS_SUCCESS, fresh, FALSE, CompletionContext);
    return STATUS_PENDING;
}

NTSTATUS BlorgReleaseReusableWskSocket(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    SocketsPooled++;

    if (PooledSocket)
    {
        SandboxDestroySocket(Socket);
        SocketsClosed++;
        return STATUS_SUCCESS;
    }

    SocketState(Socket)->Pooled = TRUE;
    PooledSocket = Socket;

    return STATUS_SUCCESS;
}

NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket)
{
    if (!Socket)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (SocketState(Socket)->Closed)
    {
        fprintf(stderr, "[sandbox] socket closed twice\n");
        abort();
    }

    SocketState(Socket)->Closed = TRUE;
    SocketsClosed++;

    SandboxDestroySocket(Socket);

    return STATUS_PENDING;
}

NTSTATUS BlorgInitialiseWskClient(void)
{
    return STATUS_SUCCESS;
}

void BlorgCleanupWskClient(void)
{
    if (PooledSocket)
    {
        SandboxDestroySocket(PooledSocket);
        PooledSocket = NULL;
    }
}

NTSTATUS BlorgGetWskAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo)
{
    (void)NodeName;
    (void)ServiceName;
    (void)Hints;

    *RemoteAddrInfo = global.RemoteAddressInfo;
    return STATUS_SUCCESS;
}

void BlorgFreeWskAddrInfo(PADDRINFOEXW AddrInfo)
{
    (void)AddrInfo;
}

static SOCKADDR_IN SandboxRemoteAddress;
static ADDRINFOEXW SandboxAddrInfo;
static char SandboxHostAnsi[] = "sandbox.blorg.lan";

VOID SandboxInitialize(VOID)
{
    ShimReset();

    memset(&SandboxRemoteAddress, 0, sizeof(SandboxRemoteAddress));
    SandboxRemoteAddress.sin_family = AF_INET;
    SandboxRemoteAddress.sin_port = htons(80);
    SandboxRemoteAddress.sin_addr.s_addr = htonl(0x7F000001);

    memset(&SandboxAddrInfo, 0, sizeof(SandboxAddrInfo));
    SandboxAddrInfo.ai_family = AF_INET;
    SandboxAddrInfo.ai_addrlen = sizeof(SOCKADDR_IN);
    SandboxAddrInfo.ai_addr = (struct sockaddr*)&SandboxRemoteAddress;

    global.RemoteHostAnsi = SandboxHostAnsi;
    global.RemoteHostSniAnsi = SandboxHostAnsi;
    global.TlsEnabled = FALSE;
    global.RemoteAddressInfo = &SandboxAddrInfo;
    global.FileSystemDeviceObject = NULL;

    ShimSetRemainingStack(64 * 1024);

    SandboxSocketsReset();
}

VOID SandboxCleanup(VOID)
{
    ShimDrainWorkItems();
}
