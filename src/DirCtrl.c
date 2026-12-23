#include "Driver.h"

//
// Directory control (query directory / notify) IRP handling: pattern
// matching, filling FILE_*_INFORMATION output buffers, the async
// directory-listing fetch and its completion, and directory-change
// notification registration.
//

//
// Rounds a directory-entry size up to the next 8-byte boundary, as
// required for NextEntryOffset alignment in the output buffer.
//
#define DIRCTRL_ALIGN_ENTRY(Size) ((C_CAST(ULONG, (Size)) + 7u) & ~7u)

//
// The largest entry a query writes: FILE_ID_BOTH_DIR_INFORMATION has the
// longest fixed part, and a listing admits names of up to MAX_NAME_LEN - 1
// characters. Entries are built in a scratch block of this size before they
// are copied to the caller's buffer.
//
#define DIRCTRL_ENTRY_MAX_BYTES \
    DIRCTRL_ALIGN_ENTRY(FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) + ((MAX_NAME_LEN - 1) * sizeof(WCHAR)))

//
// Every directory information class but FileNamesInformation begins with
// FILE_DIRECTORY_INFORMATION's fields up to FileNameLength, so one routine
// fills them all (DirCtrlFillEntry): they differ only in what lies between
// that and the name, all of which this volume reports as zero (EaSize, the
// short name, FileId), and so in where the name starts.
//
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileAttributes) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileAttributes));

//
// Where Class's entry keeps its name, or zero for a class a directory query
// does not take.
//
static ULONG DirCtrlNameOffset(FILE_INFORMATION_CLASS Class)
{
    switch (Class)
    {
        case FileDirectoryInformation:
        {
            return FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName);
        }
        case FileFullDirectoryInformation:
        {
            return FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName);
        }
        case FileIdFullDirectoryInformation:
        {
            return FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName);
        }
        case FileBothDirectoryInformation:
        {
            return FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName);
        }
        case FileIdBothDirectoryInformation:
        {
            return FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName);
        }
        case FileNamesInformation:
        {
            return FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName);
        }
        default:
        {
            return 0;
        }
    }
}

//
// Whether EntryName satisfies the handle's search criteria: always under
// CCB_FLAG_MATCH_ALL, else by wildcard matching or exact comparison
// depending on whether the pattern holds wildcards. Wrapped in a __try since
// FsRtlIsNameInExpression can raise STATUS_NO_MEMORY under low resources.
//
static BOOLEAN DirCtrlMatchPattern(PCCB Ccb, PUNICODE_STRING EntryName, BOOLEAN HasWildcards)
{
    if (FlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL))
    {
        return TRUE;
    }

    if (!HasWildcards)
    {
        return FsRtlAreNamesEqual(&Ccb->SearchPattern, EntryName, TRUE, NULL);
    }

    __try
    {
        return FsRtlIsNameInExpression(&Ccb->SearchPattern, EntryName, TRUE, NULL);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }
}

//
// Builds the EntryBytes-long output entry for listing entry Index in Entry,
// for a class whose name starts at NameOffset. NextEntryOffset always
// points past the entry; the last one written is terminated by
// DirCtrlEnumerate, which alone knows which that is.
//
static VOID DirCtrlFillEntry(PVOID Entry, ULONG EntryBytes, ULONG NameOffset, PDIRECTORY_INFO Listing, ULONG Index, const UNICODE_STRING* Name)
{
    RtlZeroMemory(Entry, EntryBytes);
    RtlCopyMemory(C_CAST(PUCHAR, Entry) + NameOffset, Name->Buffer, Name->Length);

    if (UFIELD_OFFSET(FILE_NAMES_INFORMATION, FileName) == NameOffset)
    {
        PFILE_NAMES_INFORMATION names = Entry;

        names->NextEntryOffset = EntryBytes;
        names->FileIndex = Index;
        names->FileNameLength = Name->Length;
        return;
    }

    PFILE_DIRECTORY_INFORMATION info = Entry;

    info->NextEntryOffset = EntryBytes;
    info->FileIndex = Index;
    info->FileNameLength = Name->Length;

    if (Index < Listing->FileCount)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(Listing, Index);

        info->CreationTime.QuadPart = file->CreationTime;
        info->LastAccessTime.QuadPart = file->LastAccessedTime;
        info->LastWriteTime.QuadPart = file->LastModifiedTime;
        info->EndOfFile.QuadPart = file->Size;
        info->AllocationSize.QuadPart = file->Size;
        info->FileAttributes = FILE_ATTRIBUTE_NORMAL;
    }
    else
    {
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(Listing, Index - Listing->FileCount);

        info->CreationTime.QuadPart = sub->CreationTime;
        info->LastAccessTime.QuadPart = sub->LastAccessedTime;
        info->LastWriteTime.QuadPart = sub->LastModifiedTime;
        info->FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
    }

    info->ChangeTime = info->LastWriteTime;
}

