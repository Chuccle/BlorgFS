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

static inline BOOLEAN CreateCheckFileAccess(const ACCESS_MASK* DesiredAccess)
{
    if (FlagOn(*DesiredAccess, ~BLORGFS_READ_ONLY_ACCESS))
    {
        return FALSE;
    }

    return TRUE;
}

static inline BOOLEAN CreateCheckDirectoryAccess(const ACCESS_MASK* DesiredAccess)
{
    if (FlagOn(*DesiredAccess, ~(BLORGFS_READ_ONLY_ACCESS | BLORGFS_DIRECTORY_CHILD_ACCESS)))
    {
        return FALSE;
    }

    return TRUE;
}

static inline NTSTATUS CreateApplyShareAccess(PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PSHARE_ACCESS Sa, BOOLEAN FirstOpen)
{
    if (FirstOpen)
    {
        IoSetShareAccess(*DesiredAccess, ShareAccess, FileObject, Sa);
        return STATUS_SUCCESS;
    }

    return IoCheckShareAccess(*DesiredAccess, ShareAccess, FileObject, Sa, TRUE);
}

static inline NTSTATUS CreateBreakHandleOplockOnSharingViolation(POPLOCK Oplock, PIRP Irp, NTSTATUS ShareStatus)
{
    if ((STATUS_SHARING_VIOLATION != ShareStatus) ||
        FlagOn(IoGetCurrentIrpStackLocation(Irp)->Parameters.Create.Options, FILE_COMPLETE_IF_OPLOCKED))
    {
        return ShareStatus;
    }

    NTSTATUS breakStatus = FsRtlOplockBreakH(Oplock, Irp, 0, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    return (STATUS_SUCCESS == breakStatus) ? ShareStatus : breakStatus;
}

static inline NTSTATUS CreateOpenExistingFcb(PIRP Irp, PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PFCB Fcb, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if (!CreateCheckFileAccess(DesiredAccess))
    {
        return STATUS_ACCESS_DENIED;
    }

    ASSERT((0 < Fcb->PinCount) ||
           ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(Fcb->VolumeDeviceObject)->Vcb->Header.Resource));

    ExAcquireResourceExclusiveLite(Fcb->Header.Resource, TRUE);

    NTSTATUS oplockStatus = FsRtlCheckOplock(&Fcb->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    if (STATUS_SUCCESS != oplockStatus)
    {
        ExReleaseResourceLite(Fcb->Header.Resource);
        return oplockStatus;
    }

    PCCB pCcb;

    NTSTATUS result = BlorgCreateCCB(&pCcb, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(Fcb->Header.Resource);
        return result;
    }

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Fcb->RefCount));

    Fcb->ReadIdleLastEndQpc = 0;

    result = CreateApplyShareAccess(FileObject, DesiredAccess, ShareAccess, &Fcb->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Fcb->RefCount);
        result = CreateBreakHandleOplockOnSharingViolation(&Fcb->Header.Oplock, Irp, result);
        ExReleaseResourceLite(Fcb->Header.Resource);
        BlorgFreeFileContext(pCcb, VolumeDeviceObject);
        return result;
    }

    Fcb->UncleanCount++;

    ExReleaseResourceLite(Fcb->Header.Resource);

#pragma warning(suppress: 28175)
    FileObject->Vpb = global.DiskDeviceObject->Vpb;
    FileObject->FsContext = Fcb;
    FileObject->FsContext2 = pCcb;
    FileObject->SectionObjectPointer = &Fcb->NonPaged->SectionObjectPointers;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

static BOOLEAN CreateFcbIsCurrent(PFCB Fcb)
{
    if ((0 != ReadNoFence(C_CAST(LONG*, &Fcb->ShareAccess.OpenCount))) ||
        BlorgPathCacheTicketCurrent(&Fcb->MetaTicket))
    {
        return TRUE;
    }

    DIRECTORY_ENTRY_METADATA cached;

    if (PathCacheExists != BlorgPathCachePeek(&Fcb->FullPath, &cached))
    {
        return FALSE;
    }

    return !cached.IsDirectory &&
           (C_CAST(LONGLONG, cached.Size) == Fcb->Header.FileSize.QuadPart) &&
           (cached.LastModifiedTime == Fcb->LastModifiedTime);
}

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

