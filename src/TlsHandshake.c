#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"
#include "TlsRecord.h"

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

VOID BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN])
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&TlsPin.Lock);

    RtlCopyMemory(TlsPin.Value, Pin, TLS_HASH_LEN);
    TlsPin.Configured = TRUE;

    ExReleasePushLockExclusive(&TlsPin.Lock);
    KeLeaveCriticalRegion();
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
    TLS_HS_STAGE Stage;
    ULONG TranscriptLen;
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

    UCHAR Flight[TLS_HS_FLIGHT_MAX];

    // In the context, not on the stack: they must outlive the send.
    UCHAR ClientHelloRecord[TLS_RECORD_HEADER_LEN + TLS_CLIENT_HELLO_MAX_LEN];
    UCHAR ClientFinishedRecord[TLS_RECORD_HEADER_LEN + 4 + TLS_HASH_LEN + 1 + TLS_TAG_LEN];
} TLS_HANDSHAKE_CONTEXT, *PTLS_HANDSHAKE_CONTEXT;

CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, CallerContext, WorkItem);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, WorkItem, ServerSeq);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, ServerSeq, Stage);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, Stage, TranscriptLen);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, TranscriptLen, FlightLen);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, FlightLen, ClientPrivate);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, ServerHsIv, ServerLongTermKey);
CHECK_PADDING_BETWEEN(TLS_HANDSHAKE_CONTEXT, Transcript, HandshakeSecret);

static VOID TlsHandshakeFinish(PTLS_HANDSHAKE_CONTEXT Ctx, NTSTATUS Status);
static VOID TlsHandshakeOnSendClientHello(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);
static VOID TlsHandshakeReceive(PTLS_HANDSHAKE_CONTEXT Ctx);
static VOID TlsHandshakeOnReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context);
static IO_WORKITEM_ROUTINE TlsHandshakeDrainWorker;
static NTSTATUS TlsHandshakeProcessRecord(PTLS_HANDSHAKE_CONTEXT Ctx, PUCHAR Record, ULONG PayloadLen, BOOLEAN* Done);
static NTSTATUS TlsHandshakeProcessServerHello(PTLS_HANDSHAKE_CONTEXT Ctx, const UCHAR* Message, ULONG MessageLen);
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

    ctx->Socket = Socket;
    ctx->CompletionRoutine = CompletionRoutine;
    ctx->CallerContext = CallerContext;
    ctx->Stage = TlsHsWaitingForServerHello;
    ctx->IssueQpc = BlorgStatisticsNow();

    BLORGFS_STAT_INC(HandshakesStarted);

    Socket->Tls.State = TlsHandshakeInProgress;

    ctx->WorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

    if (!ctx->WorkItem)
    {
        TlsHandshakeFinish(ctx, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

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
                ctx->ClientHelloRecord + TLS_RECORD_HEADER_LEN, TLS_CLIENT_HELLO_MAX_LEN, &clientHelloLen);
        }
    }

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFinish(ctx, status);
        return;
    }

    BlorgTlsPutRecordHeader(ctx->ClientHelloRecord, TLS_CONTENT_HANDSHAKE, clientHelloLen);
    ctx->ClientHelloRecord[2] = 0x01;

    RtlCopyMemory(ctx->Transcript, ctx->ClientHelloRecord + TLS_RECORD_HEADER_LEN, clientHelloLen);
    ctx->TranscriptLen = clientHelloLen;

    NTSTATUS sendStatus = BlorgSendWskAsync(
        Socket,
        ctx->ClientHelloRecord,
        TLS_RECORD_HEADER_LEN + clientHelloLen,
        WSK_FLAG_NODELAY,
        TlsHandshakeOnSendClientHello,
        ctx);

    if (STATUS_PENDING != sendStatus)
    {
        TlsHandshakeFinish(ctx, sendStatus);
    }
}

