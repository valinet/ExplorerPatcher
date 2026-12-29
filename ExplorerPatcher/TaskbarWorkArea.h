#pragma once

#include <windows.h>
#include <shellapi.h>

// Only accept a full-height taskbar docked flush with one edge.
static BOOL GetVerticalTaskbarWorkArea(const RECT* monitor, const RECT* bar, RECT* work)
{
    if (IsRectEmpty(monitor) || IsRectEmpty(bar) ||
        bar->top != monitor->top || bar->bottom != monitor->bottom ||
        bar->left < monitor->left || bar->right > monitor->right)
        return FALSE;

    *work = *monitor;
    if (bar->left == monitor->left)
        work->left = bar->right;
    else if (bar->right == monitor->right)
        work->right = bar->left;
    else
        return FALSE;

    return !IsRectEmpty(work);
}

// After a display change Explorer can reserve the secondary bar's width
// on the primary bar's edge. Leave other layouts and reservations alone.
static BOOL GetSecondaryWorkAreaCorrection(
    const MONITORINFO* primary, const RECT* primaryBar,
    const MONITORINFO* secondary, const RECT* secondaryBar, RECT* corrected)
{
    RECT expectedPrimary;
    if (!(primary->dwFlags & MONITORINFOF_PRIMARY) || (secondary->dwFlags & MONITORINFOF_PRIMARY) ||
        !GetVerticalTaskbarWorkArea(&primary->rcMonitor, primaryBar, &expectedPrimary) ||
        !EqualRect(&expectedPrimary, &primary->rcWork) ||
        !GetVerticalTaskbarWorkArea(&secondary->rcMonitor, secondaryBar, corrected))
        return FALSE;

    BOOL primaryLeft = primaryBar->left == primary->rcMonitor.left;
    BOOL secondaryLeft = secondaryBar->left == secondary->rcMonitor.left;
    if (primaryLeft == secondaryLeft)
        return FALSE;

    RECT predicted = secondary->rcMonitor;
    LONG width = secondaryBar->right - secondaryBar->left;
    if (primaryLeft)
        predicted.left += width;
    else
        predicted.right -= width;

    return EqualRect(&predicted, &secondary->rcWork);
}

static BOOL ReadTaskbarGeometry(HWND tray, DWORD shellPid, MONITORINFO* info, RECT* bar)
{
    DWORD pid;
    info->cbSize = sizeof(*info);
    return tray && IsWindowVisible(tray) && GetWindowThreadProcessId(tray, &pid) && pid == shellPid &&
        GetWindowRect(tray, bar) && GetMonitorInfoW(MonitorFromWindow(tray, MONITOR_DEFAULTTONULL), info);
}

static void RepairSecondaryTaskbarWorkAreas(DWORD shellPid)
{
    APPBARDATA abd = { 0 };
    abd.cbSize = sizeof(abd);
    if (SHAppBarMessage(ABM_GETSTATE, &abd) & ABS_AUTOHIDE)
        return;

    MONITORINFO primary;
    RECT primaryBar;
    if (!ReadTaskbarGeometry(FindWindowW(L"Shell_TrayWnd", NULL), shellPid, &primary, &primaryBar))
        return;

    HWND tray = NULL;
    while ((tray = FindWindowExW(NULL, tray, L"Shell_SecondaryTrayWnd", NULL)) != NULL)
    {
        MONITORINFO secondary;
        RECT secondaryBar, corrected;
        if (ReadTaskbarGeometry(tray, shellPid, &secondary, &secondaryBar) &&
            GetSecondaryWorkAreaCorrection(&primary, &primaryBar, &secondary, &secondaryBar, &corrected))
        {
            // The rectangle identifies the monitor. Do not persist the change.
            SystemParametersInfoW(SPI_SETWORKAREA, 0, &corrected, SPIF_SENDCHANGE);
        }
    }
}
