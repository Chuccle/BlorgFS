#include "Driver.h"

typedef NTSTATUS(*PFILL_ROUTINE)(
    PVOID Out,
    ULONG RemainingLength,
    ULONG Index,
    const PUNICODE_STRING Name,
    LARGE_INTEGER Creation,
    LARGE_INTEGER Access,
    LARGE_INTEGER Write,
    LARGE_INTEGER FileSize,
    ULONG Attributes,
    BOOLEAN ReturnSingle,
    BOOLEAN IsLast,
    SIZE_T* BytesWritten
    );

static inline ULONG DirCtrlAlignEntrySize(ULONG Size)
{
    return (Size + 7u) & ~7u;
}

#define DIRCTRL_ENTRY_MAX_BYTES \
    C_CAST(ULONG, (FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) + ((MAX_NAME_LEN - 1) * sizeof(WCHAR)) + 7u) & ~7u)

C_ASSERT(FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName) <= FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName));
C_ASSERT(FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName) <= FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName));

#define FILL_DIR_INFO_COMMON_FIELDS(Out, AlignedSize, Index, CreationTime, LastAccessTime, LastWriteTime, FileSize, FileAttributes, ReturnSingle, IsLast) \
    do { \
        RtlZeroMemory((Out), (AlignedSize)); \
        (Out)->NextEntryOffset = ((ReturnSingle) || (IsLast)) ? 0 : (AlignedSize); \
        (Out)->FileIndex = (Index); \
        (Out)->CreationTime = (CreationTime); \
        (Out)->LastAccessTime = (LastAccessTime); \
        (Out)->LastWriteTime = (LastWriteTime); \
        (Out)->ChangeTime = (LastWriteTime); \
        (Out)->EndOfFile = (FileSize); \
        (Out)->AllocationSize = (FileSize); \
        (Out)->FileAttributes = (FileAttributes); \
        (Out)->EaSize = 0; \
    } while (0)

static inline BOOLEAN DirCtrlMatchPattern(const PUNICODE_STRING EntryName, const PUNICODE_STRING SearchPattern, ULONGLONG Flags)
{
    if (FlagOn(Flags, CCB_FLAG_MATCH_ALL))
    {
        return TRUE;
    }

    if (!SearchPattern || !SearchPattern->Buffer || !SearchPattern->Length)
    {
        return FALSE;
    }

    BOOLEAN containsWildCards = FALSE;

    for (ULONG i = 0; i < (SearchPattern->Length / C_CAST(ULONG, sizeof(WCHAR))); i++)
    {
        WCHAR ch = SearchPattern->Buffer[i];

        if (ch == L'*' || ch == L'?' || ch == DOS_DOT || ch == DOS_QM || ch == DOS_STAR)
        {
            containsWildCards = TRUE;
            break;
        }
    }

    BOOLEAN match = FALSE;

    if (containsWildCards)
    {
        __try
        {
            match = FsRtlIsNameInExpression(
                SearchPattern,
                EntryName,
                TRUE,
                NULL
            );
        }
        __except(EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }
    else
    {
        match = FsRtlAreNamesEqual(
            SearchPattern,
            EntryName,
            TRUE,
            NULL
        );
    }

    return match;
}

static inline NTSTATUS DirCtrlFillFileIdBothDirInfo(
    PFILE_ID_BOTH_DIR_INFORMATION Out,
    ULONG RemainingLength,
    ULONG Index,
    const PUNICODE_STRING Name,
    LARGE_INTEGER CreationTime,
    LARGE_INTEGER LastAccessTime,
    LARGE_INTEGER LastWriteTime,
    LARGE_INTEGER FileSize,
    ULONG FileAttributes,
    BOOLEAN ReturnSingle,
    BOOLEAN IsLast,
    SIZE_T* BytesWritten
)
{
    ULONG rawSize = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName) + Name->Length;
    ULONG alignedSize = DirCtrlAlignEntrySize(rawSize);

    if (RemainingLength < alignedSize)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    FILL_DIR_INFO_COMMON_FIELDS(Out, alignedSize, Index, CreationTime, LastAccessTime, LastWriteTime, FileSize, FileAttributes, ReturnSingle, IsLast);

    Out->FileId.QuadPart = 0;
    Out->FileNameLength = Name->Length;
    Out->ShortNameLength = 0;

    RtlCopyMemory(Out->FileName, Name->Buffer, Name->Length);

    *BytesWritten = alignedSize;
    return STATUS_SUCCESS;
}

