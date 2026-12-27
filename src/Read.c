#include "Driver.h"

static ULONG ReadClaimStream(const FCB* Fcb, ULONG64 Offset)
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

// Unlocked: a lost update costs only detection accuracy.
static BOOLEAN ReadTrackStream(FCB* Fcb, ULONG64 Offset, ULONG Length)
{
    const ULONG index = ReadClaimStream(Fcb, Offset);
    READ_STREAM_TRACKER* stream = &Fcb->Streams[index];
    const BOOLEAN sequential = (Offset == stream->End);

    stream->Streak = sequential ? stream->Streak + 1 : 1;
    stream->End = Offset + Length;

    Fcb->ReadLastStreamIndex = index;

    return sequential;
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

// Not grown because the link is busy: that starves readers with deadlines.

static BOOLEAN ReadIsGreedy(const FCB* Fcb)
{
    const ULONG64 total = Fcb->ReadIdleTicks + Fcb->ReadBusyTicks;

    if (0 == total || 0 == Fcb->ReadIdleTicks)
    {
        return FALSE;
    }

    return (Fcb->ReadIdleTicks * 100) < (total * READ_AHEAD_ADAPT_GREEDY_IDLE_PERCENT);
}

// Start-time fair queueing by bytes; see AGENTS.md.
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
static VOID ReadFairSend(PIRP Irp, ULONG Length);

static PNON_PAGED_NODE ReadFairNode(PIRP Irp)
{
    return CONTAINING_RECORD(IoGetCurrentIrpStackLocation(Irp)->FileObject->SectionObjectPointer,
        NON_PAGED_NODE, SectionObjectPointers);
}

static BOOLEAN ReadFairMustHold(PNON_PAGED_NODE Node, BOOLEAN MayHold)
{
    if (ReadFair.InFlightFetches >= READ_FAIR_MAX_FETCHES)
    {
        return TRUE;
    }

    const ULONG64 budget = global.ReadFairBudget;
    const BOOLEAN overBudget = MayHold && (0 != budget) && (ReadFair.InFlightBytes >= budget);

    return (0 != Node->ReadFetchesInFlight) && (overBudget || ReadFair.InFlightFetches >= global.ReadFairFetches);
}

static VOID ReadFairCharge(PIRP Irp, PNON_PAGED_NODE Node)
{
    BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);

    ReadFair.InFlightBytes += IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length;
    ReadFair.InFlightFetches++;
    Node->ReadFetchesInFlight++;
}

// DriverContext[1], [2] and IoStatus.Information hold its tag, work item and
// length until it is released.
static NTSTATUS ReadFairAdmit(PIRP Irp, ULONG Valid, BOOLEAN MayHold)
{
    NT_ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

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
        Irp->IoStatus.Information = Valid;

        if (!MayHold && IsListEmpty(&node->ReadWaiting))
        {
            InsertTailList(&ReadFair.Waiting, &node->ReadWaitingLink);
        }

        InsertTailList(MayHold ? &ReadFair.Held : &node->ReadWaiting, &Irp->Tail.Overlay.ListEntry);
    }
    else
    {
        ReadFair.VirtualTime = start;
        ReadFairCharge(Irp, node);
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
    for (;;)
    {
        PIRP next = NULL;
        PNON_PAGED_NODE nextWaiting = NULL;
        ULONG64 nextStart = MAXULONG64;

        for (PLIST_ENTRY entry = ReadFair.Waiting.Flink; entry != &ReadFair.Waiting; entry = entry->Flink)
        {
            PNON_PAGED_NODE node = CONTAINING_RECORD(entry, NON_PAGED_NODE, ReadWaitingLink);
            PIRP waiting = CONTAINING_RECORD(node->ReadWaiting.Flink, IRP, Tail.Overlay.ListEntry);
            const ULONG64 start = C_CAST(ULONG64, C_CAST(ULONG_PTR, waiting->Tail.Overlay.DriverContext[1]));

            if (start < nextStart && !ReadFairMustHold(node, FALSE))
            {
                next = waiting;
                nextWaiting = node;
                nextStart = start;
            }
        }

        for (PLIST_ENTRY entry = ReadFair.Held.Flink; entry != &ReadFair.Held; entry = entry->Flink)
        {
            PIRP held = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
            const ULONG64 start = C_CAST(ULONG64, C_CAST(ULONG_PTR, held->Tail.Overlay.DriverContext[1]));

            if (start < nextStart && !ReadFairMustHold(ReadFairNode(held), TRUE))
            {
                next = held;
                nextWaiting = NULL;
                nextStart = start;
            }
        }

        if (!next)
        {
            break;
        }

        RemoveEntryList(&next->Tail.Overlay.ListEntry);

        if (nextWaiting && IsListEmpty(&nextWaiting->ReadWaiting))
        {
            RemoveEntryList(&nextWaiting->ReadWaitingLink);
        }

        if (nextStart > ReadFair.VirtualTime)
        {
            ReadFair.VirtualTime = nextStart;
        }
        ReadFairCharge(next, ReadFairNode(next));

        InsertTailList(Released, &next->Tail.Overlay.ListEntry);
    }
}

