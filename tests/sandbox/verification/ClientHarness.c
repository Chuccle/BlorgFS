// RtlEqualUnicodeString never calls strings of different lengths equal.

#include "Driver.h"
#include "Proof.h"

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length);

#undef RtlCopyMemory
#define RtlCopyMemory CopyBytes

#include "Client.c"

#define ANSWER_MAX 6
#define PATH_MAX_CHARS (ANSWER_MAX + 3)

struct GLOBAL global;

static struct
{
    flatbuffers_uoffset_t Length;
    CHAR Bytes[ANSWER_MAX];
} Answer;

static UNICODE_STRING Asked;
static PWCH Decoded;
static ULONG Converted;
static WCHAR Server[ANSWER_MAX];
static BOOLEAN Refused;
static BOOLEAN Same;
static ULONG Freed;
static ULONG Copies;

PVOID ExAllocatePoolUninitialized(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    BOOLEAN fails;

    Decoded = fails ? NULL : malloc(NumberOfBytes);

    return Decoded;
}

VOID ExFreePool(PVOID P)
{
    __CPROVER_assert(NULL != Decoded && P == Decoded, "what was allocated is freed");
    Freed++;
}

NTSTATUS RtlUTF8ToUnicodeN(PWSTR Destination, ULONG DestinationBytes, PULONG Written, PCCH Source, ULONG SourceBytes)
{
    ULONG chars;

    __CPROVER_assert(Source == Answer.Bytes && SourceBytes == Answer.Length, "the whole answer is converted");
    __CPROVER_assert(__CPROVER_w_ok(Destination, DestinationBytes), "into a buffer that holds it");
    __CPROVER_assert(SourceBytes * sizeof(WCHAR) <= DestinationBytes, "however it converts");

    if (Refused)
    {
        return STATUS_UNSUCCESSFUL;
    }

    __CPROVER_assume(0 < chars && chars <= SourceBytes);

    for (ULONG i = 0; i < chars; ++i)
    {
        WCHAR unit;
        Destination[i] = Server[i] = unit;
    }

    Converted = chars;
    *Written = chars * sizeof(WCHAR);

    return STATUS_SUCCESS;
}

static BOOLEAN ServerNameEndsAt(ULONG Index)
{
    return Index == Converted || L'/' == Server[Index];
}

static BOOLEAN ServerPathStaysInFolder(void)
{
    BOOLEAN stays = TRUE;

    for (ULONG i = 0; i < Converted; ++i)
    {
        const BOOLEAN dots = L'.' == Server[i] && (0 == i || L'/' == Server[i - 1]) &&
            (ServerNameEndsAt(i + 1) || (L'.' == Server[i + 1] && ServerNameEndsAt(i + 2)));

        if (dots || L'\\' == Server[i] || L'\0' == Server[i])
        {
            stays = FALSE;
        }
    }

    return stays;
}

BOOLEAN RtlEqualUnicodeString(PCUNICODE_STRING String1, PCUNICODE_STRING String2, BOOLEAN CaseInSensitive)
{
    BOOLEAN equal;

    __CPROVER_assert(CaseInSensitive && String1->Buffer == Decoded && String2->Buffer == Asked.Buffer, "the two spellings are compared, whatever their case");
    __CPROVER_assert((1 + Converted) * sizeof(WCHAR) == String1->Length, "the server's whole");
    __CPROVER_assert(L'\\' == Decoded[0], "and as this volume spells a path");

    for (ULONG i = 0; i <= Converted; ++i)
    {
        __CPROVER_assert(L'/' != Decoded[i], "with no separator of the server's");
    }

    __CPROVER_assert(ServerPathStaysInFolder(), "nor a name that leaves its folder");

    Same = equal && String1->Length == String2->Length;

    return Same;
}

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    if (NULL == Asked.Buffer)
    {
        __CPROVER_assert(__CPROVER_w_ok(Destination, Length) && __CPROVER_r_ok(Source, Length), "both buffers hold what arrived");
        return;
    }

    __CPROVER_assert(Same && 0 == Freed, "only a spelling of the same name is taken");
    __CPROVER_assert(Destination == Asked.Buffer && Source == Decoded, "over the one asked by");
    __CPROVER_assert(Length == Asked.Length && Length == (1 + Converted) * sizeof(WCHAR), "all of it");
    __CPROVER_assert(__CPROVER_w_ok(Destination, Length) && __CPROVER_r_ok(Source, Length), "and nothing past either");
    Copies++;
}

void HttpRespellPathHarness(void)
{
    USHORT chars;
    BOOLEAN refused;

    __CPROVER_havoc_object(&Answer);
    __CPROVER_assume(Answer.Length <= ANSWER_MAX);
    __CPROVER_assume(chars <= PATH_MAX_CHARS);

    Refused = refused;
    Asked.Length = chars * sizeof(WCHAR);
    Asked.MaximumLength = Asked.Length;
    Asked.Buffer = malloc(Asked.Length);
    __CPROVER_assume(NULL != Asked.Buffer);

    UNICODE_STRING path = Asked;

    const NTSTATUS status = HttpRespellPath(Answer.Bytes, &path);

    __CPROVER_assert(path.Buffer == Asked.Buffer && path.Length == Asked.Length, "the string itself stays");
    __CPROVER_assert((NULL != Decoded) == Freed, "nothing is leaked or freed twice");

    if (STATUS_SUCCESS == status)
    {
        __CPROVER_assert(1 == Copies && Same, "a success respelled the path");
        REACHED("a path was respelled");
    }
    else
    {
        __CPROVER_assert(0 == Copies, "a failure left it alone");

        if (STATUS_OBJECT_NAME_NOT_FOUND == status)
        {
            __CPROVER_assert(!Same && NULL != Decoded, "another name is no answer");
            REACHED("another name was refused");
        }
        else if (STATUS_OBJECT_NAME_INVALID == status)
        {
            __CPROVER_assert(!ServerPathStaysInFolder(), "only a name that leaves its folder is invalid");
            REACHED("a name that leaves its folder was refused");
        }
        else
        {
            __CPROVER_assert(NULL == Decoded || Refused, "and nothing else fails");
            REACHED("the answer could not be converted");
        }
    }
}

