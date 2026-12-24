//
// The directory listing (DIRECTORY_INFO, Structs.h): one block holding a
// directory's entries, their names and an index over them, built once by
// the HTTP client's decoder and then shared, unchanged, by reference count
// between the listing cache and the handles enumerating it.
//

#include "Driver.h"

//
// Bounds the index's chain count, which doubles until it covers every
// entry, to a ULONG.
//
#define DIR_INFO_MAX_ENTRIES (MAXULONG / 4)

VOID BlorgGetDirectoryEntryName(PDIRECTORY_INFO DirInfo, SIZE_T Entry, PUNICODE_STRING Name)
{
    PWCH buffer;
    SIZE_T length;

    if (Entry < DirInfo->FileCount)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(DirInfo, Entry);

        buffer = file->Name;
        length = file->NameLength;
    }
    else
    {
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(DirInfo, Entry - DirInfo->FileCount);

        buffer = sub->Name;
        length = sub->NameLength;
    }

    Name->Buffer = buffer;
    Name->Length = C_CAST(USHORT, length * sizeof(WCHAR));
    Name->MaximumLength = Name->Length;
}

//
// The chain of DirInfo's name index that Name is in. Case is folded as
// RtlEqualUnicodeString folds it, so names equal but for case share a
// chain, and the hash is mixed into its high bits, which pick the chain.
//
static PULONG DirInfoChain(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name)
{
    ULONG hash = 0;

    if (!NT_SUCCESS(RtlHashUnicodeString(Name, TRUE, HASH_STRING_ALGORITHM_DEFAULT, &hash)))
    {
        hash = 0;
    }

    const ULONG64 mixed = C_CAST(ULONG, hash * 0x9E3779B1u);
    const ULONG chain = C_CAST(ULONG, (mixed * (C_CAST(ULONG64, DirInfo->IndexMask) + 1)) >> 32);

    return C_CAST(PULONG, C_CAST(PUCHAR, DirInfo) + DirInfo->IndexOffset) + chain;
}

static PULONG DirInfoLinks(PDIRECTORY_INFO DirInfo)
{
    return C_CAST(PULONG, C_CAST(PUCHAR, DirInfo) + DirInfo->IndexOffset) + DirInfo->IndexMask + 1;
}

PDIRECTORY_INFO BlorgAllocateDirectoryInfo(SIZE_T FileCount, SIZE_T SubDirCount, SIZE_T NameBytes)
{
    if (FileCount > DIR_INFO_MAX_ENTRIES || SubDirCount > DIR_INFO_MAX_ENTRIES - FileCount)
    {
        return NULL;
    }

    const SIZE_T entries = FileCount + SubDirCount;
    ULONG chains = 1;

    while (chains < entries)
    {
        chains <<= 1;
    }

    const SIZE_T filesOffset = sizeof(DIRECTORY_INFO);
    const SIZE_T subDirsOffset = filesOffset + (FileCount * sizeof(DIRECTORY_FILE_METADATA));
    const SIZE_T indexOffset = subDirsOffset + (SubDirCount * sizeof(DIRECTORY_SUBDIR_METADATA));
    const SIZE_T namesOffset = indexOffset + ((chains + entries) * sizeof(ULONG));

    if (NameBytes > MAXSIZE_T - namesOffset)
    {
        return NULL;
    }

    const SIZE_T bytes = namesOffset + NameBytes;
    PDIRECTORY_INFO dirInfo = ExAllocatePoolZero(PagedPool, bytes, 'DBLR');

    if (!dirInfo)
    {
        return NULL;
    }

    dirInfo->FilesOffset = filesOffset;
    dirInfo->SubDirsOffset = subDirsOffset;
    dirInfo->IndexOffset = indexOffset;
    dirInfo->NamesOffset = namesOffset;
    dirInfo->FileCount = FileCount;
    dirInfo->SubDirCount = SubDirCount;
    dirInfo->Bytes = bytes;
    dirInfo->RefCount = 1;
    dirInfo->IndexMask = chains - 1;

    return dirInfo;
}

//
// Entries are chained last first, so each chain runs in listing order and
// a lookup meets the first of two names that differ only in case first,
// files before subdirectories, as a scan of the listing would.
//
VOID BlorgIndexDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    PULONG links = DirInfoLinks(DirInfo);

    for (SIZE_T entry = DirInfo->FileCount + DirInfo->SubDirCount; entry > 0; entry--)
    {
        UNICODE_STRING name;
        BlorgGetDirectoryEntryName(DirInfo, entry - 1, &name);

        PULONG chain = DirInfoChain(DirInfo, &name);

        links[entry - 1] = *chain;
        *chain = C_CAST(ULONG, entry);
    }
}

BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry)
{
    PULONG links = DirInfoLinks(DirInfo);

    for (ULONG next = *DirInfoChain(DirInfo, Name); 0 != next; next = links[next - 1])
    {
        UNICODE_STRING entryName;
        BlorgGetDirectoryEntryName(DirInfo, next - 1, &entryName);

        if (RtlEqualUnicodeString(&entryName, Name, TRUE))
        {
            *Entry = next - 1;
            return TRUE;
        }
    }

    return FALSE;
}

//
// Takes one more reference on a listing snapshot. The caller must already
// hold one, or hold the lock that keeps the holder's alive (the listing
// cache's bucket lock).
//
VOID BlorgReferenceDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    InterlockedIncrement(&DirInfo->RefCount);
}

//
// Drops one reference to a listing snapshot from BlorgHttpGetDirectoryInfo's
// completion, freeing it with the last, and any descendants still attached
// to it. NULL is a no-op.
//
VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    if (DirInfo && 0 == InterlockedDecrement(&DirInfo->RefCount))
    {
        BlorgReleaseDescendants(DirInfo->Descendants, DirInfo->DescendantCount);
        ExFreePool(DirInfo);
    }
}

//
// Detaches the listings a subtree answer carried beneath DirInfo, which the
// caller now owns. Only for a listing not yet shared with anything.
//
PDIRECTORY_DESCENDANT BlorgTakeDescendants(PDIRECTORY_INFO DirInfo, PSIZE_T Count)
{
    PDIRECTORY_DESCENDANT descendants = DirInfo->Descendants;

    *Count = DirInfo->DescendantCount;
    DirInfo->Descendants = NULL;
    DirInfo->DescendantCount = 0;

    return descendants;
}

// Drops each descendant's reference and frees the array. NULL is a no-op.
VOID BlorgReleaseDescendants(PDIRECTORY_DESCENDANT Descendants, SIZE_T Count)
{
    if (!Descendants)
    {
        return;
    }

    for (SIZE_T i = 0; i < Count; ++i)
    {
        BlorgReleaseDirectoryInfo(Descendants[i].Listing);
    }

    ExFreePool(Descendants);
}
