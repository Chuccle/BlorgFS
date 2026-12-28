#include "Driver.h"

// MAXIMUM_ALLOWED asks for whatever the security descriptor grants, not for
// write access.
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

#define BLORGFS_DIRECTORY_CHILD_ACCESS (FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_DELETE_CHILD)

// No KdBreakPoint on a refusal: Explorer and Defender probe for write access as
// a matter of course.
static BOOLEAN CreateIsAccessPermitted(ACCESS_MASK DesiredAccess, BOOLEAN IsDirectory)
{
    const ACCESS_MASK permitted = IsDirectory ?
        (BLORGFS_READ_ONLY_ACCESS | BLORGFS_DIRECTORY_CHILD_ACCESS) :
        BLORGFS_READ_ONLY_ACCESS;

    return !FlagOn(DesiredAccess, ~permitted);
}

// Without this a handle oplock keeps the conflicting opener out for good.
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

// Under the resource OplockRequest grants with, so no grant lands between the
// break and the bump.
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

    ExAcquireResourceExclusiveLite(Node->Header.Resource, TRUE);

    const NTSTATUS oplockStatus = FsRtlCheckOplock(&Node->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    if (STATUS_SUCCESS != oplockStatus && STATUS_OPLOCK_BREAK_IN_PROGRESS != oplockStatus)
    {
        ExReleaseResourceLite(Node->Header.Resource);
        return oplockStatus;
    }

    PCCB ccb;

    NTSTATUS result = BlorgCreateCCB(&ccb, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(Node->Header.Resource);
        return result;
    }

    result = IoCheckShareAccess(*desiredAccess, IrpSp->Parameters.Create.ShareAccess, fileObject, &Node->ShareAccess, TRUE);

    if (!NT_SUCCESS(result))
    {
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

    return oplockStatus;
}

static NTSTATUS CreateOpenReferenced(PIRP Irp, PIO_STACK_LOCATION IrpSp, PCOMMON_CONTEXT Node, const DEVICE_OBJECT* VolumeDeviceObject)
{
    const NTSTATUS result = CreateOpenNode(Irp, IrpSp, Node, VolumeDeviceObject);

    if (!NT_SUCCESS(result) || STATUS_PENDING == result)
    {
        BlorgNodeDereference(Node);
    }

    return result;
}

static NTSTATUS CreateOpenVcb(PIRP Irp, PIO_STACK_LOCATION IrpSp, PVCB Vcb)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    const ACCESS_MASK* desiredAccess = &IrpSp->Parameters.Create.SecurityContext->DesiredAccess;

    if (!CreateIsAccessPermitted(*desiredAccess, FALSE))
    {
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceExclusiveLite(Vcb->Header.Resource, TRUE);

    const NTSTATUS result = IoCheckShareAccess(*desiredAccess, IrpSp->Parameters.Create.ShareAccess, fileObject, &Vcb->ShareAccess, TRUE);

    ExReleaseResourceLite(Vcb->Header.Resource);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

#pragma warning(suppress: 28175)
    fileObject->Vpb = global.DiskDeviceObject->Vpb;
    fileObject->FsContext = Vcb;
    fileObject->FsContext2 = NULL;
    fileObject->SectionObjectPointer = &Vcb->NonPaged->SectionObjectPointers;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

// A node outlives its handles, a file's while Cc or Mm reference it and a
// folder's while it has children, so it can hold an old version.
static BOOLEAN CreateNodeIsCurrent(PCOMMON_CONTEXT Node)
{
    const BOOLEAN isFile = (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(Node));

    if (isFile &&
        ((0 != ReadNoFence(C_CAST(LONG*, &Node->ShareAccess.OpenCount))) ||
         BlorgPathCacheTicketCurrent(&C_CAST(PFCB, Node)->MetaTicket)))
    {
        return TRUE;
    }

    DIRECTORY_ENTRY_METADATA cached;

    if (PathCacheExists != BlorgPathCacheLookup(&Node->FullPath, &cached, NULL, NULL))
    {
        return FALSE;
    }

    ExAcquireResourceSharedLite(Node->Header.PagingIoResource, TRUE);

    const BOOLEAN isCurrent =
        (isFile == !cached.IsDirectory) &&
        (!isFile || (C_CAST(LONGLONG, cached.Size) == Node->Header.FileSize.QuadPart)) &&
        (cached.LastModifiedTime == Node->LastModifiedTime);

    ExReleaseResourceLite(Node->Header.PagingIoResource);

    return isCurrent;
}

static VOID CreateFcbSetVersion(PFCB Fcb, const DIRECTORY_ENTRY_METADATA* Meta)
{
    ExAcquireResourceExclusiveLite(Fcb->Header.PagingIoResource, TRUE);
    Fcb->Header.FileSize.QuadPart = Fcb->Header.AllocationSize.QuadPart = C_CAST(LONGLONG, Meta->Size);
    Fcb->CreationTime = Meta->CreationTime;
    Fcb->LastAccessedTime = Meta->LastAccessedTime;
    Fcb->LastModifiedTime = Meta->LastModifiedTime;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);
}

// CcSetFileSizes raises when it cannot grow the section.
static BOOLEAN CreateSetCachedSizes(PFCB Fcb, PFILE_OBJECT FileObject)
{
    FileObject->SectionObjectPointer = &Fcb->NonPaged->SectionObjectPointers;

    __try
    {
        if (CcIsFileCached(FileObject))
        {
            CcSetFileSizes(FileObject, C_CAST(PCC_FILE_SIZES, &Fcb->Header.AllocationSize));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }

    return TRUE;
}

// A view, an image section or a read can outlive its handle. It would page in
// the new version, or zeros past the new end, among the old pages it has, so
// the FCB then keeps its old copy whole.
//
// CcPurgeCacheSection and CcSetFileSizes can page data in, which a read takes
// from the version the FCB names, so the new version goes in before them.
static BOOLEAN CreateFcbTakeVersion(PFCB Fcb, const DIRECTORY_ENTRY_METADATA* Meta, PFILE_OBJECT FileObject)
{
    PSECTION_OBJECT_POINTERS sections = &Fcb->NonPaged->SectionObjectPointers;

    if ((0 != Fcb->ShareAccess.OpenCount) ||
        (0 != ReadAcquire(&Fcb->ClosedReaders)) ||
        !MmFlushImageSection(sections, MmFlushForWrite) ||
        !MmCanFileBeTruncated(sections, NULL))
    {
        return FALSE;
    }

    const DIRECTORY_ENTRY_METADATA old =
    {
        .Size = C_CAST(ULONG64, Fcb->Header.FileSize.QuadPart),
        .CreationTime = Fcb->CreationTime,
        .LastAccessedTime = Fcb->LastAccessedTime,
        .LastModifiedTime = Fcb->LastModifiedTime
    };

    CreateFcbSetVersion(Fcb, Meta);

    if (CcPurgeCacheSection(sections, NULL, 0, 0) && CreateSetCachedSizes(Fcb, FileObject))
    {
        return TRUE;
    }

    CreateFcbSetVersion(Fcb, &old);
    CcPurgeCacheSection(sections, NULL, 0, 0);

    return FALSE;
}

static VOID CreateFcbRefresh(PFCB Fcb, const DIRECTORY_ENTRY_METADATA* Meta, const PATH_CACHE_TICKET* Ticket, PFILE_OBJECT FileObject)
{
    ExAcquireResourceExclusiveLite(Fcb->Header.Resource, TRUE);

    if (Ticket->IssueTime < Fcb->MetaTicket.IssueTime)
    {
        ExReleaseResourceLite(Fcb->Header.Resource);
        return;
    }

    WriteNoFence64(&Fcb->MetaTicket.Sequence, Ticket->Sequence);
    WriteNoFence64(C_CAST(LONG64 volatile*, &Fcb->MetaTicket.IssueTime), C_CAST(LONG64, Ticket->IssueTime));

    if ((C_CAST(LONGLONG, Meta->Size) == Fcb->Header.FileSize.QuadPart) &&
        (Meta->LastModifiedTime == Fcb->LastModifiedTime))
    {
        ExReleaseResourceLite(Fcb->Header.Resource);
        return;
    }

    if (CreateFcbTakeVersion(Fcb, Meta, FileObject))
    {
        BLORGFS_STAT_INC(FcbRefreshes);
    }
    else
    {
        BLORGFS_STAT_INC(FcbRefreshesDeferred);
    }

    ExReleaseResourceLite(Fcb->Header.Resource);
}

typedef struct _CREATE_NET_CONTEXT
{
    PIRP              Irp;
    UNICODE_STRING    Path;
    PATH_CACHE_TICKET Ticket;
} CREATE_NET_CONTEXT, * PCREATE_NET_CONTEXT;

static VOID CreateComplete(NTSTATUS Status, const DIRECTORY_ENTRY_METADATA* FileInfo, PVOID CallerContext)
{
    PCREATE_NET_CONTEXT netCtx = CallerContext;
    PIRP irp = netCtx->Irp;

    if (!NT_SUCCESS(Status))
    {
        BLORGFS_LOG("Create net result FAILED %08x\n", Status);

        if (STATUS_OBJECT_NAME_NOT_FOUND == Status)
        {
            FsRtlEnterFileSystem();
            BlorgPathCacheInsertNotFound(&netCtx->Path, &netCtx->Ticket);
            FsRtlExitFileSystem();
        }
        else if (STATUS_OBJECT_PATH_NOT_FOUND == Status)
        {
            FsRtlEnterFileSystem();
            BlorgPathCacheInsertFolderNotFound(&netCtx->Path, &netCtx->Ticket);
            FsRtlExitFileSystem();
        }

        ExFreePool(netCtx->Path.Buffer);
        ExFreePool(netCtx);
        BlorgCountCreate(Status);
        BlorgCompleteRequest(irp, Status, IO_DISK_INCREMENT);
        return;
    }

    BLORGFS_LOG("Create net result OK (dir=%u size=%llu)\n", FileInfo->IsDirectory, FileInfo->Size);

    FsRtlEnterFileSystem();

    BlorgPathCacheInsertExists(&netCtx->Path, FileInfo, &netCtx->Ticket);

    CREATE_NET_RESULT answer = { .Ticket = netCtx->Ticket, .Meta = *FileInfo, .Path = &netCtx->Path };

    irp->Tail.Overlay.DriverContext[1] = &answer;
    BlorgSetIrpContextFlag(irp, IRP_CONTEXT_FLAG_NET_DONE);
    BlorgFspDispatch(irp);

    FsRtlExitFileSystem();

    ExFreePool(netCtx->Path.Buffer);
    ExFreePool(netCtx);
}

static BOOLEAN CreateFindEntryByName(PDIRECTORY_INFO Listing, PUNICODE_STRING Name, PDIRECTORY_ENTRY_METADATA Out)
{
    SIZE_T entry;

    if (!BlorgFindDirectoryEntry(Listing, Name, &entry))
    {
        return FALSE;
    }

    UNICODE_STRING listed;
    BlorgGetDirectoryEntryName(Listing, entry, &listed);
    RtlCopyMemory(Name->Buffer, listed.Buffer, Name->Length);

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

// Cleared before anything can pend: the answer is on CreateComplete's stack.
static const UNICODE_STRING* CreateTakeNetResult(PIRP Irp, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket)
{
    if (!BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_NET_DONE))
    {
        return NULL;
    }

    const CREATE_NET_RESULT* answer = Irp->Tail.Overlay.DriverContext[1];

    *Meta = answer->Meta;
    *Ticket = answer->Ticket;

    if (answer->Meta.NoStore)
    {
        Ticket->Sequence = PATH_CACHE_SEQUENCE_NEVER;
    }

    BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_NET_DONE);
    Irp->Tail.Overlay.DriverContext[1] = NULL;

    return answer->Path;
}

// Not the related FileName, which is only a leaf if that open was relative
// itself. ReOpenFile opens an empty name relative to the file.
static NTSTATUS CreateJoinRelatedPath(const FILE_OBJECT* FileObject, PUNICODE_STRING Path)
{
    const UNICODE_STRING* name = &FileObject->FileName;
    const COMMON_CONTEXT* related = FileObject->RelatedFileObject->FsContext;

    if ((0 < name->Length) && (L'\\' == name->Buffer[0]))
    {
        return STATUS_OBJECT_NAME_INVALID;
    }

    if ((BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(related)) &&
        (BLORGFS_ROOT_DCB_SIGNATURE != GET_NODE_TYPE(related)) &&
        ((BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(related)) || (0 < name->Length)))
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

    if (0 < name->Length)
    {
        BlorgAppendPathComponent(Path, name->Buffer, name->Length / sizeof(WCHAR));
    }

    return STATUS_SUCCESS;
}

static PATH_CACHE_RESULT CreateResolveCached(PUNICODE_STRING Path, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket)
{
    const PATH_CACHE_RESULT cached = BlorgPathCacheLookup(Path, Meta, Ticket, Path->Buffer);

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

    PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&parentPath, FALSE, NULL, NULL, Ticket, parentPath.Buffer);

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

    NTSTATUS result = BlorgHttpGetFileInformation(&netCtx->Path, CreateComplete, netCtx);

    if (STATUS_PENDING != result)
    {
        ExFreePool(netCtx->Path.Buffer);
        ExFreePool(netCtx);
    }

    return result;
}

