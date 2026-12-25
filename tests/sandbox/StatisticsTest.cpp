#include <gtest/gtest.h>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
}

namespace
{

class StatisticsEnvironment : public ::testing::Environment
{
public:
    void SetUp() override
    {
        ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());

        KmAbsorbBaseline();
    }

    void TearDown() override
    {
        BlorgStatisticsCleanup();
    }
};

::testing::Environment* const g_statisticsEnvironment =
    ::testing::AddGlobalTestEnvironment(new StatisticsEnvironment());

class StatisticsTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        BlorgStatisticsReset();

        Block = BlorgStatisticsForCurrentProcessor();
        ASSERT_NE(nullptr, Block);
    }

    PBLORGFS_STATISTICS Block = nullptr;
};

TEST(StatisticsLifecycleTest, CleanupThenInitializeRoundTrips)
{
    BlorgStatisticsCleanup();
    EXPECT_EQ(nullptr, BlorgStatisticsForCurrentProcessor())
        << "Cleanup must drop the table so every accessor degrades to a no-op";

    ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());
    PBLORGFS_STATISTICS block = BlorgStatisticsForCurrentProcessor();
    ASSERT_NE(nullptr, block);

    BlorgStatisticsCleanup();
    BlorgStatisticsCleanup();
    EXPECT_EQ(nullptr, BlorgStatisticsForCurrentProcessor());

    ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());
}

TEST(StatisticsLifecycleTest, EveryProcessorEntryStartsOnItsOwnCacheLine)
{
    ASSERT_NE(nullptr, BlorgStatisticsTable);
    ASSERT_GT(BlorgStatisticsProcessorCount, 0u);

    EXPECT_EQ(0u, BlorgStatisticsEntryStride % BLORGFS_STATISTICS_LINE)
        << "stride must be a whole number of cache lines";

    for (ULONG i = 0; i < BlorgStatisticsProcessorCount; ++i)
    {
        const ULONG_PTR entry =
            reinterpret_cast<ULONG_PTR>(BlorgStatisticsTable) +
            (static_cast<ULONG_PTR>(i) * BlorgStatisticsEntryStride);

        EXPECT_EQ(0u, entry % BLORGFS_STATISTICS_LINE)
            << "processor " << i << "'s block shares a cache line with its neighbour";
    }
}

TEST(StatisticsLifecycleTest, InitializeFailsCleanlyWhenPoolAllocationFails)
{
    BlorgStatisticsCleanup();

    ShimPoolFailAt(0);
    NTSTATUS status = BlorgStatisticsInitialize();
    ShimPoolFailAt(-1);

    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, status);
    EXPECT_EQ(nullptr, BlorgStatisticsForCurrentProcessor())
        << "a failed allocation must leave the table NULL, not a partial pointer";

    ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());
}

TEST_F(StatisticsTest, ForCurrentProcessorReturnsNullWhenIndexIsOutOfRange)
{
    ULONG savedProcessorCount = BlorgStatisticsProcessorCount;
    BlorgStatisticsProcessorCount = 0;

    EXPECT_EQ(nullptr, BlorgStatisticsForCurrentProcessor());

    BlorgStatisticsProcessorCount = savedProcessorCount;
}

TEST_F(StatisticsTest, QueryReflectsDirectCounterIncrements)
{
    BLORGFS_STAT_ADD(FetchBytes, 4096);
    BLORGFS_STAT_INC(CreateHits);

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(C_CAST(ULONG, BLORGFS_STATISTICS_VERSION), response.Version);
    EXPECT_EQ(sizeof(BLORGFS_STATISTICS_RESPONSE), response.SizeOfStruct);
    EXPECT_EQ(1u, response.ProcessorCount);
    EXPECT_GT(response.QpcFrequency, 0);
    EXPECT_GE(response.NowQpc, response.EpochQpc);

    EXPECT_EQ(4096u, response.Totals.FetchBytes);
    EXPECT_EQ(1u, response.Totals.CreateHits);
}

TEST_F(StatisticsTest, InFlightIsIssuedMinusSettled)
{
    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(FetchesCompleted);

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(1, response.FetchesActive);
}

TEST_F(StatisticsTest, InFlightCountsAFailedFetchAsSettled)
{
    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(FetchesFailed);

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(0, response.FetchesActive);
}

TEST_F(StatisticsTest, ResetZeroesCountersAndTheDepthDerivedFromThem)
{
    BLORGFS_STAT_ADD(FetchBytes, 999);
    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(FetchesCompleted);

    BLORGFS_STATISTICS_RESPONSE before;
    BlorgStatisticsQuery(&before);
    ASSERT_EQ(999u, before.Totals.FetchBytes);
    ASSERT_EQ(1, before.FetchesActive);

    BlorgStatisticsReset();

    BLORGFS_STATISTICS_RESPONSE after;
    BlorgStatisticsQuery(&after);

    EXPECT_EQ(0u, after.Totals.FetchBytes);
    EXPECT_EQ(0, after.FetchesActive)
        << "depth is derived from the counters the reset just cleared";
    EXPECT_GT(after.EpochQpc, before.EpochQpc) << "Reset must restamp the epoch to start a fresh window";
}

