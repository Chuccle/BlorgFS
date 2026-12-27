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

static BOOLEAN Wildcards;
static const WCHAR* Upcased;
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

BOOLEAN FsRtlDoesNameContainWildCards(PUNICODE_STRING Name)
{
    return Wildcards;
}

BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry)
{
    __CPROVER_assert(!Wildcards, "a pattern with wildcards is no name to look up");

    for (ULONG i = 0; i < Entries; ++i)
    {
        if (Matches[i])
        {
            *Entry = i;
            return TRUE;
        }
    }

    return FALSE;
}

NTSTATUS RtlUpcaseUnicodeString(PUNICODE_STRING Destination, PCUNICODE_STRING Source, BOOLEAN Allocate)
{
    __CPROVER_assert(!Allocate && __CPROVER_w_ok(Destination->Buffer, Destination->MaximumLength), "a name is upcased in place");

    if (Source->Length > Destination->MaximumLength)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    Destination->Length = Source->Length;
    Upcased = Source->Buffer;

    return STATUS_SUCCESS;
}

BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name, BOOLEAN IgnoreCase, PWCH UpcaseTable)
{
    __CPROVER_assert(Wildcards && !IgnoreCase, "only wildcards are matched, against upcased names");

    for (ULONG i = 0; i < Entries; ++i)
    {
        if (Names[i].Buffer == Upcased)
        {
            __CPROVER_assert(Names[i].Length == Name->Length, "a name is matched whole");
            return Matches[i];
        }
    }

    __CPROVER_assert(0, "only names of the listing are matched");

    return FALSE;
}

static ULONG64 FolderIndex;
static ULONG64 EntryIndexes[2 * KIND_MAX];

ULONG64 BlorgFileIndex(ULONG64 Index, const UNICODE_STRING* Name)
{
    __CPROVER_assert(Index == FolderIndex, "an index goes on from the folder's");

    for (ULONG i = 0; i < Entries; ++i)
    {
        if (Names[i].Buffer == Name->Buffer && Names[i].Length == Name->Length)
        {
            return EntryIndexes[i];
        }
    }

    __CPROVER_assert(0, "with a name of the listing");

    return 0;
}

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
        __CPROVER_assert(FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName) != NameAt || C_CAST(const FILE_ID_FULL_DIR_INFORMATION*, Source)->FileId.QuadPart == C_CAST(LONG64, EntryIndexes[entry]), "and its index");
        __CPROVER_assert(FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) != NameAt || C_CAST(const FILE_ID_BOTH_DIR_INFORMATION*, Source)->FileId.QuadPart == C_CAST(LONG64, EntryIndexes[entry]), "in either class that has one");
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

    ULONG64 folderIndex;
    FolderIndex = folderIndex;
    __CPROVER_havoc_object(EntryIndexes);

    AnyListing();
    ccb.Entries = &Listing.Info;

    if (FlagOn(ccb.Flags, CCB_FLAG_MATCH_ALL))
    {
        for (ULONG i = 0; i < Entries; ++i)
        {
            Matches[i] = TRUE;
        }
    }
    else
    {
        BOOLEAN wildcards;
        ULONG named;

        Wildcards = wildcards;

        for (ULONG i = 0; i < Entries; ++i)
        {
            __CPROVER_assume(!Matches[i] || (Wildcards ? Names[i].Length < MAX_NAME_LEN * sizeof(WCHAR) : i == named));
        }
    }

    NameAt = DirCtrlNameOffset(infoClass);
    __CPROVER_assume(0 != NameAt);

    OutputLength = length;
    Output = malloc(length);
    __CPROVER_assume(NULL != Output);

    const ULONG first = NextMatch(start);
    const BOOLEAN searched = BooleanFlagOn(ccb.Flags, CCB_FLAG_SEARCHED);
    ULONG index = start;
    ULONG used;
    Next = start;

    const NTSTATUS status = DirCtrlEnumerate(&ccb, FolderIndex, &index, returnSingle, NameAt, Output, length, mode, Scratch, &used);

    __CPROVER_assert(FlagOn(ccb.Flags, CCB_FLAG_SEARCHED), "the handle has been searched");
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
        __CPROVER_assert(0 == Used && first >= Entries, "otherwise nothing matched");
        __CPROVER_assert(status == (!searched ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES), "which only the first query of a handle calls no such file");
        REACHED("nothing matched");
    }
}
