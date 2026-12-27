#define BLORGFS_SHIM_INTERNAL

#include "SandboxSocket.h"
#include "TlsRecord.h"

static const SANDBOX_STEP* ScriptSteps = NULL;
static SIZE_T ScriptStepCount = 0;

static ULONG SocketsCreated = 0;
static ULONG SocketsPooled = 0;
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

VOID SandboxFailNextAcquiresWith(ULONG Count, NTSTATUS Status)
{
    AcquireFailuresPending = Count;
    AcquireFailureStatus = Status;
}

ULONG SandboxSocketsCreated(VOID) { return SocketsCreated; }
ULONG SandboxSocketsPooled(VOID) { return SocketsPooled; }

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
    SocketsPooled = 0;
    ScriptSteps = NULL;
    ScriptStepCount = 0;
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

static VOID NoteSocketModelStep(VOID)
{
    KmSchedNoteFootprint(&DeferredHead, sizeof(DeferredHead), 1);
}

static VOID QueueDeferred(PKSOCKET_COMPLETION_ROUTINE Routine, PVOID Context, NTSTATUS Status, SIZE_T Bytes)
{
    SANDBOX_DEFERRED* node = (SANDBOX_DEFERRED*)calloc(1, sizeof(SANDBOX_DEFERRED));

    node->Routine = Routine;
    node->Context = Context;
    node->Status = Status;
    node->Bytes = Bytes;
    KmSchedNoteHandoff(node);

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

VOID SandboxDrainAcquires(VOID)
{
    NoteSocketModelStep();

    while (AcquireDeferredHead)
    {
        NoteSocketModelStep();
        SANDBOX_ACQUIRE_DEFERRED* node = AcquireDeferredHead;
        AcquireDeferredHead = node->Next;
        KmSchedNoteReceipt(node);

        KIRQL saved = KmGetIrql();
        KmSetIrql(DISPATCH_LEVEL);

        const KM_APC_STATE outer = ShimEnterBareThread();
        node->Routine(node->Status, node->Socket, node->Reused, node->Context);
        ShimLeaveBareThread(outer);

        KmSetIrql(saved);
        free(node);
    }
}

VOID SandboxCompleteOne(VOID)
{
    SandboxDrainAcquires();
    NoteSocketModelStep();

    if (!DeferredHead)
    {
        return;
    }

    SANDBOX_DEFERRED* node = DeferredHead;
    DeferredHead = node->Next;
    KmSchedNoteReceipt(node);

    if (!DeferredHead)
    {
        DeferredTail = NULL;
    }

    KIRQL saved = KmGetIrql();
    KmSetIrql(DISPATCH_LEVEL);

    const KM_APC_STATE outer = ShimEnterBareThread();
    node->Routine(node->Status, (ULONG_PTR)node->Bytes, node->Context);
    ShimLeaveBareThread(outer);

    KmSetIrql(saved);
    free(node);
}

BOOLEAN SandboxCompletionsPending(VOID)
{
    NoteSocketModelStep();

    return AcquireDeferredHead || DeferredHead;
}

VOID SandboxDrainCompletions(VOID)
{
    do
    {
        SandboxCompleteOne();
    } while (SandboxCompletionsPending());
}

NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    (void)Flags;

    NoteSocketModelStep();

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

    NoteSocketModelStep();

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

    return socket;
}

static VOID SandboxDestroySocket(PKSOCKET Socket)
{
    BlorgTlsFreeRecvBuffer(Socket);
    BlorgTlsDestroyConnectionState(&Socket->Tls);

    free(SocketState(Socket)->Peer);
    SocketStateForget(Socket);
    free(Socket);

}

static VOID NotePoolUnderItsLock(VOID)
{
    KmSchedNoteAcquire(&PooledSocket);
    KmSchedNoteAccess(&PooledSocket, 1);
    KmSchedNoteRelease(&PooledSocket);
}

