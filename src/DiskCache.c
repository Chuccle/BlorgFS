#include "Driver.h"

#define DISK_CACHE_TAG 'cDPB'

#define DISK_CACHE_FILL_BACKLOG (32ull * 1024 * 1024)

typedef struct _DISK_CACHE_FILL
{
    LIST_ENTRY Link;
    PVOID Buffer;
    PMDL Mdl;
    ULONG Slot;
    ULONG Reserved;
} DISK_CACHE_FILL, * PDISK_CACHE_FILL;

CHECK_PADDING_BETWEEN(DISK_CACHE_FILL, Link, Buffer);
CHECK_PADDING_BETWEEN(DISK_CACHE_FILL, Buffer, Mdl);
CHECK_PADDING_BETWEEN(DISK_CACHE_FILL, Mdl, Slot);
CHECK_PADDING_BETWEEN(DISK_CACHE_FILL, Slot, Reserved);
CHECK_PADDING_END(DISK_CACHE_FILL, Reserved);

struct _DISK_CACHE_READ;

#define DISK_CACHE_READ_FAILED    0x1
#define DISK_CACHE_READ_STALE     0x2
#define DISK_CACHE_READ_UNSTARTED 0x4

typedef struct _DISK_CACHE_READ_FETCH
{
    struct _DISK_CACHE_READ* Read;
    PUCHAR Target;
    ULONG64 Offset;
    ULONG Length;
    ULONG Reserved;
} DISK_CACHE_READ_FETCH, * PDISK_CACHE_READ_FETCH;

CHECK_PADDING_BETWEEN(DISK_CACHE_READ_FETCH, Read, Target);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ_FETCH, Target, Offset);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ_FETCH, Offset, Length);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ_FETCH, Length, Reserved);
CHECK_PADDING_END(DISK_CACHE_READ_FETCH, Reserved);

typedef struct _DISK_CACHE_READ
{
    PIRP Irp;
    PDISK_CACHE_READ_COMPLETION Completion;
    DISK_CACHE_KEY Key;
    volatile LONG Outstanding;
    volatile LONG Status;
    volatile LONG64 Bytes;
    ULONG Span;
    ULONG DiskSpan;
    ULONG Valid;
    ULONG SlotCount;
    ULONG FetchCount;
    volatile LONG Refetch;
    DISK_CACHE_READ_FETCH Fetches[DISK_CACHE_MAX_READ_FETCHES];
    ULONG Slots[DISK_CACHE_MAX_READ_BLOCKS];
} DISK_CACHE_READ, * PDISK_CACHE_READ;

CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Irp, Completion);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Completion, Key);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Key, Outstanding);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Outstanding, Status);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Status, Bytes);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Bytes, Span);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Span, DiskSpan);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, DiskSpan, Valid);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Valid, SlotCount);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, SlotCount, FetchCount);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, FetchCount, Refetch);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Refetch, Fetches);
CHECK_PADDING_BETWEEN(DISK_CACHE_READ, Fetches, Slots);
CHECK_PADDING_END(DISK_CACHE_READ, Slots);

static struct
{
    DISK_CACHE_INDEX Index;
    HANDLE Handle;
    PFILE_OBJECT FileObject;
    PDEVICE_OBJECT Device;
    KSPIN_LOCK FillLock;
    LIST_ENTRY Fills;
    BOOLEAN FillWorkerQueued;
    volatile LONG64 FillBytes;
    volatile LONG Live;
    volatile LONG Busy;
    KEVENT Idle;
} DiskCache;

static IO_WORKITEM_ROUTINE DiskCacheFillWorker;
static IO_COMPLETION_ROUTINE DiskCacheReadDone;
static IO_COMPLETION_ROUTINE DiskCacheFillDone;

static BOOLEAN DiskCacheEnter(VOID)
{
    if (!ReadNoFence(&DiskCache.Live))
    {
        return FALSE;
    }

    InterlockedIncrement(&DiskCache.Busy);

    if (!ReadNoFence(&DiskCache.Live))
    {
        if (0 == InterlockedDecrement(&DiskCache.Busy))
        {
            KeSetEvent(&DiskCache.Idle, IO_NO_INCREMENT, FALSE);
        }

        return FALSE;
    }

    return TRUE;
}

static VOID DiskCacheLeave(VOID)
{
    if (0 == InterlockedDecrement(&DiskCache.Busy))
    {
        KeSetEvent(&DiskCache.Idle, IO_NO_INCREMENT, FALSE);
    }
}