// Windows stops answering when it caches a file of 2^54 bytes or more.
#define CREATE_MAX_FILE_SIZE (1ull << 48)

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

    if (!Meta->IsDirectory && Meta->Size > CREATE_MAX_FILE_SIZE)
    {
        return STATUS_FILE_TOO_LARGE;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);
    NTSTATUS result;

    ExAcquireResourceExclusiveLite(devExt->Vcb->Header.Resource, TRUE);

    PCOMMON_CONTEXT node = BlorgSearchByPath(devExt->RootDcb, Path);

    if (node && (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(node)) != !Meta->IsDirectory)
    {
        BlorgDetachNode(node);
        node = NULL;
    }

    if (!node)
    {
        result = BlorgInsertByPath(devExt->RootDcb, Path, Meta, VolumeDeviceObject, &node);

        if (!NT_SUCCESS(result))
        {
            ExReleaseResourceLite(devExt->Vcb->Header.Resource);
            return result;
        }
    }

    if (Meta->IsDirectory)
    {
        ExAcquireResourceExclusiveLite(node->Header.PagingIoResource, TRUE);
        node->CreationTime = Meta->CreationTime;
        node->LastAccessedTime = Meta->LastAccessedTime;
        node->LastModifiedTime = Meta->LastModifiedTime;
        ExReleaseResourceLite(node->Header.PagingIoResource);
    }
    else
    {
        CreateFcbRefresh(C_CAST(PFCB, node), Meta, Ticket, IrpSp->FileObject);
    }

    BlorgNodeTablePublish(node);

    result = CreateOpenReferenced(Irp, IrpSp, node, VolumeDeviceObject);

    ExReleaseResourceLite(devExt->Vcb->Header.Resource);

    return result;
}

