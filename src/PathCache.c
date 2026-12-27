#include "Driver.h"

#define PATH_CACHE_BUCKET_BITS     8u
#define PATH_CACHE_BUCKETS         (1u << PATH_CACHE_BUCKET_BITS)
#define PATH_CACHE_MAX_PER_BUCKET  16u
#define PATH_CACHE_MAX_PATH_BYTES  4096u
#define PATH_CACHE_TAG             'CPHT'

#define PATH_CACHE_TTL_100NS       (4LL * 10LL * 1000LL * 1000LL)

// A bound: the server's watcher can miss a change.
#define PATH_CACHE_FEED_TTL_100NS  (5LL * 60LL * 10LL * 1000LL * 1000LL)

#define PATH_CACHE_SEED_MAX        ((PATH_CACHE_BUCKETS * PATH_CACHE_MAX_PER_BUCKET) / 4u)

#define LISTING_CACHE_BUCKET_BITS  8u
#define LISTING_CACHE_BUCKETS      (1u << LISTING_CACHE_BUCKET_BITS)
#define LISTING_CACHE_MAX_PER_BUCKET 8u
#define LISTING_CACHE_MAX_BYTES    (32LL * 1024LL * 1024LL)
#define LISTING_CACHE_TAG          'CLHT'

#define LISTING_STALE_GRACE_100NS  (26LL * 10LL * 1000LL * 1000LL)

typedef struct _PATH_CACHE_ENTRY
{
    LIST_ENTRY               Link;
    UNICODE_STRING           Path;
    ULONG64                  IssueTime;
    LONG64                   Sequence;
    DIRECTORY_ENTRY_METADATA Meta;
    PATH_CACHE_RESULT        Result;
    UCHAR                    Reserved[4];
} PATH_CACHE_ENTRY, * PPATH_CACHE_ENTRY;

CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Link, Path);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Path, IssueTime);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, IssueTime, Sequence);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Sequence, Meta);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Meta, Result);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Result, Reserved);
CHECK_PADDING_END(PATH_CACHE_ENTRY, Reserved);

typedef struct _LISTING_CACHE_ENTRY
{
    LIST_ENTRY      Link;
    UNICODE_STRING  Path;
    PDIRECTORY_INFO Listing;
    ULONG64         IssueTime;
    LONG64          Sequence;
    LONG            RefreshClaimed;
    UCHAR           Reserved[4];
} LISTING_CACHE_ENTRY, * PLISTING_CACHE_ENTRY;

CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Link, Path);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Path, Listing);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Listing, IssueTime);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, IssueTime, Sequence);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Sequence, RefreshClaimed);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, RefreshClaimed, Reserved);
CHECK_PADDING_END(LISTING_CACHE_ENTRY, Reserved);

typedef struct DECLSPEC_ALIGN(CACHE_LINE_SIZE) _PATH_CACHE_BUCKET
{
    EX_PUSH_LOCK Lock;
    LIST_ENTRY   List;
    ULONG        Count;
    UCHAR        Reserved[36];
} PATH_CACHE_BUCKET;

C_ASSERT(sizeof(EX_PUSH_LOCK) != sizeof(PVOID) ||
         CACHE_LINE_SIZE == sizeof(PATH_CACHE_BUCKET));

typedef struct _PATH_CACHE_STATE
{
    PATH_CACHE_BUCKET Buckets[PATH_CACHE_BUCKETS];
    PATH_CACHE_BUCKET ListingBuckets[LISTING_CACHE_BUCKETS];

    LONG64   Sequence;

    LONG64   ListingBytes;

    BOOLEAN           Ready;
} PATH_CACHE_STATE;

static PATH_CACHE_STATE PathCache;

static PATH_CACHE_BUCKET* PathCacheBucket(const UNICODE_STRING* Path)
{
    return &PathCache.Buckets[BlorgHashPath(Path) >> (32u - PATH_CACHE_BUCKET_BITS)];
}

static PATH_CACHE_BUCKET* ListingCacheBucket(const UNICODE_STRING* Path)
{
    return &PathCache.ListingBuckets[BlorgHashPath(Path) >> (32u - LISTING_CACHE_BUCKET_BITS)];
}

