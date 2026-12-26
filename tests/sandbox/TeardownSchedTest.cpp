int DrainIssued(void* Parameter)
{
    const DrainProof* proof = (const DrainProof*)Parameter;

    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 0);

    return !proof->Issuing;
}


    // The caller being refused reads the gate, and is itself in the driver.
    KmSchedWaitUntilClaim(DrainIssued, Parameter, Nothing, Parameter, "the refused caller to leave");
    KmRetireLocks();
}

void CacheSetup(void* Parameter)
{
    CacheProof* proof = (CacheProof*)Parameter;

    CacheUnderProof = proof;
    CacheStart(proof);
void CacheFillBody()
{
    for (SIZE_T i = 0; i < sizeof(CacheBody); ++i)
    {
        CacheBody[i] = (unsigned char)(i * 7 + (i >> 13));
    }
}

//
// A read served in two parts, each finished on a thread of its own beside the
// one still issuing them. It must be handed back once, after the last part,
// and leave nothing pinned: the teardown waits for the cache's cleanup. With
// one part failing it is handed back to be fetched whole, once as well.
//
struct PartsProof
{
    CacheProof Cache;
    bool Fails;
    long Completions;

    long Early;
    long WrongCompletions;
    long WrongOutcomes;
};

alignas(PAGE_SIZE) unsigned char PartsBuffer[2 * kBlock];

PartsProof* PartsUnderProof;

void PartsCompleted(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch)
{
    PartsProof* proof = PartsUnderProof;

    (void)Irp;

    KmSchedNoteFootprint(&proof->Completions, sizeof(long), 1);
    proof->Completions++;
    proof->Early += (2 != DiskCacheModelIrps(IRP_MJ_READ) || 0 != DiskCacheModelHeld());
    proof->WrongOutcomes += (2 * kBlock != Valid || 0 != Fetches || proof->Fails != (FALSE != Refetch) || proof->Fails == NT_SUCCESS(Status));

    if (!proof->Fails)
    {
        proof->WrongOutcomes += (0 != memcmp(PartsBuffer, CacheBody, sizeof(PartsBuffer)));
    }
}

void PartsReadThread(void* Parameter)
{
    PartsProof* proof = (PartsProof*)Parameter;
    ULONG fetches = 0;

    proof->WrongOutcomes += !BlorgDiskCacheRead(&proof->Cache.Irp, &proof->Cache.Key, nullptr, 0, 2 * kBlock, 2 * kBlock, &fetches, PartsCompleted);
}

int PartsHeld(void* Parameter)
{
    (void)Parameter;

    return 0 != DiskCacheModelHeld();
}

void PartsCompleteThread(void* Parameter)
{
    KmSchedWaitUntilClaim(PartsHeld, Parameter, Nothing, Parameter, "a part to complete");
    DiskCacheModelCompleteOne();
}

void PartsSetup(void* Parameter)
{
    PartsProof* proof = (PartsProof*)Parameter;

    PartsUnderProof = proof;
    CacheStart(&proof->Cache);

    // The third block is filled between the first two, which puts those two
    // in slots that do not follow each other.
    CacheAdmit(&proof->Cache, 0, sizeof(CacheBody));

    for (ULONG block : { 0u, 2u, 1u })
    {
        CacheAdmit(&proof->Cache, block * kBlock, kBlock);
    }

    ShimDrainWorkItems();

    proof->Completions = 0;
    proof->Cache.Irp = {};
    proof->Cache.Irp.MdlAddress = IoAllocateMdl(PartsBuffer, sizeof(PartsBuffer), FALSE, FALSE, nullptr);
    memset(PartsBuffer, 0, sizeof(PartsBuffer));

    DiskCacheModelHold(TRUE);

    if (proof->Fails)
    {
        DiskCacheModelFailNext(IRP_MJ_READ, STATUS_DEVICE_REMOVED);
    }

    KmSchedSpawn(PartsReadThread, proof);
    KmSchedSpawn(PartsCompleteThread, proof);
    KmSchedSpawn(PartsCompleteThread, proof);
}

void PartsTeardown(void* Parameter)
{
    PartsProof* proof = (PartsProof*)Parameter;

    proof->WrongCompletions += (1 != proof->Completions);

    BlorgDiskCacheCleanup();
    IoFreeMdl(proof->Cache.Irp.MdlAddress);
    global.FileSystemDeviceObject = nullptr;
}

TEST_F(TeardownSchedTest, ACachedReadInPartsIsHandedBackOnce)
{
    static PartsProof proof;

    CacheFillBody();

    for (bool fails : { false, true })
    {
        proof = {};
        proof.Fails = fails;

        ASSERT_NO_FATAL_FAILURE(Prove(PartsSetup, PartsTeardown, &proof));

        EXPECT_EQ(0, proof.Early) << "handed back with a part still to come";
        EXPECT_EQ(0, proof.WrongCompletions) << "handed back twice, or never";
        EXPECT_EQ(0, proof.WrongOutcomes);
    }
}

    BlorgDiskCacheIndexSetLive(&proof->Index, TRUE);
