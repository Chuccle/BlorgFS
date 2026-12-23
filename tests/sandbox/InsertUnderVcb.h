#pragma once

//
// BlorgInsertByPath as the driver calls it: under the VCB resource
// exclusive, which it asserts.
//
inline NTSTATUS InsertUnderVcb(PDCB Parent, const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, const DEVICE_OBJECT* Volume, PCOMMON_CONTEXT* Out)
{
    PERESOURCE vcb = BlorgGetVolumeDeviceExtension(Volume)->Vcb->Header.Resource;

    FsRtlEnterFileSystem();
    ExAcquireResourceExclusiveLite(vcb, TRUE);

    const NTSTATUS result = BlorgInsertByPath(Parent, Path, Meta, Volume, Out);

    ExReleaseResourceLite(vcb);
    FsRtlExitFileSystem();

    return result;
}
