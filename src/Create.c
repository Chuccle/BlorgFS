#include "Driver.h"

//
//  IRP_MJ_CREATE handling: access/share-access checks, oplock breaks on
//  sharing violations, path resolution against in-memory FCB/DCB tree,
//  path-cache and parent-listing lookups, and the async network fallback
//  (BlorgHttpGetFileInformation) that re-drives the create via the FSP
//  once remote metadata is available.
//

//
//  The access this read-only volume grants, as one set rather than two
//  predicates that each restated it.
//
//  MAXIMUM_ALLOWED belongs here, not outside. It is not a request for write
//  access -- it means "grant whatever I am entitled to" -- and the
//  entitlement is decided before either check below runs: the devices are
//  FILE_DEVICE_SECURE_OPEN, so the I/O manager resolves MAXIMUM_ALLOWED
//  against the device security descriptor and sets the handle's granted
//  access from that. These checks are the second, independent gate.
//
//  Note FILE_READ_DATA and FILE_LIST_DIRECTORY are the same bit, as are
//  FILE_EXECUTE and FILE_TRAVERSE; both spellings are listed because both
//  are what a caller writes, and neither is redundant to a reader.
//
#define BLORGFS_READ_ONLY_ACCESS (DELETE |    \
    READ_CONTROL |                            \
    WRITE_OWNER |                             \
    WRITE_DAC |                               \
    SYNCHRONIZE |                             \
    ACCESS_SYSTEM_SECURITY |                  \
    FILE_READ_DATA |                          \
    FILE_READ_EA |                            \
    FILE_WRITE_EA |                           \
    FILE_READ_ATTRIBUTES |                    \
    FILE_WRITE_ATTRIBUTES |                   \
    FILE_EXECUTE |                            \
    FILE_LIST_DIRECTORY |                     \
    FILE_TRAVERSE |                           \
    MAXIMUM_ALLOWED)

//
//  What a directory grants on top of that: adding or removing a child is a
//  normal directory operation, not a data write in the file sense. This
//  difference is the entire reason CreateIsAccessPermitted asks what is opened.
//
#define BLORGFS_DIRECTORY_CHILD_ACCESS (FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_DELETE_CHILD)

//
//  Whether this read-only volume can honour a desired-access mask.
//
//  Deliberately no KdBreakPoint() on a refusal, here or on the disposition
//  check in BlorgVolumeCreate. Refusing a write on a read-only volume is an
//  expected, well-defined outcome, not an anomaly: Explorer, Defender and
//  SearchHost probe files with write masks unprompted, and anything that
//  registers a library or saves settings (Steam, game launchers) opens for
//  write as a matter of course. KdBreakPoint() is an `int 3` in Debug
//  builds, so trapping here halted the entire guest -- indistinguishable
//  from VM/VIX flakiness, and the cause of many "frozen VM" incidents.
//  See "Debugging the VM" in AGENTS.md.
//
//  ReadOnlyAccessMaskIsDecidedBitByBit in
//  tests\sandbox\CreateDirectoryTest.cpp drives all 32 bits through a real
//  open against the sets above. A mask is refused for any bit outside the
//  permitted set, so deciding every single bit correctly decides every
//  combination.
//
static BOOLEAN CreateIsAccessPermitted(ACCESS_MASK DesiredAccess, BOOLEAN IsDirectory)
{
    const ACCESS_MASK permitted = IsDirectory ?
        (BLORGFS_READ_ONLY_ACCESS | BLORGFS_DIRECTORY_CHILD_ACCESS) :
        BLORGFS_READ_ONLY_ACCESS;

    return !FlagOn(DesiredAccess, ~permitted);
}

//
//  Establishes or checks share access for an open: the first handle to a
//  node seeds the SHARE_ACCESS state via IoSetShareAccess, every
//  subsequent handle is validated against it via IoCheckShareAccess.
//
static NTSTATUS CreateApplyShareAccess(PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PSHARE_ACCESS Sa, BOOLEAN FirstOpen)
{
    if (FirstOpen)
    {
        IoSetShareAccess(*DesiredAccess, ShareAccess, FileObject, Sa);
        return STATUS_SUCCESS;
    }

    return IoCheckShareAccess(*DesiredAccess, ShareAccess, FileObject, Sa, TRUE);
}

