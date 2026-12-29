#pragma once

inline PCOMMON_CONTEXT OpenNode(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, const DEVICE_OBJECT* Volume)
{
    const PATH_CACHE_TICKET ticket = {};
    PCOMMON_CONTEXT node = nullptr;

    BlorgNodeTableOpen(Path, Meta, &ticket, Volume, &node);

    return node;
}
