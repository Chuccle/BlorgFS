#include "Driver.h"

static BOOLEAN ReadIsSequential(const FCB* Fcb, ULONG64 Offset)
{
    BOOLEAN sequential = FALSE;

    for (ULONG i = 0; i < READ_STREAM_TRACKER_COUNT; ++i)
    {
        sequential |= (Offset == Fcb->Streams[i].End);
    }

    return sequential;
}

static ULONG ReadClaimStream(FCB* Fcb, ULONG64 Offset)
{
    ULONG match = READ_STREAM_TRACKER_COUNT;
    ULONG coldest = 0;

    for (ULONG i = 0; i < READ_STREAM_TRACKER_COUNT; ++i)
    {
        match = (Offset == Fcb->Streams[i].End) ? i : match;
        coldest = (Fcb->Streams[i].Streak < Fcb->Streams[coldest].Streak) ? i : coldest;
    }

    return (READ_STREAM_TRACKER_COUNT != match) ? match : coldest;
}

static VOID ReadTrackStream(FCB* Fcb, ULONG64 Offset, ULONG Length)
{
    const ULONG index = ReadClaimStream(Fcb, Offset);
    READ_STREAM_TRACKER* stream = &Fcb->Streams[index];

    stream->Streak = (Offset == stream->End) ? stream->Streak + 1 : 1;
    stream->End = Offset + Length;

    Fcb->ReadLastStreamIndex = index;
}

static ULONG64 ReadCurrentStreak(const FCB* Fcb)
{
    return Fcb->Streams[Fcb->ReadLastStreamIndex].Streak;
}

#define READ_AHEAD_ADAPT_WINDOW_GRANULES 2
#define READ_AHEAD_ADAPT_WINDOW_FLOOR    (256ull * 1024ull)
#define READ_AHEAD_ADAPT_LEAD_GRANULES   1

#define READ_AHEAD_ADAPT_AGREEMENT 2

#define READ_AHEAD_ADAPT_WASTE_RATIO  2

#define READ_AHEAD_ADAPT_GROW_STREAK  16

#define READ_AHEAD_ADAPT_GREEDY_IDLE_PERCENT 25

#define READ_BUFFERED_FETCH_MAX (4ul * 1024ul * 1024ul)

#define READ_AHEAD_ADAPT_QUIET_DEPTH 6

static BOOLEAN ReadIsGreedy(const FCB* Fcb)
{
    const ULONG64 total = Fcb->ReadIdleTicks + Fcb->ReadBusyTicks;

    if (0 == total || 0 == Fcb->ReadIdleTicks)
    {
        return FALSE;
    }

    return (Fcb->ReadIdleTicks * 100) < (total * READ_AHEAD_ADAPT_GREEDY_IDLE_PERCENT);
}

static struct
{
    KSPIN_LOCK Lock;
    ULONG64 InFlightBytes;
    ULONG64 VirtualTime;
    ULONG InFlightFetches;
    LIST_ENTRY Held;
    LIST_ENTRY Waiting;
} ReadFair;

VOID BlorgReadInit(VOID)
{
    KeInitializeSpinLock(&ReadFair.Lock);
    ReadFair.InFlightBytes = 0;
    ReadFair.VirtualTime = 0;
    ReadFair.InFlightFetches = 0;
    InitializeListHead(&ReadFair.Held);
    InitializeListHead(&ReadFair.Waiting);
}

ULONG BlorgReadFetchesInFlight(VOID)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    const ULONG fetches = ReadFair.InFlightFetches;

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    return fetches;
}

static IO_WORKITEM_ROUTINE ReadFairWorker;
static IO_WORKITEM_ROUTINE ReadRefetchWorker;

static PNON_PAGED_NODE ReadFairNode(PIRP Irp)
{
    return CONTAINING_RECORD(IoGetCurrentIrpStackLocation(Irp)->FileObject->SectionObjectPointer,
        NON_PAGED_NODE, SectionObjectPointers);
}

static BOOLEAN ReadFairMustHold(PNON_PAGED_NODE Node, BOOLEAN MayHold)
{
    const ULONG64 budget = global.ReadFairBudget;
    const BOOLEAN overBudget = MayHold && (0 != budget) && (ReadFair.InFlightBytes >= budget) && (0 != Node->ReadFetchesInFlight);

    return overBudget || ReadFair.InFlightFetches >= READ_FAIR_MAX_FETCHES;
}

