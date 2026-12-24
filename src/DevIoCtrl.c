#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"
#include <mountdev.h>
#include <ntdddisk.h>
#include <ntddstor.h>
#include <ntddvol.h>

#define BLORGFS_SYNTHETIC_DISK_NUMBER  0x42

#define BLORGFS_DISK_CYLINDERS            0x20000ULL
#define BLORGFS_DISK_TRACKS_PER_CYLINDER  255ULL
#define BLORGFS_DISK_SECTORS_PER_TRACK    63ULL
#define BLORGFS_SYNTHETIC_DISK_SIZE       (BLORGFS_DISK_CYLINDERS *      \
                                           BLORGFS_DISK_TRACKS_PER_CYLINDER * \
                                           BLORGFS_DISK_SECTORS_PER_TRACK *   \
                                           BLORGFS_DISK_BYTES_PER_SECTOR)

#define IOCTL_BLORGFS_SET_TLS_PIN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)

static NTSTATUS DevIoCtrlFsdo(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    switch (IrpSp->Parameters.DeviceIoControl.IoControlCode)
    {
        case IOCTL_BLORGFS_SET_TLS_PIN:
        {
            ULONG inLength = IrpSp->Parameters.DeviceIoControl.InputBufferLength;

            if (inLength != TLS_HASH_LEN)
            {
                Irp->IoStatus.Information = 0;
                return STATUS_INVALID_PARAMETER;
            }

            Irp->IoStatus.Information = 0;
            BlorgTlsSetPin(C_CAST(const UCHAR*, Irp->AssociatedIrp.SystemBuffer));
            return STATUS_SUCCESS;
        }

        case IOCTL_BLORGFS_QUERY_STATISTICS:
        {
            ULONG inLength = IrpSp->Parameters.DeviceIoControl.InputBufferLength;
            ULONG outLength = IrpSp->Parameters.DeviceIoControl.OutputBufferLength;

            Irp->IoStatus.Information = 0;

            if (outLength < sizeof(BLORGFS_STATISTICS_RESPONSE))
            {
                return STATUS_BUFFER_TOO_SMALL;
            }

            if (inLength < sizeof(BLORGFS_STATISTICS_RESPONSE))
            {
                return STATUS_INVALID_PARAMETER;
            }

            PBLORGFS_STATISTICS_RESPONSE response = Irp->AssociatedIrp.SystemBuffer;

            if (BLORGFS_STATISTICS_VERSION != response->Version ||
                sizeof(BLORGFS_STATISTICS_RESPONSE) != response->SizeOfStruct)
            {
                return STATUS_REVISION_MISMATCH;
            }

            BlorgStatisticsQuery(response);

            Irp->IoStatus.Information = sizeof(BLORGFS_STATISTICS_RESPONSE);
            return STATUS_SUCCESS;
        }

        case IOCTL_BLORGFS_RESET_STATISTICS:
        {
            BlorgStatisticsReset();

            Irp->IoStatus.Information = 0;
            return STATUS_SUCCESS;
        }
        default:
        {
            BLORGFS_LOG("UNHANDLED FSDO DeviceControl ioctl=0x%08x -> STATUS_INVALID_DEVICE_REQUEST\n",
                IrpSp->Parameters.DeviceIoControl.IoControlCode);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

// Each device must answer IOCTL_MOUNTDEV_QUERY_DEVICE_NAME with its own name,
// or the volume lookup fails; refusing the disk IOCTLs fails process creation.
static NTSTATUS DevIoCtrlDisk(PDEVICE_OBJECT DeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    ULONG outLength = IrpSp->Parameters.DeviceIoControl.OutputBufferLength;

    switch (IrpSp->Parameters.DeviceIoControl.IoControlCode)
    {
        case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME:
        {
            UNICODE_STRING ddoName = RTL_CONSTANT_STRING(BLORGFS_DDO_STRING);
            UNICODE_STRING vdoName = RTL_CONSTANT_STRING(BLORGFS_VDO_STRING);
            UNICODE_STRING deviceName =
                (BlorgDeviceDisk == BlorgDeviceKind(DeviceObject)) ? ddoName : vdoName;

            if (outLength < sizeof(MOUNTDEV_NAME))
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_NAME);
                return STATUS_BUFFER_TOO_SMALL;
            }

            PMOUNTDEV_NAME name = Irp->AssociatedIrp.SystemBuffer;
            name->NameLength = deviceName.Length;

            if (outLength < UFIELD_OFFSET(MOUNTDEV_NAME, Name) + deviceName.Length)
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_NAME);
                return STATUS_BUFFER_OVERFLOW;
            }

            RtlCopyMemory(name->Name, deviceName.Buffer, deviceName.Length);
            Irp->IoStatus.Information = UFIELD_OFFSET(MOUNTDEV_NAME, Name) + deviceName.Length;
            return STATUS_SUCCESS;
        }
        case IOCTL_MOUNTDEV_QUERY_UNIQUE_ID:
        {
            static const WCHAR uniqueId[] = L"BlorgFS\\BlorgVolume";
            USHORT uniqueIdLength = sizeof(uniqueId) - sizeof(WCHAR);

            if (outLength < sizeof(MOUNTDEV_UNIQUE_ID))
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_UNIQUE_ID);
                return STATUS_BUFFER_TOO_SMALL;
            }

            PMOUNTDEV_UNIQUE_ID id = Irp->AssociatedIrp.SystemBuffer;
            id->UniqueIdLength = uniqueIdLength;

            if (outLength < UFIELD_OFFSET(MOUNTDEV_UNIQUE_ID, UniqueId) + uniqueIdLength)
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_UNIQUE_ID);
                return STATUS_BUFFER_OVERFLOW;
            }

            RtlCopyMemory(id->UniqueId, uniqueId, uniqueIdLength);
            Irp->IoStatus.Information = UFIELD_OFFSET(MOUNTDEV_UNIQUE_ID, UniqueId) + uniqueIdLength;
            return STATUS_SUCCESS;
        }
        case IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME:
        {
            UNICODE_STRING linkName = RTL_CONSTANT_STRING(L"\\DosDevices\\B:");

            if (outLength < sizeof(MOUNTDEV_SUGGESTED_LINK_NAME))
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_SUGGESTED_LINK_NAME);
                return STATUS_BUFFER_TOO_SMALL;
            }

            PMOUNTDEV_SUGGESTED_LINK_NAME suggested = Irp->AssociatedIrp.SystemBuffer;
            suggested->UseOnlyIfThereAreNoOtherLinks = TRUE;
            suggested->NameLength = linkName.Length;

            if (outLength < UFIELD_OFFSET(MOUNTDEV_SUGGESTED_LINK_NAME, Name) + linkName.Length)
            {
                Irp->IoStatus.Information = sizeof(MOUNTDEV_SUGGESTED_LINK_NAME);
                return STATUS_BUFFER_OVERFLOW;
            }

            RtlCopyMemory(suggested->Name, linkName.Buffer, linkName.Length);
            Irp->IoStatus.Information = UFIELD_OFFSET(MOUNTDEV_SUGGESTED_LINK_NAME, Name) + linkName.Length;
            return STATUS_SUCCESS;
        }
        case IOCTL_MOUNTDEV_LINK_CREATED:
        case IOCTL_MOUNTDEV_LINK_DELETED:
        {
            return STATUS_SUCCESS;
        }
        case IOCTL_DISK_GET_DRIVE_GEOMETRY:
        {
            if (outLength < sizeof(DISK_GEOMETRY))
            {
                Irp->IoStatus.Information = 0;
                return STATUS_BUFFER_TOO_SMALL;
            }

            PDISK_GEOMETRY geometry = Irp->AssociatedIrp.SystemBuffer;
            geometry->Cylinders.QuadPart = BLORGFS_DISK_CYLINDERS;
            geometry->MediaType = FixedMedia;
            geometry->TracksPerCylinder = BLORGFS_DISK_TRACKS_PER_CYLINDER;
            geometry->SectorsPerTrack = BLORGFS_DISK_SECTORS_PER_TRACK;
            geometry->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;

            Irp->IoStatus.Information = sizeof(DISK_GEOMETRY);
            return STATUS_SUCCESS;
        }
        case IOCTL_STORAGE_GET_DEVICE_NUMBER:
        {
            if (outLength < sizeof(STORAGE_DEVICE_NUMBER))
            {
                Irp->IoStatus.Information = 0;
                return STATUS_BUFFER_TOO_SMALL;
            }

            PSTORAGE_DEVICE_NUMBER deviceNumber = Irp->AssociatedIrp.SystemBuffer;
            deviceNumber->DeviceType = FILE_DEVICE_DISK;
            deviceNumber->DeviceNumber = BLORGFS_SYNTHETIC_DISK_NUMBER;
            deviceNumber->PartitionNumber = 1;

            Irp->IoStatus.Information = sizeof(STORAGE_DEVICE_NUMBER);
            return STATUS_SUCCESS;
        }
        case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
        {
            if (outLength < sizeof(VOLUME_DISK_EXTENTS))
            {
                if (outLength >= UFIELD_OFFSET(VOLUME_DISK_EXTENTS, Extents))
                {
                    PVOLUME_DISK_EXTENTS header = Irp->AssociatedIrp.SystemBuffer;
                    header->NumberOfDiskExtents = 1;
                    Irp->IoStatus.Information = FIELD_OFFSET(VOLUME_DISK_EXTENTS, Extents);
                    return STATUS_BUFFER_OVERFLOW;
                }

                Irp->IoStatus.Information = 0;
                return STATUS_BUFFER_TOO_SMALL;
            }

            PVOLUME_DISK_EXTENTS extents = Irp->AssociatedIrp.SystemBuffer;
            extents->NumberOfDiskExtents = 1;
            extents->Extents[0].DiskNumber = BLORGFS_SYNTHETIC_DISK_NUMBER;
            extents->Extents[0].StartingOffset.QuadPart = 0;
            extents->Extents[0].ExtentLength.QuadPart = BLORGFS_SYNTHETIC_DISK_SIZE;

            Irp->IoStatus.Information = sizeof(VOLUME_DISK_EXTENTS);
            return STATUS_SUCCESS;
        }
        default:
        {
            BLORGFS_LOG("UNHANDLED DeviceControl ioctl=0x%08x -> STATUS_INVALID_DEVICE_REQUEST\n",
                IrpSp->Parameters.DeviceIoControl.IoControlCode);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

NTSTATUS BlorgDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            break;
        }
        case BlorgDeviceDisk:
        {
            result = DevIoCtrlDisk(DeviceObject, Irp, irpSp);
            break;
        }
        case BlorgDeviceFileSystem:
        {
            result = DevIoCtrlFsdo(Irp, irpSp);
            break;
        }
    }
    FsRtlExitFileSystem();

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}