// A send that fails at once comes back here, once for every read held.
#define READ_FAIR_SEND_STACK (PAGE_SIZE * 3)

static VOID ReadFairIssueHeld(PLIST_ENTRY Released)
{
    while (!IsListEmpty(Released))
    {
        PIRP held = CONTAINING_RECORD(RemoveHeadList(Released), IRP, Tail.Overlay.ListEntry);
        PIO_WORKITEM workItem = C_CAST(PIO_WORKITEM, held->Tail.Overlay.DriverContext[2]);

        if (BlorgDiskCacheLive() || IoGetRemainingStackSize() < READ_FAIR_SEND_STACK)
        {
            IoQueueWorkItem(workItem, ReadFairWorker, DelayedWorkQueue, held);
            continue;
        }

        const ULONG valid = C_CAST(ULONG, held->IoStatus.Information);

        IoFreeWorkItem(workItem);
        held->IoStatus.Information = 0;
        ReadFairSend(held, valid);
    }
}

static VOID ReadFairRelease(PNON_PAGED_NODE Node, ULONG Fetches, ULONG Bytes)
{
    LIST_ENTRY released;
    InitializeListHead(&released);

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    ReadFair.InFlightBytes -= Bytes;
    ReadFair.InFlightFetches -= Fetches;

    if (Node)
    {
        Node->ReadFetchesInFlight -= Fetches;
    }

    ReadFairAdmitHeld(&released);

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    ReadFairIssueHeld(&released);
}

static VOID ReadFairSettle(PIRP Irp)
{
    if (BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);
        ReadFairRelease(ReadFairNode(Irp), 1, IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length);
    }
}

static ULONG ReadFairReserve(ULONG Fetches)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    const ULONG room = (ReadFair.InFlightFetches < global.ReadFairFetches) ? global.ReadFairFetches - ReadFair.InFlightFetches : 0;
    const ULONG reserved = min(Fetches, room);

    ReadFair.InFlightFetches += reserved;

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    return reserved;
}

static VOID ReadFairGiveBack(ULONG Fetches)
{
    if (0 != Fetches)
    {
        ReadFairRelease(NULL, Fetches, 0);
    }
}

// Cc goes on using the map of a closed handle's read, so the last user tears it
// down.
static BOOLEAN ReadAcquireCacheMap(PFILE_OBJECT FileObject)
{
    PCCB ccb = FileObject->FsContext2;

    ExAcquirePushLockExclusive(&ccb->CacheMapLock);

    const BOOLEAN acquired = !ccb->CleanedUp;

    if (acquired)
    {
        ccb->CacheMapUses++;
    }

    ExReleasePushLockExclusive(&ccb->CacheMapLock);

    return acquired;
}

static VOID ReadUninitializeCacheMap(PFILE_OBJECT FileObject)
{
    if (FileObject->PrivateCacheMap)
    {
        CcUninitializeCacheMap(FileObject, NULL, NULL);
    }
}

static VOID ReadReleaseCacheMap(PFILE_OBJECT FileObject)
{
    PCCB ccb = FileObject->FsContext2;

    ExAcquirePushLockExclusive(&ccb->CacheMapLock);

    ccb->CacheMapUses--;
    const BOOLEAN last = ccb->CleanedUp && 0 == ccb->CacheMapUses;

    ExReleasePushLockExclusive(&ccb->CacheMapLock);

    if (last)
    {
        ReadUninitializeCacheMap(FileObject);
        InterlockedDecrement(&C_CAST(PFCB, FileObject->FsContext)->ClosedReaders);
    }
}

