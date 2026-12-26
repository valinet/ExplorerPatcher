#pragma once

#include <windows.h>

namespace TaskbarOpenFileLocationShared
{
    inline constexpr wchar_t kDataFileName[] = L"EP_TaskbarOpenFileLocation.dat";
    inline constexpr DWORD kMagic = 0x4F465445;       // 'ETFO'
    inline constexpr DWORD kVersion = 1;
    inline constexpr DWORD kRequestMagic = 0x51525445; // 'ETRQ'
    inline constexpr DWORD kRequestVersion = 1;
    inline constexpr wchar_t kRequestPrefix[] = L"EP_TaskbarOpenFileLocation_req_";
    inline constexpr wchar_t kRequestSuffix[] = L".bin";
    inline constexpr size_t kMaxPath = 1024;
    inline constexpr size_t kMaxAumid = 256;

    // Written by explorer.exe into
    // %LOCALAPPDATA%\Packages\Microsoft.Windows.ShellExperienceHost_cw5n1h2txyewy\AC\Temp
    // and read back by ShellExperienceHost.exe (whose %TEMP% is that AppContainer
    // temp folder). This works across the AppContainer boundary where named
    // file mappings can be blocked by the integrity level policy.
    struct Data
    {
        DWORD magic;
        DWORD version;
        DWORD lastWriteTick;
        DWORD enabled;
        wchar_t fileToSelect[kMaxPath];
        wchar_t folderToOpen[kMaxPath];
        wchar_t aumid[kMaxAumid];
        wchar_t fallbackParsing[kMaxPath];
    };

    // Written by ShellExperienceHost.exe (the shell jump-view process runs in an
    // AppContainer and cannot use SHOpenFolderAndSelectItems directly) into its
    // AppContainer temp folder. explorer.exe polls for requests and performs the
    // actual Open Folder and Select Item operation on its behalf.
    struct Request
    {
        DWORD magic;
        DWORD version;
        DWORD requestId;
        DWORD tick;
        Data data;
    };
}