static NTSTATUS ReadFairAdmit(PIRP Irp, BOOLEAN MayHold)
{
    PNON_PAGED_NODE node = ReadFairNode(Irp);
    const ULONG length = IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length;

    PIO_WORKITEM workItem = NULL;

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    BOOLEAN hold = ReadFairMustHold(node, MayHold);

    if (hold)
    {
        KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

        workItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

        if (!workItem)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

        hold = ReadFairMustHold(node, MayHold);
    }

    const ULONG64 start = (node->ReadFinishTag > ReadFair.VirtualTime) ? node->ReadFinishTag : ReadFair.VirtualTime;
    node->ReadFinishTag = start + length;

    if (hold)
    {
        Irp->Tail.Overlay.DriverContext[1] = C_CAST(PVOID, C_CAST(ULONG_PTR, start));
        Irp->Tail.Overlay.DriverContext[2] = workItem;
        InsertTailList(MayHold ? &ReadFair.Held : &ReadFair.Waiting, &Irp->Tail.Overlay.ListEntry);
    }
    else
    {
        ReadFair.VirtualTime = start;
        ReadFair.InFlightBytes += length;
        ReadFair.InFlightFetches++;
        node->ReadFetchesInFlight++;
        BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);
    }

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    if (hold)
    {
        if (MayHold)
        {
            BLORGFS_STAT_INC(ReadsHeld);
        }

        return STATUS_PENDING;
    }

    if (workItem)
    {
        IoFreeWorkItem(workItem);
    }

    return STATUS_SUCCESS;
}

static VOID ReadFairAdmitHeld(PLIST_ENTRY Released)
{
    while (ReadFair.InFlightFetches < READ_FAIR_MAX_FETCHES)
    {
        PIRP next = NULL;
        ULONG64 nextStart = MAXULONG64;

        if (!IsListEmpty(&ReadFair.Waiting))
        {
            next = CONTAINING_RECORD(ReadFair.Waiting.Flink, IRP, Tail.Overlay.ListEntry);
            nextStart = C_CAST(ULONG64, C_CAST(ULONG_PTR, next->Tail.Overlay.DriverContext[1]));
        }
        else
        {
            const BOOLEAN room = ReadFair.InFlightBytes < global.ReadFairBudget;

            for (PLIST_ENTRY entry = ReadFair.Held.Flink; entry != &ReadFair.Held; entry = entry->Flink)
            {
                PIRP held = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
                const ULONG64 start = C_CAST(ULONG64, C_CAST(ULONG_PTR, held->Tail.Overlay.DriverContext[1]));

                if (start < nextStart && (room || 0 == ReadFairNode(held)->ReadFetchesInFlight))
                {
                    next = held;
                    nextStart = start;
                }
            }
        }

        if (!next)
        {
            break;
        }

        RemoveEntryList(&next->Tail.Overlay.ListEntry);

        if (nextStart > ReadFair.VirtualTime)
        {
            ReadFair.VirtualTime = nextStart;
        }
        ReadFair.InFlightBytes += IoGetCurrentIrpStackLocation(next)->Parameters.Read.Length;
        ReadFair.InFlightFetches++;
        ReadFairNode(next)->ReadFetchesInFlight++;
        BlorgSetIrpContextFlag(next, IRP_CONTEXT_FLAG_FETCH_ADMITTED);

        InsertTailList(Released, &next->Tail.Overlay.ListEntry);
    }
}

static VOID ReadFairIssueHeld(PLIST_ENTRY Released)
{
    while (!IsListEmpty(Released))
    {
        PIRP held = CONTAINING_RECORD(RemoveHeadList(Released), IRP, Tail.Overlay.ListEntry);

        IoQueueWorkItem(C_CAST(PIO_WORKITEM, held->Tail.Overlay.DriverContext[2]), ReadFairWorker, DelayedWorkQueue, held);
    }
}

static VOID ReadFairSettle(PIRP Irp)
{
    if (!BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        return;
    }

    BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);

    LIST_ENTRY released;
    InitializeListHead(&released);

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    PNON_PAGED_NODE node = ReadFairNode(Irp);

    ReadFair.InFlightBytes -= IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length;
    ReadFair.InFlightFetches--;
    node->ReadFetchesInFlight--;

    ReadFairAdmitHeld(&released);

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    ReadFairIssueHeld(&released);
}

static ULONG ReadFairReserve(ULONG Fetches)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    const ULONG room = (ReadFair.InFlightFetches < READ_FAIR_MAX_FETCHES) ? READ_FAIR_MAX_FETCHES - ReadFair.InFlightFetches : 0;
    const ULONG reserved = min(Fetches, room);

    ReadFair.InFlightFetches += reserved;

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    return reserved;
}

static VOID ReadFairGiveBack(ULONG Fetches)
{
    if (0 == Fetches)
    {
        return;
    }

    LIST_ENTRY released;
    InitializeListHead(&released);

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    ReadFair.InFlightFetches -= Fetches;

    ReadFairAdmitHeld(&released);

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    ReadFairIssueHeld(&released);
}