static VOID DiskCacheLost(VOID)
{
    InterlockedExchange(&DiskCache.Live, 0);
}

static BOOLEAN DiskCacheKeyOf(PNON_PAGED_NODE Node, PDISK_CACHE_KEY Key)
{
    Key->File[0] = C_CAST(ULONG64, ReadAcquire64(C_CAST(volatile LONG64*, &Node->DiskCacheFile[0])));

    if (0 == Key->File[0])
    {
        return FALSE;
    }

    Key->File[1] = Node->DiskCacheFile[1];
    Key->Size = Node->DiskCacheSize;
    Key->ModifiedTime = Node->DiskCacheModifiedTime;
    Key->Block = 0;

    return TRUE;
}

static NTSTATUS DiskCacheIssue(UCHAR MajorFunction, PMDL Mdl, ULONG Length, ULONG64 DiskOffset, PIO_COMPLETION_ROUTINE Routine, PVOID Context)
{
    PIRP irp = IoAllocateIrp(DiskCache.Device->StackSize, FALSE);

    if (!irp)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    irp->MdlAddress = Mdl;
    irp->UserBuffer = MmGetMdlVirtualAddress(Mdl);
    irp->Flags = IRP_NOCACHE | ((IRP_MJ_READ == MajorFunction) ? IRP_READ_OPERATION : IRP_WRITE_OPERATION);
    irp->RequestorMode = KernelMode;
    irp->Tail.Overlay.Thread = PsGetCurrentThread();
    irp->Tail.Overlay.OriginalFileObject = DiskCache.FileObject;

    PIO_STACK_LOCATION irpSp = IoGetNextIrpStackLocation(irp);
    irpSp->MajorFunction = MajorFunction;
    irpSp->FileObject = DiskCache.FileObject;

    if (IRP_MJ_READ == MajorFunction)
    {
        irpSp->Parameters.Read.Length = Length;
        irpSp->Parameters.Read.ByteOffset.QuadPart = C_CAST(LONGLONG, DiskOffset);
    }
    else
    {
        irpSp->Parameters.Write.Length = Length;
        irpSp->Parameters.Write.ByteOffset.QuadPart = C_CAST(LONGLONG, DiskOffset);
    }

    IoSetCompletionRoutine(irp, Routine, Context, TRUE, TRUE, TRUE);

    IoCallDriver(DiskCache.Device, irp);

    return STATUS_SUCCESS;
}

static VOID DiskCacheReadSettle(PDISK_CACHE_READ Read)
{
    if (0 != InterlockedDecrement(&Read->Outstanding))
    {
        return;
    }

    NTSTATUS status = Read->Status;
    LONG refetch = Read->Refetch;

    if (NT_SUCCESS(status) && 0 == refetch && Read->Bytes != Read->Span)
    {
        refetch |= DISK_CACHE_READ_FAILED;
    }

    if (0 != refetch)
    {
        status = STATUS_UNEXPECTED_IO_ERROR;
    }

    BlorgDiskCacheIndexUnpin(&DiskCache.Index, Read->Slots, Read->SlotCount, NT_SUCCESS(status));

    if (FlagOn(refetch, DISK_CACHE_READ_FAILED))
    {
        BLORGFS_STAT_INC(DiskCacheReadFailures);
    }

    if (NT_SUCCESS(status))
    {
        if (0 == Read->FetchCount)
        {
            BLORGFS_STAT_INC(DiskCacheHits);
        }
        else
        {
            BLORGFS_STAT_INC(DiskCachePartialHits);
        }

        BLORGFS_STAT_ADD(DiskCacheHitBytes, Read->DiskSpan);
    }

    PIRP irp = Read->Irp;
    PDISK_CACHE_READ_COMPLETION completion = Read->Completion;
    const ULONG valid = Read->Valid;
    const ULONG fetches = Read->FetchCount;

    ExFreePool(Read);
    DiskCacheLeave();

    completion(irp, status, valid, fetches, 0 != refetch);
}

