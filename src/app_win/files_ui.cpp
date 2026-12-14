#include "winui_controls.h"
#include "agent_overlay.h"
#include "api_operations.h"
#include "../../tools/transport/asb_files.h"
#include <winrt/Windows.System.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <commctrl.h>
#include <map>
#include <mutex>
#include <optional>
#include <set>

extern "C" DWORD viewer_files(wchar_t const*, wchar_t const*, char**);
extern "C" const char *viewer_file_error(uint32_t);

namespace asb {
namespace {
constexpr UINT fileResponse=WM_APP+101;
constexpr UINT_PTR poll=1;
using Callback=std::function<void(DWORD,J)>;

struct Inbox {
    std::mutex lock;
    HWND window{};
};
struct Work {
    std::shared_ptr<Inbox> inbox;
    UINT id;
    str operation,request;
    std::string response;
    DWORD error;
};
void CALLBACK worker(PTP_CALLBACK_INSTANCE,void* arg)
{
    std::unique_ptr<Work> work(static_cast<Work*>(arg));
    char* response=nullptr;
    work->error=viewer_files(work->operation.c_str(),work->request.c_str(),&response);
    if (response) {
        try { work->response=response; } catch (...) { work->error=ASB_FILES_MEMORY; }
        free(response);
    }
    // Only the window thread owns controls and callbacks. Never post to a
    // destroyed or recycled HWND. Shutdown drains already posted responses.
    auto inbox=work->inbox;
    std::lock_guard guard(inbox->lock);
    if (inbox->window && PostMessageW(inbox->window,fileResponse,0,reinterpret_cast<LPARAM>(work.get())))
        work.release();
}
// File replies use explicit JSON null for unknown values and the end of a listing.
std::optional<double> optionalNumber(J const& object, wchar_t const* key)
{
    auto value = object.GetNamedValue(key, nullptr);
    if (!value || value.ValueType() == JsonValueType::Null) return std::nullopt;
    return value.GetNumber();
}
str bytes(double value)
{
    wchar_t buf[48];
    wchar_t const* units[]={L"B",L"KB",L"MB",L"GB",L"TB"};
    size_t u=0;
    while (value>=1024 && u+1<std::size(units)) { value/=1024; ++u; }
    swprintf_s(buf,u?L"%.1f %s":L"%.0f %s",value,units[u]);
    return buf;
}
str date(double ms)
{
    if (ms<=0) return {};
    ULARGE_INTEGER n;
    n.QuadPart=static_cast<ULONGLONG>(ms)*10000ULL+116444736000000000ULL;
    FILETIME ft{n.LowPart,n.HighPart},local{};
    SYSTEMTIME stamp{};
    wchar_t buf[80]{};
    if (FileTimeToLocalFileTime(&ft,&local) && FileTimeToSystemTime(&local,&stamp))
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT,DATE_SHORTDATE,&stamp,nullptr,buf,80,nullptr);
    return buf;
}
str parentOf(str path,bool windows)
{
    if (path==L"/" || path.empty()) return {};
    while (path.size()>1 && (path.back()==L'\\'||path.back()==L'/')) path.pop_back();
    if (windows && path.starts_with(L"\\\\") && std::count(path.begin()+2,path.end(),L'\\')<=1) return {};
    auto i=path.find_last_of(windows?L"\\/":L"/");
    if (i==str::npos) return {};
    return path.substr(0,i==0 || (windows && i==2 && path[1]==L':') ? i+1:i);
}
bool pending(J const& t)
{
    auto state=get(t,L"state");
    return state==L"queued" || state==L"running" || state==L"cancelling";
}

struct Pane {
    bool host=false,windows=true,busy=false;
    Grid view=grid({0,0,0,-1,0},{},8);
    TextBox path,search;
    ListView list;
    TextBlock hint=muted(L"");
    Button transfer,more;
    str directory,signature,sort,minSize,maxSize,minDate,maxDate,fromDay,toDay;
    int next=-1;
    bool initialized=false;
};

struct Files {
    HWND hwnd;
    std::shared_ptr<Inbox> inbox=std::make_shared<Inbox>();
    std::map<UINT,Callback> callbacks;
    UINT sequence=0,ticks=0;
    Grid root=grid({0,0,-1,0},{},8);
    Pane panes[2];
    Pane *drag=nullptr;
    InfoBar notice;
    Expander history;
    StackPanel historyRows=stack();
    TextBlock summary=muted(L"No active transfers");
    bool hidden=false,checking=false,active=false,starting=false;
    str historySignature;
    std::unique_ptr<Island> island;