static VOID ReadAdaptGranularity(FCB* Fcb, PFILE_OBJECT FileObject)
{
    PCCB ccb = FileObject->FsContext2;

    if (0 == global.ReadAheadGranularity || 0 == ccb->ReadAheadGranularity ||
        !global.ReadAheadAdapt)
    {
        return;
    }

    const ULONG current = ccb->ReadAheadGranularity;

    ULONG64 window = C_CAST(ULONG64, current) * READ_AHEAD_ADAPT_WINDOW_GRANULES;

    if (window < READ_AHEAD_ADAPT_WINDOW_FLOOR)
    {
        window = READ_AHEAD_ADAPT_WINDOW_FLOOR;
    }

    if (Fcb->ReadAheadConsumedBytes < window)
    {
        return;
    }

    const ULONG64 consumed = Fcb->ReadAheadConsumedBytes;
    const ULONG64 fetched = Fcb->ReadAheadFetchedBytes;
    const ULONG honoured = Fcb->ReadMaxPagingBytes;

    const BOOLEAN greedy = global.ReadAheadSlackGrowth &&
                           BlorgReadFetchesInFlight() < READ_AHEAD_ADAPT_QUIET_DEPTH &&
                           ReadIsGreedy(Fcb);

    Fcb->ReadAheadConsumedBytes = 0;
    Fcb->ReadAheadFetchedBytes = 0;
    Fcb->ReadMaxPagingBytes = 0;
    Fcb->ReadIdleTicks = 0;
    Fcb->ReadBusyTicks = 0;

    BLORGFS_STAT_INC(ReadAdaptWindows);
    BLORGFS_STAT_ADD(ReadAdaptWindowConsumed, consumed);
    BLORGFS_STAT_ADD(ReadAdaptWindowFetched, fetched);

    const ULONG64 lead = C_CAST(ULONG64, current) * READ_AHEAD_ADAPT_LEAD_GRANULES;

    LONG vote = 0;

    if (fetched > (consumed * READ_AHEAD_ADAPT_WASTE_RATIO) + lead)
    {
        vote = 1;
    }
    else if (greedy && honoured >= current &&
        ReadCurrentStreak(Fcb) >= READ_AHEAD_ADAPT_GROW_STREAK)
    {
        vote = -1;
    }

    if (vote > 0)
    {
        BLORGFS_STAT_INC(ReadAdaptVotesShrink);
    }
    else if (vote < 0)
    {
        BLORGFS_STAT_INC(ReadAdaptVotesGrow);
    }

    if (0 == vote)
    {
        ccb->ReadAheadAgreement = 0;
        return;
    }

    ccb->ReadAheadAgreement = (ccb->ReadAheadAgreement * vote > 0)
        ? (ccb->ReadAheadAgreement + vote)
        : vote;

    if (ccb->ReadAheadAgreement > -READ_AHEAD_ADAPT_AGREEMENT &&
        ccb->ReadAheadAgreement < READ_AHEAD_ADAPT_AGREEMENT)
    {
        return;
    }

    ccb->ReadAheadAgreement = 0;

    const ULONG ceiling = (global.ReadAheadGranularity > global.ReadAheadMaxGranularity)
        ? global.ReadAheadGranularity
        : global.ReadAheadMaxGranularity;

    const ULONG next = (vote > 0)
        ? ((current > PAGE_SIZE) ? (current / 2) : PAGE_SIZE)
        : ((current < ceiling) ? (current * 2) : ceiling);

    if (next == current)
    {
        return;
    }

    ccb->ReadAheadGranularity = next;

    CcSetReadAheadGranularity(FileObject, next);

    if (next < current)
    {
        BLORGFS_STAT_INC(ReadAheadShrinks);
    }
    else
    {
        BLORGFS_STAT_INC(ReadAheadGrows);
    }
}

static VOID ReadRecordUserLatency(FCB* Fcb, LONG64 ArrivedQpc)
{
    if (0 == ArrivedQpc)
    {
        return;
    }

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (!statsBlock)
    {
        return;
    }

    const LONG64 completedQpc = BlorgStatisticsNow();

    statsBlock->UserReadSamples++;

    BlorgStatisticsRecordLatency(
        &statsBlock->UserReadLatencySumUs,
        &statsBlock->UserReadLatencyMaxUs,
        statsBlock->UserReadLatencyBuckets,
        completedQpc - ArrivedQpc);

    if (Fcb)
    {
        const LONG64 lastEnd = Fcb->ReadIdleLastEndQpc;

        if (0 != lastEnd && ArrivedQpc > lastEnd)
        {
            statsBlock->ReadIdleSamples++;

            BlorgStatisticsRecordLatency(
                &statsBlock->ReadIdleSumUs,
                &statsBlock->ReadIdleMaxUs,
                statsBlock->ReadIdleBuckets,
                ArrivedQpc - lastEnd);

            Fcb->ReadIdleTicks += C_CAST(ULONG64, ArrivedQpc - lastEnd);
        }

        Fcb->ReadBusyTicks += C_CAST(ULONG64, completedQpc - ArrivedQpc);
        Fcb->ReadIdleLastEndQpc = completedQpc;
    }
}

