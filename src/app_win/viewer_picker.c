#include "viewer_ipc.h"
#include "api_json.h"
#include "resource.h"
#include <winhttp.h>
#include <stdlib.h>
#pragma comment(lib,"winhttp.lib")

typedef struct {
    HINTERNET http,connection;
    DWORD host_pid;
    wchar_t authorization[96];
    AsbVmId ids[ASB_MAX_VMS];
    unsigned count;
} Picker;

/* Use the same per-user host discovery and bearer authentication as the CLI.
   Only contact the numeric loopback address. Never redirect credentials. */
static BOOL discover(Picker *p)
{
    wchar_t base[MAX_PATH],path[MAX_PATH],token[48];
    char raw[1024];
    DWORD bytes;
    int port,pid;
    if (!GetEnvironmentVariableW(L"ProgramData",base,ARRAYSIZE(base)) ||
        swprintf_s(path,ARRAYSIZE(path),L"%s\\AppSandbox\\host.json",base)<0) return FALSE;
    HANDLE f=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                         NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
    if (f==INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok=ReadFile(f,raw,sizeof(raw)-1,&bytes,NULL);
    CloseHandle(f);
    if (!ok || bytes>=sizeof(raw)-1) return FALSE;
    raw[bytes]=0;
    wchar_t *json=api_json_wide(raw);
    ok=json && api_json_get_int(json,L"port",&port) && port>0 && port<=65535 &&
        api_json_get_int(json,L"pid",&pid) && pid>0 &&
        api_json_get_string(json,L"token",token,ARRAYSIZE(token)) &&
        wcslen(token)==40 && wcsspn(token,L"0123456789abcdef")==40;
    free(json);
    if (!ok) return FALSE;
    p->host_pid=(DWORD)pid;
    swprintf_s(p->authorization,ARRAYSIZE(p->authorization),L"Authorization: Bearer %s",token);
    p->http=WinHttpOpen(L"AppSandboxViewer",WINHTTP_ACCESS_TYPE_NO_PROXY,NULL,NULL,0);
    if (!p->http) return FALSE;
    WinHttpSetTimeouts(p->http,3000,3000,5000,10000);
    p->connection=WinHttpConnect(p->http,L"127.0.0.1",(INTERNET_PORT)port,0);
    return p->connection!=NULL;
}

static void disconnect(Picker *p)
{
    if (p->connection) WinHttpCloseHandle(p->connection);
    if (p->http) WinHttpCloseHandle(p->http);
    p->connection=p->http=NULL;
    p->host_pid=0;
    SecureZeroMemory(p->authorization,sizeof(p->authorization));
}

static wchar_t *request(Picker *p,const wchar_t *path,char *body)
{
    HINTERNET req=WinHttpOpenRequest(p->connection,body?L"POST":L"GET",path,NULL,NULL,NULL,0);
    if (!req) return NULL;
    DWORD off=WINHTTP_DISABLE_REDIRECTS;
    DWORD length=body?(DWORD)strlen(body):0;
    wchar_t *result=NULL;
    DWORD code,size=sizeof(code);
    if (WinHttpSetOption(req,WINHTTP_OPTION_DISABLE_FEATURE,&off,sizeof(off)) &&
        WinHttpSendRequest(req,p->authorization,(DWORD)-1,body,length,length,0) &&
        WinHttpReceiveResponse(req,NULL) &&
        WinHttpQueryHeaders(req,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,NULL,&code,&size,NULL) &&
        code>=200 && code<300) {
        /* At most ASB_MAX_VMS names, each escaped from 255 UTF-16 units. */
        const DWORD limit=ASB_MAX_VMS*2048;
        char *buf=malloc(limit+1);
        DWORD used=0,n;
        while (buf && used<limit && WinHttpReadData(req,buf+used,limit-used,&n)) {
            if (!n) { buf[used]=0; result=api_json_wide(buf); break; }
            used+=n;
        }
        free(buf);
    }
    WinHttpCloseHandle(req);
    return result;
}

static void refresh(HWND dlg,Picker *p)
{
    HWND list=GetDlgItem(dlg,IDC_VIEWER_LIST);
    SendMessageW(list,LB_RESETCONTENT,0,0);
    p->count=0;
    disconnect(p);
    BOOL available=discover(p);
    wchar_t *body=available?request(p,L"/v1/viewer/vms",NULL):NULL;
    ApiJson json;
    ApiJsonToken tokens[ASB_MAX_VMS*6+8];
    BOOL valid=body && api_json_parse(&json,body,tokens,ARRAYSIZE(tokens));
    int array=valid?api_json_field(&json,0,L"vms"):-1;
    valid=array>=0 && tokens[array].type==API_JSON_ARRAY;
    if (valid) {
        for (int i=array+1;i<tokens[array].next && p->count<ASB_MAX_VMS;i=tokens[i].next) {
            wchar_t id[ASB_VM_ID_TEXT_SIZE],name[256];
            if (!api_json_string(&json,api_json_field(&json,i,L"id"),id,ARRAYSIZE(id)) ||
                !api_json_string(&json,api_json_field(&json,i,L"name"),name,ARRAYSIZE(name))) continue;
            AsbVmId vm=asb_vm_id_parse_w(id);
            if (vm && SendMessageW(list,LB_ADDSTRING,0,(LPARAM)name)>=0) p->ids[p->count++]=vm;
        }
    }
    free(body);
    SetDlgItemTextW(dlg,IDC_VIEWER_STATUS,!available?L"Open App Sandbox under this Windows account, then refresh.":
        !valid?L"Could not read the running VMs from App Sandbox.":
        p->count?L"Choose a running VM to connect to.":L"No VMs are running. Start one in App Sandbox, then refresh.");
    if (p->count) SendMessageW(list,LB_SETCURSEL,0,0);
    EnableWindow(GetDlgItem(dlg,IDOK),p->count!=0);
}

static INT_PTR CALLBACK picker_proc(HWND dlg,UINT msg,WPARAM wp,LPARAM lp)
{
    Picker *p=(Picker *)GetWindowLongPtrW(dlg,DWLP_USER);
    if (msg==WM_INITDIALOG) {
        SetWindowLongPtrW(dlg,DWLP_USER,lp);
        refresh(dlg,(Picker *)lp);
        return TRUE;
    }
    if (msg!=WM_COMMAND) return FALSE;
    switch (LOWORD(wp)) {
    case IDCANCEL: EndDialog(dlg,IDCANCEL); return TRUE;
    case IDC_VIEWER_REFRESH: refresh(dlg,p); return TRUE;
    case IDC_VIEWER_LIST:
        if (HIWORD(wp)!=LBN_DBLCLK) return FALSE;
        /* Double-click connects to the selected row. */
    case IDOK: {
        int row=(int)SendDlgItemMessageW(dlg,IDC_VIEWER_LIST,LB_GETCURSEL,0,0);
        if (row<0 || (unsigned)row>=p->count) return TRUE;
        char id[ASB_VM_ID_TEXT_SIZE],body[128];
        asb_vm_id_format(p->ids[row],id);
        sprintf_s(body,sizeof(body),"{\"vmId\":\"%s\",\"pid\":%lu}",id,GetCurrentProcessId());
        wchar_t *reply=request(p,L"/v1/viewer/attach",body);
        if (reply) { free(reply); EndDialog(dlg,IDOK); }
        else {
            refresh(dlg,p);
            SetDlgItemTextW(dlg,IDC_VIEWER_STATUS,L"Could not attach to that VM. Check its state and try again.");
        }
        return TRUE;
    }
    }
    return FALSE;
}

DWORD viewer_pick_vm(HINSTANCE instance)
{
    Picker picker={0};
    DWORD pid=0;
    if (DialogBoxParamW(instance,MAKEINTRESOURCEW(IDD_VIEWER_PICKER),NULL,picker_proc,(LPARAM)&picker)==IDOK)
        pid=picker.host_pid;
    disconnect(&picker);
    return pid;
}