VOID BlorgReadCloseCacheMap(PFILE_OBJECT FileObject)
{
    PCCB ccb = FileObject->FsContext2;

    ExAcquirePushLockExclusive(&ccb->CacheMapLock);

    ccb->CleanedUp = TRUE;
    const BOOLEAN unused = (0 == ccb->CacheMapUses);

    if (!unused)
    {
        InterlockedIncrement(&C_CAST(PFCB, FileObject->FsContext)->ClosedReaders);
    }

    ExReleasePushLockExclusive(&ccb->CacheMapLock);

    if (unused)
    {
        ReadUninitializeCacheMap(FileObject);
    }
}

static BOOLEAN ReadSetGranularity(PFILE_OBJECT FileObject, ULONG Granularity)
{
    if (!FileObject->PrivateCacheMap)
    {
        return FALSE;
    }

    CcSetReadAheadGranularity(FileObject, Granularity);
    C_CAST(PCCB, FileObject->FsContext2)->ReadAheadGranularity = Granularity;

    return TRUE;
}

// Waste is tested first, or a bursty reader keeps a grown granule.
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

    if (next == current || !ReadSetGranularity(FileObject, next))
    {
        return;
    }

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

static PFCB ReadFileFcb(const FILE_OBJECT* FileObject)
{
    PFCB fcb = FileObject ? FileObject->FsContext : NULL;

    return (fcb && BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(fcb)) ? fcb : NULL;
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
    PFCB fcb = ReadFileFcb(FileObject);
    BOOLEAN handled = FALSE;

    if (!fcb)
    {
        return FALSE;
    }

    FsRtlEnterFileSystem();

    if (ReadAcquireCacheMap(FileObject))
    {
        handled = FsRtlCopyRead(
            FileObject, FileOffset, Length, Wait, LockKey, Buffer, IoStatus, DeviceObject);

        if (handled)
        {
            ReadRecordUserLatency(fcb, arrivedQpc);
            fcb->ReadAheadConsumedBytes += IoStatus->Information;
            ReadAdaptGranularity(fcb, FileObject);
        }

        ReadReleaseCacheMap(FileObject);
    }

    FsRtlExitFileSystem();

    return handled;
}

static VOID ReadNoteUserRead(PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fileObject = irpSp->FileObject;

    BLORGFS_STAT_INC(UserFileReads);
    BLORGFS_STAT_ADD(UserFileReadBytes, Irp->IoStatus.Information);

    if (BooleanFlagOn(fileObject->Flags, FO_SYNCHRONOUS_IO))
    {
        fileObject->CurrentByteOffset.QuadPart =
            irpSp->Parameters.Read.ByteOffset.QuadPart + Irp->IoStatus.Information;
    }
}

static VOID ReadSucceeded(PIRP Irp, LONG64 ArrivedQpc)
{
    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        ReadNoteUserRead(Irp);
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

// Read together: two fields read apart could name two versions.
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

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquireResourceSharedLite(Fcb->Header.PagingIoResource, TRUE);
    version.Size = Fcb->Header.FileSize;
    version.ModifiedTime = Fcb->LastModifiedTime;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);

    return version;
}

static NTSTATUS ReadTrimToFileSize(LARGE_INTEGER FileSize, LARGE_INTEGER StartingByte, ULONG BytesLength, PIRP Irp, PULONG RealLengthOut)
{
    if (StartingByte.QuadPart >= FileSize.QuadPart ||
        StartingByte.QuadPart > MAXLONGLONG - C_CAST(LONGLONG, BytesLength))
    {
        BLORGFS_PRINT("Read beyond file size - file size = %llu, requested starting byte = %llu, requested length = %lu\n",
            FileSize.QuadPart,
            StartingByte.QuadPart,
            BytesLength);

        Irp->IoStatus.Information = 0;
        BLORGFS_STAT_INC(ReadsEndOfFile);
        return STATUS_END_OF_FILE;
    }

    *RealLengthOut = C_CAST(ULONG, min(C_CAST(LONGLONG, BytesLength), FileSize.QuadPart - StartingByte.QuadPart));

    return STATUS_SUCCESS;
}