BOOLEAN BlorgFastIoRead(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    PVOID Buffer,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject)
{
    const LONG64 arrivedQpc = BlorgStatisticsNow();

    const BOOLEAN handled = FsRtlCopyRead(
        FileObject, FileOffset, Length, Wait, LockKey, Buffer, IoStatus, DeviceObject);

    if (handled)
    {
        PFCB fcb = FileObject->FsContext;

        if (fcb && BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(fcb))
        {
            fcb = NULL;
        }

        ReadRecordUserLatency(fcb, arrivedQpc);

        if (fcb)
        {
            fcb->ReadAheadConsumedBytes += IoStatus->Information;
            ReadAdaptGranularity(fcb, FileObject);
        }
    }

    return handled;
}

static VOID ReadSucceeded(PIRP Irp, LONG64 ArrivedQpc)
{
    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        BLORGFS_STAT_INC(UserFileReads);
        BLORGFS_STAT_ADD(UserFileReadBytes, Irp->IoStatus.Information);

        PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

        if (BooleanFlagOn(irpSp->FileObject->Flags, FO_SYNCHRONOUS_IO))
        {
            irpSp->FileObject->CurrentByteOffset.QuadPart =
                irpSp->Parameters.Read.ByteOffset.QuadPart + Irp->IoStatus.Information;
        }

        SetFlag(irpSp->FileObject->Flags, FO_FILE_FAST_IO_READ);
    }

    ReadRecordUserLatency(NULL, ArrivedQpc);

    BlorgCompleteRequest(Irp, STATUS_SUCCESS, IO_DISK_INCREMENT);
}

// No %wZ here: this runs at DISPATCH_LEVEL.
static VOID ReadComplete(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
{
    PIRP irp = CallerContext;

    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[3]));

    LONG64 issueQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[2]));

    ReadFairSettle(irp);

    if (!NT_SUCCESS(Status))
    {
        BLORGFS_PRINT("ReadComplete: http read failed: %8lx\n", Status);
        BLORGFS_STAT_INC(FetchesFailed);
        ReadRecordUserLatency(NULL, arrivedQpc);
        BlorgCompleteRequest(irp, Status, IO_DISK_INCREMENT);
        return;
    }

    if (FileBuffer->BodyBuffer)
    {
        PVOID target = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

        if (!target)
        {
            BlorgFreeHttpFile(FileBuffer);
            BLORGFS_STAT_INC(FetchesFailed);
            ReadRecordUserLatency(NULL, arrivedQpc);
            BlorgCompleteRequest(irp, STATUS_INSUFFICIENT_RESOURCES, IO_DISK_INCREMENT);
            return;
        }

        RtlCopyMemory(target, FileBuffer->BodyBuffer, FileBuffer->BodyBufferSize);
    }

    irp->IoStatus.Information = FileBuffer->BodyBufferSize;

    BLORGFS_STAT_INC(FetchesCompleted);
    BLORGFS_STAT_ADD(FetchBytes, FileBuffer->BodyBufferSize);

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (statsBlock && issueQpc)
    {
        const LONG64 elapsedQpc = BlorgStatisticsNow() - issueQpc;

        BlorgStatisticsRecordLatency(
            &statsBlock->FetchLatencySumUs,
            &statsBlock->FetchLatencyMaxUs,
            statsBlock->FetchLatencyBuckets,
            elapsedQpc);

        if (BooleanFlagOn(irp->Flags, IRP_PAGING_IO))
        {
            const BOOLEAN speculative = BooleanFlagOn(
                C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[0]),
                IRP_CONTEXT_FLAG_SPECULATIVE_READ);

            BlorgStatisticsRecordLatency(
                speculative ? &statsBlock->SpeculativeLatencySumUs : &statsBlock->DemandLatencySumUs,
                speculative ? &statsBlock->SpeculativeLatencyMaxUs : &statsBlock->DemandLatencyMaxUs,
                NULL,
                elapsedQpc);
        }
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(irp);

    BlorgDiskCacheAdmit(
        ReadFairNode(irp)->DiskCacheFile,
        FileBuffer,
        C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart),
        C_CAST(ULONG, FileBuffer->BodyBufferSize));

    BlorgFreeHttpFile(FileBuffer);

    ReadSucceeded(irp, arrivedQpc);
}

