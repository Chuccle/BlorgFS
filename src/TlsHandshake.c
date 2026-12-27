#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"

#define TLS_HS_TAG 'HSLT'

#define TLS_CHAIN_STEP(Status, Expression) ((Status) = NT_SUCCESS(Status) ? (Expression) : (Status))
#define TLS_HS_FLIGHT_MAX     32768
#define TLS_HS_TRANSCRIPT_MAX  8192

typedef struct _TLS_PIN_STATE
{
    EX_PUSH_LOCK Lock;
    UCHAR Value[TLS_HASH_LEN];
    BOOLEAN Configured;
} TLS_PIN_STATE;

static TLS_PIN_STATE TlsPin;

// One lock, so Configured is never TRUE with Value half written.
VOID BlorgTlsHandshakeGlobalInit(VOID)
{
    ExInitializePushLock(&TlsPin.Lock);
}

NTSTATUS BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN])
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&TlsPin.Lock);

    RtlCopyMemory(TlsPin.Value, Pin, TLS_HASH_LEN);
    TlsPin.Configured = TRUE;

    ExReleasePushLockExclusive(&TlsPin.Lock);
    KeLeaveCriticalRegion();

    return STATUS_SUCCESS;
}

BOOLEAN BlorgTlsCheckPin(const UCHAR* Spki, ULONG SpkiLen)
{
    UCHAR computed[TLS_HASH_LEN];

    if (!NT_SUCCESS(BlorgTlsSha256(Spki, SpkiLen, computed)))
    {
        return FALSE;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&TlsPin.Lock);

    BOOLEAN match = TlsPin.Configured && BlorgTlsConstantTimeEqual(computed, TlsPin.Value, TLS_HASH_LEN);

    ExReleasePushLockShared(&TlsPin.Lock);
    KeLeaveCriticalRegion();

    return match;
}

#define TLS_HS_STACK_SAFETY_MARGIN (PAGE_SIZE * 2)
#define TLS_HS_STACK_EXPAND_SIZE   (PAGE_SIZE * 8)

typedef enum _TLS_HS_STAGE
{
    TlsHsWaitingForServerHello,
    TlsHsWaitingForFlightRecord
} TLS_HS_STAGE;

typedef struct _TLS_HANDSHAKE_CONTEXT
{
    PKSOCKET Socket;

    LONG64 IssueQpc;
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine;
    PVOID CallerContext;

    PIO_WORKITEM WorkItem;
    ULONGLONG ServerSeq;
    NTSTATUS PendingBounceStatus;
    TLS_HS_STAGE Stage;
    ULONG TranscriptLen;
    ULONG RecordPayloadLen;
    ULONG FlightLen;

    UCHAR ClientPrivate[TLS_ECC_COORD_LEN];
    UCHAR ClientPublic[TLS_ECC_PUBKEY_LEN];
    UCHAR ServerPublic[TLS_ECC_PUBKEY_LEN];

    UCHAR Transcript[TLS_HS_TRANSCRIPT_MAX];

    UCHAR HandshakeSecret[TLS_HASH_LEN];
    UCHAR ClientHsTraffic[TLS_HASH_LEN];
    UCHAR ServerHsTraffic[TLS_HASH_LEN];

    UCHAR ClientHsKey[TLS_KEY_LEN];
    UCHAR ClientHsIv[TLS_IV_LEN];
    UCHAR ServerHsKey[TLS_KEY_LEN];
    UCHAR ServerHsIv[TLS_IV_LEN];

    UCHAR ServerLongTermKey[TLS_ECC_PUBKEY_LEN];
    UCHAR TranscriptHashThroughCert[TLS_HASH_LEN];
    UCHAR TranscriptHashThroughCertVerify[TLS_HASH_LEN];
    BOOLEAN SawEncryptedExtensions;
    BOOLEAN SawCertificate;
    BOOLEAN SawCertVerify;

    UCHAR RecordHeader[5];
    UCHAR RecordPayload[TLS_RECORD_CIPHERTEXT_MAX];

    UCHAR Flight[TLS_HS_FLIGHT_MAX];

    // In the context, not on the stack: they must outlive the send.
    UCHAR ClientHelloRecord[5 + TLS_CLIENT_HELLO_MAX_LEN];
    UCHAR ClientFinishedRecord[5 + 4 + TLS_HASH_LEN + 1 + TLS_TAG_LEN];
} TLS_HANDSHAKE_CONTEXT, *PTLS_HANDSHAKE_CONTEXT;

CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, CallerContext, WorkItem);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, WorkItem, ServerSeq);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, ServerSeq, PendingBounceStatus);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, PendingBounceStatus, Stage);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, Stage, TranscriptLen);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, TranscriptLen, RecordPayloadLen);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, RecordPayloadLen, FlightLen);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, FlightLen, ClientPrivate);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, ServerHsIv, ServerLongTermKey);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, Transcript, HandshakeSecret);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, RecordPayload, Flight);

static VOID TlsHandshakeFail(PTLS_HANDSHAKE_CONTEXT Ctx, NTSTATUS Status);

static VOID TlsHandshakeOnSendClientHello(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);

static VOID TlsHandshakeIssueReceiveRecordHeader(PTLS_HANDSHAKE_CONTEXT Ctx);
static VOID TlsHandshakeIssueReceiveRecordHeaderExpandedCallout(PVOID Parameter);
static VOID TlsHandshakeOnBulkReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);
static VOID TlsHandshakeOnReceiveRecordPayload(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);
static VOID TlsHandshakeOnReceiveServerHello(PTLS_HANDSHAKE_CONTEXT Ctx);
static NTSTATUS TlsHandshakeProcessFlightMessages(PTLS_HANDSHAKE_CONTEXT Ctx, BOOLEAN* Done);

static VOID TlsHandshakeSendClientFinished(PTLS_HANDSHAKE_CONTEXT Ctx);
static VOID TlsHandshakeOnSendClientFinished(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);

VOID BlorgTlsStartHandshakeAsync(
    PKSOCKET Socket,
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine,
    PVOID CallerContext)
{
    PTLS_HANDSHAKE_CONTEXT ctx = ExAllocatePoolZero(NonPagedPoolNx, sizeof(TLS_HANDSHAKE_CONTEXT), TLS_HS_TAG);

    if (!ctx)
    {
        Socket->Tls.State = TlsHandshakeFailed;
        CompletionRoutine(STATUS_INSUFFICIENT_RESOURCES, CallerContext);
        return;
    }

    ctx->WorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

    if (!ctx->WorkItem)
    {
        ExFreePool(ctx);
        Socket->Tls.State = TlsHandshakeFailed;
        CompletionRoutine(STATUS_INSUFFICIENT_RESOURCES, CallerContext);
        return;
    }

    ctx->Socket = Socket;
    ctx->CompletionRoutine = CompletionRoutine;
    ctx->CallerContext = CallerContext;
    ctx->Stage = TlsHsWaitingForServerHello;
    ctx->IssueQpc = BlorgStatisticsNow();

    BLORGFS_STAT_INC(HandshakesStarted);

    Socket->Tls.State = TlsHandshakeInProgress;

    UCHAR clientRandom[TLS_HANDSHAKE_RANDOM_LEN];
    NTSTATUS status = BlorgTlsEcdhGenerateKeyPair(ctx->ClientPrivate, ctx->ClientPublic);

    if (NT_SUCCESS(status))
    {
        status = BCryptGenRandom(NULL, clientRandom, TLS_HANDSHAKE_RANDOM_LEN, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    }

    ULONG clientHelloLen = 0;

    if (NT_SUCCESS(status))
    {
        const char* serverName = global.RemoteHostSniAnsi;
        size_t serverNameLenT = 0;

        if (serverName)
        {
            status = RtlStringCbLengthA(serverName, BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES, &serverNameLenT);
        }

        ULONG serverNameLen = C_CAST(ULONG, serverNameLenT);

        if (NT_SUCCESS(status))
        {
            status = BlorgTlsBuildClientHello(
                clientRandom, ctx->ClientPublic, serverName, serverNameLen,
                ctx->ClientHelloRecord + 5, C_CAST(ULONG, sizeof(ctx->ClientHelloRecord) - 5), &clientHelloLen);
        }
    }

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(ctx, status);
        return;
    }

    ctx->ClientHelloRecord[0] = 0x16;
    ctx->ClientHelloRecord[1] = 0x03;
    ctx->ClientHelloRecord[2] = 0x01;
    ctx->ClientHelloRecord[3] = C_CAST(UCHAR, clientHelloLen >> 8);
    ctx->ClientHelloRecord[4] = C_CAST(UCHAR, clientHelloLen & 0xFF);

    RtlCopyMemory(ctx->Transcript, ctx->ClientHelloRecord + 5, clientHelloLen);
    ctx->TranscriptLen = clientHelloLen;

    NTSTATUS sendStatus = BlorgSendWskAsync(
        Socket,
        ctx->ClientHelloRecord,
        5 + clientHelloLen,
        WSK_FLAG_NODELAY,
        TlsHandshakeOnSendClientHello,
        ctx);

    if (STATUS_PENDING != sendStatus)
    {
        TlsHandshakeFail(ctx, sendStatus);
    }
}