// An invalidation advances the sequence before it takes any bucket lock, so an
// insert either sees the advance or is swept.
static BOOLEAN PathCacheTicketHonoured(_In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    return !Ticket || (Ticket->Sequence == ReadNoFence64(&PathCache.Sequence));
}

static VOID PathCacheAdvanceSequence(VOID)
{
    InterlockedIncrement64(&PathCache.Sequence);
}

// Charged first and taken back, so two publishes cannot both pass the test.
static BOOLEAN ListingCacheCharge(LONG64 Bytes)
{
    if (InterlockedExchangeAdd64(&PathCache.ListingBytes, Bytes) + Bytes <= LISTING_CACHE_MAX_BYTES)
    {
        return TRUE;
    }

    InterlockedExchangeAdd64(&PathCache.ListingBytes, -Bytes);
    return FALSE;
}

static PVOID PathCacheAllocateEntry(SIZE_T EntryBytes, SIZE_T PathOffset, const UNICODE_STRING* Path, ULONG Tag)
{
    PUCHAR entry = ExAllocatePoolZero(PagedPool, EntryBytes + Path->Length, Tag);

    if (entry)
    {
        PUNICODE_STRING entryPath = C_CAST(PUNICODE_STRING, entry + PathOffset);

        entryPath->Buffer = C_CAST(PWCH, entry + EntryBytes);
        entryPath->Length = Path->Length;
        entryPath->MaximumLength = Path->Length;
        RtlCopyMemory(entryPath->Buffer, Path->Buffer, Path->Length);
    }

    return entry;
}

static VOID ListingCacheRemoveEntry(PATH_CACHE_BUCKET* Bucket, PLISTING_CACHE_ENTRY Entry)
{
    RemoveEntryList(&Entry->Link);
    Bucket->Count--;
    InterlockedExchangeAdd64(&PathCache.ListingBytes, -C_CAST(LONG64, Entry->Listing->Bytes));
    BlorgReleaseDirectoryInfo(Entry->Listing);
    ExFreePool(Entry);
}

// Now is read before the lock, so a newer entry counts as age zero.
static ULONG64 PathCacheAge(ULONG64 IssueTime, ULONG64 Now)
{
    return (Now > IssueTime) ? (Now - IssueTime) : 0;
}

static ULONG64 PathCacheLifetime(VOID)
{
    return ReadAcquire(&global.ChangeFeedLive)
        ? C_CAST(ULONG64, PATH_CACHE_FEED_TTL_100NS)
        : C_CAST(ULONG64, PATH_CACHE_TTL_100NS);
}

static BOOLEAN ListingCacheEntryLive(const LISTING_CACHE_ENTRY* Entry, ULONG64 Now, ULONG64 Lifetime)
{
    return PathCacheAge(Entry->IssueTime, Now) < Lifetime + C_CAST(ULONG64, LISTING_STALE_GRACE_100NS);
}

static VOID PathCacheRemoveEntry(PATH_CACHE_BUCKET* Bucket, PPATH_CACHE_ENTRY Entry)
{
    RemoveEntryList(&Entry->Link);
    Bucket->Count--;
    ExFreePool(Entry);
}

// A not-found keeps the short TTL: the server's watcher can miss a create.
static BOOLEAN PathCacheEntryLive(const PATH_CACHE_ENTRY* Entry, ULONG64 Now, ULONG64 Lifetime)
{
    const ULONG64 lifetime = (PathCacheExists == Entry->Result) ? Lifetime : C_CAST(ULONG64, PATH_CACHE_TTL_100NS);

    return PathCacheAge(Entry->IssueTime, Now) < lifetime;
}

VOID BlorgPathCacheInit(VOID)
{
    for (ULONG i = 0; i < PATH_CACHE_BUCKETS; i++)
    {
        ExInitializePushLock(&PathCache.Buckets[i].Lock);
        InitializeListHead(&PathCache.Buckets[i].List);
        PathCache.Buckets[i].Count = 0;
    }

    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        ExInitializePushLock(&PathCache.ListingBuckets[i].Lock);
        InitializeListHead(&PathCache.ListingBuckets[i].List);
        PathCache.ListingBuckets[i].Count = 0;
    }

    PathCache.Sequence = 0;
    PathCache.ListingBytes = 0;
    PathCache.Ready = TRUE;
}