static VOID ReadDiskComplete(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch)
{
    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[3]));

    ReadFairGiveBack((Fetches > 1) ? Fetches - 1 : 0);

    if (NT_SUCCESS(Status))
    {
        ReadFairSettle(Irp);
        Irp->IoStatus.Information = Valid;
        ReadSucceeded(Irp, arrivedQpc);
        return;
    }

    PIO_WORKITEM workItem = Refetch ? IoAllocateWorkItem(global.FileSystemDeviceObject) : NULL;

    if (!workItem)
    {
        ReadFairSettle(Irp);
        ReadRecordUserLatency(NULL, arrivedQpc);
        BlorgCompleteRequest(Irp, Status, IO_DISK_INCREMENT);
        return;
    }

    Irp->Tail.Overlay.DriverContext[2] = workItem;
    IoQueueWorkItem(workItem, ReadRefetchWorker, DelayedWorkQueue, Irp);
}

typedef struct _READ_FILE_VERSION
{
    LARGE_INTEGER Size;
    ULONG64 ModifiedTime;
} READ_FILE_VERSION;

CHECK_PADDING_BETWEEN(READ_FILE_VERSION, Size, ModifiedTime);
CHECK_PADDING_END(READ_FILE_VERSION, ModifiedTime);

static READ_FILE_VERSION ReadSnapshotFile(PFCB Fcb)
{
    READ_FILE_VERSION version;

    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(Fcb->Header.PagingIoResource, TRUE);
    version.Size = Fcb->Header.FileSize;
    version.ModifiedTime = Fcb->LastModifiedTime;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);
    KeLeaveCriticalRegion();

    return version;
}

static NTSTATUS ReadTrimToFileSize(LARGE_INTEGER FileSize, LARGE_INTEGER StartingByte, ULONG BytesLength, PIRP Irp, PULONG RealLengthOut)
{
    if (StartingByte.QuadPart >= FileSize.QuadPart)
    {
        BLORGFS_PRINT("Read beyond file size - file size = %llu, requested starting byte = %llu, requested length = %lu\n",
            FileSize.QuadPart,
            StartingByte.QuadPart,
            BytesLength);

        Irp->IoStatus.Information = 0;
        BLORGFS_STAT_INC(ReadsEndOfFile);
        return STATUS_END_OF_FILE;
    }

    if (StartingByte.QuadPart > MAXLONGLONG - C_CAST(LONGLONG, BytesLength))
    {
        BLORGFS_PRINT("Read end unrepresentable - file size = %llu, requested starting byte = %llu, requested length = %lu\n",
            FileSize.QuadPart,
            StartingByte.QuadPart,
            BytesLength);

        Irp->IoStatus.Information = 0;
        BLORGFS_STAT_INC(ReadsEndOfFile);
        return STATUS_END_OF_FILE;
    }

    if (StartingByte.QuadPart + BytesLength > FileSize.QuadPart)
    {
        BLORGFS_PRINT("Read beyond file size - file size = %llu, requested starting byte = %llu, requested length = %lu\n",
            FileSize.QuadPart,
            StartingByte.QuadPart,
            BytesLength);

        ULONG trimLength = C_CAST(ULONG, (StartingByte.QuadPart + BytesLength) - FileSize.QuadPart);
        *RealLengthOut = BytesLength - trimLength;
    }
    else
    {
        *RealLengthOut = BytesLength;
    }

    return STATUS_SUCCESS;
}

static DISK_CACHE_KEY ReadDiskCacheKey(const FCB* Fcb, const READ_FILE_VERSION* Version)
{
    const DISK_CACHE_KEY key =
    {
        .File = { Fcb->NonPaged->DiskCacheFile[0], Fcb->NonPaged->DiskCacheFile[1] },
        .Size = C_CAST(ULONG64, Version->Size.QuadPart),
        .ModifiedTime = Version->ModifiedTime
    };

    return key;
}

static NTSTATUS ReadIssueFetch(PIRP Irp, PFCB Fcb, LONGLONG StartingByte, ULONG Length)
{
    Irp->Tail.Overlay.DriverContext[2] =
        C_CAST(PVOID, C_CAST(ULONG_PTR, BlorgStatisticsNow()));

    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(UserDiskReads);
    BLORGFS_STAT_INC(NonCachedDiskReads);

    NTSTATUS fetchStatus = ((Length <= READ_BUFFERED_FETCH_MAX) && BlorgDiskCacheLive()) ?
        BlorgHttpGetFile(
            &Fcb->FullPath,
            StartingByte,
            Length,
            ReadComplete,
            Irp) :
        BlorgHttpGetFileMdl(
            &Fcb->FullPath,
            StartingByte,
            Length,
            Irp->MdlAddress,
            ReadComplete,
            Irp);

    if (STATUS_PENDING != fetchStatus)
    {
        BLORGFS_STAT_INC(FetchesFailed);
    }

    return fetchStatus;
}

