#pragma once

typedef struct _KSOCKET_CONTEXT
{
    PIRP Irp;
    KEVENT CompletionEvent;
} KSOCKET_CONTEXT, * PKSOCKET_CONTEXT;

// Runs at <= DISPATCH_LEVEL.
typedef VOID(*PKSOCKET_COMPLETION_ROUTINE)(
    NTSTATUS Status,
    ULONG_PTR BytesTransferred,
    PVOID Context
    );

typedef struct _SOCKET_OP_TIMEOUT
{
    KTIMER Timer;
    KDPC Dpc;
    PIRP Irp;
    LONG RefCount;
    LONG TimedOut;
} SOCKET_OP_TIMEOUT, * PSOCKET_OP_TIMEOUT;

typedef struct _KSOCKET_ASYNC_CONTEXT
{
    PIRP Irp;
    PMDL Mdl;
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine;
    PVOID CompletionContext;
    SOCKET_OP_TIMEOUT Timeout;
} KSOCKET_ASYNC_CONTEXT, * PKSOCKET_ASYNC_CONTEXT;

typedef struct _KSOCKET
{
    PWSK_SOCKET	WskSocket;

    union
    {
        PVOID WskDispatch;

        PWSK_PROVIDER_CONNECTION_DISPATCH WskConnectionDispatch;
        PWSK_PROVIDER_LISTEN_DISPATCH WskListenDispatch;
        PWSK_PROVIDER_DATAGRAM_DISPATCH WskDatagramDispatch;
#if (NTDDI_VERSION >= NTDDI_WIN10_RS2)
        PWSK_PROVIDER_STREAM_DISPATCH WskStreamDispatch;
#endif
    };

    SOCKADDR_STORAGE RemoteAddress;

    LIST_ENTRY PoolEntry;

    TLS_CONNECTION_STATE Tls;

    PUCHAR TlsRecvBuffer;
    PUCHAR TlsPlaintextScratch;
    PMDL   TlsRecvMdl;
    ULONG  TlsRecvLength;
    ULONG  TlsRecvOffset;
} KSOCKET, * PKSOCKET;

extern ULONG BlorgSocketTlsRecvCapacity;

NTSTATUS BlorgEnsureTlsRecvBuffer(PKSOCKET Socket);

NTSTATUS BlorgInitialiseWskClient(VOID);
VOID BlorgCleanupWskClient(VOID);

NTSTATUS BlorgGetWskAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo);
VOID BlorgFreeWskAddrInfo(PADDRINFOEXW AddrInfo);

NTSTATUS BlorgReleaseReusableWskSocket(PKSOCKET Socket);

#define BLORGFS_SOCKET_PREWARM_COUNT 32

VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count);

VOID BlorgDrainWskSocketPrewarm(VOID);

VOID BlorgCleanupWskSocketPool(VOID);

NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket);

// One operation at a time on a socket.
NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);
NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);
NTSTATUS BlorgSendRecvWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, BOOLEAN Send, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

// The MDL must stay locked until CompletionRoutine runs.
NTSTATUS BlorgReceiveWskAsyncMdl(PKSOCKET Socket, PMDL Mdl, ULONG Offset, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

typedef VOID(*PKSOCKET_ACQUIRE_COMPLETION_ROUTINE)(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID CompletionContext);

NTSTATUS BlorgAcquireReusableWskSocketAsync(
    const SOCKADDR* RemoteAddress,
    BOOLEAN ForceFresh,
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
);
