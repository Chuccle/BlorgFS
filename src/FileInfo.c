#include "Driver.h"

// Windows' GetVolumeInformation crashes without FilePositionInformation.
static ULONG FileInfoMinimumLength(FILE_INFORMATION_CLASS Class)
{
    switch (Class)
    {
        case FilePositionInformation:
        {
            return sizeof(FILE_POSITION_INFORMATION);
        }
        case FileNormalizedNameInformation:
        case FileNameInformation:
        {
            return sizeof(FILE_NAME_INFORMATION);
        }
        case FileBasicInformation:
        {
            return sizeof(FILE_BASIC_INFORMATION);
        }
        case FileStandardInformation:
        {
            return sizeof(FILE_STANDARD_INFORMATION);
        }
        case FileEaInformation:
        {
            return sizeof(FILE_EA_INFORMATION);
        }
        case FileAttributeTagInformation:
        {
            return sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);
        }
        case FileNetworkOpenInformation:
        {
            return sizeof(FILE_NETWORK_OPEN_INFORMATION);
        }
        case FileAllInformation:
        {
            return FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName);
        }
        case FileStandardLinkInformation:
        {
            return sizeof(FILE_STANDARD_LINK_INFORMATION);
        }
        case FileCaseSensitiveInformation:
        {
            return sizeof(FILE_CASE_SENSITIVE_INFORMATION);
        }
        case FileInternalInformation:
        {
            return sizeof(FILE_INTERNAL_INFORMATION);
        }
        case FileIdInformation:
        {
            return sizeof(FILE_ID_INFORMATION);
        }
        default:
        {
            return 0;
        }
    }
}

static ULONG FileInfoAttributes(const COMMON_CONTEXT* Node)
{
    return (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(Node)) ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY;
}

static VOID FileInfoFillBasic(const COMMON_CONTEXT* Node, PFILE_BASIC_INFORMATION Info)
{
    Info->CreationTime.QuadPart = Node->CreationTime;
    Info->LastAccessTime.QuadPart = Node->LastAccessedTime;
    Info->LastWriteTime.QuadPart = Node->LastModifiedTime;
    Info->ChangeTime.QuadPart = Node->LastModifiedTime;
    Info->FileAttributes = FileInfoAttributes(Node);
}

static VOID FileInfoFillStandard(const COMMON_CONTEXT* Node, PFILE_STANDARD_INFORMATION Info)
{
    Info->AllocationSize = Node->Header.AllocationSize;
    Info->EndOfFile = Node->Header.FileSize;
    Info->NumberOfLinks = 1;
    Info->Directory = (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(Node));
}

