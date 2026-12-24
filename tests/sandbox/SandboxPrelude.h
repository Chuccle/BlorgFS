#pragma once

// winbase.h has a struct _DCB too, and the driver's name must not move.
#define _DCB _WIN32_SERIAL_DCB
#define DCB WIN32_SERIAL_DCB

#include "KernelModel.h"

#undef DCB
#undef _DCB

#include "NtShim.h"
#include "FsRtlShim.h"
#include "IoShim.h"
#include "FileInfoShim.h"
#include "DispatchModel.h"
#include "DriverModel.h"
#include "DiskCacheModel.h"
#include "RegistryModel.h"
#include "WskModel.h"
