#include "winui_controls.h"
#include <map>
#include <climits>

namespace asb {
namespace {
constexpr wchar_t const* networkNames[] = {L"None",L"NAT",L"External",L"Internal"};

str trim(str value)
{
    auto first = value.find_first_not_of(L" \r\n\t");
    if (first==str::npos) return {};
    return value.substr(first,value.find_last_not_of(L" \r\n\t")-first+1);
}
str read(TextBox const& box) { return trim(str(box.Text())); }
J find(JsonArray const& array,str const& id)
{
    for (auto entry : array) {
        auto obj = entry.GetObject();
        if (get(obj,L"id")==id) return obj;
    }
    return nullptr;
}
J command(wchar_t const* action, J const& vm = nullptr)
{
    J msg;
    put(msg,L"action",action);
    if (vm) put(msg,flag(vm,L"isTemplate")?L"templateId":L"vmId",get(vm,L"id"));
    return msg;
}
void send(J const& msg) { manager_command(msg.Stringify().c_str()); }
bool building(J const& vm) { return flag(vm,L"starting") || flag(vm,L"buildingVhdx"); }
bool offline(J const& vm)
{ return vm && !building(vm) && !flag(vm,L"running") && !flag(vm,L"hostDiskMounted"); }
str status(J const& vm)
{
    if (flag(vm,L"starting")) return L"Starting";
    if (flag(vm,L"buildingVhdx"))
        return flag(vm,L"vhdxStaging") ? L"Staging files" : L"Building disk · "+num(number(vm,L"vhdxProgress"))+L"%";
    if (flag(vm,L"running")) {
        if (flag(vm,L"shuttingDown")) return L"Shutting down";
        if (flag(vm,L"isTemplate")) return L"Building template";
        return flag(vm,L"installComplete") ? L"Running" : L"Installing";
    }
    return flag(vm,L"hostDiskMounted")? L"Mounted on host" : L"Stopped";
}
str memory(int mb)
{
    wchar_t buf[40];
    swprintf_s(buf,L"%.1f GB",mb/1024.);
    return buf;
}
void option(ComboBox const& box,str const& title,str const& value = {})
{
    ComboBoxItem item;
    item.Content(box_value(hstring(title)));
    item.Tag(box_value(hstring(value)));
    box.Items().Append(item);
}
ComboBox choice(wchar_t const* title,std::initializer_list<wchar_t const*> options = {})
{
    ComboBox box;
    box.Header(box_value(hstring(title)));
    box.HorizontalAlignment(HorizontalAlignment::Stretch);
    for (auto s : options) option(box,s);
    if (options.size()) box.SelectedIndex(0);
    return box;
}
str value(ComboBox const& box)
{
    auto i = box.SelectedItem();
    return i ? str(unbox_value<hstring>(i.as<ComboBoxItem>().Tag())) : L"";
}
bool select(ComboBox const& box,str const& id)
{
    for (auto i : box.Items()) {
        if (unbox_value<hstring>(i.as<ComboBoxItem>().Tag())==id) {
            box.SelectedItem(i);
            return true;
        }
    }
    return false;
}
CheckBox check(wchar_t const* title)
{
    CheckBox box;
    box.Content(box_value(hstring(title)));
    return box;
}
bool checked(CheckBox const& box) { return box.IsChecked().Value(); }
int whole(TextBox const& box)
{
    str v = read(box);
    if (v.empty() || v.find_first_not_of(L"0123456789")!=str::npos) return -1;
    auto n = _wtoll(v.c_str());
    return n>INT_MAX? -1 : int(n);
}

struct Config {
    J original{nullptr};
    bool buildTemplate=false, succeeded=false;
    int minDisk=64, spaceRequest=0, freeSpace=-1;
    ComboBox os=choice(L"Guest OS",{L"Windows 11",L"Ubuntu 26.04 LTS"});
    ComboBox source=choice(L"Install from",{L"ISO image"});
    ComboBox diskKind=choice(L"Storage",{L"Virtual disk (VHDX)",L"Physical disk"});
    ComboBox physical=choice(L"Offline disk");
    ComboBox gpu=choice(L"Graphics",{L"None",L"Default GPU"});
    ComboBox edid=choice(L"Display EDID",{L"Built-in"});
    ComboBox net=choice(L"Network"), adapter=choice(L"Adapter or switch",{L"Automatic"});
    TextBox vmName=field(L"Name",L"",63), iso=field(L"ISO image",L"",MAX_PATH-1);
    TextBox folder=field(L"Disk folder",L"",MAX_PATH-1), disk=field(L"Disk (GB)",L"64",10);
    TextBox cpu=field(L"CPU cores",L"",10), ram=field(L"Memory (MB)",L"",10);
    TextBox user=field(L"Username",L"user",32);
    PasswordBox password,repeat;
    CheckBox ssh=check(L"Enable SSH server"),key=check(L"Deploy SSH key"),test=check(L"Enable test mode");
    StackPanel storage=stack(),physicalPanel=stack();
    Grid sourcePath=grid({}, {-1,0});
    TextBlock freeLabel=muted(L""),diskNote=muted(L"");
    Button writable;
    JsonArray disks;
    DispatcherTimer debounce;
    bool windows() const { return os.SelectedIndex()==0; }
    bool direct() const { return !original && windows() && diskKind.SelectedIndex()==1; }
    ~Config() { debounce.Stop(); }
};

enum class View { Machines, Templates, Activity, Form, Disks };
struct Manager {
    NavigationView nav;
    Grid shell=grid({0,0,-1},{},16);
    Grid header=grid({}, {-1,0});
    StackPanel buttons=stack(true);
    TextBlock title=label(L"Sandboxes",28,true);
    InfoBar notice;
    ContentControl body;
    Log log;
    std::unique_ptr<Island> island;
    View section=View::Machines, view=View::Machines;
    J host{nullptr}, network{nullptr};
    JsonArray machines, templates;
    bool ready=false, reboot=false, enabling=false, editOK=false;
    int requestId=0;
    ProgressBar progress{nullptr};
    StackPanel library{nullptr};
    Grid metrics{nullptr};
    std::map<str,std::pair<hstring,Border>> rows;
    str snapshotsId;
    hstring snapshotState;
    std::unique_ptr<Config> config;

