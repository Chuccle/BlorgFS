#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "SchedProof.h"

namespace
{

struct OutlierProof
{
    BLORGFS_STATISTICS_RESPONSE Response;
    LONG64 Total;
    bool Resets;

    long Torn;
    long Seen;
    long Reset;
};

void OutlierFile(OutlierProof* proof, ULONG64 Which)
{
    const LONG64 part = (LONG64)Which * proof->Total;

    BlorgStatisticsRecordSlowFetch(part, part, part, part, part, part, Which, FALSE);
}

void OutlierFirstThread(void* Parameter)
{
    OutlierFile((OutlierProof*)Parameter, 1);
}

void OutlierSecondThread(void* Parameter)
{
    OutlierFile((OutlierProof*)Parameter, 2);
}

void OutlierQuery(OutlierProof* proof)
{
    BlorgStatisticsQuery(&proof->Response);

    proof->Torn += (proof->Response.EpochQpc > proof->Response.NowQpc);

    for (ULONG64 i = 0; i < proof->Response.SlowFetchesSeen; ++i)
    {
        const BLORGFS_SLOW_FETCH* fetch = &proof->Response.SlowFetches[i];

        proof->Torn += (i + 1 != fetch->Sequence || fetch->TotalUs != fetch->BodyUs ||
            fetch->TotalUs != fetch->Bytes * (ULONG64)(proof->Total / proof->Response.QpcFrequency) * 1000000);
    }
}

void OutlierQueryThread(void* Parameter)
{
    OutlierProof* proof = (OutlierProof*)Parameter;

    OutlierQuery(proof);
    proof->Seen += (2 == proof->Response.SlowFetchesSeen);
}

void OutlierResetThread(void* Parameter)
{
    (void)Parameter;

    BlorgStatisticsReset();
}

// The counters are kept per processor without a lock, so a reset or a query may
// miss an update.
void OutlierSetup(void* Parameter)
{
    KmSchedAllowRaces(BlorgStatisticsTable, (size_t)BlorgStatisticsProcessorCount * BlorgStatisticsEntryStride, 1);
    BlorgStatisticsReset();

    KmSchedSpawn(OutlierFirstThread, Parameter);
    KmSchedSpawn(OutlierQueryThread, Parameter);
    KmSchedSpawn(((const OutlierProof*)Parameter)->Resets ? OutlierResetThread : OutlierSecondThread, Parameter);
}

void OutlierTeardown(void* Parameter)
{
    OutlierProof* proof = (OutlierProof*)Parameter;

    OutlierQuery(proof);
    proof->Reset += (0 == proof->Response.SlowFetchesSeen);

    BlorgStatisticsReset();
}

TEST(StatisticsSchedTest, NoInterleavingTearsTheSlowFetches)
{
    static OutlierProof proof;

    proof = {};
    BlorgStatisticsQuery(&proof.Response);
    proof.Total = 10 * (LONG64)proof.Response.QpcFrequency;

    ASSERT_NO_FATAL_FAILURE(Prove(OutlierSetup, OutlierTeardown, &proof));

    proof.Resets = true;
    ASSERT_NO_FATAL_FAILURE(Prove(OutlierSetup, OutlierTeardown, &proof));

    EXPECT_EQ(0, proof.Torn) << "a query returned a record of two fetches, or out of order";
    EXPECT_GT(proof.Seen, 0) << "no schedule queried after both fetches";
    EXPECT_GT(proof.Reset, 0) << "no schedule reset after the fetch";
}

}