NTSTATUS BlorgAcquireReusableWskSocketAsync(
    const SOCKADDR* RemoteAddress,
    BOOLEAN ForceFresh,
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext)
{
    (void)RemoteAddress;

    NoteSocketModelStep();

    if (AcquireFailuresPending > 0)
    {
        AcquireFailuresPending--;
        CompletionRoutine(AcquireFailureStatus, NULL, FALSE, CompletionContext);
        return STATUS_PENDING;
    }

    NotePoolUnderItsLock();

    if (!ForceFresh && PooledSocket)
    {
        PKSOCKET reused = PooledSocket;
        PooledSocket = NULL;
        SocketState(reused)->Pooled = FALSE;

        CompletionRoutine(STATUS_SUCCESS, reused, TRUE, CompletionContext);
        return STATUS_PENDING;
    }

    if (KeGetCurrentIrql() >= DISPATCH_LEVEL)
    {
        return STATUS_RETRY;
    }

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

    NoteSocketModelStep();
    NotePoolUnderItsLock();
    SocketsPooled++;

    if (PooledSocket)
    {
        SandboxDestroySocket(Socket);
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

    NoteSocketModelStep();

    if (SocketState(Socket)->Closed)
    {
        fprintf(stderr, "[sandbox] socket closed twice\n");
        abort();
    }

    SocketState(Socket)->Closed = TRUE;

    SandboxDestroySocket(Socket);

    return STATUS_PENDING;
}

static NTSTATUS ClientInitStatus = STATUS_SUCCESS;

VOID SandboxFailNextClientInitWith(NTSTATUS Status)
{
    ClientInitStatus = Status;
}

NTSTATUS BlorgInitialiseWskClient(void)
{
    const NTSTATUS status = ClientInitStatus;

    ClientInitStatus = STATUS_SUCCESS;
    return status;
}

static ULONG PrewarmRequested;

ULONG SandboxPrewarmRequested(VOID)
{
    return PrewarmRequested;
}

VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count)
{
    (void)RemoteAddress;
    PrewarmRequested = Count;
}

VOID BlorgDrainWskSocketPrewarm(VOID) {}

void BlorgCleanupWskClient(void)
{
    KmSchedNoteAccess(&PooledSocket, 1);

    if (PooledSocket)
    {
        SandboxDestroySocket(PooledSocket);
        PooledSocket = NULL;
    }
}

static SOCKADDR_IN SandboxRemoteAddress;
static ADDRINFOEXW SandboxAddrInfo;
static char SandboxHostAnsi[] = "sandbox.blorg.lan";

static WCHAR ResolvedHost[260];
static WCHAR ResolvedPort[16];
static NTSTATUS ResolveStatus = STATUS_SUCCESS;

VOID SandboxFailNextResolveWith(NTSTATUS Status)
{
    ResolveStatus = Status;
}

PCWSTR SandboxResolvedHost(VOID)
{
    return ResolvedHost;
}

PCWSTR SandboxResolvedPort(VOID)
{
    return ResolvedPort;
}

static VOID SandboxKeepName(PWCH Buffer, SIZE_T Bytes, const UNICODE_STRING* Name)
{
    memset(Buffer, 0, Bytes);
    memcpy(Buffer, Name->Buffer, min(Name->Length, Bytes - sizeof(WCHAR)));
}

static VOID SandboxInitializeAddress(VOID)
{
    memset(&SandboxRemoteAddress, 0, sizeof(SandboxRemoteAddress));
    SandboxRemoteAddress.sin_family = AF_INET;
    SandboxRemoteAddress.sin_port = htons(80);
    SandboxRemoteAddress.sin_addr.s_addr = htonl(0x7F000001);

    memset(&SandboxAddrInfo, 0, sizeof(SandboxAddrInfo));
    SandboxAddrInfo.ai_family = AF_INET;
    SandboxAddrInfo.ai_addrlen = sizeof(SOCKADDR_IN);
    SandboxAddrInfo.ai_addr = (struct sockaddr*)&SandboxRemoteAddress;
}

NTSTATUS BlorgGetWskAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo)
{
    (void)Hints;

    const NTSTATUS status = ResolveStatus;

    ResolveStatus = STATUS_SUCCESS;
    SandboxKeepName(ResolvedHost, sizeof(ResolvedHost), NodeName);
    SandboxKeepName(ResolvedPort, sizeof(ResolvedPort), ServiceName);

    if (NT_SUCCESS(status))
    {
        SandboxInitializeAddress();
        *RemoteAddrInfo = &SandboxAddrInfo;
    }

    return status;
}

void BlorgFreeWskAddrInfo(PADDRINFOEXW AddrInfo)
{
    (void)AddrInfo;
}

VOID SandboxInitialize(VOID)
{
    ShimReset();
    BlorgInitialiseHttpClient();

    SandboxInitializeAddress();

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
