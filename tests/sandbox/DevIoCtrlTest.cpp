#include <gtest/gtest.h>

#include <memory>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "..\..\src\TlsHandshake.h"
#include <mountdev.h>
#include <ntdddisk.h>
#include <ntddstor.h>
#include <ntddvol.h>
}

#include "DeviceKindScope.h"

namespace
{

#define BLORGFS_TEST_IOCTL_SET_TLS_PIN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)

void EnsureTlsPinLockInitialized()
{
    static bool initialized = false;

    if (!initialized)
    {
        BlorgTlsHandshakeGlobalInit();
        initialized = true;
    }
}

class DevIoCtrlTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();
        EnsureTlsPinLockInitialized();

        Fsdo = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Fsdo);
        global.FileSystemDeviceObject = Fsdo;

        Ddo = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Ddo);
        global.DiskDeviceObject = Ddo;
    }

    void TearDown() override
    {
        StructsModelDestroyVolume(Fsdo);
        StructsModelDestroyVolume(Ddo);

        KmAssertQuiescent("DevIoCtrlTest teardown");
    }

    struct IoctlRequest
    {
        IO_STACK_LOCATION Stack;
        IRP Irp;
        std::vector<unsigned char> SystemBuffer;
    };

    IoctlRequest* PrepareIoctl(PDEVICE_OBJECT device, ULONG code,
        ULONG inputLength, ULONG outputLength)
    {
        Requests.push_back(std::make_unique<IoctlRequest>());
        IoctlRequest* req = Requests.back().get();

        ULONG bufferSize = (inputLength > outputLength) ? inputLength : outputLength;
        req->SystemBuffer.assign(bufferSize ? bufferSize : 1, 0xCD);

        memset(&req->Stack, 0, sizeof(req->Stack));
        memset(&req->Irp, 0, sizeof(req->Irp));

        req->Stack.MajorFunction = IRP_MJ_DEVICE_CONTROL;
        req->Stack.DeviceObject = device;
        req->Stack.Parameters.DeviceIoControl.IoControlCode = code;
        req->Stack.Parameters.DeviceIoControl.InputBufferLength = inputLength;
        req->Stack.Parameters.DeviceIoControl.OutputBufferLength = outputLength;

        req->Irp.StackLocation = &req->Stack;
        req->Irp.AssociatedIrp.SystemBuffer = req->SystemBuffer.data();

        return req;
    }

    PDEVICE_OBJECT Fsdo = nullptr;
    PDEVICE_OBJECT Ddo = nullptr;
    std::vector<std::unique_ptr<IoctlRequest>> Requests;
};

TEST_F(DevIoCtrlTest, StatisticsQueryWithAMatchingRevisionSucceeds)
{
    const ULONG size = (ULONG)sizeof(BLORGFS_STATISTICS_RESPONSE);
    IoctlRequest* req = PrepareIoctl(Fsdo, IOCTL_BLORGFS_QUERY_STATISTICS, size, size);

    auto* request = reinterpret_cast<PBLORGFS_STATISTICS_RESPONSE>(req->SystemBuffer.data());
    memset(request, 0, size);
    request->Version = BLORGFS_STATISTICS_VERSION;
    request->SizeOfStruct = size;

    EXPECT_EQ(STATUS_SUCCESS, BlorgDeviceControl(Fsdo, &req->Irp));
    EXPECT_EQ((ULONG_PTR)size, req->Irp.IoStatus.Information);
}

TEST_F(DevIoCtrlTest, StatisticsQueryWithAWrongRevisionIsRejected)
{
    const ULONG size = (ULONG)sizeof(BLORGFS_STATISTICS_RESPONSE);
    IoctlRequest* req = PrepareIoctl(Fsdo, IOCTL_BLORGFS_QUERY_STATISTICS, size, size);

    auto* request = reinterpret_cast<PBLORGFS_STATISTICS_RESPONSE>(req->SystemBuffer.data());
    memset(request, 0, size);
    request->Version = BLORGFS_STATISTICS_VERSION + 1;
    request->SizeOfStruct = size;

    EXPECT_EQ(STATUS_REVISION_MISMATCH, BlorgDeviceControl(Fsdo, &req->Irp));
}

