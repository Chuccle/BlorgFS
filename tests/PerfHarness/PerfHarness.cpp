#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <algorithm>

#include "..\..\src\Statistics.h"

static const DWORD kWorkloadReadSize = 64 * 1024;

static const DWORD kSectorAlignment = 4096;

struct HandlePair
{
    HANDLE Control;
    HANDLE Volume;
};

struct LatencyPercentiles
{
    unsigned long long P50UpperUs;
    unsigned long long P90UpperUs;
    unsigned long long P99UpperUs;
    unsigned long long Samples;
};

static void PrintLastError(const char* what)
{
    DWORD error = GetLastError();
    printf("  [FAIL] %s: error %lu\n", what, error);
}

static bool OpenHandles(const wchar_t* driveLetter, bool needControl, bool needWrite, bool needVolume, HandlePair* out)
{
    out->Control = nullptr;
    out->Volume = nullptr;

    if (needVolume)
    {
        wchar_t volumePath[16];
        swprintf_s(volumePath, L"\\\\.\\%c:", driveLetter[0]);

        out->Volume = CreateFileW(
            volumePath,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);

        if (INVALID_HANDLE_VALUE == out->Volume)
        {
            PrintLastError("open volume (is it mounted?)");
            out->Volume = nullptr;
            return false;
        }
    }

    if (needControl)
    {
        out->Control = CreateFileW(
            BLORGFS_FSDO_USERMODE_PATH,
            needWrite ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);

        if (INVALID_HANDLE_VALUE == out->Control)
        {
            DWORD error = GetLastError();

            printf("  [FAIL] open \\\\.\\BlorgFS: error %lu\n", error);

            if (ERROR_ACCESS_DENIED == error && needWrite)
            {
                printf("         Write access needs an elevated prompt.\n");
            }
            else if (ERROR_FILE_NOT_FOUND == error)
            {
                printf("         Driver not loaded, or too old to publish the symbolic link.\n");
            }

            out->Control = nullptr;
            return false;
        }
    }

    return true;
}

static void CloseHandles(HandlePair* handles)
{
    if (handles->Volume)
    {
        CloseHandle(handles->Volume);
        handles->Volume = nullptr;
    }

    if (handles->Control)
    {
        CloseHandle(handles->Control);
        handles->Control = nullptr;
    }
}

static bool QueryDriverStatistics(HANDLE control, BLORGFS_STATISTICS_RESPONSE* out)
{
    if (!control)
    {
        return false;
    }

    ZeroMemory(out, sizeof(*out));
    out->Version = BLORGFS_STATISTICS_VERSION;
    out->SizeOfStruct = sizeof(BLORGFS_STATISTICS_RESPONSE);

    DWORD returned = 0;

    BOOL ok = DeviceIoControl(
        control,
        IOCTL_BLORGFS_QUERY_STATISTICS,
        out,
        sizeof(*out),
        out,
        sizeof(*out),
        &returned,
        nullptr);

    if (!ok)
    {
        PrintLastError("IOCTL_BLORGFS_QUERY_STATISTICS");
        return false;
    }

    return true;
}

static bool ResetDriverStatistics(HANDLE control)
{
    if (!control)
    {
        printf("  [FAIL] reset needs \\\\.\\BlorgFS opened for write (run elevated).\n");
        return false;
    }

    DWORD returned = 0;

    BOOL ok = DeviceIoControl(
        control,
        IOCTL_BLORGFS_RESET_STATISTICS,
        nullptr,
        0,
        nullptr,
        0,
        &returned,
        nullptr);

    if (!ok)
    {
        PrintLastError("IOCTL_BLORGFS_RESET_STATISTICS");
        return false;
    }

    return true;
}

static LatencyPercentiles ComputePercentiles(const ULONG64* buckets)
{
    LatencyPercentiles result = {};

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        result.Samples += buckets[i];
    }

    if (0 == result.Samples)
    {
        return result;
    }

    const unsigned long long p50Target = (result.Samples * 50) / 100;
    const unsigned long long p90Target = (result.Samples * 90) / 100;
    const unsigned long long p99Target = (result.Samples * 99) / 100;

    unsigned long long cumulative = 0;

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        cumulative += buckets[i];

        unsigned long long upper = (0 == i) ? 1ULL : (1ULL << i);

        if (0 == result.P50UpperUs && cumulative > p50Target)
        {
            result.P50UpperUs = upper;
        }

        if (0 == result.P90UpperUs && cumulative > p90Target)
        {
            result.P90UpperUs = upper;
        }

        if (0 == result.P99UpperUs && cumulative > p99Target)
        {
            result.P99UpperUs = upper;
        }
    }

    return result;
}

static double SafeRatio(unsigned long long numerator, unsigned long long denominator)
{
    return (0 == denominator) ? 0.0 : (100.0 * static_cast<double>(numerator) / static_cast<double>(denominator));
}

static void PrintSlowFetches(const BLORGFS_STATISTICS_RESPONSE& stats)
{
    if (0 == stats.SlowFetchesSeen)
    {
        return;
    }

    printf("\n  slow fetches (over %u ms)\n", BLORGFS_SLOW_FETCH_THRESHOLD_US / 1000);

    const unsigned long long kept =
        (stats.SlowFetchesSeen < BLORGFS_SLOW_FETCH_SAMPLES)
            ? stats.SlowFetchesSeen
            : BLORGFS_SLOW_FETCH_SAMPLES;

    printf("    %llu seen", stats.SlowFetchesSeen);

    if (stats.SlowFetchesSeen > BLORGFS_SLOW_FETCH_SAMPLES)
    {
        printf(", showing the most recent %llu", kept);
    }

    printf("\n");
    printf("      %6s %9s %8s %8s %8s %8s %9s %6s %5s\n",
        "seq", "total us", "acquire", "send", "wait", "ttfb", "body us", "KB", "activ");

    for (unsigned long long i = 0; i < kept; ++i)
    {
        const BLORGFS_SLOW_FETCH& f = stats.SlowFetches[i];

        printf("      %6llu %9llu %8llu %8llu %8llu %8llu %9llu %6llu %5lld%s\n",
            f.Sequence, f.TotalUs, f.AcquireUs, f.SendUs, f.WaitUs,
            f.TtfbUs, f.BodyUs, f.Bytes / 1024, f.FetchesActive,
            f.ConnectionReused ? "" : "  (fresh connection)");
    }
}

static void PrintLatencyHistogram(const ULONG64* buckets)
{
    unsigned long long peak = 0;

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        if (buckets[i] > peak)
        {
            peak = buckets[i];
        }
    }

    if (0 == peak)
    {
        printf("    (no fetches recorded)\n");
        return;
    }

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        if (0 == buckets[i])
        {
            continue;
        }

        unsigned long long lower = (0 == i) ? 0ULL : (1ULL << (i - 1));
        unsigned long long upper = (0 == i) ? 1ULL : (1ULL << i);

        int bar = static_cast<int>((buckets[i] * 40) / peak);

        char label[64];

        if (i == BLORGFS_STATISTICS_LATENCY_BUCKETS - 1)
        {
            sprintf_s(label, ">=%llu us", lower);
        }
        else
        {
            sprintf_s(label, "%llu-%llu us", lower, upper);
        }

        printf("    %-18s %10llu  ", label, buckets[i]);

        for (int b = 0; b < bar; ++b)
        {
            printf("#");
        }

        printf("\n");
    }
}