static VOID TlsHandshakeFail(PTLS_HANDSHAKE_CONTEXT Ctx, NTSTATUS Status)
{
    BLORGFS_LOG("TlsHandshakeFail: status=0x%08lX\n", Status);

    Ctx->Socket->Tls.State = TlsHandshakeFailed;

    PBLORG_TLS_HANDSHAKE_COMPLETION completionRoutine = Ctx->CompletionRoutine;
    PVOID callerContext = Ctx->CallerContext;
    PIO_WORKITEM workItem = Ctx->WorkItem;

    BLORGFS_STAT_INC(HandshakesFailed);

    RtlSecureZeroMemory(Ctx, sizeof(*Ctx));
    IoFreeWorkItem(workItem);
    ExFreePool(Ctx);

    completionRoutine(Status, callerContext);
}

static VOID TlsHandshakeOnSendClientHello(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFail(ctx, Status);
        return;
    }

    TlsHandshakeIssueReceiveRecordHeader(ctx);
}

static VOID TlsHandshakeIssueReceiveRecordHeaderExpandedCallout(PVOID Parameter)
{
    TlsHandshakeIssueReceiveRecordHeader(C_CAST(PTLS_HANDSHAKE_CONTEXT, Parameter));
}

static VOID TlsHandshakeIssueReceiveRecordHeader(PTLS_HANDSHAKE_CONTEXT Ctx)
{
    SIZE_T remainingStack = IoGetRemainingStackSize();

    if (remainingStack < TLS_HS_STACK_SAFETY_MARGIN)
    {
        NTSTATUS expandResult = KeExpandKernelStackAndCalloutEx(
            TlsHandshakeIssueReceiveRecordHeaderExpandedCallout,
            Ctx,
            TLS_HS_STACK_EXPAND_SIZE,
            FALSE,
            NULL);

        if (!NT_SUCCESS(expandResult))
        {
            TlsHandshakeFail(Ctx, STATUS_INSUFFICIENT_RESOURCES);
        }

        return;
    }

    PKSOCKET socket = Ctx->Socket;

    NTSTATUS accumulatorStatus = BlorgEnsureTlsRecvBuffer(socket);

    if (!NT_SUCCESS(accumulatorStatus))
    {
        TlsHandshakeFail(Ctx, accumulatorStatus);
        return;
    }

    ULONG buffered = socket->TlsRecvLength - socket->TlsRecvOffset;

    if (buffered >= 5)
    {
        PUCHAR record = socket->TlsRecvBuffer + socket->TlsRecvOffset;
        ULONG declaredLen = (C_CAST(ULONG, record[3]) << 8) | C_CAST(ULONG, record[4]);

        if (declaredLen > TLS_RECORD_CIPHERTEXT_MAX)
        {
            TlsHandshakeFail(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        if (buffered >= 5 + declaredLen)
        {
            RtlCopyMemory(Ctx->RecordHeader, record, 5);

            if (declaredLen)
            {
                RtlCopyMemory(Ctx->RecordPayload, record + 5, declaredLen);
            }

            Ctx->RecordPayloadLen = declaredLen;
            socket->TlsRecvOffset += 5 + declaredLen;

            TlsHandshakeOnReceiveRecordPayload(STATUS_SUCCESS, declaredLen, Ctx);
            return;
        }
    }

    if (socket->TlsRecvOffset == socket->TlsRecvLength)
    {
        socket->TlsRecvLength = 0;
        socket->TlsRecvOffset = 0;
    }
    else if (socket->TlsRecvOffset &&
        (BlorgSocketTlsRecvCapacity - socket->TlsRecvLength) < (5 + TLS_RECORD_CIPHERTEXT_MAX))
    {
        RtlMoveMemory(
            socket->TlsRecvBuffer,
            socket->TlsRecvBuffer + socket->TlsRecvOffset,
            socket->TlsRecvLength - socket->TlsRecvOffset);

        socket->TlsRecvLength -= socket->TlsRecvOffset;
        socket->TlsRecvOffset = 0;
    }

    BLORGFS_STAT_INC(TlsBulkReceives);

    NTSTATUS result = BlorgReceiveWskAsyncMdl(
        socket,
        socket->TlsRecvMdl,
        socket->TlsRecvLength,
        BlorgSocketTlsRecvCapacity - socket->TlsRecvLength,
        0,
        TlsHandshakeOnBulkReceive,
        Ctx);

    if (STATUS_PENDING != result)
    {
        TlsHandshakeFail(Ctx, result);
    }
}

static VOID TlsHandshakeOnBulkReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFail(ctx, Status);
        return;
    }

    if (0 == BytesTransferred)
    {
        TlsHandshakeFail(ctx, STATUS_CONNECTION_DISCONNECTED);
        return;
    }

    ctx->Socket->TlsRecvLength += C_CAST(ULONG, BytesTransferred);

    TlsHandshakeIssueReceiveRecordHeader(ctx);
}