static NTSTATUS DiskCacheReadDone(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PDISK_CACHE_READ read = Context;

    if (NT_SUCCESS(Irp->IoStatus.Status))
    {
        InterlockedAdd64(&read->Bytes, C_CAST(LONG64, Irp->IoStatus.Information));
    }
    else
    {
        InterlockedOr(&read->Refetch, DISK_CACHE_READ_FAILED);
        DiskCacheLost();
    }

    IoFreeMdl(Irp->MdlAddress);
    IoFreeIrp(Irp);

    DiskCacheReadSettle(read);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static BOOLEAN DiskCacheIsVersion(const DISK_CACHE_KEY* Key, const FILE_BUFFER* FileBuffer)
{
    return FileBuffer->HasVersion && FileBuffer->VersionSize == Key->Size && FileBuffer->VersionTime == Key->ModifiedTime;
}

static VOID DiskCacheFill(const DISK_CACHE_KEY* Key, const UCHAR* Source, ULONG64 Offset, ULONG Length);

static VOID DiskCacheReadFetched(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
{
    PDISK_CACHE_READ_FETCH fetch = CallerContext;
    PDISK_CACHE_READ read = fetch->Read;

    if (NT_SUCCESS(Status))
    {
        const ULONG received = C_CAST(ULONG, min(FileBuffer->BodyBufferSize, C_CAST(SIZE_T, fetch->Length)));

        BLORGFS_STAT_INC(FetchesCompleted);
        BLORGFS_STAT_ADD(FetchBytes, received);

        if (DiskCacheIsVersion(&read->Key, FileBuffer))
        {
            RtlCopyMemory(fetch->Target, FileBuffer->BodyBuffer, received);
            InterlockedAdd64(&read->Bytes, C_CAST(LONG64, received));
            DiskCacheFill(&read->Key, C_CAST(const UCHAR*, FileBuffer->BodyBuffer), fetch->Offset, received);
        }
        else
        {
            BLORGFS_STAT_INC(DiskCacheStale);
            InterlockedOr(&read->Refetch, DISK_CACHE_READ_STALE);
        }

        BlorgFreeHttpFile(FileBuffer);
    }
    else
    {
        BLORGFS_STAT_INC(FetchesFailed);
        InterlockedCompareExchange(&read->Status, Status, STATUS_SUCCESS);
    }

    DiskCacheReadSettle(read);
}

static VOID DiskCacheUnchargeFill(VOID)
{
    InterlockedAdd64(&DiskCache.FillBytes, -C_CAST(LONG64, DISK_CACHE_BLOCK_SIZE));
}

static VOID DiskCacheFillSettle(PDISK_CACHE_FILL Fill, BOOLEAN Written)
{
    BlorgDiskCacheIndexCommit(&DiskCache.Index, Fill->Slot, Written);

    if (Written)
    {
        BLORGFS_STAT_INC(DiskCacheFills);
    }
    else
    {
        BLORGFS_STAT_INC(DiskCacheFillFailures);
    }

    DiskCacheUnchargeFill();

    IoFreeMdl(Fill->Mdl);
    ExFreePool(Fill->Buffer);
    ExFreePool(Fill);

    DiskCacheLeave();
}

static NTSTATUS DiskCacheFillDone(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    const BOOLEAN written = NT_SUCCESS(Irp->IoStatus.Status) && DISK_CACHE_BLOCK_SIZE == Irp->IoStatus.Information;

    if (!written)
    {
        DiskCacheLost();
    }

    IoFreeIrp(Irp);

    DiskCacheFillSettle(Context, written);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static VOID DiskCacheFillWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    IoFreeWorkItem(Context);

    for (;;)
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&DiskCache.FillLock, &oldIrql);

        if (IsListEmpty(&DiskCache.Fills))
        {
            DiskCache.FillWorkerQueued = FALSE;
            KeReleaseSpinLock(&DiskCache.FillLock, oldIrql);
            break;
        }

        PDISK_CACHE_FILL fill = CONTAINING_RECORD(RemoveHeadList(&DiskCache.Fills), DISK_CACHE_FILL, Link);

        KeReleaseSpinLock(&DiskCache.FillLock, oldIrql);

        const ULONG64 diskOffset = C_CAST(ULONG64, fill->Slot) << DISK_CACHE_BLOCK_SHIFT;

        if (!ReadNoFence(&DiskCache.Live) ||
            !NT_SUCCESS(DiskCacheIssue(IRP_MJ_WRITE, fill->Mdl, DISK_CACHE_BLOCK_SIZE, diskOffset, DiskCacheFillDone, fill)))
        {
            DiskCacheFillSettle(fill, FALSE);
        }
    }

    DiskCacheLeave();
}