static NTSTATUS ReadPrepareFile(PFCB Fcb)
{
    PVOID volatile* published = C_CAST(PVOID volatile*, &Fcb->NonPaged->FileRequest);

    if (ReadPointerAcquire(published))
    {
        return STATUS_SUCCESS;
    }

    PCHAR request;
    const NTSTATUS result = BlorgHttpBuildFileRequest(&Fcb->FullPath, &request);

    if (NT_SUCCESS(result) && InterlockedCompareExchangePointer(published, request, NULL))
    {
        ExFreePool(request);
    }

    return result;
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

static NTSTATUS ReadIssueFetch(PIRP Irp, ULONG Length)
{
    PCSTR fileRequest = ReadFairNode(Irp)->FileRequest;
    const LONGLONG startingByte = IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.ByteOffset.QuadPart;

    NT_ASSERT(BlorgIsIrpMarkedPending(Irp));

    Irp->Tail.Overlay.DriverContext[2] =
        C_CAST(PVOID, C_CAST(ULONG_PTR, BlorgStatisticsNow()));

    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(UserDiskReads);
    BLORGFS_STAT_INC(NonCachedDiskReads);

    NTSTATUS fetchStatus = ((Length <= READ_BUFFERED_FETCH_MAX) && BlorgDiskCacheLive()) ?
        BlorgHttpGetFile(
            fileRequest,
            startingByte,
            Length,
            ReadComplete,
            Irp) :
        BlorgHttpGetFileMdl(
            fileRequest,
            startingByte,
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

    const BOOLEAN started = BlorgDiskCacheRead(Irp, Key, Fcb->NonPaged->FileRequest, Offset, Length, Valid, &fetches, ReadDiskComplete);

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

    return BlorgDiskCacheRead(Irp, &key, Fcb->NonPaged->FileRequest, offset, irpSp->Parameters.Read.Length, Valid, &runs, ReadDiskComplete) ||
        ((0 != runs) && ReadFromDiskCache(Irp, Fcb, &key, offset, irpSp->Parameters.Read.Length, Valid, runs));
}

static VOID ReadFairSend(PIRP Irp, ULONG Length)
{
    const NTSTATUS status = ReadIssueFetch(Irp, Length);

    if (STATUS_PENDING != status)
    {
        ReadFairSettle(Irp);
        BlorgCompleteRequest(Irp, status, IO_DISK_INCREMENT);
    }
}

// Trimmed again: a refresh may have moved the FCB to a new version.
static VOID ReadIssueReleased(PIRP Irp, BOOLEAN FromDiskCache)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFCB fcb = irpSp->FileObject->FsContext;

    IoFreeWorkItem(C_CAST(PIO_WORKITEM, Irp->Tail.Overlay.DriverContext[2]));
    Irp->IoStatus.Information = 0;

    ULONG realLength = 0;

    FsRtlEnterFileSystem();
    const READ_FILE_VERSION version = ReadSnapshotFile(fcb);
    FsRtlExitFileSystem();

    NTSTATUS status = ReadTrimToFileSize(
        version.Size, irpSp->Parameters.Read.ByteOffset, irpSp->Parameters.Read.Length, Irp, &realLength);

    if (NT_SUCCESS(status) &&
        !BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        status = ReadFairAdmit(Irp, realLength, FALSE);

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

        ReadFairSend(Irp, realLength);
        return;
    }

    ReadFairSettle(Irp);
    BlorgCompleteRequest(Irp, status, IO_DISK_INCREMENT);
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

static NTSTATUS ReadUncached(PIRP Irp, PFCB Fcb, const READ_FILE_VERSION* Version, ULONG Valid, BOOLEAN Speculative)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    const ULONG64 offset = C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart);
    const ULONG length = irpSp->Parameters.Read.Length;

    const NTSTATUS requestStatus = ReadPrepareFile(Fcb);

    if (!NT_SUCCESS(requestStatus))
    {
        return requestStatus;
    }

    const DISK_CACHE_KEY cacheKey = ReadDiskCacheKey(Fcb, Version);

    IoMarkIrpPending(Irp);

    ULONG runs = 0;

    if (BlorgDiskCacheRead(Irp, &cacheKey, Fcb->NonPaged->FileRequest, offset, length, Valid, &runs, ReadDiskComplete))
    {
        return STATUS_PENDING;
    }

    const NTSTATUS admitStatus = ReadFairAdmit(Irp, Valid, Speculative);

    if (STATUS_SUCCESS != admitStatus)
    {
        return admitStatus;
    }

    if (0 != runs && ReadFromDiskCache(Irp, Fcb, &cacheKey, offset, length, Valid, runs))
    {
        return STATUS_PENDING;
    }

    const NTSTATUS fetchStatus = ReadIssueFetch(Irp, Valid);

    if (STATUS_PENDING != fetchStatus)
    {
        ReadFairSettle(Irp);
    }

    return fetchStatus;
}

