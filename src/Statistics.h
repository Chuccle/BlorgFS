#pragma once

#ifndef BLORGFS_KERNEL_BUILD
#include <windows.h>
#include <winioctl.h>
#endif

#define BLORGFS_FSDO_SYMLINK_STRING L"\\DosDevices\\BlorgFS"
#define BLORGFS_FSDO_USERMODE_PATH  L"\\\\.\\BlorgFS"

// The top bucket must lie above SOCKET_RECEIVE_TIMEOUT_MS.
#define BLORGFS_STATISTICS_LATENCY_BUCKETS 27

#define BLORGFS_STATISTICS_LINE 64

#define BLORGFS_SLOW_FETCH_THRESHOLD_US 250000

#define BLORGFS_SLOW_FETCH_PER_CPU      4
#define BLORGFS_SLOW_FETCH_SAMPLES      16

typedef struct _BLORGFS_SLOW_FETCH
{
    ULONG64 Sequence;

    ULONG64 CompletedQpc;
    ULONG64 TotalUs;
    ULONG64 AcquireUs;
    ULONG64 SendUs;
    ULONG64 WaitUs;
    ULONG64 TtfbUs;
    ULONG64 BodyUs;
    ULONG64 Bytes;

    LONG64  FetchesActive;
    ULONG64 ConnectionReused;
} BLORGFS_SLOW_FETCH, * PBLORGFS_SLOW_FETCH;

typedef struct _BLORGFS_STATISTICS
{
    ULONG64 UserFileReads;
    ULONG64 UserFileReadBytes;
    ULONG64 UserDiskReads;
    ULONG64 UserFileWrites;
    ULONG64 UserFileWriteBytes;
    ULONG64 UserDiskWrites;
    ULONG64 MetaDataReads;
    ULONG64 MetaDataReadBytes;
    ULONG64 MetaDataDiskReads;
    ULONG64 MetaDataWrites;
    ULONG64 MetaDataWriteBytes;
    ULONG64 MetaDataDiskWrites;

    ULONG64 CreateHits;
    ULONG64 SuccessfulCreates;
    ULONG64 FailedCreates;
    ULONG64 NonCachedReads;
    ULONG64 NonCachedReadBytes;
    ULONG64 NonCachedWrites;
    ULONG64 NonCachedWriteBytes;
    ULONG64 NonCachedDiskReads;
    ULONG64 NonCachedDiskWrites;

    ULONG64 ReadsCached;
    ULONG64 ReadsPagingInline;
    ULONG64 ReadsPosted;

    ULONG64 FspPosts;
    ULONG64 FspDispatches;
    ULONG64 ReadsSequential;
    ULONG64 ReadsEndOfFile;

    ULONG64 ReadsSpeculative;
    ULONG64 ReadsDemand;
    ULONG64 ReadsHeld;

    ULONG64 ReadAheadShrinks;
    ULONG64 ReadAheadGrows;

    ULONG64 ReadAdaptWindows;
    ULONG64 ReadAdaptVotesShrink;
    ULONG64 ReadAdaptVotesGrow;
    ULONG64 ReadAdaptWindowConsumed;
    ULONG64 ReadAdaptWindowFetched;

    ULONG64 SpeculativeLatencySumUs;
    ULONG64 SpeculativeLatencyMaxUs;
    ULONG64 DemandLatencySumUs;
    ULONG64 DemandLatencyMaxUs;

    ULONG64 UserReadSamples;
    ULONG64 UserReadLatencySumUs;
    ULONG64 UserReadLatencyMaxUs;
    ULONG64 UserReadLatencyBuckets[BLORGFS_STATISTICS_LATENCY_BUCKETS];

    ULONG64 ReadIdleSamples;
    ULONG64 ReadIdleSumUs;
    ULONG64 ReadIdleMaxUs;
    ULONG64 ReadIdleBuckets[BLORGFS_STATISTICS_LATENCY_BUCKETS];

    ULONG64 FetchesIssued;
    ULONG64 FetchesCompleted;
    ULONG64 FetchesFailed;
    ULONG64 FetchBytes;
    ULONG64 FetchLatencySumUs;
    ULONG64 FetchLatencyMaxUs;
    ULONG64 FetchLatencyBuckets[BLORGFS_STATISTICS_LATENCY_BUCKETS];

    ULONG64 DirInfoRequests;
    ULONG64 DirInfoFailures;
    ULONG64 DirInfoLatencySumUs;
    ULONG64 FileInfoRequests;
    ULONG64 FileInfoFailures;
    ULONG64 FileInfoLatencySumUs;

    ULONG64 PathCacheHits;
    ULONG64 PathCacheMisses;

    ULONG64 ListingCacheHits;
    ULONG64 ListingCacheStaleHits;
    ULONG64 ListingCacheMisses;
    ULONG64 ListingRefreshes;
    ULONG64 ListingsPrefetched;

    ULONG64 FcbRefreshes;
    ULONG64 FcbRefreshesDeferred;

    ULONG64 ChangeFeedPolls;
    ULONG64 ChangeFeedFailures;
    ULONG64 ChangeFeedResets;
    ULONG64 ChangeFeedPaths;
    ULONG64 ChangeFeedFlushes;

    ULONG64 DiskCacheHits;
    ULONG64 DiskCachePartialHits;
    ULONG64 DiskCacheHitBytes;
    ULONG64 DiskCacheReadFailures;
    ULONG64 DiskCacheFirstMisses;
    ULONG64 DiskCacheFills;
    ULONG64 DiskCacheFillFailures;
    ULONG64 DiskCacheDropped;
    ULONG64 DiskCacheStale;

    ULONG64 ConnectionsPooled;
    ULONG64 ConnectionsFresh;
    ULONG64 ConnectionsFailed;
    ULONG64 ConnectionsReleasedToPool;
    ULONG64 ConnectionsClosedPoolFull;
    ULONG64 KeepAliveRetries;
    ULONG64 ConnectRetries;
    ULONG64 SocketTimeouts;

    ULONG64 HandshakesStarted;
    ULONG64 HandshakesCompleted;
    ULONG64 HandshakesFailed;
    ULONG64 HandshakeLatencySumUs;
    ULONG64 HandshakeLatencyMaxUs;
    ULONG64 TlsRecordsDecrypted;
    ULONG64 TlsBytesDecrypted;
    ULONG64 TlsBulkReceives;

    ULONG64 FetchPreSendSumUs;
    ULONG64 FetchPreSendMaxUs;

    ULONG64 FetchAcquireSumUs;
    ULONG64 FetchAcquireMaxUs;
    ULONG64 FetchFreshAcquireSumUs;
    ULONG64 FetchFreshAcquireMaxUs;
    ULONG64 FetchFreshConnects;

    ULONG64 FetchSendSumUs;
    ULONG64 FetchSendMaxUs;

    ULONG64 FetchSendSubmitSumUs;
    ULONG64 FetchSendSubmitMaxUs;
    ULONG64 FetchSendSettleSumUs;
    ULONG64 FetchSendSettleMaxUs;
    ULONG64 FetchWaitSumUs;
    ULONG64 FetchWaitMaxUs;

    ULONG64 FetchTtfbSumUs;
    ULONG64 FetchTtfbMaxUs;
    ULONG64 FetchBodySumUs;
    ULONG64 FetchBodyMaxUs;
    ULONG64 FetchSplitSamples;

    ULONG64 SlowFetchSequence;
    BLORGFS_SLOW_FETCH SlowFetches[BLORGFS_SLOW_FETCH_PER_CPU];
} BLORGFS_STATISTICS, * PBLORGFS_STATISTICS;

