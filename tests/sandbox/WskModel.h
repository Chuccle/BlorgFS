#pragma once

#include "NtShim.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _WSK_CLIENT WSK_CLIENT, * PWSK_CLIENT;

typedef struct _WSK_BUF
{
    PMDL Mdl;
    ULONG Offset;
    SIZE_T Length;
} WSK_BUF, * PWSK_BUF;

typedef struct _WSK_SOCKET WSK_SOCKET, * PWSK_SOCKET;

typedef NTSTATUS (*PFN_WSK_SEND)(PWSK_SOCKET Socket, PWSK_BUF Buffer, ULONG Flags, PIRP Irp);
typedef NTSTATUS (*PFN_WSK_RECEIVE)(PWSK_SOCKET Socket, PWSK_BUF Buffer, ULONG Flags, PIRP Irp);
typedef NTSTATUS (*PFN_WSK_CLOSE_SOCKET)(PWSK_SOCKET Socket, PIRP Irp);

typedef struct _WSK_PROVIDER_CONNECTION_DISPATCH
{
    PFN_WSK_CLOSE_SOCKET WskCloseSocket;
    PFN_WSK_SEND WskSend;
    PFN_WSK_RECEIVE WskReceive;
} WSK_PROVIDER_CONNECTION_DISPATCH, * PWSK_PROVIDER_CONNECTION_DISPATCH;

typedef WSK_PROVIDER_CONNECTION_DISPATCH WSK_PROVIDER_LISTEN_DISPATCH, * PWSK_PROVIDER_LISTEN_DISPATCH;
typedef WSK_PROVIDER_CONNECTION_DISPATCH WSK_PROVIDER_DATAGRAM_DISPATCH, * PWSK_PROVIDER_DATAGRAM_DISPATCH;
typedef WSK_PROVIDER_CONNECTION_DISPATCH WSK_PROVIDER_STREAM_DISPATCH, * PWSK_PROVIDER_STREAM_DISPATCH;

struct _WSK_SOCKET
{
    const WSK_PROVIDER_CONNECTION_DISPATCH* Dispatch;
    struct _WSK_MODEL_CONNECTION* Connection;
};

typedef NTSTATUS (*PFN_WSK_SOCKET_CONNECT)(
    PWSK_CLIENT Client, USHORT SocketType, ULONG Protocol,
    PSOCKADDR LocalAddress, PSOCKADDR RemoteAddress,
    ULONG Flags, PVOID SocketContext, const VOID* Dispatch,
    PVOID OwningProcess, PVOID OwningThread, PVOID SecurityDescriptor, PIRP Irp);

typedef NTSTATUS (*PFN_WSK_GET_ADDRESS_INFO)(
    PWSK_CLIENT Client, PUNICODE_STRING NodeName, PUNICODE_STRING ServiceName,
    ULONG NameSpace, void* Provider, PADDRINFOEXW Hints, PADDRINFOEXW* Result,
    PVOID OwningProcess, PVOID OwningThread, PIRP Irp);

typedef VOID (*PFN_WSK_FREE_ADDRESS_INFO)(PWSK_CLIENT Client, PADDRINFOEXW AddrInfo);

typedef struct _WSK_PROVIDER_DISPATCH
{
    PFN_WSK_SOCKET_CONNECT WskSocketConnect;
    PFN_WSK_GET_ADDRESS_INFO WskGetAddressInfo;
    PFN_WSK_FREE_ADDRESS_INFO WskFreeAddressInfo;
} WSK_PROVIDER_DISPATCH, * PWSK_PROVIDER_DISPATCH;

typedef struct _WSK_PROVIDER_NPI
{
    PWSK_CLIENT Client;
    const WSK_PROVIDER_DISPATCH* Dispatch;
} WSK_PROVIDER_NPI, * PWSK_PROVIDER_NPI;

typedef struct _WSK_REGISTRATION { PVOID Reserved; } WSK_REGISTRATION, * PWSK_REGISTRATION;

typedef struct _WSK_CLIENT_DISPATCH
{
    USHORT Version;
    USHORT Reserved;
    PVOID WskClientEvent;
} WSK_CLIENT_DISPATCH, * PWSK_CLIENT_DISPATCH;

typedef struct _WSK_CLIENT_NPI
{
    PVOID ClientContext;
    const WSK_CLIENT_DISPATCH* Dispatch;
} WSK_CLIENT_NPI, * PWSK_CLIENT_NPI;

#define MAKE_WSK_VERSION(major, minor) ((USHORT)(((major) << 8) | (minor)))
#define WSK_INFINITE_WAIT 0xFFFFFFFF

#define WSK_FLAG_NODELAY 0x00000002
#define WSK_FLAG_WAITALL 0x00000010

NTSTATUS WskRegister(PWSK_CLIENT_NPI ClientNpi, PWSK_REGISTRATION Registration);
NTSTATUS WskCaptureProviderNPI(PWSK_REGISTRATION Registration, ULONG WaitTimeout, PWSK_PROVIDER_NPI ProviderNpi);
VOID WskReleaseProviderNPI(PWSK_REGISTRATION Registration);
VOID WskDeregister(PWSK_REGISTRATION Registration);

typedef enum _WSK_MODEL_COMPLETION
{
    WskModelInline = 0,

    WskModelDeferred,

    WskModelNever
} WSK_MODEL_COMPLETION;

typedef struct _WSK_MODEL_BEHAVIOUR
{
    WSK_MODEL_COMPLETION Completion;

    NTSTATUS Status;

    SIZE_T Bytes;

    const unsigned char* Payload;
    SIZE_T PayloadLength;
} WSK_MODEL_BEHAVIOUR;

VOID WskModelSetSendBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour);
VOID WskModelSetReceiveBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour);
VOID WskModelSetConnectBehaviour(const WSK_MODEL_BEHAVIOUR* Behaviour);
VOID WskModelSetCompletionIrql(KIRQL Irql);

const unsigned char* WskModelLastSendBytes(SIZE_T* LengthOut);

int WskModelReleaseDeferred(VOID);

int WskModelDeferredCount(VOID);

ULONG WskModelConnects(VOID);

USHORT WskModelLastLocalFamily(VOID);
USHORT WskModelLastRemoteFamily(VOID);
ULONG WskModelReceives(VOID);
ULONG WskModelCloses(VOID);

ULONG WskModelCancelled(VOID);

int WskModelPumpCancellations(VOID);

VOID WskModelReset(VOID);

#ifdef __cplusplus
}
#endif