static VOID ReadCachedSucceeded(PIRP Irp, PFCB Fcb, ULONG Length)
{
    BLORGFS_STAT_INC(ReadsCached);

    Fcb->ReadAheadConsumedBytes += Length;
    ReadAdaptGranularity(Fcb, IoGetCurrentIrpStackLocation(Irp)->FileObject);

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        ReadNoteUserRead(Irp);
    }
}

#define READ_ASYNC_TAG 'sArB'

typedef struct _READ_ASYNC
{
    CC_ASYNC_READ_CONTEXT Cc;
    PIRP Irp;
    ULONG Length;
    ULONG Reserved;
} READ_ASYNC, * PREAD_ASYNC;

CHECK_PADDING_BETWEEN(READ_ASYNC, Cc, Irp);
CHECK_PADDING_BETWEEN(READ_ASYNC, Irp, Length);
CHECK_PADDING_END(READ_ASYNC, Reserved);

static BOOLEAN ReadCachedComplete(PVOID Context)
{
    PREAD_ASYNC async = Context;
    PIRP irp = async->Irp;
    PFILE_OBJECT fileObject = IoGetCurrentIrpStackLocation(irp)->FileObject;
    PFCB fcb = fileObject->FsContext;
    const NTSTATUS status = irp->IoStatus.Status;

    FsRtlEnterFileSystem();

    if (NT_SUCCESS(status))
    {
        BLORGFS_STAT_INC(ReadsCachedAsync);
        ReadCachedSucceeded(irp, fcb, async->Length);
    }

    ExFreePool(async);
    ReadReleaseCacheMap(fileObject);

    ReadRecordUserLatency(fcb, C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[3])));
    BlorgCompleteRequest(irp, status, IO_DISK_INCREMENT);

    FsRtlExitFileSystem();

    return TRUE;
}

// Cc leaves the MDL locked, and writes no status when it succeeds (both
// measured).
static NTSTATUS ReadCachedAsync(PIRP Irp, PFILE_OBJECT FileObject, PLARGE_INTEGER Offset, ULONG Length)
{
    NT_ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    const NTSTATUS lockStatus = BlorgLockUserBuffer(Irp, IoWriteAccess, IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length);

    if (!NT_SUCCESS(lockStatus))
    {
        return lockStatus;
    }

    PVOID buffer = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
    PREAD_ASYNC async = buffer ? ExAllocatePoolZero(NonPagedPoolNx, sizeof(READ_ASYNC), READ_ASYNC_TAG) : NULL;

    if (!async)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    async->Cc.CompletionRoutine = ReadCachedComplete;
    async->Cc.Context = async;
    async->Cc.Mdl = Irp->MdlAddress;
    async->Cc.RequestorMode = Irp->RequestorMode;
    async->Irp = Irp;
    async->Length = Length;

    Irp->IoStatus.Status = STATUS_SUCCESS;
    IoMarkIrpPending(Irp);

    BOOLEAN taken = FALSE;
    NTSTATUS result = STATUS_CANT_WAIT;

    __try
    {
        taken = CcAsyncCopyRead(FileObject, Offset, Length, FALSE, buffer, &Irp->IoStatus, Irp->Tail.Overlay.Thread, &async->Cc);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        result = GetExceptionCode();
    }

    if (taken)
    {
        return STATUS_PENDING;
    }

    ExFreePool(async);

    return result;
}