TEST_F(StatisticsTest, InFlightClampsRatherThanWrappingWhenSettledLeadsIssued)
{
    BLORGFS_STAT_INC(FetchesCompleted);
    BLORGFS_STAT_INC(FetchesCompleted);

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(0, response.FetchesActive);
}

void FileSlowFetch(ULONG64 Microseconds)
{
    LARGE_INTEGER frequency;
    KeQueryPerformanceCounter(&frequency);

    const LONG64 ticks = C_CAST(LONG64, Microseconds) * (frequency.QuadPart / 1000000);

    BlorgStatisticsRecordSlowFetch(ticks, ticks, ticks, ticks, ticks, ticks, Microseconds, TRUE);
}

const ULONG64 kSlowUs = BLORGFS_SLOW_FETCH_THRESHOLD_US;

ULONG WrongRecords(const BLORGFS_STATISTICS_RESPONSE& Response)
{
    const ULONG64 kept = min(Response.SlowFetchesSeen, BLORGFS_SLOW_FETCH_SAMPLES);
    ULONG64 last = 0;
    ULONG wrong = 0;

    for (ULONG64 i = 0; i < BLORGFS_SLOW_FETCH_SAMPLES; ++i)
    {
        const BLORGFS_SLOW_FETCH& f = Response.SlowFetches[i];

        if (i >= kept)
        {
            wrong += (0 != f.Sequence);
            continue;
        }

        wrong += f.Sequence != Response.SlowFetchesSeen - kept + i + 1 || f.CompletedQpc <= last ||
            f.TotalUs != f.Bytes || f.AcquireUs != f.Bytes || f.SendUs != f.Bytes || f.WaitUs != f.Bytes ||
            f.TtfbUs != f.Bytes || f.BodyUs != f.Bytes;
        last = f.CompletedQpc;
    }

    return wrong;
}

TEST_F(StatisticsTest, OnlyAFetchOverTheThresholdIsFiled)
{
    FileSlowFetch(kSlowUs - 1);
    FileSlowFetch(kSlowUs);

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(1u, response.SlowFetchesSeen);
    EXPECT_EQ(0u, WrongRecords(response));
    EXPECT_EQ(kSlowUs, response.SlowFetches[0].TotalUs);
    EXPECT_EQ(1u, response.SlowFetches[0].ConnectionReused);
}

TEST_F(StatisticsTest, TheNewestOutliersAreKeptAndAResetStartsAgain)
{
    const ULONG64 filed = BLORGFS_SLOW_FETCH_SAMPLES + 3;

    for (ULONG64 i = 1; i <= filed; ++i)
    {
        FileSlowFetch(kSlowUs + i);
    }

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(filed, response.SlowFetchesSeen);
    EXPECT_EQ(0u, WrongRecords(response));
    EXPECT_EQ(kSlowUs + filed, response.SlowFetches[BLORGFS_SLOW_FETCH_SAMPLES - 1].TotalUs);

    BlorgStatisticsReset();
    FileSlowFetch(kSlowUs + 100);
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(1u, response.SlowFetchesSeen);
    EXPECT_EQ(0u, WrongRecords(response));
    EXPECT_EQ(kSlowUs + 100, response.SlowFetches[0].TotalUs);
}

ULONG NonExtendedStride()
{
    ULONG entrySize = C_CAST(ULONG, sizeof(FILESYSTEM_STATISTICS)) + C_CAST(ULONG, sizeof(FAT_STATISTICS));
    return (entrySize + 63) & ~C_CAST(ULONG, 63);
}

ULONG ExtendedStride()
{
    ULONG entrySize = C_CAST(ULONG, sizeof(FILESYSTEM_STATISTICS_EX)) + C_CAST(ULONG, sizeof(FAT_STATISTICS));
    return (entrySize + 63) & ~C_CAST(ULONG, 63);
}

