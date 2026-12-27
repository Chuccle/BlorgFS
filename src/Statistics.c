#include "Driver.h"

#define STATISTICS_TAG 'tSPB'

PBLORGFS_STATISTICS BlorgStatisticsTable = NULL;

static PVOID StatisticsTableAllocation = NULL;
ULONG BlorgStatisticsEntryStride = 0;
ULONG BlorgStatisticsProcessorCount = 0;

static LONG64 StatisticsQpcFrequency = 0;

static LONG64 StatisticsEpochQpc = 0;

static LONG64 StatisticsSlowFetchThresholdQpc = 0;

static PBLORGFS_STATISTICS StatisticsEntry(ULONG Index)
{
    return C_CAST(PBLORGFS_STATISTICS,
        C_CAST(PUCHAR, BlorgStatisticsTable) + (C_CAST(SIZE_T, Index) * BlorgStatisticsEntryStride));
}

LONG64 BlorgStatisticsNow(VOID)
{
    return KeQueryPerformanceCounter(NULL).QuadPart;
}

PBLORGFS_STATISTICS BlorgStatisticsForCurrentProcessor(VOID)
{
    if (!BlorgStatisticsTable)
    {
        return NULL;
    }

    ULONG index = KeGetCurrentProcessorIndex();

    if (index >= BlorgStatisticsProcessorCount)
    {
        return NULL;
    }

    return StatisticsEntry(index);
}

LONG64 BlorgStatisticsFetchesActive(VOID)
{
    ULONG64 issued = 0;
    ULONG64 settled = 0;

    for (ULONG i = 0; i < BlorgStatisticsProcessorCount; ++i)
    {
        const BLORGFS_STATISTICS* entry = StatisticsEntry(i);

        issued += entry->FetchesIssued;
        settled += entry->FetchesCompleted + entry->FetchesFailed;
    }

    return (issued > settled) ? C_CAST(LONG64, issued - settled) : 0;
}

static ULONG64 StatisticsQpcToMicroseconds(LONG64 ElapsedQpc)
{
    if (ElapsedQpc < 0 || 0 == StatisticsQpcFrequency)
    {
        return 0;
    }

    return (C_CAST(ULONG64, ElapsedQpc) * 1000000ULL) / C_CAST(ULONG64, StatisticsQpcFrequency);
}

static ULONG StatisticsLatencyBucket(ULONG64 Microseconds)
{
    ULONG highestBit;

    if (!BitScanReverse64(&highestBit, Microseconds))
    {
        return 0;
    }

    const ULONG bucket = highestBit + 1;

    return (bucket < BLORGFS_STATISTICS_LATENCY_BUCKETS)
        ? bucket
        : (BLORGFS_STATISTICS_LATENCY_BUCKETS - 1);
}

VOID BlorgStatisticsRecordLatency(
    ULONG64* Sum,
    ULONG64* Max,
    ULONG64* Buckets,
    LONG64 ElapsedQpc)
{
    if (ElapsedQpc < 0 || 0 == StatisticsQpcFrequency)
    {
        return;
    }

    ULONG64 microseconds = StatisticsQpcToMicroseconds(ElapsedQpc);

    *Sum += microseconds;

    if (microseconds > *Max)
    {
        *Max = microseconds;
    }

    if (Buckets)
    {
        Buckets[StatisticsLatencyBucket(microseconds)]++;
    }
}

NTSTATUS BlorgStatisticsInitialize(VOID)
{
    ULONG entrySize = C_CAST(ULONG, sizeof(BLORGFS_STATISTICS));
    ULONG stride = (entrySize + 63) & ~C_CAST(ULONG, 63);
    ULONG processors = KeQueryMaximumProcessorCountEx(ALL_PROCESSOR_GROUPS);

    if (0 == processors)
    {
        return STATUS_UNSUCCESSFUL;
    }

    StatisticsTableAllocation = ExAllocatePoolZero(
        NonPagedPoolNx,
        (C_CAST(SIZE_T, stride) * processors) + (BLORGFS_STATISTICS_LINE - 1),
        STATISTICS_TAG);

    if (!StatisticsTableAllocation)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    BlorgStatisticsTable = C_CAST(PBLORGFS_STATISTICS,
        (C_CAST(ULONG_PTR, StatisticsTableAllocation) + (BLORGFS_STATISTICS_LINE - 1)) &
        ~C_CAST(ULONG_PTR, BLORGFS_STATISTICS_LINE - 1));

    BlorgStatisticsEntryStride = stride;
    BlorgStatisticsProcessorCount = processors;

    LARGE_INTEGER frequency;
    StatisticsEpochQpc = KeQueryPerformanceCounter(&frequency).QuadPart;
    StatisticsQpcFrequency = frequency.QuadPart;

    StatisticsSlowFetchThresholdQpc = C_CAST(LONG64,
        (C_CAST(ULONG64, StatisticsQpcFrequency) * BLORGFS_SLOW_FETCH_THRESHOLD_US) / 1000000ULL);

    return STATUS_SUCCESS;
}

