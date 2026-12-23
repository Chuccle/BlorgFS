#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"
#include "TlsRecord.h"

//
// Kernel-specific I/O glue for the TLS handshake -- see TlsHandshake.h.
// All protocol logic (message construction/parsing, key schedule, crypto)
// lives in Tls.c; this file drives that sequence as an async,
// WSK-completion-driven state machine instead of blocking Winsock calls.
//

#define TLS_HS_TAG 'HSLT'

//
// One step of a fail-fast chain: run Expression and assign its status to
// Status, unless Status already holds a failure, in which case that first
// failure is what survives.
//
// The key schedule is thirty-odd of these in a row -- derive, extract,
// expand, hash, import -- where every step consumes the previous step's
// output and none of them is individually interesting. Written out, each
// was `if (NT_SUCCESS(status)) status = Something(...);` on one line, which
// is thirty-one violations of this project's brace rule and, worse, thirty
// one restatements of the same sequencing idea in a form a reader has to
// re-parse each time to confirm it is the same one.
//
// Bracing them all would have satisfied the rule and quadrupled the line
// count of a section whose value is that the sequence is readable as a
// sequence. Naming the idiom once removes the branch instead of formatting
// it: the chain reads as the list of derivations it is, and the
// short-circuit is stated in a single place where it can be checked.
//
// Status is evaluated more than once, so it must be a plain lvalue -- every
// use here passes a local named `status`. Expression is evaluated at most
// once, and not at all once the chain has failed, which is the point.
//
#define TLS_CHAIN_STEP(Status, Expression) ((Status) = NT_SUCCESS(Status) ? (Expression) : (Status))

#define TLS_HS_FLIGHT_MAX     32768  // 2x max record: comfortable headroom for
                                      // a flight spanning a couple of records
#define TLS_HS_TRANSCRIPT_MAX  8192  // generous headroom for a realistic cert chain

//
// Configured certificate pin, protected by a single push lock so
// Configured is never TRUE while Value is only half-written.
//
typedef struct _TLS_PIN_STATE
{
    EX_PUSH_LOCK Lock;          // guards Value and Configured together
    UCHAR Value[TLS_HASH_LEN];  // SHA-256 of the pinned certificate's SPKI
    BOOLEAN Configured;         // TRUE once a pin has been set
} TLS_PIN_STATE;

static TLS_PIN_STATE TlsPin;

//
// EX_PUSH_LOCK's zero-initialized state happens to be directly usable on
// real hardware, but every other push lock in this driver (PathCache.c,
// Structs.c) is explicitly initialized before first use, and TlsPin.Lock
// was the one silent exception. Called once from DriverEntry, ahead of the
// registry read that may call BlorgTlsSetPin.
//
VOID BlorgTlsHandshakeGlobalInit(VOID)
{
    ExInitializePushLock(&TlsPin.Lock);
}

//
// Sets the configured certificate pin under exclusive lock so a concurrent
// reader in BlorgTlsCheckPin never observes Configured=TRUE with a partially
// written Value.
//
VOID BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN])
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&TlsPin.Lock);

    RtlCopyMemory(TlsPin.Value, Pin, TLS_HASH_LEN);
    TlsPin.Configured = TRUE;

    ExReleasePushLockExclusive(&TlsPin.Lock);
    KeLeaveCriticalRegion();
}

//
// Hashes the given SPKI and compares it to the configured pin in constant
// time. Returns FALSE (fail closed) if no pin has been configured yet --
// the explicit Configured check fails closed rather than relying on an
// all-zero Value never matching a real SHA-256 digest.
//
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

