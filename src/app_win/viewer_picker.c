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

/* The UI runs these operations serially on a worker. Tokens stay in C. */
static Picker picker;

wchar_t *picker_refresh(void)
{
    disconnect(&picker);
    return discover(&picker) ? request(&picker,L"/v1/viewer/vms",NULL) : NULL;
}

DWORD picker_attach(const wchar_t *vmId)
{
    AsbVmId vm=asb_vm_id_parse_w(vmId);
    if (!vm || !picker.connection) return 0;
    char id[ASB_VM_ID_TEXT_SIZE],body[128];
    asb_vm_id_format(vm,id);
    sprintf_s(body,sizeof(body),"{\"vmId\":\"%s\",\"pid\":%lu}",id,GetCurrentProcessId());
    wchar_t *reply=request(&picker,L"/v1/viewer/attach",body);
    if (!reply) return 0;
    free(reply);
    return picker.host_pid;
}

void picker_disconnect(void) { disconnect(&picker); }