#define BLORGFS_STATS_FLAG_CHECKED_BUILD 0x00000001

#define BLORGFS_STATS_FLAG_CHANGE_FEED_LIVE 0x00000002

#define BLORGFS_STATISTICS_VERSION 21

typedef struct _BLORGFS_STATISTICS_RESPONSE
{
    ULONG Version;
    ULONG SizeOfStruct;
    ULONG ProcessorCount;

    ULONG Flags;

    LONG64 QpcFrequency;
    LONG64 EpochQpc;
    LONG64 NowQpc;

    BLORGFS_STATISTICS Totals;

    LONG64 FetchesActive;

    ULONG64 SlowFetchesSeen;
    BLORGFS_SLOW_FETCH SlowFetches[BLORGFS_SLOW_FETCH_SAMPLES];
} BLORGFS_STATISTICS_RESPONSE, * PBLORGFS_STATISTICS_RESPONSE;

#define IOCTL_BLORGFS_QUERY_STATISTICS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_BLORGFS_RESET_STATISTICS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#ifdef BLORGFS_KERNEL_BUILD

extern PBLORGFS_STATISTICS BlorgStatisticsTable;
extern ULONG BlorgStatisticsEntryStride;
extern ULONG BlorgStatisticsProcessorCount;

PBLORGFS_STATISTICS BlorgStatisticsForCurrentProcessor(VOID);

#define BLORGFS_STAT_ADD(Field, Value)                            \
    do {                                                          \
        PBLORGFS_STATISTICS statsBlock_ =                         \
            BlorgStatisticsForCurrentProcessor();                 \
        if (statsBlock_)                                          \
        {                                                         \
            statsBlock_->Field += (Value);                        \
        }                                                         \
    } while (0)

#define BLORGFS_STAT_INC(Field) BLORGFS_STAT_ADD(Field, 1)

VOID BlorgStatisticsRecordLatency(
    ULONG64* Sum,
    ULONG64* Max,
    ULONG64* Buckets,
    LONG64 ElapsedQpc);

LONG64 BlorgStatisticsNow(VOID);

LONG64 BlorgStatisticsFetchesActive(VOID);

VOID BlorgStatisticsRecordSlowFetch(
    LONG64 TotalQpc,
    LONG64 AcquireQpc,
    LONG64 SendQpc,
    LONG64 WaitQpc,
    LONG64 TtfbQpc,
    LONG64 BodyQpc,
    ULONG64 Bytes,
    BOOLEAN ConnectionReused);

NTSTATUS BlorgStatisticsInitialize(VOID);

VOID BlorgStatisticsCleanup(VOID);

VOID BlorgStatisticsQuery(PBLORGFS_STATISTICS_RESPONSE Out);

VOID BlorgStatisticsReset(VOID);

NTSTATUS BlorgStatisticsFillFsctlBuffer(
    PVOID OutputBuffer,
    ULONG OutputBufferLength,
    BOOLEAN Extended,
    PULONG BytesReturned);

#endif
