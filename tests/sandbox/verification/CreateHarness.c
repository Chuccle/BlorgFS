#include "Driver.h"
#include "Proof.h"
#include "Create.c"

#define PATH_MAX_CHARS 12

struct GLOBAL global;

static BOOLEAN EndsInDataStream;

BOOLEAN RtlEqualUnicodeString(PCUNICODE_STRING String1, PCUNICODE_STRING String2, BOOLEAN CaseInSensitive)
{
    static const WCHAR upper[] = L"::$DATA";
    static const WCHAR lower[] = L"::$data";

    __CPROVER_assert(CaseInSensitive && String1->Length == sizeof(upper) - sizeof(WCHAR), "the tail is compared whole, in any case");

    for (ULONG i = 0; i < RTL_NUMBER_OF(upper) - 1; ++i)
    {
        if (String1->Buffer[i] != upper[i] && String1->Buffer[i] != lower[i])
        {
            return FALSE;
        }
    }

    EndsInDataStream = TRUE;

    return TRUE;
}

static BOOLEAN IsDots(const UNICODE_STRING* Path, ULONG Start, ULONG Chars)
{
    const BOOLEAN one = L'.' == Path->Buffer[Start];

    if (!one || Start + 1 == Chars || L'\\' == Path->Buffer[Start + 1])
    {
        return one;
    }

    return L'.' == Path->Buffer[Start + 1] && (Start + 2 == Chars || L'\\' == Path->Buffer[Start + 2]);
}

static BOOLEAN IsSound(const UNICODE_STRING* Path)
{
    const ULONG chars = Path->Length / sizeof(WCHAR);

    if (0 == chars || L'\\' != Path->Buffer[0])
    {
        return FALSE;
    }

    for (ULONG i = 0; i < chars; ++i)
    {
        if (L'/' == Path->Buffer[i])
        {
            return FALSE;
        }

        if (1 < chars && L'\\' == Path->Buffer[i] &&
            (i + 1 == chars || L'\\' == Path->Buffer[i + 1] || IsDots(Path, i + 1, chars)))
        {
            return FALSE;
        }
    }

    return TRUE;
}

void CreateParsePathHarness(void)
{
    UNICODE_STRING asked;
    USHORT chars;
    ULONG options;
    const ULONG before = options;

    __CPROVER_assume(chars <= PATH_MAX_CHARS);

    asked.Length = chars * sizeof(WCHAR);
    asked.MaximumLength = asked.Length;
    asked.Buffer = malloc(asked.Length);
    __CPROVER_assume(NULL != asked.Buffer);

    UNICODE_STRING path = asked;

    const NTSTATUS status = CreateParsePath(&path, &options);
    const ULONG kept = path.Length / sizeof(WCHAR);
    const ULONG named = EndsInDataStream ? chars - 7 : chars;

    __CPROVER_assert(path.Buffer == asked.Buffer && kept <= chars, "a path is only cut at its end");
    __CPROVER_assert(status == (IsSound(&path) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_INVALID), "and passes if every name in it is one");
    __CPROVER_assert(kept == named || (kept + 1 == named && L'\\' == asked.Buffer[kept]), "one closing backslash goes, after the data stream");
    __CPROVER_assert(options == (before | (EndsInDataStream ? FILE_NON_DIRECTORY_FILE : 0) | (kept != named ? FILE_DIRECTORY_FILE : 0)), "each says what may be opened");

    if (STATUS_SUCCESS == status)
    {
        REACHED("a path was accepted");
    }
    else
    {
        REACHED("a path was refused");
    }

    if (EndsInDataStream)
    {
        REACHED("the data stream was named");
    }

    if (kept != named)
    {
        REACHED("a closing backslash was dropped");
    }
}

static PCREATE_NET_CONTEXT Lookup;
static ULONG Freed;
static BOOLEAN Issued;
static UNICODE_STRING Asked;

PVOID ExAllocatePoolZero(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    BOOLEAN fails;

    Lookup = fails ? NULL : malloc(NumberOfBytes);

    return Lookup;
}

VOID ExFreePool(PVOID P)
{
    __CPROVER_assert(NULL != Lookup && P == Lookup, "what was allocated is freed");
    Freed++;
}

VOID BlorgPathCacheTakeTicket(PPATH_CACHE_TICKET Ticket)
{
    __CPROVER_assert(!Issued && __CPROVER_w_ok(Ticket, sizeof(*Ticket)), "the ticket is taken before the server is asked");
}

NTSTATUS BlorgHttpGetFileInformation(PUNICODE_STRING Path, PBLORG_FILEINFO_COMPLETION CompletionRoutine, PVOID CallerContext)
{
    ULONG i;

    __CPROVER_assert(CallerContext == Lookup && Path == &Lookup->Path, "the path asked by lives as long as its lookup");
    __CPROVER_assert(Path->Length == Asked.Length && __CPROVER_r_ok(Path->Buffer, Path->Length), "and is all there");
    __CPROVER_assume(i < Asked.Length / sizeof(WCHAR));
    __CPROVER_assert(Path->Buffer[i] == Asked.Buffer[i], "as it was asked");

    Issued = TRUE;

    BOOLEAN refused;

    return refused ? STATUS_INSUFFICIENT_RESOURCES : STATUS_PENDING;
}

void CreateIssueLookupHarness(void)
{
    USHORT chars;
    PIRP irp;

    __CPROVER_assume(0 < chars && chars <= PATH_MAX_CHARS);

    Asked.Length = chars * sizeof(WCHAR);
    Asked.MaximumLength = Asked.Length;
    Asked.Buffer = malloc(Asked.Length);
    __CPROVER_assume(NULL != Asked.Buffer);

    const NTSTATUS status = CreateIssueLookup(irp, &Asked);

    if (STATUS_PENDING == status)
    {
        __CPROVER_assert(Issued && 0 == Freed && irp == Lookup->Irp, "a lookup in flight keeps its block");
        REACHED("the server was asked");
    }
    else
    {
        __CPROVER_assert((NULL != Lookup) == Freed, "one that was not sent leaves nothing");
        REACHED("the lookup was not sent");
    }
}
