#pragma once

//
// BlorgStatisticsForCurrentProcessor() with no NULL check -- Statistics.h's
// "every accessor tolerates that" promise covers the counter macros, not
// call sites written that way. Bracketing the whole process with one
// Initialize/Cleanup pair, the same way DriverEntry/DriverUnload bracket
// the real driver's lifetime, is what makes the table live for every test
// in this binary. Include it in exactly one test file of a target.
//
class StatisticsEnvironment : public ::testing::Environment
{
public:
    void SetUp() override
    {
        ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());

        //
        // This table lives for the whole binary, not one test. Without
        // this, the first test whose SetUp() calls ShimReset() would wipe
        // it from the model's object ledger, and the first later free of
        // it (StatisticsLifecycleTest.CleanupThenInitializeRoundTrips)
        // would trip "destroyed more times than created" for an
        // allocation the model no longer remembers creating.
        //
        KmAbsorbBaseline();
    }

    void TearDown() override
    {
        BlorgStatisticsCleanup();
    }
};

static ::testing::Environment* const StatisticsEnvironmentRegistration =
    ::testing::AddGlobalTestEnvironment(new StatisticsEnvironment());