// Zeroed: freed pool keeps its contents.
static VOID TlsHandshakeFinish(PTLS_HANDSHAKE_CONTEXT Ctx, NTSTATUS Status)
{
    PBLORG_TLS_HANDSHAKE_COMPLETION completionRoutine = Ctx->CompletionRoutine;
    PVOID callerContext = Ctx->CallerContext;
    PIO_WORKITEM workItem = Ctx->WorkItem;

    if (NT_SUCCESS(Status))
    {
        Ctx->Socket->Tls.State = TlsHandshakeComplete;

        PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

        if (statsBlock)
        {
            statsBlock->HandshakesCompleted++;

            BlorgStatisticsRecordLatency(
                &statsBlock->HandshakeLatencySumUs,
                &statsBlock->HandshakeLatencyMaxUs,
                NULL,
                BlorgStatisticsNow() - Ctx->IssueQpc);
        }
    }
    else
    {
        BLORGFS_LOG("TlsHandshakeFinish: status=0x%08lX\n", Status);

        Ctx->Socket->Tls.State = TlsHandshakeFailed;
        BLORGFS_STAT_INC(HandshakesFailed);
    }

    RtlSecureZeroMemory(Ctx, sizeof(*Ctx));

    if (workItem)
    {
        IoFreeWorkItem(workItem);
    }

    ExFreePool(Ctx);

    completionRoutine(Status, callerContext);
}

static VOID TlsHandshakeOnSendClientHello(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFinish(ctx, Status);
        return;
    }

    BlorgStartWskReceiveDeadline(ctx->Socket);
    TlsHandshakeReceive(ctx);
}

static VOID TlsHandshakeReceive(PTLS_HANDSHAKE_CONTEXT Ctx)
{
    NTSTATUS status = BlorgTlsReceive(Ctx->Socket, TlsHandshakeOnReceive, Ctx);

    if (STATUS_PENDING != status)
    {
        TlsHandshakeFinish(Ctx, status);
    }
}

// Always from the work item: the CNG calls need PASSIVE_LEVEL.
static VOID TlsHandshakeOnReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (NT_SUCCESS(Status) && 0 == BytesTransferred)
    {
        Status = STATUS_CONNECTION_DISCONNECTED;
    }

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFinish(ctx, Status);
        return;
    }

    ctx->Socket->TlsRecvLength += C_CAST(ULONG, BytesTransferred);

    IoQueueWorkItem(ctx->WorkItem, TlsHandshakeDrainWorker, DelayedWorkQueue, ctx);
}

static VOID TlsHandshakeDrainWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    for (;;)
    {
        PUCHAR record;
        ULONG payloadLen;
        BOOLEAN done = FALSE;
        NTSTATUS status = BlorgTlsNextRecord(ctx->Socket, &record, &payloadLen);

        if (STATUS_PENDING == status)
        {
            TlsHandshakeReceive(ctx);
            return;
        }

        TLS_CHAIN_STEP(status, TlsHandshakeProcessRecord(ctx, record, payloadLen, &done));

        if (!NT_SUCCESS(status))
        {
            TlsHandshakeFinish(ctx, status);
            return;
        }

        if (done)
        {
            TlsHandshakeSendClientFinished(ctx);
            return;
        }
    }
}

