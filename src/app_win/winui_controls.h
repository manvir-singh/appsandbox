#pragma once
#include "winui_host.h"
#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Text.h>
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace asb {
using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Windows::Data::Json;
using str = std::wstring;
using Fn = std::function<void()>;
using J = JsonObject;
inline str num(int v) { return std::to_wstring(v); }
inline str get(J const& obj, wchar_t const* key, wchar_t const* fallback = L"")
{ return obj ? str(obj.GetNamedString(key, fallback)) : fallback; }
inline int number(J const& obj, wchar_t const* key, int fallback = 0)
{ return obj ? static_cast<int>(obj.GetNamedNumber(key, fallback)) : fallback; }
inline bool flag(J const& obj, wchar_t const* key)
{ return obj && obj.GetNamedBoolean(key, false); }
inline void put(J const& obj, wchar_t const* key, str const& val)
{ obj.SetNamedValue(key, JsonValue::CreateStringValue(val)); }
inline void put(J const& obj, wchar_t const* key, wchar_t const* val)
{ put(obj,key,str(val)); }
inline void put(J const& obj, wchar_t const* key, int val)
{ obj.SetNamedValue(key, JsonValue::CreateNumberValue(val)); }
inline void put(J const& obj, wchar_t const* key, bool val)
{ obj.SetNamedValue(key, JsonValue::CreateBooleanValue(val)); }
inline JsonArray items(J const& obj, wchar_t const* key)
{ return obj ? obj.GetNamedArray(key, JsonArray()) : JsonArray(); }

void report_error(HWND owner); // call inside a catch block
int pixels(HWND window, int dips);
HWND auxiliary(HWND owner, str const& title, int w, int h, int minWidth = 420);

class Island {
    Hosting::DesktopWindowXamlSource source;
    HWND parent;
    int height;
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
public:
    // A negative height enables manual placement for a floating toolbar.
    Island(HWND window, UIElement const& content, int heightDips = 0);
    Island(Island const&) = delete;
    ~Island();
    void fit();
    void place(int x, int y, int w, int h);
    void show(bool visible);
};

inline void visible(UIElement const& e, bool on)
{ e.Visibility(on ? Visibility::Visible : Visibility::Collapsed); }
inline void name(DependencyObject const& e, str const& value)
{ Automation::AutomationProperties::SetName(e, value); }
inline void tip(DependencyObject const& e, str const& value)
{ ToolTipService::SetToolTip(e, box_value(hstring(value))); }
inline void style(FrameworkElement const& e, wchar_t const* key)
{ e.Style(Application::Current().Resources().Lookup(box_value(hstring(key))).as<Style>()); }
inline Media::Brush brush(wchar_t const* key)
{ return Application::Current().Resources().Lookup(box_value(hstring(key))).as<Media::Brush>(); }
inline void add(Panel const& parent, FrameworkElement const& child, int row = 0, int col = 0)
{
    if (row) Grid::SetRow(child,row);
    if (col) Grid::SetColumn(child,col);
    parent.Children().Append(child);
}
inline GridLength length(double v)
{ return v < 0 ? GridLength{-v,GridUnitType::Star} : GridLength{v, v ? GridUnitType::Pixel : GridUnitType::Auto}; }
inline Grid grid(std::initializer_list<double> rows, std::initializer_list<double> cols = {}, double gap = 12)
{
    Grid g;
    for (auto v : rows) { RowDefinition r; r.Height(length(v)); g.RowDefinitions().Append(r); }
    for (auto v : cols) { ColumnDefinition c; c.Width(length(v)); g.ColumnDefinitions().Append(c); }
    g.RowSpacing(gap);
    g.ColumnSpacing(gap);
    return g;
}
inline StackPanel stack(bool across = false, double gap = 8)
{
    StackPanel s;
    if (across) s.Orientation(Orientation::Horizontal);
    s.Spacing(gap);
    return s;
}
inline TextBlock label(str const& value, double size = 14, bool bold = false)
{
    TextBlock t;
    t.Text(value);
    t.FontSize(size);
    t.TextWrapping(TextWrapping::Wrap);
    t.VerticalAlignment(VerticalAlignment::Center);
    if (bold) t.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    return t;
}
inline TextBlock muted(str const& value, double size = 13)
{
    auto t = label(value,size);
    t.Opacity(0.74);
    return t;
}
inline FontIcon icon(wchar_t const* glyph, double size = 16)
{
    FontIcon i;
    i.Glyph(glyph);
    i.FontSize(size);
    return i;
}
inline Button button(str const& title, Fn fn = {}, wchar_t const* glyph = nullptr, bool primary = false)
{
    Button b;
    if (glyph) {
        auto s = stack(true);
        add(s,icon(glyph));
        add(s,label(title));
        b.Content(s);
    } else b.Content(box_value(hstring(title)));
    name(b,title);
    if (primary) style(b,L"AccentButtonStyle");
    if (fn) b.Click([fn](auto&&,auto&&){ fn(); });
    return b;
}
inline Button tool(str const& title, wchar_t const* glyph, Fn fn = {})
{
    auto b = button(title,fn);
    b.Content(icon(glyph));
    tip(b,title);
    return b;
}
inline MenuFlyoutItem menuItem(MenuFlyout const& menu, str const& title, Fn fn, bool enabled = true)
{
    MenuFlyoutItem i;
    i.Text(title);
    i.IsEnabled(enabled);
    i.Click([fn](auto&&,auto&&){ fn(); });
    menu.Items().Append(i);
    return i;
}
inline TextBox field(wchar_t const* title, str const& value = {}, int maxLength = 0)
{
    TextBox f;
    if (*title) f.Header(box_value(hstring(title)));
    f.MaxLength(maxLength);
    f.Text(value);
    return f;
}
inline Border card(UIElement const& child, double pad = 16)
{
    Border b;
    b.Padding({pad,pad,pad,pad});
    b.CornerRadius({8,8,8,8});
    b.Background(brush(L"CardBackgroundFillColorDefaultBrush"));
    b.BorderBrush(brush(L"CardStrokeColorDefaultBrush"));
    b.BorderThickness({1,1,1,1});
    b.Child(child);
    return b;
}
inline ScrollViewer scroll(UIElement const& child)
{
    ScrollViewer s;
    s.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    s.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    s.Content(child);
    return s;
}
void ask(FrameworkElement const& root, str const& title, UIElement const& content,
         str const& accept, Fn yes, Fn cancel = {});
void confirm(FrameworkElement const& root, str const& title, str const& message,
             str const& accept, Fn yes);
struct Log {
    ListView lines;
    Grid view;
    Log();
    void append(wchar_t const* message);
    void copy();
};
}
