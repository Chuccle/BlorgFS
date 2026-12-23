//
// Driver load, mount and unload through the real Driver.c: DriverEntry, the
// dispatch table it fills, and the teardown an unload and every failed load
// share.
//
// The leak checks are the point. A step added to DriverEntry or to the
// volume's creation without its undo shows up here as a device, a pool
// block or a work item still live, at whichever failure strands it.
//

#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
}

namespace
{

class DriverTest : public ::testing::Test
{
protected:
    //
    // DriverEntry sets up state the rest of this binary's tests keep for
    // the whole process (StatisticsEnvironment.h, PathCacheTest.cpp), so
    // each test gives it up first and puts it back afterwards.
    //
    void SetUp() override
    {
        ShimReset();
        RegistryModelReset();
        SandboxSocketsReset();
        DriverModelMountManager(TRUE, STATUS_SUCCESS);

        BlorgStatisticsCleanup();
        BlorgPathCacheCleanup();

        Saved = global;
        memset(&global, 0, sizeof(global));
        memset(&Driver, 0, sizeof(Driver));

        for (int i = 0; i < KmObjectMax; ++i)
        {
            LiveBefore[i] = KmObjectsLive((KM_OBJECT)i);
        }
    }

    void TearDown() override
    {
        DriverModelFailDeviceAt(-1);
        DriverModelOnRegister(nullptr);
        ShimPoolFailAt(-1);
        RegistryModelReset();

        global = Saved;
        BlorgPathCacheInit();
        ASSERT_EQ(STATUS_SUCCESS, BlorgStatisticsInitialize());
        ASSERT_EQ(STATUS_SUCCESS, BlorgInitialiseHttpClient());

        KmAssertQuiescent("DriverTest teardown");
    }

    NTSTATUS Load()
    {
        UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\System\\BlorgFS");

        return DriverEntry(&Driver, &path);
    }

    //
    // Offers the driver its disk device to mount, as the I/O manager does,
    // through the dispatch table DriverEntry filled.
    //
    NTSTATUS Mount()
    {
        IO_STACK_LOCATION stack = {};
        IRP irp = {};

        stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
        stack.MinorFunction = IRP_MN_MOUNT_VOLUME;
        stack.Parameters.MountVolume.DeviceObject = global.DiskDeviceObject;
        stack.Parameters.MountVolume.Vpb = &Vpb;
        irp.StackLocation = &stack;
        Vpb = {};

        return Driver.MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL](global.FileSystemDeviceObject, &irp);
    }

    void ExpectNothingLeft(const std::string& After)
    {
        const DRIVER_MODEL_COUNTS counts = DriverModelCounts();

        EXPECT_EQ(0, counts.Devices) << After;
        EXPECT_EQ(0, counts.SymbolicLinks) << After;
        EXPECT_EQ(0, counts.FileSystems) << After;
        EXPECT_EQ(0, counts.NotifySyncs) << After;

        for (int i = 0; i < KmObjectMax; ++i)
        {
            EXPECT_EQ(LiveBefore[i], KmObjectsLive((KM_OBJECT)i)) << After << ", object kind " << i;
        }

        EXPECT_EQ(nullptr, global.FileSystemDeviceObject) << After;
        EXPECT_EQ(nullptr, global.DiskDeviceObject) << After;
        EXPECT_EQ(nullptr, global.VolumeDeviceObject) << After;
        EXPECT_EQ(nullptr, global.RemoteAddressInfo) << After;
        EXPECT_EQ(nullptr, global.RemoteHostAnsi) << After;
        EXPECT_EQ(nullptr, global.RemoteHostSniAnsi) << After;
    }

    DRIVER_OBJECT Driver;
    VPB Vpb;
    struct GLOBAL Saved;
    long LiveBefore[KmObjectMax];
};

