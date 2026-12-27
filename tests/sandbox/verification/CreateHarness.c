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
