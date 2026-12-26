ULONG KeGetCurrentProcessorIndex(VOID)
{
    ULONG index;
    __CPROVER_assume(index < BlorgStatisticsProcessorCount);

    return index;
}

static ULONG InFlight;

ULONG BlorgReadFetchesInFlight(VOID)
{
    return InFlight;
}