static NTSTATUS ReadCached(PIRP Irp, PIO_STACK_LOCATION IrpSp, PFCB Fcb, ULONG Length)
{
    LARGE_INTEGER startingByte = IrpSp->Parameters.Read.ByteOffset;

    if (!IrpSp->FileObject->PrivateCacheMap)
    {
        BLORGFS_PRINT("Initialize cache mapping.\n");

        __try
        {
            CcInitializeCacheMap(IrpSp->FileObject, C_CAST(PCC_FILE_SIZES, &Fcb->Header.AllocationSize), FALSE, &global.CacheManagerCallbacks, Fcb);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return GetExceptionCode();
        }

        if (0 != global.ReadAheadGranularity && ReadSetGranularity(IrpSp->FileObject, global.ReadAheadGranularity))
        {
            Fcb->ReadAheadFetchedBytes = 0;
            Fcb->ReadAheadConsumedBytes = 0;
        }
    }

    BLORGFS_PRINT("Cached read.\n");

    const ULONG_PTR context = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    const BOOLEAN mayWait = BooleanFlagOn(context, IRP_CONTEXT_FLAG_WAIT) && !BooleanFlagOn(context, IRP_CONTEXT_FLAG_IN_FSP);
    PVOID systemBuffer = (!Irp->MdlAddress) ? Irp->UserBuffer : MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

    if (!systemBuffer)
    {
       return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try
    {
        if (!CcCopyReadEx(IrpSp->FileObject,
            &startingByte,
            Length,
            mayWait,
            systemBuffer,
            &Irp->IoStatus,
            Irp->Tail.Overlay.Thread))
        {
            return ReadCachedAsync(Irp, IrpSp->FileObject, &startingByte, Length);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BLORGFS_PRINT("Cached Read exception: %8lx\n", GetExceptionCode());
        return GetExceptionCode();
    }

    const NTSTATUS result = Irp->IoStatus.Status;
    NT_ASSERT(NT_SUCCESS(result));

    ReadCachedSucceeded(Irp, Fcb, Length);

    return result;
}

static VOID ReadAllowFastIo(PFCB Fcb)
{
    if (FastIoIsPossible == Fcb->Header.IsFastIoPossible ||
        !FsRtlOplockIsFastIoPossible(&Fcb->Header.Oplock) ||
        !ExAcquireResourceSharedLite(Fcb->Header.Resource, FALSE))
    {
        return;
    }

    BlorgUpdateFastIoPossible(C_CAST(PCOMMON_CONTEXT, Fcb));
    ExReleaseResourceLite(Fcb->Header.Resource);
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

    if (FlagOn(IrpSp->MinorFunction, ~IRP_MN_DPC))
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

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
            return STATUS_INVALID_DEVICE_REQUEST;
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

        ReadAllowFastIo(fcb);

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

        if (!NT_SUCCESS(trimStatus))
        {
            return trimStatus;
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
            BLORGFS_PRINT("BlorgVolumeRead: posted, raised IRQL\n");
            BLORGFS_STAT_INC(ReadsPosted);
            return BlorgFsdPostRequest(Irp);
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

            if (ReadTrackStream(fcb, C_CAST(ULONG64, startingByte.QuadPart), realLength))
            {
                BLORGFS_STAT_INC(ReadsSequential);
            }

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

        return ReadUncached(Irp, fcb, &version, realLength, speculative);
    }

    NTSTATUS trimStatus = ReadTrimToFileSize(fcb->Header.FileSize, startingByte, bytesLength, Irp, &realLength);

    if (!NT_SUCCESS(trimStatus))
    {
        return trimStatus;
    }

    if (!ReadAcquireCacheMap(IrpSp->FileObject))
    {
        return STATUS_FILE_CLOSED;
    }

    result = ReadCached(Irp, IrpSp, fcb, realLength);

    if (STATUS_PENDING == result)
    {
        return result;
    }

    ReadReleaseCacheMap(IrpSp->FileObject);

    if (STATUS_CANT_WAIT == result)
    {
        const READ_FILE_VERSION version = ReadSnapshotFile(fcb);

        return ReadUncached(Irp, fcb, &version, realLength, FALSE);
    }

    return result;
}

NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[3]));

    NTSTATUS result = BlorgVolumeRead(Irp, IrpSp);

    if (STATUS_PENDING != result)
    {
        ReadRecordUserLatency(ReadFileFcb(IrpSp->FileObject), arrivedQpc);
    }

    return result;
}

// DriverContext[3] holds the arrival time, [2] the fetch's.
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
                ReadRecordUserLatency(ReadFileFcb(irpSp->FileObject), arrivedQpc);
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