VOID BlorgPathCacheCleanup(VOID)
{
    if (!PathCache.Ready)
    {
        return;
    }

    PathCache.Ready = FALSE;

    for (ULONG i = 0; i < PATH_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.Buckets[i];

        while (!IsListEmpty(&bucket->List))
        {
            PathCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, PATH_CACHE_ENTRY, Link));
        }
    }

    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        while (!IsListEmpty(&bucket->List))
        {
            ListingCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, LISTING_CACHE_ENTRY, Link));
        }
    }
}

VOID BlorgPathCacheTakeTicket(PPATH_CACHE_TICKET Ticket)
{
    Ticket->Sequence = ReadNoFence64(&PathCache.Sequence);
    Ticket->IssueTime = KeQueryInterruptTime();
}

// The lifetime is read first: going live advances the sequence before
// lengthening it.
BOOLEAN BlorgPathCacheTicketCurrent(const PATH_CACHE_TICKET* Ticket)
{
    const ULONG64 lifetime = PathCacheLifetime();
    const ULONG64 issueTime = C_CAST(ULONG64, ReadNoFence64(C_CAST(LONG64 volatile*, &Ticket->IssueTime)));

    return (0 != issueTime) &&
           (ReadNoFence64(&Ticket->Sequence) == ReadNoFence64(&PathCache.Sequence)) &&
           (PathCacheAge(issueTime, KeQueryInterruptTime()) < lifetime);
}

PATH_CACHE_RESULT BlorgPathCacheLookup(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, _Inout_opt_ PPATH_CACHE_TICKET Ticket, _Out_writes_bytes_opt_(Path->Length) PWCH Spelling)
{
    if (!PathCache.Ready || !Path || 0 == Path->Length || !Path->Buffer)
    {
        return PathCacheMiss;
    }

    PATH_CACHE_BUCKET* bucket = PathCacheBucket(Path);
    ULONG64 now = KeQueryInterruptTime();
    ULONG64 lifetime = PathCacheLifetime();
    PATH_CACHE_RESULT result = PathCacheMiss;

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockShared(&bucket->Lock);

    for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
    {
        PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);

        if (RtlEqualUnicodeString(&entry->Path, Path, TRUE))
        {
            if (PathCacheEntryLive(entry, now, lifetime))
            {
                result = entry->Result;

                if (PathCacheExists == result)
                {
                    if (Meta)
                    {
                        *Meta = entry->Meta;
                    }
                    if (Ticket)
                    {
                        Ticket->IssueTime = entry->IssueTime;
                        Ticket->Sequence = entry->Sequence;
                    }
                    if (Spelling)
                    {
                        RtlCopyMemory(Spelling, entry->Path.Buffer, entry->Path.Length);
                    }
                }
            }
            break;
        }
    }

    ExReleasePushLockShared(&bucket->Lock);

    return result;
}

VOID BlorgPathCacheCountLookup(PATH_CACHE_RESULT Result)
{
    BLORGFS_STAT_INC(MetaDataReads);

    if (PathCacheMiss == Result)
    {
        BLORGFS_STAT_INC(PathCacheMisses);
    }
    else
    {
        BLORGFS_STAT_INC(PathCacheHits);
    }
}

static VOID PathCacheInsert(const UNICODE_STRING* Path, PATH_CACHE_RESULT Result, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Path || 0 == Path->Length || !Path->Buffer ||
        Path->Length > PATH_CACHE_MAX_PATH_BYTES || (Meta && Meta->NoStore))
    {
        return;
    }

    PPATH_CACHE_ENTRY newEntry = PathCacheAllocateEntry(
        sizeof(PATH_CACHE_ENTRY), FIELD_OFFSET(PATH_CACHE_ENTRY, Path), Path, PATH_CACHE_TAG);

    if (!newEntry)
    {
        return;
    }

    const ULONG64 now = KeQueryInterruptTime();
    const ULONG64 lifetime = PathCacheLifetime();

    newEntry->Result = Result;
    newEntry->IssueTime = Ticket ? Ticket->IssueTime : now;

    if (Meta)
    {
        newEntry->Meta = *Meta;
    }

    PATH_CACHE_BUCKET* bucket = PathCacheBucket(Path);

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (PathCacheTicketHonoured(Ticket))
    {
        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (!PathCacheEntryLive(entry, now, lifetime) || RtlEqualUnicodeString(&entry->Path, Path, TRUE))
            {
                PathCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        if (bucket->Count >= PATH_CACHE_MAX_PER_BUCKET)
        {
            PathCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, PATH_CACHE_ENTRY, Link));
        }

        newEntry->Sequence = Ticket ? Ticket->Sequence : ReadNoFence64(&PathCache.Sequence);
        InsertTailList(&bucket->List, &newEntry->Link);
        bucket->Count++;
        newEntry = NULL;
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    if (newEntry)
    {
        ExFreePool(newEntry);
    }
}