//
//  Called from CreateOpenNode when CreateApplyShareAccess returns
//  a sharing violation. A handle (RH/RWH) oplock holder may be keeping the
//  file open for caching; break it so the holder closes and the conflict
//  can resolve when the FSP re-drives this create -- without this a handle
//  oplock locks the conflicting opener out permanently. Mirrors fastfat's
//  FsRtlOplockBreakH on the sharing-violation path (create.c). Must be
//  called under the node resource. Returns STATUS_PENDING if the break was
//  posted (the IRP now belongs to the oplock package), the break error, or
//  -- when there is no handle oplock to break -- the original sharing
//  status. Honors FILE_COMPLETE_IF_OPLOCKED: that caller explicitly asked
//  not to trigger a break, so we just hand its sharing violation back.
//
static NTSTATUS CreateBreakHandleOplockOnSharingViolation(POPLOCK Oplock, PIRP Irp, NTSTATUS ShareStatus)
{
    if ((STATUS_SHARING_VIOLATION != ShareStatus) ||
        FlagOn(IoGetCurrentIrpStackLocation(Irp)->Parameters.Create.Options, FILE_COMPLETE_IF_OPLOCKED))
    {
        return ShareStatus;
    }

    NTSTATUS breakStatus = FsRtlOplockBreakH(Oplock, Irp, 0, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    return (STATUS_SUCCESS == breakStatus) ? ShareStatus : breakStatus;
}

//
//  Opens a handle to a resident file or directory: checks what the caller
//  asked for against what the node is, breaks any conflicting oplock, bumps
//  RefCount, and applies share access -- all under the node's resource so the
//  oplock break is atomic with the RefCount/share-access update (see
//  CreateBreakHandleOplockOnSharingViolation). That atomicity is the point:
//  OplockRequest grants under this same resource using UncleanCount as
//  OpenCount, so without it a grant could slip into the gap between the
//  break and the bump and hand out an oplock this open never broke. The
//  oplock package is internally thread-safe, but that protects only the
//  OPLOCK structure, not this open-count invariant. FsRtlCheckOplock is
//  called unconditionally (it fast-returns SUCCESS with no oplock). On a
//  pending break it posts the IRP and returns STATUS_PENDING;
//  BlorgOplockComplete re-queues it to the FSP, which re-drives this create
//  from the top, releasing the resource so the re-drive starts from a clean
//  slate.
//
//  The node must not be reapable meanwhile: pinned by the warm path, held by
//  the VCB resource on the cold one, or the root, which is never reaped.
//
//  The handle's CCB carries a directory's enumeration state or the
//  read-ahead granule Cc is told on a file's file object
//  (ReadAdaptGranularity, Read.c). It is allocated after the oplock check so
//  a pending break leaks nothing.
//
//  Clears a file's read-ahead idle stamp on every open, which is not
//  bookkeeping but a correctness fix. An FCB outlives its handles -- a
//  closed file is parked on the delayed close list and revived on re-open --
//  so a stale stamp charges the first read of a new session the gap since
//  the last read of the previous one. Measured, that was a single 402-second
//  sample reported as a consumer idling 99.7% of a run lasting seconds.
//  Cleared on every open rather than only the first: a second handle
//  arriving mid-session costs one lost sample, where keeping the stamp risks
//  a fabricated one, and the statistics block's standard is that a counter
//  may be lossy and may never be invented.
//
static NTSTATUS CreateOpenNode(PIRP Irp, PIO_STACK_LOCATION IrpSp, PCOMMON_CONTEXT Node, const DEVICE_OBJECT* VolumeDeviceObject)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    const ACCESS_MASK* desiredAccess = &IrpSp->Parameters.Create.SecurityContext->DesiredAccess;
    const BOOLEAN isDirectory = (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(Node));

    if (isDirectory && FlagOn(IrpSp->Parameters.Create.Options, FILE_NON_DIRECTORY_FILE))
    {
        return STATUS_FILE_IS_A_DIRECTORY;
    }

    if (!isDirectory && FlagOn(IrpSp->Parameters.Create.Options, FILE_DIRECTORY_FILE))
    {
        return STATUS_NOT_A_DIRECTORY;
    }

    if (!CreateIsAccessPermitted(*desiredAccess, isDirectory))
    {
        return STATUS_ACCESS_DENIED;
    }

    ASSERT((BLORGFS_ROOT_DCB_SIGNATURE == GET_NODE_TYPE(Node)) ||
           (0 < Node->PinCount) ||
           ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb->Header.Resource));

    ExAcquireResourceExclusiveLite(Node->Header.Resource, TRUE);

    NTSTATUS result = FsRtlCheckOplock(&Node->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    if (STATUS_SUCCESS != result)
    {
        ExReleaseResourceLite(Node->Header.Resource);
        return result;
    }

    PCCB ccb;

    result = BlorgCreateCCB(&ccb, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(Node->Header.Resource);
        return result;
    }

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Node->RefCount));

    result = CreateApplyShareAccess(fileObject, desiredAccess, IrpSp->Parameters.Create.ShareAccess, &Node->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Node->RefCount);
        result = CreateBreakHandleOplockOnSharingViolation(&Node->Header.Oplock, Irp, result);
        ExReleaseResourceLite(Node->Header.Resource);
        BlorgFreeFileContext(ccb, VolumeDeviceObject);
        return result;
    }

    if (!isDirectory)
    {
        PFCB fcb = C_CAST(PFCB, Node);

        fcb->ReadIdleLastEndQpc = 0;
        fcb->UncleanCount++;
        fileObject->SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;
    }

    ExReleaseResourceLite(Node->Header.Resource);