static BOOLEAN ReadFromDiskCache(PIRP Irp, PFCB Fcb, const DISK_CACHE_KEY* Key, ULONG64 Offset, ULONG Length, ULONG Valid, ULONG Runs)
{
    const ULONG reserved = ReadFairReserve(Runs - 1);
    ULONG fetches = 1 + reserved;

    const BOOLEAN started = BlorgDiskCacheRead(Irp, Key, &Fcb->FullPath, Offset, Length, Valid, &fetches, ReadDiskComplete);

    if (started && (0 != fetches))
    {
        BLORGFS_STAT_INC(UserDiskReads);
        BLORGFS_STAT_INC(NonCachedDiskReads);
    }

    ReadFairGiveBack(started ? reserved - ((fetches > 1) ? fetches - 1 : 0) : reserved);

    return started;
}

static BOOLEAN ReadFromDiskCacheReleased(PIRP Irp, PFCB Fcb, const READ_FILE_VERSION* Version, ULONG Valid)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    const ULONG64 offset = C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart);
    const DISK_CACHE_KEY key = ReadDiskCacheKey(Fcb, Version);
    ULONG runs = 0;

    return BlorgDiskCacheRead(Irp, &key, &Fcb->FullPath, offset, irpSp->Parameters.Read.Length, Valid, &runs, ReadDiskComplete) ||
        ((0 != runs) && ReadFromDiskCache(Irp, Fcb, &key, offset, irpSp->Parameters.Read.Length, Valid, runs));
}

static VOID ReadIssueReleased(PIRP Irp, BOOLEAN FromDiskCache)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFCB fcb = irpSp->FileObject->FsContext;

    IoFreeWorkItem(C_CAST(PIO_WORKITEM, Irp->Tail.Overlay.DriverContext[2]));

    ULONG realLength = 0;
    const READ_FILE_VERSION version = ReadSnapshotFile(fcb);

    NTSTATUS status = ReadTrimToFileSize(
        version.Size, irpSp->Parameters.Read.ByteOffset, irpSp->Parameters.Read.Length, Irp, &realLength);

    if (NT_SUCCESS(status) &&
        !BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        status = ReadFairAdmit(Irp, FALSE);

        if (STATUS_PENDING == status)
        {
            return;
        }
    }

    if (NT_SUCCESS(status))
    {
        if (FromDiskCache && ReadFromDiskCacheReleased(Irp, fcb, &version, realLength))
        {
            return;
        }

        status = ReadIssueFetch(Irp, fcb, irpSp->Parameters.Read.ByteOffset.QuadPart, realLength);
    }

    if (STATUS_PENDING != status)
    {
        ReadFairSettle(Irp);
        BlorgCompleteRequest(Irp, status, IO_DISK_INCREMENT);
    }
}

static VOID ReadFairWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    NT_ASSERT(NULL != Context);

    ReadIssueReleased(Context, TRUE);
}

static VOID ReadRefetchWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    NT_ASSERT(NULL != Context);

    ReadIssueReleased(Context, FALSE);
}