VOID BlorgPathCacheInsertExists(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    PathCacheInsert(Path, PathCacheExists, Meta, Ticket);
}

VOID BlorgPathCacheInsertNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    PathCacheInsert(Path, PathCacheNotFound, NULL, Ticket);
}

VOID BlorgPathCacheInsertFolderNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    PathCacheInsert(Path, PathCacheFolderNotFound, NULL, Ticket);
}

static VOID ListingCacheDrop(const UNICODE_STRING* Dir)
{
    PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
    {
        PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);

        if (RtlEqualUnicodeString(&entry->Path, Dir, TRUE))
        {
            ListingCacheRemoveEntry(bucket, entry);
            break;
        }
    }

    ExReleasePushLockExclusive(&bucket->Lock);
}

static VOID ListingCacheDropParent(const UNICODE_STRING* Path)
{
    UNICODE_STRING parent;

    if (BlorgSplitPath(Path, &parent, NULL))
    {
        ListingCacheDrop(&parent);
    }
}

VOID BlorgPathCacheInvalidate(const UNICODE_STRING* Path)
{
    if (!PathCache.Ready || !Path || 0 == Path->Length || !Path->Buffer)
    {
        return;
    }

    PathCacheAdvanceSequence();

    PATH_CACHE_BUCKET* bucket = PathCacheBucket(Path);

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
    {
        PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);

        if (RtlEqualUnicodeString(&entry->Path, Path, TRUE))
        {
            PathCacheRemoveEntry(bucket, entry);
            break;
        }
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    ListingCacheDrop(Path);
    ListingCacheDropParent(Path);
}

static BOOLEAN PathCacheIsUnder(const UNICODE_STRING* Dir, const UNICODE_STRING* Path)
{
    if (Path->Length < Dir->Length)
    {
        return FALSE;
    }

    if (!RtlPrefixUnicodeString(Dir, Path, TRUE))
    {
        return FALSE;
    }

    BOOLEAN dirEndsWithSeparator =
        (0 < Dir->Length) && (L'\\' == Dir->Buffer[(Dir->Length / sizeof(WCHAR)) - 1]);

    return (Path->Length == Dir->Length) ||
           dirEndsWithSeparator ||
           (L'\\' == Path->Buffer[Dir->Length / sizeof(WCHAR)]);
}

static BOOLEAN PathCacheIsBelowChild(const UNICODE_STRING* Dir, const UNICODE_STRING* Path)
{
    const USHORT dirChars = Dir->Length / sizeof(WCHAR);
    const USHORT pathChars = Path->Length / sizeof(WCHAR);
    const BOOLEAN dirEndsWithSeparator = (0 < dirChars) && (L'\\' == Dir->Buffer[dirChars - 1]);

    for (USHORT i = dirEndsWithSeparator ? dirChars : dirChars + 1; i < pathChars; i++)
    {
        if (L'\\' == Path->Buffer[i])
        {
            return TRUE;
        }
    }

    return FALSE;
}