    explicit Manager(HWND hwnd)
    {
        nav.IsSettingsVisible(false);
        nav.OpenPaneLength(204);
        nav.ExpandedModeThresholdWidth(990);
        nav.PaneTitle(L"App Sandbox");
        nav.Background(brush(L"ApplicationPageBackgroundThemeBrush"));
        auto entry=[&](wchar_t const* glyph,wchar_t const* caption,View page){
            NavigationViewItem item;
            item.Content(box_value(hstring(caption)));
            item.Icon(icon(glyph));
            item.Tag(box_value(int(page)));
            nav.MenuItems().Append(item);
        };
        entry(L"\uE7F4",L"Sandboxes",View::Machines);
        entry(L"\uE8C8",L"Templates",View::Templates);
        entry(L"\uE9D2",L"Activity log",View::Activity);
        nav.SelectedItem(nav.MenuItems().GetAt(0));
        nav.BackRequested([this](auto&&,auto&&){ home(section); });
        nav.ItemInvoked([this](auto&&,NavigationViewItemInvokedEventArgs const& e){
            auto item=e.InvokedItemContainer();
            if (item) home(View(unbox_value<int>(item.Tag())));
        });
        shell.Padding({28,24,28,24});
        shell.MaxWidth(1250);
        title.MaxLines(2);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        add(header,title);
        add(header,buttons,0,1);
        add(shell,header);
        notice.IsOpen(false);
        notice.Severity(InfoBarSeverity::Error);
        add(shell,notice,1);
        body.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        body.VerticalContentAlignment(VerticalAlignment::Stretch);
        add(shell,body,2);
        nav.Content(shell);
        body.Content(muted(L"Checking Windows features…"));
        island=std::make_unique<Island>(hwnd,nav);
    }

    void error(str const& message)
    {
        if (message.empty()) return;
        notice.Message(message);
        notice.IsOpen(true);
    }
    void page(View next,str const& heading)
    {
        view=next;
        nav.IsBackEnabled(next==View::Form || next==View::Disks);
        title.Text(heading);
        buttons.Children().Clear();
        body.Content(nullptr);
        rows.clear();
        library=nullptr;
        progress=nullptr;
        config.reset();
        snapshotState.clear();
    }
    void home(View next)
    {
        section=next;
        nav.SelectedItem(nav.MenuItems().GetAt(uint32_t(next)));
        if (next==View::Activity) {
            page(next,L"Activity log");
            body.Content(log.view);
            return;
        }
        bool tpl=next==View::Templates;
        page(next,tpl?L"Templates":L"Sandboxes");
        if (!ready) { prerequisites(); return; }
        add(buttons,tool(L"Refresh",L"\uE72C",[]{ send(command(L"getState")); }));
        add(buttons,button(tpl?L"Build template":L"New sandbox",[this,tpl]{ form(nullptr,tpl); },L"\uE710",true));
        auto content=stack(false,16);
        metrics=grid({}, {-1,-1,-1});
        if (!tpl) add(content,metrics);
        library=stack(false,8);
        add(content,library);
        body.Content(scroll(content));
        refresh();
    }
    void prerequisites()
    {
        auto s=stack(false,16);
        add(s,label(reboot?L"Restart Windows to finish setup":L"Enable Virtual Machine Platform",20,true));
        add(s,muted(reboot ? L"Save your work before restarting, then reopen App Sandbox." :
            L"App Sandbox needs this Windows feature to run virtual machines. A restart may be required."));
        if (enabling) {
            progress=ProgressBar();
            progress.IsIndeterminate(true);
            add(s,progress);
        } else if (reboot) {
            add(s,button(L"Restart now",[this]{
                confirm(shell,L"Restart Windows?",L"Save any open files before restarting.",L"Restart",
                        []{ send(command(L"enableFeatureReboot")); });
            },nullptr,true));
        } else add(s,button(L"Enable feature",[this]{
            enabling=true;
            prerequisites();
            send(command(L"enableFeature"));
        },nullptr,true));
        body.Content(scroll(card(s,24)));
    }

