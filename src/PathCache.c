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
    ULONG                    Generation;
    BOOLEAN                  Exists;
    UCHAR                    Reserved[3];
} PATH_CACHE_ENTRY, * PPATH_CACHE_ENTRY;

CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Link, Path);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Path, IssueTime);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, IssueTime, Sequence);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Sequence, Meta);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Meta, Generation);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Generation, Exists);
CHECK_PADDING_BETWEEN(PATH_CACHE_ENTRY, Exists, Reserved);
CHECK_PADDING_END(PATH_CACHE_ENTRY, Reserved);

typedef struct _LISTING_CACHE_ENTRY
{
    LIST_ENTRY      Link;
    UNICODE_STRING  Path;
    PDIRECTORY_INFO Listing;
    LONG64          Bytes;
    ULONG64         IssueTime;
    LONG64          Sequence;
    ULONG           Generation;
    LONG            RefreshClaimed;
} LISTING_CACHE_ENTRY, * PLISTING_CACHE_ENTRY;

CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Link, Path);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Path, Listing);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Listing, Bytes);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Bytes, IssueTime);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, IssueTime, Sequence);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Sequence, Generation);
CHECK_PADDING_BETWEEN(LISTING_CACHE_ENTRY, Generation, RefreshClaimed);
CHECK_PADDING_END(LISTING_CACHE_ENTRY, RefreshClaimed);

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

    LONG     Generation;

    LONG     Count;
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

static LONG64 ListingCacheSizeOf(const DIRECTORY_INFO* Listing)
{
    return C_CAST(LONG64, Listing->Bytes);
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

static VOID ListingCacheRemoveEntry(PATH_CACHE_BUCKET* Bucket, PLISTING_CACHE_ENTRY Entry)
{
    RemoveEntryList(&Entry->Link);
    Bucket->Count--;
    InterlockedExchangeAdd64(&PathCache.ListingBytes, -Entry->Bytes);
    BlorgReleaseDirectoryInfo(Entry->Listing);
    ExFreePool(Entry->Path.Buffer);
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

static BOOLEAN ListingCacheEntryLive(const LISTING_CACHE_ENTRY* Entry, ULONG64 Now, LONG Generation, ULONG64 Lifetime)
{
    return (Entry->Generation == C_CAST(ULONG, Generation)) &&
           (PathCacheAge(Entry->IssueTime, Now) < Lifetime + C_CAST(ULONG64, LISTING_STALE_GRACE_100NS));
}

static VOID PathCacheFreeEntry(PPATH_CACHE_ENTRY Entry)
{
    if (Entry->Path.Buffer)
    {
        ExFreePool(Entry->Path.Buffer);
    }
    ExFreePool(Entry);
}

static VOID PathCacheRemoveEntry(PATH_CACHE_BUCKET* Bucket, PPATH_CACHE_ENTRY Entry)
{
    RemoveEntryList(&Entry->Link);
    Bucket->Count--;
    InterlockedDecrement(&PathCache.Count);
    PathCacheFreeEntry(Entry);
}

static BOOLEAN PathCacheEntryLive(const PATH_CACHE_ENTRY* Entry, ULONG64 Now, LONG Generation, ULONG64 Lifetime)
{
    const ULONG64 lifetime = Entry->Exists ? Lifetime : C_CAST(ULONG64, PATH_CACHE_TTL_100NS);

    return (PathCacheAge(Entry->IssueTime, Now) < lifetime) && (Entry->Generation == C_CAST(ULONG, Generation));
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

    PathCache.Generation = 0;
    PathCache.Count = 0;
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
        while (!IsListEmpty(&PathCache.Buckets[i].List))
        {
            PLIST_ENTRY e = RemoveHeadList(&PathCache.Buckets[i].List);
            PathCacheFreeEntry(CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link));
        }
        PathCache.Buckets[i].Count = 0;
    }

    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        while (!IsListEmpty(&bucket->List))
        {
            ListingCacheRemoveEntry(bucket, CONTAINING_RECORD(bucket->List.Flink, LISTING_CACHE_ENTRY, Link));
        }
    }

    PathCache.Count = 0;
}