static void PrintDriverStatistics(const BLORGFS_STATISTICS_RESPONSE& stats)
{
    const BLORGFS_STATISTICS& t = stats.Totals;

    double windowSeconds = 0.0;

    if (stats.QpcFrequency > 0)
    {
        windowSeconds = static_cast<double>(stats.NowQpc - stats.EpochQpc) / static_cast<double>(stats.QpcFrequency);
    }

    printf("\n=== driver counters (window %.3f s, %lu processors) ===\n", windowSeconds, stats.ProcessorCount);

    if (stats.Flags & BLORGFS_STATS_FLAG_CHECKED_BUILD)
    {
        printf("\n  *** CHECKED (Debug) DRIVER -- these are not performance numbers ***\n");
        printf("      Deploy with: Deploy-ToVM.ps1 -Configuration Release\n");
    }

    printf("\n  reads\n");
    printf("    cached                %12llu\n", t.ReadsCached);
    printf("    paging (inline)       %12llu\n", t.ReadsPagingInline);
    printf("    posted, raised irq    %12llu\n", t.ReadsPosted);
    printf("    all posts to a worker %12llu\n", t.FspPosts);
    printf("    cached, finished async%12llu\n", t.ReadsCachedAsync);
    printf("    sequential            %12llu  (%.1f%% of paging)\n",
        t.ReadsSequential, SafeRatio(t.ReadsSequential, t.ReadsPagingInline));
    printf("    end-of-file           %12llu\n", t.ReadsEndOfFile);
    printf("    speculative (Cc RA)   %12llu  mean %llu us / max %llu us\n",
        t.ReadsSpeculative,
        (t.ReadsSpeculative > 0) ? (t.SpeculativeLatencySumUs / t.ReadsSpeculative) : 0ull,
        t.SpeculativeLatencyMaxUs);
    printf("    demand (someone waits)%12llu  mean %llu us / max %llu us\n",
        t.ReadsDemand,
        (t.ReadsDemand > 0) ? (t.DemandLatencySumUs / t.ReadsDemand) : 0ull,
        t.DemandLatencyMaxUs);
    printf("    held for the link     %12llu  (%.1f%% of speculative)\n",
        t.ReadsHeld, SafeRatio(t.ReadsHeld, t.ReadsSpeculative));
    printf("    granularity shrink/grow%11llu / %llu\n",
        t.ReadAheadShrinks, t.ReadAheadGrows);
    printf("    adapt windows         %12llu  (%llu shrink votes, %llu grow votes)\n",
        t.ReadAdaptWindows, t.ReadAdaptVotesShrink, t.ReadAdaptVotesGrow);
    printf("    adapt window bytes    %12llu consumed / %llu fetched  (%.2fx)\n",
        t.ReadAdaptWindowConsumed, t.ReadAdaptWindowFetched,
        (t.ReadAdaptWindowConsumed > 0)
            ? (static_cast<double>(t.ReadAdaptWindowFetched) / static_cast<double>(t.ReadAdaptWindowConsumed))
            : 0.0);
    printf("    user bytes            %12llu\n", t.UserFileReadBytes);
    printf("    non-cached bytes      %12llu\n", t.NonCachedReadBytes);

    if (t.UserReadSamples > 0)
    {
        printf("\n  application-visible read latency (non-paging reads only)\n");
        printf("    samples               %12llu\n", t.UserReadSamples);
        printf("    mean                  %12llu us\n",
            t.UserReadLatencySumUs / t.UserReadSamples);
        printf("    max                   %12llu us\n", t.UserReadLatencyMaxUs);

        LatencyPercentiles u = ComputePercentiles(t.UserReadLatencyBuckets);

        if (u.Samples > 0)
        {
            printf("    p50 / p90 / p99       <=%llu / <=%llu / <=%llu us\n",
                u.P50UpperUs, u.P90UpperUs, u.P99UpperUs);
        }

        unsigned long long overFrame = 0;

        for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
        {
            if ((1ull << i) > 41667ull)
            {
                overFrame += t.UserReadLatencyBuckets[i];
            }
        }

        printf("    over one frame (41 ms)%12llu  (%.2f%%)\n",
            overFrame, SafeRatio(overFrame, t.UserReadSamples));

        printf("\n  application-visible read latency distribution\n");
        PrintLatencyHistogram(t.UserReadLatencyBuckets);
    }

    if (t.ReadIdleSamples > 0)
    {
        printf("\n  consumer idle between reads (gap from one read ending to the next arriving)\n");
        printf("    samples               %12llu\n", t.ReadIdleSamples);
        printf("    mean                  %12llu us\n",
            t.ReadIdleSumUs / t.ReadIdleSamples);
        printf("    max                   %12llu us\n", t.ReadIdleMaxUs);

        const unsigned long long busy = t.UserReadLatencySumUs;
        const unsigned long long idle = t.ReadIdleSumUs;

        printf("    idle share of wall    %12.2f%%  (idle %llu us, serving %llu us)\n",
            SafeRatio(idle, idle + busy), idle, busy);

        LatencyPercentiles g = ComputePercentiles(t.ReadIdleBuckets);

        if (g.Samples > 0)
        {
            printf("    p50 / p90 / p99       <=%llu / <=%llu / <=%llu us\n",
                g.P50UpperUs, g.P90UpperUs, g.P99UpperUs);
        }

        printf("\n  consumer idle distribution\n");
        PrintLatencyHistogram(t.ReadIdleBuckets);
    }

    printf("\n  chunk fetches\n");
    printf("    direct issued         %12llu\n", t.FetchesIssued);
    printf("    completed / failed    %12llu / %llu\n", t.FetchesCompleted, t.FetchesFailed);
    printf("    bytes                 %12llu\n", t.FetchBytes);
    printf("    in flight now         %12lld\n", stats.FetchesActive);

    if (t.FetchesCompleted > 0)
    {
        printf("    mean latency          %12llu us\n", t.FetchLatencySumUs / t.FetchesCompleted);

        if (t.FetchSplitSamples)
        {
            printf("      acquire mean / max  %12llu / %llu us\n",
                t.FetchAcquireSumUs / t.FetchSplitSamples, t.FetchAcquireMaxUs);
            if (t.FetchFreshConnects)
            {
                printf("        fresh: n=%llu mean / max %llu / %llu us\n",
                    t.FetchFreshConnects,
                    t.FetchFreshAcquireSumUs / t.FetchFreshConnects,
                    t.FetchFreshAcquireMaxUs);
            }
            printf("      pre-send mean / max %12llu / %llu us\n",
                t.FetchPreSendSumUs / t.FetchSplitSamples, t.FetchPreSendMaxUs);
            printf("      send mean / max     %12llu / %llu us\n",
                t.FetchSendSumUs / t.FetchSplitSamples, t.FetchSendMaxUs);
            printf("        submit mean / max %12llu / %llu us\n",
                t.FetchSendSubmitSumUs / t.FetchSplitSamples, t.FetchSendSubmitMaxUs);
            printf("        settle mean / max %12llu / %llu us\n",
                t.FetchSendSettleSumUs / t.FetchSplitSamples, t.FetchSendSettleMaxUs);
            printf("      wait mean / max     %12llu / %llu us\n",
                t.FetchWaitSumUs / t.FetchSplitSamples, t.FetchWaitMaxUs);
            printf("      ttfb mean / max     %12llu / %llu us\n",
                t.FetchTtfbSumUs / t.FetchSplitSamples, t.FetchTtfbMaxUs);
            printf("      body mean / max     %12llu / %llu us\n",
                t.FetchBodySumUs / t.FetchSplitSamples, t.FetchBodyMaxUs);
            printf("      split samples       %12llu\n", t.FetchSplitSamples);
        }
    }

    printf("    max latency           %12llu us\n", t.FetchLatencyMaxUs);

    LatencyPercentiles p = ComputePercentiles(t.FetchLatencyBuckets);

    if (p.Samples > 0)
    {
        printf("    p50 / p90 / p99       <=%llu / <=%llu / <=%llu us\n",
            p.P50UpperUs, p.P90UpperUs, p.P99UpperUs);
    }

    printf("\n  chunk fetch latency distribution\n");
    PrintLatencyHistogram(t.FetchLatencyBuckets);

    PrintSlowFetches(stats);

    printf("\n  metadata\n");
    printf("    dir listings          %12llu  (%llu failed, mean %llu us)\n",
        t.DirInfoRequests, t.DirInfoFailures,
        (t.DirInfoRequests > 0) ? (t.DirInfoLatencySumUs / t.DirInfoRequests) : 0ULL);
    printf("    file info             %12llu  (%llu failed, mean %llu us)\n",
        t.FileInfoRequests, t.FileInfoFailures,
        (t.FileInfoRequests > 0) ? (t.FileInfoLatencySumUs / t.FileInfoRequests) : 0ULL);
    printf("    creates hit/ok/fail   %12llu / %llu / %llu\n",
        t.CreateHits, t.SuccessfulCreates, t.FailedCreates);
    printf("    path cache hit rate   %12.1f%%  (%llu hit, %llu miss)\n",
        SafeRatio(t.PathCacheHits, t.PathCacheHits + t.PathCacheMisses),
        t.PathCacheHits, t.PathCacheMisses);
    printf("    listings hit/stale/miss %10llu / %llu / %llu  (%llu refreshed behind)\n",
        t.ListingCacheHits, t.ListingCacheStaleHits, t.ListingCacheMisses, t.ListingRefreshes);
    printf("    listings prefetched   %12llu\n", t.ListingsPrefetched);
    printf("    reopened refreshed    %12llu  (%llu kept, still in use)\n",
        t.FcbRefreshes, t.FcbRefreshesDeferred);
    printf("    change feed           %12s  (%llu polls, %llu failed, %llu resets)\n",
        (stats.Flags & BLORGFS_STATS_FLAG_CHANGE_FEED_LIVE) ? "live" : "down",
        t.ChangeFeedPolls, t.ChangeFeedFailures, t.ChangeFeedResets);
    printf("    changes invalidated   %12llu  (%llu batches flushed whole)\n",
        t.ChangeFeedPaths, t.ChangeFeedFlushes);
    printf("    disk cache hits       %12llu  (%llu partial, %llu bytes, %llu failed)\n",
        t.DiskCacheHits, t.DiskCachePartialHits, t.DiskCacheHitBytes, t.DiskCacheReadFailures);
    printf("    disk cache fills      %12llu  (%llu failed, %llu first misses, %llu dropped, %llu stale)\n",
        t.DiskCacheFills, t.DiskCacheFillFailures, t.DiskCacheFirstMisses, t.DiskCacheDropped, t.DiskCacheStale);

    const unsigned long long acquires = t.ConnectionsPooled + t.ConnectionsFresh;

    printf("\n  connections\n");
    printf("    reuse rate            %12.1f%%  (%llu pooled, %llu fresh)\n",
        SafeRatio(t.ConnectionsPooled, acquires), t.ConnectionsPooled, t.ConnectionsFresh);
    printf("    failed connects       %12llu\n", t.ConnectionsFailed);
    printf("    released / pool-full  %12llu / %llu\n",
        t.ConnectionsReleasedToPool, t.ConnectionsClosedPoolFull);
    printf("    keep-alive retries    %12llu\n", t.KeepAliveRetries);
    printf("    connect retries       %12llu\n", t.ConnectRetries);
    printf("    socket timeouts       %12llu\n", t.SocketTimeouts);

    if (t.HandshakesStarted > 0)
    {
        printf("\n  tls\n");
        printf("    handshakes ok/fail    %12llu / %llu\n", t.HandshakesCompleted, t.HandshakesFailed);
        printf("    mean handshake        %12llu us\n",
            (t.HandshakesCompleted > 0) ? (t.HandshakeLatencySumUs / t.HandshakesCompleted) : 0ULL);
        printf("    max handshake         %12llu us\n", t.HandshakeLatencyMaxUs);
        printf("    records decrypted     %12llu  (%llu bytes)\n",
            t.TlsRecordsDecrypted, t.TlsBytesDecrypted);
        printf("    bulk receives         %12llu  (%.1f records each)\n",
            t.TlsBulkReceives,
            (t.TlsBulkReceives > 0)
                ? (static_cast<double>(t.TlsRecordsDecrypted) / static_cast<double>(t.TlsBulkReceives))
                : 0.0);
    }
}

static bool PrintFilesystemStatistics(HANDLE volume)
{
    std::vector<unsigned char> buffer(64 * 1024);
    DWORD returned = 0;

    BOOL ok = DeviceIoControl(
        volume,
        FSCTL_FILESYSTEM_GET_STATISTICS_EX,
        nullptr,
        0,
        buffer.data(),
        static_cast<DWORD>(buffer.size()),
        &returned,
        nullptr);

    if (!ok && ERROR_MORE_DATA != GetLastError())
    {
        PrintLastError("FSCTL_FILESYSTEM_GET_STATISTICS_EX");
        return false;
    }

    if (returned < sizeof(FILESYSTEM_STATISTICS_EX))
    {
        printf("  [FAIL] statistics FSCTL returned %lu bytes\n", returned);
        return false;
    }

    const FILESYSTEM_STATISTICS_EX* first =
        reinterpret_cast<const FILESYSTEM_STATISTICS_EX*>(buffer.data());

    const DWORD stride = first->SizeOfCompleteStructure;

    if (0 == stride || (stride % 64) != 0)
    {
        printf("  [FAIL] bad SizeOfCompleteStructure %lu (must be a non-zero multiple of 64)\n", stride);
        return false;
    }

    const DWORD entries = returned / stride;

    printf("\n=== FSCTL_FILESYSTEM_GET_STATISTICS_EX (%lu entries, type %u, version %u) ===\n",
        entries, first->FileSystemType, first->Version);

    unsigned long long userReads = 0;
    unsigned long long userReadBytes = 0;
    unsigned long long metaReads = 0;
    unsigned long long metaReadBytes = 0;
    unsigned long long metaDiskReads = 0;
    unsigned long long nonCachedReads = 0;
    unsigned long long nonCachedReadBytes = 0;
    unsigned long long createHits = 0;
    unsigned long long successfulCreates = 0;
    unsigned long long failedCreates = 0;

    for (DWORD i = 0; i < entries; ++i)
    {
        const unsigned char* entryBase = buffer.data() + (static_cast<size_t>(i) * stride);

        const FILESYSTEM_STATISTICS_EX* header =
            reinterpret_cast<const FILESYSTEM_STATISTICS_EX*>(entryBase);

        const FAT_STATISTICS* fat =
            reinterpret_cast<const FAT_STATISTICS*>(entryBase + sizeof(FILESYSTEM_STATISTICS_EX));

        userReads += header->UserFileReads;
        userReadBytes += header->UserFileReadBytes;
        metaReads += header->MetaDataReads;
        metaReadBytes += header->MetaDataReadBytes;
        metaDiskReads += header->MetaDataDiskReads;

        nonCachedReads += fat->NonCachedReads;
        nonCachedReadBytes += fat->NonCachedReadBytes;
        createHits += fat->CreateHits;
        successfulCreates += fat->SuccessfulCreates;
        failedCreates += fat->FailedCreates;
    }

    printf("    UserFileReads         %12llu  (%llu bytes)\n", userReads, userReadBytes);
    printf("    MetaDataReads         %12llu  (%llu bytes, %llu to backend)\n",
        metaReads, metaReadBytes, metaDiskReads);
    printf("    NonCachedReads        %12llu  (%llu bytes)\n", nonCachedReads, nonCachedReadBytes);
    printf("    Creates hit/ok/fail   %12llu / %llu / %llu\n",
        createHits, successfulCreates, failedCreates);

    return true;
}

struct StreamFileCandidate
{
    std::wstring Path;
    unsigned long long Bytes;
};

static void CollectStreamFilesInto(
    const std::wstring& directory,
    unsigned long long minimumBytes,
    std::vector<StreamFileCandidate>* files)
{
    std::wstring pattern = directory + L"\\*";

    WIN32_FIND_DATAW find = {};
    HANDLE handle = FindFirstFileW(pattern.c_str(), &find);

    if (INVALID_HANDLE_VALUE == handle)
    {
        return;
    }

    do
    {
        if (0 == wcscmp(find.cFileName, L".") || 0 == wcscmp(find.cFileName, L".."))
        {
            continue;
        }

        std::wstring full = directory + L"\\" + find.cFileName;

        if (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            CollectStreamFilesInto(full, minimumBytes, files);
            continue;
        }

        const unsigned long long size =
            (static_cast<unsigned long long>(find.nFileSizeHigh) << 32) | find.nFileSizeLow;

        if (size >= minimumBytes)
        {
            StreamFileCandidate candidate;
            candidate.Path = full;
            candidate.Bytes = size;
            files->push_back(candidate);
        }
    }
    while (FindNextFileW(handle, &find));

    FindClose(handle);
}

static bool StreamFileIsLarger(const StreamFileCandidate& left, const StreamFileCandidate& right)
{
    return left.Bytes > right.Bytes;
}

static bool CollectStreamFiles(
    const wchar_t* directory,
    unsigned long streamCount,
    std::vector<std::wstring>* files)
{
    const unsigned long long minimumBytes = 64ull * 1024 * 1024;

    std::vector<StreamFileCandidate> candidates;

    CollectStreamFilesInto(directory, minimumBytes, &candidates);

    if (candidates.size() < streamCount)
    {
        candidates.clear();
        CollectStreamFilesInto(directory, 8ull * 1024 * 1024, &candidates);
    }

    std::sort(candidates.begin(), candidates.end(), StreamFileIsLarger);

    files->clear();

    for (size_t i = 0; i < candidates.size(); ++i)
    {
        files->push_back(candidates[i].Path);
    }

    return !files->empty();
}
struct Pacer
{
    HANDLE Timer;
    LARGE_INTEGER Frequency;
    LARGE_INTEGER Start;

    double Interval;

    unsigned long long Blocks;
    unsigned long long Missed;
    double WorstLateness;
    double LatenessSum;
};

static bool PacerInit(Pacer* pacer, DWORD blockSize, unsigned long kbPerSecond, double phase)
{
    ZeroMemory(pacer, sizeof(*pacer));

    QueryPerformanceFrequency(&pacer->Frequency);
    QueryPerformanceCounter(&pacer->Start);

    if (0 == kbPerSecond)
    {
        return true;
    }

    pacer->Interval =
        static_cast<double>(blockSize) / (static_cast<double>(kbPerSecond) * 1024.0);

    pacer->Start.QuadPart += static_cast<long long>(
        phase * pacer->Interval * static_cast<double>(pacer->Frequency.QuadPart));

    pacer->Timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    if (nullptr == pacer->Timer)
    {
        pacer->Timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }

    if (nullptr == pacer->Timer)
    {
        PrintLastError("CreateWaitableTimerEx");
        return false;
    }

    return true;
}

