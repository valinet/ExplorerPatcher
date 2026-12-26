// TaskbarJumpViewUI.cpp
//
// Windows 11 renders the taskbar button right-click menu with the XAML JumpView
// (JumpViewUI.dll, hosted by ShellExperienceHost.exe). ExplorerPatcher already
// injects its DLL into ShellExperienceHost.exe for other XAML tweaks, so this
// file hooks the JumpView frame there and augments the native secondary
// (system item) menu with an "Open file location" entry.
//
// No absolute addresses are used: every function is located by a byte signature
// inside the target module's .text section.

#include <windows.h>
#include <shlwapi.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include <windows.ui.xaml.h>
#include <windows.ui.xaml.controls.h>
#include <windows.ui.xaml.media.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>
#include <roapi.h>

#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <string>

#include "hooking.h"
#include "resource.h"
#include "TaskbarOpenFileLocationShared.h"

using Microsoft::WRL::ComPtr;

extern "C" void TaskbarOpenFileLocation_OpenShared();

namespace
{
    namespace wfc = ABI::Windows::Foundation::Collections;
    namespace wux = ABI::Windows::UI::Xaml;
    namespace wuxc = ABI::Windows::UI::Xaml::Controls;
    namespace wuxi = ABI::Windows::UI::Xaml::Input;
    namespace wuxm = ABI::Windows::UI::Xaml::Media;

    const wchar_t* const kSettingsKey = L"Software\\ExplorerPatcher";
    const wchar_t* const kSettingsValue = L"TaskbarOpenFileLocation";
    const wchar_t kLogFileName[] = L"EP_TaskbarOpenFileLocation.log";

    void JvLog(const wchar_t* fmt, ...)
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
            L"[%04u-%02u-%02u %02u:%02u:%02u][SEH] %s\n",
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

    // ShellExperienceHost runs inside an AppContainer, where reading the user's
    // HKCU\Software\ExplorerPatcher key can fail. explorer.exe publishes the
    // effective setting in the shared data file right before ShowJumpView, so
    // prefer that value and fall back to the registry only if it is unavailable.
    bool IsFeatureEnabledForMenu()
    {
        wchar_t tempPath[MAX_PATH];
        DWORD len = GetTempPathW(ARRAYSIZE(tempPath), tempPath);
        if (len == 0 ||
            len + ARRAYSIZE(TaskbarOpenFileLocationShared::kDataFileName) >= ARRAYSIZE(tempPath))
        {
            return IsFeatureEnabled();
        }

        std::wstring path(tempPath);
        path += TaskbarOpenFileLocationShared::kDataFileName;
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
            return IsFeatureEnabled();
        }