VOID BlorgPathCacheTakeTicket(PPATH_CACHE_TICKET Ticket)
{
    Ticket->Sequence = ReadNoFence64(&PathCache.Sequence);
    Ticket->IssueTime = KeQueryInterruptTime();
}

BOOLEAN BlorgPathCacheTicketCurrent(const PATH_CACHE_TICKET* Ticket)
{
    return (0 != Ticket->IssueTime) &&
           (Ticket->Sequence == ReadNoFence64(&PathCache.Sequence)) &&
           (PathCacheAge(Ticket->IssueTime, KeQueryInterruptTime()) < PathCacheLifetime());
}

static PATH_CACHE_RESULT PathCacheFind(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, _Inout_opt_ PPATH_CACHE_TICKET Ticket)
{
    if (!PathCache.Ready || !Path || 0 == Path->Length || !Path->Buffer)
    {
        return PathCacheMiss;
    }

    PATH_CACHE_BUCKET* bucket = PathCacheBucket(Path);
    ULONG64 now = KeQueryInterruptTime();
    ULONG64 lifetime = PathCacheLifetime();
    LONG generation = ReadNoFence(&PathCache.Generation);
    PATH_CACHE_RESULT result = PathCacheMiss;

    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&bucket->Lock);

    for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
    {
        PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);

        if (RtlEqualUnicodeString(&entry->Path, Path, TRUE))
        {
            if (PathCacheEntryLive(entry, now, generation, lifetime))
            {
                if (entry->Exists)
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
                    result = PathCacheExists;
                }
                else
                {
                    result = PathCacheNotFound;
                }
            }
            break;
        }
    }

    ExReleasePushLockShared(&bucket->Lock);
    KeLeaveCriticalRegion();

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

PATH_CACHE_RESULT BlorgPathCacheLookupDated(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, _Inout_opt_ PPATH_CACHE_TICKET Ticket)
{
    return PathCacheFind(Path, Meta, Ticket);
}

PATH_CACHE_RESULT BlorgPathCacheLookup(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta)
{
    return BlorgPathCacheLookupDated(Path, Meta, NULL);
}

PATH_CACHE_RESULT BlorgPathCachePeek(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta)
{
    return PathCacheFind(Path, Meta, NULL);
}

static VOID PathCacheInsert(const UNICODE_STRING* Path, BOOLEAN Exists, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    BOOLEAN hasMeta = Exists && Meta;

    if (!PathCache.Ready || !Path || 0 == Path->Length || !Path->Buffer ||
        Path->Length > PATH_CACHE_MAX_PATH_BYTES || (hasMeta && Meta->NoStore))
    {
        return;
    }

    PPATH_CACHE_ENTRY newEntry = ExAllocatePoolZero(PagedPool, sizeof(PATH_CACHE_ENTRY), PATH_CACHE_TAG);

    if (!newEntry)
    {
        return;
    }

    newEntry->Path.Buffer = ExAllocatePoolUninitialized(PagedPool, Path->Length, PATH_CACHE_TAG);

    if (!newEntry->Path.Buffer)
    {
        ExFreePool(newEntry);
        return;
    }

    RtlCopyMemory(newEntry->Path.Buffer, Path->Buffer, Path->Length);
    newEntry->Path.Length = Path->Length;
    newEntry->Path.MaximumLength = Path->Length;
    newEntry->Exists = Exists;

    if (hasMeta)
    {
        newEntry->Meta = *Meta;
    }

    ULONG64 now = KeQueryInterruptTime();
    ULONG64 lifetime = PathCacheLifetime();
    LONG generation = ReadNoFence(&PathCache.Generation);
    newEntry->Generation = C_CAST(ULONG, generation);
    newEntry->IssueTime = Ticket ? Ticket->IssueTime : now;

    PATH_CACHE_BUCKET* bucket = PathCacheBucket(Path);

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&bucket->Lock);

    BOOLEAN honoured = PathCacheTicketHonoured(Ticket);
    BOOLEAN inserted = !honoured;
    PLIST_ENTRY e = honoured ? bucket->List.Flink : &bucket->List;

    newEntry->Sequence = Ticket ? Ticket->Sequence : ReadNoFence64(&PathCache.Sequence);

    while (e != &bucket->List)
    {
        PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);
        PLIST_ENTRY next = e->Flink;

        if (RtlEqualUnicodeString(&entry->Path, Path, TRUE))
        {
            entry->Exists = Exists;
            if (hasMeta)
            {
                entry->Meta = *Meta;
            }
            entry->Generation = newEntry->Generation;
            entry->IssueTime = newEntry->IssueTime;
            entry->Sequence = newEntry->Sequence;
            inserted = TRUE;
            break;
        }

        if (!PathCacheEntryLive(entry, now, generation, lifetime))
        {
            PathCacheRemoveEntry(bucket, entry);
        }

        e = next;
    }

    if (!inserted)
    {
        if (bucket->Count >= PATH_CACHE_MAX_PER_BUCKET && !IsListEmpty(&bucket->List))
        {
            PLIST_ENTRY victim = bucket->List.Flink;
            PathCacheRemoveEntry(bucket, CONTAINING_RECORD(victim, PATH_CACHE_ENTRY, Link));
        }

        InsertTailList(&bucket->List, &newEntry->Link);
        bucket->Count++;
        InterlockedIncrement(&PathCache.Count);
        newEntry = NULL;
    }

    ExReleasePushLockExclusive(&bucket->Lock);
    KeLeaveCriticalRegion();

    if (newEntry)
    {
        PathCacheFreeEntry(newEntry);
    }
}

