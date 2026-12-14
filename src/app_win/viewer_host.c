#include "viewer_ipc.h"
#include "file_transfer.h"
#include "api_contract.h"
#include "gpu_broker.h"
#include "vm_agent.h"
#include "asb_events.h"
#include "ui.h"
#include <sddl.h>
#include <stdlib.h>

#pragma comment(lib,"advapi32.lib")

typedef struct {
    struct ViewerProcess *viewer;
    HANDLE pipe, thread;
    BOOL files;
} ViewerChannel;

struct ViewerProcess {
    ViewerChannel control, files;
    AsbHeadlessTarget target;
    HANDLE process, stop;
    DWORD pid;
    HWND owner;
    HWND volatile window;
    UINT_PTR token;
    BOOL basic;
    volatile LONG finished, window_state;
    AsbInputSession *input;
    SOCKET last_connection;
    UINT connection_serial;
    AsbGpuBroker *gpu;
};

static volatile LONG64 next_token;

static BOOL viewer_path(wchar_t *path, DWORD size)
{
    DWORD n=GetModuleFileNameW(NULL,path,size);
    if (!n || n>=size) return FALSE;
    wchar_t *slash=wcsrchr(path,L'\\');
    return slash && !wcscpy_s(slash+1,size-(slash+1-path),L"AppSandboxViewer.exe");
}

static BOOL same_host_user(PSID sid)
{
    HANDLE token=NULL;
    BYTE user[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE];
    DWORD bytes;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) return FALSE;
    BOOL same=GetTokenInformation(token,TokenUser,user,sizeof(user),&bytes) &&
              EqualSid(((TOKEN_USER *)user)->User.Sid,sid);
    CloseHandle(token);
    return same;
}

/* Systems without a split UAC token can still run a medium-integrity viewer. */
static HANDLE limited_token(HANDLE source)
{
    HANDLE limited=NULL;
    if (!CreateRestrictedToken(source,LUA_TOKEN|DISABLE_MAX_PRIVILEGE,0,NULL,0,NULL,0,NULL,&limited))
        return NULL;
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD bytes=sizeof(sid);
    TOKEN_MANDATORY_LABEL label={0};
    label.Label.Sid=sid;
    label.Label.Attributes=SE_GROUP_INTEGRITY;
    if (!CreateWellKnownSid(WinMediumLabelSid,NULL,sid,&bytes) ||
        !SetTokenInformation(limited,TokenIntegrityLevel,&label,sizeof(label)+bytes)) {
        CloseHandle(limited);
        return NULL;
    }
    return limited;
}

static HANDLE launch(const wchar_t *path)
{
    HANDLE token=NULL;
    TOKEN_LINKED_TOKEN linked={0};
    TOKEN_ELEVATION elevation={0};
    DWORD n;
    STARTUPINFOW si={sizeof(si)};
    PROCESS_INFORMATION child={0};
    wchar_t args[32768];
    if (swprintf_s(args,ARRAYSIZE(args),L"\"%s\" --host %lu",path,GetCurrentProcessId())<0 ||
        !OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY|TOKEN_DUPLICATE|TOKEN_ASSIGN_PRIMARY|TOKEN_ADJUST_DEFAULT,&token)) return NULL;
    BOOL split=GetTokenInformation(token,TokenLinkedToken,&linked,sizeof(linked),&n);
    if (split && GetTokenInformation(linked.LinkedToken,TokenElevation,&elevation,sizeof(elevation),&n) &&
        !elevation.TokenIsElevated) {
        CreateProcessWithTokenW(linked.LinkedToken,0,path,args,0,NULL,NULL,&si,&child);
    }
    if (!child.hProcess) {
        HANDLE limited=limited_token(token);
        if (limited) {
            CreateProcessAsUserW(limited,path,args,NULL,NULL,FALSE,0,NULL,NULL,&si,&child);
            CloseHandle(limited);
        }
    }
    if (linked.LinkedToken) CloseHandle(linked.LinkedToken);
    CloseHandle(token);
    if (child.hThread) CloseHandle(child.hThread);
    return child.hProcess;
}

