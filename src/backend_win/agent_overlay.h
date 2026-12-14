#pragma once
#include <windows.h>

#define IDM_AUDIO_MUTE     0x1000
#define IDM_XMIT_HOTKEYS   0x1010
#define IDM_SHOW_LOG       0x1020
#define IDM_MATCH_WINDOW   0x1030
#define IDM_SHARE_CLIPBOARD 0x1040
#define IDM_AUTO_DISPLAYS  0x1050
#define IDM_SEND_SAS       0x1060
#define IDM_FULLSCREEN     0x1070
#define IDM_LOSSLESS_COMPRESSION 0x1080
#define IDM_GAMEPADS       0x1090
#define IDM_FILE_TRANSFER  0x10A0

#ifdef __cplusplus
extern "C" {
#endif
typedef struct AgentOverlay AgentOverlay;
AgentOverlay *agent_overlay_create(HWND viewer, UINT controlMessage);
void agent_overlay_destroy(AgentOverlay *overlay);
void agent_overlay_set_fullscreen(AgentOverlay *overlay, BOOL enabled);
void agent_overlay_context(AgentOverlay *, UINT work, const wchar_t *identity,
                           const wchar_t *vendor, const wchar_t *model, const wchar_t *purpose);
void agent_overlay_update(AgentOverlay *, int state, int x, int y, UINT w, UINT h, BOOL waiting, BOOL finished);
BOOL agent_overlay_hit_test(AgentOverlay *, POINT point);
void agent_overlay_resize(AgentOverlay *overlay);
void agent_overlay_cancel_input(AgentOverlay *overlay);
void viewer_log_line(const wchar_t *message);
void viewer_show_log(HWND window);
void viewer_files_close(void);
BOOL viewer_show_files(HWND viewer, const wchar_t *name, const wchar_t *os);
#ifdef __cplusplus
}
#endif