#pragma warning(suppress: 28175)
    fileObject->Vpb = global.DiskDeviceObject->Vpb;
    fileObject->FsContext = Node;
    fileObject->FsContext2 = ccb;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

//
//  Opens a handle to the volume object itself (empty file name, no
//  related file object). No oplock handling -- the VCB has no oplock --
//  just access check, RefCount bump, and share access under the VCB
//  resource.
//
static NTSTATUS CreateOpenVcb(PIRP Irp, PIO_STACK_LOCATION IrpSp, PVCB Vcb)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    const ACCESS_MASK* desiredAccess = &IrpSp->Parameters.Create.SecurityContext->DesiredAccess;

    if (!CreateIsAccessPermitted(*desiredAccess, FALSE))
    {
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceExclusiveLite(Vcb->Header.Resource, TRUE);

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Vcb->RefCount));

    NTSTATUS result = CreateApplyShareAccess(fileObject, desiredAccess, IrpSp->Parameters.Create.ShareAccess, &Vcb->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Vcb->RefCount);
        ExReleaseResourceLite(Vcb->Header.Resource);
        return result;
    }

    ExReleaseResourceLite(Vcb->Header.Resource);

#pragma warning(suppress: 28175)
    fileObject->Vpb = global.DiskDeviceObject->Vpb;
    fileObject->FsContext = Vcb;
    fileObject->FsContext2 = NULL;
    fileObject->SectionObjectPointer = &Vcb->NonPaged->SectionObjectPointers;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

//
//  Whether a resident FCB may answer an open as it is. An FCB outlives its
//  handles while Cc or Mm still reference its file object, so without this
//  a file changed on the server reopened with the size and pages of the
//  copy read before it. The FCB follows the path cache's rule, which the
//  TTL and the change feed keep honest, so it inherits both without
//  invalidation plumbing of its own. Its own stamp answers first, with no
//  lock taken: nothing invalidated since its metadata was read, and that
//  read younger than the cache's lifetime. Any invalidation anywhere fails
//  the stamp, so it then asks the path cache, and trusts the FCB while the
//  entry there has the same size and write time. Anything else sends the
//  open down the cold path for current metadata, which CreateFcbRefresh
//  applies.
//
//  A file some handle still has open is trusted as it is. Its handles share
//  one FCB and one cache, and changing the size under them would tear the
//  view a reader is in the middle of, so the refresh waits for the first
//  open after the last cleanup: NFS's close-to-open rule.
//  ShareAccess.OpenCount is that count: IoSetShareAccess counts only opens
//  with data access, the only ones that can read the cache, and each
//  cleanup removes one. Read here without the FCB resource it is a hint;
//  CreateFcbRefresh re-reads it under the resource before acting on it.
//
static BOOLEAN CreateFcbIsCurrent(PFCB Fcb)
{
    if ((0 != ReadNoFence(C_CAST(LONG*, &Fcb->ShareAccess.OpenCount))) ||
        BlorgPathCacheTicketCurrent(&Fcb->MetaTicket))
    {
        return TRUE;
    }

    DIRECTORY_ENTRY_METADATA cached;

    if (PathCacheExists != BlorgPathCacheLookup(&Fcb->FullPath, &cached, NULL))
    {
        return FALSE;
    }

    return !cached.IsDirectory &&
           (C_CAST(LONGLONG, cached.Size) == Fcb->Header.FileSize.QuadPart) &&
           (cached.LastModifiedTime == Fcb->LastModifiedTime);
}