    void error(str const& message)
    {
        notice.Message(message);
        notice.IsOpen(true);
    }
    void call(wchar_t const* op,J const& data,Callback done)
    {
        if (callbacks.size()>=8) { done(ASB_FILES_BUSY,nullptr); return; }
        auto work=std::make_unique<Work>();
        work->id=++sequence;
        work->inbox=inbox;
        work->operation=op;
        work->request=data.Stringify();
        callbacks.emplace(sequence,std::move(done));
        if (TrySubmitThreadpoolCallback(worker,work.get(),nullptr)) work.release();
        else {
            auto cb=std::move(callbacks.at(sequence));
            callbacks.erase(sequence);
            cb(ASB_FILES_MEMORY,nullptr);
        }
    }
    void receive(std::unique_ptr<Work> work)
    {
        auto it=callbacks.find(work->id);
        if (it==callbacks.end()) return;
        auto done=std::move(it->second);
        callbacks.erase(it);
        J data{nullptr};
        if (!work->error && !J::TryParse(to_hstring(work->response),data)) work->error=ASB_FILES_DATA;
        done(work->error,data);
    }
    void controls()
    {
        for (auto& p:panes) {
            p.transfer.IsEnabled(!active && !starting && !panes[0].busy && !panes[1].busy &&
                !panes[0].directory.empty() && !panes[1].directory.empty() && p.list.SelectedItems().Size()>0);
            p.more.IsEnabled(!p.busy && p.next>=0);
        }
    }