TEST_F(DevIoCtrlTest, StatisticsQueryWithATooSmallOutputBufferIsRejected)
{
    IoctlRequest* req = PrepareIoctl(Fsdo, IOCTL_BLORGFS_QUERY_STATISTICS, 0, 4);

    EXPECT_EQ(STATUS_BUFFER_TOO_SMALL, BlorgDeviceControl(Fsdo, &req->Irp));
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
}

TEST_F(DevIoCtrlTest, StatisticsQueryWithNoInputIsRejectedDeterministically)
{
    const ULONG size = (ULONG)sizeof(BLORGFS_STATISTICS_RESPONSE);
    IoctlRequest* req = PrepareIoctl(Fsdo, IOCTL_BLORGFS_QUERY_STATISTICS, 0, size);

    NTSTATUS status = BlorgDeviceControl(Fsdo, &req->Irp);

    EXPECT_EQ(STATUS_INVALID_PARAMETER, status)
        << "a query with no input buffer must be rejected on the input length, not "
           "decided by reading Version/SizeOfStruct out of the uninitialized tail of "
           "the METHOD_BUFFERED system buffer";
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
}

TEST_F(DevIoCtrlTest, StatisticsQueryWithATruncatedInputIsRejectedDeterministically)
{
    const ULONG size = (ULONG)sizeof(BLORGFS_STATISTICS_RESPONSE);
    IoctlRequest* req = PrepareIoctl(Fsdo, IOCTL_BLORGFS_QUERY_STATISTICS, 4, size);

    EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgDeviceControl(Fsdo, &req->Irp))
        << "an input too short to contain both gate fields must be rejected the same way";
}

TEST_F(DevIoCtrlTest, SetTlsPinAcceptsExactlyAHashLengthInput)
{
    IoctlRequest* req = PrepareIoctl(Fsdo, BLORGFS_TEST_IOCTL_SET_TLS_PIN, TLS_HASH_LEN, 0);

    EXPECT_EQ(STATUS_SUCCESS, BlorgDeviceControl(Fsdo, &req->Irp));
}

TEST_F(DevIoCtrlTest, SetTlsPinRejectsAnyOtherInputLength)
{
    const ULONG lengths[] = { 0u, (ULONG)TLS_HASH_LEN - 1u, (ULONG)TLS_HASH_LEN + 1u, 4096u };

    for (ULONG length : lengths)
    {
        IoctlRequest* req = PrepareIoctl(Fsdo, BLORGFS_TEST_IOCTL_SET_TLS_PIN, length, 0);

        EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgDeviceControl(Fsdo, &req->Irp))
            << "input length " << length << " must not be accepted as a pin";
    }
}

TEST_F(DevIoCtrlTest, MountdevQueryDeviceNameRespectsEveryOutputLength)
{
    for (ULONG outLength = 0; outLength < 128; ++outLength)
    {
        IoctlRequest* req = PrepareIoctl(Ddo, IOCTL_MOUNTDEV_QUERY_DEVICE_NAME, 0, outLength);

        NTSTATUS status = BlorgDeviceControl(Ddo, &req->Irp);

        if (NT_SUCCESS(status))
        {
            auto* name = reinterpret_cast<PMOUNTDEV_NAME>(req->SystemBuffer.data());
            EXPECT_LE(UFIELD_OFFSET(MOUNTDEV_NAME, Name) + name->NameLength, outLength)
                << "reported a name that does not fit the buffer it was given";
            EXPECT_EQ((ULONG_PTR)(UFIELD_OFFSET(MOUNTDEV_NAME, Name) + name->NameLength),
                      req->Irp.IoStatus.Information);
        }
        else
        {
            EXPECT_TRUE(STATUS_BUFFER_TOO_SMALL == status || STATUS_BUFFER_OVERFLOW == status)
                << "unexpected status " << std::hex << status << " at outLength " << outLength;
        }
    }
}

