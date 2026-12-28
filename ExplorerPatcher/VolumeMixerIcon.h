#ifndef _H_VOLUMEMIXERICON_H_
#define _H_VOLUMEMIXERICON_H_
#include <Windows.h>

extern DWORD bShowVolumeMixerIcon;

#define EP_SERVICE_WINDOW_MSG_VOLUMEMIXERICON_UPDATE (WM_APP + 50)

BOOL VolumeMixerIcon_HandleMessage(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam);
#endif
