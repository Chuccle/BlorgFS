//
// CBMC proof harnesses for the real TlsRecord.c, which takes whole TLS records
// out of the bytes a server sent.
//
// The two functions feed each other: a caller takes records until none is
// complete, then receives more behind what is left. Each harness starts from
// any state the other can leave, so together they cover a connection of any
// length and not only its first few receives. The accumulator is its real
// size, one of the three BlorgInitialiseTlsRecord picks from, and every byte
// in it is the server's to choose.
//
// The state between calls is that TlsRecvOffset <= TlsRecvLength <= the
// capacity. A receive also needs less than one whole record to be left, which
// is what the callers have when they are told none is complete.
//

#include "Driver.h"

#undef RtlMoveMemory
#define RtlMoveMemory MoveBytes
static VOID MoveBytes(PVOID Destination, const VOID* Source, SIZE_T Length);

#include "TlsRecord.c"
#include "Proof.h"

#define RECORD_MAX_BYTES (TLS_RECORD_HEADER_LEN + TLS_RECORD_CIPHERTEXT_MAX)

static BLORGFS_STATISTICS Counters;

PBLORGFS_STATISTICS BlorgStatisticsForCurrentProcessor(VOID)
{
    return &Counters;
}

//
// Any size of machine.
//
MM_SYSTEMSIZE MmQuerySystemSize(VOID)
{
    MM_SYSTEMSIZE size;

    return size;
}

//
// The receive the accumulator was offered for. It may write anywhere in what
// it was given.
//
static ULONG Receives;
static ULONG ReceiveOffset;
static ULONG ReceiveLength;

NTSTATUS BlorgReceiveWskAsyncMdl(PKSOCKET Socket, PMDL Mdl, ULONG Offset, ULONG Length, ULONG Flags,
    PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    Receives++;
    ReceiveOffset = Offset;
    ReceiveLength = Length;

    return STATUS_PENDING;
}

//
// The move that makes room, recorded rather than made: copying a quarter of a
// megabyte is what CBMC is slow at, and which bytes go where is the whole
// question.
//
static ULONG Moves;
static const UCHAR* MoveSource;
static PUCHAR MoveDestination;
static SIZE_T MoveLength;

static VOID MoveBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    Moves++;
    MoveSource = Source;
    MoveDestination = Destination;
    MoveLength = Length;
}

static void AnyAccumulator(KSOCKET* Socket)
{
    static MDL mdl;

    BlorgInitialiseTlsRecord();
    __CPROVER_assert(BlorgTlsRecvCapacity >= RECORD_MAX_BYTES, "the accumulator holds a whole record");

    ULONG length;
    ULONG offset;
    __CPROVER_assume(length <= BlorgTlsRecvCapacity);
    __CPROVER_assume(offset <= length);

    Socket->TlsRecvBuffer = malloc(BlorgTlsRecvCapacity);
    __CPROVER_assume(NULL != Socket->TlsRecvBuffer);

    Socket->TlsRecvMdl = &mdl;
    Socket->TlsRecvLength = length;
    Socket->TlsRecvOffset = offset;
}

void TlsNextRecordHarness(void)
{
    KSOCKET socket;
    AnyAccumulator(&socket);

    const ULONG length = socket.TlsRecvLength;
    const ULONG offset = socket.TlsRecvOffset;

    PUCHAR record = NULL;
    ULONG payload = 0;

    const NTSTATUS status = BlorgTlsNextRecord(&socket, &record, &payload);

    __CPROVER_assert(length == socket.TlsRecvLength, "taking a record receives nothing");

    if (STATUS_SUCCESS == status)
    {
        __CPROVER_assert(record == socket.TlsRecvBuffer + offset, "the record is the next one");
        __CPROVER_assert(payload <= TLS_RECORD_CIPHERTEXT_MAX, "its payload is no longer than TLS allows");
        __CPROVER_assert(TLS_RECORD_HEADER_LEN + payload <= length - offset, "it ends inside what was received");
        __CPROVER_assert(socket.TlsRecvOffset == offset + TLS_RECORD_HEADER_LEN + payload, "it alone is consumed");
        REACHED("a record was taken");
    }
    else
    {
        __CPROVER_assert(offset == socket.TlsRecvOffset, "nothing is consumed");

        if (STATUS_PENDING == status)
        {
            __CPROVER_assert(length - offset < RECORD_MAX_BYTES, "less than one whole record is left");
            REACHED("more was needed");
        }
        else
        {
            REACHED("a record too long was refused");
        }
    }
}

void TlsReceiveHarness(void)
{
    KSOCKET socket;
    AnyAccumulator(&socket);

    const ULONG offset = socket.TlsRecvOffset;
    const ULONG kept = socket.TlsRecvLength - offset;
    __CPROVER_assume(kept < RECORD_MAX_BYTES);

    const NTSTATUS status = BlorgTlsReceive(&socket, NULL, NULL);

    __CPROVER_assert(STATUS_PENDING == status && 1 == Receives, "one receive is issued");
    __CPROVER_assert(0 < ReceiveLength, "it has room for at least one byte");
    __CPROVER_assert(ReceiveOffset == socket.TlsRecvLength, "it lands behind what is left");
    __CPROVER_assert(ReceiveLength == BlorgTlsRecvCapacity - ReceiveOffset, "it ends where the accumulator does");
    __CPROVER_assert(socket.TlsRecvOffset <= socket.TlsRecvLength, "the next record starts inside it");
    __CPROVER_assert(kept == socket.TlsRecvLength - socket.TlsRecvOffset, "as much is left as before");
    __CPROVER_assert(RECORD_MAX_BYTES <= BlorgTlsRecvCapacity - socket.TlsRecvOffset,
        "the record it starts can be received whole");

    if (0 != Moves)
    {
        __CPROVER_assert(1 == Moves && MoveSource == socket.TlsRecvBuffer + offset && kept == MoveLength,
            "all that is left is moved");
        __CPROVER_assert(MoveDestination == socket.TlsRecvBuffer && 0 == socket.TlsRecvOffset, "to the front");
        REACHED("a partial record was moved");
    }
    else if (0 != kept)
    {
        __CPROVER_assert(offset == socket.TlsRecvOffset, "what is left is where it was");
        REACHED("a partial record stayed put");
    }
    else
    {
        REACHED("the accumulator was empty");
    }
}
