// TaskbarOpenFileLocation.cpp
//
// Adds an "Open file location" item to the Windows 11 taskbar app's secondary
// (system item) context menu.
//
// How this works:
//   * explorer.exe hooks Taskbar.dll!CTaskListWnd::ShowJumpView, which is called
//     right before the Windows 11 taskbar JumpView flyout is shown for a button.
//     The hook resolves the clicked button to a real file/folder/AUMID and
//     publishes it to a small data file in the ShellExperienceHost AppContainer
//     temp folder (shared by both processes).
//   * ShellExperienceHost.exe (injected by ExplorerPatcher as well) hooks
//     JumpViewUI.dll!CreateContextMenu for the system item submenu and inserts
//     the "Open file location" item above "Properties" (TaskbarJumpViewUI.cpp).
//   * Clicking the item in ShellExperienceHost queues a request file; explorer.exe
//     watches that folder, resolves the target, and opens a native Windows
//     Explorer window at the folder, selecting the executable when possible.
//
// The blank-taskbar context menu and Start menu menus are not affected.

#include <windows.h>
#include <shlobj.h>
#include <shlobj_core.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <propsys.h>
#include <propkey.h>
#include <appmodel.h>
#include <knownfolders.h>
#include <wrl/client.h>
#include <exdisp.h>
#include <shlguid.h>
#include <servprov.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "resource.h"
#include "hooking.h"
#include "TaskbarOpenFileLocationShared.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "propsys.lib")

using Microsoft::WRL::ComPtr;

extern "C" void TaskbarOpenFileLocation_Init(void* funchook);

namespace
{
    const wchar_t* const kSettingsKey = L"Software\\ExplorerPatcher";
    const wchar_t* const kSettingsValue = L"TaskbarOpenFileLocation";
    const wchar_t* const kUseArkeSettingsValue = L"TaskbarOpenFileLocationUseArke";
    const wchar_t kLogFileName[] = L"EP_TaskbarOpenFileLocation.log";

    // ---------------------------------------------------------------------------------
    // Cross-process channel between explorer.exe (where the taskbar button's task group
    // is available) and ShellExperienceHost.exe (where the Windows 11 JumpView menu is
    // rendered and our menu item lives).
    // ---------------------------------------------------------------------------------

    typedef HRESULT (__fastcall *ShowJumpView_t)(
        void* pThis,
        void* taskGroup,
        void* taskItem,
        char flags
    );

    ShowJumpView_t g_origShowJumpView = nullptr;

    void CopySharedString(wchar_t* dst, size_t cch, const std::wstring& src)
    {
        if (!dst || cch == 0)
        {
            return;
        }
        size_t n = src.size();
        if (n >= cch)
        {
            n = cch - 1;
        }
        if (n > 0)
        {
            memcpy(dst, src.data(), n * sizeof(wchar_t));
        }
        dst[n] = L'\0';
    }

    std::wstring ReadSharedString(const wchar_t* src, size_t cch)
    {
        if (!src || cch == 0)
        {
            return std::wstring();
        }
        size_t n = 0;
        while (n < cch && src[n] != L'\0')
        {
            ++n;
        }
        return std::wstring(src, src + n);
    }

    struct ResolvedLocation
    {
        std::wstring fileToSelect;
        std::wstring folderToOpen;
        std::wstring aumid;
    };

    void TbLog(const wchar_t* fmt, ...)
    {
        wchar_t path[MAX_PATH];
        DWORD len = GetTempPathW(ARRAYSIZE(path), path);
        if (len == 0 || len + ARRAYSIZE(kLogFileName) >= ARRAYSIZE(path))
        {
            return;
        }
        wcscat_s(path, kLogFileName);

        FILE* f = nullptr;
        if (_wfopen_s(&f, path, L"a, ccs=UTF-8") != 0 || !f)
        {
            return;
        }

        wchar_t msg[1024];
        va_list args;
        va_start(args, fmt);
        _vsnwprintf_s(msg, _TRUNCATE, fmt, args);
        va_end(args);

        SYSTEMTIME st;
        GetLocalTime(&st);
        fwprintf(
            f,
            L"[%04u-%02u-%02u %02u:%02u:%02u] %s\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            msg
        );
        fclose(f);
    }

    bool IsFeatureEnabled()
    {
        DWORD value = 1;
        DWORD cb = sizeof(value);
        LSTATUS status = RegGetValueW(
            HKEY_CURRENT_USER,
            kSettingsKey,
            kSettingsValue,
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb
        );
        return status != ERROR_SUCCESS || value != 0;
    }

    bool IsUseArkeEnabled()
    {
        // Default off: use the native Windows Explorer.
        DWORD value = 0;
        DWORD cb = sizeof(value);
        LSTATUS status = RegGetValueW(
            HKEY_CURRENT_USER,
            kSettingsKey,
            kUseArkeSettingsValue,
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb
        );
        return status == ERROR_SUCCESS && value != 0;
    }

