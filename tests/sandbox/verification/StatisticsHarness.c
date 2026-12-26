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

