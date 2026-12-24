//
// CBMC proof harness for how the real Statistics.c starts a new window.
//
// Two processors, each with any counters at all. A reset must leave the fetch
// depth the read-ahead policy goes by as it was, and nothing else of the last
// window behind. A query takes what had settled by then off the fetch counters,
// and may be overtaken by a reset between summing them and doing so, which
// leaves it with a mark that has nothing to do with its sums. Any marks are
// tried, so that is every such meeting.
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
// Everything Statistics.c clears is made of whole counters.
//
static VOID ZeroCounters(PVOID Destination, SIZE_T Length)
{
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

__int64 KmSchedReadLong64(__int64 volatile* Source, int Order)
{
    return *Source;
}

LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Frequency)
{
    LARGE_INTEGER now;

    return now;
}

static ULONG64 AnyCount(void)
{
    ULONG64 count;
    __CPROVER_assume(count < (1ULL << 32));

    return count;
}

//
// Up to four billion fetches of each kind a processor, which keeps CBMC quick,
// and no more settled than issued.
//
static void AnyTable(BLORGFS_STATISTICS Table[PROCESSORS])
{
    BlorgStatisticsTable = Table;
    BlorgStatisticsEntryStride = sizeof(Table[0]);
    BlorgStatisticsProcessorCount = PROCESSORS;

    for (ULONG i = 0; i < PROCESSORS; ++i)
    {
        Table[i].FetchesIssued = AnyCount();
        Table[i].FetchesCompleted = AnyCount();
        Table[i].FetchesFailed = AnyCount();
    }

    __CPROVER_assume(Table[0].FetchesIssued + Table[1].FetchesIssued >=
        Table[0].FetchesCompleted + Table[1].FetchesCompleted + Table[0].FetchesFailed + Table[1].FetchesFailed);
}

void StatisticsResetHarness(void)
{
    BLORGFS_STATISTICS table[PROCESSORS];
    AnyTable(table);

    const LONG64 active = BlorgStatisticsFetchesActive();
    const ULONG64 completed = table[0].FetchesCompleted + table[1].FetchesCompleted;
    const ULONG64 failed = table[0].FetchesFailed + table[1].FetchesFailed;

    BlorgStatisticsReset();

    __CPROVER_assert(active == BlorgStatisticsFetchesActive(), "the fetches in flight are still counted");
    __CPROVER_assert(completed == StatisticsEpochCompleted && failed == StatisticsEpochFailed,
        "what had settled is what the next query takes off");

    ULONG processor;
    ULONG field;
    __CPROVER_assume(processor < PROCESSORS && field < sizeof(table[0]) / sizeof(ULONG64));

    const SIZE_T offset = field * sizeof(ULONG64);

    if (FIELD_OFFSET(BLORGFS_STATISTICS, FetchesIssued) != offset &&
        FIELD_OFFSET(BLORGFS_STATISTICS, FetchesCompleted) != offset &&
        FIELD_OFFSET(BLORGFS_STATISTICS, FetchesFailed) != offset)
    {
        __CPROVER_assert(0 == C_CAST(const ULONG64*, &table[processor])[field], "every other counter starts again");
        REACHED("a counter was cleared");
    }
}

void StatisticsQueryHarness(void)
{
    static BLORGFS_STATISTICS table[PROCESSORS];
    static BLORGFS_STATISTICS_RESPONSE response;
    ULONG64 completedMark;
    ULONG64 failedMark;
    AnyTable(table);
    __CPROVER_assume(completedMark < (1ULL << 33) && failedMark < (1ULL << 33));

    StatisticsEpochCompleted = completedMark;
    StatisticsEpochFailed = failedMark;

    BlorgStatisticsQuery(&response);

    const ULONG64 issued = table[0].FetchesIssued + table[1].FetchesIssued;
    const ULONG64 completed = table[0].FetchesCompleted + table[1].FetchesCompleted;
    const ULONG64 failed = table[0].FetchesFailed + table[1].FetchesFailed;

    __CPROVER_assert(response.Totals.FetchesCompleted <= completed && response.Totals.FetchesFailed <= failed &&
        response.Totals.FetchesIssued <= issued,
        "no more fetches are reported than there were");

    if (completedMark <= completed && failedMark <= failed)
    {
        __CPROVER_assert(response.Totals.FetchesCompleted == completed - completedMark &&
            response.Totals.FetchesFailed == failed - failedMark, "what had settled by the reset is taken off");
        __CPROVER_assert(response.Totals.FetchesIssued == issued - (completedMark + failedMark),
            "and off what was issued, so a fetch in flight then counts in this window");
        REACHED("the window began before the query");
    }
    else
    {
        REACHED("a reset overtook the query");
    }
}
