#include "winui_controls.h"
#include "agent_overlay.h"
#include "../../tools/transport/asb_automation.h"
#include <commctrl.h>
#include <winrt/Windows.System.h>

extern "C" wchar_t *picker_refresh();
extern "C" DWORD picker_attach(wchar_t const*);
extern "C" void picker_disconnect();

using namespace asb;
namespace {
class Picker {
    Grid root = grid({0,0,-1,0});
    ListView list;
    TextBlock status = muted(L"");
    Button refresh, connect;
    HWND window;
    std::unique_ptr<Island> island;
    bool busy = false;
    DWORD pid = 0;

    // Closing the window during a request leaves the pump alive until its
    // completion. The worker never touches XAML or races picker_disconnect.
    fire_and_forget request(bool attach)
    {
        if (busy || (attach && list.SelectedIndex()<0)) co_return;
        str id;
        if (attach) id = unbox_value<hstring>(list.SelectedItem().as<ListViewItem>().Tag());
        busy = true;
        refresh.IsEnabled(false);
        connect.IsEnabled(false);
        status.Text(attach ? L"Connecting…" : L"Checking for running sandboxes…");
        apartment_context ui;
        co_await resume_background();
        DWORD host = attach ? picker_attach(id.c_str()) : 0;
        std::unique_ptr<wchar_t,decltype(&free)> response(host ? nullptr : picker_refresh(),free);
        co_await ui;
        busy = false;
        if (!IsWindow(window)) {
            // Wake GetMessage if the picker closed during discovery.
            PostThreadMessageW(GetCurrentThreadId(),WM_NULL,0,0);
            co_return;
        }
        if (host) {
            pid = host;
            PostMessageW(window,WM_CLOSE,0,0);
            co_return;
        }
        list.Items().Clear();
        J body{nullptr};
        if (response && J::TryParse(response.get(),body)) {
            for (auto item : items(body,L"vms")) {
                auto vm = item.GetObject();
                ListViewItem row;
                auto content = grid({}, {32,-1});
                add(content,icon(L"\uE7F4",20));
                add(content,label(get(vm,L"name"),16,true),0,1);
                row.Content(content);
                name(row,get(vm,L"name"));
                row.Tag(box_value(hstring(get(vm,L"id"))));
                list.Items().Append(row);
            }
            if (list.Items().Size()) list.SelectedIndex(0);
        }
        status.Text(attach ? L"Couldn't attach to that sandbox. Check its state and try again." :
            !body ? L"Open App Sandbox under this Windows account, then refresh." :
            list.Items().Size() ? L"Select a running sandbox to open its display." :
            L"No sandboxes are running. Start one in App Sandbox, then refresh.");
        refresh.IsEnabled(true);
        connect.IsEnabled(list.SelectedIndex()>=0);
    }
public:
    DWORD run()
    {
        window = auxiliary(nullptr,L"App Sandbox Viewer",560,510);
        root.Padding({24,24,24,24});
        root.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
        add(root,label(L"Connect to a sandbox",26,true));
        add(root,status,1);
        add(root,card(list,4),2);
        name(list,L"Running sandboxes");
        auto bar = grid({}, {-1,0,0},8);
        refresh = button(L"Refresh",[this]{ request(false); },L"\uE72C");
        connect = button(L"Connect",[this]{ request(true); },L"\uE7F4",true);
        add(bar,refresh);
        add(bar,button(L"Cancel",[this]{ PostMessageW(window,WM_CLOSE,0,0); }),0,1);
        add(bar,connect,0,2);
        add(root,bar,3);
        list.DoubleTapped([this](auto&&,auto&&){ request(true); });
        list.SelectionChanged([this](auto&&,auto&&){ connect.IsEnabled(!busy && list.SelectedIndex()>=0); });
        list.KeyDown([this](auto&&,auto&& e){
            if (e.Key()==winrt::Windows::System::VirtualKey::Enter) { e.Handled(true); request(true); }
        });
        island = std::make_unique<Island>(window,root);
        ShowWindow(window,SW_SHOW);
        request(false);
        MSG msg;
        while ((IsWindow(window) || busy) && GetMessageW(&msg,nullptr,0,0)>0) {
            if (winui_translate(&msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        picker_disconnect();
        return pid;
    }
};

std::unique_ptr<Island> session;
TextBlock sessionLabel{nullptr};
Button switchSession{nullptr};
constexpr int sessionHeight = 52;

struct ViewerLog {
    Log log;
    HWND hwnd = nullptr;
    std::unique_ptr<Island> island;
    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR)
    {
        if (m == WM_CLOSE) { ShowWindow(h,SW_HIDE); return 0; }
        return DefSubclassProc(h,m,w,l);
    }
    void show(HWND owner)
    {
        if (!hwnd) {
            hwnd = auxiliary(owner,L"Viewer log",760,510);
            log.view.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
            log.view.Padding({16,16,16,16});
            island = std::make_unique<Island>(hwnd,log.view);
            SetWindowSubclass(hwnd,proc,2,0);
        }
        ShowWindow(hwnd,IsIconic(hwnd)?SW_RESTORE:SW_SHOW);
        SetForegroundWindow(hwnd);
    }
};
std::unique_ptr<ViewerLog> displayLog;
}

extern "C" DWORD viewer_pick_vm(HINSTANCE)
{
    try { return Picker().run(); }
    catch (...) { report_error(nullptr); return 0; }
}

int viewer_session_height(HWND parent) { return pixels(parent,sessionHeight); }
void viewer_session_changed(BOOL enhanced)
{
    sessionLabel.Text(enhanced ? L"Enhanced session" : L"Basic session");
    auto title = enhanced ? L"Switch to basic session" : L"Switch to enhanced session";
    switchSession.Content(box_value(hstring(title)));
    name(switchSession,title);
}
BOOL viewer_session_bar(HWND parent, UINT toggle)
{
    try {
        auto bar = grid({}, {0,-1,0});
        bar.Padding({16,0,12,0});
        bar.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
        add(bar,icon(L"\uE7F4",18));
        add(bar,sessionLabel = label(L"",14,true),0,1);
        add(bar,switchSession = button(L"",[=]{ PostMessageW(parent,WM_COMMAND,toggle,0); }),0,2);
        viewer_session_changed(FALSE);
        session = std::make_unique<Island>(parent,bar,sessionHeight);
        return TRUE;
    } catch (...) { report_error(parent); return FALSE; }
}
void viewer_session_close()
{
    session.reset();
    sessionLabel = nullptr;
    switchSession = nullptr;
}

void viewer_log_line(wchar_t const* line)
{
    if (displayLog) displayLog->log.append(line);
}
void viewer_show_log(HWND owner)
{
    try { if (displayLog) displayLog->show(owner); }
    catch (...) { report_error(owner); }
}

// Only the toolbar occupies a XAML island. Empty space belongs directly to
// the D3D swap chain, including guest pointer capture and low-latency input.
struct AgentOverlay {
    HWND parent, marker = nullptr;
    UINT control, work = 0;
    bool agent = false, active = false, expanded = false, shown = true;
    ULONGLONG revealUntil = GetTickCount64()+3000;
    RECT bounds{};
    Grid root = grid({44,-1},{},0);
    StackPanel bar = stack(true,4), actions = stack(false,4);
    ScrollViewer panel = scroll(actions);
    TextBlock identity = label(L"Agent",14,true);
    TextBlock context = muted(L"");
    Button toggle, fullscreen, stop, options;
    str description;
    std::unique_ptr<Island> island;

