//
// CBMC proof harness for how the real Statistics.c starts a new window, and
// for its outlier records.
//
// Two processors, each with any counters at all. A reset must leave nothing of
// the last window behind but the fetches in flight, which count as issued in
// the one it starts.
//
// The outliers are proved for any number of threads by what each does with
// their lock. Taking it finds the ring in any state another thread may leave,
// letting go must leave it in one, and between the two it holds anything at
// all, so code that uses it without the lock is found out.
//

#include "Proof.h"
#include "Driver.h"

#undef RtlZeroMemory
#define RtlZeroMemory ZeroCounters
static VOID ZeroCounters(PVOID Destination, SIZE_T Length);

#include "Statistics.c"

#define PROCESSORS 2

struct GLOBAL global;

//
// Everything Statistics.c clears is made of whole counters. A response is
// cleared at once, which spares the outlier proof a loop the length of it.
//
static VOID ZeroCounters(PVOID Destination, SIZE_T Length)
{
    static const BLORGFS_STATISTICS_RESPONSE nothing;

    if (sizeof(nothing) == Length)
    {
        *C_CAST(PBLORGFS_STATISTICS_RESPONSE, Destination) = nothing;
        return;
    }

    __CPROVER_assert(0 == Length % sizeof(ULONG64), "whole counters are cleared");

    for (SIZE_T i = 0; i < Length / sizeof(ULONG64); ++i)
    {
        C_CAST(PULONG64, Destination)[i] = 0;
    }
}

int KmSchedOrderAt(int Order, const char* File, int Line)
{
    return Order;
}

long KmSchedReadLong(long volatile* Source, int Order)
{
    return *Source;
}

ULONG KeGetCurrentProcessorIndex(VOID)
{
    ULONG index;
    __CPROVER_assume(index < BlorgStatisticsProcessorCount);

    return index;
}

static ULONG InFlight; // Any number, as Read.c would count them

ULONG BlorgReadFetchesInFlight(VOID)
{
    return InFlight;
}

static ULONG64 Clock;

LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Frequency)
{
    LARGE_INTEGER now;
    __CPROVER_assume(now.QuadPart > C_CAST(LONG64, Clock));
    Clock = C_CAST(ULONG64, now.QuadPart);

    return now;
}

//
// Every phase of a fetch filed here has its own length, in microseconds.
//
enum { TotalUs = BLORGFS_SLOW_FETCH_THRESHOLD_US, AcquireUs = 1, SendUs = 2, WaitUs = 3, TtfbUs = 4, BodyUs = 5 };

static BOOLEAN Shared; // Set by the harness whose ring other threads use
static ULONG LockTaken;
static BOOLEAN LockHeld;
static ULONG64 SeenAtLock;
static ULONG64 Added; // While the lock was last held

//
// Whether the ring holds the newest of the outliers seen, whole and stamped in
// order, up to now. By slot, whose latest outlier is n.
//
static BOOLEAN RingIsWhole(void)
{
    BOOLEAN whole = TRUE;

    for (ULONG slot = 0; slot < BLORGFS_SLOW_FETCH_SAMPLES; ++slot)
    {
        const BLORGFS_SLOW_FETCH* f = &StatisticsSlow.Ring[slot];
        const BLORGFS_SLOW_FETCH* before = &StatisticsSlow.Ring[(slot + BLORGFS_SLOW_FETCH_SAMPLES - 1) % BLORGFS_SLOW_FETCH_SAMPLES];
        const ULONG64 since = (StatisticsSlow.Seen - 1 - slot) % BLORGFS_SLOW_FETCH_SAMPLES;
        const ULONG64 n = StatisticsSlow.Seen - since;
        const BOOLEAN filed = StatisticsSlow.Seen > slot;
        const BOOLEAN oldest = 1 == n || BLORGFS_SLOW_FETCH_SAMPLES - 1 == since;

        whole = whole && (!filed || (f->Sequence == n && f->CompletedQpc <= Clock &&
            (oldest || f->CompletedQpc > before->CompletedQpc) &&
            f->TotalUs == TotalUs && f->AcquireUs == AcquireUs && f->SendUs == SendUs &&
            f->WaitUs == WaitUs && f->TtfbUs == TtfbUs && f->BodyUs == BodyUs));
    }

    return whole;
}