static VOID PathCacheDropUnder(_In_opt_ const UNICODE_STRING* Dir, BOOLEAN KeepDir, BOOLEAN ChildrenOnly)
{
    for (ULONG i = 0; i < PATH_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.Buckets[i];

        NT_ASSERT(KeAreApcsDisabled());
        ExAcquirePushLockExclusive(&bucket->Lock);

        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (!Dir ||
                (PathCacheIsUnder(Dir, &entry->Path) &&
                 !(KeepDir && entry->Path.Length == Dir->Length) &&
                 !(ChildrenOnly && PathCacheIsBelowChild(Dir, &entry->Path))))
            {
                PathCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        ExReleasePushLockExclusive(&bucket->Lock);
    }
}

static VOID ListingCacheDropUnder(_In_opt_ const UNICODE_STRING* Dir)
{
    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        NT_ASSERT(KeAreApcsDisabled());
        ExAcquirePushLockExclusive(&bucket->Lock);

        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (!Dir || PathCacheIsUnder(Dir, &entry->Path))
            {
                ListingCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        ExReleasePushLockExclusive(&bucket->Lock);
    }
}

VOID BlorgPathCacheInvalidatePrefix(const UNICODE_STRING* Dir)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer)
    {
        return;
    }

    PathCacheAdvanceSequence();
    PathCacheDropUnder(Dir, FALSE, FALSE);
    ListingCacheDropUnder(Dir);
    ListingCacheDropParent(Dir);
}

// A Linux host allows a backslash in a name.
static BOOLEAN PathCacheIsComponent(const WCHAR* Name, SIZE_T NameLength)
{
    if (0 == NameLength || NameLength >= MAX_NAME_LEN)
    {
        return FALSE;
    }

    for (SIZE_T i = 0; i < NameLength; ++i)
    {
        if (L'\\' == Name[i])
        {
            return FALSE;
        }
    }

    return TRUE;
}

static VOID PathCacheSeedEntry(PUNICODE_STRING Scratch, const WCHAR* Name, SIZE_T NameLength, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    const USHORT dirLength = Scratch->Length;

    if (PathCacheIsComponent(Name, NameLength) && BlorgAppendPathComponent(Scratch, Name, NameLength))
    {
        PathCacheInsert(Scratch, PathCacheExists, Meta, Ticket);
        Scratch->Length = dirLength;
    }
}

// Inserted last to first, so names equal but for case resolve as a listing
// lookup would.
VOID BlorgPathCacheSeedListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer)
    {
        return;
    }

    PathCacheDropUnder(Dir, TRUE, 0 != ReadAcquire(&global.ChangeFeedLive));

    if (Dir->Length > PATH_CACHE_MAX_PATH_BYTES)
    {
        return;
    }

    UNICODE_STRING scratch;
    scratch.Buffer = C_CAST(PWCH, ExAllocatePoolUninitialized(PagedPool, PATH_CACHE_MAX_PATH_BYTES, PATH_CACHE_TAG));

    if (!scratch.Buffer)
    {
        return;
    }

    scratch.MaximumLength = PATH_CACHE_MAX_PATH_BYTES;
    RtlCopyMemory(scratch.Buffer, Dir->Buffer, Dir->Length);

    scratch.Length = Dir->Length;

    const SIZE_T files = (Listing->FileCount < PATH_CACHE_SEED_MAX) ? Listing->FileCount : PATH_CACHE_SEED_MAX;
    const SIZE_T subDirs = (Listing->SubDirCount < PATH_CACHE_SEED_MAX - files) ? Listing->SubDirCount : PATH_CACHE_SEED_MAX - files;

    DIRECTORY_ENTRY_METADATA meta;
    RtlZeroMemory(&meta, sizeof(meta));
    meta.IsDirectory = TRUE;

    for (SIZE_T i = subDirs; i > 0; i--)
    {
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(Listing, i - 1);

        meta.CreationTime = sub->CreationTime;
        meta.LastAccessedTime = sub->LastAccessedTime;
        meta.LastModifiedTime = sub->LastModifiedTime;

        PathCacheSeedEntry(&scratch, sub->Name, sub->NameLength, &meta, Ticket);
    }

    meta.IsDirectory = FALSE;

    for (SIZE_T i = files; i > 0; i--)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(Listing, i - 1);

        meta.Size = file->Size;
        meta.CreationTime = file->CreationTime;
        meta.LastAccessedTime = file->LastAccessedTime;
        meta.LastModifiedTime = file->LastModifiedTime;

        PathCacheSeedEntry(&scratch, file->Name, file->NameLength, &meta, Ticket);
    }

    ExFreePool(scratch.Buffer);
}