    void summary()
    {
        if (view!=View::Machines || !metrics || !host) return;
        metrics.Children().Clear();
        auto metric=[&](int col,str const& heading,str const& val,str const& sub){
            auto s=stack(false,4);
            add(s,muted(heading));
            add(s,label(val,21,true));
            add(s,muted(sub,12));
            add(metrics,card(s),0,col);
        };
        metric(0,L"CPU assigned",num(number(host,L"vmCores"))+L" cores",
               num(number(host,L"hostCores"))+L" host cores");
        metric(1,L"Memory assigned",memory(number(host,L"vmRamMb")),
               memory(number(host,L"hostRamMb"))+L" on host");
        int gb=number(host,L"freeGb",-1);
        metric(2,L"Disk space available",gb<0?L"Unavailable":num(gb)+L" GB",
               num(number(host,L"vmHddGb"))+L" GB provisioned");
        tip(metrics.Children().GetAt(2),get(host,L"defaultDiskDirectory"));
    }
    Border vmRow(J vm,bool reusable)
    {
        str id=get(vm,L"id"), caption=get(vm,L"name");
        bool tpl=reusable || flag(vm,L"isTemplate"), running=flag(vm,L"running"), busy=building(vm);
        auto row=grid({}, {36,-1,0,0});
        auto glyph=icon(tpl?L"\uE8C8":L"\uE7F4",24);
        if (running || busy) glyph.Foreground(brush(L"AccentTextFillColorPrimaryBrush"));
        add(row,glyph);
        auto details=stack(false,4);
        add(details,label(caption,18,true));
        auto state=reusable ? str(L"Ready") : status(vm);
        if (running && !tpl) state+=flag(vm,L"agentOnline")?L"  ·  Agent online":L"  ·  Agent offline";
        auto info=label(get(vm,L"osName")+L"  ·  "+state);
        tip(info,L"Agent version  "+get(vm,L"agentVersion"));
        add(details,info);
        str specs=num(number(vm,L"hddGb"))+(flag(vm,L"physicalDisk")?L" GB physical":L" GB virtual");
        if (!reusable) {
            auto gpu=get(vm,L"gpuName");
            if (gpu.empty()) gpu=number(vm,L"gpuMode")?L"Default GPU":L"No GPU";
            specs=num(number(vm,L"cpuCores"))+L" cores  ·  "+memory(number(vm,L"ramMb"))+
                  L" RAM  ·  "+specs+L"  ·  "+gpu+L"  ·  "+
                  networkNames[std::clamp(number(vm,L"networkMode"),0,3)];
        }
        auto summaryLine=muted(specs);
        tip(summaryLine,get(vm,L"diskDirectory")+L"\n"+get(vm,L"netAdapter"));
        add(details,summaryLine);
        if (busy || (running && (!flag(vm,L"installComplete") || tpl))) {
            ProgressBar p;
            if (flag(vm,L"buildingVhdx") && !flag(vm,L"vhdxStaging")) p.Value(number(vm,L"vhdxProgress"));
            else p.IsIndeterminate(true);
            add(details,p);
        }
        add(row,details,0,1);
        auto action=button(reusable?L"Use template":running?L"Connect":L"Start",[this,vm,reusable,running,id]{
            if (reusable) form(nullptr,false,id);
            else send(command(running?L"connectIddVm":L"startVm",vm));
        },reusable?L"\uE710":running?L"\uE7F4":L"\uE768");
        action.IsEnabled(!busy && !flag(vm,L"hostDiskMounted") && !flag(vm,L"shuttingDown"));
        add(row,action,0,2);
        MenuFlyout menu;
        if (!tpl) {
            menuItem(menu,L"Edit sandbox",[this,id]{ auto v=find(machines,id); if (offline(v)) form(v,false); },
                     offline(vm)&&flag(vm,L"installComplete"));
            menuItem(menu,L"Snapshots and branches",[this,id]{ snapshots(id); },!flag(vm,L"physicalDisk"));
            bool mounted=flag(vm,L"hostDiskMounted");
            menuItem(menu,mounted?L"Unmount disk from host":L"Mount disk on host",
                     [vm,mounted]{ send(command(mounted?L"unmountVmDisk":L"mountVmDisk",vm)); },!running&&!busy);
            if (flag(vm,L"sshEnabled")) {
                int ssh=number(vm,L"sshState");
                str hint = ssh==1?L"Installing":ssh==3?L"Install failed":ssh==4?L"Key deployed":
                           ssh==2?L"Ready":L"Waiting for agent";
                auto i=menuItem(menu,L"SSH terminal · "+hint,[vm]{ send(command(L"sshConnect",vm)); },
                               running&&!busy&&(ssh==2||ssh==4));
                tip(i,L"localhost:"+num(number(vm,L"sshPort")));
            }
            menu.Items().Append(MenuFlyoutSeparator());
        }
        if (!reusable) {
            menuItem(menu,L"Shut down",[vm]{ send(command(L"shutdownVm",vm)); },
                     running&&!busy&&!flag(vm,L"shuttingDown"));
            if (!tpl) menuItem(menu,L"Force stop…",[vm]{
                auto msg=command(L"stopVm",vm); put(msg,L"checkOnly",true); send(msg);
            },running&&!busy);
        }
        menuItem(menu,tpl&&!reusable?L"Cancel build…":L"Delete…",[this,vm,id,tpl,reusable,caption]{
            str message=tpl?(reusable?L"Delete this reusable template?":L"This cancels the build and deletes the incomplete template."):
                flag(vm,L"physicalDisk")?L"The physical disk will be released. Data on it will be preserved.":
                L"This permanently deletes the sandbox, its virtual disk and all snapshots.";
            confirm(shell,L"Delete "+caption+L"?",message,L"Delete",[vm,id,tpl]{
                auto msg=command(tpl?L"deleteTemplate":L"deleteVm");
                put(msg,tpl?L"templateId":L"vmId",id);
                send(msg);
            });
        },!busy&&!flag(vm,L"hostDiskMounted"));
        auto more=tool(L"Actions for "+caption,L"\uE712");
        more.Flyout(menu);
        row.ContextFlyout(menu);
        add(row,more,0,3);
        return card(row);
    }

