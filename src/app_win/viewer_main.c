#include "viewer_ipc.h"
#include "winui_host.h"
#include "vm_display.h"
#include "vm_display_idd.h"
#include "file_transfer.h"
#include "api_contract.h"
#include "asb_events.h"
#include <shellapi.h>
#include <stdlib.h>

static SRWLOCK control_lock=SRWLOCK_INIT, file_lock=SRWLOCK_INIT;
static HANDLE control_pipe=INVALID_HANDLE_VALUE, file_pipe=INVALID_HANDLE_VALUE;
static HWND controller;
static VmDisplayIdd *idd;
static VmDisplay *basic;

static HANDLE connect_lane(DWORD host,BOOL files)
{
    wchar_t name[128];
    viewer_pipe_name(name,host,GetCurrentProcessId(),files);
    ULONGLONG deadline=GetTickCount64()+10000;
    do {
        HANDLE pipe=CreateFileW(name,GENERIC_READ|GENERIC_WRITE,0,NULL,OPEN_EXISTING,
                                SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,NULL);
        if (pipe!=INVALID_HANDLE_VALUE) {
            ULONG pid=0;
            if (GetNamedPipeServerProcessId(pipe,&pid) && pid==host) return pipe;
            CloseHandle(pipe);
            break;
        }
        if (GetLastError()!=ERROR_FILE_NOT_FOUND && GetLastError()!=ERROR_PIPE_BUSY) break;
        Sleep(25);
    } while (GetTickCount64()<deadline);
    return INVALID_HANDLE_VALUE;
}

static HRESULT control_request(ViewerRequest q,const void *payload,DWORD length,void *data,DWORD bytes)
{
    ViewerReply reply;
    q.version=VIEWER_PROTOCOL;
    AcquireSRWLockExclusive(&control_lock);
    BOOL ok=control_pipe!=INVALID_HANDLE_VALUE &&
        viewer_transfer(control_pipe,&q,sizeof(q),TRUE) &&
        viewer_transfer(control_pipe,(void *)payload,length,TRUE) &&
        viewer_transfer(control_pipe,&reply,sizeof(reply),FALSE) && reply.bytes==bytes &&
        viewer_transfer(control_pipe,data,bytes,FALSE);
    if (!ok && control_pipe!=INVALID_HANDLE_VALUE) {
        CloseHandle(control_pipe);
        control_pipe=INVALID_HANDLE_VALUE;
        PostMessageW(controller,WM_CLOSE,0,0);
    }
    ReleaseSRWLockExclusive(&control_lock);
    return ok?reply.status:HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
}

HRESULT viewer_call(ViewerRequest q,void *data,DWORD bytes)
{
    return control_request(q,NULL,0,data,bytes);
}

static void forward_log(const CoreVmEvent *event,void *unused)
{
    (void)unused;
    if (event->type!=CORE_VM_EVENT_LOG || !event->str_value) return;
    size_t bytes=strlen(event->str_value)+1;
    if (bytes<=16384)
        control_request((ViewerRequest){.operation=VIEW_LOG,.value=(UINT)bytes},event->str_value,(DWORD)bytes,NULL,0);
}

HRESULT viewer_command(ViewerOperation op,UINT value)
{
    ViewerRequest q={.operation=op,.value=value};
    return viewer_call(q,NULL,0);
}

BOOL viewer_info(ViewerInfo *info)
{
    return SUCCEEDED(viewer_call((ViewerRequest){.operation=VIEW_INFO},info,sizeof(*info)));
}

void viewer_input_status(AsbInputStatus *status)
{
    if (FAILED(viewer_call((ViewerRequest){.operation=VIEW_INPUT_STATUS},status,sizeof(*status)))) {
        ZeroMemory(status,sizeof(*status));
        status->connection=INVALID_SOCKET;
        status->flags=ASB_STATUS_USER_HAS_CONTROL|ASB_STATUS_AGENT_FINISHED;
        status->x=status->y=UINT32_MAX;
        status->keyboard_version=1;
    }
}

const char *viewer_file_error(DWORD code) { return asb_file_error(code); }