static NTSTATUS TlsHandshakeProcessRecord(PTLS_HANDSHAKE_CONTEXT Ctx, PUCHAR Record, ULONG PayloadLen, BOOLEAN* Done)
{
    const UCHAR recordType = Record[0];
    PUCHAR payload = Record + TLS_RECORD_HEADER_LEN;

    if (TlsHsWaitingForServerHello == Ctx->Stage)
    {
        return (TLS_CONTENT_HANDSHAKE == recordType) ?
            TlsHandshakeProcessServerHello(Ctx, payload, PayloadLen) : STATUS_INVALID_PARAMETER;
    }

    if (TLS_CONTENT_CHANGE_CIPHER_SPEC == recordType)
    {
        return STATUS_SUCCESS;
    }

    if (TLS_CONTENT_APPLICATION_DATA != recordType || PayloadLen < TLS_TAG_LEN)
    {
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG ciphertextLen = PayloadLen - TLS_TAG_LEN;
    PUCHAR plaintext = Ctx->Flight + Ctx->FlightLen;

    if (Ctx->FlightLen + ciphertextLen > sizeof(Ctx->Flight))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = BlorgTlsAeadDecrypt(
        Ctx->ServerHsKey, Ctx->ServerHsIv, Ctx->ServerSeq,
        Record, TLS_RECORD_HEADER_LEN,
        payload, ciphertextLen, payload + ciphertextLen,
        plaintext);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    Ctx->ServerSeq++;

    UCHAR contentType;
    ULONG contentLen;

    if (!BlorgTlsStripInnerPlaintext(plaintext, ciphertextLen, &contentType, &contentLen) ||
        TLS_CONTENT_HANDSHAKE != contentType)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->FlightLen += contentLen;

    return TlsHandshakeProcessFlightMessages(Ctx, Done);
}

static NTSTATUS TlsHandshakeProcessServerHello(PTLS_HANDSHAKE_CONTEXT Ctx, const UCHAR* Message, ULONG MessageLen)
{
    if (MessageLen < 4 || TLS_MESSAGE_SERVER_HELLO != Message[0] || BlorgTlsGetUint24(Message + 1) != MessageLen - 4)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Ctx->TranscriptLen + MessageLen > sizeof(Ctx->Transcript))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(Ctx->Transcript + Ctx->TranscriptLen, Message, MessageLen);
    Ctx->TranscriptLen += MessageLen;

    UCHAR serverRandom[TLS_HANDSHAKE_RANDOM_LEN];
    NTSTATUS status = BlorgTlsParseServerHello(Message + 4, MessageLen - 4, serverRandom, Ctx->ServerPublic);

    if (!NT_SUCCESS(status))
    {
        return status;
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
    TLS_CHAIN_STEP(status, BlorgTlsDeriveTrafficKey(Ctx->ServerHsTraffic, Ctx->ServerHsKey, Ctx->ServerHsIv));
    TLS_CHAIN_STEP(status, BlorgTlsDeriveTrafficKey(Ctx->ClientHsTraffic, Ctx->ClientHsKey, Ctx->ClientHsIv));

    if (NT_SUCCESS(status))
    {
        Ctx->Stage = TlsHsWaitingForFlightRecord;
    }

    return status;
}

static NTSTATUS TlsHandshakeProcessFlightMessages(PTLS_HANDSHAKE_CONTEXT Ctx, BOOLEAN* Done)
{
    ULONG msgOffset = 0;
    *Done = FALSE;

    while (msgOffset + 4 <= Ctx->FlightLen)
    {
        UCHAR msgType = Ctx->Flight[msgOffset];
        ULONG msgBodyLen = BlorgTlsGetUint24(Ctx->Flight + msgOffset + 1);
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

        if (TLS_MESSAGE_ENCRYPTED_EXTENSIONS == msgType)
        {
            if (Ctx->SawEncryptedExtensions || Ctx->SawCertificate)
            {
                return STATUS_INVALID_PARAMETER;
            }

            Ctx->SawEncryptedExtensions = TRUE;
        }
        else if (TLS_MESSAGE_CERTIFICATE == msgType)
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
        else if (TLS_MESSAGE_CERTIFICATE_VERIFY == msgType)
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
        else if (TLS_MESSAGE_FINISHED == msgType)
        {
            UCHAR serverFinishedKey[TLS_HASH_LEN];
            UCHAR expectedFinishedMac[TLS_HASH_LEN];

            if (!Ctx->SawCertVerify || TLS_HASH_LEN != msgBodyLen)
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
    PTLS_CONNECTION_STATE tls = &Ctx->Socket->Tls;
    UCHAR emptyHash[TLS_HASH_LEN];
    UCHAR derivedForMaster[TLS_HASH_LEN];
    UCHAR masterSecret[TLS_HASH_LEN];
    UCHAR transcriptHashThroughServerFinished[TLS_HASH_LEN];
    UCHAR zero32[32] = { 0 };
    UCHAR clientAppTraffic[TLS_HASH_LEN];
    UCHAR serverAppTraffic[TLS_HASH_LEN];
    UCHAR clientAppKey[TLS_KEY_LEN];
    UCHAR serverAppKey[TLS_KEY_LEN];
    UCHAR clientFinishedKey[TLS_HASH_LEN];
    UCHAR clientFinishedMac[TLS_HASH_LEN];
    NTSTATUS status;

    status = BlorgTlsSha256(NULL, 0, emptyHash);
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->HandshakeSecret, TLS_HASH_LEN, "derived", emptyHash, TLS_HASH_LEN, TLS_HASH_LEN, derivedForMaster));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExtract(derivedForMaster, TLS_HASH_LEN, zero32, 32, masterSecret));
    TLS_CHAIN_STEP(status, BlorgTlsSha256(Ctx->Transcript, Ctx->TranscriptLen, transcriptHashThroughServerFinished));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(masterSecret, TLS_HASH_LEN, "c ap traffic", transcriptHashThroughServerFinished, TLS_HASH_LEN, TLS_HASH_LEN, clientAppTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(masterSecret, TLS_HASH_LEN, "s ap traffic", transcriptHashThroughServerFinished, TLS_HASH_LEN, TLS_HASH_LEN, serverAppTraffic));
    TLS_CHAIN_STEP(status, BlorgTlsDeriveTrafficKey(clientAppTraffic, clientAppKey, tls->WriteIv));
    TLS_CHAIN_STEP(status, BlorgTlsDeriveTrafficKey(serverAppTraffic, serverAppKey, tls->ReadIv));
    TLS_CHAIN_STEP(status, BlorgTlsImportKeyHandle(clientAppKey, &tls->WriteKeyHandle));
    TLS_CHAIN_STEP(status, BlorgTlsImportKeyHandle(serverAppKey, &tls->ReadKeyHandle));
    TLS_CHAIN_STEP(status, BlorgTlsHkdfExpandLabel(Ctx->ClientHsTraffic, TLS_HASH_LEN, "finished", NULL, 0, TLS_HASH_LEN, clientFinishedKey));
    TLS_CHAIN_STEP(status, BlorgTlsHmacSha256(clientFinishedKey, TLS_HASH_LEN, transcriptHashThroughServerFinished, TLS_HASH_LEN, clientFinishedMac));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFinish(Ctx, status);
        return;
    }

    tls->WriteSeq = 0;
    tls->ReadSeq = 0;

    UCHAR plaintext[4 + TLS_HASH_LEN + 1];
    plaintext[0] = TLS_MESSAGE_FINISHED;
    BlorgTlsPutUint24(plaintext + 1, TLS_HASH_LEN);
    RtlCopyMemory(plaintext + 4, clientFinishedMac, TLS_HASH_LEN);
    plaintext[4 + TLS_HASH_LEN] = TLS_CONTENT_HANDSHAKE;

    PUCHAR ciphertext = Ctx->ClientFinishedRecord + TLS_RECORD_HEADER_LEN;

    BlorgTlsPutRecordHeader(Ctx->ClientFinishedRecord, TLS_CONTENT_APPLICATION_DATA, sizeof(plaintext) + TLS_TAG_LEN);

    status = BlorgTlsAeadEncrypt(
        Ctx->ClientHsKey, Ctx->ClientHsIv, 0,
        Ctx->ClientFinishedRecord, TLS_RECORD_HEADER_LEN,
        plaintext, sizeof(plaintext),
        ciphertext, ciphertext + sizeof(plaintext));

    if (!NT_SUCCESS(status))
    {
        TlsHandshakeFinish(Ctx, status);
        return;
    }

    NTSTATUS sendStatus = BlorgSendWskAsync(
        Ctx->Socket,
        Ctx->ClientFinishedRecord,
        sizeof(Ctx->ClientFinishedRecord),
        WSK_FLAG_NODELAY,
        TlsHandshakeOnSendClientFinished,
        Ctx);

    if (STATUS_PENDING != sendStatus)
    {
        TlsHandshakeFinish(Ctx, sendStatus);
    }
}

static VOID TlsHandshakeOnSendClientFinished(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    TlsHandshakeFinish(C_CAST(PTLS_HANDSHAKE_CONTEXT, Context), Status);
}
