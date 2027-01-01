#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct _WSK_MODEL_CONNECTION
{
    WSK_SOCKET Socket;
    BOOLEAN Closed;
} WSK_MODEL_CONNECTION;

typedef struct _WSK_MODEL_PENDING
{
    PIRP Irp;
    PMDL Mdl;
    ULONG Offset;
    SIZE_T Length;
    WSK_MODEL_BEHAVIOUR Behaviour;
    BOOLEAN IsReceive;
    struct _WSK_MODEL_PENDING* Next;
} WSK_MODEL_PENDING;

static WSK_MODEL_PENDING* PendingHead = NULL;
static CRITICAL_SECTION PendingCs;
static long PendingCsInit = 0;

static WSK_MODEL_BEHAVIOUR SendBehaviour;
static WSK_MODEL_BEHAVIOUR ReceiveBehaviour;
static WSK_MODEL_BEHAVIOUR ConnectBehaviour;

static volatile LONG Connects = 0;

// WSK takes the socket's family from the local address, not the remote.
static USHORT LastLocalFamily = 0;
static USHORT LastRemoteFamily = 0;
static volatile LONG Receives = 0;
static volatile LONG Closes = 0;
static volatile LONG Cancelled = 0;

#define WSK_MODEL_LAST_SEND_CAPACITY 4096
static unsigned char LastSendBuffer[WSK_MODEL_LAST_SEND_CAPACITY];
static SIZE_T LastSendLength = 0;

static int ModelClientStorage;
#define ModelClient (*(PWSK_CLIENT)&ModelClientStorage)

static void EnsurePendingCs(void)
{
    if (0 == InterlockedCompareExchange(&PendingCsInit, 1, 0))
    {
        InitializeCriticalSection(&PendingCs);
        InterlockedExchange(&PendingCsInit, 2);
    }

    while (2 != InterlockedCompareExchange(&PendingCsInit, 2, 2))
    {
        Sleep(0);
    }
}

static void WskModelComplete(WSK_MODEL_PENDING* Pending, NTSTATUS Status, SIZE_T Bytes)
{
    if (Pending->IsReceive && NT_SUCCESS(Status) && Bytes > 0 && Pending->Mdl)
    {
        SIZE_T copy = Bytes;

        if (copy > Pending->Length)
        {
            copy = Pending->Length;
        }

        if (Pending->Behaviour.Payload && copy > Pending->Behaviour.PayloadLength)
        {
            copy = Pending->Behaviour.PayloadLength;
        }

        if (Pending->Behaviour.Payload)
        {
            memcpy(((unsigned char*)Pending->Mdl->Base) + Pending->Offset,
                Pending->Behaviour.Payload, copy);
        }

        Bytes = copy;
    }

    Pending->Irp->IoStatus.Status = Status;
    Pending->Irp->IoStatus.Information = (ULONG_PTR)Bytes;

    IoCompleteRequest(Pending->Irp, IO_NO_INCREMENT);
}

static KIRQL CompletionIrql = DISPATCH_LEVEL;

static void WskModelCompletePending(WSK_MODEL_PENDING* Pending, NTSTATUS Status, SIZE_T Bytes)
{
    unsigned char saved = KmGetIrql();
    KmSetIrql(CompletionIrql);

    WskModelComplete(Pending, Status, Bytes);

    KmSetIrql(saved);
}

static void WskModelQueuePending(WSK_MODEL_PENDING* Pending)
{
    KmSchedNoteFootprint(&PendingHead, sizeof(PendingHead), 1);
    EnsurePendingCs();
    EnterCriticalSection(&PendingCs);

    KmSchedNoteHandoff(Pending);
    Pending->Next = PendingHead;
    PendingHead = Pending;

    LeaveCriticalSection(&PendingCs);

    KmSchedYield();
}

static WSK_MODEL_PENDING* WskModelTakePending(void)
{
    KmSchedNoteFootprint(&PendingHead, sizeof(PendingHead), 1);
    EnsurePendingCs();
    EnterCriticalSection(&PendingCs);

    WSK_MODEL_PENDING* pending = PendingHead;

    if (pending)
    {
        PendingHead = pending->Next;
        KmSchedNoteReceipt(pending);
    }

    LeaveCriticalSection(&PendingCs);

    return pending;
}