    void refresh()
    {
        if (view==View::Disks) { snapshots(snapshotsId); return; }
        if (!library || !ready) return;
        summary();
        bool tpl=view==View::Templates;
        decltype(rows) updated;
        std::vector<Border> ordered;
        auto append=[&](J vm,bool reusable){
            auto id=get(vm,L"id");
            if (updated.contains(id)) return;
            auto data=vm.Stringify();
            auto old=rows.find(id);
            auto row=(old!=rows.end() && old->second.first==data)? old->second.second:vmRow(vm,reusable);
            ordered.push_back(row);
            updated.emplace(id,std::make_pair(data,row));
        };
        for (auto v:machines) if (flag(v.GetObject(),L"isTemplate")==tpl) append(v.GetObject(),false);
        if (tpl) for (auto t:templates) append(t.GetObject(),true);
        rows=std::move(updated);
        auto children=library.Children();
        if (ordered.empty()) {
            children.Clear();
            auto empty=stack(false,12);
            empty.HorizontalAlignment(HorizontalAlignment::Center);
            auto symbol=icon(tpl?L"\uE8C8":L"\uE7F4",38);
            symbol.Foreground(brush(L"AccentTextFillColorPrimaryBrush"));
            add(empty,symbol);
            auto heading=label(tpl?L"No templates yet":L"No sandboxes yet",20,true);
            heading.TextAlignment(TextAlignment::Center);
            add(empty,heading);
            auto desc=muted(tpl?L"Build a Windows template to reuse the same installation.":
                                 L"Create a sandbox from an ISO image or a saved template.");
            desc.TextAlignment(TextAlignment::Center);
            add(empty,desc);
            add(library,card(empty,42));
            return;
        }
        // Keep unchanged cards (and their focus) across background updates.
        for (uint32_t i=0;i<ordered.size();++i) {
            uint32_t at;
            if (children.IndexOf(ordered[i],at)) {
                if (at==i) continue;
                children.RemoveAt(at);
            }
            children.InsertAt(i,ordered[i]);
        }
        while (children.Size()>ordered.size()) children.RemoveAtEnd();
    }