//
// Writes the entries of the handle's snapshot from *Index on that match its
// criteria to OutBuffer, until ReturnSingle is satisfied, the entries run
// out, or one does not fit OutLength. *BytesUsed and *Index, where the next
// query resumes, are set on every return. Caller holds the DCB resource, at
// least shared.
//
// Returns STATUS_SUCCESS if at least one entry was written,
// STATUS_NO_MORE_FILES if none matched, and STATUS_BUFFER_OVERFLOW only if
// the first match did not fit: returning it after a partial fill is what
// surfaces as the ERROR_MORE_DATA popup in Explorer.
//
// OutBuffer can be the caller's user-mode buffer, so it is only written
// through the user-mode accessors, as OutMode says: each entry is built in
// Scratch (DIRCTRL_ENTRY_MAX_BYTES) and copied out whole. A fault raises
// to the caller's handler. A name too long for the scratch, which no
// listing admits, overflows instead of overrunning it.
//
// The last entry written ends the chain with a zero NextEntryOffset, the
// first ULONG of every class, whatever stopped the enumeration: a caller
// walking it would otherwise read on into a slot nothing was written to.
//
static NTSTATUS DirCtrlEnumerate(PCCB Ccb, PULONG Index, BOOLEAN ReturnSingle, ULONG NameOffset, PUCHAR OutBuffer, ULONG OutLength, KPROCESSOR_MODE OutMode, PVOID Scratch, PULONG BytesUsed)
{
    PDIRECTORY_INFO listing = Ccb->Entries;
    const ULONG totalEntries = C_CAST(ULONG, listing->FileCount + listing->SubDirCount);
    const BOOLEAN hasWildcards = FsRtlDoesNameContainWildCards(&Ccb->SearchPattern);
    PUCHAR lastEntry = NULL;
    ULONG used = 0;
    BOOLEAN overflow = FALSE;

    while (*Index < totalEntries && !(ReturnSingle && lastEntry))
    {
        UNICODE_STRING name;
        BlorgGetDirectoryEntryName(listing, *Index, &name);

        if (DirCtrlMatchPattern(Ccb, &name, hasWildcards))
        {
            const ULONG entryBytes = DIRCTRL_ALIGN_ENTRY(NameOffset + name.Length);

            if (entryBytes > OutLength - used || entryBytes > DIRCTRL_ENTRY_MAX_BYTES)
            {
                overflow = TRUE;
                break;
            }

            DirCtrlFillEntry(Scratch, entryBytes, NameOffset, listing, *Index, &name);

            lastEntry = OutBuffer + used;
            CopyToMode(lastEntry, Scratch, entryBytes, OutMode);
            used += entryBytes;
        }

        (*Index)++;
    }

    *BytesUsed = used;

    if (!lastEntry)
    {
        return overflow ? STATUS_BUFFER_OVERFLOW : STATUS_NO_MORE_FILES;
    }

    WriteULongToMode(C_CAST(PULONG, lastEntry), 0, OutMode);

    return STATUS_SUCCESS;
}

#define DIRCTRL_FETCH_TAG 'FDLB'
#define DIRCTRL_ENTRY_TAG 'EDLB'

//
// One directory-listing fetch in flight: the query waiting on it, or none
// for a background refresh, which instead owns a copy of the directory's
// path because no handle keeps the DCB alive for it. The ticket is taken
// at issue, so the result is refused by the listing and path caches if an
// invalidation overtook it on the wire. NonPagedPoolNx throughout: a fetch
// that fails is completed on the failure path, which frees this context.
//
typedef struct _DIRCTRL_FETCH
{
    PIRP              Irp;    // the query, or NULL for a refresh
    UNICODE_STRING    Path;   // owned copy, refresh only
    PATH_CACHE_TICKET Ticket; // taken immediately before the request is issued
} DIRCTRL_FETCH, * PDIRCTRL_FETCH;