static VOID DiskCacheQueueFill(PDISK_CACHE_FILL Fill)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&DiskCache.FillLock, &oldIrql);

    InsertTailList(&DiskCache.Fills, &Fill->Link);

    const BOOLEAN start = !DiskCache.FillWorkerQueued;
    DiskCache.FillWorkerQueued = TRUE;

    KeReleaseSpinLock(&DiskCache.FillLock, oldIrql);

    if (!start)
    {
        return;
    }

    PIO_WORKITEM workItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

    if (workItem)
    {
        InterlockedIncrement(&DiskCache.Busy);
        IoQueueWorkItem(workItem, DiskCacheFillWorker, DelayedWorkQueue, workItem);
        return;
    }

    LIST_ENTRY abandoned;
    InitializeListHead(&abandoned);

    KeAcquireSpinLock(&DiskCache.FillLock, &oldIrql);

    while (!IsListEmpty(&DiskCache.Fills))
    {
        InsertTailList(&abandoned, RemoveHeadList(&DiskCache.Fills));
    }

    DiskCache.FillWorkerQueued = FALSE;

    KeReleaseSpinLock(&DiskCache.FillLock, oldIrql);

    while (!IsListEmpty(&abandoned))
    {
        DiskCacheFillSettle(CONTAINING_RECORD(RemoveHeadList(&abandoned), DISK_CACHE_FILL, Link), FALSE);
    }
}

static BOOLEAN DiskCacheOwnedByAdmins(HANDLE Handle)
{
    ULONG descriptorBuffer[64];
    ULONG needed = 0;
    PSID owner = NULL;
    BOOLEAN defaulted = FALSE;

    if (!NT_SUCCESS(ZwQuerySecurityObject(Handle, OWNER_SECURITY_INFORMATION, descriptorBuffer, sizeof(descriptorBuffer), &needed)))
    {
        return FALSE;
    }

    if (!NT_SUCCESS(RtlGetOwnerSecurityDescriptor(descriptorBuffer, &owner, &defaulted)) || !owner)
    {
        return FALSE;
    }

    return RtlEqualSid(owner, SeExports->SeLocalSystemSid) || RtlEqualSid(owner, SeExports->SeAliasAdminsSid);
}

// An existing file keeps its DACL, so it is refused unless SYSTEM or
// Administrators own it.
static NTSTATUS DiskCacheOpen(const UNICODE_STRING* Path, ACCESS_MASK Access, ULONG Options, PHANDLE Handle)
{
    ULONG aclBuffer[(sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE)) / sizeof(ULONG)];
    PACL acl = C_CAST(PACL, aclBuffer);
    SECURITY_DESCRIPTOR descriptor;

    NTSTATUS status = RtlCreateAcl(acl, sizeof(aclBuffer), ACL_REVISION);

    if (NT_SUCCESS(status))
    {
        status = RtlAddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, SeExports->SeLocalSystemSid);
    }

    if (NT_SUCCESS(status))
    {
        status = RtlAddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, SeExports->SeAliasAdminsSid);
    }

    if (NT_SUCCESS(status))
    {
        status = RtlCreateSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION);
    }

    if (NT_SUCCESS(status))
    {
        status = RtlSetDaclSecurityDescriptor(&descriptor, TRUE, acl, FALSE);
    }

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    descriptor.Control |= SE_DACL_PROTECTED;

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, C_CAST(PUNICODE_STRING, Path), OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE, NULL, &descriptor);

    IO_STATUS_BLOCK ioStatus;

    status = ZwCreateFile(
        Handle,
        Access | READ_CONTROL | SYNCHRONIZE,
        &attributes,
        &ioStatus,
        NULL,
        FILE_ATTRIBUTE_NOT_CONTENT_INDEXED,
        0,
        FILE_OPEN_IF,
        Options | FILE_OPEN_REPARSE_POINT,
        NULL,
        0);

    if (NT_SUCCESS(status) && !DiskCacheOwnedByAdmins(*Handle))
    {
        ZwClose(*Handle);
        *Handle = NULL;
        status = STATUS_ACCESS_DENIED;
    }

    return status;
}

