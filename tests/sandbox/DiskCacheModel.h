#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FILE_NO_INTERMEDIATE_BUFFERING
#define FILE_NO_INTERMEDIATE_BUFFERING  0x00000008
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT    0x00000020
#endif
#ifndef FILE_RANDOM_ACCESS
#define FILE_RANDOM_ACCESS              0x00000800
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT         0x00200000
#endif

#define OBJ_CASE_INSENSITIVE 0x00000040L
#define OBJ_DONT_REPARSE     0x00001000L

typedef struct _FILE_END_OF_FILE_INFORMATION
{
    LARGE_INTEGER EndOfFile;
} FILE_END_OF_FILE_INFORMATION, * PFILE_END_OF_FILE_INFORMATION;

NTSTATUS ZwCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
    PIO_STATUS_BLOCK IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength);
NTSTATUS ZwSetInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
    ULONG Length, FILE_INFORMATION_CLASS FileInformationClass);
NTSTATUS ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS ZwQuerySecurityObject(HANDLE Handle, SECURITY_INFORMATION SecurityInformation,
    PSECURITY_DESCRIPTOR SecurityDescriptor, ULONG Length, PULONG LengthNeeded);
NTSTATUS RtlGetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, PSID* Owner, PBOOLEAN OwnerDefaulted);
BOOLEAN RtlEqualSid(PSID Sid1, PSID Sid2);
NTSTATUS RtlCreateAcl(PACL Acl, ULONG AclLength, ULONG AclRevision);
NTSTATUS RtlAddAccessAllowedAce(PACL Acl, ULONG AceRevision, ACCESS_MASK AccessMask, PSID Sid);
PDEVICE_OBJECT IoGetRelatedDeviceObject(PFILE_OBJECT FileObject);

VOID DiskCacheModelReset(VOID);

PDEVICE_OBJECT DiskCacheModelDevice(VOID);

VOID DiskCacheModelSetOwner(PSID Owner);

VOID DiskCacheModelFailNext(UCHAR MajorFunction, NTSTATUS Status);

VOID DiskCacheModelHold(BOOLEAN Hold);
ULONG DiskCacheModelHeld(VOID);
BOOLEAN DiskCacheModelCompleteOne(VOID);
ULONG DiskCacheModelCompleteHeld(VOID);

VOID DiskCacheModelClosed(HANDLE Handle);

ULONG DiskCacheModelIrps(UCHAR MajorFunction);

#ifdef __cplusplus
}
#endif
