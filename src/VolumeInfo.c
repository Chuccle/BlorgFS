#include "Driver.h"

static NTSTATUS VolumeInfoQuery(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    FS_INFORMATION_CLASS fsInformationClass = IrpSp->Parameters.QueryVolume.FsInformationClass;
    ULONG inputLength = IrpSp->Parameters.QueryVolume.Length;
    PVOID systemBuffer = Irp->AssociatedIrp.SystemBuffer;

    NTSTATUS result = STATUS_INVALID_PARAMETER;
    ULONG bytesWritten = 0;

    switch (fsInformationClass)
    {
        case FileFsVolumeInformation:
        {
            if (inputLength < sizeof(FILE_FS_VOLUME_INFORMATION))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_VOLUME_INFORMATION volumeInfo = systemBuffer;
            volumeInfo->VolumeCreationTime.QuadPart = 0;
            volumeInfo->VolumeSerialNumber = 0x12345678;
            volumeInfo->SupportsObjects = FALSE;

            WCHAR volumeLabelBuffer[] = L"BLORGDRIVE";

            ULONG labelAvail = inputLength - FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
            ULONG labelLength = sizeof(volumeLabelBuffer) - sizeof(WCHAR);
            ULONG labelToCopy = (labelAvail < labelLength) ? labelAvail : labelLength;

            volumeInfo->VolumeLabelLength = labelLength;
            RtlCopyMemory(volumeInfo->VolumeLabel, volumeLabelBuffer, labelToCopy);

            bytesWritten = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + labelToCopy;
            result = (labelToCopy < labelLength) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            break;
        }
        case FileFsSizeInformation:
        {
            if (inputLength < sizeof(FILE_FS_SIZE_INFORMATION))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_SIZE_INFORMATION sizeInfo = systemBuffer;
            sizeInfo->TotalAllocationUnits.QuadPart = 0;
            sizeInfo->AvailableAllocationUnits.QuadPart = 0;
            sizeInfo->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            sizeInfo->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;

            bytesWritten = sizeof(FILE_FS_SIZE_INFORMATION);
            result = STATUS_SUCCESS;
            break;
        }
        case FileFsDeviceInformation:
        {
            if (inputLength < sizeof(FILE_FS_DEVICE_INFORMATION))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_DEVICE_INFORMATION deviceInfo = systemBuffer;
            deviceInfo->DeviceType = global.DiskDeviceObject->DeviceType;
            deviceInfo->Characteristics = global.DiskDeviceObject->Characteristics;

            bytesWritten = sizeof(FILE_FS_DEVICE_INFORMATION);
            result = STATUS_SUCCESS;
            break;
        }
        case FileFsAttributeInformation:
        {
            if (inputLength < sizeof(FILE_FS_ATTRIBUTE_INFORMATION))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_ATTRIBUTE_INFORMATION attributeInfo = systemBuffer;
            attributeInfo->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK;
            attributeInfo->MaximumComponentNameLength = 255;

            SetFlag(attributeInfo->FileSystemAttributes, FILE_READ_ONLY_VOLUME);

            WCHAR fileSystemNameBuffer[] = L"BLORGFS";

            ULONG nameAvail = inputLength - FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
            ULONG nameLength = sizeof(fileSystemNameBuffer) - sizeof(WCHAR);
            ULONG nameToCopy = (nameAvail < nameLength) ? nameAvail : nameLength;

            attributeInfo->FileSystemNameLength = nameLength;
            RtlCopyMemory(attributeInfo->FileSystemName, fileSystemNameBuffer, nameToCopy);

            bytesWritten = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + nameToCopy;
            result = (nameToCopy < nameLength) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            break;
        }
        case FileFsFullSizeInformation:
        {
            if (inputLength < sizeof(FILE_FS_FULL_SIZE_INFORMATION))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_FULL_SIZE_INFORMATION fullSizeInfo = systemBuffer;
            fullSizeInfo->TotalAllocationUnits.QuadPart = 0;
            fullSizeInfo->CallerAvailableAllocationUnits.QuadPart = 0;
            fullSizeInfo->ActualAvailableAllocationUnits.QuadPart = 0;
            fullSizeInfo->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            fullSizeInfo->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;

            bytesWritten = sizeof(FILE_FS_FULL_SIZE_INFORMATION);
            result = STATUS_SUCCESS;
            break;
        }
        case FileFsFullSizeInformationEx:
        {
            if (inputLength < sizeof(FILE_FS_FULL_SIZE_INFORMATION_EX))
            {
                result = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            PFILE_FS_FULL_SIZE_INFORMATION_EX fullSizeInfoEx = systemBuffer;
            fullSizeInfoEx->ActualTotalAllocationUnits = 0;
            fullSizeInfoEx->ActualAvailableAllocationUnits = 0;
            fullSizeInfoEx->ActualPoolUnavailableAllocationUnits = 0;
            fullSizeInfoEx->CallerTotalAllocationUnits = 0;
            fullSizeInfoEx->CallerAvailableAllocationUnits = 0;
            fullSizeInfoEx->CallerPoolUnavailableAllocationUnits = 0;
            fullSizeInfoEx->UsedAllocationUnits = 0;
            fullSizeInfoEx->TotalReservedAllocationUnits = 0;
            fullSizeInfoEx->VolumeStorageReserveAllocationUnits = 0;
            fullSizeInfoEx->AvailableCommittedAllocationUnits = 0;
            fullSizeInfoEx->PoolAvailableAllocationUnits = 0;
            fullSizeInfoEx->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            fullSizeInfoEx->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;

            bytesWritten = sizeof(FILE_FS_FULL_SIZE_INFORMATION_EX);
            result = STATUS_SUCCESS;
            break;
        }
        default:
        {
            BLORGFS_PRINT("VolumeInfoQuery: FsInformationClass=%d\n", fsInformationClass);
            result = STATUS_INVALID_PARAMETER;
        }
    }

    Irp->IoStatus.Information = bytesWritten;
    return result;
}

NTSTATUS BlorgQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            result = VolumeInfoQuery(Irp, irpSp);
            break;
        }
        case BlorgDeviceDisk:
        {
            break;
        }
        case BlorgDeviceFileSystem:
        {
            break;
        }
    }

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}

NTSTATUS BlorgSetVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            break;
        }
        case BlorgDeviceDisk:
        {
            break;
        }
        case BlorgDeviceFileSystem:
        {
            break;
        }
    }

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
