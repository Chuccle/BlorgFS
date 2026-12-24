//
// CBMC proof harness for the real VolumeInfo.c: what a query about the volume
// hands back, for every class and every length of buffer (Reply.h).
//

#include "Proof.h"
#include "Reply.h"
#include "Driver.h"
#include "VolumeInfo.c"

struct GLOBAL global;

void VolumeInfoQueryHarness(void)
{
    IRP irp;
    IO_STACK_LOCATION stack;
    DEVICE_OBJECT disk;

    global.DiskDeviceObject = &disk;

    const ULONG length = stack.Parameters.QueryVolume.Length;
    AnyReply(&irp, length, 0);

    const NTSTATUS status = VolumeInfoQuery(&irp, &stack);

    CheckReply(&irp, length, status);

    const ULONG held = (FileFsVolumeInformation == stack.Parameters.QueryVolume.FsInformationClass)
        ? sizeof(BLORGFS_VOLUME_LABEL)
        : sizeof(BLORGFS_FILE_SYSTEM_NAME);
    __CPROVER_assert(NameBytes < held, "a name is copied from inside it");
}