    void browse(Pane& p,str path,int offset=0,bool remember=true,bool background=false)
    {
        if (p.busy || starting) return;
        p.busy=true;
        if (!background) p.hint.Text(L"Loading files…");
        controls();
        J query;
        put(query,L"side",p.host?L"host":L"guest");
        if (p.initialized || !remember || !path.empty()) put(query,L"path",path);
        put(query,L"rememberDirectory",!background);
        put(query,L"hideHidden",!hidden);
        put(query,L"search",str(p.search.Text()));
        put(query,L"offset",offset);
        put(query,L"limit",256);
        put(query,L"sort",p.sort);
        put(query,L"minSize",p.minSize); put(query,L"maxSize",p.maxSize);
        put(query,L"minModified",p.minDate); put(query,L"maxModified",p.maxDate);
        call(L"file_list",query,[this,&p,offset,path,background,remember](DWORD code,J data){
            p.busy=false;
            if (code) {
                if (!p.initialized && remember && code!=ASB_FILES_NOT_READY) { browse(p,L"",0,false); return; }
                p.hint.Text(to_hstring(viewer_file_error(code)));
                controls();
                return;
            }
            auto entries=items(data,L"entries");
            str sig(data.Stringify());
            str location=get(data,L"path");
            if (background && sig==p.signature) { controls(); return; }
            p.signature=sig;
            bool same=p.initialized && p.directory==location;
            std::set<str> selected;
            if (same) for (auto row:p.list.SelectedItems())
                selected.insert(get(row.as<ListViewItem>().Tag().as<J>(),L"name"));
            p.directory=location;
            p.initialized=true;
            if (!background) p.path.Text(location);
            if (!offset) p.list.Items().Clear();
            for (auto item:entries) {
                auto entry=item.GetObject();
                auto type=get(entry,L"type");
                bool dir=type==L"directory",link=flag(entry,L"symbolicLink");
                auto row=grid({}, {20,-1,0},8);
                add(row,icon(link?L"\uE71B":dir?L"\uE8B7":L"\uE7C3"));
                auto title=label(get(entry,L"name"));
                title.MaxLines(1); title.TextTrimming(TextTrimming::CharacterEllipsis);
                add(row,title,0,1);
                str info=link?L"Link":dir?L"Folder":bytes(entry.GetNamedNumber(L"size",0));
                add(row,muted(info,12),0,2);
                ListViewItem lvi;
                lvi.Content(row);
                lvi.Tag(entry);
                name(lvi,get(entry,L"name"));
                str details = get(entry,L"name")+L"\n"+info;
                if (auto modified = optionalNumber(entry,L"modifiedMs"))
                    details += L"  "+date(*modified);
                tip(lvi,details);
                lvi.HorizontalContentAlignment(HorizontalAlignment::Stretch);
                p.list.Items().Append(lvi);
                if (selected.contains(get(entry,L"name"))) p.list.SelectedItems().Append(lvi);
            }
            p.next=static_cast<int>(optionalNumber(data,L"nextOffset").value_or(-1));
            p.hint.Text(num(p.list.Items().Size())+L" of "+num(number(data,L"totalEntries"))+L" items");
            controls();
        });
    }
    void start(J query,wchar_t const* op,bool skip=false)
    {
        if (active || starting) return;
        if (skip) put(query,L"skipSymbolicLinks",true);
        starting=true;
        controls();
        call(op,query,[this,query,op](DWORD code,J){
            starting=false;
            if (code==ASB_FILES_LINKS_PRESENT && !flag(query,L"skipSymbolicLinks"))
                confirm(root,L"Skip symbolic links?",L"Transfer the remaining files without following symbolic links?",L"Skip links",
                        [this,query,op]{ start(query,op,true); });
            else if (code) error(str(to_hstring(viewer_file_error(code))));
            else { active=true; history.IsExpanded(true); }
            controls();
            refreshHistory();
        });
    }
    void transfer(Pane& p)
    {
        if (!p.transfer.IsEnabled()) return;
        if (p.list.SelectedItems().Size()>ASB_FILE_BATCH_MAX) {
            error(L"Select up to "+num(ASB_FILE_BATCH_MAX)+L" items."); return;
        }
        JsonArray entries;
        bool links=false;
        for (auto item:p.list.SelectedItems()) {
            auto e=item.as<ListViewItem>().Tag().as<J>();
            if (flag(e,L"symbolicLink")) { links=true; continue; }
            if (get(e,L"type")!=L"directory" && get(e,L"type")!=L"file") continue;
            J entry; put(entry,L"name",get(e,L"name")); put(entry,L"mode",get(e,L"type"));
            entries.Append(entry);
        }
        if (!entries.Size()) { error(L"Select a regular file or folder. Symbolic links cannot be transferred."); return; }
        J query;
        put(query,L"direction",p.host?L"toGuest":L"fromGuest");
        put(query,L"hostPath",panes[0].directory); put(query,L"guestPath",panes[1].directory);
        query.SetNamedValue(L"items",entries);
        if (links) confirm(root,L"Skip symbolic links?",L"Only regular files and folders will be transferred.",L"Skip links",
                           [this,query]{ start(query,L"file_transfer_batch",true); });
        else start(query,L"file_transfer_batch");
    }