static void PacerDestroy(Pacer* pacer)
{
    if (pacer->Timer)
    {
        CloseHandle(pacer->Timer);
        pacer->Timer = nullptr;
    }
}

static double PacerElapsed(const Pacer* pacer)
{
    LARGE_INTEGER now;

    QueryPerformanceCounter(&now);

    return static_cast<double>(now.QuadPart - pacer->Start.QuadPart) /
           static_cast<double>(pacer->Frequency.QuadPart);
}

static double PacerDue(const Pacer* pacer)
{
    return static_cast<double>(pacer->Blocks + 1) * pacer->Interval;
}

static void PacerComplete(Pacer* pacer, double due)
{
    if (pacer->Interval > 0.0)
    {
        const double completed = PacerElapsed(pacer);

        if (completed > due)
        {
            const double lateness = completed - due;

            ++pacer->Missed;
            pacer->LatenessSum += lateness;

            if (lateness > pacer->WorstLateness)
            {
                pacer->WorstLateness = lateness;
            }
        }
    }

    ++pacer->Blocks;
}

static void PacerWait(Pacer* pacer)
{
    if (0.0 == pacer->Interval || nullptr == pacer->Timer)
    {
        return;
    }

    const double next = static_cast<double>(pacer->Blocks) * pacer->Interval;
    const double now = PacerElapsed(pacer);

    if (next <= now)
    {
        return;
    }

    LARGE_INTEGER dueTime;

    dueTime.QuadPart = -static_cast<long long>((next - now) * 10000000.0);

    if (SetWaitableTimer(pacer->Timer, &dueTime, 0, nullptr, nullptr, FALSE))
    {
        WaitForSingleObject(pacer->Timer, INFINITE);
    }
}

static void PacerReport(const Pacer* pacer, unsigned long kbPerSecond, DWORD blockSize)
{
    if (0.0 == pacer->Interval)
    {
        return;
    }

    printf("\n  playback schedule (%lu KB/s, %lu KB blocks, %.2f ms apart)\n",
        kbPerSecond, blockSize / 1024, pacer->Interval * 1000.0);
    printf("    blocks                %12llu\n", pacer->Blocks);
    printf("    missed deadline       %12llu  (%.2f%%)\n",
        pacer->Missed,
        (pacer->Blocks > 0)
            ? ((static_cast<double>(pacer->Missed) * 100.0) / static_cast<double>(pacer->Blocks))
            : 0.0);
    printf("    worst lateness        %12.2f ms\n", pacer->WorstLateness * 1000.0);
    printf("    mean lateness of miss %12.2f ms\n",
        (pacer->Missed > 0)
            ? ((pacer->LatenessSum / static_cast<double>(pacer->Missed)) * 1000.0)
            : 0.0);
}

static unsigned long ParsePaceKbPerSecond(int argc, wchar_t** argv, int from)
{
    for (int i = from; i < argc; ++i)
    {
        if (0 == wcsncmp(argv[i], L"pace=", 5))
        {
            const int parsed = _wtoi(argv[i] + 5);

            if (parsed > 0)
            {
                return static_cast<unsigned long>(parsed);
            }
        }
    }

    return 0;
}
static double Percentile(std::vector<double>& sorted, double fraction)
{
    if (sorted.empty())
    {
        return 0.0;
    }

    size_t index = static_cast<size_t>(fraction * static_cast<double>(sorted.size() - 1));

    return sorted[index];
}

static const size_t kSamplesForTail = 1000;

static void PrintLatencies(std::vector<double>* latencies)
{
    std::sort(latencies->begin(), latencies->end());

    printf("    latency p1            %12.3f ms\n", Percentile(*latencies, 0.01));
    printf("    latency p50           %12.3f ms\n", Percentile(*latencies, 0.50));
    printf("    latency p90           %12.3f ms\n", Percentile(*latencies, 0.90));
    printf("    latency p95           %12.3f ms\n", Percentile(*latencies, 0.95));
    printf("    latency p99           %12.3f ms\n", Percentile(*latencies, 0.99));
    printf("    latency max           %12.3f ms\n", latencies->empty() ? 0.0 : latencies->back());

    if (latencies->size() < kSamplesForTail)
    {
        printf("    [NOTE] %zu samples: too few for the p99 to be repeatable\n", latencies->size());
    }
}

struct Sampler
{
    std::vector<double> LatenciesMs;

    std::vector<double> IntervalMbPerSec;
    double IntervalSeconds;
    unsigned long long IntervalBytes;
    LARGE_INTEGER IntervalStart;
    LARGE_INTEGER Frequency;
};

static void SamplerInit(Sampler* s, double intervalSeconds)
{
    s->LatenciesMs.clear();
    s->IntervalMbPerSec.clear();
    s->IntervalSeconds = intervalSeconds;
    s->IntervalBytes = 0;
    QueryPerformanceFrequency(&s->Frequency);
    QueryPerformanceCounter(&s->IntervalStart);
    s->LatenciesMs.reserve(65536);
}

static void SamplerRecord(Sampler* s, double latencyMs, DWORD bytes, LARGE_INTEGER now)
{
    s->LatenciesMs.push_back(latencyMs);
    s->IntervalBytes += bytes;

    for (;;)
    {
        const double open = static_cast<double>(now.QuadPart - s->IntervalStart.QuadPart) /
                            static_cast<double>(s->Frequency.QuadPart);

        if (open < s->IntervalSeconds)
        {
            break;
        }

        s->IntervalMbPerSec.push_back(
            (s->IntervalBytes / (1024.0 * 1024.0)) / s->IntervalSeconds);

        s->IntervalBytes = 0;
        s->IntervalStart.QuadPart +=
            static_cast<long long>(s->IntervalSeconds * static_cast<double>(s->Frequency.QuadPart));
    }
}

static void SamplerReport(Sampler* s, const char* what)
{
    std::sort(s->LatenciesMs.begin(), s->LatenciesMs.end());
    std::sort(s->IntervalMbPerSec.begin(), s->IntervalMbPerSec.end());

    printf("\n  %s: exact percentiles\n", what);

    if (!s->LatenciesMs.empty())
    {
        printf("    latency p1/p50/p99    %10.3f / %.3f / %.3f ms   max %.3f\n",
            Percentile(s->LatenciesMs, 0.01), Percentile(s->LatenciesMs, 0.50),
            Percentile(s->LatenciesMs, 0.99), s->LatenciesMs.back());
    }

    if (!s->IntervalMbPerSec.empty())
    {
        printf("    throughput p1/p50/p99 %10.2f / %.2f / %.2f MB/s  (%zu x %.0f ms)\n",
            Percentile(s->IntervalMbPerSec, 0.01), Percentile(s->IntervalMbPerSec, 0.50),
            Percentile(s->IntervalMbPerSec, 0.99), s->IntervalMbPerSec.size(),
            s->IntervalSeconds * 1000.0);
    }
}

static bool SamplerRead(
    Sampler* s,
    HANDLE file,
    void* buffer,
    DWORD length,
    DWORD* read,
    OVERLAPPED* overlapped)
{
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);

    const BOOL ok = ReadFile(file, buffer, length, read, overlapped);

    LARGE_INTEGER done;
    QueryPerformanceCounter(&done);

    if (ok && *read > 0)
    {
        SamplerRecord(s, 1000.0 * static_cast<double>(done.QuadPart - start.QuadPart) /
            static_cast<double>(s->Frequency.QuadPart), *read, done);
    }

    return (0 != ok);
}

struct StreamResult
{
    unsigned long long Bytes;
    std::vector<double> LatenciesMs;
    bool Ok;

    unsigned long long Blocks;
    unsigned long long Missed;
    double WorstLateness;
};

struct StreamContext
{
    const wchar_t* Path;
    double DeadlineSeconds;
    LARGE_INTEGER Frequency;
    LARGE_INTEGER Start;
    StreamResult* Result;

    bool Unbuffered;

    unsigned long PaceKbPerSecond;

    double PacePhase;
};

static DWORD WINAPI StreamWorker(LPVOID parameter)
{
    StreamContext* ctx = static_cast<StreamContext*>(parameter);
    ctx->Result->Ok = false;
    ctx->Result->Bytes = 0;

    DWORD streamFlags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN;

    if (ctx->Unbuffered)
    {
        streamFlags |= FILE_FLAG_NO_BUFFERING;
    }

    HANDLE file = CreateFileW(ctx->Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, streamFlags, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open stream file");
        return 0;
    }

    const DWORD streamReadSize = ctx->Unbuffered
        ? ((512u * 1024u + kSectorAlignment - 1) & ~(kSectorAlignment - 1))
        : kWorkloadReadSize;

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, streamReadSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (!buffer)
    {
        PrintLastError("allocate stream buffer");
        CloseHandle(file);
        return 0;
    }

    ctx->Result->LatenciesMs.reserve(65536);

    Pacer pacer;

    if (!PacerInit(&pacer, streamReadSize, ctx->PaceKbPerSecond, ctx->PacePhase))
    {
        VirtualFree(buffer, 0, MEM_RELEASE);
        CloseHandle(file);
        return 0;
    }

    Sampler sampler;
    SamplerInit(&sampler, 0.25);

    for (;;)
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);

        const double elapsed = static_cast<double>(now.QuadPart - ctx->Start.QuadPart) /
                               static_cast<double>(ctx->Frequency.QuadPart);

        if (elapsed >= ctx->DeadlineSeconds)
        {
            break;
        }

        const double due = PacerDue(&pacer);

        LARGE_INTEGER readStart;
        QueryPerformanceCounter(&readStart);

        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, streamReadSize, &read, nullptr))
        {
            PrintLastError("stream read");
            break;
        }

        if (0 == read)
        {
            break;
        }

        LARGE_INTEGER readEnd;
        QueryPerformanceCounter(&readEnd);

        ctx->Result->LatenciesMs.push_back(
            1000.0 * static_cast<double>(readEnd.QuadPart - readStart.QuadPart) /
            static_cast<double>(ctx->Frequency.QuadPart));

        ctx->Result->Bytes += read;

        PacerComplete(&pacer, due);
        PacerWait(&pacer);
    }

    ctx->Result->Blocks = pacer.Blocks;
    ctx->Result->Missed = pacer.Missed;
    ctx->Result->WorstLateness = pacer.WorstLateness;

    PacerDestroy(&pacer);
    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);

    ctx->Result->Ok = true;
    return 0;
}

static bool RunStreams(
    const wchar_t* directory,
    unsigned long streamCount,
    double seconds,
    bool unbuffered,
    unsigned long paceKbPerSecond,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    std::vector<std::wstring> files;

    if (!CollectStreamFiles(directory, streamCount, &files))
    {
        return false;
    }

    if (files.size() < streamCount)
    {
        printf("only %zu suitable files under %ws, need %lu\n", files.size(), directory, streamCount);
        return false;
    }

    std::vector<StreamResult> results(streamCount);
    std::vector<StreamContext> contexts(streamCount);
    std::vector<HANDLE> threads(streamCount);

    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    for (unsigned long i = 0; i < streamCount; ++i)
    {
        contexts[i].Path = files[i].c_str();
        contexts[i].DeadlineSeconds = seconds;
        contexts[i].Frequency = frequency;
        contexts[i].Start = start;
        contexts[i].Result = &results[i];
        contexts[i].Unbuffered = unbuffered;
        contexts[i].PaceKbPerSecond = paceKbPerSecond;
        contexts[i].PacePhase = static_cast<double>(i) / static_cast<double>(streamCount);

        threads[i] = CreateThread(nullptr, 0, StreamWorker, &contexts[i], 0, nullptr);

        if (!threads[i])
        {
            PrintLastError("create stream thread");
            return false;
        }
    }

    WaitForMultipleObjects(streamCount, threads.data(), TRUE, INFINITE);

    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);

    for (unsigned long i = 0; i < streamCount; ++i)
    {
        CloseHandle(threads[i]);
    }

    const double elapsed = static_cast<double>(end.QuadPart - start.QuadPart) /
                           static_cast<double>(frequency.QuadPart);

    unsigned long long total = 0;
    double slowest = 0.0;
    double fastest = 0.0;
    std::vector<double> all;

    for (unsigned long i = 0; i < streamCount; ++i)
    {
        if (!results[i].Ok)
        {
            return false;
        }

        total += results[i].Bytes;

        const double mbps = (static_cast<double>(results[i].Bytes) / (1024.0 * 1024.0)) / elapsed;

        if (0 == i || mbps < slowest) { slowest = mbps; }
        if (0 == i || mbps > fastest) { fastest = mbps; }

        all.insert(all.end(), results[i].LatenciesMs.begin(), results[i].LatenciesMs.end());
    }

    printf("\n  per-stream (%lu streams)\n", streamCount);
    printf("    aggregate             %12.2f MB/s\n",
        (static_cast<double>(total) / (1024.0 * 1024.0)) / elapsed);
    printf("    per stream mean       %12.2f MB/s\n",
        ((static_cast<double>(total) / (1024.0 * 1024.0)) / elapsed) / static_cast<double>(streamCount));
    printf("    slowest / fastest     %12.2f / %.2f MB/s", slowest, fastest);
    printf("   (fairness %.2f)\n", (fastest > 0.0) ? (slowest / fastest) : 0.0);

    if (paceKbPerSecond > 0)
    {
        unsigned long long blocks = 0;
        unsigned long long missed = 0;
        double worst = 0.0;
        unsigned long starved = 0;

        for (unsigned long i = 0; i < streamCount; ++i)
        {
            blocks += results[i].Blocks;
            missed += results[i].Missed;

            if (results[i].WorstLateness > worst)
            {
                worst = results[i].WorstLateness;
            }

            if (results[i].Missed > 0)
            {
                ++starved;
            }
        }

        printf("\n  playback schedule (%lu KB/s per stream)\n", paceKbPerSecond);
        printf("    blocks                %12llu\n", blocks);
        printf("    missed deadline       %12llu  (%.2f%%)\n", missed, SafeRatio(missed, blocks));
        printf("    worst lateness        %12.2f ms\n", worst * 1000.0);
        printf("    streams that missed   %12lu of %lu\n", starved, streamCount);
    }
    printf("    reads                 %12zu\n", all.size());
    PrintLatencies(&all);

    *bytesOut = total;
    *secondsOut = elapsed;

    return true;
}