//
//  Applies current metadata, read under Ticket, to a resident FCB on the
//  cold path, under the VCB resource exclusive and before CreateOpenNode.
//  For an FCB this open just inserted that is the first stamp it gets. When the size and write time match, which is the
//  usual case, only the stamp moves: the FCB is known current as of Ticket.
//  Otherwise what Cc and Mm hold of the old contents is dropped and the FCB
//  takes the new size and times. Dropping them needs no handle open, no
//  user-mapped view left (a view outlives its handle) and no image section
//  (a running executable). When any of those holds the old pages the FCB
//  keeps the old copy, which is still internally consistent, and is stamped
//  anyway: every open would otherwise take the VCB resource exclusive to
//  fail the same purge, so the next attempt waits for the stamp to lapse, a
//  lifetime or the next invalidation on.
//
//  The sizes change under the paging resource as well, which is what Mm
//  reads them under. A shared cache map can outlive the purge until Cc's
//  lazy teardown reaches it, so it is told the new sizes through the file
//  object being opened, which is about to point at this FCB anyway.
//
static VOID CreateFcbRefresh(PFCB Fcb, const DIRECTORY_ENTRY_METADATA* Meta, const PATH_CACHE_TICKET* Ticket, PFILE_OBJECT FileObject)
{
    PSECTION_OBJECT_POINTERS sections = &Fcb->NonPaged->SectionObjectPointers;

    ExAcquireResourceExclusiveLite(Fcb->Header.Resource, TRUE);

    if ((C_CAST(LONGLONG, Meta->Size) == Fcb->Header.FileSize.QuadPart) &&
        (Meta->LastModifiedTime == Fcb->LastModifiedTime))
    {
        Fcb->MetaTicket = *Ticket;
        ExReleaseResourceLite(Fcb->Header.Resource);
        return;
    }

    if ((0 != Fcb->ShareAccess.OpenCount) ||
        !MmFlushImageSection(sections, MmFlushForWrite) ||
        !CcPurgeCacheSection(sections, NULL, 0, UNINITIALIZE_CACHE_MAPS))
    {
        BLORGFS_STAT_INC(FcbRefreshesDeferred);
        Fcb->MetaTicket = *Ticket;
        ExReleaseResourceLite(Fcb->Header.Resource);
        return;
    }

    ExAcquireResourceExclusiveLite(Fcb->Header.PagingIoResource, TRUE);
    Fcb->Header.FileSize.QuadPart = Fcb->Header.AllocationSize.QuadPart = C_CAST(LONGLONG, Meta->Size);
    Fcb->CreationTime = Meta->CreationTime;
    Fcb->LastAccessedTime = Meta->LastAccessedTime;
    Fcb->LastModifiedTime = Meta->LastModifiedTime;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);

    Fcb->MetaTicket = *Ticket;

    FileObject->SectionObjectPointer = sections;

    if (CcIsFileCached(FileObject))
    {
        CcSetFileSizes(FileObject, C_CAST(PCC_FILE_SIZES, &Fcb->Header.AllocationSize));
    }

    BLORGFS_STAT_INC(FcbRefreshes);
    ExReleaseResourceLite(Fcb->Header.Resource);
}

typedef struct _CREATE_NET_CONTEXT
{
    PIRP              Irp;
    UNICODE_STRING    Path;   // owned copy, NonPagedPoolNx
    PATH_CACHE_TICKET Ticket; // taken immediately before the lookup is issued
} CREATE_NET_CONTEXT, * PCREATE_NET_CONTEXT;

//
//  Async completion for the BlorgHttpGetFileInformation lookup issued from
//  CreateIssueLookup. Memoizes the result in the path cache (only a
//  definitive not-found, never a transient failure, and neither if an
//  invalidation overtook the request -- see PATH_CACHE_TICKET), stashes the
//  metadata on the IRP, and re-queues it with NET_DONE set so
//  BlorgVolumeCreate resumes from the top with the result already in hand.
//  If the re-queue fails (FSP threads tearing down), the stash is freed and
//  the create is failed with the re-queue status rather than leaking the
//  stash.
//
static VOID CreateComplete(NTSTATUS Status, const DIRECTORY_ENTRY_METADATA* FileInfo, PVOID CallerContext)
{
    PCREATE_NET_CONTEXT netCtx = CallerContext;
    PIRP irp = netCtx->Irp;

    if (!NT_SUCCESS(Status))
    {
        BLORGFS_LOG("Create net result FAILED %08x\n", Status);

        if (STATUS_OBJECT_NAME_NOT_FOUND == Status)
        {
            BlorgPathCacheInsertNotFound(&netCtx->Path, &netCtx->Ticket);
        }

        ExFreePool(netCtx->Path.Buffer);
        ExFreePool(netCtx);
        BlorgCountCreate(Status);
        BlorgCompleteRequest(irp, Status, IO_DISK_INCREMENT);
        return;
    }

    BLORGFS_LOG("Create net result OK (dir=%u size=%llu)\n", FileInfo->IsDirectory, FileInfo->Size);

    BlorgPathCacheInsertExists(&netCtx->Path, FileInfo, &netCtx->Ticket);

    PCREATE_NET_RESULT stash = ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(CREATE_NET_RESULT), 'CRET');

    if (!stash)
    {
        ExFreePool(netCtx->Path.Buffer);
        ExFreePool(netCtx);
        BlorgCountCreate(STATUS_INSUFFICIENT_RESOURCES);
        BlorgCompleteRequest(irp, STATUS_INSUFFICIENT_RESOURCES, IO_DISK_INCREMENT);
        return;
    }

    stash->Meta = *FileInfo;
    stash->Ticket = netCtx->Ticket;
    irp->Tail.Overlay.DriverContext[1] = stash;

    BlorgSetIrpContextFlag(irp, IRP_CONTEXT_FLAG_NET_DONE);

    NTSTATUS requeue = BlorgFsdRequeueRequest(irp);

    ExFreePool(netCtx->Path.Buffer);
    ExFreePool(netCtx);

    if (STATUS_PENDING != requeue)
    {
        ExFreePool(stash);
        irp->Tail.Overlay.DriverContext[1] = NULL;
        BlorgCountCreate(requeue);
        BlorgCompleteRequest(irp, requeue, IO_DISK_INCREMENT);
    }
}