static VmInstance *current_vm(ViewerProcess *v)
{
    VmInstance *vm=asb_find_vm_by_id(v->target.id);
    return vm && vm->running && IsEqualGUID(&vm->runtime_id,&v->target.runtime) ? vm : NULL;
}

static BOOL reply(HANDLE pipe,HRESULT status,void *data,DWORD size)
{
    ViewerReply header={status,size};
    return viewer_transfer(pipe,&header,sizeof(header),TRUE) && viewer_transfer(pipe,data,size,TRUE);
}

/* The VM is selected by the host. The client supplies only its own local
   texture handle and the guest display driver's destination process ID. */
static HRESULT offer_texture(ViewerProcess *v,const ViewerRequest *q,UINT64 *result)
{
    typedef struct { HANDLE resource; GUID vm; UINT64 pid,handle; ACCESS_MASK access; UINT flags; } Offer;
    typedef LONG (WINAPI *DuplicateResource)(Offer *);
    HMODULE gdi=GetModuleHandleW(L"gdi32.dll");
    DuplicateResource duplicate=gdi?(DuplicateResource)GetProcAddress(gdi,"D3DKMTDuplicateHandle"):NULL;
    C_ASSERT(sizeof(Offer)==48);
    Offer offer={0};
    if (!duplicate || !q->guest_pid || !q->handle || (INT64)q->handle<0) return E_INVALIDARG;
    if (!DuplicateHandle(v->process,(HANDLE)(UINT_PTR)q->handle,GetCurrentProcess(),&offer.resource,
                         0,FALSE,DUPLICATE_SAME_ACCESS)) return HRESULT_FROM_WIN32(GetLastError());
    offer.vm=v->target.runtime;
    offer.pid=q->guest_pid;
    offer.flags=1;
    LONG status=duplicate(&offer);
    CloseHandle(offer.resource);
    *result=offer.handle;
    return status<0?HRESULT_FROM_NT(status):offer.handle?S_OK:E_FAIL;
}

static BOOL file_request(ViewerChannel *ch)
{
    ViewerFileRequest req;
    if (!viewer_transfer(ch->pipe,&req,sizeof(req),FALSE) ||
        !wmemchr(req.operation,0,ARRAYSIZE(req.operation)) || req.chars>ASB_API_BODY_MAX) return FALSE;
    wchar_t *body=calloc((size_t)req.chars+1,sizeof(*body));
    if (!body) return FALSE;
    BOOL ok=viewer_transfer(ch->pipe,body,req.chars*sizeof(*body),FALSE);
    if (ok) {
        char *json=NULL;
        DWORD error=asb_file_execute_json(&ch->viewer->target,req.operation,body,0,&json);
        ok=reply(ch->pipe,(HRESULT)error,json,json?(DWORD)strlen(json)+1:0);
        asb_file_free(json);
    }
    free(body);
    return ok;
}