    void collapse()
    {
        expanded = false;
        revealUntil = GetTickCount64()+700;
        if (GetForegroundWindow()==parent) SetFocus(parent);
        layout();
    }

    void invoke(UINT cmd)
    {
        collapse();
        PostMessageW(parent,WM_SYSCOMMAND,cmd,0);
    }

    void buildOptions()
    {
        actions.Children().Clear();
        if (agent) add(actions,context);
        auto menu = GetSystemMenu(parent,FALSE);
        SendMessageW(parent,WM_INITMENU,reinterpret_cast<WPARAM>(menu),0);
        struct Option { UINT command; wchar_t const* title; bool check; };
        Option const entries[] = {
            {IDM_FILE_TRANSFER,L"Transfer files",false}, {IDM_SEND_SAS,L"Send Ctrl+Alt+Del",false},
            {IDM_SHOW_LOG,L"Viewer log",false}, {IDM_AUDIO_MUTE,L"Mute audio",true},
            {IDM_XMIT_HOTKEYS,L"Transmit keyboard hotkeys",true},
            {IDM_SHARE_CLIPBOARD,L"Share clipboard",true}, {IDM_MATCH_WINDOW,L"Match window size",true},
            {IDM_AUTO_DISPLAYS,L"Disable other guest displays",true},
            {IDM_LOSSLESS_COMPRESSION,L"Lossless compression",true},
            {IDM_GAMEPADS,L"Forward game controllers",true}
        };
        for (auto e : entries) {
            auto state = GetMenuState(menu,e.command,MF_BYCOMMAND);
            if (state == UINT(-1)) continue;
            Primitives::ButtonBase b{nullptr};
            if (e.check) {
                CheckBox check;
                check.IsChecked(bool(state & MF_CHECKED));
                b = check;
            } else b = Button();
            b.Content(box_value(hstring(e.title)));
            b.IsEnabled(!(state & (MF_GRAYED|MF_DISABLED)));
            b.HorizontalAlignment(HorizontalAlignment::Stretch);
            b.Click([this,e](auto&&,auto&&){ invoke(e.command); });
            add(actions,b);
        }
    }

