//
// CBMC proof harness for the real TlsHandshake.c from the first byte a server
// sends to the client's Finished.
//
// The cryptography and the parsers in Tls.c are stand-ins that check what they
// are given is all there and answer anything, success included, so what is
// proved is this file's own part: which bytes it hands them, in what order the
// server's messages must come, and that a handshake ends once. Tls.c's parsers
// have proofs of their own.
//
// TlsHandshakeRecordHarness takes one record from any state the handshake can
// be in and shows it leaves another, so it covers a flight of any number of
// records. TlsHandshakeReceiveHarness follows a receive through the drain to
// whatever comes next. Copies into the transcript and within the flight are
// recorded rather than made, since what they hold is anything already.
//

#include "Proof.h"
#include "Driver.h"
#include "Socket.h"

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length);
static VOID WipeBytes(PVOID Destination, SIZE_T Length);

#undef RtlCopyMemory
#undef RtlMoveMemory
#undef RtlSecureZeroMemory
#define RtlCopyMemory CopyBytes
#define RtlMoveMemory CopyBytes
#define RtlSecureZeroMemory WipeBytes

#define BlorgTlsGetUint24 AnyUint24
static ULONG AnyUint24(const UCHAR* Buffer);

#include "TlsHandshake.c"

//
// Enough, because the drain takes each record from whatever state the last one
// left, and that is any state to begin with (Consistent).
//
#define RECORDS_MAX 1

struct GLOBAL global;

static KSOCKET Socket;
static PTLS_HANDSHAKE_CONTEXT Handshake;

//
// What has been shown of the server: that its key is the pinned one, that it
// holds that key, and that it saw the handshake this side did.
//
static BOOLEAN KeyPinned;
static BOOLEAN KeyProved;
static BOOLEAN FinishedProved;

static ULONG RecordsLeft;

//
// The receive's proof keeps each record to one message. What more can do to
// the handshake is the record's proof, and one can end in every way they can.
//
static BOOLEAN OneMessage;
static ULONG Receives;
static ULONG Sends;
static ULONG Completions;
static ULONG WorkItemFrees;
static NTSTATUS CompletedStatus;
static BOOLEAN Wiped;
static BOOLEAN Freed;

static NTSTATUS AnyStatus(void)
{
    NTSTATUS status;

    return status;
}

static NTSTATUS AnyFailureOrPending(void)
{
    NTSTATUS status;
    __CPROVER_assume(STATUS_PENDING == status || !NT_SUCCESS(status));

    return status;
}

#define READS(Pointer, Length) __CPROVER_assert(__CPROVER_r_ok((Pointer), (Length)), "what it is given to read is there")
#define WRITES(Pointer, Length) __CPROVER_assert(__CPROVER_w_ok((Pointer), (Length)), "what it is given to fill is there")

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    READS(Source, Length);
    WRITES(Destination, Length);
}

//
// A length the server chose. CBMC runs out of memory reading one from where
// it might be in the flight.
//
static ULONG AnyUint24(const UCHAR* Buffer)
{
    ULONG value;

    READS(Buffer, 3);
    __CPROVER_assume(value <= 0xFFFFFF);
    __CPROVER_assume(!OneMessage || value + 4 >= Handshake->FlightLen);

    return value;
}

static VOID WipeBytes(PVOID Destination, SIZE_T Length)
{
    __CPROVER_assert(Destination == Handshake && sizeof(*Handshake) == Length, "the whole context is wiped");
    Wiped = TRUE;
}