//
//  Looks up a single entry by name within a cached parent-directory
//  listing, through its name index (BlorgFindDirectoryEntry), and fills
//  Out with its metadata on a match.
//
static BOOLEAN CreateFindEntryByName(PDIRECTORY_INFO Listing, const UNICODE_STRING* Name, PDIRECTORY_ENTRY_METADATA Out)
{
    SIZE_T entry;

    if (!BlorgFindDirectoryEntry(Listing, Name, &entry))
    {
        return FALSE;
    }

    if (entry < Listing->FileCount)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(Listing, entry);

        Out->Size = file->Size;
        Out->CreationTime = file->CreationTime;
        Out->LastAccessedTime = file->LastAccessedTime;
        Out->LastModifiedTime = file->LastModifiedTime;
        Out->IsDirectory = FALSE;
        return TRUE;
    }

    PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(Listing, entry - Listing->FileCount);

    Out->Size = 0;
    Out->CreationTime = sub->CreationTime;
    Out->LastAccessedTime = sub->LastAccessedTime;
    Out->LastModifiedTime = sub->LastModifiedTime;
    Out->IsDirectory = TRUE;
    return TRUE;
}

//
//  Takes what CreateComplete left on the IRP, if this pass follows a network
//  lookup. NET_DONE and its stash are consumed together as a single shot:
//  the same IRP can be re-driven a third time by an oplock break
//  (BlorgOplockComplete re-queues it), and a still-set NET_DONE with the
//  stash already freed would dereference the NULLed DriverContext[1]. A
//  re-drive after consumption re-resolves normally -- node table, then the
//  path cache this pass already seeded. Ticket stays zero, which is never
//  current, for an answer the server marked no-store.
//
static BOOLEAN CreateTakeNetResult(PIRP Irp, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket)
{
    if (!BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_NET_DONE))
    {
        return FALSE;
    }

    BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_NET_DONE);

    PCREATE_NET_RESULT stash = Irp->Tail.Overlay.DriverContext[1];

    if (!stash)
    {
        return FALSE;
    }

    *Meta = stash->Meta;

    if (!stash->Meta.NoStore)
    {
        *Ticket = stash->Ticket;
    }

    Irp->Tail.Overlay.DriverContext[1] = NULL;
    ExFreePool(stash);

    return TRUE;
}

//
//  Builds the full path of a relative open (OBJECT_ATTRIBUTES.RootDirectory
//  at the Nt layer) in a pool buffer the caller frees. The parent half is
//  the related DCB's FullPath, not the related file object's FileName: that
//  is whatever its own opener passed, which for a relative open is only the
//  leaf. The length is computed in a SIZE_T because the two USHORT lengths
//  plus a separator can exceed what a UNICODE_STRING can describe; a path
//  that long is refused rather than truncated.
//
static NTSTATUS CreateJoinRelatedPath(const FILE_OBJECT* FileObject, PUNICODE_STRING Path)
{
    const UNICODE_STRING* name = &FileObject->FileName;
    const COMMON_CONTEXT* related = FileObject->RelatedFileObject->FsContext;

    if ((0 < name->Length) && (L'\\' == name->Buffer[0]))
    {
        return STATUS_OBJECT_NAME_INVALID;
    }

    if ((BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(related)) &&
        (BLORGFS_ROOT_DCB_SIGNATURE != GET_NODE_TYPE(related)))
    {
        return STATUS_INVALID_PARAMETER;
    }

    const SIZE_T capacity = C_CAST(SIZE_T, related->FullPath.Length) + sizeof(WCHAR) + name->Length;

    if (MAXUSHORT < capacity)
    {
        return STATUS_OBJECT_NAME_INVALID;
    }

    Path->Buffer = ExAllocatePoolUninitialized(PagedPool, capacity, 'CRET');

    if (!Path->Buffer)
    {
        return STATUS_NO_MEMORY;
    }

    Path->MaximumLength = C_CAST(USHORT, capacity);
    Path->Length = related->FullPath.Length;
    RtlCopyMemory(Path->Buffer, related->FullPath.Buffer, related->FullPath.Length);
    BlorgAppendPathComponent(Path, name->Buffer, name->Length / sizeof(WCHAR));

    return STATUS_SUCCESS;
}

