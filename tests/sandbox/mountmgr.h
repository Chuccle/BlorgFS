#pragma once

//
// The mount manager's volume-arrival notification, which Driver.c sends it
// so image activation can resolve the B: volume.
//

#define MOUNTMGR_DEVICE_NAME L"\\Device\\MountPointManager"

#define IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION \
    CTL_CODE('m', 11, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _MOUNTMGR_TARGET_NAME
{
    USHORT DeviceNameLength;
    WCHAR DeviceName[1];
} MOUNTMGR_TARGET_NAME, * PMOUNTMGR_TARGET_NAME;
