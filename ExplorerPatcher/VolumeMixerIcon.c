#include <initguid.h>
#include "VolumeMixerIcon.h"
#include <shellapi.h>
#include <CommCtrl.h>
#include <objbase.h>
#include <Shlwapi.h>
#include <stdio.h>
#include <tchar.h>
#include "def.h"
#include "utility.h"
#include "Localization.h"
#include "../ep_gui/resources/EPSharedResources.h"

#define VOLUMEMIXERICON_ID 0xE901
#define VOLUMEMIXERICON_TOOLTIP L"Volume mixer"

#define VOLUMEMIXERICON_MSG_CALLBACK (WM_APP + 51)

#define VOLUMEMIXERICON_TIMER_ID 200
#define VOLUMEMIXERICON_TIMER_INTERVAL_MS 2000
#define VOLUMEMIXERICON_FOLLOW_TIMER_ID 201
#define VOLUMEMIXERICON_FOLLOW_INTERVAL_MS 15

#define VOLUMEMIXERICON_FOLLOW_SETTLE_TICKS 20

#define VOLUMEMIXERICON_TASKBAR_TIMEOUT_MS 500

#define VOLUMEMIXERICON_GRID 16

#define VOLUMEMIXERICON_VALUE_SHOW L"ShowVolumeMixerIcon"
#define VOLUMEMIXERICON_VALUE_NEXT_TO_SOUND L"VolumeMixerIconNextToSoundIcon"
#define VOLUMEMIXERICON_VALUE_OPEN_AT L"VolumeMixerOpenAt"
#define VOLUMEMIXERICON_VALUE_LAST_POSITION L"VolumeMixerLastPosition"

typedef enum VOLUMEMIXER_OPEN_AT
{
    VOLUMEMIXER_OPEN_AT_CORNER = 0,
    VOLUMEMIXER_OPEN_AT_ICON = 1,
    VOLUMEMIXER_OPEN_AT_LAST_POSITION = 2,
} VOLUMEMIXER_OPEN_AT;

enum
{
    IDM_SOUND_SETTINGS = 1,
    IDM_NEXT_TO_SOUND,
    IDM_EXIT,
    IDM_OPEN_AT_FIRST,
    IDM_OPEN_AT_LAST = IDM_OPEN_AT_FIRST + VOLUMEMIXER_OPEN_AT_LAST_POSITION,
};

DWORD bShowVolumeMixerIcon = FALSE;

static UINT s_uTaskbarCreated = 0;
static BOOL s_bAdded = FALSE;
static HICON s_hIcon = NULL;
static HANDLE s_hMixerProcess = NULL;

static HWND s_hFollowedMixer = NULL;
static int s_cSettleTicksLeft = 0;
static POINT s_ptMixer = { 0 };

#pragma region "Settings"
static DWORD GetSetting(LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue = 0, dwSize = sizeof(DWORD);
    LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, _T(REGPATH), pszName, RRF_RT_REG_DWORD, NULL, &dwValue, &dwSize);
    return status == ERROR_SUCCESS ? dwValue : dwDefault;
}

static void SetSetting(LPCWSTR pszName, DWORD dwValue)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, _T(REGPATH), pszName, REG_DWORD, &dwValue, sizeof(DWORD));
}

static BOOL GetLastPosition(POINT* ppt)
{
    DWORD dwPosition = 0, dwSize = sizeof(DWORD);
    if (RegGetValueW(HKEY_CURRENT_USER, _T(REGPATH), VOLUMEMIXERICON_VALUE_LAST_POSITION, RRF_RT_REG_DWORD, NULL, &dwPosition, &dwSize) != ERROR_SUCCESS)
    {
        return FALSE;
    }
    ppt->x = (short)LOWORD(dwPosition);
    ppt->y = (short)HIWORD(dwPosition);
    return TRUE;
}

static void SaveLastPosition()
{
    POINT pt;
    if (!GetLastPosition(&pt) || pt.x != s_ptMixer.x || pt.y != s_ptMixer.y)
    {
        SetSetting(VOLUMEMIXERICON_VALUE_LAST_POSITION, (DWORD)MAKELONG(s_ptMixer.x, s_ptMixer.y));
    }
}
#pragma endregion