VOID BlorgStatisticsCleanup(VOID)
{
    if (StatisticsTableAllocation)
    {
        ExFreePool(StatisticsTableAllocation);
        StatisticsTableAllocation = NULL;
    }

    BlorgStatisticsTable = NULL;
    BlorgStatisticsEntryStride = 0;
    BlorgStatisticsProcessorCount = 0;
}

// Nothing but ULONG64 fields.
C_ASSERT(0 == (sizeof(BLORGFS_STATISTICS) % sizeof(ULONG64)));

// Maxima: summing them would report a latency nothing had.
static const SIZE_T StatisticsMaxFields[] =
{
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchLatencyMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, UserReadLatencyMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, ReadIdleMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, SpeculativeLatencyMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, DemandLatencyMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, HandshakeLatencyMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchPreSendMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchAcquireMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchFreshAcquireMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchSendMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchSendSubmitMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchSendSettleMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchWaitMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchTtfbMaxUs),
    FIELD_OFFSET(BLORGFS_STATISTICS, FetchBodyMaxUs),
};

static BOOLEAN StatisticsFieldIsMax(SIZE_T ByteOffset)
{
    for (SIZE_T i = 0; i < RTL_NUMBER_OF(StatisticsMaxFields); ++i)
    {
        if (StatisticsMaxFields[i] == ByteOffset)
        {
            return TRUE;
        }
    }

    return FALSE;
}

static VOID StatisticsAccumulate(PBLORGFS_STATISTICS Out, const BLORGFS_STATISTICS* Entry)
{
    ULONG64* out = C_CAST(ULONG64*, Out);
    const ULONG64* entry = C_CAST(const ULONG64*, Entry);

    const SIZE_T fields = FIELD_OFFSET(BLORGFS_STATISTICS, SlowFetchSequence) / sizeof(ULONG64);

    for (SIZE_T i = 0; i < fields; ++i)
    {
        if (StatisticsFieldIsMax(i * sizeof(ULONG64)))
        {
            out[i] = (entry[i] > out[i]) ? entry[i] : out[i];
        }
        else
        {
            out[i] += entry[i];
        }
    }
}

VOID BlorgStatisticsQuery(PBLORGFS_STATISTICS_RESPONSE Out)
{
    RtlZeroMemory(Out, sizeof(*Out));

    Out->Version = BLORGFS_STATISTICS_VERSION;

#if DBG
    Out->Flags = BLORGFS_STATS_FLAG_CHECKED_BUILD;
#else
    Out->Flags = 0;
#endif

    if (ReadAcquire(&global.ChangeFeedLive))
    {
        Out->Flags |= BLORGFS_STATS_FLAG_CHANGE_FEED_LIVE;
    }

    Out->SizeOfStruct = C_CAST(ULONG, sizeof(BLORGFS_STATISTICS_RESPONSE));
    Out->ProcessorCount = BlorgStatisticsProcessorCount;
    Out->QpcFrequency = StatisticsQpcFrequency;
    Out->EpochQpc = StatisticsEpochQpc;
    Out->NowQpc = BlorgStatisticsNow();

    for (ULONG i = 0; i < BlorgStatisticsProcessorCount; ++i)
    {
        StatisticsAccumulate(&Out->Totals, StatisticsEntry(i));
    }

    Out->FetchesActive = BlorgStatisticsFetchesActive();

    Out->SlowFetchesSeen = 0;

    ULONG kept = 0;

    for (ULONG cpu = 0; cpu < BlorgStatisticsProcessorCount; ++cpu)
    {
        PBLORGFS_STATISTICS entry = StatisticsEntry(cpu);

        Out->SlowFetchesSeen += entry->SlowFetchSequence;

        for (ULONG i = 0; i < BLORGFS_SLOW_FETCH_PER_CPU; ++i)
        {
            BLORGFS_SLOW_FETCH record;

            const ULONG64 before =
                C_CAST(ULONG64, ReadAcquire64(C_CAST(LONG64 volatile*, &entry->SlowFetches[i].Sequence)));

            record = entry->SlowFetches[i];

            const ULONG64 after =
                C_CAST(ULONG64, ReadNoFence64(C_CAST(LONG64 volatile*, &entry->SlowFetches[i].Sequence)));

            if (0 == before || before != after)
            {
                continue;
            }

            ULONG at = kept;

            while (at > 0 && Out->SlowFetches[at - 1].CompletedQpc > record.CompletedQpc)
            {
                if (at < BLORGFS_SLOW_FETCH_SAMPLES)
                {
                    Out->SlowFetches[at] = Out->SlowFetches[at - 1];
                }

                --at;
            }

            if (at < BLORGFS_SLOW_FETCH_SAMPLES)
            {
                Out->SlowFetches[at] = record;

                if (kept < BLORGFS_SLOW_FETCH_SAMPLES)
                {
                    ++kept;
                }
            }
        }
    }
}