CHECK_PADDING_BETWEEN(DIRCTRL_FETCH, Irp, Path);
CHECK_PADDING_BETWEEN(DIRCTRL_FETCH, Path, Ticket);
CHECK_PADDING_END(DIRCTRL_FETCH, Ticket);

//
//  Offers a fetched listing to the listing cache and, if it is the current
//  truth for the directory, seeds the path cache from it: every child
//  becomes a live entry with the listing's metadata, replacing any stale
//  not-found, and other children are dropped, deeper entries too unless the
//  change feed is live (BlorgPathCacheSeedListing).
//  Both refuse it if an invalidation ran after the fetch was issued, and the
//  listing cache also refuses one older than the snapshot it already holds.
//  Runs at PASSIVE_LEVEL from a successful fetch's completion.
//
//  A subtree answer's descendants are taken off the listing first, so the
//  snapshot the cache and the handle share never holds them, and are then
//  published as listings of their own. The seed only touches the path
//  cache, which they do not seed, so the two may run in either order.
//
static VOID DirCtrlPublish(const UNICODE_STRING* Dir, PDIRECTORY_INFO DirInfo, const PATH_CACHE_TICKET* Ticket)
{
    SIZE_T count = 0;
    PDIRECTORY_DESCENDANT descendants = BlorgTakeDescendants(DirInfo, &count);

    if (BlorgPathCachePublishListing(Dir, DirInfo, Ticket))
    {
        BlorgPathCacheSeedListing(Dir, DirInfo, Ticket);
    }

    if (descendants)
    {
        const SIZE_T published = BlorgPathCachePublishDescendants(Dir, DirInfo, descendants, count, Ticket);

        BLORGFS_STAT_ADD(ListingsPrefetched, published);
        BlorgReleaseDescendants(descendants, count);
    }
}