static bool RunSequential(const wchar_t* path, bool unbuffered, unsigned long long* bytesOut, double* secondsOut)
{
    DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN;

    if (unbuffered)
    {
        flags |= FILE_FLAG_NO_BUFFERING;
    }

    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open workload file");
        return false;
    }

    const DWORD readSize = unbuffered
        ? ((kWorkloadReadSize + kSectorAlignment - 1) & ~(kSectorAlignment - 1))
        : kWorkloadReadSize;

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, readSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (!buffer)
    {
        PrintLastError("allocate read buffer");
        CloseHandle(file);
        return false;
    }

    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LARGE_INTEGER frequency;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    unsigned long long total = 0;

    Sampler sampler;
    SamplerInit(&sampler, 0.25);

    for (;;)
    {
        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, readSize, &read, nullptr))
        {
            PrintLastError("ReadFile");
            break;
        }

        if (0 == read)
        {
            break;
        }

        total += read;
    }

    QueryPerformanceCounter(&end);

    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);

    *bytesOut = total;
    *secondsOut = static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);

    SamplerReport(&sampler, "sequential");

    return true;
}

static bool RunRandom(
    const wchar_t* path,
    DWORD blockSize,
    unsigned long count,
    bool buffered,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    DWORD flags = FILE_ATTRIBUTE_NORMAL;

    if (!buffered)
    {
        flags |= FILE_FLAG_NO_BUFFERING | FILE_FLAG_RANDOM_ACCESS;
    }

    HANDLE file = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open workload file");
        return false;
    }

    LARGE_INTEGER fileSize;

    if (!GetFileSizeEx(file, &fileSize))
    {
        PrintLastError("GetFileSizeEx");
        CloseHandle(file);
        return false;
    }

    const DWORD alignedBlock = (blockSize + kSectorAlignment - 1) & ~(kSectorAlignment - 1);

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, alignedBlock, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (!buffer)
    {
        PrintLastError("allocate read buffer");
        CloseHandle(file);
        return false;
    }

    const unsigned long long blocks =
        (fileSize.QuadPart > alignedBlock) ? (fileSize.QuadPart / alignedBlock) : 1ULL;

    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LARGE_INTEGER frequency;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    unsigned long long total = 0;

    Sampler sampler;
    SamplerInit(&sampler, 0.25);

    for (unsigned long i = 0; i < count; ++i)
    {
        unsigned long long block = (static_cast<unsigned long long>(rand()) * RAND_MAX + rand()) % blocks;

        LARGE_INTEGER offset;
        offset.QuadPart = static_cast<long long>(block * alignedBlock);

        OVERLAPPED overlapped = {};
        overlapped.Offset = offset.LowPart;
        overlapped.OffsetHigh = static_cast<DWORD>(offset.HighPart);

        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, alignedBlock, &read, &overlapped))
        {
            if (ERROR_HANDLE_EOF != GetLastError())
            {
                PrintLastError("ReadFile (random)");
                break;
            }
        }

        total += read;
    }

    QueryPerformanceCounter(&end);

    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);

    *bytesOut = total;
    *secondsOut = static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);

    SamplerReport(&sampler, "random");

    return true;
}

static bool RunDemux(
    const wchar_t* path,
    unsigned long tracks,
    DWORD blockSize,
    DWORD stride,
    unsigned long burst,
    unsigned long count,
    bool suppressReadAhead,
    unsigned long paceKbPerSecond,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    HANDLE file = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        suppressReadAhead ? (FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS)
                          : FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open workload file");
        return false;
    }

    LARGE_INTEGER fileSize;

    if (!GetFileSizeEx(file, &fileSize))
    {
        PrintLastError("GetFileSizeEx");
        CloseHandle(file);
        return false;
    }

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, blockSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (!buffer)
    {
        PrintLastError("allocate read buffer");
        CloseHandle(file);
        return false;
    }

    std::vector<unsigned long long> cursor(tracks);
    const unsigned long long span = static_cast<unsigned long long>(fileSize.QuadPart) / tracks;

    for (unsigned long t = 0; t < tracks; ++t)
    {
        cursor[t] = span * t;
    }

    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LARGE_INTEGER frequency;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    unsigned long long total = 0;

    Pacer pacer;

    if (!PacerInit(&pacer, blockSize, paceKbPerSecond, 0.0))
    {
        VirtualFree(buffer, 0, MEM_RELEASE);
        CloseHandle(file);
        return false;
    }

    Sampler sampler;
    SamplerInit(&sampler, 0.25);

    for (unsigned long i = 0; i < count; ++i)
    {
        const double due = PacerDue(&pacer);

        const unsigned long track = (i / burst) % tracks;
        const bool lastOfBurst = ((i % burst) == (burst - 1));

        if (cursor[track] + stride > span * (track + 1))
        {
            cursor[track] = span * track;
        }

        LARGE_INTEGER offset;
        offset.QuadPart = static_cast<long long>(cursor[track]);

        OVERLAPPED overlapped = {};
        overlapped.Offset = offset.LowPart;
        overlapped.OffsetHigh = static_cast<DWORD>(offset.HighPart);

        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, blockSize, &read, &overlapped))
        {
            if (ERROR_HANDLE_EOF != GetLastError())
            {
                PrintLastError("ReadFile (demux)");
                break;
            }
        }

        cursor[track] += lastOfBurst ? stride : blockSize;
        total += read;

        PacerComplete(&pacer, due);
        PacerWait(&pacer);
    }

    QueryPerformanceCounter(&end);

    PacerReport(&pacer, paceKbPerSecond, blockSize);
    PacerDestroy(&pacer);
    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);

    *bytesOut = total;
    *secondsOut = static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);

    SamplerReport(&sampler, "demux");

    return true;
}

enum class CompeteMode
{
    Sequential,
    Bursty,
    Paced
};

struct CompeteContext
{
    const wchar_t* Path;
    double DeadlineSeconds;
    LARGE_INTEGER Frequency;
    LARGE_INTEGER Start;
    CompeteMode Mode;

    long long Half;

    unsigned long long Bytes;
    unsigned long long Blocks;
    unsigned long long Missed;
    double WorstLateness;
};

static DWORD WINAPI CompeteWorker(LPVOID parameter)
{
    CompeteContext* ctx = static_cast<CompeteContext*>(parameter);

    HANDLE file = CreateFileW(
        ctx->Path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open competing handle");
        return 0;
    }

    LARGE_INTEGER fileSize;

    if (!GetFileSizeEx(file, &fileSize))
    {
        PrintLastError("GetFileSizeEx");
        CloseHandle(file);
        return 0;
    }

    const DWORD block = kWorkloadReadSize;

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, block, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (nullptr == buffer)
    {
        PrintLastError("VirtualAlloc");
        CloseHandle(file);
        return 0;
    }

    Pacer pacer;

    if (!PacerInit(&pacer, block, (CompeteMode::Paced == ctx->Mode) ? 3072u : 0u, 0.0))
    {
        VirtualFree(buffer, 0, MEM_RELEASE);
        CloseHandle(file);
        return 0;
    }

    const long long half = (fileSize.QuadPart - static_cast<long long>(block) - 1) / 2;
    const long long base = ctx->Half * half;
    const long long span = half;
    long long cursor = base;

    Sampler sampler;
    SamplerInit(&sampler, 0.25);
    unsigned long long index = 0;

    for (;;)
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);

        const double elapsed = static_cast<double>(now.QuadPart - ctx->Start.QuadPart) /
                               static_cast<double>(ctx->Frequency.QuadPart);

        if (elapsed >= ctx->DeadlineSeconds)
        {
            break;
        }

        const double due = PacerDue(&pacer);

        OVERLAPPED overlapped = {};
        overlapped.Offset = static_cast<DWORD>(cursor & 0xFFFFFFFF);
        overlapped.OffsetHigh = static_cast<DWORD>((cursor >> 32) & 0xFFFFFFFF);

        DWORD read = 0;

        LARGE_INTEGER readStart;
        QueryPerformanceCounter(&readStart);

        if (!ReadFile(file, buffer, block, &read, &overlapped) || 0 == read)
        {
            break;
        }

        LARGE_INTEGER readEnd;
        QueryPerformanceCounter(&readEnd);

        SamplerRecord(&sampler, 1000.0 * static_cast<double>(readEnd.QuadPart - readStart.QuadPart) /
            static_cast<double>(ctx->Frequency.QuadPart), read, readEnd);

        ctx->Bytes += read;
        ++index;

        if (CompeteMode::Bursty == ctx->Mode)
        {
            cursor += (0 == (index % 4)) ? (1024 * 1024) : block;
        }
        else
        {
            cursor += block;
        }

        if (span > 0 && (cursor - base) > span)
        {
            cursor = base;
        }

        PacerComplete(&pacer, due);
        PacerWait(&pacer);
    }

        SamplerReport(&sampler, (0 == ctx->Half) ? "handle 0" : "handle 1");

    ctx->Blocks = pacer.Blocks;
    ctx->Missed = pacer.Missed;
    ctx->WorstLateness = pacer.WorstLateness;

    PacerDestroy(&pacer);
    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);

    return 0;
}

static bool RunCompete(
    const wchar_t* path,
    CompeteMode mode,
    double seconds,
    bool swapHalves,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    HANDLE control = CreateFileW(
        BLORGFS_FSDO_USERMODE_PATH, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);

    if (INVALID_HANDLE_VALUE == control)
    {
        PrintLastError("open the driver control device");
        return false;
    }

    LARGE_INTEGER frequency;
    LARGE_INTEGER start;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    CompeteContext contexts[2] = {};
    HANDLE threads[2] = {};

    for (int i = 0; i < 2; ++i)
    {
        contexts[i].Path = path;
        contexts[i].DeadlineSeconds = seconds;
        contexts[i].Frequency = frequency;
        contexts[i].Start = start;
        contexts[i].Mode = (0 == i) ? CompeteMode::Sequential : mode;
        contexts[i].Half = swapHalves ? (1 - i) : i;

        threads[i] = CreateThread(nullptr, 0, CompeteWorker, &contexts[i], 0, nullptr);

        if (!threads[i])
        {
            PrintLastError("CreateThread");
            CloseHandle(control);
            return false;
        }
    }

    WaitForMultipleObjects(2, threads, TRUE, INFINITE);

    for (int i = 0; i < 2; ++i)
    {
        CloseHandle(threads[i]);
    }

    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);

    BLORGFS_STATISTICS_RESPONSE after = {};
    const bool haveAfter = QueryDriverStatistics(control, &after);

    CloseHandle(control);

    const double ran =
        static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);

    const char* names[2] = { "sequential (copy)", nullptr };
    names[1] = (CompeteMode::Sequential == mode) ? "sequential (copy)"
             : (CompeteMode::Bursty == mode) ? "bursty (demuxer)"
             : "paced 3072 (player)";

    printf("\n  competing handles on one file\n");

    for (int i = 0; i < 2; ++i)
    {
        printf("    handle %d  %-20s %8.2f MB  %7.2f MB/s  (half %lld)\n",
            i, names[i], contexts[i].Bytes / (1024.0 * 1024.0),
            (ran > 0.0) ? ((contexts[i].Bytes / (1024.0 * 1024.0)) / ran) : 0.0,
            contexts[i].Half);
    }

    if (CompeteMode::Paced == mode)
    {
        printf("    player missed         %12llu of %llu  (worst %.2f ms)\n",
            contexts[1].Missed, contexts[1].Blocks, contexts[1].WorstLateness * 1000.0);
    }

    if (haveAfter)
    {
        printf("    granule grow/shrink   %12llu / %llu\n",
            after.Totals.ReadAheadGrows, after.Totals.ReadAheadShrinks);
    }

    *bytesOut = contexts[0].Bytes + contexts[1].Bytes;
    *secondsOut = ran;

    return true;
}