static NTSTATUS CreateOpenPath(PIRP Irp, PIO_STACK_LOCATION IrpSp, PUNICODE_STRING Path, BOOLEAN Resolved, PDIRECTORY_ENTRY_METADATA Meta, PPATH_CACHE_TICKET Ticket, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if ((sizeof(WCHAR) == Path->Length) && (L'\\' == Path->Buffer[0]))
    {
        return CreateOpenNode(Irp, IrpSp, C_CAST(PCOMMON_CONTEXT, BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->RootDcb), VolumeDeviceObject);
    }

    PCOMMON_CONTEXT node = BlorgNodeTableLookup(Path);

    if (node)
    {
        if (CreateNodeIsCurrent(node))
        {
            return CreateOpenReferenced(Irp, IrpSp, node, VolumeDeviceObject);
        }

        BlorgNodeDereference(node);
    }

    const PATH_CACHE_RESULT cached = Resolved ? PathCacheExists : CreateResolveCached(Path, Meta, Ticket);

    if (PathCacheNotFound == cached)
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    if (PathCacheFolderNotFound == cached)
    {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (PathCacheExists == cached)
    {
        return CreateOpenResolved(Irp, IrpSp, Path, Meta, Ticket, VolumeDeviceObject);
    }

    BlorgPathCacheCountLookup(PathCacheMiss);
    BLORGFS_LOG("Create cache MISS -> network: %wZ\n", Path);

    IoMarkIrpPending(Irp);

    return CreateIssueLookup(Irp, Path);
}

// A Linux name can hold a colon or a wildcard, so those are left for the server
// to find.
static NTSTATUS CreateParsePath(PUNICODE_STRING Path, PULONG Options)
{
    static const UNICODE_STRING dataStream = RTL_CONSTANT_STRING(L"::$DATA");

    if (dataStream.Length <= Path->Length)
    {
        UNICODE_STRING tail =
        {
            .Length = dataStream.Length,
            .MaximumLength = dataStream.Length,
            .Buffer = Path->Buffer + ((Path->Length - dataStream.Length) / sizeof(WCHAR))
        };

        if (RtlEqualUnicodeString(&tail, &dataStream, TRUE))
        {
            Path->Length -= dataStream.Length;
            SetFlag(*Options, FILE_NON_DIRECTORY_FILE);
        }
    }

    if (((sizeof(WCHAR) * 2) <= Path->Length) &&
        (L'\\' == Path->Buffer[(Path->Length / sizeof(WCHAR)) - 1]))
    {
        Path->Length -= sizeof(WCHAR);
        SetFlag(*Options, FILE_DIRECTORY_FILE);
    }

    const ULONG chars = Path->Length / sizeof(WCHAR);

    if ((0 == chars) || (L'\\' != Path->Buffer[0]))
    {
        return STATUS_OBJECT_NAME_INVALID;
    }

    if (1 == chars)
    {
        return STATUS_SUCCESS;
    }

    for (ULONG start = 1, end = 1; end <= chars; ++end)
    {
        if (end < chars && L'/' == Path->Buffer[end])
        {
            return STATUS_OBJECT_NAME_INVALID;
        }

        if (end < chars && L'\\' != Path->Buffer[end])
        {
            continue;
        }

        const ULONG length = end - start;

        if ((0 == length) ||
            (3 > length && L'.' == Path->Buffer[start] && L'.' == Path->Buffer[end - 1]))
        {
            return STATUS_OBJECT_NAME_INVALID;
        }

        start = end + 1;
    }

    return STATUS_SUCCESS;
}

// The IRP and file object may be gone once CreateOpenPath has pended.
NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    DIRECTORY_ENTRY_METADATA meta = { 0 };
    PATH_CACHE_TICKET ticket = { 0 };
    const UNICODE_STRING* resolved = CreateTakeNetResult(Irp, &meta, &ticket);
    const ULONG disposition = IrpSp->Parameters.Create.Options >> 24;

    if ((FILE_OPEN != disposition) && (FILE_OPEN_IF != disposition))
    {
        return STATUS_ACCESS_DENIED;
    }

    if (FlagOn(IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY) || FlagOn(IrpSp->Parameters.Create.Options, FILE_DELETE_ON_CLOSE))
    {
        return STATUS_MEDIA_WRITE_PROTECTED;
    }

    if (FlagOn(IrpSp->Parameters.Create.Options, FILE_OPEN_BY_FILE_ID))
    {
        return STATUS_NOT_IMPLEMENTED;
    }

    const BOOLEAN relative = (NULL != IrpSp->FileObject->RelatedFileObject);
    UNICODE_STRING path = IrpSp->FileObject->FileName;
    NTSTATUS result;

    if (relative)
    {
        result = CreateJoinRelatedPath(IrpSp->FileObject, &path);

        if (!NT_SUCCESS(result))
        {
            return result;
        }
    }
    else if (0 == path.Length)
    {
        return CreateOpenVcb(Irp, IrpSp, BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb);
    }

    result = CreateParsePath(&path, &IrpSp->Parameters.Create.Options);

    if (NT_SUCCESS(result))
    {
        if (resolved)
        {
            NT_ASSERT(path.Length == resolved->Length);
            RtlCopyMemory(path.Buffer, resolved->Buffer, path.Length);
        }

        BLORGFS_PRINT(" ->NormalisedFileName             = %wZ\n", &path);

        result = CreateOpenPath(Irp, IrpSp, &path, NULL != resolved, &meta, &ticket, VolumeDeviceObject);
    }

    if (relative)
    {
        ExFreePool(path.Buffer);
    }

    return result;
}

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
                result = BlorgCompleteDispatched(Irp, result, IO_DISK_INCREMENT);
            }
            break;
        }
        case BlorgDeviceDisk:
        case BlorgDeviceFileSystem:
        {
            Irp->IoStatus.Information = FILE_OPENED;
            result = BlorgCompleteDispatched(Irp, STATUS_SUCCESS, IO_DISK_INCREMENT);
            break;
        }
        default:
        {
            result = BlorgCompleteDispatched(Irp, result, IO_DISK_INCREMENT);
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