TEST_F(DevIoCtrlTest, MountdevQueryUniqueIdRespectsEveryOutputLength)
{
    for (ULONG outLength = 0; outLength < 128; ++outLength)
    {
        IoctlRequest* req = PrepareIoctl(Ddo, IOCTL_MOUNTDEV_QUERY_UNIQUE_ID, 0, outLength);

        NTSTATUS status = BlorgDeviceControl(Ddo, &req->Irp);

        if (NT_SUCCESS(status))
        {
            auto* id = reinterpret_cast<PMOUNTDEV_UNIQUE_ID>(req->SystemBuffer.data());
            EXPECT_LE(UFIELD_OFFSET(MOUNTDEV_UNIQUE_ID, UniqueId) + id->UniqueIdLength, outLength);
        }
        else
        {
            EXPECT_TRUE(STATUS_BUFFER_TOO_SMALL == status || STATUS_BUFFER_OVERFLOW == status);
        }
    }
}

TEST_F(DevIoCtrlTest, MountdevSuggestedLinkNameRespectsEveryOutputLength)
{
    for (ULONG outLength = 0; outLength < 128; ++outLength)
    {
        IoctlRequest* req = PrepareIoctl(Ddo, IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME, 0, outLength);

        NTSTATUS status = BlorgDeviceControl(Ddo, &req->Irp);

        if (NT_SUCCESS(status))
        {
            auto* suggested = reinterpret_cast<PMOUNTDEV_SUGGESTED_LINK_NAME>(req->SystemBuffer.data());
            EXPECT_LE(UFIELD_OFFSET(MOUNTDEV_SUGGESTED_LINK_NAME, Name) + suggested->NameLength, outLength);
        }
        else
        {
            EXPECT_TRUE(STATUS_BUFFER_TOO_SMALL == status || STATUS_BUFFER_OVERFLOW == status);
        }
    }
}

TEST_F(DevIoCtrlTest, VolumeDiskExtentsRespectsEveryOutputLength)
{
    for (ULONG outLength = 0; outLength < 128; ++outLength)
    {
        IoctlRequest* req = PrepareIoctl(Ddo, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, 0, outLength);

        NTSTATUS status = BlorgDeviceControl(Ddo, &req->Irp);

        EXPECT_TRUE(NT_SUCCESS(status) ||
                    STATUS_BUFFER_TOO_SMALL == status ||
                    STATUS_BUFFER_OVERFLOW == status)
            << "unexpected status " << std::hex << status << " at outLength " << outLength;
    }
}

TEST_F(DevIoCtrlTest, DiskGeometryIsSelfConsistentWithTheReportedExtent)
{
    IoctlRequest* geometryReq =
        PrepareIoctl(Ddo, IOCTL_DISK_GET_DRIVE_GEOMETRY, 0, (ULONG)sizeof(DISK_GEOMETRY));
    ASSERT_EQ(STATUS_SUCCESS, BlorgDeviceControl(Ddo, &geometryReq->Irp));

    auto* geometry = reinterpret_cast<PDISK_GEOMETRY>(geometryReq->SystemBuffer.data());
    ULONG64 geometrySize =
        (ULONG64)geometry->Cylinders.QuadPart *
        geometry->TracksPerCylinder *
        geometry->SectorsPerTrack *
        geometry->BytesPerSector;

    IoctlRequest* extentsReq =
        PrepareIoctl(Ddo, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, 0, (ULONG)sizeof(VOLUME_DISK_EXTENTS));
    ASSERT_EQ(STATUS_SUCCESS, BlorgDeviceControl(Ddo, &extentsReq->Irp));

    auto* extents = reinterpret_cast<PVOLUME_DISK_EXTENTS>(extentsReq->SystemBuffer.data());

    EXPECT_EQ(geometrySize, (ULONG64)extents->Extents[0].ExtentLength.QuadPart)
        << "the two IOCTLs a loader cross-checks during image activation must agree "
           "on the synthetic disk's size";

    IoctlRequest* numberReq =
        PrepareIoctl(Ddo, IOCTL_STORAGE_GET_DEVICE_NUMBER, 0, (ULONG)sizeof(STORAGE_DEVICE_NUMBER));
    ASSERT_EQ(STATUS_SUCCESS, BlorgDeviceControl(Ddo, &numberReq->Irp));

    auto* number = reinterpret_cast<PSTORAGE_DEVICE_NUMBER>(numberReq->SystemBuffer.data());

    EXPECT_EQ(number->DeviceNumber, extents->Extents[0].DiskNumber)
        << "the synthetic disk number must match between the two IOCTLs that report it";
}

