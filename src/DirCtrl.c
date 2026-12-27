#include "Driver.h"

#define DIRCTRL_ALIGN_ENTRY(Size) ((C_CAST(ULONG, (Size)) + 7u) & ~7u)

#define DIRCTRL_ENTRY_MAX_BYTES \
    DIRCTRL_ALIGN_ENTRY(FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) + ((MAX_NAME_LEN - 1) * sizeof(WCHAR)))

C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileNameLength));
C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileAttributes) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileAttributes));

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
// Upcased here because FsRtlIsNameInExpression allocates for each name to
// ignore case. It can still raise STATUS_NO_MEMORY for a long pattern.
//
static BOOLEAN DirCtrlMatchPattern(PCCB Ccb, const UNICODE_STRING* Name)
{
    WCHAR buffer[MAX_NAME_LEN];
    UNICODE_STRING upcased = { .MaximumLength = sizeof(buffer), .Buffer = buffer };

    return NT_SUCCESS(RtlUpcaseUnicodeString(&upcased, Name, FALSE)) &&
        FsRtlIsNameInExpression(&Ccb->SearchPattern, &upcased, FALSE, NULL);
}

static VOID DirCtrlFillEntry(PVOID Entry, ULONG EntryBytes, ULONG NameOffset, ULONG64 FolderIndex, PDIRECTORY_INFO Listing, ULONG Index, const UNICODE_STRING* Name)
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

    if (UFIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName) == NameOffset)
    {
        C_CAST(PFILE_ID_FULL_DIR_INFORMATION, Entry)->FileId.QuadPart = BlorgFileIndex(FolderIndex, Name);
    }
    else if (UFIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) == NameOffset)
    {
        C_CAST(PFILE_ID_BOTH_DIR_INFORMATION, Entry)->FileId.QuadPart = BlorgFileIndex(FolderIndex, Name);
    }
}

// STATUS_BUFFER_OVERFLOW after a partial fill is Explorer's ERROR_MORE_DATA
// popup. A scan that found nothing ends past every entry, so that only its
// first query says so.
static NTSTATUS DirCtrlEnumerate(PCCB Ccb, ULONG64 FolderIndex, PULONG Index, BOOLEAN ReturnSingle, ULONG NameOffset, PUCHAR OutBuffer, ULONG OutLength, KPROCESSOR_MODE OutMode, PVOID Scratch, PULONG BytesUsed)
{
    PDIRECTORY_INFO listing = Ccb->Entries;
    ULONG endEntry = C_CAST(ULONG, listing->FileCount + listing->SubDirCount);
    BOOLEAN matched = BooleanFlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL);
    const BOOLEAN fromStart = (0 == *Index);
    PUCHAR lastEntry = NULL;
    ULONG used = 0;
    BOOLEAN overflow = FALSE;

    if (!matched && !FsRtlDoesNameContainWildCards(&Ccb->SearchPattern))
    {
        SIZE_T entry;

        matched = BlorgFindDirectoryEntry(listing, &Ccb->SearchPattern, &entry) && entry >= *Index;

        if (matched)
        {
            *Index = C_CAST(ULONG, entry);
        }

        endEntry = *Index + matched;
    }

    while (*Index < endEntry && !(ReturnSingle && lastEntry))
    {
        UNICODE_STRING name;
        BlorgGetDirectoryEntryName(listing, *Index, &name);

        if (matched || DirCtrlMatchPattern(Ccb, &name))
        {
            const ULONG entryBytes = DIRCTRL_ALIGN_ENTRY(NameOffset + name.Length);

            if (entryBytes > OutLength - used || entryBytes > DIRCTRL_ENTRY_MAX_BYTES)
            {
                overflow = TRUE;
                break;
            }

            DirCtrlFillEntry(Scratch, entryBytes, NameOffset, FolderIndex, listing, *Index, &name);

            lastEntry = OutBuffer + used;
            CopyToMode(lastEntry, Scratch, entryBytes, OutMode);
            used += entryBytes;
        }

        (*Index)++;
    }

    *BytesUsed = used;

    if (!lastEntry && overflow)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    if (!lastEntry)
    {
        *Index = MAXULONG;
        return fromStart ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
    }

    WriteULongToMode(C_CAST(PULONG, lastEntry), 0, OutMode);

    return STATUS_SUCCESS;
}

#define DIRCTRL_FETCH_TAG 'FDLB'
#define DIRCTRL_ENTRY_TAG 'EDLB'

typedef struct _DIRCTRL_FETCH
{
    PIRP              Irp;
    UNICODE_STRING    Path;
    PATH_CACHE_TICKET Ticket;
} DIRCTRL_FETCH, * PDIRCTRL_FETCH;

CHECK_PADDING_BETWEEN(DIRCTRL_FETCH, Irp, Path);
CHECK_PADDING_BETWEEN(DIRCTRL_FETCH, Path, Ticket);
CHECK_PADDING_END(DIRCTRL_FETCH, Ticket);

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

    FsRtlEnterFileSystem();

    DirCtrlPublish(&dcb->FullPath, DirInfo, &fetch->Ticket);
    ExFreePool(fetch);

    ExAcquireResourceExclusiveLite(dcb->Header.Resource, TRUE);

    if (!ccb->Entries)
    {
        ccb->Entries = DirInfo;
        DirInfo = NULL;
    }

    ExReleaseResourceLite(dcb->Header.Resource);

    BlorgReleaseDirectoryInfo(DirInfo);

    BlorgSetIrpContextFlag(irp, IRP_CONTEXT_FLAG_NET_DONE);
    BlorgFspDispatch(irp);

    FsRtlExitFileSystem();
}

