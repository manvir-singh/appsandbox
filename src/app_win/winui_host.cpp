#include "winui_controls.h"
#include "resource.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <MddBootstrap.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Dispatching.Interop.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.System.h>

namespace asb {
using namespace winrt::Microsoft::UI::Dispatching;
using namespace Hosting;

// Programmatic WinUI still needs the metadata for control templates.
struct DesktopApp : ApplicationT<DesktopApp, Markup::IXamlMetadataProvider> {
    XamlTypeInfo::XamlControlsXamlMetaDataProvider provider;
    Markup::IXamlType GetXamlType(Windows::UI::Xaml::Interop::TypeName const& type)
    { return provider.GetXamlType(type); }
    Markup::IXamlType GetXamlType(hstring const& type)
    { return provider.GetXamlType(type); }
    com_array<Markup::XmlnsDefinition> GetXmlnsDefinitions()
    { return provider.GetXmlnsDefinitions(); }
};

static DispatcherQueueController dispatcher{nullptr};
static Application app{nullptr};
static WindowsXamlManager manager{nullptr};

void report_error(HWND owner)
{
    auto hr = to_hresult();
    wchar_t code[64];
    swprintf_s(code,L"\n\n0x%08X",static_cast<unsigned>(hr));
    auto message = L"App Sandbox could not display the interface.\n" + str(hresult_error(hr).message()) + code;
    MessageBoxW(owner,message.c_str(),L"App Sandbox",MB_ICONERROR);
}

int pixels(HWND hwnd, int dips)
{ return MulDiv(dips, hwnd ? GetDpiForWindow(hwnd) : GetDpiForSystem(),96); }

static LRESULT CALLBACK auxiliaryProc(HWND hwnd,UINT msg,WPARAM w,LPARAM l)
{
    if (msg == WM_GETMINMAXINFO) {
        auto info = reinterpret_cast<MINMAXINFO*>(l);
        info->ptMinTrackSize = {pixels(hwnd,static_cast<int>(GetWindowLongPtrW(hwnd,GWLP_USERDATA))),pixels(hwnd,340)};
        return 0;
    }
    return DefWindowProcW(hwnd,msg,w,l);
}

HWND auxiliary(HWND owner,str const& title,int w,int h,int minWidth)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = auxiliaryProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AppSandboxTools";
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTOPRIMARY),&mi);
    RECT rc = mi.rcWork;
    int width = std::min<int>(pixels(owner,w),rc.right-rc.left);
    int height = std::min<int>(pixels(owner,h),rc.bottom-rc.top);
    HWND window = CreateWindowExW(0,wc.lpszClassName,title.c_str(),WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,
        (rc.left+rc.right-width)/2,(rc.top+rc.bottom-height)/2,width,height,owner,nullptr,wc.hInstance,nullptr);
    if (!window) throw_last_error();
    SetWindowLongPtrW(window,GWLP_USERDATA,minWidth);
    return window;
}

Island::Island(HWND window, UIElement const& content,int heightDips) : parent(window),height(heightDips)
{
    source.Initialize(winrt::Microsoft::UI::GetWindowIdFromWindow(window));
    source.Content(content);
    source.TakeFocusRequested([this](auto&&, auto&& args) {
        if (height) SetFocus(parent);
        else {
            auto reason = args.Request().Reason();
            if (reason == XamlSourceFocusNavigationReason::First || reason == XamlSourceFocusNavigationReason::Last)
                source.NavigateFocus(XamlSourceFocusNavigationRequest(reason));
        }
    });
    fit();
    source.SiteBridge().Show();
    BOOL dark = app.RequestedTheme() == ApplicationTheme::Dark;
    DwmSetWindowAttribute(window,20,&dark,sizeof(dark));
    check_bool(SetWindowSubclass(window,proc,1,reinterpret_cast<DWORD_PTR>(this)));
}

Island::~Island()
{
    if (parent) RemoveWindowSubclass(parent,proc,1);
    source.Close();
}

void Island::fit()
{
    if (height < 0) return;
    RECT rc{};
    GetClientRect(parent,&rc);
    place(0,0,rc.right,height ? pixels(parent,height) : rc.bottom);
}
void Island::place(int x,int y,int w,int h)
{ source.SiteBridge().MoveAndResize({x,y,w,h}); }
void Island::show(bool on)
{
    if (on) source.SiteBridge().Show();
    else source.SiteBridge().Hide();
}