static VOID TlsHandshakeOnReceiveRecordPayloadWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    TlsHandshakeOnReceiveRecordPayload(ctx->PendingBounceStatus, 0, ctx);
}

static VOID TlsHandshakeOnReceiveRecordPayload(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
    {
        ctx->PendingBounceStatus = Status;
        IoQueueWorkItem(ctx->WorkItem, TlsHandshakeOnReceiveRecordPayloadWorker, DelayedWorkQueue, ctx);
        return;
    }

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFail(ctx, Status);
        return;
    }

    UCHAR recordType = ctx->RecordHeader[0];

    if (TlsHsWaitingForServerHello == ctx->Stage)
    {
        if (0x16 != recordType)
        {
            TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        TlsHandshakeOnReceiveServerHello(ctx);
        return;
    }

    if (0x15 == recordType)
    {
        TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    if (0x14 == recordType)
    {
        TlsHandshakeIssueReceiveRecordHeader(ctx);
        return;
    }

    if (0x17 != recordType)
    {
        TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    if (ctx->RecordPayloadLen < TLS_TAG_LEN)
    {
        TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG ciphertextLen = ctx->RecordPayloadLen - TLS_TAG_LEN;

    if (ctx->FlightLen + ciphertextLen > sizeof(ctx->Flight))
    {
        TlsHandshakeFail(ctx, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    NTSTATUS decStatus = BlorgTlsAeadDecrypt(
        ctx->ServerHsKey, ctx->ServerHsIv, ctx->ServerSeq,
        ctx->RecordHeader, 5,
        ctx->RecordPayload, ciphertextLen, ctx->RecordPayload + ciphertextLen,
        ctx->Flight + ctx->FlightLen);

    if (!NT_SUCCESS(decStatus))
    {
        TlsHandshakeFail(ctx, decStatus);
        return;
    }

    ctx->ServerSeq++;

    UCHAR contentType;
    ULONG contentLen;

    if (!BlorgTlsStripInnerPlaintext(ctx->Flight + ctx->FlightLen, ciphertextLen, &contentType, &contentLen))
    {
        TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    if (0x16 != contentType)
    {
        TlsHandshakeFail(ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    ctx->FlightLen += contentLen;

    BOOLEAN done = FALSE;
    NTSTATUS processStatus = TlsHandshakeProcessFlightMessages(ctx, &done);

    if (!NT_SUCCESS(processStatus))
    {
        TlsHandshakeFail(ctx, processStatus);
        return;
    }

    if (done)
    {
        TlsHandshakeSendClientFinished(ctx);
    }
    else
    {
        TlsHandshakeIssueReceiveRecordHeader(ctx);
    }
}

static VOID TlsHandshakeOnReceiveServerHello(PTLS_HANDSHAKE_CONTEXT Ctx)
{
    if (Ctx->RecordPayloadLen < 4 || 0x02 != Ctx->RecordPayload[0])
    {
        TlsHandshakeFail(Ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG shBodyLen = (C_CAST(ULONG, Ctx->RecordPayload[1]) << 16) |
                       (C_CAST(ULONG, Ctx->RecordPayload[2]) << 8) |
                       Ctx->RecordPayload[3];

    if (4 + shBodyLen != Ctx->RecordPayloadLen)
    {
        TlsHandshakeFail(Ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    if (Ctx->TranscriptLen + Ctx->RecordPayloadLen > sizeof(Ctx->Transcript))
    {
        TlsHandshakeFail(Ctx, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    RtlCopyMemory(Ctx->Transcript + Ctx->TranscriptLen, Ctx->RecordPayload, Ctx->RecordPayloadLen);
    Ctx->TranscriptLen += Ctx->RecordPayloadLen;

    UCHAR serverRandom[TLS_HANDSHAKE_RANDOM_LEN];
    NTSTATUS status = BlorgTlsParseServerHello(Ctx->RecordPayload + 4, shBodyLen, serverRandom, Ctx->ServerPublic);

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(Ctx, status);
        return;
    }

    UCHAR zero32[32] = { 0 };
    UCHAR sharedSecret[TLS_ECC_COORD_LEN];
    UCHAR transcriptHashChSh[TLS_HASH_LEN];
    UCHAR emptyHash[TLS_HASH_LEN];
    UCHAR derivedForHandshake[TLS_HASH_LEN];

    status = BlorgTlsEcdhComputeSharedSecret(Ctx->ClientPrivate, Ctx->ClientPublic, Ctx->ServerPublic, sharedSecret);
    TLS_CHAIN_STEP(status, BlorgTlsSha256(Ctx->Transcript, Ctx->TranscriptLen, transcriptHashChSh));
    TLS_CHAIN_STEP(status, BlorgTlsSha256(NULL, 0, emptyHash));

    UCHAR earlySecret[TLS_HASH_LEN];
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExtract(zero32, 32, zero32, 32, earlySecret));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(earlySecret, TLS_HASH_LEN, "derived", emptyHash, TLS_HASH_LEN, TLS_HASH_LEN, derivedForHandshake));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExtract(derivedForHandshake, TLS_HASH_LEN, sharedSecret, TLS_ECC_COORD_LEN, Ctx->HandshakeSecret));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->HandshakeSecret, TLS_HASH_LEN, "c hs traffic", transcriptHashChSh, TLS_HASH_LEN, TLS_HASH_LEN, Ctx->ClientHsTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->HandshakeSecret, TLS_HASH_LEN, "s hs traffic", transcriptHashChSh, TLS_HASH_LEN, TLS_HASH_LEN, Ctx->ServerHsTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ServerHsTraffic, TLS_HASH_LEN, "key", NULL, 0, TLS_KEY_LEN, Ctx->ServerHsKey));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ServerHsTraffic, TLS_HASH_LEN, "iv", NULL, 0, TLS_IV_LEN, Ctx->ServerHsIv));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ClientHsTraffic, TLS_HASH_LEN, "key", NULL, 0, TLS_KEY_LEN, Ctx->ClientHsKey));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ClientHsTraffic, TLS_HASH_LEN, "iv", NULL, 0, TLS_IV_LEN, Ctx->ClientHsIv));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(Ctx, status);
        return;
    }

    Ctx->Stage = TlsHsWaitingForFlightRecord;
    TlsHandshakeIssueReceiveRecordHeader(Ctx);
}

static NTSTATUS TlsHandshakeProcessFlightMessages(PTLS_HANDSHAKE_CONTEXT Ctx, BOOLEAN* Done)
{
    ULONG msgOffset = 0;
    *Done = FALSE;

    while (msgOffset + 4 <= Ctx->FlightLen)
    {
        UCHAR msgType = Ctx->Flight[msgOffset];
        ULONG msgBodyLen = (C_CAST(ULONG, Ctx->Flight[msgOffset + 1]) << 16) |
                            (C_CAST(ULONG, Ctx->Flight[msgOffset + 2]) << 8) |
                            Ctx->Flight[msgOffset + 3];
        ULONG msgTotalLen = 4 + msgBodyLen;

        if (msgOffset + msgTotalLen > Ctx->FlightLen)
        {
            break;
        }

        const UCHAR* msgBody = Ctx->Flight + msgOffset + 4;
        NTSTATUS status = STATUS_SUCCESS;

        if (Ctx->TranscriptLen + msgTotalLen > sizeof(Ctx->Transcript))
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(Ctx->Transcript + Ctx->TranscriptLen, Ctx->Flight + msgOffset, msgTotalLen);
        Ctx->TranscriptLen += msgTotalLen;

        if (0x08 == msgType)
        {
            if (Ctx->SawEncryptedExtensions || Ctx->SawCertificate)
            {
                return STATUS_INVALID_PARAMETER;
            }

            Ctx->SawEncryptedExtensions = TRUE;
        }
        else if (0x0B == msgType)
        {
            const UCHAR* leafCert = NULL;
            ULONG leafCertLen = 0;
            const UCHAR* spki = NULL;
            ULONG spkiLen = 0;

            if (!Ctx->SawEncryptedExtensions || Ctx->SawCertificate)
            {
                return STATUS_INVALID_PARAMETER;
            }

            status = BlorgTlsParseCertificateMessage(msgBody, msgBodyLen, &leafCert, &leafCertLen);
            TLS_CHAIN_STEP(status, BlorgTlsExtractSpkiFromCertificate(leafCert, leafCertLen, &spki, &spkiLen));

            if (NT_SUCCESS(status) && !BlorgTlsCheckPin(spki, spkiLen))
            {
                BLORGFS_PRINT("TlsHandshakeProcessFlightMessages: certificate pin mismatch, rejecting\n");
                status = STATUS_TRUST_FAILURE;
            }

            TLS_CHAIN_STEP(status, BlorgTlsDecodeP256SubjectPublicKeyInfo(spki, spkiLen, Ctx->ServerLongTermKey));
            TLS_CHAIN_STEP(status, BlorgTlsSha256(Ctx->Transcript, Ctx->TranscriptLen, Ctx->TranscriptHashThroughCert));

            if (NT_SUCCESS(status))
            {
                Ctx->SawCertificate = TRUE;
            }
        }
        else if (0x0F == msgType)
        {
            UCHAR rawSignature[64];
            UCHAR verifyContent[TLS_CERT_VERIFY_CONTENT_LEN];
            UCHAR verifyDigest[TLS_HASH_LEN];

            if (!Ctx->SawCertificate || Ctx->SawCertVerify)
            {
                return STATUS_INVALID_PARAMETER;
            }

            status = BlorgTlsParseCertificateVerifyMessage(msgBody, msgBodyLen, rawSignature);
            TLS_CHAIN_STEP(status, BlorgTlsBuildServerCertVerifyContent(Ctx->TranscriptHashThroughCert, verifyContent));
            TLS_CHAIN_STEP(status, BlorgTlsSha256(verifyContent, TLS_CERT_VERIFY_CONTENT_LEN, verifyDigest));
            TLS_CHAIN_STEP(status, BlorgTlsEcdsaVerify(Ctx->ServerLongTermKey, verifyDigest, TLS_HASH_LEN, rawSignature));
            TLS_CHAIN_STEP(status, BlorgTlsSha256(Ctx->Transcript, Ctx->TranscriptLen, Ctx->TranscriptHashThroughCertVerify));

            if (NT_SUCCESS(status))
            {
                Ctx->SawCertVerify = TRUE;
            }
        }
        else if (0x14 == msgType)
        {
            UCHAR serverFinishedKey[TLS_HASH_LEN];
            UCHAR expectedFinishedMac[TLS_HASH_LEN];

            if (!Ctx->SawCertVerify || 32 != msgBodyLen)
            {
                return STATUS_INVALID_PARAMETER;
            }

            status = BlorgTlsHkdfExpandLabel(Ctx->ServerHsTraffic, TLS_HASH_LEN, "finished", NULL, 0, TLS_HASH_LEN, serverFinishedKey);
            TLS_CHAIN_STEP(status, BlorgTlsHmacSha256(serverFinishedKey, TLS_HASH_LEN, Ctx->TranscriptHashThroughCertVerify, TLS_HASH_LEN, expectedFinishedMac));

            if (NT_SUCCESS(status) && !BlorgTlsConstantTimeEqual(expectedFinishedMac, msgBody, TLS_HASH_LEN))
            {
                status = STATUS_INVALID_PARAMETER;
            }

            if (NT_SUCCESS(status))
            {
                *Done = TRUE;
            }
        }
        else
        {
            status = STATUS_INVALID_PARAMETER;
        }

        if (!NT_SUCCESS(status))
        {
            return status;
        }

        msgOffset += msgTotalLen;

        if (*Done)
        {
            break;
        }
    }

    RtlMoveMemory(Ctx->Flight, Ctx->Flight + msgOffset, Ctx->FlightLen - msgOffset);
    Ctx->FlightLen -= msgOffset;

    return STATUS_SUCCESS;
}

static VOID TlsHandshakeSendClientFinished(PTLS_HANDSHAKE_CONTEXT Ctx)
{
    UCHAR emptyHash[TLS_HASH_LEN];
    UCHAR derivedForMaster[TLS_HASH_LEN];
    UCHAR masterSecret[TLS_HASH_LEN];
    UCHAR transcriptHashThroughServerFinished[TLS_HASH_LEN];
    UCHAR zero32[32] = { 0 };
    UCHAR clientAppTraffic[TLS_HASH_LEN];
    UCHAR serverAppTraffic[TLS_HASH_LEN];
    UCHAR clientAppKey[TLS_KEY_LEN];
    UCHAR clientAppIv[TLS_IV_LEN];
    UCHAR serverAppKey[TLS_KEY_LEN];
    UCHAR serverAppIv[TLS_IV_LEN];
    UCHAR clientFinishedKey[TLS_HASH_LEN];
    UCHAR clientFinishedMac[TLS_HASH_LEN];
    NTSTATUS status;

    status = BlorgTlsSha256(NULL, 0, emptyHash);
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->HandshakeSecret, TLS_HASH_LEN, "derived", emptyHash, TLS_HASH_LEN, TLS_HASH_LEN, derivedForMaster));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExtract(derivedForMaster, TLS_HASH_LEN, zero32, 32, masterSecret));
    TLS_CHAIN_STEP(status, BlorgTlsSha256(Ctx->Transcript, Ctx->TranscriptLen, transcriptHashThroughServerFinished));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(masterSecret, TLS_HASH_LEN, "c ap traffic", transcriptHashThroughServerFinished, TLS_HASH_LEN, TLS_HASH_LEN, clientAppTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(masterSecret, TLS_HASH_LEN, "s ap traffic", transcriptHashThroughServerFinished, TLS_HASH_LEN, TLS_HASH_LEN, serverAppTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(clientAppTraffic, TLS_HASH_LEN, "key", NULL, 0, TLS_KEY_LEN, clientAppKey));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(clientAppTraffic, TLS_HASH_LEN, "iv", NULL, 0, TLS_IV_LEN, clientAppIv));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(serverAppTraffic, TLS_HASH_LEN, "key", NULL, 0, TLS_KEY_LEN, serverAppKey));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(serverAppTraffic, TLS_HASH_LEN, "iv", NULL, 0, TLS_IV_LEN, serverAppIv));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ClientHsTraffic, TLS_HASH_LEN, "finished", NULL, 0, TLS_HASH_LEN, clientFinishedKey));
    TLS_CHAIN_STEP(status, BlorgTlsHmacSha256(clientFinishedKey, TLS_HASH_LEN, transcriptHashThroughServerFinished, TLS_HASH_LEN, clientFinishedMac));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(Ctx, status);
        return;
    }

    RtlCopyMemory(Ctx->Socket->Tls.WriteKey, clientAppKey, TLS_KEY_LEN);
    RtlCopyMemory(Ctx->Socket->Tls.WriteIv, clientAppIv, TLS_IV_LEN);
    Ctx->Socket->Tls.WriteSeq = 0;

    RtlCopyMemory(Ctx->Socket->Tls.ReadKey, serverAppKey, TLS_KEY_LEN);
    RtlCopyMemory(Ctx->Socket->Tls.ReadIv, serverAppIv, TLS_IV_LEN);
    Ctx->Socket->Tls.ReadSeq = 0;

    status = BlorgTlsImportKeyHandle(clientAppKey, &Ctx->Socket->Tls.WriteKeyHandle);
    TLS_CHAIN_STEP(status, BlorgTlsImportKeyHandle(serverAppKey, &Ctx->Socket->Tls.ReadKeyHandle));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(Ctx, status);
        return;
    }

    UCHAR plaintext[4 + TLS_HASH_LEN + 1];
    plaintext[0] = 0x14;
    plaintext[1] = 0x00;
    plaintext[2] = 0x00;
    plaintext[3] = TLS_HASH_LEN;
    RtlCopyMemory(plaintext + 4, clientFinishedMac, TLS_HASH_LEN);
    plaintext[4 + TLS_HASH_LEN] = 0x16;

    ULONG recordLen = C_CAST(ULONG, sizeof(plaintext)) + TLS_TAG_LEN;
    Ctx->ClientFinishedRecord[0] = 0x17;
    Ctx->ClientFinishedRecord[1] = 0x03;
    Ctx->ClientFinishedRecord[2] = 0x03;
    Ctx->ClientFinishedRecord[3] = C_CAST(UCHAR, recordLen >> 8);
    Ctx->ClientFinishedRecord[4] = C_CAST(UCHAR, recordLen & 0xFF);

    status = BlorgTlsAeadEncrypt(
        Ctx->ClientHsKey, Ctx->ClientHsIv, 0,
        Ctx->ClientFinishedRecord, 5,
        plaintext, C_CAST(ULONG, sizeof(plaintext)),
        Ctx->ClientFinishedRecord + 5, Ctx->ClientFinishedRecord + 5 + sizeof(plaintext));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFail(Ctx, status);
        return;
    }

    NTSTATUS sendStatus = BlorgSendWskAsync(
        Ctx->Socket,
        Ctx->ClientFinishedRecord,
        C_CAST(ULONG, 5 + sizeof(plaintext) + TLS_TAG_LEN),
        WSK_FLAG_NODELAY,
        TlsHandshakeOnSendClientFinished,
        Ctx);

    if (STATUS_PENDING != sendStatus)
    {
        TlsHandshakeFail(Ctx, sendStatus);
    }
}

static VOID TlsHandshakeOnSendClientFinished(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFail(ctx, Status);
        return;
    }

    ctx->Socket->Tls.State = TlsHandshakeComplete;

    PBLORG_TLS_HANDSHAKE_COMPLETION completionRoutine = ctx->CompletionRoutine;
    PVOID callerContext = ctx->CallerContext;
    PIO_WORKITEM workItem = ctx->WorkItem;

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (statsBlock)
    {
        statsBlock->HandshakesCompleted++;

        BlorgStatisticsRecordLatency(
            &statsBlock->HandshakeLatencySumUs,
            &statsBlock->HandshakeLatencyMaxUs,
            NULL,
            BlorgStatisticsNow() - ctx->IssueQpc);
    }

    RtlSecureZeroMemory(ctx, sizeof(*ctx));
    IoFreeWorkItem(workItem);
    ExFreePool(ctx);

    completionRoutine(STATUS_SUCCESS, callerContext);
}