    void refreshHistory()
    {
        if (checking) return;
        checking=true;
        J query; put(query,L"hideCleared",true);
        call(L"file_transfer_list",query,[this](DWORD code,J data){
            checking=false;
            if (code) { summary.Text(to_hstring(viewer_file_error(code))); return; }
            auto values=items(data,L"transfers");
            str sig(values.Stringify());
            if (sig==historySignature) return;
            historySignature=sig;
            bool wasActive=active;
            int count=0;
            historyRows.Children().Clear();
            for (auto e:values) {
                auto t=e.GetObject();
                auto row=grid({}, {-1,0});
                auto s=stack(false,4);
                bool live=pending(t);
                if (live) ++count;
                auto dest=get(t,get(t,L"direction")==L"toGuest"?L"guestPath":L"hostPath");
                add(s,label(dest,14,true));
                str state=get(t,L"state");
                str progress=state+L"  ·  "+bytes(t.GetNamedNumber(L"bytesTransferred",0));
                if (auto total = optionalNumber(t,L"bytesTotal"))
                    progress += L" of "+bytes(*total);
                if (state==L"running") progress+=L"  ·  "+bytes(t.GetNamedNumber(L"bytesPerSecond",0))+L"/s";
                add(s,muted(progress));
                if (!get(t,L"error").empty()) add(s,muted(get(t,L"error")));
                add(row,s);
                if (live && state!=L"cancelling") add(row,button(L"Cancel",[this,t]{
                    J q; put(q,L"transferId",get(t,L"transferId"));
                    call(L"file_transfer_cancel",q,[this](DWORD code,J){
                        if (code) error(str(to_hstring(viewer_file_error(code))));
                        refreshHistory();
                    });
                }),0,1);
                else if (state==L"failed" || state==L"cancelled") add(row,button(L"Retry",[this,t]{
                    J q;
                    for (auto k:{L"hostPath",L"guestPath",L"direction",L"mode"}) put(q,k,get(t,k));
                    if (number(t,L"errorCode")==ASB_FILES_LINKS_PRESENT)
                        confirm(root,L"Skip symbolic links?",L"Retry without following symbolic links.",L"Retry",
                                [this,q]{ start(q,L"file_transfer_start",true); });
                    else start(q,L"file_transfer_start");
                }),0,1);
                add(historyRows,card(row,8));
            }
            summary.Text(count?num(count)+L" active transfers":L"No active transfers");
            if (!values.Size()) add(historyRows,muted(L"No transfer history yet."));
            active=count>0;
            if (wasActive&&!active) for (auto& p:panes) browse(p,p.directory);
            controls();
        });
    }

    void filters(Pane& p)
    {
        auto content=stack();
        ComboBox order;
        order.Header(box_value(L"Sort by"));
        order.HorizontalAlignment(HorizontalAlignment::Stretch);
        wchar_t const* sorts[]={L"",L"sizeAsc",L"sizeDesc",L"dateAsc",L"dateDesc"};
        for (auto s:{L"Name",L"Smallest first",L"Largest first",L"Oldest first",L"Newest first"})
            order.Items().Append(box_value(hstring(s)));
        order.SelectedIndex(int(std::find(std::begin(sorts),std::end(sorts),p.sort)-std::begin(sorts)));
        add(content,order);
        auto min=field(L"Minimum bytes",p.minSize,18),max=field(L"Maximum bytes",p.maxSize,18);
        add(content,min); add(content,max);
        auto from=field(L"Modified from (YYYY-MM-DD)",p.fromDay,10),to=field(L"Modified through (YYYY-MM-DD)",p.toDay,10);
        add(content,from); add(content,to);
        auto stamp=[](str day,bool end,str& result) {
            if (day.empty()) { result.clear(); return true; }
            unsigned y,m,d; wchar_t extra;
            if (swscanf_s(day.c_str(),L"%4u-%2u-%2u%c",&y,&m,&d,&extra,1)!=3 || y<1970 || y>9999 || m<1 || m>12 || d<1 || d>31) return false;
            SYSTEMTIME local{}; local.wYear=WORD(y); local.wMonth=WORD(m); local.wDay=WORD(d);
            if (end) { local.wHour=23; local.wMinute=59; local.wSecond=59; local.wMilliseconds=999; }
            SYSTEMTIME utc; FILETIME f;
            if (!TzSpecificLocalTimeToSystemTime(nullptr,&local,&utc) || !SystemTimeToFileTime(&utc,&f)) return false;
            ULARGE_INTEGER i; i.LowPart=f.dwLowDateTime;i.HighPart=f.dwHighDateTime;
            result=std::to_wstring((i.QuadPart-116444736000000000ULL)/10000);
            return true;
        };
        ask(root,L"Filter files",content,L"Apply",[this,&p,min,max,order,from,to,stamp]{
            str lo(min.Text()),hi(max.Text()),first,last;
            if (lo.find_first_not_of(L"0123456789")!=str::npos || hi.find_first_not_of(L"0123456789")!=str::npos ||
                (!lo.empty()&&!hi.empty()&&_wtoll(lo.c_str())>_wtoll(hi.c_str())) ||
                !stamp(str(from.Text()),false,first) || !stamp(str(to.Text()),true,last)) {
                error(L"Enter a valid size range and dates in YYYY-MM-DD format."); return;
            }
            static wchar_t const* keys[]={L"",L"sizeAsc",L"sizeDesc",L"dateAsc",L"dateDesc"};
            p.sort=keys[order.SelectedIndex()];
            p.minSize=lo;p.maxSize=hi;p.minDate=first;p.maxDate=last;
            p.fromDay=from.Text();p.toDay=to.Text();
            browse(p,p.directory);
        });
    }