//
//  Answers what Path is from what the driver already holds: the path cache,
//  which absorbs the shell's repeated probe storm, then the parent's cached
//  listing, taken by path and so also for a parent nobody has open -- fresh
//  only, since a name missing from it is answered as not-found outright.
//  Meta and Ticket are filled when the answer is that it exists. What the
//  listing answers is inserted into the path cache with the ticket of the
//  listing's own fetch, so it does not re-cache what an invalidation in
//  between removed (PATH_CACHE_TICKET).
//
//  CreateHits is raised when either says the path exists, which is what
//  FAT_STATISTICS means by the name: a create answered from what the driver
//  already had, with no request to the backend.
//
static PATH_CACHE_RESULT CreateResolveCached(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket)
{
    const PATH_CACHE_RESULT cached = BlorgPathCacheLookup(Path, Meta, Ticket);

    if (PathCacheMiss != cached)
    {
        BLORGFS_LOG("Create path-cache HIT (exists=%u): %wZ\n", PathCacheExists == cached, Path);
        BlorgPathCacheCountLookup(cached);

        if (PathCacheExists == cached)
        {
            BLORGFS_STAT_INC(CreateHits);
        }

        return cached;
    }

    UNICODE_STRING parentPath, leaf;

    if (!BlorgSplitPath(Path, &parentPath, &leaf))
    {
        return PathCacheMiss;
    }

    PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&parentPath, FALSE, NULL, NULL, Ticket);

    if (!listing)
    {
        return PathCacheMiss;
    }

    const BOOLEAN found = CreateFindEntryByName(listing, &leaf, Meta);

    BlorgReleaseDirectoryInfo(listing);
    BlorgPathCacheCountLookup(PathCacheMiss);
    BLORGFS_LOG("Create listing HIT (exists=%u): %wZ\n", found, Path);

    if (!found)
    {
        BlorgPathCacheInsertNotFound(Path, Ticket);
        return PathCacheNotFound;
    }

    BLORGFS_STAT_INC(CreateHits);
    BlorgPathCacheInsertExists(Path, Meta, Ticket);

    return PathCacheExists;
}