static inline NTSTATUS DirCtrlFillFileFullDirInfo(
    PFILE_FULL_DIR_INFORMATION Out,
    ULONG RemainingLength,
    ULONG Index,
    const PUNICODE_STRING Name,
    LARGE_INTEGER CreationTime,
    LARGE_INTEGER LastAccessTime,
    LARGE_INTEGER LastWriteTime,
    LARGE_INTEGER FileSize,
    ULONG FileAttributes,
    BOOLEAN ReturnSingle,
    BOOLEAN IsLast,
    SIZE_T* BytesWritten
)
{
    ULONG rawSize = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName) + Name->Length;
    ULONG alignedSize = DirCtrlAlignEntrySize(rawSize);

    if (RemainingLength < alignedSize)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    FILL_DIR_INFO_COMMON_FIELDS(Out, alignedSize, Index, CreationTime, LastAccessTime, LastWriteTime, FileSize, FileAttributes, ReturnSingle, IsLast);

    Out->FileNameLength = Name->Length;

    RtlCopyMemory(Out->FileName, Name->Buffer, Name->Length);

    *BytesWritten = alignedSize;
    return STATUS_SUCCESS;
}

static inline NTSTATUS DirCtrlFillFileBothDirInfo(
    PFILE_BOTH_DIR_INFORMATION Out,
    ULONG RemainingLength,
    ULONG Index,
    const PUNICODE_STRING Name,
    LARGE_INTEGER CreationTime,
    LARGE_INTEGER LastAccessTime,
    LARGE_INTEGER LastWriteTime,
    LARGE_INTEGER FileSize,
    ULONG FileAttributes,
    BOOLEAN ReturnSingle,
    BOOLEAN IsLast,
    SIZE_T* BytesWritten
)
{
    ULONG rawSize = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName) + Name->Length;
    ULONG alignedSize = DirCtrlAlignEntrySize(rawSize);

    if (RemainingLength < alignedSize)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    FILL_DIR_INFO_COMMON_FIELDS(Out, alignedSize, Index, CreationTime, LastAccessTime, LastWriteTime, FileSize, FileAttributes, ReturnSingle, IsLast);

    Out->FileNameLength = Name->Length;
    Out->ShortNameLength = 0;

    RtlCopyMemory(Out->FileName, Name->Buffer, Name->Length);

    *BytesWritten = alignedSize;
    return STATUS_SUCCESS;
}