//
//  Completion for the fetch a directory query issued on a listing-cache
//  miss. A success runs at PASSIVE_LEVEL (Client.c bounces deserialization
//  there), so the ERESOURCE is legal; it is wrapped in a critical region
//  since a system worker thread does not disable APCs the way an FSP thread
//  does. A failure only completes the IRP and frees nonpaged memory.
//
//  The listing becomes this handle's snapshot unless the handle already has
//  one: a second query on the same handle can race this fetch with its own
//  (see BlorgVolumeDirectoryControl), and an enumeration that has started on
//  one snapshot must not have it swapped underneath. The loser's reference
//  is dropped. The IRP is then re-queued with NET_DONE set so the PASSIVE
//  enumeration runs on an FSP thread; if BlorgFsdRequeueRequest fails (FSP
//  threads tearing down), the snapshot already belongs to the CCB and is
//  released with it, so the query is simply failed.
//
static VOID DirCtrlComplete(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext)
{
    PDIRCTRL_FETCH fetch = CallerContext;
    PIRP irp = fetch->Irp;

    if (!NT_SUCCESS(Status))
    {
        ExFreePool(fetch);
        BlorgCompleteRequest(irp, Status, IO_DISK_INCREMENT);
        return;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(irp);
    PDCB dcb = irpSp->FileObject->FsContext;
    PCCB ccb = irpSp->FileObject->FsContext2;

    DirCtrlPublish(&dcb->FullPath, DirInfo, &fetch->Ticket);
    ExFreePool(fetch);

    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(dcb->Header.Resource, TRUE);

    if (!ccb->Entries)
    {
        ccb->Entries = DirInfo;
        DirInfo = NULL;
    }

    ExReleaseResourceLite(dcb->Header.Resource);
    KeLeaveCriticalRegion();

    BlorgReleaseDirectoryInfo(DirInfo);

    BlorgSetIrpContextFlag(irp, IRP_CONTEXT_FLAG_NET_DONE);

    NTSTATUS requeue = BlorgFsdRequeueRequest(irp);

    if (STATUS_PENDING != requeue)
    {
        BlorgCompleteRequest(irp, requeue, IO_DISK_INCREMENT);
    }
}

//
//  Issues the listing fetch for a query that missed the listing cache.
//  STATUS_PENDING means DirCtrlComplete owns the IRP and the context; any
//  other result means the completion never ran, so the context is freed
//  here and the caller completes the IRP with the result.
//
static NTSTATUS DirCtrlFetch(PIRP Irp, const DCB* Dcb)
{
    PDIRCTRL_FETCH fetch = ExAllocatePoolZero(NonPagedPoolNx, sizeof(DIRCTRL_FETCH), DIRCTRL_FETCH_TAG);

    if (!fetch)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fetch->Irp = Irp;
    BlorgPathCacheTakeTicket(&fetch->Ticket);

    NTSTATUS result = BlorgHttpGetDirectoryInfo(&Dcb->FullPath, global.SubtreeEntries, DirCtrlComplete, fetch);

    if (STATUS_PENDING != result)
    {
        ExFreePool(fetch);
    }

    return result;
}

//
//  Completion for a background refresh: publishes the new snapshot for the
//  queries that come after, and drops the fetch's own reference. Nothing
//  waits on it. A failure leaves the stale snapshot to age out (see
//  BlorgPathCacheLookupListing).
//
static VOID DirCtrlRefreshComplete(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext)
{
    PDIRCTRL_FETCH fetch = CallerContext;

    if (NT_SUCCESS(Status))
    {
        DirCtrlPublish(&fetch->Path, DirInfo, &fetch->Ticket);
        BlorgReleaseDirectoryInfo(DirInfo);
    }

    ExFreePool(fetch->Path.Buffer);
    ExFreePool(fetch);
}

//
//  Refetches a directory whose cached listing a query was just answered from
//  stale, so the next query gets a fresh one. Called with no resource held;
//  a refresh that cannot be issued is dropped, the same as one that fails.
//
static VOID DirCtrlRefresh(const UNICODE_STRING* Dir)
{
    PDIRCTRL_FETCH fetch = ExAllocatePoolZero(NonPagedPoolNx, sizeof(DIRCTRL_FETCH), DIRCTRL_FETCH_TAG);

    if (!fetch)
    {
        return;
    }

    fetch->Path.Buffer = ExAllocatePoolUninitialized(NonPagedPoolNx, Dir->Length, DIRCTRL_FETCH_TAG);

    if (!fetch->Path.Buffer)
    {
        ExFreePool(fetch);
        return;
    }

    RtlCopyMemory(fetch->Path.Buffer, Dir->Buffer, Dir->Length);
    fetch->Path.Length = Dir->Length;
    fetch->Path.MaximumLength = Dir->Length;

    BLORGFS_STAT_INC(ListingRefreshes);
    BlorgPathCacheTakeTicket(&fetch->Ticket);

    if (STATUS_PENDING != BlorgHttpGetDirectoryInfo(&fetch->Path, 0, DirCtrlRefreshComplete, fetch))
    {
        ExFreePool(fetch->Path.Buffer);
        ExFreePool(fetch);
    }
}

//
//  Gives a handle that has none the snapshot it will enumerate. An initial
//  query or a restart scan drops the one the handle had first, holding the
//  DCB resource exclusive: a restart is a request to read the directory
//  again. Any other query may get here beside another on the same handle
//  under the shared resource, so the install is a compare-exchange from
//  NULL and the loser drops its reference -- the pointer must be published
//  exactly once without a lock that both hold.
//
static VOID DirCtrlInstallSnapshot(PCCB Ccb, PDIRECTORY_INFO Snapshot)
{
    if (NULL != InterlockedCompareExchangePointer(C_CAST(PVOID volatile*, &Ccb->Entries), Snapshot, NULL))
    {
        BlorgReleaseDirectoryInfo(Snapshot);
    }
}

//
// Whether Context is a directory's node, the volume root included.
//
static BOOLEAN DirCtrlIsDirectory(PVOID Context)
{
    const ULONG_PTR type = GET_NODE_TYPE(Context);

    return (BLORGFS_DCB_SIGNATURE == type) || (BLORGFS_ROOT_DCB_SIGNATURE == type);
}

//
// Whether an earlier query set what this handle searches for.
//
static BOOLEAN DirCtrlHasCriteria(const CCB* Ccb)
{
    return Ccb->SearchPattern.Buffer || FlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL);
}