int WskModelReleaseDeferred(VOID)
{
    int released = 0;

    for (;;)
    {
        WSK_MODEL_PENDING* pending = WskModelTakePending();

        if (!pending)
        {
            return released;
        }

        if (WskModelNever == pending->Behaviour.Completion)
        {
            WskModelQueuePending(pending);
            return released;
        }

        WskModelCompletePending(pending, pending->Behaviour.Status, pending->Behaviour.Bytes);

        KmFreeNode(pending);
        released++;
    }
}

int WskModelDeferredCount(VOID)
{
    int count = 0;

    KmSchedNoteFootprint(&PendingHead, sizeof(PendingHead), 0);
    EnsurePendingCs();
    EnterCriticalSection(&PendingCs);

    for (WSK_MODEL_PENDING* p = PendingHead; p; p = p->Next)
    {
        count++;
    }

    LeaveCriticalSection(&PendingCs);

    return count;
}

int WskModelPumpCancellations(VOID)
{
    int completed = 0;

    for (;;)
    {
        KmSchedNoteFootprint(&PendingHead, sizeof(PendingHead), 1);
        EnsurePendingCs();
        EnterCriticalSection(&PendingCs);

        WSK_MODEL_PENDING** link = &PendingHead;
        WSK_MODEL_PENDING* found = NULL;

        while (*link)
        {
            if ((*link)->Irp->Cancel && !(*link)->Irp->Completed)
            {
                found = *link;
                *link = found->Next;
                KmSchedNoteReceipt(found);
                break;
            }

            link = &(*link)->Next;
        }

        LeaveCriticalSection(&PendingCs);

        if (!found)
        {
            return completed;
        }

        InterlockedIncrement(&Cancelled);

        WskModelCompletePending(found, STATUS_CANCELLED, 0);

        KmFreeNode(found);
        completed++;
    }
}

static NTSTATUS WskModelIssue(
    PIRP Irp,
    PMDL Mdl,
    ULONG Offset,
    SIZE_T Length,
    const WSK_MODEL_BEHAVIOUR* Behaviour,
    BOOLEAN IsReceive)
{
    WSK_MODEL_PENDING* pending = (WSK_MODEL_PENDING*)KmAllocateNode(sizeof(WSK_MODEL_PENDING));

    pending->Irp = Irp;
    pending->Mdl = Mdl;
    pending->Offset = Offset;
    pending->Length = Length;
    pending->Behaviour = *Behaviour;
    pending->IsReceive = IsReceive;

    Irp->Outstanding = TRUE;

    if (WskModelInline == Behaviour->Completion)
    {
        WskModelCompletePending(pending, Behaviour->Status, Behaviour->Bytes);
        KmFreeNode(pending);
        return STATUS_SUCCESS;
    }

    WskModelQueuePending(pending);

    return STATUS_PENDING;
}

static NTSTATUS WskModelSend(PWSK_SOCKET Socket, PWSK_BUF Buffer, ULONG Flags, PIRP Irp)
{
    (void)Socket;
    (void)Flags;

    LastSendLength = Buffer->Length;
    if (LastSendLength > WSK_MODEL_LAST_SEND_CAPACITY)
    {
        LastSendLength = WSK_MODEL_LAST_SEND_CAPACITY;
    }
    memcpy(LastSendBuffer, ((unsigned char*)Buffer->Mdl->Base) + Buffer->Offset, LastSendLength);

    WSK_MODEL_BEHAVIOUR behaviour = SendBehaviour;

    if (0 == behaviour.Bytes && NT_SUCCESS(behaviour.Status))
    {
        behaviour.Bytes = Buffer->Length;
    }

    return WskModelIssue(Irp, Buffer->Mdl, Buffer->Offset, Buffer->Length, &behaviour, FALSE);
}

static NTSTATUS WskModelReceive(PWSK_SOCKET Socket, PWSK_BUF Buffer, ULONG Flags, PIRP Irp)
{
    (void)Socket;
    (void)Flags;

    InterlockedIncrement(&Receives);

    return WskModelIssue(Irp, Buffer->Mdl, Buffer->Offset, Buffer->Length, &ReceiveBehaviour, TRUE);
}