    void form(J vm,bool build,str templateId={})
    {
        page(View::Form,vm?L"Edit sandbox":build?L"Build template":L"New sandbox");
        notice.IsOpen(false);
        config=std::make_unique<Config>();
        auto& c=*config;
        c.original=vm;
        c.buildTemplate=build;
        add(buttons,button(L"Cancel",[this]{ home(section); }));
        add(buttons,button(vm?L"Save changes":build?L"Build":L"Create",[this]{ save(); },nullptr,true));
        auto content=stack(false,12);
        content.Padding({0,0,8,4});
        auto group=[&](wchar_t const* heading){
            auto part=stack(false,12);
            add(part,label(heading,17,true));
            add(content,card(part));
            return part;
        };
        auto pair=[](StackPanel const& part,FrameworkElement const& a,FrameworkElement const& b){
            auto row=grid({}, {-1,-1});
            add(row,a); add(row,b,0,1); add(part,row);
        };
        auto basic=group(L"Guest");
        pair(basic,c.vmName,c.os);
        c.os.SelectedIndex(get(vm,L"osType")==L"ubuntu2604lts"?1:0);
        c.os.IsEnabled(!vm&&!build);
        c.vmName.Text(get(vm,L"name"));
        c.vmName.PlaceholderText(L"Sandbox name");
        if (!vm) {
            for (auto t:templates) {
                auto obj=t.GetObject();
                if (get(obj,L"osType")==L"windows11") option(c.source,get(obj,L"name"),get(obj,L"id"));
            }
            select(c.source,templateId);
            add(basic,c.source);
            add(c.sourcePath,c.iso);
            auto browse=button(L"Browse…",[]{ send(command(L"browseImage")); });
            browse.VerticalAlignment(VerticalAlignment::Bottom);
            add(c.sourcePath,browse,0,1);
            add(basic,c.sourcePath);
        }

        auto storage=group(L"Disk");
        add(storage,c.diskKind);
        add(storage,c.storage);
        add(c.storage,c.disk);
        add(c.storage,c.diskNote);
        if (vm) {
            c.minDisk=number(vm,L"hddGb");
            c.disk.Text(num(c.minDisk));
            str reason=flag(vm,L"physicalDisk")?L"Physical disks have a fixed capacity.":
                flag(vm,L"hasSnapshots")?L"Disks with snapshots or branches cannot grow.":
                get(vm,L"diskResizeAgentError");
            c.disk.IsEnabled(reason.empty());
            c.diskNote.Text(reason.empty()?L"You can increase the disk size. It cannot be reduced.":reason);
            add(c.storage,muted(get(vm,L"diskDirectory")));
        } else {
            c.folder.PlaceholderText(get(host,L"defaultDiskDirectory"));
            auto path=grid({}, {-1,0});
            add(path,c.folder);
            auto browse=button(L"Browse…",[this]{
                auto msg=command(L"browseDiskDirectory");
                put(msg,L"path",read(config->folder));
                send(msg);
            });
            browse.VerticalAlignment(VerticalAlignment::Bottom);
            add(path,browse,0,1);
            add(c.storage,path);
            add(c.storage,c.freeLabel);
            c.debounce.Interval(std::chrono::milliseconds(350));
            c.debounce.Tick([this](auto&&,auto&&){ if(config) { config->debounce.Stop(); checkSpace(); } });
            c.folder.TextChanged([this](auto&&,auto&&){
                if (!config) return;
                config->spaceRequest=0;
                config->freeSpace=-1;
                config->freeLabel.Text(L"Checking disk folder…");
                config->debounce.Stop(); config->debounce.Start();
            });
            add(storage,c.physicalPanel);
            add(c.physicalPanel,c.physical);
            add(c.physicalPanel,muted(L"Choose an offline disk of at least 64 GB. Installation erases all data on the selected disk."));
            auto tools=stack(true);
            add(tools,button(L"Refresh disks",[this]{ disks(); },L"\uE72C"));
            c.writable=button(L"Make writable…",[this]{
                str id=value(config->physical);
                auto target=find(config->disks,id);
                if (!target) return;
                confirm(shell,L"Make disk writable?",L"Remove write protection from "+diskLabel(target)+L"?",
                        L"Make writable",[this,id]{ if(config && value(config->physical)==id) disks(id); });
            });
            add(tools,c.writable);
            add(c.physicalPanel,tools);
            c.physical.SelectionChanged([this](auto&&,auto&&){
                if (config) config->writable.IsEnabled(flag(find(config->disks,value(config->physical)),L"readOnly"));
            });
        }

        auto resources=group(L"Resources");
        int ram=std::clamp(number(host,L"hostRamMb")/2,4096,12288);
        c.ram.Text(num(number(vm,L"ramMb",ram-ram%2)));
        c.cpu.Text(num(number(vm,L"cpuCores",std::clamp(number(host,L"hostCores")/2,1,8))));
        pair(resources,c.cpu,c.ram);
        for (auto item:items(host,L"gpus")) {
            auto g=item.GetObject();
            str location=get(g,L"location");
            if (!get(g,L"id").empty())
                option(c.gpu,get(g,L"name")+(location.empty()?L"":L" · "+location),get(g,L"id"));
        }
        c.gpu.SelectedIndex(number(vm,L"gpuMode",1)?1:0);
        if (!get(vm,L"gpuId").empty() && !select(c.gpu,get(vm,L"gpuId"))) {
            option(c.gpu,get(vm,L"gpuName")+L" (unavailable)",get(vm,L"gpuId"));
            select(c.gpu,get(vm,L"gpuId"));
        }
        if (!vm) pair(resources,c.gpu,c.edid);
        else add(resources,c.gpu);
        for (auto mode:networkNames) option(c.net,mode);
        c.net.SelectedIndex(std::clamp(number(vm,L"networkMode",1),0,3));
        pair(resources,c.net,c.adapter);
        send(command(L"getAdapters"));
        for (auto item:items(network,L"adapters")) {
            str adapter(item.GetString());
            option(c.adapter,adapter,adapter);
        }
        for (auto item:items(network,L"externalSwitches"))
            option(c.adapter,get(item.GetObject(),L"name"),get(item.GetObject(),L"netAdapter"));
        if (vm && !select(c.adapter,get(vm,L"netAdapter"))) {
            option(c.adapter,get(vm,L"netAdapter")+L" (unavailable)",get(vm,L"netAdapter"));
            select(c.adapter,get(vm,L"netAdapter"));
        } else if (!vm) c.adapter.SelectedIndex(std::clamp(number(network,L"defaultAdapter"),0,int(c.adapter.Items().Size()-1)));
        c.adapter.IsEnabled(c.net.SelectedIndex()==2);
        c.net.SelectionChanged([this](auto&&,auto&&){ if(config) config->adapter.IsEnabled(config->net.SelectedIndex()==2); });
        if (!vm) {
            auto account=group(L"Administrator account");
            add(account,c.user);
            c.password.Header(box_value(L"Password"));
            c.repeat.Header(box_value(L"Confirm password"));
            c.password.MaxLength(255);
            c.repeat.MaxLength(255);
            pair(account,c.password,c.repeat);
            auto access=group(L"Guest options");
            add(access,c.ssh); add(access,c.key); add(access,c.test);
            c.key.IsEnabled(false);
            tip(c.test,L"Disable Secure Boot and enable test-signed drivers.");
            c.ssh.Click([this](auto&&,auto&&){
                config->key.IsEnabled(checked(config->ssh));
                if (!checked(config->ssh)) config->key.IsChecked(false);
            });
            c.os.SelectionChanged([this](auto&&,auto&&){
                if (config) { config->diskKind.SelectedIndex(0); config->source.SelectedIndex(0); updateSource(); }
            });
            c.source.SelectionChanged([this](auto&&,auto&&){ if (config) updateSource(); });
            c.diskKind.SelectionChanged([this](auto&&,auto&&){
                if (config) { updateSource(); if(config->direct()) disks(); }
            });
            send(command(L"getEdidSources"));
            checkSpace();
        }
        updateSource();
        body.Content(scroll(content));
        c.vmName.Focus(FocusState::Programmatic);
    }