static BOOL dispatch(ViewerChannel *ch,const ViewerRequest *q,VmInstance *vm)
{
    ViewerProcess *v=ch->viewer;
    HANDLE pipe=ch->pipe;
    HRESULT hr=S_OK;
    UINT64 handle=0;
    if (ch->files) return q->operation==VIEW_FILES && file_request(ch);
    switch (q->operation) {
    case VIEW_HEARTBEAT:
        if (InterlockedExchange(&v->window_state,(LONG)q->value)!=(LONG)q->value) asb_events_changed();
        break;
    case VIEW_INFO: {
        ViewerInfo info={0};
        info.target=v->target;
        info.basic=v->basic;
        info.gpu_mode=vm->gpu_mode;
        info.sas=asb_vm_sas_supported((AsbVm)vm);
        info.monitor=asb_vm_display_monitor_state((AsbVm)vm);
        info.files=asb_file_supported(vm->unique_id);
        wcscpy_s(info.gpu_id,ARRAYSIZE(info.gpu_id),vm->gpu_id);
        if (q->value && !v->basic) info.settings=viewer_load_settings(vm->vhdx_path);
        return reply(pipe,S_OK,&info,sizeof(info));
    }
    case VIEW_LOG: {
        char message[16384];
        if (!q->value || q->value>sizeof(message) ||
            !viewer_transfer(pipe,message,q->value,FALSE) || message[q->value-1]) return FALSE;
        CoreVmEvent event={.type=CORE_VM_EVENT_LOG,.vm_id=v->target.id,.str_value=message};
        asb_events_emit(&event);
        break;
    }
    case VIEW_WINDOW: {
        HWND hwnd=(HWND)(UINT_PTR)q->handle;
        DWORD pid=0;
        GetWindowThreadProcessId(hwnd,&pid);
        if (pid!=v->pid) return FALSE;
        InterlockedExchangePointer((void *volatile *)&v->window,hwnd);
        break;
    }
    case VIEW_INPUT_ATTACH:
        if (!v->input) {
            v->input=asb_input_session(&v->target);
            asb_input_viewer(v->input,TRUE);
        }
        if (!v->input) hr=E_OUTOFMEMORY;
        break;
    case VIEW_INPUT_STATUS: {
        AsbInputStatus status;
        asb_input_status(v->input,&status);
        if (status.connection!=v->last_connection) {
            v->last_connection=status.connection;
            ++v->connection_serial;
        }
        /* The renderer only compares connection identities across samples. */
        if (status.connection!=INVALID_SOCKET) status.connection=v->connection_serial;
        return reply(pipe,S_OK,&status,sizeof(status));
    }
    case VIEW_INPUT_CONTROL:
        hr=HRESULT_FROM_WIN32(asb_input_control(v->input,q->value,q->work));
        break;
    case VIEW_INPUT_SEND:
        hr=HRESULT_FROM_WIN32(asb_input_send(v->input,FALSE,0,&q->packet));
        break;
    case VIEW_INPUT_POLL: {
        InputPacket packet={0};
        asb_input_poll(v->input,&packet);
        return reply(pipe,S_OK,&packet,sizeof(packet));
    }
    case VIEW_GAMEPADS: {
        UINT32 motors[INPUT_GAMEPAD_SLOTS];
        asb_input_sample_gamepads(v->input,(q->work&1)?q->pads:NULL,q->value,!!(q->work&2),motors);
        return reply(pipe,S_OK,motors,sizeof(motors));
    }
    case VIEW_SAS: hr=asb_vm_send_sas((AsbVm)vm); break;
    case VIEW_MONITOR: hr=asb_vm_set_display_monitor_enabled((AsbVm)vm,!!q->value); break;
    case VIEW_IDD_CONNECT:
        if (vm->agent_online) vm_agent_send(vm,"idd_connect",NULL,0,0);
        break;
    case VIEW_SETTINGS:
        if (!viewer_save_settings(vm->vhdx_path,q->value&1,q->value&2,q->value&4)) hr=E_FAIL;
        break;
    case VIEW_GPU_OPEN:
        asb_gpu_broker_close(v->gpu);
        v->gpu=asb_gpu_broker_open(&v->target.runtime,q->adapter);
        if (!v->gpu) hr=E_FAIL;
        break;
    case VIEW_GPU_CLOSE:
        asb_gpu_broker_close(v->gpu);
        v->gpu=NULL;
        break;
    case VIEW_GPU_IMPORT: {
        HANDLE local=NULL, remote=NULL;
        hr=asb_gpu_broker_import(v->gpu,q->handle,!!q->value,q->width,q->height,q->format,&local);
        if (SUCCEEDED(hr) && !DuplicateHandle(GetCurrentProcess(),local,v->process,&remote,0,FALSE,DUPLICATE_SAME_ACCESS))
            hr=HRESULT_FROM_WIN32(GetLastError());
        if (local) CloseHandle(local);
        handle=(UINT_PTR)remote;
        return reply(pipe,hr,&handle,sizeof(handle));
    }
    case VIEW_GPU_OFFER:
        hr=offer_texture(v,q,&handle);
        return reply(pipe,hr,&handle,sizeof(handle));
    default: return FALSE;
    }
    return reply(pipe,hr,NULL,0);
}