VOID BlorgPathCacheInsertExists(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    PathCacheInsert(Path, TRUE, Meta, Ticket);
}

VOID BlorgPathCacheInsertNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    PathCacheInsert(Path, FALSE, NULL, Ticket);
}

static BOOLEAN PathCacheParent(const UNICODE_STRING* Path, PUNICODE_STRING Parent)
{
    USHORT chars = Path->Length / sizeof(WCHAR);

    while (chars > 0 && L'\\' != Path->Buffer[chars - 1])
    {
        chars--;
    }

    if (0 == chars || C_CAST(SIZE_T, chars) * sizeof(WCHAR) == C_CAST(SIZE_T, Path->Length))
    {
        return FALSE;
    }

    Parent->Buffer = Path->Buffer;
    Parent->Length = C_CAST(USHORT, ((1 == chars) ? 1u : chars - 1u) * sizeof(WCHAR));
    Parent->MaximumLength = Parent->Length;
    return TRUE;
}

static VOID ListingCacheDrop(const UNICODE_STRING* Dir)
{
    PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);

    KeEnterCriticalRegion();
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
    KeLeaveCriticalRegion();
}

static VOID ListingCacheDropParent(const UNICODE_STRING* Path)
{
    UNICODE_STRING parent;

    if (PathCacheParent(Path, &parent))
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

    KeEnterCriticalRegion();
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
    KeLeaveCriticalRegion();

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

static VOID PathCacheInvalidateUnder(const UNICODE_STRING* Dir, BOOLEAN KeepDir, BOOLEAN ChildrenOnly)
{
    for (ULONG i = 0; i < PATH_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.Buckets[i];

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&bucket->Lock);

        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PPATH_CACHE_ENTRY entry = CONTAINING_RECORD(e, PATH_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (PathCacheIsUnder(Dir, &entry->Path) &&
                !(KeepDir && entry->Path.Length == Dir->Length) &&
                !(ChildrenOnly && PathCacheIsBelowChild(Dir, &entry->Path)))
            {
                PathCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        ExReleasePushLockExclusive(&bucket->Lock);
        KeLeaveCriticalRegion();
    }
}

static VOID ListingCacheDropUnder(_In_opt_ const UNICODE_STRING* Dir)
{
    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        KeEnterCriticalRegion();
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
        KeLeaveCriticalRegion();
    }
}

VOID BlorgPathCacheInvalidatePrefix(const UNICODE_STRING* Dir)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer)
    {
        return;
    }

    PathCacheAdvanceSequence();
    PathCacheInvalidateUnder(Dir, FALSE, FALSE);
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