VOID BlorgStatisticsReset(VOID)
{
    for (ULONG i = 0; i < BlorgStatisticsProcessorCount; ++i)
    {
        RtlZeroMemory(StatisticsEntry(i), sizeof(BLORGFS_STATISTICS));
    }

    StatisticsEpochQpc = BlorgStatisticsNow();
}

VOID BlorgStatisticsRecordSlowFetch(
    LONG64 TotalQpc,
    LONG64 AcquireQpc,
    LONG64 SendQpc,
    LONG64 WaitQpc,
    LONG64 TtfbQpc,
    LONG64 BodyQpc,
    ULONG64 Bytes,
    BOOLEAN ConnectionReused)
{
    if (0 == StatisticsSlowFetchThresholdQpc || TotalQpc < StatisticsSlowFetchThresholdQpc)
    {
        return;
    }

    const ULONG64 TotalUs = StatisticsQpcToMicroseconds(TotalQpc);

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (!statsBlock)
    {
        return;
    }

    const ULONG64 sequence = ++statsBlock->SlowFetchSequence;
    PBLORGFS_SLOW_FETCH slot =
        &statsBlock->SlowFetches[(sequence - 1) % BLORGFS_SLOW_FETCH_PER_CPU];

    slot->CompletedQpc = C_CAST(ULONG64, BlorgStatisticsNow());
    slot->TotalUs = TotalUs;
    slot->AcquireUs = StatisticsQpcToMicroseconds(AcquireQpc);
    slot->SendUs = StatisticsQpcToMicroseconds(SendQpc);
    slot->WaitUs = StatisticsQpcToMicroseconds(WaitQpc);
    slot->TtfbUs = StatisticsQpcToMicroseconds(TtfbQpc);
    slot->BodyUs = StatisticsQpcToMicroseconds(BodyQpc);
    slot->Bytes = Bytes;
    slot->FetchesActive = BlorgStatisticsFetchesActive();
    slot->ConnectionReused = ConnectionReused ? 1u : 0u;

    WriteRelease64(C_CAST(LONG64 volatile*, &slot->Sequence), C_CAST(LONG64, sequence));
}

static ULONG StatisticsClampToUlong(ULONG64 Value)
{
    return (Value > MAXULONG) ? MAXULONG : C_CAST(ULONG, Value);
}

static VOID StatisticsFillFat(PFAT_STATISTICS Fat, const BLORGFS_STATISTICS* Entry)
{
    Fat->CreateHits = StatisticsClampToUlong(Entry->CreateHits);
    Fat->SuccessfulCreates = StatisticsClampToUlong(Entry->SuccessfulCreates);
    Fat->FailedCreates = StatisticsClampToUlong(Entry->FailedCreates);
    Fat->NonCachedReads = StatisticsClampToUlong(Entry->NonCachedReads);
    Fat->NonCachedReadBytes = StatisticsClampToUlong(Entry->NonCachedReadBytes);
    Fat->NonCachedWrites = StatisticsClampToUlong(Entry->NonCachedWrites);
    Fat->NonCachedWriteBytes = StatisticsClampToUlong(Entry->NonCachedWriteBytes);
    Fat->NonCachedDiskReads = StatisticsClampToUlong(Entry->NonCachedDiskReads);
    Fat->NonCachedDiskWrites = StatisticsClampToUlong(Entry->NonCachedDiskWrites);
}