TEST_F(DevIoCtrlTest, VolumeDeviceHasNoIoctlsOfItsOwn)
{
    PDEVICE_OBJECT vdo = StructsModelCreateVolume();
    ASSERT_NE(nullptr, vdo);
    ScopedDeviceKind asVolume(&global.VolumeDeviceObject, vdo);

    IoctlRequest* req = PrepareIoctl(vdo, IOCTL_DISK_GET_DRIVE_GEOMETRY, 0, (ULONG)sizeof(DISK_GEOMETRY));

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgDeviceControl(vdo, &req->Irp));

    StructsModelDestroyVolume(vdo);
}

TEST_F(DevIoCtrlTest, VendorIoctlsAreNotRoutedAsFsctls)
{
    const ULONG fileSystemType = C_CAST(ULONG, FILE_DEVICE_FILE_SYSTEM);

    EXPECT_NE(fileSystemType, C_CAST(ULONG, IOCTL_BLORGFS_QUERY_STATISTICS >> 16));
    EXPECT_NE(fileSystemType, C_CAST(ULONG, IOCTL_BLORGFS_RESET_STATISTICS >> 16));
    EXPECT_NE(fileSystemType, C_CAST(ULONG, BLORGFS_TEST_IOCTL_SET_TLS_PIN >> 16));
}

TEST_F(DevIoCtrlTest, UnknownIoctlIsRejectedOnBothDevices)
{
    const ULONG bogus = CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0xBAD, METHOD_BUFFERED, FILE_ANY_ACCESS);

    IoctlRequest* fsdoReq = PrepareIoctl(Fsdo, bogus, 0, 0);
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgDeviceControl(Fsdo, &fsdoReq->Irp));

    IoctlRequest* ddoReq = PrepareIoctl(Ddo, bogus, 0, 0);
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgDeviceControl(Ddo, &ddoReq->Irp));
}

class ControlDeviceFsctlTest : public DevIoCtrlTest
{
protected:
    struct FsctlRequest
    {
        FILE_OBJECT FileObject;
        IO_STACK_LOCATION Stack;
        IRP Irp;
        std::vector<unsigned char> SystemBuffer;
    };

    FsctlRequest* PrepareControlDeviceFsctl(ULONG code, ULONG inputLength, ULONG outputLength)
    {
        Fsctls.push_back(std::make_unique<FsctlRequest>());
        FsctlRequest* req = Fsctls.back().get();

        memset(&req->FileObject, 0, sizeof(req->FileObject));
        memset(&req->Stack, 0, sizeof(req->Stack));
        memset(&req->Irp, 0, sizeof(req->Irp));

        ULONG bufferSize = (inputLength > outputLength) ? inputLength : outputLength;
        req->SystemBuffer.assign(bufferSize ? bufferSize : 1, 0xCD);

        req->Stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
        req->Stack.MinorFunction = IRP_MN_USER_FS_REQUEST;
        req->Stack.DeviceObject = Fsdo;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.Parameters.FileSystemControl.FsControlCode = code;
        req->Stack.Parameters.FileSystemControl.InputBufferLength = inputLength;
        req->Stack.Parameters.FileSystemControl.OutputBufferLength = outputLength;

        req->Irp.StackLocation = &req->Stack;
        req->Irp.AssociatedIrp.SystemBuffer = req->SystemBuffer.data();

        return req;
    }

    std::vector<std::unique_ptr<FsctlRequest>> Fsctls;
};

TEST_F(ControlDeviceFsctlTest, LegacyOplockRequestOnTheControlDeviceIsRejected)
{
    FsctlRequest* req = PrepareControlDeviceFsctl(FSCTL_REQUEST_OPLOCK_LEVEL_1, 0, 0);

    ASSERT_EQ(nullptr, req->FileObject.FsContext)
        << "this test is only meaningful against a handle with no node behind it";

    NTSTATUS status = BlorgFileSystemControl(Fsdo, &req->Irp);

    EXPECT_FALSE(NT_SUCCESS(status))
        << "an oplock FSCTL on a nodeless handle must be refused, not acted on";
    EXPECT_EQ(1u, req->Irp.CompletionCount)
        << "a refused FSCTL is completed by the dispatcher, exactly once";
}

