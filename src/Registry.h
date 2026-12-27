#pragma once

#define BLORGFS_REG_PORT_MAX_CHARS 8

VOID BlorgReadRegistryConfig(PUNICODE_STRING ServiceRegistryPath,
    PUNICODE_STRING PortOut, PUNICODE_STRING HostOut, PUNICODE_STRING DiskCachePathOut);