    void setup(Pane& p,bool host,bool windows)
    {
        p.host=host;p.windows=windows;
        auto bar=grid({}, {-1,0,0,0},4);
        add(bar,label(host?L"This computer":L"Guest",18,true));
        add(bar,tool(L"Parent folder",L"\uE74A",[this,&p]{ browse(p,parentOf(p.directory,p.windows),0,false); }),0,1);
        add(bar,tool(L"Refresh folder",L"\uE72C",[this,&p]{ browse(p,p.directory); }),0,2);
        add(bar,tool(L"Filter and sort",L"\uE71C",[this,&p]{ filters(p); }),0,3);
        add(p.view,bar);
        auto address=grid({}, {-1,0},4);
        p.path.PlaceholderText(L"Folder path");
        name(p.path,host?L"Host path":L"Guest path");
        auto go=[this,&p]{ browse(p,str(p.path.Text()),0,false); };
        add(address,p.path); add(address,tool(L"Go to folder",L"\uE72A",go),0,1);
        add(p.view,address,1);
        p.search.PlaceholderText(L"Search this folder");
        name(p.search,L"Search this folder");
        add(p.view,p.search,2);
        p.path.KeyDown([go](auto&&,auto&& e){ if(e.Key()==winrt::Windows::System::VirtualKey::Enter) { e.Handled(true);go(); } });
        p.search.KeyDown([this,&p](auto&&,auto&& e){
            if (e.Key()==winrt::Windows::System::VirtualKey::Enter) { e.Handled(true);browse(p,p.directory); }
        });
        p.list.SelectionMode(ListViewSelectionMode::Extended);
        name(p.list,host?L"Host files":L"Guest files");
        p.list.SelectionChanged([this](auto&&,auto&&){ controls(); });
        auto open=[this,&p]{
            if (auto row=p.list.SelectedItem()) {
                auto e=row.as<ListViewItem>().Tag().as<J>();
                if (get(e,L"type")==L"directory" && !flag(e,L"symbolicLink")) {
                    str path=p.directory;
                    if (!path.empty() && path.back()!=L'/' && path.back()!=L'\\') path+=p.windows?L'\\':L'/';
                    p.search.Text(L"");
                    browse(p,path+get(e,L"name"));
                }
            }
        };
        p.list.DoubleTapped([open](auto&&,auto&&){ open(); });
        p.list.KeyDown([open](auto&&,auto&& e){ if (e.Key()==winrt::Windows::System::VirtualKey::Enter) { e.Handled(true); open(); } });
        p.list.CanDragItems(true);
        p.list.AllowDrop(true);
        using winrt::Windows::ApplicationModel::DataTransfer::DataPackageOperation;
        p.list.DragItemsStarting([this,&p](auto&&,DragItemsStartingEventArgs const& e){
            if (!p.transfer.IsEnabled()) e.Cancel(true);
            else { drag=&p; e.Data().RequestedOperation(DataPackageOperation::Copy); e.Data().SetText(L"App Sandbox"); }
        });
        p.list.DragItemsCompleted([this](auto&&,auto&&){ drag=nullptr; });
        p.list.DragOver([this,&p](auto&&,DragEventArgs const& e){
            if (drag && drag!=&p && drag->transfer.IsEnabled()) { e.AcceptedOperation(DataPackageOperation::Copy); e.Handled(true); }
        });
        p.list.Drop([this,&p](auto&&,DragEventArgs const& e){
            if (drag && drag!=&p) { e.Handled(true); transfer(*drag); }
            drag=nullptr;
        });
        add(p.view,p.list,3);
        auto foot=grid({0,0},{-1,0},4);
        p.transfer=button(host?L"Send to guest":L"Copy to host",[this,&p]{ transfer(p); },host?L"\uE72A":L"\uE72B");
        p.more=button(L"Load more",[this,&p]{ if (p.next>=0) browse(p,p.directory,p.next); });
        add(foot,p.hint);add(foot,p.more,0,1);add(foot,p.transfer,1);
        add(p.view,foot,4);
    }