    std::wstring LoadResourceString(UINT id, LPCWSTR fallback)
    {
        WCHAR text[256] = { 0 };
        HMODULE module = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&TaskbarOpenFileLocation_Init),
                &module
            ) && module)
        {
            LoadStringW(module, id, text, ARRAYSIZE(text));
        }
        if (text[0] == L'\0' && fallback)
        {
            wcscpy_s(text, fallback);
        }
        return std::wstring(text);
    }

    std::wstring GetOpenLocationText()
    {
        return LoadResourceString(IDS_TASKBAR_OPEN_FILE_LOCATION, L"Open file location");
    }

    void ShowOpenLocationError()
    {
        std::wstring title = GetOpenLocationText();
        std::wstring message = LoadResourceString(
            IDS_TASKBAR_OPEN_FILE_LOCATION_ERROR,
            L"Unable to determine the file location for this app."
        );
        MessageBoxW(
            nullptr,
            message.c_str(),
            title.c_str(),
            MB_OK | MB_ICONINFORMATION | MB_TOPMOST
        );
    }

    bool GetShellExperienceHostTempDir(std::wstring& dir)
    {
        PWSTR localAppData = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) &&
            localAppData)
        {
            std::wstring candidate(localAppData);
            CoTaskMemFree(localAppData);
            candidate += L"\\Packages\\Microsoft.Windows.ShellExperienceHost_cw5n1h2txyewy\\AC\\Temp\\";
            if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                dir = candidate;
                return true;
            }
        }

        wchar_t tempDir[MAX_PATH];
        DWORD tempLen = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
        if (tempLen > 0 && tempLen < ARRAYSIZE(tempDir) &&
            wcsstr(tempDir, L"ShellExperienceHost_cw5n1h2txyewy") != nullptr)
        {
            std::wstring candidate(tempDir);
            if (!candidate.empty() && candidate.back() != L'\\')
            {
                candidate.push_back(L'\\');
            }
            dir = candidate;
            return true;
        }
        return false;
    }

    bool GetShellExperienceHostTempDataPath(std::wstring& path)
    {
        std::wstring dir;
        if (!GetShellExperienceHostTempDir(dir))
        {
            return false;
        }
        path = dir + TaskbarOpenFileLocationShared::kDataFileName;
        return true;
    }

    bool WriteSharedDataFile(
        const ResolvedLocation& location,
        const std::wstring& fallbackParsing
    )
    {
        std::wstring path;
        if (!GetShellExperienceHostTempDataPath(path) || path.empty())
        {
            TbLog(L"WriteSharedDataFile: unable to build temp data path");
            return false;
        }

        TaskbarOpenFileLocationShared::Data data = {};
        data.magic = TaskbarOpenFileLocationShared::kMagic;
        data.version = TaskbarOpenFileLocationShared::kVersion;
        data.lastWriteTick = GetTickCount();
        data.enabled = IsFeatureEnabled() ? 1 : 0;
        CopySharedString(
            data.fileToSelect,
            ARRAYSIZE(data.fileToSelect),
            location.fileToSelect
        );
        CopySharedString(
            data.folderToOpen,
            ARRAYSIZE(data.folderToOpen),
            location.folderToOpen
        );
        CopySharedString(data.aumid, ARRAYSIZE(data.aumid), location.aumid);
        CopySharedString(
            data.fallbackParsing,
            ARRAYSIZE(data.fallbackParsing),
            fallbackParsing
        );

        std::wstring tempPath = path + L".tmp";
        HANDLE h = CreateFileW(
            tempPath.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE)
        {
            TbLog(
                L"WriteSharedDataFile: CreateFileW failed error=%lu path=[%s]",
                GetLastError(),
                tempPath.c_str()
            );
            return false;
        }

        DWORD written = 0;
        BOOL writeOk = WriteFile(h, &data, sizeof(data), &written, nullptr);
        CloseHandle(h);
        if (!writeOk || written != sizeof(data))
        {
            TbLog(
                L"WriteSharedDataFile: WriteFile failed error=%lu written=%lu expected=%zu",
                GetLastError(),
                written,
                sizeof(data)
            );
            DeleteFileW(tempPath.c_str());
            return false;
        }

        if (!MoveFileExW(
                tempPath.c_str(),
                path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
            ))
        {
            TbLog(
                L"WriteSharedDataFile: MoveFileExW failed error=%lu target=[%s]",
                GetLastError(),
                path.c_str()
            );
            DeleteFileW(tempPath.c_str());
            return false;
        }

        return true;
    }

    bool ReadSharedDataFile(
        ResolvedLocation& location,
        std::wstring& fallbackParsing,
        bool* hasFreshData
    )
    {
        std::wstring path;
        if (!GetShellExperienceHostTempDataPath(path) || path.empty())
        {
            return false;
        }

        HANDLE h = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        TaskbarOpenFileLocationShared::Data data = {};
        DWORD read = 0;
        BOOL readOk = ReadFile(h, &data, sizeof(data), &read, nullptr);
        CloseHandle(h);
        if (!readOk || read != sizeof(data) ||
            data.magic != TaskbarOpenFileLocationShared::kMagic ||
            data.version != TaskbarOpenFileLocationShared::kVersion)
        {
            return false;
        }

        location.fileToSelect = ReadSharedString(
            data.fileToSelect,
            ARRAYSIZE(data.fileToSelect)
        );
        location.folderToOpen = ReadSharedString(
            data.folderToOpen,
            ARRAYSIZE(data.folderToOpen)
        );
        location.aumid = ReadSharedString(data.aumid, ARRAYSIZE(data.aumid));
        fallbackParsing = ReadSharedString(
            data.fallbackParsing,
            ARRAYSIZE(data.fallbackParsing)
        );
        if (hasFreshData)
        {
            *hasFreshData = data.lastWriteTick != 0;
        }
        return true;
    }

    bool IsShellExperienceHostProcess()
    {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
        return len > 0 && StrStrIW(exePath, L"ShellExperienceHost.exe") != nullptr;
    }

    bool WriteOpenLocationRequest(
        const ResolvedLocation& location,
        const std::wstring& fallbackParsing
    )
    {
        std::wstring dir;
        if (!GetShellExperienceHostTempDir(dir))
        {
            TbLog(L"WriteOpenLocationRequest: unable to build temp dir");
            return false;
        }

        TaskbarOpenFileLocationShared::Request request = {};
        request.magic = TaskbarOpenFileLocationShared::kRequestMagic;
        request.version = TaskbarOpenFileLocationShared::kRequestVersion;
        request.requestId = static_cast<DWORD>(GetTickCount64());
        request.tick = GetTickCount();
        request.data.magic = TaskbarOpenFileLocationShared::kMagic;
        request.data.version = TaskbarOpenFileLocationShared::kVersion;
        request.data.lastWriteTick = request.tick;
        CopySharedString(request.data.fileToSelect, ARRAYSIZE(request.data.fileToSelect), location.fileToSelect);
        CopySharedString(request.data.folderToOpen, ARRAYSIZE(request.data.folderToOpen), location.folderToOpen);
        CopySharedString(request.data.aumid, ARRAYSIZE(request.data.aumid), location.aumid);
        CopySharedString(request.data.fallbackParsing, ARRAYSIZE(request.data.fallbackParsing), fallbackParsing);

        wchar_t fileName[128] = {};
        swprintf_s(
            fileName,
            ARRAYSIZE(fileName),
            L"%llu_%lu%s",
            static_cast<unsigned long long>(GetTickCount64()),
            GetCurrentThreadId(),
            TaskbarOpenFileLocationShared::kRequestSuffix
        );
        std::wstring finalPath = dir + TaskbarOpenFileLocationShared::kRequestPrefix + fileName;
        std::wstring tempPath = finalPath + L".tmp";

        HANDLE h = CreateFileW(
            tempPath.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE)
        {
            TbLog(
                L"WriteOpenLocationRequest: CreateFileW failed error=%lu path=[%s]",
                GetLastError(),
                tempPath.c_str()
            );
            return false;
        }

        DWORD written = 0;
        BOOL ok = WriteFile(h, &request, sizeof(request), &written, nullptr);
        DWORD writeError = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(h);
        if (!ok || written != sizeof(request))
        {
            TbLog(
                L"WriteOpenLocationRequest: WriteFile failed error=%lu written=%lu expected=%zu",
                writeError,
                written,
                sizeof(request)
            );
            DeleteFileW(tempPath.c_str());
            return false;
        }

        if (!MoveFileExW(tempPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            TbLog(
                L"WriteOpenLocationRequest: MoveFileExW failed error=%lu target=[%s]",
                GetLastError(),
                finalPath.c_str()
            );
            DeleteFileW(tempPath.c_str());
            return false;
        }

        TbLog(
            L"WriteOpenLocationRequest: queued id=%lu file=[%s] folder=[%s] aumid=[%s] path=[%s]",
            request.requestId,
            location.fileToSelect.c_str(),
            location.folderToOpen.c_str(),
            location.aumid.c_str(),
            finalPath.c_str()
        );
        return true;
    }



    // ---------------------------------------------------------------------------------
    // Safe accessors for the internal taskbar COM objects.
    //
    // The taskbar button menu receives:
    //   taskGroup : ITaskGroup*      (CTaskGroup in Taskbar.dll)
    //   taskItem  : ITaskGroupTaskItem* / ITaskItem*  (may be NULL for pinned, not running)
    //
    // Verified against Taskbar.dll 26100.9711 (and matching Microsoft public symbols):
    //   taskGroup vtable + 0x108 : returns an owned full PIDL for the pinned app /
    //                              shortcut (the same PIDL Windows uses to build the menu)
    //   taskGroup vtable + 0x0E0 : HRESULT GetLastActiveItem(ITaskItem** out)
    //   taskItem  vtable + 0x088 : HWND for the task item
    // Calls are wrapped in SEH so an unexpected layout on another OS build cannot
    // crash Explorer.
    // ---------------------------------------------------------------------------------

    HWND SafeGetTaskItemWindow(void* taskItem)
    {
        if (!taskItem)
        {
            return nullptr;
        }
        __try
        {
            void** vtbl = *reinterpret_cast<void***>(taskItem);
            if (!vtbl)
            {
                return nullptr;
            }
            typedef HWND (__fastcall *GetWindow_t)(void*);
            GetWindow_t fn = reinterpret_cast<GetWindow_t>(vtbl[0x88 / sizeof(void*)]);
            if (!fn)
            {
                return nullptr;
            }
            HWND hwnd = fn(taskItem);
            return IsWindow(hwnd) ? hwnd : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return nullptr;
        }
    }

    void* SafeGetLastActiveItem(void* taskGroup)
    {
        if (!taskGroup)
        {
            return nullptr;
        }
        void* item = nullptr;
        __try
        {
            void** vtbl = *reinterpret_cast<void***>(taskGroup);
            if (!vtbl)
            {
                return nullptr;
            }
            typedef HRESULT (__fastcall *GetLastActiveItem_t)(void*, void**);
            GetLastActiveItem_t fn = reinterpret_cast<GetLastActiveItem_t>(vtbl[0xE0 / sizeof(void*)]);
            if (!fn)
            {
                return nullptr;
            }
            HRESULT hr = fn(taskGroup, &item);
            if (FAILED(hr))
            {
                item = nullptr;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            item = nullptr;
        }
        return item;
    }

    void SafeReleaseUnknown(void* obj)
    {
        if (!obj)
        {
            return;
        }
        __try
        {
            void** vtbl = *reinterpret_cast<void***>(obj);
            if (vtbl)
            {
                typedef ULONG (__fastcall *Release_t)(void*);
                Release_t fn = reinterpret_cast<Release_t>(vtbl[2]);
                if (fn)
                {
                    fn(obj);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    PIDLIST_ABSOLUTE SafeGetTaskGroupPidl(void* taskGroup)
    {
        if (!taskGroup)
        {
            return nullptr;
        }
        PIDLIST_ABSOLUTE pidl = nullptr;
        __try
        {
            void** vtbl = *reinterpret_cast<void***>(taskGroup);
            if (!vtbl)
            {
                return nullptr;
            }
            typedef PIDLIST_ABSOLUTE (__fastcall *GetPidl_t)(void*);
            GetPidl_t fn = reinterpret_cast<GetPidl_t>(vtbl[0x108 / sizeof(void*)]);
            if (!fn)
            {
                return nullptr;
            }
            pidl = fn(taskGroup);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return nullptr;
        }
        return pidl;
    }

    // ---------------------------------------------------------------------------------
    // Path / application resolution helpers
    // ---------------------------------------------------------------------------------

    bool GetProcessImagePath(DWORD pid, std::wstring& path)
    {
        if (pid == 0)
        {
            return false;
        }
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process)
        {
            return false;
        }
        WCHAR buffer[32768];
        DWORD size = ARRAYSIZE(buffer);
        BOOL ok = QueryFullProcessImageNameW(process, 0, buffer, &size);
        CloseHandle(process);
        if (!ok || size == 0)
        {
            return false;
        }
        path.assign(buffer, size);
        return !path.empty();
    }

    std::wstring GetWindowAppUserModelId(HWND hwnd)
    {
        std::wstring result;
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) && store)
        {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv)))
            {
                if (pv.vt == VT_LPWSTR && pv.pwszVal)
                {
                    result = pv.pwszVal;
                }
                PropVariantClear(&pv);
            }
            store->Release();
        }
        return result;
    }

    bool IsHostProcessName(const std::wstring& exePath)
    {
        if (exePath.empty())
        {
            return false;
        }
        const WCHAR* base = PathFindFileNameW(exePath.c_str());
        return _wcsicmp(base, L"ApplicationFrameHost.exe") == 0 ||
               _wcsicmp(base, L"WWAHost.exe") == 0;
    }

    struct ChildProcessSearch
    {
        DWORD framePid;
        std::wstring* result;
    };

    BOOL CALLBACK EnumChildForProcess(HWND child, LPARAM lParam)
    {
        ChildProcessSearch* search = reinterpret_cast<ChildProcessSearch*>(lParam);
        DWORD pid = 0;
        GetWindowThreadProcessId(child, &pid);
        if (pid == 0 || pid == search->framePid)
        {
            return TRUE;
        }
        std::wstring exe;
        if (GetProcessImagePath(pid, exe) &&
            !IsHostProcessName(exe) &&
            GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            *search->result = exe;
            return FALSE;
        }
        return TRUE;
    }

    bool FindChildProcessExe(HWND frame, std::wstring& result)
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(frame, &pid);
        ChildProcessSearch search = { pid, &result };
        EnumChildWindows(frame, EnumChildForProcess, reinterpret_cast<LPARAM>(&search));
        return !result.empty();
    }

    bool ResolveAumidToPackagePath(const std::wstring& aumid, std::wstring& outDir)
    {
        if (aumid.empty())
        {
            return false;
        }
        size_t bang = aumid.find(L'!');
        if (bang == std::wstring::npos || bang == 0)
        {
            return false;
        }
        std::wstring pfn = aumid.substr(0, bang);
        if (pfn.find(L'_') == std::wstring::npos)
        {
            return false;
        }

        UINT32 count = 0;
        UINT32 bufferLength = 0;
        LONG rc = GetPackagesByPackageFamily(pfn.c_str(), &count, nullptr, &bufferLength, nullptr);
        if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0)
        {
            return false;
        }

        std::vector<PWSTR> fullNames(count);
        std::vector<WCHAR> buffer(bufferLength + 1);
        rc = GetPackagesByPackageFamily(
            pfn.c_str(),
            &count,
            fullNames.data(),
            &bufferLength,
            buffer.data()
        );
        if (rc != ERROR_SUCCESS)
        {
            return false;
        }

        for (UINT32 i = 0; i < count; ++i)
        {
            UINT32 pathLength = 0;
            rc = GetPackagePathByFullName(fullNames[i], &pathLength, nullptr);
            if (rc == ERROR_INSUFFICIENT_BUFFER && pathLength > 0)
            {
                std::vector<WCHAR> pathBuffer(pathLength + 1);
                if (GetPackagePathByFullName(fullNames[i], &pathLength, pathBuffer.data()) == ERROR_SUCCESS)
                {
                    std::wstring dir(pathBuffer.data());
                    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/'))
                    {
                        dir.pop_back();
                    }
                    if (!dir.empty() && GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
                    {
                        outDir = dir;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    std::wstring ExtractAumidFromParsingName(const std::wstring& parsingName)
    {
        if (parsingName.empty())
        {
            return std::wstring();
        }
        size_t pos = parsingName.find_last_of(L'\\');
        std::wstring tail = (pos == std::wstring::npos) ? parsingName : parsingName.substr(pos + 1);
        if (tail.find(L'!') != std::wstring::npos && tail.find(L'_') != std::wstring::npos)
        {
            return tail;
        }
        return std::wstring();
    }

    std::wstring ExtractAumidFromArguments(const std::wstring& arguments)
    {
        static const wchar_t kPrefix[] = L"shell:AppsFolder\\";
        const size_t prefixLen = ARRAYSIZE(kPrefix) - 1;
        size_t pos = arguments.find(L"shell:AppsFolder\\");
        if (pos == std::wstring::npos)
        {
            pos = arguments.find(L"shell:AppsFolder:");
            if (pos == std::wstring::npos)
            {
                return std::wstring();
            }
        }
        else
        {
            pos += prefixLen;
            while (pos < arguments.size() && arguments[pos] == L'\\')
            {
                ++pos;
            }
        }
        if (pos >= arguments.size())
        {
            return std::wstring();
        }
        std::wstring tail = arguments.substr(pos);
        size_t end = tail.find_first_of(L"\" ");
        if (end != std::wstring::npos)
        {
            tail.resize(end);
        }
        if (tail.find(L'!') != std::wstring::npos)
        {
            return tail;
        }
        return std::wstring();
    }

    bool ResolveShortcut(const std::wstring& lnkPath, ResolvedLocation& out)
    {
        ComPtr<IShellLinkW> link;
        HRESULT hr = CoCreateInstance(
            CLSID_ShellLink,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&link)
        );
        if (FAILED(hr) || !link)
        {
            return false;
        }

        ComPtr<IPersistFile> persist;
        if (FAILED(link.As(&persist)) || FAILED(persist->Load(lnkPath.c_str(), STGM_READ)))
        {
            return false;
        }

        WCHAR arguments[2048];
        arguments[0] = L'\0';
        link->GetArguments(arguments, ARRAYSIZE(arguments));
        std::wstring aumid = ExtractAumidFromArguments(arguments);
        if (!aumid.empty())
        {
            out.aumid = aumid;
            std::wstring dir;
            if (ResolveAumidToPackagePath(aumid, dir))
            {
                out.folderToOpen = dir;
            }
            return true;
        }

        WCHAR target[4096];
        target[0] = L'\0';
        hr = link->GetPath(target, ARRAYSIZE(target), nullptr, 0);
        std::wstring targetPath;
        if (SUCCEEDED(hr) && target[0] != L'\0')
        {
            targetPath = target;
        }

        if (targetPath.empty())
        {
            PIDLIST_ABSOLUTE targetPidl = nullptr;
            if (SUCCEEDED(link->GetIDList(&targetPidl)) && targetPidl)
            {
                WCHAR fromPidl[MAX_PATH * 4];
                if (SHGetPathFromIDListW(targetPidl, fromPidl) && fromPidl[0])
                {
                    targetPath = fromPidl;
                }
                ILFree(targetPidl);
            }
        }

        if (targetPath.empty())
        {
            return false;
        }

        if (PathIsDirectoryW(targetPath.c_str()))
        {
            out.folderToOpen = targetPath;
            return true;
        }

        out.fileToSelect = targetPath;
        return true;
    }

    bool ResolvePidl(PIDLIST_ABSOLUTE pidl, ResolvedLocation& out)
    {
        if (!pidl)
        {
            return false;
        }

        WCHAR path[MAX_PATH * 4];
        path[0] = L'\0';
        if (SHGetPathFromIDListW(pidl, path) && path[0] != L'\0')
        {
            std::wstring pathStr(path);
            if (PathIsDirectoryW(pathStr.c_str()))
            {
                out.folderToOpen = pathStr;
                return true;
            }
            if (_wcsicmp(PathFindExtensionW(pathStr.c_str()), L".lnk") == 0)
            {
                if (ResolveShortcut(pathStr, out))
                {
                    return true;
                }
            }
            out.fileToSelect = pathStr;
            return true;
        }

        PWSTR parsingName = nullptr;
        if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parsingName)) && parsingName)
        {
            std::wstring parsing(parsingName);
            CoTaskMemFree(parsingName);

            std::wstring aumid = ExtractAumidFromParsingName(parsing);
            if (!aumid.empty())
            {
                out.aumid = aumid;
                std::wstring dir;
                if (ResolveAumidToPackagePath(aumid, dir))
                {
                    out.folderToOpen = dir;
                }
                return true;
            }

            if (PathIsFileSpecW(parsing.c_str()) == FALSE &&
                GetFileAttributesW(parsing.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                out.fileToSelect = parsing;
                return true;
            }
        }

        ComPtr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&item))) && item)
        {
            PWSTR filesystemPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &filesystemPath)) && filesystemPath)
            {
                std::wstring pathStr(filesystemPath);
                CoTaskMemFree(filesystemPath);
                if (PathIsDirectoryW(pathStr.c_str()))
                {
                    out.folderToOpen = pathStr;
                }
                else
                {
                    out.fileToSelect = pathStr;
                }
                return true;
            }
        }

        return false;
    }

    std::wstring GetProcessAppUserModelId(DWORD pid)
    {
        if (pid == 0)
        {
            return std::wstring();
        }
        HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProcess)
        {
            return std::wstring();
        }
        wchar_t buffer[512] = {};
        UINT32 length = ARRAYSIZE(buffer);
        LONG rc = GetApplicationUserModelId(hProcess, &length, buffer);
        CloseHandle(hProcess);
        if (rc != ERROR_SUCCESS || buffer[0] == L'\0')
        {
            return std::wstring();
        }
        return std::wstring(buffer);
    }

    bool ResolveFromWindow(HWND hwnd, ResolvedLocation& out)
    {
        if (!IsWindow(hwnd))
        {
            return false;
        }

        std::wstring aumid = GetWindowAppUserModelId(hwnd);

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        std::wstring exe;
        GetProcessImagePath(pid, exe);

        if (IsHostProcessName(exe))
        {
            // UWP app framed by ApplicationFrameHost. Prefer the real package process
            // (a child CoreWindow) so we can select the executable inside the package.
            std::wstring childExe;
            if (FindChildProcessExe(hwnd, childExe))
            {
                out.fileToSelect = childExe;
                if (!aumid.empty())
                {
                    out.aumid = aumid;
                }
                return true;
            }
            if (!aumid.empty())
            {
                out.aumid = aumid;
                std::wstring dir;
                if (ResolveAumidToPackagePath(aumid, dir))
                {
                    out.folderToOpen = dir;
                }
                return true;
            }
            return false;
        }

        if (!exe.empty())
        {
            if (GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                out.fileToSelect = exe;
                if (out.aumid.empty())
                {
                    out.aumid = GetProcessAppUserModelId(pid);
                }
                return true;
            }
            if (!aumid.empty())
            {
                std::wstring dir;
                if (ResolveAumidToPackagePath(aumid, dir))
                {
                    out.aumid = aumid;
                    out.folderToOpen = dir;
                    return true;
                }
            }
            out.fileToSelect = exe;
            return true;
        }

        if (!aumid.empty())
        {
            out.aumid = aumid;
            std::wstring dir;
            if (ResolveAumidToPackagePath(aumid, dir))
            {
                out.folderToOpen = dir;
            }
            return true;
        }

        return false;
    }

    // ---------------------------------------------------------------------
    // Native Explorer window + Shell COM navigation
    //
    // ShellExecuteW("open", folder) and SHOpenFolderAndSelectItems go through
    // the user's registered Folder\shell\open handler.  That handler can be a
    // third-party file manager, in which case no native explorer.exe window
    // (CabinetWClass) is created.  To guarantee that we open Windows File
    // Explorer we create a fresh native CabinetWClass window with
    // `explorer.exe /n,shell:...` (which does not go through Folder\shell\open)
    // and navigate/select inside it through the documented Shell COM
    // interfaces (IShellWindows -> IWebBrowser2 -> IShellBrowser/IFolderView).
    // ---------------------------------------------------------------------

    std::wstring NormalizeComparePath(const std::wstring& path)
    {
        std::wstring normalized = path;
        for (auto& ch : normalized)
        {
            if (ch == L'/')
            {
                ch = L'\\';
            }
        }
        while (normalized.size() > 3 && normalized.back() == L'\\')
        {
            normalized.pop_back();
        }
        return normalized;
    }

    bool PathEqualsNoCase(const std::wstring& left, const std::wstring& right)
    {
        const std::wstring a = NormalizeComparePath(left);
        const std::wstring b = NormalizeComparePath(right);
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
    }

    bool EndsWithNoCase(const std::wstring& value, const std::wstring& suffix)
    {
        if (suffix.empty() || suffix.size() > value.size())
        {
            return false;
        }
        return _wcsicmp(value.c_str() + value.size() - suffix.size(), suffix.c_str()) == 0;
    }

    std::wstring GetFileNamePart(const std::wstring& path)
    {
        const size_t pos = path.find_last_of(L"\\/");
        return pos == std::wstring::npos ? path : path.substr(pos + 1);
    }

    std::wstring GetParentFolderPath(const std::wstring& filePath)
    {
        const size_t pos = filePath.find_last_of(L"\\/");
        if (pos == std::wstring::npos)
        {
            return std::wstring();
        }
        if (pos == 2 && filePath.size() >= 3 && filePath[1] == L':')
        {
            return filePath.substr(0, 3);
        }
        return filePath.substr(0, pos);
    }

    bool IsCabinetWClass(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd))
        {
            return false;
        }
        WCHAR className[64] = {};
        if (GetClassNameW(hwnd, className, ARRAYSIZE(className)) == 0)
        {
            return false;
        }
        return wcscmp(className, L"CabinetWClass") == 0;
    }

    BOOL CALLBACK EnumCabinetWindowsProc(HWND hwnd, LPARAM lParam)
    {
        auto* windows = reinterpret_cast<std::vector<HWND>*>(lParam);
        if (windows && IsCabinetWClass(hwnd))
        {
            windows->push_back(hwnd);
        }
        return TRUE;
    }

    std::vector<HWND> SnapshotCabinetWindows()
    {
        std::vector<HWND> windows;
        EnumWindows(EnumCabinetWindowsProc, reinterpret_cast<LPARAM>(&windows));
        return windows;
    }

    bool LaunchNewExplorerShellWindow(const std::wstring& namespaceSpec, HWND* outHwnd)
    {
        if (outHwnd)
        {
            *outHwnd = nullptr;
        }

        const std::vector<HWND> before = SnapshotCabinetWindows();

        WCHAR windowsDir[MAX_PATH] = {};
        if (GetWindowsDirectoryW(windowsDir, MAX_PATH) == 0)
        {
            TbLog(L"NativeExplorer: GetWindowsDirectoryW failed err=%lu", GetLastError());
            return false;
        }

        const std::wstring explorerExe = std::wstring(windowsDir) + L"\\explorer.exe";
        std::wstring commandLine = L"\"" + explorerExe + L"\" /n," + namespaceSpec;
        std::vector<WCHAR> commandBuffer(commandLine.begin(), commandLine.end());
        commandBuffer.push_back(L'\0');

        STARTUPINFOW startupInfo = {};
        startupInfo.cb = sizeof(startupInfo);
        PROCESS_INFORMATION processInfo = {};
        const BOOL created = CreateProcessW(
            explorerExe.c_str(),
            commandBuffer.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_UNICODE_ENVIRONMENT,
            nullptr,
            nullptr,
            &startupInfo,
            &processInfo
        );
        if (!created)
        {
            TbLog(
                L"NativeExplorer: CreateProcess failed err=%lu cmd=[%s]",
                GetLastError(),
                commandLine.c_str()
            );
            return false;
        }
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);

        const ULONGLONG start = GetTickCount64();
        while (GetTickCount64() - start < 5000)
        {
            const std::vector<HWND> now = SnapshotCabinetWindows();
            for (HWND hwnd : now)
            {
                if (std::find(before.begin(), before.end(), hwnd) == before.end())
                {
                    if (outHwnd)
                    {
                        *outHwnd = hwnd;
                    }
                    TbLog(
                        L"NativeExplorer: new CabinetWClass hwnd=%p for [%s]",
                        hwnd,
                        namespaceSpec.c_str()
                    );
                    return true;
                }
            }
            Sleep(50);
        }

        TbLog(
            L"NativeExplorer: timed out waiting for new CabinetWClass for [%s]",
            namespaceSpec.c_str()
        );
        return false;
    }

    ComPtr<IShellBrowser> FindShellBrowserForWindow(HWND targetHwnd)
    {
        ComPtr<IShellWindows> shellWindows;
        HRESULT hr = CoCreateInstance(
            CLSID_ShellWindows,
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&shellWindows)
        );
        if (FAILED(hr) || !shellWindows)
        {
            TbLog(L"FindShellBrowser: CoCreateInstance(CLSID_ShellWindows) hr=0x%08X", hr);
            return nullptr;
        }

        long count = 0;
        hr = shellWindows->get_Count(&count);
        if (FAILED(hr))
        {
            TbLog(L"FindShellBrowser: get_Count hr=0x%08X", hr);
            return nullptr;
        }

        for (long i = 0; i < count; ++i)
        {
            VARIANT index;
            VariantInit(&index);
            index.vt = VT_I4;
            index.lVal = i;

            ComPtr<IDispatch> dispatch;
            hr = shellWindows->Item(index, dispatch.GetAddressOf());
            if (FAILED(hr) || !dispatch)
            {
                continue;
            }

            ComPtr<IWebBrowser2> webBrowser;
            hr = dispatch.As(&webBrowser);
            if (FAILED(hr) || !webBrowser)
            {
                continue;
            }

            SHANDLE_PTR rawHwnd = 0;
            hr = webBrowser->get_HWND(&rawHwnd);
            if (FAILED(hr))
            {
                continue;
            }

            HWND shellHwnd = reinterpret_cast<HWND>(rawHwnd);
            TbLog(
                L"FindShellBrowser: item=%ld hwnd=%p target=%p",
                i,
                shellHwnd,
                targetHwnd
            );
            if (shellHwnd != targetHwnd)
            {
                continue;
            }

            ComPtr<IShellBrowser> shellBrowser;
            hr = webBrowser.As(&shellBrowser);
            if (SUCCEEDED(hr) && shellBrowser)
            {
                TbLog(L"FindShellBrowser: got IShellBrowser by QI");
                return shellBrowser;
            }

            TbLog(L"FindShellBrowser: QI IShellBrowser hr=0x%08X, trying IServiceProvider", hr);
            ComPtr<IServiceProvider> serviceProvider;
            hr = webBrowser.As(&serviceProvider);
            if (SUCCEEDED(hr) && serviceProvider)
            {
                hr = serviceProvider->QueryService(
                    SID_STopLevelBrowser,
                    IID_PPV_ARGS(&shellBrowser)
                );
                if (SUCCEEDED(hr) && shellBrowser)
                {
                    TbLog(L"FindShellBrowser: got IShellBrowser by IServiceProvider");
                    return shellBrowser;
                }
                TbLog(L"FindShellBrowser: QueryService(SID_STopLevelBrowser) hr=0x%08X", hr);
            }
        }

        TbLog(L"FindShellBrowser: no IShellBrowser found for hwnd=%p", targetHwnd);
        return nullptr;
    }

    ComPtr<IShellBrowser> AcquireShellBrowserForWindow(HWND targetHwnd)
    {
        const ULONGLONG start = GetTickCount64();
        while (GetTickCount64() - start < 4000)
        {
            ComPtr<IShellBrowser> browser = FindShellBrowserForWindow(targetHwnd);
            if (browser)
            {
                return browser;
            }
            if (!IsWindow(targetHwnd))
            {
                return nullptr;
            }
            Sleep(100);
        }
        return nullptr;
    }

    bool WaitForBrowserFolder(IShellBrowser* browser, const std::wstring& folderPath, DWORD timeoutMs)
    {
        if (!browser)
        {
            return false;
        }
        const ULONGLONG start = GetTickCount64();
        do
        {
            ComPtr<IShellView> shellView;
            HRESULT hr = browser->QueryActiveShellView(&shellView);
            if (SUCCEEDED(hr) && shellView)
            {
                ComPtr<IFolderView> folderView;
                if (SUCCEEDED(shellView.As(&folderView)) && folderView)
                {
                    ComPtr<IShellItem> folderItem;
                    if (SUCCEEDED(folderView->GetFolder(IID_PPV_ARGS(&folderItem))) && folderItem)
                    {
                        PWSTR name = nullptr;
                        if (SUCCEEDED(folderItem->GetDisplayName(SIGDN_FILESYSPATH, &name)) && name)
                        {
                            const std::wstring currentPath(name);
                            CoTaskMemFree(name);
                            TbLog(L"WaitForBrowserFolder: current=[%s]", currentPath.c_str());
                            if (PathEqualsNoCase(currentPath, folderPath))
                            {
                                return true;
                            }
                        }
                    }
                }
            }
            Sleep(100);
        } while (GetTickCount64() - start < timeoutMs);
        return false;
    }

    int FindFolderViewItemIndexOnce(
        IFolderView* folderView,
        const std::wstring& filePath,
        const std::wstring& aumid
    )
    {
        if (!folderView)
        {
            return -1;
        }
        ComPtr<IEnumIDList> enumerator;
        HRESULT hr = folderView->Items(SVGIO_ALLVIEW, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || !enumerator)
        {
            TbLog(L"FindFolderItem: IFolderView::Items hr=0x%08X", hr);
            return -1;
        }

        const std::wstring fileName = GetFileNamePart(filePath);
        const std::wstring aumidWithSlash = L"\\" + aumid;
        int index = 0;
        for (;;)
        {
            LPITEMIDLIST childPidl = nullptr;
            ULONG fetched = 0;
            hr = enumerator->Next(1, &childPidl, &fetched);
            if (hr != S_OK || fetched != 1 || !childPidl)
            {
                break;
            }

            bool matched = false;
            if (!aumid.empty())
            {
                PWSTR relativeName = nullptr;
                if (SUCCEEDED(SHGetNameFromIDList(childPidl, SIGDN_PARENTRELATIVEPARSING, &relativeName)) && relativeName)
                {
                    const std::wstring name(relativeName);
                    CoTaskMemFree(relativeName);
                    if (_wcsicmp(name.c_str(), aumid.c_str()) == 0 || EndsWithNoCase(name, aumidWithSlash))
                    {
                        matched = true;
                    }
                }

                if (!matched)
                {
                    PWSTR absoluteName = nullptr;
                    if (SUCCEEDED(SHGetNameFromIDList(childPidl, SIGDN_DESKTOPABSOLUTEPARSING, &absoluteName)) && absoluteName)
                    {
                        const std::wstring name(absoluteName);
                        CoTaskMemFree(absoluteName);
                        if (_wcsicmp(name.c_str(), aumid.c_str()) == 0 || EndsWithNoCase(name, aumidWithSlash))
                        {
                            matched = true;
                        }
                    }
                }
            }
            else if (!filePath.empty())
            {
                PWSTR fullPath = nullptr;
                if (SUCCEEDED(SHGetNameFromIDList(childPidl, SIGDN_FILESYSPATH, &fullPath)) && fullPath)
                {
                    const std::wstring name(fullPath);
                    CoTaskMemFree(fullPath);
                    if (PathEqualsNoCase(name, filePath))
                    {
                        matched = true;
                    }
                }

                if (!matched && !fileName.empty())
                {
                    PWSTR relativeName = nullptr;
                    if (SUCCEEDED(SHGetNameFromIDList(childPidl, SIGDN_PARENTRELATIVEPARSING, &relativeName)) && relativeName)
                    {
                        const std::wstring name(relativeName);
                        CoTaskMemFree(relativeName);
                        if (_wcsicmp(name.c_str(), fileName.c_str()) == 0)
                        {
                            matched = true;
                        }
                    }
                }
            }

            CoTaskMemFree(childPidl);
            if (matched)
            {
                return index;
            }
            ++index;
            if (index > 200000)
            {
                break;
            }
        }
        return -1;
    }

    int FindFolderViewItemIndex(
        IShellBrowser* browser,
        const std::wstring& filePath,
        const std::wstring& aumid,
        DWORD timeoutMs
    )
    {
        const ULONGLONG start = GetTickCount64();
        do
        {
            ComPtr<IShellView> shellView;
            if (SUCCEEDED(browser->QueryActiveShellView(&shellView)) && shellView)
            {
                ComPtr<IFolderView> folderView;
                if (SUCCEEDED(shellView.As(&folderView)) && folderView)
                {
                    const int index = FindFolderViewItemIndexOnce(
                        folderView.Get(),
                        filePath,
                        aumid
                    );
                    if (index >= 0)
                    {
                        return index;
                    }
                }
            }
            if (timeoutMs == 0)
            {
                break;
            }
            Sleep(150);
        } while (GetTickCount64() - start < timeoutMs);
        return -1;
    }

    void ActivateExplorerWindow(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd))
        {
            return;
        }
        if (IsIconic(hwnd))
        {
            ShowWindow(hwnd, SW_RESTORE);
        }
        else
        {
            ShowWindow(hwnd, SW_SHOW);
        }
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
    }

    bool OpenNativeExplorerFolder(const std::wstring& folderPath, const std::wstring& fileToSelect)
    {
        if (folderPath.empty())
        {
            return false;
        }

        TbLog(
            L"NativeExplorerFolder: folder=[%s] file=[%s]",
            folderPath.c_str(),
            fileToSelect.c_str()
        );

        PIDLIST_ABSOLUTE folderPidl = nullptr;
        HRESULT hr = SHParseDisplayName(folderPath.c_str(), nullptr, &folderPidl, 0, nullptr);
        if (FAILED(hr) || !folderPidl)
        {
            TbLog(L"NativeExplorerFolder: SHParseDisplayName hr=0x%08X", hr);
            return false;
        }

        HWND hwnd = nullptr;
        if (!LaunchNewExplorerShellWindow(L"shell:MyComputerFolder", &hwnd))
        {
            ILFree(folderPidl);
            return false;
        }

        ComPtr<IShellBrowser> browser = AcquireShellBrowserForWindow(hwnd);
        if (!browser)
        {
            TbLog(L"NativeExplorerFolder: failed to acquire IShellBrowser");
            ILFree(folderPidl);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return false;
        }

        hr = browser->BrowseObject(folderPidl, SBSP_ABSOLUTE | SBSP_SAMEBROWSER);
        ILFree(folderPidl);
        TbLog(L"NativeExplorerFolder: BrowseObject hr=0x%08X", hr);
        if (FAILED(hr))
        {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return false;
        }

        const bool navigated = WaitForBrowserFolder(browser.Get(), folderPath, 5000);
        TbLog(L"NativeExplorerFolder: WaitForFolder=%d", navigated ? 1 : 0);
        if (!navigated)
        {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return false;
        }

        if (!fileToSelect.empty())
        {
            const int index = FindFolderViewItemIndex(browser.Get(), fileToSelect, L"", 4000);
            TbLog(L"NativeExplorerFolder: file index=%d", index);
            if (index >= 0)
            {
                ComPtr<IShellView> shellView;
                ComPtr<IFolderView> folderView;
                if (SUCCEEDED(browser->QueryActiveShellView(&shellView)) && shellView)
                {
                    shellView.As(&folderView);
                }
                if (folderView)
                {
                    hr = folderView->SelectItem(
                        index,
                        SVSI_SELECT | SVSI_ENSUREVISIBLE | SVSI_FOCUSED | SVSI_DESELECTOTHERS
                    );
                    TbLog(L"NativeExplorerFolder: SelectItem hr=0x%08X", hr);
                }
            }
        }

        ActivateExplorerWindow(hwnd);
        return true;
    }

    bool OpenNativeExplorerAppsFolder(const std::wstring& aumid)
    {
        if (aumid.empty())
        {
            return false;
        }

        TbLog(L"NativeExplorerApps: aumid=[%s]", aumid.c_str());

        HWND hwnd = nullptr;
        if (!LaunchNewExplorerShellWindow(L"shell:AppsFolder", &hwnd))
        {
            return false;
        }

        ComPtr<IShellBrowser> browser = AcquireShellBrowserForWindow(hwnd);
        if (!browser)
        {
            TbLog(L"NativeExplorerApps: failed to acquire IShellBrowser");
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return false;
        }

        const int index = FindFolderViewItemIndex(browser.Get(), L"", aumid, 6000);
        TbLog(L"NativeExplorerApps: app index=%d", index);
        if (index >= 0)
        {
            ComPtr<IShellView> shellView;
            ComPtr<IFolderView> folderView;
            if (SUCCEEDED(browser->QueryActiveShellView(&shellView)) && shellView)
            {
                shellView.As(&folderView);
            }
            if (folderView)
            {
                HRESULT hr = folderView->SelectItem(
                    index,
                    SVSI_SELECT | SVSI_ENSUREVISIBLE | SVSI_FOCUSED | SVSI_DESELECTOTHERS
                );
                TbLog(L"NativeExplorerApps: SelectItem hr=0x%08X", hr);
            }
        }

        ActivateExplorerWindow(hwnd);
        return true;
    }

    // -------------------------------------------------------------------------
    // Arke file manager integration (optional, controlled by the setting
    // TaskbarOpenFileLocationUseArke). Arke exposes a documented local API:
    //   arke.exe --api -   (JSON on stdin, UTF-8 reply on stdout, exit 0/1)
    //   {"v":1,"cmd":"open","path":"<folder>","select":["<file name>"]}
    // We only use that documented interface and fall back to native Explorer
    // when Arke is not installed or does not accept the request.
    // -------------------------------------------------------------------------

    bool FileExistsNoDir(const std::wstring& path)
    {
        if (path.empty())
        {
            return false;
        }
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    std::wstring ExpandEnvString(const std::wstring& value)
    {
        if (value.empty())
        {
            return value;
        }
        wchar_t buffer[1024];
        const DWORD len = ExpandEnvironmentStringsW(value.c_str(), buffer, ARRAYSIZE(buffer));
        if (len > 0 && len <= ARRAYSIZE(buffer))
        {
            return std::wstring(buffer, len - 1);
        }
        return value;
    }

    std::wstring ExtractExecutableFromCommand(const std::wstring& command)
    {
        size_t i = 0;
        while (i < command.size() && (command[i] == L' ' || command[i] == L'\t'))
        {
            ++i;
        }
        std::wstring path;
        if (i < command.size() && command[i] == L'"')
        {
            ++i;
            while (i < command.size() && command[i] != L'"')
            {
                path.push_back(command[i++]);
            }
        }
        else
        {
            while (i < command.size() && command[i] != L' ' && command[i] != L'\t')
            {
                path.push_back(command[i++]);
            }
        }
        return path;
    }

    bool ReadRegistryStringValue(
        HKEY root,
        const wchar_t* subKey,
        const wchar_t* valueName,
        std::wstring& out
    )
    {
        out.clear();
        DWORD type = 0;
        DWORD cb = 0;
        if (RegGetValueW(
                root,
                subKey,
                valueName,
                RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                &type,
                nullptr,
                &cb
            ) != ERROR_SUCCESS || cb < sizeof(wchar_t))
        {
            return false;
        }
        std::vector<wchar_t> buffer(cb / sizeof(wchar_t) + 1, L'\0');
        if (RegGetValueW(
                root,
                subKey,
                valueName,
                RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                &type,
                buffer.data(),
                &cb
            ) != ERROR_SUCCESS)
        {
            return false;
        }
        buffer.back() = L'\0';
        out.assign(buffer.data());
        return !out.empty();
    }

    std::wstring FindArkeExecutable()
    {
        // 1. Arke registers itself as the folder handler:
        //    HKCR\Folder\shell\open\command = "\"<install>\\arke.exe\" \"%1\""
        std::wstring command;
        if (ReadRegistryStringValue(
                HKEY_CLASSES_ROOT,
                L"Folder\\shell\\open\\command",
                nullptr,
                command
            ))
        {
            const std::wstring candidate =
                ExpandEnvString(ExtractExecutableFromCommand(command));
            if (PathEqualsNoCase(GetFileNamePart(candidate), L"arke.exe") &&
                FileExistsNoDir(candidate))
            {
                return candidate;
            }
        }

        // 2. App Paths registration.
        const HKEY roots[] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
        const wchar_t* const appPathKeys[] = {
            L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\arke.exe",
        };
        for (HKEY root : roots)
        {
            for (const wchar_t* subKey : appPathKeys)
            {
                std::wstring candidate;
                if (ReadRegistryStringValue(root, subKey, nullptr, candidate))
                {
                    candidate = ExpandEnvString(ExtractExecutableFromCommand(candidate));
                    if (PathEqualsNoCase(GetFileNamePart(candidate), L"arke.exe") &&
                        FileExistsNoDir(candidate))
                    {
                        return candidate;
                    }
                }
            }
        }

        // 3. A running arke.exe (handles portable/custom install locations).
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot != INVALID_HANDLE_VALUE)
        {
            PROCESSENTRY32W entry = {};
            entry.dwSize = sizeof(entry);
            for (BOOL ok = Process32FirstW(snapshot, &entry);
                 ok;
                 ok = Process32NextW(snapshot, &entry))
            {
                if (_wcsicmp(entry.szExeFile, L"arke.exe") != 0)
                {
                    continue;
                }
                HANDLE process = OpenProcess(
                    PROCESS_QUERY_LIMITED_INFORMATION,
                    FALSE,
                    entry.th32ProcessID
                );
                if (!process)
                {
                    continue;
                }
                wchar_t imagePath[MAX_PATH * 4];
                DWORD cch = ARRAYSIZE(imagePath);
                const BOOL got = QueryFullProcessImageNameW(process, 0, imagePath, &cch);
                CloseHandle(process);
                if (got && cch > 0)
                {
                    std::wstring candidate(imagePath, cch);
                    if (FileExistsNoDir(candidate))
                    {
                        CloseHandle(snapshot);
                        return candidate;
                    }
                }
            }
            CloseHandle(snapshot);
        }

        // 4. Common install locations as a last resort.
        std::vector<std::wstring> candidates;
        wchar_t env[MAX_PATH];
        DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", env, ARRAYSIZE(env));
        if (envLen > 0 && envLen < ARRAYSIZE(env))
        {
            candidates.push_back(std::wstring(env) + L"\\Programs\\Arke\\arke.exe");
        }
        envLen = GetEnvironmentVariableW(L"ProgramFiles", env, ARRAYSIZE(env));
        if (envLen > 0 && envLen < ARRAYSIZE(env))
        {
            candidates.push_back(std::wstring(env) + L"\\Arke\\arke.exe");
        }
        for (const auto& candidate : candidates)
        {
            if (FileExistsNoDir(candidate))
            {
                return candidate;
            }
        }
        return std::wstring();
    }

    std::string WideToUtf8(const std::wstring& value)
    {
        if (value.empty())
        {
            return std::string();
        }
        const int len = WideCharToMultiByte(
            CP_UTF8,
            0,
            value.c_str(),
            static_cast<int>(value.size()),
            nullptr,
            0,
            nullptr,
            nullptr
        );
        if (len <= 0)
        {
            return std::string();
        }
        std::string result(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(
            CP_UTF8,
            0,
            value.c_str(),
            static_cast<int>(value.size()),
            &result[0],
            len,
            nullptr,
            nullptr
        );
        return result;
    }

    std::string JsonEscape(const std::wstring& value)
    {
        const std::string utf8 = WideToUtf8(value);
        std::string out;
        out.reserve(utf8.size() + 16);
        for (unsigned char ch : utf8)
        {
            switch (ch)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20)
                {
                    char buf[8];
                    sprintf_s(buf, "\\u%04X", static_cast<unsigned int>(ch));
                    out += buf;
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
                break;
            }
        }
        return out;
    }

    bool LaunchArkeOpenRequest(
        const std::wstring& arkePath,
        const std::wstring& folderPath,
        const std::wstring& selectName
    )
    {
        std::string json = "{\"v\":1,\"cmd\":\"open\",\"path\":\"";
        json += JsonEscape(folderPath);
        json += "\"";
        if (!selectName.empty())
        {
            json += ",\"select\":[\"";
            json += JsonEscape(selectName);
            json += "\"]";
        }
        json += "}";

        TbLog(
            L"Arke: --api open arke=[%s] folder=[%s] select=[%s]",
            arkePath.c_str(),
            folderPath.c_str(),
            selectName.c_str()
        );

        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE hRead = nullptr;
        HANDLE hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0))
        {
            TbLog(L"Arke: CreatePipe failed error=%lu", GetLastError());
            return false;
        }
        SetHandleInformation(hWrite, HANDLE_FLAG_INHERIT, 0);

        HANDLE hNul = CreateFileW(
            L"NUL",
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );

        std::wstring cmdLine = L"\"" + arkePath + L"\" --api -";
        std::vector<wchar_t> cmdBuffer(cmdLine.begin(), cmdLine.end());
        cmdBuffer.push_back(L'\0');

        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hRead;
        si.hStdOutput = hNul;
        si.hStdError = hNul;

        PROCESS_INFORMATION pi = {};
        const BOOL created = CreateProcessW(
            arkePath.c_str(),
            cmdBuffer.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi
        );
        const DWORD createError = created ? 0 : GetLastError();

        CloseHandle(hRead);
        if (hNul != INVALID_HANDLE_VALUE)
        {
            CloseHandle(hNul);
        }

        if (!created)
        {
            CloseHandle(hWrite);
            TbLog(L"Arke: CreateProcessW failed error=%lu arke=[%s]", createError, arkePath.c_str());
            return false;
        }

        DWORD written = 0;
        const BOOL writeOk = WriteFile(
            hWrite,
            json.data(),
            static_cast<DWORD>(json.size()),
            &written,
            nullptr
        );
        const DWORD writeError = writeOk ? 0 : GetLastError();
        CloseHandle(hWrite);
        if (!writeOk || written != json.size())
        {
            TbLog(
                L"Arke: WriteFile stdin failed error=%lu written=%lu expected=%zu",
                writeError,
                written,
                json.size()
            );
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return false;
        }

        const DWORD wait = WaitForSingleObject(pi.hProcess, 8000);
        DWORD exitCode = 1;
        if (wait == WAIT_OBJECT_0)
        {
            GetExitCodeProcess(pi.hProcess, &exitCode);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        TbLog(L"Arke: --api result wait=%lu exit=%lu", wait, exitCode);
        return wait == WAIT_OBJECT_0 && exitCode == 0;
    }

    bool OpenWithArke(const std::wstring& folderPath, const std::wstring& fileToSelect)
    {
        if (folderPath.empty() ||
            GetFileAttributesW(folderPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            return false;
        }

        const std::wstring arkePath = FindArkeExecutable();
        if (arkePath.empty())
        {
            TbLog(L"Arke: executable not found");
            return false;
        }

        std::wstring selectName;
        if (!fileToSelect.empty() &&
            GetFileAttributesW(fileToSelect.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            selectName = GetFileNamePart(fileToSelect);
        }

        return LaunchArkeOpenRequest(arkePath, folderPath, selectName);
    }

    bool OpenResolvedLocation(const ResolvedLocation& location)
    {
        if (IsUseArkeEnabled())
        {
            std::wstring arkeFolder = location.folderToOpen;
            if (arkeFolder.empty() && !location.fileToSelect.empty())
            {
                arkeFolder = GetParentFolderPath(location.fileToSelect);
            }
            if (!arkeFolder.empty())
            {
                if (OpenWithArke(arkeFolder, location.fileToSelect))
                {
                    return true;
                }
                TbLog(L"Arke: open failed, falling back to native Explorer");
            }
            else
            {
                TbLog(L"Arke: no filesystem folder, falling back to native Explorer");
            }
        }

        std::wstring folder = location.folderToOpen;
        if (!location.fileToSelect.empty())
        {
            if (folder.empty())
            {
                folder = GetParentFolderPath(location.fileToSelect);
            }
            if (GetFileAttributesW(location.fileToSelect.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                if (OpenNativeExplorerFolder(folder, location.fileToSelect))
                {
                    return true;
                }
            }
        }

        if (!location.folderToOpen.empty() &&
            GetFileAttributesW(location.folderToOpen.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            if (OpenNativeExplorerFolder(location.folderToOpen, L""))
            {
                return true;
            }
        }

        if (!location.aumid.empty() && OpenNativeExplorerAppsFolder(location.aumid))
        {
            return true;
        }

        if (!location.folderToOpen.empty() && GetFileAttributesW(location.folderToOpen.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            // The location exists; try one more time without selection in case the
            // first attempt failed for a transient reason.
            return OpenNativeExplorerFolder(location.folderToOpen, L"");
        }

        return false;
    }

    std::wstring GetPidlParsingName(PIDLIST_ABSOLUTE pidl)
    {
        std::wstring result;
        if (!pidl)
        {
            return result;
        }
        PWSTR name = nullptr;
        if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name)
        {
            result = name;
            CoTaskMemFree(name);
        }
        return result;
    }

    // Returns true if a concrete file/folder/AUMID location was resolved.
    // outPidl (optional) receives an owned PIDL when the task group exposes one; the
    // caller must free it with ILFree. fallbackParsing receives the shell parsing name
    // of that PIDL so another process can still try to select it.
    bool ResolveTaskLocation(
        void* taskGroup,
        void* taskItem,
        ResolvedLocation& location,
        PIDLIST_ABSOLUTE* outPidl,
        std::wstring& fallbackParsing
    )
    {
        if (outPidl)
        {
            *outPidl = nullptr;
        }

        bool resolved = false;

        HWND hwnd = SafeGetTaskItemWindow(taskItem);
        if (hwnd && ResolveFromWindow(hwnd, location))
        {
            resolved = true;
        }

        if (!resolved && taskGroup)
        {
            void* lastActive = SafeGetLastActiveItem(taskGroup);
            if (lastActive)
            {
                HWND lastHwnd = SafeGetTaskItemWindow(lastActive);
                if (lastHwnd && ResolveFromWindow(lastHwnd, location))
                {
                    resolved = true;
                }
                SafeReleaseUnknown(lastActive);
            }
        }

        if (!resolved && taskGroup)
        {
            PIDLIST_ABSOLUTE pidl = SafeGetTaskGroupPidl(taskGroup);
            if (pidl)
            {
                fallbackParsing = GetPidlParsingName(pidl);
                resolved = ResolvePidl(pidl, location);
                if (outPidl)
                {
                    *outPidl = pidl;
                }
                else
                {
                    ILFree(pidl);
                }
            }
        }

        return resolved;
    }

    bool OpenParsingNameSelection(const std::wstring& parsingName)
    {
        if (parsingName.empty())
        {
            return false;
        }
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(parsingName.c_str(), nullptr, &pidl, 0, nullptr)) && pidl)
        {
            HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
            ILFree(pidl);
            if (SUCCEEDED(hr))
            {
                return true;
            }
        }
        return false;
    }


    void PublishTaskLocationForTask(void* taskGroup, void* taskItem)
    {
        ResolvedLocation location;
        PIDLIST_ABSOLUTE pidl = nullptr;
        std::wstring fallbackParsing;
        bool resolved = ResolveTaskLocation(
            taskGroup,
            taskItem,
            location,
            &pidl,
            fallbackParsing
        );
        if (pidl)
        {
            if (fallbackParsing.empty())
            {
                fallbackParsing = GetPidlParsingName(pidl);
            }
            ILFree(pidl);
        }

        BOOL written = WriteSharedDataFile(location, fallbackParsing) ? TRUE : FALSE;
        TbLog(
            L"Published task location (resolved=%d written=%d group=%p item=%p file=[%s] folder=[%s] aumid=[%s] parsing=[%s])",
            resolved ? 1 : 0,
            written ? 1 : 0,
            taskGroup,
            taskItem,
            location.fileToSelect.c_str(),
            location.folderToOpen.c_str(),
            location.aumid.c_str(),
            fallbackParsing.c_str()
        );
    }

    HRESULT __fastcall Hook_ShowJumpView(
        void* pThis,
        void* taskGroup,
        void* taskItem,
        char flags
    )
    {
        TbLog(
            L"ShowJumpView hook entry: this=%p group=%p item=%p flags=%d enabled=%d",
            pThis,
            taskGroup,
            taskItem,
            static_cast<int>(flags),
            IsFeatureEnabled() ? 1 : 0
        );
        if (IsFeatureEnabled())
        {
            PublishTaskLocationForTask(taskGroup, taskItem);
        }
        return g_origShowJumpView(pThis, taskGroup, taskItem, flags);
    }

    // ---------------------------------------------------------------------------------
    // Signature scanning / hook installation
    // ---------------------------------------------------------------------------------

    struct BytePattern
    {
        const int* bytes; // -1 = wildcard
        size_t length;
    };

    // CTaskListWnd::ShowJumpView (the Windows 11 JumpView flyout shown when right
    // clicking a taskbar button). Called before the native XAML jump list is built.
    const int kSigShowJumpView[] = {
        0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x8D, 0xAC, 0x24, -1, -1, -1, -1, 0x48, 0x81, 0xEC, 0x08, 0x0C, 0x00, 0x00,
        0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x85, -1, -1, -1, -1,
        0x44, 0x88, 0x4C, 0x24, 0x51
    };

    PBYTE FindBytePattern(PBYTE base, SIZE_T size, const BytePattern& pattern)
    {
        if (!base || size < pattern.length)
        {
            return nullptr;
        }
        SIZE_T limit = size - pattern.length;
        for (SIZE_T i = 0; i <= limit; ++i)
        {
            bool match = true;
            for (size_t j = 0; j < pattern.length; ++j)
            {
                if (pattern.bytes[j] >= 0 && base[i + j] != static_cast<BYTE>(pattern.bytes[j]))
                {
                    match = false;
                    break;
                }
            }
            if (match)
            {
                return base + i;
            }
        }
        return nullptr;
    }

    bool GetModuleTextSection(HMODULE module, PBYTE* base, SIZE_T* size)
    {
        if (!module)
        {
            return false;
        }
        PBYTE moduleBase = reinterpret_cast<PBYTE>(module);
        auto dos = reinterpret_cast<PIMAGE_DOS_HEADER>(moduleBase);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        {
            return false;
        }
        auto nt = reinterpret_cast<PIMAGE_NT_HEADERS64>(moduleBase + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
        {
            return false;
        }
        auto section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
        {
            if (strncmp(reinterpret_cast<const char*>(section->Name), ".text", 5) == 0)
            {
                *base = moduleBase + section->VirtualAddress;
                *size = section->Misc.VirtualSize;
                if (*size == 0)
                {
                    *size = section->SizeOfRawData;
                }
                return *size > 0;
            }
        }
        return false;
    }

    PBYTE FindTaskbarFunction(HMODULE taskbar, const int* signature, size_t count)
    {
        PBYTE text = nullptr;
        SIZE_T textSize = 0;
        if (!GetModuleTextSection(taskbar, &text, &textSize))
        {
            return nullptr;
        }
        BytePattern pattern = { signature, count };
        return FindBytePattern(text, textSize, pattern);
    }


    void InstallTaskbarHooks(void* funchook)
    {
        HMODULE taskbar = GetModuleHandleW(L"Taskbar.dll");
        if (!taskbar)
        {
            TbLog(L"Install: Taskbar.dll is not loaded, feature disabled");
            return;
        }

        PBYTE showJumpView = FindTaskbarFunction(
            taskbar,
            kSigShowJumpView,
            ARRAYSIZE(kSigShowJumpView)
        );

        TbLog(
            L"Install: Taskbar.dll=%p ShowJumpView=%p (+0x%llX)",
            taskbar,
            showJumpView,
            showJumpView ? static_cast<unsigned long long>(showJumpView - reinterpret_cast<PBYTE>(taskbar)) : 0ULL
        );

        if (!showJumpView)
        {
            TbLog(L"Install: ShowJumpView signature not found; jump list integration disabled");
            return;
        }

        g_origShowJumpView = reinterpret_cast<ShowJumpView_t>(showJumpView);
        int rv = funchook_prepare(
            reinterpret_cast<funchook_t*>(funchook),
            reinterpret_cast<void**>(&g_origShowJumpView),
            reinterpret_cast<void*>(Hook_ShowJumpView)
        );
        if (rv != 0)
        {
            TbLog(L"Install: funchook_prepare(ShowJumpView) failed: %d", rv);
            g_origShowJumpView = nullptr;
            return;
        }
        TbLog(L"Install: hook prepared successfully (thread=%lu)", GetCurrentThreadId());
    }

    bool OpenCurrentSharedLocation()
    {
        ResolvedLocation location;
        std::wstring fallbackParsing;
        bool hasFreshData = false;
        bool haveData = ReadSharedDataFile(location, fallbackParsing, &hasFreshData);
        TbLog(
            L"OpenShared: haveData=%d fresh=%d file=[%s] folder=[%s] aumid=[%s] parsing=[%s]",
            haveData ? 1 : 0,
            hasFreshData ? 1 : 0,
            location.fileToSelect.c_str(),
            location.folderToOpen.c_str(),
            location.aumid.c_str(),
            fallbackParsing.c_str()
        );

        if (IsShellExperienceHostProcess())
        {
            // ShellExperienceHost.exe runs in an AppContainer: it can read the shared
            // location file, but SHOpenFolderAndSelectItems / ShellExecuteW cannot
            // access Program Files or the interactive Explorer shell from there.
            // Queue a request that explorer.exe handles on our behalf.
            if (haveData)
            {
                bool queued = WriteOpenLocationRequest(location, fallbackParsing);
                TbLog(L"OpenShared: ShellExperienceHost queued=%d", queued ? 1 : 0);
                return queued;
            }

            bool queued = WriteOpenLocationRequest(ResolvedLocation(), fallbackParsing);
            TbLog(L"OpenShared: ShellExperienceHost no data, fallback request queued=%d", queued ? 1 : 0);
            return queued;
        }

        bool opened = false;
        if (haveData)
        {
            opened = OpenResolvedLocation(location);
            if (!opened && !fallbackParsing.empty())
            {
                opened = OpenParsingNameSelection(fallbackParsing);
            }
        }

        if (!opened)
        {
            TbLog(L"OpenShared: unable to open a resolved location");
            ShowOpenLocationError();
        }
        return opened;
    }

    void ProcessOpenRequestFile(const std::wstring& path)
    {
        HANDLE h = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE)
        {
            return;
        }

        TaskbarOpenFileLocationShared::Request request = {};
        DWORD read = 0;
        BOOL ok = ReadFile(h, &request, sizeof(request), &read, nullptr);
        CloseHandle(h);
        DeleteFileW(path.c_str());

        if (!ok || read != sizeof(request) ||
            request.magic != TaskbarOpenFileLocationShared::kRequestMagic ||
            request.version != TaskbarOpenFileLocationShared::kRequestVersion)
        {
            TbLog(L"ProcessOpenRequest: invalid request file=[%s] read=%lu", path.c_str(), read);
            return;
        }

        ResolvedLocation location;
        bool haveData = request.data.magic == TaskbarOpenFileLocationShared::kMagic &&
                        request.data.version == TaskbarOpenFileLocationShared::kVersion;
        if (haveData)
        {
            location.fileToSelect = ReadSharedString(
                request.data.fileToSelect,
                ARRAYSIZE(request.data.fileToSelect)
            );
            location.folderToOpen = ReadSharedString(
                request.data.folderToOpen,
                ARRAYSIZE(request.data.folderToOpen)
            );
            location.aumid = ReadSharedString(
                request.data.aumid,
                ARRAYSIZE(request.data.aumid)
            );
        }
        std::wstring fallbackParsing = ReadSharedString(
            request.data.fallbackParsing,
            ARRAYSIZE(request.data.fallbackParsing)
        );
        TbLog(
            L"ProcessOpenRequest: id=%lu haveData=%d file=[%s] folder=[%s] aumid=[%s] parsing=[%s]",
            request.requestId,
            haveData ? 1 : 0,
            location.fileToSelect.c_str(),
            location.folderToOpen.c_str(),
            location.aumid.c_str(),
            fallbackParsing.c_str()
        );

        bool opened = false;
        if (haveData)
        {
            opened = OpenResolvedLocation(location);
            if (!opened && !fallbackParsing.empty())
            {
                opened = OpenParsingNameSelection(fallbackParsing);
            }
        }

        if (!opened)
        {
            TbLog(L"ProcessOpenRequest: unable to open a resolved location");
            ShowOpenLocationError();
        }
        else
        {
            TbLog(L"ProcessOpenRequest: opened successfully");
        }
    }

    DWORD WINAPI OpenRequestWatcherThread(LPVOID)
    {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::wstring dir;
        if (!GetShellExperienceHostTempDir(dir))
        {
            TbLog(L"RequestWatcher: unable to build ShellExperienceHost temp dir");
            CoUninitialize();
            return 0;
        }
        TbLog(L"RequestWatcher: started dir=[%s]", dir.c_str());

        std::wstring stalePattern = dir + TaskbarOpenFileLocationShared::kRequestPrefix + L"*";
        WIN32_FIND_DATAW staleData;
        HANDLE staleFind = FindFirstFileW(stalePattern.c_str(), &staleData);
        if (staleFind != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (staleData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                {
                    continue;
                }
                std::wstring stalePath = dir + staleData.cFileName;
                DeleteFileW(stalePath.c_str());
                TbLog(L"RequestWatcher: removed stale request [%s]", stalePath.c_str());
            } while (FindNextFileW(staleFind, &staleData));
            FindClose(staleFind);
        }

        std::wstring pattern = dir + TaskbarOpenFileLocationShared::kRequestPrefix +
                               L"*" + TaskbarOpenFileLocationShared::kRequestSuffix;
        for (;;)
        {
            WIN32_FIND_DATAW findData;
            HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
            if (find != INVALID_HANDLE_VALUE)
            {
                do
                {
                    if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    {
                        continue;
                    }
                    std::wstring requestPath = dir + findData.cFileName;
                    ProcessOpenRequestFile(requestPath);
                } while (FindNextFileW(find, &findData));
                FindClose(find);
            }
            Sleep(120);
        }
        CoUninitialize();
        return 0;
    }

    void StartOpenRequestWatcher()
    {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
        if (len == 0 || StrStrIW(exePath, L"\\explorer.exe") == nullptr)
        {
            return;
        }

        static volatile LONG started = 0;
        if (InterlockedCompareExchange(&started, 1, 0) != 0)
        {
            return;
        }

        HANDLE thread = CreateThread(
            nullptr,
            0,
            OpenRequestWatcherThread,
            nullptr,
            0,
            nullptr
        );
        if (thread)
        {
            CloseHandle(thread);
        }
        else
        {
            TbLog(L"RequestWatcher: CreateThread failed error=%lu", GetLastError());
            InterlockedExchange(&started, 0);
        }
    }

    DWORD WINAPI WaitForTaskbarAndInstallThread(LPVOID param)
    {
        // Taskbar.dll is not necessarily loaded yet while ExplorerPatcher's main DLL is
        // being initialized in explorer.exe. Wait for it (and for the shell window),
        // then install the detours. Give the taskbar a moment to finish initializing so
        // our background thread does not patch code that is still being executed.
        HMODULE taskbar = nullptr;
        for (int i = 0; i < 600; ++i)
        {
            taskbar = GetModuleHandleW(L"Taskbar.dll");
            if (taskbar)
            {
                break;
            }
            Sleep(100);
        }
        if (!taskbar)
        {
            TbLog(L"WaitThread: Taskbar.dll did not load within 60 seconds");
            return 0;
        }
        Sleep(1500);
        InstallTaskbarHooks(param);
        return 0;
    }
}

extern "C" void TaskbarOpenFileLocation_OpenShared()
{
    OpenCurrentSharedLocation();
}

extern "C" void TaskbarOpenFileLocation_Init(void* funchook)
{
    TbLog(L"Init: start (thread=%lu)", GetCurrentThreadId());
    StartOpenRequestWatcher();

    if (GetModuleHandleW(L"Taskbar.dll"))
    {
        InstallTaskbarHooks(funchook);
        return;
    }

    TbLog(L"Init: Taskbar.dll not loaded yet, scheduling background install");
    HANDLE thread = CreateThread(
        nullptr,
        0,
        WaitForTaskbarAndInstallThread,
        funchook,
        0,
        nullptr
    );
    if (thread)
    {
        CloseHandle(thread);
    }
    else
    {
        TbLog(L"Init: CreateThread failed, error=%lu", GetLastError());
    }
}