static NTSTATUS DiskCacheCreateParent(const UNICODE_STRING* Path)
{
    UNICODE_STRING parent = *Path;

    while (parent.Length > 0 && L'\\' != parent.Buffer[(parent.Length / sizeof(WCHAR)) - 1])
    {
        parent.Length -= sizeof(WCHAR);
    }

    if (parent.Length <= sizeof(WCHAR))
    {
        return STATUS_OBJECT_PATH_INVALID;
    }

    parent.Length -= sizeof(WCHAR);
    parent.MaximumLength = parent.Length;

    HANDLE directory;
    NTSTATUS status = DiskCacheOpen(&parent, FILE_LIST_DIRECTORY, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, &directory);

    if (NT_SUCCESS(status))
    {
        ZwClose(directory);
    }

    return status;
}

NTSTATUS BlorgDiskCacheInitialize(const UNICODE_STRING* Path, ULONG SizeMb)
{
    KeInitializeSpinLock(&DiskCache.FillLock);
    InitializeListHead(&DiskCache.Fills);
    KeInitializeEvent(&DiskCache.Idle, NotificationEvent, FALSE);

    if (0 == SizeMb)
    {
        return STATUS_SUCCESS;
    }

    if (SizeMb > DISK_CACHE_MAX_MB)
    {
        SizeMb = DISK_CACHE_MAX_MB;
    }

    const ULONG slotCount = SizeMb << (20 - DISK_CACHE_BLOCK_SHIFT);

    NTSTATUS status = BlorgDiskCacheIndexInitialize(&DiskCache.Index, slotCount);

    if (NT_SUCCESS(status))
    {
        status = DiskCacheCreateParent(Path);
    }

    if (NT_SUCCESS(status))
    {
        status = DiskCacheOpen(
            Path,
            FILE_READ_DATA | FILE_WRITE_DATA,
            FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING | FILE_RANDOM_ACCESS,
            &DiskCache.Handle);
    }

    if (!NT_SUCCESS(status))
    {
        DiskCache.Handle = NULL;
        BlorgDiskCacheIndexCleanup(&DiskCache.Index);
        return status;
    }

    FILE_END_OF_FILE_INFORMATION endOfFile;
    endOfFile.EndOfFile.QuadPart = C_CAST(LONGLONG, C_CAST(ULONG64, slotCount) << DISK_CACHE_BLOCK_SHIFT);

    IO_STATUS_BLOCK ioStatus;
    status = ZwSetInformationFile(DiskCache.Handle, &ioStatus, &endOfFile, sizeof(endOfFile), FileEndOfFileInformation);

    if (STATUS_PENDING == status)
    {
        status = ZwWaitForSingleObject(DiskCache.Handle, FALSE, NULL);

        if (NT_SUCCESS(status))
        {
            status = ioStatus.Status;
        }
    }

    if (NT_SUCCESS(status))
    {
        status = ObReferenceObjectByHandle(DiskCache.Handle, FILE_READ_DATA | FILE_WRITE_DATA, *IoFileObjectType, KernelMode, C_CAST(PVOID*, &DiskCache.FileObject), NULL);
    }

    if (NT_SUCCESS(status) && DiskCache.FileObject->DeviceObject == global.DiskDeviceObject)
    {
        ObDereferenceObject(DiskCache.FileObject);
        DiskCache.FileObject = NULL;
        status = STATUS_INVALID_PARAMETER;
    }

    if (!NT_SUCCESS(status))
    {
        ZwClose(DiskCache.Handle);
        DiskCache.Handle = NULL;
        BlorgDiskCacheIndexCleanup(&DiskCache.Index);
        return status;
    }

    DiskCache.Device = IoGetRelatedDeviceObject(DiskCache.FileObject);
    DiskCache.Busy = 1;
    WriteRelease(&DiskCache.Live, 1);

    return STATUS_SUCCESS;
}

VOID BlorgDiskCacheCleanup(VOID)
{
    if (!DiskCache.Handle)
    {
        return;
    }

    WriteRelease(&DiskCache.Live, 0);
    DiskCacheLeave();

    KeWaitForSingleObject(&DiskCache.Idle, Executive, KernelMode, FALSE, NULL);

    ObDereferenceObject(DiskCache.FileObject);
    ZwClose(DiskCache.Handle);
    BlorgDiskCacheIndexCleanup(&DiskCache.Index);

    DiskCache.FileObject = NULL;
    DiskCache.Handle = NULL;
}

