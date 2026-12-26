#pragma once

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

static ::testing::Environment* const StatisticsEnvironmentRegistration =
    ::testing::AddGlobalTestEnvironment(new StatisticsEnvironment());