NTSTATUS BlorgVolumeRead(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    BLORGFS_PRINT("BlorgVolumeRead...\n");
    BLORGFS_PRINT(" Irp                    = %p\n", Irp);
    BLORGFS_PRINT(" ->ByteCount           = %8lx\n", IrpSp->Parameters.Read.Length);
    BLORGFS_PRINT(" ->ByteOffset.Quadpart = %llx\n", IrpSp->Parameters.Read.ByteOffset.QuadPart);

    ULONG bytesLength = IrpSp->Parameters.Read.Length;
    ULONG realLength = bytesLength;
    LARGE_INTEGER startingByte = IrpSp->Parameters.Read.ByteOffset;

    if (0 == bytesLength)
    {
        Irp->IoStatus.Information = 0;
        return STATUS_SUCCESS;
    }

    if (startingByte.QuadPart < 0)
    {
        BLORGFS_PRINT("BlorgVolumeRead: negative byte offset %lld\n", startingByte.QuadPart);

        Irp->IoStatus.Information = 0;
        return STATUS_INVALID_PARAMETER;
    }

    PFCB fcb = IrpSp->FileObject->FsContext;

    switch (GET_NODE_TYPE(fcb))
    {
        case BLORGFS_FCB_SIGNATURE:
        {
            break;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            return STATUS_INVALID_PARAMETER;
        }
        default:
        {
            BLORGFS_PRINT("BlorgVolumeRead: Invalid node type\n");
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO) &&
        BooleanFlagOn(Irp->Flags, IRP_NOCACHE) &&
        IrpSp->FileObject->SectionObjectPointer->DataSectionObject)
    {
        IO_STATUS_BLOCK ioStatus = { 0 };

        CcFlushCache(IrpSp->FileObject->SectionObjectPointer,
            &startingByte,
            bytesLength,
            &ioStatus);

        if (!NT_SUCCESS(ioStatus.Status))
        {
            return ioStatus.Status;
        }
    }

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        result = FsRtlCheckOplock(&fcb->Header.Oplock,
            Irp,
            NULL,
            BlorgOplockComplete,
            BlorgOplockPrePostIrp);

        if (STATUS_SUCCESS != result)
        {
            return result;
        }

        fcb->Header.IsFastIoPossible = FsRtlOplockIsFastIoPossible(&fcb->Header.Oplock);

        if (!FsRtlCheckLockForReadAccess(&fcb->FileLock, Irp))
        {
            return STATUS_FILE_LOCK_CONFLICT;
        }
    }

    if (BooleanFlagOn(Irp->Flags, IRP_NOCACHE))
    {
        BLORGFS_PRINT("Non cached read.\n");

        const READ_FILE_VERSION version = ReadSnapshotFile(fcb);
        NTSTATUS trimStatus = ReadTrimToFileSize(version.Size, startingByte, bytesLength, Irp, &realLength);

        if (STATUS_END_OF_FILE == trimStatus)
        {
            return STATUS_END_OF_FILE;
        }

        BOOLEAN alreadyInFsp =
            BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_IN_FSP);

        if (!alreadyInFsp)
        {
            BLORGFS_STAT_INC(NonCachedReads);
            BLORGFS_STAT_ADD(NonCachedReadBytes, realLength);
        }

        if (!alreadyInFsp && PASSIVE_LEVEL != KeGetCurrentIrql())
        {
            BLORGFS_PRINT("BlorgVolumeRead: Enqueue to Fsp\n");
            BLORGFS_STAT_INC(ReadsPosted);
            return BlorgFsdPostRequest(Irp, IrpSp);
        }

        BOOLEAN speculative = FALSE;

        if (BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
        {
            BLORGFS_STAT_INC(ReadsPagingInline);

            if (BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]),
                    IRP_CONTEXT_FLAG_SPECULATIVE_READ))
            {
                BLORGFS_STAT_INC(ReadsSpeculative);
                speculative = TRUE;
            }
            else
            {
                BLORGFS_STAT_INC(ReadsDemand);
            }

            if (ReadIsSequential(fcb, C_CAST(ULONG64, startingByte.QuadPart)))
            {
                BLORGFS_STAT_INC(ReadsSequential);
            }

            ReadTrackStream(fcb, C_CAST(ULONG64, startingByte.QuadPart), realLength);

            fcb->ReadAheadFetchedBytes += realLength;

            if (realLength > fcb->ReadMaxPagingBytes)
            {
                fcb->ReadMaxPagingBytes = realLength;
            }
        }
        else
        {
            NTSTATUS lockStatus = BlorgLockUserBuffer(Irp, IoWriteAccess, bytesLength);

            if (!NT_SUCCESS(lockStatus))
            {
                return lockStatus;
            }
        }

        const DISK_CACHE_KEY cacheKey = ReadDiskCacheKey(fcb, &version);

        IoMarkIrpPending(Irp);

        ULONG runs = 0;

        if (BlorgDiskCacheRead(Irp, &cacheKey, &fcb->FullPath, C_CAST(ULONG64, startingByte.QuadPart), bytesLength, realLength, &runs, ReadDiskComplete))
        {
            return STATUS_PENDING;
        }

        NTSTATUS admitStatus = ReadFairAdmit(Irp, speculative);

        if (STATUS_SUCCESS != admitStatus)
        {
            return admitStatus;
        }

        if (0 != runs && ReadFromDiskCache(Irp, fcb, &cacheKey, C_CAST(ULONG64, startingByte.QuadPart), bytesLength, realLength, runs))
        {
            return STATUS_PENDING;
        }

        NTSTATUS fetchStatus = ReadIssueFetch(Irp, fcb, startingByte.QuadPart, realLength);

        if (STATUS_PENDING != fetchStatus)
        {
            ReadFairSettle(Irp);
        }

        return fetchStatus;
    }

    else
    {
        if (!IrpSp->FileObject->PrivateCacheMap)
        {
            BLORGFS_PRINT("Initialize cache mapping.\n");

            CcInitializeCacheMap(IrpSp->FileObject, C_CAST(PCC_FILE_SIZES, &fcb->Header.AllocationSize), FALSE, &global.CacheManagerCallbacks, fcb);

            if (0 != global.ReadAheadGranularity)
            {
                PCCB ccb = IrpSp->FileObject->FsContext2;

                CcSetReadAheadGranularity(IrpSp->FileObject, global.ReadAheadGranularity);
                ccb->ReadAheadGranularity = global.ReadAheadGranularity;
                fcb->ReadAheadFetchedBytes = 0;
                fcb->ReadAheadConsumedBytes = 0;
            }
        }

        NTSTATUS trimStatus = ReadTrimToFileSize(fcb->Header.FileSize, startingByte, bytesLength, Irp, &realLength);

        if (STATUS_END_OF_FILE == trimStatus)
        {
            return STATUS_END_OF_FILE;
        }

        BLORGFS_PRINT("Cached read.\n");

        if (!FlagOn(IrpSp->MinorFunction, IRP_MN_MDL))
        {
            PVOID systemBuffer = (!Irp->MdlAddress) ? Irp->UserBuffer : MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

            if (!systemBuffer)
            {
               return STATUS_INSUFFICIENT_RESOURCES;
            }

            __try
            {
                if (!CcCopyReadEx(IrpSp->FileObject,
                    &startingByte,
                    realLength,
                    BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_WAIT),
                    systemBuffer,
                    &Irp->IoStatus,
                    Irp->Tail.Overlay.Thread))
                {
                    BLORGFS_PRINT("Cached Read could not wait\n");
                    return BlorgFsdPostRequest(Irp, IrpSp);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                BLORGFS_PRINT("Cached Read exception: %8lx\n", GetExceptionCode());
                return GetExceptionCode();
            }

            result = Irp->IoStatus.Status;

            NT_ASSERT(NT_SUCCESS(result));
        }
        else
        {
            BLORGFS_PRINT("MDL read.\n");

            __try
            {
                CcMdlRead(IrpSp->FileObject,
                    &startingByte,
                    realLength,
                    &Irp->MdlAddress,
                    &Irp->IoStatus);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                BLORGFS_PRINT("Cached Read exception: %8lx\n", GetExceptionCode());
                return GetExceptionCode();
            }

            result = Irp->IoStatus.Status;
            NT_ASSERT(NT_SUCCESS(result));
        }

        BLORGFS_STAT_INC(ReadsCached);

        fcb->ReadAheadConsumedBytes += realLength;
        ReadAdaptGranularity(fcb, IrpSp->FileObject);
    }

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        BLORGFS_STAT_INC(UserFileReads);
        BLORGFS_STAT_ADD(UserFileReadBytes, Irp->IoStatus.Information);

        if (BooleanFlagOn(IrpSp->FileObject->Flags, FO_SYNCHRONOUS_IO))
        {
            IrpSp->FileObject->CurrentByteOffset.QuadPart = startingByte.QuadPart + Irp->IoStatus.Information;
        }

        if (NT_SUCCESS(result))
        {
            SetFlag(IrpSp->FileObject->Flags, FO_FILE_FAST_IO_READ);
        }
    }

    return result;
}

