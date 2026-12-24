#pragma once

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

inline void PublishIdle(PCOMMON_CONTEXT Node)
{
    PERESOURCE vcb = BlorgGetVolumeDeviceExtension(Node->VolumeDeviceObject)->Vcb->Header.Resource;

    FsRtlEnterFileSystem();
    ExAcquireResourceExclusiveLite(vcb, TRUE);

    BlorgNodeTablePublish(Node);
    Node->RefCount = 0;

    ExReleaseResourceLite(vcb);
    FsRtlExitFileSystem();
}