#pragma region "Undocumented shell definitions"
DEFINE_GUID(GUID_SoundIcon,
    0x7820ae73, 0x23e3, 0x4229, 0x82, 0xc1, 0xe4, 0x1c, 0xb6, 0x7d, 0x5b, 0x9c
);

DEFINE_GUID(CLSID_TrayNotify,
    0x25dead04, 0x1eac, 0x4911, 0x9e, 0x3a, 0xad, 0x0a, 0x4a, 0xb5, 0x60, 0xfd
);
DEFINE_GUID(IID_ITrayNotify8,
    0xd133ce13, 0x3537, 0x48ba, 0x93, 0xa7, 0xaf, 0xcd, 0x5d, 0x20, 0x53, 0xb4
);

#define NOTIFYITEM_PREFERENCE_SHOW_ALWAYS 2

typedef struct NOTIFYITEM
{
    LPWSTR pszExeName;
    LPWSTR pszIconText;
    HICON hIcon;
    HWND hWnd;
    DWORD dwUserPref;
    UINT uID;
    GUID guidItem;
    void* reserved[16];
} NOTIFYITEM;

typedef struct ITrayNotify8 ITrayNotify8;
typedef struct ITrayNotify8Vtbl
{
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ITrayNotify8* This, REFIID riid, void** ppv);
    ULONG(STDMETHODCALLTYPE* AddRef)(ITrayNotify8* This);
    ULONG(STDMETHODCALLTYPE* Release)(ITrayNotify8* This);
    HRESULT(STDMETHODCALLTYPE* RegisterCallback)(ITrayNotify8* This, IUnknown* pCallback, ULONG* pCookie);
    HRESULT(STDMETHODCALLTYPE* UnregisterCallback)(ITrayNotify8* This, ULONG cookie);
    HRESULT(STDMETHODCALLTYPE* SetPreference)(ITrayNotify8* This, const NOTIFYITEM* pItem);
    HRESULT(STDMETHODCALLTYPE* EnableAutoTray)(ITrayNotify8* This, BOOL bEnabled);
} ITrayNotify8Vtbl;

struct ITrayNotify8
{
    const ITrayNotify8Vtbl* lpVtbl;
};

#pragma endregion

#pragma region "Icon"
static void ShowOutsideOverflow(HWND hWnd)
{
    HRESULT hrInit = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ITrayNotify8* pTrayNotify = NULL;
    HRESULT hr = CoCreateInstance(
        &CLSID_TrayNotify,
        NULL,
        CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
        &IID_ITrayNotify8,
        &pTrayNotify
    );
    if (SUCCEEDED(hr))
    {
        WCHAR wszExe[MAX_PATH], wszTip[] = VOLUMEMIXERICON_TOOLTIP;
        GetModuleFileNameW(NULL, wszExe, MAX_PATH);

        NOTIFYITEM item = { 0 };
        item.pszExeName = wszExe;
        item.pszIconText = wszTip;
        item.hIcon = s_hIcon;
        item.hWnd = hWnd;
        item.dwUserPref = NOTIFYITEM_PREFERENCE_SHOW_ALWAYS;
        item.uID = VOLUMEMIXERICON_ID;

        pTrayNotify->lpVtbl->SetPreference(pTrayNotify, &item);
        pTrayNotify->lpVtbl->Release(pTrayNotify);
    }
    if (SUCCEEDED(hrInit))
    {
        CoUninitialize();
    }
}

static void FillGridRect(DWORD* pBits, int cxIcon, int x, int y, int cx, int cy, DWORD dwColor)
{
    int left = MulDiv(x, cxIcon, VOLUMEMIXERICON_GRID);
    int top = MulDiv(y, cxIcon, VOLUMEMIXERICON_GRID);
    int right = min(left + max(1, MulDiv(cx, cxIcon, VOLUMEMIXERICON_GRID)), cxIcon);
    int bottom = min(top + max(1, MulDiv(cy, cxIcon, VOLUMEMIXERICON_GRID)), cxIcon);
    for (int row = top; row < bottom; ++row)
    {
        for (int column = left; column < right; ++column)
        {
            pBits[row * cxIcon + column] = dwColor;
        }
    }
}