LRESULT CALLBACK Island::proc(HWND hwnd,UINT msg,WPARAM w,LPARAM l,UINT_PTR,DWORD_PTR data)
{
    auto& self = *reinterpret_cast<Island*>(data);
    try {
        if (msg == WM_SIZE && w != SIZE_MINIMIZED) self.fit();
        if (msg == WM_DPICHANGED && self.height >= 0) {
            auto r = reinterpret_cast<RECT*>(l);
            SetWindowPos(hwnd,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOACTIVATE|SWP_NOZORDER);
            self.fit();
            return 0;
        }
        if (msg == WM_SETFOCUS && !self.height) {
            self.source.NavigateFocus(XamlSourceFocusNavigationRequest(XamlSourceFocusNavigationReason::Restore));
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd,proc,1);
            self.parent = nullptr;
        }
    } catch (...) { report_error(hwnd); }
    return DefSubclassProc(hwnd,msg,w,l);
}

static fire_and_forget runDialog(ContentDialog dialog, Fn yes, Fn cancel)
{
    try {
        auto result = co_await dialog.ShowAsync();
        if (result == ContentDialogResult::Primary) { if (yes) yes(); }
        else if (cancel) cancel();
    } catch (...) { report_error(GetActiveWindow()); }
}

void ask(FrameworkElement const& root, str const& title, UIElement const& content,
         str const& accept, Fn yes, Fn cancel)
{
    ContentDialog dialog;
    dialog.XamlRoot(root.XamlRoot());
    dialog.Title(box_value(hstring(title)));
    dialog.Content(content);
    dialog.PrimaryButtonText(accept);
    dialog.CloseButtonText(L"Cancel");
    dialog.DefaultButton(ContentDialogButton::Close);
    runDialog(dialog,std::move(yes),std::move(cancel));
}

void confirm(FrameworkElement const& root,str const& title,str const& message,str const& accept,Fn yes)
{ ask(root,title,label(message),accept,yes); }

Log::Log() : view(grid({0,-1}))
{
    auto bar = stack(true);
    add(bar,button(L"Copy",[this]{ copy(); },L"\uE8C8"));
    add(bar,button(L"Clear",[this]{ lines.Items().Clear(); },L"\uE74D"));
    add(view,bar);
    name(lines,L"Activity log");
    lines.SelectionMode(ListViewSelectionMode::Extended);
    lines.KeyDown([this](auto&&,Input::KeyRoutedEventArgs const& e){
        if ((GetKeyState(VK_CONTROL)&0x8000) && e.Key()==Windows::System::VirtualKey::C) {
            copy();
            e.Handled(true);
        }
    });
    add(view,card(lines,4),1);
}

void Log::append(wchar_t const* message)
{
    auto t = label(message,13);
    t.FontFamily(Media::FontFamily(L"Consolas"));
    lines.Items().Append(t);
    if (lines.Items().Size()>2000) lines.Items().RemoveAt(0);
    if (lines.SelectedIndex()<0) lines.ScrollIntoView(t);
}

void Log::copy()
{
    using namespace Windows::ApplicationModel::DataTransfer;
    str result;
    for (auto row : lines.Items()) {
        uint32_t index;
        if (!lines.SelectedItems().Size() || lines.SelectedItems().IndexOf(row,index))
            result += str(row.as<TextBlock>().Text())+L"\r\n";
    }
    DataPackage data;
    data.SetText(result);
    Clipboard::SetContent(data);
    Clipboard::Flush();
}
}

BOOL winui_start()
{
    using namespace asb;
    HRESULT hr = MddBootstrapInitialize2(0x00020000,L"",{},MddBootstrapInitializeOptions_OnNoMatch_ShowUI);
    if (FAILED(hr)) {
        wchar_t message[200];
        swprintf_s(message,L"App Sandbox requires Windows App Runtime 2.x for this computer's architecture (0x%08X).",hr);
        MessageBoxW(nullptr,message,L"App Sandbox",MB_ICONERROR);
        return FALSE;
    }
    try {
        dispatcher = DispatcherQueueController::CreateOnCurrentThread();
        app = make<DesktopApp>().as<Application>();
        manager = WindowsXamlManager::InitializeForCurrentThread();
        app.Resources().MergedDictionaries().Append(XamlControlsResources());
        return TRUE;
    } catch (...) { report_error(nullptr); winui_stop(); return FALSE; }
}

void winui_stop()
{
    using namespace asb;
    if (manager) { manager.Close(); manager = nullptr; }
    if (dispatcher) { dispatcher.ShutdownQueue(); dispatcher = nullptr; }
    app = nullptr;
    MddBootstrapShutdown();
}

BOOL winui_translate(const MSG *msg) { return ContentPreTranslateMessage(msg); }
