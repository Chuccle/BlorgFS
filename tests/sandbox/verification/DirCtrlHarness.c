//
// CBMC proof harness for how the real DirCtrl.c fills a caller's buffer.
//
// The listing holds up to two files and two directories with names of any
// length, the handle's pattern matches any of them, and the class, the
// buffer's length and the entry to resume from are anything. Clearing an
// entry past its fixed part, copying its name and copying it out are recorded
// rather than made, so none of those lengths is bounded.
//
// An entry goes out whole, and all of it was cleared first, so no byte of the
// scratch block it was built in reaches the caller.
//

#include "Driver.h"
#include "Proof.h"

static VOID ZeroBytes(PVOID Destination, SIZE_T Length);
static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length);

#undef RtlZeroMemory
#undef RtlCopyMemory
#define RtlZeroMemory ZeroBytes
#define RtlCopyMemory CopyBytes

#include "DirCtrl.c"

#define KIND_MAX 2

struct GLOBAL global;

static struct
{
    DIRECTORY_INFO Info;
    DIRECTORY_FILE_METADATA Files[KIND_MAX];
    DIRECTORY_SUBDIR_METADATA SubDirs[KIND_MAX];
} Listing;

static BOOLEAN Matches[2 * KIND_MAX];
static UNICODE_STRING Names[2 * KIND_MAX];
static ULONG Entries;

static PUCHAR Output;
static ULONG OutputLength;
static UCHAR Scratch[DIRCTRL_ENTRY_MAX_BYTES];

static ULONG NameAt;
static ULONG Next;
static ULONG Used;
static ULONG LastEntry;
static const FILE_DIRECTORY_INFORMATION Nothing;
static SIZE_T Cleared;
static const VOID* NameCopied;
static SIZE_T NameCopiedBytes;
static ULONG Terminated;

static VOID ZeroBytes(PVOID Destination, SIZE_T Length)
{
    __CPROVER_assert(Destination == Scratch && Length <= sizeof(Scratch), "an entry fits the scratch block");
    *C_CAST(PFILE_DIRECTORY_INFORMATION, Destination) = Nothing;
    Cleared = Length;
}

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    __CPROVER_assert(Destination == Scratch + NameAt && NameAt + Length <= Cleared, "a name lies inside its entry");
    __CPROVER_assert(__CPROVER_r_ok(Source, Length), "and is copied from inside itself");
    NameCopied = Source;
    NameCopiedBytes = Length;
}

VOID BlorgGetDirectoryEntryName(PDIRECTORY_INFO DirInfo, SIZE_T Entry, PUNICODE_STRING Name)
{
    __CPROVER_assert(Entry < Entries, "only entries of the listing are asked for");
    *Name = Names[Entry];
}

static BOOLEAN NameMatches(const UNICODE_STRING* Name)
{
    for (ULONG i = 0; i < Entries; ++i)
    {
        if (Names[i].Buffer == Name->Buffer)
        {
            return Matches[i];
        }
    }

    __CPROVER_assert(0, "only names of the listing are matched");

    return FALSE;
}

BOOLEAN FsRtlDoesNameContainWildCards(PUNICODE_STRING Name)
{
    BOOLEAN wildcards;

    return wildcards;
}

BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name, BOOLEAN IgnoreCase, PWCH UpcaseTable)
{
    return NameMatches(Name);
}

BOOLEAN FsRtlAreNamesEqual(PCUNICODE_STRING First, PCUNICODE_STRING Second, BOOLEAN IgnoreCase, PCWCH UpcaseTable)
{
    return NameMatches(Second);
}

//
// The next entry that matches from At on, or the end of the listing.
//
static ULONG NextMatch(ULONG At)
{
    while (At < Entries && !Matches[At])
    {
        ++At;
    }

    return At;
}