NTSTATUS BlorgStatisticsFillFsctlBuffer(
    PVOID OutputBuffer,
    ULONG OutputBufferLength,
    BOOLEAN Extended,
    PULONG BytesReturned)
{
    ULONG headerSize = Extended
        ? C_CAST(ULONG, sizeof(FILESYSTEM_STATISTICS_EX))
        : C_CAST(ULONG, sizeof(FILESYSTEM_STATISTICS));

    ULONG entrySize = headerSize + C_CAST(ULONG, sizeof(FAT_STATISTICS));
    ULONG stride = (entrySize + 63) & ~C_CAST(ULONG, 63);

    *BytesReturned = 0;

    if (OutputBufferLength < stride)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    ULONG processors = BlorgStatisticsProcessorCount;

    if (0 == processors)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    ULONG entriesThatFit = OutputBufferLength / stride;
    ULONG entriesToWrite = (entriesThatFit < processors) ? entriesThatFit : processors;

    RtlZeroMemory(OutputBuffer, C_CAST(SIZE_T, stride) * entriesToWrite);

    for (ULONG i = 0; i < entriesToWrite; ++i)
    {
        PUCHAR entryBase = C_CAST(PUCHAR, OutputBuffer) + (C_CAST(SIZE_T, i) * stride);
        const BLORGFS_STATISTICS* source = StatisticsEntry(i);

        if (Extended)
        {
            PFILESYSTEM_STATISTICS_EX header = C_CAST(PFILESYSTEM_STATISTICS_EX, entryBase);

            header->FileSystemType = FILESYSTEM_STATISTICS_TYPE_FAT;
            header->Version = 1;
            header->SizeOfCompleteStructure = stride;

            header->UserFileReads = source->UserFileReads;
            header->UserFileReadBytes = source->UserFileReadBytes;
            header->UserDiskReads = source->UserDiskReads;
            header->UserFileWrites = source->UserFileWrites;
            header->UserFileWriteBytes = source->UserFileWriteBytes;
            header->UserDiskWrites = source->UserDiskWrites;
            header->MetaDataReads = source->MetaDataReads;
            header->MetaDataReadBytes = source->MetaDataReadBytes;
            header->MetaDataDiskReads = source->MetaDataDiskReads;
            header->MetaDataWrites = source->MetaDataWrites;
            header->MetaDataWriteBytes = source->MetaDataWriteBytes;
            header->MetaDataDiskWrites = source->MetaDataDiskWrites;
        }
        else
        {
            PFILESYSTEM_STATISTICS header = C_CAST(PFILESYSTEM_STATISTICS, entryBase);

            header->FileSystemType = FILESYSTEM_STATISTICS_TYPE_FAT;
            header->Version = 1;
            header->SizeOfCompleteStructure = stride;

            header->UserFileReads = StatisticsClampToUlong(source->UserFileReads);
            header->UserFileReadBytes = StatisticsClampToUlong(source->UserFileReadBytes);
            header->UserDiskReads = StatisticsClampToUlong(source->UserDiskReads);
            header->UserFileWrites = StatisticsClampToUlong(source->UserFileWrites);
            header->UserFileWriteBytes = StatisticsClampToUlong(source->UserFileWriteBytes);
            header->UserDiskWrites = StatisticsClampToUlong(source->UserDiskWrites);
            header->MetaDataReads = StatisticsClampToUlong(source->MetaDataReads);
            header->MetaDataReadBytes = StatisticsClampToUlong(source->MetaDataReadBytes);
            header->MetaDataDiskReads = StatisticsClampToUlong(source->MetaDataDiskReads);
            header->MetaDataWrites = StatisticsClampToUlong(source->MetaDataWrites);
            header->MetaDataWriteBytes = StatisticsClampToUlong(source->MetaDataWriteBytes);
            header->MetaDataDiskWrites = StatisticsClampToUlong(source->MetaDataDiskWrites);
        }

        StatisticsFillFat(C_CAST(PFAT_STATISTICS, entryBase + headerSize), source);
    }

    *BytesReturned = stride * entriesToWrite;

    return (entriesToWrite < processors) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}