//
// Starts a handle's scan over: its search criteria become Pattern, or every
// entry with none or a bare "*", and the snapshot it had is dropped so the
// scan reads the directory again. Caller holds the DCB resource exclusive.
//
static NTSTATUS DirCtrlBeginScan(PCCB Ccb, const UNICODE_STRING* Pattern)
{
    Ccb->Flags = 0;

    if (Ccb->SearchPattern.Buffer)
    {
        RtlFreeUnicodeString(&Ccb->SearchPattern);
        RtlZeroMemory(&Ccb->SearchPattern, sizeof(UNICODE_STRING));
    }

    BlorgReleaseDirectoryInfo(Ccb->Entries);
    Ccb->Entries = NULL;

    if (!Pattern || !Pattern->Buffer || 0 == Pattern->Length ||
        (sizeof(WCHAR) == Pattern->Length && L'*' == Pattern->Buffer[0]))
    {
        SetFlag(Ccb->Flags, CCB_FLAG_MATCH_ALL);
        return STATUS_SUCCESS;
    }

    return RtlUpcaseUnicodeString(&Ccb->SearchPattern, Pattern, TRUE);
}

//
// Fills the caller's buffer from the handle's snapshot and moves the handle
// past what it returned, unless the query named its own index. Caller holds
// the DCB resource, at least shared.
//
static NTSTATUS DirCtrlReturnEntries(PIRP Irp, PIO_STACK_LOCATION IrpSp, PCCB Ccb)
{
    const ULONG nameOffset = DirCtrlNameOffset(IrpSp->Parameters.QueryDirectory.FileInformationClass);

    if (0 == nameOffset)
    {
        return STATUS_INVALID_INFO_CLASS;
    }

    PVOID buffer = (!Irp->MdlAddress) ?
        Irp->UserBuffer :
        MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

    PVOID scratch = buffer ? ExAllocatePoolUninitialized(PagedPool, DIRCTRL_ENTRY_MAX_BYTES, DIRCTRL_ENTRY_TAG) : NULL;

    if (!scratch)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    const BOOLEAN indexSpecified = BooleanFlagOn(IrpSp->Flags, SL_INDEX_SPECIFIED);
    ULONG index = indexSpecified ? IrpSp->Parameters.QueryDirectory.FileIndex : C_CAST(ULONG, Ccb->CurrentIndex);
    NTSTATUS result;

    __try
    {
        ULONG used = 0;

        result = DirCtrlEnumerate(
            Ccb,
            &index,
            BooleanFlagOn(IrpSp->Flags, SL_RETURN_SINGLE_ENTRY),
            nameOffset,
            buffer,
            IrpSp->Parameters.QueryDirectory.Length,
            (!Irp->MdlAddress) ? Irp->RequestorMode : KernelMode,
            scratch,
            &used);

        if (NT_SUCCESS(result))
        {
            Irp->IoStatus.Information = used;
        }

        if (!indexSpecified)
        {
            Ccb->CurrentIndex = index;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        result = GetExceptionCode();
    }

    ExFreePool(scratch);

    return result;
}

//
// IRP_MN_QUERY_DIRECTORY on the volume: acquires the DCB resource as the
// scan needs, takes a listing snapshot from the listing cache or fetches one
// over HTTP and re-enters via NET_DONE, then enumerates it into the caller's
// buffer.
//
// Each handle enumerates its own snapshot (CCB.Entries), taken on its
// initial query and again on every restart scan, and kept unchanged in
// between: an enumeration in progress never sees entries move under its
// index, which is what NTFS and SMB give a caller too. A newer listing of
// the same directory replaces the cached one for the queries that come
// after, never the one a handle is reading. The handle's criteria are
// re-checked after acquiring the resource exclusive, since another thread
// could have set them in the window before the lock was taken; a query that
// finds them set is no longer initial and carries on shared. A restart scan
// keeps the resource exclusive whatever it finds: it is about to replace the
// handle's snapshot, which a query holding the resource shared may be
// enumerating.
//
// The listing cache answers fresh snapshots outright, and stale ones too
// within its bounded window, in which case this query owes one background
// refresh (DirCtrlRefresh), issued after the resource is released. Only a
// miss fetches in the foreground: the ERESOURCE cannot be held across the
// async completion (it runs on a different thread), so it is released
// before issuing, and a restart scan drops the handle's old snapshot first
// so the completion installs the new one. DirCtrlComplete publishes the
// listing and re-queues this IRP with NET_DONE set, and that pass must not
// begin the scan again, which would drop what the fetch brought.
//
// A snapshot is looked for whenever the handle has none, not only on an
// initial query or a restart: a second QUERY_DIRECTORY on the same handle,
// arriving after the first has set the pattern but before that first
// fetch has completed, is neither, and used to fall through to "no
// listing, therefore no more files", which is wrong; NULL only ever means
// "not fetched yet", never "empty" (an empty directory still produces a
// real zero-count DIRECTORY_INFO). That second query may issue a second
// fetch; whichever completes first becomes the handle's snapshot and the
// other is released (DirCtrlComplete). The NET_DONE pass looks again for
// the same reason if a racing restart on the handle dropped the snapshot
// the completion installed.
//
// A miss is the only query posted to the FSP, and it is posted when not
// already there: the fetch can complete the IRP before it returns, so it
// is only issued once the IRP is pending. An initial query or a restart
// sets the handle's pattern and takes its snapshot in the FSD, where a
// cached listing answers it at once; they used to be posted first, which
// cost a cached tree walk a worker hop, a buffer lock and a system-PTE
// map per directory. The FSP pass of one that missed finds the pattern
// set, so it is no longer an initial query and takes the resource shared,
// which is all a lookup needs.
//
static NTSTATUS DirCtrlQuery(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    BLORGFS_PRINT("DirCtrlQuery...\n");
    BLORGFS_PRINT(" Irp                    = %p\n", Irp);
    BLORGFS_PRINT(" ->Length               = %08lx\n", IrpSp->Parameters.QueryDirectory.Length);
    BLORGFS_PRINT(" ->FileName             = %wZ\n", IrpSp->Parameters.QueryDirectory.FileName);
    BLORGFS_PRINT(" ->FileInformationClass = %08lx\n", IrpSp->Parameters.QueryDirectory.FileInformationClass);
    BLORGFS_PRINT(" ->FileIndex            = %08lx\n", IrpSp->Parameters.QueryDirectory.FileIndex);
    BLORGFS_PRINT(" ->UserBuffer           = %p\n", Irp->UserBuffer);
    BLORGFS_PRINT(" ->RequestorMode        = %lu\n", Irp->RequestorMode);
    BLORGFS_PRINT(" ->RestartScan          = %08lx\n", FlagOn(IrpSp->Flags, SL_RESTART_SCAN));
    BLORGFS_PRINT(" ->ReturnSingleEntry    = %08lx\n", FlagOn(IrpSp->Flags, SL_RETURN_SINGLE_ENTRY));
    BLORGFS_PRINT(" ->IndexSpecified       = %08lx\n", FlagOn(IrpSp->Flags, SL_INDEX_SPECIFIED));

    PDCB dcb = IrpSp->FileObject->FsContext;
    PCCB ccb = IrpSp->FileObject->FsContext2;

    if (!DirCtrlIsDirectory(dcb) || !ccb)
    {
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG_PTR irpFlags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    const BOOLEAN wait = BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_WAIT);
    const BOOLEAN netDone = BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_NET_DONE);
    const BOOLEAN restartScan = BooleanFlagOn(IrpSp->Flags, SL_RESTART_SCAN);
    BOOLEAN beginScan = restartScan || !DirCtrlHasCriteria(ccb);

    const BOOLEAN acquired = beginScan ?
        ExAcquireResourceExclusiveLite(dcb->Header.Resource, wait) :
        ExAcquireResourceSharedLite(dcb->Header.Resource, wait);

    if (!acquired)
    {
        BLORGFS_PRINT("DirCtrlQuery: Enqueue to Fsp\n");
        return BlorgFsdPostRequest(Irp, IrpSp);
    }

    if (beginScan && !restartScan && DirCtrlHasCriteria(ccb))
    {
        beginScan = FALSE;
        ExConvertExclusiveToSharedLite(dcb->Header.Resource);
    }

    if (restartScan)
    {
        ccb->CurrentIndex = 0;
    }

    if (beginScan && !netDone)
    {
        NTSTATUS result = DirCtrlBeginScan(ccb, IrpSp->Parameters.QueryDirectory.FileName);

        if (!NT_SUCCESS(result))
        {
            ExReleaseResourceLite(dcb->Header.Resource);
            return result;
        }
    }

    BOOLEAN refreshOwed = FALSE;

    if (!ReadPointerAcquire(C_CAST(PVOID volatile*, &ccb->Entries)))
    {
        BOOLEAN stale = FALSE;
        PDIRECTORY_INFO snapshot = BlorgPathCacheLookupListing(&dcb->FullPath, TRUE, &stale, &refreshOwed, NULL);

        if (!snapshot)
        {
            ExReleaseResourceLite(dcb->Header.Resource);

            if (!BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_IN_FSP))
            {
                BLORGFS_PRINT("DirCtrlQuery: Enqueue to Fsp\n");
                return BlorgFsdPostRequest(Irp, IrpSp);
            }

            BLORGFS_STAT_INC(ListingCacheMisses);
            return DirCtrlFetch(Irp, dcb);
        }

        if (stale)
        {
            BLORGFS_STAT_INC(ListingCacheStaleHits);
        }
        else
        {
            BLORGFS_STAT_INC(ListingCacheHits);
        }

        DirCtrlInstallSnapshot(ccb, snapshot);
    }

    NTSTATUS result = DirCtrlReturnEntries(Irp, IrpSp, ccb);

    ExReleaseResourceLite(dcb->Header.Resource);

    if (refreshOwed)
    {
        DirCtrlRefresh(&dcb->FullPath);
    }

    return result;
}