static NTSTATUS DirCtrlEnumerateDirectoryEntries(
    const PCCB Ccb,
    ULONG StartIndex,
    ULONG TotalEntries,
    const PUNICODE_STRING Pattern,
    ULONGLONG Flags,
    BOOLEAN ReturnSingle,
    PVOID OutBuffer,
    ULONG OutLength,
    KPROCESSOR_MODE OutMode,
    PVOID Scratch,
    PFILL_ROUTINE FillFn,
    SIZE_T* BytesUsed,
    ULONG* FinalIndex
)
{
    ULONG index = StartIndex;
    ULONG remaining = OutLength;
    PUCHAR cursor = C_CAST(PUCHAR, OutBuffer);
    PUCHAR lastEntry = NULL;
    SIZE_T totalWritten = 0;
    BOOLEAN found = FALSE;

    while (index < TotalEntries)
    {
        BOOLEAN isDirectory = index >= Ccb->Entries->FileCount;
        UNICODE_STRING name;
        LARGE_INTEGER creation = { 0 }, access = { 0 }, write = { 0 }, size = { 0 };
        ULONG attrs = 0;

        if (isDirectory)
        {
            PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(Ccb->Entries, index - Ccb->Entries->FileCount);

            if (!sub)
            {
                break;
            }

            RtlInitUnicodeString(&name, sub->Name);
            creation.QuadPart = sub->CreationTime;
            access.QuadPart = sub->LastAccessedTime;
            write.QuadPart = sub->LastModifiedTime;
            attrs = FILE_ATTRIBUTE_DIRECTORY;
        }
        else
        {
            PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(Ccb->Entries, index);

            if (!file)
            {
                break;
            }

            RtlInitUnicodeString(&name, file->Name);
            creation.QuadPart = file->CreationTime;
            access.QuadPart = file->LastAccessedTime;
            write.QuadPart = file->LastModifiedTime;
            size.QuadPart = file->Size;
            attrs = FILE_ATTRIBUTE_NORMAL;
        }

        if (DirCtrlMatchPattern(&name, Pattern, Flags))
        {
            SIZE_T written = 0;
            NTSTATUS st = FillFn(
                Scratch,
                (remaining < DIRCTRL_ENTRY_MAX_BYTES) ? remaining : DIRCTRL_ENTRY_MAX_BYTES,
                index,
                &name,
                creation,
                access,
                write,
                size,
                attrs,
                ReturnSingle,
                (index == TotalEntries - 1),
                &written
            );

            if (!NT_SUCCESS(st))
            {
                if (!found)
                {
                    *BytesUsed = 0;
                    *FinalIndex = index;
                    return st;
                }

                break;
            }

            CopyToMode(cursor, Scratch, written, OutMode);
            lastEntry = cursor;

            cursor += written;
            remaining -= C_CAST(ULONG, written);
            totalWritten += written;
            found = TRUE;

            index++;

            if (ReturnSingle)
            {
                break;
            }
        }
        else
        {
            index++;
        }
    }

    if (lastEntry)
    {
        WriteULongToMode(C_CAST(PULONG, lastEntry), 0, OutMode);
    }

    *BytesUsed = totalWritten;
    *FinalIndex = index;
    return found ? STATUS_SUCCESS : STATUS_NO_MORE_FILES;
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

NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    switch (IrpSp->MinorFunction)
    {
        case IRP_MN_QUERY_DIRECTORY:
        {
            BLORGFS_PRINT("BlorgVolumeDirectoryControl...\n");
            BLORGFS_PRINT(" Irp                    = %p\n", Irp);
            BLORGFS_PRINT(" ->Length               = %08lx\n", IrpSp->Parameters.QueryDirectory.Length);
            BLORGFS_PRINT(" ->FileName             = %wZ\n", IrpSp->Parameters.QueryDirectory.FileName);
            BLORGFS_PRINT(" ->FileInformationClass = %08lx\n", IrpSp->Parameters.QueryDirectory.FileInformationClass);
            BLORGFS_PRINT(" ->FileIndex            = %08lx\n", IrpSp->Parameters.QueryDirectory.FileIndex);
            BLORGFS_PRINT(" ->UserBuffer           = %p\n", Irp->AssociatedIrp.SystemBuffer);
            BLORGFS_PRINT(" ->RequestorMode        = %lu\n", Irp->RequestorMode);
            BLORGFS_PRINT(" ->RestartScan          = %08lx\n", FlagOn(IrpSp->Flags, SL_RESTART_SCAN));
            BLORGFS_PRINT(" ->ReturnSingleEntry    = %08lx\n", FlagOn(IrpSp->Flags, SL_RETURN_SINGLE_ENTRY));
            BLORGFS_PRINT(" ->IndexSpecified       = %08lx\n", FlagOn(IrpSp->Flags, SL_INDEX_SPECIFIED));

            PDCB dcb = IrpSp->FileObject->FsContext;

            switch (GET_NODE_TYPE(dcb))
            {
                case BLORGFS_DCB_SIGNATURE:
                {
                    break;
                }
                case BLORGFS_ROOT_DCB_SIGNATURE:
                {
                    break;
                }
                default:
                {
                    BLORGFS_PRINT("BlorgVolumeDirectoryControl: Invalid node type\n");
                    return STATUS_INVALID_PARAMETER;
                }
            }

            PCCB ccb = IrpSp->FileObject->FsContext2;

            if (!ccb)
            {
                return STATUS_INVALID_PARAMETER;
            }

            BOOLEAN restartScan = FlagOn(IrpSp->Flags, SL_RESTART_SCAN);
            BOOLEAN returnSingleEntry = FlagOn(IrpSp->Flags, SL_RETURN_SINGLE_ENTRY);
            BOOLEAN indexSpecified = FlagOn(IrpSp->Flags, SL_INDEX_SPECIFIED);

            ULONG_PTR irpFlags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
            BOOLEAN netDone = BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_NET_DONE);

            BOOLEAN initialQuery = !ccb->SearchPattern.Buffer &&
                !FlagOn(ccb->Flags, CCB_FLAG_MATCH_ALL);

            if (initialQuery)
            {
                if (!ExAcquireResourceExclusiveLite(dcb->Header.Resource, BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_WAIT)))
                {
                    BLORGFS_PRINT("BlorgVolumeDirectoryControl: Enqueue to Fsp\n");
                    return BlorgFsdPostRequest(Irp, IrpSp);
                }

                if (ccb->SearchPattern.Buffer || FlagOn(ccb->Flags, CCB_FLAG_MATCH_ALL))
                {
                    initialQuery = FALSE;

                    if (restartScan)
                    {
                        ccb->CurrentIndex = 0;
                    }
                    else
                    {
                        ExConvertExclusiveToSharedLite(dcb->Header.Resource);
                    }
                }
            }
            else if (restartScan)
            {
                if (!ExAcquireResourceExclusiveLite(dcb->Header.Resource, BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_WAIT)))
                {
                    BLORGFS_PRINT("BlorgVolumeDirectoryControl: Enqueue to Fsp\n");
                    return BlorgFsdPostRequest(Irp, IrpSp);
                }

                ccb->CurrentIndex = 0;
            }
            else
            {
                if (!ExAcquireResourceSharedLite(dcb->Header.Resource, BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_WAIT)))
                {
                    BLORGFS_PRINT("BlorgVolumeDirectoryControl: Enqueue to Fsp\n");
                    return BlorgFsdPostRequest(Irp, IrpSp);
                }
            }

            PUNICODE_STRING pattern = IrpSp->Parameters.QueryDirectory.FileName;
            BOOLEAN hasPattern = pattern && pattern->Buffer && (0 < pattern->Length);

            if ((initialQuery || restartScan) && !netDone)
            {
                RtlZeroMemory(&ccb->Flags, sizeof(ULONGLONG));

                if (ccb->SearchPattern.Buffer)
                {
                    RtlFreeUnicodeString(&ccb->SearchPattern);
                    RtlZeroMemory(&ccb->SearchPattern, sizeof(UNICODE_STRING));
                }

                if (!hasPattern)
                {
                    SetFlag(ccb->Flags, CCB_FLAG_MATCH_ALL);
                }
                else
                {
                    result = RtlUpcaseUnicodeString(&ccb->SearchPattern, pattern, TRUE);

                    if (!NT_SUCCESS(result))
                    {
                        ExReleaseResourceLite(dcb->Header.Resource);
                        return result;
                    }

                    if ((sizeof(WCHAR) == ccb->SearchPattern.Length) && (L'*' == ccb->SearchPattern.Buffer[0]))
                    {
                        SetFlag(ccb->Flags, CCB_FLAG_MATCH_ALL);
                    }
                }
            }

            BOOLEAN freshSnapshot = !netDone && (initialQuery || restartScan);
            BOOLEAN refreshOwed = FALSE;

            NT_ASSERT(!freshSnapshot || ExIsResourceAcquiredExclusiveLite(dcb->Header.Resource));

            if (freshSnapshot)
            {
                BlorgReleaseDirectoryInfo(ccb->Entries);
                ccb->Entries = NULL;
            }

            if (!ReadPointerAcquire(C_CAST(PVOID volatile*, &ccb->Entries)))
            {
                BOOLEAN stale = FALSE;
                PDIRECTORY_INFO snapshot = BlorgPathCacheLookupListing(&dcb->FullPath, TRUE, &stale, &refreshOwed, NULL);

                if (!snapshot)
                {
                    ExReleaseResourceLite(dcb->Header.Resource);

                    if (!BooleanFlagOn(irpFlags, IRP_CONTEXT_FLAG_IN_FSP))
                    {
                        BLORGFS_PRINT("BlorgVolumeDirectoryControl: Enqueue to Fsp\n");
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

            if (!ccb->Entries)
            {
                ExReleaseResourceLite(dcb->Header.Resource);
                return STATUS_NO_MORE_FILES;
            }

            ULONG remainingLength = IrpSp->Parameters.QueryDirectory.Length;
            BOOLEAN updateCcb = FALSE;
            ULONG index = (indexSpecified) ? IrpSp->Parameters.QueryDirectory.FileIndex : C_CAST(ULONG, ccb->CurrentIndex);

            ULONG totalEntries = C_CAST(ULONG, ccb->Entries->FileCount + ccb->Entries->SubDirCount);

            PFILL_ROUTINE fill = NULL;

            switch (IrpSp->Parameters.QueryDirectory.FileInformationClass)
            {
                case FileIdBothDirectoryInformation:
                {
                    fill = DirCtrlFillFileIdBothDirInfo;
                    break;
                }
                case FileFullDirectoryInformation:
                {
                    fill = DirCtrlFillFileFullDirInfo;
                    break;
                }
                case FileBothDirectoryInformation:
                {
                    fill = DirCtrlFillFileBothDirInfo;
                    break;
                }
                case FileDirectoryInformation:
                case FileIdFullDirectoryInformation:
                case FileNamesInformation:
                {
                    result = STATUS_NOT_IMPLEMENTED;
                    break;
                }
                default:
                {
                    result = STATUS_INVALID_INFO_CLASS;
                }
            }

            PVOID scratch = NULL;

            if (fill)
            {
                scratch = ExAllocatePoolUninitialized(PagedPool, DIRCTRL_ENTRY_MAX_BYTES, DIRCTRL_ENTRY_TAG);

                if (!scratch)
                {
                    result = STATUS_INSUFFICIENT_RESOURCES;
                }
            }

            if (scratch)
            {
                __try
                {
                    PVOID buffer = (!Irp->MdlAddress) ?
                        Irp->UserBuffer :
                        MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

                    if (!buffer)
                    {
                        result = STATUS_INSUFFICIENT_RESOURCES;
                    }
                    else
                    {
                        SIZE_T used = 0;
                        result = DirCtrlEnumerateDirectoryEntries(
                            ccb,
                            index,
                            totalEntries,
                            &ccb->SearchPattern,
                            ccb->Flags,
                            returnSingleEntry,
                            buffer,
                            remainingLength,
                            (!Irp->MdlAddress) ? Irp->RequestorMode : KernelMode,
                            scratch,
                            fill,
                            &used,
                            &index
                        );

                        if (NT_SUCCESS(result))
                        {
                            Irp->IoStatus.Information = used;
                        }

                        updateCcb = !indexSpecified;
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    updateCcb = FALSE;
                    result = GetExceptionCode();
                }

                ExFreePool(scratch);
            }

            if (updateCcb)
            {
                ccb->CurrentIndex = index;
            }

            ExReleaseResourceLite(dcb->Header.Resource);

            if (refreshOwed)
            {
                DirCtrlRefresh(&dcb->FullPath);
            }

            break;
        }
        case IRP_MN_NOTIFY_CHANGE_DIRECTORY:
        {
            PDCB dcb = IrpSp->FileObject->FsContext;

            if (BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(dcb) &&
                BLORGFS_ROOT_DCB_SIGNATURE != GET_NODE_TYPE(dcb))
            {
                result = STATUS_INVALID_PARAMETER;
                break;
            }

            PCCB ccb = IrpSp->FileObject->FsContext2;

            if (!ccb)
            {
                result = STATUS_INVALID_PARAMETER;
                break;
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

            result = STATUS_PENDING;
            break;
        }
        default:
        {
            BLORGFS_LOG("UNHANDLED DirectoryControl minor=%u -> STATUS_INVALID_DEVICE_REQUEST\n", IrpSp->MinorFunction);
            result = STATUS_INVALID_DEVICE_REQUEST;
        }
    }

    return result;
}

NTSTATUS BlorgDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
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
