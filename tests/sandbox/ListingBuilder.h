#pragma once

#include "..\..\src\Driver.h"

#include <cwchar>
#include <string>
#include <vector>

struct TicketNow
{
    PATH_CACHE_TICKET Ticket;

    TicketNow()
    {
        BlorgPathCacheTakeTicket(&Ticket);
    }

    operator const PATH_CACHE_TICKET*() const
    {
        return &Ticket;
    }
};

inline PDIRECTORY_INFO BuildListing(const std::vector<std::wstring>& Files, const std::vector<std::wstring>& SubDirs)
{
    SIZE_T nameBytes = 0;

    for (const auto& name : Files)
    {
        nameBytes += (name.size() + 1) * sizeof(WCHAR);
    }

    for (const auto& name : SubDirs)
    {
        nameBytes += (name.size() + 1) * sizeof(WCHAR);
    }

    PDIRECTORY_INFO info = BlorgAllocateDirectoryInfo(Files.size(), SubDirs.size(), nameBytes);

    if (!info)
    {
        return nullptr;
    }

    PWCH cursor = C_CAST(PWCH, C_CAST(PUCHAR, info) + info->NamesOffset);

    for (SIZE_T i = 0; i < Files.size(); ++i)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(info, i);

        file->Size = 1000 + i;
        file->Name = cursor;
        file->NameLength = Files[i].size();
        wmemcpy(cursor, Files[i].c_str(), Files[i].size() + 1);
        cursor += Files[i].size() + 1;
    }

    for (SIZE_T i = 0; i < SubDirs.size(); ++i)
    {
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(info, i);

        sub->Name = cursor;
        sub->NameLength = SubDirs[i].size();
        wmemcpy(cursor, SubDirs[i].c_str(), SubDirs[i].size() + 1);
        cursor += SubDirs[i].size() + 1;
    }

    BlorgIndexDirectoryInfo(info);

    return info;
}

inline PDIRECTORY_INFO BuildSyntheticListing(int FileCount, int SubDirCount, size_t Pad = 0)
{
    std::vector<std::wstring> files;
    std::vector<std::wstring> subDirs;

    for (int i = 0; i < FileCount; ++i)
    {
        std::wstring name = L"file" + std::to_wstring(i) + L".bin";
        files.push_back((name.size() < Pad) ? std::wstring(Pad - name.size(), L'x') + name : name);
    }

    for (int i = 0; i < SubDirCount; ++i)
    {
        std::wstring name = L"dir" + std::to_wstring(i);
        subDirs.push_back((name.size() < Pad) ? std::wstring(Pad - name.size(), L'x') + name : name);
    }

    return BuildListing(files, subDirs);
}

inline PDIRECTORY_INFO BuildSyntheticListingNamed(const wchar_t* FileName, const wchar_t* SubDirName)
{
    PDIRECTORY_INFO info = BuildListing({ FileName }, { SubDirName });

    if (!info)
    {
        return nullptr;
    }

    BlorgGetFileEntry(info, 0)->Size = 2048;

    return info;
}