static bool RunMixed(
    const wchar_t* path,
    unsigned long sequentialMb,
    DWORD blockSize,
    unsigned long randomCount,
    DWORD stride,
    unsigned long burst,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    HANDLE control = CreateFileW(
        BLORGFS_FSDO_USERMODE_PATH, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);

    if (INVALID_HANDLE_VALUE == control)
    {
        PrintLastError("open the driver control device");
        return false;
    }

    HANDLE file = CreateFileW(
        path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open workload file");
        CloseHandle(control);
        return false;
    }

    LARGE_INTEGER fileSize;

    if (!GetFileSizeEx(file, &fileSize))
    {
        PrintLastError("GetFileSizeEx");
        CloseHandle(file);
        CloseHandle(control);
        return false;
    }

    unsigned char* buffer = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, blockSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (nullptr == buffer)
    {
        PrintLastError("VirtualAlloc");
        CloseHandle(file);
        CloseHandle(control);
        return false;
    }

    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    LARGE_INTEGER afterSequential;
    LARGE_INTEGER end;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    const unsigned long long sequentialTarget =
        static_cast<unsigned long long>(sequentialMb) * 1024ull * 1024ull;

    unsigned long long sequentialBytes = 0;

    Sampler sampler;
    SamplerInit(&sampler, 0.25);

    while (sequentialBytes < sequentialTarget)
    {
        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, blockSize, &read, nullptr) || 0 == read)
        {
            break;
        }

        sequentialBytes += read;
    }

    QueryPerformanceCounter(&afterSequential);

    BLORGFS_STATISTICS_RESPONSE mid = {};

    if (!QueryDriverStatistics(control, &mid))
    {
        VirtualFree(buffer, 0, MEM_RELEASE);
        CloseHandle(file);
        CloseHandle(control);
        return false;
    }

    const long long span = fileSize.QuadPart - static_cast<long long>(blockSize) - 1;
    unsigned long long randomBytes = 0;
    unsigned long long cursor = 2246822519ull;

    long long burstCursor = static_cast<long long>(sequentialBytes);

    for (unsigned long i = 0; i < randomCount; ++i)
    {
        cursor = (cursor * 6364136223846793005ull) + 1442695040888963407ull;

        long long offset;

        if (burst > 0)
        {
            const bool lastOfBurst = (0 == ((i + 1) % burst));

            offset = burstCursor;
            burstCursor += lastOfBurst ? static_cast<long long>(stride)
                                       : static_cast<long long>(blockSize);

            if (span > 0 && burstCursor > span)
            {
                burstCursor = 0;
            }
        }
        else
        {
            offset = (span > 0)
                ? static_cast<long long>((cursor >> 16) % static_cast<unsigned long long>(span))
                : 0;
        }

        OVERLAPPED overlapped = {};
        overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
        overlapped.OffsetHigh = static_cast<DWORD>((offset >> 32) & 0xFFFFFFFF);

        DWORD read = 0;

        if (!SamplerRead(&sampler, file, buffer, blockSize, &read, &overlapped) || 0 == read)
        {
            break;
        }

        randomBytes += read;
    }

    QueryPerformanceCounter(&end);

    BLORGFS_STATISTICS_RESPONSE after = {};
    const bool haveAfter = QueryDriverStatistics(control, &after);

    VirtualFree(buffer, 0, MEM_RELEASE);
    CloseHandle(file);
    CloseHandle(control);

    const double sequentialSeconds =
        static_cast<double>(afterSequential.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);
    const double randomSeconds =
        static_cast<double>(end.QuadPart - afterSequential.QuadPart) / static_cast<double>(frequency.QuadPart);

    printf("\n  phase split (one handle, sequential then seeking)\n");
    printf("    sequential            %12.1f MB in %.2f s  (%.2f MB/s)\n",
        sequentialBytes / (1024.0 * 1024.0), sequentialSeconds,
        (sequentialSeconds > 0.0) ? ((sequentialBytes / (1024.0 * 1024.0)) / sequentialSeconds) : 0.0);
    printf("    random                %12.1f MB in %.2f s  (%.2f MB/s)\n",
        randomBytes / (1024.0 * 1024.0), randomSeconds,
        (randomSeconds > 0.0) ? ((randomBytes / (1024.0 * 1024.0)) / randomSeconds) : 0.0);

    if (haveAfter)
    {
        const unsigned long long fetched = after.Totals.FetchBytes - mid.Totals.FetchBytes;
        const unsigned long long grows = after.Totals.ReadAheadGrows - mid.Totals.ReadAheadGrows;
        const unsigned long long shrinks = after.Totals.ReadAheadShrinks - mid.Totals.ReadAheadShrinks;

        printf("    random phase fetched  %12.1f MB for %.1f MB consumed  (%.2fx)\n",
            fetched / (1024.0 * 1024.0), randomBytes / (1024.0 * 1024.0),
            (randomBytes > 0) ? (static_cast<double>(fetched) / static_cast<double>(randomBytes)) : 0.0);
        printf("    grow/shrink           %12llu / %llu in random phase  (%llu / %llu by end of sequential)\n",
            grows, shrinks, mid.Totals.ReadAheadGrows, mid.Totals.ReadAheadShrinks);
    }

    *bytesOut = sequentialBytes + randomBytes;
    *secondsOut = sequentialSeconds + randomSeconds;

    SamplerReport(&sampler, "mixed");

    return true;
}

static bool RunMetadata(
    const wchar_t* directory,
    unsigned long passes,
    unsigned long long* opensOut,
    double* secondsOut)
{
    std::wstring pattern(directory);

    if (!pattern.empty() && pattern.back() != L'\\')
    {
        pattern += L'\\';
    }

    const std::wstring base = pattern;
    pattern += L'*';

    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LARGE_INTEGER frequency;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    unsigned long long opens = 0;

    for (unsigned long pass = 0; pass < passes; ++pass)
    {
        WIN32_FIND_DATAW findData;
        HANDLE find = FindFirstFileW(pattern.c_str(), &findData);

        if (INVALID_HANDLE_VALUE == find)
        {
            PrintLastError("FindFirstFile");
            return false;
        }

        do
        {
            if (0 == wcscmp(findData.cFileName, L".") || 0 == wcscmp(findData.cFileName, L".."))
            {
                continue;
            }

            std::wstring full = base + findData.cFileName;

            HANDLE entry = CreateFileW(
                full.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS,
                nullptr);

            if (INVALID_HANDLE_VALUE != entry)
            {
                CloseHandle(entry);
                opens++;
            }
        }
        while (FindNextFileW(find, &findData));

        FindClose(find);
    }

    QueryPerformanceCounter(&end);

    *opensOut = opens;
    *secondsOut = static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);

    return true;
}

struct OverlappedResult
{
    std::vector<double> LatenciesMs;
    std::vector<double> CallsMs;
    unsigned long long Pended;
    unsigned long long Bytes;
    double Seconds;
};

static bool OverlappedReads(
    const wchar_t* path,
    DWORD blockSize,
    unsigned long depth,
    double warmupSeconds,
    double runSeconds,
    OverlappedResult* result)
{
    struct Slot
    {
        OVERLAPPED Overlapped;
        LARGE_INTEGER Issued;
        std::vector<unsigned char> Buffer;
    };

    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open workload file");
        return false;
    }

    LARGE_INTEGER fileSize;
    HANDLE port = CreateIoCompletionPort(file, nullptr, 0, 1);

    if (!port || !GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < static_cast<long long>(blockSize))
    {
        PrintLastError("completion port or file size");
        if (port) { CloseHandle(port); }
        CloseHandle(file);
        return false;
    }

    const unsigned long long blocks = fileSize.QuadPart / blockSize;
    std::vector<Slot> slots(depth);
    LARGE_INTEGER start;
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    const double toMs = 1000.0 / static_cast<double>(frequency.QuadPart);
    const double warmupMs = warmupSeconds * 1000.0;
    const double endMs = warmupMs + (runSeconds * 1000.0);
    unsigned long inFlight = 0;
    bool ok = true;

    auto issue = [&](Slot* slot)
    {
        const unsigned long long random = (static_cast<unsigned long long>(rand()) << 15) | static_cast<unsigned long long>(rand());
        const unsigned long long offset = (random % blocks) * blockSize;

        slot->Overlapped = {};
        slot->Overlapped.Offset = static_cast<DWORD>(offset);
        slot->Overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);

        QueryPerformanceCounter(&slot->Issued);
        const BOOL done = ReadFile(file, slot->Buffer.data(), blockSize, nullptr, &slot->Overlapped);
        const DWORD error = done ? ERROR_SUCCESS : GetLastError();
        QueryPerformanceCounter(&now);

        if (!done && ERROR_IO_PENDING != error)
        {
            SetLastError(error);
            PrintLastError("ReadFile (overlapped)");
            ok = false;
            return;
        }

        if (static_cast<double>(now.QuadPart - start.QuadPart) * toMs >= warmupMs)
        {
            result->CallsMs.push_back(static_cast<double>(now.QuadPart - slot->Issued.QuadPart) * toMs);
            result->Pended += done ? 0 : 1;
        }

        ++inFlight;
    };

    for (Slot& slot : slots)
    {
        slot.Buffer.resize(blockSize);
        issue(&slot);
    }

    while (inFlight > 0)
    {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* overlapped = nullptr;
        const BOOL read = GetQueuedCompletionStatus(port, &bytes, &key, &overlapped, INFINITE);

        if (!overlapped)
        {
            PrintLastError("GetQueuedCompletionStatus");
            return false;
        }

        --inFlight;
        QueryPerformanceCounter(&now);

        if (!read)
        {
            PrintLastError("overlapped read");
            ok = false;
        }

        Slot* slot = CONTAINING_RECORD(overlapped, Slot, Overlapped);
        const double elapsedMs = static_cast<double>(now.QuadPart - start.QuadPart) * toMs;

        if (elapsedMs >= warmupMs)
        {
            result->LatenciesMs.push_back(static_cast<double>(now.QuadPart - slot->Issued.QuadPart) * toMs);
            result->Bytes += bytes;
        }

        if (ok && elapsedMs < endMs)
        {
            issue(slot);
        }
    }

    CloseHandle(port);
    CloseHandle(file);

    result->Seconds = (static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart)) - warmupSeconds;

    return ok;
}

static void PrintCalls(const char* label, OverlappedResult* result)
{
    PrintLatencies(&result->LatenciesMs);
    std::sort(result->CallsMs.begin(), result->CallsMs.end());

    printf("    %-21s %12.3f / %.3f / %.3f ms\n", label,
        Percentile(result->CallsMs, 0.50), Percentile(result->CallsMs, 0.99),
        result->CallsMs.empty() ? 0.0 : result->CallsMs.back());
}

static bool RunOverlapped(
    const wchar_t* path,
    DWORD blockSize,
    unsigned long depth,
    double runSeconds,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    OverlappedResult result = {};
    const bool ok = OverlappedReads(path, blockSize, depth, 0.0, runSeconds, &result);

    printf("\n  overlapped (%lu in flight)\n", depth);
    printf("    reads                 %12zu  (%llu pended)\n", result.LatenciesMs.size(), result.Pended);
    PrintCalls("call p50/p99/max", &result);

    *bytesOut = result.Bytes;
    *secondsOut = result.Seconds;

    return ok;
}

static const double kBlendWarmupSeconds = 1.0;
static const unsigned long kBlendPlayerKbPerSecond = 1536;

enum BlendKind
{
    BlendPlayer,
    BlendCopy,
    BlendRandom,
    BlendOverlapped,
    BlendOpen,
    BlendKinds
};

static const wchar_t* const kBlendNames[BlendKinds] = { L"player", L"copy", L"random", L"overlapped", L"open" };

struct BlendContext
{
    BlendKind Kind;
    std::wstring Path;
    const std::vector<std::wstring>* Opens;
    unsigned long Amount;
    double Seconds;
    double Phase;
    OverlappedResult Result;
    unsigned long long Missed;
    unsigned long long LateWakes;
    bool Ok;
};

static const double kBlendLateWakeSeconds = 0.004;

static bool BlendOpenOne(const wchar_t* path, void* buffer)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("blend open");
        return false;
    }

    DWORD read = 0;
    const BOOL ok = ReadFile(file, buffer, 4096, &read, nullptr);

    CloseHandle(file);
    return (0 != ok);
}