static HICON CreateMixerIcon()
{
    DWORD dwLightTheme = 0, dwSize = sizeof(DWORD);
    RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        NULL,
        &dwLightTheme,
        &dwSize
    );
    DWORD dwColor = dwLightTheme ? 0xFF000000 : 0xFFFFFFFF;

    int cxIcon = GetSystemMetrics(SM_CXSMICON);
    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = cxIcon;
    bmi.bmiHeader.biHeight = -cxIcon;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;

    HICON hIcon = NULL;
    DWORD* pBits = NULL;
    ICONINFO ii = { 0 };
    ii.fIcon = TRUE;
    ii.hbmColor = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    ii.hbmMask = CreateBitmap(cxIcon, cxIcon, 1, 1, NULL);
    if (ii.hbmColor && ii.hbmMask)
    {
        static const int c_knobTops[] = { 9, 4, 7 };
        ZeroMemory(pBits, cxIcon * cxIcon * sizeof(DWORD));
        for (int i = 0; i < ARRAYSIZE(c_knobTops); ++i)
        {
            int left = 1 + 5 * i;
            FillGridRect(pBits, cxIcon, left + 1, 1, 1, 14, dwColor);
            FillGridRect(pBits, cxIcon, left, c_knobTops[i], 4, 3, dwColor);
        }
        hIcon = CreateIconIndirect(&ii);
    }
    if (ii.hbmColor)
    {
        DeleteObject(ii.hbmColor);
    }
    if (ii.hbmMask)
    {
        DeleteObject(ii.hbmMask);
    }
    return hIcon;
}

static void UpdateIcon(HWND hWnd)
{
    NOTIFYICONDATAW ni = { sizeof(ni) };
    ni.hWnd = hWnd;
    ni.uID = VOLUMEMIXERICON_ID;

    if (!bShowVolumeMixerIcon)
    {
        Shell_NotifyIconW(NIM_DELETE, &ni);
        s_bAdded = FALSE;
        KillTimer(hWnd, VOLUMEMIXERICON_TIMER_ID);
        return;
    }

    HICON hNewIcon = CreateMixerIcon();
    ni.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    ni.uCallbackMessage = VOLUMEMIXERICON_MSG_CALLBACK;
    ni.hIcon = hNewIcon;
    wcscpy_s(ni.szTip, ARRAYSIZE(ni.szTip), VOLUMEMIXERICON_TOOLTIP);
    s_bAdded = Shell_NotifyIconW(NIM_MODIFY, &ni) || Shell_NotifyIconW(NIM_ADD, &ni);

    if (s_hIcon)
    {
        DestroyIcon(s_hIcon);
    }
    s_hIcon = hNewIcon;
    SetTimer(hWnd, VOLUMEMIXERICON_TIMER_ID, VOLUMEMIXERICON_TIMER_INTERVAL_MS, NULL);
}
#pragma endregion

#pragma region "Position"
static HWND GetNotifyArea()
{
    return FindWindowExW(FindWindowW(L"Shell_TrayWnd", NULL), NULL, L"TrayNotifyWnd", NULL);
}