// Per-handshake state carried across the async WSK completion chain.
// Fields are ordered by alignment: pointers and 64-bit values, then the
// 32-bit values, then the byte buffers.
typedef struct _TLS_HANDSHAKE_CONTEXT
{
    PKSOCKET Socket;                                    // socket the handshake runs over

    //
    // QPC stamp taken as the handshake starts, so both terminal paths can
    // report how long it took (Statistics.h). Handshake latency is
    // per-connection rather than per-request, and lands squarely on
    // stream startup: a fresh stream opens several connections at once as
    // Cc's read-ahead fans out, each paying this before its first byte moves.
    // Captured into a local before the context is zeroed on the way out.
    //
    LONG64 IssueQpc;
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine;   // called when the handshake finishes/fails
    PVOID CallerContext;                                 // opaque context passed to CompletionRoutine

    //
    // Carries the drain to PASSIVE_LEVEL, which every CNG call in the
    // handshake needs (TlsHandshakeOnReceive). Preallocated so that hop
    // cannot fail.
    //
    PIO_WORKITEM WorkItem;
    ULONGLONG ServerSeq;             // server record sequence number during handshake
    TLS_HS_STAGE Stage;              // current wait state in the handshake
    ULONG TranscriptLen;             // bytes currently in Transcript
    ULONG FlightLen;                 // bytes currently in Flight

    UCHAR ClientPrivate[TLS_ECC_COORD_LEN];   // our ephemeral ECDHE private scalar
    UCHAR ClientPublic[TLS_ECC_PUBKEY_LEN];   // our ephemeral ECDHE public point
    UCHAR ServerPublic[TLS_ECC_PUBKEY_LEN];   // server's ECDHE public point from ServerHello

    UCHAR Transcript[TLS_HS_TRANSCRIPT_MAX];  // running handshake transcript for hashing

    UCHAR HandshakeSecret[TLS_HASH_LEN];    // HKDF handshake secret
    UCHAR ClientHsTraffic[TLS_HASH_LEN];    // client handshake traffic secret
    UCHAR ServerHsTraffic[TLS_HASH_LEN];    // server handshake traffic secret

    UCHAR ClientHsKey[TLS_KEY_LEN];   // derived client handshake AEAD key
    UCHAR ClientHsIv[TLS_IV_LEN];     // derived client handshake static IV
    UCHAR ServerHsKey[TLS_KEY_LEN];   // derived server handshake AEAD key
    UCHAR ServerHsIv[TLS_IV_LEN];     // derived server handshake static IV

    UCHAR ServerLongTermKey[TLS_ECC_PUBKEY_LEN];           // server's certificate public key
    UCHAR TranscriptHashThroughCert[TLS_HASH_LEN];         // transcript hash up to Certificate
    UCHAR TranscriptHashThroughCertVerify[TLS_HASH_LEN];   // transcript hash up to CertificateVerify
    BOOLEAN SawEncryptedExtensions;   // EncryptedExtensions message received
    BOOLEAN SawCertificate;           // Certificate message received
    BOOLEAN SawCertVerify;            // CertificateVerify message received

    //
    // Decrypted handshake bytes not yet fully message-parsed (a record's
    // decrypted content may end mid-message if the peer fragments a
    // large Certificate across multiple records).
    //
    UCHAR Flight[TLS_HS_FLIGHT_MAX];   // decrypted, not-yet-parsed handshake bytes

    //
    // On-wire buffers for the two outgoing messages -- must stay valid
    // until their async send completes, so they live in the context, not
    // on a stack frame that may already have unwound.
    //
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

//
// Starts the TLS handshake state machine on a fresh socket: allocates the
// handshake context and its work item, generates the client's ephemeral
// ECDHE key pair and ClientHello random, builds and sends the ClientHello
// record, then waits for the server's response.
// The SNI extension carries global.RemoteHostSniAnsi (Driver.h) -- the
// configured hostname without any port suffix -- so a TLS-terminating
// backend that picks its certificate by SNI sees the same name the
// driver resolved. It is NULL (and the extension omitted, which is
// always legal) when the host is an IP literal, which RFC 6066 forbids
// in SNI. Its length is measured with RtlStringCbLengthA against
// BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES (Driver.h), the same bound the
// string was allocated under. The ClientHello's legacy_record_version is
// 0x0301, which RFC 8446 5.1 allows only on a connection's first record.
//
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

//
// Ends the handshake either way: settles the socket's state and the
// counters, tears down the context and calls the caller back. The context
// is zeroed before the pool free -- it holds the ephemeral ECDHE private
// scalar and every handshake secret and traffic key, and freed pool keeps
// its contents.
//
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

//
// Completion for the ClientHello send: on success, starts waiting for the
// server's first record.
//
static VOID TlsHandshakeOnSendClientHello(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    PTLS_HANDSHAKE_CONTEXT ctx = C_CAST(PTLS_HANDSHAKE_CONTEXT, Context);

    if (!NT_SUCCESS(Status))
    {
        TlsHandshakeFinish(ctx, Status);
        return;
    }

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

//
// Completion for a ciphertext receive. A zero-byte one is the peer closing,
// which is always premature here: the handshake only receives while it still
// needs a record.
//
// The records are drained from the work item even when this runs at
// PASSIVE_LEVEL. The CNG calls behind the drain need that level, which a WSK
// completion does not promise, and a fresh stack per receive means a peer
// sending a byte at a time cannot nest receives that complete inline.
//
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

//
// Takes every whole record out of the connection's accumulator and receives
// again if the server's flight is not finished. Whatever arrived behind its
// Finished -- a NewSessionTicket, typically -- stays there for the first
// request to drain.
//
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

//
// One record of the server's flight; Done is set once its Finished has been
// verified. The first must be the ServerHello. After it the legal outer
// types are change_cipher_spec, a middlebox-compatibility no-op (RFC 8446
// Appendix D.4), and application_data, which carries the encrypted flight.
// Anything else, an alert included, fails the handshake.
//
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

//
// Parses the ServerHello message, appends it to the transcript, and derives
// the handshake secret and traffic keys (RFC 8446 7.1) from the ECDH shared
// secret, transitioning to waiting for the encrypted flight.
//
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

//
// Drains as many complete handshake messages as are available from the
// front of Ctx->Flight, processing each as it's identified. Leftover
// partial-message bytes are shifted to the front for the next record.
// Message type codes handled: 0x08 EncryptedExtensions (nothing needed
// from it, must follow directly after none seen yet and before
// Certificate -- any other order or a duplicate fails the handshake),
// 0x0B Certificate, 0x0F CertificateVerify, 0x14 Finished; each of the
// latter three requires the prior one(s) already seen and rejects a
// duplicate or out-of-order arrival. Any other message type fails the
// handshake. A pin mismatch on the Certificate message (BlorgTlsCheckPin
// failing on an otherwise cryptographically well-formed certificate, or
// no pin configured at all) returns STATUS_TRUST_FAILURE, distinct from
// the generic STATUS_INVALID_PARAMETER every other parse failure here uses.
// It is a system status so it reaches the application as a Win32 error
// with a message, ERROR_TRUST_FAILURE, which is also what
// RtlNtStatusToDosError gives Schannel's SEC_E_UNTRUSTED_ROOT; a
// customer-defined one surfaces as "Unknown error".
//
// SECURITY NOTE: this verifies the server's CertificateVerify signature
// (proof it holds the private key for the certificate it presented), the
// Finished MAC (proof of a correctly-completed key exchange), and that
// the leaf certificate's SPKI matches the configured pin (BlorgTlsCheckPin) --
// proof it's the *right* key, not just *some* valid key. A handshake
// completed by this code is authenticated exactly as strongly as
// whatever pin is currently configured (BlorgTlsSetPin) -- if none ever was,
// BlorgTlsCheckPin fails closed and no Certificate message can pass this check.
//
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

//
// Derives the master secret and application traffic keys, installs those on
// the socket as key handles usable at DISPATCH_LEVEL (Tls.h), then encrypts
// and sends the client Finished.
//
// The socket's keys can change before that send because it does not use
// them: the client Finished is the last message under the handshake keys
// (RFC 8446 4.4.4), and those are the context's. Sequence numbers start
// again at 0 for the new keys. The Finished plaintext's trailing byte is its
// inner content type (RFC 8446 5.2).
//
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

//
// Completion for the client Finished send: on success, marks the socket's
// TLS state complete and invokes the caller's completion routine. The
// context is zeroed before the pool free for the same reason as in
// TlsHandshakeFail -- the handshake secrets it holds must not survive
// into recycled pool.
//
static VOID TlsHandshakeOnSendClientFinished(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    TlsHandshakeFinish(C_CAST(PTLS_HANDSHAKE_CONTEXT, Context), Status);
}