PDIRECTORY_INFO BlorgPathCacheLookupListing(const UNICODE_STRING* Dir, BOOLEAN AllowStale, _Out_opt_ PBOOLEAN Stale, _Out_opt_ PBOOLEAN RefreshOwed, _Inout_opt_ PPATH_CACHE_TICKET Ticket, _Out_writes_bytes_opt_(Dir->Length) PWCH Spelling)
{
    BOOLEAN stale = FALSE;
    BOOLEAN owed = FALSE;
    PDIRECTORY_INFO listing = NULL;

    if (PathCache.Ready && Dir && 0 < Dir->Length && Dir->Buffer)
    {
        PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);
        ULONG64 now = KeQueryInterruptTime();
        ULONG64 lifetime = PathCacheLifetime();

        NT_ASSERT(KeAreApcsDisabled());
        ExAcquirePushLockShared(&bucket->Lock);

        for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
        {
            PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);

            if (!RtlEqualUnicodeString(&entry->Path, Dir, TRUE))
            {
                continue;
            }

            if (ListingCacheEntryLive(entry, now, lifetime))
            {
                stale = (PathCacheAge(entry->IssueTime, now) >= lifetime);

                if (!stale || AllowStale)
                {
                    listing = entry->Listing;
                    BlorgReferenceDirectoryInfo(listing);

                    if (Ticket)
                    {
                        Ticket->IssueTime = entry->IssueTime;
                        Ticket->Sequence = entry->Sequence;
                    }

                    if (Spelling)
                    {
                        RtlCopyMemory(Spelling, entry->Path.Buffer, entry->Path.Length);
                    }

                    owed = stale && (0 == InterlockedCompareExchange(&entry->RefreshClaimed, 1, 0));
                }
            }

            break;
        }

        ExReleasePushLockShared(&bucket->Lock);
    }

    if (Stale)
    {
        *Stale = stale && (NULL != listing);
    }

    if (RefreshOwed)
    {
        *RefreshOwed = owed;
    }

    return listing;
}

static VOID ListingCacheReapDead(ULONG64 Now, ULONG64 Lifetime)
{
    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        NT_ASSERT(KeAreApcsDisabled());
        ExAcquirePushLockExclusive(&bucket->Lock);

        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (!ListingCacheEntryLive(entry, Now, Lifetime))
            {
                ListingCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        ExReleasePushLockExclusive(&bucket->Lock);
    }
}

BOOLEAN BlorgPathCachePublishListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer ||
        Dir->Length > PATH_CACHE_MAX_PATH_BYTES || !Listing || Listing->NoStore)
    {
        return FALSE;
    }

    PLISTING_CACHE_ENTRY newEntry = PathCacheAllocateEntry(
        sizeof(LISTING_CACHE_ENTRY), FIELD_OFFSET(LISTING_CACHE_ENTRY, Path), Dir, LISTING_CACHE_TAG);

    const ULONG64 now = KeQueryInterruptTime();
    const ULONG64 lifetime = PathCacheLifetime();
    const ULONG64 issueTime = Ticket ? Ticket->IssueTime : now;
    const LONG64 bytes = C_CAST(LONG64, Listing->Bytes);

    if (newEntry)
    {
        newEntry->Listing = Listing;
        newEntry->IssueTime = issueTime;
    }

    if (newEntry && ReadNoFence64(&PathCache.ListingBytes) + bytes > LISTING_CACHE_MAX_BYTES)
    {
        ListingCacheReapDead(now, lifetime);
    }

    PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (newEntry)
    {
        newEntry->Sequence = Ticket ? Ticket->Sequence : ReadNoFence64(&PathCache.Sequence);
    }

    BOOLEAN current = PathCacheTicketHonoured(Ticket);
    PLISTING_CACHE_ENTRY existing = NULL;
    PLIST_ENTRY e = current ? bucket->List.Flink : &bucket->List;

    while (e != &bucket->List)
    {
        PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);
        PLIST_ENTRY next = e->Flink;

        if (!ListingCacheEntryLive(entry, now, lifetime))
        {
            ListingCacheRemoveEntry(bucket, entry);
        }
        else if (RtlEqualUnicodeString(&entry->Path, Dir, TRUE))
        {
            existing = entry;
        }

        e = next;
    }

    if (existing && existing->IssueTime > issueTime)
    {
        current = FALSE;
    }
    else if (existing)
    {
        ListingCacheRemoveEntry(bucket, existing);
    }

    if (current && newEntry)
    {
        LONG64 bucketBytes = 0;

        for (e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
        {
            bucketBytes += C_CAST(LONG64, CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link)->Listing->Bytes);
        }

        if (ReadNoFence64(&PathCache.ListingBytes) - bucketBytes + bytes <= LISTING_CACHE_MAX_BYTES)
        {
            if (bucket->Count >= LISTING_CACHE_MAX_PER_BUCKET && !IsListEmpty(&bucket->List))
            {
                ListingCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, LISTING_CACHE_ENTRY, Link));
            }

            while (ReadNoFence64(&PathCache.ListingBytes) + bytes > LISTING_CACHE_MAX_BYTES &&
                   !IsListEmpty(&bucket->List))
            {
                ListingCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, LISTING_CACHE_ENTRY, Link));
            }
        }

        if (ListingCacheCharge(bytes))
        {
            BlorgReferenceDirectoryInfo(Listing);
            InsertTailList(&bucket->List, &newEntry->Link);
            bucket->Count++;
            newEntry = NULL;
        }
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    if (newEntry)
    {
        ExFreePool(newEntry);
    }

    return current;
}