static VOID PathCacheSeedEntry(PUNICODE_STRING Scratch, USHORT DirLength, const WCHAR* Name, SIZE_T NameLength, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCacheIsComponent(Name, NameLength) ||
        DirLength + (NameLength * sizeof(WCHAR)) > Scratch->MaximumLength)
    {
        return;
    }

    RtlCopyMemory(C_CAST(PUCHAR, Scratch->Buffer) + DirLength, Name, NameLength * sizeof(WCHAR));
    Scratch->Length = C_CAST(USHORT, DirLength + (NameLength * sizeof(WCHAR)));

    PathCacheInsert(Scratch, TRUE, Meta, Ticket);

    Scratch->Length = DirLength;
}

VOID BlorgPathCacheSeedListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer)
    {
        return;
    }

    PathCacheInvalidateUnder(Dir, TRUE, 0 != ReadAcquire(&global.ChangeFeedLive));

    if (!Listing || Dir->Length + sizeof(WCHAR) > PATH_CACHE_MAX_PATH_BYTES)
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

    USHORT dirLength = Dir->Length;

    if (L'\\' != Dir->Buffer[(Dir->Length / sizeof(WCHAR)) - 1])
    {
        scratch.Buffer[dirLength / sizeof(WCHAR)] = L'\\';
        dirLength = C_CAST(USHORT, dirLength + sizeof(WCHAR));
    }

    scratch.Length = dirLength;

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

        PathCacheSeedEntry(&scratch, dirLength, sub->Name, sub->NameLength, &meta, Ticket);
    }

    meta.IsDirectory = FALSE;

    for (SIZE_T i = files; i > 0; i--)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(Listing, i - 1);

        meta.Size = file->Size;
        meta.CreationTime = file->CreationTime;
        meta.LastAccessedTime = file->LastAccessedTime;
        meta.LastModifiedTime = file->LastModifiedTime;

        PathCacheSeedEntry(&scratch, dirLength, file->Name, file->NameLength, &meta, Ticket);
    }

    ExFreePool(scratch.Buffer);
}

PDIRECTORY_INFO BlorgPathCacheLookupListing(const UNICODE_STRING* Dir, BOOLEAN AllowStale, _Out_opt_ PBOOLEAN Stale, _Out_opt_ PBOOLEAN RefreshOwed, _Inout_opt_ PPATH_CACHE_TICKET Ticket)
{
    BOOLEAN stale = FALSE;
    BOOLEAN owed = FALSE;
    PDIRECTORY_INFO listing = NULL;

    if (PathCache.Ready && Dir && 0 < Dir->Length && Dir->Buffer)
    {
        PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);
        ULONG64 now = KeQueryInterruptTime();
        ULONG64 lifetime = PathCacheLifetime();
        LONG generation = ReadNoFence(&PathCache.Generation);

        KeEnterCriticalRegion();
        ExAcquirePushLockShared(&bucket->Lock);

        for (PLIST_ENTRY e = bucket->List.Flink; e != &bucket->List; e = e->Flink)
        {
            PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);

            if (!RtlEqualUnicodeString(&entry->Path, Dir, TRUE))
            {
                continue;
            }

            if (ListingCacheEntryLive(entry, now, generation, lifetime))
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

                    owed = stale && (0 == InterlockedCompareExchange(&entry->RefreshClaimed, 1, 0));
                }
            }

            break;
        }

        ExReleasePushLockShared(&bucket->Lock);
        KeLeaveCriticalRegion();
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