static DWORD WINAPI BlendOpener(BlendContext* ctx)
{
    std::vector<unsigned char> buffer(4096);
    Pacer pacer;

    if (!PacerInit(&pacer, 1024, ctx->Amount, 0.0))
    {
        return 0;
    }

    ctx->Ok = true;

    for (const std::wstring& path : *ctx->Opens)
    {
        const double due = static_cast<double>(pacer.Blocks) * pacer.Interval;

        if (due >= kBlendWarmupSeconds + ctx->Seconds)
        {
            break;
        }

        const bool waited = PacerElapsed(&pacer) < due;
        PacerWait(&pacer);

        if (waited && due >= kBlendWarmupSeconds && PacerElapsed(&pacer) - due > kBlendLateWakeSeconds)
        {
            ++ctx->LateWakes;
        }

        const double issued = PacerElapsed(&pacer);

        if (!BlendOpenOne(path.c_str(), buffer.data()))
        {
            ctx->Ok = false;
            break;
        }

        if (due >= kBlendWarmupSeconds)
        {
            const double done = PacerElapsed(&pacer);

            ctx->Result.LatenciesMs.push_back((done - due) * 1000.0);
            ctx->Result.CallsMs.push_back((done - issued) * 1000.0);
        }

        ++pacer.Blocks;
    }

    PacerDestroy(&pacer);
    return 0;
}

