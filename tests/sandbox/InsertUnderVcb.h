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

//
// Publishes Node and leaves it as the reap worker leaves a directory it
// found with children: findable, with no references and not queued. A test
// about a node nobody has opened yet starts from here.
//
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