VOID BlorgDiskCacheNoteFile(PNON_PAGED_NODE Node, const UNICODE_STRING* Path, ULONG64 Size, ULONG64 ModifiedTime, PDISK_CACHE_KEY Key)
{
    RtlZeroMemory(Key, sizeof(*Key));

    if (!ReadNoFence(&DiskCache.Live))
    {
        return;
    }

    LONG64 file = ReadAcquire64(C_CAST(volatile LONG64*, &Node->DiskCacheFile[0]));

    if (0 == file)
    {
        ULONG64 first = 0xCBF29CE484222325ull;
        ULONG64 second = 0x9E3779B97F4A7C15ull;

        for (USHORT i = 0; i < Path->Length / sizeof(WCHAR); ++i)
        {
            const WCHAR c = RtlUpcaseUnicodeChar(Path->Buffer[i]);

            first = (first ^ c) * 0x100000001B3ull;
            second = (second + c) * 0xBF58476D1CE4E5B9ull;
            second = (second << 23) | (second >> 41);
        }

        file = C_CAST(LONG64, first | 1);
        Node->DiskCacheFile[1] = second;
        WriteRelease64(C_CAST(volatile LONG64*, &Node->DiskCacheFile[0]), file);
    }

    Node->DiskCacheSize = Size;
    Node->DiskCacheModifiedTime = ModifiedTime;

    Key->File[0] = C_CAST(ULONG64, file);
    Key->File[1] = Node->DiskCacheFile[1];
    Key->Size = Size;
    Key->ModifiedTime = ModifiedTime;
}

static NTSTATUS DiskCacheReadPart(PDISK_CACHE_READ Read, const UNICODE_STRING* Path, ULONG64 Offset, ULONG64 At, ULONG Length, ULONG Slot)
{
    PMDL source = Read->Irp->MdlAddress;
    NTSTATUS status;

    if (DISK_CACHE_NO_SLOT == Slot)
    {
        PUCHAR mapped = MmGetSystemAddressForMdlSafe(source, NormalPagePriority | MdlMappingNoExecute);

        if (!mapped)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        PDISK_CACHE_READ_FETCH fetch = &Read->Fetches[Read->FetchCount++];

        fetch->Read = Read;
        fetch->Target = mapped + (At - Offset);
        fetch->Offset = At;
        fetch->Length = Length;

        InterlockedIncrement(&Read->Outstanding);
        BLORGFS_STAT_INC(FetchesIssued);

        status = BlorgHttpGetFile(Path, C_CAST(SIZE_T, At), Length, DiskCacheReadFetched, fetch);

        if (STATUS_PENDING == status)
        {
            return STATUS_SUCCESS;
        }

        BLORGFS_STAT_INC(FetchesFailed);
        InterlockedDecrement(&Read->Outstanding);
        return status;
    }

    PUCHAR va = C_CAST(PUCHAR, MmGetMdlVirtualAddress(source)) + (At - Offset);
    PMDL mdl = IoAllocateMdl(va, Length, FALSE, FALSE, NULL);

    if (!mdl)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    IoBuildPartialMdl(source, mdl, va, Length);
    InterlockedIncrement(&Read->Outstanding);

    const ULONG64 diskOffset = (C_CAST(ULONG64, Slot) << DISK_CACHE_BLOCK_SHIFT) + (At & (DISK_CACHE_BLOCK_SIZE - 1));

    status = DiskCacheIssue(IRP_MJ_READ, mdl, Length, diskOffset, DiskCacheReadDone, Read);

    if (!NT_SUCCESS(status))
    {
        InterlockedDecrement(&Read->Outstanding);
        IoFreeMdl(mdl);
    }

    return status;
}

static ULONG DiskCacheRunsToFetch(const ULONG* Slots, ULONG Count)
{
    ULONG runs = 0;

    for (ULONG i = 0; i < Count && runs < DISK_CACHE_MAX_READ_FETCHES; ++i)
    {
        if (DISK_CACHE_NO_SLOT == Slots[i] && (0 == i || DISK_CACHE_NO_SLOT != Slots[i - 1]))
        {
            runs++;
        }
    }

    return runs;
}

