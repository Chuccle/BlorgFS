#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"

void BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    if (DirInfo && 0 == InterlockedDecrement(&DirInfo->RefCount))
    {
        ExFreePool(DirInfo);
    }
}