DWORD viewer_files(const wchar_t *op,const wchar_t *body,char **json)
{
    ViewerRequest q={.version=VIEWER_PROTOCOL,.operation=VIEW_FILES};
    ViewerFileRequest req={0};
    ViewerReply reply;
    *json=NULL;
    size_t chars=wcslen(body);
    if (chars>ASB_API_BODY_MAX || wcscpy_s(req.operation,ARRAYSIZE(req.operation),op)) return ASB_FILES_INVALID;
    req.chars=(DWORD)chars;
    AcquireSRWLockExclusive(&file_lock);
    BOOL ok=file_pipe!=INVALID_HANDLE_VALUE &&
        viewer_transfer(file_pipe,&q,sizeof(q),TRUE) &&
        viewer_transfer(file_pipe,&req,sizeof(req),TRUE) &&
        viewer_transfer(file_pipe,(void *)body,(DWORD)chars*sizeof(wchar_t),TRUE) &&
        viewer_transfer(file_pipe,&reply,sizeof(reply),FALSE);
    if (ok && reply.bytes) {
        *json=malloc(reply.bytes);
        ok=*json && viewer_transfer(file_pipe,*json,reply.bytes,FALSE) && !(*json)[reply.bytes-1];
    }
    if (!ok) {
        if (file_pipe!=INVALID_HANDLE_VALUE) CloseHandle(file_pipe);
        file_pipe=INVALID_HANDLE_VALUE;
        free(*json);
        *json=NULL;
    }
    ReleaseSRWLockExclusive(&file_lock);
    return ok?(DWORD)reply.status:ASB_FILES_DATA;
}

static LRESULT CALLBACK control_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)
{
    switch (msg) {
    case WM_TIMER: {
        UINT state=(basic?vm_display_is_open(basic):vm_display_idd_is_open(idd))?VIEWER_VISIBLE:0;
        if (vm_display_idd_is_fullscreen(idd)) state|=VIEWER_IN_FULLSCREEN;
        viewer_command(VIEW_HEARTBEAT,state);
        return 0;
    }
    case VIEWER_FOCUS:
        if (basic) vm_display_focus(basic); else vm_display_idd_focus(idd);
        return TRUE;
    case VIEWER_FULLSCREEN: return vm_display_idd_set_fullscreen(idd,!!wp);
    case WM_CLOSE:
        if (basic) vm_display_request_close(basic);
        if (idd) vm_display_idd_request_close(idd);
        return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}

static int run_viewer(HINSTANCE instance)
{
    int argc=0;
    wchar_t **argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    DWORD host=0;
    if (argv && argc==1) host=viewer_pick_vm(instance);
    else if (argv && argc==3 && !wcscmp(argv[1],L"--host")) {
        wchar_t *end=NULL;
        host=wcstoul(argv[2],&end,10);
        if (!end || *end) host=0;
    }
    if (argv) LocalFree(argv);
    if (!host) return 0;
    WNDCLASSW wc={0};
    wc.lpfnWndProc=control_proc;
    wc.hInstance=instance;
    wc.lpszClassName=L"AppSandboxViewerControl";
    if (!RegisterClassW(&wc)) return 1;
    controller=CreateWindowW(wc.lpszClassName,NULL,0,0,0,0,0,HWND_MESSAGE,NULL,instance,NULL);
    if (!controller) return 1;
    control_pipe=connect_lane(host,FALSE);
    ViewerInfo info;
    if (control_pipe==INVALID_HANDLE_VALUE || FAILED(viewer_call((ViewerRequest){.operation=VIEW_INFO,.value=1},&info,sizeof(info)))) goto failed;
    file_pipe=connect_lane(host,TRUE);
    if (file_pipe==INVALID_HANDLE_VALUE) goto failed;
    asb_set_hinstance(instance);
    asb_events_subscribe(forward_log,NULL);
    if (info.basic) basic=vm_display_create(&info,instance);
    else idd=vm_display_idd_create(&info,instance);
    if (!basic && !idd) goto failed;
    ViewerRequest window={.operation=VIEW_WINDOW,.handle=(UINT_PTR)controller};
    if (FAILED(viewer_call(window,NULL,0)) || !SetTimer(controller,1,250,NULL)) goto failed;
    SendMessageW(controller,WM_TIMER,1,0);
    /* Picker, controller and display share the WinUI STA. The display pump
       dispatches heartbeat, focus and close requests as well as input. */
    int result = basic ? vm_display_run(basic) : vm_display_idd_run(idd);
    KillTimer(controller,1);
    DestroyWindow(controller);
    if (basic) vm_display_destroy(basic);
    if (idd) vm_display_idd_destroy(idd);
    return result;
failed:
    MessageBoxW(NULL,L"The viewer could not connect. Check that the VM is still running and that the viewer and App Sandbox are from the same build.",L"App Sandbox Viewer",MB_ICONERROR);
    return 1;
}

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE previous,PWSTR command,int show)
{
    (void)previous; (void)command; (void)show;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(OleInitialize(NULL))) return 1;
    int result=1;
    if (winui_start()) {
        result=run_viewer(instance);
        winui_stop();
    }
    OleUninitialize();
    return result;
}