static NTSTATUS WskModelCloseSocket(PWSK_SOCKET Socket, PIRP Irp)
{
    InterlockedIncrement(&Closes);

    WSK_MODEL_CONNECTION* connection = Socket->Connection;

    if (connection)
    {
        if (connection->Closed)
        {
            KmReportViolation(KmViolationLifetime, "WskCloseSocket on an already-closed socket");
        }

        connection->Closed = TRUE;
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;

    unsigned char saved = KmGetIrql();
    KmSetIrql(DISPATCH_LEVEL);

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    KmSetIrql(saved);

    KmObjectDestroyed(KmObjectSocket);
    KmHeapFree(connection);

    return STATUS_SUCCESS;
}

static const WSK_PROVIDER_CONNECTION_DISPATCH ConnectionDispatch =
{
    WskModelCloseSocket,
    WskModelSend,
    WskModelReceive
};

static NTSTATUS WskModelSocketConnect(
    PWSK_CLIENT Client, USHORT SocketType, ULONG Protocol,
    PSOCKADDR LocalAddress, PSOCKADDR RemoteAddress,
    ULONG Flags, PVOID SocketContext, const VOID* Dispatch,
    PVOID OwningProcess, PVOID OwningThread, PVOID SecurityDescriptor, PIRP Irp)
{
    (void)Client; (void)SocketType; (void)Protocol; (void)Flags;
    (void)SocketContext; (void)Dispatch;
    (void)OwningProcess; (void)OwningThread; (void)SecurityDescriptor;

    KmRequireIrqlAtMost(APC_LEVEL, "WskSocketConnect");

    LastLocalFamily = LocalAddress ? LocalAddress->sa_family : 0;
    LastRemoteFamily = RemoteAddress ? RemoteAddress->sa_family : 0;

    InterlockedIncrement(&Connects);

    if (!NT_SUCCESS(ConnectBehaviour.Status))
    {
        Irp->IoStatus.Status = ConnectBehaviour.Status;
        Irp->IoStatus.Information = 0;
        Irp->Outstanding = TRUE;

        unsigned char saved = KmGetIrql();
        KmSetIrql(DISPATCH_LEVEL);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        KmSetIrql(saved);

        return STATUS_SUCCESS;
    }

    if (WskModelNever == ConnectBehaviour.Completion)
    {
        WSK_MODEL_PENDING* pending = (WSK_MODEL_PENDING*)KmAllocateNode(sizeof(WSK_MODEL_PENDING));
        pending->Irp = Irp;
        pending->Behaviour = ConnectBehaviour;
        Irp->Outstanding = TRUE;
        WskModelQueuePending(pending);
        return STATUS_PENDING;
    }

    WSK_MODEL_CONNECTION* connection = (WSK_MODEL_CONNECTION*)calloc(1, sizeof(WSK_MODEL_CONNECTION));

    connection->Socket.Dispatch = &ConnectionDispatch;
    connection->Socket.Connection = connection;

    KmObjectCreated(KmObjectSocket);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = (ULONG_PTR)&connection->Socket;
    Irp->Outstanding = TRUE;

    if (WskModelDeferred == ConnectBehaviour.Completion)
    {
        WSK_MODEL_PENDING* pending = (WSK_MODEL_PENDING*)KmAllocateNode(sizeof(WSK_MODEL_PENDING));
        pending->Irp = Irp;
        pending->Behaviour = ConnectBehaviour;
        pending->Behaviour.Bytes = (SIZE_T)&connection->Socket;
        WskModelQueuePending(pending);
        return STATUS_PENDING;
    }

    unsigned char saved = KmGetIrql();
    KmSetIrql(DISPATCH_LEVEL);
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    KmSetIrql(saved);

    return STATUS_SUCCESS;
}

static NTSTATUS WskModelGetAddressInfo(
    PWSK_CLIENT Client, PUNICODE_STRING NodeName, PUNICODE_STRING ServiceName,
    ULONG NameSpace, void* Provider, PADDRINFOEXW Hints, PADDRINFOEXW* Result,
    PVOID OwningProcess, PVOID OwningThread, PIRP Irp)
{
    (void)Client; (void)NodeName; (void)ServiceName; (void)NameSpace;
    (void)Provider; (void)Hints; (void)OwningProcess; (void)OwningThread;

    struct { ADDRINFOEXW Info; SOCKADDR_IN Address; }* answer = ExAllocatePoolZero(PagedPool, sizeof(*answer), 'IDDA');

    if (answer)
    {
        answer->Address.sin_family = AF_INET;
        answer->Address.sin_port = htons(8080);
        answer->Address.sin_addr.s_addr = htonl(0x0A000032);
        answer->Info.ai_addrlen = sizeof(answer->Address);
        answer->Info.ai_addr = (struct sockaddr*)&answer->Address;
    }

    *Result = answer ? &answer->Info : NULL;

    Irp->IoStatus.Status = answer ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return STATUS_SUCCESS;
}

static VOID WskModelFreeAddressInfo(PWSK_CLIENT Client, PADDRINFOEXW AddrInfo)
{
    (void)Client;
    ExFreePool(AddrInfo);
}

static const WSK_PROVIDER_DISPATCH ProviderDispatch =
{
    WskModelSocketConnect,
    WskModelGetAddressInfo,
    WskModelFreeAddressInfo
};

NTSTATUS WskRegister(PWSK_CLIENT_NPI ClientNpi, PWSK_REGISTRATION Registration)
{
    (void)ClientNpi;
    Registration->Reserved = NULL;
    return STATUS_SUCCESS;
}

NTSTATUS WskCaptureProviderNPI(PWSK_REGISTRATION Registration, ULONG WaitTimeout, PWSK_PROVIDER_NPI ProviderNpi)
{
    (void)Registration;
    (void)WaitTimeout;

    ProviderNpi->Client = &ModelClient;
    ProviderNpi->Dispatch = &ProviderDispatch;

    return STATUS_SUCCESS;
}

VOID WskReleaseProviderNPI(PWSK_REGISTRATION Registration) { (void)Registration; }
VOID WskDeregister(PWSK_REGISTRATION Registration) { (void)Registration; }

VOID WskModelSetSendBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour) { SendBehaviour = *Behaviour; }
VOID WskModelSetReceiveBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour) { ReceiveBehaviour = *Behaviour; }
VOID WskModelSetConnectBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour) { ConnectBehaviour = *Behaviour; }
VOID WskModelSetCompletionIrql(KIRQL Irql) { CompletionIrql = Irql; }

