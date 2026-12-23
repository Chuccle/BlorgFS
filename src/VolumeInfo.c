#include "Driver.h"

//
// FILE_FS_XXX_INFORMATION query handler
// (IRP_MJ_QUERY_VOLUME_INFORMATION). Reports static
// volume/device/attribute info; size classes report zeroed (unknown)
// capacity in allocation units, but a non-zero sector and cluster size
// (Driver.h), since GetDiskFreeSpace callers divide by the cluster size.
// The volume is read-only, so setting volume information has no handler.
//
// FileFsAttributeInformation deliberately does NOT advertise
// FILE_CASE_SENSITIVE_SEARCH. Every name comparison this driver makes is
// case-insensitive -- RtlEqualUnicodeString(CaseInSensitive = TRUE) in
// Create.c, PathCache.c and Structs.c, over hashes built from upcased
// characters -- so advertising the flag was a claim the volume could not
// keep, and it contradicted FileCaseSensitiveInformation in FileInfo.c,
// which already reports no flags at all. An application that trusts the
// advertisement and stops normalizing case gets aliasing it did not ask
// for: two names it believes are distinct resolve to the same file. Games
// in particular assume the Windows default, so the safe direction here is
// also the truthful one.
//
// The fixed part of a reply is zeroed before it is filled, for the reason
// FileInfoQuery (FileInfo.c) gives, so what this volume does not know is left
// at zero rather than written field by field.
//

#define BLORGFS_VOLUME_LABEL     L"BLORGDRIVE"
#define BLORGFS_FILE_SYSTEM_NAME L"BLORGFS"

//
// The bytes a query for Class needs before its variable part, or zero for a
// class this volume does not answer.
//
static ULONG VolumeInfoMinimumLength(FS_INFORMATION_CLASS Class)
{
    switch (Class)
    {
        case FileFsVolumeInformation:
        {
            return sizeof(FILE_FS_VOLUME_INFORMATION);
        }
        case FileFsSizeInformation:
        {
            return sizeof(FILE_FS_SIZE_INFORMATION);
        }
        case FileFsDeviceInformation:
        {
            return sizeof(FILE_FS_DEVICE_INFORMATION);
        }
        case FileFsAttributeInformation:
        {
            return sizeof(FILE_FS_ATTRIBUTE_INFORMATION);
        }
        case FileFsFullSizeInformation:
        {
            return sizeof(FILE_FS_FULL_SIZE_INFORMATION);
        }
        case FileFsFullSizeInformationEx:
        {
            return sizeof(FILE_FS_FULL_SIZE_INFORMATION_EX);
        }
        default:
        {
            return 0;
        }
    }
}

static NTSTATUS VolumeInfoQuery(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const FS_INFORMATION_CLASS infoClass = IrpSp->Parameters.QueryVolume.FsInformationClass;
    const ULONG replyBytes = IrpSp->Parameters.QueryVolume.Length;
    const ULONG minimum = VolumeInfoMinimumLength(infoClass);
    PVOID reply = Irp->AssociatedIrp.SystemBuffer;

    Irp->IoStatus.Information = 0;

    if (0 == minimum)
    {
        BLORGFS_PRINT("VolumeInfoQuery: FsInformationClass=%d\n", infoClass);
        return STATUS_INVALID_PARAMETER;
    }

    if (replyBytes < minimum)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    RtlZeroMemory(reply, minimum);
    Irp->IoStatus.Information = minimum;

    switch (infoClass)
    {
        case FileFsVolumeInformation:
        {
            PFILE_FS_VOLUME_INFORMATION info = reply;
            const ULONG labelBytes = sizeof(BLORGFS_VOLUME_LABEL) - sizeof(WCHAR);

            info->VolumeSerialNumber = 0x12345678;
            info->VolumeLabelLength = labelBytes;

            return BlorgAppendReplyName(
                reply,
                replyBytes,
                FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel),
                BLORGFS_VOLUME_LABEL,
                labelBytes,
                &Irp->IoStatus.Information);
        }
        case FileFsSizeInformation:
        {
            PFILE_FS_SIZE_INFORMATION info = reply;

            info->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            info->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;
            break;
        }
        case FileFsDeviceInformation:
        {
            PFILE_FS_DEVICE_INFORMATION info = reply;

            info->DeviceType = global.DiskDeviceObject->DeviceType;
            info->Characteristics = global.DiskDeviceObject->Characteristics;
            break;
        }
        case FileFsAttributeInformation:
        {
            PFILE_FS_ATTRIBUTE_INFORMATION info = reply;
            const ULONG nameBytes = sizeof(BLORGFS_FILE_SYSTEM_NAME) - sizeof(WCHAR);

            info->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK | FILE_READ_ONLY_VOLUME;
            info->MaximumComponentNameLength = 255;
            info->FileSystemNameLength = nameBytes;

            return BlorgAppendReplyName(
                reply,
                replyBytes,
                FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName),
                BLORGFS_FILE_SYSTEM_NAME,
                nameBytes,
                &Irp->IoStatus.Information);
        }
        case FileFsFullSizeInformation:
        {
            PFILE_FS_FULL_SIZE_INFORMATION info = reply;

            info->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            info->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;
            break;
        }
        case FileFsFullSizeInformationEx:
        {
            PFILE_FS_FULL_SIZE_INFORMATION_EX info = reply;

            info->SectorsPerAllocationUnit = BLORGFS_SECTORS_PER_ALLOCATION_UNIT;
            info->BytesPerSector = BLORGFS_DISK_BYTES_PER_SECTOR;
            break;
        }
        default:
        {
            break;
        }
    }

    return STATUS_SUCCESS;
}

//
// IRP_MJ_QUERY_VOLUME_INFORMATION dispatch entry point: only the volume
// device answers. Always completes the IRP synchronously.
//
NTSTATUS BlorgQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        result = VolumeInfoQuery(Irp, IoGetCurrentIrpStackLocation(Irp));
    }

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
