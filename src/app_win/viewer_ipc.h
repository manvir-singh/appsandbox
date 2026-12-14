#pragma once
#include "headless_vm.h"
#include <stdio.h>

/* Private wire protocol between matching Windows host and viewer binaries.
   No VM handles, backend pointers or guest credentials cross this boundary. */
#define VIEWER_PROTOCOL 1
#define VIEWER_CLOSED (WM_APP + 5)
#define VIEWER_FOCUS (WM_APP + 40)
#define VIEWER_FULLSCREEN (WM_APP + 41)
enum { VIEWER_VISIBLE=1, VIEWER_IN_FULLSCREEN=2 };

typedef enum {
    VIEW_INFO, VIEW_WINDOW, VIEW_INPUT_ATTACH, VIEW_INPUT_STATUS, VIEW_INPUT_SEND,
    VIEW_INPUT_CONTROL, VIEW_INPUT_POLL, VIEW_GAMEPADS, VIEW_SAS, VIEW_MONITOR,
    VIEW_IDD_CONNECT, VIEW_GPU_OPEN, VIEW_GPU_IMPORT, VIEW_GPU_CLOSE,
    VIEW_GPU_OFFER, VIEW_FILES, VIEW_SETTINGS, VIEW_HEARTBEAT, VIEW_LOG
} ViewerOperation;

typedef struct {
    AsbHeadlessTarget target;
    BOOL basic, sas, files;
    int monitor, gpu_mode;
    wchar_t gpu_id[512];
    UINT settings;
} ViewerInfo;

typedef struct {
    UINT version, operation;
    UINT value, work;
    UINT64 handle, guest_pid;
    UINT width, height, format;
    LUID adapter;
    InputPacket packet;
    AsbGamepadState pads[INPUT_GAMEPAD_SLOTS];
} ViewerRequest;

typedef struct { HRESULT status; DWORD bytes; } ViewerReply;
typedef struct { wchar_t operation[64]; DWORD chars; } ViewerFileRequest;

static inline void viewer_pipe_name(wchar_t name[128], DWORD host, DWORD viewer, BOOL files)
{
    swprintf_s(name,128,L"\\\\.\\pipe\\AppSandbox.Viewer.%lu.%lu.%s",host,viewer,files?L"files":L"display");
}

static inline BOOL viewer_transfer(HANDLE pipe, void *buffer, DWORD bytes, BOOL write)
{
    BYTE *cursor = buffer;
    while (bytes) {
        DWORD done = 0;
        BOOL ok = write ? WriteFile(pipe,cursor,bytes,&done,NULL) : ReadFile(pipe,cursor,bytes,&done,NULL);
        if (!ok || !done) return FALSE;
        cursor += done;
        bytes -= done;
    }
    return TRUE;
}

typedef struct ViewerProcess ViewerProcess;
BOOL ui_display_attach(VmInstance *vm,DWORD pid);
ViewerProcess *viewer_start(VmInstance *vm, BOOL basic, HWND owner, DWORD existing_pid);
void viewer_close(ViewerProcess *viewer);
BOOL viewer_active(ViewerProcess *viewer);
BOOL viewer_open(ViewerProcess *viewer);
void viewer_focus(ViewerProcess *viewer);
BOOL viewer_fullscreen(ViewerProcess *viewer);
BOOL viewer_set_fullscreen(ViewerProcess *viewer, BOOL enabled);
UINT_PTR viewer_token(ViewerProcess *viewer);

UINT viewer_load_settings(const wchar_t *anchor);
BOOL viewer_save_settings(const wchar_t *anchor,BOOL hotkeys,BOOL clipboard,BOOL compression);

/* Client operations are bound to one VM and runtime for the process lifetime. */
HRESULT viewer_call(ViewerRequest request, void *reply, DWORD bytes);
HRESULT viewer_command(ViewerOperation op, UINT value);
BOOL viewer_info(ViewerInfo *info);
void viewer_input_status(AsbInputStatus *status);
DWORD viewer_files(const wchar_t *op,const wchar_t *body,char **json);
DWORD viewer_pick_vm(HINSTANCE instance);