VOID CopyToMode(volatile VOID* Destination, const VOID* Source, SIZE_T Length, KPROCESSOR_MODE Mode)
{
    const FILE_DIRECTORY_INFORMATION* info = Source;
    const ULONG entry = NextMatch(Next);

    __CPROVER_assert(Destination == Output + Used, "an entry follows the last");
    __CPROVER_assert(Length <= OutputLength - Used, "and fits what is left of the buffer");
    __CPROVER_assert(0 == Length % 8, "leaving the next one aligned");
    __CPROVER_assert(Source == Scratch && Length == Cleared, "nothing goes out that was not cleared");
    __CPROVER_assert(Length == info->NextEntryOffset, "it says where the next one starts");

    __CPROVER_assert(entry < Entries && entry == info->FileIndex, "it is the next entry that matches");
    __CPROVER_assert(NameCopied == Names[entry].Buffer && NameCopiedBytes == Names[entry].Length, "with its whole name");

    if (FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName) != NameAt)
    {
        const BOOLEAN isFile = entry < Listing.Info.FileCount;

        __CPROVER_assert(info->FileNameLength == Names[entry].Length, "and the name's length");
        __CPROVER_assert(info->FileAttributes == (isFile ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY), "what it is");
        __CPROVER_assert(info->EndOfFile.QuadPart == (isFile ? C_CAST(LONG64, Listing.Files[entry].Size) : 0), "and its size");
        REACHED("an entry was described");
    }
    else
    {
        __CPROVER_assert(C_CAST(const FILE_NAMES_INFORMATION*, Source)->FileNameLength == Names[entry].Length, "and the name's length");
        REACHED("an entry was named");
    }

    Next = entry + 1;
    LastEntry = Used;
    Used += C_CAST(ULONG, Length);
}

VOID WriteULongToMode(volatile ULONG* Destination, ULONG Value, KPROCESSOR_MODE Mode)
{
    __CPROVER_assert(0 < Used && Destination == C_CAST(PULONG, Output + LastEntry) && 0 == Value, "the last entry ends the chain");
    Terminated++;
}

static void AnyListing(void)
{
    ULONG files;
    ULONG subDirs;
    __CPROVER_assume(files <= KIND_MAX && subDirs <= KIND_MAX);

    Entries = files + subDirs;
    Listing.Info.FileCount = files;
    Listing.Info.SubDirCount = subDirs;
    Listing.Info.FilesOffset = C_CAST(PUCHAR, Listing.Files) - C_CAST(PUCHAR, &Listing);
    Listing.Info.SubDirsOffset = Listing.Info.FilesOffset + sizeof(Listing.Files);

    for (ULONG i = 0; i < Entries; ++i)
    {
        USHORT chars;
        BOOLEAN matches;
        ULONG64 size;
        __CPROVER_assume(chars <= MAXUSHORT / sizeof(WCHAR));

        Names[i].Length = chars * sizeof(WCHAR);
        Names[i].Buffer = malloc(chars * sizeof(WCHAR) + sizeof(WCHAR));
        __CPROVER_assume(NULL != Names[i].Buffer);
        Matches[i] = matches;

        if (i < files)
        {
            Listing.Files[i].Size = size;
        }
    }
}

void DirCtrlEnumerateHarness(void)
{
    CCB ccb;
    FILE_INFORMATION_CLASS infoClass;
    BOOLEAN returnSingle;
    KPROCESSOR_MODE mode;
    ULONG start;
    ULONG length;

    AnyListing();
    ccb.Entries = &Listing.Info;

    if (FlagOn(ccb.Flags, CCB_FLAG_MATCH_ALL))
    {
        for (ULONG i = 0; i < Entries; ++i)
        {
            Matches[i] = TRUE;
        }
    }

    NameAt = DirCtrlNameOffset(infoClass);
    __CPROVER_assume(0 != NameAt);

    OutputLength = length;
    Output = malloc(length);
    __CPROVER_assume(NULL != Output);

    const ULONG first = NextMatch(start);
    ULONG index = start;
    ULONG used;
    Next = start;

    const NTSTATUS status = DirCtrlEnumerate(&ccb, &index, returnSingle, NameAt, Output, length, mode, Scratch, &used);

    __CPROVER_assert(used == Used && used <= length, "what was written is what is reported");
    __CPROVER_assert(index >= Next && NextMatch(Next) >= index, "the next query misses no entry and repeats none");

    if (STATUS_SUCCESS == status)
    {
        __CPROVER_assert(0 < Used && 1 == Terminated, "a success wrote an entry and ended the chain");
        __CPROVER_assert(!returnSingle || 0 == LastEntry, "one if one was asked for");
        REACHED("entries were returned");
    }
    else if (STATUS_BUFFER_OVERFLOW == status)
    {
        __CPROVER_assert(0 == Used && first == index && first < Entries, "only a first match can overflow, and it is asked for again");
        REACHED("the first match did not fit");
    }
    else
    {
        __CPROVER_assert(STATUS_NO_MORE_FILES == status && 0 == Used && first >= Entries, "otherwise nothing matched");
        REACHED("nothing matched");
    }
}