SIZE_T BlorgPathCachePublishDescendants(const UNICODE_STRING* Dir, PDIRECTORY_INFO Root, const DIRECTORY_DESCENDANT* Descendants, SIZE_T Count, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer || !Descendants || 0 == Count)
    {
        return 0;
    }

    PUNICODE_STRING paths = ExAllocatePoolZero(PagedPool, (Count + 1) * sizeof(UNICODE_STRING), PATH_CACHE_TAG);

    if (!paths)
    {
        return 0;
    }

    paths[0] = *Dir;

    SIZE_T published = 0;

    for (SIZE_T i = 0; i < Count; ++i)
    {
        if (Descendants[i].Parent > i)
        {
            continue;
        }

        const UNICODE_STRING* parentPath = &paths[Descendants[i].Parent];
        PDIRECTORY_INFO parent = (0 == Descendants[i].Parent) ? Root : Descendants[Descendants[i].Parent - 1].Listing;
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(parent, Descendants[i].SubDir);

        if (!parentPath->Buffer || !sub || !PathCacheIsComponent(sub->Name, sub->NameLength))
        {
            continue;
        }

        const SIZE_T length = parentPath->Length + sizeof(WCHAR) + (sub->NameLength * sizeof(WCHAR));

        if (length > PATH_CACHE_MAX_PATH_BYTES)
        {
            continue;
        }

        PUNICODE_STRING path = &paths[i + 1];
        path->Buffer = ExAllocatePoolUninitialized(PagedPool, length, PATH_CACHE_TAG);

        if (!path->Buffer)
        {
            continue;
        }

        path->MaximumLength = C_CAST(USHORT, length);
        path->Length = parentPath->Length;
        RtlCopyMemory(path->Buffer, parentPath->Buffer, parentPath->Length);

        if (!BlorgAppendPathComponent(path, sub->Name, sub->NameLength))
        {
            continue;
        }

        if (BlorgPathCachePublishListing(path, Descendants[i].Listing, Ticket))
        {
            published++;
        }
    }

    for (SIZE_T i = 1; i <= Count; ++i)
    {
        if (paths[i].Buffer)
        {
            ExFreePool(paths[i].Buffer);
        }
    }

    ExFreePool(paths);

    return published;
}

VOID BlorgPathCacheInvalidateAll(VOID)
{
    if (!PathCache.Ready)
    {
        return;
    }

    PathCacheAdvanceSequence();
    PathCacheDropUnder(NULL, FALSE, FALSE);
    ListingCacheDropUnder(NULL);
}

// Flushed before the flag is set: nothing read before the feed may take the
// long lifetime.
VOID BlorgPathCacheFollowFeed(BOOLEAN Live)
{
    if (Live)
    {
        BlorgPathCacheInvalidateAll();
    }

    WriteRelease(&global.ChangeFeedLive, Live ? 1 : 0);
}