static inline NTSTATUS CreateOpenExistingDcb(PIRP Irp, PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PDCB Dcb, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if (!CreateCheckDirectoryAccess(DesiredAccess))
    {
        return STATUS_ACCESS_DENIED;
    }

    ASSERT((0 < Dcb->PinCount) ||
           ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb->Header.Resource));

    ExAcquireResourceExclusiveLite(Dcb->Header.Resource, TRUE);

    NTSTATUS oplockStatus = FsRtlCheckOplock(&Dcb->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    if (STATUS_SUCCESS != oplockStatus)
    {
        ExReleaseResourceLite(Dcb->Header.Resource);
        return oplockStatus;
    }

    PCCB pCcb;

    NTSTATUS result = BlorgCreateCCB(&pCcb, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(Dcb->Header.Resource);
        return result;
    }

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Dcb->RefCount));

    result = CreateApplyShareAccess(FileObject, DesiredAccess, ShareAccess, &Dcb->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Dcb->RefCount);
        result = CreateBreakHandleOplockOnSharingViolation(&Dcb->Header.Oplock, Irp, result);
        ExReleaseResourceLite(Dcb->Header.Resource);
        BlorgFreeFileContext(pCcb, VolumeDeviceObject);
        return result;
    }

    ExReleaseResourceLite(Dcb->Header.Resource);

#pragma warning(suppress: 28175)
    FileObject->Vpb = global.DiskDeviceObject->Vpb;
    FileObject->FsContext = Dcb;
    FileObject->FsContext2 = pCcb;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

static inline NTSTATUS CreateOpenVcb(PIRP Irp, PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PVCB Vcb)
{
    if (!CreateCheckFileAccess(DesiredAccess))
    {
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceExclusiveLite(Vcb->Header.Resource, TRUE);

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Vcb->RefCount));

    NTSTATUS result = CreateApplyShareAccess(FileObject, DesiredAccess, ShareAccess, &Vcb->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Vcb->RefCount);
        ExReleaseResourceLite(Vcb->Header.Resource);
        return result;
    }

    ExReleaseResourceLite(Vcb->Header.Resource);

#pragma warning(suppress: 28175)
    FileObject->Vpb = global.DiskDeviceObject->Vpb;
    FileObject->FsContext = Vcb;
    FileObject->FsContext2 = NULL;
    FileObject->SectionObjectPointer = &Vcb->NonPaged->SectionObjectPointers;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
}