    AgentOverlay(HWND hwnd,UINT msg) : parent(hwnd),control(msg)
    {
        root.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
        bar.HorizontalAlignment(HorizontalAlignment::Center);
        add(bar,identity);
        identity.MaxWidth(150);
        identity.MaxLines(1);
        identity.TextTrimming(TextTrimming::CharacterEllipsis);
        toggle = button(L"Take control",[this]{
            PostMessageW(parent,control,active?ASB_INPUT_USER_REVOKE:ASB_INPUT_USER_GRANT,work);
            collapse();
        },nullptr,true);
        stop = tool(L"Stop agent",L"\uE71A",[this]{
            PostMessageW(parent,control,ASB_INPUT_USER_CANCEL,work);
            collapse();
        });
        fullscreen = tool(L"Enter fullscreen",L"\uE740",[this]{ invoke(IDM_FULLSCREEN); });
        options = tool(L"Viewer options",L"\uE712",[this]{
            if (expanded) collapse();
            else { buildOptions(); expanded=true; layout(); }
        });
        add(bar,toggle); add(bar,stop); add(bar,fullscreen); add(bar,options);
        add(root,bar);
        actions.Padding({14,4,14,14});
        add(root,panel,1);
        root.KeyDown([this](auto&&,auto&& e){
            if (e.Key()==winrt::Windows::System::VirtualKey::Escape) { e.Handled(true); collapse(); }
        });
        island = std::make_unique<Island>(parent,root,-1);
        layout();
    }
    ~AgentOverlay() { if (marker) DestroyWindow(marker); }

    void layout()
    {
        RECT rc; GetClientRect(parent,&rc);
        int w = std::min<int>(rc.right,pixels(parent,agent?456:expanded?344:112));
        int h = std::min<int>(rc.bottom,pixels(parent,expanded?464:44));
        visible(identity,agent && w>=pixels(parent,440));
        visible(toggle,agent);
        visible(stop,agent);
        visible(panel,expanded);
        int left = (rc.right-w)/2;
        bounds = {left,0,left+w,h};
        island->place(left,0,w,h);
    }

