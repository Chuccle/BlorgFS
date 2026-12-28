#pragma once

// Runs at <= DISPATCH_LEVEL.
typedef VOID(*PKSOCKET_COMPLETION_ROUTINE)(
    NTSTATUS Status,
    ULONG_PTR BytesTransferred,
    PVOID Context
    );

#define SOCKET_CONNECT_TIMEOUT_MS  4000
#define SOCKET_SEND_TIMEOUT_MS     15000
#define SOCKET_RECEIVE_TIMEOUT_MS  30000

// What must arrive in each SOCKET_RECEIVE_TIMEOUT_MS of a body.
#define SOCKET_RECEIVE_PIECE       (1024u * 1024u)

typedef struct _KSOCKET
{
    PWSK_SOCKET	WskSocket;

    const WSK_PROVIDER_CONNECTION_DISPATCH* WskDispatch;

    SOCKADDR_STORAGE RemoteAddress;

    ULONG64 ReceiveDeadline;

    LIST_ENTRY PoolEntry;

    PIRP CloseIrp;

    TLS_CONNECTION_STATE Tls;

    PUCHAR TlsRecvBuffer;
    PUCHAR TlsPlaintextScratch;
    PMDL   TlsRecvMdl;
    ULONG  TlsRecvLength;
    ULONG  TlsRecvOffset;
} KSOCKET, * PKSOCKET;

NTSTATUS BlorgInitialiseWskClient(VOID);
VOID BlorgCleanupWskClient(VOID);

NTSTATUS BlorgResolveWskAddress(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PSOCKADDR_STORAGE RemoteAddress);

NTSTATUS BlorgReleaseReusableWskSocket(PKSOCKET Socket);

#define BLORGFS_SOCKET_PREWARM_COUNT 32

VOID BlorgPrewarmSocketPool(const SOCKADDR* RemoteAddress, ULONG Count);

VOID BlorgDrainWskSocketPrewarm(VOID);

NTSTATUS BlorgCloseWskSocketAsync(PKSOCKET Socket);

// Every receive until the next call must end within SOCKET_RECEIVE_TIMEOUT_MS of
// this one, so a server cannot hold a request by sending a byte now and then.
VOID BlorgStartWskReceiveDeadline(PKSOCKET Socket);

// One operation at a time on a socket.
NTSTATUS BlorgSendWskAsync(PKSOCKET Socket, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);
NTSTATUS BlorgReceiveWskAsync(PKSOCKET Socket, PVOID Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

// The MDL must stay locked until CompletionRoutine runs.
NTSTATUS BlorgReceiveWskAsyncMdl(PKSOCKET Socket, PMDL Mdl, ULONG Offset, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

typedef VOID(*PKSOCKET_ACQUIRE_COMPLETION_ROUTINE)(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID CompletionContext);

// STATUS_RETRY: none was pooled, so ask again below DISPATCH_LEVEL.
NTSTATUS BlorgAcquireReusableWskSocketAsync(
    const SOCKADDR* RemoteAddress,
    BOOLEAN ForceFresh,
    PKSOCKET_ACQUIRE_COMPLETION_ROUTINE CompletionRoutine,
    PVOID CompletionContext
);