static VOID ListingCacheReapDead(ULONG64 Now, LONG Generation, ULONG64 Lifetime)
{
    for (ULONG i = 0; i < LISTING_CACHE_BUCKETS; i++)
    {
        PATH_CACHE_BUCKET* bucket = &PathCache.ListingBuckets[i];

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&bucket->Lock);

        PLIST_ENTRY e = bucket->List.Flink;

        while (e != &bucket->List)
        {
            PLISTING_CACHE_ENTRY entry = CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link);
            PLIST_ENTRY next = e->Flink;

            if (!ListingCacheEntryLive(entry, Now, Generation, Lifetime))
            {
                ListingCacheRemoveEntry(bucket, entry);
            }

            e = next;
        }

        ExReleasePushLockExclusive(&bucket->Lock);
        KeLeaveCriticalRegion();
    }
}

BOOLEAN BlorgPathCachePublishListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket)
{
    if (!PathCache.Ready || !Dir || 0 == Dir->Length || !Dir->Buffer ||
        Dir->Length > PATH_CACHE_MAX_PATH_BYTES || !Listing || Listing->NoStore)
    {
        return FALSE;
    }

    PLISTING_CACHE_ENTRY newEntry = ExAllocatePoolZero(PagedPool, sizeof(LISTING_CACHE_ENTRY), LISTING_CACHE_TAG);

    if (newEntry)
    {
        newEntry->Path.Buffer = ExAllocatePoolUninitialized(PagedPool, Dir->Length, LISTING_CACHE_TAG);

        if (!newEntry->Path.Buffer)
        {
            ExFreePool(newEntry);
            newEntry = NULL;
        }
    }

    ULONG64 now = KeQueryInterruptTime();
    ULONG64 lifetime = PathCacheLifetime();
    ULONG64 issueTime = Ticket ? Ticket->IssueTime : now;
    LONG generation = ReadNoFence(&PathCache.Generation);
    LONG64 bytes = ListingCacheSizeOf(Listing);

    if (newEntry)
    {
        RtlCopyMemory(newEntry->Path.Buffer, Dir->Buffer, Dir->Length);
        newEntry->Path.Length = Dir->Length;
        newEntry->Path.MaximumLength = Dir->Length;
        newEntry->Listing = Listing;
        newEntry->Bytes = bytes;
        newEntry->IssueTime = issueTime;
        newEntry->Generation = C_CAST(ULONG, generation);
    }

    if (newEntry && ReadNoFence64(&PathCache.ListingBytes) + bytes > LISTING_CACHE_MAX_BYTES)
    {
        ListingCacheReapDead(now, generation, lifetime);
    }

    PATH_CACHE_BUCKET* bucket = ListingCacheBucket(Dir);

    KeEnterCriticalRegion();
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

        if (!ListingCacheEntryLive(entry, now, generation, lifetime))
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
            bucketBytes += CONTAINING_RECORD(e, LISTING_CACHE_ENTRY, Link)->Bytes;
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
    KeLeaveCriticalRegion();

    if (newEntry)
    {
        ExFreePool(newEntry->Path.Buffer);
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

        BOOLEAN separator = (L'\\' != parentPath->Buffer[(parentPath->Length / sizeof(WCHAR)) - 1]);
        SIZE_T length = parentPath->Length + (separator ? sizeof(WCHAR) : 0) + (sub->NameLength * sizeof(WCHAR));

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

        RtlCopyMemory(path->Buffer, parentPath->Buffer, parentPath->Length);
        path->Length = parentPath->Length;

        if (separator)
        {
            path->Buffer[path->Length / sizeof(WCHAR)] = L'\\';
            path->Length = C_CAST(USHORT, path->Length + sizeof(WCHAR));
        }

        RtlCopyMemory(C_CAST(PUCHAR, path->Buffer) + path->Length, sub->Name, sub->NameLength * sizeof(WCHAR));
        path->Length = C_CAST(USHORT, length);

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
    PathCacheAdvanceSequence();
    InterlockedIncrement(&PathCache.Generation);

    if (PathCache.Ready)
    {
        ListingCacheDropUnder(NULL);
    }
}

VOID BlorgPathCacheFollowFeed(BOOLEAN Live)
{
    if (Live)
    {
        BlorgPathCacheInvalidateAll();
    }

    WriteRelease(&global.ChangeFeedLive, Live ? 1 : 0);
}