static void KeepNextToSoundIcon(HWND hWnd)
{
    if (!GetSetting(VOLUMEMIXERICON_VALUE_NEXT_TO_SOUND, TRUE))
    {
        return;
    }

    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000)
    {
        return;
    }

    RECT rcToolbar, rcMixer, rcSound;
    HWND hPager = FindWindowExW(GetNotifyArea(), NULL, L"SysPager", NULL);
    HWND hToolbar = FindWindowExW(hPager, NULL, TOOLBARCLASSNAMEW, NULL);
    if (!hToolbar || !GetWindowRect(hToolbar, &rcToolbar))
    {
        return;
    }

    NOTIFYICONIDENTIFIER idMixer = { sizeof(idMixer) };
    idMixer.hWnd = hWnd;
    idMixer.uID = VOLUMEMIXERICON_ID;
    NOTIFYICONIDENTIFIER idSound = { sizeof(idSound) };
    idSound.guidItem = GUID_SoundIcon;
    if (Shell_NotifyIconGetRect(&idMixer, &rcMixer) != S_OK || Shell_NotifyIconGetRect(&idSound, &rcSound) != S_OK)
    {
        return;
    }

    DWORD_PTR count = 0, result = 0;
    if (!SendMessageTimeoutW(hToolbar, TB_BUTTONCOUNT, 0, 0, SMTO_ABORTIFHUNG, VOLUMEMIXERICON_TASKBAR_TIMEOUT_MS, &count))
    {
        return;
    }

    int cButtons = (int)count;
    int cxButton = rcMixer.right - rcMixer.left;
    if (cxButton <= 0 || cButtons * cxButton != rcToolbar.right - rcToolbar.left || rcMixer.top != rcSound.top)
    {
        return;
    }

    int iMixer = (rcMixer.left - rcToolbar.left) / cxButton;
    int iSound = (rcSound.left - rcToolbar.left) / cxButton;
    if (iMixer < 0 || iMixer >= cButtons || iSound < 0 || iSound >= cButtons)
    {
        return;
    }

    int iTarget = iMixer < iSound ? iSound - 1 : iSound;
    if (iMixer != iTarget)
    {
        SendMessageTimeoutW(hToolbar, TB_MOVEBUTTON, iMixer, iTarget, SMTO_ABORTIFHUNG, VOLUMEMIXERICON_TASKBAR_TIMEOUT_MS, &result);
    }
}
#pragma endregion

#pragma region "Mixer window"
static BOOL IsSndVolProcess(DWORD dwProcessId)
{
    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dwProcessId);
    if (!hProcess)
    {
        return FALSE;
    }
    WCHAR wszPath[MAX_PATH];
    DWORD cchPath = ARRAYSIZE(wszPath);
    BOOL bResult = QueryFullProcessImageNameW(hProcess, 0, wszPath, &cchPath)
        && !_wcsicmp(PathFindFileNameW(wszPath), L"SndVol.exe");
    CloseHandle(hProcess);
    return bResult;
}