    Files(HWND parent,wchar_t const* vmName,wchar_t const* os)
    {
        hwnd=auxiliary(parent,str(vmName)+L" — File transfer",1120,740,780);
        inbox->window=hwnd;
        root.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
        root.Padding({20,16,20,16});
        auto heading=grid({}, {-1,0});
        add(heading,label(L"File transfer",26,true));
        CheckBox toggle;
        toggle.Content(box_value(L"Show hidden files"));
        toggle.Click([this](auto&& sender,auto&&){
            hidden=sender.template as<CheckBox>().IsChecked().Value();
            for (auto& p:panes) browse(p,p.directory);
        });
        add(heading,toggle,0,1);
        add(root,heading);
        notice.Severity(InfoBarSeverity::Error);
        add(root,notice,1);
        auto pair=grid({}, {-1,-1});
        setup(panes[0],true,true);setup(panes[1],false,_wcsicmp(os,L"Windows")==0);
        add(pair,card(panes[0].view,12));
        add(pair,card(panes[1].view,12),0,1);
        add(root,pair,2);
        auto description=stack(true,16);
        add(description,label(L"Transfer history",16,true));add(description,summary);
        history.Header(description);
        history.HorizontalAlignment(HorizontalAlignment::Stretch);
        history.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        auto historyView=grid({0,-1});
        historyView.MaxHeight(210);
        add(historyView,button(L"Clear finished transfers",[this]{
            call(L"file_transfer_clear",J(),[this](DWORD code,J){
                if (code) error(str(to_hstring(viewer_file_error(code))));
                historySignature.clear(); refreshHistory();
            });
        }));
        add(historyView,scroll(historyRows),1);
        history.Content(historyView);
        add(root,history,3);
        island=std::make_unique<Island>(hwnd,root);
        check_bool(SetWindowSubclass(hwnd,proc,2,reinterpret_cast<DWORD_PTR>(this)));
        controls();
    }
    void show()
    {
        ShowWindow(hwnd,IsIconic(hwnd)?SW_RESTORE:SW_SHOW);
        SetForegroundWindow(hwnd);
        SetTimer(hwnd,poll,1000,nullptr);
        refreshHistory();
        for (auto& p:panes) browse(p,p.directory);
    }
    ~Files()
    {
        {
            std::lock_guard guard(inbox->lock);
            inbox->window=nullptr;
        }
        MSG msg;
        while (PeekMessageW(&msg,hwnd,fileResponse,fileResponse,PM_REMOVE)) delete reinterpret_cast<Work*>(msg.lParam);
        RemoveWindowSubclass(hwnd,proc,2);
        island.reset();
        DestroyWindow(hwnd);
    }
    static LRESULT CALLBACK proc(HWND hwnd,UINT m,WPARAM w,LPARAM l,UINT_PTR,DWORD_PTR ref)
    {
        auto& self=*reinterpret_cast<Files*>(ref);
        try {
            if (m==fileResponse) { self.receive(std::unique_ptr<Work>(reinterpret_cast<Work*>(l))); return 0; }
            if (m==WM_CLOSE) { KillTimer(hwnd,poll);ShowWindow(hwnd,SW_HIDE);return 0; }
            if (m==WM_TIMER && w==poll) {
                self.refreshHistory();
                if (++self.ticks%3==0 && !self.active && !self.drag) {
                    for (auto& p:self.panes) if (!p.list.SelectedItems().Size() && p.list.Items().Size()<=256)
                        self.browse(p,p.directory,0,false,true);
                }
                return 0;
            }
        } catch (...) { report_error(hwnd); }
        return DefSubclassProc(hwnd,m,w,l);
    }
};
std::unique_ptr<Files> files;
}
}

BOOL viewer_show_files(HWND viewer,const wchar_t *vmName,const wchar_t *os)
{
    try {
        if (!asb::files) asb::files=std::make_unique<asb::Files>(viewer,vmName,os);
        asb::files->show();
        return TRUE;
    } catch (...) { asb::report_error(viewer); return FALSE; }
}
void viewer_files_close() { asb::files.reset(); }