    void updateSource()
    {
        auto& c=*config;
        visible(c.diskKind,!c.original&&c.windows()&&!c.buildTemplate);
        if (c.original) return;
        bool templatesAllowed=c.windows()&&!c.buildTemplate&&!c.direct();
        visible(c.source,templatesAllowed && c.source.Items().Size()>1);
        if (!templatesAllowed && c.source.SelectedIndex()!=0) c.source.SelectedIndex(0);
        visible(c.test,c.windows());
        visible(c.sourcePath,value(c.source).empty());
        visible(c.storage,!c.direct());
        visible(c.physicalPanel,c.direct());
        int size=std::max(c.windows()?64:40,number(find(templates,value(c.source)),L"hddGb"));
        if (whole(c.disk)==c.minDisk || whole(c.disk)<size) c.disk.Text(num(size));
        c.minDisk=size;
        c.diskNote.Text(L"Minimum disk size  ·  "+num(size)+L" GB");
    }
    void checkSpace()
    {
        auto& c=*config;
        auto msg=command(L"getDiskSpace");
        put(msg,L"requestId",c.spaceRequest=++requestId);
        put(msg,L"path",read(c.folder));
        c.freeLabel.Text(L"Checking disk folder…");
        send(msg);
    }
    str diskLabel(J const& disk)
    {
        return L"Disk "+num(number(disk,L"number"))+L" · "+get(disk,L"name")+L" · "+num(number(disk,L"sizeGb"))+L" GB";
    }
    void disks(str const& writable={})
    {
        auto msg=command(writable.empty()?L"getPhysicalDisks":L"makePhysicalDiskWritable");
        put(msg,L"requestId",++requestId);
        if (!writable.empty()) put(msg,L"physicalDiskId",writable);
        send(msg);
    }

    void save()
    {
        auto& c=*config;
        notice.IsOpen(false);
        auto vm=c.original;
        auto n=read(c.vmName);
        if (n.empty() || n.size()>(c.windows()?15u:63u) ||
            n.front()==L'-' || n.back()==L'-' || n.find_first_not_of(L"0123456789")==str::npos ||
            n.find_first_not_of(c.windows()?L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-":
                                            L"abcdefghijklmnopqrstuvwxyz0123456789-")!=str::npos) {
            error(c.windows()?L"Use up to 15 letters, numbers and interior hyphens. Include a letter.":
                               L"Use up to 63 lowercase letters, numbers and interior hyphens. Include a letter.");
            return;
        }
        for (auto collection : {machines,templates}) for (auto e:collection) {
            auto other=e.GetObject();
            if (get(other,L"id")!=get(vm,L"id") && !_wcsicmp(n.c_str(),get(other,L"name").c_str())) {
                error(L"This name is already in use."); return;
            }
        }
        int ram=whole(c.ram),cores=whole(c.cpu),gb=whole(c.disk);
        if (cores<1 || ram<4096 || ram%2 || (!c.direct()&&gb<c.minDisk)) {
            error(L"Use at least one CPU core, an even memory size of at least 4096 MB and at least "+num(c.minDisk)+L" GB of disk space.");
            return;
        }
        int gpu=c.gpu.SelectedIndex()==0?0:1,net=c.net.SelectedIndex();
        str adapter=net==2?value(c.adapter):L"";
        if (vm) {
            vm=find(machines,get(vm,L"id"));
            if (!offline(vm)) { error(L"Stop the sandbox and unmount its disk before saving changes."); return; }
            auto edit=[&](wchar_t const* key,str const& val){
                auto msg=command(L"editVm",vm);
                put(msg,L"field",key);
                put(msg,L"requestId",++requestId);
                if (str(key)==L"hddGb") put(msg,L"value",gb);
                else put(msg,L"value",val);
                put(msg,L"gpuId",value(c.gpu));
                put(msg,L"netAdapter",adapter);
                editOK=false;
                send(msg);
                return editOK;
            };
            if (get(vm,L"name")!=n && !edit(L"name",n)) return;
            if (number(vm,L"ramMb")!=ram && !edit(L"ramMb",num(ram))) return;
            if (number(vm,L"cpuCores")!=cores && !edit(L"cpuCores",num(cores))) return;
            if ((number(vm,L"gpuMode")!=gpu || get(vm,L"gpuId")!=value(c.gpu))&&!edit(L"gpuMode",num(gpu))) return;
            if ((number(vm,L"networkMode")!=net || (net==2 && get(vm,L"netAdapter")!=adapter))&&!edit(L"networkMode",num(net))) return;
            if (number(vm,L"hddGb")!=gb && !edit(L"hddGb",{})) return;
            home(section);
            return;
        }
        auto source=value(c.source);
        if (source.empty() && read(c.iso).empty()) { error(L"Choose an ISO image to install."); return; }
        if (!source.empty() && !find(templates,source)) { error(L"The selected template is no longer available."); return; }
        if (read(c.user).empty() || c.password.Password().empty()) { error(L"Enter a username and password."); return; }
        if (c.password.Password()!=c.repeat.Password()) { error(L"The passwords do not match."); return; }
        if (!c.direct() && c.freeSpace<0) { error(L"Check the disk folder and wait for the available space to appear."); return; }
        auto msg=command(L"createVm");
        put(msg,L"name",n);
        put(msg,L"osType",c.windows()?L"windows11":L"ubuntu2604lts");
        if (source.empty()) put(msg,L"imagePath",read(c.iso));
        else put(msg,L"templateId",source);
        put(msg,L"isTemplate",c.buildTemplate);
        put(msg,L"ramMb",ram);
        put(msg,L"cpuCores",cores);
        put(msg,L"gpuMode",gpu);
        put(msg,L"gpuId",value(c.gpu));
        put(msg,L"edidSource",value(c.edid));
        put(msg,L"networkMode",net);
        put(msg,L"netAdapter",adapter);
        put(msg,L"adminUser",read(c.user));
        put(msg,L"testMode",c.windows()&&checked(c.test));
        put(msg,L"sshEnabled",checked(c.ssh));
        put(msg,L"sshDeployKey",checked(c.key));
        auto create=[this,msg]{
            if (!config) return;
            put(msg,L"adminPass",str(config->password.Password()));
            send(msg);
            if (config && config->succeeded) home(config->buildTemplate?View::Templates:View::Machines);
            else if (!notice.IsOpen()) error(L"Creation failed. See the activity log for details.");
        };
        if (c.direct()) {
            auto disk=find(c.disks,value(c.physical));
            if (!disk || flag(disk,L"readOnly")) { error(L"Select a writable offline disk."); return; }
            put(msg,L"physicalDiskId",get(disk,L"id"));
            confirm(shell,L"Erase physical disk?",L"Installing Windows permanently erases all data on "+diskLabel(disk)+L".",
                    L"Erase and install",create);
        } else {
            put(msg,L"hddGb",gb);
            put(msg,L"diskDirectory",read(c.folder));
            create();
        }
    }