        TaskbarOpenFileLocationShared::Data data = {};
        DWORD read = 0;
        BOOL ok = ReadFile(h, &data, sizeof(data), &read, nullptr);
        CloseHandle(h);
        if (!ok || read != sizeof(data) ||
            data.magic != TaskbarOpenFileLocationShared::kMagic ||
            data.version != TaskbarOpenFileLocationShared::kVersion)
        {
            return IsFeatureEnabled();
        }
        return data.enabled != 0;
    }

    bool IsOldTaskbarEnabled()
    {
        DWORD value = 0;
        DWORD cb = sizeof(value);
        LSTATUS status = RegGetValueW(
            HKEY_CURRENT_USER,
            kSettingsKey,
            L"OldTaskbar",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb
        );
        return status == ERROR_SUCCESS && value != 0;
    }

    struct BytePattern
    {
        const int* bytes; // -1 = wildcard
        size_t length;
    };

    // JumpViewUI::CreateContextMenu (the overload called only by
    // TaskbarJumpListFrame::RequestSystemItemContextMenu for the system-item
    // submenu: Open / Run as administrator / Unpin from taskbar / Properties).
    // MenuFlyout^ __fastcall CreateContextMenu(void* self, IVectorView<TileVerb*>* verbs, void* unused)
    const int kSigCreateContextMenuSystem[] = {
        0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x20, 0x4C, 0x89, 0x44, 0x24, 0x18,
        0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xF2, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0x41, 0x38,
        0x48, 0x8B, 0x58, 0x08, 0x48, 0x85, 0xDB, 0x74, 0x0F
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

    std::wstring HStringToWString(HSTRING h)
    {
        if (!h)
        {
            return std::wstring();
        }
        UINT32 len = 0;
        PCWSTR ptr = WindowsGetStringRawBuffer(h, &len);
        return (ptr && len > 0) ? std::wstring(ptr, ptr + len) : std::wstring();
    }

    const wchar_t kMenuItemName[] = L"EP_OpenFileLocation";

    std::wstring GetOpenLocationMenuText()
    {
        WCHAR text[128] = { 0 };
        HMODULE module = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&TaskbarOpenFileLocation_OpenShared),
                &module
            ) && module)
        {
            LoadStringW(module, IDS_TASKBAR_OPEN_FILE_LOCATION, text, ARRAYSIZE(text));
        }
        if (text[0] == L'\0')
        {
            wcscpy_s(text, L"Open file location");
        }
        return std::wstring(text);
    }

    class OpenLocationRoutedHandler
        : public Microsoft::WRL::RuntimeClass<
              Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
              wux::IRoutedEventHandler>
    {
    public:
        HRESULT STDMETHODCALLTYPE Invoke(
            IInspectable* sender,
            wux::IRoutedEventArgs* args
        ) override
        {
            UNREFERENCED_PARAMETER(sender);
            UNREFERENCED_PARAMETER(args);
            POINT pt = {};
            GetCursorPos(&pt);
            JvLog(
                L"Secondary menu open file location clicked at (%ld,%ld) tick=%lu",
                pt.x,
                pt.y,
                GetTickCount()
            );
            TaskbarOpenFileLocation_OpenShared();
            return S_OK;
        }
    };

    // -------------------------------------------------------------------------
    // Secondary (system item) context menu augmentation
    //
    // Windows 11 builds the taskbar button's main JumpView menu from a
    // TaskbarJumpListFrame XAML tree. Clicking the app title opens a second
    // MenuFlyout, created by JumpViewUI::CreateContextMenu with shell TileVerb
    // items (Open / Run as administrator / Unpin from taskbar / Properties).
    // We hook that MenuFlyout creation and insert our MenuFlyoutItem directly
    // above the Properties item.
    // -------------------------------------------------------------------------

    std::wstring NormalizeMenuText(const std::wstring& text)
    {
        std::wstring result;
        result.reserve(text.size());
        for (wchar_t ch : text)
        {
            if (ch == L'&')
            {
                continue;
            }
            result.push_back(ch);
        }
        size_t begin = 0;
        while (begin < result.size() && iswspace(result[begin]))
        {
            ++begin;
        }
        size_t end = result.size();
        while (end > begin && iswspace(result[end - 1]))
        {
            --end;
        }
        result = result.substr(begin, end - begin);
        if (!result.empty())
        {
            CharLowerBuffW(&result[0], static_cast<DWORD>(result.size()));
        }
        return result;
    }

    bool IsPropertiesMenuText(const std::wstring& text)
    {
        static const wchar_t* const kPropertyWords[] = {
            L"\u5C5E\u6027",                  // zh-CN
            L"\u5C6C\u6027",                  // zh-TW
            L"properties",
            L"propri\u00E9t\u00E9s",         // fr-FR
            L"eigenschaften",                // de-DE
            L"propiedades",                  // es-ES
            L"propriet\u00E0",               // it-IT
            L"\u0441\u0432\u043E\u0439\u0441\u0442\u0432\u0430", // ru-RU
            L"\u30D7\u30ED\u30D1\u30C6\u30A3", // ja-JP
            L"\uC18D\uC131",                  // ko-KR
            L"\u00F6zellikler",              // tr-TR
            L"eienskappe",                   // af-ZA
            L"eigenskapar",                  // nn-NO
            L"egenskaber",                   // da-DK
            L"ominaisuudet",                 // fi-FI
            L"eiginleikar",                  // is-IS
            L"w\u0142a\u015Bciwo\u015Bci",   // pl-PL
            L"vlastnosti",                   // cs-CZ / sk-SK
            L"tulajdons\u00E1gok",           // hu-HU
            L"\u03B9\u03B4\u03B9\u03CC\u03C4\u03B7\u03C4\u03B5\u03C2", // el-GR
            L"\u05EA\u05DB\u05D5\u05E0\u05D5\u05EA", // he-IL
            L"\u062E\u0635\u0627\u0626\u0635", // ar-SA
            L"thu\u1ED9c t\u00EDnh",         // vi-VN
            L"propriet\u0103\u021Bi",        // ro-RO
        };
        std::wstring normalized = NormalizeMenuText(text);
        for (const wchar_t* word : kPropertyWords)
        {
            std::wstring needle(word);
            if (!needle.empty())
            {
                CharLowerBuffW(&needle[0], static_cast<DWORD>(needle.size()));
            }
            if (!needle.empty() && normalized.find(needle) != std::wstring::npos)
            {
                return true;
            }
        }
        return false;
    }

    bool CreateFlyoutOpenLocationItem(
        wuxc::IMenuFlyoutItemBase** outBase,
        wuxc::IMenuFlyoutItem** outItem
    )
    {
        if (!outBase || !outItem)
        {
            return false;
        }
        *outBase = nullptr;
        *outItem = nullptr;

        ComPtr<IInspectable> itemInsp;
        HRESULT hr = RoActivateInstance(
            Microsoft::WRL::Wrappers::HStringReference(
                RuntimeClass_Windows_UI_Xaml_Controls_MenuFlyoutItem
            ).Get(),
            &itemInsp
        );
        if (FAILED(hr) || !itemInsp)
        {
            JvLog(L"SecondaryMenu: RoActivateInstance(MenuFlyoutItem) failed hr=0x%08lX", hr);
            return false;
        }

        ComPtr<wuxc::IMenuFlyoutItem> item;
        if (FAILED(itemInsp.As(&item)) || !item)
        {
            JvLog(L"SecondaryMenu: MenuFlyoutItem interface unavailable");
            return false;
        }

        ComPtr<wux::IFrameworkElement> itemFe;
        if (SUCCEEDED(itemInsp.As(&itemFe)) && itemFe)
        {
            itemFe->put_Name(
                Microsoft::WRL::Wrappers::HStringReference(kMenuItemName).Get()
            );
        }

        std::wstring label = GetOpenLocationMenuText();
        hr = item->put_Text(
            Microsoft::WRL::Wrappers::HStringReference(label.c_str()).Get()
        );
        if (FAILED(hr))
        {
            JvLog(L"SecondaryMenu: put_Text failed hr=0x%08lX", hr);
            return false;
        }

        // Folder-open glyph (Segoe Fluent Icons / Segoe MDL2 Assets share the
        // same code point for this symbol).
        ComPtr<IInspectable> iconInsp;
        hr = RoActivateInstance(
            Microsoft::WRL::Wrappers::HStringReference(
                RuntimeClass_Windows_UI_Xaml_Controls_FontIcon
            ).Get(),
            &iconInsp
        );
        if (SUCCEEDED(hr) && iconInsp)
        {
            ComPtr<wuxc::IFontIcon> fontIcon;
            if (SUCCEEDED(iconInsp.As(&fontIcon)) && fontIcon)
            {
                fontIcon->put_Glyph(
                    Microsoft::WRL::Wrappers::HStringReference(L"\uE838").Get()
                );
                fontIcon->put_FontSize(16.0);

                ComPtr<wuxm::IFontFamilyFactory> familyFactory;
                hr = RoGetActivationFactory(
                    Microsoft::WRL::Wrappers::HStringReference(
                        RuntimeClass_Windows_UI_Xaml_Media_FontFamily
                    ).Get(),
                    IID_PPV_ARGS(&familyFactory)
                );
                const wchar_t* fontNames[] = { L"Segoe Fluent Icons", L"Segoe MDL2 Assets" };
                for (const wchar_t* fontName : fontNames)
                {
                    if (FAILED(hr) || !familyFactory)
                    {
                        break;
                    }
                    ComPtr<wuxm::IFontFamily> family;
                    hr = familyFactory->CreateInstanceWithName(
                        Microsoft::WRL::Wrappers::HStringReference(fontName).Get(),
                        nullptr,
                        nullptr,
                        &family
                    );
                    if (SUCCEEDED(hr) && family)
                    {
                        fontIcon->put_FontFamily(family.Get());
                        break;
                    }
                }

                ComPtr<wuxc::IIconElement> iconElement;
                ComPtr<wuxc::IMenuFlyoutItem2> item2;
                if (SUCCEEDED(iconInsp.As(&iconElement)) && iconElement &&
                    SUCCEEDED(itemInsp.As(&item2)) && item2)
                {
                    hr = item2->put_Icon(iconElement.Get());
                    JvLog(L"SecondaryMenu: put_Icon hr=0x%08lX", hr);
                }
            }
        }

        auto handler = Microsoft::WRL::Make<OpenLocationRoutedHandler>();
        if (!handler)
        {
            JvLog(L"SecondaryMenu: failed to create click handler");
            return false;
        }
        EventRegistrationToken token = {};
        hr = item->add_Click(handler.Get(), &token);
        JvLog(L"SecondaryMenu: add_Click hr=0x%08lX", hr);
        if (FAILED(hr))
        {
            return false;
        }

        ComPtr<wuxc::IMenuFlyoutItemBase> itemBase;
        if (FAILED(itemInsp.As(&itemBase)) || !itemBase)
        {
            JvLog(L"SecondaryMenu: IMenuFlyoutItemBase interface unavailable");
            return false;
        }

        itemBase.CopyTo(outBase);
        item.CopyTo(outItem);
        return true;
    }

    void EnsureSystemContextMenuAugmented(void* menuFlyoutPtr)
    {
        if (!menuFlyoutPtr)
        {
            return;
        }
        if (!IsFeatureEnabledForMenu())
        {
            JvLog(L"SecondaryMenu: feature disabled, skipping");
            return;
        }

        auto unknown = reinterpret_cast<IInspectable*>(menuFlyoutPtr);
        ComPtr<wuxc::IMenuFlyout> flyout;
        HRESULT hr = unknown->QueryInterface(IID_PPV_ARGS(&flyout));
        if (FAILED(hr) || !flyout)
        {
            JvLog(L"SecondaryMenu: QI(IMenuFlyout) failed hr=0x%08lX", hr);
            return;
        }

        ComPtr<wfc::IVector<wuxc::MenuFlyoutItemBase*>> items;
        hr = flyout->get_Items(&items);
        if (FAILED(hr) || !items)
        {
            JvLog(L"SecondaryMenu: get_Items failed hr=0x%08lX", hr);
            return;
        }

        UINT32 count = 0;
        items->get_Size(&count);
        UINT32 propertyIndex = 0xFFFFFFFFu;
        UINT32 lastItemIndex = 0xFFFFFFFFu;
        std::wstring label = NormalizeMenuText(GetOpenLocationMenuText());
        bool alreadyPresent = false;

        for (UINT32 i = 0; i < count; ++i)
        {
            ComPtr<wuxc::IMenuFlyoutItemBase> baseItem;
            if (FAILED(items->GetAt(i, &baseItem)) || !baseItem)
            {
                continue;
            }
            ComPtr<wuxc::IMenuFlyoutItem> item;
            if (FAILED(baseItem.As(&item)) || !item)
            {
                continue;
            }
            lastItemIndex = i;

            HSTRING text = nullptr;
            std::wstring textStr;
            if (SUCCEEDED(item->get_Text(&text)) && text)
            {
                textStr = HStringToWString(text);
                WindowsDeleteString(text);
            }
            JvLog(L"SecondaryMenu: item[%u] text=[%s]", i, textStr.c_str());

            if (NormalizeMenuText(textStr) == label)
            {
                alreadyPresent = true;
            }
            if (propertyIndex == 0xFFFFFFFFu && IsPropertiesMenuText(textStr))
            {
                propertyIndex = i;
            }
        }

        if (alreadyPresent)
        {
            return;
        }

        UINT32 insertIndex = propertyIndex;
        if (insertIndex == 0xFFFFFFFFu)
        {
            // The system item flyout always ends with Properties. If the UI
            // language is unknown, fall back to inserting before the last item.
            if (lastItemIndex != 0xFFFFFFFFu && lastItemIndex > 0)
            {
                insertIndex = lastItemIndex;
                JvLog(L"SecondaryMenu: Properties item not matched, inserting before last item %u", insertIndex);
            }
            else
            {
                JvLog(L"SecondaryMenu: no usable insertion point (count=%u)", count);
                return;
            }
        }

        ComPtr<wuxc::IMenuFlyoutItemBase> newBase;
        ComPtr<wuxc::IMenuFlyoutItem> newItem;
        if (!CreateFlyoutOpenLocationItem(&newBase, &newItem))
        {
            return;
        }

        hr = items->InsertAt(insertIndex, newBase.Get());
        UINT32 after = 0;
        items->get_Size(&after);
        JvLog(
            L"SecondaryMenu: inserted open location at %u (properties=%d) hr=0x%08lX count=%u->%u",
            insertIndex,
            propertyIndex != 0xFFFFFFFFu ? 1 : 0,
            hr,
            count,
            after
        );
    }

    void EnsureSystemContextMenuAugmentedSafe(void* menuFlyoutPtr)
    {
        __try
        {
            EnsureSystemContextMenuAugmented(menuFlyoutPtr);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            JvLog(L"SecondaryMenu: exception 0x%08lX", GetExceptionCode());
        }
    }

    typedef void* (__fastcall *CreateContextMenu_t)(void* pThis, void* verbs, void* p3);
    CreateContextMenu_t g_origCreateContextMenu = nullptr;

    void* __fastcall Hook_CreateContextMenu(void* pThis, void* verbs, void* p3)
    {
        void* result = g_origCreateContextMenu(pThis, verbs, p3);
        if (result)
        {
            EnsureSystemContextMenuAugmentedSafe(result);
        }
        return result;
    }

    void InstallJumpViewHooks()
    {
        HMODULE jv = GetModuleHandleW(L"JumpViewUI.dll");
        if (!jv)
        {
            JvLog(L"Install: JumpViewUI.dll is not loaded");
            return;
        }

        PBYTE text = nullptr;
        SIZE_T textSize = 0;
        if (!GetModuleTextSection(jv, &text, &textSize))
        {
            JvLog(L"Install: unable to find .text in JumpViewUI.dll");
            return;
        }

        BytePattern pattern = { kSigCreateContextMenuSystem, ARRAYSIZE(kSigCreateContextMenuSystem) };
        PBYTE createContextMenu = FindBytePattern(text, textSize, pattern);
        JvLog(
            L"Install: JumpViewUI.dll=%p CreateContextMenu(system item)=%p (+0x%llX)",
            jv,
            createContextMenu,
            createContextMenu ? static_cast<unsigned long long>(createContextMenu - reinterpret_cast<PBYTE>(jv)) : 0ULL
        );
        if (!createContextMenu)
        {
            JvLog(L"Install: CreateContextMenu signature not found; secondary menu item disabled");
            return;
        }

        g_origCreateContextMenu = reinterpret_cast<CreateContextMenu_t>(createContextMenu);
        int rv = funchook_prepare(
            nullptr,
            reinterpret_cast<void**>(&g_origCreateContextMenu),
            reinterpret_cast<void*>(Hook_CreateContextMenu)
        );
        JvLog(L"Install: CreateContextMenu hook result=%d", rv);
    }

    DWORD WINAPI WaitForJumpViewThread(LPVOID)
    {
        for (int i = 0; i < 3000; ++i)
        {
            if (GetModuleHandleW(L"JumpViewUI.dll"))
            {
                InstallJumpViewHooks();
                return 0;
            }
            Sleep(100);
        }
        JvLog(L"WaitThread: JumpViewUI.dll did not load within 300 seconds");
        return 0;
    }
}

extern "C" void TaskbarJumpViewUI_Init()
{
    WCHAR exePath[MAX_PATH] = { 0 };
    DWORD len = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    if (len == 0 || StrStrIW(exePath, L"\\ShellExperienceHost.exe") == nullptr)
    {
        return;
    }

    JvLog(L"Init: enter (thread=%lu)", GetCurrentThreadId());
    if (IsOldTaskbarEnabled())
    {
        JvLog(L"Init: old Windows 10 taskbar is enabled, skipping JumpView integration");
        return;
    }

    HANDLE thread = CreateThread(nullptr, 0, WaitForJumpViewThread, nullptr, 0, nullptr);
    if (thread)
    {
        CloseHandle(thread);
    }
    else
    {
        JvLog(L"Init: CreateThread failed, error=%lu", GetLastError());
    }
}