BOOLEAN BlorgDiskCacheRead(PIRP Irp, const DISK_CACHE_KEY* Key, const UNICODE_STRING* Path, ULONG64 Offset, ULONG Length, ULONG Valid, PULONG Fetches, PDISK_CACHE_READ_COMPLETION Completion)
{
    const ULONG allowed = *Fetches;

    *Fetches = 0;

    if (!ReadNoFence(&DiskCache.Live) || !Irp->MdlAddress || 0 == Valid || Valid > Length ||
        Offset >= Key->Size || Valid > Key->Size - Offset)
    {
        return FALSE;
    }

    if (0 != ((Offset | Length) & (PAGE_SIZE - 1)) || 0 != MmGetMdlByteOffset(Irp->MdlAddress))
    {
        return FALSE;
    }

    DISK_CACHE_KEY key = *Key;

    const ULONG span = (Valid + (PAGE_SIZE - 1)) & ~C_CAST(ULONG, PAGE_SIZE - 1);
    const ULONG64 first = Offset >> DISK_CACHE_BLOCK_SHIFT;
    const ULONG64 last = (Offset + span - 1) >> DISK_CACHE_BLOCK_SHIFT;
    const ULONG blocks = C_CAST(ULONG, last - first + 1);

    if (blocks > DISK_CACHE_MAX_READ_BLOCKS || !DiskCacheEnter())
    {
        return FALSE;
    }

    PDISK_CACHE_READ read = ExAllocatePoolZero(NonPagedPoolNx, sizeof(DISK_CACHE_READ), DISK_CACHE_TAG);

    if (!read)
    {
        DiskCacheLeave();
        return FALSE;
    }

    key.Block = first;

    const ULONG held = BlorgDiskCacheIndexPinHeld(&DiskCache.Index, &key, last, read->Slots);

    ULONG served = 0;

    if (0 != held)
    {
        if (0 == allowed && held != blocks)
        {
            *Fetches = DiskCacheRunsToFetch(read->Slots, blocks);
        }
        else
        {
            served = BlorgDiskCacheIndexPlanRead(&DiskCache.Index, read->Slots, blocks, held, allowed);
        }
    }

    if (0 == served)
    {
        BlorgDiskCacheIndexUnpin(&DiskCache.Index, read->Slots, blocks, FALSE);

        ExFreePool(read);
        DiskCacheLeave();
        return FALSE;
    }

    read->Irp = Irp;
    read->Completion = Completion;
    read->Key = key;
    read->Outstanding = 1;
    read->Status = STATUS_SUCCESS;
    read->Valid = Valid;
    read->SlotCount = blocks;

    ULONG issued = 0;

    while (issued < span)
    {
        const ULONG64 at = Offset + issued;
        const ULONG i = C_CAST(ULONG, (at >> DISK_CACHE_BLOCK_SHIFT) - first);
        const ULONG slot = read->Slots[i];
        ULONG run = 1;

        while (i + run < blocks &&
               ((DISK_CACHE_NO_SLOT == slot) ? (DISK_CACHE_NO_SLOT == read->Slots[i + run]) : (read->Slots[i + run] == slot + run)))
        {
            run++;
        }

        const ULONG64 runEnd = (first + i + run) << DISK_CACHE_BLOCK_SHIFT;
        const ULONG stop = (DISK_CACHE_NO_SLOT == slot) ? Valid : span;
        const ULONG length = C_CAST(ULONG, min(runEnd - at, C_CAST(ULONG64, stop - issued)));

        const NTSTATUS status = DiskCacheReadPart(read, Path, Offset, at, length, slot);

        if (!NT_SUCCESS(status))
        {
            if (0 == issued)
            {
                BlorgDiskCacheIndexUnpin(&DiskCache.Index, read->Slots, blocks, FALSE);

                ExFreePool(read);
                DiskCacheLeave();
                return FALSE;
            }

            InterlockedOr(&read->Refetch, DISK_CACHE_READ_UNSTARTED);
            break;
        }

        read->Span += length;

        if (DISK_CACHE_NO_SLOT != slot && issued < Valid)
        {
            read->DiskSpan += min(length, Valid - issued);
        }

        if (DISK_CACHE_NO_SLOT == slot && stop == issued + length)
        {
            break;
        }

        issued += length;
    }

    *Fetches = read->FetchCount;

    DiskCacheReadSettle(read);

    return TRUE;
}

BOOLEAN BlorgDiskCacheLive(VOID)
{
    return 0 != ReadNoFence(&DiskCache.Live);
}