//
// IRP_MN_NOTIFY_CHANGE_DIRECTORY on the volume: registers the watch with the
// FsRtl notify package, which holds the IRP pending until a change is
// reported under the directory or the handle is cleaned up
// (FsRtlNotifyCleanup in CleanupVolume). Changes are reported only from the
// server's change feed (ChangeFeed.c), and the package matches them against
// this name, so the name is the DCB's FullPath, spelled as the feed's paths
// are converted (HttpDeserializeChangeBatch). The package marks the IRP
// pending itself, so nothing may touch the IRP afterward.
//
static NTSTATUS DirCtrlNotify(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PDCB dcb = IrpSp->FileObject->FsContext;
    PCCB ccb = IrpSp->FileObject->FsContext2;

    if (!DirCtrlIsDirectory(dcb) || !ccb)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(dcb->VolumeDeviceObject);

    FsRtlNotifyFullChangeDirectory(
        devExt->NotifySync,
        &devExt->NotifyList,
        ccb,
        C_CAST(PSTRING, &dcb->FullPath),
        BooleanFlagOn(IrpSp->Flags, SL_WATCH_TREE),
        FALSE,
        IrpSp->Parameters.NotifyDirectory.CompletionFilter,
        Irp,
        NULL,
        NULL);

    return STATUS_PENDING;
}