TEST_F(ControlDeviceFsctlTest, UnifiedOplockRequestOnTheControlDeviceIsRejected)
{
    FsctlRequest* req = PrepareControlDeviceFsctl(
        FSCTL_REQUEST_OPLOCK,
        (ULONG)sizeof(REQUEST_OPLOCK_INPUT_BUFFER),
        (ULONG)sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));

    auto* input = reinterpret_cast<PREQUEST_OPLOCK_INPUT_BUFFER>(req->SystemBuffer.data());
    memset(input, 0, sizeof(*input));
    input->StructureVersion = 1;
    input->StructureLength = sizeof(REQUEST_OPLOCK_INPUT_BUFFER);
    input->Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;

    NTSTATUS status = BlorgFileSystemControl(Fsdo, &req->Irp);

    EXPECT_FALSE(NT_SUCCESS(status));
    EXPECT_EQ(1u, req->Irp.CompletionCount);
}

TEST_F(ControlDeviceFsctlTest, StatisticsFsctlStillReachesItsHandlerOnTheControlDevice)
{
    FsctlRequest* req = PrepareControlDeviceFsctl(FSCTL_FILESYSTEM_GET_STATISTICS, 0, 4096);

    NTSTATUS status = BlorgFileSystemControl(Fsdo, &req->Irp);

    EXPECT_NE(STATUS_INVALID_DEVICE_REQUEST, status)
        << "a volume-wide query needs no node and must not be refused for lacking one";
}

class ForeignMountTest : public DevIoCtrlTest
{
protected:
    struct MountRequest
    {
        IO_STACK_LOCATION Stack;
        IRP Irp;
        VPB Vpb;
    };

    MountRequest* PrepareMount(PDEVICE_OBJECT target)
    {
        Mounts.push_back(std::make_unique<MountRequest>());
        MountRequest* req = Mounts.back().get();

        memset(&req->Stack, 0, sizeof(req->Stack));
        memset(&req->Irp, 0, sizeof(req->Irp));
        memset(&req->Vpb, 0, sizeof(req->Vpb));

        req->Stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
        req->Stack.MinorFunction = IRP_MN_MOUNT_VOLUME;
        req->Stack.DeviceObject = Fsdo;
        req->Stack.Parameters.MountVolume.DeviceObject = target;
        req->Stack.Parameters.MountVolume.Vpb = &req->Vpb;

        req->Irp.StackLocation = &req->Stack;

        return req;
    }

    std::vector<std::unique_ptr<MountRequest>> Mounts;
};

TEST_F(ForeignMountTest, MountOfADeviceWithNoExtensionIsDeclined)
{
    DEVICE_OBJECT foreign;
    memset(&foreign, 0, sizeof(foreign));

    MountRequest* req = PrepareMount(&foreign);

    EXPECT_EQ(STATUS_UNRECOGNIZED_VOLUME, BlorgFileSystemControl(Fsdo, &req->Irp))
        << "a volume this driver does not own must be declined without reading its extension";
}

TEST_F(ForeignMountTest, MountOfADeviceCarryingAnExtensionIsStillDeclined)
{
    ULONG64 foreignPrivateState[8];
    memset(foreignPrivateState, 0xA5, sizeof(foreignPrivateState));

    DEVICE_OBJECT foreign;
    memset(&foreign, 0, sizeof(foreign));
    foreign.DeviceExtension = foreignPrivateState;

    MountRequest* req = PrepareMount(&foreign);

    EXPECT_EQ(STATUS_UNRECOGNIZED_VOLUME, BlorgFileSystemControl(Fsdo, &req->Irp))
        << "a device this driver never created must not claim the volume, whatever its extension holds";
}

TEST_F(ForeignMountTest, MountOfThisDriversOwnDiskDeviceIsAccepted)
{
    PDEVICE_OBJECT savedDiskDeviceObject = global.DiskDeviceObject;
    global.DiskDeviceObject = Ddo;

    MountRequest* req = PrepareMount(Ddo);

    NTSTATUS status = BlorgFileSystemControl(Fsdo, &req->Irp);

    global.DiskDeviceObject = savedDiskDeviceObject;

    EXPECT_NE(STATUS_UNRECOGNIZED_VOLUME, status)
        << "the driver's own disk device must still be recognised as its own";
}

}