    void cursor(int x,int y,UINT fw,UINT fh)
    {
        if (x<0 || y<0 || !fw || !fh) {
            if (marker && IsWindowVisible(marker)) ShowWindow(marker,SW_HIDE);
            return;
        }
        // A click-through ring tracks the agent in letterboxed guest coordinates.
        RECT rc; GetClientRect(parent,&rc);
        int r = pixels(parent,10);
        double scale = std::min(rc.right/double(fw),rc.bottom/double(fh));
        int cx = int((rc.right-fw*scale)/2+x*fw*scale/65535.0);
        int cy = int((rc.bottom-fh*scale)/2+y*fh*scale/65535.0);
        if (!marker) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"AppSandboxAgentPointer";
            wc.hbrBackground = GetSysColorBrush(COLOR_HIGHLIGHT);
            RegisterClassW(&wc);
            marker = CreateWindowExW(WS_EX_TRANSPARENT|WS_EX_LAYERED,wc.lpszClassName,L"",WS_CHILD,
                                      0,0,0,0,parent,nullptr,wc.hInstance,nullptr);
            if (!marker) return;
            SetLayeredWindowAttributes(marker,0,210,LWA_ALPHA);
        }
        RECT old; GetClientRect(marker,&old);
        if (old.right!=2*r) {
            auto ring = CreateEllipticRgn(0,0,2*r,2*r);
            auto center = CreateEllipticRgn(r/3,r/3,2*r-r/3,2*r-r/3);
            CombineRgn(ring,ring,center,RGN_DIFF);
            DeleteObject(center);
            SetWindowRgn(marker,ring,TRUE);
        }
        SetWindowPos(marker,HWND_BOTTOM,cx-r,cy-r,r*2,r*2,SWP_SHOWWINDOW|SWP_NOACTIVATE);
    }
};

AgentOverlay *agent_overlay_create(HWND hwnd,UINT control)
{
    try {
        displayLog = std::make_unique<ViewerLog>();
        return new AgentOverlay(hwnd,control);
    } catch (...) { report_error(hwnd); return nullptr; }
}
void agent_overlay_destroy(AgentOverlay *s)
{
    viewer_files_close();
    delete s;
    displayLog.reset();
}
void agent_overlay_context(AgentOverlay *s,UINT work,const wchar_t *id,const wchar_t *vendor,
                           const wchar_t *model,const wchar_t *purpose)
{
    str description = str(*id?id:L"Agent")+L"\n"+vendor+L" "+model+L"\n"+purpose;
    if (description==s->description && work==s->work) return;
    s->work = work;
    s->description = description;
    s->identity.Text(*id?id:L"Agent");
    tip(s->identity,description);
    tip(s->toggle,description);
    s->context.Text(description);
}
void agent_overlay_update(AgentOverlay *s,int state,int x,int y,UINT w,UINT h,BOOL waiting,BOOL finished)
{
    if (!s) return;
    bool active = !finished && state==ASB_CONTROL_AGENT;
    bool agent = active || (!finished && waiting);
    if (active!=s->active || agent!=s->agent) {
        s->agent=agent;
        s->active=active;
        auto title = active ? L"Take control" : L"Resume agent";
        s->toggle.Content(box_value(hstring(title)));
        name(s->toggle,title);
        s->layout();
    }
    s->cursor(!finished && (active || state==ASB_CONTROL_USER)?x:-1,y,w,h);
    POINT p;
    ULONGLONG now=GetTickCount64();
    if (GetCursorPos(&p) && ScreenToClient(s->parent,&p) && PtInRect(&s->bounds,p) &&
        (s->shown || p.y<pixels(s->parent,6)) && GetForegroundWindow()==s->parent && !GetCapture())
        s->revealUntil=now+600;
    bool show = agent || s->expanded || IsChild(s->parent,GetFocus()) || now<s->revealUntil;
    if (show!=s->shown) {
        s->shown=show;
        s->island->show(show);
    }
}
void agent_overlay_set_fullscreen(AgentOverlay *s,BOOL enabled)
{
    if (!s) return;
    s->fullscreen.Content(icon(enabled?L"\uE73F":L"\uE740"));
    auto title = enabled ? L"Exit fullscreen" : L"Enter fullscreen";
    tip(s->fullscreen,title);
    name(s->fullscreen,title);
    s->revealUntil = GetTickCount64()+1800;
    s->layout();
}
void agent_overlay_resize(AgentOverlay *s) { if (s) s->layout(); }
void agent_overlay_cancel_input(AgentOverlay *s) { if (s && s->expanded) s->collapse(); }
BOOL agent_overlay_hit_test(AgentOverlay *s,POINT point)
{ return s && s->shown && PtInRect(&s->bounds,point); }