static BOOL CALLBACK FindMixerProc(HWND hWnd, LPARAM lParam)
{
    if (!IsWindowVisible(hWnd) || (GetWindowLongPtrW(hWnd, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
    {
        return TRUE;
    }
    DWORD dwProcessId = 0;
    GetWindowThreadProcessId(hWnd, &dwProcessId);
    if (!IsSndVolProcess(dwProcessId))
    {
        return TRUE;
    }
    *(HWND*)lParam = hWnd;
    return FALSE;
}

static HWND FindMixerWindow()
{
    HWND hMixer = NULL;
    EnumWindows(FindMixerProc, (LPARAM)&hMixer);
    return hMixer;
}

static void StopFollowingMixer(HWND hWnd)
{
    KillTimer(hWnd, VOLUMEMIXERICON_FOLLOW_TIMER_ID);
    if (s_hFollowedMixer && s_cSettleTicksLeft == 0)
    {
        SaveLastPosition();
    }
    s_hFollowedMixer = NULL;
}

static void FollowMixer(HWND hWnd)
{
    if (!s_hFollowedMixer)
    {
        s_hFollowedMixer = FindMixerWindow();
        if (!s_hFollowedMixer)
        {
            if (!s_hMixerProcess || WaitForSingleObject(s_hMixerProcess, 0) != WAIT_TIMEOUT)
            {
                StopFollowingMixer(hWnd);
            }
            return;
        }
        s_cSettleTicksLeft = VOLUMEMIXERICON_FOLLOW_SETTLE_TICKS;
    }

    RECT rc;
    if (!GetWindowRect(s_hFollowedMixer, &rc))
    {
        StopFollowingMixer(hWnd);
        return;
    }

    if (s_cSettleTicksLeft > 0)
    {
        POINT pt;
        if (GetLastPosition(&pt))
        {
            RECT rcSaved = { pt.x, pt.y, pt.x + rc.right - rc.left, pt.y + rc.bottom - rc.top };
            if (MonitorFromRect(&rcSaved, MONITOR_DEFAULTTONULL))
            {
                SetWindowPos(s_hFollowedMixer, NULL, pt.x, pt.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                GetWindowRect(s_hFollowedMixer, &rc);
            }
        }
        --s_cSettleTicksLeft;
    }

    if (!IsIconic(s_hFollowedMixer))
    {
        s_ptMixer.x = rc.left;
        s_ptMixer.y = rc.top;
    }
}

static POINT GetMixerAnchor(HWND hWnd, VOLUMEMIXER_OPEN_AT openAt)
{
    RECT rc = { 0 };
    if (openAt == VOLUMEMIXER_OPEN_AT_ICON)
    {
        NOTIFYICONIDENTIFIER id = { sizeof(id) };
        id.hWnd = hWnd;
        id.uID = VOLUMEMIXERICON_ID;
        if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &rc)))
        {
            POINT pt = { (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
            return pt;
        }
    }

    GetWindowRect(GetNotifyArea(), &rc);
    POINT pt = { rc.right - 1, (rc.top + rc.bottom) / 2 };
    return pt;
}

static void ToggleMixer(HWND hWnd)
{
    HWND hMixer = FindMixerWindow();
    if (hMixer)
    {
        PostMessageW(hMixer, WM_CLOSE, 0, 0);
        return;
    }

    if (s_hMixerProcess)
    {
        if (WaitForSingleObject(s_hMixerProcess, 0) == WAIT_TIMEOUT)
        {
            return;
        }
        CloseHandle(s_hMixerProcess);
        s_hMixerProcess = NULL;
    }

    VOLUMEMIXER_OPEN_AT openAt = GetSetting(VOLUMEMIXERICON_VALUE_OPEN_AT, VOLUMEMIXER_OPEN_AT_CORNER);
    POINT pt = GetMixerAnchor(hWnd, openAt);

    WCHAR wszPath[MAX_PATH], wszCommandLine[MAX_PATH + 32];
    GetSystemDirectoryW(wszPath, ARRAYSIZE(wszPath));
    wcscat_s(wszPath, ARRAYSIZE(wszPath), L"\\SndVol.exe");
    swprintf_s(wszCommandLine, ARRAYSIZE(wszCommandLine), L"\"%s\" -m %d", wszPath, (int)MAKELONG(pt.x, pt.y));

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    if (CreateProcessW(wszPath, wszCommandLine, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
    {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        s_hMixerProcess = pi.hProcess;
        if (openAt == VOLUMEMIXER_OPEN_AT_LAST_POSITION)
        {
            StopFollowingMixer(hWnd);
            SetTimer(hWnd, VOLUMEMIXERICON_FOLLOW_TIMER_ID, VOLUMEMIXERICON_FOLLOW_INTERVAL_MS, NULL);
        }
    }
}
#pragma endregion

#pragma region "Context menu"
static void AppendLocalizedItem(HMENU hMenu, HMODULE hEPGui, UINT uFlags, UINT_PTR uIDNewItem, UINT uStringId)
{
    WCHAR wszText[128];
    if (LoadStringW(hEPGui, uStringId, wszText, ARRAYSIZE(wszText)))
    {
        AppendMenuW(hMenu, MF_STRING | uFlags, uIDNewItem, wszText);
    }
}

static HMENU CreateContextMenu()
{
    EP_L10N_ApplyPreferredLanguageForCurrentThread();
    HMODULE hEPGui = LoadGuiModule();
    if (!hEPGui)
    {
        return NULL;
    }

    static const UINT c_openAtStrings[] = { IDS_MIXERICON_OPEN_CORNER, IDS_MIXERICON_OPEN_ICON, IDS_MIXERICON_OPEN_LAST };
    DWORD dwOpenAt = GetSetting(VOLUMEMIXERICON_VALUE_OPEN_AT, VOLUMEMIXER_OPEN_AT_CORNER);
    HMENU hOpenAtMenu = CreatePopupMenu();
    for (UINT i = 0; i < ARRAYSIZE(c_openAtStrings); ++i)
    {
        AppendLocalizedItem(hOpenAtMenu, hEPGui, i == dwOpenAt ? MF_CHECKED : 0, IDM_OPEN_AT_FIRST + i, c_openAtStrings[i]);
    }

    BOOL bNextToSound = GetSetting(VOLUMEMIXERICON_VALUE_NEXT_TO_SOUND, TRUE);
    HMENU hMenu = CreatePopupMenu();
    AppendLocalizedItem(hMenu, hEPGui, 0, IDM_SOUND_SETTINGS, IDS_MIXERICON_SOUND_SETTINGS);
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendLocalizedItem(hMenu, hEPGui, MF_POPUP, (UINT_PTR)hOpenAtMenu, IDS_MIXERICON_OPEN);
    AppendLocalizedItem(hMenu, hEPGui, bNextToSound ? MF_CHECKED : 0, IDM_NEXT_TO_SOUND, IDS_MIXERICON_NEXT_TO_SOUND);
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendLocalizedItem(hMenu, hEPGui, 0, IDM_EXIT, IDS_MIXERICON_EXIT);

    FreeLibrary(hEPGui);
    return hMenu;
}

static void RunMenuCommand(HWND hWnd, UINT uCommand)
{
    if (uCommand == IDM_SOUND_SETTINGS)
    {
        ShellExecuteW(NULL, NULL, L"ms-settings:sound", NULL, NULL, SW_SHOWNORMAL);
    }
    else if (uCommand == IDM_NEXT_TO_SOUND)
    {
        SetSetting(VOLUMEMIXERICON_VALUE_NEXT_TO_SOUND, !GetSetting(VOLUMEMIXERICON_VALUE_NEXT_TO_SOUND, TRUE));
        KeepNextToSoundIcon(hWnd);
    }
    else if (uCommand == IDM_EXIT)
    {
        SetSetting(VOLUMEMIXERICON_VALUE_SHOW, FALSE);
    }
    else if (uCommand >= IDM_OPEN_AT_FIRST && uCommand <= IDM_OPEN_AT_LAST)
    {
        SetSetting(VOLUMEMIXERICON_VALUE_OPEN_AT, uCommand - IDM_OPEN_AT_FIRST);
    }
}

static void ShowContextMenu(HWND hWnd)
{
    static BOOL s_bMenuOpen = FALSE;
    if (s_bMenuOpen)
    {
        return;
    }
    HMENU hMenu = CreateContextMenu();
    if (!hMenu)
    {
        return;
    }

    POINT pt;
    GetCursorPos(&pt);
    s_bMenuOpen = TRUE;
    SetForegroundWindow(hWnd);
    UINT uCommand = TrackPopupMenuEx(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hWnd, NULL);
    PostMessageW(hWnd, WM_NULL, 0, 0);
    s_bMenuOpen = FALSE;

    DestroyMenu(hMenu);
    RunMenuCommand(hWnd, uCommand);
}
#pragma endregion

BOOL VolumeMixerIcon_HandleMessage(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    if (uMsg == WM_CREATE)
    {
        s_uTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        PostMessageW(hWnd, EP_SERVICE_WINDOW_MSG_VOLUMEMIXERICON_UPDATE, FALSE, 0);
    }
    else if (uMsg == EP_SERVICE_WINDOW_MSG_VOLUMEMIXERICON_UPDATE)
    {
        UpdateIcon(hWnd);
        if (wParam && s_bAdded)
        {
            ShowOutsideOverflow(hWnd);
        }
        return TRUE;
    }
    else if (uMsg == VOLUMEMIXERICON_MSG_CALLBACK)
    {
        if (lParam == WM_LBUTTONUP)
        {
            ToggleMixer(hWnd);
        }
        else if (lParam == WM_RBUTTONUP)
        {
            ShowContextMenu(hWnd);
        }
        return TRUE;
    }
    else if (uMsg == WM_TIMER && wParam == VOLUMEMIXERICON_TIMER_ID)
    {
        if (s_bAdded)
        {
            KeepNextToSoundIcon(hWnd);
        }
        else
        {
            UpdateIcon(hWnd);
        }
        return TRUE;
    }
    else if (uMsg == WM_TIMER && wParam == VOLUMEMIXERICON_FOLLOW_TIMER_ID)
    {
        FollowMixer(hWnd);
        return TRUE;
    }
    else if (s_uTaskbarCreated && uMsg == s_uTaskbarCreated)
    {
        s_bAdded = FALSE;
        UpdateIcon(hWnd);
    }
    else if (uMsg == WM_SETTINGCHANGE && lParam && !lstrcmpiW((LPCWSTR)lParam, L"ImmersiveColorSet"))
    {
        if (s_bAdded)
        {
            UpdateIcon(hWnd);
        }
    }
    return FALSE;
}