static void AnyRing(void)
{
    if (!Shared)
    {
        return;
    }

    BLORGFS_SLOW_FETCH any[BLORGFS_SLOW_FETCH_SAMPLES];
    ULONG64 seen;

    StatisticsSlow.Seen = seen;

    for (ULONG i = 0; i < BLORGFS_SLOW_FETCH_SAMPLES; ++i)
    {
        StatisticsSlow.Ring[i] = any[i];
    }
}

unsigned char KmAcquireLock(KM_LOCK* Lock)
{
    __CPROVER_assert(!LockHeld, "the lock is not taken twice");

    AnyRing();
    __CPROVER_assume(!Shared || (StatisticsSlow.Seen < (1ULL << 32) && RingIsWhole()));

    LockHeld = TRUE;
    LockTaken++;
    SeenAtLock = StatisticsSlow.Seen;

    return PASSIVE_LEVEL;
}

void KmReleaseLock(KM_LOCK* Lock, unsigned char OldIrql)
{
    __CPROVER_assert(LockHeld, "only a lock that is held is let go");
    __CPROVER_assert(!Shared || RingIsWhole(), "the ring is left whole");

    LockHeld = FALSE;
    Added = StatisticsSlow.Seen - SeenAtLock;

    AnyRing();
}

void StatisticsResetHarness(void)
{
    BLORGFS_STATISTICS table[PROCESSORS];
    ULONG inFlight;

    BlorgStatisticsTable = table;
    BlorgStatisticsEntryStride = sizeof(table[0]);
    BlorgStatisticsProcessorCount = PROCESSORS;
    InFlight = inFlight;

    BlorgStatisticsReset();

    __CPROVER_assert(inFlight == table[0].FetchesIssued + table[1].FetchesIssued,
        "the fetches in flight count in the new window");

    ULONG processor;
    ULONG field;
    __CPROVER_assume(processor < PROCESSORS && field < sizeof(table[0]) / sizeof(ULONG64));

    if (FIELD_OFFSET(BLORGFS_STATISTICS, FetchesIssued) != field * sizeof(ULONG64))
    {
        __CPROVER_assert(0 == C_CAST(const ULONG64*, &table[processor])[field], "every other counter starts again");
        REACHED("a counter was cleared");
    }
}

//
// No processors, as the counters have no part in this.
//
void StatisticsOutlierHarness(void)
{
    static BLORGFS_STATISTICS_RESPONSE response;
    ULONG which;
    ULONG64 bytes;
    BOOLEAN reused;

    Shared = TRUE;
    BlorgStatisticsProcessorCount = 0;
    StatisticsQpcFrequency = 1000000;
    StatisticsSlowFetchThresholdQpc = TotalUs;
    AnyRing();

    if (0 == which)
    {
        BlorgStatisticsRecordSlowFetch(TotalUs, AcquireUs, SendUs, WaitUs, TtfbUs, BodyUs, bytes, reused);

        __CPROVER_assert(1 == Added, "the fetch is filed once");
        REACHED("a fetch was filed");
    }
    else if (1 == which)
    {
        BlorgStatisticsReset();
        REACHED("the window was reset");
    }
    else
    {
        BlorgStatisticsQuery(&response);

        const ULONG64 kept = min(response.SlowFetchesSeen, BLORGFS_SLOW_FETCH_SAMPLES);
        ULONG64 i;
        __CPROVER_assume(i < BLORGFS_SLOW_FETCH_SAMPLES);

        const BLORGFS_SLOW_FETCH* f = &response.SlowFetches[i];

        if (i < kept)
        {
            __CPROVER_assert(f->Sequence == response.SlowFetchesSeen - kept + i + 1,
                "the newest are returned, oldest first");
            __CPROVER_assert(f->TotalUs == TotalUs && f->AcquireUs == AcquireUs && f->SendUs == SendUs &&
                f->WaitUs == WaitUs && f->TtfbUs == TtfbUs && f->BodyUs == BodyUs, "each is of one fetch");
            REACHED("a record was returned");
        }
        else
        {
            __CPROVER_assert(0 == f->Sequence, "a slot with no outlier says so");
            REACHED("a slot was empty");
        }
    }

    __CPROVER_assert(1 == LockTaken && !LockHeld, "the ring is used under one hold of its lock");
}