//
//  Asks the server what Path is. The async completion needs its own copy of
//  the path, to seed the path cache, since the caller's is gone before it
//  runs. STATUS_PENDING means CreateComplete owns the IRP and the context
//  and frees the latter; any other result means the completion never ran, so
//  the context is freed here and the IRP is completed with the result.
//
static NTSTATUS CreateIssueLookup(PIRP Irp, const UNICODE_STRING* Path)
{
    PCREATE_NET_CONTEXT netCtx = ExAllocatePoolZero(NonPagedPoolNx, sizeof(CREATE_NET_CONTEXT), 'CRET');

    if (!netCtx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    netCtx->Path.Buffer = ExAllocatePoolUninitialized(NonPagedPoolNx, Path->Length, 'CRET');

    if (!netCtx->Path.Buffer)
    {
        ExFreePool(netCtx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(netCtx->Path.Buffer, Path->Buffer, Path->Length);
    netCtx->Path.Length = Path->Length;
    netCtx->Path.MaximumLength = Path->Length;
    netCtx->Irp = Irp;
    BlorgPathCacheTakeTicket(&netCtx->Ticket);

    NTSTATUS result = BlorgHttpGetFileInformation(Path, CreateComplete, netCtx);

    if (STATUS_PENDING != result)
    {
        ExFreePool(netCtx->Path.Buffer);
        ExFreePool(netCtx);
    }

    return result;
}

//
//  The cold path: opens Path, known to exist as Meta says, under the VCB
//  resource exclusive. The tree is searched again there, since another
//  thread may have inserted the node after the warm miss. The type is
//  checked before that, so a mismatch costs no node; CreateOpenNode checks
//  again, against a node that may be of the other type than Meta if the
//  server replaced one with the other. Such a node is not refreshed from
//  metadata that does not describe it. A directory takes its times here
//  rather than when it is inserted, because one inserted as an ancestor of
//  something else is only known by name until it is opened itself.
//
//  Only a fully successful open publishes the node into the table --
//  STATUS_SUCCESS exactly, not NT_SUCCESS, which would also pass an
//  oplock-pended STATUS_PENDING: a pended open has taken no reference, so
//  its node is left for the re-driven create to re-resolve. A pre-existing
//  node left idle is deferred to the reap worker, which re-checks both
//  counts under the bucket lock, rather than stranded parked forever should
//  the break fail and the create never be re-driven. That is safe even
//  though the re-drive may revive it first: the parked IRP holds no node
//  pointer, so a worker that wins re-creates nothing stale. A node inserted
//  by this pass is freed here with any now-empty intermediate DCBs: it is
//  unpublished, unreachable by the lock-free path, so no pin can exist and
//  the free is safe under the exclusive hold.
//
static NTSTATUS CreateOpenResolved(PIRP Irp, PIO_STACK_LOCATION IrpSp, const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, const PATH_CACHE_TICKET* Ticket, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if (Meta->IsDirectory && FlagOn(IrpSp->Parameters.Create.Options, FILE_NON_DIRECTORY_FILE))
    {
        return STATUS_FILE_IS_A_DIRECTORY;
    }

    if (!Meta->IsDirectory && FlagOn(IrpSp->Parameters.Create.Options, FILE_DIRECTORY_FILE))
    {
        return STATUS_NOT_A_DIRECTORY;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);
    NTSTATUS result;

    ExAcquireResourceExclusiveLite(devExt->Vcb->Header.Resource, TRUE);

    PCOMMON_CONTEXT node = BlorgSearchByPath(devExt->RootDcb, Path);
    const BOOLEAN inserted = !node;

    if (inserted)
    {
        result = BlorgInsertByPath(devExt->RootDcb, Path, Meta, VolumeDeviceObject, &node);

        if (!NT_SUCCESS(result))
        {
            ExReleaseResourceLite(devExt->Vcb->Header.Resource);
            return result;
        }
    }

    if (Meta->IsDirectory && (BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)))
    {
        node->CreationTime = Meta->CreationTime;
        node->LastAccessedTime = Meta->LastAccessedTime;
        node->LastModifiedTime = Meta->LastModifiedTime;
    }
    else if (!Meta->IsDirectory && (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(node)))
    {
        CreateFcbRefresh(C_CAST(PFCB, node), Meta, Ticket, IrpSp->FileObject);
    }

    result = CreateOpenNode(Irp, IrpSp, node, VolumeDeviceObject);

    if (STATUS_SUCCESS == result)
    {
        BlorgNodeTablePublish(node);
    }
    else if (inserted)
    {
        PDCB parentDcb = node->ParentDcb;

        BlorgFreeFileContext(node, VolumeDeviceObject);
        BlorgReapEmptyAncestorDcbs(parentDcb, VolumeDeviceObject);
    }
    else
    {
        BlorgNodeDeferReapIfIdle(node);
    }

    ExReleaseResourceLite(devExt->Vcb->Header.Resource);

    return result;
}

//
//  Opens the node at Path, its full path without a trailing separator.
//  Resolved is whether Meta and Ticket already hold the server's answer.
//
//  The warm path is one bucket probe under a shared push lock, with no VCB
//  resource (see the protocol note in Structs.c), and holds only the node's
//  pin, taken by BlorgNodeTableLookupPin; the unpin defers the node to the
//  reap worker when a failed or filtered open leaves it with no handles. A
//  resident FCB answers there only while CreateFcbIsCurrent holds; otherwise
//  its open resolves like a miss, and CreateFcbRefresh brings it up to date.
//
//  Past that the path is resolved from the caches, then by asking the
//  server, which only happens in the FSP: the lookup can complete the IRP
//  before it returns, so it is issued once the IRP is pending. CreateComplete
//  re-queues the create with the answer, which this then finds Resolved.
//
static NTSTATUS CreateOpenPath(PIRP Irp, PIO_STACK_LOCATION IrpSp, const UNICODE_STRING* Path, BOOLEAN Resolved, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if ((sizeof(WCHAR) == Path->Length) && (L'\\' == Path->Buffer[0]))
    {
        return CreateOpenNode(Irp, IrpSp, C_CAST(PCOMMON_CONTEXT, BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->RootDcb), VolumeDeviceObject);
    }

    PCOMMON_CONTEXT node = BlorgNodeTableLookupPin(Path);

    if (node)
    {
        const BOOLEAN current = (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(node)) || CreateFcbIsCurrent(C_CAST(PFCB, node));
        const NTSTATUS result = current ? CreateOpenNode(Irp, IrpSp, node, VolumeDeviceObject) : STATUS_SUCCESS;

        BlorgNodeUnpin(node);

        if (current)
        {
            return result;
        }
    }

    const PATH_CACHE_RESULT cached = Resolved ? PathCacheExists : CreateResolveCached(Path, Meta, Ticket);

    if (PathCacheNotFound == cached)
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    if (PathCacheExists == cached)
    {
        return CreateOpenResolved(Irp, IrpSp, Path, Meta, Ticket, VolumeDeviceObject);
    }

    if (!BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_IN_FSP))
    {
        BLORGFS_PRINT("CreateOpenPath: Enqueue to Fsp\n");
        return BlorgFsdPostRequest(Irp, IrpSp);
    }

    BlorgPathCacheCountLookup(PathCacheMiss);
    BLORGFS_LOG("Create cache MISS -> network: %wZ\n", Path);

    return CreateIssueLookup(Irp, Path);
}

//
//  IRP_MJ_CREATE on the volume. Designed to re-run top-to-bottom on each FSP
//  pass: the answer to a network lookup is taken off the IRP before anything
//  can return, so no early return leaks it, and everything else is decided
//  again. An empty name with no related file object is the volume itself.
//
//  The path is the file object's own name, or for a relative open the joined
//  one, whose buffer is this function's. The IRP and its file object may be
//  gone once CreateOpenPath has pended, so which it was is decided first.
//
NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    DIRECTORY_ENTRY_METADATA meta = { 0 };
    PATH_CACHE_TICKET ticket = { 0 };
    const BOOLEAN resolved = CreateTakeNetResult(Irp, &meta, &ticket);
    const ULONG disposition = IrpSp->Parameters.Create.Options >> 24;

    if ((FILE_OPEN != disposition) && (FILE_OPEN_IF != disposition))
    {
        return STATUS_ACCESS_DENIED;
    }

    const BOOLEAN relative = (NULL != IrpSp->FileObject->RelatedFileObject);
    UNICODE_STRING path = IrpSp->FileObject->FileName;

    if (relative)
    {
        NTSTATUS result = CreateJoinRelatedPath(IrpSp->FileObject, &path);

        if (!NT_SUCCESS(result))
        {
            return result;
        }
    }
    else if (0 == path.Length)
    {
        return CreateOpenVcb(Irp, IrpSp, BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb);
    }

    if (((sizeof(WCHAR) * 2) <= path.Length) &&
        (L'\\' == path.Buffer[(path.Length / sizeof(WCHAR)) - 1]))
    {
        path.Length -= sizeof(WCHAR);
    }

    BLORGFS_PRINT(" ->NormalisedFileName             = %wZ\n", &path);

    NTSTATUS result = CreateOpenPath(Irp, IrpSp, &path, resolved, &meta, &ticket, VolumeDeviceObject);

    if (relative)
    {
        ExFreePool(path.Buffer);
    }

    return result;
}