TEST_F(StatisticsTest, FillFsctlBufferNonExtendedMapsFieldsAndClampsToUlong)
{
    Block->UserFileReads = 10;
    Block->UserFileReadBytes = 20;
    Block->UserDiskReads = 30;
    Block->UserFileWrites = 40;
    Block->UserFileWriteBytes = 50;
    Block->UserDiskWrites = 60;
    Block->MetaDataReads = 70;
    Block->MetaDataReadBytes = 80;
    Block->MetaDataDiskReads = 90;
    Block->MetaDataWrites = 100;
    Block->MetaDataWriteBytes = 110;
    Block->MetaDataDiskWrites = 120;

    Block->CreateHits = 1;
    Block->SuccessfulCreates = 2;
    Block->FailedCreates = 3;
    Block->NonCachedReads = 4;
    Block->NonCachedReadBytes = 5;
    Block->NonCachedWrites = 6;
    Block->NonCachedWriteBytes = C_CAST(ULONG64, MAXULONG) + 1000;
    Block->NonCachedDiskReads = 8;
    Block->NonCachedDiskWrites = 9;

    ULONG stride = NonExtendedStride();
    std::vector<unsigned char> buffer(stride, 0xCD);
    ULONG bytesReturned = 0;

    ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsFillFsctlBuffer(buffer.data(), stride, FALSE, &bytesReturned));
    EXPECT_EQ(stride, bytesReturned);

    auto* header = reinterpret_cast<PFILESYSTEM_STATISTICS>(buffer.data());
    EXPECT_EQ(FILESYSTEM_STATISTICS_TYPE_FAT, header->FileSystemType);
    EXPECT_EQ(1, header->Version);
    EXPECT_EQ(stride, header->SizeOfCompleteStructure);
    EXPECT_EQ(10u, header->UserFileReads);
    EXPECT_EQ(20u, header->UserFileReadBytes);
    EXPECT_EQ(30u, header->UserDiskReads);
    EXPECT_EQ(40u, header->UserFileWrites);
    EXPECT_EQ(50u, header->UserFileWriteBytes);
    EXPECT_EQ(60u, header->UserDiskWrites);
    EXPECT_EQ(70u, header->MetaDataReads);
    EXPECT_EQ(80u, header->MetaDataReadBytes);
    EXPECT_EQ(90u, header->MetaDataDiskReads);
    EXPECT_EQ(100u, header->MetaDataWrites);
    EXPECT_EQ(110u, header->MetaDataWriteBytes);
    EXPECT_EQ(120u, header->MetaDataDiskWrites);

    auto* fat = reinterpret_cast<PFAT_STATISTICS>(buffer.data() + sizeof(FILESYSTEM_STATISTICS));
    EXPECT_EQ(1u, fat->CreateHits);
    EXPECT_EQ(2u, fat->SuccessfulCreates);
    EXPECT_EQ(3u, fat->FailedCreates);
    EXPECT_EQ(4u, fat->NonCachedReads);
    EXPECT_EQ(5u, fat->NonCachedReadBytes);
    EXPECT_EQ(6u, fat->NonCachedWrites);
    EXPECT_EQ(MAXULONG, fat->NonCachedWriteBytes) << "a counter above MAXULONG must saturate, not wrap";
    EXPECT_EQ(8u, fat->NonCachedDiskReads);
    EXPECT_EQ(9u, fat->NonCachedDiskWrites);
}

TEST_F(StatisticsTest, FillFsctlBufferExtendedPassesFullWidthCountersUnclamped)
{
    Block->UserFileReadBytes = C_CAST(ULONG64, MAXULONG) + 12345;

    ULONG stride = ExtendedStride();
    std::vector<unsigned char> buffer(stride, 0);
    ULONG bytesReturned = 0;

    ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsFillFsctlBuffer(buffer.data(), stride, TRUE, &bytesReturned));
    EXPECT_EQ(stride, bytesReturned);

    auto* header = reinterpret_cast<PFILESYSTEM_STATISTICS_EX>(buffer.data());
    EXPECT_EQ(FILESYSTEM_STATISTICS_TYPE_FAT, header->FileSystemType);
    EXPECT_EQ(1, header->Version);
    EXPECT_EQ(stride, header->SizeOfCompleteStructure);
    EXPECT_EQ(C_CAST(ULONG64, MAXULONG) + 12345, header->UserFileReadBytes)
        << "the _EX shape is ULONGLONG-wide and must not clamp";
}

TEST_F(StatisticsTest, FillFsctlBufferTooSmallForEvenOneEntry)
{
    ULONG stride = NonExtendedStride();
    std::vector<unsigned char> buffer(stride - 1, 0);
    ULONG bytesReturned = 123;

    EXPECT_EQ(STATUS_BUFFER_TOO_SMALL, BlorgStatisticsFillFsctlBuffer(buffer.data(), stride - 1, FALSE, &bytesReturned));
    EXPECT_EQ(0u, bytesReturned);
}