//
// Handles IRP_MJ_DIRECTORY_CONTROL for the volume device, in the FSD and
// again from the FSP for a query posted there.
//
NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    switch (IrpSp->MinorFunction)
    {
        case IRP_MN_QUERY_DIRECTORY:
        {
            return DirCtrlQuery(Irp, IrpSp);
        }
        case IRP_MN_NOTIFY_CHANGE_DIRECTORY:
        {
            return DirCtrlNotify(Irp, IrpSp);
        }
        default:
        {
            BLORGFS_LOG("UNHANDLED DirectoryControl minor=%u -> STATUS_INVALID_DEVICE_REQUEST\n", IrpSp->MinorFunction);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

//
// IRP_MJ_DIRECTORY_CONTROL dispatch entry point: routes to
// BlorgVolumeDirectoryControl for the volume device, completes as
// unsupported for the disk/FSDO devices, and completes synchronously
// unless the volume handler returns STATUS_PENDING (async HTTP fetch or
// a pending notify registration).
//
// One switch body covers everything that is not the volume, unknown kinds
// included -- the same unconditional-completion rule as BlorgRead's switch
// and for the same reason: the cases complete inside themselves, so a kind
// matching none of them would strand the IRP.
//
NTSTATUS BlorgDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    BOOLEAN topLevel = BlorgIsIrpTopLevel(Irp);

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            BlorgSetupIrpContext(Irp, IoIsOperationSynchronous(Irp));

            result = BlorgVolumeDirectoryControl(Irp, irpSp);
            if (STATUS_PENDING != result)
            {
                BlorgCompleteRequest(Irp, result, IO_DISK_INCREMENT);
            }
            break;
        }
        case BlorgDeviceDisk:
        case BlorgDeviceFileSystem:
        default:
        {
            BlorgCompleteRequest(Irp, result, IO_DISK_INCREMENT);
            break;
        }
    }
    FsRtlExitFileSystem();

    if (topLevel)
    {
        IoSetTopLevelIrp(NULL);
    }

    return result;
}