//
//  Counts a volume create in SuccessfulCreates or FailedCreates by the
//  status it is completed with. Called wherever a volume create is
//  completed rather than at each return inside BlorgVolumeCreate, since
//  only the completion knows the final status: BlorgCreate for one finished
//  in the FSD pass, the FSP worker for one finished there or cancelled in
//  the queue, and CreateComplete for one it fails itself. A create that
//  pends is counted once, by whichever completion finishes it.
//
VOID BlorgCountCreate(NTSTATUS Status)
{
    if (NT_SUCCESS(Status))
    {
        BLORGFS_STAT_INC(SuccessfulCreates);
    }
    else
    {
        BLORGFS_STAT_INC(FailedCreates);
    }
}

//
//  IRP_MJ_CREATE dispatch entry: sets up the IRP context/top-level state,
//  dispatches by device type, and completes the IRP unless the volume
//  path returned STATUS_PENDING (async network lookup or FSP requeue in
//  flight). The disk and file system devices have nothing to open and just
//  report success.
//
//  The default case is unreachable through the I/O manager today -- only
//  this driver's three device objects carry its major table -- but the
//  cases above complete inside themselves, so a fourth kind would strand
//  the IRP rather than fail it. Hence the unconditional completion.
//
NTSTATUS BlorgCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    BOOLEAN topLevel = BlorgIsIrpTopLevel(Irp);

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            BlorgSetupIrpContext(Irp, TRUE);
            result = BlorgVolumeCreate(Irp, irpSp, DeviceObject);
            if (STATUS_PENDING != result)
            {
                BlorgCountCreate(result);
                BlorgCompleteRequest(Irp, result, IO_DISK_INCREMENT);
            }
            break;
        }
        case BlorgDeviceDisk:
        case BlorgDeviceFileSystem:
        {
            result = STATUS_SUCCESS;
            Irp->IoStatus.Information = FILE_OPENED;
            BlorgCompleteRequest(Irp, result, IO_DISK_INCREMENT);
            break;
        }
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