static KSOCKET Peer;
static ULONG Deadlines;

VOID BlorgStartWskReceiveDeadline(PKSOCKET Socket)
{
    __CPROVER_assert(&Peer == Socket, "of the request's own socket");
    Deadlines++;
}

void HttpReceivePieceHarness(void)
{
    HTTP_CONTEXT* ctx = malloc(sizeof(HTTP_CONTEXT));
    ULONG headers;
    ULONG end;
    ULONG length;
    ULONG arrived;

    __CPROVER_assume(NULL != ctx);
    __CPROVER_assume(0 < headers && headers <= length && length < end);

    ctx->Socket = &Peer;
    ctx->BodyOffset = headers;
    ctx->BodyEndOffset = end;
    ctx->Length = length;

    const ULONG piece = HttpNextPieceLength(ctx);

    __CPROVER_assert(0 < piece && piece <= end - length, "asks for some of the body and nothing past it");
    __CPROVER_assert(piece <= SOCKET_RECEIVE_PIECE, "and no more than one deadline allows for");
    __CPROVER_assume(0 < arrived && arrived <= piece);

    HttpAddReceived(ctx, arrived);

    __CPROVER_assert(length + arrived == ctx->Length, "what arrived is counted");

    if (0 == (ctx->Length - headers) % SOCKET_RECEIVE_PIECE)
    {
        __CPROVER_assert(1 == Deadlines, "a whole piece gives the next one its own time");
        REACHED("a piece was completed");
    }
    else
    {
        __CPROVER_assert(0 == Deadlines, "and less gives none");
        REACHED("a piece was left unfinished");
    }
}

unsigned char KmAcquireLock(KM_LOCK* Lock)
{
    return PASSIVE_LEVEL;
}

void KmReleaseLock(KM_LOCK* Lock, unsigned char OldIrql)
{
}

LONG64 BlorgStatisticsNow(VOID)
{
    LONG64 now;

    return now;
}

static ULONG WorkItemBytes;
static PVOID Block;
static ULONG Returned;

ULONG IoSizeofWorkItem(VOID)
{
    return WorkItemBytes;
}

VOID IoInitializeWorkItem(PVOID IoObject, PIO_WORKITEM IoWorkItem)
{
    __CPROVER_assert(C_CAST(PVOID, IoWorkItem) == C_CAST(PCHAR, Block) + sizeof(HTTP_CONTEXT), "the work item follows the context");
    __CPROVER_assert(__CPROVER_w_ok(IoWorkItem, WorkItemBytes), "within the block");
}

VOID IoUninitializeWorkItem(PIO_WORKITEM IoWorkItem)
{
    __CPROVER_assert(C_CAST(PVOID, IoWorkItem) == C_CAST(PCHAR, Block) + sizeof(HTTP_CONTEXT) && 0 == Returned, "the same one, before its block goes");
}

PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    BOOLEAN fails;

    Block = fails ? NULL : malloc(HTTP_CONTEXT_BLOCK_BYTES);

    return Block;
}

VOID ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    __CPROVER_assert(NULL != Block && Entry == Block, "the block goes back whole");
    Returned++;
}

void HttpContextHarness(void)
{
    ULONG itemBytes;
    ULONG length;
    SIZE_T required;
    HTTP_OPERATION operation;
    int expected;

    __CPROVER_assume(0 < itemBytes && itemBytes <= HTTP_WORK_ITEM_MAX_BYTES && 0 == itemBytes % 8);
    WorkItemBytes = itemBytes;
    HttpRequests.Open = TRUE;

    HTTP_CONTEXT* ctx = HttpAllocateContext(operation, expected);

    if (!ctx)
    {
        __CPROVER_assert(NULL == Block, "only a failed allocation refuses a request");
        REACHED("no block was left");
        return;
    }

    PCHAR const first = ctx->Buffer;

    __CPROVER_assert(first == C_CAST(PCHAR, Block) + sizeof(HTTP_CONTEXT) + WorkItemBytes, "the response follows the work item");
    __CPROVER_assert(512 <= ctx->Capacity && __CPROVER_w_ok(first, ctx->Capacity), "and stays within the block");

    __CPROVER_assume(length <= ctx->Capacity);
    ctx->Length = length;

    const NTSTATUS grown = HttpGrowBufferIfNeeded(ctx, required);

    __CPROVER_assert(length == ctx->Length && length <= ctx->Capacity, "what arrived still fits");
    __CPROVER_assert(__CPROVER_w_ok(ctx->Buffer, ctx->Capacity), "in a buffer as large as it says");

    if (!NT_SUCCESS(grown))
    {
        __CPROVER_assert(first == ctx->Buffer, "a failure keeps the buffer it had");
        REACHED("the buffer could not grow");
    }
    else
    {
        __CPROVER_assert(required <= ctx->Capacity, "a success makes room");

        if (first == ctx->Buffer)
        {
            __CPROVER_assert(NULL == Decoded, "without a second block if there was room");
            REACHED("the response fitted the block");
        }
        else
        {
            REACHED("the response moved to a buffer of its own");
        }
    }

    HttpFreeContext(ctx);

    __CPROVER_assert(1 == Returned, "the block is given back once");
    __CPROVER_assert((NULL != Decoded) == Freed, "and so is a buffer outside it");
}