static DWORD WINAPI serve(void *context)
{
    ViewerChannel *ch=context;
    ViewerProcess *v=ch->viewer;
    HANDLE waits[]={v->stop,v->process};
    BOOL connected=FALSE;
    ULONGLONG deadline=GetTickCount64()+15000;
    while (WaitForMultipleObjects(2,waits,FALSE,0)==WAIT_TIMEOUT && GetTickCount64()<deadline) {
        if (ConnectNamedPipe(ch->pipe,NULL) || GetLastError()==ERROR_PIPE_CONNECTED) {
            ULONG pid=0;
            if (GetNamedPipeClientProcessId(ch->pipe,&pid) && pid==v->pid) {
                DWORD mode=PIPE_WAIT;
                connected=SetNamedPipeHandleState(ch->pipe,&mode,NULL,NULL);
                break;
            }
            DisconnectNamedPipe(ch->pipe);
        }
        if (WaitForMultipleObjects(2,waits,FALSE,20)!=WAIT_TIMEOUT) break;
    }
    while (connected && WaitForSingleObject(v->stop,0)==WAIT_TIMEOUT) {
        ViewerRequest q;
        if (!viewer_transfer(ch->pipe,&q,sizeof(q),FALSE) || q.version!=VIEWER_PROTOCOL) break;
        VmInstance *vm=current_vm(v);
        if (!vm || !dispatch(ch,&q,vm)) break;
    }
    DisconnectNamedPipe(ch->pipe);
    if (!ch->files) {
        if (v->input) {
            asb_input_viewer(v->input,FALSE);
            asb_input_release(v->input);
        }
        asb_gpu_broker_close(v->gpu);
        InterlockedExchange(&v->finished,TRUE);
        if (v->owner && WaitForSingleObject(v->stop,0)==WAIT_TIMEOUT)
            PostMessageW(v->owner,VIEWER_CLOSED,v->token,(LPARAM)v->target.id);
        asb_events_changed();
    }
    return 0;
}

/* A private pipe for each lane. A slow file listing cannot hold up mouse
   or keyboard delivery. Verify the peer PID before sending any VM data. */
static BOOL start_channel(ViewerProcess *v,ViewerChannel *ch,BOOL files,SECURITY_ATTRIBUTES *security)
{
    wchar_t name[128];
    viewer_pipe_name(name,GetCurrentProcessId(),v->pid,files);
    ch->viewer=v;
    ch->files=files;
    ch->pipe=CreateNamedPipeW(name,PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE|PIPE_NOWAIT|PIPE_REJECT_REMOTE_CLIENTS,1,16384,16384,1000,security);
    if (ch->pipe==INVALID_HANDLE_VALUE) return FALSE;
    ch->thread=CreateThread(NULL,0,serve,ch,0,NULL);
    return ch->thread!=NULL;
}