TEST_F(DriverTest, LoadsMountsAndUnloadsLeavingNothing)
{
    ASSERT_EQ(STATUS_SUCCESS, Load());

    EXPECT_EQ(2, DriverModelCounts().Devices);
    EXPECT_EQ(1, DriverModelCounts().FileSystems);
    EXPECT_FALSE(BooleanFlagOn(global.FileSystemDeviceObject->Flags, DO_DEVICE_INITIALIZING));
    EXPECT_FALSE(BooleanFlagOn(global.DiskDeviceObject->Flags, DO_DEVICE_INITIALIZING));
    EXPECT_STREQ(BLORGFS_DDO_STRING, DriverModelArrival());
    EXPECT_EQ((ULONG)BLORGFS_SOCKET_PREWARM_COUNT, SandboxPrewarmRequested());

    ASSERT_EQ(STATUS_SUCCESS, Mount());

    ASSERT_NE(nullptr, global.VolumeDeviceObject);
    EXPECT_EQ(global.VolumeDeviceObject, Vpb.DeviceObject);
    EXPECT_TRUE(BooleanFlagOn(Vpb.Flags, VPB_MOUNTED));
    EXPECT_FALSE(BooleanFlagOn(global.VolumeDeviceObject->Flags, DO_DEVICE_INITIALIZING));

    Driver.DriverUnload(&Driver);

    ExpectNothingLeft("unload");
}

//
// Nodes nothing has retired yet are the unload's to free, and they come
// from lookaside lists it deletes in the same pass.
//
TEST_F(DriverTest, UnloadFreesTheNodesStillInTheTree)
{
    ASSERT_EQ(STATUS_SUCCESS, Load());
    ASSERT_EQ(STATUS_SUCCESS, Mount());

    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\films\\one.mkv");
    DIRECTORY_ENTRY_METADATA meta = {};
    PCOMMON_CONTEXT node = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, BlorgInsertByPath(BlorgGetVolumeDeviceExtension(global.VolumeDeviceObject)->RootDcb,
        &path, &meta, global.VolumeDeviceObject, &node));

    Driver.DriverUnload(&Driver);

    ExpectNothingLeft("unload with a populated tree");
}

//
// A volume can be offered to the driver from another thread as soon as the
// filesystem is registered, so what a mounted volume reads must already be
// set. It used to be read from the registry afterwards.
//
TEST_F(DriverTest, ConfigurationIsSettledBeforeTheFilesystemIsRegistered)
{
    static bool settled;
    settled = false;

    DriverModelOnRegister([]
    {
        settled = global.RemoteAddressInfo && global.RemoteHostAnsi && global.ChangeFeed &&
            0 != global.ReadAheadGranularity && 0 != global.SubtreeEntries;
    });

    ASSERT_EQ(STATUS_SUCCESS, Load());
    EXPECT_TRUE(settled);

    Driver.DriverUnload(&Driver);
}

TEST_F(DriverTest, DefaultsToThePlaintextBackendAndNamesItsPort)
{
    ASSERT_EQ(STATUS_SUCCESS, Load());

    EXPECT_STREQ(L"10.0.50.17", SandboxResolvedHost());
    EXPECT_STREQ(L"8080", SandboxResolvedPort());
    EXPECT_STREQ("10.0.50.17:8080", global.RemoteHostAnsi);
    EXPECT_EQ(nullptr, global.RemoteHostSniAnsi);

    Driver.DriverUnload(&Driver);
}

//
// TLS moves the default port to 443, which the Host header leaves out, and
// an address literal must not be sent as SNI (RFC 6066 section 3).
//
TEST_F(DriverTest, TlsToAnAddressOmitsThePortAndSni)
{
    const ULONG enabled = 1;
    RegistryModelValue(L"TlsEnabled", REG_DWORD, &enabled, sizeof(enabled));

    ASSERT_EQ(STATUS_SUCCESS, Load());

    EXPECT_STREQ(L"443", SandboxResolvedPort());
    EXPECT_STREQ("10.0.50.17", global.RemoteHostAnsi);
    EXPECT_EQ(nullptr, global.RemoteHostSniAnsi);

    Driver.DriverUnload(&Driver);
}