NTSTATUS BlorgTlsSha256(const UCHAR* TLS_RESTRICT Data, ULONG DataLen, UCHAR Out[TLS_HASH_LEN])
{
    if (0 != DataLen)
    {
        READS(Data, DataLen);
    }

    WRITES(Out, TLS_HASH_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsHmacSha256(const UCHAR* TLS_RESTRICT Key, ULONG KeyLen, const UCHAR* TLS_RESTRICT Data, ULONG DataLen, UCHAR Out[TLS_HASH_LEN])
{
    READS(Key, KeyLen);
    READS(Data, DataLen);
    WRITES(Out, TLS_HASH_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsHkdfExtract(const UCHAR* TLS_RESTRICT Salt, ULONG SaltLen, const UCHAR* TLS_RESTRICT Ikm, ULONG IkmLen, UCHAR Out[TLS_HASH_LEN])
{
    READS(Salt, SaltLen);
    READS(Ikm, IkmLen);
    WRITES(Out, TLS_HASH_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsHkdfExpandLabel(const UCHAR* TLS_RESTRICT Secret, ULONG SecretLen, const char* TLS_RESTRICT Label,
    const UCHAR* TLS_RESTRICT Context, ULONG ContextLen, ULONG Length, UCHAR* TLS_RESTRICT Out)
{
    READS(Secret, SecretLen);

    if (0 != ContextLen)
    {
        READS(Context, ContextLen);
    }

    WRITES(Out, Length);

    return AnyStatus();
}

NTSTATUS BlorgTlsDeriveTrafficKey(const UCHAR TrafficSecret[TLS_HASH_LEN], UCHAR KeyOut[TLS_KEY_LEN], UCHAR IvOut[TLS_IV_LEN])
{
    READS(TrafficSecret, TLS_HASH_LEN);
    WRITES(KeyOut, TLS_KEY_LEN);
    WRITES(IvOut, TLS_IV_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsImportKeyHandle(const UCHAR Key[TLS_KEY_LEN], BCRYPT_KEY_HANDLE* KeyHandleOut)
{
    READS(Key, TLS_KEY_LEN);
    WRITES(KeyHandleOut, sizeof(*KeyHandleOut));

    return AnyStatus();
}

NTSTATUS BlorgTlsAeadEncrypt(const UCHAR Key[TLS_KEY_LEN], const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen, const UCHAR* TLS_RESTRICT Plaintext, ULONG PlaintextLen,
    UCHAR* TLS_RESTRICT CiphertextOut, UCHAR TagOut[TLS_TAG_LEN])
{
    READS(Aad, AadLen);
    READS(Plaintext, PlaintextLen);
    WRITES(CiphertextOut, PlaintextLen);
    WRITES(TagOut, TLS_TAG_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsAeadDecrypt(const UCHAR Key[TLS_KEY_LEN], const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen, const UCHAR* TLS_RESTRICT Ciphertext, ULONG CiphertextLen,
    const UCHAR Tag[TLS_TAG_LEN], UCHAR* TLS_RESTRICT PlaintextOut)
{
    READS(Aad, AadLen);
    READS(Ciphertext, CiphertextLen);
    READS(Tag, TLS_TAG_LEN);
    WRITES(PlaintextOut, CiphertextLen);
    __CPROVER_assert(PlaintextOut + CiphertextLen <= Handshake->Flight + sizeof(Handshake->Flight), "a record's plaintext ends inside the flight");
    __CPROVER_assert(SeqNum == Handshake->ServerSeq, "each record is decrypted under its own number");

    return AnyStatus();
}

BOOLEAN BlorgTlsStripInnerPlaintext(const UCHAR* Plaintext, ULONG PlaintextLen, UCHAR* ContentTypeOut, ULONG* ContentLenOut)
{
    UCHAR contentType;
    ULONG contentLen;
    BOOLEAN stripped;

    READS(Plaintext, PlaintextLen);
    __CPROVER_assume(!stripped || contentLen < PlaintextLen);

    *ContentTypeOut = contentType;
    *ContentLenOut = contentLen;

    return stripped;
}

NTSTATUS BlorgTlsEcdhComputeSharedSecret(const UCHAR OwnPrivateKey[TLS_ECC_COORD_LEN], const UCHAR OwnPublicKey[TLS_ECC_PUBKEY_LEN],
    const UCHAR PeerPublicKey[TLS_ECC_PUBKEY_LEN], UCHAR SharedSecretOut[TLS_ECC_COORD_LEN])
{
    READS(OwnPrivateKey, TLS_ECC_COORD_LEN);
    READS(OwnPublicKey, TLS_ECC_PUBKEY_LEN);
    READS(PeerPublicKey, TLS_ECC_PUBKEY_LEN);
    WRITES(SharedSecretOut, TLS_ECC_COORD_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsEcdsaVerify(const UCHAR PublicKey[TLS_ECC_PUBKEY_LEN], const UCHAR* Hash, ULONG HashLen, const UCHAR Signature[64])
{
    const NTSTATUS status = AnyStatus();

    __CPROVER_assert(PublicKey == Handshake->ServerLongTermKey, "the signature is checked with the certificate's key");
    __CPROVER_assert(KeyPinned, "which is the pinned one");
    READS(Hash, HashLen);
    READS(Signature, 64);
    KeyProved = NT_SUCCESS(status);

    return status;
}

NTSTATUS BlorgTlsDecodeP256SubjectPublicKeyInfo(const UCHAR* Der, ULONG DerLen, UCHAR PublicKeyOut[TLS_ECC_PUBKEY_LEN])
{
    READS(Der, DerLen);
    WRITES(PublicKeyOut, TLS_ECC_PUBKEY_LEN);

    return AnyStatus();
}

NTSTATUS BlorgTlsParseServerHello(const UCHAR* Message, ULONG MessageLen, UCHAR ServerRandomOut[TLS_HANDSHAKE_RANDOM_LEN],
    UCHAR ServerPublicKeyOut[TLS_ECC_PUBKEY_LEN])
{
    READS(Message, MessageLen);
    WRITES(ServerRandomOut, TLS_HANDSHAKE_RANDOM_LEN);
    WRITES(ServerPublicKeyOut, TLS_ECC_PUBKEY_LEN);

    return AnyStatus();
}

//
// Both of these hand back a span inside what they were given, which is what
// Tls.c's own proofs show.
//
static NTSTATUS AnySpan(const UCHAR* Bytes, ULONG Length, const UCHAR** SpanOut, ULONG* SpanLenOut)
{
    ULONG offset;
    ULONG length;
    READS(Bytes, Length);
    __CPROVER_assume(offset <= Length && length <= Length - offset);

    *SpanOut = Bytes + offset;
    *SpanLenOut = length;

    return AnyStatus();
}

NTSTATUS BlorgTlsParseCertificateMessage(const UCHAR* Message, ULONG MessageLen, const UCHAR** LeafCertOut, ULONG* LeafCertLenOut)
{
    return AnySpan(Message, MessageLen, LeafCertOut, LeafCertLenOut);
}

NTSTATUS BlorgTlsExtractSpkiFromCertificate(const UCHAR* CertDer, ULONG CertDerLen, const UCHAR** SpkiOut, ULONG* SpkiLenOut)
{
    return AnySpan(CertDer, CertDerLen, SpkiOut, SpkiLenOut);
}

NTSTATUS BlorgTlsParseCertificateVerifyMessage(const UCHAR* Message, ULONG MessageLen, UCHAR RawSignatureOut[64])
{
    READS(Message, MessageLen);
    WRITES(RawSignatureOut, 64);

    return AnyStatus();
}

NTSTATUS BlorgTlsBuildServerCertVerifyContent(const UCHAR TranscriptHash[TLS_HASH_LEN], UCHAR ContentOut[TLS_CERT_VERIFY_CONTENT_LEN])
{
    __CPROVER_assert(TranscriptHash == Handshake->TranscriptHashThroughCert, "the signature is over the handshake up to the certificate");
    WRITES(ContentOut, TLS_CERT_VERIFY_CONTENT_LEN);

    return AnyStatus();
}

BOOLEAN BlorgTlsConstantTimeEqual(const UCHAR* A, const UCHAR* B, ULONG Len)
{
    BOOLEAN equal;

    READS(A, Len);
    READS(B, Len);
    __CPROVER_assert(TLS_HASH_LEN == Len, "all of a hash is compared");

    if (TlsPin.Value == B)
    {
        __CPROVER_assert(TlsPin.Configured, "a pin is compared only once one is set");
        KeyPinned = equal;
    }
    else
    {
        FinishedProved = equal;
    }

    return equal;
}

VOID KeEnterCriticalRegion(VOID) {}
VOID KeLeaveCriticalRegion(VOID) {}
VOID ExAcquirePushLockShared(PEX_PUSH_LOCK Lock) {}
VOID ExReleasePushLockShared(PEX_PUSH_LOCK Lock) {}
PBLORGFS_STATISTICS BlorgStatisticsForCurrentProcessor(VOID) { return NULL; }
LONG64 BlorgStatisticsNow(VOID) { LONG64 now; return now; }
VOID BlorgStatisticsRecordLatency(ULONG64* Sum, ULONG64* Max, ULONG64* Buckets, LONG64 ElapsedQpc) {}

VOID IoFreeWorkItem(PIO_WORKITEM IoWorkItem)
{
    WorkItemFrees++;
}

VOID ExFreePool(PVOID Block)
{
    __CPROVER_assert(Block == Handshake && Wiped, "the context's secrets are wiped before it is freed");
    __CPROVER_assert(!Freed, "and it is freed once");
    Freed = TRUE;
}

VOID IoQueueWorkItem(PIO_WORKITEM IoWorkItem, PIO_WORKITEM_ROUTINE Routine, WORK_QUEUE_TYPE QueueType, PVOID Context)
{
    Routine(NULL, Context);
}

//
// This file reads a record's type and that of the message in it; the rest
// goes to the stand-ins.
//
static UCHAR RecordBytes[TLS_RECORD_HEADER_LEN + TLS_RECORD_CIPHERTEXT_MAX];

static ULONG AnyRecord(void)
{
    ULONG payloadLen;
    __CPROVER_assume(payloadLen <= TLS_RECORD_CIPHERTEXT_MAX);
    UCHAR contentType;
    UCHAR messageType;

    RecordBytes[0] = contentType;
    RecordBytes[TLS_RECORD_HEADER_LEN] = messageType;

    return payloadLen;
}

NTSTATUS BlorgTlsNextRecord(PKSOCKET From, PUCHAR* Record, ULONG* PayloadLength)
{
    NTSTATUS status;
    __CPROVER_assert(From == &Socket, "records come from the handshake's own connection");
    __CPROVER_assume(STATUS_SUCCESS == status || STATUS_PENDING == status || STATUS_INVALID_PARAMETER == status);

    if (STATUS_SUCCESS == status)
    {
        __CPROVER_assume(0 != RecordsLeft);
        RecordsLeft--;
        *PayloadLength = AnyRecord();
        *Record = RecordBytes;
    }

    return status;
}

NTSTATUS BlorgTlsReceive(PKSOCKET From, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    const NTSTATUS status = AnyFailureOrPending();

    __CPROVER_assert(TlsHandshakeOnReceive == CompletionRoutine && CompletionContext == Handshake, "a receive comes back to the handshake");
    Receives += (STATUS_PENDING == status);

    return status;
}

NTSTATUS BlorgSendWskAsync(PKSOCKET To, const void* Buffer, ULONG Length, ULONG Flags, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    const NTSTATUS status = AnyFailureOrPending();

    READS(Buffer, Length);
    __CPROVER_assert(Buffer == Handshake->ClientFinishedRecord, "what is sent outlives the call");
    __CPROVER_assert(KeyPinned && KeyProved && FinishedProved, "nothing is sent to a server that has not proved who it is");
    Sends += (STATUS_PENDING == status);

    return status;
}

static VOID HandshakeCompleted(NTSTATUS Status, PVOID CallerContext)
{
    Completions++;
    CompletedStatus = Status;
}

//
// What every record leaves for the next. The messages come in order, and each
// was only counted once what it is there to prove was proved.
//
static BOOLEAN Consistent(const TLS_HANDSHAKE_CONTEXT* Ctx)
{
    return Ctx->TranscriptLen <= sizeof(Ctx->Transcript) &&
        Ctx->FlightLen <= sizeof(Ctx->Flight) &&
        (!Ctx->SawCertificate || (Ctx->SawEncryptedExtensions && KeyPinned)) &&
        (!Ctx->SawCertVerify || (Ctx->SawCertificate && KeyProved));
}

static void AnyHandshake(PTLS_HANDSHAKE_CONTEXT Ctx)
{
    BOOLEAN keyPinned;
    BOOLEAN keyProved;
    BOOLEAN pinConfigured;

    KeyPinned = keyPinned;
    KeyProved = keyProved;
    TlsPin.Configured = pinConfigured;

    Handshake = Ctx;
    __CPROVER_assume(Consistent(Handshake));

    Handshake->Socket = &Socket;
    Handshake->CompletionRoutine = HandshakeCompleted;
}

void TlsHandshakeRecordHarness(void)
{
    TLS_HANDSHAKE_CONTEXT ctx;
    AnyHandshake(&ctx);

    const ULONG payloadLen = AnyRecord();
    BOOLEAN done = FALSE;
    const NTSTATUS status = TlsHandshakeProcessRecord(Handshake, RecordBytes, payloadLen, &done);

    __CPROVER_assert(!done || NT_SUCCESS(status), "a handshake that failed is not done");

    if (!NT_SUCCESS(status))
    {
        REACHED("a record was refused");
        return;
    }

    __CPROVER_assert(Consistent(Handshake), "a record leaves the handshake as the next expects it");

    if (done)
    {
        __CPROVER_assert(Handshake->SawCertVerify && KeyPinned && KeyProved && FinishedProved,
            "it is done only once the server has proved who it is");
        REACHED("the server's Finished was accepted");
    }
    else
    {
        REACHED("a record was accepted");
    }
}

void TlsHandshakeReceiveHarness(void)
{
    ULONG records;
    NTSTATUS received;
    ULONG_PTR bytes;
    TLS_HANDSHAKE_CONTEXT ctx;
    __CPROVER_assume(records <= RECORDS_MAX);

    RecordsLeft = records;
    AnyHandshake(&ctx);
    OneMessage = TRUE;

    __CPROVER_assume(NULL != ctx.WorkItem && 0 == ctx.FlightLen);

    TlsHandshakeOnReceive(received, bytes, Handshake);

    __CPROVER_assert(1 == Receives + Sends + Completions, "a receive leads to one thing: another, the client's Finished, or the end");

    if (0 != Completions)
    {
        __CPROVER_assert(!NT_SUCCESS(CompletedStatus), "an end here is a failure, and is reported as one");
        __CPROVER_assert(TlsHandshakeFailed == Socket.Tls.State, "of a connection never used again");
        __CPROVER_assert(1 == WorkItemFrees, "whose work item is freed");
        REACHED("the handshake failed");
    }
    else
    {
        __CPROVER_assert(0 == WorkItemFrees && !Wiped, "a handshake still going keeps its context");

        if (0 != Sends)
        {
            REACHED("the client's Finished was sent");
        }
        else
        {
            __CPROVER_assert(NT_SUCCESS(received) && 0 != bytes, "a connection the server closed is not read again");
            REACHED("more was received");
        }
    }
}