static inline NTSTATUS CreateOpenRootDcb(PIRP Irp, PFILE_OBJECT FileObject, const ACCESS_MASK* DesiredAccess, USHORT ShareAccess, PDCB Dcb, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if (!CreateCheckDirectoryAccess(DesiredAccess))
    {
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceExclusiveLite(Dcb->Header.Resource, TRUE);

    NTSTATUS oplockStatus = FsRtlCheckOplock(&Dcb->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    if (STATUS_SUCCESS != oplockStatus)
    {
        ExReleaseResourceLite(Dcb->Header.Resource);
        return oplockStatus;
    }

    PCCB pCcb;

    NTSTATUS result = BlorgCreateCCB(&pCcb, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(Dcb->Header.Resource);
        return result;
    }

    const BOOLEAN firstOpen = (1 == InterlockedIncrement64(&Dcb->RefCount));

    result = CreateApplyShareAccess(FileObject, DesiredAccess, ShareAccess, &Dcb->ShareAccess, firstOpen);

    if (!NT_SUCCESS(result))
    {
        InterlockedDecrement64(&Dcb->RefCount);
        result = CreateBreakHandleOplockOnSharingViolation(&Dcb->Header.Oplock, Irp, result);
        ExReleaseResourceLite(Dcb->Header.Resource);
        BlorgFreeFileContext(pCcb, VolumeDeviceObject);
        return result;
    }

    ExReleaseResourceLite(Dcb->Header.Resource);

#pragma warning(suppress: 28175)
    FileObject->Vpb = global.DiskDeviceObject->Vpb;
    FileObject->FsContext = Dcb;
    FileObject->FsContext2 = pCcb;
    Irp->IoStatus.Information = FILE_OPENED;

    return STATUS_SUCCESS;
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

static BOOLEAN CreateSplitPathLeaf(const UNICODE_STRING* Path, PUNICODE_STRING ParentPath, PUNICODE_STRING Leaf)
{
    if (!Path->Buffer || Path->Length < sizeof(WCHAR))
    {
        return FALSE;
    }

    LONG chars = C_CAST(LONG, Path->Length / sizeof(WCHAR));
    LONG sep = -1;

    for (LONG i = chars - 1; i >= 0; i--)
    {
        if (L'\\' == Path->Buffer[i])
        {
            sep = i;
            break;
        }
    }

    if (sep < 0)
    {
        Leaf->Buffer = Path->Buffer;
        Leaf->Length = Path->Length;
        Leaf->MaximumLength = Path->Length;
        ParentPath->Buffer = Path->Buffer;
        ParentPath->Length = 0;
        ParentPath->MaximumLength = 0;
        return TRUE;
    }

    Leaf->Buffer = Path->Buffer + sep + 1;
    Leaf->Length = C_CAST(USHORT, (chars - (sep + 1)) * sizeof(WCHAR));
    Leaf->MaximumLength = Leaf->Length;

    ParentPath->Buffer = Path->Buffer;
    ParentPath->Length = C_CAST(USHORT, sep * sizeof(WCHAR));
    ParentPath->MaximumLength = ParentPath->Length;

    return 0 != Leaf->Length;
}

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

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    struct OwnedString
    {
        BOOLEAN IsAllocated;
        UNICODE_STRING String;
    };

    PFILE_OBJECT fileObject = IrpSp->FileObject;
    PFILE_OBJECT relatedFileObject = fileObject->RelatedFileObject;

    struct OwnedString filePath = { 0 };
    PDCB parentDcb = BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->RootDcb;
    ULONG options = IrpSp->Parameters.Create.Options;
    USHORT shareAccess = IrpSp->Parameters.Create.ShareAccess;
    UCHAR createDisposition = (options >> 24) & 0x000000ff;
    PACCESS_MASK desiredAccess = &IrpSp->Parameters.Create.SecurityContext->DesiredAccess;

    ULONG_PTR irpFlags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    DIRECTORY_ENTRY_METADATA dirEntInfo = { 0 };
    PATH_CACHE_TICKET resolvedTicket = { 0 };
    BOOLEAN haveDirEntInfo = FALSE;

    if (BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_NET_DONE))
    {
        BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_NET_DONE);
        ClearFlag(irpFlags, IRP_CONTEXT_FLAG_NET_DONE);

        PCREATE_NET_RESULT stash = Irp->Tail.Overlay.DriverContext[1];

        if (stash)
        {
            dirEntInfo = stash->Meta;

            if (!dirEntInfo.NoStore)
            {
                resolvedTicket = stash->Ticket;
            }

            ExFreePool(stash);
            Irp->Tail.Overlay.DriverContext[1] = NULL;
            haveDirEntInfo = TRUE;
        }
    }

    if (FILE_OPEN != createDisposition && FILE_OPEN_IF != createDisposition)
    {
        return STATUS_ACCESS_DENIED;
    }

    if (!relatedFileObject)
    {
        if (0 == fileObject->FileName.Length)
        {
            return CreateOpenVcb(Irp, fileObject, desiredAccess, shareAccess, BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb);
        }

        filePath.String = fileObject->FileName;
    }
    else
    {
        if ((0 < fileObject->FileName.Length) &&
            (L'\\' == fileObject->FileName.Buffer[0]))
        {
            return STATUS_OBJECT_NAME_INVALID;
        }

        if ((BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(relatedFileObject->FsContext))
            && (BLORGFS_ROOT_DCB_SIGNATURE != GET_NODE_TYPE(relatedFileObject->FsContext)))
        {
            return STATUS_INVALID_PARAMETER;
        }

        const UNICODE_STRING* parentPath = &C_CAST(PDCB, relatedFileObject->FsContext)->FullPath;

        USHORT parentLength = parentPath->Length;

        BOOLEAN parentEndsWithSeparator = (0 < parentLength) &&
            (L'\\' == parentPath->Buffer[(parentLength / sizeof(WCHAR)) - 1]);

        USHORT separatorLength = parentEndsWithSeparator ? 0 : C_CAST(USHORT, sizeof(WCHAR));

        ULONG joinedLength = parentLength + C_CAST(ULONG, separatorLength) + fileObject->FileName.Length;

        if (MAXUSHORT < joinedLength)
        {
            return STATUS_OBJECT_NAME_INVALID;
        }

        filePath.String.Buffer = ExAllocatePoolUninitialized(PagedPool, joinedLength, 'CRET');

        if (!filePath.String.Buffer)
        {
            return STATUS_NO_MEMORY;
        }

        filePath.IsAllocated = TRUE;

        RtlCopyMemory(filePath.String.Buffer, parentPath->Buffer, parentLength);

        if (separatorLength)
        {
            filePath.String.Buffer[parentLength / sizeof(WCHAR)] = L'\\';
        }

        RtlCopyMemory(
            C_CAST(PUCHAR, filePath.String.Buffer) + parentLength + separatorLength,
            fileObject->FileName.Buffer,
            fileObject->FileName.Length);

        filePath.String.Length = C_CAST(USHORT, joinedLength);
        filePath.String.MaximumLength = C_CAST(USHORT, joinedLength);
    }

    if (((sizeof(WCHAR) * 2) <= filePath.String.Length) &&
        (L'\\' == filePath.String.Buffer[(filePath.String.Length / sizeof(WCHAR)) - 1]))
    {
        filePath.String.Length -= sizeof(WCHAR);
    }

    if (sizeof(WCHAR) == filePath.String.Length && L'\\' == filePath.String.Buffer[0])
    {
        if (BooleanFlagOn(options, FILE_NON_DIRECTORY_FILE))
        {
            if (filePath.IsAllocated)
            {
                ExFreePool(filePath.String.Buffer);
            }

            return STATUS_FILE_IS_A_DIRECTORY;
        }

        if (filePath.IsAllocated)
        {
            ExFreePool(filePath.String.Buffer);
        }

        return CreateOpenRootDcb(Irp, fileObject, desiredAccess, shareAccess, parentDcb, VolumeDeviceObject);
    }

    BLORGFS_PRINT(" ->NormalisedFileName             = %wZ\n", &filePath.String);

    PVCB vcb = BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb;

    PCOMMON_CONTEXT desiredNode = BlorgNodeTableLookupPin(&filePath.String);

    if (desiredNode)
    {
        switch (GET_NODE_TYPE(desiredNode))
        {
            case BLORGFS_DCB_SIGNATURE:
            {
                NTSTATUS result;

                if (BooleanFlagOn(options, FILE_NON_DIRECTORY_FILE))
                {
                    result = STATUS_FILE_IS_A_DIRECTORY;
                }
                else
                {
                    result = CreateOpenExistingDcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PDCB, desiredNode), VolumeDeviceObject);
                }

                BlorgNodeUnpin(desiredNode);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
            case BLORGFS_FCB_SIGNATURE:
            {
                if (!CreateFcbIsCurrent(C_CAST(PFCB, desiredNode)))
                {
                    BlorgNodeUnpin(desiredNode);
                    break;
                }

                NTSTATUS result;

                if (BooleanFlagOn(options, FILE_DIRECTORY_FILE))
                {
                    result = STATUS_NOT_A_DIRECTORY;
                }
                else
                {
                    result = CreateOpenExistingFcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PFCB, desiredNode), VolumeDeviceObject);
                }

                BlorgNodeUnpin(desiredNode);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
        }
    }

    if (!haveDirEntInfo)
    {
        BlorgPathCacheTakeTicket(&resolvedTicket);

        DIRECTORY_ENTRY_METADATA cached;
        PATH_CACHE_RESULT pc = BlorgPathCacheLookupDated(&filePath.String, &cached, &resolvedTicket);

        if (PathCacheMiss != pc)
        {
            BlorgPathCacheCountLookup(pc);
        }

        if (PathCacheExists == pc)
        {
            BLORGFS_STAT_INC(CreateHits);
            BLORGFS_LOG("Create path-cache HIT (exists): %wZ\n", &filePath.String);
            dirEntInfo = cached;
            haveDirEntInfo = TRUE;
        }
        else if (PathCacheNotFound == pc)
        {
            BLORGFS_LOG("Create path-cache HIT (not found): %wZ\n", &filePath.String);

            if (filePath.IsAllocated)
            {
                ExFreePool(filePath.String.Buffer);
            }

            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
    }

    if (!haveDirEntInfo)
    {
        UNICODE_STRING parentPath, leaf;

        if (CreateSplitPathLeaf(&filePath.String, &parentPath, &leaf))
        {
            if (0 == parentPath.Length)
            {
                parentPath = BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->RootDcb->FullPath;
            }

            PATH_CACHE_TICKET ticket;
            BlorgPathCacheTakeTicket(&ticket);

            PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&parentPath, FALSE, NULL, NULL, &ticket);

            if (listing)
            {
                BOOLEAN found = CreateFindEntryByName(listing, &leaf, &dirEntInfo);
                BlorgReleaseDirectoryInfo(listing);
                BlorgPathCacheCountLookup(PathCacheMiss);

                if (found)
                {
                    BLORGFS_STAT_INC(CreateHits);
                    BLORGFS_LOG("Create listing HIT (exists): %wZ\n", &filePath.String);
                    BlorgPathCacheInsertExists(&filePath.String, &dirEntInfo, &ticket);
                    resolvedTicket = ticket;
                    haveDirEntInfo = TRUE;
                }
                else
                {
                    BLORGFS_LOG("Create listing HIT (not found): %wZ\n", &filePath.String);
                    BlorgPathCacheInsertNotFound(&filePath.String, &ticket);

                    if (filePath.IsAllocated)
                    {
                        ExFreePool(filePath.String.Buffer);
                    }

                    return STATUS_OBJECT_NAME_NOT_FOUND;
                }
            }
        }
    }

    if (!haveDirEntInfo)
    {
        if (!BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_IN_FSP))
        {
            BLORGFS_PRINT("BlorgVolumeCreate: Enqueue to Fsp\n");

            if (filePath.IsAllocated)
            {
                ExFreePool(filePath.String.Buffer);
            }

            return BlorgFsdPostRequest(Irp, IrpSp);
        }

        BlorgPathCacheCountLookup(PathCacheMiss);
        BLORGFS_LOG("Create cache MISS -> network: %wZ\n", &filePath.String);

        PCREATE_NET_CONTEXT netCtx = ExAllocatePoolZero(NonPagedPoolNx, sizeof(CREATE_NET_CONTEXT), 'CRET');

        if (!netCtx)
        {
            if (filePath.IsAllocated)
            {
                ExFreePool(filePath.String.Buffer);
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        netCtx->Path.Buffer = ExAllocatePoolUninitialized(NonPagedPoolNx, filePath.String.Length, 'CRET');

        if (!netCtx->Path.Buffer)
        {
            ExFreePool(netCtx);
            if (filePath.IsAllocated)
            {
                ExFreePool(filePath.String.Buffer);
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(netCtx->Path.Buffer, filePath.String.Buffer, filePath.String.Length);
        netCtx->Path.Length = filePath.String.Length;
        netCtx->Path.MaximumLength = filePath.String.Length;
        netCtx->Irp = Irp;
        BlorgPathCacheTakeTicket(&netCtx->Ticket);

        NTSTATUS issueResult = BlorgHttpGetFileInformation(&filePath.String, CreateComplete, netCtx);

        if (filePath.IsAllocated)
        {
            ExFreePool(filePath.String.Buffer);
        }

        if (STATUS_PENDING != issueResult)
        {
            ExFreePool(netCtx->Path.Buffer);
            ExFreePool(netCtx);
        }

        return issueResult;
    }

    NTSTATUS result;

    if (dirEntInfo.IsDirectory && BooleanFlagOn(options, FILE_NON_DIRECTORY_FILE))
    {
        if (filePath.IsAllocated)
        {
            ExFreePool(filePath.String.Buffer);
        }

        return STATUS_FILE_IS_A_DIRECTORY;
    }
    else if (!dirEntInfo.IsDirectory && BooleanFlagOn(options, FILE_DIRECTORY_FILE))
    {
        if (filePath.IsAllocated)
        {
            ExFreePool(filePath.String.Buffer);
        }

        return STATUS_NOT_A_DIRECTORY;
    }

    ExAcquireResourceExclusiveLite(vcb->Header.Resource, TRUE);

    desiredNode = BlorgSearchByPath(parentDcb, &filePath.String);

    if (desiredNode)
    {
        switch (GET_NODE_TYPE(desiredNode))
        {
            case BLORGFS_DCB_SIGNATURE:
            {
                if (BooleanFlagOn(options, FILE_NON_DIRECTORY_FILE))
                {
                    ExReleaseResourceLite(vcb->Header.Resource);

                    if (filePath.IsAllocated)
                    {
                        ExFreePool(filePath.String.Buffer);
                    }

                    return STATUS_FILE_IS_A_DIRECTORY;
                }

                result = CreateOpenExistingDcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PDCB, desiredNode), VolumeDeviceObject);

                if (STATUS_SUCCESS == result)
                {
                    BlorgNodeTablePublish(desiredNode);
                }
                else
                {
                    BlorgNodeDeferReapIfIdle(desiredNode);
                }

                ExReleaseResourceLite(vcb->Header.Resource);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
            case BLORGFS_FCB_SIGNATURE:
            {
                if (BooleanFlagOn(options, FILE_DIRECTORY_FILE))
                {
                    ExReleaseResourceLite(vcb->Header.Resource);

                    if (filePath.IsAllocated)
                    {
                        ExFreePool(filePath.String.Buffer);
                    }

                    return STATUS_NOT_A_DIRECTORY;
                }

                CreateFcbRefresh(C_CAST(PFCB, desiredNode), &dirEntInfo, &resolvedTicket, fileObject);

                result = CreateOpenExistingFcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PFCB, desiredNode), VolumeDeviceObject);

                if (STATUS_SUCCESS == result)
                {
                    BlorgNodeTablePublish(desiredNode);
                }
                else
                {
                    BlorgNodeDeferReapIfIdle(desiredNode);
                }

                ExReleaseResourceLite(vcb->Header.Resource);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
        }
    }

    result = BlorgInsertByPath(parentDcb, &filePath.String, &dirEntInfo, VolumeDeviceObject, &desiredNode);

    if (!NT_SUCCESS(result))
    {
        ExReleaseResourceLite(vcb->Header.Resource);

        if (filePath.IsAllocated)
        {
            ExFreePool(filePath.String.Buffer);
        }

        return result;
    }

    if (desiredNode)
    {
        switch (GET_NODE_TYPE(desiredNode))
        {
            case BLORGFS_DCB_SIGNATURE:
            {
                result = CreateOpenExistingDcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PDCB, desiredNode), VolumeDeviceObject);

                if (STATUS_SUCCESS == result)
                {
                    BlorgNodeTablePublish(desiredNode);
                }
                else
                {
                    PDCB orphanParentDcb = desiredNode->ParentDcb;
                    BlorgFreeFileContext(desiredNode, VolumeDeviceObject);
                    BlorgReapEmptyAncestorDcbs(orphanParentDcb, VolumeDeviceObject);
                }

                ExReleaseResourceLite(vcb->Header.Resource);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
            case BLORGFS_FCB_SIGNATURE:
            {
                C_CAST(PFCB, desiredNode)->MetaTicket = resolvedTicket;

                result = CreateOpenExistingFcb(Irp, fileObject, desiredAccess, shareAccess, C_CAST(PFCB, desiredNode), VolumeDeviceObject);

                if (STATUS_SUCCESS == result)
                {
                    BlorgNodeTablePublish(desiredNode);
                }
                else
                {
                    PDCB orphanParentDcb = desiredNode->ParentDcb;
                    BlorgFreeFileContext(desiredNode, VolumeDeviceObject);
                    BlorgReapEmptyAncestorDcbs(orphanParentDcb, VolumeDeviceObject);
                }

                ExReleaseResourceLite(vcb->Header.Resource);

                if (filePath.IsAllocated)
                {
                    ExFreePool(filePath.String.Buffer);
                }

                return result;
            }
        }
    }

    ExReleaseResourceLite(vcb->Header.Resource);

    if (filePath.IsAllocated)
    {
        ExFreePool(filePath.String.Buffer);
    }

    KdBreakPoint();
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS CreateDisk(PIRP Irp)
{
    Irp->IoStatus.Information = FILE_OPENED;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateFileSystem(PIRP Irp)
{
    Irp->IoStatus.Information = FILE_OPENED;
    return STATUS_SUCCESS;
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
    UNREFERENCED_PARAMETER(DeviceObject);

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
        {
            result = CreateDisk(Irp);
            BlorgCompleteRequest(Irp, result, IO_DISK_INCREMENT);
            break;
        }
        case BlorgDeviceFileSystem:
        {
            result = CreateFileSystem(Irp);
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