static PFCB ReadFileFcb(PIO_STACK_LOCATION IrpSp)
{
    PFCB fcb = IrpSp->FileObject ? IrpSp->FileObject->FsContext : NULL;

    if (fcb && BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(fcb))
    {
        fcb = NULL;
    }

    return fcb;
}

NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[3]));

    NTSTATUS result = BlorgVolumeRead(Irp, IrpSp);

    if (STATUS_PENDING != result)
    {
        ReadRecordUserLatency(ReadFileFcb(IrpSp), arrivedQpc);
    }

    return result;
}

NTSTATUS BlorgRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    const BOOLEAN speculative =
        (C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP) == IoGetTopLevelIrp());

    BOOLEAN topLevel = BlorgIsIrpTopLevel(Irp);

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            BlorgSetupIrpContext(Irp, IoIsOperationSynchronous(Irp));

            if (speculative)
            {
                BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_SPECULATIVE_READ);
            }

            const BOOLEAN userRead = !BooleanFlagOn(Irp->Flags, IRP_PAGING_IO);
            const LONG64 arrivedQpc = userRead ? BlorgStatisticsNow() : 0;

            if (userRead)
            {
                Irp->Tail.Overlay.DriverContext[3] = C_CAST(PVOID, C_CAST(ULONG_PTR, arrivedQpc));
            }

            result = BlorgVolumeRead(Irp, irpSp);

            if (STATUS_PENDING != result)
            {
                ReadRecordUserLatency(ReadFileFcb(irpSp), arrivedQpc);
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
