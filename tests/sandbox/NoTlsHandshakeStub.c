#define BLORGFS_SHIM_INTERNAL

#include "SandboxSocket.h"

static ULONG FailHandshakesRemaining;
static NTSTATUS FailHandshakesStatus;
static ULONG HandshakesStarted;
static ULONG HandshakesAbovePassive;

static UCHAR ClientWriteKey[TLS_KEY_LEN];
static UCHAR ClientWriteIv[TLS_IV_LEN];
static UCHAR ServerWriteKey[TLS_KEY_LEN];
static UCHAR ServerWriteIv[TLS_IV_LEN];

VOID SandboxFailNextHandshakesWith(ULONG Count, NTSTATUS Status)
{
    FailHandshakesRemaining = Count;
    FailHandshakesStatus = Status;
}

VOID SandboxResetHandshakes(VOID)
{
    FailHandshakesRemaining = 0;
    FailHandshakesStatus = STATUS_SUCCESS;
    HandshakesStarted = 0;
    HandshakesAbovePassive = 0;
    RtlZeroMemory(ClientWriteKey, TLS_KEY_LEN);
    RtlZeroMemory(ClientWriteIv, TLS_IV_LEN);
    RtlZeroMemory(ServerWriteKey, TLS_KEY_LEN);
    RtlZeroMemory(ServerWriteIv, TLS_IV_LEN);
}

VOID SandboxSetTrafficKeys(
    const UCHAR* ClientKey,
    const UCHAR* ClientIv,
    const UCHAR* ServerKey,
    const UCHAR* ServerIv)
{
    RtlCopyMemory(ClientWriteKey, ClientKey, TLS_KEY_LEN);
    RtlCopyMemory(ClientWriteIv, ClientIv, TLS_IV_LEN);
    RtlCopyMemory(ServerWriteKey, ServerKey, TLS_KEY_LEN);
    RtlCopyMemory(ServerWriteIv, ServerIv, TLS_IV_LEN);
}

static VOID SandboxInstallTrafficKeys(PTLS_CONNECTION_STATE Tls)
{
    RtlCopyMemory(Tls->WriteKey, ClientWriteKey, TLS_KEY_LEN);
    RtlCopyMemory(Tls->WriteIv, ClientWriteIv, TLS_IV_LEN);
    RtlCopyMemory(Tls->ReadKey, ServerWriteKey, TLS_KEY_LEN);
    RtlCopyMemory(Tls->ReadIv, ServerWriteIv, TLS_IV_LEN);
    Tls->WriteSeq = 0;
    Tls->ReadSeq = 0;

    (void)BlorgTlsImportKeyHandle(Tls->WriteKey, &Tls->WriteKeyHandle);
    (void)BlorgTlsImportKeyHandle(Tls->ReadKey, &Tls->ReadKeyHandle);
}

ULONG SandboxHandshakesStarted(VOID)
{
    return HandshakesStarted;
}

ULONG SandboxHandshakesAbovePassive(VOID)
{
    return HandshakesAbovePassive;
}

VOID BlorgTlsStartHandshakeAsync(
    PKSOCKET Socket,
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine,
    PVOID CallerContext)
{
    HandshakesStarted++;

    if (PASSIVE_LEVEL < KeGetCurrentIrql())
    {
        HandshakesAbovePassive++;
    }

    if (0 < FailHandshakesRemaining)
    {
        FailHandshakesRemaining--;
        Socket->Tls.State = TlsHandshakeFailed;
        CompletionRoutine(FailHandshakesStatus, CallerContext);
        return;
    }

    SandboxInstallTrafficKeys(&Socket->Tls);
    Socket->Tls.State = TlsHandshakeComplete;

    CompletionRoutine(STATUS_SUCCESS, CallerContext);
}