ViewerProcess *viewer_start(VmInstance *vm,BOOL basic,HWND owner,DWORD existing_pid)
{
    wchar_t path[32768],actual[32768],sddl[256];
    DWORD size=ARRAYSIZE(actual),session,own_session;
    ViewerProcess *v=calloc(1,sizeof(*v));
    PSECURITY_DESCRIPTOR descriptor=NULL;
    HANDLE token=NULL;
    BYTE user[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE];
    LPWSTR sid=NULL;
    BOOL ok=FALSE;
    if (!v) return NULL;
    v->control.pipe=v->files.pipe=INVALID_HANDLE_VALUE;
    v->basic=basic;
    v->last_connection=INVALID_SOCKET;
    v->owner=owner;
    v->target.id=vm->unique_id;
    v->target.runtime=vm->runtime_id;
    wcscpy_s(v->target.name,ARRAYSIZE(v->target.name),vm->name);
    wcscpy_s(v->target.os_type,ARRAYSIZE(v->target.os_type),vm->os_type);
    v->token=(UINT_PTR)InterlockedIncrement64(&next_token);
    if (!viewer_path(path,ARRAYSIZE(path)) || !(v->stop=CreateEventW(NULL,TRUE,FALSE,NULL))) goto done;
    v->process=existing_pid?OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_DUP_HANDLE|SYNCHRONIZE,FALSE,existing_pid):launch(path);
    if (!v->process) goto done;
    v->pid=GetProcessId(v->process);
    if (!ProcessIdToSessionId(v->pid,&session) || !ProcessIdToSessionId(GetCurrentProcessId(),&own_session) ||
        session!=own_session || !QueryFullProcessImageNameW(v->process,0,actual,&size) || _wcsicmp(actual,path)) goto done;
    if (!OpenProcessToken(v->process,TOKEN_QUERY,&token) ||
        !GetTokenInformation(token,TokenUser,user,sizeof(user),&size) ||
        (existing_pid && !same_host_user(((TOKEN_USER *)user)->User.Sid)) ||
        !ConvertSidToStringSidW(((TOKEN_USER *)user)->User.Sid,&sid)) goto done;
    swprintf_s(sddl,ARRAYSIZE(sddl),L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;%s)S:(ML;;NW;;;ME)",sid);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl,SDDL_REVISION_1,&descriptor,NULL)) goto done;
    SECURITY_ATTRIBUTES security={sizeof(security),descriptor,FALSE};
    ok=start_channel(v,&v->files,TRUE,&security) && start_channel(v,&v->control,FALSE,&security);
    if (ok) AllowSetForegroundWindow(v->pid);
done:
    if (!ok) ui_log(L"Could not attach a viewer process for %s (Windows error %lu).",vm->name,GetLastError());
    if (sid) LocalFree(sid);
    if (token) CloseHandle(token);
    if (descriptor) LocalFree(descriptor);
    if (!ok) {
        viewer_close(v);
        return NULL;
    }
    return v;
}

BOOL viewer_active(ViewerProcess *v)
{
    return v && !v->finished && WaitForSingleObject(v->process,0)==WAIT_TIMEOUT;
}

static BOOL window_command(ViewerProcess *v,UINT message,BOOL value)
{
    DWORD_PTR result=0;
    DWORD pid=0;
    if (!viewer_active(v) || !v->window) return FALSE;
    HWND hwnd=v->window;
    GetWindowThreadProcessId(hwnd,&pid);
    return pid==v->pid && SendMessageTimeoutW(hwnd,message,value,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,1500,&result) && result;
}

BOOL viewer_open(ViewerProcess *v) { return viewer_active(v) && (v->window_state&VIEWER_VISIBLE); }
BOOL viewer_fullscreen(ViewerProcess *v) { return viewer_open(v) && (v->window_state&VIEWER_IN_FULLSCREEN); }
BOOL viewer_set_fullscreen(ViewerProcess *v,BOOL enabled) { return window_command(v,VIEWER_FULLSCREEN,enabled); }
UINT_PTR viewer_token(ViewerProcess *v) { return v?v->token:0; }
void viewer_focus(ViewerProcess *v)
{
    if (viewer_active(v)) { AllowSetForegroundWindow(v->pid); window_command(v,VIEWER_FOCUS,FALSE); }
}

static void stop_channel(ViewerChannel *ch)
{
    if (ch->thread) {
        while (WaitForSingleObject(ch->thread,10)==WAIT_TIMEOUT) CancelSynchronousIo(ch->thread);
        CloseHandle(ch->thread);
    }
    if (ch->pipe!=INVALID_HANDLE_VALUE) CloseHandle(ch->pipe);
}

void viewer_close(ViewerProcess *v)
{
    if (!v) return;
    if (v->stop) SetEvent(v->stop);
    if (v->window) {
        DWORD pid=0;
        GetWindowThreadProcessId(v->window,&pid);
        if (pid==v->pid) PostMessageW(v->window,WM_CLOSE,0,0);
    }
    stop_channel(&v->control);
    stop_channel(&v->files);
    if (v->process) CloseHandle(v->process);
    if (v->stop) CloseHandle(v->stop);
    free(v);
}