static DWORD WINAPI BlendWorker(LPVOID parameter)
{
    BlendContext* ctx = static_cast<BlendContext*>(parameter);

    if ((BlendOpen == ctx->Kind || BlendPlayer == ctx->Kind) &&
        !SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
    {
        PrintLastError("raise a paced reader's priority");
        return 0;
    }

    if (BlendOpen == ctx->Kind)
    {
        return BlendOpener(ctx);
    }

    if (BlendOverlapped == ctx->Kind)
    {
        ctx->Ok = OverlappedReads(ctx->Path.c_str(), kWorkloadReadSize, ctx->Amount, kBlendWarmupSeconds, ctx->Seconds, &ctx->Result);
        return 0;
    }

    HANDLE file = CreateFileW(ctx->Path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (INVALID_HANDLE_VALUE == file)
    {
        PrintLastError("open blend file");
        return 0;
    }

    const DWORD blockSize =
        (BlendPlayer == ctx->Kind) ? kWorkloadReadSize : (BlendCopy == ctx->Kind) ? 1024u * 1024u : 4096u;

    std::vector<unsigned char> buffer(blockSize);
    LARGE_INTEGER fileSize = {};
    Pacer pacer;

    if (!GetFileSizeEx(file, &fileSize) ||
        !PacerInit(&pacer, blockSize, (BlendPlayer == ctx->Kind) ? kBlendPlayerKbPerSecond : 0, ctx->Phase))
    {
        CloseHandle(file);
        return 0;
    }

    const unsigned long long blocks = fileSize.QuadPart / blockSize;
    unsigned long long random = 2246822519ull;
    unsigned long long missedInWarmup = 0;
    double before = PacerElapsed(&pacer);

    ctx->Ok = true;

    while (before < kBlendWarmupSeconds + ctx->Seconds)
    {
        OVERLAPPED at = {};

        if (BlendRandom == ctx->Kind)
        {
            random = (random * 6364136223846793005ull) + 1442695040888963407ull;
            const unsigned long long offset = ((random >> 16) % blocks) * blockSize;
            at.Offset = static_cast<DWORD>(offset);
            at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        }

        const double due = PacerDue(&pacer);
        DWORD read = 0;

        if (!ReadFile(file, buffer.data(), blockSize, &read, (BlendRandom == ctx->Kind) ? &at : nullptr) || 0 == read)
        {
            fprintf(stderr, "  [FAIL] a %ls ended early: its file is too small for the run\n", kBlendNames[ctx->Kind]);
            ctx->Ok = false;
            break;
        }

        const double after = PacerElapsed(&pacer);
        PacerComplete(&pacer, due);

        if (after >= kBlendWarmupSeconds)
        {
            ctx->Result.LatenciesMs.push_back((after - before) * 1000.0);
            ctx->Result.Bytes += read;
        }
        else
        {
            missedInWarmup = pacer.Missed;
        }

        const double slot = static_cast<double>(pacer.Blocks) * pacer.Interval;
        const bool waits = (BlendPlayer == ctx->Kind) && PacerElapsed(&pacer) < slot;

        PacerWait(&pacer);
        before = PacerElapsed(&pacer);

        if (waits && slot >= kBlendWarmupSeconds && before - slot > kBlendLateWakeSeconds)
        {
            ++ctx->LateWakes;
        }
    }

    ctx->Missed = pacer.Missed - missedInWarmup;
    ctx->Result.Seconds = before - kBlendWarmupSeconds;

    PacerDestroy(&pacer);
    CloseHandle(file);
    return 0;
}

static bool RunBlend(
    const wchar_t* directory,
    double seconds,
    const unsigned long* counts,
    unsigned long long* bytesOut,
    double* secondsOut)
{
    std::vector<std::wstring> files;
    std::vector<StreamFileCandidate> found;
    std::vector<std::wstring> opens;

    CollectStreamFiles(directory, 1, &files);
    CollectStreamFilesInto(directory, 0, &found);

    for (const StreamFileCandidate& candidate : found)
    {
        if (candidate.Bytes < 8ull * 1024 * 1024)
        {
            opens.push_back(candidate.Path);
        }
    }

    std::vector<BlendContext> contexts;

    for (int kind = 0; kind < BlendKinds; ++kind)
    {
        const bool one = (BlendOverlapped == kind || BlendOpen == kind);
        const unsigned long readers = one ? (counts[kind] ? 1 : 0) : counts[kind];

        for (unsigned long i = 0; i < readers; ++i)
        {
            BlendContext ctx = {};
            ctx.Kind = static_cast<BlendKind>(kind);
            ctx.Amount = counts[kind];
            ctx.Seconds = seconds;
            ctx.Phase = static_cast<double>(i) / static_cast<double>(readers);
            ctx.Opens = &opens;

            if (BlendOpen != kind)
            {
                if (files.empty())
                {
                    fprintf(stderr, "  [FAIL] each reader needs a large file of its own under %ls\n", directory);
                    return false;
                }

                ctx.Path = files.back();
                files.pop_back();
            }

            contexts.push_back(ctx);
        }
    }

    if (contexts.empty() || contexts.size() > MAXIMUM_WAIT_OBJECTS)
    {
        fprintf(stderr, "  [FAIL] blend needs between 1 and %d readers\n", MAXIMUM_WAIT_OBJECTS);
        return false;
    }

    if (counts[BlendOpen] && opens.size() < counts[BlendOpen] * (kBlendWarmupSeconds + seconds))
    {
        fprintf(stderr, "  [FAIL] %zu small files is fewer than the run opens\n", opens.size());
        return false;
    }

    std::vector<HANDLE> threads;

    for (BlendContext& ctx : contexts)
    {
        HANDLE thread = CreateThread(nullptr, 0, BlendWorker, &ctx, 0, nullptr);

        if (!thread)
        {
            PrintLastError("create blend thread");
            break;
        }

        threads.push_back(thread);
    }

    if (!threads.empty())
    {
        WaitForMultipleObjects(static_cast<DWORD>(threads.size()), threads.data(), TRUE, INFINITE);
    }

    for (HANDLE thread : threads)
    {
        CloseHandle(thread);
    }

    bool ok = (threads.size() == contexts.size());

    for (int kind = 0; kind < BlendKinds; ++kind)
    {
        OverlappedResult merged = {};
        unsigned long long missed = 0;
        unsigned long long lateWakes = 0;
        unsigned long readers = 0;

        for (const BlendContext& ctx : contexts)
        {
            if (kind != ctx.Kind)
            {
                continue;
            }

            ++readers;
            ok = ok && ctx.Ok;
            missed += ctx.Missed;
            lateWakes += ctx.LateWakes;
            merged.Bytes += ctx.Result.Bytes;
            merged.LatenciesMs.insert(merged.LatenciesMs.end(), ctx.Result.LatenciesMs.begin(), ctx.Result.LatenciesMs.end());
            merged.CallsMs.insert(merged.CallsMs.end(), ctx.Result.CallsMs.begin(), ctx.Result.CallsMs.end());
        }

        if (0 == readers)
        {
            continue;
        }

        printf("\n  blend class %ls (%lu)\n", kBlendNames[kind], counts[kind]);
        printf("    samples               %12zu\n", merged.LatenciesMs.size());

        if (BlendOpen != kind)
        {
            printf("    class throughput      %12.2f MB/s\n", (merged.Bytes / (1024.0 * 1024.0)) / seconds);
        }

        if (BlendPlayer == kind)
        {
            printf("    missed deadline       %12llu  (%.2f%%)\n", missed, SafeRatio(missed, merged.LatenciesMs.size()));
        }

        if (BlendPlayer == kind || BlendOpen == kind)
        {
            printf("    late wakes            %12llu\n", lateWakes);
        }

        if (BlendOverlapped == kind)
        {
            PrintCalls("call p50/p99/max", &merged);
        }
        else if (BlendOpen == kind)
        {
            PrintCalls("open alone p50/99/max", &merged);
        }
        else
        {
            PrintLatencies(&merged.LatenciesMs);
        }

        *bytesOut += merged.Bytes;
    }

    *secondsOut = seconds;

    return ok;
}

static void PrintThroughput(const char* label, unsigned long long bytes, double seconds)
{
    const double megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);

    printf("\n=== %s ===\n", label);
    printf("    bytes                 %12llu (%.1f MB)\n", bytes, megabytes);
    printf("    elapsed               %12.3f s\n", seconds);
    printf("    throughput            %12.2f MB/s\n", (seconds > 0.0) ? (megabytes / seconds) : 0.0);
}

static bool WriteReport(
    const wchar_t* path,
    const char* workload,
    unsigned long long bytes,
    unsigned long long opens,
    double seconds,
    const BLORGFS_STATISTICS_RESPONSE& stats)
{
    FILE* f = nullptr;

    if (0 != _wfopen_s(&f, path, L"w") || !f)
    {
        printf("  [FAIL] cannot write report to %ws\n", path);
        return false;
    }

    const BLORGFS_STATISTICS& t = stats.Totals;

    const double megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
    const unsigned long long acquires = t.ConnectionsPooled + t.ConnectionsFresh;

    LatencyPercentiles p = ComputePercentiles(t.FetchLatencyBuckets);

    fprintf(f, "Workload=%s\n", workload);
    fprintf(f, "ElapsedSeconds=%.6f\n", seconds);
    fprintf(f, "Bytes=%llu\n", bytes);
    fprintf(f, "Opens=%llu\n", opens);
    fprintf(f, "ThroughputMBs=%.4f\n", (seconds > 0.0) ? (megabytes / seconds) : 0.0);
    fprintf(f, "OpensPerSec=%.4f\n", (seconds > 0.0) ? (static_cast<double>(opens) / seconds) : 0.0);

    fprintf(f, "ReadsCached=%llu\n", t.ReadsCached);
    fprintf(f, "ReadsPagingInline=%llu\n", t.ReadsPagingInline);
    fprintf(f, "ReadsPosted=%llu\n", t.ReadsPosted);
    fprintf(f, "ReadsSequential=%llu\n", t.ReadsSequential);
    fprintf(f, "ReadsEndOfFile=%llu\n", t.ReadsEndOfFile);
    fprintf(f, "ReadsSpeculative=%llu\n", t.ReadsSpeculative);
    fprintf(f, "ReadsDemand=%llu\n", t.ReadsDemand);
    fprintf(f, "ReadsHeld=%llu\n", t.ReadsHeld);
    fprintf(f, "ReadAheadShrinks=%llu\n", t.ReadAheadShrinks);
    fprintf(f, "ReadAheadGrows=%llu\n", t.ReadAheadGrows);
    fprintf(f, "SpeculativeLatencyMeanUs=%llu\n",
        (t.ReadsSpeculative > 0) ? (t.SpeculativeLatencySumUs / t.ReadsSpeculative) : 0ull);
    fprintf(f, "SpeculativeLatencyMaxUs=%llu\n", t.SpeculativeLatencyMaxUs);
    fprintf(f, "DemandLatencyMeanUs=%llu\n",
        (t.ReadsDemand > 0) ? (t.DemandLatencySumUs / t.ReadsDemand) : 0ull);
    fprintf(f, "DemandLatencyMaxUs=%llu\n", t.DemandLatencyMaxUs);
    fprintf(f, "UserFileReads=%llu\n", t.UserFileReads);
    fprintf(f, "UserFileReadBytes=%llu\n", t.UserFileReadBytes);

    const LatencyPercentiles u = ComputePercentiles(t.UserReadLatencyBuckets);

    unsigned long long overFrame = 0;

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        if ((1ull << i) > 41667ull)
        {
            overFrame += t.UserReadLatencyBuckets[i];
        }
    }

    fprintf(f, "UserReadSamples=%llu\n", t.UserReadSamples);
    fprintf(f, "UserReadLatencyMeanUs=%llu\n",
        (t.UserReadSamples > 0) ? (t.UserReadLatencySumUs / t.UserReadSamples) : 0ull);
    fprintf(f, "UserReadLatencyMaxUs=%llu\n", t.UserReadLatencyMaxUs);
    fprintf(f, "UserReadLatencyP50Us=%llu\n", u.P50UpperUs);
    fprintf(f, "UserReadLatencyP90Us=%llu\n", u.P90UpperUs);
    fprintf(f, "UserReadLatencyP99Us=%llu\n", u.P99UpperUs);
    fprintf(f, "UserReadsOverFrame=%llu\n", overFrame);
    fprintf(f, "UserReadsOverFrameShare=%.6f\n", SafeRatio(overFrame, t.UserReadSamples));

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        fprintf(f, "UserReadLatencyBucket%02d=%llu\n", i, t.UserReadLatencyBuckets[i]);
    }

    fprintf(f, "NonCachedReads=%llu\n", t.NonCachedReads);
    fprintf(f, "NonCachedReadBytes=%llu\n", t.NonCachedReadBytes);

    fprintf(f, "FetchesIssued=%llu\n", t.FetchesIssued);
    fprintf(f, "FetchesCompleted=%llu\n", t.FetchesCompleted);
    fprintf(f, "FetchesFailed=%llu\n", t.FetchesFailed);
    fprintf(f, "FetchBytes=%llu\n", t.FetchBytes);
    fprintf(f, "FetchLatencyMeanUs=%llu\n",
        (t.FetchesCompleted > 0) ? (t.FetchLatencySumUs / t.FetchesCompleted) : 0ULL);
    fprintf(f, "FetchLatencyMaxUs=%llu\n", t.FetchLatencyMaxUs);
    fprintf(f, "FetchLatencyP50Us=%llu\n", p.P50UpperUs);
    fprintf(f, "FetchLatencyP90Us=%llu\n", p.P90UpperUs);
    fprintf(f, "FetchLatencyP99Us=%llu\n", p.P99UpperUs);
    fprintf(f, "FetchLatencySamples=%llu\n", p.Samples);
    fprintf(f, "FetchesActive=%lld\n", stats.FetchesActive);

    fprintf(f, "FetchPhaseSamples=%llu\n", t.FetchSplitSamples);
    fprintf(f, "FetchAcquireMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchAcquireSumUs / t.FetchSplitSamples) : 0ull);
    fprintf(f, "FetchPreSendMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchPreSendSumUs / t.FetchSplitSamples) : 0ull);
    fprintf(f, "FetchSendMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchSendSumUs / t.FetchSplitSamples) : 0ull);
    fprintf(f, "FetchWaitMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchWaitSumUs / t.FetchSplitSamples) : 0ull);
    fprintf(f, "FetchTtfbMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchTtfbSumUs / t.FetchSplitSamples) : 0ull);
    fprintf(f, "FetchBodyMeanUs=%llu\n",
        (t.FetchSplitSamples > 0) ? (t.FetchBodySumUs / t.FetchSplitSamples) : 0ull);

    for (int i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS; ++i)
    {
        fprintf(f, "FetchLatencyBucket%02d=%llu\n", i, t.FetchLatencyBuckets[i]);
    }

    fprintf(f, "DirInfoRequests=%llu\n", t.DirInfoRequests);
    fprintf(f, "DirInfoFailures=%llu\n", t.DirInfoFailures);
    fprintf(f, "DirInfoLatencyMeanUs=%llu\n",
        (t.DirInfoRequests > 0) ? (t.DirInfoLatencySumUs / t.DirInfoRequests) : 0ULL);
    fprintf(f, "FileInfoRequests=%llu\n", t.FileInfoRequests);
    fprintf(f, "FileInfoFailures=%llu\n", t.FileInfoFailures);
    fprintf(f, "FileInfoLatencyMeanUs=%llu\n",
        (t.FileInfoRequests > 0) ? (t.FileInfoLatencySumUs / t.FileInfoRequests) : 0ULL);
    fprintf(f, "CreateHits=%llu\n", t.CreateHits);
    fprintf(f, "SuccessfulCreates=%llu\n", t.SuccessfulCreates);
    fprintf(f, "FailedCreates=%llu\n", t.FailedCreates);
    fprintf(f, "PathCacheHits=%llu\n", t.PathCacheHits);
    fprintf(f, "PathCacheMisses=%llu\n", t.PathCacheMisses);
    fprintf(f, "PathCacheHitRate=%.4f\n", SafeRatio(t.PathCacheHits, t.PathCacheHits + t.PathCacheMisses));
    fprintf(f, "ListingCacheHits=%llu\n", t.ListingCacheHits);
    fprintf(f, "ListingCacheStaleHits=%llu\n", t.ListingCacheStaleHits);
    fprintf(f, "ListingCacheMisses=%llu\n", t.ListingCacheMisses);
    fprintf(f, "ListingRefreshes=%llu\n", t.ListingRefreshes);
    fprintf(f, "ListingsPrefetched=%llu\n", t.ListingsPrefetched);
    fprintf(f, "FcbRefreshes=%llu\n", t.FcbRefreshes);
    fprintf(f, "FcbRefreshesDeferred=%llu\n", t.FcbRefreshesDeferred);
    fprintf(f, "ChangeFeedLive=%u\n", (stats.Flags & BLORGFS_STATS_FLAG_CHANGE_FEED_LIVE) ? 1u : 0u);
    fprintf(f, "ChangeFeedPolls=%llu\n", t.ChangeFeedPolls);
    fprintf(f, "ChangeFeedFailures=%llu\n", t.ChangeFeedFailures);
    fprintf(f, "ChangeFeedResets=%llu\n", t.ChangeFeedResets);
    fprintf(f, "ChangeFeedPaths=%llu\n", t.ChangeFeedPaths);
    fprintf(f, "ChangeFeedFlushes=%llu\n", t.ChangeFeedFlushes);
    fprintf(f, "DiskCacheHits=%llu\n", t.DiskCacheHits);
    fprintf(f, "DiskCachePartialHits=%llu\n", t.DiskCachePartialHits);
    fprintf(f, "DiskCacheHitBytes=%llu\n", t.DiskCacheHitBytes);
    fprintf(f, "DiskCacheReadFailures=%llu\n", t.DiskCacheReadFailures);
    fprintf(f, "DiskCacheFirstMisses=%llu\n", t.DiskCacheFirstMisses);
    fprintf(f, "DiskCacheFills=%llu\n", t.DiskCacheFills);
    fprintf(f, "DiskCacheFillFailures=%llu\n", t.DiskCacheFillFailures);
    fprintf(f, "DiskCacheDropped=%llu\n", t.DiskCacheDropped);
    fprintf(f, "DiskCacheStale=%llu\n", t.DiskCacheStale);

    fprintf(f, "ConnectionsPooled=%llu\n", t.ConnectionsPooled);
    fprintf(f, "ConnectionsFresh=%llu\n", t.ConnectionsFresh);
    fprintf(f, "ConnectionsFailed=%llu\n", t.ConnectionsFailed);
    fprintf(f, "ConnectionReuseRate=%.4f\n", SafeRatio(t.ConnectionsPooled, acquires));
    fprintf(f, "ConnectionsReleasedToPool=%llu\n", t.ConnectionsReleasedToPool);
    fprintf(f, "ConnectionsClosedPoolFull=%llu\n", t.ConnectionsClosedPoolFull);
    fprintf(f, "KeepAliveRetries=%llu\n", t.KeepAliveRetries);
    fprintf(f, "ConnectRetries=%llu\n", t.ConnectRetries);
    fprintf(f, "SocketTimeouts=%llu\n", t.SocketTimeouts);

    fprintf(f, "HandshakesStarted=%llu\n", t.HandshakesStarted);
    fprintf(f, "HandshakesCompleted=%llu\n", t.HandshakesCompleted);
    fprintf(f, "HandshakesFailed=%llu\n", t.HandshakesFailed);
    fprintf(f, "HandshakeLatencyMeanUs=%llu\n",
        (t.HandshakesCompleted > 0) ? (t.HandshakeLatencySumUs / t.HandshakesCompleted) : 0ULL);
    fprintf(f, "HandshakeLatencyMaxUs=%llu\n", t.HandshakeLatencyMaxUs);
    fprintf(f, "TlsRecordsDecrypted=%llu\n", t.TlsRecordsDecrypted);
    fprintf(f, "TlsBytesDecrypted=%llu\n", t.TlsBytesDecrypted);
    fprintf(f, "TlsBulkReceives=%llu\n", t.TlsBulkReceives);

    fclose(f);

    printf("\n  [OK] report written to %ws\n", path);
    return true;
}

static void PrintUsage(void)
{
    printf("BlorgFS performance harness\n\n");
    printf("Usage: PerfHarness <command> [args]\n\n");
    printf("  stats [drive]                  print driver counters (no reset, unelevated)\n");
    printf("  fsstats [drive]                print the standard statistics FSCTL\n");
    printf("  reset [drive]                  start a fresh measurement window (elevated)\n");
    printf("  seq <file> [buffered]          sequential read; unbuffered unless 'buffered'\n");
    printf("  rand <file> <blockKB> <count> [buffered]\n");
    printf("                                 random reads at a fixed block size;\n");
    printf("                                 unbuffered unless 'buffered' -- buffered puts Cc in\n");
    printf("                                 front, which is what makes read-ahead granularity\n");
    printf("                                 observable at all\n");
    printf("  overlapped <file> <blockKB> <depth> <secs>\n");
    printf("                                 random buffered reads, depth of them in flight from\n");
    printf("                                 one thread; reports how long ReadFile itself takes\n");
    printf("                                 apart from how long the reads do\n");
    printf("  blend <dir> <secs> [player=N] [copy=N] [random=N] [overlapped=DEPTH] [open=PERSEC]\n");
    printf("                                 those readers at the same time, on files of their own\n");
    printf("                                 under dir, each class with its own percentiles. Opens\n");
    printf("                                 take files under 8 MB, each once\n");
    printf("  demux <file> <tracks> <blockKB> <count> [strideKB] [burst] [suppressra]\n");
    printf("                                 N cursors interleaved through one buffered\n");
    printf("                                 handle -- a demuxer reading a container. Each\n");
    printf("                                 reads blockKB then skips to strideKB later, the\n");
    printf("                                 way a track's packets are separated by the other\n");
    printf("                                 tracks'. strideKB defaults to blockKB, which is a\n");
    printf("                                 dense track and measures read-ahead working;\n");
    printf("                                 raise it to measure what a granule costs when\n");
    printf("                                 most of it is skipped\n");
    printf("  mixed <file> <seqMB> <blockKB> <count> [strideKB] [burst]\n");
    printf("                                 read seqMB sequentially then count random blocks\n");
    printf("                                 on the SAME handle, reporting each phase and what\n");
    printf("                                 the random half fetched while the granule was\n");
    printf("                                 still sized for the sequential half\n");
    printf("                                 with strideKB and burst the second phase is bursty\n");
    printf("                                 rather than random -- the pattern that DOES arm Cc\n");
    printf("                                 read-ahead, so the granule it inherits can matter\n");
    printf("  compete <file> seq|bursty|paced <secs>\n");
    printf("                                 two handles on ONE file: a sequential copy against\n");
    printf("                                 another copy, a demuxer, or a paced player. They\n");
    printf("                                 share one FCB and so one policy verdict, which is\n");
    printf("                                 the hazard this measures\n");
    printf("  meta <dir> <passes>            enumerate + open every entry, repeatedly\n");
    printf("  streams <dir> <count> [secs] [unbuffered]\n");
    printf("                                 N concurrent sequential readers, one file each;\n");
    printf("                                 'unbuffered' bypasses Cc so every read reaches the driver\n");
    printf("                                 reports aggregate, fairness and latency tail\n\n");
    printf("  pace=<KBps>                    (demux, streams) read to a schedule instead of flat\n");
    printf("                                 out, reporting missed deadlines. Without it those\n");
    printf("                                 modes sit at the read-ahead frontier and cannot miss\n");
    printf("                                 one, which is not what the player they stand for does\n");
    printf("  --report <path>                (any workload) also write key=value metrics\n");
    printf("                                 for Compare-BlorgMetrics.ps1; position-independent\n\n");
    printf("Workload commands reset the counters first, run, then report both the\n");
    printf("wall-clock result and what the driver counted underneath it.\n");
    printf("Default drive is B:.\n");
}

static const wchar_t* ExtractReportPath(std::vector<wchar_t*>* args)
{
    const wchar_t* reportPath = nullptr;

    for (size_t i = 1; i < args->size(); ++i)
    {
        if (0 != wcscmp((*args)[i], L"--report"))
        {
            continue;
        }

        if (i + 1 < args->size())
        {
            reportPath = (*args)[i + 1];
            args->erase(args->begin() + i, args->begin() + i + 2);
        }
        else
        {
            args->erase(args->begin() + i);
        }

        break;
    }

    return reportPath;
}

static int RunWorkloadCommand(int argc, wchar_t** argv, const wchar_t* drive, const wchar_t* reportPath)
{
    HandlePair handles = {};

    if (!OpenHandles(drive, true, true, false, &handles))
    {
        return 1;
    }

    if (!ResetDriverStatistics(handles.Control))
    {
        CloseHandles(&handles);
        return 1;
    }

    bool ok = false;
    unsigned long long bytes = 0;
    unsigned long long opens = 0;
    double seconds = 0.0;
    char label[256] = {};

    if (0 == wcscmp(argv[1], L"seq"))
    {
        const bool buffered = (argc > 3) && (0 == wcscmp(argv[3], L"buffered"));

        ok = RunSequential(argv[2], !buffered, &bytes, &seconds);
        sprintf_s(label, "sequential read (%s)", buffered ? "buffered" : "unbuffered");
    }
    else if (0 == wcscmp(argv[1], L"rand"))
    {
        if (argc < 5)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const int parsedBlockKb = _wtoi(argv[3]);
        const int parsedCount = _wtoi(argv[4]);

        if (parsedBlockKb <= 0 || parsedCount <= 0)
        {
            fprintf(stderr, "  [FAIL] blockKB and count must be positive integers (got '%ws', '%ws')\n", argv[3], argv[4]);
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const DWORD blockKb = static_cast<DWORD>(parsedBlockKb);
        const unsigned long count = static_cast<unsigned long>(parsedCount);

        const bool buffered = (argc > 5) && (0 == wcscmp(argv[5], L"buffered"));

        ok = RunRandom(argv[2], blockKb * 1024, count, buffered, &bytes, &seconds);
        sprintf_s(label, "random read (%lu KB x %lu, %s)", blockKb, count,
            buffered ? "buffered" : "unbuffered");
    }
    else if (0 == wcscmp(argv[1], L"compete"))
    {
        if (argc < 5)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        CompeteMode mode = CompeteMode::Sequential;

        if (0 == wcscmp(argv[3], L"bursty"))
        {
            mode = CompeteMode::Bursty;
        }
        else if (0 == wcscmp(argv[3], L"paced"))
        {
            mode = CompeteMode::Paced;
        }
        else if (0 != wcscmp(argv[3], L"seq"))
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const double parsedSeconds = _wtof(argv[4]);

        if (!(parsedSeconds > 0.0))
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const bool swapHalves = (argc > 5) && (0 == wcscmp(argv[5], L"swap"));

        ok = RunCompete(argv[2], mode, parsedSeconds, swapHalves, &bytes, &seconds);

        sprintf_s(label, "compete (sequential against %ws, %.0f s)", argv[3], parsedSeconds);
    }
    else if (0 == wcscmp(argv[1], L"mixed"))
    {
        if (argc < 6)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const int parsedSeqMb = _wtoi(argv[3]);
        const int parsedBlockKb = _wtoi(argv[4]);
        const int parsedCount = _wtoi(argv[5]);

        if (parsedSeqMb <= 0 || parsedBlockKb <= 0 || parsedCount <= 0)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const int parsedStrideKb = (argc > 6) ? _wtoi(argv[6]) : 0;
        const int parsedBurst = (argc > 7) ? _wtoi(argv[7]) : 0;

        ok = RunMixed(
            argv[2],
            static_cast<unsigned long>(parsedSeqMb),
            static_cast<DWORD>(parsedBlockKb) * 1024,
            static_cast<unsigned long>(parsedCount),
            static_cast<DWORD>((parsedStrideKb > 0) ? parsedStrideKb : parsedBlockKb) * 1024,
            static_cast<unsigned long>((parsedBurst > 0) ? parsedBurst : 0),
            &bytes,
            &seconds);

        sprintf_s(label, "mixed (%d MB sequential, then %d KB x %d %s)",
            parsedSeqMb, parsedBlockKb, parsedCount,
            (parsedBurst > 0) ? "bursty" : "random");
    }
    else if (0 == wcscmp(argv[1], L"overlapped"))
    {
        const int parsedBlockKb = (argc > 3) ? _wtoi(argv[3]) : 0;
        const int parsedDepth = (argc > 4) ? _wtoi(argv[4]) : 0;
        const double runSeconds = (argc > 5) ? _wtof(argv[5]) : 0.0;

        if (parsedBlockKb <= 0 || parsedDepth <= 0 || !(runSeconds > 0.0))
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        ok = RunOverlapped(argv[2],
            static_cast<DWORD>(parsedBlockKb) * 1024,
            static_cast<unsigned long>(parsedDepth),
            runSeconds,
            &bytes, &seconds);

        sprintf_s(label, "overlapped read (%d KB, %d in flight)", parsedBlockKb, parsedDepth);
    }
    else if (0 == wcscmp(argv[1], L"blend"))
    {
        const double runSeconds = (argc > 3) ? _wtof(argv[3]) : 0.0;
        unsigned long counts[BlendKinds] = {};
        bool parsed = (argc > 4) && (runSeconds > 0.0);

        for (int i = 4; i < argc; ++i)
        {
            const wchar_t* equals = wcschr(argv[i], L'=');
            int kind = 0;

            while (kind < BlendKinds &&
                   !(equals && std::wstring(argv[i], equals - argv[i]) == kBlendNames[kind]))
            {
                ++kind;
            }

            if (BlendKinds == kind || _wtoi(equals + 1) <= 0)
            {
                fprintf(stderr, "  [FAIL] '%ls' is not a reader class and a positive count\n", argv[i]);
                parsed = false;
                break;
            }

            counts[kind] = static_cast<unsigned long>(_wtoi(equals + 1));
        }

        if (!parsed)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        ok = RunBlend(argv[2], runSeconds, counts, &bytes, &seconds);
        sprintf_s(label, "blend (%.0f s)", runSeconds);
    }
    else if (0 == wcscmp(argv[1], L"demux"))
    {
        if (argc < 6)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const int parsedTracks = _wtoi(argv[3]);
        const int parsedBlockKb = _wtoi(argv[4]);
        const int parsedCount = _wtoi(argv[5]);
        const int parsedStrideKb = (argc > 6) ? _wtoi(argv[6]) : parsedBlockKb;
        const int parsedBurst = (argc > 7) ? _wtoi(argv[7]) : 1;

        if (parsedTracks <= 0 || parsedBlockKb <= 0 || parsedCount <= 0 ||
            parsedStrideKb <= 0 || parsedBurst <= 0)
        {
            fprintf(stderr, "  [FAIL] tracks, blockKB, count, strideKB and burst must be positive integers\n");
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        if (parsedStrideKb < parsedBlockKb)
        {
            fprintf(stderr, "  [FAIL] strideKB (%d) below blockKB (%d) would re-read the same bytes\n",
                parsedStrideKb, parsedBlockKb);
            CloseHandles(&handles);
            return 1;
        }

        const bool suppressReadAhead = (argc > 8) && (0 == wcscmp(argv[8], L"suppressra"));
        const unsigned long paceKbPerSecond = ParsePaceKbPerSecond(argc, argv, 6);

        ok = RunDemux(argv[2],
            static_cast<unsigned long>(parsedTracks),
            static_cast<DWORD>(parsedBlockKb) * 1024,
            static_cast<DWORD>(parsedStrideKb) * 1024,
            static_cast<unsigned long>(parsedBurst),
            static_cast<unsigned long>(parsedCount),
            suppressReadAhead,
            paceKbPerSecond,
            &bytes, &seconds);

        sprintf_s(label, "demux (%d tracks, %d KB x%d burst, +%d KB x %d%s)",
            parsedTracks, parsedBlockKb, parsedBurst, parsedStrideKb, parsedCount,
            suppressReadAhead ? ", read-ahead suppressed" : "");
    }
    else if (0 == wcscmp(argv[1], L"streams"))
    {
        if (argc < 4)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const unsigned long streamCount = static_cast<unsigned long>(_wtoi(argv[3]));
        const double runSeconds = (argc > 4) ? _wtof(argv[4]) : 30.0;

        if (0 == streamCount)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        if (!(runSeconds > 0.0))
        {
            fprintf(stderr, "  [FAIL] duration must be a positive number of seconds (got '%ws')\n", argc > 4 ? argv[4] : L"");
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const bool unbuffered = (argc > 5) && (0 == wcscmp(argv[5], L"unbuffered"));
        const unsigned long paceKbPerSecond = ParsePaceKbPerSecond(argc, argv, 4);

        ok = RunStreams(argv[2], streamCount, runSeconds, unbuffered, paceKbPerSecond, &bytes, &seconds);
        sprintf_s(label, "concurrent streams (%lu x %.0f s%s)", streamCount, runSeconds,
            unbuffered ? ", unbuffered" : "");
    }
    else if (0 == wcscmp(argv[1], L"meta"))
    {
        if (argc < 4)
        {
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const int parsedPasses = _wtoi(argv[3]);

        if (parsedPasses <= 0)
        {
            fprintf(stderr, "  [FAIL] passes must be a positive integer (got '%ws')\n", argv[3]);
            PrintUsage();
            CloseHandles(&handles);
            return 1;
        }

        const unsigned long passes = static_cast<unsigned long>(parsedPasses);

        ok = RunMetadata(argv[2], passes, &opens, &seconds);
        sprintf_s(label, "metadata storm (%lu passes)", passes);
    }

    if (!ok)
    {
        CloseHandles(&handles);
        return 1;
    }

    if (opens > 0)
    {
        printf("\n=== %s ===\n", label);
        printf("    opens                 %12llu\n", opens);
        printf("    elapsed               %12.3f s\n", seconds);
        printf("    opens/sec             %12.1f\n", (seconds > 0.0) ? (opens / seconds) : 0.0);
    }
    else
    {
        PrintThroughput(label, bytes, seconds);
    }

    BLORGFS_STATISTICS_RESPONSE stats;

    bool reported = false;

    if (QueryDriverStatistics(handles.Control, &stats))
    {
        PrintDriverStatistics(stats);

        printf("    amplification         %12.2fx  (%llu fetched / %llu consumed)\n",
            (bytes > 0)
                ? (static_cast<double>(stats.Totals.NonCachedReadBytes) / static_cast<double>(bytes))
                : 0.0,
            stats.Totals.NonCachedReadBytes, bytes);

        if (reportPath)
        {
            reported = WriteReport(reportPath, label, bytes, opens, seconds, stats);
        }
        else
        {
            reported = true;
        }
    }

    CloseHandles(&handles);

    return reported ? 0 : 1;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        PrintUsage();
        return 1;
    }

    std::vector<wchar_t*> args(argv, argv + argc);

    const wchar_t* reportPath = ExtractReportPath(&args);

    argv = args.data();
    argc = static_cast<int>(args.size());

    const wchar_t* drive = L"B";

    if (0 == wcscmp(argv[1], L"stats") || 0 == wcscmp(argv[1], L"fsstats") || 0 == wcscmp(argv[1], L"reset"))
    {
        if (argc > 2)
        {
            drive = argv[2];
        }

        const bool needWrite = (0 == wcscmp(argv[1], L"reset"));
        const bool needVolume = (0 == wcscmp(argv[1], L"fsstats"));
        const bool needControl = !needVolume;

        HandlePair handles = {};

        if (!OpenHandles(drive, needControl, needWrite, needVolume, &handles))
        {
            return 1;
        }

        int result = 0;

        if (0 == wcscmp(argv[1], L"reset"))
        {
            result = ResetDriverStatistics(handles.Control) ? 0 : 1;

            if (0 == result)
            {
                printf("  [OK] counters reset; measurement window restarted.\n");
            }
        }
        else if (0 == wcscmp(argv[1], L"fsstats"))
        {
            result = PrintFilesystemStatistics(handles.Volume) ? 0 : 1;
        }
        else
        {
            BLORGFS_STATISTICS_RESPONSE stats;

            if (QueryDriverStatistics(handles.Control, &stats))
            {
                PrintDriverStatistics(stats);
            }
            else
            {
                result = 1;
            }
        }

        CloseHandles(&handles);
        return result;
    }

    if (0 == wcscmp(argv[1], L"seq") || 0 == wcscmp(argv[1], L"rand") ||
        0 == wcscmp(argv[1], L"meta") || 0 == wcscmp(argv[1], L"streams") ||
        0 == wcscmp(argv[1], L"demux") || 0 == wcscmp(argv[1], L"mixed") ||
        0 == wcscmp(argv[1], L"compete") || 0 == wcscmp(argv[1], L"overlapped") || 0 == wcscmp(argv[1], L"blend"))
    {
        if (argc < 3)
        {
            PrintUsage();
            return 1;
        }

        return RunWorkloadCommand(argc, argv, drive, reportPath);
    }

    PrintUsage();
    return 1;
}