// Zeroed first: the I/O manager copies the whole reply, padding included.
static NTSTATUS FileInfoQuery(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const FILE_INFORMATION_CLASS infoClass = IrpSp->Parameters.QueryFile.FileInformationClass;
    const ULONG replyBytes = IrpSp->Parameters.QueryFile.Length;
    const ULONG minimum = FileInfoMinimumLength(infoClass);
    const COMMON_CONTEXT* node = IrpSp->FileObject->FsContext;
    PVOID reply = Irp->AssociatedIrp.SystemBuffer;

    Irp->IoStatus.Information = 0;

    if (0 == minimum)
    {
        BLORGFS_PRINT("Unhandled QueryInformation class %d\n", infoClass);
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
        case FilePositionInformation:
        {
            C_CAST(PFILE_POSITION_INFORMATION, reply)->CurrentByteOffset = IrpSp->FileObject->CurrentByteOffset;
            break;
        }
        case FileNormalizedNameInformation:
        case FileNameInformation:
        {
            C_CAST(PFILE_NAME_INFORMATION, reply)->FileNameLength = node->FullPath.Length;

            return BlorgAppendReplyName(
                reply,
                replyBytes,
                FIELD_OFFSET(FILE_NAME_INFORMATION, FileName),
                node->FullPath.Buffer,
                node->FullPath.Length,
                &Irp->IoStatus.Information);
        }
        case FileBasicInformation:
        {
            FileInfoFillBasic(node, reply);
            break;
        }
        case FileStandardInformation:
        {
            FileInfoFillStandard(node, reply);
            break;
        }
        case FileAttributeTagInformation:
        {
            C_CAST(PFILE_ATTRIBUTE_TAG_INFORMATION, reply)->FileAttributes = FileInfoAttributes(node);
            break;
        }
        case FileNetworkOpenInformation:
        {
            PFILE_NETWORK_OPEN_INFORMATION info = reply;

            info->CreationTime.QuadPart = node->CreationTime;
            info->LastAccessTime.QuadPart = node->LastAccessedTime;
            info->LastWriteTime.QuadPart = node->LastModifiedTime;
            info->ChangeTime.QuadPart = node->LastModifiedTime;
            info->AllocationSize = node->Header.AllocationSize;
            info->EndOfFile = node->Header.FileSize;
            info->FileAttributes = FileInfoAttributes(node);
            break;
        }
        case FileAllInformation:
        {
            PFILE_ALL_INFORMATION info = reply;

            FileInfoFillBasic(node, &info->BasicInformation);
            FileInfoFillStandard(node, &info->StandardInformation);
            info->InternalInformation.IndexNumber.QuadPart = BlorgFileIndex(BLORGFS_FILE_INDEX_SEED, &node->FullPath);
            info->PositionInformation.CurrentByteOffset = IrpSp->FileObject->CurrentByteOffset;
            info->NameInformation.FileNameLength = node->FullPath.Length;

            return BlorgAppendReplyName(
                reply,
                replyBytes,
                minimum,
                node->FullPath.Buffer,
                node->FullPath.Length,
                &Irp->IoStatus.Information);
        }
        case FileInternalInformation:
        {
            C_CAST(PFILE_INTERNAL_INFORMATION, reply)->IndexNumber.QuadPart = BlorgFileIndex(BLORGFS_FILE_INDEX_SEED, &node->FullPath);
            break;
        }
        case FileIdInformation:
        {
            PFILE_ID_INFORMATION info = reply;

            info->VolumeSerialNumber = BLORGFS_VOLUME_SERIAL;
            *C_CAST(PULONG64, info->FileId.Identifier) = BlorgFileIndex(BLORGFS_FILE_INDEX_SEED, &node->FullPath);
            break;
        }
        case FileStandardLinkInformation:
        {
            PFILE_STANDARD_LINK_INFORMATION info = reply;

            info->NumberOfAccessibleLinks = 1;
            info->TotalNumberOfLinks = 1;
            info->Directory = (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(node));
            break;
        }
        default:
        {
            break;
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS BlorgQueryInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
        const COMMON_CONTEXT* node = irpSp->FileObject->FsContext;

        FsRtlEnterFileSystem();
        ExAcquireResourceSharedLite(node->Header.PagingIoResource, TRUE);

        result = FileInfoQuery(Irp, irpSp);

        ExReleaseResourceLite(node->Header.PagingIoResource);
        FsRtlExitFileSystem();
    }

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}

static NTSTATUS FileInfoSetPosition(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const FILE_POSITION_INFORMATION* position = Irp->AssociatedIrp.SystemBuffer;
    PFILE_OBJECT fileObject = IrpSp->FileObject;

    if (IrpSp->Parameters.SetFile.Length < sizeof(FILE_POSITION_INFORMATION))
    {
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    if (0 > position->CurrentByteOffset.QuadPart ||
        (BooleanFlagOn(fileObject->Flags, FO_NO_INTERMEDIATE_BUFFERING) &&
         0 != (position->CurrentByteOffset.LowPart & IrpSp->DeviceObject->AlignmentRequirement)))
    {
        return STATUS_INVALID_PARAMETER;
    }

    fileObject->CurrentByteOffset = position->CurrentByteOffset;
    return STATUS_SUCCESS;
}

NTSTATUS BlorgSetInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        result = (FilePositionInformation == irpSp->Parameters.SetFile.FileInformationClass)
            ? FileInfoSetPosition(Irp, irpSp)
            : STATUS_MEDIA_WRITE_PROTECTED;
    }

    Irp->IoStatus.Information = 0;

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