TEST_F(DriverTest, TlsToANameSendsItAsSni)
{
    const ULONG enabled = 1;
    const WCHAR host[] = L"media.example";
    RegistryModelValue(L"TlsEnabled", REG_DWORD, &enabled, sizeof(enabled));
    RegistryModelValue(L"RemoteHost", REG_SZ, host, sizeof(host));

    ASSERT_EQ(STATUS_SUCCESS, Load());

    EXPECT_STREQ(L"media.example", SandboxResolvedHost());
    EXPECT_STREQ("media.example", global.RemoteHostAnsi);
    EXPECT_STREQ("media.example", global.RemoteHostSniAnsi);

    Driver.DriverUnload(&Driver);
    ExpectNothingLeft("unload with TLS on");
}

//
// The arrival notification only costs executable launch from the volume,
// so neither a missing mount manager nor its refusal fails the load.
//
TEST_F(DriverTest, LoadSurvivesTheMountManager)
{
    DriverModelMountManager(FALSE, STATUS_SUCCESS);
    ASSERT_EQ(STATUS_SUCCESS, Load());
    Driver.DriverUnload(&Driver);
    ExpectNothingLeft("unload without a mount manager");

    DriverModelMountManager(TRUE, STATUS_INVALID_PARAMETER);
    ASSERT_EQ(STATUS_SUCCESS, Load());
    Driver.DriverUnload(&Driver);
    ExpectNothingLeft("unload after a refused notification");
}

TEST_F(DriverTest, TransportFailuresFailTheLoadAndLeaveNothing)
{
    SandboxFailNextClientInitWith(STATUS_INSUFFICIENT_RESOURCES);
    EXPECT_EQ(STATUS_FAILED_DRIVER_ENTRY, Load());
    ExpectNothingLeft("no WSK client");

    SandboxFailNextResolveWith(STATUS_NOT_FOUND);
    EXPECT_EQ(STATUS_FAILED_DRIVER_ENTRY, Load());
    ExpectNothingLeft("no backend address");
}

TEST_F(DriverTest, DeviceCreationFailuresLeaveNothing)
{
    DriverModelFailDeviceAt(0);
    EXPECT_EQ(STATUS_FAILED_DRIVER_ENTRY, Load());
    ExpectNothingLeft("no filesystem device");

    DriverModelFailDeviceAt(1);
    EXPECT_EQ(STATUS_FAILED_DRIVER_ENTRY, Load());
    ExpectNothingLeft("no disk device");

    ASSERT_EQ(STATUS_SUCCESS, Load());
    DriverModelFailDeviceAt(0);
    EXPECT_FALSE(NT_SUCCESS(Mount()));
    EXPECT_EQ(nullptr, global.VolumeDeviceObject);
    Driver.DriverUnload(&Driver);
    ExpectNothingLeft("no volume device");
}

//
// Fails each pool allocation of a load and mount in turn. Some are
// optional and the load carries on without them; whichever way it goes,
// nothing may be left once it is over.
//
TEST_F(DriverTest, EveryAllocationFailureLeavesNothing)
{
    bool failedLoad = false;
    bool failedMount = false;

    for (LONG i = 0;; ++i)
    {
        const std::string after = "allocation " + std::to_string(i) + " failed";

        ShimPoolFailAt(i);

        if (NT_SUCCESS(Load()))
        {
            failedMount |= !NT_SUCCESS(Mount());
            Driver.DriverUnload(&Driver);
        }
        else
        {
            failedLoad = true;
        }

        const bool reached = i < ShimPoolAllocations();

        ExpectNothingLeft(after);

        if (!reached || HasFailure())
        {
            break;
        }
    }

    EXPECT_TRUE(failedLoad);
    EXPECT_TRUE(failedMount);
}

} // namespace