// Locked and marked pending first: the query finishes on another thread.
static NTSTATUS DirCtrlFetch(PIRP Irp, const DCB* Dcb)
{
    NTSTATUS result = BlorgPrePostIrp(NULL, Irp);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    PDIRCTRL_FETCH fetch = ExAllocatePoolZero(NonPagedPoolNx, sizeof(DIRCTRL_FETCH), DIRCTRL_FETCH_TAG);

    if (!fetch)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fetch->Irp = Irp;
    BlorgPathCacheTakeTicket(&fetch->Ticket);

    IoMarkIrpPending(Irp);

    result = BlorgHttpGetDirectoryInfo(&Dcb->FullPath, global.SubtreeEntries, DirCtrlComplete, fetch);

    if (STATUS_PENDING != result)
    {
        ExFreePool(fetch);
    }

    return result;
}

static VOID DirCtrlRefreshComplete(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext)
{
    PDIRCTRL_FETCH fetch = CallerContext;

    if (NT_SUCCESS(Status))
    {
        FsRtlEnterFileSystem();
        DirCtrlPublish(&fetch->Path, DirInfo, &fetch->Ticket);
        FsRtlExitFileSystem();

        BlorgReleaseDirectoryInfo(DirInfo);
    }

    ExFreePool(fetch->Path.Buffer);
    ExFreePool(fetch);
}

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

// Two queries can race here under the shared resource; the loser drops its
// listing.
static VOID DirCtrlInstallSnapshot(PCCB Ccb, PDIRECTORY_INFO Snapshot)
{
    if (NULL != InterlockedCompareExchangePointer(C_CAST(PVOID volatile*, &Ccb->Entries), Snapshot, NULL))
    {
        BlorgReleaseDirectoryInfo(Snapshot);
    }
}

static BOOLEAN DirCtrlIsDirectory(PVOID Context)
{
    const ULONG_PTR type = GET_NODE_TYPE(Context);

    return (BLORGFS_DCB_SIGNATURE == type) || (BLORGFS_ROOT_DCB_SIGNATURE == type);
}

static BOOLEAN DirCtrlHasCriteria(const CCB* Ccb)
{
    return Ccb->SearchPattern.Buffer || FlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL);
}

static NTSTATUS DirCtrlBeginScan(PCCB Ccb, const UNICODE_STRING* Pattern)
{
    const BOOLEAN given = Pattern && Pattern->Buffer && 0 < Pattern->Length;

    if (given || !DirCtrlHasCriteria(Ccb))
    {
        const BOOLEAN matchAll = !given || (sizeof(WCHAR) == Pattern->Length && L'*' == Pattern->Buffer[0]);
        UNICODE_STRING upcased = { 0 };

        if (!matchAll)
        {
            const NTSTATUS result = RtlUpcaseUnicodeString(&upcased, Pattern, TRUE);

            if (!NT_SUCCESS(result))
            {
                return result;
            }
        }

        RtlFreeUnicodeString(&Ccb->SearchPattern);
        Ccb->SearchPattern = upcased;
        Ccb->Flags = matchAll ? CCB_FLAG_MATCH_ALL : 0;
    }

    BlorgReleaseDirectoryInfo(Ccb->Entries);
    Ccb->Entries = NULL;
    Ccb->CurrentIndex = 0;

    return STATUS_SUCCESS;
}

static ULONG64 DirCtrlFolderIndex(const DCB* Dcb)
{
    static const UNICODE_STRING separator = RTL_CONSTANT_STRING(L"\\");
    const ULONG64 index = BlorgFileIndex(BLORGFS_FILE_INDEX_SEED, &Dcb->FullPath);

    return (BLORGFS_ROOT_DCB_SIGNATURE == GET_NODE_TYPE(Dcb)) ? index : BlorgFileIndex(index, &separator);
}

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
            DirCtrlFolderIndex(IrpSp->FileObject->FsContext),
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
        BLORGFS_PRINT("DirCtrlQuery: posted, resource held\n");
        return BlorgFsdPostRequest(Irp);
    }

    if (beginScan && !restartScan && DirCtrlHasCriteria(ccb))
    {
        beginScan = FALSE;
        ExConvertExclusiveToSharedLite(dcb->Header.Resource);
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
        PDIRECTORY_INFO snapshot = BlorgPathCacheLookupListing(&dcb->FullPath, TRUE, &stale, &refreshOwed, NULL, NULL);

        if (!snapshot)
        {
            ExReleaseResourceLite(dcb->Header.Resource);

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

// The notify package marks the IRP pending, so nothing may touch it afterwards.
// It raises when it has no memory for a handle's first watch.
static NTSTATUS DirCtrlNotify(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PDCB dcb = IrpSp->FileObject->FsContext;
    PCCB ccb = IrpSp->FileObject->FsContext2;

    if (!DirCtrlIsDirectory(dcb) || !ccb)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(dcb->VolumeDeviceObject);
    NTSTATUS result = STATUS_PENDING;

    ExAcquirePushLockExclusive(&devExt->NotifyLock);

    const BOOLEAN missed = (0 != ccb->NotifyLosses) && (devExt->NotifyLosses != ccb->NotifyLosses);

    ccb->NotifyLosses = devExt->NotifyLosses;

    if (missed)
    {
        result = STATUS_NOTIFY_ENUM_DIR;
    }
    else
    {
        __try
        {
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
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            result = GetExceptionCode();
        }
    }

    ExReleasePushLockExclusive(&devExt->NotifyLock);

    return result;
}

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
                result = BlorgCompleteDispatched(Irp, result, IO_DISK_INCREMENT);
            }
            break;
        }
        case BlorgDeviceDisk:
        case BlorgDeviceFileSystem:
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