const unsigned char* WskModelLastSendBytes(SIZE_T* LengthOut)
{
    *LengthOut = LastSendLength;
    return LastSendBuffer;
}

ULONG WskModelConnects(VOID) { return (ULONG)Connects; }
USHORT WskModelLastLocalFamily(VOID) { return LastLocalFamily; }
USHORT WskModelLastRemoteFamily(VOID) { return LastRemoteFamily; }
ULONG WskModelReceives(VOID) { return (ULONG)Receives; }
ULONG WskModelCloses(VOID) { return (ULONG)Closes; }
ULONG WskModelCancelled(VOID) { return (ULONG)Cancelled; }

VOID WskModelReset(VOID)
{
    EnsurePendingCs();
    EnterCriticalSection(&PendingCs);

    while (PendingHead)
    {
        WSK_MODEL_PENDING* next = PendingHead->Next;
        KmFreeNode(PendingHead);
        PendingHead = next;
    }

    LeaveCriticalSection(&PendingCs);

    Connects = 0;
    LastLocalFamily = 0;
    LastRemoteFamily = 0;
    Receives = 0;
    Closes = 0;
    Cancelled = 0;
    LastSendLength = 0;
    CompletionIrql = DISPATCH_LEVEL;

    memset(&SendBehaviour, 0, sizeof(SendBehaviour));
    SendBehaviour.Completion = WskModelInline;
    SendBehaviour.Status = STATUS_SUCCESS;

    memset(&ReceiveBehaviour, 0, sizeof(ReceiveBehaviour));
    ReceiveBehaviour.Completion = WskModelInline;
    ReceiveBehaviour.Status = STATUS_SUCCESS;

    memset(&ConnectBehaviour, 0, sizeof(ConnectBehaviour));
    ConnectBehaviour.Completion = WskModelInline;
    ConnectBehaviour.Status = STATUS_SUCCESS;
}
