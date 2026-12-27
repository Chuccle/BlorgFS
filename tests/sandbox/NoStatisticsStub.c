#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"
LONG64 BlorgStatisticsNow(VOID)
{
    return KmNow();
}

BLORGFS_STATISTICS ShimStatistics;

PBLORGFS_STATISTICS BlorgStatisticsForCurrentProcessor(VOID)
{
    return &ShimStatistics;
}

ULONG64 ShimSlowFetchesRecorded;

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
    UNREFERENCED_PARAMETER(AcquireQpc);
    UNREFERENCED_PARAMETER(SendQpc);
    UNREFERENCED_PARAMETER(WaitQpc);
    UNREFERENCED_PARAMETER(TtfbQpc);
    UNREFERENCED_PARAMETER(BodyQpc);
    UNREFERENCED_PARAMETER(Bytes);
    UNREFERENCED_PARAMETER(ConnectionReused);

    if (TotalQpc >= 0)
    {
        ShimSlowFetchesRecorded++;
    }
}

VOID BlorgStatisticsRecordLatency(ULONG64* Sum, ULONG64* Max, ULONG64* Buckets, LONG64 ElapsedQpc)
{
    if (ElapsedQpc < 0)
    {
        return;
    }

    ULONG64 microseconds = (ULONG64)ElapsedQpc / 10ULL;

    *Sum += microseconds;

    if (microseconds > *Max)
    {
        *Max = microseconds;
    }

    if (Buckets)
    {
        ULONG bucket = 0;

        while (microseconds && bucket < (BLORGFS_STATISTICS_LATENCY_BUCKETS - 1))
        {
            microseconds >>= 1;
            bucket++;
        }

        Buckets[bucket]++;
    }
}