    void snapshots(str id)
    {
        auto vm=find(machines,id);
        if (!vm) { home(View::Machines); return; }
        auto signature=vm.Stringify();
        if (view==View::Disks && snapshotsId==id && signature==snapshotState) return;
        page(View::Disks,get(vm,L"name"));
        snapshotsId=id;
        snapshotState=signature;
        bool available=offline(vm);
        auto content=stack(false,12);
        auto intro=stack(false,6);
        add(intro,label(L"Snapshots and branches",20,true));
        add(intro,muted(available?L"Resume a branch or start a new branch from a frozen disk.":
                                  L"Stop the sandbox and unmount its disk to manage snapshots."));
        add(content,intro);
        auto apply=[this,id,signature](J msg){
            auto current=find(machines,id);
            if (!offline(current) || current.Stringify()!=signature) {
                error(L"The sandbox changed. Review the disk list and try again.");
                return;
            }
            send(msg);
        };
        auto take=button(L"New snapshot",[this,vm,apply]{
            auto input=field(L"Snapshot name",L"Snapshot "+num(items(vm,L"snapshots").Size()+1),127);
            ask(shell,L"Create snapshot",input,L"Create",[vm,input,apply]{
                if (read(input).empty()) return;
                auto msg=command(L"snapTake",vm);
                put(msg,L"name",read(input)); apply(msg);
            });
        },L"\uE710",true);
        take.IsEnabled(available);
        add(buttons,take);
        auto diskRow=[&](int si,int bi,str const& title,str const& meta){
            auto row=grid({}, {-1,0,0});
            if (bi>=0) row.Margin({24,0,0,0});
            auto s=stack(false,4);
            bool current=si==number(vm,L"snapCurrent",-1) && bi==number(vm,L"snapCurrentBranch",-1);
            add(s,label(title+(current?L"  ·  Current":L""),16,true));
            if (!meta.empty()) add(s,muted(meta));
            add(row,s);
            auto start=button(L"Start",[this,vm,si,bi,title,apply]{
                auto msg=command(L"startVm",vm);
                put(msg,L"snapIndex",si); put(msg,L"branchIndex",bi);
                if (bi>=0 || !flag(vm,L"hasSnapshots")) apply(msg);
                else {
                    auto input=field(L"New branch name",L"",127);
                    ask(shell,L"Start from "+title,input,L"Start",[msg,input,apply]{
                        auto n=read(input); if (n.empty()) return;
                        put(msg,L"branchName",n); apply(msg);
                    });
                }
            },L"\uE768");
            start.IsEnabled(available);
            add(row,start,0,1);
            if (bi>=0 || si>=0) {
                MenuFlyout menu;
                menuItem(menu,L"Rename…",[this,vm,si,bi,title,apply]{
                    auto input=field(L"Name",title,127);
                    ask(shell,L"Rename disk",input,L"Rename",[vm,si,bi,input,apply]{
                        if (read(input).empty()) return;
                        auto msg=command(L"snapRename",vm);
                        put(msg,L"snapIndex",si); put(msg,L"branchIndex",bi);
                        put(msg,L"name",read(input)); apply(msg);
                    });
                });
                menuItem(menu,L"Delete…",[this,vm,si,bi,title,apply]{
                    confirm(shell,L"Delete "+title+L"?",bi>=0?L"The parent disk will be kept.":
                            L"This deletes the snapshot and all of its branches.",L"Delete",[vm,si,bi,apply]{
                        auto msg=command(bi>=0?L"snapDeleteBranch":L"snapDelete",vm);
                        put(msg,L"snapIndex",si); put(msg,L"branchIndex",bi); apply(msg);
                    });
                });
                auto more=tool(L"Disk actions",L"\uE712");
                more.Flyout(menu); more.IsEnabled(available);
                add(row,more,0,2);
            }
            add(content,card(row));
        };
        auto branches=[&](JsonArray values,int si) {
            int bi=0;
            for (auto e:values) {
                auto b=e.GetObject();
                diskRow(si,number(b,L"index",bi++),get(b,L"name"),get(b,L"date")+L"  ·  "+get(b,L"sizeGb")+L" GB with parent disks");
            }
        };
        diskRow(flag(vm,L"hasSnapshots")?-2:-1,-1,L"Base disk",flag(vm,L"hasSnapshots")?L"Frozen disk":L"Original disk");
        branches(items(vm,L"baseBranches"),-2);
        int i=0;
        for (auto e:items(vm,L"snapshots")) {
            auto snap=e.GetObject();
            int si=number(snap,L"index",i++);
            diskRow(si,-1,get(snap,L"name"),get(snap,L"date"));
            branches(items(snap,L"branches"),si);
        }
        body.Content(scroll(content));
    }