static ULONG64 DiskCacheBlocksLeft(ULONG64 Block, ULONG64 End, ULONG64 Size)
{
    const ULONG64 whole = (End >> DISK_CACHE_BLOCK_SHIFT) - Block;

    return ((End == Size) && (0 != (End & (DISK_CACHE_BLOCK_SIZE - 1)))) ? whole + 1 : whole;
}

static VOID DiskCacheFill(const DISK_CACHE_KEY* Key, const UCHAR* Source, ULONG64 Offset, ULONG Length)
{
    DISK_CACHE_KEY key = *Key;

    if (!Source || 0 == Length || Offset > key.Size || Length > key.Size - Offset)
    {
        return;
    }

    const ULONG64 end = Offset + Length;

    for (key.Block = (Offset + DISK_CACHE_BLOCK_SIZE - 1) >> DISK_CACHE_BLOCK_SHIFT; ; ++key.Block)
    {
        const ULONG64 start = key.Block << DISK_CACHE_BLOCK_SHIFT;
        const ULONG64 stop = min(start + DISK_CACHE_BLOCK_SIZE, key.Size);

        if (start >= stop || stop > end)
        {
            break;
        }

        if (InterlockedAdd64(&DiskCache.FillBytes, DISK_CACHE_BLOCK_SIZE) > C_CAST(LONG64, DISK_CACHE_FILL_BACKLOG))
        {
            DiskCacheUnchargeFill();
            BLORGFS_STAT_ADD(DiskCacheDropped, DiskCacheBlocksLeft(key.Block, end, key.Size));
            break;
        }

        if (!DiskCacheEnter())
        {
            DiskCacheUnchargeFill();
            break;
        }

        ULONG slot;
        const DISK_CACHE_ADMIT admit = BlorgDiskCacheIndexReserve(&DiskCache.Index, &key, &slot);

        if (DiskCacheReserved != admit)
        {
            if (DiskCacheFirstMiss == admit)
            {
                BLORGFS_STAT_INC(DiskCacheFirstMisses);
            }
            else if (DiskCacheNoVictim == admit)
            {
                BLORGFS_STAT_INC(DiskCacheDropped);
            }

            DiskCacheUnchargeFill();
            DiskCacheLeave();
            continue;
        }

        PDISK_CACHE_FILL fill = ExAllocatePoolZero(NonPagedPoolNx, sizeof(DISK_CACHE_FILL), DISK_CACHE_TAG);
        PVOID buffer = fill ? ExAllocatePoolUninitialized(NonPagedPoolNx, DISK_CACHE_BLOCK_SIZE, DISK_CACHE_TAG) : NULL;
        PMDL mdl = buffer ? IoAllocateMdl(buffer, DISK_CACHE_BLOCK_SIZE, FALSE, FALSE, NULL) : NULL;

        if (!mdl)
        {
            if (buffer)
            {
                ExFreePool(buffer);
            }

            if (fill)
            {
                ExFreePool(fill);
            }

            BlorgDiskCacheIndexCommit(&DiskCache.Index, slot, FALSE);
            BLORGFS_STAT_ADD(DiskCacheDropped, DiskCacheBlocksLeft(key.Block, end, key.Size));
            DiskCacheUnchargeFill();
            DiskCacheLeave();
            break;
        }

        MmBuildMdlForNonPagedPool(mdl);

        const ULONG held = C_CAST(ULONG, stop - start);

        RtlCopyMemory(buffer, Source + (start - Offset), held);
        RtlZeroMemory(C_CAST(PUCHAR, buffer) + held, DISK_CACHE_BLOCK_SIZE - held);

        fill->Buffer = buffer;
        fill->Mdl = mdl;
        fill->Slot = slot;

        DiskCacheQueueFill(fill);
    }
}

BOOLEAN BlorgDiskCacheAdmit(PNON_PAGED_NODE Node, const FILE_BUFFER* FileBuffer, ULONG64 Offset, ULONG Length)
{
    DISK_CACHE_KEY key;

    if (!ReadNoFence(&DiskCache.Live) || !FileBuffer->BodyBuffer || 0 == Length || !DiskCacheKeyOf(Node, &key))
    {
        return TRUE;
    }

    if (!DiskCacheIsVersion(&key, FileBuffer))
    {
        BLORGFS_STAT_INC(DiskCacheStale);
        return FALSE;
    }

    DiskCacheFill(&key, C_CAST(const UCHAR*, FileBuffer->BodyBuffer), Offset, Length);

    return TRUE;
}
