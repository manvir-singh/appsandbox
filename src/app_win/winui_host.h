#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

BOOL winui_start(void);
void winui_stop(void);
BOOL winui_translate(const MSG *msg);

BOOL manager_create(HWND parent);
void manager_close(void);
void manager_receive(const wchar_t *message);
void manager_command(const wchar_t *message);

BOOL viewer_session_bar(HWND parent, UINT toggle);
void viewer_session_changed(BOOL enhanced);
int viewer_session_height(HWND parent);
void viewer_session_close(void);

#ifdef __cplusplus
}
#endif