    void receive(J msg)
    {
        auto type=get(msg,L"type");
        if (type==L"log") log.append(get(msg,L"message").c_str());
        else if (type==L"alert") error(get(msg,L"message"));
        else if (type==L"fullState" || type==L"vmListChanged") {
            if (!ready && type!=L"fullState") return;
            machines=items(msg,L"vms");
            host=msg.GetNamedObject(L"hostInfo",host);
            if (type==L"fullState") {
                templates=items(msg,L"templates");
                network=msg;
            }
            if (!ready) { ready=true; home(section); }
            else refresh();
        } else if (type==L"hostInfo") { host=msg; summary(); }
        else if (type==L"templates") { templates=items(msg,L"templates"); refresh(); }
        else if (type==L"adapters") network=msg;
        else if (type==L"prereqRequired" || type==L"prereqReboot" || type==L"prereqResult") {
            enabling=false;
            reboot=type==L"prereqReboot" || flag(msg,L"reboot");
            if (type==L"prereqResult" && !flag(msg,L"ok")) error(L"Windows could not enable Virtual Machine Platform. See the activity log.");
            home(section);
        } else if (type==L"prereqProgress" && progress) {
            progress.IsIndeterminate(false);
            progress.Value(number(msg,L"pct"));
        } else if (type==L"forceStopCheck") {
            auto vm=find(machines,get(msg,L"vmId"));
            if (!vm || !flag(vm,L"running")) return;
            bool pending=flag(msg,L"transfersPending");
            str warning=L"Powering off immediately can corrupt data in the guest.";
            if (pending) warning+=L" Active and queued file transfers will be cancelled.";
            confirm(shell,L"Force stop "+get(vm,L"name")+L"?",warning,L"Force stop",[vm,pending]{
                auto stop=command(L"stopVm",vm);
                put(stop,L"fileTransfersConfirmed",pending);
                send(stop);
            });
        } else if (config) {
            auto& c=*config;
            if (type==L"created") c.succeeded=true;
            else if (type==L"browseResult") c.iso.Text(get(msg,L"path"));
            else if (type==L"diskDirectoryBrowseResult") c.folder.Text(get(msg,L"path"));
            else if (type==L"diskSpace" && number(msg,L"requestId")==c.spaceRequest && get(msg,L"path")==read(c.folder)) {
                c.freeSpace=number(msg,L"freeGb",-1);
                c.freeLabel.Text(c.freeSpace<0?L"This folder is unavailable.":num(c.freeSpace)+L" GB available");
            } else if (type==L"edidSources") {
                for (auto m:items(msg,L"monitors")) option(c.edid,get(m.GetObject(),L"name"),get(m.GetObject(),L"id"));
            } else if (type==L"physicalDisks") {
                auto id=value(c.physical);
                c.disks=items(msg,L"disks");
                c.physical.Items().Clear();
                for (auto e:c.disks) {
                    auto disk=e.GetObject();
                    option(c.physical,diskLabel(disk)+(flag(disk,L"readOnly")?L" (read-only)":L""),get(disk,L"id"));
                }
                select(c.physical,id);
                c.writable.IsEnabled(flag(find(c.disks,value(c.physical)),L"readOnly"));
                if (!get(msg,L"error").empty()) error(get(msg,L"error"));
                else if (!c.disks.Size()) error(L"No available offline disks were found.");
            } else if (type==L"vmEditResult") {
                editOK=get(msg,L"error").empty();
                if (!editOK) error(get(msg,L"error"));
            }
        }
    }
};
std::unique_ptr<Manager> manager;
}
}

BOOL manager_create(HWND parent)
{
    try { asb::manager=std::make_unique<asb::Manager>(parent); return TRUE; }
    catch (...) { asb::report_error(parent); return FALSE; }
}
void manager_close() { asb::manager.reset(); }
void manager_receive(wchar_t const* message)
{
    if (!asb::manager) return;
    try {
        asb::J msg{nullptr};
        if (asb::J::TryParse(message,msg)) asb::manager->receive(msg);
        else asb::manager->error(L"Could not read the host update. Refresh the sandbox list.");
    } catch (...) { asb::report_error(GetActiveWindow()); }
}
