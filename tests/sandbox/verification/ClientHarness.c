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