TEST_F(StatisticsTest, FillFsctlBufferOverflowWhenNotEveryProcessorEntryFits)
{
    ULONG stride = NonExtendedStride();
    std::vector<unsigned char> buffer(stride, 0);
    ULONG bytesReturned = 0;

    ULONG savedProcessorCount = BlorgStatisticsProcessorCount;
    BlorgStatisticsProcessorCount = 2;

    NTSTATUS status = BlorgStatisticsFillFsctlBuffer(buffer.data(), stride, FALSE, &bytesReturned);

    BlorgStatisticsProcessorCount = savedProcessorCount;

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, status);
    EXPECT_EQ(stride, bytesReturned) << "the one entry that did fit must still be written";
}

TEST_F(StatisticsTest, FillFsctlBufferDeviceNotReadyWithNoProcessors)
{
    ULONG stride = NonExtendedStride();
    std::vector<unsigned char> buffer(stride, 0);
    ULONG bytesReturned = 0;

    ULONG savedProcessorCount = BlorgStatisticsProcessorCount;
    BlorgStatisticsProcessorCount = 0;

    NTSTATUS status = BlorgStatisticsFillFsctlBuffer(buffer.data(), stride, FALSE, &bytesReturned);

    BlorgStatisticsProcessorCount = savedProcessorCount;

    EXPECT_EQ(STATUS_DEVICE_NOT_READY, status);
    EXPECT_EQ(0u, bytesReturned);
}

TEST_F(StatisticsTest, RecordLatencyBucketsMicrosecondsAtPowerOfTwoBoundaries)
{
    ULONG64 sum = 0, max = 0;
    ULONG64 buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS] = {};

    struct { LONG64 ticks; ULONG expectedBucket; } cases[] = {
        { 0, 0 },
        { 10, 1 },
        { 19, 1 },
        { 20, 2 },
        { 30, 2 },
        { 40, 3 },
    };

    for (const auto& c : cases)
    {
        BlorgStatisticsRecordLatency(&sum, &max, buckets, c.ticks);
        EXPECT_EQ(1u, buckets[c.expectedBucket])
            << "ticks=" << c.ticks << " did not land in bucket " << c.expectedBucket;
        buckets[c.expectedBucket] = 0;
    }
}

static constexpr ULONG64 kTopBucketFloorMicros =
    1ULL << (BLORGFS_STATISTICS_LATENCY_BUCKETS - 2);

static constexpr LONG64 MicrosToTicks(ULONG64 micros)
{
    return static_cast<LONG64>(micros * 10ULL);
}

TEST_F(StatisticsTest, RecordLatencySaturatesAtTheTopBucketInsteadOfWrapping)
{
    ULONG64 sum = 0, max = 0;
    ULONG64 buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS] = {};

    const ULONG64 firstMicros = kTopBucketFloorMicros;
    const ULONG64 secondMicros = kTopBucketFloorMicros * 64ULL;

    BlorgStatisticsRecordLatency(&sum, &max, buckets, MicrosToTicks(firstMicros));
    BlorgStatisticsRecordLatency(&sum, &max, buckets, MicrosToTicks(secondMicros));

    for (ULONG i = 0; i < BLORGFS_STATISTICS_LATENCY_BUCKETS - 1; ++i)
    {
        EXPECT_EQ(0u, buckets[i]) << "bucket " << i << " must be untouched by a saturating sample";
    }

    EXPECT_EQ(2u, buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS - 1]);
    EXPECT_EQ(firstMicros + secondMicros, sum);
    EXPECT_EQ(secondMicros, max);
}

TEST_F(StatisticsTest, RecordLatencyResolvesSlowFetchesInsteadOfSaturating)
{
    ULONG64 sum = 0, max = 0;
    ULONG64 buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS] = {};

    const ULONG64 observedWorstFetchMicros = 2528253ULL;
    const ULONG64 receiveWatchdogMicros = 30000000ULL;

    BlorgStatisticsRecordLatency(&sum, &max, buckets, MicrosToTicks(observedWorstFetchMicros));
    BlorgStatisticsRecordLatency(&sum, &max, buckets, MicrosToTicks(receiveWatchdogMicros));

    EXPECT_EQ(0u, buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS - 1])
        << "a 2.5 s fetch and a 30 s watchdog timeout must both be resolved, not saturated";

    EXPECT_LT(observedWorstFetchMicros, kTopBucketFloorMicros);
    EXPECT_LT(receiveWatchdogMicros, kTopBucketFloorMicros);
}

TEST_F(StatisticsTest, RecordLatencyIgnoresANegativeElapsedSample)
{
    ULONG64 sum = 111;
    ULONG64 max = 222;
    ULONG64 buckets[BLORGFS_STATISTICS_LATENCY_BUCKETS] = {};
    buckets[3] = 5;

    BlorgStatisticsRecordLatency(&sum, &max, buckets, -1);

    EXPECT_EQ(111u, sum) << "a negative elapsed sample (clock went backward) must be a no-op";
    EXPECT_EQ(222u, max);
    EXPECT_EQ(5u, buckets[3]);
}

}
