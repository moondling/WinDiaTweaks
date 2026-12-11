// ui.cpp - everything in DiaTweaks that needs real WinUI code instead of property rules:
//   * the "Patches" page added to Dia's own Settings window
//   * window states that rules can depend on (sidebarOpen, newTab)
//   * code-driven tweaks (window material, profile emoji, downloads, tab switcher, ...)
// Runs on Dia's UI threads only (called from the engine's timer and from WinUI events).

#include <unknwn.h>
// windows.h maps GetCurrentTime to GetTickCount (a Win16 leftover), which clashes with WinUI's
// Storyboard::GetCurrentTime.
#undef GetCurrentTime
#include <algorithm>
#include "address_text.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Windows.Graphics.h>
#include <cmath>
#include <climits>
#include <limits>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Provider.h>
#include <winrt/Microsoft.UI.Xaml.Data.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.System.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Windows.Data.Json.h>
#include <appmodel.h>
#include <shlobj.h>
#include <shellapi.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <optional>
#include "suggest.h"

#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <mmdeviceapi.h>
#include <commctrl.h>
#include <audiopolicy.h>
#include <audioclient.h>

#include "engine.h"
#include <commctrl.h>
#include "llhook.h"

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
namespace muxsh = winrt::Microsoft::UI::Xaml::Shapes;
using winrt::box_value;
using winrt::unbox_value_or;

#define Log Engine_Log

static mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name);

// ---------------------------------------------------------------- helpers

template <class T>
static T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

static std::string N(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static InstanceHandle FindNode(const std::wstring& name, const std::wstring& typeSuffix = L"") {
    InstanceHandle found = 0;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (found || r.name != name) return;
        if (!typeSuffix.empty() && (r.type.size() < typeSuffix.size() ||
                                    r.type.compare(r.type.size() - typeSuffix.size(), typeSuffix.size(), typeSuffix)))
            return;
        found = r.handle;
    });
    return found;
}

static std::vector<InstanceHandle> FindNodes(const std::wstring& name) {
    std::vector<InstanceHandle> out;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (r.name == name) out.push_back(r.handle);
    });
    return out;
}

static wf::IInspectable Resource(const wchar_t* key) {
    try {
        auto res = mux::Application::Current().Resources();
        auto k = box_value(key);
        if (auto v = res.TryLookup(k)) return v;
    } catch (...) {
    }
    return nullptr;
}

static muxm::Brush BrushRes(const wchar_t* key, winrt::Windows::UI::Color fallback) {
    if (auto b = Resource(key).try_as<muxm::Brush>()) return b;
    return muxm::SolidColorBrush(fallback);
}

static winrt::Windows::UI::Color Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) { return {a, r, g, b}; }

// Depth-first search of the live visual tree under an element.
template <class F>
static mux::DependencyObject FindVisual(mux::DependencyObject root, F pred, int depth = 0) {
    if (!root || depth > 60) return nullptr;
    if (pred(root)) return root;
    int n = muxm::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++)
        if (auto r = FindVisual(muxm::VisualTreeHelper::GetChild(root, i), pred, depth + 1)) return r;
    return nullptr;
}

// ---------------------------------------------------------------- probe (for making tweaks)
// `diatweaks probe Name1 Name2` writes probe.txt; this logs live facts about those elements.

static void DescribeElement(std::ostringstream& o, const mux::FrameworkElement& fe, int depth) {
    std::wstring type(winrt::get_class_name(fe));
    o << std::string(depth * 2, ' ') << N(type) << " \"" << N(std::wstring(fe.Name())) << "\""
      << " vis=" << (fe.Visibility() == mux::Visibility::Visible ? "V" : "C") << " op=" << fe.Opacity()
      << " size=" << fe.ActualWidth() << "x" << fe.ActualHeight();
    try {
        auto p = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        o << " at=" << p.X << "," << p.Y;
    } catch (...) {
    }
    if (auto c = fe.try_as<muxc::Control>()) {
        if (auto b = c.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    } else if (auto bd = fe.try_as<muxc::Border>()) {
        if (auto b = bd.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    } else if (auto pn = fe.try_as<muxc::Panel>()) {
        if (auto b = pn.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    }
    auto cr = [&](mux::CornerRadius r) {
        if (r.TopLeft || r.TopRight || r.BottomLeft || r.BottomRight)
            o << " radius=" << r.TopLeft << "," << r.TopRight << "," << r.BottomRight << "," << r.BottomLeft;
    };
    if (auto c = fe.try_as<muxc::Control>()) cr(c.CornerRadius());
    else if (auto b = fe.try_as<muxc::Border>()) cr(b.CornerRadius());
    else if (auto g = fe.try_as<muxc::Grid>()) cr(g.CornerRadius());
    else if (auto cp = fe.try_as<muxc::ContentPresenter>()) cr(cp.CornerRadius());
    if (!fe.IsHitTestVisible()) o << " nohit";
    if (auto control = fe.try_as<muxc::Control>(); control && !control.IsEnabled()) o << " disabled";
    if (auto context = fe.DataContext()) o << " context=" << N(std::wstring(winrt::get_class_name(context)));
    try {  // brushes in the element's own resources (Dia sets per-site hover colors this way)
        for (auto const& kv : fe.Resources()) {
            auto k = kv.Key().try_as<wf::IReference<winrt::hstring>>();
            o << " res[" << (k ? N(std::wstring(k.Value())) : std::string("?")) << "]";
            if (auto b = kv.Value().try_as<muxm::SolidColorBrush>()) {
                auto col = b.Color();
                o << "=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B << std::dec;
            }
        }
    } catch (...) {
    }
    if (int z = muxc::Canvas::GetZIndex(fe)) o << " z=" << z;
    if (auto reb = fe.try_as<muxc::RichEditBox>()) {
        o << (reb.IsReadOnly() ? " readonly" : "") << (reb.AcceptsReturn() ? " acceptsreturn" : "");
        auto hex = [&](winrt::Windows::UI::Color c) {
            o << "#" << std::hex << (int)c.A << "," << (int)c.R << "," << (int)c.G << "," << (int)c.B << std::dec;
        };
        if (auto f = reb.Foreground().try_as<muxm::SolidColorBrush>()) o << " fg=", hex(f.Color());
        try {  // text colors run by run (Dia colors parts of the address separately)
            auto doc = reb.Document();
            winrt::hstring all;
            doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, all);
            int len = (int)all.size();
            o << " runs=";
            for (int i = 0; i < len && i < 400;) {
                auto r = doc.GetRange(i, i + 1);
                r.Expand(winrt::Microsoft::UI::Text::TextRangeUnit::CharacterFormat);
                int end = r.EndPosition();
                o << "[" << r.StartPosition() << "-" << end << " ";
                hex(r.CharacterFormat().ForegroundColor());
                o << "]";
                i = end > i ? end : i + 1;
            }
        } catch (...) {
        }
    }
    if (auto clip = fe.Clip()) {
        auto r = clip.Rect();
        o << " xamlclip=[" << r.X << "," << r.Y << " " << r.Width << "x" << r.Height << "]";
    }
    o << " row=" << muxc::Grid::GetRow(fe) << " col=" << muxc::Grid::GetColumn(fe);
    if (auto g = fe.try_as<muxc::Grid>()) {
        o << " rows=[";
        for (auto const& r : g.RowDefinitions()) {
            auto h = r.Height();
            o << (h.GridUnitType == mux::GridUnitType::Auto ? std::string("Auto") : std::to_string(h.Value) + (h.GridUnitType == mux::GridUnitType::Star ? "*" : "")) << " ";
        }
        o << "] cols=[";
        for (auto const& c : g.ColumnDefinitions()) {
            auto w = c.Width();
            o << (w.GridUnitType == mux::GridUnitType::Auto ? std::string("Auto") : std::to_string(w.Value) + (w.GridUnitType == mux::GridUnitType::Star ? "*" : "")) << " ";
        }
        o << "]";
    }
    try {
        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(fe);
        if (auto clip = v.Clip()) {
            o << " visualclip=" << N(std::wstring(winrt::get_class_name(clip)));
            if (auto gc = clip.try_as<winrt::Microsoft::UI::Composition::CompositionGeometricClip>())
                if (auto rr = gc.Geometry().try_as<winrt::Microsoft::UI::Composition::CompositionRoundedRectangleGeometry>())
                    o << "(r=" << rr.CornerRadius().x << ")";
        }
    } catch (...) {
    }
    try {
        namespace comp = winrt::Microsoft::UI::Composition;
        std::function<void(comp::Visual const&, int)> dv = [&](comp::Visual const& v, int lvl) {
            o << " {" << N(std::wstring(winrt::get_class_name(v)));
            auto sz = v.Size();
            o << " " << sz.x << "x" << sz.y;
            if (auto clip = v.Clip()) {
                o << " clip=" << N(std::wstring(winrt::get_class_name(clip)));
                if (auto gc = clip.try_as<comp::CompositionGeometricClip>())
                    if (auto rr = gc.Geometry().try_as<comp::CompositionRoundedRectangleGeometry>())
                        o << "(r=" << rr.CornerRadius().x << ")";
            }
            if (auto cv = v.try_as<comp::ContainerVisual>(); cv && lvl < 3)
                for (auto const& ch : cv.Children()) dv(ch, lvl + 1);
            o << "}";
        };
        if (auto child = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementChildVisual(fe))
            o << " childvisual=", dv(child, 0);
    } catch (...) {
    }
    if (auto tb = fe.try_as<muxc::TextBlock>()) {
        o << " text=\"" << N(std::wstring(tb.Text())) << "\"";
        if (auto f = tb.Foreground().try_as<muxm::SolidColorBrush>()) {
            auto c = f.Color();
            o << " fg=#" << std::hex << (int)c.A << "," << (int)c.R << "," << (int)c.G << "," << (int)c.B << std::dec;
        }
    }
    if (auto reb = fe.try_as<muxc::RichEditBox>()) {
        winrt::hstring t;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, t);
        o << " text=\"" << N(std::wstring(t)) << "\"";
    }
    if (auto ui = fe.try_as<mux::UIElement>()) {
        if (auto tr = ui.RenderTransform().try_as<muxm::TranslateTransform>())
            o << " translate=" << tr.X() << "," << tr.Y();
    }
    try {  // what Dia attached to it: data item, accessible name, tooltip, Canvas position, icon glyph
        if (auto dc = fe.DataContext()) {
            o << " dc=" << N(std::wstring(winrt::get_class_name(dc)));
            if (auto s = dc.try_as<winrt::Windows::Foundation::IStringable>()) o << "(\"" << N(std::wstring(s.ToString())) << "\")";
        }
        namespace ap = winrt::Microsoft::UI::Xaml::Automation;
        if (auto an = ap::AutomationProperties::GetName(fe); !an.empty()) o << " aname=\"" << N(std::wstring(an)) << "\"";
        if (auto ai = ap::AutomationProperties::GetAutomationId(fe); !ai.empty()) o << " aid=\"" << N(std::wstring(ai)) << "\"";
        if (auto tt = muxc::ToolTipService::GetToolTip(fe)) {
            o << " tooltip=" << N(std::wstring(winrt::get_class_name(tt)));
            if (auto s = tt.try_as<wf::IReference<winrt::hstring>>()) o << "(\"" << N(std::wstring(s.Value())) << "\")";
            else if (auto t = tt.try_as<muxc::ToolTip>())
                if (auto c = t.Content().try_as<wf::IReference<winrt::hstring>>()) o << "(\"" << N(std::wstring(c.Value())) << "\")";
        }
        if (auto tg = fe.Tag()) o << " tag=" << N(std::wstring(winrt::get_class_name(tg)));
        if (auto cf = fe.ContextFlyout()) {
            o << " contextflyout=" << N(std::wstring(winrt::get_class_name(cf)));
            if (auto mf = cf.try_as<muxc::MenuFlyout>()) o << "(" << mf.Items().Size() << " items)";
        }
        if (auto b = fe.try_as<muxc::Button>(); b && b.Flyout()) o << " flyout=" << N(std::wstring(winrt::get_class_name(b.Flyout())));
        if (muxm::VisualTreeHelper::GetParent(fe).try_as<muxc::Canvas>())
            o << " canvas=" << muxc::Canvas::GetLeft(fe) << "," << muxc::Canvas::GetTop(fe);
        if (auto fi = fe.try_as<muxc::FontIcon>()) {
            o << " glyph=";
            for (wchar_t ch : std::wstring(fi.Glyph())) o << std::hex << "U+" << (int)ch << std::dec << " ";
            o << "fontsize=" << fi.FontSize() << " font=\"" << N(std::wstring(fi.FontFamily().Source())) << "\"";
        }
    } catch (...) {
    }
    o << "\n";
}

static void RunProbe() {
    std::wstring path = Engine_Dir() + L"\\probe.txt";
    std::ifstream in(path);
    if (!in) return;
    std::string line;
    std::vector<std::wstring> names;
    while (in >> line) names.push_back(std::wstring(line.begin(), line.end()));
    in.close();
    DeleteFileW(path.c_str());
    std::ostringstream o;
    o << "probe on thread " << GetCurrentThreadId() << "\n";
    for (auto& nm : names) {
        if (nm == L"REGIONS") {
            extern void ProbeRegions(std::ostringstream & o);
            ProbeRegions(o);
            continue;
        }
        if (nm.rfind(L"HIT:", 0) == 0) {  // HIT:x,y (window DIPs): the elements under that point, topmost first
            double x = _wtof(nm.c_str() + 4), y = _wtof(nm.c_str() + nm.find(L',') + 1);
            auto roots = FindNodes(L"ContentGroup");
            for (auto h : roots) {
                auto any = Obj<mux::FrameworkElement>(h);
                if (!any || !any.XamlRoot()) continue;
                int n = 0;
                for (auto const& e : muxm::VisualTreeHelper::FindElementsInHostCoordinates(
                         winrt::Windows::Foundation::Point{(float)x, (float)y}, any.XamlRoot().Content(), false)) {
                    auto fe = e.try_as<mux::FrameworkElement>();
                    o << "hit[" << n++ << "] " << N(std::wstring(winrt::get_class_name(e))) << " \"" << (fe ? N(std::wstring(fe.Name())) : "") << "\"\n";
                    if (n > 25) break;
                }
                break;
            }
            continue;
        }
        if (nm == L"TIDYPOST" || nm == L"TIDYSTATE") {  // posts the prompt to the parked chat / reports it
            extern std::string Tidy_DebugSend(bool post);
            o << Tidy_DebugSend(nm == L"TIDYPOST") << "\n";
            continue;
        }
        if (nm == L"COLORS") {  // colorful brushes in use, and where (finding Dia's profile color)
            extern std::string Media_DebugColors();
            o << Media_DebugColors();
            continue;
        }
        if (nm == L"MEDIAFAULT") {  // the media worker's contained fault, made on purpose (for testing)
            extern std::string Media_DebugFault();
            o << Media_DebugFault();
            continue;
        }
        if (nm == L"TABROWS") {  // tab rows as the media card reads them
            extern std::string Media_DebugRows();
            o << Media_DebugRows();
            continue;
        }
        if (nm == L"TIDYPROMPT") {  // the prompt Tidy would send now
            extern std::string Tidy_PromptText();
            o << Tidy_PromptText() << '\n';
            continue;
        }
        if (nm == L"FLYOUTS") {  // elements with a right-click menu, and what's in them
            extern std::string Tidy_DebugFlyouts();
            o << Tidy_DebugFlyouts();
            continue;
        }
        if (nm == L"TIDYRUN") {  // the broom's click, as is (for testing)
            extern void Tidy_DebugRun();
            Tidy_DebugRun();
            o << "tidy started (see tap.log)\n";
            continue;
        }
        if (nm == L"TIDYOPEN" || nm == L"TIDYCLOSE") {  // the parked chat panel, opened or closed (for testing)
            extern std::string Tidy_Debug(bool open);
            o << Tidy_Debug(nm == L"TIDYOPEN") << "\n";
            continue;
        }
        if (nm == L"CHATBUTTON") {  // presses Dia's Chat button (opens or closes its chat panel), even when hidden
            extern bool Tidy_PressChatButton();
            o << "chat button: " << (Tidy_PressChatButton() ? "pressed" : "not found") << "\n";
            continue;
        }
        if (nm.rfind(L"PRESS:", 0) == 0) {  // presses the on-screen button with that name (for testing)
            extern bool Ui_PressShownButton(const std::wstring& name);
            o << N(nm) << ": " << (Ui_PressShownButton(nm.substr(6)) ? "pressed" : "not found") << "\n";
            continue;
        }
        if (nm.rfind(L"MENUITEM:", 0) == 0) {  // clicks the open menu's item with that text (for testing)
            extern bool Ui_ClickMenuItem(const std::wstring& text);
            std::wstring text = nm.substr(9);  // (probe names split at spaces: write them as _)
            std::replace(text.begin(), text.end(), L'_', L' ');
            o << N(nm) << ": " << (Ui_ClickMenuItem(text) ? "clicked" : "not found") << "\n";
            continue;
        }
        if (nm == L"FOCUS") {  // which element has keyboard focus, and its ancestors
            for (auto h : FindNodes(L"SidebarBorder")) {
                auto any = Obj<mux::FrameworkElement>(h);
                if (!any || !any.XamlRoot()) continue;
                int depth = 0;
                for (auto f = mux::Input::FocusManager::GetFocusedElement(any.XamlRoot()).try_as<mux::DependencyObject>();
                     f && depth < 40; f = muxm::VisualTreeHelper::GetParent(f), depth++)
                    if (auto ffe = f.try_as<mux::FrameworkElement>()) {
                        auto nmf = std::wstring(ffe.Name());
                        o << "focus[" << depth << "] " << N(std::wstring(winrt::get_class_name(ffe))) << " \"" << N(nmf) << "\"\n";
                    }
                break;
            }
            continue;
        }
        bool deep = !nm.empty() && nm.back() == L'*';
        std::wstring name = deep ? nm.substr(0, nm.size() - 1) : nm;
        for (auto h : FindNodes(name)) {
            auto fe = Obj<mux::FrameworkElement>(h);
            if (!fe) continue;
            DescribeElement(o, fe, 0);
            if (deep) {
                std::function<void(mux::DependencyObject, int)> walk = [&](mux::DependencyObject d, int depth) {
                    if (depth > 12) return;
                    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
                    for (int i = 0; i < n; i++) {
                        auto c = muxm::VisualTreeHelper::GetChild(d, i);
                        if (auto cfe = c.try_as<mux::FrameworkElement>()) DescribeElement(o, cfe, depth);
                        walk(c, depth + 1);
                    }
                };
                walk(fe, 1);
            }
        }
    }
    std::ofstream out(Engine_Dir() + L"\\probe.out", std::ios::app);
    out << o.str();
    Log("probe written (%zu names)", names.size());
}

// ---------------------------------------------------------------- the Patches page

struct NavHook {
    winrt::weak_ref<muxc::NavigationView> nav;
    muxc::NavigationViewItem item{nullptr};
    mux::FrameworkElement page{nullptr};
    muxc::Border updatesHost{nullptr};
    wf::IInspectable saved{nullptr};
    InstanceHandle handle = 0;
};
static thread_local std::vector<NavHook> t_navs;

struct CardLook {
    muxm::Brush background{nullptr}, border{nullptr};
    mux::CornerRadius radius{8, 8, 8, 8};
    bool fromDia = false;
};
static thread_local CardLook t_card;

// Borrow the look of Dia's own settings cards so the page matches whatever theme Dia is in.
static void CaptureCardLook(const mux::DependencyObject& root) {
    auto found = FindVisual(root, [](const mux::DependencyObject& d) {
        auto b = d.try_as<muxc::Border>();
        return b && b.BorderThickness().Left == 1 && b.MinHeight() == 40 && b.Background() != nullptr;
    });
    if (auto b = found.try_as<muxc::Border>()) {
        t_card.background = b.Background();
        t_card.border = b.BorderBrush();
        t_card.radius = b.CornerRadius();
        t_card.fromDia = true;
    }
}

static void EnsureCardLook() {
    if (t_card.background) return;
    t_card.background = BrushRes(L"CardBackgroundFillColorDefaultBrush", Rgba(0x2b, 0x2b, 0x2b));
    t_card.border = BrushRes(L"CardStrokeColorDefaultBrush", Rgba(0x1c, 0x1c, 0x1c));
}

static thread_local bool t_syncing = false;  // true while we set controls from the config
struct BoundToggle {
    std::wstring key;
    winrt::weak_ref<muxc::ToggleSwitch> sw;
};
static thread_local std::vector<BoundToggle> t_toggles;
// Drop-downs that are the tweak's switch: their "off" choice turns the tweak off.
struct BoundChoice {
    std::wstring key;
    winrt::weak_ref<muxc::ComboBox> box;
};
static thread_local std::vector<BoundChoice> t_choiceSwitches;

// "Reopen Dia" buttons of tweaks that apply when Dia next opens: shown once the setting changes.
struct BoundRestart {
    std::wstring key;
    winrt::weak_ref<muxc::Button> button;
};
static thread_local std::vector<BoundRestart> t_restartButtons;
static void SyncRestartButtons() {
    for (auto& r : t_restartButtons)
        if (auto b = r.button.get())
            b.Visibility(Engine_NeedsRestart(r.key) ? mux::Visibility::Visible : mux::Visibility::Collapsed);
}
static bool RunToolWindow(const std::wstring& args, bool hidden = false);

// A tweak whose choices include "off" is switched by its drop-down alone (no On/Off switch).
static bool ChoiceIsSwitch(const TweakInfo& t) {
    for (auto& [val, label] : t.choices)
        if (val == L"off") return true;
    return false;
}

// The choice a drop-down shows: "off" while the tweak is off.
static int ChoiceIndex(const std::wstring& key) {
    for (auto& t : Engine_Tweaks()) {
        if (t.key != key) continue;
        std::wstring want = t.enabled ? t.value : L"off";
        for (size_t i = 0; i < t.choices.size(); i++)
            if (t.choices[i].first == want) return (int)i;
    }
    return 0;
}

static mux::FrameworkElement Row(const TweakInfo& t) {
    muxc::Grid row;
    row.Padding({12, 8, 12, 8});
    row.MinHeight(40);
    row.ColumnSpacing(12);
    muxc::ColumnDefinition c0, c1, c2;
    c0.Width(mux::GridLengthHelper::Auto());
    c1.Width({1, mux::GridUnitType::Star});
    c2.Width(mux::GridLengthHelper::Auto());
    row.ColumnDefinitions().Append(c0);
    row.ColumnDefinitions().Append(c1);
    row.ColumnDefinitions().Append(c2);

    muxc::FontIcon icon;
    std::wstring glyph = L"";
    if (!t.icon.empty()) glyph = std::wstring(1, (wchar_t)wcstoul(t.icon.c_str(), nullptr, 16));
    icon.Glyph(glyph);
    icon.FontSize(16);
    icon.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Grid::SetColumn(icon, 0);
    row.Children().Append(icon);

    muxc::StackPanel text;
    text.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::TextBlock title;
    title.Text(t.title.empty() ? t.key : t.title);
    title.TextWrapping(mux::TextWrapping::Wrap);
    text.Children().Append(title);
    if (!t.desc.empty()) {
        muxc::TextBlock d;
        d.Text(t.desc);
        d.FontSize(12);
        d.TextWrapping(mux::TextWrapping::Wrap);
        d.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        text.Children().Append(d);
    }
    if (!t.note.empty() && t.key == L"titleBar") {
        muxc::TextBlock note;
        note.Text(t.note);
        note.FontSize(12);
        note.TextWrapping(mux::TextWrapping::Wrap);
        note.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        note.Margin({0, 4, 0, 0});
        text.Children().Append(note);
    } else if (!t.note.empty()) {  // a caution: warning icon and text in the caution color
        muxc::Grid n;  // (a grid, so the text wraps)
        n.ColumnSpacing(6);
        n.Margin({0, 4, 0, 0});
        muxc::ColumnDefinition n0, n1;
        n0.Width(mux::GridLengthHelper::Auto());
        n1.Width({1, mux::GridUnitType::Star});
        n.ColumnDefinitions().Append(n0);
        n.ColumnDefinitions().Append(n1);
        auto color = BrushRes(L"SystemFillColorCautionBrush", Rgba(0xfc, 0xe1, 0x00));
        muxc::FontIcon w;
        w.Glyph(L"\xE7BA");  // (warning)
        w.FontSize(12);
        w.Foreground(color);
        w.VerticalAlignment(mux::VerticalAlignment::Top);
        w.Margin({0, 2, 0, 0});
        n.Children().Append(w);
        muxc::TextBlock d;
        d.Text(t.note);
        d.FontSize(12);
        d.TextWrapping(mux::TextWrapping::Wrap);
        d.Foreground(color);
        muxc::Grid::SetColumn(d, 1);
        n.Children().Append(d);
        text.Children().Append(n);
    }
    muxc::Grid::SetColumn(text, 1);
    row.Children().Append(text);

    muxc::StackPanel controls;
    controls.Orientation(muxc::Orientation::Horizontal);
    controls.Spacing(12);
    controls.VerticalAlignment(mux::VerticalAlignment::Center);
    std::wstring key = t.key;

    bool choiceSwitch = ChoiceIsSwitch(t);
    if (!t.choices.empty()) {
        muxc::ComboBox box;
        box.MinWidth(130);
        int sel = 0, i = 0;
        std::wstring shown = choiceSwitch && !t.enabled ? std::wstring(L"off") : t.value;
        for (auto& [val, label] : t.choices) {
            muxc::ComboBoxItem ci;
            ci.Content(box_value(label));
            ci.Tag(box_value(val));
            box.Items().Append(ci);
            if (val == shown) sel = i;
            i++;
        }
        box.SelectedIndex(sel);
        bool keepOn = t.noSwitch;  // (an option of another tweak: always on)
        box.SelectionChanged([key, choiceSwitch, keepOn](wf::IInspectable const& s, auto&&) {
            if (t_syncing) return;
            auto ci = s.as<muxc::ComboBox>().SelectedItem().try_as<muxc::ComboBoxItem>();
            if (!ci) return;
            std::wstring v(unbox_value_or<winrt::hstring>(ci.Tag(), L""));
            // Address bar: Sidebar (Arc for Mac) hides the toolbar above the page; Hide toolbar going on with
            // it brings it down on hover. Toolbar (Dia) or Centered turns Hide toolbar off again. (It stays
            // its own switch.)
            if (key == L"arcUrlBar") {
                std::vector<std::pair<std::wstring, std::wstring>> values;
                if (v != L"off") values.push_back({key, v});
                return Engine_SetMany({{key, v != L"off"}, {L"hideToolbar", v == L"sidebar"}}, values);
            }
            if (choiceSwitch && v == L"off") Engine_SetTweak(key, false, nullptr);
            else Engine_SetTweak(key, choiceSwitch || keepOn || Engine_TweakOn(key), &v);
            SyncRestartButtons();
        });
        if (choiceSwitch) {
            box.IsEnabled(!Engine_SafeMode());
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(box, L"patch_" + key);
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(box, t.title.empty() ? key : t.title);
            t_choiceSwitches.push_back({key, winrt::make_weak(box)});
        }
        controls.Children().Append(box);
    } else if (key == L"profileEmoji") {
        // (its option holds every profile's emoji: chosen in Settings > Profiles and the profile menu, not here)
    } else if (t.rangeMax > t.rangeMin) {
        // A number on a slider, with its value beside it. Written to tweaks.conf once the slider rests
        // (not on every step of a drag).
        muxc::Slider slider;
        slider.Minimum(t.rangeMin);
        slider.Maximum(t.rangeMax);
        slider.StepFrequency(t.rangeStep);
        slider.SmallChange(t.rangeStep);
        slider.Width(160);
        slider.VerticalAlignment(mux::VerticalAlignment::Center);
        double v = t.rangeMin;
        try {
            v = std::stod(t.value);
        } catch (...) {
        }
        slider.Value((std::clamp)(v, t.rangeMin, t.rangeMax));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(slider, t.title.empty() ? key : t.title);
        muxc::TextBlock shown;
        shown.MinWidth(28);
        shown.VerticalAlignment(mux::VerticalAlignment::Center);
        shown.TextAlignment(mux::TextAlignment::Right);
        auto text = [](double x) {
            wchar_t buf[32];
            swprintf(buf, 32, L"%g", std::round(x * 100) / 100);
            return std::wstring(buf);
        };
        shown.Text(text(slider.Value()));
        auto timer = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().CreateTimer();
        timer.Interval(std::chrono::milliseconds(350));
        timer.IsRepeating(false);
        auto ws = winrt::make_weak(slider);
        timer.Tick([key, ws, text](auto&&, auto&&) {
            auto s = ws.get();
            if (!s) return;
            std::wstring val = text(s.Value());
            if (val != Engine_TweakValue(key)) Engine_SetTweak(key, Engine_TweakOn(key), &val);
        });
        auto wt = winrt::make_weak(shown);
        slider.ValueChanged([timer, wt, text](auto&&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
            if (auto tb = wt.get()) tb.Text(text(e.NewValue()));
            if (t_syncing) return;
            timer.Stop();
            timer.Start();
        });
        slider.IsEnabled(!Engine_SafeMode());
        controls.Children().Append(shown);
        controls.Children().Append(slider);
    } else if (!t.value.empty()) {
        muxc::TextBox box;
        box.Text(t.value);
        box.MinWidth(64);
        box.MaxLength(16);
        box.TextAlignment(mux::TextAlignment::Center);
        box.LostFocus([key](wf::IInspectable const& s, auto&&) {
            std::wstring v(s.as<muxc::TextBox>().Text());
            if (v.empty() || v == Engine_TweakValue(key)) return;
            Engine_SetTweak(key, Engine_TweakOn(key), &v);
        });
        controls.Children().Append(box);
    }

    if (t.restart) {
        muxc::Button reopen;
        reopen.Content(box_value(L"Reopen Dia"));
        if (auto style = Resource(L"AccentButtonStyle").try_as<mux::Style>()) reopen.Style(style);
        reopen.Visibility(Engine_NeedsRestart(key) ? mux::Visibility::Visible : mux::Visibility::Collapsed);
        reopen.Click([](wf::IInspectable const& s, auto&&) {
            auto b = s.as<muxc::Button>();
            if (!RunToolWindow(L"restart", true)) return;
            b.Content(box_value(L"Reopening..."));
            b.IsEnabled(false);
        });
        reopen.Name(L"diatweaksReopen_" + key);
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(reopen, L"reopen_" + key);
        controls.Children().InsertAt(0, reopen);
        t_restartButtons.push_back({key, winrt::make_weak(reopen)});
    }

    if (choiceSwitch || t.noSwitch) {
        muxc::Grid::SetColumn(controls, 2);
        row.Children().Append(controls);
        return row;
    }
    muxc::ToggleSwitch sw;
    sw.MinWidth(0);
    sw.OnContent(box_value(L"On"));
    sw.OffContent(box_value(L"Off"));
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(sw, L"patch_" + key);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(sw, t.title.empty() ? key : t.title);
    sw.IsOn(t.enabled && !Engine_SafeMode());
    sw.IsEnabled(!Engine_SafeMode());
    sw.Toggled([key](wf::IInspectable const& s, auto&&) {
        if (t_syncing) return;
        Engine_SetTweak(key, s.as<muxc::ToggleSwitch>().IsOn(), nullptr);
        SyncRestartButtons();
    });
    t_toggles.push_back({key, winrt::make_weak(sw)});
    controls.Children().Append(sw);
    muxc::Grid::SetColumn(controls, 2);
    row.Children().Append(controls);
    return row;
}

static mux::FrameworkElement Section(const std::wstring& name, const std::vector<mux::FrameworkElement>& rows) {
    muxc::StackPanel sec;
    muxc::Border head;
    head.Height(38);
    head.Padding({12, 0, 12, 0});
    muxc::TextBlock ht;
    ht.Text(name);
    ht.FontSize(16);
    ht.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    ht.VerticalAlignment(mux::VerticalAlignment::Center);
    head.Child(ht);
    sec.Children().Append(head);

    muxc::Border card;
    card.MinHeight(40);
    card.Background(t_card.background);
    card.BorderBrush(t_card.border);
    card.BorderThickness({1, 1, 1, 1});
    card.CornerRadius(t_card.radius);
    muxc::StackPanel list;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) {
            muxc::Border line;
            line.Height(1);
            line.Background(t_card.border);
            list.Children().Append(line);
        }
        list.Children().Append(rows[i]);
    }
    card.Child(list);
    sec.Children().Append(card);
    return sec;
}

static mux::FrameworkElement ShortcutsSection();  // (with the Shortcuts patch, further down)

static mux::FrameworkElement ButtonRow(const wchar_t* glyph, const std::wstring& title, const std::wstring& desc,
                                       const std::wstring& button, std::function<void()> onClick) {
    TweakInfo fake;
    fake.title = title;
    fake.desc = desc;
    auto row = Row(fake).as<muxc::Grid>();
    t_toggles.pop_back();  // Row() made a switch; replace it with a button
    row.Children().RemoveAtEnd();
    row.Children().GetAt(0).as<muxc::FontIcon>().Glyph(glyph);
    muxc::Button b;
    b.Content(box_value(button));
    b.VerticalAlignment(mux::VerticalAlignment::Center);
    b.Click([onClick](auto&&, auto&&) { onClick(); });
    muxc::Grid::SetColumn(b, 2);
    row.Children().Append(b);
    return row;
}

// ---- Presets: a ready-made set of patches. Picking one sets every patch; changing any patch by hand
// afterwards makes it Custom (done in Engine_SetTweak).
static thread_local winrt::weak_ref<muxc::ComboBox> t_presetBox;
static const std::pair<const wchar_t*, const wchar_t*> kPresets[] = {
    {L"none", L"None"}, {L"arc", L"Arc"}, {L"arcWindows", L"Arc (Windows)"}, {L"custom", L"Custom"}};

static void ApplyPreset(const std::wstring& preset) {
    std::vector<std::pair<std::wstring, std::wstring>> values{{L"preset", preset}};
    if (preset == L"custom") return Engine_SetMany({}, values);  // keep the patches as they are
    // Arc: the page fills the window with straight edges, the toolbar lives in the sidebar, Ctrl+T
    // floats, no tab hover cards, an acrylic window, and media controls at the bottom of the sidebar.
    static const std::set<std::wstring> arc = {L"edgeToEdge",     L"squareCorners",       L"hideToolbar",
                                               L"arcUrlBar",      L"floatingNewTab",      L"hideTabSearchButton",
                                               L"chatButton",     L"hideTabHoverCard",    L"windowMaterial",
                                               L"tidyTabs",       L"mediaControls",       L"arcPinnedTabs"};
    // Arc (Windows): the same, but like Arc for Windows the toolbar stays, up in the title bar in the sidebar's
    // color (Toolbar in the title bar), with the site centered in it (the Centered address bar).
    static const std::set<std::wstring> arcWindows = {L"edgeToEdge",       L"squareCorners",    L"arcUrlBar",        L"titleBar",
                                                      L"floatingNewTab",   L"hideTabSearchButton", L"chatButton",
                                                      L"hideTabHoverCard", L"windowMaterial",
                                                      L"tidyTabs",         L"mediaControls",    L"arcPinnedTabs"};
    bool isArc = preset == L"arc", isArcWindows = preset == L"arcWindows";
    std::vector<std::pair<std::wstring, bool>> states;
    for (auto& t : Engine_Tweaks())
        if (t.key != L"preset" && t.key != L"checkForUpdates" && t.key != L"normalLaunch" && !t.noSwitch)  // settings, not patches
            states.push_back({t.key, (isArc && arc.count(t.key) > 0) || (isArcWindows && arcWindows.count(t.key) > 0)});
    if (isArc || isArcWindows) values.push_back({L"windowMaterial", L"acrylic"}), values.push_back({L"chatButton", L"none"});
    if (isArc) values.push_back({L"arcUrlBar", L"sidebar"});
    if (isArcWindows) values.push_back({L"arcUrlBar", L"windows"});
    Engine_SetMany(states, values);
}

static int PresetIndex() {
    std::wstring v = Engine_TweakValue(L"preset");
    for (int i = 0; i < (int)std::size(kPresets); i++)
        if (v == kPresets[i].first) return i;
    return 0;
}

static mux::FrameworkElement PresetRow() {
    TweakInfo info;
    info.title = L"Preset";
    info.desc = L"A ready-made set of patches.";
    info.icon = L"E771";
    auto row = Row(info).as<muxc::Grid>();
    t_toggles.pop_back();  // Row() made a switch; a drop-down instead
    row.Children().RemoveAtEnd();
    muxc::ComboBox box;
    box.MinWidth(130);
    box.VerticalAlignment(mux::VerticalAlignment::Center);
    for (auto& [val, label] : kPresets) {
        muxc::ComboBoxItem ci;
        ci.Content(box_value(label));
        ci.Tag(box_value(val));
        box.Items().Append(ci);
    }
    box.SelectedIndex(PresetIndex());
    box.IsEnabled(!Engine_SafeMode());
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(box, L"patch_preset");
    box.SelectionChanged([](wf::IInspectable const& s, auto&&) {
        if (t_syncing) return;
        auto ci = s.as<muxc::ComboBox>().SelectedItem().try_as<muxc::ComboBoxItem>();
        if (!ci) return;
        std::wstring v(unbox_value_or<winrt::hstring>(ci.Tag(), L""));
        if (v != Engine_TweakValue(L"preset")) ApplyPreset(v);
    });
    t_presetBox = winrt::make_weak(box);
    muxc::Grid::SetColumn(box, 2);
    row.Children().Append(box);
    return row;
}

// ---- Updates: newest Dia and WinDiaTweaks. `diatweaks check` finds them (in the background, so Dia never
// waits on the network); installing runs `diatweaks update` in a window of its own, outside Dia, because
// it closes Dia and replaces files Dia has loaded.

struct UpdateState {
    std::map<std::string, std::wstring> found;  // what `diatweaks check` printed
    bool checking = false, checked = false;
    std::wstring when;  // time of the last check, e.g. 14:05
};
static std::mutex g_updMx;
static UpdateState g_upd;
static std::atomic<int> g_updGen{0};               // bumped on every change, so pages know to redraw
static std::atomic<ULONGLONG> g_nextAutoCheck{0};  // GetTickCount64() of the next automatic check

static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring ToolPath() { return Engine_Dir() + L"\\diatweaks.exe"; }

// Runs diatweaks.exe with these arguments, hidden, and returns what it printed.
static std::string ToolOutput(const std::wstring& args) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    // Hand the child only the pipe, none of Dia's other inheritable handles.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrs(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = list;
    std::wstring exe = ToolPath(), cmd = L"\"" + exe + L"\" " + args;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             nullptr, Engine_Dir().c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    CloseHandle(wr);
    if (!ok) {
        Log("updates: can't run diatweaks.exe (%lu)", GetLastError());
        CloseHandle(rd);
        return {};
    }
    // Never wait forever on a stuck network.
    HANDLE watch = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &watch, 0, FALSE, DUPLICATE_SAME_ACCESS))
        std::thread([watch] {
            if (WaitForSingleObject(watch, 90000) == WAIT_TIMEOUT) TerminateProcess(watch, 1);
            CloseHandle(watch);
        }).detach();
    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return out;
}

static void StartUpdateCheck() {
    {
        std::lock_guard<std::mutex> lk(g_updMx);
        if (g_upd.checking) return;
        g_upd.checking = true;
    }
    g_updGen++;
    std::thread([] {
        std::map<std::string, std::wstring> found;
        std::istringstream in(ToolOutput(L"check"));
        std::string line;
        while (std::getline(in, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string v;
            for (size_t i = eq + 1; i < line.size(); i++) {
                if (line[i] == '\\' && i + 1 < line.size()) {
                    char c = line[++i];
                    v += c == 'n' ? '\n' : c;
                } else if (line[i] != '\r') {
                    v += line[i];
                }
            }
            found[line.substr(0, eq)] = FromUtf8(v);
        }
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t when[16];
        swprintf(when, 16, L"%02u:%02u", t.wHour, t.wMinute);
        {
            std::lock_guard<std::mutex> lk(g_updMx);
            g_upd.found = found;
            g_upd.checking = false;
            g_upd.checked = true;
            g_upd.when = when;
        }
        Log("updates: Dia %s -> %s, WinDiaTweaks %s -> %s", N(found["dia.installed"]).c_str(),
            N(found["dia.latest"]).c_str(), N(found["tweaks.installed"]).c_str(), N(found["tweaks.latest"]).c_str());
        g_updGen++;
    }).detach();
}

static UpdateState UpdateSnapshot() {
    std::lock_guard<std::mutex> lk(g_updMx);
    return g_upd;
}

// "Check for updates automatically": shortly after Dia opens, then every 6 hours it stays open.
static void MaybeAutoCheck() {
    if (!Engine_TweakOn(L"checkForUpdates") || Engine_SafeMode()) return;
    ULONGLONG now = GetTickCount64(), next = g_nextAutoCheck;
    if (next == 0) {
        g_nextAutoCheck.compare_exchange_strong(next, now + 20000);
        return;
    }
    if (now >= next && g_nextAutoCheck.compare_exchange_strong(next, now + 6ull * 3600 * 1000)) StartUpdateCheck();
}

// Runs `diatweaks <args>` in its own console window. Through `detach`, so the window's process is
// started outside Dia's package: Dia's package would close it together with Dia.
// hidden: runs DiaLauncher.exe (the same program without a console) instead, with no window at all.
static bool RunToolWindow(const std::wstring& args, bool hidden) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrs(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    DWORD policy = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_ENABLE_PROCESS_TREE;
    bool haveAttr = UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY, &policy, sizeof(policy),
                                              nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    if (haveAttr) si.lpAttributeList = list;
    std::wstring exe = hidden ? Engine_Dir() + L"\\DiaLauncher.exe" : ToolPath();
    std::wstring cmd = L"\"" + exe + L"\" " + (hidden ? args : L"detach " + args);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | (haveAttr ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr,
                             Engine_Dir().c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    if (!ok) {
        Log("updates: can't start diatweaks %s (%lu)", N(args).c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static void OpenUrl(const std::wstring& url) {
    if (!url.empty()) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Release notes are Markdown; show them as plain text.
static std::wstring PlainNotes(const std::wstring& md) {
    std::wistringstream in(md);
    std::wstring line, out;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (!line.empty() && line.back() == L'\\') line.pop_back();  // Markdown line break
        size_t a = line.find_first_not_of(L" \t");
        // Pictures, tables and code fences don't read as text: leave them to the release page.
        if (a != std::wstring::npos && (line[a] == L'<' || line[a] == L'|' || line.compare(a, 2, L"![") == 0 ||
                                        line.compare(a, 3, L"```") == 0))
            continue;
        if (a != std::wstring::npos && line[a] == L'#') {
            size_t text = line.find_first_not_of(L"# \t", a);
            line = text == std::wstring::npos ? L"" : line.substr(text);
        }
        else if (a != std::wstring::npos && (line.compare(a, 2, L"- ") == 0 || line.compare(a, 2, L"* ") == 0))
            line = line.substr(0, a) + L"• " + line.substr(a + 2);
        std::wstring clean;
        for (size_t i = 0; i < line.size(); i++) {
            if (line.compare(i, 2, L"**") == 0) {
                i++;
                continue;
            }
            if (line[i] == L'`') continue;
            if (line[i] == L'[') {  // [text](url) -> text
                size_t close = line.find(L"](", i), end = close == std::wstring::npos ? close : line.find(L')', close);
                if (end != std::wstring::npos) {
                    clean += line.substr(i + 1, close - i - 1);
                    i = end;
                    continue;
                }
            }
            clean += line[i];
        }
        if (clean.empty() && (out.empty() || out.size() >= 2 && out.compare(out.size() - 2, 2, L"\n\n") == 0)) continue;
        out += clean + L"\n";
    }
    while (!out.empty() && out.back() == L'\n') out.pop_back();
    return out;
}


// A row with an optional button (empty label: none).
static mux::FrameworkElement UpdateRow(const wchar_t* glyph, const std::wstring& title, const std::wstring& desc,
                                       const std::wstring& button, std::function<void()> onClick, bool accent = false) {
    auto row = ButtonRow(glyph, title, desc, button.empty() ? L"-" : button, onClick).as<muxc::Grid>();
    auto b = row.Children().GetAt(row.Children().Size() - 1).as<muxc::Button>();
    if (button.empty()) row.Children().RemoveAtEnd();
    else if (accent)
        if (auto style = Resource(L"AccentButtonStyle").try_as<mux::Style>()) b.Style(style);
    return row;
}

static void FillUpdates(muxc::Border host) {
    const int generation = g_updGen;
    UpdateState u = UpdateSnapshot();
    auto get = [&](const char* k) { return u.found.count(k) ? u.found[k] : std::wstring(); };
    std::vector<mux::FrameworkElement> rows;
    bool noAnswer = u.checked && get("tweaks.installed").empty();  // diatweaks.exe missing or failed

    // "Updating..." on the button, so a second click doesn't start a second update.
    auto starting = [](const std::wstring& args) {
        return [args] {
            if (!RunToolWindow(args)) return;
            std::lock_guard<std::mutex> lk(g_updMx);
            g_upd.found["busy"] = args;
            g_updGen++;
        };
    };
    bool busy = !get("busy").empty();

    bool diaNew = get("dia.available") == L"1", tweaksNew = get("tweaks.available") == L"1";
    if (diaNew && tweaksNew)
        rows.push_back(UpdateRow(L"\uE896", L"Dia and WinDiaTweaks both have updates",
                                 L"Dia restarts to install them.",
                                 busy ? L"Updating..." : L"Update both", starting(L"update"), true));

    // Dia
    std::wstring diaDesc, diaButton = L"Changelog";
    std::function<void()> diaClick = [] { OpenUrl(L"https://www.diabrowser.com/changelog"); };
    if (!u.checked) diaDesc = u.checking ? L"Checking for updates..." : L"Not checked yet.";
    else if (noAnswer) diaDesc = L"Couldn't check: diatweaks.exe didn't answer. See tap.log.";
    else if (get("dia.installed").empty()) diaDesc = L"Couldn't find Dia's version: " + get("dia.error") + L".";
    else if (diaNew) {
        diaDesc = L"Dia " + get("dia.latest") + L" is available.";
        diaButton = busy ? L"Updating..." : L"Update Dia";
        diaClick = starting(L"update dia");
    } else if (get("dia.latest").empty())
        diaDesc = L"Version " + get("dia.installed") + L". Couldn't check for a newer one: " + get("dia.error") + L".";
    else diaDesc = L"Version " + get("dia.installed") + L". Up to date.";
    rows.push_back(UpdateRow(L"\uE774", L"Dia", diaDesc, diaButton, diaClick, diaNew && !busy));

    // WinDiaTweaks
    std::wstring have = get("tweaks.installed"), latest = get("tweaks.latest"), url = get("tweaks.url");
    std::wstring twDesc, twButton = L"Release notes";
    std::function<void()> twClick = [url] { OpenUrl(url.empty() ? L"https://github.com/zioder/WinDiaTweaks/releases" : url); };
    if (!u.checked) twDesc = u.checking ? L"Checking for updates..." : L"Not checked yet.";
    else if (noAnswer) twDesc = L"Couldn't check.";
    else if (!get("tweaks.dev").empty())
        twDesc = L"Development build " + have + L" (" + get("tweaks.dev") + L").";
    else if (tweaksNew) {
        twDesc = L"WinDiaTweaks " + latest + L" is available.";
        twButton = busy ? L"Updating..." : L"Update";
        twClick = starting(L"update tweaks");
    } else if (latest.empty())
        twDesc = L"Version " + have + L". " +
                 (get("tweaks.error") == L"no releases yet" ? std::wstring(L"No releases published yet.")
                                                            : L"Couldn't check for a newer one: " + get("tweaks.error") + L".");
    else twDesc = L"Version " + have + L". Up to date.";
    auto twRow = UpdateRow(L"\uE945", L"WinDiaTweaks", twDesc, twButton, twClick, tweaksNew && !busy);
    std::wstring notes = PlainNotes(get("tweaks.notes"));
    if (!notes.empty()) {
        muxc::StackPanel withNotes;
        withNotes.Children().Append(twRow);
        muxc::StackPanel box;
        box.Padding({40, 0, 12, 12});
        box.Spacing(4);
        muxc::TextBlock head;
        head.Text((tweaksNew ? L"What's new in " : L"What's new in WinDiaTweaks ") + latest);
        head.FontSize(12);
        head.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        box.Children().Append(head);
        muxc::TextBlock body;
        body.Text(notes);
        body.FontSize(12);
        body.TextWrapping(mux::TextWrapping::Wrap);
        body.MaxLines(16);
        body.TextTrimming(mux::TextTrimming::CharacterEllipsis);
        body.IsTextSelectionEnabled(true);
        body.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        box.Children().Append(body);
        withNotes.Children().Append(box);
        rows.push_back(withNotes);
    } else {
        rows.push_back(twRow);
    }

    // Settings
    for (auto& t : Engine_Tweaks())
        if (t.key == L"checkForUpdates") rows.push_back(Row(t));
    std::wstring when = u.checking ? L"Checking..." : u.checked ? L"Last checked at " + u.when + L"." : L"Not checked yet.";
    auto check = UpdateRow(L"\uE895", L"Check for updates", when, L"Check now", [] { StartUpdateCheck(); });
    if (u.checking) check.as<muxc::Grid>().Children().GetAt(2).as<muxc::Button>().IsEnabled(false);
    rows.push_back(check);

    muxc::StackPanel list;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) {
            muxc::Border line;
            line.Height(1);
            line.Background(t_card.border);
            list.Children().Append(line);
        }
        list.Children().Append(rows[i]);
    }
    host.Child(list);
    host.Tag(box_value(generation));
}

static mux::FrameworkElement UpdatesSection(NavHook& hook) {
    muxc::Border host;
    hook.updatesHost = host;
    {
        std::lock_guard<std::mutex> lk(g_updMx);
        g_upd.found.erase("busy");  // a fresh page: show the buttons again
    }
    UpdateState u = UpdateSnapshot();
    if (!u.checked && !u.checking) StartUpdateCheck();
    FillUpdates(host);
    return Section(L"Updates", {host});
}

// Redraws the Updates section when a check finishes, and badges the Patches item when there's an update.
static void SyncUpdates() {
    MaybeAutoCheck();
    int gen = g_updGen;
    for (auto& h : t_navs) {
        if (!h.updatesHost || unbox_value_or<int>(h.updatesHost.Tag(), -1) == gen) continue;
        // Only the Patches page on screen; a hidden one is rebuilt when it's shown again.
        auto nav = h.nav.get();
        if (!nav || !h.page || nav.Content() != h.page) continue;
        try {
            FillUpdates(h.updatesHost);
        } catch (...) {
            // Don't retry every tick (and starve the badge below); try again on the next change.
            Log("updates: can't redraw the Updates section");
            h.updatesHost.Tag(box_value(gen));
        }
    }
    UpdateState u = UpdateSnapshot();
    int count = (u.found["dia.available"] == L"1") + (u.found["tweaks.available"] == L"1");
    for (auto& h : t_navs) {
        if (!h.item) continue;
        try {
            auto badge = h.item.InfoBadge();
            if (!count && badge) h.item.InfoBadge(nullptr);
            else if (count && (!badge || badge.Value() != count)) {
                muxc::InfoBadge b;
                b.Value(count);
                h.item.InfoBadge(b);
            }
        } catch (...) {
        }
    }
}

static mux::FrameworkElement BuildPage(NavHook& hook) {
    EnsureCardLook();
    t_toggles.clear();
    t_restartButtons.clear();

    muxc::Grid root;
    root.Padding({24, 44, 24, 24});
    muxc::RowDefinition r0, r1;
    r0.Height(mux::GridLengthHelper::Auto());
    r1.Height({1, mux::GridUnitType::Star});
    root.RowDefinitions().Append(r0);
    root.RowDefinitions().Append(r1);

    muxc::TextBlock title;
    title.Text(L"Patches");
    title.FontSize(20);
    title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    title.Margin({16, 0, 0, 24});
    root.Children().Append(title);

    muxc::ScrollViewer scroll;
    scroll.Margin({0, 0, -24, 0});
    scroll.Padding({0, 0, 24, 0});
    scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
    muxc::Grid::SetRow(scroll, 1);
    muxc::StackPanel stack;
    stack.Spacing(16);
    stack.Padding({0, 0, 0, 24});

    if (Engine_SafeMode()) {
        stack.Children().Append(Section(
            L"Safe mode",
            {ButtonRow(L"", L"Patches are off: Dia closed twice right after opening",
                       L"Turn them back on when ready.", L"Turn patches back on", [] {
                           Engine_LeaveSafeMode();
                       })}));
    }

    stack.Children().Append(UpdatesSection(hook));
    stack.Children().Append(Section(L"Preset", {PresetRow()}));

    std::vector<std::wstring> order;
    std::map<std::wstring, std::vector<mux::FrameworkElement>> sections;
    for (auto& t : Engine_Tweaks()) {
        if (t.key == L"preset" || t.key == L"checkForUpdates") continue;  // shown on top, under Preset / Updates
        if (t.key == L"shortcuts") continue;  // its own section, with a row per shortcut (below)
        std::wstring s = t.section.empty() ? L"Other" : t.section;
        if (!sections.count(s)) order.push_back(s);
        sections[s].push_back(Row(t));
    }
    for (auto& s : order) stack.Children().Append(Section(s, sections[s]));
    if (auto sc = ShortcutsSection()) stack.Children().Append(sc);

    stack.Children().Append(Section(
        L"DiaTweaks",
        {ButtonRow(L"", L"Turn off all patches", L"Dia as it comes.",
                   L"Turn all off", [] { ApplyPreset(L"none"); }),
         ButtonRow(L"", L"DiaTweaks for Windows",
                   L"Unofficial, not affiliated with The Browser Company.",
                   L"Open folder", [] {
                       ShellExecuteW(nullptr, L"open", Engine_Dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                   })}));

    scroll.Content(stack);
    root.Children().Append(scroll);
    return root;
}

// Keeps switches in step with tweaks.conf (e.g. after `diatweaks enable ...` or "Turn all off").
static void RebuildShownPages();
static void SyncToggles() {
    static thread_local bool lastSafe = Engine_SafeMode();
    if (lastSafe != Engine_SafeMode()) {
        lastSafe = Engine_SafeMode();
        RebuildShownPages();
        return;
    }
    t_syncing = true;
    for (auto& b : t_toggles)
        if (auto sw = b.sw.get()) {
            bool want = Engine_TweakOn(b.key);
            if (sw.IsOn() != want) sw.IsOn(want);
            sw.IsEnabled(!Engine_SafeMode());
        }
    for (auto& c : t_choiceSwitches)
        if (auto box = c.box.get()) {
            int want = ChoiceIndex(c.key);
            if (box.SelectedIndex() != want) box.SelectedIndex(want);
            box.IsEnabled(!Engine_SafeMode());
        }
    if (auto box = t_presetBox.get())
        if (box.SelectedIndex() != PresetIndex()) box.SelectedIndex(PresetIndex());
    SyncRestartButtons();
    t_syncing = false;
}

static bool IsOurs(const NavHook& h, const muxc::NavigationViewSelectionChangedEventArgs& a) {
    if (!h.item) return false;
    if (auto c = a.SelectedItemContainer()) return c == h.item;
    return a.SelectedItem() == h.item;
}

static void RebuildShownPages() {
    for (auto& h : t_navs)
        if (auto nav = h.nav.get(); nav && h.page && nav.Content() == h.page) {
            h.page = BuildPage(h);
            nav.Content(h.page);
        }
}

static void HookNav(InstanceHandle navH) {
    for (auto& h : t_navs)
        if (h.handle == navH && h.nav.get()) return;
    auto nav = Obj<muxc::NavigationView>(navH);
    if (!nav) return;

    // Already there (e.g. after a config reload)?
    for (auto const& it : nav.MenuItems())
        if (auto fe = it.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksPatches") return;

    muxc::NavigationViewItem item;
    item.Name(L"diatweaksPatches");
    item.Content(box_value(L"Patches"));
    muxc::FontIcon icon;
    icon.Glyph(L"");  // puzzle piece
    item.Icon(icon);
    item.Tag(box_value(L"patches"));

    try {
        auto items = nav.MenuItems();
        uint32_t at = items.Size();
        for (uint32_t i = 0; i < items.Size(); i++)
            if (auto fe = items.GetAt(i).try_as<mux::FrameworkElement>(); fe && fe.Name() == L"advanced") at = i + 1;
        items.InsertAt(at, item);
    } catch (winrt::hresult_error const& e) {
        Log("Patches: can't add to Settings menu (0x%08lx)", (unsigned long)e.code());
        return;
    }

    NavHook hook;
    hook.nav = winrt::make_weak(nav);
    hook.item = item;
    hook.handle = navH;
    t_navs.push_back(hook);

    if (auto c = nav.Content().try_as<mux::DependencyObject>()) CaptureCardLook(c);

    nav.SelectionChanged([navH](muxc::NavigationView const& sender,
                                muxc::NavigationViewSelectionChangedEventArgs const& a) {
        for (auto& h : t_navs) {
            if (h.handle != navH) continue;
            if (IsOurs(h, a)) {
                auto cur = sender.Content();
                if (!h.page || cur != h.page) h.saved = cur;
                if (auto c = cur.try_as<mux::DependencyObject>()) CaptureCardLook(c);
                h.page = BuildPage(h);
                sender.Content(h.page);
            } else if (h.page && sender.Content() == h.page) {
                sender.Content(h.saved);  // Dia switched pages inside its own content; show it again
            }
        }
    });
    Log("Patches: added to Settings");
}

static void ScanForSettings() {
    // Dia's Settings window is a NavigationView with an item named "advanced".
    for (auto adv : FindNodes(L"advanced")) {
        InstanceHandle p = Engine_Parent(adv);
        for (int i = 0; p && i < 40; i++, p = Engine_Parent(p)) {
            if (Engine_Type(p) == L"Microsoft.UI.Xaml.Controls.NavigationView") {
                HookNav(p);
                break;
            }
        }
    }
    t_navs.erase(std::remove_if(t_navs.begin(), t_navs.end(), [](const NavHook& h) { return !h.nav.get(); }),
                 t_navs.end());
}

// ---------------------------------------------------------------- states for rules

static thread_local std::map<std::wstring, bool> t_states;

bool Ui_State(const std::wstring& name) {
    auto it = t_states.find(name);
    return it != t_states.end() && it->second;
}

// Visible on screen: the element and every element above it are Visible.
static bool ShownOnScreen(mux::FrameworkElement fe) {
    for (mux::DependencyObject d = fe; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto u = d.try_as<mux::UIElement>(); u && u.Visibility() != mux::Visibility::Visible) return false;
    return true;
}

// The sidebar is open when it's shown, docked or floating over the page. Closing it collapses the
// grid that holds it.
static bool ComputeSidebarOpen() {
    for (auto h : FindNodes(L"SidebarBorder")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.ActualWidth() >= 1 && ShownOnScreen(fe)) return true;
    }
    return false;
}

// A new tab shows Dia's start page (the "Ask anything" page with its cards) instead of a website.
static bool ComputeNewTab() {
    for (auto h : FindNodes(L"CardCanvas")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.ActualWidth() >= 1 && ShownOnScreen(fe)) return true;
    }
    for (auto h : FindNodes(L"AddressRichEditBox")) {
        auto reb = Obj<muxc::RichEditBox>(h);
        if (!reb) continue;
        winrt::hstring t;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, t);
        std::wstring s(t);
        while (!s.empty() && iswspace(s.back())) s.pop_back();
        if (s.empty()) return true;
    }
    return false;
}

// Toolbar in the title bar, the move itself (TitleBarMoveOn), from the tab layout and split view given. Hide
// toolbar and the Arc URL bar in the sidebar lay the toolbar out themselves and take priority over it;
// Centered (Arc for Windows) keeps its strip, which goes up with the toolbar. Split view keeps Dia's layout
// (a toolbar in each pane). The colors stay in all of these.
static bool TitleBarMoveWanted(bool split) {
    return Engine_TweakOn(L"titleBar") && !split && !Engine_TweakOn(L"hideToolbar") &&
           !(Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") != L"windows");
}

static bool UpdateStates() {
    std::map<std::wstring, bool> now;
    now[L"sidebarOpen"] = ComputeSidebarOpen();
    now[L"newTab"] = ComputeNewTab();
    {  // split view: more than one page toolbar on screen in the same window (two windows aren't a split)
        std::map<void*, int> bars;  // per window (XAML root)
        bool split = false;
        for (auto h : FindNodes(L"NavigationBarContent"))
            if (auto fe = Obj<mux::FrameworkElement>(h); fe && ShownOnScreen(fe))
                if (auto root = fe.XamlRoot()) split |= ++bars[winrt::get_abi(root)] > 1;
        now[L"split"] = split;
    }
    // Dia's tab layout set to the top bar (Settings > Tabs): the tab strip (TabStripContentHost) sits in
    // the window's top row. Toolbar in the title bar moves that native strip below its toolbar.
    now[L"topTabs"] = false;
    for (auto h : FindNodes(L"TabStripContentHost"))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && ShownOnScreen(fe)) now[L"topTabs"] = true;
    if (now[L"topTabs"] != Ui_State(L"topTabs")) Log("tab layout: %s", now[L"topTabs"] ? "top bar" : "sidebar");
    // The toolbar is up in the title bar: its rules (tweaks.conf) hold only then.
    now[L"titleBarUp"] = TitleBarMoveWanted(now[L"split"]);
    bool changed = now != t_states;
    t_states = now;
    return changed;
}

// ---------------------------------------------------------------- code-driven tweaks

// The main browser windows on this thread: the DesktopWindowXamlSource roots that hold a sidebar.
static std::vector<InstanceHandle> BrowserRoots() {
    std::vector<InstanceHandle> roots;
    for (auto sb : FindNodes(L"SidebarBorder")) {
        InstanceHandle p = sb, last = sb;
        while (p) last = p, p = Engine_Parent(p);
        if (Engine_Type(last) == L"Microsoft.UI.Xaml.Hosting.DesktopWindowXamlSource" &&
            std::find(roots.begin(), roots.end(), last) == roots.end())
            roots.push_back(last);
    }
    return roots;
}

// The element directly under the window's ClientAreaPresenter: it paints the sidebar/tab-bar color.
static muxc::Panel WindowBackgroundPanel(InstanceHandle root) {
    InstanceHandle found = 0;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (found || r.type != L"Microsoft.UI.Xaml.Controls.Grid") return;
        InstanceHandle up = Engine_Parent(r.handle);
        if (Engine_Name(up) != L"ClientAreaPresenter") return;
        InstanceHandle p = up, last = up;
        while (p) last = p, p = Engine_Parent(p);
        if (last == root) found = r.handle;
    });
    return Obj<muxc::Panel>(found);
}

// --- Window material: Mica / Mica Alt / Acrylic behind the tabs and sidebar.
struct MaterialState {
    winrt::weak_ref<winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource> src;
    winrt::weak_ref<muxc::Panel> panel;
    muxm::Brush savedBrush{nullptr};
    muxm::Brush clear{muxm::SolidColorBrush(winrt::Windows::UI::Color{0, 0, 0, 0})};
    std::wstring applied;
    InstanceHandle root = 0;
};
static thread_local std::vector<MaterialState> t_material;

static void UpdateWindowMaterial() {
    bool on = Engine_TweakOn(L"windowMaterial");
    std::wstring kind = Engine_TweakValue(L"windowMaterial");
    if (kind.empty()) kind = L"mica";
    if (on) {
        for (auto root : BrowserRoots()) {
            bool known = false;
            for (auto& m : t_material) known |= m.root == root;
            if (known) continue;
            MaterialState m;
            m.root = root;
            m.src = winrt::make_weak(Obj<winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource>(root));
            t_material.push_back(m);
        }
    }
    for (auto& m : t_material) {
        auto src = m.src.get();
        if (!src) continue;
        std::wstring want = on ? kind : L"";
        if (m.applied == want) {
            // Dia may repaint the background; keep it see-through.
            if (on)
                if (auto p = m.panel.get(); p && p.Background() != m.clear) p.Background(m.clear);
            continue;
        }
        auto panel = m.panel.get();
        if (!panel) {
            panel = WindowBackgroundPanel(m.root);
            if (panel) m.panel = winrt::make_weak(panel), m.savedBrush = panel.Background();
        }
        if (want.empty()) {
            src.SystemBackdrop(nullptr);
            if (panel) panel.Background(m.savedBrush);
        } else {
            if (want == L"acrylic") src.SystemBackdrop(muxm::DesktopAcrylicBackdrop());
            else {
                muxm::MicaBackdrop mica;
                if (want == L"micaAlt") mica.Kind(winrt::Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
                src.SystemBackdrop(mica);
            }
            if (panel) panel.Background(m.clear);
        }
        m.applied = want;
        Log("window material: %s", want.empty() ? "off" : N(want).c_str());
    }
    if (!on)
        t_material.erase(std::remove_if(t_material.begin(), t_material.end(),
                                        [](const MaterialState& m) { return m.applied.empty(); }),
                         t_material.end());
}

// --- Sidebar colors for the toolbar (part of Toolbar in the title bar): Dia paints the toolbar strip
// (and tints its icons and the window buttons) in the site's color. With this on, the strip is
// see-through, so the sidebar's color or the window material behind it shows, and icons and text take
// the sidebar's text color.
struct LookSaved {
    winrt::weak_ref<mux::DependencyObject> el;
    mux::DependencyProperty dp{nullptr};
    wf::IInspectable value{nullptr};          // Dia's local value; null = none
    mux::Data::BindingBase binding{nullptr};  // or Dia's binding
    int64_t token = 0;
};
static thread_local std::map<std::pair<void*, void*>, LookSaved> t_look;
static thread_local muxm::Brush t_lookText{nullptr};
static thread_local bool t_lookPending = false;
static thread_local winrt::event_token t_lookToken{};
static void ScheduleAddressTextRefresh();

// Toolbar in the title bar: the toolbar comes in the sidebar's colors (with Dia's site colors up there it
// clashed, and the page's rounded top corners come with these). Off: Dia's own, adaptive colors.
static bool TitleBarOn() { return Engine_TweakOn(L"titleBar"); }
// The move itself (see TitleBarMoveWanted).
static bool TitleBarMoveOn() { return TitleBarMoveWanted(Ui_State(L"split")); }
// The sidebar's colors come with Toolbar in the title bar only: Centered (Arc for Windows) keeps Dia's
// toolbar colors, following the site, unless that's on too.
static bool ToolbarSidebar() { return TitleBarOn(); }

static muxm::Brush LookClear() {
    static thread_local muxm::Brush b = muxm::SolidColorBrush(Rgba(0, 0, 0, 0));
    return b;
}

// The sidebar's text color, taken from Dia's ⌄ button in the sidebar header (as the Arc URL bar does).
static muxm::Brush SidebarTextBrush() {
    for (auto h : FindNodes(L"OverflowButton")) {
        bool inHeader = false;
        for (auto p = Engine_Parent(h); p && !inHeader; p = Engine_Parent(p)) inHeader = Engine_Name(p) == L"WindowDragHeader";
        if (!inHeader) continue;
        if (auto c = Obj<muxc::Control>(h))
            if (auto b = c.Foreground()) return b;
    }
    return BrushRes(L"TextFillColorPrimaryBrush", Rgba(0xff, 0xff, 0xff));
}

static mux::DependencyProperty LookForegroundDp(const mux::DependencyObject& d) {
    if (d.try_as<muxc::Control>()) return muxc::Control::ForegroundProperty();
    if (d.try_as<muxc::IconElement>()) return muxc::IconElement::ForegroundProperty();
    if (d.try_as<muxc::TextBlock>()) return muxc::TextBlock::ForegroundProperty();
    if (d.try_as<muxc::ContentPresenter>()) return muxc::ContentPresenter::ForegroundProperty();
    return nullptr;
}

static muxm::Brush SidebarHoverBrush();
static muxm::Brush LookWant(const mux::DependencyProperty& dp, mux::DependencyObject d = nullptr) {
    if (dp == muxc::Control::BackgroundProperty()) return LookClear();
    if (dp == muxc::Panel::BackgroundProperty() || dp == muxc::Border::BackgroundProperty()) {
        for (int i = 0; d && i < 8; ++i, d = muxm::VisualTreeHelper::GetParent(d))
            if (auto button = d.try_as<muxc::Primitives::ButtonBase>()) {
                if (dp == muxc::Panel::BackgroundProperty() && FindByName(button, L"BackgroundBorder")) return LookClear();
                if (button.IsPressed()) return BrushRes(L"SubtleFillColorTertiaryBrush", Rgba(0xff, 0xff, 0xff, 0x0a));
                return button.IsPointerOver() ? SidebarHoverBrush() : LookClear();
            }
        return dp == muxc::Panel::BackgroundProperty() ? LookClear() : nullptr;
    }
    return t_lookText;  // foregrounds and icon fills
}

// Remember Dia's value (local or bound) for this property.
static void LookRemember(LookSaved& s, const mux::DependencyObject& d) {
    s.value = nullptr, s.binding = nullptr;
    if (auto fe = d.try_as<mux::FrameworkElement>())
        if (auto be = fe.GetBindingExpression(s.dp)) {
            s.binding = be.ParentBinding();
            return;
        }
    auto v = d.ReadLocalValue(s.dp);
    if (v && v != mux::DependencyProperty::UnsetValue()) s.value = v;
}

static void LookOverride(const mux::DependencyObject& d, const mux::DependencyProperty& dp) {
    auto key = std::make_pair(winrt::get_abi(d), winrt::get_abi(dp));
    auto want = LookWant(dp, d);
    if (!want) return;
    if (!t_look.count(key)) {
        LookSaved s;
        s.el = winrt::make_weak(d);
        s.dp = dp;
        LookRemember(s, d);
        // Dia re-tints when the site changes: put the sidebar look straight back, before the frame is drawn,
        // and keep Dia's new value for when the tweak is turned off.
        s.token = d.RegisterPropertyChangedCallback(dp, [key](mux::DependencyObject const& o, mux::DependencyProperty const& p) {
            if (!ToolbarSidebar()) return;
            auto it = t_look.find(key);
            auto want = LookWant(p, o);
            if (it == t_look.end() || !want || o.ReadLocalValue(p) == want) return;
            LookRemember(it->second, o);
            o.SetValue(p, want);
        });
        t_look[key] = s;
    }
    if (d.ReadLocalValue(dp) != want) d.SetValue(dp, want);
}

// Dia keeps each toolbar's site palette in the strip's own resources (NavigationBarBackgroundBrush,
// ButtonBackgroundPointerOver, SubtleFillColorSecondaryBrush for the address field's hover,
// ControlFillColorDefaultBrush for the Chat button, ...). Those brushes are recolored to the app's own
// values for the same keys, the ones the sidebar uses, so hover and pressed states look like the sidebar's.
struct PaletteSaved {
    winrt::weak_ref<muxm::SolidColorBrush> brush;
    winrt::Windows::UI::Color dia{}, want{};
    int64_t token = 0;
};
static thread_local std::map<void*, PaletteSaved> t_palette;

static void LookPalette(const mux::FrameworkElement& strip) {
    for (auto const& kv : strip.Resources()) {
        auto key = kv.Key().try_as<wf::IReference<winrt::hstring>>();
        auto b = kv.Value().try_as<muxm::SolidColorBrush>();
        if (!key || !b) continue;
        winrt::Windows::UI::Color want{};  // the strip itself: see-through
        if (key.Value() != L"NavigationBarBackgroundBrush") {
            auto app = Resource(key.Value().c_str()).try_as<muxm::SolidColorBrush>();
            if (!app || app == b) continue;
            want = app.Color();
        }
        void* id = winrt::get_abi(b);
        auto it = t_palette.find(id);
        if (it == t_palette.end()) {
            PaletteSaved p;
            p.brush = winrt::make_weak(b);
            p.dia = b.Color();
            // Dia recolors the palette when the site changes: keep its color for later, put ours back.
            p.token = b.RegisterPropertyChangedCallback(muxm::SolidColorBrush::ColorProperty(),
                                                        [id](mux::DependencyObject const& o, auto&&) {
                                                            auto it = t_palette.find(id);
                                                            if (it == t_palette.end()) return;
                                                            auto br = o.as<muxm::SolidColorBrush>();
                                                            if (br.Color() == it->second.want) return;
                                                            it->second.dia = br.Color();
                                                            br.Color(it->second.want);
                                                        });
            it = t_palette.emplace(id, p).first;
        }
        it->second.want = want;
        if (b.Color() != want) b.Color(want);
    }
}

// The address field: on hover Dia fills it with a site-colored brush of its own; use the sidebar's hover fill.
struct FieldHover {
    winrt::weak_ref<muxc::Border> bar;
    muxm::Brush dia{nullptr};
    int64_t token = 0;
    winrt::event_token entered{}, exited{};
    bool over = false;
};
static thread_local std::map<void*, FieldHover> t_fieldHover;

struct DefaultTrailingHover {
    mux::FrameworkElement stack{nullptr};
    mux::Data::BindingBase opacityBinding{nullptr}, hitBinding{nullptr};
    wf::IInspectable opacityLocal{nullptr}, hitLocal{nullptr};
};
static thread_local std::map<void*, DefaultTrailingHover> t_defaultTrailingHover;

static void RestoreDefaultTrailing(void* id) {
    auto it = t_defaultTrailingHover.find(id);
    if (it == t_defaultTrailingHover.end()) return;
    auto& s = it->second;
    auto restore = [&](const mux::DependencyProperty& dp, const mux::Data::BindingBase& binding, const wf::IInspectable& local) {
        if (binding) s.stack.SetBinding(dp, binding);
        else if (local && local != mux::DependencyProperty::UnsetValue()) s.stack.SetValue(dp, local);
        else s.stack.ClearValue(dp);
    };
    restore(mux::UIElement::OpacityProperty(), s.opacityBinding, s.opacityLocal);
    restore(mux::UIElement::IsHitTestVisibleProperty(), s.hitBinding, s.hitLocal);
    t_defaultTrailingHover.erase(it);
}

static void RestoreAllDefaultTrailing() {
    while (!t_defaultTrailingHover.empty()) RestoreDefaultTrailing(t_defaultTrailingHover.begin()->first);
}

static muxm::Brush SidebarHoverBrush() {
    return BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(0xff, 0xff, 0xff, 0x0f));
}

static muxm::Brush FixedAddressFill() {
    if (Engine_TweakOn(L"arcUrlBar")) return LookClear();
    if (Engine_TweakOn(L"alwaysShowAddressField"))
        return BrushRes(L"ControlFillColorDefaultBrush", Rgba(0xff, 0xff, 0xff, 0x0f));
    return nullptr;
}

static bool VisibleFill(const muxm::Brush& b) {
    if (!b || b.Opacity() == 0) return false;
    auto s = b.try_as<muxm::SolidColorBrush>();
    return !s || s.Color().A != 0;
}

static void LookField(const muxc::Border& bar) {
    void* id = winrt::get_abi(bar);
    if (!t_fieldHover.count(id)) {
        FieldHover f;
        f.bar = winrt::make_weak(bar);
        f.dia = bar.Background();
        f.token = bar.RegisterPropertyChangedCallback(muxc::Border::BackgroundProperty(), [id](mux::DependencyObject const& o, auto&&) {
            if (!ToolbarSidebar()) return;
            auto it = t_fieldHover.find(id);
            if (it == t_fieldHover.end()) return;
            auto b = o.as<muxc::Border>();
            auto cur = b.Background();
            auto fixed = FixedAddressFill();
            auto want = fixed ? fixed : SidebarHoverBrush();
            if (cur == want) return;
            if (auto solid = cur.try_as<muxm::SolidColorBrush>())
                if (auto neutral = want.try_as<muxm::SolidColorBrush>(); neutral && solid.Color() == neutral.Color()) return;
            it->second.dia = cur;
            if (fixed || it->second.over || VisibleFill(cur)) b.Background(want);
        });
        t_fieldHover[id] = f;
        // In the title bar the address editor is click-through, so Dia cannot drive its usual
        // hover state. Track the field itself when the native toolbar is selected.
        auto hover = [id](bool over) {
            if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar") || Engine_TweakOn(L"alwaysShowAddressField")) return;
            auto it = t_fieldHover.find(id);
            if (it == t_fieldHover.end()) return;
            if (it->second.over == over) return;
            it->second.over = over;
            if (auto b = it->second.bar.get()) {
                if (!over) RestoreDefaultTrailing(id);
                else if (!t_defaultTrailingHover.count(id)) {
                    if (auto stack = FindByName(b, L"UrlBarTrailingStack")) {
                        DefaultTrailingHover state;
                        state.stack = stack;
                        auto opacity = mux::UIElement::OpacityProperty(), hit = mux::UIElement::IsHitTestVisibleProperty();
                        if (auto be = stack.GetBindingExpression(opacity)) state.opacityBinding = be.ParentBinding();
                        else state.opacityLocal = stack.ReadLocalValue(opacity);
                        if (auto be = stack.GetBindingExpression(hit)) state.hitBinding = be.ParentBinding();
                        else state.hitLocal = stack.ReadLocalValue(hit);
                        t_defaultTrailingHover.emplace(id, state);
                        stack.Opacity(1);
                        stack.IsHitTestVisible(true);
                    }
                }
                b.Background(over ? SidebarHoverBrush() : LookClear());
            }
        };
        t_fieldHover[id].entered = bar.PointerEntered([hover](auto&&, auto&&) {
            hover(true);
            ScheduleAddressTextRefresh();
        });
        t_fieldHover[id].exited = bar.PointerExited([hover](wf::IInspectable const& sender,
                                                           mux::Input::PointerRoutedEventArgs const& e) {
            ScheduleAddressTextRefresh();
            auto b = sender.try_as<muxc::Border>();
            if (b) {
                auto p = e.GetCurrentPoint(b).Position();
                // PointerExited bubbles from children too. Moving from the field onto its star or
                // menu must not clear and redraw the field's hover background.
                if (p.X >= 0 && p.Y >= 0 && p.X < b.ActualWidth() && p.Y < b.ActualHeight()) return;
            }
            hover(false);
        });
    }
    auto fixed = FixedAddressFill();
    if (fixed || VisibleFill(bar.Background())) bar.Background(fixed ? fixed : SidebarHoverBrush());
}

// The address text: Dia colors it run by run inside the text (the site part dim, the page title bright,
// both in site colors). Sidebar: the bright part gets the sidebar's text color, the dim part its secondary
// text color. Left alone while you type.
struct AddressRun {
    int start, end;
    winrt::Windows::UI::Color color;
};
struct AddressSaved {
    winrt::weak_ref<muxc::RichEditBox> box;
    winrt::hstring text;
    std::vector<AddressRun> dia;  // Dia's colors, for Adaptive
};
static thread_local std::map<void*, AddressSaved> t_address;
static thread_local std::set<void*> t_addressHooked;
static void ScheduleToolbarLook();
static winrt::Windows::UI::Color SiteColorFor(mux::DependencyObject d);

static winrt::Windows::UI::Color BrushColor(const muxm::Brush& b, winrt::Windows::UI::Color fallback) {
    if (auto s = b.try_as<muxm::SolidColorBrush>()) return s.Color();
    return fallback;
}

static std::vector<AddressRun> AddressRuns(const winrt::Microsoft::UI::Text::RichEditTextDocument& doc, int len) {
    std::vector<AddressRun> runs;
    for (int i = 0; i < len && runs.size() < 64;) {
        auto r = doc.GetRange(i, i + 1);
        r.Expand(winrt::Microsoft::UI::Text::TextRangeUnit::CharacterFormat);
        int end = (std::max)(r.EndPosition(), i + 1);
        AddressRun run{(std::max)(r.StartPosition(), i), end, r.CharacterFormat().ForegroundColor()};
        runs.push_back(run);
        i = end;
    }
    return runs;
}

static void LookAddressText(const muxc::RichEditBox& box) {
    void* id = winrt::get_abi(box);
    if (!t_address.count(id)) {
        AddressSaved a;
        a.box = winrt::make_weak(box);
        t_address[id] = a;
    }
    if (t_addressHooked.insert(id).second) {
        // Dia rewrites the address (and its colors) on navigation and when you leave the field.
        box.TextChanged([](auto&&, auto&&) { ScheduleToolbarLook(); });
        box.LostFocus([](auto&&, auto&&) { ScheduleToolbarLook(); });
    }
    if (box.FocusState() != mux::FocusState::Unfocused) return;
    auto doc = box.Document();
    winrt::hstring text;
    doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, text);
    auto primary = BrushColor(t_lookText, Rgba(0xff, 0xff, 0xff));
    auto secondary = BrushColor(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)), Rgba(0xc5, 0xc5, 0xc5));
    int under = primary.R + primary.G + primary.B > 384 ? 0x2b : 0xf3;  // the bar behind: dark or light theme
    secondary = {255, (uint8_t)((secondary.R * secondary.A + under * (255 - secondary.A)) / 255),
                 (uint8_t)((secondary.G * secondary.A + under * (255 - secondary.A)) / 255),
                 (uint8_t)((secondary.B * secondary.A + under * (255 - secondary.A)) / 255)};
    primary.A = 255;
    auto runs = AddressRuns(doc, (int)text.size());
    bool plain = true;
    for (auto& r : runs) plain &= r.color == primary || r.color == secondary;
    if (plain) return;
    // The part Dia emphasizes stands out most from the site's color (darker on light sites, lighter on dark).
    auto lum = [](winrt::Windows::UI::Color c) { return 0.2126 * c.R + 0.7152 * c.G + 0.0722 * c.B; };
    double site = lum(SiteColorFor(box));
    auto contrast = [&](winrt::Windows::UI::Color c) { return std::abs(lum(c) - site); };
    double top = 0;
    for (auto& r : runs)
        if (r.end - r.start > 1 || runs.size() == 1) top = (std::max)(top, contrast(r.color));  // (not the trailing newline)
    auto& saved = t_address[id];
    saved.text = text;
    saved.dia = runs;
    doc.BatchDisplayUpdates();
    for (auto& r : runs) {
        auto range = doc.GetRange(r.start, r.end);
        range.CharacterFormat().ForegroundColor(contrast(r.color) >= top - 1 ? primary : secondary);
    }
    doc.ApplyDisplayUpdates();
}

static void AddressRestoreAll() {
    for (auto& [id, a] : t_address) {
        auto box = a.box.get();
        if (!box || a.dia.empty()) continue;
        auto doc = box.Document();
        winrt::hstring text;
        doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, text);
        if (text != a.text) continue;  // Dia has written it anew: its own colors already
        doc.BatchDisplayUpdates();
        for (auto& r : a.dia) doc.GetRange(r.start, r.end).CharacterFormat().ForegroundColor(r.color);
        doc.ApplyDisplayUpdates();
    }
    t_address.clear();
}

// Dia's color for the site in the toolbar this element is in (kept from before the palette was recolored).
static winrt::Windows::UI::Color SiteColorFor(mux::DependencyObject d) {
    auto key = box_value(L"NavigationBarBackgroundBrush");
    for (int i = 0; d && i < 40; i++, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Resources().HasKey(key))
            if (auto b = fe.Resources().Lookup(key).try_as<muxm::SolidColorBrush>()) {
                auto it = t_palette.find(winrt::get_abi(b));
                return it != t_palette.end() ? it->second.dia : b.Color();
            }
    return Rgba(0x2b, 0x2b, 0x2b);
}

static void PaletteRestoreAll() {
    RestoreAllDefaultTrailing();
    AddressRestoreAll();
    for (auto& [id, f] : t_fieldHover)
        if (auto bar = f.bar.get()) {
            bar.UnregisterPropertyChangedCallback(muxc::Border::BackgroundProperty(), f.token);
            bar.PointerEntered(f.entered);
            bar.PointerExited(f.exited);
            if (bar.Background() == SidebarHoverBrush()) bar.Background(f.dia);
        }
    t_fieldHover.clear();
    for (auto& [id, p] : t_palette)
        if (auto b = p.brush.get()) {
            b.UnregisterPropertyChangedCallback(muxm::SolidColorBrush::ColorProperty(), p.token);
            b.Color(p.dia);
        }
    t_palette.clear();
}

// Still in the toolbar or the window buttons (the Arc URL bar moves toolbar buttons into the sidebar,
// where they keep the sidebar color it gave them).
static bool LookInChrome(mux::DependencyObject d) {
    for (int i = 0; d && i < 40; i++, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>();
            fe && (fe.Name() == L"NavigationBarHost" || fe.Name() == L"RootGrid" || fe.Name() == L"diatweaksArcWinStrip" ||
                   fe.Name() == L"diatweaksTopChrome" || fe.Name() == L"TabStripContentHost"))
            return true;
    return false;
}

static bool LookInToolbar(mux::DependencyObject d) {
    for (int i = 0; d && i < 40; ++i, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe &&
            (fe.Name() == L"NavigationBarHost" || fe.Name() == L"diatweaksArcWinStrip" || fe.Name() == L"diatweaksTopChrome"))
            return true;
    return false;
}

// Dia can recolor individual address runs during a hover animation without changing
// the text. Refresh through that transition instead of waiting for the periodic tick.
static thread_local ULONGLONG t_addressRefreshUntil = 0;
static thread_local winrt::event_token t_addressRefreshToken{};
static thread_local bool t_addressRefreshPending = false;
static void ScheduleAddressTextRefresh() {
    if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar")) return;
    t_addressRefreshUntil = GetTickCount64() + 400;
    if (t_addressRefreshPending) return;
    t_addressRefreshPending = true;
    t_addressRefreshToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar") || GetTickCount64() >= t_addressRefreshUntil) {
            muxm::CompositionTarget::Rendering(t_addressRefreshToken);
            t_addressRefreshPending = false;
            return;
        }
        try {
            for (auto h : FindNodes(L"AddressRichEditBox"))
                if (auto box = Obj<muxc::RichEditBox>(h); box && LookInChrome(box)) LookAddressText(box);
        } catch (...) {
        }
    });
}

// The page can receive wheel input in its own child window. Forward only wheel
// notifications to the XAML thread; never consume the input or inspect its contents.
static LowLevelHookThread g_addressWheelHook;
static std::atomic<HWND> g_addressWheelWindow{nullptr};
static std::atomic<bool> g_addressWheelPosted{false};
static DWORD g_addressWheelThread = 0;
static constexpr UINT WM_ADDRESS_WHEEL = WM_APP + 0x573;

static LRESULT CALLBACK AddressWheelWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ADDRESS_WHEEL) {
        g_addressWheelPosted = false;
        try { ScheduleAddressTextRefresh(); } catch (...) {}
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK AddressWheelProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        auto hwnd = g_addressWheelWindow.load();
        if (pid == GetCurrentProcessId() && hwnd && !g_addressWheelPosted.exchange(true))
            if (!PostMessageW(hwnd, WM_ADDRESS_WHEEL, 0, 0)) g_addressWheelPosted = false;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static void UpdateAddressWheelHook() {
    bool on = ToolbarSidebar() && !Engine_TweakOn(L"arcUrlBar");
    if (!g_addressWheelThread) {
        if (!on) return;
        bool hasField = false;
        for (auto h : FindNodes(L"AddressRichEditBox"))
            if (auto box = Obj<muxc::RichEditBox>(h); box && box.IsLoaded()) { hasField = true; break; }
        if (!hasField) return;
        WNDCLASSW wc{};
        wc.lpfnWndProc = AddressWheelWindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksAddressWheel";
        RegisterClassW(&wc);
        auto hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return;
        g_addressWheelWindow = hwnd;
        g_addressWheelThread = GetCurrentThreadId();
    }
    if (GetCurrentThreadId() != g_addressWheelThread) return;
    static bool failed = false;
    if (!on) failed = false;
    if (on == g_addressWheelHook.Running() || (on && failed)) return;
    if (on) {
        if (!g_addressWheelHook.Start(AddressWheelProc, nullptr)) {
            failed = true;
            Log("address wheel: hook failed %lu", g_addressWheelHook.Error());
        }
    } else {
        g_addressWheelHook.Stop();
        g_addressWheelPosted = false;
    }
}

static void LookRestoreAll() {
    for (auto& [k, s] : t_look) {
        auto d = s.el.get();
        if (!d) continue;
        try {
            d.UnregisterPropertyChangedCallback(s.dp, s.token);
            if (!LookInChrome(d)) continue;
            if (s.binding) d.as<mux::FrameworkElement>().SetBinding(s.dp, s.binding);
            else if (s.value) d.SetValue(s.dp, s.value);
            else d.ClearValue(s.dp);
        } catch (...) {
        }
    }
    t_look.clear();
}

// Icons and text under the toolbar or the window buttons: buttons always (Dia colors them through their
// style), anything inside only where Dia set a color of its own.
static void LookWalk(const mux::DependencyObject& d, int depth) {
    if (!d || depth > 16) return;
    if (auto fe = d.try_as<mux::FrameworkElement>(); fe && LookInToolbar(fe)) LookPalette(fe);
    if (auto button = d.try_as<muxc::Primitives::ButtonBase>(); button && LookInToolbar(button)) {
        LookOverride(button, muxc::Control::BackgroundProperty());
        if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
            LookOverride(root, muxc::Panel::BackgroundProperty());
        if (auto border = FindByName(button, L"BackgroundBorder").try_as<muxc::Border>())
            LookOverride(border, muxc::Border::BackgroundProperty());
        static thread_local std::vector<winrt::weak_ref<muxc::Primitives::ButtonBase>> hooked;
        bool known = false;
        for (auto& w : hooked) known |= w.get() == button;
        if (!known) {
            hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
            hooked.push_back(winrt::make_weak(button));
            auto refresh = [](wf::IInspectable const& sender, auto&&) {
                if (!ToolbarSidebar()) return;
                ScheduleAddressTextRefresh();
                auto owner = sender.try_as<muxc::Primitives::ButtonBase>();
                if (owner && LookInToolbar(owner))
                    if (auto border = FindByName(owner, L"BackgroundBorder").try_as<muxc::Border>())
                        LookOverride(border, muxc::Border::BackgroundProperty());
                    else if (auto root = FindVisual(owner, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
                        LookOverride(root, muxc::Panel::BackgroundProperty());
            };
            button.PointerEntered(refresh);
            button.PointerExited(refresh);
            button.RegisterPropertyChangedCallback(muxc::Primitives::ButtonBase::IsPressedProperty(), refresh);
        }
    }
    // Not the address box: setting its foreground recolors all of its text, wiping Dia's (or our) colors
    // for the site and the title. Its text is colored run by run instead (LookAddressText).
    if (auto dp = d.try_as<muxc::RichEditBox>() ? nullptr : LookForegroundDp(d)) {
        bool own = d.try_as<muxc::Primitives::ButtonBase>() != nullptr;
        if (!own) {
            auto v = d.ReadLocalValue(dp);
            own = v && v != mux::DependencyProperty::UnsetValue();
        }
        if (!own)
            if (auto fe = d.try_as<mux::FrameworkElement>()) own = fe.GetBindingExpression(dp) != nullptr;
        if (own) LookOverride(d, dp);
    }
    if (auto path = d.try_as<muxsh::Path>(); path && path.Name() == L"ChatButtonIcon")  // a filled shape
        LookOverride(d, muxsh::Shape::FillProperty());
    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
    for (int i = 0; i < n; i++) LookWalk(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
}

// The page is a cross-compositor surface. Its own RectangleClip controls visible
// corners; a geometric clip on the outer XAML host does not round that surface.
struct SidebarPageClip {
    winrt::weak_ref<mux::FrameworkElement> element;
    winrt::Microsoft::UI::Composition::Visual visual{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip clip{nullptr};
    winrt::Windows::Foundation::Numerics::float2 topLeft{}, topRight{};
};
static thread_local std::vector<SidebarPageClip> t_sidebarPageClips;

// The page's top corners, once its toolbar is up in the title bar: rounded like the card and its outline.
// They come from a clip on Dia's native web surface, drawn by another process, and that clip's edge is
// never smoothed (in Dia too, at the bottom). Nothing XAML can draw covers it exactly: the window behind
// is a system backdrop material, not a color to match.
// Only the corners: where the page sits (its distance from the window's edges) is Dia's, or Edge-to-edge's.
static constexpr float kPageClipTop = 7;

static void UpdateSidebarPageCorners() {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    // Whenever Toolbar in the title bar is on: the toolbar is then see-through, in the sidebar's colors, so
    // the page's top edge shows whether the toolbar is up in the title bar or on the page's card (the Arc URL
    // bar in the sidebar, Hide toolbar: RoundCut keeps these corners as the toolbar slides). Not in split
    // view, where each pane's toolbar keeps Dia's layout and rounded corners under it would leave notches.
    if (!TitleBarOn() || Ui_State(L"split") || Engine_TweakOn(L"squareCorners")) {
        for (auto& state : t_sidebarPageClips) {
            if (state.element.get() && state.visual.Clip() == state.clip) {
                state.clip.TopLeftRadius(state.topLeft);
                state.clip.TopRightRadius(state.topRight);
            }
        }
        t_sidebarPageClips.clear();
        return;
    }
    // Gone, or Dia gave the page a new clip (the old one is no longer on screen).
    t_sidebarPageClips.erase(std::remove_if(t_sidebarPageClips.begin(), t_sidebarPageClips.end(),
        [](const SidebarPageClip& state) { return !state.element.get() || state.visual.Clip() != state.clip; }),
        t_sidebarPageClips.end());
    // Each tab view's page element, remembered: searching a view's whole tree every few ticks costs more
    // than checking that the one found last time is still in it (a short walk up).
    static thread_local std::map<InstanceHandle, winrt::weak_ref<mux::FrameworkElement>> pageOf;
    for (auto it = pageOf.begin(); it != pageOf.end();) it = Obj<mux::FrameworkElement>(it->first) ? std::next(it) : pageOf.erase(it);
    for (auto handle : FindNodes(L"VariantHost")) {
        auto element = Obj<mux::FrameworkElement>(handle);
        if (!element) continue;
        auto page = pageOf.count(handle) ? pageOf[handle].get() : nullptr;
        bool inside = false;
        for (mux::DependencyObject d = page; d && !inside; d = muxm::VisualTreeHelper::GetParent(d)) inside = d == element;
        if (!inside) {
            page = FindVisual(element, [](const mux::DependencyObject& node) {
                return winrt::get_class_name(node) == L"NativeAppComponent.WindowlessContentsControl";
            }).try_as<mux::FrameworkElement>();
            if (page) pageOf[handle] = winrt::make_weak(page);
            else pageOf.erase(handle);
        }
        if (!page) continue;
        auto visual = ElementCompositionPreview::GetElementChildVisual(page);
        if (!visual) continue;
        auto clip = visual.Clip().try_as<winrt::Microsoft::UI::Composition::RectangleClip>();
        if (!clip) continue;  // wait for Dia to attach the native surface
        auto known = std::find_if(t_sidebarPageClips.begin(), t_sidebarPageClips.end(),
                                  [&](const SidebarPageClip& state) { return state.clip == clip; });
        if (known != t_sidebarPageClips.end()) {
            // Dia can write its own radii back onto the same clip: keep those as its values, round again.
            auto tl = clip.TopLeftRadius(), tr = clip.TopRightRadius();
            if (tl.x != kPageClipTop || tl.y != kPageClipTop || tr.x != kPageClipTop || tr.y != kPageClipTop) {
                known->topLeft = tl, known->topRight = tr;
                clip.TopLeftRadius({kPageClipTop, kPageClipTop});
                clip.TopRightRadius({kPageClipTop, kPageClipTop});
            }
            continue;
        }
        SidebarPageClip state;
        state.element = winrt::make_weak(page);
        state.visual = visual;
        state.clip = clip;
        state.topLeft = clip.TopLeftRadius();
        state.topRight = clip.TopRightRadius();
        // Rounded like the card and its outline (see kPageClipTop).
        clip.TopLeftRadius({kPageClipTop, kPageClipTop});
        clip.TopRightRadius({kPageClipTop, kPageClipTop});
        t_sidebarPageClips.push_back(std::move(state));
    }
}

static void UnthemePopovers();
static void HookCommandBarPopovers(bool place = true);

static void UpdateToolbarLook() {
    UpdateSidebarPageCorners();
    if (!TitleBarOn()) UnthemePopovers();
    if (!ToolbarSidebar()) {
        if (!t_look.empty() || !t_palette.empty() || !t_fieldHover.empty() || !t_address.empty())
            LookRestoreAll(), PaletteRestoreAll(), t_lookText = nullptr, Log("toolbar color: adaptive");
        return;
    }
    if (TitleBarOn()) HookCommandBarPopovers(false);  // new popovers hooked: they take the sidebar's theme (ThemePopover)
    auto text = SidebarTextBrush();
    if (text != t_lookText) {
        bool first = !t_lookText;
        t_lookText = text;
        // The sidebar's color changed (theme): re-apply everywhere.
        for (auto& [k, s] : t_look)
            if (auto d = s.el.get(); d && LookWant(s.dp) == text) d.SetValue(s.dp, text);
        if (first) Log("toolbar color: sidebar");
    }
    for (auto h : FindNodes(L"NavigationBarHost")) {
        auto host = Obj<mux::DependencyObject>(h);
        if (!host || !muxm::VisualTreeHelper::GetChildrenCount(host)) continue;
        // NavigationBarHost > ContentPresenter > Grid: the Grid paints the strip.
        auto cp = muxm::VisualTreeHelper::GetChild(host, 0);
        if (muxm::VisualTreeHelper::GetChildrenCount(cp))
            if (auto strip = muxm::VisualTreeHelper::GetChild(cp, 0).try_as<muxc::Panel>()) {
                LookOverride(strip, muxc::Panel::BackgroundProperty());
                LookPalette(strip);
            }
        LookWalk(host, 0);
    }
    for (auto h : FindNodes(L"diatweaksArcWinStrip"))  // Arc (Windows): the page's controls live here
        if (auto strip = Obj<mux::DependencyObject>(h)) LookWalk(strip, 0);
    for (auto h : FindNodes(L"diatweaksTopChrome"))
        if (auto chrome = Obj<mux::DependencyObject>(h)) LookWalk(chrome, 0);
    for (auto h : FindNodes(L"AssistantBar"))
        if (auto bar = Obj<muxc::Border>(h); bar && LookInChrome(bar)) LookField(bar);
    for (auto h : FindNodes(L"AddressRichEditBox"))
        if (auto box = Obj<muxc::RichEditBox>(h); box && LookInChrome(box)) LookAddressText(box);
    for (auto h : FindNodes(L"MinimizeButton")) {  // the window buttons' grid
        auto grid = Engine_Parent(h);
        if (Engine_Name(grid) == L"RootGrid")
            if (auto g = Obj<mux::DependencyObject>(grid)) LookWalk(g, 0);
    }
    for (auto it = t_look.begin(); it != t_look.end();) it = it->second.el.get() ? std::next(it) : t_look.erase(it);
    for (auto it = t_palette.begin(); it != t_palette.end();) it = it->second.brush.get() ? std::next(it) : t_palette.erase(it);
    for (auto it = t_fieldHover.begin(); it != t_fieldHover.end();) it = it->second.bar.get() ? std::next(it) : t_fieldHover.erase(it);
    for (auto it = t_address.begin(); it != t_address.end();) it = it->second.box.get() ? std::next(it) : t_address.erase(it);
}

// Dia builds a toolbar for each tab it shows; give it the sidebar look before its first frame is drawn.
static void ScheduleToolbarLook() {
    if (t_lookPending || !ToolbarSidebar()) return;
    t_lookPending = true;
    t_lookToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_lookToken);
        t_lookPending = false;
        try {
            UpdateToolbarLook();
        } catch (...) {
        }
    });
}

// --- Square corners by the sidebar: Dia rounds the page with several unnamed borders and grids
// (radius 7) between ContentHost's parent and the page; square them all, put Dia's values back after.
struct CornerState {
    winrt::weak_ref<mux::FrameworkElement> el;
    mux::CornerRadius saved;
};
static thread_local std::vector<CornerState> t_corners;

static mux::CornerRadius GetRadius(const mux::FrameworkElement& fe, bool& ok) {
    ok = true;
    if (auto b = fe.try_as<muxc::Border>()) return b.CornerRadius();
    if (auto g = fe.try_as<muxc::Grid>()) return g.CornerRadius();
    if (auto c = fe.try_as<muxc::Control>()) return c.CornerRadius();
    if (auto cp = fe.try_as<muxc::ContentPresenter>()) return cp.CornerRadius();
    ok = false;
    return {};
}
static void SetRadius(const mux::FrameworkElement& fe, mux::CornerRadius r) {
    if (auto b = fe.try_as<muxc::Border>()) b.CornerRadius(r);
    else if (auto g = fe.try_as<muxc::Grid>()) g.CornerRadius(r);
    else if (auto c = fe.try_as<muxc::Control>()) c.CornerRadius(r);
    else if (auto cp = fe.try_as<muxc::ContentPresenter>()) cp.CornerRadius(r);
}
static bool SmallRounded(const mux::CornerRadius& r) {
    double m = (std::max)((std::max)(r.TopLeft, r.TopRight), (std::max)(r.BottomLeft, r.BottomRight));
    return m > 0 && m <= 10;
}

static void SquareUnder(const mux::DependencyObject& d, int depth) {
    if (!d || depth > 9) return;
    if (auto fe = d.try_as<mux::FrameworkElement>()) {
        // Stop at the page itself and at overlays with their own look.
        if (fe.Name() == L"NavigationChromeHost" || fe.Name() == L"FindInPageHost") return;
        bool ok;
        auto r = GetRadius(fe, ok);
        if (ok && SmallRounded(r)) {
            t_corners.push_back({winrt::make_weak(fe), r});
            SetRadius(fe, {0, 0, 0, 0});
        }
    }
    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
    for (int i = 0; i < n; i++) SquareUnder(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
}

// The web page's own bottom corners are rounded inside Dia's browser engine, which nothing outside Dia
// can switch off. Windows clips a child window at its parent's edge, so the page area is stretched a
// few pixels past the bottom of the window: the rounded corners land outside and get cut off.
struct PageStretch {
    winrt::weak_ref<mux::FrameworkElement> host;
    mux::Thickness saved{};
};
static thread_local std::vector<PageStretch> t_stretch;
static thread_local std::vector<PageStretch> t_statusLift;  // link-hover bubbles raised above the overhang
static thread_local bool t_sliding = false;  // the hidden toolbar is mid-slide; don't fight it
static const double kCornerOverhang = 9;    // > Dia's 7px corner radius

// The web page's host: Dia's ContentHost ContentControl. Other elements share the name, such as the
// ContentPresenter in a MenuFlyoutSeparator's template (Dia's profile menu puts its color row there), so
// match the type too: stretching or squaring those breaks the menu.
static std::vector<mux::FrameworkElement> PageContentHosts() {
    std::vector<mux::FrameworkElement> out;
    for (auto h : FindNodes(L"ContentHost"))
        if (auto fe = Obj<muxc::ContentControl>(h)) out.push_back(fe);
    return out;
}

// The link address bubble Dia shows at the bottom left of the page sits inside the stretched page, so
// the part that hangs past the window's bottom edge would be cut off: raise it by that much.
static void LiftStatusBubbles(const std::vector<std::pair<mux::FrameworkElement, double>>& overhangs) {
    for (auto h : FindNodes(L"StatusText")) {
        auto tb = Obj<mux::FrameworkElement>(h);
        if (!tb) continue;
        auto bubble = muxm::VisualTreeHelper::GetParent(tb).try_as<mux::FrameworkElement>();
        if (!bubble) continue;
        double lift = 0;
        for (mux::DependencyObject d = bubble; d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto it = std::find_if(overhangs.begin(), overhangs.end(), [&](auto const& o) { return o.first == d; });
            if (it != overhangs.end()) {
                lift = it->second;
                break;
            }
        }
        PageStretch* st = nullptr;
        for (auto& p : t_statusLift)
            if (p.host.get() == bubble) st = &p;
        if (!st) {
            if (lift < 0.5) continue;
            t_statusLift.push_back({winrt::make_weak(bubble), bubble.Margin()});
            st = &t_statusLift.back();
        }
        auto m = st->saved;
        m.Bottom += lift;
        auto cur = bubble.Margin();
        if (std::abs(cur.Bottom - m.Bottom) >= 0.5) bubble.Margin(m);
    }
    t_statusLift.erase(std::remove_if(t_statusLift.begin(), t_statusLift.end(),
                                      [](const PageStretch& p) { return !p.host.get(); }),
                       t_statusLift.end());
}

static void StretchPage(bool on) {
    if (!on) {
        for (auto& p : t_stretch)
            if (auto fe = p.host.get()) fe.Margin(p.saved);
        t_stretch.clear();
        for (auto& p : t_statusLift)
            if (auto fe = p.host.get()) fe.Margin(p.saved);
        t_statusLift.clear();
        return;
    }
    if (t_sliding) return;
    std::vector<std::pair<mux::FrameworkElement, double>> overhangs;  // host -> how far it hangs past the window
    for (auto const& fe : PageContentHosts()) {
        if (fe.ActualHeight() < 1) continue;
        PageStretch* st = nullptr;
        for (auto& p : t_stretch)
            if (p.host.get() == fe) st = &p;
        if (!st) {
            t_stretch.push_back({winrt::make_weak(fe), fe.Margin()});
            st = &t_stretch.back();
        }
        auto root = fe.XamlRoot() ? fe.XamlRoot().Content().try_as<mux::FrameworkElement>() : nullptr;
        if (!root) continue;
        double bottom = fe.TransformToVisual(root).TransformPoint({0, 0}).Y + fe.ActualHeight();
        double delta = root.ActualHeight() + kCornerOverhang - bottom;  // how far the page must still grow
        if (std::abs(delta) >= 0.5) {
            auto old = fe.Margin();
            auto m = old;
            m.Bottom -= delta;
            if (m.Bottom > st->saved.Bottom) m.Bottom = st->saved.Bottom;  // never shrink the page
            fe.Margin(m);
            bottom += old.Bottom - m.Bottom;
        }
        overhangs.emplace_back(fe, (std::max)(0.0, bottom - root.ActualHeight()));
    }
    LiftStatusBubbles(overhangs);
}

static void UpdateSquareCorners() {
    bool on = Engine_TweakOn(L"squareCorners");
    StretchPage(on);
    if (!on) {
        for (auto& c : t_corners)
            if (auto fe = c.el.get()) SetRadius(fe, c.saved);
        t_corners.clear();
        return;
    }
    // Re-square anything Dia rounded again (e.g. after a tab switch rebuilt the page).
    for (auto& c : t_corners)
        if (auto fe = c.el.get()) {
            bool ok;
            if (SmallRounded(GetRadius(fe, ok))) SetRadius(fe, {0, 0, 0, 0});
        }
    for (auto h : FindNodes(L"SharedSurface")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        bool ok;
        if (fe && SmallRounded(GetRadius(fe, ok))) t_corners.push_back({winrt::make_weak(fe), GetRadius(fe, ok)}), SetRadius(fe, {0, 0, 0, 0});
    }
    for (auto const& fe : PageContentHosts()) SquareUnder(fe, 0);
    t_corners.erase(std::remove_if(t_corners.begin(), t_corners.end(), [](const CornerState& c) { return !c.el.get(); }),
                    t_corners.end());
}

// --- URL bar placement (arcUrlBar): "sidebar" = Arc (address bar in the sidebar), "windows" = Arc
// (Windows) (the toolbar stays; just the site, centered in it).
static bool ArcSidebarOn() { return Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") != L"windows"; }
static bool ArcWindowsOn() { return Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") == L"windows"; }
// Bookmark in ⋯ menu: the ☆ button is hidden and the site menu (⋯) gets a Bookmark item (UpdateBookmarkInMenu).
static bool BookmarkInMenuOn() { return Engine_TweakOn(L"bookmarkInMenu"); }

// --- Always show address field: the field's background and its buttons, not just on hover.
struct FieldState {
    winrt::weak_ref<muxc::Border> bar;
    mux::Data::BindingBase binding{nullptr};
    wf::IInspectable local{nullptr};
    int64_t token = 0;
};
struct ButtonsState {
    winrt::weak_ref<mux::FrameworkElement> stack;
    mux::Data::BindingBase binding{nullptr};  // Dia binds the buttons' opacity to hover; put it back after
    double opacity = 0;
};
static thread_local std::vector<ButtonsState> t_buttons;
static thread_local std::vector<FieldState> t_field;

static void RestoreAddressFieldButtons() {
    for (auto& b : t_buttons)
        if (auto st = b.stack.get()) {
            if (b.binding) st.SetBinding(mux::UIElement::OpacityProperty(), b.binding);
            else st.Opacity(b.opacity);
        }
    t_buttons.clear();
}

static void UpdateAddressField() {
    bool on = Engine_TweakOn(L"alwaysShowAddressField") || Engine_TweakOn(L"arcUrlBar");  // (either Arc mode)
    if (Engine_TweakOn(L"arcUrlBar")) RestoreAddressFieldButtons();
    if (on) {
        // In Arc mode the pill's background is drawn by our own (persistent) row, so Dia's per-tab field
        // stays transparent and nothing about the pill changes when tabs come and go. Arc (Windows) draws
        // its own small pill around the centered site.
        auto fill = FixedAddressFill();
        for (auto h : FindNodes(L"AssistantBar")) {
            auto bar = Obj<muxc::Border>(h);
            if (!bar) continue;
            bool known = false;
            for (auto& f : t_field)
                if (f.bar.get() == bar) known = true;
            if (!known) {
                FieldState state;
                state.bar = winrt::make_weak(bar);
                auto dp = muxc::Border::BackgroundProperty();
                if (auto be = bar.GetBindingExpression(dp)) state.binding = be.ParentBinding();
                else state.local = bar.ReadLocalValue(dp);
                // Dia paints the field in the site's color on hover; put the neutral fill straight
                // back, before the frame is drawn, so the tint never shows.
                state.token = bar.RegisterPropertyChangedCallback(muxc::Border::BackgroundProperty(),
                                                    [](mux::DependencyObject const& o, auto&&) {
                                                        if (!Engine_TweakOn(L"alwaysShowAddressField") &&
                                                            !Engine_TweakOn(L"arcUrlBar"))
                                                            return;
                                                        auto want = FixedAddressFill();
                                                        auto b = o.as<muxc::Border>();
                                                        auto cur = b.Background().try_as<muxm::SolidColorBrush>();
                                                        auto w = want.try_as<muxm::SolidColorBrush>();
                                                        if (!cur || !w || cur.Color() != w.Color()) b.Background(want);
                                                    });
                t_field.push_back(state);
            }
            if (bar.Background() != fill) bar.Background(fill);
            if (bar.CornerRadius().TopLeft < 1) bar.CornerRadius({8, 8, 8, 8});
        }
        for (auto h : FindNodes(L"UrlBarTrailingStack")) {
            if (Engine_TweakOn(L"arcUrlBar")) break;  // each Arc mode saves and restores its own button bindings
            auto st = Obj<mux::FrameworkElement>(h);
            if (!st) continue;
            bool known = false;
            for (auto& b : t_buttons)
                if (b.stack.get() == st) known = true;
            if (!known) {
                ButtonsState b;
                b.stack = winrt::make_weak(st);
                b.opacity = st.Opacity();
                if (auto be = st.GetBindingExpression(mux::UIElement::OpacityProperty())) b.binding = be.ParentBinding();
                t_buttons.push_back(b);
            }
            if (st.Opacity() != 1) st.Opacity(1);
        }
    } else {
        for (auto& f : t_field)
            if (auto bar = f.bar.get()) {
                auto dp = muxc::Border::BackgroundProperty();
                bar.UnregisterPropertyChangedCallback(dp, f.token);
                if (f.binding) bar.SetBinding(dp, f.binding);
                else if (f.local && f.local != mux::DependencyProperty::UnsetValue()) bar.SetValue(dp, f.local);
                else bar.ClearValue(dp);
            }
        t_field.clear();
        RestoreAddressFieldButtons();
    }
}

// --- Profile emoji, after JaceThings/DiaTweaks' ProfileEmoji: an emoji for each profile in place of its
// dot in the profile switcher at the bottom of the sidebar, and the current profile's at the top of the
// sidebar. The option holds "Default=💼, Profile 3=🏠, 🙂": each profile by its folder in Dia's user data
// (so it keeps its emoji when renamed), or by its name as Dia shows it (turned into the folder once Dia's
// Local State says which one it is). An emoji without a profile is shown at the top for a profile that
// has none of its own.
// Each dot is a Button on a Canvas whose accessible name (and tooltip) is the profile's name; Dia draws
// the current profile's dot larger (its FontIcon's FontSize: 6 against 4) and places the dots itself
// (Canvas.Left, one 12 px slot each). Wider emoji slots are laid out in Dia's order and put straight back
// whenever Dia moves a dot, before the frame is drawn. Dia's other row of dots (SpaceIndicatorsPanel, in
// the header) stays empty on Windows, also while swiping between profiles.
struct ProfileEmojiSet {
    std::wstring fallback;
    std::vector<std::pair<std::wstring, std::wstring>> byKey;  // profile folder (or name) -> emoji
};

static std::wstring TrimSpaces(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    size_t a = 0;
    while (a < s.size() && iswspace(s[a])) a++;
    return s.substr(a);
}

static bool SameText(const std::wstring& a, const std::wstring& b) { return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0; }

static ProfileEmojiSet ParseProfileEmojis(const std::wstring& v) {
    ProfileEmojiSet set;
    for (size_t start = 0;;) {
        size_t comma = v.find(L',', start);
        std::wstring part = TrimSpaces(v.substr(start, comma == std::wstring::npos ? std::wstring::npos : comma - start));
        size_t eq = part.rfind(L'=');
        if (eq == std::wstring::npos) {
            if (!part.empty()) set.fallback = part;
        } else {
            std::wstring key = TrimSpaces(part.substr(0, eq)), emoji = TrimSpaces(part.substr(eq + 1));
            if (!key.empty() && !emoji.empty()) set.byKey.push_back({key, emoji});
        }
        if (comma == std::wstring::npos) break;
        start = comma + 1;
    }
    return set;
}

static std::wstring FormatProfileEmojis(const ProfileEmojiSet& set) {
    std::wstring out;
    for (auto& [key, emoji] : set.byKey) out += (out.empty() ? L"" : L", ") + key + L"=" + emoji;
    if (!set.fallback.empty()) out += (out.empty() ? L"" : L", ") + set.fallback;
    return out;
}

// A profile: its folder in Dia's user data (empty when unknown) and its name.
struct DiaProfile {
    std::wstring dir, name;
};

static std::wstring ProfileEmojiFor(const ProfileEmojiSet& set, const DiaProfile& p) {
    for (auto& [k, e] : set.byKey)
        if (SameText(k, p.dir)) return e;
    for (auto& [k, e] : set.byKey)
        if (SameText(k, p.name)) return e;
    return {};
}

// Dia's profiles, from its Local State (Chromium's profile.info_cache): folder and name, in Dia's order.
// Read again when the file changes (checked every 2 s at most). Shared by every UI thread.
static std::mutex g_profilesLock;
static std::vector<DiaProfile> g_diaProfiles;    // from Local State
static std::vector<DiaProfile> g_switcherOrder;  // as the switcher shows them, left to right

static std::vector<DiaProfile> DiaProfiles() {
    std::lock_guard<std::mutex> lock(g_profilesLock);
    static ULONGLONG lastCheck = 0;
    static FILETIME lastWrite{};
    static std::wstring path;
    ULONGLONG now = GetTickCount64();
    if (lastCheck && now - lastCheck < 2000) return g_diaProfiles;
    lastCheck = now;
    try {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
            path.clear();
            // Dia is packaged: its user data is in the package's LocalCache, which the process also sees
            // at the usual %LOCALAPPDATA% path.
            std::vector<std::wstring> tries;
            if (const wchar_t* la = _wgetenv(L"LOCALAPPDATA")) {
                tries.push_back(std::wstring(la) + L"\\Dia\\User Data\\Local State");
                UINT32 n = 0;
                if (GetCurrentPackageFamilyName(&n, nullptr) == ERROR_INSUFFICIENT_BUFFER && n) {
                    std::wstring fam(n, L'\0');
                    if (GetCurrentPackageFamilyName(&n, fam.data()) == ERROR_SUCCESS) {
                        fam.resize(wcslen(fam.c_str()));
                        tries.push_back(std::wstring(la) + L"\\Packages\\" + fam + L"\\LocalCache\\Local\\Dia\\User Data\\Local State");
                    }
                }
            }
            for (auto& t : tries)
                if (GetFileAttributesExW(t.c_str(), GetFileExInfoStandard, &fa)) {
                    path = t;
                    break;
                }
            if (path.empty()) return g_diaProfiles;
        }
        if (CompareFileTime(&fa.ftLastWriteTime, &lastWrite) == 0) return g_diaProfiles;
        std::ifstream in(path, std::ios::binary);
        if (!in) return g_diaProfiles;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        namespace json = winrt::Windows::Data::Json;
        json::JsonObject root{nullptr};
        if (!json::JsonObject::TryParse(winrt::to_hstring(text), root)) return g_diaProfiles;
        auto profile = root.GetNamedObject(L"profile", nullptr);
        auto cache = profile ? profile.GetNamedObject(L"info_cache", nullptr) : nullptr;
        if (!cache) return g_diaProfiles;
        std::vector<DiaProfile> list;
        auto add = [&](const std::wstring& dir) {
            if (std::any_of(list.begin(), list.end(), [&](auto& p) { return p.dir == dir; })) return;
            auto info = cache.GetNamedObject(dir, nullptr);
            if (info) list.push_back({dir, std::wstring(info.GetNamedString(L"name", L""))});
        };
        if (auto order = profile.GetNamedArray(L"profiles_order", nullptr))
            for (auto const& v : order)
                if (v.ValueType() == json::JsonValueType::String) add(std::wstring(v.GetString()));
        for (auto const& kv : cache) add(std::wstring(kv.Key()));
        g_diaProfiles = list;
        lastWrite = fa.ftLastWriteTime;
    } catch (...) {
    }
    return g_diaProfiles;
}

// Folders for profiles known by name, in order (two profiles can share a name: each takes the next one).
static std::vector<DiaProfile> ResolveProfiles(const std::vector<std::wstring>& names) {
    auto known = DiaProfiles();
    std::vector<bool> used(known.size());
    std::vector<DiaProfile> out;
    for (auto& n : names) {
        DiaProfile p{L"", n};
        for (size_t i = 0; i < known.size(); i++)
            if (!used[i] && known[i].name == n) {
                used[i] = true;
                p.dir = known[i].dir;
                break;
            }
        out.push_back(p);
    }
    return out;
}

static wf::IInspectable LocalValue(const mux::DependencyObject& d, const mux::DependencyProperty& dp) {
    auto v = d.ReadLocalValue(dp);
    return v == mux::DependencyProperty::UnsetValue() ? nullptr : v;
}
static void PutBack(const mux::DependencyObject& d, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
    if (v) d.SetValue(dp, v);
    else d.ClearValue(dp);
}

// An emoji slot: room for the glyph and a gap, like upstream's (16 + 10).
static constexpr double kPipEmojiWidth = 24, kPipEmojiSize = 14, kPipEmojiDim = 0.45;

// One key per object, whichever of its interfaces a callback hands us (the raw pointer differs: a
// Button and the DependencyObject a property callback gets are different interfaces of one object).
static void* ObjectId(const wf::IInspectable& o) { return o ? winrt::get_abi(o.as<wf::IUnknown>()) : nullptr; }

struct PipEmoji {
    winrt::weak_ref<muxc::Button> button;
    winrt::weak_ref<muxc::FontIcon> icon;
    winrt::weak_ref<muxc::TextBlock> label;
    winrt::weak_ref<muxc::Grid> root;  // the dot's RootGrid: 12 px wide and clipped to its round corners
    std::wstring emoji;
    std::wstring dir;     // its profile's folder, kept while Dia's Local State catches up with a rename
    double slot = 12;     // Dia's width for a dot
    double diaLeft = 0;   // where Dia put it
    double ourLeft = -1, ourWidth = -1;
    bool rootWidened = false;
    wf::IInspectable diaWidth{nullptr}, diaIconOpacity{nullptr}, diaRootWidth{nullptr};  // Dia's own values, put back on off
    int64_t leftToken = 0, widthToken = 0, sizeToken = 0;
};
struct SwitcherEmoji {
    winrt::weak_ref<muxc::Canvas> canvas;
    std::map<void*, PipEmoji> pips;
    wf::IInspectable diaCanvasWidth{nullptr}, diaClip{nullptr};
    double ourCanvasWidth = -1;
    muxm::RectangleGeometry ourClip{nullptr};
    int64_t canvasWidthToken = 0, clipToken = 0;
    bool busy = false;
    // The dot just clicked: shown as the current one straight away, not when Dia has finished switching
    // (it makes its dot larger only then).
    void* clicked = nullptr;
    ULONGLONG clickedAt = 0;
};
static thread_local std::map<InstanceHandle, SwitcherEmoji> t_switcherEmoji;
// Profile names the switcher showed with their folders (for the top of the sidebar, right after a rename).
static thread_local std::map<std::wstring, std::wstring> t_profileDirByName;

static void LayoutSwitcherEmoji(SwitcherEmoji& st);

static void ForgetPip(PipEmoji& p) {
    if (auto b = p.button.get()) {
        if (p.leftToken) b.UnregisterPropertyChangedCallback(muxc::Canvas::LeftProperty(), p.leftToken);
        if (p.widthToken) b.UnregisterPropertyChangedCallback(mux::FrameworkElement::WidthProperty(), p.widthToken);
        if (p.ourLeft >= 0) muxc::Canvas::SetLeft(b, p.diaLeft);
        if (p.ourWidth >= 0) PutBack(b, mux::FrameworkElement::WidthProperty(), p.diaWidth);
    }
    if (auto i = p.icon.get()) {
        if (p.sizeToken) i.UnregisterPropertyChangedCallback(muxc::FontIcon::FontSizeProperty(), p.sizeToken);
        PutBack(i, mux::UIElement::OpacityProperty(), p.diaIconOpacity);
    }
    if (auto r = p.root.get(); r && p.rootWidened) PutBack(r, mux::FrameworkElement::WidthProperty(), p.diaRootWidth);
    if (auto l = p.label.get())
        if (auto parent = muxm::VisualTreeHelper::GetParent(l).try_as<muxc::Panel>()) {
            uint32_t i;
            if (parent.Children().IndexOf(l, i)) parent.Children().RemoveAt(i);
        }
    p = {};
}

static void ForgetSwitcher(SwitcherEmoji& st) {
    st.busy = true;
    for (auto& [k, p] : st.pips) ForgetPip(p);
    st.pips.clear();
    if (auto c = st.canvas.get()) {
        if (st.canvasWidthToken) c.UnregisterPropertyChangedCallback(mux::FrameworkElement::WidthProperty(), st.canvasWidthToken);
        if (st.clipToken) c.UnregisterPropertyChangedCallback(mux::UIElement::ClipProperty(), st.clipToken);
        if (st.ourCanvasWidth >= 0) PutBack(c, mux::FrameworkElement::WidthProperty(), st.diaCanvasWidth);
        if (st.ourClip) PutBack(c, mux::UIElement::ClipProperty(), st.diaClip);
    }
    st = {};
}

static void AdoptPip(InstanceHandle h, PipEmoji& p, const muxc::Button& b) {
    p.button = winrt::make_weak(b);
    double w = b.Width();
    p.slot = std::isfinite(w) && w > 0 ? w : (b.ActualWidth() > 0 ? b.ActualWidth() : 12);
    p.diaLeft = muxc::Canvas::GetLeft(b);
    p.diaWidth = LocalValue(b, mux::FrameworkElement::WidthProperty());
    p.leftToken = b.RegisterPropertyChangedCallback(muxc::Canvas::LeftProperty(), [h](mux::DependencyObject const& o, auto&&) {
        auto it = t_switcherEmoji.find(h);
        if (it == t_switcherEmoji.end() || it->second.busy) return;
        auto pi = it->second.pips.find(ObjectId(o));
        if (pi == it->second.pips.end()) return;
        double left = muxc::Canvas::GetLeft(o.as<mux::UIElement>());
        if (std::abs(left - pi->second.ourLeft) < 0.01) return;
        pi->second.diaLeft = left;  // Dia moved it (a profile added or removed)
        LayoutSwitcherEmoji(it->second);
    });
    p.widthToken = b.RegisterPropertyChangedCallback(mux::FrameworkElement::WidthProperty(), [h](mux::DependencyObject const& o, auto&&) {
        auto it = t_switcherEmoji.find(h);
        if (it == t_switcherEmoji.end() || it->second.busy) return;
        auto pi = it->second.pips.find(ObjectId(o));
        if (pi == it->second.pips.end()) return;
        pi->second.diaWidth = LocalValue(o, mux::FrameworkElement::WidthProperty());
        LayoutSwitcherEmoji(it->second);
    });
    auto icon = FindVisual(b, [](mux::DependencyObject const& d) { return d.try_as<muxc::FontIcon>() != nullptr; }).try_as<muxc::FontIcon>();
    if (icon) {
        p.icon = winrt::make_weak(icon);
        p.diaIconOpacity = LocalValue(icon, mux::UIElement::OpacityProperty());
        // Dia makes the current profile's dot larger: dim the others' emoji, as soon as it does.
        p.sizeToken = icon.RegisterPropertyChangedCallback(muxc::FontIcon::FontSizeProperty(), [h](auto&&, auto&&) {
            auto it = t_switcherEmoji.find(h);
            if (it == t_switcherEmoji.end()) return;
            it->second.clicked = nullptr;  // Dia has caught up
            LayoutSwitcherEmoji(it->second);
        });
    }
    if (auto root = FindVisual(b, [](mux::DependencyObject const& d) { return d.try_as<muxc::Grid>() != nullptr; }).try_as<muxc::Grid>()) {
        p.root = winrt::make_weak(root);
        p.diaRootWidth = LocalValue(root, mux::FrameworkElement::WidthProperty());
    }
    b.Click([h](wf::IInspectable const& s, auto&&) {
        auto it = t_switcherEmoji.find(h);
        if (it == t_switcherEmoji.end()) return;
        it->second.clicked = ObjectId(s);
        it->second.clickedAt = GetTickCount64();
        LayoutSwitcherEmoji(it->second);
    });
}

static void LayoutSwitcherEmoji(SwitcherEmoji& st) {
    auto canvas = st.canvas.get();
    if (!canvas || st.busy) return;
    st.busy = true;
    try {
        std::vector<PipEmoji*> row;
        double maxSize = 0, minSize = 1e9;
        for (auto& [k, p] : st.pips) {
            if (!p.button.get()) continue;
            row.push_back(&p);
            if (auto i = p.icon.get()) maxSize = (std::max)(maxSize, i.FontSize()), minSize = (std::min)(minSize, i.FontSize());
        }
        std::stable_sort(row.begin(), row.end(), [](PipEmoji* a, PipEmoji* b) { return a->diaLeft < b->diaLeft; });
        bool clickedValid = st.clicked && GetTickCount64() - st.clickedAt < 1500;
        double x = 0, height = 0;
        for (auto* p : row) {
            auto b = p->button.get();
            double w = p->emoji.empty() ? p->slot : kPipEmojiWidth;
            if (std::abs(muxc::Canvas::GetLeft(b) - x) > 0.01) muxc::Canvas::SetLeft(b, x);
            p->ourLeft = x;
            if (!std::isfinite(b.Width()) || std::abs(b.Width() - w) > 0.01) b.Width(w);
            p->ourWidth = w;
            x += w;
            height = (std::max)(height, b.ActualHeight());
            auto icon = p->icon.get();
            auto label = p->label.get();
            auto root = p->root.get();
            if (p->emoji.empty()) {
                if (icon) PutBack(icon, mux::UIElement::OpacityProperty(), p->diaIconOpacity);
                if (label) label.Visibility(mux::Visibility::Collapsed);
                if (root && p->rootWidened) PutBack(root, mux::FrameworkElement::WidthProperty(), p->diaRootWidth), p->rootWidened = false;
                continue;
            }
            if (icon && icon.Opacity() != 0) icon.Opacity(0);
            // The emoji is wider than Dia's dot: widen the RootGrid too, or its round corners clip it.
            if (root && (!std::isfinite(root.Width()) || std::abs(root.Width() - w) > 0.01)) root.Width(w), p->rootWidened = true;
            if (!label) {
                auto grid = root;
                if (!grid) continue;
                label = muxc::TextBlock();
                label.Name(L"diatweaksPipEmoji");
                label.FontFamily(muxm::FontFamily(L"Segoe UI Emoji"));
                label.FontSize(kPipEmojiSize);
                label.Foreground(muxm::SolidColorBrush(Rgba(255, 255, 255)));  // (Dia's dot color is see-through)
                label.HorizontalAlignment(mux::HorizontalAlignment::Center);
                label.VerticalAlignment(mux::VerticalAlignment::Center);
                label.TextAlignment(mux::TextAlignment::Center);
                label.IsHitTestVisible(false);
                muxc::Grid::SetRowSpan(label, (std::max)(1, (int)grid.RowDefinitions().Size()));
                muxc::Grid::SetColumnSpan(label, (std::max)(1, (int)grid.ColumnDefinitions().Size()));
                grid.Children().Append(label);
                p->label = winrt::make_weak(label);
            }
            if (label.Text() != p->emoji) label.Text(p->emoji);
            if (label.Visibility() != mux::Visibility::Visible) label.Visibility(mux::Visibility::Visible);
            bool current = clickedValid ? ObjectId(b) == st.clicked
                                        : row.size() < 2 || maxSize - minSize < 0.01 || (icon && icon.FontSize() > maxSize - 0.01);
            double op = current ? 1.0 : kPipEmojiDim;
            if (label.Opacity() != op) label.Opacity(op);
        }
        // The canvas is as wide as Dia's dots (its parent centers it) and clipped to that: widen both.
        if (!std::isfinite(canvas.Width()) || std::abs(canvas.Width() - x) > 0.01) canvas.Width(x);
        st.ourCanvasWidth = x;
        if (height <= 0) height = canvas.ActualHeight();
        if (canvas.Clip() || st.ourClip) {
            if (!st.ourClip) st.ourClip = muxm::RectangleGeometry();
            auto r = st.ourClip.Rect();
            if (std::abs(r.Width - x) > 0.01 || std::abs(r.Height - height) > 0.01) st.ourClip.Rect({0, 0, (float)x, (float)height});
            if (canvas.Clip() != st.ourClip) canvas.Clip(st.ourClip);
        }
    } catch (...) {
    }
    st.busy = false;
}

static void UpdateSwitcherEmoji(bool on, const ProfileEmojiSet& set) {
    std::vector<DiaProfile> seen;
    std::set<InstanceHandle> live;
    for (auto h : FindNodes(L"SpaceSwitcherHost")) {
        auto host = Obj<mux::FrameworkElement>(h);
        if (!host) continue;
        auto canvas = FindVisual(host, [](mux::DependencyObject const& d) { return d.try_as<muxc::Canvas>() != nullptr; }).try_as<muxc::Canvas>();
        if (!canvas) continue;
        auto it = t_switcherEmoji.find(h);
        // The dots left to right, by Dia's own positions (ours are moved).
        struct Dot {
            muxc::Button b;
            double left;
            std::wstring name;
        };
        std::vector<Dot> dots;
        for (auto const& c : canvas.Children())
            if (auto b = c.try_as<muxc::Button>()) {
                double left = muxc::Canvas::GetLeft(b);
                if (it != t_switcherEmoji.end())
                    if (auto pi = it->second.pips.find(ObjectId(b)); pi != it->second.pips.end() && pi->second.button.get())
                        left = pi->second.diaLeft;
                dots.push_back({b, left, std::wstring(winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::GetName(b))});
            }
        std::stable_sort(dots.begin(), dots.end(), [](auto& a, auto& b) { return a.left < b.left; });
        std::vector<std::wstring> names;
        for (auto& d : dots) names.push_back(d.name);
        auto profiles = ResolveProfiles(names);
        // Just renamed: Dia shows the new name before its Local State has it. Same dot, same profile.
        if (it != t_switcherEmoji.end())
            for (size_t i = 0; i < dots.size(); i++)
                if (profiles[i].dir.empty())
                    if (auto pi = it->second.pips.find(ObjectId(dots[i].b)); pi != it->second.pips.end()) profiles[i].dir = pi->second.dir;
        for (auto& p : profiles)
            if (!p.dir.empty() && !p.name.empty()) t_profileDirByName[p.name] = p.dir;
        if (seen.empty()) seen = profiles;

        std::vector<std::wstring> emojis;
        bool any = false;
        for (auto& p : profiles) {
            emojis.push_back(on ? ProfileEmojiFor(set, p) : std::wstring());
            any = any || !emojis.back().empty();
        }
        if (!any) {
            if (it != t_switcherEmoji.end()) ForgetSwitcher(it->second), t_switcherEmoji.erase(it);
            continue;
        }
        live.insert(h);
        auto& st = t_switcherEmoji[h];
        if (st.canvas.get() != canvas) {
            ForgetSwitcher(st);
            st.canvas = winrt::make_weak(canvas);
            st.diaCanvasWidth = LocalValue(canvas, mux::FrameworkElement::WidthProperty());
            st.diaClip = LocalValue(canvas, mux::UIElement::ClipProperty());
            st.canvasWidthToken = canvas.RegisterPropertyChangedCallback(mux::FrameworkElement::WidthProperty(), [h](mux::DependencyObject const& o, auto&&) {
                auto it = t_switcherEmoji.find(h);
                if (it == t_switcherEmoji.end() || it->second.busy) return;
                it->second.diaCanvasWidth = LocalValue(o, mux::FrameworkElement::WidthProperty());
                LayoutSwitcherEmoji(it->second);
            });
            st.clipToken = canvas.RegisterPropertyChangedCallback(mux::UIElement::ClipProperty(), [h](mux::DependencyObject const& o, auto&&) {
                auto it = t_switcherEmoji.find(h);
                if (it == t_switcherEmoji.end() || it->second.busy) return;
                it->second.diaClip = LocalValue(o, mux::UIElement::ClipProperty());
                LayoutSwitcherEmoji(it->second);
            });
        }
        std::set<void*> present;
        for (size_t i = 0; i < dots.size(); i++) {
            void* k = ObjectId(dots[i].b);
            present.insert(k);
            auto& p = st.pips[k];
            if (!p.button.get()) AdoptPip(h, p, dots[i].b);
            p.emoji = emojis[i];
            if (!profiles[i].dir.empty()) p.dir = profiles[i].dir;
        }
        st.busy = true;  // dots Dia dropped (a profile removed)
        for (auto pi = st.pips.begin(); pi != st.pips.end();)
            if (!present.count(pi->first)) ForgetPip(pi->second), pi = st.pips.erase(pi);
            else ++pi;
        st.busy = false;
        LayoutSwitcherEmoji(st);
    }
    for (auto it = t_switcherEmoji.begin(); it != t_switcherEmoji.end();)
        if (!live.count(it->first)) ForgetSwitcher(it->second), it = t_switcherEmoji.erase(it);
        else ++it;
    if (!seen.empty()) {
        std::lock_guard<std::mutex> lock(g_profilesLock);
        g_switcherOrder = seen;
    }
}

// The current profile's name, as Dia shows it at the top of the sidebar (only with more than one profile).
static muxc::TextBlock ProfileTitle(const mux::FrameworkElement& host) {
    auto title = FindVisual(host, [](mux::DependencyObject const& d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        return fe && fe.Name() == L"TitleTextPresenter";
    });
    if (!title) return nullptr;
    return FindVisual(title, [](mux::DependencyObject const& d) { return d.try_as<muxc::TextBlock>() != nullptr; }).try_as<muxc::TextBlock>();
}

static thread_local std::vector<winrt::weak_ref<muxc::TextBlock>> t_emoji;
// Dia's profile titles we listen to, so the emoji at the top changes with the profile, not a tick later.
static thread_local std::vector<std::pair<winrt::weak_ref<muxc::TextBlock>, int64_t>> t_titleWatch;

static void RemoveHeaderEmoji(const muxc::TextBlock& tb) {
    if (auto parent = muxm::VisualTreeHelper::GetParent(tb).try_as<muxc::Panel>()) {
        uint32_t i;
        if (parent.Children().IndexOf(tb, i)) parent.Children().RemoveAt(i);
    }
}

static void UpdateHeaderEmoji(bool on, const ProfileEmojiSet& set);

static void UnwatchTitles() {
    for (auto& [w, token] : t_titleWatch)
        if (auto tb = w.get()) tb.UnregisterPropertyChangedCallback(muxc::TextBlock::TextProperty(), token);
    t_titleWatch.clear();
}

static void UpdateHeaderEmoji(bool on, const ProfileEmojiSet& set) {
    if (!on || (set.fallback.empty() && set.byKey.empty())) {
        for (auto& w : t_emoji)
            if (auto tb = w.get()) RemoveHeaderEmoji(tb);
        t_emoji.clear();
        UnwatchTitles();
        return;
    }
    t_titleWatch.erase(std::remove_if(t_titleWatch.begin(), t_titleWatch.end(), [](auto& e) { return !e.first.get(); }), t_titleWatch.end());
    for (auto h : FindNodes(L"HeaderContentHost")) {
        auto host = Obj<mux::FrameworkElement>(h);
        auto header = host ? muxm::VisualTreeHelper::GetParent(host).try_as<muxc::Grid>() : nullptr;
        if (!header) continue;
        DiaProfile current;
        if (auto title = ProfileTitle(host)) {
            current = ResolveProfiles({TrimSpaces(std::wstring(title.Text()))})[0];
            if (current.dir.empty())
                if (auto d = t_profileDirByName.find(current.name); d != t_profileDirByName.end()) current.dir = d->second;
            if (std::none_of(t_titleWatch.begin(), t_titleWatch.end(), [&](auto& e) { return e.first.get() == title; })) {
                auto token = title.RegisterPropertyChangedCallback(muxc::TextBlock::TextProperty(), [](auto&&, auto&&) {
                    try {
                        UpdateHeaderEmoji(Engine_TweakOn(L"profileEmoji"), ParseProfileEmojis(Engine_TweakValue(L"profileEmoji")));
                    } catch (...) {
                    }
                });
                t_titleWatch.push_back({winrt::make_weak(title), token});
            }
        }
        if (current.name.empty()) {  // one profile: Dia shows no name
            auto known = DiaProfiles();
            if (known.size() == 1) current = known[0];
        }
        std::wstring emoji = ProfileEmojiFor(set, current);
        if (emoji.empty()) emoji = set.fallback;
        muxc::TextBlock tb{nullptr};
        for (auto const& c : header.Children())
            if (auto fe = c.try_as<muxc::TextBlock>(); fe && fe.Name() == L"diatweaksProfileEmoji") tb = fe;
        if (emoji.empty()) {
            if (tb) RemoveHeaderEmoji(tb);
            continue;
        }
        if (!tb) {
            tb = muxc::TextBlock();
            tb.Name(L"diatweaksProfileEmoji");
            tb.FontFamily(muxm::FontFamily(L"Segoe UI Emoji"));
            tb.FontSize(16);
            tb.VerticalAlignment(mux::VerticalAlignment::Center);
            tb.HorizontalAlignment(mux::HorizontalAlignment::Left);
            tb.Margin({4, 0, 0, 0});
            tb.IsHitTestVisible(false);
            muxc::Grid::SetColumn(tb, muxc::Grid::GetColumn(host));
            muxc::Grid::SetRow(tb, muxc::Grid::GetRow(host));
            header.Children().Append(tb);
            t_emoji.push_back(winrt::make_weak(tb));
        }
        if (tb.Text() != emoji) tb.Text(emoji);
    }
}

// Entries written with a profile's name are moved to its folder once it is known, so renaming the
// profile later keeps its emoji. Entries for a profile folder Dia no longer has (the profile was deleted)
// are dropped.
static bool IsProfileFolderName(const std::wstring& k) {
    if (_wcsicmp(k.c_str(), L"Default") == 0) return true;
    if (_wcsnicmp(k.c_str(), L"Profile ", 8) != 0 || k.size() == 8) return false;
    return std::all_of(k.begin() + 8, k.end(), [](wchar_t c) { return iswdigit(c) != 0; });
}

static void KeyProfileEmojisByFolder() {
    auto set = ParseProfileEmojis(Engine_TweakValue(L"profileEmoji"));
    auto known = DiaProfiles();
    bool changed = false;
    if (!known.empty()) {
        size_t before = set.byKey.size();
        set.byKey.erase(std::remove_if(set.byKey.begin(), set.byKey.end(), [&](auto& e) {
                            return IsProfileFolderName(e.first) &&
                                   std::none_of(known.begin(), known.end(), [&](auto& p) { return SameText(p.dir, e.first); }) &&
                                   std::none_of(known.begin(), known.end(), [&](auto& p) { return SameText(p.name, e.first); });
                        }),
                        set.byKey.end());
        changed = set.byKey.size() != before;
    }
    for (auto& [k, e] : set.byKey) {
        if (std::any_of(known.begin(), known.end(), [&](auto& p) { return SameText(p.dir, k); })) continue;
        auto p = std::find_if(known.begin(), known.end(), [&](auto& p) { return SameText(p.name, k); });
        if (p == known.end() || std::any_of(set.byKey.begin(), set.byKey.end(), [&](auto& o) { return SameText(o.first, p->dir); })) continue;
        k = p->dir;
        changed = true;
    }
    if (!changed) return;
    std::wstring v = FormatProfileEmojis(set);
    Log("profile emoji: entries keyed by folder, deleted profiles dropped (%s)", N(v).c_str());
    Engine_SetTweak(L"profileEmoji", Engine_TweakOn(L"profileEmoji"), &v);
}

static void UpdateProfileSettingsEmoji(bool on);
static void HookProfileMenus();
static void ApplyPendingNewProfileEmoji();

static void UpdateProfileEmoji() {
    bool on = Engine_TweakOn(L"profileEmoji");
    auto set = ParseProfileEmojis(Engine_TweakValue(L"profileEmoji"));
    if (on) ApplyPendingNewProfileEmoji();
    if (on && !set.byKey.empty()) KeyProfileEmojisByFolder();  // (also drops deleted profiles' entries)
    UpdateSwitcherEmoji(on, set);
    UpdateHeaderEmoji(on, set);
    UpdateProfileSettingsEmoji(on);
    if (on) HookProfileMenus();
}

// Choosing a profile's emoji where Dia sets its color: an Emoji row under Color in Settings > Profiles,
// and an emoji button after the colors in the profile menu (right-click a profile's dot). Both open the
// same picker: common emoji, a box for any other (it opens the Windows emoji panel, Win+.), and Remove.
static const wchar_t* const kPickerEmoji[] = {
    L"🏠", L"💼", L"🎓", L"🎮", L"🎨", L"🎵", L"📚", L"💻",
    L"🧪", L"🛒", L"✈️", L"🌍", L"❤️", L"⭐", L"🔥", L"🌙",
    L"☀️", L"🌿", L"🐱", L"🐶", L"🍕", L"☕", L"⚽", L"🎬",
    L"📷", L"🔒", L"💰", L"🧘", L"🚀", L"💡", L"🎯", L"🏝️",
};

static void SetProfileEmoji(const DiaProfile& profile, const std::wstring& emoji) {
    auto cur = ParseProfileEmojis(Engine_TweakValue(L"profileEmoji"));
    auto& by = cur.byKey;
    by.erase(std::remove_if(by.begin(), by.end(), [&](auto& e) { return SameText(e.first, profile.dir) || SameText(e.first, profile.name); }), by.end());
    std::wstring v = TrimSpaces(emoji);
    v.erase(std::remove_if(v.begin(), v.end(), [](wchar_t c) { return c == L',' || c == L'='; }), v.end());
    if (!v.empty()) by.push_back({profile.dir.empty() ? profile.name : profile.dir, v});
    std::wstring out = FormatProfileEmojis(cur);
    Log("profile emoji: %s -> %s", N(profile.name).c_str(), N(v).c_str());
    Engine_SetTweak(L"profileEmoji", true, &out);
    UpdateProfileEmoji();
}

// Win+. : the Windows emoji panel, for the text box that has focus.
static void OpenEmojiPanel() {
    INPUT in[4] = {};
    for (auto& i : in) i.type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_LWIN;
    in[1].ki.wVk = VK_OEM_PERIOD;
    in[2].ki.wVk = VK_OEM_PERIOD, in[2].ki.dwFlags = KEYEVENTF_KEYUP;
    in[3].ki.wVk = VK_LWIN, in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, in, sizeof(INPUT));
}

static muxc::TextBlock EmojiText(const std::wstring& emoji, double size) {
    muxc::TextBlock t;
    t.Text(emoji);
    t.FontFamily(muxm::FontFamily(L"Segoe UI Emoji"));
    t.FontSize(size);
    t.Foreground(muxm::SolidColorBrush(Rgba(255, 255, 255)));
    t.HorizontalAlignment(mux::HorizontalAlignment::Center);
    t.VerticalAlignment(mux::VerticalAlignment::Center);
    t.TextAlignment(mux::TextAlignment::Center);
    t.IsHitTestVisible(false);
    return t;
}

// The picker by an element: onPick gets the emoji chosen ("" for Remove).
static void ShowEmojiPicker(const mux::FrameworkElement& anchor, const std::wstring& heading, const std::wstring& current,
                            std::function<void(const std::wstring&)> onPick) {
    muxc::Flyout flyout;
    auto weakFlyout = winrt::make_weak(flyout);
    auto pick = [weakFlyout, onPick](const std::wstring& emoji) {
        std::wstring v = TrimSpaces(emoji);
        v.erase(std::remove_if(v.begin(), v.end(), [](wchar_t c) { return c == L',' || c == L'='; }), v.end());
        onPick(v);
        if (auto f = weakFlyout.get()) f.Hide();
    };
    muxc::StackPanel root;
    root.Spacing(8);
    muxc::TextBlock title;
    title.Text(heading);
    title.FontSize(12);
    title.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
    root.Children().Append(title);

    const int cols = 8;
    muxc::Grid grid;
    grid.ColumnSpacing(2);
    grid.RowSpacing(2);
    for (int c = 0; c < cols; c++) {
        muxc::ColumnDefinition cd;
        cd.Width(mux::GridLengthHelper::Auto());
        grid.ColumnDefinitions().Append(cd);
    }
    int n = (int)(sizeof(kPickerEmoji) / sizeof(kPickerEmoji[0]));
    for (int r = 0; r < (n + cols - 1) / cols; r++) {
        muxc::RowDefinition rd;
        rd.Height(mux::GridLengthHelper::Auto());
        grid.RowDefinitions().Append(rd);
    }
    for (int i = 0; i < n; i++) {
        std::wstring e = kPickerEmoji[i];
        muxc::Button b;
        b.Content(EmojiText(e, 18));
        b.Width(36);
        b.Height(36);
        b.Padding({0, 0, 0, 0});
        b.BorderThickness({0, 0, 0, 0});
        b.Background(muxm::SolidColorBrush(e == current ? Rgba(255, 255, 255, 0x30) : Rgba(0, 0, 0, 0)));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, e);
        b.Click([pick, e](auto&&, auto&&) { pick(e); });
        muxc::Grid::SetColumn(b, i % cols);
        muxc::Grid::SetRow(b, i / cols);
        grid.Children().Append(b);
    }
    root.Children().Append(grid);

    muxc::Grid bottom;
    bottom.ColumnSpacing(8);
    muxc::ColumnDefinition b0, b1;
    b0.Width({1, mux::GridUnitType::Star});
    b1.Width(mux::GridLengthHelper::Auto());
    bottom.ColumnDefinitions().Append(b0);
    bottom.ColumnDefinitions().Append(b1);
    muxc::TextBox other;
    other.PlaceholderText(L"Any emoji (Win + .)");
    other.FontFamily(muxm::FontFamily(L"Segoe UI Emoji, Segoe UI"));
    other.MaxLength(16);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(other, L"Any emoji");
    // Like upstream (which opens the character palette): clicking the box opens the emoji panel.
    other.AddHandler(mux::UIElement::PointerPressedEvent(), winrt::box_value(mux::Input::PointerEventHandler([](auto&&, auto&&) {
                         if (auto q = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread())
                             q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, [] { OpenEmojiPanel(); });
                     })),
                     true);
    other.TextChanged([pick](wf::IInspectable const& s, auto&&) {
        std::wstring v = TrimSpaces(std::wstring(s.as<muxc::TextBox>().Text()));
        if (!v.empty()) pick(v);
    });
    bottom.Children().Append(other);
    muxc::Button remove;
    remove.Content(winrt::box_value(L"Remove"));
    remove.IsEnabled(!current.empty());
    remove.Click([pick](auto&&, auto&&) { pick(L""); });
    muxc::Grid::SetColumn(remove, 1);
    bottom.Children().Append(remove);
    root.Children().Append(bottom);

    flyout.Content(root);
    muxc::Primitives::FlyoutShowOptions opts;
    opts.Placement(muxc::Primitives::FlyoutPlacementMode::Auto);
    flyout.ShowAt(anchor, opts);
}

static void ShowEmojiPicker(const mux::FrameworkElement& anchor, const DiaProfile& profile) {
    std::wstring current = ProfileEmojiFor(ParseProfileEmojis(Engine_TweakValue(L"profileEmoji")), profile);
    Log("profile emoji: picker for %s", N(profile.name).c_str());
    ShowEmojiPicker(anchor, L"Emoji for " + profile.name, current, [profile](const std::wstring& e) { SetProfileEmoji(profile, e); });
}

// --- Settings > Profiles: an Emoji row under Color, in the selected profile's card.
// Which profile the card shows: Dia's page title says ("Profiles > Work"). (The list's own selection
// isn't used by Dia: its SelectedIndex stays -1.)
static muxc::TextBlock PaneTitle(const mux::FrameworkElement& inPane) {
    for (auto h : FindNodes(L"PaneTitleText"))
        if (auto t = Obj<muxc::TextBlock>(h); t && t.XamlRoot() == inPane.XamlRoot()) return t;
    return nullptr;
}

static std::wstring TextIn(const mux::DependencyObject& root);

static DiaProfile SelectedSettingsProfile(const mux::FrameworkElement& inPane) {
    DiaProfile none;
    auto title = PaneTitle(inPane);
    if (!title) return none;
    std::wstring t(title.Text());
    size_t sep = t.find(L" > ");
    if (sep == std::wstring::npos) return none;
    std::wstring name = TrimSpaces(t.substr(sep + 3));
    if (name.empty()) return none;
    auto known = DiaProfiles();
    DiaProfile p = ResolveProfiles({name})[0];
    if (p.dir.empty())
        if (auto d = t_profileDirByName.find(name); d != t_profileDirByName.end()) p.dir = d->second;
    // Just renamed (Local State not written yet): the list shows the profiles in Dia's order.
    if (p.dir.empty())
        for (auto h : FindNodes(L"ProfilesList"))
            if (auto lv = Obj<muxc::ListViewBase>(h); lv && lv.XamlRoot() == inPane.XamlRoot()) {
                int n = (int)lv.Items().Size();
                for (int i = 0; i < n && n == (int)known.size(); i++)
                    if (auto item = lv.ContainerFromIndex(i).try_as<mux::DependencyObject>(); item && TextIn(item).find(name) != std::wstring::npos)
                        p.dir = known[i].dir;
            }
    return p;
}

static thread_local std::vector<winrt::weak_ref<mux::DependencyObject>> t_profileListsHooked;  // (page titles watched)

static void RefreshEmojiRowButton(const muxc::Button& b) {
    auto p = SelectedSettingsProfile(b);
    std::wstring emoji = ProfileEmojiFor(ParseProfileEmojis(Engine_TweakValue(L"profileEmoji")), p);
    std::wstring tag = p.dir + L"\x1f" + p.name + L"\x1f" + emoji;
    if (b.Content() && std::wstring(unbox_value_or<winrt::hstring>(b.Tag(), L"")) == tag) return;  // (unchanged)
    muxc::StackPanel content;
    content.Orientation(muxc::Orientation::Horizontal);
    content.Spacing(8);
    if (!emoji.empty()) content.Children().Append(EmojiText(emoji, 16));
    else {
        muxc::FontIcon icon;
        icon.Glyph(L"\xE76E");  // (emoji)
        icon.FontSize(14);
        content.Children().Append(icon);
    }
    muxc::TextBlock t;
    t.Text(emoji.empty() ? L"Choose" : L"Change");
    t.VerticalAlignment(mux::VerticalAlignment::Center);
    content.Children().Append(t);
    b.Content(content);
    b.Tag(winrt::box_value(tag));
}

static void RefreshSettingsEmojiRows() {
    for (auto h : FindNodes(L"diatweaksProfileEmojiButton"))
        if (auto b = Obj<muxc::Button>(h)) RefreshEmojiRowButton(b);
}

static void UpdateProfileSettingsEmoji(bool on) {
    for (auto h : FindNodes(L"ColorSwatchStack")) {
        auto swatches = Obj<mux::FrameworkElement>(h);
        auto colorRow = swatches ? muxm::VisualTreeHelper::GetParent(swatches).try_as<muxc::Grid>() : nullptr;
        auto card = colorRow ? muxm::VisualTreeHelper::GetParent(colorRow).try_as<muxc::StackPanel>() : nullptr;
        if (!card) continue;
        mux::FrameworkElement line{nullptr}, row{nullptr};
        for (auto const& c : card.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>()) {
                if (fe.Name() == L"diatweaksProfileEmojiLine") line = fe;
                if (fe.Name() == L"diatweaksProfileEmojiRow") row = fe;
            }
        if (!on) {
            for (auto el : {line, row})
                if (el) {
                    uint32_t i;
                    if (card.Children().IndexOf(el, i)) card.Children().RemoveAt(i);
                }
            continue;
        }
        if (!row) {
            uint32_t at = 0;
            if (!card.Children().IndexOf(colorRow, at)) continue;
            // Built like Dia's own Color row (and the line between rows), with its sizes and colors.
            muxc::Border dl{nullptr};
            for (auto const& c : card.Children())
                if (auto b = c.try_as<muxc::Border>()) dl = b;
            muxc::Border ln;
            ln.Name(L"diatweaksProfileEmojiLine");
            if (dl) {
                ln.Height(dl.Height());
                ln.Background(dl.Background());
                ln.Margin(dl.Margin());
                ln.BorderBrush(dl.BorderBrush());
                ln.BorderThickness(dl.BorderThickness());
            } else {
                ln.Height(1);
                ln.Background(BrushRes(L"CardStrokeColorDefaultBrush", Rgba(255, 255, 255, 0x18)));
            }
            muxc::Grid g;
            g.Name(L"diatweaksProfileEmojiRow");
            for (auto const& cd : colorRow.ColumnDefinitions()) {
                muxc::ColumnDefinition c;
                c.Width(cd.Width());
                g.ColumnDefinitions().Append(c);
            }
            g.Padding(colorRow.Padding());
            g.Margin(colorRow.Margin());
            g.MinHeight(colorRow.MinHeight());
            g.ColumnSpacing(colorRow.ColumnSpacing());
            muxc::TextBlock label;
            label.Text(L"Emoji");
            for (auto const& c : colorRow.Children())
                if (auto t = c.try_as<muxc::TextBlock>()) {
                    if (t.Style()) label.Style(t.Style());
                    label.FontSize(t.FontSize());
                    label.FontWeight(t.FontWeight());
                    label.Foreground(t.Foreground());
                    label.Margin(t.Margin());
                    label.VerticalAlignment(t.VerticalAlignment());
                    muxc::Grid::SetColumn(label, muxc::Grid::GetColumn(t));
                    break;
                }
            g.Children().Append(label);
            muxc::Button b;
            b.Name(L"diatweaksProfileEmojiButton");
            b.HorizontalAlignment(swatches.HorizontalAlignment());
            b.VerticalAlignment(mux::VerticalAlignment::Center);
            b.Margin(swatches.Margin());
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, L"Profile emoji");
            b.Click([](wf::IInspectable const& s, auto&&) {
                auto btn = s.as<muxc::Button>();
                DiaProfile p = SelectedSettingsProfile(btn);
                if (p.dir.empty() && p.name.empty()) {
                    Log("profile emoji: Settings > Profiles shows no profile we know");
                    return;
                }
                ShowEmojiPicker(btn, p);
            });
            muxc::Grid::SetColumn(b, muxc::Grid::GetColumn(swatches));
            g.Children().Append(b);
            card.Children().InsertAt(at + 1, ln);
            card.Children().InsertAt(at + 2, g);
            row = g;
            Log("profile emoji: Emoji row added to Settings > Profiles");
        }
        // Show the profile's emoji as soon as another profile is picked (the page title changes).
        if (auto title = PaneTitle(card)) {
            mux::DependencyObject key = title;
            bool hooked = std::any_of(t_profileListsHooked.begin(), t_profileListsHooked.end(), [&](auto& w) { return w.get() == key; });
            if (!hooked) {
                title.RegisterPropertyChangedCallback(muxc::TextBlock::TextProperty(), [](auto&&, auto&&) {
                    try {
                        RefreshSettingsEmojiRows();
                    } catch (...) {
                    }
                });
                t_profileListsHooked.push_back(winrt::make_weak(key));
            }
        }
        if (auto b = FindVisual(row, [](mux::DependencyObject const& d) {
                         auto fe = d.try_as<mux::FrameworkElement>();
                         return fe && fe.Name() == L"diatweaksProfileEmojiButton";
                     }).try_as<muxc::Button>())
            RefreshEmojiRowButton(b);
    }
}

// --- The profile menu (right-click a profile's dot): an emoji button after the colors.
static thread_local DiaProfile t_menuProfile;
static thread_local winrt::weak_ref<mux::FrameworkElement> t_menuAnchor;
static thread_local ULONGLONG t_menuAt = 0;
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_menuHooked;
static thread_local bool t_menuPending = false;
static thread_local winrt::event_token t_menuToken{};

static bool InjectMenuEmoji();

static void ScheduleMenuEmoji() {
    if (t_menuPending || !Engine_TweakOn(L"profileEmoji") || GetTickCount64() - t_menuAt > 3000) return;
    t_menuPending = true;
    static thread_local int frames = 0;
    frames = 0;
    // Before the menu's first frame (and a few more, while Dia fills it in).
    t_menuToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        bool done = false;
        try {
            done = InjectMenuEmoji();
        } catch (...) {
            done = true;
        }
        if (done || ++frames > 30) {
            muxm::CompositionTarget::Rendering(t_menuToken);
            t_menuPending = false;
        }
    });
}

static void HookMenuSource(const mux::UIElement& el, std::function<DiaProfile()> who) {
    if (std::any_of(t_menuHooked.begin(), t_menuHooked.end(), [&](auto& w) { return w.get() == el; })) return;
    t_menuHooked.erase(std::remove_if(t_menuHooked.begin(), t_menuHooked.end(), [](auto& w) { return !w.get(); }), t_menuHooked.end());
    auto weakEl = winrt::make_weak(el.try_as<mux::FrameworkElement>());
    el.AddHandler(mux::UIElement::RightTappedEvent(), winrt::box_value(mux::Input::RightTappedEventHandler([who, weakEl](auto&&, auto&&) {
                      try {
                          t_menuProfile = who();
                          t_menuAnchor = weakEl;
                          t_menuAt = GetTickCount64();
                          ScheduleMenuEmoji();
                      } catch (...) {
                      }
                  })),
                  true);
    t_menuHooked.push_back(winrt::make_weak(el));
}

static void HookProfileMenus() {
    for (auto h : FindNodes(L"SpaceSwitcherHost")) {
        auto host = Obj<mux::FrameworkElement>(h);
        auto canvas = host ? FindVisual(host, [](mux::DependencyObject const& d) { return d.try_as<muxc::Canvas>() != nullptr; }).try_as<muxc::Canvas>() : nullptr;
        if (!canvas) continue;
        for (auto const& c : canvas.Children())
            if (auto b = c.try_as<muxc::Button>()) {
                auto wb = winrt::make_weak(b);
                HookMenuSource(b, [wb]() -> DiaProfile {
                    auto b = wb.get();
                    if (!b) return {};
                    std::wstring name(winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::GetName(b));
                    DiaProfile p = ResolveProfiles({name})[0];
                    for (auto& [h, st] : t_switcherEmoji)  // (just renamed: the dot knows its folder)
                        if (auto pi = st.pips.find(ObjectId(b)); pi != st.pips.end() && p.dir.empty()) p.dir = pi->second.dir;
                    if (p.dir.empty())
                        if (auto d = t_profileDirByName.find(name); d != t_profileDirByName.end()) p.dir = d->second;
                    return p;
                });
            }
    }
}

static bool InjectMenuEmoji() {
    auto anchor = t_menuAnchor.get();
    if (!anchor || !anchor.XamlRoot()) return true;
    for (auto const& pop : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(anchor.XamlRoot())) {
        auto presenter = pop.Child().try_as<muxc::MenuFlyoutPresenter>();
        if (!presenter) continue;
        // Dia's color row: a separator whose content is a row of buttons drawn as colored circles.
        muxc::StackPanel colors{nullptr};
        FindVisual(presenter, [&](mux::DependencyObject const& d) {
            auto sp = d.try_as<muxc::StackPanel>();
            if (!sp || sp.Orientation() != muxc::Orientation::Horizontal || sp.Children().Size() < 3) return false;
            int circles = 0;
            for (auto const& c : sp.Children())
                if (auto b = c.try_as<muxc::Button>())
                    if (FindVisual(b, [](mux::DependencyObject const& x) { return x.try_as<muxsh::Ellipse>() != nullptr; })) circles++;
            if (circles < 3) return false;
            colors = sp;
            return true;
        });
        if (!colors) return false;  // not filled in yet
        for (auto const& c : colors.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksMenuEmoji") return true;
        auto like = colors.Children().GetAt(0).try_as<muxc::Button>();
        DiaProfile profile = t_menuProfile;
        if (profile.name.empty() && profile.dir.empty()) return true;
        std::wstring emoji = ProfileEmojiFor(ParseProfileEmojis(Engine_TweakValue(L"profileEmoji")), profile);
        muxc::Button b;
        b.Name(L"diatweaksMenuEmoji");
        if (like) {
            if (like.Style()) b.Style(like.Style());
            double w = like.ActualWidth() > 0 ? like.ActualWidth() : like.Width();
            double hgt = like.ActualHeight() > 0 ? like.ActualHeight() : like.Height();
            if (std::isfinite(w) && w > 0) b.Width(w);
            if (std::isfinite(hgt) && hgt > 0) b.Height(hgt);
            b.Padding(like.Padding());
            b.Margin(like.Margin());
            b.Background(like.Background());
            b.BorderThickness(like.BorderThickness());
            b.CornerRadius(like.CornerRadius());
        }
        if (!emoji.empty()) b.Content(EmojiText(emoji, 15));
        else {
            muxc::FontIcon icon;
            icon.Glyph(L"\xE76E");  // (emoji)
            icon.FontSize(15);
            b.Content(icon);
        }
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, L"Emoji");
        muxc::ToolTipService::SetToolTip(b, winrt::box_value(emoji.empty() ? L"Choose an emoji" : L"Change emoji"));
        auto weakPop = winrt::make_weak(pop);
        auto weakAnchor = t_menuAnchor;
        b.Click([weakPop, weakAnchor, profile](auto&&, auto&&) {
            // The menu closes, then the picker opens by the dot. Opened while the menu is still closing,
            // the picker is dismissed with it: wait until it has closed (and focus has gone back).
            auto open = [weakAnchor, profile] {
                if (auto q = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread())
                    q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, [weakAnchor, profile] {
                        try {
                            if (auto a = weakAnchor.get()) ShowEmojiPicker(a, profile);
                        } catch (winrt::hresult_error const& e) {
                            Log("profile emoji: picker failed 0x%08lx", (unsigned long)e.code());
                        }
                    });
            };
            auto p = weakPop.get();
            if (!p || !p.IsOpen()) return open();
            auto token = std::make_shared<winrt::event_token>();
            *token = p.Closed([weakPop, token, open](auto&&, auto&&) {
                if (auto p = weakPop.get()) p.Closed(*token);
                open();
            });
            p.IsOpen(false);
        });
        colors.Children().Append(b);
        return true;
    }
    return false;
}

// --- Create Profile dialog: an Emoji row between Color and "Share data". The profile doesn't exist yet,
// so the emoji picked is held (Cancel or Esc drops it) until a new profile turns up: in the switcher by
// its name (straight away), or in Dia's Local State as a new folder (Chromium writes it seconds later).
// Dia's dialogs are built in code, without element names, so the dialog is found from its countdown
// part (DialogOTPCountdownRoot, in every dialog) and recognized by its title and its row of colors.
struct PendingProfileEmoji {
    std::wstring emoji, name;
    std::vector<std::wstring> dirsBefore;
    ULONGLONG until = 0;
};
static std::mutex g_pendingEmojiLock;
static PendingProfileEmoji g_pendingEmoji;

static void ApplyPendingNewProfileEmoji() {
    PendingProfileEmoji p;
    {
        std::lock_guard<std::mutex> lock(g_pendingEmojiLock);
        if (g_pendingEmoji.emoji.empty()) return;
        if (GetTickCount64() > g_pendingEmoji.until) {
            g_pendingEmoji = {};
            return;
        }
        p = g_pendingEmoji;
    }
    auto known = DiaProfiles();
    DiaProfile target;
    std::vector<DiaProfile> fresh;
    for (auto& k : known)
        if (std::find(p.dirsBefore.begin(), p.dirsBefore.end(), k.dir) == p.dirsBefore.end()) fresh.push_back(k);
    if (!fresh.empty()) {
        target = fresh[0];
        for (auto& f : fresh)
            if (f.name == p.name) target = f;
    } else if (!p.name.empty() && std::none_of(known.begin(), known.end(), [&](auto& k) { return k.name == p.name; })) {
        // Not in Local State yet: the switcher may already show it (by name, its folder still unknown).
        std::lock_guard<std::mutex> lock(g_profilesLock);
        for (auto& s : g_switcherOrder)
            if (s.dir.empty() && s.name == p.name) target = s;
    }
    if (target.dir.empty() && target.name.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_pendingEmojiLock);
        g_pendingEmoji = {};
    }
    Log("profile emoji: new profile %s gets %s", N(target.name).c_str(), N(p.emoji).c_str());
    SetProfileEmoji(target, p.emoji);  // (by name for now if its folder isn't known yet: moved to it later)
}

static void SetChooseButton(const muxc::Button& b, const std::wstring& emoji) {
    muxc::StackPanel content;
    content.Orientation(muxc::Orientation::Horizontal);
    content.Spacing(8);
    if (!emoji.empty()) content.Children().Append(EmojiText(emoji, 16));
    else {
        muxc::FontIcon icon;
        icon.Glyph(L"\xE76E");  // (emoji)
        icon.FontSize(14);
        content.Children().Append(icon);
    }
    muxc::TextBlock t;
    t.Text(emoji.empty() ? L"Choose" : L"Change");
    t.VerticalAlignment(mux::VerticalAlignment::Center);
    content.Children().Append(t);
    b.Content(content);
}

static std::wstring TextIn(const mux::DependencyObject& root);  // (all the text in an element)

// The dialog's content (the StackPanel with its title, fields and buttons), from any element in it.
static muxc::StackPanel DialogContent(const mux::DependencyObject& inside) {
    mux::DependencyObject d = inside;
    for (int i = 0; d && i < 30; i++) {
        auto parent = muxm::VisualTreeHelper::GetParent(d);
        auto cp = parent.try_as<muxc::ContentPresenter>();
        if (cp && cp.Name() == L"ClientAreaPresenter")
            if (auto uc = d.try_as<muxc::UserControl>()) return uc.Content().try_as<muxc::StackPanel>();
        d = parent;
    }
    return nullptr;
}

static bool InjectCreateProfileEmoji() {
    bool any = false;
    for (auto h : FindNodes(L"DialogOTPCountdownRoot")) {
        auto otp = Obj<mux::FrameworkElement>(h);
        auto root = otp ? DialogContent(otp) : nullptr;
        if (!root || root.Children().Size() < 3) continue;
        std::wstring title = TextIn(root.Children().GetAt(0));
        std::transform(title.begin(), title.end(), title.begin(), ::towlower);
        if (title.find(L"create") == std::wstring::npos || title.find(L"profile") == std::wstring::npos) continue;
        // The Color block: a label and a row of (6 or more) color buttons, in a UserControl.
        muxc::UserControl colorBlock{nullptr};
        muxc::StackPanel section{nullptr};
        for (auto const& c : root.Children())
            if (auto sp = c.try_as<muxc::StackPanel>())
                for (auto const& cc : sp.Children())
                    if (auto uc = cc.try_as<muxc::UserControl>()) {
                        auto inner = uc.Content().try_as<muxc::StackPanel>();
                        if (!inner) continue;
                        for (auto const& x : inner.Children())
                            if (auto row = x.try_as<muxc::StackPanel>(); row && row.Children().Size() >= 6 && row.Children().GetAt(0).try_as<muxc::Button>())
                                colorBlock = uc, section = sp;
                    }
        if (!colorBlock) continue;
        any = true;
        bool have = false;
        for (auto const& c : section.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksCreateEmoji") have = true;
        if (have) continue;

        auto colorInner = colorBlock.Content().try_as<muxc::StackPanel>();
        muxc::TextBlock colorLabel{nullptr};
        for (auto const& x : colorInner.Children())
            if (auto t = x.try_as<muxc::TextBlock>()) colorLabel = t;
        muxc::TextBox nameBox = FindVisual(root, [](mux::DependencyObject const& d) { return d.try_as<muxc::TextBox>() != nullptr; }).try_as<muxc::TextBox>();

        // Shared by the handlers below: what was picked, the name typed, the profiles before.
        // The emoji is held from the moment it's picked (the dialog's window closes without telling its
        // content, so "on close" can't be relied on): Cancel or Esc drops it, a new profile takes it.
        struct State {
            std::wstring emoji, name;
            std::vector<std::wstring> dirsBefore;
            bool cancelHooked = false;
        };
        auto state = std::make_shared<State>();
        for (auto& k : DiaProfiles()) state->dirsBefore.push_back(k.dir);
        auto hold = [](const std::shared_ptr<State>& st) {
            std::lock_guard<std::mutex> lock(g_pendingEmojiLock);
            if (st->emoji.empty()) g_pendingEmoji = {};
            else g_pendingEmoji = {st->emoji, st->name, st->dirsBefore, GetTickCount64() + 5 * 60 * 1000};
        };
        auto drop = [](const std::shared_ptr<State>& st) {
            std::lock_guard<std::mutex> lock(g_pendingEmojiLock);
            if (!st->emoji.empty() && g_pendingEmoji.emoji == st->emoji && g_pendingEmoji.dirsBefore == st->dirsBefore) {
                g_pendingEmoji = {};
                Log("profile emoji: Create Profile cancelled");
            }
        };
        if (nameBox) {
            state->name = TrimSpaces(std::wstring(nameBox.Text()));
            nameBox.TextChanged([state, hold](wf::IInspectable const& s, auto&&) {
                state->name = TrimSpaces(std::wstring(s.as<muxc::TextBox>().Text()));
                if (!state->emoji.empty()) hold(state);
            });
        }
        root.AddHandler(mux::UIElement::KeyDownEvent(), winrt::box_value(mux::Input::KeyEventHandler([state, drop](auto&&, mux::Input::KeyRoutedEventArgs const& e) {
                            if (e.Key() == winrt::Windows::System::VirtualKey::Escape) drop(state);
                        })),
                        true);
        auto weakRoot = winrt::make_weak(root);
        // Dia's Cancel button (the one whose text says so), looked up when an emoji is picked: by then the
        // dialog is complete.
        auto hookCancel = [state, drop, weakRoot]() {
            auto root = weakRoot.get();
            if (!root || state->cancelHooked) return;
            for (auto const& c : root.Children())
                if (c.try_as<muxc::Grid>())
                    FindVisual(c, [&](mux::DependencyObject const& d) {
                        auto b = d.try_as<muxc::Button>();
                        if (!b) return false;
                        std::wstring t = TextIn(b);
                        std::transform(t.begin(), t.end(), t.begin(), ::towlower);
                        if (t.find(L"cancel") != std::wstring::npos) {
                            b.Click([state, drop](auto&&, auto&&) { drop(state); });
                            state->cancelHooked = true;
                        }
                        return false;
                    });
        };

        muxc::StackPanel block;
        block.Name(L"diatweaksCreateEmoji");
        block.Orientation(colorInner.Orientation());
        block.Spacing(colorInner.Spacing());
        block.Margin(colorBlock.Margin());
        block.Padding(colorInner.Padding());
        muxc::TextBlock label;
        label.Text(L"Emoji");
        if (colorLabel) {
            if (colorLabel.Style()) label.Style(colorLabel.Style());
            label.FontSize(colorLabel.FontSize());
            label.FontWeight(colorLabel.FontWeight());
            label.Foreground(colorLabel.Foreground());
            label.Margin(colorLabel.Margin());
        }
        block.Children().Append(label);
        muxc::Button choose;
        choose.HorizontalAlignment(mux::HorizontalAlignment::Left);
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(choose, L"Profile emoji");
        SetChooseButton(choose, L"");
        auto weakChoose = winrt::make_weak(choose);
        choose.Click([state, weakChoose, hold, hookCancel](auto&&, auto&&) {
            auto b = weakChoose.get();
            if (!b) return;
            ShowEmojiPicker(b, L"Emoji for the new profile", state->emoji, [state, weakChoose, hold, hookCancel](const std::wstring& e) {
                state->emoji = e;
                if (auto b = weakChoose.get()) SetChooseButton(b, e);
                hookCancel();
                hold(state);
                Log("profile emoji: holding %s for the new profile", N(e).c_str());
            });
        });
        block.Children().Append(choose);

        // Dia sized the dialog's window to its content before the row was added: make it that much taller
        // (half up, half down, so it stays centered), once the row has its height.
        auto grown = std::make_shared<bool>(false);
        double spacing = section.Spacing();
        block.SizeChanged([grown, spacing](wf::IInspectable const& s, mux::SizeChangedEventArgs const& e) {
            if (*grown || e.NewSize().Height <= 0) return;
            *grown = true;
            try {
                auto xr = s.as<mux::FrameworkElement>().XamlRoot();
                auto aw = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(xr.ContentIslandEnvironment().AppWindowId());
                if (!aw) return;
                int d = (int)std::lround((e.NewSize().Height + spacing) * xr.RasterizationScale());
                auto pos = aw.Position();
                auto size = aw.Size();
                aw.MoveAndResize({pos.X, pos.Y - d / 2, size.Width, size.Height + d});
            } catch (winrt::hresult_error const& err) {
                Log("profile emoji: couldn't resize the dialog (0x%08lx)", (unsigned long)err.code());
            }
        });

        uint32_t at = 0;
        if (!section.Children().IndexOf(colorBlock, at)) continue;
        section.Children().InsertAt(at + 1, block);
        Log("profile emoji: Emoji row added to Create Profile");
    }
    return any;
}

static thread_local bool t_createPending = false;
static thread_local winrt::event_token t_createToken{};

// A dialog was added: look for the Create Profile one before it's drawn (and a few frames more, while
// Dia fills it in).
static void ScheduleCreateProfileEmoji() {
    if (t_createPending || !Engine_TweakOn(L"profileEmoji")) return;
    t_createPending = true;
    static thread_local int frames = 0;
    frames = 0;
    t_createToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        bool done = false;
        try {
            done = InjectCreateProfileEmoji();
        } catch (...) {
            done = true;
        }
        if (done || ++frames > 20) {
            muxm::CompositionTarget::Rendering(t_createToken);
            t_createPending = false;
        }
    });
}

// --- Tidy Tabs, after JaceThings/DiaTweaks' TidyTabs: a row at the top of the tab list with a line and
// Tidy (a broom) and Clear buttons (Settings > Patches > Tidy Tabs: shown always or on hover, icons
// only or with text, which buttons). On hover it stays shut until the pointer comes near the top of the
// tabs, then eases open (0.2 s). Tidy asks Dia's chat to group the tabs (its GroupTabs tool makes,
// names and colors the groups); meanwhile the line rolls as a wave, until the chat is done. Clear runs
// Dia's own Close all tabs and confirms it.
// Without pinned tabs Dia's own divider (TabSeparatorRow, "↓ Clear") only exists while Close All Tabs
// asks to confirm, so the row is ours. It sits above Dia's TabListScrollViewer (moved down by the row's
// height), so it stays put while the tabs scroll. With pinned tabs Dia keeps its divider for good
// between them and the other tabs, with its own "Clear Tabs" button: then the buttons go into that
// divider instead, in place of Dia's Clear Tabs, and its line is the one that waves (see BuildTidySep).
static bool DiaIsForeground();
static mux::FrameworkElement FirstIn(const mux::DependencyObject& root,
                                     const std::function<bool(const mux::FrameworkElement&)>& want);
static const wchar_t* kTidyPrompt =
    L"Group my open tabs by topic using only their titles and addresses. Just make the groups; no need to reply.";
static std::wstring TidyPrompt();  // (kTidyPrompt, told to leave pinned tabs alone when there are some)
static const double kTidyRowH = 24, kTidyInset = 11, kTidyBroom = 22, kTidyGap = 6;
static const double kWaveLen = 10, kWaveAmp = 2.25, kWaveBox = 9;
static const wchar_t kChatBusyGlyph = L'';  // the panel's send button while Dia's chat works (Stop)

struct TidyLook {  // the Tidy Tabs options
    bool always, text, tidy, clear;
    std::wstring key() const { return std::wstring(text ? L"t" : L"i") + (tidy ? L"T" : L"") + (clear ? L"C" : L""); }
};
static TidyLook TidyOptions() {
    auto b = Engine_TweakValue(L"tidyTabsButtons");
    return {Engine_TweakValue(L"tidyTabsShow") == L"always", Engine_TweakValue(L"tidyTabsStyle") != L"icons",
            b != L"clear", b != L"tidy"};
}

struct TidyRow {
    winrt::weak_ref<muxc::ScrollViewer> scroll;  // Dia's TabListScrollViewer
    winrt::weak_ref<muxc::Grid> root;            // Dia's RootGrid (holds the scroll viewer and our row)
    winrt::weak_ref<muxc::Grid> row;
    winrt::weak_ref<mux::UIElement> line;  // ours, or (sep) Dia's divider line
    winrt::weak_ref<muxc::Canvas> waveBox;
    winrt::weak_ref<muxsh::Path> wave;
    winrt::weak_ref<muxc::Border> tidyBtn, clearBtn;
    muxm::SolidColorBrush tidyTint{nullptr}, clearTint{nullptr};
    std::wstring look;  // the options it was built with (rebuilt when they change)
    bool hoverTidy = false, hoverClear = false;
    mux::Thickness diaMargin{};
    winrt::event_token moved{}, exited{};
    double progress = 0, target = 0, waveW = -1;
    ULONGLONG hideAt = 0;
    bool hovered = false, waving = false;
    bool eligible = false;  // enough tabs below the line for its buttons
    bool strip = false;     // tabs on top: icons at the right end of the tab strip (no line)
    winrt::weak_ref<mux::FrameworkElement> stripHost;  // (strip) Dia's TabStripContentHost, narrowed to make room
    bool reserved = false;  // (strip) its margin narrowed (diaMargin holds Dia's)
    winrt::Windows::UI::Color stripColor{0xff, 0xff, 0xff, 0xff};  // (strip) the color of Dia's + (follows the bar)
    bool sep = false;  // pinned tabs: the buttons sit in Dia's own divider below them (no row of ours)
    winrt::weak_ref<muxc::Grid> sepGrid;            // (sep) Dia's TabSeparatorRow
    winrt::weak_ref<muxc::Button> diaClear;         // (sep) Dia's Clear Tabs button, kept out of sight
    wf::IInspectable diaClearMaxW{nullptr}, diaSepHit{nullptr};  // (sep) Dia's own values, put back on removal
    int64_t sepHitToken = 0;                        // (sep) keeps the divider clickable
    ULONGLONG hitWindow = 0;                        // (sep) Dia turning hit testing back off: how often...
    int hitFights = 0;
    bool hitGaveUp = false;                         // ...and, if it keeps doing so, we stop (no tug of war)
};
static thread_local std::vector<std::shared_ptr<TidyRow>> t_tidyRows;
static thread_local winrt::event_token t_tidyFrame{};
static thread_local bool t_tidyAnimating = false;

// The click's steps (run every frame while busy). The prompt goes to Dia's chat panel (what its Chat
// button opens), kept out of sight: no tab, no command bar. Dia draws the chat in its own Chromium
// window, placed where the panel (AssistantPanelHost) is in the layout. Before the Chat button is
// pressed the panel is parked past the window's right edge (a negative right margin as wide as it is):
// it keeps its size, so the chat loads and works as usual, but it takes no room and is clipped away,
// so nothing shows and the page doesn't move. The prompt is typed into it, Dia answers as usual, and
// once the groups land the panel's Close button shuts it and the panel gets its place back.
struct TidyRun {
    int step = 0;  // 0 idle, 1 panel opening, 2 new chat, 3 typing, 4 sent: waiting for the groups
    ULONGLONG at = 0, clicked = 0, changedAt = 0;
    std::wstring before;   // the tab list's shape once the chat is under way
    bool opened = false;   // we opened the panel (so we close it)
    bool squeezed = false; // the panel is parked off the window's edge
    double parkW = 0;      // how far (its width, measured once)
    int tries = 0;         // prompts typed (retried until the chat takes one)
    bool seenWorking = false;  // Dia's chat was seen working on it
    winrt::weak_ref<mux::FrameworkElement> panel;
    winrt::weak_ref<mux::FrameworkElement> parked;  // what's parked: the panel's group (panel + resize handle)
    wf::IInspectable diaMargin{nullptr}, diaWidth{nullptr};  // its own values, put back after
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, wf::IInspectable>> caps;  // page edges held at 0
};
static thread_local TidyRun t_tidy;
static thread_local ULONGLONG t_tidyUnparkBy = 0;  // after a tidy: the panel stays parked until it has shut
static thread_local ULONGLONG t_tidyQuietUntil = 0;  // toolbar focus ignored until then (see UpdateHiddenToolbar)
static thread_local std::set<HWND> t_tidyMasked;     // chat windows given an empty region (never painted)
static thread_local std::set<HWND> t_tidyWndsBefore; // page windows at the click

static bool TidyBusy() { return t_tidy.step != 0; }
bool Tidy_Quiet() { return TidyBusy() || t_tidyUnparkBy || GetTickCount64() < t_tidyQuietUntil; }

// Dia's Chromium windows (pages, and the chat) in this process.
template <class F>
static void ForEachChromeWindow(F fn) {
    EnumWindows([](HWND top, LPARAM l) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(top, &pid);
        if (pid != GetCurrentProcessId()) return TRUE;
        EnumChildWindows(top, [](HWND h, LPARAM l) -> BOOL {
            wchar_t cls[64];
            GetClassNameW(h, cls, 64);
            if (!wcscmp(cls, L"Chrome_WidgetWin_1")) (*(F*)l)(h);
            return TRUE;
        }, l);
        return TRUE;
    }, (LPARAM)&fn);
}

// The chat's window is new each time and Dia shows it where the panel would be for a moment as the
// panel opens: an empty region keeps it from ever being painted, wherever it is. (Only chat-sized
// windows that weren't there at the click, while the panel opens.)
static void MaskNewChatWindows() {
    ForEachChromeWindow([](HWND h) {
        if (t_tidyWndsBefore.count(h) || t_tidyMasked.count(h)) return;
        RECT r;
        if (!GetWindowRect(h, &r) || r.right - r.left > 1000) return;
        SetWindowRgn(h, CreateRectRgn(0, 0, 0, 0), TRUE);
        t_tidyMasked.insert(h);
    });
}

static void UnmaskChatWindows() {
    for (HWND h : t_tidyMasked)
        if (IsWindow(h)) SetWindowRgn(h, nullptr, TRUE);
    t_tidyMasked.clear();
}

static void SendKeys(std::initializer_list<std::pair<WORD, bool>> keys);
static mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name);

// All the text in an element.
static std::wstring TextIn(const mux::DependencyObject& root) {
    std::wstring s;
    FirstIn(root, [&](const mux::FrameworkElement& fe) {
        if (auto tb = fe.try_as<muxc::TextBlock>()) s += std::wstring(tb.Text()) + L"\n";
        return false;
    });
    return s;
}

// The tab list's shape: rows, and how many are taller than a tab (groups). Changes when the groups land.
static std::wstring TabListShape() {
    std::wstring s;
    for (auto h : FindNodes(L"RowsPanel"))
        if (auto rows = Obj<muxc::StackPanel>(h); rows && rows.ActualHeight() > 0 && rows.Children().Size())
            if (auto canvas = rows.Children().GetAt(0).try_as<muxc::Canvas>()) {
                int n = 0, tall = 0;
                for (auto const& c : canvas.Children()) {
                    n++;
                    if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.ActualHeight() > 40) tall++;
                }
                s += std::to_wstring(n) + L"/" + std::to_wstring(tall) + L";";
            }
    return s;
}

// Dia's Chat button (in each page toolbar). It lives in ChatButtonHost's content even while the
// Hide Chat button tweak keeps that host collapsed, so it can still be pressed from here.
static muxc::Button DiaChatButton() {
    for (auto h : FindNodes(L"ChatButtonHost")) {
        auto host = Obj<muxc::ContentControl>(h);
        if (!host || !host.IsLoaded()) continue;
        std::function<muxc::Button(wf::IInspectable const&)> find = [&](wf::IInspectable const& o) -> muxc::Button {
            if (auto b = o.try_as<muxc::Button>(); b && b.Name() == L"ChatButton") return b;
            if (auto p = o.try_as<muxc::Panel>())
                for (auto const& c : p.Children())
                    if (auto b = find(c)) return b;
            if (auto bd = o.try_as<muxc::Border>()) return find(bd.Child());
            return nullptr;
        };
        if (auto b = find(host.Content())) return b;
    }
    return nullptr;
}

// Presses a button, even a collapsed one: its host is shown (invisibly) for one layout pass.
static bool PressButton(const muxc::Button& b, const char* what) {
    if (!b) return Log("tidy: no %s button", what), false;
    mux::UIElement hidden{nullptr};
    for (mux::DependencyObject d = b; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Visibility() == mux::Visibility::Collapsed) {
            hidden = fe;
            break;
        }
    double op = hidden ? hidden.Opacity() : 1;
    bool ok = false;
    try {
        if (hidden) hidden.Opacity(0), hidden.Visibility(mux::Visibility::Visible), hidden.UpdateLayout();
        winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
        ok = true;
    } catch (winrt::hresult_error const& e) {
        Log("tidy: %s button: 0x%08lx", what, (unsigned long)e.code());
    }
    if (hidden) hidden.Visibility(mux::Visibility::Collapsed), hidden.Opacity(op);
    return ok;
}

bool Tidy_PressChatButton() { return PressButton(DiaChatButton(), "Chat"); }  // (also `diatweaks probe CHATBUTTON`)
// `diatweaks probe PRESS:<name>`: the first button of that name that's on screen.
bool Ui_PressShownButton(const std::wstring& name) {
    for (auto h : FindNodes(name))
        if (auto b = Obj<muxc::Button>(h); b && ShownOnScreen(b)) return PressButton(b, "probe");
    return false;
}

// Dia's chat panel host (in the window the broom is in: the one on screen).
static mux::FrameworkElement ChatPanelHost() {
    for (auto h : FindNodes(L"AssistantPanelHost"))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && fe.IsLoaded()) return fe;
    return nullptr;
}

static bool ChatPanelShown(const mux::FrameworkElement& host) {
    return host && host.Visibility() == mux::Visibility::Visible && host.ActualHeight() > 0;
}

static void Squeeze(const mux::FrameworkElement& host);
// Dia sets the panel's margin itself as it opens and closes it; while parked, ours goes straight back,
// before the frame is drawn (a frame with Dia's margin shows the chat and shrinks the page).
static void Park(const mux::FrameworkElement& el);
// Dia sets these itself as it opens and closes the panel; while parked, ours go straight back, before
// the frame is drawn (a frame with Dia's values shows the chat and narrows the page).
static void WatchParked(const mux::FrameworkElement& el) {
    static thread_local winrt::weak_ref<mux::FrameworkElement> watched;
    if (watched.get() == el) return;
    watched = winrt::make_weak(el);
    auto again = [](mux::DependencyObject const& o, mux::DependencyProperty const&) {
        static thread_local bool busy = false;
        auto fe = o.try_as<mux::FrameworkElement>();
        if (busy || !fe || !t_tidy.squeezed || t_tidy.parked.get() != fe) return;
        busy = true;
        try {
            Park(fe);
        } catch (...) {
        }
        busy = false;
    };
    el.RegisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(), again);
    el.RegisterPropertyChangedCallback(mux::FrameworkElement::WidthProperty(), again);
}

// Pinned to a width and pushed out by exactly that much: it keeps its size (the chat loads and works as
// usual) but takes no room in the layout, past the window's right edge.
static void Park(const mux::FrameworkElement& el) {
    double w = t_tidy.parkW;
    if (el.Width() != w) el.Width(w);
    auto m = el.Margin();
    if (std::abs(m.Right + w) > 0.5 || m.Left != 0) el.Margin({0, m.Top, -w, m.Bottom});
    if (el.Opacity() != 0) el.Opacity(0);
    if (el.IsHitTestVisible()) el.IsHitTestVisible(false);
}

// With the chat open Dia draws the page as a card, with gaps on its edges; with it shut they're all 0.
// While parked they're held at 0, so the page keeps its size.
static void CapPageEdges() {
    if (!t_tidy.caps.empty()) return;
    for (auto const& host : PageContentHosts()) {
        if (!host.IsLoaded()) continue;
        auto card = FirstIn(host, [](const mux::FrameworkElement& fe) {
            auto g = fe.try_as<muxc::Grid>();
            return g && g.RowDefinitions().Size() == 3 && g.ColumnDefinitions().Size() == 3;
        }).try_as<muxc::Grid>();
        if (!card) continue;
        for (auto const& c : card.Children()) {
            auto fe = c.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            int r = muxc::Grid::GetRow(fe), col = muxc::Grid::GetColumn(fe);
            auto dp = (r != 1 && col == 1)   ? mux::FrameworkElement::MaxHeightProperty()
                      : (r == 1 && col != 1) ? mux::FrameworkElement::MaxWidthProperty()
                                             : nullptr;
            if (!dp) continue;
            t_tidy.caps.push_back({winrt::make_weak(fe), fe.ReadLocalValue(dp)});
            fe.SetValue(dp, box_value(0.0));
        }
    }
}

static void UncapPageEdges() {
    for (auto& [w, v] : t_tidy.caps)
        if (auto fe = w.get()) {
            int r = muxc::Grid::GetRow(fe);
            auto dp = r != 1 ? mux::FrameworkElement::MaxHeightProperty() : mux::FrameworkElement::MaxWidthProperty();
            if (!v || v == mux::DependencyProperty::UnsetValue()) fe.ClearValue(dp);
            else fe.SetValue(dp, v);
        }
    t_tidy.caps.clear();
}

static void Squeeze(const mux::FrameworkElement& host) {
    if (!host) return;
    if (!t_tidy.squeezed) {
        mux::FrameworkElement el = host;
        if (auto g = muxm::VisualTreeHelper::GetParent(host).try_as<mux::FrameworkElement>(); g && g.Name() == L"AssistantPanelGroup")
            el = g;
        t_tidy.panel = winrt::make_weak(host);
        t_tidy.parked = winrt::make_weak(el);
        t_tidy.diaMargin = el.ReadLocalValue(mux::FrameworkElement::MarginProperty());
        t_tidy.diaWidth = el.ReadLocalValue(mux::FrameworkElement::WidthProperty());
        t_tidy.parkW = 560;  // (Dia's panel is ~486 wide)
        t_tidy.squeezed = true;
        WatchParked(el);
    }
    if (auto el = t_tidy.parked.get()) Park(el);
    CapPageEdges();
}

static void Unsqueeze() {
    auto el = t_tidy.parked.get();
    if (el && t_tidy.squeezed) {
        auto put = [&](mux::DependencyProperty const& dp, wf::IInspectable const& v) {
            if (!v || v == mux::DependencyProperty::UnsetValue()) el.ClearValue(dp);
            else el.SetValue(dp, v);
        };
        t_tidy.squeezed = false;  // (first: the watchers leave Dia's values alone from here)
        put(mux::FrameworkElement::MarginProperty(), t_tidy.diaMargin);
        put(mux::FrameworkElement::WidthProperty(), t_tidy.diaWidth);
        el.Opacity(1);
        el.IsHitTestVisible(true);
    }
    t_tidy.squeezed = false;
    UncapPageEdges();
}

// The chat's own window: Dia's Chromium page window that sits past the right edge of the window
// (where the parked panel is).
static HWND ChatWindow() {
    struct Find {
        HWND hit = nullptr;
        RECT client{};
    } f;
    EnumWindows([](HWND top, LPARAM l) -> BOOL {
        auto& f = *(Find*)l;
        DWORD pid = 0;
        GetWindowThreadProcessId(top, &pid);
        if (pid != GetCurrentProcessId() || !IsWindowVisible(top) || f.hit) return TRUE;
        GetClientRect(top, &f.client);
        MapWindowPoints(top, nullptr, (POINT*)&f.client, 2);
        EnumChildWindows(top, [](HWND h, LPARAM l) -> BOOL {
            auto& f = *(Find*)l;
            wchar_t cls[64];
            GetClassNameW(h, cls, 64);
            RECT r;
            if (wcscmp(cls, L"Chrome_RenderWidgetHostHWND") || !IsWindowVisible(h) || !GetWindowRect(h, &r)) return TRUE;
            if (r.left >= f.client.right - 4 && r.right > r.left) f.hit = h;
            return TRUE;
        }, l);
        return TRUE;
    }, (LPARAM)&f);
    return f.hit;
}

// The chat has a message in it: the panel's New chat button turns on (it's off on an empty chat).
static bool ChatStarted() {
    auto host = t_tidy.panel.get();
    auto nb = host ? FindByName(host, L"NewChatButton").try_as<muxc::Button>() : nullptr;
    return nb && nb.IsEnabled();
}

static bool ChatStarted();
static bool PanelPromptIn();
static bool PanelSend();
std::string Tidy_DebugSend(bool post) {
    std::ostringstream o;
    HWND chat = ChatWindow();
    o << "chat window " << (chat ? "found" : "missing");
    if (post) {
        t_tidy.panel = winrt::make_weak(ChatPanelHost());
        o << "; prompt in " << (PanelPromptIn() ? "yes" : "no");
        auto host = t_tidy.panel.get();
        if (host) host.UpdateLayout();
        o << "; sent " << (PanelSend() ? "yes" : "no (button off yet)");
    }
    o << "; chat started " << (ChatStarted() ? "yes" : "no");
    return o.str();
}

std::string Tidy_Debug(bool open) {
    auto host = ChatPanelHost();
    if (!host) return "no chat panel";
    std::ostringstream o;
    if (open) {
        t_tidy = {};
        Squeeze(host);
        o << "chat button " << (Tidy_PressChatButton() ? "pressed" : "failed");
    } else {
        if (ChatPanelShown(host)) PressButton(FindByName(host, L"CloseButton").try_as<muxc::Button>(), "Close");
        Unsqueeze();
        o << "closed";
    }
    auto m = host.Margin();
    o << "; panel " << (ChatPanelShown(host) ? "shown" : "hidden") << " " << host.ActualWidth() << "x" << host.ActualHeight()
      << " margin-right " << m.Right;
    return o.str();
}

// The panel's own prompt box (a command bar inside the panel, part of Dia's UI, not the web page): the
// prompt is put in it and its send button pressed directly. No keyboard or focus needed, so it works
// while the panel is parked out of sight.
static bool PanelPromptIn() {
    auto host = t_tidy.panel.get();
    auto bar = host ? FindByName(host, L"CommandBarContainerRoot") : nullptr;
    auto box = bar ? FindByName(bar, L"QueryTextBox").try_as<muxc::RichEditBox>() : nullptr;
    if (!box) return false;
    box.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, TidyPrompt());
    box.Document().Selection().SetRange(INT_MAX, INT_MAX);
    return true;
}

static bool PanelSend() {
    auto host = t_tidy.panel.get();
    auto bar = host ? FindByName(host, L"CommandBarContainerRoot") : nullptr;
    auto send = bar ? FindByName(bar, L"SubmitButton").try_as<muxc::Button>() : nullptr;
    if (!send || !send.IsEnabled()) return false;
    try {
        winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(send).Invoke();
        return true;
    } catch (winrt::hresult_error const& e) {
        Log("tidy: send button: 0x%08lx", (unsigned long)e.code());
        return false;
    }
}

// Dia's chat is working on a reply: the panel's send button shows Stop instead of the send arrow.
static bool ChatWorking() {
    auto host = t_tidy.panel.get();
    auto bar = host ? FindByName(host, L"CommandBarContainerRoot") : nullptr;
    auto icon = bar ? FindByName(bar, L"SubmitButtonIcon").try_as<muxc::FontIcon>() : nullptr;
    return icon && icon.Glyph().size() == 1 && icon.Glyph()[0] == kChatBusyGlyph;
}

// Dia chimes when a chat reply is done (a MediaPlayer in this process). While a tidy runs, every audio
// session of this process is muted on every output: only Dia's interface sounds, since web pages play
// their sound from Chromium's separate audio process. The player may open its own session just as it
// plays, so new sessions are watched for too (and muted as they're made). Whatever was muted before
// stays muted.
static std::mutex g_tidyMuteLock;
static bool g_tidyMuting = false;  // (read on the audio thread that reports new sessions)
static std::vector<std::pair<winrt::com_ptr<ISimpleAudioVolume>, BOOL>> g_tidyMuted;  // (and what it was)
static thread_local ULONGLONG t_tidyUnmuteAt = 0;

static void MuteIfOurs(IAudioSessionControl* c) {
    winrt::com_ptr<IAudioSessionControl2> c2;
    winrt::com_ptr<ISimpleAudioVolume> v;
    DWORD pid = 0;
    if (!c || FAILED(c->QueryInterface(IID_PPV_ARGS(c2.put()))) || FAILED(c2->GetProcessId(&pid)) ||
        pid != GetCurrentProcessId() || FAILED(c->QueryInterface(IID_PPV_ARGS(v.put()))))
        return;
    std::lock_guard lock(g_tidyMuteLock);
    if (!g_tidyMuting) return;
    BOOL was = FALSE;
    v->GetMute(&was);
    v->SetMute(TRUE, nullptr);
    g_tidyMuted.push_back({v, was});
}

struct TidySessionWatch : IAudioSessionNotification {
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IAudioSessionNotification)) return *out = this, AddRef(), S_OK;
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* c) override {
        MuteIfOurs(c);
        return S_OK;
    }
};
static thread_local std::vector<std::pair<winrt::com_ptr<IAudioSessionManager2>, winrt::com_ptr<TidySessionWatch>>> t_tidyWatch;

static void MuteDiaSounds(bool mute) {
    if (!mute) {
        for (auto& [sm, w] : t_tidyWatch) sm->UnregisterSessionNotification(w.get());
        t_tidyWatch.clear();
        std::lock_guard lock(g_tidyMuteLock);
        g_tidyMuting = false;
        for (auto it = g_tidyMuted.rbegin(); it != g_tidyMuted.rend(); ++it)  // (a session seen twice: first was holds)
            if (it->first) it->first->SetMute(it->second, nullptr);
        g_tidyMuted.clear();
        t_tidyUnmuteAt = 0;
        return;
    }
    t_tidyUnmuteAt = 0;
    if (!t_tidyWatch.empty()) return;
    {
        std::lock_guard lock(g_tidyMuteLock);
        g_tidyMuting = true;
    }
    try {
        auto en = winrt::create_instance<IMMDeviceEnumerator>(__uuidof(MMDeviceEnumerator));
        winrt::com_ptr<IMMDeviceCollection> all;
        if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, all.put()))) return;
        UINT n = 0;
        all->GetCount(&n);
        for (UINT i = 0; i < n; i++) {
            winrt::com_ptr<IMMDevice> dev;
            winrt::com_ptr<IAudioSessionManager2> sm;
            winrt::com_ptr<IAudioSessionEnumerator> list;
            if (FAILED(all->Item(i, dev.put())) ||
                FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, sm.put_void())) ||
                FAILED(sm->GetSessionEnumerator(list.put())))  // (also needed before new sessions are reported)
                continue;
            int count = 0;
            list->GetCount(&count);
            for (int k = 0; k < count; k++) {
                winrt::com_ptr<IAudioSessionControl> c;
                if (SUCCEEDED(list->GetSession(k, c.put()))) MuteIfOurs(c.get());
            }
            winrt::com_ptr<ISimpleAudioVolume> def;  // (the default session, made now if there's none yet)
            winrt::com_ptr<IAudioSessionManager> sm1 = sm.try_as<IAudioSessionManager>();
            if (sm1 && SUCCEEDED(sm1->GetSimpleAudioVolume(nullptr, FALSE, def.put()))) {
                std::lock_guard lock(g_tidyMuteLock);
                BOOL was = FALSE;
                def->GetMute(&was);
                def->SetMute(TRUE, nullptr);
                g_tidyMuted.push_back({def, was});
            }
            winrt::com_ptr<TidySessionWatch> w;
            w.attach(new TidySessionWatch());
            if (SUCCEEDED(sm->RegisterSessionNotification(w.get()))) t_tidyWatch.push_back({sm, w});
        }
    } catch (...) {
    }
}

// ---- The page held still. Opening and closing the hidden chat makes Chromium redraw the page (on the
// first tidy after Dia starts it even resizes the page's GPU surface, which shows a black band at the
// bottom). That happens in Chromium's own processes, so it can't be stopped from here; instead, what the
// page shows at that moment is copied and laid over it in a click-through window (no focus, input passes
// through) until things have settled.
static thread_local HWND t_freeze = nullptr;
static thread_local ULONGLONG t_freezeUntil = 0;   // lift it then (if set)
static thread_local ULONGLONG t_freezeMax = 0;     // and never hold it past this

static LRESULT CALLBACK FreezeProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

// The page's window: the widest Chromium window inside Dia's window that's on screen.
static HWND PageWindow(HWND top, RECT& out) {
    struct Find {
        HWND top, best = nullptr;
        RECT client{}, rect{};
        long area = 0;
    } f{top};
    GetClientRect(top, &f.client);
    MapWindowPoints(top, nullptr, (POINT*)&f.client, 2);
    EnumChildWindows(top, [](HWND h, LPARAM l) -> BOOL {
        auto& f = *(Find*)l;
        wchar_t cls[64];
        GetClassNameW(h, cls, 64);
        RECT r, on;
        if (wcscmp(cls, L"Chrome_WidgetWin_1") || !IsWindowVisible(h) || !GetWindowRect(h, &r)) return TRUE;
        if (!IntersectRect(&on, &r, &f.client)) return TRUE;
        long area = (on.right - on.left) * (on.bottom - on.top);
        if (area > f.area) f.area = area, f.best = h, f.rect = on;
        return TRUE;
    }, (LPARAM)&f);
    out = f.rect;
    return f.best;
}

static void Unfreeze() {
    if (t_freeze) DestroyWindow(t_freeze), t_freeze = nullptr;
    t_freezeUntil = t_freezeMax = 0;
}

// Holds the page as it looks now, for at most `maxMs` (lifted earlier by setting t_freezeUntil).
static void FreezePage(ULONGLONG maxMs) {
    Unfreeze();
    HWND top = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(top, &pid);
    if (pid != GetCurrentProcessId()) return;
    RECT r;
    if (!PageWindow(top, r)) return;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = FreezeProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksPageFreeze";
        RegisterClassW(&wc);
        registered = true;
    }
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    auto old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, r.left, r.top, SRCCOPY);
    HWND win = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"DiaTweaksPageFreeze", L"",
                               WS_POPUP, r.left, r.top, w, h, top, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (win) {
        POINT at{r.left, r.top}, zero{0, 0};
        SIZE size{w, h};
        UpdateLayeredWindow(win, screen, &at, &size, mem, &zero, 0, nullptr, ULW_OPAQUE);
        ShowWindow(win, SW_SHOWNOACTIVATE);
        t_freeze = win;
        t_freezeMax = GetTickCount64() + maxMs;
    }
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

static void CheckFreeze() {
    if (!t_freeze) return;
    ULONGLONG now = GetTickCount64();
    if ((t_freezeUntil && now >= t_freezeUntil) || now >= t_freezeMax) Unfreeze();
}

static void SetTidyBusy(bool busy);
static void EnsureTidyFrames();
static void EndTidy(const char* why) {
    t_tidyUnmuteAt = GetTickCount64() + 4000;  // (the chime plays as the reply finishes)
    Log("tidy: done (%s, %.1f s after the click)", why, (GetTickCount64() - t_tidy.clicked) / 1000.0);
    bool closing = false;
    if (t_tidy.opened)
        if (auto host = t_tidy.panel.get(); host && ChatPanelShown(host))
            closing = PressButton(FindByName(host, L"CloseButton").try_as<muxc::Button>(), "Close");
    if (closing) FreezePage(3000), t_tidyUnparkBy = GetTickCount64() + 2000;  // (put back once it's shut: no flash)
    else Unsqueeze(), UnmaskChatWindows(), t_tidyQuietUntil = GetTickCount64() + 600, t_freezeUntil = GetTickCount64() + 300;
    t_tidy.step = 0;
    SetTidyBusy(false);
}

// A short note under the Tidy button (shown for a few seconds), when a click can't do anything.
static void FlashTidyTip(const wchar_t* text) {
    extern void Tidy_ShowTip(const wchar_t* text);
    Tidy_ShowTip(text);
}

static void StartTidy() {
    if (TidyBusy() || t_tidyUnparkBy) return;
    auto host = ChatPanelHost();
    if (!host) return Log("tidy: no chat panel here");
    if (ChatPanelShown(host)) return Log("tidy: your chat panel is open; close it to tidy");  // (yours: left alone)
    t_tidy = {};
    t_tidy.at = t_tidy.clicked = GetTickCount64();
    t_tidyWndsBefore.clear();
    ForEachChromeWindow([](HWND h) { t_tidyWndsBefore.insert(h); });
    FreezePage(3000);
    Squeeze(host);
    if (!Tidy_PressChatButton()) {
        Unfreeze();
        Unsqueeze();
        FlashTidyTip(L"Tidy needs a web page in front (Dia's chat is off on the New Tab page)");
        return;
    }
    t_tidy.opened = true;
    t_tidy.step = 1;
    MuteDiaSounds(true);
    SetTidyBusy(true);  // the wave starts right away
    EnsureTidyFrames();
    Log("tidy: clicked; opening the chat out of sight");
}

void Tidy_DebugRun() { StartTidy(); }

static void RunTidySteps() {
    if (!t_tidy.step) return;
    ULONGLONG now = GetTickCount64(), since = now - t_tidy.at;
    auto next = [&](int step) { t_tidy.step = step, t_tidy.at = now; };
    auto host = t_tidy.panel.get();
    if (host) Squeeze(host);  // (Dia may size it again)
    if (now - t_tidy.clicked < 3000) MaskNewChatWindows();  // (the chat's window turns up ~0.4 s in)
    switch (t_tidy.step) {
    case 1:  // the panel is up: start a fresh chat
        if (!host || !ChatPanelShown(host)) {
            if (since > 2500) EndTidy("the chat panel didn't open");
            return;
        }
        if (auto nb = FindByName(host, L"NewChatButton").try_as<muxc::Button>(); nb && nb.IsEnabled())
            PressButton(nb, "New chat");  // (disabled when the panel's chat is already new)
        return next(2);
    case 2:  // the chat's text box is ready once its window is
        if (since < 100) return;  // (after New chat, a frame for the panel to reset)
        return next(3);
    case 3:  // the prompt into the panel's box, then its send button (once Dia has enabled it)
        if (!t_tidy.tries) {
            if (!PanelPromptIn()) {
                if (since > 3000) EndTidy("the panel's prompt box wasn't found");
                return;
            }
            t_tidy.tries = 1;
            t_tidy.at = now;
            return;
        }
        if (t_tidy.tries == 1) {
            if (!PanelSend()) {
                if (since > 2000) EndTidy("the panel's send button stayed off");
                return;
            }
            Log("tidy: sent to chat (%.2f s after the click)", (now - t_tidy.clicked) / 1000.0);
            t_freezeUntil = (std::max)(now + 900, t_tidy.clicked + 1200);
            t_tidy.tries = 2;
            t_tidy.before = TabListShape();
            return next(4);
        }
        return;
    case 4: {  // until Dia's chat is done (its send button shows Stop while it works): groups made and named
        bool working = ChatWorking();
        if (working) t_tidy.seenWorking = true, t_tidy.changedAt = 0;
        else if (t_tidy.seenWorking) {
            if (!t_tidy.changedAt) t_tidy.changedAt = now;
            if (now - t_tidy.changedAt > 300) return EndTidy("chat done");
        }
        if (!t_tidy.seenWorking) {  // (never saw it work: fall back on the tab list changing, then settling)
            auto shape = TabListShape();
            if (shape != t_tidy.before) t_tidy.before = shape, t_tidy.changedAt = now;
            if (since > 4000 && t_tidy.changedAt && now - t_tidy.changedAt > 1500) return EndTidy("groups made");
        }
        if (since > 120000) return EndTidy("timed out");
        return;
    }
    }
}

// ---- Clear: exactly Dia's own right-click > Close All Tabs on the sidebar, confirmed. Dia builds that
// menu only on a right-click, so one is sent to an empty spot of the sidebar (the pointer goes straight
// back), the menu is hidden the moment it opens and its Close All Tabs run; Dia then shows its "↓ Clear"
// line, which is pressed: the tabs close with Dia's own animation.
static thread_local struct {
    int phase = 0;  // 0 idle, 1 waiting for Dia's menu, 2 waiting for its "↓ Clear" line,
                    // 3 tabs on top: closing the loose tabs one by one
    int left = 0;
    ULONGLONG at = 0;
    POINT cursor{};
    bool cursorBack = true;
    std::weak_ptr<TidyRow> row;  // the line (or tab-strip icons) whose Clear was clicked: its window only
    winrt::weak_ref<muxc::Grid> anchor;  // its RootGrid (outlives a divider's buttons, which go when Dia asks)
    winrt::weak_ref<muxc::Grid> sepGrid;  // (pinned tabs) the divider whose Clear Tabs was pressed: only its own
} t_clear;

// Every tab row in the list (also those inside groups): Dia's row is a UserControl whose grid has five
// columns (icon, ..., title, close button).
static std::vector<mux::FrameworkElement> AllTabRows() {
    std::vector<mux::FrameworkElement> out;
    for (auto h : FindNodes(L"RowsPanel"))
        if (auto rows = Obj<mux::FrameworkElement>(h); rows && rows.ActualHeight() > 0)
            FirstIn(rows, [&](const mux::FrameworkElement& fe) {
                if (auto uc = fe.try_as<muxc::UserControl>())
                    if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5)
                        if (std::find(out.begin(), out.end(), fe) == out.end()) out.push_back(fe);
                return false;
            });
    return out;
}

std::string Tidy_DebugFlyouts() {  // (`diatweaks probe FLYOUTS`: elements with a right-click menu)
    std::ostringstream o;
    Engine_ForEachNode([&](const NodeRef& r) {
        auto el = Obj<mux::UIElement>(r.handle);
        auto mf = el ? el.ContextFlyout().try_as<muxc::MenuFlyout>() : nullptr;
        if (!mf) return;
        o << N(r.type) << " \"" << N(r.name) << "\":";
        for (auto const& it : mf.Items())
            if (auto mi = it.try_as<muxc::MenuFlyoutItem>()) o << " [" << N(std::wstring(mi.Text())) << "]";
        o << "\n";
    });
    return o.str();
}

static bool IsCloseAllTabs(const winrt::hstring& text) {
    std::wstring t;
    for (wchar_t c : std::wstring_view(text))
        if (c != L'&') t += (wchar_t)towlower(c);
    return t == L"close all tabs";
}

static void PutCursorBack() {
    if (!t_clear.cursorBack) SetCursorPos(t_clear.cursor.x, t_clear.cursor.y), t_clear.cursorBack = true;
}

static void EndClear(const char* why) {
    PutCursorBack();
    Log("clear: %s", why);
    t_clear.phase = 0;
    t_clear.row.reset();
    t_clear.anchor = nullptr;
    t_clear.sepGrid = nullptr;
}

static HWND TopWindowFor(const mux::XamlRoot& root);

// An empty spot of this line's sidebar, in screen pixels (of its own window): under New Tab, or else on
// the line (whose line part lets the pointer through to Dia's sidebar).
static bool EmptySidebarSpot(const TidyRow& p, POINT& out) {
    auto sv = p.scroll.get();
    if (!sv || !sv.XamlRoot() || sv.ActualHeight() <= 0) return false;
    HWND top = TopWindowFor(sv.XamlRoot());
    if (!top) return false;
    double scale = sv.XamlRoot().RasterizationScale();
    auto svTop = sv.TransformToVisual(nullptr).TransformPoint({0, 0});
    double x = svTop.X + 40, y = -1;
    auto rows = FirstIn(sv, [](const mux::FrameworkElement& fe) { return fe.Name() == L"RowsPanel"; }).try_as<muxc::StackPanel>();
    if (rows && rows.Children().Size()) {
        auto last = rows.Children().GetAt(rows.Children().Size() - 1).try_as<mux::FrameworkElement>();  // (New Tab)
        if (last) {
            double below = last.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + last.ActualHeight() + 14;
            if (below < svTop.Y + sv.ActualHeight() - 6) y = below;
        }
    }
    if (y < 0) {
        auto row = p.row.get();
        if (!row || row.ActualHeight() < 8) return false;
        y = row.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + row.ActualHeight() / 2;
        x = row.TransformToVisual(nullptr).TransformPoint({0, 0}).X + 30;
    }
    out = {(LONG)std::lround(x * scale), (LONG)std::lround(y * scale)};
    ClientToScreen(top, &out);
    return true;
}

// Tabs on top: Dia has no Close All Tabs there (only the sidebar's menu has it), so its effect is
// done directly: every tab that isn't in a group (pinned ones aren't in the strip) is closed with its
// own close button. A tab is in a group when it lies within the group's pill (Dia's z -1 elements).
static mux::FrameworkElement NextLooseStripTab(const mux::FrameworkElement& host) {
    if (host && host.IsLoaded() && host.ActualWidth() > 0) {
        auto canvas = FirstIn(host, [](const mux::FrameworkElement& fe) {
            auto c = fe.try_as<muxc::Canvas>();
            return c && c.Children().Size() > 1 && fe.ActualHeight() > 0;
        }).try_as<muxc::Canvas>();
        if (!canvas) return nullptr;
        std::vector<std::pair<double, double>> groups;
        std::vector<mux::FrameworkElement> tabs;
        for (auto const& c : canvas.Children()) {
            auto uc = c.try_as<muxc::UserControl>();
            if (!uc || uc.ActualWidth() <= 0) continue;
            double x = uc.TransformToVisual(canvas).TransformPoint({0, 0}).X;
            if (muxc::Canvas::GetZIndex(uc) < 0) groups.push_back({x, x + uc.ActualWidth()});
            else tabs.push_back(uc);
        }
        for (auto& t : tabs) {
            double mid = t.TransformToVisual(canvas).TransformPoint({0, 0}).X + t.ActualWidth() / 2;
            bool grouped = false;
            for (auto& [a, b] : groups)
                if (mid > a && mid < b) grouped = true;
            if (!grouped) return t;
        }
    }
    return nullptr;
}

static void StartClear(const std::shared_ptr<TidyRow>& rec) {
    if (!rec || t_clear.phase || TidyBusy()) return;
    t_clear.row = rec;
    if (rec->strip) {
        t_clear.phase = 3;
        t_clear.at = GetTickCount64();
        t_clear.left = 200;
        t_clear.cursorBack = true;
        Log("clear: closing the loose tabs (tabs on top)");
        return;
    }
    if (rec->sep) {  // pinned tabs: Dia's own Clear Tabs (hidden behind ours) is pressed, as is
        auto b = rec->diaClear.get();
        try {
            if (!b) throw winrt::hresult_error();
            winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
            t_clear.anchor = rec->root;
            t_clear.sepGrid = rec->sepGrid;
            t_clear.phase = 2;  // (should Dia ask to confirm after all, its "↓ Clear" is pressed too)
            t_clear.at = GetTickCount64();
            t_clear.cursorBack = true;
            Log("clear: Dia's Clear Tabs pressed");
            return;
        } catch (...) {
            Log("clear: Dia's Clear Tabs wouldn't run; trying Close All Tabs");
        }
    }
    POINT at;
    if (!EmptySidebarSpot(*rec, at)) return t_clear.row.reset(), Log("clear: no empty spot of the sidebar to right-click");
    GetCursorPos(&t_clear.cursor);
    t_clear.cursorBack = false;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in[3] = {};
    for (auto& i : in) i.type = INPUT_MOUSE;
    in[0].mi.dx = (LONG)((at.x - vx) * 65535.0 / (vw - 1));
    in[0].mi.dy = (LONG)((at.y - vy) * 65535.0 / (vh - 1));
    in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    in[1].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
    in[2].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
    SendInput(3, in, sizeof(INPUT));
    t_clear.phase = 1;
    t_clear.at = GetTickCount64();
    Log("clear: right-click at %ld,%ld", at.x, at.y);
}

static void RunClear() {
    if (!t_clear.phase) return;
    ULONGLONG since = GetTickCount64() - t_clear.at;
    auto rec = t_clear.row.lock();
    auto anchor = rec ? rec->root.get() : t_clear.anchor.get();
    if (!anchor || !anchor.XamlRoot() || (!rec && t_clear.phase != 2)) return EndClear("its window went away");
    if (t_clear.phase == 3) {
        auto tab = NextLooseStripTab(rec->stripHost.get());
        if (!tab) return EndClear("done");
        if (t_clear.left-- <= 0 || since > 15000) return EndClear("stopped (tabs left)");
        auto close = FirstIn(tab, [](const mux::FrameworkElement& fe) {
            return fe.try_as<muxc::Button>() && muxc::Grid::GetColumn(fe) == 4;
        }).try_as<muxc::Button>();
        if (!close || !PressButton(close, "Close tab")) EndClear("a tab wouldn't close");
        return;
    }
    if (t_clear.phase == 1) {  // Dia's menu: hidden at once, its Close All Tabs run
        {
            for (auto const& pop : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(anchor.XamlRoot())) {
                auto child = pop.Child();
                if (!child) continue;
                auto item = FirstIn(child, [](const mux::FrameworkElement& fe) {
                    auto mi = fe.try_as<muxc::MenuFlyoutItem>();
                    return mi && IsCloseAllTabs(mi.Text());
                }).try_as<muxc::MenuFlyoutItem>();
                if (!item) continue;
                child.Opacity(0);
                PutCursorBack();
                try {
                    winrt::Microsoft::UI::Xaml::Automation::Peers::MenuFlyoutItemAutomationPeer(item).Invoke();
                } catch (...) {
                    pop.IsOpen(false);
                    return EndClear("Close All Tabs wouldn't run");
                }
                t_clear.phase = 2;
                t_clear.at = GetTickCount64();
                return;
            }
        }
        if (since > 1000) EndClear("Dia's menu didn't open");
        return;
    }
    // Dia's "↓ Clear" line: press it.
    auto sepGrid = t_clear.sepGrid.get();
    for (auto h : FindNodes(L"CloseAllButton"))
        if (auto b = Obj<muxc::Button>(h); b && b.IsLoaded() && b.ActualWidth() > 0 && b.XamlRoot() == anchor.XamlRoot()) {
            if (sepGrid && muxm::VisualTreeHelper::GetParent(b) != sepGrid) continue;
            try {
                winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
                return EndClear("done");
            } catch (...) {
            }
        }
    if (since > 2000) EndClear(sepGrid ? "done" : "Dia's Clear line didn't show");
}

// ---- the row
static void RemoveTidyRow(TidyRow& r) {
    if (auto root = r.root.get()) {
        try {
            root.PointerMoved(r.moved);
            root.PointerExited(r.exited);
        } catch (...) {
        }
        if (auto row = r.row.get())
            if (auto parent = muxm::VisualTreeHelper::GetParent(row).try_as<muxc::Panel>()) {
                uint32_t i;
                if (parent.Children().IndexOf(row, i)) parent.Children().RemoveAt(i);
            }
    }
    if (r.sep) {  // Dia's divider as it was: its line, its Clear Tabs, its hit testing
        auto put = [](const mux::DependencyObject& o, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
            if (!v || v == mux::DependencyProperty::UnsetValue()) o.ClearValue(dp);
            else o.SetValue(dp, v);
        };
        try {
            if (auto box = r.waveBox.get())
                if (auto parent = muxm::VisualTreeHelper::GetParent(box).try_as<muxc::Panel>()) {
                    uint32_t i;
                    if (parent.Children().IndexOf(box, i)) parent.Children().RemoveAt(i);
                }
            if (auto l = r.line.get()) l.Opacity(1);
            if (auto b = r.diaClear.get()) put(b, mux::FrameworkElement::MaxWidthProperty(), r.diaClearMaxW);
            if (auto g = r.sepGrid.get()) {
                if (r.sepHitToken) g.UnregisterPropertyChangedCallback(mux::UIElement::IsHitTestVisibleProperty(), r.sepHitToken);
                put(g, mux::UIElement::IsHitTestVisibleProperty(), r.diaSepHit);
            }
        } catch (...) {
        }
        r.sepHitToken = 0;
        return;
    }
    if (auto sv = r.scroll.get()) sv.Margin(r.diaMargin);
    if (auto host = r.stripHost.get(); host && r.reserved) host.Margin(r.diaMargin);
}

// Jace's broom (SF Symbols has none): a 14-unit drawing tilted 25°, drawn at `size`.
static mux::FrameworkElement BroomIcon(const muxm::Brush& brush, double size) {
    auto c = muxc::Canvas();
    c.Width(14), c.Height(14);
    c.IsHitTestVisible(false);
    muxm::RotateTransform tilt;
    tilt.Angle(25), tilt.CenterX(7), tilt.CenterY(7);
    c.RenderTransform(tilt);
    auto handle = muxsh::Line();
    handle.X1(7), handle.Y1(0.75), handle.X2(7), handle.Y2(7);
    handle.StrokeThickness(1.5);
    handle.StrokeStartLineCap(muxm::PenLineCap::Round), handle.StrokeEndLineCap(muxm::PenLineCap::Round);
    handle.Stroke(brush);
    auto band = muxsh::Rectangle();
    band.Width(5), band.Height(2), band.RadiusX(0.75), band.RadiusY(0.75), band.Fill(brush);
    muxc::Canvas::SetLeft(band, 4.5), muxc::Canvas::SetTop(band, 6.5);
    auto bristles = muxsh::Polygon();
    for (auto [x, y] : {std::pair{4.25, 9.0}, {9.75, 9.0}, {11.5, 13.5}, {2.5, 13.5}})
        bristles.Points().Append({(float)x, (float)y});
    bristles.Fill(brush);
    c.Children().Append(handle), c.Children().Append(band), c.Children().Append(bristles);
    auto v = muxc::Viewbox();
    v.Width(size), v.Height(size);
    v.Child(c);
    v.IsHitTestVisible(false);
    return v;
}

// The wave's path: a smooth sine (one cubic Bézier per half wave), a wavelength longer than the line so
// it can roll.
static muxm::Geometry WaveGeometry(double width) {
    muxm::PathFigure fig;
    double mid = kWaveBox / 2, half = kWaveLen / 2, k = 0.3642 * half;  // (control points for a sine half-wave)
    fig.StartPoint({0, (float)mid});
    for (double x = 0; x < width + kWaveLen; x += half) {
        double peak = (std::fmod(x / half, 2.0) < 1 ? -1 : 1) * kWaveAmp * 1.0;
        muxm::BezierSegment b;
        b.Point1({(float)(x + k), (float)(mid + peak * 1.3)});
        b.Point2({(float)(x + half - k), (float)(mid + peak * 1.3)});
        b.Point3({(float)(x + half), (float)mid});
        fig.Segments().Append(b);
    }
    fig.IsClosed(false);
    muxm::PathGeometry g;
    g.Figures().Append(fig);
    return g;
}

// With text: Dia's "↓ Clear" look (tertiary text, secondary on hover). Icons only: Jace's broom look
// (secondary, primary on hover, on a subtle background).
static void StyleButton(const muxc::Border& b, const muxm::SolidColorBrush& tint, bool hovered, bool text) {
    if (!b || !tint) return;
    const wchar_t* key = text ? (hovered ? L"TextFillColorSecondaryBrush" : L"TextFillColorTertiaryBrush")
                              : (hovered ? L"TextFillColorPrimaryBrush" : L"TextFillColorSecondaryBrush");
    if (auto s = BrushRes(key, Rgba(255, 255, 255, hovered ? 0xc5 : 0x87)).try_as<muxm::SolidColorBrush>()) tint.Color(s.Color());
    b.Background(!text && hovered ? BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(255, 255, 255, 0x0f))
                                  : muxm::Brush(muxm::SolidColorBrush(Rgba(0, 0, 0, 0))));
}

static void StyleButtons(TidyRow& r) {
    if (r.strip) {  // the color of Dia's own + (it follows the bar: light on dark, dark on a light site)
        auto c = r.stripColor;
        for (auto [b, tint, hov] : {std::tuple{r.tidyBtn.get(), r.tidyTint, r.hoverTidy}, std::tuple{r.clearBtn.get(), r.clearTint, r.hoverClear}}) {
            if (!b || !tint) continue;
            tint.Color({(uint8_t)(hov ? 0xff : 0xc0), c.R, c.G, c.B});
            b.Background(muxm::SolidColorBrush(hov ? winrt::Windows::UI::Color{0x1f, c.R, c.G, c.B} : Rgba(0, 0, 0, 0)));
        }
        if (auto b = r.tidyBtn.get()) muxc::ToolTipService::SetToolTip(b, box_value(TidyBusy() ? L"Tidying…" : L"Tidy: group your tabs by topic"));
        return;
    }
    bool text = r.look.size() && r.look[0] == L't';
    StyleButton(r.tidyBtn.get(), r.tidyTint, r.hoverTidy, text);
    StyleButton(r.clearBtn.get(), r.clearTint, r.hoverClear, text);
    if (auto b = r.tidyBtn.get()) muxc::ToolTipService::SetToolTip(b, box_value(TidyBusy() ? L"Tidying…" : L"Tidy: group your tabs by topic"));
}

// The line becomes a rolling wave while busy (grown from flat, as Jace's morphs), and flattens back after.
// Both run on the compositor, so they stay smooth while Dia's UI thread is busy opening the chat.
static void ShowWave(const std::shared_ptr<TidyRow>& p, bool on) {
    namespace comp = winrt::Microsoft::UI::Composition;
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    auto& r = *p;
    auto wave = r.wave.get();
    auto line = r.line.get();
    auto box = r.waveBox.get();
    if (!wave || !line || !box || r.waving == on) return;
    r.waving = on;
    auto v = ElementCompositionPreview::GetElementVisual(wave);
    auto c = v.Compositor();
    if (on) {
        line.Opacity(0);
        box.Visibility(mux::Visibility::Visible);
        auto roll = c.CreateScalarKeyFrameAnimation();
        roll.InsertKeyFrame(0.0f, 0.0f, c.CreateLinearEasingFunction());
        roll.InsertKeyFrame(1.0f, (float)-kWaveLen, c.CreateLinearEasingFunction());
        roll.Duration(std::chrono::milliseconds(600));
        roll.IterationBehavior(comp::AnimationIterationBehavior::Forever);
        v.StartAnimation(L"Translation.X", roll);
    }
    auto grow = c.CreateScalarKeyFrameAnimation();
    grow.InsertKeyFrame(1.0f, on ? 1.0f : 0.0f, c.CreateCubicBezierEasingFunction({0.42f, 0}, {0.58f, 1}));
    grow.Duration(std::chrono::milliseconds(350));
    auto batch = c.CreateScopedBatch(comp::CompositionBatchTypes::Animation);
    v.StartAnimation(L"Scale.Y", grow);
    batch.End();
    if (!on)
        batch.Completed([weak = std::weak_ptr<TidyRow>(p)](auto&&, auto&&) {
            auto q = weak.lock();
            if (!q || q->waving) return;  // a new tidy started meanwhile
            if (auto l = q->line.get()) l.Opacity(1);
            if (auto bx = q->waveBox.get()) bx.Visibility(mux::Visibility::Collapsed);
            if (auto w = q->wave.get()) ElementCompositionPreview::GetElementVisual(w).StopAnimation(L"Translation.X");
        });
}

// (Tabs on top) no line for a wave: the broom pulses while Tidy works (on the compositor too).
static void PulseBroom(TidyRow& r, bool on) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    auto b = r.tidyBtn.get();
    if (!b) return;
    auto v = ElementCompositionPreview::GetElementVisual(b);
    if (!on) {
        v.StopAnimation(L"Opacity");
        v.Opacity(1);
        return;
    }
    auto c = v.Compositor();
    auto ease = c.CreateCubicBezierEasingFunction({0.37f, 0}, {0.63f, 1});
    auto a = c.CreateScalarKeyFrameAnimation();
    a.InsertKeyFrame(0.0f, 1.0f, ease);
    a.InsertKeyFrame(0.5f, 0.3f, ease);
    a.InsertKeyFrame(1.0f, 1.0f, ease);
    a.Duration(std::chrono::milliseconds(1100));
    a.IterationBehavior(winrt::Microsoft::UI::Composition::AnimationIterationBehavior::Forever);
    v.StartAnimation(L"Opacity", a);
}

static void EnsureTidyFrames();
static void SetTidyBusy(bool busy) {
    for (auto& p : t_tidyRows) {
        ShowWave(p, busy);
        if (p->strip) PulseBroom(*p, busy);
        StyleButtons(*p);
        if (busy) p->target = p->eligible ? 1 : 0, p->hideAt = 0;  // (a window with pinned tabs: its divider, not our row)
        else p->hideAt = GetTickCount64() + 1500;  // a moment to see it settle, then it follows the pointer again
    }
    EnsureTidyFrames();
}

// One frame: each row eases toward open or shut (smoothstep, 0.2 s), and pending hides fire.
static void UpdateHiddenToolbar();
static void UpdateThinToolbar();
static void CheckUnpark() {
    if (t_tidyUnmuteAt && GetTickCount64() > t_tidyUnmuteAt && !TidyBusy()) MuteDiaSounds(false);
    if (!t_tidyUnparkBy || TidyBusy()) return;
    auto host = t_tidy.panel.get();
    if (!host || !ChatPanelShown(host) || GetTickCount64() > t_tidyUnparkBy) {
        t_tidyUnparkBy = 0;
        Unsqueeze();
        UnmaskChatWindows();
        t_tidyQuietUntil = GetTickCount64() + 600;  // (Dia hands focus back to the toolbar's Chat button)
        if (t_freeze) t_freezeUntil = GetTickCount64() + 350;
    }
}

// Open when: busy, Show = Always (with tabs to act on), or hovered.
static double TidyWant(const TidyRow& r, bool always) {
    return (r.eligible && (TidyBusy() || always || r.hovered)) ? 1 : 0;
}

static bool TidyAnimate() {
    bool more = false;
    CheckFreeze();
    if (t_freeze) more = true;
    CheckUnpark();
    RunClear();
    if (t_clear.phase) more = true;
    if (Tidy_Quiet()) {
        UpdateHiddenToolbar();  // (Dia re-lays out the page as the panel opens and shuts: toolbar back at once)
        if (!TidyBusy()) more = true;
    }
    if (t_tidy.step) {
        RunTidySteps();
        UpdateHiddenToolbar();
        if (t_tidy.step && (t_tidy.step < 4 || GetTickCount64() - t_tidy.clicked < 3000)) more = true;  // (then on the tick)
    }
    ULONGLONG now = GetTickCount64();
    static thread_local ULONGLONG last = 0;
    double dt = last && now > last ? (std::min)(0.05, (now - last) / 1000.0) : 1.0 / 60;
    last = now;
    bool always = TidyOptions().always;
    for (auto& p : t_tidyRows) {
        auto& r = *p;
        if (r.hideAt && now >= r.hideAt) r.hideAt = 0, r.target = TidyWant(r, always);
        if (r.hideAt) more = true;
        if (std::abs(r.progress - r.target) > 0.001) {
            double step = dt / 0.2;
            r.progress = r.target > r.progress ? (std::min)(r.target, r.progress + step) : (std::max)(r.target, r.progress - step);
            more = true;
        }
        double e = r.progress * r.progress * (3 - 2 * r.progress);
        if (r.strip || r.sep) {  // (sep: Dia's line makes room for the buttons, as for its own Clear Tabs)
            if (auto row = r.row.get()) {
                if (std::abs(row.Opacity() - e) > 0.001) row.Opacity(e);
                row.IsHitTestVisible(e > 0.5);
                auto vis = e > 0.001 ? mux::Visibility::Visible : mux::Visibility::Collapsed;
                if (row.Visibility() != vis) row.Visibility(vis);
            }
            continue;
        }
        double h = std::round(kTidyRowH * e);
        if (auto row = r.row.get()) {
            if (std::abs(row.Height() - h) > 0.1) row.Height(h);
            if (std::abs(row.Opacity() - e) > 0.001) row.Opacity(e);
            auto vis = h >= 1 ? mux::Visibility::Visible : mux::Visibility::Collapsed;
            if (row.Visibility() != vis) row.Visibility(vis);
        }
        if (auto sv = r.scroll.get()) {
            mux::Thickness m = r.diaMargin;
            m.Top += h;
            if (std::abs(sv.Margin().Top - m.Top) > 0.1) sv.Margin(m);
        }
    }
    if (!more) last = 0;
    return more;
}

// While subscribed to CompositionTarget.Rendering, WinUI draws every frame (UI thread, compositor and GPU
// process all busy), so the loop must end. It ends by itself once nothing moves; as a safety net it's also
// cut after a while (the 100 ms tick keeps Tidy's steps going, and the next hover or click restarts it).
static void EnsureTidyFrames() {
    if (t_tidyAnimating) return;
    t_tidyAnimating = true;
    static thread_local ULONGLONG since = 0;
    since = GetTickCount64();
    t_tidyFrame = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        bool more = false;
        try {
            more = TidyAnimate();
        } catch (...) {
        }
        ULONGLONG ran = GetTickCount64() - since;
        if (more && ran > (TidyBusy() ? 30000u : 8000u) && !t_clear.phase) {
            static thread_local int logged = 0;
            if (logged++ < 5)
                Log("tidy: frame loop ran %llums (busy %d, quiet %d, freeze %d, rows %zu): stopped", ran, (int)t_tidy.step,
                    (int)Tidy_Quiet(), t_freeze ? 1 : 0, t_tidyRows.size());
            bool always = TidyOptions().always;
            for (auto& p : t_tidyRows) {  // (land the rows where they're going)
                if (p->hideAt) p->hideAt = 0, p->target = TidyWant(*p, always);
                p->progress = p->target;
            }
            try {
                TidyAnimate();
            } catch (...) {
            }
            more = false;
        }
        if (!more) {
            muxm::CompositionTarget::Rendering(t_tidyFrame);
            t_tidyAnimating = false;
        }
    });
}

static muxc::StackPanel FirstRowsPanel(const muxc::ScrollViewer& sv);

static size_t TabsBelow(const muxc::ScrollViewer& sv) {
    auto rows = FirstRowsPanel(sv);
    if (!rows || !rows.Children().Size()) return 0;
    auto canvas = rows.Children().GetAt(0).try_as<muxc::Canvas>();
    return canvas ? canvas.Children().Size() : 0;
}

// Near the top of the tabs (Jace: from 6 above the list to 4 into it, plus the row while it's open).
static bool InTidyZone(TidyRow& r, mux::Input::PointerRoutedEventArgs const& e) {
    auto sv = r.scroll.get();
    auto root = r.root.get();
    if (!sv || !root) return false;
    auto pt = e.GetCurrentPoint(root).Position();
    if (r.sep) {  // (pinned tabs) on Dia's divider, which scrolls with the tabs: while it's in view
        auto g = r.sepGrid.get();
        if (!g || !g.IsLoaded()) return false;
        auto at = g.TransformToVisual(root).TransformPoint({0, 0});
        auto svAt = sv.TransformToVisual(root).TransformPoint({0, 0});
        if (pt.Y < svAt.Y || pt.Y > svAt.Y + sv.ActualHeight()) return false;
        return pt.X >= svAt.X && pt.X <= svAt.X + sv.ActualWidth() && pt.Y >= at.Y - 4 && pt.Y <= at.Y + g.ActualHeight() + 4;
    }
    auto top = sv.TransformToVisual(root).TransformPoint({0, 0});
    double rowTop = top.Y - (sv.Margin().Top - r.diaMargin.Top);
    double open = kTidyRowH * r.progress;
    return pt.X >= top.X && pt.X <= top.X + sv.ActualWidth() && pt.Y >= rowTop - 6 && pt.Y <= rowTop + 4 + open;
}

// One button: an icon, and its label when the options say so.
static muxc::Border TidyButton(const std::shared_ptr<TidyRow>& rec, bool isTidy, bool text) {
    std::weak_ptr<TidyRow> weak = rec;
    auto tint = muxm::SolidColorBrush(Rgba(255, 255, 255, 0x87));
    (isTidy ? rec->tidyTint : rec->clearTint) = tint;
    auto b = muxc::Border();
    b.CornerRadius({6, 6, 6, 6});
    b.VerticalAlignment(mux::VerticalAlignment::Center);
    b.Background(muxm::SolidColorBrush(Rgba(0, 0, 0, 0)));
    auto content = muxc::StackPanel();
    content.Orientation(muxc::Orientation::Horizontal);
    content.Spacing(4);
    content.HorizontalAlignment(mux::HorizontalAlignment::Center);
    content.VerticalAlignment(mux::VerticalAlignment::Center);
    if (isTidy) {
        content.Children().Append(BroomIcon(tint, text ? 11 : 14));
    } else {
        auto arrow = muxc::FontIcon();
        arrow.Glyph(L"");  // ↓, as Dia's Clear
        arrow.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons"));
        arrow.FontSize(text ? 10 : 13);
        arrow.Foreground(tint);
        arrow.VerticalAlignment(mux::VerticalAlignment::Center);
        content.Children().Append(arrow);
    }
    if (text) {
        auto label = muxc::TextBlock();
        label.Text(isTidy ? L"Tidy" : L"Clear");
        label.FontSize(12);
        label.Foreground(tint);
        label.VerticalAlignment(mux::VerticalAlignment::Center);
        content.Children().Append(label);
        b.Padding({4, 2, 4, 2});
    } else {
        b.Width(kTidyBroom), b.Height(kTidyBroom);
    }
    b.Child(content);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, isTidy ? L"Tidy Tabs" : L"Clear tabs");
    if (!isTidy) muxc::ToolTipService::SetToolTip(b, box_value(L"Clear: close your open tabs"));
    b.PointerEntered([weak, isTidy](auto&&, auto&&) {
        if (auto p = weak.lock()) (isTidy ? p->hoverTidy : p->hoverClear) = true, StyleButtons(*p);
    });
    b.PointerExited([weak, isTidy](auto&&, auto&&) {
        if (auto p = weak.lock()) (isTidy ? p->hoverTidy : p->hoverClear) = false, StyleButtons(*p);
    });
    b.Tapped([weak, isTidy](auto&&, mux::Input::TappedRoutedEventArgs const& e) {
        e.Handled(true);
        if (isTidy) StartTidy();
        else if (auto p = weak.lock()) StartClear(p), EnsureTidyFrames();
    });
    (isTidy ? rec->tidyBtn : rec->clearBtn) = winrt::make_weak(b);
    return b;
}

// The wave (shown over the line while Tidy works), in a box as wide as the line.
static muxc::Canvas MakeWaveBox(const std::shared_ptr<TidyRow>& rec) {
    std::weak_ptr<TidyRow> weak = rec;
    auto box = muxc::Canvas();
    box.Height(kWaveBox);
    box.VerticalAlignment(mux::VerticalAlignment::Center);
    box.Visibility(mux::Visibility::Collapsed);
    auto wave = muxsh::Path();
    wave.Stroke(BrushRes(L"TextFillColorTertiaryBrush", Rgba(255, 255, 255, 0x87)));
    wave.StrokeThickness(1.25);
    wave.StrokeStartLineCap(muxm::PenLineCap::Round), wave.StrokeEndLineCap(muxm::PenLineCap::Round);
    box.Children().Append(wave);
    {  // (animated on the compositor: smooth even while Dia's UI thread is busy)
        using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
        ElementCompositionPreview::SetIsTranslationEnabled(wave, true);
        auto v = ElementCompositionPreview::GetElementVisual(wave);
        v.CenterPoint({0, (float)(kWaveBox / 2), 0});
        v.Scale({1, 0, 1});
    }
    box.SizeChanged([weak](wf::IInspectable const& s, mux::SizeChangedEventArgs const& e) {
        auto p = weak.lock();
        auto c = s.try_as<muxc::Canvas>();
        if (!p || !c) return;
        float w = e.NewSize().Width;
        muxm::RectangleGeometry g;
        g.Rect({0, 0, w, (float)kWaveBox});
        c.Clip(g);
        if (std::abs(w - p->waveW) > 1)
            if (auto path = p->wave.get()) path.Data(WaveGeometry(w)), p->waveW = w;
    });
    rec->waveBox = winrt::make_weak(box);
    rec->wave = winrt::make_weak(wave);
    return box;
}

// Hover: open near the line, shut 150 ms after the pointer leaves (busy keeps it open).
static void TrackTidyHover(const std::shared_ptr<TidyRow>& rec, const muxc::Grid& root) {
    std::weak_ptr<TidyRow> weak = rec;
    rec->moved = root.PointerMoved([weak](auto&&, mux::Input::PointerRoutedEventArgs const& e) {
        auto p = weak.lock();
        if (!p || !Engine_TweakOn(L"tidyTabs")) return;
        bool in = InTidyZone(*p, e);
        if (in == p->hovered) return;
        p->hovered = in;
        if (in && p->eligible) p->hideAt = 0, p->target = 1;
        else if (!in && !p->hideAt) p->hideAt = GetTickCount64() + 150;
        EnsureTidyFrames();
    });
    rec->exited = root.PointerExited([weak](auto&&, auto&&) {
        auto p = weak.lock();
        if (p && p->hovered) p->hovered = false, p->hideAt = GetTickCount64() + 150, EnsureTidyFrames();
    });
}

// The buttons, laid out for the options (our row's, or in Dia's divider).
static muxc::StackPanel TidyButtons(const std::shared_ptr<TidyRow>& rec, const TidyLook& look) {
    auto buttons = muxc::StackPanel();
    buttons.Orientation(muxc::Orientation::Horizontal);
    buttons.Spacing(look.text ? 6 : 2);
    buttons.VerticalAlignment(mux::VerticalAlignment::Center);
    if (look.tidy) buttons.Children().Append(TidyButton(rec, true, look.text));
    if (look.clear) buttons.Children().Append(TidyButton(rec, false, look.text));
    return buttons;
}

static std::shared_ptr<TidyRow> BuildTidyRow(const muxc::ScrollViewer& sv, const muxc::Grid& root, const TidyLook& look) {
    auto rec = std::make_shared<TidyRow>();
    rec->scroll = winrt::make_weak(sv);
    rec->root = winrt::make_weak(root);
    rec->diaMargin = sv.Margin();
    rec->look = look.key();
    std::weak_ptr<TidyRow> weak = rec;

    auto row = muxc::Grid();
    row.Name(L"diatweaksTidyRow");
    row.Height(0);
    row.Opacity(0);
    row.Visibility(mux::Visibility::Collapsed);
    row.VerticalAlignment(mux::VerticalAlignment::Top);
    row.Margin({0, rec->diaMargin.Top, 0, 0});
    muxc::Grid::SetRow(row, muxc::Grid::GetRow(sv));
    muxc::Grid::SetColumn(row, muxc::Grid::GetColumn(sv));
    row.SizeChanged([](wf::IInspectable const& s, mux::SizeChangedEventArgs const& e) {  // shut, nothing pokes out
        if (auto g = s.try_as<muxc::Grid>()) {
            muxm::RectangleGeometry c;
            c.Rect({0, 0, e.NewSize().Width, e.NewSize().Height});
            g.Clip(c);
        }
    });
    muxc::ColumnDefinition c0, c1;
    c0.Width(mux::GridLengthHelper::FromValueAndType(1, mux::GridUnitType::Star));
    c1.Width(mux::GridLengthHelper::Auto());
    row.ColumnDefinitions().Append(c0), row.ColumnDefinitions().Append(c1);

    // The line (Dia's divider color), with the wave over it.
    auto lineArea = muxc::Grid();
    lineArea.Margin({kTidyInset, 0, kTidyGap, 0});
    lineArea.IsHitTestVisible(false);
    auto line = muxsh::Rectangle();
    line.Height(1);
    line.VerticalAlignment(mux::VerticalAlignment::Center);
    line.Fill(BrushRes(L"DividerStrokeColorDefaultBrush", Rgba(255, 255, 255, 0x1a)));
    lineArea.Children().Append(line);
    lineArea.Children().Append(MakeWaveBox(rec));
    row.Children().Append(lineArea);

    // The buttons.
    auto buttons = TidyButtons(rec, look);
    buttons.Margin({0, 0, kTidyInset - 4, 0});
    muxc::Grid::SetColumn(buttons, 1);
    row.Children().Append(buttons);

    root.Children().Append(row);
    rec->row = winrt::make_weak(row);
    rec->line = winrt::make_weak(mux::UIElement(line));
    StyleButtons(*rec);
    TrackTidyHover(rec, root);
    Log("tidy: row added (%s)", N(rec->look).c_str());
    return rec;
}

// Dia's divider in a state of its own (Close All Tabs asking to confirm: its "↓ Clear", an icon and
// "Clear"), not the lasting one below pinned tabs ("Clear Tabs").
static bool DiaSepAsking(const muxc::Grid& sep) {
    auto b = FirstIn(sep, [](const mux::FrameworkElement& fe) { return fe.Name() == L"CloseAllButton"; });
    if (!b) return false;
    if (FirstIn(b, [](const mux::FrameworkElement& fe) { return (bool)fe.try_as<muxc::FontIcon>(); })) return true;
    auto label = FirstIn(b, [](const mux::FrameworkElement& fe) { return (bool)fe.try_as<muxc::TextBlock>(); }).try_as<muxc::TextBlock>();
    if (!label) return false;
    std::wstring t;
    for (wchar_t c : std::wstring_view(label.Text()))
        if (!iswspace(c)) t += (wchar_t)towlower(c);
    return t == L"clear";
}

// Dia's named elements inside one tab list (its TabSeparatorRow dividers, its RowsPanels), top first.
// Found from the engine's list of elements and a short walk up from each, not by walking down through
// every tab (with many pinned tabs the divider sits thousands of elements in). Kept until the tree
// changes (a tab added, closed, moved, pinned...), and looked up again at most every 2 s otherwise.
struct TabListParts {
    winrt::weak_ref<muxc::ScrollViewer> list;
    unsigned long long revision = ~0ull;
    ULONGLONG found = 0;
    std::vector<winrt::weak_ref<mux::FrameworkElement>> seps, rows;
};
static thread_local std::vector<TabListParts> t_tabListParts;

static bool InsideOf(const mux::DependencyObject& el, const mux::DependencyObject& ancestor) {
    int n = 0;
    for (auto p = muxm::VisualTreeHelper::GetParent(el); p && n++ < 200; p = muxm::VisualTreeHelper::GetParent(p))
        if (p == ancestor) return true;
    return false;
}

static TabListParts& PartsOf(const muxc::ScrollViewer& sv) {
    auto revision = Engine_TreeRevision();
    auto now = GetTickCount64();
    TabListParts* parts = nullptr;
    for (auto it = t_tabListParts.begin(); it != t_tabListParts.end();) {
        auto l = it->list.get();
        if (!l) {
            it = t_tabListParts.erase(it);
            continue;
        }
        if (l == sv) parts = &*it;
        ++it;
    }
    if (!parts) parts = &t_tabListParts.emplace_back(), parts->list = winrt::make_weak(sv);
    if (parts->revision == revision && now - parts->found < 2000) return *parts;
    parts->revision = revision, parts->found = now;
    auto collect = [&](const wchar_t* name, std::vector<winrt::weak_ref<mux::FrameworkElement>>& out) {
        std::vector<std::pair<double, mux::FrameworkElement>> found;
        for (auto h : FindNodes(name)) {
            try {  // (an element of another window's thread can't be used from here: skipped)
                auto fe = Obj<mux::FrameworkElement>(h);
                if (!fe || !InsideOf(fe, sv)) continue;
                // Top to bottom, as a walk down the list meets them; ones not laid out (collapsed) last.
                double y = fe.ActualHeight() > 0 ? fe.TransformToVisual(sv).TransformPoint({0, 0}).Y : 1e9;
                found.push_back({y, fe});
            } catch (...) {
            }
        }
        std::stable_sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first < b.first; });
        out.clear();
        for (auto& [y, fe] : found) out.push_back(winrt::make_weak(fe));
    };
    collect(L"TabSeparatorRow", parts->seps);
    collect(L"RowsPanel", parts->rows);
    return *parts;
}

// The tab list's first RowsPanel (as the walk down found it: the top one).
static muxc::StackPanel FirstRowsPanel(const muxc::ScrollViewer& sv) {
    for (auto& w : PartsOf(sv).rows)
        if (auto p = w.get().try_as<muxc::StackPanel>()) return p;
    return nullptr;
}

// Dia's lasting divider below pinned tabs, in this tab list (it scrolls with the tabs), if it's shown.
static muxc::Grid DiaPinnedSep(const muxc::ScrollViewer& sv) {
    if (!sv) return nullptr;
    for (auto& w : PartsOf(sv).seps) {
        auto fe = w.get();
        if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.ActualHeight() <= 0) continue;
        auto sep = fe.try_as<muxc::Grid>();
        return sep && sep.IsLoaded() && sep.ColumnDefinitions().Size() >= 2 && !DiaSepAsking(sep) ? sep : nullptr;
    }
    return nullptr;
}

// With pinned tabs, Tidy is about the other tabs only: the prompt says so and names the pinned ones (the
// tab rows above Dia's divider, in the window in front), so the chat leaves them as they are.
static std::wstring PinnedRowTitle(const mux::FrameworkElement& row) {
    std::wstring best;
    FirstIn(row, [&](const mux::FrameworkElement& fe) {
        if (auto tb = fe.try_as<muxc::TextBlock>()) {
            std::wstring t(tb.Text());
            if (t.size() > best.size() && !(t.size() == 1 && t[0] >= 0xE000 && t[0] <= 0xF8FF)) best = t;  // (not an icon glyph)
        }
        return false;
    });
    return best;
}

static std::wstring TidyPrompt();
std::string Tidy_PromptText() { return N(TidyPrompt()); }  // (`diatweaks probe TIDYPROMPT`)

static std::wstring TidyPrompt() {
    std::vector<std::wstring> pinned;
    bool any = false;
    for (auto h : FindNodes(L"TabListScrollViewer")) {
        auto sv = Obj<muxc::ScrollViewer>(h);
        if (!sv || !sv.XamlRoot() || sv.ActualWidth() <= 0) continue;
        HWND top = TopWindowFor(sv.XamlRoot());
        if (top && DiaIsForeground() && top != GetForegroundWindow()) continue;  // (the window in front)
        auto sep = DiaPinnedSep(sv);
        if (!sep) continue;
        any = true;
        double sepY = sep.TransformToVisual(sv).TransformPoint({0, 0}).Y;
        FirstIn(sv, [&](const mux::FrameworkElement& fe) {
            auto uc = fe.try_as<muxc::UserControl>();
            auto g = uc ? uc.Content().try_as<muxc::Grid>() : nullptr;
            if (!g || g.ColumnDefinitions().Size() != 5 || fe.ActualHeight() <= 0) return false;
            if (fe.TransformToVisual(sv).TransformPoint({0, 0}).Y >= sepY) return false;
            auto t = PinnedRowTitle(fe);
            if (!t.empty() && std::find(pinned.begin(), pinned.end(), t) == pinned.end()) pinned.push_back(t);
            return false;
        });
    }
    if (!any) return kTidyPrompt;
    std::wstring p = L"Group my open tabs by topic using only their titles and addresses, but only the tabs that aren't "
                     L"pinned: leave my pinned tabs exactly as they are (don't group, move, unpin or close them).";
    if (!pinned.empty()) {
        p += L" My pinned tabs are:";
        for (size_t i = 0; i < pinned.size() && i < 40; i++) p += (i ? L", \"" : L" \"") + pinned[i] + L"\"";
        p += L".";
    }
    return p + L" Just make the groups; no need to reply.";
}

// Pinned tabs: the buttons go into Dia's own divider below them, in the column of its Clear Tabs (kept
// out of sight with MaxWidth 0, as Dia shows and hides it itself), and Dia's line is the one that waves.
// The divider lets no clicks through as Dia has it; it's made clickable (its empty parts still aren't).
static std::shared_ptr<TidyRow> BuildTidySep(const muxc::ScrollViewer& sv, const muxc::Grid& root, const muxc::Grid& sep,
                                             const TidyLook& look) {
    auto rec = std::make_shared<TidyRow>();
    rec->sep = true;
    rec->scroll = winrt::make_weak(sv);
    rec->root = winrt::make_weak(root);
    rec->sepGrid = winrt::make_weak(sep);
    rec->look = look.key();
    mux::FrameworkElement diaLine{nullptr};
    for (auto const& c : sep.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        if (fe.Name() == L"CloseAllButton") {
            if (auto b = fe.try_as<muxc::Button>()) {
                rec->diaClear = winrt::make_weak(b);
                rec->diaClearMaxW = b.ReadLocalValue(mux::FrameworkElement::MaxWidthProperty());
                b.MaxWidth(0);
            }
        } else if (!diaLine && fe.try_as<muxc::Border>() && muxc::Grid::GetColumn(fe) == 0)
            diaLine = fe;
    }
    if (diaLine) {  // the wave, over Dia's line (and as wide)
        auto box = MakeWaveBox(rec);
        muxc::Grid::SetColumn(box, 0);
        muxc::Grid::SetColumnSpan(box, muxc::Grid::GetColumnSpan(diaLine));
        box.Margin(diaLine.Margin());
        box.IsHitTestVisible(false);
        sep.Children().Append(box);
        rec->line = winrt::make_weak(mux::UIElement(diaLine));
    }
    auto row = muxc::Grid();
    row.Name(L"diatweaksTidySep");
    row.Opacity(0);
    row.Visibility(mux::Visibility::Collapsed);
    row.VerticalAlignment(mux::VerticalAlignment::Center);
    row.Margin({kTidyGap, 0, 0, 0});
    muxc::Grid::SetColumn(row, 1);
    row.Children().Append(TidyButtons(rec, look));
    sep.Children().Append(row);
    rec->row = winrt::make_weak(row);
    rec->diaSepHit = sep.ReadLocalValue(mux::UIElement::IsHitTestVisibleProperty());
    sep.IsHitTestVisible(true);
    std::weak_ptr<TidyRow> weakRec = rec;
    rec->sepHitToken = sep.RegisterPropertyChangedCallback(
        mux::UIElement::IsHitTestVisibleProperty(), [weakRec](mux::DependencyObject const& o, mux::DependencyProperty const&) {
            auto g = o.try_as<mux::UIElement>();
            auto p = weakRec.lock();
            if (!g || g.IsHitTestVisible() || !p || p->hitGaveUp) return;
            // Dia turning it back off again and again: leave it to Dia rather than fight every frame.
            ULONGLONG now = GetTickCount64();
            if (now - p->hitWindow > 1000) p->hitWindow = now, p->hitFights = 0;
            if (++p->hitFights > 10) {
                p->hitGaveUp = true;
                Log("tidy: Dia keeps its divider unclickable: left as is");
                return;
            }
            g.IsHitTestVisible(true);
        });
    StyleButtons(*rec);
    TrackTidyHover(rec, root);
    Log("tidy: buttons put in Dia's divider (%s)", N(rec->look).c_str());
    return rec;
}

void Tidy_ShowTip(const wchar_t* text) {
    for (auto& p : t_tidyRows) {
        auto b = p->tidyBtn.get();
        if (!b || !b.IsLoaded() || b.ActualWidth() <= 0) continue;
        muxc::ToolTip tip;
        tip.Content(box_value(text));
        muxc::ToolTipService::SetToolTip(b, tip);
        tip.IsOpen(true);
        auto weak = winrt::make_weak(tip);
        auto timer = b.DispatcherQueue().CreateTimer();
        timer.Interval(std::chrono::milliseconds(3000));
        timer.IsRepeating(false);
        timer.Tick([weak](auto&&, auto&&) {
            if (auto t = weak.get()) t.IsOpen(false);
        });
        timer.Start();
        static thread_local std::vector<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer> keep;
        keep.push_back(timer);
        if (keep.size() > 4) keep.erase(keep.begin());
    }
}

// Tabs on top: the buttons, icons only (no room for text), right after Dia's + in the tab strip.
static mux::FrameworkElement StripPlusButton(const muxc::Grid& host) {
    return FirstIn(host, [](const mux::FrameworkElement& fe) {
        if (!fe.try_as<muxc::Button>()) return false;
        auto icon = FirstIn(fe, [](const mux::FrameworkElement& x) { return (bool)x.try_as<muxc::FontIcon>(); }).try_as<muxc::FontIcon>();
        return icon && icon.Glyph() == L"\uE710";  // (the + glyph)
    });
}

static std::wstring StripLook(const TidyLook& look) {
    return L"i" + std::wstring(look.tidy ? L"T" : L"") + (look.clear ? L"C" : L"");
}

static std::shared_ptr<TidyRow> BuildTidyStrip(const muxc::Grid& host, const TidyLook& look) {
    // The icons go at the right end of the tab bar, in a fixed spot: Dia's tab strip is narrowed by their
    // width (so tabs never slide under them) and they sit in its parent, aligned right. (Placed after
    // Dia's + they would move whenever the tabs change.)
    auto parent = muxm::VisualTreeHelper::GetParent(host).try_as<muxc::Grid>();
    if (!parent) return nullptr;
    auto rec = std::make_shared<TidyRow>();
    rec->strip = true;
    rec->root = winrt::make_weak(parent);
    rec->stripHost = winrt::make_weak(host.as<mux::FrameworkElement>());
    rec->look = StripLook(look);
    std::weak_ptr<TidyRow> weak = rec;
    auto row = muxc::Grid();
    row.Name(L"diatweaksTidyStrip");
    row.HorizontalAlignment(mux::HorizontalAlignment::Right);
    row.VerticalAlignment(mux::VerticalAlignment::Center);
    row.Margin({0, 0, 4, 0});
    row.Opacity(0);
    row.Visibility(mux::Visibility::Collapsed);
    muxc::Grid::SetRow(row, muxc::Grid::GetRow(host)), muxc::Grid::SetColumn(row, muxc::Grid::GetColumn(host));
    auto buttons = muxc::StackPanel();
    buttons.Orientation(muxc::Orientation::Horizontal);
    buttons.Spacing(2);
    if (look.tidy) buttons.Children().Append(TidyButton(rec, true, false));
    if (look.clear) buttons.Children().Append(TidyButton(rec, false, false));
    row.Children().Append(buttons);
    parent.Children().Append(row);
    rec->row = winrt::make_weak(row);
    StyleButtons(*rec);
    // Hover: anywhere on the tab bar (the strip and our icons).
    rec->moved = parent.PointerMoved([weak](auto&&, auto&&) {
        auto p = weak.lock();
        if (!p || p->hovered) return;
        p->hovered = true, p->hideAt = 0;
        if (p->eligible) p->target = 1;
        EnsureTidyFrames();
    });
    rec->exited = parent.PointerExited([weak](auto&&, auto&&) {
        auto p = weak.lock();
        if (p && p->hovered) p->hovered = false, p->hideAt = GetTickCount64() + 300, EnsureTidyFrames();
    });
    Log("tidy: strip added (%s)", N(rec->look).c_str());
    return rec;
}

static void PlaceTidyStrip(TidyRow& r) {
    auto host = r.stripHost.get();
    auto row = r.row.get();
    if (!host || !row) return;
    double w = (r.look.size() - 1) * 24.4 + 6;  // (its icons, 22.4 wide with 2 between, and a gap)
    auto m = host.Margin();
    if (!r.reserved) r.diaMargin = m, r.reserved = true;
    if (std::abs(m.Right - (r.diaMargin.Right + w)) > 0.5) host.Margin({m.Left, m.Top, r.diaMargin.Right + w, m.Bottom});
    r.eligible = true;
    if (auto plus = StripPlusButton(host.as<muxc::Grid>())) {  // the color of Dia's +
        auto icon = FirstIn(plus, [](const mux::FrameworkElement& x) { return (bool)x.try_as<muxc::FontIcon>(); }).try_as<muxc::FontIcon>();
        if (auto br = icon ? icon.Foreground().try_as<muxm::SolidColorBrush>() : nullptr) {
            auto c = br.Color();
            if (c.R != r.stripColor.R || c.G != r.stripColor.G || c.B != r.stripColor.B) r.stripColor = c, StyleButtons(r);
        }
    }
}

// Any tab row at all (as AllTabRows, but stops at the first one).
static bool AnyTabRow() {
    for (auto h : FindNodes(L"RowsPanel"))
        if (auto rows = Obj<mux::FrameworkElement>(h); rows && rows.ActualHeight() > 0)
            if (FirstIn(rows, [](const mux::FrameworkElement& fe) {
                    auto uc = fe.try_as<muxc::UserControl>();
                    auto g = uc ? uc.Content().try_as<muxc::Grid>() : nullptr;
                    return g && g.ColumnDefinitions().Size() == 5;
                }))
                return true;
    return false;
}

// Runs on the 100 ms tick. Looking through the tab list (every tab's elements) is the costly part, so it
// happens every 5th tick (or right away while Tidy or Clear works, or with no rows yet); the ticks between
// only check that our rows are still there. Hovers and clicks don't wait for it (they have handlers).
static void UpdateTidyTabs() {
    CheckFreeze();
    RunTidySteps();
    CheckUnpark();
    bool on = Engine_TweakOn(L"tidyTabs");
    static thread_local unsigned tick = 0;
    static thread_local bool wasOn = false;
    bool full = ++tick % 5 == 0 || TidyBusy() || t_clear.phase || (on && !wasOn);
    wasOn = on;
    if (on && !full) {
        for (auto& p : t_tidyRows) {
            if (!p->row.get() || !p->root.get()) full = true;
            if (auto host = p->strip && p->reserved ? p->stripHost.get() : nullptr) {  // (Dia may lay it out again)
                double w = (p->look.size() - 1) * 24.4 + 6;
                auto m = host.Margin();
                if (std::abs(m.Right - (p->diaMargin.Right + w)) > 0.5) host.Margin({m.Left, m.Top, p->diaMargin.Right + w, m.Bottom});
            }
        }
        if (!full) return;
    }
    // How long the full scans take, logged now and then (a minute in, then every 10 minutes).
    struct ScanTimer {
        LARGE_INTEGER a{};
        bool on;
        explicit ScanTimer(bool on) : on(on) { QueryPerformanceCounter(&a); }
        ~ScanTimer() {
            if (!on) return;
            static thread_local double total = 0, worst = 0;
            static thread_local int n = 0, reports = 0;
            LARGE_INTEGER b, f;
            QueryPerformanceCounter(&b), QueryPerformanceFrequency(&f);
            double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
            total += ms, worst = (std::max)(worst, ms), n++;
            if (n >= (reports ? 1200 : 120)) {
                Log("tidy: scan %.1f ms on average, %.1f ms at most (%d scans, %zu rows)", total / n, worst, n, t_tidyRows.size());
                total = worst = 0, n = 0, reports++;
            }
        }
    } timer(on);
    auto look = TidyOptions();
    for (auto it = t_tidyRows.begin(); it != t_tidyRows.end();) {
        auto& r = **it;
        auto host = r.root.get();
        auto sh = r.stripHost.get();
        bool gone = r.strip ? (!sh || !sh.IsLoaded() || sh.ActualWidth() <= 0) : !r.scroll.get();
        if (r.sep && !gone && on) {  // Dia's divider went, or now asks to confirm (Dia's own button then)
            auto g = r.sepGrid.get();
            gone = !g || DiaPinnedSep(r.scroll.get()) != g;
            if (g && !gone && !g.IsHitTestVisible() && !r.hitGaveUp) g.IsHitTestVisible(true);
        }
        bool stale = gone || !r.row.get() || !host || (r.look != (r.strip ? StripLook(look) : look.key()) && !TidyBusy());
        if (!on || stale) {
            RemoveTidyRow(r);
            it = t_tidyRows.erase(it);
        } else
            ++it;
    }
    if (!on) return;
    // Rows that keep going stale and being rebuilt (Dia relaying out the list under them) would rebuild
    // every tick: after 8 builds in 10 s, no new ones for 10 s.
    static thread_local ULONGLONG buildWindow = 0, buildPause = 0;
    static thread_local int builds = 0;
    ULONGLONG nowMs = GetTickCount64();
    if (nowMs - buildWindow > 10000) buildWindow = nowMs, builds = 0;
    bool canBuild = nowMs >= buildPause;
    auto built = [&] {
        if (++builds > 8 && canBuild) {
            Log("tidy: rows rebuilt %d times in 10 s: pausing", builds);
            buildPause = nowMs + 10000, canBuild = false;
        }
    };
    // Dia's own divider is up asking to confirm Close All Tabs: ours shuts. (The lasting one below pinned
    // tabs takes the buttons instead: see BuildTidySep.)
    bool diaLine = false;
    for (auto h : FindNodes(L"TabSeparatorRow"))
        if (auto fe = Obj<muxc::Grid>(h); fe && fe.Visibility() == mux::Visibility::Visible && fe.ActualHeight() > 0 && DiaSepAsking(fe))
            diaLine = true;
    for (auto h : FindNodes(L"TabListScrollViewer")) {
        auto sv = Obj<muxc::ScrollViewer>(h);
        auto root = sv ? muxm::VisualTreeHelper::GetParent(sv).try_as<muxc::Grid>() : nullptr;
        if (!root || root.Name() != L"RootGrid") continue;
        auto it = std::find_if(t_tidyRows.begin(), t_tidyRows.end(), [&](auto& p) { return !p->sep && p->scroll.get() == sv; });
        if (it == t_tidyRows.end()) {
            if (!canBuild) continue;
            t_tidyRows.push_back(BuildTidyRow(sv, root, look));
            it = std::prev(t_tidyRows.end());
            built();
        }
        auto& r = **it;
        // Pinned tabs: the buttons are in Dia's divider below them, and our row stays shut.
        auto sep = DiaPinnedSep(sv);
        // Any tabs in the list, loose or in groups (Clear and a new Tidy both apply to grouped tabs too).
        bool tabs = TabsBelow(sv) > 0 || AnyTabRow();
        r.eligible = !diaLine && !sep && tabs;
        double want = TidyWant(r, look.always);
        if (want != r.target && !r.hideAt) r.target = want, EnsureTidyFrames();
        if (!sep) continue;
        auto si = std::find_if(t_tidyRows.begin(), t_tidyRows.end(), [&](auto& p) { return p->sep && p->sepGrid.get() == sep; });
        if (si == t_tidyRows.end()) {
            if (!canBuild) continue;
            t_tidyRows.push_back(BuildTidySep(sv, root, sep, look));
            si = std::prev(t_tidyRows.end());
            built();
            if (TidyBusy()) ShowWave(*si, true), (*si)->target = 1;
        }
        auto& s = **si;
        s.eligible = !diaLine && tabs;
        double sw = TidyWant(s, look.always);
        if (sw != s.target && !s.hideAt) s.target = sw, EnsureTidyFrames();
    }
    for (auto h : FindNodes(L"TabStripContentHost")) {
        auto host = Obj<muxc::Grid>(h);
        if (!host || !host.IsLoaded() || host.ActualWidth() <= 0) continue;
        auto it = std::find_if(t_tidyRows.begin(), t_tidyRows.end(), [&](auto& p) { return p->strip && p->stripHost.get() == host; });
        if (it == t_tidyRows.end()) {
            if (!canBuild) continue;
            auto rec = BuildTidyStrip(host, look);
            if (!rec) continue;
            t_tidyRows.push_back(rec);
            it = std::prev(t_tidyRows.end());
            built();
        }
        auto& r = **it;
        PlaceTidyStrip(r);
        double want = TidyWant(r, look.always);
        if (want != r.target && !r.hideAt) r.target = want, EnsureTidyFrames();
    }
}

// --- Don't pop up downloads: close the downloads list when Dia opens it by itself for a new
// download (not when you click the downloads button).
static thread_local std::set<InstanceHandle> t_seenPopups;

static void UpdateDownloadsPopup() {
    if (!Engine_TweakOn(L"dontPopUpDownloads")) {
        t_seenPopups.clear();
        return;
    }
    LASTINPUTINFO li{sizeof(li)};
    GetLastInputInfo(&li);
    bool userJustActed = GetTickCount() - li.dwTime < 600;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (r.type != L"Microsoft.UI.Xaml.Controls.Primitives.Popup" || t_seenPopups.count(r.handle)) return;
        auto popup = Obj<muxc::Primitives::Popup>(r.handle);
        if (!popup || !popup.IsOpen()) return;
        t_seenPopups.insert(r.handle);
        auto child = popup.Child();
        if (!child) return;
        auto dl = FindVisual(child, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe) return false;
            std::wstring n(fe.Name());
            std::wstring t(winrt::get_class_name(fe));
            return n.find(L"Download") != std::wstring::npos || t.find(L"Download") != std::wstring::npos;
        });
        if (dl && !userJustActed) {
            popup.IsOpen(false);
            Log("closed downloads pop-up");
        }
    });
}

// --- Downloads folder button: a folder icon in the downloads list's header, left of Clear, that opens
// the folder Dia saves downloads to in File Explorer.

// Dia's download folder: Chromium's download.default_directory for the last used profile, if set;
// else Windows' Downloads folder. Reads files, so call it off the UI thread.
static std::wstring DiaDownloadFolder() {
    namespace json = winrt::Windows::Data::Json;
    std::wstring dir;
    try {
        auto read = [](const std::wstring& path, json::JsonObject& out) {
            std::ifstream in(path, std::ios::binary);
            if (!in) return false;
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return json::JsonObject::TryParse(winrt::to_hstring(text), out);
        };
        auto child = [](const json::JsonObject& o, const wchar_t* key) -> json::JsonObject {
            if (!o) return nullptr;
            auto v = o.TryLookup(key);
            return v && v.ValueType() == json::JsonValueType::Object ? v.GetObject() : nullptr;
        };
        // Dia is packaged: its user data is in the package's LocalCache, which the process also sees at
        // the usual %LOCALAPPDATA% path.
        std::vector<std::wstring> roots;
        if (const wchar_t* la = _wgetenv(L"LOCALAPPDATA")) {
            roots.push_back(std::wstring(la) + L"\\Dia\\User Data");
            UINT32 n = 0;
            if (GetCurrentPackageFamilyName(&n, nullptr) == ERROR_INSUFFICIENT_BUFFER && n) {
                std::wstring fam(n, L'\0');
                if (GetCurrentPackageFamilyName(&n, fam.data()) == ERROR_SUCCESS) {
                    fam.resize(wcslen(fam.c_str()));
                    roots.push_back(std::wstring(la) + L"\\Packages\\" + fam + L"\\LocalCache\\Local\\Dia\\User Data");
                }
            }
        }
        for (auto& root : roots) {
            std::wstring profile = L"Default";
            json::JsonObject state{nullptr};
            if (read(root + L"\\Local State", state))
                if (auto p = child(state, L"profile"))
                    if (auto last = p.TryLookup(L"last_used"); last && last.ValueType() == json::JsonValueType::String &&
                                                              !last.GetString().empty())
                        profile = last.GetString();
            json::JsonObject prefs{nullptr};
            if (!read(root + L"\\" + profile + L"\\Preferences", prefs)) continue;
            if (auto d = child(prefs, L"download"))
                if (auto v = d.TryLookup(L"default_directory"); v && v.ValueType() == json::JsonValueType::String)
                    dir = v.GetString();
            break;
        }
    } catch (...) {
    }
    DWORD attr = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        dir.clear();
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) dir = p;
        CoTaskMemFree(p);
    }
    return dir;
}

static void OpenDownloadFolder() {
    std::thread([] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::wstring dir = DiaDownloadFolder();
        if (!dir.empty()) {
            auto r = (INT_PTR)ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            Log("downloads folder: opened %ls (%d)", dir.c_str(), (int)r);
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

static void UpdateDownloadsFolderButton() {
    bool on = Engine_TweakOn(L"downloadsFolderButton");
    for (auto h : FindNodes(L"ClearDownloadsButton")) {
        auto clear = Obj<muxc::Button>(h);
        auto header = clear ? muxm::VisualTreeHelper::GetParent(clear).try_as<muxc::Grid>() : nullptr;
        if (!header) continue;
        muxc::Button folder{nullptr};
        for (auto const& c : header.Children())
            if (auto b = c.try_as<muxc::Button>(); b && b.Name() == L"diatweaksDownloadsFolder") folder = b;
        if (!on) {
            uint32_t i;
            if (folder && header.Children().IndexOf(folder, i)) header.Children().RemoveAt(i);
            continue;
        }
        if (!folder) {
            folder = muxc::Button();
            folder.Name(L"diatweaksDownloadsFolder");
            if (auto style = clear.Style()) folder.Style(style);  // Dia's look for the header's buttons
            folder.Padding({0, 0, 0, 0});
            folder.Width(28);
            folder.MinWidth(0);
            folder.VerticalAlignment(mux::VerticalAlignment::Center);
            folder.HorizontalAlignment(mux::HorizontalAlignment::Right);
            muxc::FontIcon icon;
            icon.Glyph(L"\xE838");  // FolderOpen
            icon.FontSize(14);
            folder.Content(icon);
            muxc::ToolTipService::SetToolTip(folder, box_value(L"Open downloads folder"));
            mux::Automation::AutomationProperties::SetName(folder, L"Open downloads folder");
            folder.Click([](auto&&, auto&&) { OpenDownloadFolder(); });
            header.Children().Append(folder);
        }
        // In the title's (star) column, at its right end: just left of Clear's (auto) column, or at the
        // header's right edge while Clear is hidden (that column is then empty).
        int col = (std::max)(0, muxc::Grid::GetColumn(clear) - 1);
        if (muxc::Grid::GetColumn(folder) != col) muxc::Grid::SetColumn(folder, col);
        if (muxc::Grid::GetRow(folder) != muxc::Grid::GetRow(clear)) muxc::Grid::SetRow(folder, muxc::Grid::GetRow(clear));
        double h = clear.ActualHeight() > 0 ? clear.ActualHeight() : 24;
        if (std::abs(folder.Height() - h) > 0.5 || std::isnan(folder.Height())) folder.Height(h);
        if (folder.MinHeight() != 0) folder.MinHeight(0);
        // Clear's rounded hover: its corner radius (on the button, or on its template's background), else 4.
        auto radiusOf = [](const muxc::Button& b) {
            auto r = b.CornerRadius();
            if (r.TopLeft > 0) return r;
            if (auto bg = FindByName(b, L"BackgroundRect").try_as<muxc::Border>(); bg && bg.CornerRadius().TopLeft > 0)
                return bg.CornerRadius();
            return mux::CornerRadius{4, 4, 4, 4};
        };
        auto want = radiusOf(clear);
        if (folder.CornerRadius() != want) folder.CornerRadius(want);
        if (auto bg = FindByName(folder, L"BackgroundRect").try_as<muxc::Border>(); bg && bg.CornerRadius() != want) bg.CornerRadius(want);
        // Its hover drawn whole: the template's parts aren't clipped to a box smaller than the button.
        if (auto rg = FindByName(folder, L"RootGrid").try_as<muxc::Grid>(); rg && rg.CornerRadius() != want) rg.CornerRadius(want);
        mux::Thickness m{0, 0, 2, 0};  // (with the header's column spacing, a small gap from Clear)
        if (col == muxc::Grid::GetColumn(clear) && clear.Visibility() == mux::Visibility::Visible) m.Right = clear.ActualWidth() + 6;
        auto cur = folder.Margin();
        if (cur.Left != m.Left || cur.Right != m.Right || cur.Top != m.Top || cur.Bottom != m.Bottom) folder.Margin(m);
    }
}

// --- Hide tab hover card: the card (title, site, pin/bookmark/... buttons) Dia shows when the pointer
// rests on a tab or pinned tab. It's a flyout whose content holds TitleText, SubtitleText and
// ActionsRow; its FlyoutPresenter is collapsed, so nothing is drawn and nothing can be clicked.
static thread_local std::vector<winrt::weak_ref<muxc::FlyoutPresenter>> t_hiddenCards;
static thread_local bool t_cardPending = false;
static thread_local winrt::event_token t_cardToken{};

static void HideHoverCard(const mux::FrameworkElement& row) {
    auto panel = muxm::VisualTreeHelper::GetParent(row);
    if (!panel) return;
    auto has = [&](const wchar_t* name) {
        return FindVisual(panel, [name](const mux::DependencyObject& d) {
                   auto fe = d.try_as<mux::FrameworkElement>();
                   return fe && fe.Name() == name;
               }) != nullptr;
    };
    if (!has(L"TitleText") || !has(L"SubtitleText")) return;
    mux::DependencyObject p = panel;
    for (int i = 0; p && i < 20; i++, p = muxm::VisualTreeHelper::GetParent(p)) {
        auto fp = p.try_as<muxc::FlyoutPresenter>();
        if (!fp) continue;
        if (fp.Visibility() != mux::Visibility::Collapsed) {
            fp.Visibility(mux::Visibility::Collapsed);
            t_hiddenCards.push_back(winrt::make_weak(fp));
            static int n = 0;
            if (n++ < 5) Log("hid tab hover card");
        }
        return;
    }
}

static void UpdateHoverCards() {
    if (!Engine_TweakOn(L"hideTabHoverCard")) {
        for (auto& w : t_hiddenCards)
            if (auto fp = w.get()) fp.Visibility(mux::Visibility::Visible);
        t_hiddenCards.clear();
        return;
    }
    for (auto h : FindNodes(L"ActionsRow"))
        if (auto row = Obj<mux::FrameworkElement>(h)) HideHoverCard(row);
}

// Runs before the next frame, so the card never shows up even for one frame.
static void ScheduleHoverCards() {
    if (t_cardPending || !Engine_TweakOn(L"hideTabHoverCard")) return;
    t_cardPending = true;
    t_cardToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_cardToken);
        t_cardPending = false;
        try {
            UpdateHoverCards();
        } catch (...) {
        }
    });
}

// ---------------------------------------------------------------- Arc pinned tabs
// Like Arc's pinned tabs: on hover, a pinned tab that has gone somewhere else shows "–" at its right
// end, which takes it back to its pinned page (Dia's own "Back to Pinned URL"); one still on its page
// shows ✕, Dia's own Close tab (which Dia leaves off pinned tabs outside folders, and which removes
// the pinned tab, as its menu's Close does). A tab is pinned when its row is above Dia's
// TabSeparatorRow (the line with Clear) in the sidebar's list. Dia's row is a UserControl whose grid
// has five columns, its ✕ ("Close tab") in the last; "Back to Pinned URL" is a button Dia adds over
// the icon while the tab is away from its pinned page.
// Nothing is added to Dia's row (Dia adds and removes its own buttons there, and a stranger among
// them broke Back to Pinned URL and then Dia): the – / ✕ is a button in a popup laid over the row's
// right end, and its click presses Dia's own button. Under it Dia's ✕ is kept laid out (invisible,
// not clickable) so the title fades out before it, as on any hovered tab.

struct PinnedRow {
    winrt::weak_ref<muxc::UserControl> row;
    winrt::weak_ref<muxc::Grid> grid;
    winrt::event_token entered{}, exited{}, canceled{};
    bool pinned = false, inFolder = false;
};
static thread_local std::vector<PinnedRow> t_pinnedRows;

static thread_local struct {
    muxc::Primitives::Popup popup{nullptr};
    muxc::Button button{nullptr};
    muxc::FontIcon icon{nullptr};
    winrt::weak_ref<muxc::Grid> grid;      // the row it's over
    // Dia's ✕ on that row, held in the layout but invisible while ours is over it: its column then
    // takes the room it takes on any hovered tab, so the title stops short of our button.
    winrt::weak_ref<muxc::Button> held;
    mux::Visibility heldVisibility = mux::Visibility::Collapsed;
    int64_t heldToken = 0;
    bool away = false;                     // showing – (else ✕)
    bool overRow = false, overButton = false;
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer timer{nullptr};
} t_pin;

static muxc::Button RowButton(const muxc::Grid& g, const wchar_t* name, bool visibleOnly) {
    for (auto const& c : g.Children())
        if (auto b = c.try_as<muxc::Button>()) {
            if (visibleOnly && b.Visibility() != mux::Visibility::Visible) continue;
            if (winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::GetName(b) == name) return b;
        }
    return nullptr;
}

static PinnedRow* PinnedRowFor(const muxc::Grid& g) {
    for (auto& r : t_pinnedRows)
        if (g && r.grid.get() == g) return &r;
    return nullptr;
}

static void ReleaseDiaClose() {
    if (auto c = t_pin.held.get()) {
        c.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), t_pin.heldToken);
        c.Opacity(1), c.IsHitTestVisible(true);
        c.Visibility(t_pin.heldVisibility);
    }
    t_pin.held = nullptr;
    t_pin.heldToken = 0;
}

static void HoldDiaClose(const muxc::Button& close) {
    if (t_pin.held.get() == close) return;
    ReleaseDiaClose();
    t_pin.heldVisibility = close.Visibility();
    close.Opacity(0), close.IsHitTestVisible(false);
    close.Visibility(mux::Visibility::Visible);
    t_pin.held = winrt::make_weak(close);
    // Dia collapses it again when its own hover ends (or never shows it, on pinned tabs): keep it laid out.
    t_pin.heldToken = close.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](auto const& sender, auto&&) {
        if (auto c = sender.template try_as<muxc::Button>(); c && t_pin.held.get() == c && c.Visibility() != mux::Visibility::Visible)
            c.Visibility(mux::Visibility::Visible);
    });
}

static void HidePinButton() {
    ReleaseDiaClose();
    if (t_pin.popup && t_pin.popup.IsOpen()) t_pin.popup.IsOpen(false);
    t_pin.grid = nullptr;
    t_pin.overRow = t_pin.overButton = false;
}

static void PressPinButton() {
    auto g = t_pin.grid.get();
    bool away = t_pin.away;
    HidePinButton();
    if (!g) return;
    // What it showed when clicked: – only ever goes back (never closes, which removes a pinned tab).
    if (away) {
        if (auto back = RowButton(g, L"Back to Pinned URL", false)) PressButton(back, "back to pinned");
    } else {
        PressButton(RowButton(g, L"Close tab", false), "close pinned");
    }
}

static void MakePinButton() {
    if (t_pin.popup) return;
    t_pin.icon = muxc::FontIcon();
    t_pin.icon.FontSize(10);
    t_pin.button = muxc::Button();
    t_pin.button.Name(L"diatweaksPinnedButton");
    t_pin.button.Content(t_pin.icon);
    t_pin.button.Click([](auto&&, auto&&) {
        try {
            PressPinButton();
        } catch (...) {
        }
    });
    t_pin.button.PointerEntered([](auto&&, auto&&) { t_pin.overButton = true; });
    t_pin.button.PointerExited([](auto&&, auto&&) {
        t_pin.overButton = false;
        if (t_pin.timer) t_pin.timer.Start();
    });
    t_pin.popup = muxc::Primitives::Popup();
    t_pin.popup.ShouldConstrainToRootBounds(false);
    t_pin.popup.Child(t_pin.button);
    // Leaving the row for the button (or back) fires a leave before the enter: decide a moment later.
    t_pin.timer = t_pin.button.DispatcherQueue().CreateTimer();
    t_pin.timer.Interval(std::chrono::milliseconds(80));
    t_pin.timer.IsRepeating(false);
    t_pin.timer.Tick([](auto&&, auto&&) {
        try {
            if (!t_pin.overRow && !t_pin.overButton) HidePinButton();
        } catch (...) {
        }
    });
}

// Dia's ✕ look, set on the button itself (Dia's style doesn't reach into a popup): no fill until the
// pointer is on it, a faint square then, the glyph in the sidebar's text color.
static void StylePinButton(bool dark) {
    static thread_local int styled = -1;
    if (styled == (int)dark) return;
    styled = dark;
    auto& b = t_pin.button;
    auto brush = [](uint8_t a, uint8_t v) { return muxm::SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(a, v, v, v)); };
    uint8_t ink = dark ? 255 : 0;
    auto res = b.Resources();
    auto put = [&](const wchar_t* key, const muxm::SolidColorBrush& v) { res.Insert(winrt::box_value(key), v); };
    put(L"ButtonBackground", brush(0, ink));
    put(L"ButtonBackgroundPointerOver", brush(dark ? 0x26 : 0x14, ink));
    put(L"ButtonBackgroundPressed", brush(dark ? 0x1a : 0x0e, ink));
    put(L"ButtonBorderBrush", brush(0, ink));
    put(L"ButtonBorderBrushPointerOver", brush(0, ink));
    put(L"ButtonBorderBrushPressed", brush(0, ink));
    put(L"ButtonForeground", brush(dark ? 0xcc : 0xb3, ink));
    put(L"ButtonForegroundPointerOver", brush(0xff, ink));
    put(L"ButtonForegroundPressed", brush(dark ? 0xb3 : 0x99, ink));
    b.Background(brush(0, ink));
    b.BorderThickness({0, 0, 0, 0});
    b.Padding({0, 0, 0, 0});
    b.CornerRadius({4, 4, 4, 4});
    b.MinWidth(0), b.MinHeight(0);
    b.HorizontalContentAlignment(mux::HorizontalAlignment::Center);
    b.VerticalContentAlignment(mux::VerticalAlignment::Center);
    b.RequestedTheme(dark ? mux::ElementTheme::Dark : mux::ElementTheme::Light);
    t_pin.icon.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
}

// Shows (or moves) the – / ✕ over this row's right end, where Dia's own ✕ goes. False: not for this row.
static bool PlacePinButton(const PinnedRow& r) {
    auto g = r.grid.get();
    auto row = r.row.get();
    if (!g || !row || !row.IsLoaded() || !r.pinned || g.ActualWidth() <= 0 || !g.XamlRoot()) return false;
    auto close = RowButton(g, L"Close tab", false);
    if (!close) return false;
    bool away = RowButton(g, L"Back to Pinned URL", true) != nullptr;
    if (!away && r.inFolder) return false;  // (Dia shows its own ✕ there)
    MakePinButton();
    t_pin.grid = winrt::make_weak(g);
    bool wasHeld = t_pin.held.get() == close;
    HoldDiaClose(close);
    if (!wasHeld) g.UpdateLayout();  // (its column now has its width: place ours on it)
    auto& b = t_pin.button;
    double w = close.ActualWidth() > 0 ? close.ActualWidth() : 22, h = close.ActualHeight() > 0 ? close.ActualHeight() : 22;
    if (b.Width() != w) b.Width(w), b.Height(h);
    StylePinButton(g.ActualTheme() != mux::ElementTheme::Light);
    winrt::hstring glyph = away ? L"" : L"";  // Remove (–) / Cancel (✕, as Dia's)
    if (t_pin.icon.Glyph() != glyph) {
        t_pin.icon.Glyph(glyph);
        const wchar_t* label = away ? L"Back to Pinned URL" : L"Close tab";
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, label);
        muxc::ToolTipService::SetToolTip(b, winrt::box_value(label));
    }
    t_pin.away = away;
    // Right on Dia's (invisible) ✕; before it's laid out, the grid's right end inside padding and margin.
    double x, y;
    if (close.ActualWidth() > 0) {
        auto c = close.TransformToVisual(nullptr).TransformPoint({0, 0});
        x = c.X, y = c.Y;
    } else {
        auto o = g.TransformToVisual(nullptr).TransformPoint({0, 0});
        x = o.X + g.ActualWidth() - g.Padding().Right - close.Margin().Right - w;
        y = o.Y + (g.ActualHeight() - h) / 2;
    }
    auto& p = t_pin.popup;
    if (p.XamlRoot() != g.XamlRoot()) p.IsOpen(false), p.XamlRoot(g.XamlRoot());
    if (std::abs(p.HorizontalOffset() - x) > 0.5) p.HorizontalOffset(x);
    if (std::abs(p.VerticalOffset() - y) > 0.5) p.VerticalOffset(y);
    if (!p.IsOpen()) p.IsOpen(true);
    return true;
}

static void PinnedRowHover(const winrt::weak_ref<muxc::Grid>& wg, bool on) {
    auto g = wg.get();
    auto r = PinnedRowFor(g);
    if (!r) return;
    if (on) {
        t_pin.overRow = PlacePinButton(*r);
        if (!t_pin.overRow && t_pin.grid.get() == g) HidePinButton();
    } else if (t_pin.grid.get() == g) {
        t_pin.overRow = false;
        if (t_pin.timer) t_pin.timer.Start();
    }
}

static void ForgetPinnedRow(PinnedRow& r) {
    if (auto row = r.row.get()) {
        row.PointerEntered(r.entered);
        row.PointerExited(r.exited);
        row.PointerCanceled(r.canceled);
    }
}

static void AdoptPinnedRow(const muxc::UserControl& row, const muxc::Grid& g) {
    PinnedRow r;
    r.row = winrt::make_weak(row);
    r.grid = winrt::make_weak(g);
    auto wg = r.grid;
    r.entered = row.PointerEntered([wg](auto&&, auto&&) {
        try {
            PinnedRowHover(wg, true);
        } catch (...) {
        }
    });
    r.exited = row.PointerExited([wg](auto&&, auto&&) {
        try {
            PinnedRowHover(wg, false);
        } catch (...) {
        }
    });
    r.canceled = row.PointerCanceled([wg](auto&&, auto&&) {
        try {
            PinnedRowHover(wg, false);
        } catch (...) {
        }
    });
    t_pinnedRows.push_back(std::move(r));
}

// --- And Dia's own "away from its pinned page" look goes, for Arc's: no "/" after the icon (the Path in
// Dia's Back to Pinned URL button, which also widens the icon column from 16 to 28) and no "Back to
// Pinned URL" line under the title on hover. Only properties change: the button stays (invisible, not
// clickable, no width), so Dia still knows the tab is away and the – above still presses it.
struct PinnedMark {
    winrt::weak_ref<muxc::Button> back;
    double opacity = 1, width = 0;
    winrt::weak_ref<mux::FrameworkElement> subtitle;
    mux::Visibility subtitleVisibility = mux::Visibility::Collapsed;
    int64_t subtitleToken = 0;
};
static thread_local std::vector<PinnedMark> t_pinnedMarks;

static void RestorePinnedMark(PinnedMark& m) {
    if (auto b = m.back.get()) b.Opacity(m.opacity), b.IsHitTestVisible(true), b.Width(m.width);
    if (auto s = m.subtitle.get()) {
        s.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), m.subtitleToken);
        s.Visibility(m.subtitleVisibility);
    }
}

static void UpdatePinnedMarks() {
    if (!Engine_TweakOn(L"arcPinnedTabs")) {
        for (auto& m : t_pinnedMarks) RestorePinnedMark(m);
        t_pinnedMarks.clear();
        return;
    }
    std::erase_if(t_pinnedMarks, [](PinnedMark& m) {
        auto b = m.back.get();
        if (b && b.IsLoaded()) return false;
        RestorePinnedMark(m);
        return true;
    });
    for (auto& row : AllTabRows()) {
        auto g = row.as<muxc::UserControl>().Content().try_as<muxc::Grid>();
        auto back = g ? RowButton(g, L"Back to Pinned URL", false) : nullptr;
        if (!back) continue;
        if (std::any_of(t_pinnedMarks.begin(), t_pinnedMarks.end(), [&](PinnedMark& m) { return m.back.get() == back; })) {
            if (back.Opacity() != 0) back.Opacity(0);  // (in case Dia animated it back)
            if (back.Width() != 0) back.Width(0);
            continue;
        }
        PinnedMark m;
        m.back = winrt::make_weak(back);
        m.opacity = back.Opacity();
        m.width = back.Width();
        back.Opacity(0), back.IsHitTestVisible(false), back.Width(0);
        // The line under the title: the grid in the title's stack that holds "Back to Pinned URL".
        for (auto const& c : g.Children()) {
            auto stack = c.try_as<muxc::StackPanel>();
            if (!stack) continue;
            for (auto const& line : stack.Children()) {
                auto fe = line.try_as<mux::FrameworkElement>();
                if (!fe || !FirstIn(fe, [](const mux::FrameworkElement& e) {
                        auto t = e.try_as<muxc::TextBlock>();
                        return t && t.Text() == L"Back to Pinned URL";
                    }))
                    continue;
                m.subtitle = winrt::make_weak(fe);
                m.subtitleVisibility = fe.Visibility();
                fe.Visibility(mux::Visibility::Collapsed);
                m.subtitleToken = fe.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](auto const& sender, auto&&) {
                    if (auto e = sender.template try_as<mux::FrameworkElement>(); e && e.Visibility() != mux::Visibility::Collapsed)
                        e.Visibility(mux::Visibility::Collapsed);
                });
            }
        }
        t_pinnedMarks.push_back(std::move(m));
    }
}

static void UpdatePinnedTabs() {
    if (!Engine_TweakOn(L"arcPinnedTabs")) {
        if (t_pin.popup) HidePinButton();
        for (auto& r : t_pinnedRows) ForgetPinnedRow(r);
        t_pinnedRows.clear();
        return;
    }
    std::erase_if(t_pinnedRows, [](PinnedRow& r) {  // rows that left the tree
        auto row = r.row.get();
        if (row && row.IsLoaded()) return false;
        ForgetPinnedRow(r);
        return true;
    });
    for (auto& r : t_pinnedRows) r.pinned = false;
    for (auto h : FindNodes(L"TabSeparatorRow")) {
        auto sep = Obj<mux::FrameworkElement>(h);
        auto list = sep ? muxm::VisualTreeHelper::GetParent(sep).try_as<muxc::StackPanel>() : nullptr;
        if (!list || list.ActualHeight() <= 0) continue;
        for (auto const& child : list.Children()) {
            if (child == sep) break;
            auto top = child.try_as<mux::FrameworkElement>();
            if (!top) continue;
            FirstIn(top, [&](const mux::FrameworkElement& fe) {
                auto uc = fe.try_as<muxc::UserControl>();
                auto g = uc ? uc.Content().try_as<muxc::Grid>() : nullptr;
                if (!g || g.ColumnDefinitions().Size() != 5) return false;
                bool inFolder = false;  // (another RowsPanel between the row and the list)
                for (auto p = muxm::VisualTreeHelper::GetParent(fe); p && p != list; p = muxm::VisualTreeHelper::GetParent(p))
                    if (auto pe = p.try_as<mux::FrameworkElement>(); pe && pe.Name() == L"RowsPanel") inFolder = true;
                auto r = PinnedRowFor(g);
                if (!r) AdoptPinnedRow(uc, g), r = PinnedRowFor(g);
                if (r) r->pinned = true, r->inFolder = inFolder;
                return false;
            });
        }
    }
    // Keep the shown button in step: the row scrolled, went back to its page, or stopped being pinned.
    if (t_pin.popup && t_pin.popup.IsOpen()) {
        auto r = PinnedRowFor(t_pin.grid.get());
        if (!r || !PlacePinButton(*r)) HidePinButton();
    }
}

// ---------------------------------------------------------------- Clean search box
// Dia's command box (New Tab page, Ctrl+L, Ctrl+T) has a second row under the text: "Add tabs or files"
// on the left, send (↑ / "Go ↵" / "Google ↵") on the right. With this patch that row goes: everything in
// it but the send button is collapsed, and the row's grid (ToolbarArea) moves up to the right end of the
// text row. The box becomes a single search line. Only the New Tab page's box (under VariantHost) and
// the command bar popover (under DynamicPopoverRoot) are touched, never chat. Off puts every value back.

struct CleanBoxState {
    winrt::weak_ref<muxc::Grid> area;     // ToolbarArea
    winrt::weak_ref<muxc::Grid> content;  // CommandBarContentGrid (its parent)
    winrt::weak_ref<muxc::Border> card;   // CommandBarCard (the box)
    mux::Thickness cardPadding{};
    winrt::weak_ref<mux::FrameworkElement> input;  // InputContent (the text row)
    mux::Thickness inputMargin{};
    winrt::event_token sizeToken{};
    double lineCenter = 0;  // middle of the first line of text, from the top of the text row
    double bottomPad = 0;   // card bottom padding that centers that line in the box
    bool measured = false;
    int row = 0;
    mux::HorizontalAlignment halign{};
    mux::VerticalAlignment valign{};
    mux::Thickness margin{};
    mux::GridLength rowHeight{};
    double minHeight = 0;  // the content grid's (Dia: 96, two rows)
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, mux::Visibility>> hidden;
};
static thread_local std::vector<CleanBoxState> t_cleanBoxes;
static thread_local bool t_cleanPending = false;
static thread_local winrt::event_token t_cleanToken{};

static void RestoreCleanBox(CleanBoxState& st) {
    for (auto& [w, v] : st.hidden)
        if (auto e = w.get()) e.Visibility(v);
    auto a = st.area.get();
    auto c = st.content.get();
    if (a) {
        muxc::Grid::SetRow(a, st.row);
        a.HorizontalAlignment(st.halign);
        a.VerticalAlignment(st.valign);
        a.Margin(st.margin);
    }
    if (c) c.MinHeight(st.minHeight);
    if (auto b = st.card.get()) b.Padding(st.cardPadding);
    if (auto i = st.input.get()) i.Margin(st.inputMargin);
    if (a && st.sizeToken) a.SizeChanged(st.sizeToken);
    if (c && st.row >= 0 && (uint32_t)st.row < c.RowDefinitions().Size())
        c.RowDefinitions().GetAt(st.row).Height(st.rowHeight);
}

// The New Tab page's box or the Ctrl+L / Ctrl+T command bar; not chat.
static bool CleanBoxScope(const mux::DependencyObject& el) {
    mux::DependencyObject p = el;
    for (int i = 0; p && i < 40; i++, p = muxm::VisualTreeHelper::GetParent(p))
        if (auto fe = p.try_as<mux::FrameworkElement>()) {
            auto n = fe.Name();
            if (n == L"AssistantPanelHost") return false;
            if (n == L"VariantHost" || n == L"DynamicPopoverRoot") return true;
        }
    return false;
}

// Middle of the text's first line, from the top of the text row: the icon left of the text is centered on it.
static double LineCenterInRow(const mux::FrameworkElement& input) {
    for (auto name : {L"QueryIcon", L"QueryIconImage", L"QueryChatIconHost"}) {
        auto e = FindByName(input, name);
        if (!e || e.Visibility() != mux::Visibility::Visible || e.ActualHeight() <= 0) continue;
        return e.TransformToVisual(input).TransformPoint({0, (float)(e.ActualHeight() / 2)}).Y;
    }
    return 0;
}

// Room Dia leaves free at the right end of the text row (New Tab: 32 px; Ctrl+L: none while its x shows).
static double FreeRightInRow(const mux::FrameworkElement& input) {
    double used = 0;
    for (auto name : {L"QueryTextBoxHost", L"QueryClearButton"}) {
        auto e = FindByName(input, name);
        if (!e || e.Visibility() != mux::Visibility::Visible || e.ActualWidth() <= 0) continue;
        double right = e.TransformToVisual(input).TransformPoint({(float)e.ActualWidth(), 0}).X;
        used = (std::max)(used, right);
    }
    return used > 0 ? (std::max)(0.0, input.ActualWidth() - used) : 0;
}

static void ScheduleCleanSearchBox();
static void UpdateCleanSearchBox() {
    if (!Engine_TweakOn(L"cleanSearchBox")) {
        if (!t_cleanBoxes.empty()) {
            for (auto& st : t_cleanBoxes) RestoreCleanBox(st);
            t_cleanBoxes.clear();
            Log("clean search box: off");
        }
        return;
    }
    for (auto h : FindNodes(L"ToolbarArea")) {
        auto area = Obj<muxc::Grid>(h);
        if (!area) continue;
        auto content = muxm::VisualTreeHelper::GetParent(area).try_as<muxc::Grid>();
        if (!content || content.Name() != L"CommandBarContentGrid" || !CleanBoxScope(content)) continue;
        if (!FindByName(area, L"SubmitButton")) continue;
        CleanBoxState* st = nullptr;
        for (auto& x : t_cleanBoxes)
            if (x.area.get() == area) st = &x;
        if (!st) {
            int row = muxc::Grid::GetRow(area);
            if (row <= 0 || (uint32_t)row >= content.RowDefinitions().Size()) continue;  // not Dia's usual layout
            CleanBoxState n;
            n.area = winrt::make_weak(area);
            n.content = winrt::make_weak(content);
            n.row = row;
            n.halign = area.HorizontalAlignment();
            n.valign = area.VerticalAlignment();
            n.margin = area.Margin();
            n.minHeight = content.MinHeight();
            if (auto card = muxm::VisualTreeHelper::GetParent(content).try_as<muxc::Border>();
                card && card.Name() == L"CommandBarCard")
                n.card = winrt::make_weak(card), n.cardPadding = card.Padding();
            n.rowHeight = content.RowDefinitions().GetAt(row).Height();
            t_cleanBoxes.push_back(std::move(n));
            st = &t_cleanBoxes.back();
            static int logged = 0;
            if (logged++ < 5) Log("clean search box: on (row %d)", row);
        }
        // Everything in the row but send (Dia can show more there later, e.g. while a chat runs).
        for (auto const& c : area.Children()) {
            auto fe = c.try_as<mux::FrameworkElement>();
            if (fe && fe.Name() == L"SubmitButton") continue;
            if (c.Visibility() == mux::Visibility::Collapsed) continue;
            bool known = false;
            for (auto& [w, v] : st->hidden)
                if (w.get() == c) known = true;
            if (!known) st->hidden.push_back({winrt::make_weak(c), c.Visibility()});
            c.Visibility(mux::Visibility::Collapsed);
        }
        // Into the text's row (InputContent; row 1 on Dia 1.5).
        int textRow = 1;
        for (auto const& c : content.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"InputContent")
                textRow = muxc::Grid::GetRow(fe);
        if (textRow == st->row) continue;
        // The button sits at the right end of the text row. Dia leaves some room there (32 px on the New
        // Tab page; on Ctrl+L its x takes it), but the button is wider while you type ("Go ↵",
        // "Google ↵", "Chat"), so the text row is pushed in by the rest: the text never runs under it.
        if (!st->input.get()) {
            for (auto const& c : content.Children())
                if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"InputContent")
                    st->input = winrt::make_weak(fe), st->inputMargin = fe.Margin();
            st->sizeToken = area.SizeChanged([](auto&&, auto&&) { ScheduleCleanSearchBox(); });
        }
        // The button is centered on the first line of text, and the card's bottom padding is set so that
        // line sits in the middle of the box (New Tab's row is 48 px with the text near its top, so it
        // loses its padding; Ctrl+L's 32 px row keeps it). Measured on every pass: Ctrl+L and Ctrl+T can
        // share one box laid out differently.
        if (auto in = st->input.get(); in && in.ActualHeight() > 0 && area.ActualHeight() > 0) {
            if (double c = LineCenterInRow(in); c > 0) {
                st->lineCenter = c;
                st->bottomPad = (std::clamp)(st->cardPadding.Top + 2 * c - in.ActualHeight(), 0.0, st->cardPadding.Bottom);
                st->measured = true;
            }
        }
        if (auto in = st->input.get()) {
            double extra = (std::max)(0.0, area.ActualWidth() - FreeRightInRow(in));
            auto m = in.Margin();
            if (std::abs(m.Right - (st->inputMargin.Right + extra)) > 0.5)
                in.Margin({m.Left, m.Top, st->inputMargin.Right + extra, m.Bottom});
        }
        if (muxc::Grid::GetRow(area) != textRow) muxc::Grid::SetRow(area, textRow);
        if (area.HorizontalAlignment() != mux::HorizontalAlignment::Right)
            area.HorizontalAlignment(mux::HorizontalAlignment::Right);
        if (area.VerticalAlignment() != mux::VerticalAlignment::Top)
            area.VerticalAlignment(mux::VerticalAlignment::Top);
        // Can be negative: on Ctrl+L / Ctrl+T the line's middle is 12 px into a 32 px row, so the 32 px
        // button rises 4 px into the card's top padding to stay level with the text.
        double top = st->measured ? (std::max)(-st->cardPadding.Top, st->lineCenter - area.ActualHeight() / 2) : 0;
        if (auto m = area.Margin(); std::abs(m.Top - top) > 0.5 || m.Bottom != 0) area.Margin({m.Left, top, m.Right, 0});
        if (content.MinHeight() != 0) content.MinHeight(0);
        if (auto card = st->card.get()) {
            double bottom = st->measured ? st->bottomPad : st->cardPadding.Bottom;
            if (auto pd = card.Padding(); std::abs(pd.Bottom - bottom) > 0.5)
                card.Padding({pd.Left, pd.Top, pd.Right, bottom});
        }
        auto rd = content.RowDefinitions().GetAt(st->row);
        if (rd.Height().Value != 0 || rd.Height().GridUnitType != mux::GridUnitType::Pixel)
            rd.Height(mux::GridLength{0, mux::GridUnitType::Pixel});
    }
    t_cleanBoxes.erase(std::remove_if(t_cleanBoxes.begin(), t_cleanBoxes.end(),
                                      [](const CleanBoxState& x) { return !x.area.get(); }),
                       t_cleanBoxes.end());
}

// Runs before the next frame, so a new New Tab page never shows the old two-row box.
static void ScheduleCleanSearchBox() {
    if (t_cleanPending || !Engine_TweakOn(L"cleanSearchBox")) return;
    t_cleanPending = true;
    t_cleanToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_cleanToken);
        t_cleanPending = false;
        try {
            UpdateCleanSearchBox();
        } catch (...) {
        }
    });
}

// ---------------------------------------------------------------- Arc URL bar
static double NowMs();
// Arc-style sidebar: Dia's own sidebar toggle, back/forward/reload buttons and its real address
// field (with its suggestions, bookmark and site-menu buttons) are moved out of the top toolbar into two
// rows under the sidebar header; the top toolbar is then hidden. Like Arc's single-toolbar mode, the
// real elements are moved (not copied), so everything keeps working. Turning the patch off puts each
// element back exactly where it was.

// A property of one of Dia's elements that we change, as Dia had it: its binding, its local value, or
// nothing (then a style or default gives the value). Put back as that: the value it happened to show would
// freeze it (after Centered -> Arc -> Toolbar (Dia) the bar stayed centered, ☆ / ⋯ stuck).
struct SavedProp {
    winrt::weak_ref<mux::FrameworkElement> el;
    mux::DependencyProperty dp{nullptr};
    mux::Data::BindingBase binding{nullptr};
    wf::IInspectable local{nullptr};
};

static SavedProp SaveProp(const mux::FrameworkElement& fe, const mux::DependencyProperty& dp) {
    SavedProp s{winrt::make_weak(fe), dp};
    if (auto be = fe.GetBindingExpression(dp)) s.binding = be.ParentBinding();
    else s.local = fe.ReadLocalValue(dp);
    return s;
}

static void PutBack(const SavedProp& s) {
    auto fe = s.el.get();
    if (!fe || !s.dp) return;
    try {
        if (s.binding) fe.SetBinding(s.dp, s.binding);
        else if (s.local && s.local != mux::DependencyProperty::UnsetValue()) fe.SetValue(s.dp, s.local);
        else fe.ClearValue(s.dp);
    } catch (...) {
        try {
            fe.ClearValue(s.dp);
        } catch (...) {
        }
    }
}

// Keep the text alive until its overrides have been restored. Dia can replace the address editor
// during navigation; a weak reference alone can expire before we remove its empty clip.
struct HiddenAddress {
    mux::FrameworkElement el{nullptr};
    SavedProp opacity, clip, hit, tab;
    int64_t opacityToken = 0, clipToken = 0;
    winrt::event_token textToken{};
    bool textWatched = false;
};

static void RestoreAddress(HiddenAddress& display) {
    auto el = display.el;
    if (!el) return;
    el.UnregisterPropertyChangedCallback(mux::UIElement::OpacityProperty(), display.opacityToken);
    el.UnregisterPropertyChangedCallback(mux::UIElement::ClipProperty(), display.clipToken);
    if (display.textWatched)
        if (auto box = el.try_as<muxc::RichEditBox>()) box.TextChanged(display.textToken);
    for (auto* p : {&display.opacity, &display.clip, &display.hit, &display.tab}) PutBack(*p);
    display = {};
}

static void HideAddress(HiddenAddress& display, const mux::FrameworkElement& el, bool displayOnly) {
    if (display.el == el) return;
    RestoreAddress(display);
    if (!el) return;
    display.el = el;
    display.opacity = SaveProp(el, mux::UIElement::OpacityProperty());
    display.clip = SaveProp(el, mux::UIElement::ClipProperty());
    muxm::RectangleGeometry none;
    none.Rect({0, 0, 0, 0});
    // Dia animates the text and may replace its clip on hover. Guard both properties before paint.
    display.opacityToken = el.RegisterPropertyChangedCallback(mux::UIElement::OpacityProperty(),
        [](mux::DependencyObject const& o, auto&&) {
            auto u = o.as<mux::UIElement>();
            if (u.Opacity() != 0) u.Opacity(0);
        });
    display.clipToken = el.RegisterPropertyChangedCallback(mux::UIElement::ClipProperty(),
        [none](mux::DependencyObject const& o, auto&&) {
            auto u = o.as<mux::UIElement>();
            if (u.Clip() != none) u.Clip(none);
        });
    el.Opacity(0);
    el.Clip(none);
    if (displayOnly) {
        display.hit = SaveProp(el, mux::UIElement::IsHitTestVisibleProperty());
        el.IsHitTestVisible(false);
        if (auto c = el.try_as<muxc::Control>()) {
            display.tab = SaveProp(el, mux::UIElement::IsTabStopProperty());
            c.IsTabStop(false);
        }
    }
}

// Takes el out of its panel. Once that panel has left the window (in a tab Dia dropped), VisualTreeHelper
// finds no parent, so the panel we put it in (`known`) is tried too.
static void Detach(const mux::UIElement& el, const muxc::Panel& known) {
    uint32_t i;
    for (auto p : {muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>(), known})
        if (p && p.Children().IndexOf(el, i)) {
            p.Children().RemoveAt(i);
            return;
        }
}

struct Moved {
    winrt::weak_ref<mux::UIElement> el;
    winrt::weak_ref<muxc::Panel> from;  // original parent
    winrt::weak_ref<muxc::Panel> into;  // ours it went into
    uint32_t index = 0;
    SavedProp margin, halign, context;
    // Kept visible while in the sidebar (Dia hides the sidebar button in every split pane but the
    // leftmost): Dia's own value to put back, and our watch on it.
    bool pinned = false;
    mux::Data::BindingBase visBinding{nullptr};
    winrt::Windows::Foundation::IInspectable visLocal{nullptr};
    int64_t visToken = 0;
    // Held, for an item that isn't the tab's own (the space name, from the sidebar header): Dia drops a tab's
    // toolbar when another tab shows, and with it whatever is in it, so the item would be gone for good. And
    // the panel it went into: once Dia drops that toolbar, the item reports no parent, yet XAML still counts
    // it as that panel's child and won't let it go anywhere else until it's taken out there.
    mux::UIElement keep{nullptr};
    muxc::Panel keepIn{nullptr};
};
// Dia owns the native address host's visibility. Each Arc mode supplies its own empty-tab pill.
struct ArcState {
    winrt::weak_ref<muxc::Grid> paging;     // Dia's SpacePagingRoot (sidebar grid)
    winrt::weak_ref<muxc::Grid> bar;        // our two rows
    winrt::weak_ref<muxc::Panel> left, right, url;
    winrt::weak_ref<muxc::Grid> header;     // Dia's WindowDragHeader (logo row); left/right live in it
    HiddenAddress display;  // the pill's address text (AddressRichEditBox)
    mux::FrameworkElement trailing{nullptr};
    SavedProp trailingHit, trailingOpacity;
    winrt::weak_ref<muxc::TextBlock> label;  // our domain-only text drawn over the pill
    bool swapped = false;                     // just took over a new tab's controls
    std::vector<std::pair<winrt::weak_ref<muxc::Control>, muxm::Brush>> tint;  // Dia's site-tinted icon colors
    // Icons inside the buttons that Dia colored directly: (icon, property, Dia's value)
    std::vector<std::tuple<winrt::weak_ref<mux::DependencyObject>, mux::DependencyProperty, wf::IInspectable>> iconTint;
    bool hover = false, trailingShown = true; // pointer over the pill; ☆ / ⋯ currently visible
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, int>> shifted;  // Dia rows we moved down
    std::vector<Moved> moved;               // the active tab's toolbar items, currently in our rows
    winrt::weak_ref<mux::FrameworkElement> source;  // the active tab's (now emptied) toolbar
    // Dia header values we changed to line the row up (logo icon, panel placement): put back on off.
    std::vector<std::tuple<winrt::weak_ref<mux::DependencyObject>, mux::DependencyProperty, wf::IInspectable>> headerStyle;
    winrt::weak_ref<mux::FrameworkElement> overflowWatched;
    // The space name up in the toolbar (the title bar that comes down with Hide toolbar): its sizes in the
    // sidebar header (Dia's), put back when it goes home; whether it's up there; given up if XAML refused.
    std::vector<SavedProp> spaceSaved;
    bool spaceUp = false, spaceFailed = false;
    // ☆ / ⋯ moved so ⋯ sits flush in the pill's corner: the stack, and Dia's own RenderTransform for it.
    winrt::weak_ref<mux::UIElement> flushed;
    muxm::Transform flushedTransform{nullptr};
    // Dia's address field stays in its toolbar: moving its ☆ / ⋯ buttons out of their tree leaves them
    // dead (Click still fires but no menu opens). Only the buttons are drawn over the pill (FlushArcTrailing).
    winrt::weak_ref<mux::FrameworkElement> address;
    muxm::Transform addressTransform{nullptr};  // Dia's own values, put back when it's returned
    double addressMaxWidth = 0;
    winrt::weak_ref<mux::UIElement> addressHit;  // Dia's text/title hit area, made click-through
    std::vector<winrt::hstring> addressKeys;      // sidebar brushes we added to the field's resources
    std::vector<winrt::weak_ref<mux::UIElement>> noFocusRing;  // ☆ / ⋯ without a focus ring in the pill
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> zSaved;  // paint order we changed (Dia's z)
};
static thread_local std::map<InstanceHandle, ArcState> t_arc;

static mux::FrameworkElement FindInRoot(const wchar_t* name, const mux::XamlRoot& root) {
    for (auto h : FindNodes(name))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && fe.XamlRoot() == root) return fe;
    return nullptr;
}

static mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name) {
    return FindVisual(under, [name](const mux::DependencyObject& d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        return fe && fe.Name() == name;
    }).try_as<mux::FrameworkElement>();
}

static bool MoveInto(ArcState& st, const mux::FrameworkElement& el, const muxc::Panel& to, mux::Thickness margin,
                     mux::HorizontalAlignment halign) {
    auto from = muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>();
    if (!from) return false;
    uint32_t idx;
    if (!from.Children().IndexOf(el, idx)) return false;
    Moved m;
    m.el = winrt::make_weak(el.as<mux::UIElement>());
    m.from = winrt::make_weak(from);
    m.into = winrt::make_weak(to);
    m.index = idx;
    m.margin = SaveProp(el, mux::FrameworkElement::MarginProperty());
    m.halign = SaveProp(el, mux::FrameworkElement::HorizontalAlignmentProperty());
    m.context = SaveProp(el, mux::FrameworkElement::DataContextProperty());
    auto context = el.DataContext();
    el.DataContext(context);  // command bindings must keep the tab's context while the control is borrowed
    from.Children().RemoveAt(idx);
    el.Margin(margin);
    el.HorizontalAlignment(halign);
    to.Children().Append(el);
    st.moved.push_back(m);
    return true;
}

// Put the items we borrowed back into their tab's toolbar, last moved first so indexes line up.
static void ReturnMoved(ArcState& st) {
    for (auto& [w, brush] : st.tint)
        if (auto c = w.get()) c.Foreground(brush);
    st.tint.clear();
    for (auto& [w, dp, v] : st.iconTint)
        if (auto o = w.get()) o.SetValue(dp, v);
    st.iconTint.clear();
    if (auto f = st.flushed.get()) f.RenderTransform(st.flushedTransform);
    st.flushed = nullptr;
    st.flushedTransform = nullptr;
    st.trailingShown = true;
    RestoreAddress(st.display);
    if (auto hit = st.addressHit.get()) hit.IsHitTestVisible(true);
    st.addressHit = nullptr;
    for (auto& w : st.noFocusRing)
        if (auto u = w.get()) u.ClearValue(mux::UIElement::UseSystemFocusVisualsProperty());
    st.noFocusRing.clear();
    if (auto address = st.address.get()) {
        for (auto& k : st.addressKeys)
            if (address.Resources().HasKey(winrt::box_value(k))) address.Resources().Remove(winrt::box_value(k));
        address.RenderTransform(st.addressTransform);
        address.MaxWidth(st.addressMaxWidth);
        address.ClearValue(mux::FrameworkElement::RequestedThemeProperty());
        if (auto tr = FindByName(address, L"UrlBarTrailingStack")) {  // undo the hover fade
            tr.IsHitTestVisible(true);
            try {
                auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(tr);
                v.StopAnimation(L"Opacity");
                v.Opacity(1.0f);
            } catch (...) {
            }
        }
    }
    st.address = nullptr;
    st.addressKeys.clear();
    for (auto& [w, z] : st.zSaved)
        if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
    st.zSaved.clear();
    for (auto it = st.moved.rbegin(); it != st.moved.rend(); ++it) {
        auto el = it->keep ? it->keep : it->el.get();
        auto from = it->from.get();
        if (!el) continue;
        Detach(el, it->keepIn ? it->keepIn : it->into.get());
        if (it->pinned) {
            el.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), it->visToken);
            if (it->visBinding) el.as<mux::FrameworkElement>().SetBinding(mux::UIElement::VisibilityProperty(), it->visBinding);
            else if (it->visLocal && it->visLocal != mux::DependencyProperty::UnsetValue())
                el.SetValue(mux::UIElement::VisibilityProperty(), it->visLocal);
            else el.ClearValue(mux::UIElement::VisibilityProperty());
        }
        if (auto fe = el.try_as<mux::FrameworkElement>()) {
            PutBack(it->margin);
            PutBack(it->halign);
            if (fe.Name() == L"AssistantBarHost") {
                if (auto tr = FindByName(fe, L"UrlBarTrailingStack")) {  // undo the hover fade
                    tr.IsHitTestVisible(true);
                    try {
                        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(tr);
                        v.StopAnimation(L"Opacity");
                        v.Opacity(1.0f);
                    } catch (...) {
                    }
                }
            }
        }
        if (from) try {
                from.Children().InsertAt((std::min)(it->index, from.Children().Size()), el);
                PutBack(it->context);
            } catch (winrt::hresult_error const& e) {
                auto fe = el.try_as<mux::FrameworkElement>();
                auto p = muxm::VisualTreeHelper::GetParent(el).try_as<mux::FrameworkElement>();
                Log("arc: couldn't put %s back (0x%08lx), parent now %s %s", fe ? N(std::wstring(fe.Name())).c_str() : "?",
                    (unsigned long)e.code(), p ? N(std::wstring(p.Name())).c_str() : "-",
                    p ? N(std::wstring(winrt::get_class_name(p))).c_str() : "");
            }
    }
    for (auto& s : st.spaceSaved) PutBack(s);
    PutBack(st.trailingHit);
    PutBack(st.trailingOpacity);
    st.trailing = nullptr;
    st.trailingHit = {}, st.trailingOpacity = {};
    st.spaceSaved.clear();
    st.spaceUp = false;
    st.moved.clear();
    st.source = nullptr;
}

static void ArcOff(ArcState& st) {
    ReturnMoved(st);
    for (auto it = st.headerStyle.rbegin(); it != st.headerStyle.rend(); ++it) {
        auto& [w, dp, v] = *it;
        if (auto o = w.get()) {
            if (v && v != mux::DependencyProperty::UnsetValue()) o.SetValue(dp, v);
            else o.ClearValue(dp);
        }
    }
    st.headerStyle.clear();
    if (auto header = st.header.get())
        for (auto w : {st.left.get(), st.right.get()}) {
            uint32_t i;
            if (w && header.Children().IndexOf(w, i)) header.Children().RemoveAt(i);
        }
    auto paging = st.paging.get();
    if (auto bar = st.bar.get(); bar && paging) {
        uint32_t i;
        if (paging.Children().IndexOf(bar, i)) paging.Children().RemoveAt(i);
    }
    for (auto& [w, row] : st.shifted)
        if (auto fe = w.get()) muxc::Grid::SetRow(fe, row);
    st.shifted.clear();
    if (paging && paging.RowDefinitions().Size() > 3) paging.RowDefinitions().RemoveAt(1);
}

// Keeps the pill's label in step with Dia's address text and clear of the ☆ / ⋯ buttons.
// Has the mouse pointer left this element's window for another app (or the desktop)? Inside Dia's own
// windows XAML's pointer events track hover exactly (see TrackArcPointer); this only catches a leave
// they missed. It never decides from screen coordinates: converting those to XAML's got it wrong while
// the pointer was on the pill, which hid the ☆ / ⋯ buttons (and cancelled a click mid-press).
static bool PointerLeftWindow(const mux::FrameworkElement& el) {
    POINT pt;
    if (!el || !el.XamlRoot() || !GetCursorPos(&pt)) return false;
    HWND under = WindowFromPoint(pt);
    HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
    DWORD pid = 0;
    if (root) GetWindowThreadProcessId(root, &pid);
    return pid != GetCurrentProcessId();  // our popups (menus, tooltips) count as still inside
}

// Pointer moves anywhere in the window (handled ones too): hover follows them, so a leave (or an
// enter) the pill's own events missed, e.g. while Dia moved its controls in, is caught on the next move.
static void TrackArcPointer(const mux::FrameworkElement& el);
static bool InBounds(const mux::FrameworkElement& el, mux::Input::PointerRoutedEventArgs const& e);

// Dia's address field for the pill: left in its toolbar in the sidebar (see ArcState::address).
static mux::FrameworkElement ArcHost(const ArcState& st) {
    if (auto address = st.address.get()) return address;
    auto url = st.url.get();
    return url ? FindByName(url, L"AssistantBarHost") : nullptr;
}

// ☆ / ⋯ fade in while the pointer is over the pill and out when it leaves (Arc's clean pill).
static void UpdateArcTrailing(ArcState& st, bool animate) {
    auto url = st.url.get();
    if (!url) return;
    auto host = ArcHost(st);
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack") : nullptr;
    if (!trailing) return;
    bool newTrailing = st.trailing != trailing;
    if (newTrailing) {
        PutBack(st.trailingHit);
        PutBack(st.trailingOpacity);
        st.trailing = trailing;
        st.trailingHit = SaveProp(trailing, mux::UIElement::IsHitTestVisibleProperty());
        st.trailingOpacity = SaveProp(trailing, mux::UIElement::OpacityProperty());
    }
    if (trailing.Opacity() != 1) trailing.Opacity(1);  // Dia's own hover binding; ours drives the fade
    bool show = st.hover;
    trailing.IsHitTestVisible(show);
    if (show == st.trailingShown && animate && !newTrailing) return;
    st.trailingShown = show;
    try {
        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(trailing);
        if (!animate || newTrailing) {
            v.StopAnimation(L"Opacity");
            v.Opacity(show ? 1.0f : 0.0f);
            return;
        }
        auto c = v.Compositor();
        auto fade = c.CreateScalarKeyFrameAnimation();
        fade.InsertKeyFrame(1.0f, show ? 1.0f : 0.0f);
        fade.Duration(std::chrono::milliseconds(show ? 120 : 180));
        v.StartAnimation(L"Opacity", fade);
    } catch (...) {
    }
}

// ☆ / ⋯ flush with the pill: Dia lays them out for its toolbar, which leaves ⋯ off-center in the pill
// (touching the bottom, a gap above and a wider one on the right). Move the pair so ⋯ keeps the same
// small inset from the top, bottom and right edges, with corners that follow the pill's.
static void FlushArcTrailing(ArcState& st) {
    auto url = st.url.get().try_as<mux::FrameworkElement>();
    auto host = url ? ArcHost(st) : nullptr;
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack").try_as<muxc::Panel>() : nullptr;
    if (!trailing || url.ActualHeight() <= 0) return;
    if (host == st.address.get()) {
        // Still in the toolbar's tree: take the sidebar's theme, not the page's, and draw the toolbar's
        // branch above the sidebar (at the panel they share) so the buttons show and take clicks there.
        if (host.RequestedTheme() != url.ActualTheme()) host.RequestedTheme(url.ActualTheme());
        // Drawn over the pill at the pill's size (the buttons can't be moved out of Dia's field alone: its
        // rounded border clips them). Dia's text area lets clicks through to the pill, which opens the
        // command bar itself (BuildArcRows); only the buttons take the pointer.
        if (std::abs(host.MaxWidth() - url.ActualWidth()) > 0.25) host.MaxWidth(url.ActualWidth());
        auto move = host.RenderTransform().try_as<muxm::TranslateTransform>();
        if (!move || move == st.addressTransform) move = muxm::TranslateTransform{}, host.RenderTransform(move);
        try {
            auto at = host.TransformToVisual(url).TransformPoint({0, 0});
            if (std::abs(at.X) > 0.25) move.X(move.X() - at.X);
            if (std::abs(at.Y) > 0.25) move.Y(move.Y() - at.Y);
        } catch (...) {
        }
        // A menu closed with Esc gives its button keyboard focus, whose ring would stay after the buttons fade.
        for (auto const& c : trailing.Children())
            if (auto u = c.try_as<mux::UIElement>(); u && u.UseSystemFocusVisuals()) {
                u.UseSystemFocusVisuals(false);
                st.noFocusRing.push_back(winrt::make_weak(u));
            }
        if (auto hit = FindByName(host, L"UrlBarHitTarget")) {
            if (st.addressHit.get() != hit) st.addressHit = winrt::make_weak(hit.as<mux::UIElement>());
            if (hit.IsHitTestVisible()) hit.IsHitTestVisible(false);
        }
        std::vector<mux::DependencyObject> chain;
        for (mux::DependencyObject d = url; d; d = muxm::VisualTreeHelper::GetParent(d)) chain.push_back(d);
        for (mux::DependencyObject d = host; d;) {
            auto parent = muxm::VisualTreeHelper::GetParent(d);
            if (!parent) {
                // No panel in common: the sidebar is floating, in a popup of its own. Dia 1.8 moves the
                // sidebar's branch there as it is, so the z -1 we gave it would draw it under the popup's
                // own background (an empty floating sidebar). Dia's z back until it's docked again.
                for (auto& [w, z] : st.zSaved)
                    if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
                st.zSaved.clear();
                break;
            }
            if (std::find(chain.begin(), chain.end(), parent) == chain.end()) {
                d = parent;
                continue;
            }
            auto layer = d.try_as<mux::UIElement>();
            auto panel = parent.try_as<muxc::Panel>();
            if (layer && panel) {
                // Paint order at that panel (all z 0, by index): page (with this toolbar), ..., sidebar, then
                // Dia's overlay layers (command bar, ...). Keep that order but put the page above the sidebar,
                // by sending the sidebar to the bottom (z -1) rather than raising the page: layers Dia adds
                // later (z 0, last) still paint on top, as Dia means them to. Its fullscreen layer (#77) is one:
                // under a raised page it was hidden behind it, showing only through the sidebar.
                for (auto const& c : panel.Children()) {
                    if (c == layer || std::find(chain.begin(), chain.end(), c) == chain.end()) continue;
                    bool known = false;
                    for (auto& [w, orig] : st.zSaved) known |= w.get() == c;
                    if (!known) st.zSaved.push_back({winrt::make_weak(c), muxc::Canvas::GetZIndex(c)});
                    if (muxc::Canvas::GetZIndex(c) > -1) muxc::Canvas::SetZIndex(c, -1);
                    break;
                }
            }
            break;
        }
    }
    muxc::Button last{nullptr};
    std::vector<muxc::Button> buttons;
    for (auto const& c : trailing.Children())
        if (auto b = c.try_as<muxc::Button>(); b && b.Visibility() == mux::Visibility::Visible && b.ActualWidth() > 0)
            buttons.push_back(b), last = b;
    if (!last) return;
    if (st.flushed.get() != trailing) {
        if (auto old = st.flushed.get()) old.RenderTransform(st.flushedTransform);
        st.flushed = winrt::make_weak(trailing.as<mux::UIElement>());
        st.flushedTransform = trailing.RenderTransform();
    }
    auto shift = trailing.RenderTransform().try_as<muxm::TranslateTransform>();
    if (!shift || shift == st.flushedTransform) shift = muxm::TranslateTransform{}, trailing.RenderTransform(shift);
    try {
        auto bg = FindByName(last, L"BackgroundBorder");
        mux::FrameworkElement box = bg && bg.ActualHeight() > 0 ? bg : last.as<mux::FrameworkElement>();
        auto r = box.TransformToVisual(url).TransformBounds({0, 0, (float)box.ActualWidth(), (float)box.ActualHeight()});
        double inset = (std::max)(0.0, (url.ActualHeight() - r.Height) / 2);
        double dx = (url.ActualWidth() - inset) - (r.X + r.Width), dy = inset - r.Y;
        if (std::abs(dx) > 0.25) shift.X(shift.X() + dx);
        if (std::abs(dy) > 0.25) shift.Y(shift.Y() + dy);
        // Concentric corners: the pill's radius less the gap.
        double radius = (std::max)(4.0, url.as<muxc::Grid>().CornerRadius().TopRight - inset);
        for (auto& b : buttons)
            if (std::abs(b.CornerRadius().TopRight - radius) > 0.1) {
                bool known = false;
                for (auto& [w, dp, v] : st.iconTint)
                    if (dp == muxc::Control::CornerRadiusProperty() && w.get() == b) known = true;
                if (!known) st.iconTint.push_back({winrt::make_weak(b.as<mux::DependencyObject>()), muxc::Control::CornerRadiusProperty(),
                                                   b.ReadLocalValue(muxc::Control::CornerRadiusProperty())});
                b.CornerRadius({radius, radius, radius, radius});
            }
    } catch (...) {
    }
}

static void AttachDisplay(ArcState& st, const mux::FrameworkElement& address);
static void UpdateArcLabel(ArcState& st) {
    auto label = st.label.get();
    // The weak reference can stop resolving while the label is still in the pill; find it again, or the
    // pill would keep showing whatever site it showed last.
    if (!label)
        if (auto bar = st.bar.get())
            if ((label = FindByName(bar, L"diatweaksArcLabel").try_as<muxc::TextBlock>())) {
                st.label = winrt::make_weak(label);
                if (!st.url.get())
                    if (auto pill = muxm::VisualTreeHelper::GetParent(label).try_as<muxc::Panel>()) st.url = winrt::make_weak(pill);
            }
    if (!label) return;
    auto host = st.url.get() ? ArcHost(st) : nullptr;
    AttachDisplay(st, host);
    auto reb = st.display.el.try_as<muxc::RichEditBox>();
    if (!reb || !host || host.Visibility() != mux::Visibility::Visible) {
        label.Text(L"Search or Enter URL…");
        label.Margin({12, 0, 12, 0});
        if (auto header = st.header.get())
            if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
                label.Foreground(ref.Foreground());
        return;
    }
    winrt::hstring raw;
    reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    std::wstring t = SiteOf(std::wstring(raw));
    if (label.Text() != t) label.Text(t);
    if (reb.Opacity() != 0) reb.Opacity(0);
    if (auto header = st.header.get())
        if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
            for (auto& [w, brush] : st.tint)
                if (auto c = w.get(); c && c.Foreground() != ref.Foreground()) c.Foreground(ref.Foreground());
    // Same left edge and color as Dia's text; stop before the trailing buttons.
    auto url = muxm::VisualTreeHelper::GetParent(label).try_as<mux::UIElement>();
    if (!url) return;
    url.UpdateLayout();  // after a tab switch the new tab's chip/buttons must be measured before we place the label
    double left = 12, right = 12;
    try {
        // Never closer to the pill's edge than on the right. (Dia's text is in the pill only outside the
        // sidebar; there it stays in the toolbar.)
        if (!st.address.get())
            left = (std::max)(12.0, reb.TransformToVisual(url).TransformPoint({0, 0}).X + reb.Padding().Left + 1);
        auto host = ArcHost(st);
        auto trailing = host ? FindByName(host, L"UrlBarTrailingStack") : nullptr;
        if (!st.hover)
            right = 12;  // buttons hidden: the site can use the whole pill
        else if (trailing && trailing.ActualWidth() > 0)
            right = url.as<mux::FrameworkElement>().ActualWidth() - trailing.TransformToVisual(url).TransformPoint({0, 0}).X + 4;
        else
            right = label.Margin().Right > 0 ? label.Margin().Right : right;  // not measured yet: keep it put
    } catch (...) {
    }
    mux::Thickness m{left, 0, right, 0};
    auto cur = label.Margin();
    if (std::abs(cur.Left - m.Left) > 0.5 || std::abs(cur.Right - m.Right) > 0.5) label.Margin(m);
    auto color = reb.Foreground();
    if (st.address.get())
        if (auto header = st.header.get())
            if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>()) color = ref.Foreground();
    if (label.Foreground() != color) label.Foreground(color);
    if (label.FontFamily() != reb.FontFamily()) label.FontFamily(reb.FontFamily());
}

// Opens Dia's command bar exactly like its own Ctrl+L shortcut does.
static void OpenCommandBar() {
    INPUT in[4] = {};
    for (auto& i : in) i.type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_CONTROL;
    in[1].ki.wVk = 'L';
    in[2].ki.wVk = 'L';
    in[2].ki.dwFlags = KEYEVENTF_KEYUP;
    in[3].ki.wVk = VK_CONTROL;
    in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, in, sizeof(INPUT));
}

// Set a Dia property for the Arc header, remembering Dia's own value the first time.
static void HeaderSet(ArcState& st, const mux::DependencyObject& o, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
    bool known = false;
    for (auto& [w, p, old] : st.headerStyle)
        if (p == dp && w.get() == o) known = true;
    if (!known) st.headerStyle.push_back({winrt::make_weak(o), dp, o.ReadLocalValue(dp)});
    o.SetValue(dp, v);
}

// Arc's header row: every icon the same size, color and height, in one tight row. The logo, then the
// sidebar button right next to it; back / forward / reload at the right end, against Dia's ⌄ button
// (or against the edge, at the logo's distance, when that button is hidden).
static void ArcStyleHeader(ArcState& st) {
    auto header = st.header.get();
    auto left = st.left.get().try_as<mux::FrameworkElement>(), right = st.right.get().try_as<mux::FrameworkElement>();
    if (!header || !left || !right) return;
    auto logo = FindByName(header, L"AppMenuButton");
    auto overflow = FindByName(header, L"OverflowButton");
    if (!logo || logo.ActualWidth() <= 0 || header.ActualWidth() <= 0) return;
    if (overflow && st.overflowWatched.get() != overflow) {
        st.overflowWatched = winrt::make_weak(overflow);
        overflow.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const&, auto&&) {
            for (auto& [h, s] : t_arc) ArcStyleHeader(s);
        });
    }
    double logoX = 0, top = 8;
    try {
        logoX = logo.TransformToVisual(header).TransformPoint({0, 0}).X;
        if (auto bg = FindByName(logo, L"BackgroundBorder"))  // Dia's buttons draw a 32 px square inside a 44 px row
            top = bg.TransformToVisual(header).TransformPoint({0, 0}).Y;
    } catch (...) {
        return;
    }
    double edge = logoX;  // same margin at both ends
    if (overflow && overflow.Visibility() == mux::Visibility::Visible && overflow.ActualWidth() > 0)
        try {
            edge = header.ActualWidth() - overflow.TransformToVisual(header).TransformPoint({0, 0}).X;
        } catch (...) {
        }
    int cols = (int)header.ColumnDefinitions().Size();
    for (auto [el, m, ha] : {std::tuple{left, mux::Thickness{logoX + logo.ActualWidth(), top, 0, 0}, mux::HorizontalAlignment::Left},
                             std::tuple{right, mux::Thickness{0, top, edge, 0}, mux::HorizontalAlignment::Right}}) {
        if (muxc::Grid::GetColumn(el) != 0) muxc::Grid::SetColumn(el, 0);
        if (cols > 1 && muxc::Grid::GetColumnSpan(el) != cols) muxc::Grid::SetColumnSpan(el, cols);
        if (el.HorizontalAlignment() != ha) el.HorizontalAlignment(ha);
        if (el.VerticalAlignment() != mux::VerticalAlignment::Top) el.VerticalAlignment(mux::VerticalAlignment::Top);
        auto c = el.Margin();
        if (std::abs(c.Left - m.Left) > 0.1 || std::abs(c.Top - m.Top) > 0.1 || std::abs(c.Right - m.Right) > 0.1) el.Margin(m);
    }
    double leftEnd = logoX + logo.ActualWidth() + (left.Visibility() == mux::Visibility::Visible ? left.ActualWidth() : 0);
    double contentStart = leftEnd;  // where Dia's profile / space name may begin
    // Profile emoji patch: right after the sidebar button, on the same line (it would sit under it).
    for (auto const& c : header.Children())
        if (auto em = c.try_as<muxc::TextBlock>(); em && em.Name() == L"diatweaksProfileEmoji") {
            double x = leftEnd + 6;
            if (em.Visibility() == mux::Visibility::Visible) contentStart = x + em.ActualWidth() + 2;
            // Same visual size as the icons; color emoji glyphs sit low in their line box, so lift it.
            if (em.FontSize() != 14) HeaderSet(st, em, muxc::TextBlock::FontSizeProperty(), winrt::box_value(14.0));
            double y = top + (std::max)(0.0, (32 - em.ActualHeight()) / 2) - 1.5;
            if (muxc::Grid::GetColumn(em) != 0) HeaderSet(st, em, muxc::Grid::ColumnProperty(), winrt::box_value(0));
            if (cols > 1 && muxc::Grid::GetColumnSpan(em) != cols) HeaderSet(st, em, muxc::Grid::ColumnSpanProperty(), winrt::box_value(cols));
            if (em.VerticalAlignment() != mux::VerticalAlignment::Top)
                HeaderSet(st, em, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Top));
            auto m = em.Margin();
            if (std::abs(m.Left - x) > 0.1 || std::abs(m.Top - y) > 0.1)
                HeaderSet(st, em, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{x, y, 0, 0}));
        }
    // With more than one profile Dia shows its name (the space switcher) in the middle column, which
    // starts where the sidebar button now sits: move it past that button, and keep it off ← → ↻.
    if (auto host = FindByName(header, L"HeaderContentHost"); host && cols >= 3) {
        auto defs = header.ColumnDefinitions();
        double colStart = defs.GetAt(0).ActualWidth();
        double colEnd = header.ActualWidth() - defs.GetAt(cols - 1).ActualWidth();
        double rightStart = right.Visibility() == mux::Visibility::Visible ? header.ActualWidth() - edge - right.ActualWidth() : colEnd;
        // Dia centers the name a little above the icons' line: shift it (top and bottom alike, so its
        // height stays the same) until its middle meets the icons' middle.
        auto c = host.Margin();
        double dy = c.Top;
        if (auto title = FindByName(host, L"TitleTextPresenter"); title && title.ActualHeight() > 0)
            try {
                double y = title.TransformToVisual(header).TransformPoint({0, 0}).Y - c.Top;
                dy = top + 16 - (y + title.ActualHeight() / 2) - 0.6;  // capitals sit a bit below their line's middle
            } catch (...) {
            }
        // The name's position is measured after layout rounding (whole pixels), so the result moves by up
        // to a pixel with the shift we gave it last time: keep that shift unless it's a pixel or more off,
        // or the name hops up and down a pixel on every pass.
        if (std::abs(dy - c.Top) < 1.0) dy = c.Top;
        mux::Thickness m{(std::max)(0.0, contentStart - colStart), dy, (std::max)(0.0, colEnd - rightStart + 4), -dy};
        if (std::abs(c.Left - m.Left) > 0.1 || std::abs(c.Right - m.Right) > 0.1 || std::abs(c.Top - m.Top) > 0.1)
            HeaderSet(st, host, mux::FrameworkElement::MarginProperty(), winrt::box_value(m));
    }
    // (The Dia logo keeps Dia's own look: repainted in the icons' color it was a solid white blob.)
}

// Two rows under the sidebar header: [toggle .... back forward reload] and the address pill.
static void BuildArcRows(ArcState& st, const muxc::Grid& paging) {
    muxc::RowDefinition row;
    row.Height(mux::GridLengthHelper::Auto());
    paging.RowDefinitions().InsertAt(1, row);
    for (auto const& c : paging.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        int r = muxc::Grid::GetRow(fe);
        if (r >= 1) st.shifted.push_back({winrt::make_weak(fe), r}), muxc::Grid::SetRow(fe, r + 1);
    }
    muxc::Grid bar;
    bar.Name(L"diatweaksArcBar");
    bar.Padding({4, 0, 4, 8});
    muxc::Grid::SetRow(bar, 1);
    // Header row (Dia's own, with the Dia logo on the left): sidebar toggle right after the logo,
    // back / forward / reload on the right.
    muxc::StackPanel left, right;
    left.Orientation(muxc::Orientation::Horizontal);
    left.HorizontalAlignment(mux::HorizontalAlignment::Left);
    left.VerticalAlignment(mux::VerticalAlignment::Center);
    right.Orientation(muxc::Orientation::Horizontal);
    right.HorizontalAlignment(mux::HorizontalAlignment::Right);
    right.VerticalAlignment(mux::VerticalAlignment::Center);
    right.Spacing(0);
    left.Name(L"diatweaksArcLeft");
    right.Name(L"diatweaksArcRight");
    muxc::Grid::SetColumn(left, 1);
    muxc::Grid::SetColumn(right, 1);
    auto header = FindByName(paging, L"WindowDragHeader").try_as<muxc::Grid>();
    if (header) {
        header.Children().Append(left);
        header.Children().Append(right);
        st.header = winrt::make_weak(header);
    }
    // Row under the header: the address field, as a full-width pill. Clicking it opens Dia's command
    // bar (what Ctrl+L does), which Arc mode anchors over the pill; the ☆ and ⋯ buttons work as usual.
    muxc::Grid url;
    url.Margin({4, 0, 4, 0});
    url.MinHeight(32);
    url.CornerRadius({8, 8, 8, 8});
    bar.Children().Append(url);
    // Arc shows just the site in the pill: Dia's own text ("site / page title") stays in place but
    // invisible, and this label shows the site, trimmed with … before the ☆ / ⋯ buttons.
    muxc::TextBlock label;
    label.Name(L"diatweaksArcLabel");
    label.IsHitTestVisible(false);
    label.VerticalAlignment(mux::VerticalAlignment::Center);
    label.TextTrimming(mux::TextTrimming::CharacterEllipsis);
    label.TextWrapping(mux::TextWrapping::NoWrap);
    label.FontSize(14);
    url.Children().Append(label);
    st.label = winrt::make_weak(label);
    url.PointerEntered([](wf::IInspectable const& sender, auto&&) {
        for (auto& [h, st] : t_arc)
            if (st.url.get() == sender.try_as<muxc::Panel>()) st.hover = true, UpdateArcTrailing(st, true), UpdateArcLabel(st);
    });
    url.PointerExited([](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e) {
        // The ☆ / ⋯ buttons drawn over the pill aren't in its tree, and opening their menu takes the
        // pointer too: only a pointer actually outside the pill hides them.
        if (InBounds(sender.try_as<mux::FrameworkElement>(), e)) return;
        for (auto& [h, st] : t_arc)
            if (st.url.get() == sender.try_as<muxc::Panel>()) st.hover = false, UpdateArcTrailing(st, true), UpdateArcLabel(st);
    });
    url.Background(BrushRes(L"ControlFillColorDefaultBrush", Rgba(0xff, 0xff, 0xff, 0x0f)));  // the pill itself
    url.AddHandler(mux::UIElement::TappedEvent(),
                   winrt::box_value(mux::Input::TappedEventHandler([](wf::IInspectable const&,
                                                                        mux::Input::TappedRoutedEventArgs const& e) {
                       for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                            d = muxm::VisualTreeHelper::GetParent(d)) {
                           if (d.try_as<muxc::Primitives::ButtonBase>()) return;  // ☆ / ⋯ / site buttons
                           if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksArcBar") break;
                       }
                       OpenCommandBar();
                   })),
                   true);
    paging.Children().Append(bar);
    st.paging = winrt::make_weak(paging);
    st.bar = winrt::make_weak(bar);
    st.left = winrt::make_weak(left.as<muxc::Panel>());
    st.right = winrt::make_weak(right.as<muxc::Panel>());
    st.url = winrt::make_weak(url.as<muxc::Panel>());
    Log("Arc URL bar: on");
}

// The pill's text is only a display. In the toolbar Dia turns a click on it into its command bar;
// here we do that ourselves (see BuildArcRows), so the text itself must not take clicks or focus, and
// our domain-only label is shown instead. Dia may build the field's insides a moment after the tab
// appears, so this runs on every pass until it finds the field.
static void AttachDisplay(ArcState& st, const mux::FrameworkElement& address) {
    if (!address) return;
    HideAddress(st.display, FindByName(address, L"AddressRichEditBox"), true);
}

// Dia keeps a separate toolbar for every tab. Find the one belonging to the tab on screen; if its
// items are still in it (you just switched tabs), give the previous tab its items back and borrow these.
static bool ToolbarReadyForMove(const mux::FrameworkElement& bar) {
    struct Pending { winrt::weak_ref<mux::FrameworkElement> bar; double since = 0; };
    static thread_local std::vector<Pending> pending;
    std::erase_if(pending, [](auto& p) { return !p.bar.get(); });
    if (!bar || !bar.IsLoaded()) return false;
    auto address = FindByName(bar, L"AssistantBarHost");
    // New chat has a collapsed address host and no bookmark/site-menu controls to wait for. Its
    // command bar is already on the page, so move the toolbar without the two-second fallback delay.
    if (address && address.IsLoaded() && address.Visibility() == mux::Visibility::Collapsed) {
        auto command = FindInRoot(L"CommandBarContainerRoot", bar.XamlRoot());
        if (command && ShownOnScreen(command)) {
            std::erase_if(pending, [&](auto& p) { return p.bar.get() == bar; });
            return true;
        }
    }
    auto menu = address ? FindByName(address, L"SiteMenuButton") : nullptr;
    auto bookmark = address ? FindByName(address, L"BookmarkButton") : nullptr;
    if (address && address.IsLoaded() && menu && menu.IsLoaded() && bookmark && bookmark.IsLoaded()) {
        std::erase_if(pending, [&](auto& p) { return p.bar.get() == bar; });
        return true;
    }
    auto it = std::find_if(pending.begin(), pending.end(), [&](auto& p) { return p.bar.get() == bar; });
    if (it == pending.end()) {
        pending.push_back({winrt::make_weak(bar), NowMs()});
        return false;
    }
    // Some pages have no address controls; don't hold the toolbar back indefinitely.
    return NowMs() - it->since >= 2000;
}

// Keep the borrowed SidebarToggleButton pinned Visible in split view, unless Hide sidebar button is on.
// Re-synced every pass so toggling Hide sidebar button on or off takes effect without switching tabs.
static void SyncMovedToggle(ArcState& st) {
    bool hide = Engine_TweakOn(L"hideSidebarButton");
    for (auto& m : st.moved) {
        auto el = m.keep ? m.keep : m.el.get();
        auto toggle = el ? el.try_as<mux::FrameworkElement>() : nullptr;
        if (!toggle || toggle.Name() != L"SidebarToggleButton") continue;
        if (hide) {
            if (m.pinned) {
                toggle.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), m.visToken);
                if (m.visBinding) toggle.SetBinding(mux::UIElement::VisibilityProperty(), m.visBinding);
                else if (m.visLocal && m.visLocal != mux::DependencyProperty::UnsetValue())
                    toggle.SetValue(mux::UIElement::VisibilityProperty(), m.visLocal);
                else toggle.ClearValue(mux::UIElement::VisibilityProperty());
                m.pinned = false;
                m.visToken = 0;
                m.visBinding = nullptr;
                m.visLocal = nullptr;
            }
            if (toggle.Visibility() != mux::Visibility::Collapsed) toggle.Visibility(mux::Visibility::Collapsed);
        } else if (!m.pinned) {
            m.pinned = true;
            if (auto be = toggle.GetBindingExpression(mux::UIElement::VisibilityProperty())) m.visBinding = be.ParentBinding();
            m.visLocal = toggle.ReadLocalValue(mux::UIElement::VisibilityProperty());
            toggle.Visibility(mux::Visibility::Visible);
            m.visToken = toggle.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const& o, auto&&) {
                if (Engine_TweakOn(L"hideSidebarButton")) return;
                if (auto u = o.try_as<mux::UIElement>(); u && u.Visibility() != mux::Visibility::Visible) u.Visibility(mux::Visibility::Visible);
            });
        }
    }
}

static void AdoptActiveTab(ArcState& st, bool sidebar = true) {
    auto paging = st.paging.get();
    auto left = st.left.get(), right = st.right.get(), url = st.url.get();
    if (!paging || !left || !right || !url) return;
    auto root = paging.XamlRoot();
    // Every toolbar on screen: one per tab normally, one per pane in split view.
    std::vector<mux::FrameworkElement> bars;
    for (auto h : FindNodes(L"NavigationBarContent")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.IsLoaded() && fe.XamlRoot() == root && ShownOnScreen(fe)) bars.push_back(fe);
    }
    mux::FrameworkElement active{nullptr};
    if (bars.size() == 1) {
        active = bars[0];
    } else if (bars.size() > 1) {
        // Split view: the selected pane is the one holding keyboard focus (clicking a pane focuses its
        // page). Pick the toolbar sitting closest to the focused element. If focus is elsewhere (sidebar,
        // command bar), keep the pane we have, so Ctrl+L / the pill keep editing the selected pane.
        std::vector<mux::DependencyObject> focusChain;
        try {
            for (auto f = mux::Input::FocusManager::GetFocusedElement(root).try_as<mux::DependencyObject>(); f;
                 f = muxm::VisualTreeHelper::GetParent(f))
                focusChain.push_back(f);
        } catch (...) {
        }
        // For each toolbar, the first of its ancestors that also contains the focus. If that meeting
        // point contains no other toolbar, the focus is inside this toolbar's pane: that's the selected one.
        for (auto& b : bars) {
            mux::DependencyObject meet{nullptr};
            for (mux::DependencyObject d = b; d; d = muxm::VisualTreeHelper::GetParent(d))
                if (std::find(focusChain.begin(), focusChain.end(), d) != focusChain.end()) {
                    meet = d;
                    break;
                }
            if (!meet) continue;
            bool own = true;
            for (auto& other : bars) {
                if (other == b) continue;
                for (mux::DependencyObject d = other; d; d = muxm::VisualTreeHelper::GetParent(d))
                    if (d == meet) {
                        own = false;
                        break;
                    }
                if (!own) break;
            }
            if (own) {
                active = b;
                break;
            }
        }
    }
    // The space name goes up into the toolbar while that comes down as a title bar (Hide toolbar; without
    // it the Arc URL bar keeps the toolbar hidden for good, so the name stays in the sidebar).
    bool spaceWanted = sidebar && Engine_TweakOn(L"hideToolbar") && !Ui_State(L"split");
    bool spaceSettled = st.spaceUp == spaceWanted || (spaceWanted && st.spaceFailed);
    if (active && active == st.source.get() && spaceSettled) return;  // already showing this pane's controls
    if (active && active == st.source.get()) {
        ReturnMoved(st);  // Hide toolbar switched: take everything back and lay it out again below
        if (!FindByName(active, L"BackButton")) return;
    }
    if (active && !FindByName(active, L"BackButton")) active = nullptr;  // its controls are elsewhere
    // Switching from Centered: its strip, which lives in the toolbar, still holds them. Taken from there,
    // they'd be "put back" into the strip once it's gone, so they wait until Centered has given them back.
    if (active && sidebar)
        for (mux::DependencyObject d = FindByName(active, L"BackButton"); d && d != active; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksArcWinStrip") {
                active = nullptr;
                break;
            }
    if (!active) return;
    auto toggle = FindByName(active, L"SidebarToggleButton");
    auto back = FindByName(active, L"BackButton");
    auto fwd = FindByName(active, L"ForwardButton");
    auto reload = FindByName(active, L"ReloadButton");
    auto address = FindByName(active, L"AssistantBarHost");
    if (!back || !fwd || !reload || !address) return;
    if (!ToolbarReadyForMove(active)) return;
    Log("arc: swap to new tab controls (%.0f)", NowMs());
    ReturnMoved(st);
    auto navStack = muxm::VisualTreeHelper::GetParent(back).try_as<muxc::Panel>();  // the toolbar's left part
    mux::Thickness none{0, 0, 0, 0};
    bool moveToggle = toggle && MoveInto(st, toggle, left, none, mux::HorizontalAlignment::Left);
    if (moveToggle) SyncMovedToggle(st);
    MoveInto(st, back, right, none, mux::HorizontalAlignment::Left);
    MoveInto(st, fwd, right, none, mux::HorizontalAlignment::Left);
    MoveInto(st, reload, right, none, mux::HorizontalAlignment::Left);
    // Dia's address field stays in its native tree in both modes: moved out, its ☆ / ⋯ (and their
    // embedded menus) stop working even though hit tests and DataContext look right. In the sidebar it's
    // drawn over the pill instead (FlushArcTrailing); Centered lays its strip over the toolbar.
    if (sidebar) {
        st.address = winrt::make_weak(address);
        st.addressTransform = address.RenderTransform();
        st.addressMaxWidth = address.MaxWidth();
        // Dia keeps the site's palette (hover and pressed fills, ...) in the toolbar's resources, which the
        // field still inherits there: give it the app's own brushes for those keys, as the sidebar has.
        for (mux::DependencyObject d = muxm::VisualTreeHelper::GetParent(address); d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            for (auto const& kv : fe.Resources()) {
                auto key = kv.Key().try_as<wf::IReference<winrt::hstring>>();
                if (!key || !kv.Value().try_as<muxm::SolidColorBrush>() || key.Value() == L"NavigationBarBackgroundBrush") continue;
                auto app = Resource(key.Value().c_str()).try_as<muxm::SolidColorBrush>();
                if (!app || address.Resources().HasKey(kv.Key())) continue;
                address.Resources().Insert(kv.Key(), app);
                st.addressKeys.push_back(key.Value());
            }
            if (fe.Name() == L"NavigationBarHost") break;
        }
        // Theme resources only re-resolve on a theme change: flip it once so the brushes take.
        address.RequestedTheme(mux::ElementTheme::Light);
        address.RequestedTheme(mux::ElementTheme::Dark);
        // Drawn over the pill, Dia's field takes the pill's clicks: open the command bar from it the same
        // way (its ☆ / ⋯ buttons keep their own clicks). Only while it's the pill's field.
        static thread_local std::set<void*> tapHooked;
        if (tapHooked.insert(winrt::get_abi(address)).second)
            address.AddHandler(mux::UIElement::TappedEvent(),
                               winrt::box_value(mux::Input::TappedEventHandler([](wf::IInspectable const& sender,
                                                                                    mux::Input::TappedRoutedEventArgs const& e) {
                                   bool pill = false;
                                   for (auto& [h, st] : t_arc)
                                       if (st.address.get() == sender.try_as<mux::FrameworkElement>()) pill = true;
                                   if (!pill || !ArcSidebarOn()) return;
                                   for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                                        d = muxm::VisualTreeHelper::GetParent(d)) {
                                       if (d.try_as<muxc::Primitives::ButtonBase>()) return;  // ☆ / ⋯
                                       if (d == sender) break;
                                   }
                                   OpenCommandBar();
                               })),
                               true);
    }
    // The space name (Dia's space switcher) goes up into the toolbar, which comes down as a title bar with
    // the pointer at the top edge. Given up for this window if XAML won't let it go: it stays in the header.
    if (auto header = st.header.get(); spaceWanted && header && navStack && !st.spaceFailed)
        if (auto space = FindByName(header, L"HeaderContentHost")) {
            if (!MoveInto(st, space, navStack, {8, 0, 0, 0}, mux::HorizontalAlignment::Left)) {
                st.spaceFailed = true;
                Log("arc: space name stays in the sidebar");
            } else {
                st.moved.back().keep = space;
                st.moved.back().keepIn = navStack;
                st.spaceUp = true;
                // Dia sizes it for the header (44 high), which would make the toolbar taller.
                st.spaceSaved.push_back(SaveProp(space, mux::FrameworkElement::HeightProperty()));
                st.spaceSaved.push_back(SaveProp(space, mux::FrameworkElement::VerticalAlignmentProperty()));
                space.Height(32);
                space.VerticalAlignment(mux::VerticalAlignment::Center);
                // Its hover box like the toolbar buttons': the full 32 high (Dia pads it for the header).
                if (auto btn = FindByName(space, L"SpaceSwitcherButton").try_as<muxc::Button>()) {
                    for (auto dp : {mux::FrameworkElement::MinHeightProperty(), mux::FrameworkElement::HeightProperty(),
                                    mux::FrameworkElement::MaxHeightProperty(), muxc::Control::PaddingProperty()})
                        st.spaceSaved.push_back(SaveProp(btn, dp));
                    btn.MinHeight(0);
                    btn.Height(32);
                    btn.MaxHeight(32);
                    auto p = btn.Padding();
                    btn.Padding({p.Left, 0, p.Right, 0});
                }
            }
        }
    st.source = winrt::make_weak(active);
    st.swapped = true;
    // Dia tints toolbar icons with the site's color; in the sidebar they use the sidebar's own color
    // (taken from Dia's ⌄ button in the same header).
    if (auto header = sidebar ? st.header.get() : nullptr)
        if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
            for (auto el : {toggle, back, fwd, reload})
                if (auto c = el.try_as<muxc::Control>()) {
                    st.tint.push_back({winrt::make_weak(c), c.Foreground()});
                    c.Foreground(ref.Foreground());
                    // Icons with their own color: let them take the button's (sidebar) color.
                    std::function<void(mux::DependencyObject, int)> walk = [&](mux::DependencyObject d, int depth) {
                        if (!d || depth > 6) return;
                        mux::DependencyProperty dp{nullptr};
                        if (d.try_as<muxc::IconElement>()) dp = muxc::IconElement::ForegroundProperty();
                        else if (d.try_as<muxc::TextBlock>()) dp = muxc::TextBlock::ForegroundProperty();
                        else if (d.try_as<muxc::ContentPresenter>()) dp = muxc::ContentPresenter::ForegroundProperty();
                        if (dp) {
                            auto local = d.ReadLocalValue(dp);
                            if (local && local != mux::DependencyProperty::UnsetValue()) {
                                st.iconTint.push_back({winrt::make_weak(d), dp, local});
                                d.ClearValue(dp);
                            }
                        }
                        int n = muxm::VisualTreeHelper::GetChildrenCount(d);
                        for (int i = 0; i < n; i++) walk(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
                    };
                    walk(c, 0);
                }
    if (sidebar) AttachDisplay(st, address);
}

// The address editor opens in one of Dia's popovers (PopoverLayoutRoot on a placement canvas), which
// Dia stretches across the page under the old toolbar spot. In Arc mode it becomes Arc's command bar:
// anchored over the sidebar pill and capped in width. Re-applied the moment Dia positions it.
static const double kCommandBarWidth = 600;
static thread_local std::set<InstanceHandle> t_popoverHooked;

static mux::FrameworkElement ArcPill(const mux::XamlRoot& root) {
    for (auto& [h, st] : t_arc) {
        if (auto url = st.url.get().try_as<mux::FrameworkElement>(); url && st.address.get() && url.XamlRoot() == root)
            return url;
        for (auto& m : st.moved)
            if (auto el = m.el.get().try_as<mux::FrameworkElement>(); el && el.Name() == L"AssistantBarHost" && el.XamlRoot() == root)
                return el;
    }
    return nullptr;
}

// Dia's popovers live in a layer that the floating sidebar (sidebar closed, shown by hovering the left
// edge) is drawn above, so the command bar would open underneath it. Lift that layer above its siblings.
static thread_local std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> t_raised;

static void RaisePopoverLayer(const mux::FrameworkElement& layout) {
    mux::DependencyObject d = layout;
    while (d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        if (fe && fe.Name() == L"DynamicPopoverRoot") break;
        d = muxm::VisualTreeHelper::GetParent(d);
    }
    if (!d) return;
    auto layer = muxm::VisualTreeHelper::GetParent(d).try_as<mux::UIElement>();
    auto panel = layer ? muxm::VisualTreeHelper::GetParent(layer).try_as<muxc::Panel>() : nullptr;
    if (!panel) return;
    int top = 0;
    for (auto const& c : panel.Children())
        if (c != layer) top = (std::max)(top, muxc::Canvas::GetZIndex(c));
    int z = muxc::Canvas::GetZIndex(layer);
    if (z > top) return;
    bool known = false;
    for (auto& [w, orig] : t_raised)
        if (w.get() == layer) known = true;
    if (!known) t_raised.push_back({winrt::make_weak(layer), z});
    muxc::Canvas::SetZIndex(layer, top + 1);
}

static const double kCenteredWidth = 760;

// The sidebar is docked (open, beside the page) rather than closed or only floating out on hover.
static bool SidebarDocked(const mux::XamlRoot& root) {
    for (auto h : FindNodes(L"SidebarBorder")) {
        auto sb = Obj<mux::FrameworkElement>(h);
        if (!sb || sb.XamlRoot() != root) continue;
        if (!ShownOnScreen(sb) || sb.ActualWidth() < 1) return false;  // closed
        // Floating out over the page, Dia shows the sidebar in a popup of its own, outside the window's
        // tree (and drawn above all of it).
        auto top = [](mux::DependencyObject d) {
            while (auto p = muxm::VisualTreeHelper::GetParent(d)) d = p;
            return d;
        };
        if (auto content = root.Content(); content && top(sb) != top(content)) return false;
        auto host = muxm::VisualTreeHelper::GetParent(sb);
        auto floating = host ? FindVisual(host, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"SidebarFloatingSurface";
        }).try_as<mux::UIElement>() : nullptr;
        return !(floating && floating.Visibility() == mux::Visibility::Visible);
    }
    return true;
}

static bool InNewTabMode();

// Puts a bar we sized back to Dia's own layout (Dia positions it itself each time it opens).
static void UnplaceCommandBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    if (layout.MaxWidth() > kCenteredWidth) return;  // not ours
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) fe.MaxWidth(std::numeric_limits<double>::infinity());
    layout.MaxWidth(std::numeric_limits<double>::infinity());
}

// With the sidebar floating, Dia shows it in a windowed popup (its own window over Dia's), which nothing
// in Dia's window can be drawn above. While the command bar is open over it, the bar's card is lent to a
// popup of ours, opened after the sidebar's so it sits on top; it goes back when the bar closes.
struct LiftedBar {
    winrt::weak_ref<mux::FrameworkElement> layout;
    winrt::weak_ref<muxc::Panel> from;  // Dia's placement canvas
    uint32_t index = 0;
    muxc::Primitives::Popup popup{nullptr};
};
static thread_local LiftedBar t_lift;

static bool SidebarInPopup(const mux::XamlRoot& root) {
    try {
        for (auto const& p : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(root)) {
            if (p == t_lift.popup) continue;
            if (auto ch = p.Child(); ch && FindVisual(ch, [](const mux::DependencyObject& d) {
                    auto fe = d.try_as<mux::FrameworkElement>();
                    return fe && fe.Name() == L"SidebarBorder";
                }))
                return true;
        }
    } catch (...) {
    }
    return false;
}

static void UnliftCommandBar() {
    if (!t_lift.popup) return;
    auto popup = t_lift.popup;
    auto layout = t_lift.layout.get();
    auto from = t_lift.from.get();
    uint32_t index = t_lift.index;
    t_lift = {};
    popup.Child(nullptr);
    popup.IsOpen(false);
    if (layout) {
        layout.ClearValue(mux::FrameworkElement::WidthProperty());
        layout.ClearValue(mux::FrameworkElement::MinHeightProperty());
        if (from && from.IsLoaded()) {
            from.Children().InsertAt((std::min)(index, from.Children().Size()), layout);
            return Log("arc: command bar back in Dia's popover layer");
        }
    }
    Log("arc: command bar closed over the floating sidebar");
}

static void PlaceCommandBar(const mux::FrameworkElement& layout);
static void LiftCommandBar(const mux::FrameworkElement& layout, double x, double y) {
    if (t_lift.popup && t_lift.layout.get() != layout) UnliftCommandBar();
    // Dia sizes the card from its own placement canvas, which doesn't run out here (it keeps the size the
    // card had when it opened): same width as over the docked sidebar, and as tall as its content.
    if (layout.Width() != kCommandBarWidth) layout.Width(kCommandBarWidth);
    auto content = FindByName(layout, L"CommandBarContainerRoot");
    if (content && content.ActualHeight() > 0 && std::abs(layout.MinHeight() - content.ActualHeight()) > 0.5)
        layout.MinHeight(content.ActualHeight());  // (wins over the Height Dia keeps setting)
    if (!t_lift.popup) {
        auto from = muxm::VisualTreeHelper::GetParent(layout).try_as<muxc::Panel>();
        uint32_t i;
        if (!from || !from.Children().IndexOf(layout, i)) return;
        auto root = layout.XamlRoot();
        from.Children().RemoveAt(i);
        muxc::Primitives::Popup popup;
        popup.XamlRoot(root);
        popup.ShouldConstrainToRootBounds(false);
        popup.Child(layout);
        t_lift.layout = winrt::make_weak(layout);
        t_lift.from = winrt::make_weak(from);
        t_lift.index = i;
        t_lift.popup = popup;
        popup.HorizontalOffset(x);
        popup.VerticalOffset(y);
        popup.IsOpen(true);
        // Taking the card out of the window dropped keyboard focus: give it back to the bar's box.
        if (auto box = FindVisual(layout, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"QueryTextBox";
            }).try_as<muxc::Control>())
            box.Focus(mux::FocusState::Programmatic);
        // Dia removes its popover when the bar closes: hand the card back then.
        from.Unloaded([](wf::IInspectable const& sender, auto&&) {
            if (t_lift.popup && t_lift.from.get() == sender.try_as<muxc::Panel>()) UnliftCommandBar();
        });
        // Suggestions appear as you type: keep the card as tall as its content.
        if (content)
            content.SizeChanged([weak = winrt::make_weak(layout)](auto&&, auto&&) {
                if (auto l = weak.get(); l && t_lift.popup && t_lift.layout.get() == l) PlaceCommandBar(l);
            });
        Log("arc: command bar lifted above the floating sidebar");
        return;
    }
    if (std::abs(t_lift.popup.HorizontalOffset() - x) > 0.5) t_lift.popup.HorizontalOffset(x);
    if (std::abs(t_lift.popup.VerticalOffset() - y) > 0.5) t_lift.popup.VerticalOffset(y);
}

// Every pass: let go of the card once Dia removed its popover, or give it back if the sidebar docked.
static void CheckLiftedBar() {
    if (!t_lift.popup) return;
    auto layout = t_lift.layout.get();
    auto from = t_lift.from.get();
    if (!layout || !from || !from.IsLoaded() || !ArcSidebarOn()) return UnliftCommandBar();
    // Open, but the sidebar is no longer floating: back to Dia's layer, placed for the docked sidebar.
    if (layout.Visibility() == mux::Visibility::Visible && !SidebarInPopup(layout.XamlRoot())) UnliftCommandBar();
}

// Toolbar in the title bar: Dia places its address box from where the toolbar sits in the page's pane,
// but the toolbar now lives in our row above it. With a side panel open the pane is narrower, so the box
// opened off to one side. Center it under the address field it belongs to instead (Dia's top is kept).
static void AnchorToTitleBar(const mux::FrameworkElement& layout) {
    if (!TitleBarMoveOn() || ArcWindowsOn()) return;  // (Centered opens its box over the window: PlaceCommandBar)
    auto canvas = muxm::VisualTreeHelper::GetParent(layout).try_as<mux::UIElement>();
    // A box that just opened isn't measured yet: Dia gives it its width up front, so use that.
    double width = layout.Width();
    if (std::isnan(width) || width < 1) width = layout.ActualWidth();
    if (width < 1) width = layout.DesiredSize().Width;
    if (!canvas || width < 1) return;
    for (auto h : FindNodes(L"AssistantBarHost")) {
        auto host = Obj<mux::FrameworkElement>(h);
        if (!host || host.XamlRoot() != layout.XamlRoot() || !ShownOnScreen(host) || host.ActualWidth() < 1) continue;
        bool inTitleBar = false;
        for (mux::DependencyObject d = host; d && !inTitleBar; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>()) inTitleBar = fe.Name() == L"diatweaksTitleBar";
        if (!inTitleBar) continue;
        auto at = host.TransformToVisual(canvas).TransformPoint({0, 0});
        double left = at.X + host.ActualWidth() / 2 - width / 2;
        if (auto cfe = canvas.try_as<mux::FrameworkElement>(); cfe && cfe.ActualWidth() > width)
            left = (std::clamp)(left, 0.0, cfe.ActualWidth() - width);  // stays inside the window
        if (std::abs(muxc::Canvas::GetLeft(layout) - left) > 0.5) muxc::Canvas::SetLeft(layout, left);
        return;
    }
}

// Toolbar in the title bar (sidebar colors). Dia themes its popovers after the toolbar they open from, which
// follows the site (a light site gave a light site menu): they take the sidebar's theme instead, as the
// toolbar does.
struct PopoverTheme {
    winrt::weak_ref<mux::FrameworkElement> layout;
    mux::ElementTheme dia = mux::ElementTheme::Default;
};
static thread_local std::map<void*, PopoverTheme> t_popoverThemes;

static void ThemePopover(const mux::FrameworkElement& layout) {
    void* id = winrt::get_abi(layout);
    auto it = t_popoverThemes.find(id);
    if (it != t_popoverThemes.end() && it->second.layout.get() != layout) t_popoverThemes.erase(it), it = t_popoverThemes.end();
    if (!TitleBarOn()) {
        if (it != t_popoverThemes.end()) {
            layout.RequestedTheme(it->second.dia);
            t_popoverThemes.erase(it);
        }
        return;
    }
    if (layout.Visibility() != mux::Visibility::Visible) return;  // themed when it next shows
    // The sidebar's theme, looked up again at most every half second (this runs as the popover moves).
    static thread_local void* cachedRoot = nullptr;
    static thread_local double cachedAt = -1e9;
    static thread_local mux::ElementTheme cached = mux::ElementTheme::Default;
    auto root = layout.XamlRoot();
    if (!root) return;
    if (cachedRoot != winrt::get_abi(root) || NowMs() - cachedAt > 500) {
        auto sidebar = FindInRoot(L"SidebarBorder", root);
        if (!sidebar) return;
        cached = sidebar.ActualTheme();
        cachedRoot = winrt::get_abi(root);
        cachedAt = NowMs();
    }
    auto want = cached;
    if (it == t_popoverThemes.end()) {
        // Popovers Dia has since destroyed are let go first, so the map holds only live ones.
        for (auto d = t_popoverThemes.begin(); d != t_popoverThemes.end();)
            d = d->second.layout.get() ? std::next(d) : t_popoverThemes.erase(d);
        it = t_popoverThemes.emplace(id, PopoverTheme{winrt::make_weak(layout), layout.RequestedTheme()}).first;
    }
    if (layout.RequestedTheme() != want) layout.RequestedTheme(want);
}

static void UnthemePopovers() {
    for (auto& [id, t] : t_popoverThemes)
        if (auto l = t.layout.get()) l.RequestedTheme(t.dia);
    t_popoverThemes.clear();
}

static mux::FrameworkElement CommandBarIn(const mux::FrameworkElement& layout);
static void LightboxAttach(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar);
static void LightboxClosed(const mux::FrameworkElement& layout);
static void ArcLookRestoreIn(const mux::FrameworkElement& layout);
static void SetCommandBarDim(const mux::FrameworkElement& layout, bool show);

static void PlaceCommandBar(const mux::FrameworkElement& layout) {
    ThemePopover(layout);
    bool lifted = t_lift.popup && t_lift.layout.get() == layout;
    // Closing: leave a lifted card where it is (collapsed, so not shown). Moving it mid-close cuts Dia's
    // closing short, and Dia then never starts the page's loading animation in the pill.
    if (layout.Visibility() != mux::Visibility::Visible) {
        LightboxClosed(layout);
        SetCommandBarDim(layout, false);
        return;
    }
    auto bar = FindVisual(layout, [](const mux::DependencyObject& d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        return fe && fe.Name() == L"CommandBarContainerRoot";
    }).try_as<mux::FrameworkElement>();
    auto shown = bar ? CommandBarIn(layout) : nullptr;  // (the bar on show, not one left hidden in there)
    if (!shown) {  // some other popover (site menu, ...): the Arc look and the list go
        ArcLookRestoreIn(layout);
        LightboxClosed(layout);
        SetCommandBarDim(layout, false);
    }
    if (!bar) return;  // some other popover (site menu, ...): leave it alone
    if (shown) LightboxAttach(layout, shown);  // Arc-style suggestions, when chosen
    // Centered over the page: the Ctrl+T bar (Floating new tab bar patch), and every bar in Arc (Windows).
    bool floating = InNewTabMode() || ArcWindowsOn();
    SetCommandBarDim(layout, floating && shown);
    bool arc = ArcSidebarOn();
    if (!floating && !arc) {
        if (lifted) UnliftCommandBar();
        UnplaceCommandBar(layout, bar);
        return AnchorToTitleBar(layout);
    }
    auto pill = ArcPill(layout.XamlRoot());
    // Arc mode with the sidebar floating out over the page: anchored over the pill, above the sidebar.
    bool overFloating = !floating && pill && SidebarInPopup(layout.XamlRoot());
    if (overFloating) {
        double width = kCommandBarWidth;
        for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>()) {
                if (fe.MaxWidth() != width) fe.MaxWidth(width);
                if (!std::isnan(fe.Width()) && fe.Width() > width) fe.Width(width);
            }
        if (layout.MaxWidth() != width) layout.MaxWidth(width);
        layout.HorizontalAlignment(mux::HorizontalAlignment::Left);
        auto at = pill.TransformToVisual(nullptr).TransformPoint({0, 0});
        LiftCommandBar(layout, at.X - 4, at.Y - 6);
        return;
    }
    if (lifted) UnliftCommandBar();
    auto canvas = muxm::VisualTreeHelper::GetParent(layout).try_as<mux::UIElement>();
    if (!canvas || (!floating && !pill)) return;
    RaisePopoverLayer(layout);
    // Ctrl+T bar, or Arc mode with the sidebar closed: a large bar centered over the page, like Dia's New
    // Tab box. Arc mode with the sidebar docked: anchored over the pill.
    bool docked = !floating && SidebarDocked(layout.XamlRoot());
    auto cfe = canvas.as<mux::FrameworkElement>();
    double width, left, top;
    if (docked) {
        auto at = pill.TransformToVisual(canvas).TransformPoint({0, 0});
        width = kCommandBarWidth;
        left = at.X - 4;
        top = at.Y - 6;
    } else {
        // Centered over the page: right of the sidebar when it is docked, else the whole window.
        double areaL = 0;
        if (SidebarDocked(layout.XamlRoot()))
            if (auto sb = FindInRoot(L"SidebarBorder", layout.XamlRoot()))
                try {
                    areaL = (std::max)(0.0, (double)sb.TransformToVisual(canvas).TransformPoint({0, 0}).X + sb.ActualWidth());
                } catch (...) {
                }
        double areaW = cfe.ActualWidth() - areaL;
        width = (std::min)(kCenteredWidth, areaW - 64);
        left = areaL + (areaW - width) / 2;
        // As in Arc (measured from its UI tree): the search box ~40% down the window, suggestions growing
        // below it, so the open bar sits around the middle and its box doesn't move as you type. Moved up
        // only as far as needed to keep the whole bar on screen.
        double h = cfe.ActualHeight();
        double cardH = 0;
        if (auto content = FindByName(layout, L"CommandBarContainerRoot")) cardH = content.ActualHeight();
        top = h * 0.4 - 28;  // (the box's middle at 40%)
        if (cardH > 0 && top + cardH > h - 24) top = h - 24 - cardH;
        top = (std::max)(48.0, top);
    }
    if (std::abs(muxc::Canvas::GetLeft(layout) - left) > 0.5) muxc::Canvas::SetLeft(layout, left);
    if (std::abs(muxc::Canvas::GetTop(layout) - top) > 0.5) muxc::Canvas::SetTop(layout, top);
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) {
            if (fe.MaxWidth() != width) fe.MaxWidth(width);
            if (!std::isnan(fe.Width()) && fe.Width() > width) fe.Width(width);
        }
    if (layout.MaxWidth() != width) layout.MaxWidth(width);
    layout.HorizontalAlignment(mux::HorizontalAlignment::Left);
}

// place: also place every popover now (else only newly found ones are hooked and placed; after that they're
// placed when Dia moves, sizes, shows or hides them).
static void HookCommandBarPopovers(bool place) {
    for (auto h : FindNodes(L"PopoverLayoutRoot")) {
        auto layout = Obj<mux::FrameworkElement>(h);
        if (!layout) continue;
        bool fresh = !t_popoverHooked.count(h);
        if (fresh) {
            t_popoverHooked.insert(h);
            auto weak = winrt::make_weak(layout);
            auto again = [weak](auto&&...) {
                try {
                    if (auto l = weak.get()) PlaceCommandBar(l);
                } catch (...) {
                }
            };
            layout.RegisterPropertyChangedCallback(muxc::Canvas::LeftProperty(), again);
            layout.RegisterPropertyChangedCallback(muxc::Canvas::TopProperty(), again);
            layout.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), again);
            layout.SizeChanged(again);
        }
        if (place || fresh) PlaceCommandBar(layout);
    }
}

static void ResetCommandBars() {
    UnliftCommandBar();
    for (auto& [w, orig] : t_raised)
        if (auto l = w.get()) muxc::Canvas::SetZIndex(l, orig);
    t_raised.clear();
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            if (fe.MaxWidth() <= kCenteredWidth) fe.MaxWidth(std::numeric_limits<double>::infinity());
            if (fe.Name() == L"PopoverLayoutRoot") break;
        }
    }
}

static void UpdateAddressField();
static thread_local bool t_adoptPending = false;
static thread_local winrt::event_token t_adoptToken{};

static void UpdateArcBar();
// Dia shows a tab by inserting that tab's view (with its own toolbar) and dropping the previous one.
// Swap our sidebar controls over right before the next frame is drawn, so no stale or half-styled
// frame is ever shown.
static void StyleStartPages();
static void UpdateArcWindows();
static void UpdateAddressBars();
static void ScheduleArcAdopt() {
    if (t_adoptPending || (!Engine_TweakOn(L"arcUrlBar") && !Engine_TweakOn(L"floatingNewTab"))) return;
    t_adoptPending = true;
    t_adoptToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_adoptToken);
        t_adoptPending = false;
        try {
            UpdateAddressBars();
            // A command bar Dia just opened: placed (centered) before it's ever drawn at Dia's own spot.
            if ((ArcWindowsOn() || Engine_TweakOn(L"floatingNewTab")) && !ArcSidebarOn()) HookCommandBarPopovers();
            UpdateAddressField();
            StyleStartPages();
        } catch (...) {
        }
    });
}

// Toolbar in the title bar: an address box that just opened is centered under its field before its first
// frame is drawn (waiting for the next pass showed it at Dia's spot first, then moved it).
static thread_local bool t_anchorPending = false;
static thread_local winrt::event_token t_anchorToken{};
static void ScheduleAnchor() {
    if (t_anchorPending || !TitleBarMoveOn()) return;
    t_anchorPending = true;
    t_anchorToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_anchorToken);
        t_anchorPending = false;
        try {
            HookCommandBarPopovers(true);
        } catch (...) {
        }
    });
}

static void ScheduleTitleBar();
static void ScheduleNewTabEffect();
void Ui_ElementAdded(const std::wstring& name) {
    // A tab's toolbar arrives at Dia's 40 px: thin it (Arc URL bar) before its first frame, or the page under it
    // is drawn 4 px lower for a frame and jumps back.
    if (name == L"NavigationChromeHost" || name == L"NavigationBarHost" || name == L"VariantHost") try {
        UpdateThinToolbar();
    } catch (...) {
    }
    if (name == L"NavigationBarContent" || name == L"AssistantBarHost" || name == L"BackButton" ||
        name == L"CommandBarContainerRoot" || name == L"VariantHost" || name == L"AddressRichEditBox") {
        static int n = 0;
        if (n++ < 40) Log("arc: %s added (%.0f)", N(name).c_str(), NowMs());
        ScheduleArcAdopt();
    }
    if (name == L"ActionsRow") ScheduleHoverCards();
    if (name == L"DialogOTPCountdownRoot") ScheduleCreateProfileEmoji();  // (a dialog: maybe Create Profile)
    if (name == L"ColorSwatchStack" && Engine_TweakOn(L"profileEmoji"))  // Settings > Profiles: the Emoji row with the rest
        if (auto q = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread())
            q.TryEnqueue([] {
                try {
                    UpdateProfileSettingsEmoji(true);
                } catch (...) {
                }
            });
    if (name == L"ToolbarArea" || name == L"SubmitButton") ScheduleCleanSearchBox();
    if (name == L"PopoverLayoutRoot" || name == L"CommandBarContainerRoot") ScheduleAnchor();
    if (name == L"CommandBarContainerRoot" || name == L"VariantHost") ScheduleNewTabEffect();
    if (name == L"NavigationBarContent" || name == L"NavigationBarHost" || name == L"MinimizeButton" ||
        name == L"VariantHost")
        ScheduleToolbarLook();
    if (name == L"NavigationBarHost" || name == L"VariantHost" || name == L"ContentGroup" ||
        name == L"TabStripContentHost" || name == L"SpacePagingScrollViewer") ScheduleTitleBar();
}

static void UpdateArcBar() {
    bool on = ArcSidebarOn();
    if (!on) {
        for (auto& [h, st] : t_arc) ArcOff(st);
        if (!t_arc.empty()) Log("Arc URL bar: off"), ResetCommandBars();
        t_arc.clear();
        return;
    }
    HookCommandBarPopovers();
    CheckLiftedBar();
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto paging = Obj<muxc::Grid>(h);
        if (!paging) continue;
        auto& st = t_arc[h];
        if (!st.bar.get()) {
            // Dia can show a sidebar that doesn't have its usual rows (yet); adding ours there would throw
            // on every pass and stop every other tweak from updating.
            if (paging.RowDefinitions().Size() < 3) continue;
            BuildArcRows(st, paging);
        }
        AdoptActiveTab(st);
        SyncMovedToggle(st);
        if (auto u = st.url.get().try_as<mux::FrameworkElement>()) {
            TrackArcPointer(u);
            if (st.hover && PointerLeftWindow(u)) st.hover = false;  // events can miss a leave
        }
        UpdateArcTrailing(st, !st.swapped);
        FlushArcTrailing(st);
        UpdateArcLabel(st);
        ArcStyleHeader(st);
        if (st.swapped) st.swapped = false, UpdateAddressField();
        else if (auto u = st.url.get())
            if (auto bar = FindByName(u, L"AssistantBar").try_as<muxc::Border>())
                if (auto b = bar.Background().try_as<muxm::SolidColorBrush>(); b && b.Color().A != 0)
                    UpdateAddressField();  // Dia just built this tab's field: make it transparent now
    }
    for (auto it = t_arc.begin(); it != t_arc.end();)
        if (it->second.paging.get()) ++it;
        else { ArcOff(it->second); it = t_arc.erase(it); }
}

// ---------------------------------------------------------------- Arc (Windows) URL bar
// Like Arc for Windows (measured from Arc's own UI tree). Arc has one title bar for the whole window,
// which stays put when tabs change; Dia has a toolbar per tab, rebuilt with every new tab. So, like the
// Arc (sidebar) mode, Dia's real controls are moved into one strip of ours that lives in the window
// (ContentGroup), laid over the selected tab's toolbar (left empty): back / forward / reload on the
// left, the page's buttons on the right, and the address field as a small centered group: [☆] [site]
// [⋯], like Arc's [link] [site] [site controls]. The site is 12 px text in the toolbar's icon color, on
// a 28 px pill (radius 6) when hovered. Dia's own field stays under it (its text invisible, still
// clickable), so a click opens Dia's command bar as usual; PlaceCommandBar centers that bar over the
// window. Dia's loading bar is hidden (tweaks.conf). With the sidebar open, its toggle sits in the
// sidebar header right after Dia's logo (UpdateArcWinHeaders).

struct ArcWinBar {
    winrt::weak_ref<muxc::Grid> toolbar;             // our strip (diatweaksArcWinStrip)
    // Held: it lives in a tab's toolbar (PlaceArcWinStrip), which Dia may drop with its tab before the
    // strip has moved on to the next one.
    muxc::Grid hold{nullptr};
    winrt::weak_ref<muxc::Panel> in;                 // the tab toolbar it's in
    winrt::weak_ref<muxc::Grid> group;               // Dia's ContentGroup, which holds it
    ArcState st;                                     // Dia's controls, moved into the strip
    winrt::weak_ref<muxc::Border> pill;              // our hover background behind the site
    // Our site-only text. Held: a weak reference to a TextBlock can stop resolving while it is still in the
    // strip (see UpdateArcLabel), and the strip would then stop laying out.
    muxc::TextBlock label{nullptr};
    HiddenAddress display;  // Dia's address text (AddressRichEditBox)
    // Dia's page buttons (☆, ⋯, ...), each slid to its spot in the group: (button, Dia's own transform)
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, muxm::Transform>> moved;
    muxc::StackPanel spaced{nullptr};
    muxc::Border siteGap{nullptr};
    // Copy link moved ahead of ☆ in `spaced`, so it sits before the site: (the button, its index in Dia's order)
    winrt::weak_ref<mux::UIElement> reordered;
    uint32_t reorderedFrom = 0;
    SavedProp nativeSpacing, stackColumn, stackSpan, stackAlignment, stackMargin;
    bool hover = false;
    // Dia's field (AssistantBarHost) clipped to the centered group, so only the group takes the pointer
    // (hover, click): (field, Dia's own clip)
    mux::FrameworkElement clipped{nullptr};
    SavedProp fieldClip;
    // Dia lets ☆ / ⋯ take clicks only while it sees the pointer over its field; in the group they always
    // do. (the row, Dia's binding / value for it)
    mux::FrameworkElement trailingHit{nullptr};
    SavedProp trailingHitSaved, trailingOpacity;
    int64_t trailingHitToken = 0, trailingOpacityToken = 0;
    SavedProp hiddenBookmark;
};
static thread_local std::map<InstanceHandle, ArcWinBar> t_arcWin;

// Bookmark in ⋯ menu: while Dia's bookmark editor is open, the hidden ☆ it's anchored to stays shown (no
// width, see-through): the editor closes as soon as its anchor is collapsed. (EndBookmarkPress puts it back.)
struct BookmarkPress {
    winrt::weak_ref<mux::FrameworkElement> star;
    SavedProp minW, maxW, op, hit;
    ULONGLONG since = 0;
};
static thread_local BookmarkPress t_bookmarkPress;
static bool BookmarkPressing(const mux::FrameworkElement& fe) {
    auto s = t_bookmarkPress.star.get();
    return fe && s && s == fe;
}


static void RestoreArcWinSpacing(ArcWinBar& b) {
    uint32_t index;
    if (b.spaced && b.siteGap && b.spaced.Children().IndexOf(b.siteGap, index)) b.spaced.Children().RemoveAt(index);
    // Dia's own order back (Copy link after ☆)
    if (auto moved = b.reordered.get(); moved && b.spaced && b.spaced.Children().IndexOf(moved, index) &&
                                        index != b.reorderedFrom && b.reorderedFrom < b.spaced.Children().Size())
        b.spaced.Children().Move(index, b.reorderedFrom);
    b.reordered = nullptr;
    PutBack(b.nativeSpacing);
    PutBack(b.stackColumn);
    PutBack(b.stackSpan);
    PutBack(b.stackAlignment);
    PutBack(b.stackMargin);
    b.nativeSpacing = {};
    b.stackColumn = {}, b.stackSpan = {}, b.stackAlignment = {}, b.stackMargin = {};
    b.spaced = nullptr;
    b.siteGap = nullptr;
}

static void PutBackArcWinButtons(ArcWinBar& b) {
    for (auto& [w, tr] : b.moved)
        if (auto el = w.get()) el.RenderTransform(tr);
    b.moved.clear();
    RestoreArcWinSpacing(b);
}

static void RestoreArcWinTrailing(ArcWinBar& b) {
    if (!b.trailingHit) return;
    b.trailingHit.UnregisterPropertyChangedCallback(mux::UIElement::IsHitTestVisibleProperty(), b.trailingHitToken);
    b.trailingHit.UnregisterPropertyChangedCallback(mux::UIElement::OpacityProperty(), b.trailingOpacityToken);
    PutBack(b.trailingHitSaved);
    PutBack(b.trailingOpacity);
    b.trailingHit = nullptr;
    b.trailingHitSaved = {}, b.trailingOpacity = {};
}

static void PutBackArcWin(ArcWinBar& b) {
    PutBack(b.hiddenBookmark);
    b.hiddenBookmark = {};
    RestoreAddress(b.display);
    PutBackArcWinButtons(b);
    PutBack(b.fieldClip);
    b.clipped = nullptr;
    RestoreArcWinTrailing(b);
    if (auto bar = b.toolbar.get())
        for (auto w : {b.label.try_as<mux::UIElement>(), b.pill.get().try_as<mux::UIElement>()}) {
            uint32_t i;
            if (w && bar.Children().IndexOf(w, i)) bar.Children().RemoveAt(i);
        }
}

static std::wstring SiteOnly(const muxc::RichEditBox& reb) {
    winrt::hstring raw;
    reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    return SiteOf(std::wstring(raw));
}

// What Ctrl+T's bar is opening in a new tab right now (empty when nothing is): typed address -> its site
// ("github.com/x" -> "github.com"); a search stays as typed.
static std::wstring RelayText();
static std::wstring RelaySite() {
    std::wstring t = RelayText();
    if (t.empty() || t.find(L' ') != std::wstring::npos || t.find(L'.') == std::wstring::npos) return t;
    if (t.find(L"://") == std::wstring::npos) t = L"https://" + t;
    return SiteOf(t);
}

static void LayoutArcWin(ArcWinBar& b);

static void LayoutArcWinSafe(const std::function<bool(const ArcWinBar&)>& which) {
    for (auto& [h, b] : t_arcWin)
        if (which(b)) {
            try {
                LayoutArcWin(b);
            } catch (...) {
            }
        }
}

// Hide Dia's text (Dia rebuilds it when a tab navigates) and keep ours in step with it.
static void AttachArcWinDisplay(ArcWinBar& b, const mux::FrameworkElement& host) {
    auto d = FindByName(host, L"AddressRichEditBox");
    if (b.display.el == d) return;
    HideAddress(b.display, d, false);
    if (auto reb = d.try_as<muxc::RichEditBox>()) {
        b.display.textToken = reb.TextChanged([](wf::IInspectable const& sender, auto&&) {
            auto fe = sender.try_as<mux::FrameworkElement>();
            LayoutArcWinSafe([fe](const ArcWinBar& b) { return b.display.el == fe; });
        });
        b.display.textWatched = true;
    }
}

// x of an element in the toolbar, without the slide we gave it.
static double NaturalX(const mux::FrameworkElement& el, const mux::UIElement& bar) {
    double x = el.TransformToVisual(bar).TransformPoint({0, 0}).X;
    if (auto t = el.RenderTransform().try_as<muxm::TranslateTransform>()) x -= t.X();
    return x;
}

static void SlideTo(ArcWinBar& b, const mux::FrameworkElement& el, const mux::UIElement& bar, double x) {
    bool known = false;
    for (auto& [w, tr] : b.moved)
        if (w.get() == el) known = true;
    if (!known) {
        b.moved.push_back({winrt::make_weak(el), el.RenderTransform()});
        el.RenderTransform(muxm::TranslateTransform());
    }
    auto t = el.RenderTransform().try_as<muxm::TranslateTransform>();
    if (!t) return;
    double dx = x - NaturalX(el, bar);
    if (std::abs(t.X() - dx) > 0.5) t.X(dx);
}

// The group [☆] [site] [⋯] in the middle of the toolbar.
static void LayoutArcWin(ArcWinBar& b) {
    auto bar = b.toolbar.get();
    auto label = b.label;
    auto pill = b.pill.get();
    if (!bar || !label || !pill) return;
    auto source = b.st.source.get();
    auto host = source ? FindByName(source, L"AssistantBarHost") : nullptr;
    auto bookmark = host ? FindByName(host, L"BookmarkButton") : nullptr;
    auto siteMenu = host ? FindByName(host, L"SiteMenuButton") : nullptr;
    auto copyLink = host ? FindByName(host, L"CopyLinkButton") : nullptr;
    // Dia hides the site menu on chat pages, but leaves the bookmark button visible. Centered exposes
    // that button permanently, so follow the site menu and restore Dia's binding when a site returns.
    // Bookmark in ⋯ menu hides it too (here, not in UpdateBookmarkInMenu: one owner for its Visibility).
    bool hideBookmark = bookmark && ((siteMenu && siteMenu.Visibility() != mux::Visibility::Visible) ||
                                     (BookmarkInMenuOn() && !BookmarkPressing(bookmark)));
    if (b.hiddenBookmark.dp && (b.hiddenBookmark.el.get() != bookmark || !hideBookmark)) {
        PutBack(b.hiddenBookmark);
        b.hiddenBookmark = {};
    }
    if (hideBookmark && (b.hiddenBookmark.dp || bookmark.Visibility() == mux::Visibility::Visible)) {
        if (!b.hiddenBookmark.dp) b.hiddenBookmark = SaveProp(bookmark, mux::UIElement::VisibilityProperty());
        if (bookmark.Visibility() != mux::Visibility::Collapsed) bookmark.Visibility(mux::Visibility::Collapsed);
    }
    bool shown = host && host.Visibility() == mux::Visibility::Visible && host.ActualWidth() > 0;
    if (shown) AttachArcWinDisplay(b, host);
    auto reb = b.display.el.try_as<muxc::RichEditBox>();
    // (On Dia's New Tab page the field says "New Tab": that's the empty state too.)
    std::wstring text = shown && reb && !Ui_State(L"newTab") ? SiteOnly(reb) : L"";
    // Ctrl+T's bar is opening an address in a new tab: the strip keeps the current tab's buttons (see
    // UpdateArcWindows) but shows the new address straight away, as Arc does.
    auto relay = RelaySite();
    if (!relay.empty() && host) text = relay, shown = true;
    // A new chat has no visible native address field. Keep the strip empty there; the New Tab page's
    // card canvas still gets its address prompt, and the floating new-tab relay can supply its text.
    auto pageGroup = b.group.get();
    auto cards = pageGroup ? FindByName(pageGroup, L"CardCanvas") : nullptr;
    if (!shown && relay.empty() && !(cards && ShownOnScreen(cards))) {
        if (label.Visibility() != mux::Visibility::Collapsed) label.Visibility(mux::Visibility::Collapsed);
        if (pill.Visibility() != mux::Visibility::Collapsed) pill.Visibility(mux::Visibility::Collapsed);
        PutBackArcWinButtons(b);
        PutBack(b.fieldClip);
        b.fieldClip = {};
        b.clipped = nullptr;
        RestoreArcWinTrailing(b);
        return;
    }
    // No site (Dia's start page, an empty tab): Arc's "Search or Enter URL…" pill, which opens the
    // command bar (Dia's own field is hidden there, so the pill takes the click itself).
    bool empty = text.empty();
    if (empty) text = L"Search or Enter URL…";
    if (label.Text() != text) label.Text(text);
    if (label.Visibility() != mux::Visibility::Visible) label.Visibility(mux::Visibility::Visible);
    if (pill.Visibility() != mux::Visibility::Visible) pill.Visibility(mux::Visibility::Visible);
    // The pill is the site's button, as in Arc: a click opens the command bar (Ctrl+L), whatever Dia's
    // field under it does.
    if (!pill.IsHitTestVisible()) pill.IsHitTestVisible(true);
    // Arc draws the site in its icon color.
    auto ref = FindByName(bar, L"ReloadButton").try_as<muxc::Control>();
    // In the title bar, use the sidebar color directly: Dia can briefly recolor
    // the reload button on hover before the toolbar look restores its foreground.
    auto fg = ToolbarSidebar() ? SidebarTextBrush() : ref ? ref.Foreground() : reb ? reb.Foreground() : label.Foreground();
    if (label.Foreground() != fg) label.Foreground(fg);

    // Dia's page buttons that are showing: the first goes before the site, the rest after it.
    std::vector<mux::FrameworkElement> buttons;
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack").try_as<muxc::Panel>() : nullptr;
    if (!empty && trailing && trailing.Visibility() == mux::Visibility::Visible)
        for (auto const& c : trailing.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe != b.siteGap &&
                fe.Visibility() == mux::Visibility::Visible && fe.ActualWidth() > 0)
                buttons.push_back(fe);
    // Buttons Dia hid since the last pass: give them their own transform back.
    for (auto it = b.moved.begin(); it != b.moved.end();) {
        auto el = it->first.get();
        if (el && el == trailing) ++it;
        else {
            if (el) el.RenderTransform(it->second);
            it = b.moved.erase(it);
        }
    }

    const double pad = 8, gap = 2;  // Arc: the site button's padding, the group's spacing
    double barW = bar.ActualWidth();
    double fieldL = 0, fieldR = barW, leftW = 0, rightW = 0;
    if (shown) {
        fieldL = host.TransformToVisual(bar).TransformPoint({0, 0}).X;
        fieldR = fieldL + host.ActualWidth();
    } else if (auto reload = FindByName(bar, L"ReloadButton")) {  // the field's spot: after reload
        fieldL = reload.TransformToVisual(bar).TransformPoint({0, 0}).X + reload.ActualWidth() + 8;
        fieldR = barW - 8;
    }
    if (auto left = FindByName(bar, L"diatweaksArcWinLeft"); left && left.ActualWidth() > 0)
        fieldL = (std::max)(fieldL, (double)left.TransformToVisual(bar).TransformPoint({0, 0}).X + left.ActualWidth());
    if (auto right = FindByName(bar, L"diatweaksArcWinRight"); right && right.ActualWidth() > 0)
        fieldR = (std::min)(fieldR, (double)right.TransformToVisual(bar).TransformPoint({0, 0}).X);
    // Copy link goes before the site, the rest (☆, ⋯) after it: [⧉] site [☆] [⋯].
    bool hasLeft = copyLink && std::find(buttons.begin(), buttons.end(), copyLink) != buttons.end();
    for (auto& button : buttons)
        (hasLeft && button == copyLink ? leftW : rightW) += button.ActualWidth() + gap;

    label.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
    auto lm = label.Margin();  // (DesiredSize includes it)
    double textW = (double)label.DesiredSize().Width - lm.Left - lm.Right;
    // The whole group centered over the page, while it fits between back / forward / reload and the
    // buttons on the right; else centered in the address field; the site shortened with … if need be.
    // (The page, not the toolbar the strip is in: that leaves room for the window buttons on the right, so
    // its own middle is off to the left.)
    double maxGroup = fieldR - fieldL - 8;
    double room = (std::max)(0.0, maxGroup - leftW - rightW - 2 * pad);
    // Whole pixels: a fractional site width (57.06 px) let the pill and the room the buttons leave for it
    // round to different pixels, 1 px off on one side.
    double w = textW <= room ? std::ceil(textW) : std::floor(room);
    double group = leftW + w + 2 * pad + rightW;
    double mid = barW / 2;
    if (auto page = b.group.get(); page && page.ActualWidth() > 0)
        mid = page.TransformToVisual(bar).TransformPoint({0, 0}).X + page.ActualWidth() / 2;
    double x = mid - group / 2;
    if (x < fieldL + 4 || x + group > fieldR - 4) x = fieldL + (fieldR - fieldL - group) / 2;
    x = std::round(x);
    if (std::abs(label.MaxWidth() - room) > 0.5) label.MaxWidth(room);

    double siteX = x + leftW;
    double textX = siteX + pad;
    if (std::abs(label.Margin().Left - textX) > 0.5) label.Margin({textX, 0, 0, 0});
    // Centered as a box, a site name (lowercase, rarely a descender) sits ~2 px below the icons' middle:
    // lifted to line up with them by eye.
    if (label.Translation().y != -1.5f) label.Translation({0, -1.5f, 0});
    if (std::abs(pill.Margin().Left - siteX) > 0.5) pill.Margin({siteX, 0, 0, 0});
    if (std::abs(pill.Width() - (w + 2 * pad)) > 0.5 || std::isnan(pill.Width())) pill.Width(w + 2 * pad);
    // As tall as the buttons beside it (28 px in a 32 px row looked lower than them).
    {
        double h = 0;
        if (!buttons.empty()) h = buttons[0].ActualHeight();
        else if (auto reload = FindByName(bar, L"ReloadButton")) h = reload.ActualHeight();
        if (h >= 20 && h <= 40 && std::abs(pill.Height() - h) > 0.5) pill.Height(h);
    }
    // Keep native buttons laid out together, with room for the site label.
    // Individual transforms passed XAML hit testing but clicks still failed.
    if (!buttons.empty()) {
        auto stack = trailing.try_as<muxc::StackPanel>();
        if (stack && b.spaced != stack) {
            RestoreArcWinSpacing(b);
            b.spaced = stack;
            b.nativeSpacing = SaveProp(stack, muxc::StackPanel::SpacingProperty());
            b.stackColumn = SaveProp(stack, muxc::Grid::ColumnProperty());
            b.stackSpan = SaveProp(stack, muxc::Grid::ColumnSpanProperty());
            b.stackAlignment = SaveProp(stack, mux::FrameworkElement::HorizontalAlignmentProperty());
            b.stackMargin = SaveProp(stack, mux::FrameworkElement::MarginProperty());
            b.siteGap = muxc::Border();
            b.siteGap.Name(L"diatweaksArcWinSiteGap");
            b.siteGap.IsHitTestVisible(false);
        }
        if (b.spaced) {
            auto kids = b.spaced.Children();
            uint32_t first, current;
            // Dia's order is ☆, (Personalize), Copy link, ⋯: Copy link is moved to the front for real (a
            // transform would look right, but Dia's own button actions use the layout positions).
            if (hasLeft) {
                uint32_t copyAt = 0;
                if (kids.IndexOf(copyLink, copyAt) && copyAt > 0) {
                    if (kids.IndexOf(b.siteGap, current)) kids.RemoveAt(current);
                    kids.IndexOf(copyLink, copyAt);
                    if (!b.reordered.get()) b.reordered = winrt::make_weak<mux::UIElement>(copyLink), b.reorderedFrom = copyAt;
                    kids.Move(copyAt, 0);
                }
            }
            // The site's gap: right after Copy link, or (without it) before the first button.
            auto anchor = hasLeft ? copyLink : buttons[0];
            bool present = kids.IndexOf(b.siteGap, current);
            if (kids.IndexOf(anchor, first) &&
                (!present || (hasLeft ? current != first + 1 : current + 1 != first))) {
                if (present) kids.RemoveAt(current);
                if (kids.IndexOf(anchor, first)) kids.InsertAt(first + (hasLeft ? 1 : 0), b.siteGap);
            }
            if (b.spaced.Spacing() != gap) b.spaced.Spacing(gap);
            if (b.siteGap.Width() != w + 2 * pad) b.siteGap.Width(w + 2 * pad);
            if (auto parent = muxm::VisualTreeHelper::GetParent(b.spaced).try_as<muxc::Grid>()) {
                // Keep Dia's buttons at their actual layout positions. A render transform looks right
                // and passes XAML hit testing, but Dia's native button actions use the old positions.
                if (muxc::Grid::GetColumn(b.spaced) != 0) muxc::Grid::SetColumn(b.spaced, 0);
                int span = (std::max)(1, (int)parent.ColumnDefinitions().Size());
                if (muxc::Grid::GetColumnSpan(b.spaced) != span) muxc::Grid::SetColumnSpan(b.spaced, span);
                if (b.spaced.HorizontalAlignment() != mux::HorizontalAlignment::Left)
                    b.spaced.HorizontalAlignment(mux::HorizontalAlignment::Left);
                double parentX = parent.TransformToVisual(bar).TransformPoint({0, 0}).X;
                auto margin = b.spaced.Margin();
                // The stack lands a little right of its margin (2 px: Dia's grid pads it), which put the
                // buttons 2 px off the site pill: measured from the last layout and taken off.
                double inner = b.spaced.TransformToVisual(bar).TransformPoint({0, 0}).X - parentX - margin.Left;
                inner = std::abs(inner) <= 8 ? std::round(inner) : 0;  // (0: not laid out yet)
                double left = (std::max)(0.0, x - parentX - inner);
                if (std::abs(margin.Left - left) > 0.5 || margin.Right != 0)
                    b.spaced.Margin({left, margin.Top, 0, margin.Bottom});
                bool tracked = false;
                for (auto& [element, transform] : b.moved) tracked |= element.get() == b.spaced;
                if (!tracked) b.moved.push_back({winrt::make_weak(b.spaced.as<mux::FrameworkElement>()), b.spaced.RenderTransform()});
            }
        }
    } else {
        PutBackArcWinButtons(b);
    }
    // Arc's group is only as wide as its buttons and site: the rest of Dia's (full-width) field is cut
    // away, so hovering or clicking beside the group does nothing.
    if (host && shown) {
        if (b.clipped != host) {
            PutBack(b.fieldClip);
            b.clipped = host;
            b.fieldClip = SaveProp(host, mux::UIElement::ClipProperty());
            host.Clip(muxm::RectangleGeometry());
        }
        if (auto clip = host.Clip()) {
            double hx = host.TransformToVisual(bar).TransformPoint({0, 0}).X;
            double left = x - hx - 2, right = left + group + 4;
            double top = 0, bottom = host.ActualHeight();
            if (trailing && trailing.ActualHeight() > 0) {
                auto at = trailing.TransformToVisual(host).TransformPoint({0, 0});
                left = (std::min)(left, (double)at.X);
                right = (std::max)(right, (double)at.X + trailing.ActualWidth());
                top = (std::min)(top, (double)at.Y);
                bottom = (std::max)(bottom, (double)at.Y + trailing.ActualHeight());
            }
            winrt::Windows::Foundation::Rect r{(float)left, (float)top, (float)(right - left), (float)(bottom - top)};
            auto cur = clip.Rect();
            if (std::abs(cur.X - r.X) > 0.5 || std::abs(cur.Y - r.Y) > 0.5 ||
                std::abs(cur.Width - r.Width) > 0.5 || std::abs(cur.Height - r.Height) > 0.5)
                clip.Rect(r);
        }
    }
    if (trailing) {
        if (b.trailingHit != trailing) {
            RestoreArcWinTrailing(b);
            b.trailingHit = trailing;
            b.trailingHitSaved = SaveProp(trailing, mux::UIElement::IsHitTestVisibleProperty());
            b.trailingOpacity = SaveProp(trailing, mux::UIElement::OpacityProperty());
            // Dia's hover state can disable this stack again between layout and the click.
            b.trailingHitToken = trailing.RegisterPropertyChangedCallback(mux::UIElement::IsHitTestVisibleProperty(),
                [](mux::DependencyObject const& o, auto&&) {
                    auto u = o.as<mux::UIElement>();
                    if (!u.IsHitTestVisible()) u.IsHitTestVisible(true);
                });
            b.trailingOpacityToken = trailing.RegisterPropertyChangedCallback(mux::UIElement::OpacityProperty(),
                [](mux::DependencyObject const& o, auto&&) {
                    auto u = o.as<mux::UIElement>();
                    if (u.Opacity() != 1) u.Opacity(1);
                });
        }
        if (trailing.Opacity() != 1) trailing.Opacity(1);
        if (!trailing.IsHitTestVisible()) trailing.IsHitTestVisible(true);
    }
    static thread_local muxm::Brush clear = muxm::SolidColorBrush(Rgba(0, 0, 0, 0));
    auto fill = b.hover && empty ? BrushRes(L"SubtleFillColorTertiaryBrush", Rgba(0xff, 0xff, 0xff, 0x0a))
                : b.hover || empty ? BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(0xff, 0xff, 0xff, 0x0f))
                                   : clear;
    if (pill.Background() != fill) pill.Background(fill);
}

static HWND TopWindowFor(const mux::XamlRoot& root);

static void BuildArcWin(ArcWinBar& b, const muxc::Grid& group) {
    // The strip: [toggle back forward reload] [address field] [page buttons], over the selected tab's toolbar
    // (put in it by PlaceArcWinStrip, once there is one).
    muxc::Grid bar;
    bar.Name(L"diatweaksArcWinStrip");
    for (auto w : {mux::GridLengthHelper::Auto(), mux::GridLengthHelper::FromValueAndType(1, mux::GridUnitType::Star),
                   mux::GridLengthHelper::Auto()}) {
        muxc::ColumnDefinition cd;
        cd.Width(w);
        bar.ColumnDefinitions().Append(cd);
    }
    muxc::StackPanel left, right;
    muxc::Grid center;
    for (auto p : {left, right}) {
        p.Orientation(muxc::Orientation::Horizontal);
        p.VerticalAlignment(mux::VerticalAlignment::Center);
    }
    left.Name(L"diatweaksArcWinLeft");
    right.Name(L"diatweaksArcWinRight");
    center.Name(L"diatweaksArcWinCenter");
    center.VerticalAlignment(mux::VerticalAlignment::Center);  // Dia's field at its own height, centered
    muxc::Grid::SetColumn(center, 1);
    muxc::Grid::SetColumn(right, 2);
    bar.Children().Append(left);
    bar.Children().Append(center);
    bar.Children().Append(right);
    muxc::Canvas::SetZIndex(bar, 100);
    b.group = winrt::make_weak(group);
    b.toolbar = winrt::make_weak(bar);
    b.hold = bar;
    b.st.paging = winrt::make_weak(group);
    b.st.bar = winrt::make_weak(bar);
    b.st.left = winrt::make_weak(left.as<muxc::Panel>());
    b.st.right = winrt::make_weak(left.as<muxc::Panel>());  // back / forward / reload follow the toggle
    b.st.url = winrt::make_weak(center.as<muxc::Panel>());
    int cols = 3, rows = 1;
    muxc::Border pill;
    pill.Name(L"diatweaksArcWinPill");
    pill.IsHitTestVisible(false);
    pill.Height(28);
    pill.CornerRadius({6, 6, 6, 6});
    pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
    pill.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::TextBlock label;
    label.Name(L"diatweaksArcWinLabel");
    label.IsHitTestVisible(false);
    label.FontSize(12);
    label.FontFamily(muxm::FontFamily(L"Segoe UI Variable Text, Segoe UI"));
    label.TextTrimming(mux::TextTrimming::CharacterEllipsis);
    label.TextWrapping(mux::TextWrapping::NoWrap);
    label.HorizontalAlignment(mux::HorizontalAlignment::Left);
    label.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Canvas::SetZIndex(pill, 2);  // over Dia's field: the site's own button
    muxc::Canvas::SetZIndex(label, 3);
    for (mux::FrameworkElement el : {pill.as<mux::FrameworkElement>(), label.as<mux::FrameworkElement>()}) {
        muxc::Grid::SetColumnSpan(el, cols);
        muxc::Grid::SetRowSpan(el, rows);
        bar.Children().Append(el);
    }
    b.pill = winrt::make_weak(pill);
    b.label = label;
    // The empty-tab pill: hover and click (opens the command bar, as Ctrl+L does).
    auto onPill = [](wf::IInspectable const& sender, bool on) {
        auto p = sender.try_as<muxc::Border>();
        for (auto& [h, x] : t_arcWin)
            if (x.pill.get() == p) x.hover = on;
        LayoutArcWinSafe([p](const ArcWinBar& x) { return x.pill.get() == p; });
    };
    pill.PointerEntered([onPill](wf::IInspectable const& s, auto&&) { onPill(s, true); });
    pill.PointerExited([onPill](wf::IInspectable const& s, auto&&) { onPill(s, false); });
    pill.Tapped([](auto&&, auto&&) { OpenCommandBar(); });
    bar.SizeChanged([](wf::IInspectable const& sender, auto&&) {
        auto g = sender.try_as<muxc::Grid>();
        LayoutArcWinSafe([g](const ArcWinBar& x) { return x.toolbar.get() == g; });
    });
}

// --- The sidebar toggle: Dia's own (only Dia's own buttons take clicks inside Dia's window-drag areas,
// so it's moved, not copied). With the sidebar open it sits in the sidebar header right after Dia's
// logo, as in Arc; with the sidebar closed, at the left of the strip, before back / forward / reload.
struct ArcWinHeader {
    winrt::weak_ref<muxc::Grid> header;        // Dia's WindowDragHeader
    winrt::weak_ref<muxc::StackPanel> panel;   // ours, after the logo: holds the toggle
    // Dia's profile name (HeaderContentHost, with more than one profile), moved past the toggle: Dia's margin.
    winrt::weak_ref<mux::FrameworkElement> name;
    mux::Thickness nameMargin{};
};
static thread_local std::vector<ArcWinHeader> t_arcWinHeaders;

static void PutBackArcWinHeaders() {
    for (auto& s : t_arcWinHeaders) {
        auto header = s.header.get();
        auto panel = s.panel.get();
        if (auto name = s.name.get()) name.Margin(s.nameMargin);
        s.name = nullptr;
        if (!header || !panel) continue;
        uint32_t i;
        if (header.Children().IndexOf(panel, i)) header.Children().RemoveAt(i);
    }
    t_arcWinHeaders.clear();
}

static void UpdateArcWinHeaders() {
    for (auto h : FindNodes(L"WindowDragHeader")) {
        auto header = Obj<muxc::Grid>(h);
        if (!header) continue;
        auto logo = FindByName(header, L"AppMenuButton");
        if (!logo) continue;
        ArcWinHeader* s = nullptr;
        for (auto& x : t_arcWinHeaders)
            if (x.header.get() == header) s = &x;
        if (!s) {
            muxc::StackPanel p;
            p.Name(L"diatweaksArcWinHeaderLeft");
            p.Orientation(muxc::Orientation::Horizontal);
            p.HorizontalAlignment(mux::HorizontalAlignment::Left);
            p.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(p, 0);
            muxc::Grid::SetColumnSpan(p, (std::max)(1, (int)header.ColumnDefinitions().Size()));
            muxc::Grid::SetRow(p, muxc::Grid::GetRow(logo));
            header.Children().Append(p);
            t_arcWinHeaders.push_back({winrt::make_weak(header), winrt::make_weak(p)});
            s = &t_arcWinHeaders.back();
        }
        auto panel = s->panel.get();
        if (!panel) continue;
        // Right after the logo (Dia draws it 8.8 px in, 32 px wide).
        double x = 40;
        try {
            if (logo.ActualWidth() > 0) x = logo.TransformToVisual(header).TransformPoint({0, 0}).X + logo.ActualWidth();
        } catch (...) {
        }
        if (std::abs(panel.Margin().Left - x) > 0.5) panel.Margin({x, 0, 0, 0});
        // With more than one profile Dia shows its name in the header's middle column, which starts
        // where the toggle now sits: move the name past the toggle (as the Arc sidebar header does).
        auto name = FindByName(header, L"HeaderContentHost");
        if (name && s->name.get() != name) {
            if (auto old = s->name.get()) old.Margin(s->nameMargin);
            s->name = winrt::make_weak(name);
            s->nameMargin = name.Margin();
        }
        if (name) {
            double colStart = 0;
            auto defs = header.ColumnDefinitions();
            int col = muxc::Grid::GetColumn(name);
            for (int i = 0; i < col && i < (int)defs.Size(); i++) colStart += defs.GetAt(i).ActualWidth();
            bool anyShown = false;
            for (auto const& c : panel.Children())
                if (c.Visibility() == mux::Visibility::Visible) anyShown = true;
            double end = anyShown && panel.ActualWidth() > 0 ? x + panel.ActualWidth() + 6 : 0;
            auto m = s->nameMargin;
            m.Left = (std::max)(m.Left, end - colStart);
            if (std::abs(name.Margin().Left - m.Left) > 0.5) name.Margin(m);
        }
    }
    t_arcWinHeaders.erase(std::remove_if(t_arcWinHeaders.begin(), t_arcWinHeaders.end(),
                                         [](const ArcWinHeader& x) { return !x.header.get() || !x.panel.get(); }),
                          t_arcWinHeaders.end());
    // Each window's toggle (moved into its strip with the tab's other controls): to the header while the
    // sidebar is open there, else first in the strip.
    for (auto& [gh, b] : t_arcWin) {
        auto bar = b.toolbar.get();
        if (!bar) continue;
        mux::FrameworkElement toggle{nullptr};
        for (auto& m : b.st.moved)
            if (auto el = m.el.get().try_as<mux::FrameworkElement>(); el && el.Name() == L"SidebarToggleButton") toggle = el;
        if (!toggle) continue;
        muxc::Panel want = FindByName(bar, L"diatweaksArcWinLeft").try_as<muxc::Panel>();
        if (SidebarDocked(bar.XamlRoot()))
            for (auto& s : t_arcWinHeaders)
                if (auto p = s.panel.get(); p && p.XamlRoot() == bar.XamlRoot() && ShownOnScreen(p)) want = p;
        if (!want) continue;
        auto cur = muxm::VisualTreeHelper::GetParent(toggle).try_as<muxc::Panel>();
        if (cur == want) continue;
        if (cur) {
            uint32_t i;
            if (cur.Children().IndexOf(toggle, i)) cur.Children().RemoveAt(i);
        }
        want.Children().InsertAt(0, toggle);
    }
}

// The strip lives in the selected tab's own toolbar (NavigationBarContent), over the whole of it, and moves
// to the next tab's with the controls. In there the controls keep the toolbar's site palette and theme (Dia
// keeps them in the toolbar's resources), so the strip follows the site like Dia's toolbar, or takes the
// sidebar's colors with Toolbar in the title bar; and it goes wherever the toolbar goes (up in the title bar).
static void PlaceArcWinStrip(ArcWinBar& b) {
    auto bar = b.toolbar.get();
    auto holder = b.st.source.get().try_as<muxc::Grid>();
    if (!bar || !holder) return;
    uint32_t i;
    if (b.in.get() != holder || !holder.Children().IndexOf(bar, i)) {
        Detach(bar, b.in.get());
        muxc::Grid::SetRow(bar, 0);
        muxc::Grid::SetColumn(bar, 0);
        muxc::Grid::SetRowSpan(bar, (std::max)(1, (int)holder.RowDefinitions().Size()));
        muxc::Grid::SetColumnSpan(bar, (std::max)(1, (int)holder.ColumnDefinitions().Size()));
        holder.Children().Append(bar);
        b.in = winrt::make_weak(holder.as<muxc::Panel>());
    }
}

static void ArcWinOff(ArcWinBar& b) {
    PutBackArcWin(b);
    ReturnMoved(b.st);
    if (auto bar = b.toolbar.get()) Detach(bar, b.in.get());  // (in a tab's toolbar: PlaceArcWinStrip)
    b.in = nullptr;
    b.hold = nullptr;
}

// The pill lights up only while the pointer is over the site itself, not over ☆ / ⋯ beside it (Dia's
// field, which gets the pointer events, spans all three).
static bool OverPill(const muxc::Border& pill, mux::Input::PointerRoutedEventArgs const& e) {
    if (!pill || pill.Visibility() != mux::Visibility::Visible) return false;
    auto p = e.GetCurrentPoint(pill).Position();
    return p.X >= 0 && p.Y >= 0 && p.X < pill.ActualWidth() && p.Y < pill.ActualHeight();
}

static void HookArcWinHover(const mux::FrameworkElement& host) {
    static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> hooked;
    if (!host) return;
    for (auto& w : hooked) if (w.get() == host) return;
    hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
    hooked.push_back(winrt::make_weak(host));
    auto update = [](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e, bool left) {
        auto host = sender.try_as<mux::FrameworkElement>();
        for (auto& [h, x] : t_arcWin) {
            auto source = x.st.source.get();
            if (!source || FindByName(source, L"AssistantBarHost") != host) continue;
            bool on = !left && OverPill(x.pill.get(), e);
            if (on != x.hover) {
                x.hover = on;
                auto strip = x.toolbar.get();
                LayoutArcWinSafe([strip](const ArcWinBar& b) { return b.toolbar.get() == strip; });
            }
            return;
        }
    };
    host.PointerEntered([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, false); });
    host.PointerMoved([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, false); });
    host.PointerExited([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, true); });
}

static bool InBounds(const mux::FrameworkElement& el, mux::Input::PointerRoutedEventArgs const& e) {
    if (!el || el.Visibility() != mux::Visibility::Visible) return false;
    auto p = e.GetCurrentPoint(el).Position();
    return p.X >= 0 && p.Y >= 0 && p.X < el.ActualWidth() && p.Y < el.ActualHeight();
}

static void TrackArcPointer(const mux::FrameworkElement& el) {
    static thread_local std::set<void*> hooked;
    auto xr = el ? el.XamlRoot() : nullptr;
    auto content = xr ? xr.Content() : nullptr;
    if (!content || !hooked.insert(winrt::get_abi(content)).second) return;
    content.AddHandler(
        mux::UIElement::PointerMovedEvent(),
        winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e) {
            auto root = sender.try_as<mux::UIElement>();
            auto xr = root ? root.XamlRoot() : nullptr;
            if (!xr) return;
            try {
                for (auto& [h, st] : t_arc) {
                    auto u = st.url.get().try_as<mux::FrameworkElement>();
                    if (!u || u.XamlRoot() != xr) continue;
                    bool in = InBounds(u, e);
                    if (in != st.hover) st.hover = in, UpdateArcTrailing(st, true), UpdateArcLabel(st);
                }
                for (auto& [h, x] : t_arcWin) {
                    auto pill = x.pill.get();
                    if (!pill || pill.XamlRoot() != xr) continue;
                    bool in = InBounds(pill, e);
                    if (in != x.hover) {
                        x.hover = in;
                        LayoutArcWinSafe([pill](const ArcWinBar& b) { return b.pill.get() == pill; });
                    }
                }
            } catch (...) {
            }
        })),
        true);
}

static bool NewTabRelayActive();

// Tabs' own toolbars other than the one under the strip: Dia shows a new tab's toolbar the moment it
// makes the tab; it stays invisible, so the strip is all you see. (Not in split view: the other panes
// keep theirs.) (toolbar, Dia's opacity)
static thread_local std::vector<std::pair<winrt::weak_ref<mux::UIElement>, double>> t_arcWinHiddenBars;

static void ShowArcWinBar(const mux::UIElement& el) {
    for (auto it = t_arcWinHiddenBars.begin(); it != t_arcWinHiddenBars.end(); ++it)
        if (it->first.get() == el) {
            el.Opacity(it->second);
            t_arcWinHiddenBars.erase(it);
            return;
        }
}

static void HideOtherArcWinBars() {
    bool split = Ui_State(L"split");
    for (auto h : FindNodes(L"NavigationBarContent")) {
        auto nb = Obj<mux::FrameworkElement>(h);
        if (!nb) continue;
        bool under = false;
        for (auto& [gh, b] : t_arcWin)
            if (b.st.source.get() == nb) under = true;
        bool hide = ArcWindowsOn() && !split && !under && ShownOnScreen(nb);
        bool hidden = false;
        for (auto& [w, o] : t_arcWinHiddenBars)
            if (w.get() == nb) hidden = true;
        if (hide && !hidden) t_arcWinHiddenBars.push_back({winrt::make_weak(nb.as<mux::UIElement>()), nb.Opacity()}), nb.Opacity(0);
        else if (!hide && hidden) ShowArcWinBar(nb);
    }
    t_arcWinHiddenBars.erase(std::remove_if(t_arcWinHiddenBars.begin(), t_arcWinHiddenBars.end(),
                                            [](auto& x) { return !x.first.get(); }),
                             t_arcWinHiddenBars.end());
}

static void UpdateArcWindows() {
    if (!ArcWindowsOn()) {
        if (t_arcWin.empty() && t_arcWinHeaders.empty() && t_arcWinHiddenBars.empty()) return;
        for (auto& [w, o] : t_arcWinHiddenBars)
            if (auto el = w.get()) el.Opacity(o);
        t_arcWinHiddenBars.clear();
        for (auto& [h, b] : t_arcWin) ArcWinOff(b);
        t_arcWin.clear();
        PutBackArcWinHeaders();
        Log("Arc (Windows) URL bar: off");
        return;
    }
    for (auto h : FindNodes(L"ContentGroup")) {
        auto group = Obj<muxc::Grid>(h);
        if (!group) continue;
        auto it = t_arcWin.find(h);
        if (it == t_arcWin.end() || !it->second.toolbar.get()) {
            if (t_arcWin.empty()) Log("Arc (Windows) URL bar: on");
            BuildArcWin(t_arcWin[h], group);
            it = t_arcWin.find(h);
        }
        auto& b = it->second;
        auto bar = b.toolbar.get();
        if (!bar) continue;
        // A tab (or split pane) was selected: the last one gets its controls back and this one's move
        // in, before the frame is drawn, so the strip itself never changes. While Ctrl+T's bar is opening
        // a URL in a new tab (Floating new tab bar), the strip keeps the current tab's controls until the
        // new tab has left its New Tab page: as in Arc, only the address then changes.
        if (!NewTabRelayActive()) AdoptActiveTab(b.st, false);
        SyncMovedToggle(b.st);
        if (b.st.swapped) {
            b.st.swapped = false;
            auto right = FindByName(bar, L"diatweaksArcWinRight").try_as<muxc::Panel>();
            auto src = b.st.source.get();
            if (auto ext = src ? FindByName(src, L"PinnedExtensionsHost") : nullptr; ext && right)
                if (auto stack = muxm::VisualTreeHelper::GetParent(ext).try_as<mux::FrameworkElement>())
                    MoveInto(b.st, stack, right, stack.Margin(), mux::HorizontalAlignment::Right);
            HookArcWinHover(src ? FindByName(src, L"AssistantBarHost") : nullptr);
            PlaceArcWinStrip(b);
            bar.UpdateLayout();
        }
        PlaceArcWinStrip(b);
        auto host = FindByName(bar, L"AssistantBarHost");
        if (auto pill = b.pill.get()) {
            TrackArcPointer(pill);
            if (b.hover && PointerLeftWindow(pill)) b.hover = false;  // events can miss a leave
        } else
            b.hover = false;
        LayoutArcWin(b);
    }
    for (auto it = t_arcWin.begin(); it != t_arcWin.end();)
        if (it->second.group.get()) ++it;
        else { ArcWinOff(it->second); it = t_arcWin.erase(it); }
    HideOtherArcWinBars();
    UpdateArcWinHeaders();
}

// Return the old mode's controls and bindings before the new mode borrows them.
// Otherwise Sidebar can save Centered's empty text clip as Dia's original value.
static void UpdateCaptionTrim();
static void UpdateAddressBars() {
    if (Engine_TweakOn(L"arcUrlBar") || !ToolbarSidebar()) {
        RestoreAllDefaultTrailing();
        for (auto& [id, state] : t_fieldHover) state.over = false;
    }
    if (Engine_TweakOn(L"arcUrlBar")) RestoreAddressFieldButtons();
    if (!ArcWindowsOn()) UpdateArcWindows();
    UpdateArcBar();
    if (ArcWindowsOn()) UpdateArcWindows();
    UpdateCaptionTrim();  // moved buttons must take clicks at their new positions before the first frame
}

// ---------------------------------------------------------------- Arc: New Tab page = the command bar
// In Arc mode Dia's New Tab page (Ctrl+T) shows only its box, sized and placed exactly like the centered
// Ctrl+L command bar; the logo effect, cards and promo text are hidden (they're also what made it lag).
// The box is Dia's own, so typing and one Enter open the URL right in that new tab.

struct StartPageState {
    winrt::weak_ref<mux::FrameworkElement> box;
    mux::Thickness margin{};
    mux::VerticalAlignment valign{};
    double width = 0, maxWidth = 0;
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, mux::Visibility>> hidden;
};
static thread_local std::vector<StartPageState> t_start;

static void RestoreStartPages() {
    for (auto& st : t_start) {
        if (auto b = st.box.get()) {
            b.Margin(st.margin);
            b.VerticalAlignment(st.valign);
            b.Width(st.width);
            b.MaxWidth(st.maxWidth);
        }
        for (auto& [w, v] : st.hidden)
            if (auto e = w.get()) e.Visibility(v);
    }
    t_start.clear();
}

static void StyleStartPages() {
    // Dia's New Tab page is left exactly as Dia draws it (restyling it broke it); this only undoes any
    // earlier restyle.
    if (true) {
        RestoreStartPages();
        return;
    }
    for (auto vh : FindNodes(L"VariantHost")) {
        auto host = Obj<mux::FrameworkElement>(vh);
        if (!host || !ShownOnScreen(host)) continue;
        auto box = FindByName(host, L"CommandBarContainerRoot");
        if (!box) continue;
        auto page = muxm::VisualTreeHelper::GetParent(box).try_as<muxc::Panel>();
        if (!page) continue;
        StartPageState* st = nullptr;
        for (auto& x : t_start)
            if (x.box.get() == box) st = &x;
        if (!st) {
            StartPageState n;
            n.box = winrt::make_weak(box);
            n.margin = box.Margin();
            n.valign = box.VerticalAlignment();
            n.width = box.Width();
            n.maxWidth = box.MaxWidth();
            t_start.push_back(n);
            st = &t_start.back();
        }
        // Everything on the page except the box goes.
        for (auto const& c : page.Children()) {
            if (c == box || c.Visibility() != mux::Visibility::Visible) continue;
            st->hidden.push_back({winrt::make_weak(c), c.Visibility()});
            c.Visibility(mux::Visibility::Collapsed);
        }
        // Same size and spot as the centered Ctrl+L command bar.
        auto root = host.XamlRoot();
        if (!root) continue;  // (a window being made or closed: calling through null would crash)
        double winW = root.Size().Width, winH = root.Size().Height;
        double width = (std::min)(kCenteredWidth, winW - 64);
        double pageTop = page.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;
        double top = (std::max)(48.0, winH * 0.2) - pageTop;
        if (box.VerticalAlignment() != mux::VerticalAlignment::Top) box.VerticalAlignment(mux::VerticalAlignment::Top);
        if (box.Width() != width) box.Width(width), box.MaxWidth(width);
        auto m = box.Margin();
        if (std::abs(m.Top - top) > 0.5 || m.Bottom != 0) box.Margin({m.Left, top, m.Right, 0});
    }
    t_start.erase(std::remove_if(t_start.begin(), t_start.end(), [](const StartPageState& x) { return !x.box.get(); }),
                  t_start.end());
}

// ---------------------------------------------------------------- Still New Tab background
// Dia's New Tab page draws its moving background glow/effect in the page's first layer, an empty
// ContentControl under the logo and the bar (the effect is a composition visual inside it). That layer is
// collapsed; the page's own background color, the logo and the bar stay.
struct HiddenLayer {
    winrt::weak_ref<mux::UIElement> el;
    mux::Visibility vis;
};
static thread_local std::vector<HiddenLayer> t_newTabEffects;
static thread_local bool t_newTabEffectPending = false;
static thread_local winrt::event_token t_newTabEffectToken{};

static bool InPopover(mux::DependencyObject d) {
    for (; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") return true;
    return false;
}

static void UpdateNewTabEffect() {
    if (!Engine_TweakOn(L"stillNewTab")) {
        for (auto& x : t_newTabEffects)
            if (auto e = x.el.get()) e.Visibility(x.vis);
        t_newTabEffects.clear();
        return;
    }
    t_newTabEffects.erase(std::remove_if(t_newTabEffects.begin(), t_newTabEffects.end(),
                                         [](const HiddenLayer& x) { return !x.el.get(); }),
                          t_newTabEffects.end());
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || InPopover(bar)) continue;
        auto page = muxm::VisualTreeHelper::GetParent(bar).try_as<muxc::Panel>();
        if (!page) continue;
        for (auto const& c : page.Children()) {
            if (c == bar) break;
            auto cc = c.try_as<muxc::ContentControl>();
            if (!cc) continue;  // (a backdrop Canvas isn't the moving background)
            bool known = std::any_of(t_newTabEffects.begin(), t_newTabEffects.end(),
                                     [&](const HiddenLayer& x) { return x.el.get() == c; });
            if (!known) {
                t_newTabEffects.push_back({winrt::make_weak(c), c.Visibility()});
                Log("still new tab: hid background layer %.0fx%.0f", cc.ActualWidth(), cc.ActualHeight());
            }
            if (c.Visibility() != mux::Visibility::Collapsed) c.Visibility(mux::Visibility::Collapsed);
            break;  // only the first layer
        }
    }
}

static void ScheduleNewTabEffect() {
    if (t_newTabEffectPending || !Engine_TweakOn(L"stillNewTab")) return;
    t_newTabEffectPending = true;
    t_newTabEffectToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_newTabEffectToken);
        t_newTabEffectPending = false;
        try {
            UpdateNewTabEffect();
        } catch (...) {
        }
    });
}

// ---------------------------------------------------------------- Arc: Ctrl+T = empty command bar
// In Arc mode Ctrl+T doesn't build a New Tab page. It opens the same command bar as Ctrl+L, emptied;
// Enter in it becomes Dia's Alt+Enter (open in a new tab). Esc just closes it, nothing is created.

static thread_local bool t_newTabMode = false;
static bool InNewTabMode() { return t_newTabMode; }
// Read by the key hook, on its own thread (see ArcKeyHook):
static std::atomic<bool> g_arcPassCtrlT{false};     // let our own Ctrl+T through to Dia once
static std::atomic<bool> g_arcEnterSubmits{false};  // new-tab mode, its box focused: Enter opens a new tab
static thread_local std::wstring t_pendingQuery;  // text to submit in the new tab
static thread_local winrt::event_token t_submitToken{};
// The relay's steps, timed in ms (not frames: a frame is 4 ms on a 240 Hz screen and 17 ms on 60 Hz,
// and none are drawn while Dia is busy).
enum class Relay { WaitBox, WaitText, Verify };
static thread_local Relay t_relayStep = Relay::WaitBox;
static thread_local double t_relayDeadline = 0;  // give up after this
static thread_local double t_relayAt = 0;        // when the text showed up / Enter was last pressed
static thread_local int t_enterTries = 0;
static thread_local std::wstring t_typedQuery;  // what we typed, to know when Dia has it
static thread_local winrt::weak_ref<muxc::RichEditBox> t_relayBox;  // the new tab's box we typed into
static thread_local winrt::weak_ref<mux::UIElement> t_hiddenPage;  // the New Tab page, hidden during the relay
static thread_local int t_unhideFrames = 0;
static thread_local winrt::event_token t_unhideToken{};

// Shows the New Tab page again once the new tab has moved on to the URL (or after ~3 s).
static thread_local std::wstring t_relayText;  // what the relay is opening (for the strip's address)
// From Enter in the bar until the new tab has left its New Tab page (or the relay gave up).
static bool NewTabRelayActive() { return !t_relayText.empty() || t_submitToken.value != 0 || t_hiddenPage.get() != nullptr; }
static std::wstring RelayText() { return t_relayText; }

static void UnhidePageLater() {
    t_unhideFrames = 180;
    if (t_unhideToken) return;
    t_unhideToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        auto page = t_hiddenPage.get();
        bool gone = !page || !page.try_as<mux::FrameworkElement>() || !ShownOnScreen(page.as<mux::FrameworkElement>());
        if (gone || --t_unhideFrames <= 0) {
            if (page) page.Opacity(1);
            t_hiddenPage = nullptr;
            muxm::CompositionTarget::Rendering(t_unhideToken);
            t_unhideToken = {};
            t_relayText.clear();  // the new tab has its page: the strip takes its controls now
            ScheduleArcAdopt();
        }
    });
}
static thread_local int t_clearFrames = 0;
static thread_local winrt::event_token t_clearToken{};
static HWND g_arcMsgWnd = nullptr;
static const UINT WM_ARC_CTRL_T = WM_APP + 0x3b1, WM_ARC_ENTER = WM_APP + 0x3b2;

static mux::FrameworkElement FocusedQueryBox() {
    for (auto h : FindNodes(L"QueryTextBox")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe || !fe.XamlRoot()) continue;
        auto f = mux::Input::FocusManager::GetFocusedElement(fe.XamlRoot()).try_as<mux::FrameworkElement>();
        if (!f || f != fe) continue;
        // Only the command bar popover's box (Dia's New Tab page has its own box with the same name).
        for (mux::DependencyObject d = fe; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") return fe;
    }
    return nullptr;
}

static void SendKeys(std::initializer_list<std::pair<WORD, bool>> keys) {  // (vk, down)
    std::vector<INPUT> in;
    for (auto& [vk, down] : keys) {
        INPUT i{};
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = vk;
        i.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        in.push_back(i);
    }
    SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}

static void StartNewTabMode() {
    t_newTabMode = true;
    // Ctrl is usually still held from Ctrl+T, so only L needs pressing; otherwise press Ctrl+L.
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) SendKeys({{'L', true}, {'L', false}});
    else SendKeys({{VK_CONTROL, true}, {'L', true}, {'L', false}, {VK_CONTROL, false}});
    // Empty the box as soon as the command bar has focus (a few frames later).
    t_clearFrames = 60;
    if (t_clearToken) return;
    t_clearToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        bool done = --t_clearFrames <= 0;
        if (auto q = FocusedQueryBox()) {
            if (auto reb = q.try_as<muxc::RichEditBox>()) reb.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, L"");
            g_arcEnterSubmits = t_newTabMode;
            done = true;
        }
        if (done) {
            muxm::CompositionTarget::Rendering(t_clearToken);
            t_clearToken = {};
        }
    });
}

// The New Tab page's own box, once it has focus (never the command bar popover's box).
static muxc::RichEditBox FocusedNewTabBox() {
    for (auto h : FindNodes(L"QueryTextBox")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe || !fe.XamlRoot()) continue;
        auto f = mux::Input::FocusManager::GetFocusedElement(fe.XamlRoot()).try_as<mux::FrameworkElement>();
        if (!f || f != fe) continue;
        bool inPopover = false;
        for (mux::DependencyObject d = fe; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") inPopover = true;
        if (!inPopover) return fe.try_as<muxc::RichEditBox>();
    }
    return nullptr;
}

static void OpenTextInNewTab(const std::wstring& text);

// Enter in the Ctrl+T bar: take what's typed (with Dia's autocomplete), close the bar, open a real new
// tab, and submit the text in that tab's box. The current tab is never touched.
static void SubmitInNewTab() {
    auto q = FocusedQueryBox().try_as<muxc::RichEditBox>();
    if (!q) return;
    winrt::hstring raw;
    q.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    std::wstring text(raw);
    while (!text.empty() && iswspace(text.back())) text.pop_back();
    t_newTabMode = false;
    g_arcEnterSubmits = false;
    SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
    if (text.empty()) return;
    OpenTextInNewTab(text);
}

// Opens a real new tab and submits the text in its box (also used by Peek's "open as tab").
static void OpenTextInNewTab(const std::wstring& text) {
    t_pendingQuery = text;
    t_relayText = text;
    if (ArcWindowsOn()) LayoutArcWinSafe([](const ArcWinBar&) { return true; });  // the new address, now
    g_arcPassCtrlT = true;
    bool ctrlHeld = GetAsyncKeyState(VK_CONTROL) & 0x8000;
    if (ctrlHeld) SendKeys({{'T', true}, {'T', false}});
    else SendKeys({{VK_CONTROL, true}, {'T', true}, {'T', false}, {VK_CONTROL, false}});
    // Wait for the new tab's box to take focus, then fill it and press Enter.
    t_relayStep = Relay::WaitBox;
    t_relayDeadline = NowMs() + 3000;
    if (t_submitToken) return;
    t_submitToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        double now = NowMs();
        bool done = now >= t_relayDeadline;
        // The box still holds what we typed (Dia may add autocomplete after it).
        auto holdsText = [](const muxc::RichEditBox& box) {
            winrt::hstring raw;
            box.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
            std::wstring cur(raw);
            while (!cur.empty() && iswspace(cur.back())) cur.pop_back();
            return !t_typedQuery.empty() && cur.rfind(t_typedQuery, 0) == 0;
        };
        if (t_relayStep == Relay::WaitBox) {
            if (auto box = FocusedNewTabBox(); box && !t_pendingQuery.empty()) {
                // Hide the New Tab page while this runs: you see the new tab go straight to the URL.
                for (mux::DependencyObject d = box; d; d = muxm::VisualTreeHelper::GetParent(d))
                    if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"VariantHost") {
                        fe.Opacity(0);
                        t_hiddenPage = winrt::make_weak(fe.as<mux::UIElement>());
                        break;
                    }
                // Type it as real input so Dia's own query logic sees it (setting the text directly doesn't).
                std::vector<INPUT> in;
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {  // Ctrl still held from Ctrl+T would turn letters into shortcuts
                    INPUT up{};
                    up.type = INPUT_KEYBOARD;
                    up.ki.wVk = VK_CONTROL;
                    up.ki.dwFlags = KEYEVENTF_KEYUP;
                    in.push_back(up);
                }
                for (wchar_t ch : t_pendingQuery) {
                    INPUT d{};
                    d.type = INPUT_KEYBOARD;
                    d.ki.wScan = ch;
                    d.ki.dwFlags = KEYEVENTF_UNICODE;
                    INPUT u = d;
                    u.ki.dwFlags |= KEYEVENTF_KEYUP;
                    in.push_back(d);
                    in.push_back(u);
                }
                SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
                t_typedQuery = t_pendingQuery;
                t_pendingQuery.clear();
                t_relayBox = winrt::make_weak(box);
                t_relayStep = Relay::WaitText;
                t_relayAt = 0;
                t_enterTries = 0;
                // Long text takes Dia a while to take in, one key at a time.
                t_relayDeadline = now + 3000 + 5.0 * t_typedQuery.size();
                done = false;
            }
        } else if (t_relayStep == Relay::WaitText) {
            // Enter only works once Dia's own query has the text, a moment after the box shows it: wait
            // for the box to hold what we typed, then a little more.
            auto box = t_relayBox.get();
            if (box && t_relayAt == 0 && holdsText(box)) t_relayAt = now;
            if ((t_relayAt != 0 && now - t_relayAt >= 120) || (done && box)) {
                SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});  // open it
                t_enterTries = 1;
                t_relayAt = now;
                t_relayStep = Relay::Verify;
                t_relayDeadline = now + 2500;
                done = false;
            }
        } else {  // Relay::Verify
            // Dia can still drop that Enter (its query not ready yet). The box keeping focus and our text
            // means the tab didn't go anywhere: press Enter again, a few times at most.
            auto box = t_relayBox.get();
            bool stuck = box && box == FocusedNewTabBox() && holdsText(box);
            if (!stuck) {
                done = true;
            } else if (now - t_relayAt >= 350 && t_enterTries < 4) {
                SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
                t_enterTries++;
                t_relayAt = now;
            } else if (done) {
            }
        }
        if (done) {
            muxm::CompositionTarget::Rendering(t_submitToken);
            t_submitToken = {};
            t_pendingQuery.clear();
            t_typedQuery.clear();
            t_relayBox = nullptr;
            g_arcPassCtrlT = false;
            if (t_hiddenPage.get() && !t_unhideToken) UnhidePageLater();  // never leave it hidden
            if (!t_hiddenPage.get() && !t_unhideToken) t_relayText.clear(), ScheduleArcAdopt();
        }
    });
}

void Ui_OpenInNewTab(const std::wstring& text) {
    try {
        if (!text.empty()) OpenTextInNewTab(text);
    } catch (...) {
    }
}

// ---------------------------------------------------------------- Arc-style address box ("lightbox")
// Ported from the old custom build (custom-tweaks: ui_newtab.cpp). With Address box style = Arc, Dia's own
// list under the address box is hidden and ours shows instead: the sites you visit most and your bookmarks,
// matched to what you type and ranked by how often and how lately you went there (suggest.cpp, off the UI
// thread). When what you type starts a site you use, that site comes first ("git" -> github.com); a search
// with your engine and Ask Dia are always listed. Tab switches between search and chat (Ask Dia).
// Up / Down move, Enter or a click opens the row: from
// the Ctrl+T bar in a new tab, else in the tab you're on. A site search shortcut ("yt") and Tab (or the whole
// shortcut and Space) search that site.
//
// The key hook runs on a thread of its own (llhook.h) and can't look at XAML: what it needs is kept in the
// atomics below by the UI thread (LbSyncFlags), and every key it takes is checked again here when its
// message arrives, and given back to Dia if the list has gone meanwhile.
namespace wss = winrt::Windows::Storage::Streams;
namespace muxmi = winrt::Microsoft::UI::Xaml::Media::Imaging;
namespace muxi = winrt::Microsoft::UI::Xaml::Input;

static std::atomic<bool> g_lbActive{false};    // our list is up, with rows, and its box has the focus
static std::atomic<bool> g_lbFocused{false};   // the box our list belongs to has the focus
static std::atomic<bool> g_lbInSite{false};    // site search mode
static std::atomic<bool> g_lbBoxEmpty{true};
static std::atomic<bool> g_lbShortcut{false}, g_lbShortcutExact{false};  // see t_lbShortcut
static std::atomic<bool> g_lbTypedIsFor{false};  // the rows are for what's typed now
static std::atomic<bool> g_lbChat{false};        // chat mode: Tab switches between it and search
static const UINT WM_LB_MOVE = WM_APP + 0x3b3, WM_LB_ENTER = WM_APP + 0x3b4, WM_LB_SITE = WM_APP + 0x3b5,
                  WM_LB_CHAT = WM_APP + 0x3b6;

static bool LightboxWanted() {
    return Engine_TweakValue(L"floatingBarStyle") == L"arc" &&
           (Engine_TweakOn(L"floatingNewTab") || Engine_TweakOn(L"arcUrlBar"));
}

static std::wstring BoxText(const muxc::RichEditBox& box) {
    winrt::hstring raw;
    box.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    std::wstring s(raw);
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

static void AfterFrames(int frames, std::function<void()> fn) {
    auto token = std::make_shared<winrt::event_token>();
    auto left = std::make_shared<int>(frames);
    *token = muxm::CompositionTarget::Rendering([token, left, fn](auto&&, auto&&) {
        if (--*left > 0) return;
        muxm::CompositionTarget::Rendering(*token);
        try {
            fn();
        } catch (...) {
        }
    });
}

// The command bar (Dia's address box) this popover shows now, or null for another popover (the site menu,
// ...). Dia shows each popover in the same layout, so a command bar it showed before can still be in there,
// hidden: only one on show counts.
static mux::FrameworkElement CommandBarIn(const mux::FrameworkElement& layout) {
    auto bar = FindVisual(layout, [](const mux::DependencyObject& d) {
                   auto fe = d.try_as<mux::FrameworkElement>();
                   return fe && fe.Name() == L"CommandBarContainerRoot";
               }).try_as<mux::FrameworkElement>();
    if (!bar) return nullptr;
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d)) {
        auto el = d.try_as<mux::UIElement>();
        if (el && el.Visibility() != mux::Visibility::Visible) return nullptr;
        if (auto cp = d.try_as<muxc::ContentPresenter>(); cp && cp.Name() == L"ContentHost") {
            auto content = cp.Content().try_as<mux::UIElement>();
            if (!content) continue;
            bool holds = false;
            for (mux::DependencyObject x = bar; x && x != cp && !holds; x = muxm::VisualTreeHelper::GetParent(x)) holds = x == content;
            if (!holds) return nullptr;
        }
    }
    return bar;
}

static muxc::RichEditBox FocusedLightboxBox() {
    auto f = FocusedQueryBox();
    return f ? f.try_as<muxc::RichEditBox>() : nullptr;
}

// Dia's suggestion list belonging to a query box (in the same command bar).
static muxc::ListView SuggestionsFor(const muxc::RichEditBox& box) {
    for (mux::DependencyObject d = box; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"CommandBarContainerRoot") {
            auto lv = FindVisual(fe, [](const mux::DependencyObject& x) {
                auto f = x.try_as<mux::FrameworkElement>();
                return f && f.Name() == L"SuggestionsListView";
            });
            return lv ? lv.try_as<muxc::ListView>() : nullptr;
        }
    return nullptr;
}

// Everything a suggestion row says (title, address, "Ask ..."), to find Dia's chat row.
static void RowTextOf(const mux::DependencyObject& d, std::wstring& s) {
    if (auto tb = d.try_as<muxc::TextBlock>(); tb && !tb.Text().empty()) {
        if (!s.empty()) s += L" | ";
        s += tb.Text();
    }
    for (int k = 0, n = muxm::VisualTreeHelper::GetChildrenCount(d); k < n; k++)
        RowTextOf(muxm::VisualTreeHelper::GetChild(d, k), s);
}
static std::wstring RowText(const muxc::ListView& list, int i) {
    std::wstring s;
    if (auto item = list.ContainerFromIndex(i)) RowTextOf(item, s);
    return s;
}

// Dia's own chat row ("Ask ...", "Chat ..."): what you typed is taken out first (Dia's search and history
// rows repeat it, and "how to ask for a raise" mustn't make its search row the chat row).
static bool IsChatRowText(std::wstring s, std::wstring typed) {
    CharLowerBuffW(s.data(), (DWORD)s.size());
    while (!typed.empty() && iswspace(typed.back())) typed.pop_back();
    CharLowerBuffW(typed.data(), (DWORD)typed.size());
    if (!typed.empty())
        for (size_t at = s.find(typed); at != std::wstring::npos; at = s.find(typed, at)) s.erase(at, typed.size());
    if (s.find_first_of(L"./") != std::wstring::npos) return false;  // a page ("Ask Ubuntu | askubuntu.com")
    for (auto w : {L"ask", L"chat"}) {
        size_t n = wcslen(w);
        for (size_t at = s.find(w); at != std::wstring::npos; at = s.find(w, at + 1)) {
            bool start = at == 0 || !iswalnum(s[at - 1]);
            bool end = at + n >= s.size() || !iswalnum(s[at + n]);
            if (start && end) return true;
        }
    }
    return false;
}

static thread_local bool t_lbShowDia = false;  // Dia's list given its room (still unseen) to find its chat row
static thread_local std::vector<Suggestion> t_lbItems;
static thread_local int t_lbSel = 0;
static thread_local std::wstring t_lbFor;  // the text the listed rows were found for
static thread_local winrt::weak_ref<muxc::StackPanel> t_lbPanel;
static thread_local winrt::weak_ref<muxc::RichEditBox> t_lbBox;
static thread_local std::vector<winrt::weak_ref<muxc::RichEditBox>> t_lbHooked;
static thread_local void* t_lbOpenLayout = nullptr;  // the popover showing, to notice it opening again
static std::atomic<unsigned> g_lbGen{0};             // newest query; older answers are dropped
static thread_local std::wstring t_lbPill;           // Dia's site search pill the rows were found with
static thread_local bool t_lbShortcut = false;       // what the rows were found for is a site search shortcut
static thread_local bool t_lbShortcutExact = false;  // and is the whole shortcut ("yt", not "youtube" for youtube.com)

// What you typed, without an inline completion Dia may have added after it (selected, up to the end).
static std::wstring TypedPart(const muxc::RichEditBox& box) {
    if (!box) return {};
    std::wstring s = BoxText(box);
    auto sel = box.Document().Selection();
    int a = sel.StartPosition(), b = sel.EndPosition();
    if (b > a && a >= 0 && a < (int)s.size() && b >= (int)s.size()) s.resize(a);
    return s;
}

static mux::FrameworkElement InputAreaOf(const mux::DependencyObject& from) {
    for (mux::DependencyObject d = from; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"QueryInputArea") return fe;
    return nullptr;
}

// The pill Dia puts in the box after a site search shortcut and Tab or Space ("YouTube"): its text, or empty.
static std::wstring PillLabel() {
    auto box = t_lbBox.get();
    auto area = box ? InputAreaOf(box) : nullptr;
    if (!area) return {};
    auto pill = FindByName(area, L"PillOverlay");
    if (!pill || pill.Visibility() != mux::Visibility::Visible) return {};
    std::wstring label;
    FindVisual(pill, [&](const mux::DependencyObject& d) {
        if (auto tb = d.try_as<muxc::TextBlock>())
            if (!tb.Text().empty() && tb.ActualWidth() > 0 && ShownOnScreen(tb))
                label += (label.empty() ? L"" : L" ") + std::wstring(tb.Text());
        return false;
    });
    return label;
}

// Site search mode, Arc's way: a shortcut ("yt") and Space or Tab, and what you type next searches that site.
// The shortcut leaves the box, the search icon becomes the site's and the box says "Search YouTube";
// Backspace in the empty box (or Esc) goes back to a plain search.
static thread_local SiteSearchInfo t_lbShortcutSite;                     // the site the typed shortcut names
static thread_local wss::IRandomAccessStream t_lbShortcutIcon{nullptr};  // and its icon
static thread_local SiteSearchInfo t_lbSite;                             // the mode's site (no keyword: off)
static thread_local wss::IRandomAccessStream t_lbSiteIcon{nullptr};
static thread_local std::wstring t_lbForSite;  // the mode's site the rows were found in
static thread_local winrt::weak_ref<muxc::RichEditBox> t_lbPlaceholderBox;
static thread_local winrt::hstring t_lbPlaceholder;  // the box's own, to put back

static bool InSiteMode() { return !t_lbSite.keyword.empty(); }

// Chat mode (Tab): one row, "Ask Dia" about what's typed; Enter starts the chat. Tab again (or Esc, or
// Backspace in the empty box) goes back to search.
static thread_local bool t_lbChat = false;
static thread_local bool t_lbForChat = false;  // the listed rows were found in chat mode

// Our list is up and the box has the focus: the keys that move and open are ours.
static bool LightboxActive() {
    auto panel = t_lbPanel.get();
    auto box = t_lbBox.get();
    return panel && box && !t_lbItems.empty() && panel.Visibility() == mux::Visibility::Visible && ShownOnScreen(panel) &&
           FocusedLightboxBox() == box;
}

// What the key hook goes by (see above). Called whenever any of it may have changed.
static void LbSyncFlags() {
    auto box = t_lbBox.get();
    bool focused = box && LightboxWanted() && FocusedLightboxBox() == box;
    g_lbFocused = focused;
    g_lbActive = focused && LightboxActive();
    g_lbInSite = InSiteMode();
    g_lbChat = t_lbChat;
    g_lbBoxEmpty = !box || BoxText(box).empty();
    g_lbShortcut = t_lbShortcut;
    g_lbShortcutExact = t_lbShortcutExact;
    g_lbTypedIsFor = box && TypedPart(box) == t_lbFor;
}

static void SiteModeIndicator() {
    auto box = t_lbBox.get();
    if (!box) return;
    auto area = InputAreaOf(box).try_as<muxc::Panel>();
    if (!area) return;
    auto icon = FindByName(area, L"QueryIcon");
    auto img = FindByName(area, L"diatweaksSiteIcon").try_as<muxc::Image>();
    bool on = InSiteMode() && t_lbSiteIcon;
    if (on && icon) {
        if (!img) {
            img = muxc::Image();
            img.Name(L"diatweaksSiteIcon");
            img.Width(16);
            img.Height(16);
            muxc::Grid::SetRow(img, muxc::Grid::GetRow(icon));
            muxc::Grid::SetColumn(img, muxc::Grid::GetColumn(icon));
            img.HorizontalAlignment(icon.HorizontalAlignment());
            img.VerticalAlignment(mux::VerticalAlignment::Center);
            img.Margin(icon.Margin());
            img.IsHitTestVisible(false);
            area.Children().Append(img);
        }
        muxmi::BitmapImage bi;
        bi.DecodePixelWidth(32);
        try {
            t_lbSiteIcon.Seek(0);
            bi.SetSource(t_lbSiteIcon);
        } catch (...) {
        }
        img.Source(bi);
        img.Visibility(mux::Visibility::Visible);
        icon.Opacity(0);
    } else {
        if (img) img.Visibility(mux::Visibility::Collapsed);
        if (icon && icon.Opacity() == 0 && !t_lbChat) icon.Opacity(1);
    }
    // Chat mode: a speech bubble where the search icon is.
    auto bubble = FindByName(area, L"diatweaksChatIcon").try_as<muxc::FontIcon>();
    if (t_lbChat && icon) {
        if (!bubble) {
            bubble = muxc::FontIcon();
            bubble.Name(L"diatweaksChatIcon");
            bubble.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
            bubble.Glyph(L"\xE8BD");
            bubble.FontSize(16);
            muxc::Grid::SetRow(bubble, muxc::Grid::GetRow(icon));
            muxc::Grid::SetColumn(bubble, muxc::Grid::GetColumn(icon));
            bubble.HorizontalAlignment(icon.HorizontalAlignment());
            bubble.VerticalAlignment(mux::VerticalAlignment::Center);
            bubble.Margin(icon.Margin());
            bubble.IsHitTestVisible(false);
            area.Children().Append(bubble);
        }
        bubble.Foreground(box.Foreground());
        bubble.Visibility(mux::Visibility::Visible);
        icon.Opacity(0);
    } else if (bubble) {
        bubble.Visibility(mux::Visibility::Collapsed);
        if (icon && icon.Opacity() == 0 && !(InSiteMode() && t_lbSiteIcon)) icon.Opacity(1);
    }
    // The box's hint: "Search YouTube" / "Ask Dia…" in the modes, Dia's own otherwise.
    if (InSiteMode() || t_lbChat) {
        if (t_lbPlaceholderBox.get() != box) t_lbPlaceholderBox = winrt::make_weak(box), t_lbPlaceholder = box.PlaceholderText();
        box.PlaceholderText(t_lbChat ? std::wstring(L"Ask Dia\x2026") : L"Search " + t_lbSite.name);
    } else if (t_lbPlaceholderBox.get() == box) {
        box.PlaceholderText(t_lbPlaceholder);
        t_lbPlaceholderBox = nullptr;
    }
}

static void LightboxRefresh(bool recheck = true);

// Into the mode for the shortcut the rows were found for; what's after the shortcut stays in the box.
static void SiteModeEnter() {
    auto box = t_lbBox.get();
    if (!box || t_lbShortcutSite.keyword.empty()) return;
    std::wstring text = TypedPart(box), rest;
    if (auto sp = text.find(L' '); sp != std::wstring::npos) rest = text.substr(sp + 1);
    t_lbSite = t_lbShortcutSite;
    t_lbSiteIcon = t_lbShortcutIcon;
    Log("lightbox: searching %ls ('%ls')", t_lbSite.name.c_str(), t_lbSite.keyword.c_str());
    box.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, rest);
    box.Document().Selection().SetRange((int)rest.size(), (int)rest.size());
    SiteModeIndicator();
    LightboxRefresh(false);
    LbSyncFlags();
}

static void SiteModeExit(bool refresh = true) {
    if (!InSiteMode()) return;
    t_lbSite = {};
    t_lbSiteIcon = nullptr;
    SiteModeIndicator();
    if (refresh) LightboxRefresh(false);
    LbSyncFlags();
}

// Tab: search <-> chat (from site search mode, Tab goes to chat too). What's typed stays.
static void ChatModeSet(bool on, bool refresh = true) {
    if (on && InSiteMode()) t_lbSite = {}, t_lbSiteIcon = nullptr;
    if (t_lbChat == on) return;
    t_lbChat = on;
    Log("lightbox: %s", on ? "chat" : "search");
    SiteModeIndicator();
    if (refresh) LightboxRefresh(false);
    LbSyncFlags();
}

static winrt::Windows::UI::Color LbInk() {
    if (auto box = t_lbBox.get())
        if (auto b = box.Foreground().try_as<muxm::SolidColorBrush>()) return b.Color();
    return Rgba(255, 255, 255);
}

static winrt::Windows::UI::Color WithAlpha(winrt::Windows::UI::Color c, uint8_t a) { return {a, c.R, c.G, c.B}; }

static std::wstring PrettyUrl(std::wstring u) {
    for (auto p : {L"https://", L"http://"})
        if (u.rfind(p, 0) == 0) u = u.substr(wcslen(p));
    if (u.rfind(L"www.", 0) == 0) u = u.substr(4);
    if (!u.empty() && u.back() == L'/') u.pop_back();
    return u;
}

static void LightboxMark() {
    auto panel = t_lbPanel.get();
    if (!panel) return;
    auto ink = LbInk();
    for (uint32_t i = 0; i < panel.Children().Size(); i++)
        if (auto row = panel.Children().GetAt(i).try_as<muxc::Grid>())
            row.Background(muxm::SolidColorBrush((int)i == t_lbSel ? WithAlpha(ink, 0x1a) : Rgba(0, 0, 0, 0)));
}

static void LightboxActivate(int i);
static const wchar_t kChatGlyph[] = {0xE8BD, 0};  // a speech bubble (Segoe Fluent Icons "Message")

static mux::UIElement LightboxRow(int i, const Suggestion& s, const wss::IRandomAccessStream& icon) {
    auto ink = LbInk();
    muxc::Grid row;
    row.Height(44);  // daypatch's row, list inset and corner
    row.CornerRadius({10, 10, 10, 10});
    row.Padding({12, 0, 14, 0});
    row.Background(muxm::SolidColorBrush(Rgba(0, 0, 0, 0)));
    muxc::ColumnDefinition c0, c1;
    c0.Width(mux::GridLengthHelper::FromPixels(36));
    c1.Width(mux::GridLengthHelper::FromValueAndType(1, mux::GridUnitType::Star));
    row.ColumnDefinitions().Append(c0);
    row.ColumnDefinitions().Append(c1);
    muxc::Border tile;
    tile.Width(20);
    tile.Height(20);
    tile.HorizontalAlignment(mux::HorizontalAlignment::Left);
    tile.VerticalAlignment(mux::VerticalAlignment::Center);
    if (icon) {
        muxmi::BitmapImage bi;
        bi.DecodePixelWidth(40);
        try {
            icon.Seek(0);
            bi.SetSource(icon);
        } catch (...) {
        }
        muxc::Image img;
        img.Source(bi);
        img.Width(20);
        img.Height(20);
        img.HorizontalAlignment(mux::HorizontalAlignment::Center);
        img.VerticalAlignment(mux::VerticalAlignment::Center);
        tile.Child(img);
    } else {
        muxc::FontIcon fi;
        fi.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
        // Chat: a speech bubble; search: a magnifier; bookmark: a star; else: a globe.
        fi.Glyph(s.kind == SuggestKind::Chat ? kChatGlyph : s.kind == SuggestKind::Search ? L"\xE721"
                                                    : s.kind == SuggestKind::Bookmark   ? L"\xE734"
                                                                                        : L"\xE774");
        fi.FontSize(15);
        fi.Foreground(muxm::SolidColorBrush(WithAlpha(ink, 0xb0)));
        fi.HorizontalAlignment(mux::HorizontalAlignment::Center);
        fi.VerticalAlignment(mux::VerticalAlignment::Center);
        tile.Child(fi);
    }
    row.Children().Append(tile);
    muxc::TextBlock tb;
    tb.FontSize(14);
    tb.TextTrimming(mux::TextTrimming::CharacterEllipsis);
    tb.TextWrapping(mux::TextWrapping::NoWrap);
    tb.VerticalAlignment(mux::VerticalAlignment::Center);
    tb.Foreground(muxm::SolidColorBrush(ink));
    winrt::Microsoft::UI::Xaml::Documents::Run title, detail;
    title.Text(s.title);
    tb.Inlines().Append(title);
    std::wstring d = s.kind == SuggestKind::History || s.kind == SuggestKind::Bookmark ? PrettyUrl(s.detail) : s.detail;
    if (!d.empty()) {
        detail.Text(L"  \x2014  " + d);
        detail.Foreground(muxm::SolidColorBrush(WithAlpha(ink, 0x94)));
        tb.Inlines().Append(detail);
    }
    muxc::Grid::SetColumn(tb, 1);
    row.Children().Append(tb);
    // Selected by the mouse only when it moves: the list coming up under a resting cursor picks nothing.
    row.PointerMoved([i](auto&&, muxi::PointerRoutedEventArgs const& e) {
        static thread_local wf::Point last{-1, -1};
        auto p = e.GetCurrentPoint(nullptr).Position();
        bool moved = last.X >= 0 && (p.X != last.X || p.Y != last.Y);
        last = p;
        if (moved && t_lbSel != i) t_lbSel = i, LightboxMark();
    });
    row.PointerPressed([i](auto&&, muxi::PointerRoutedEventArgs const& e) {
        e.Handled(true);
        LightboxActivate(i);
    });
    return row;
}

// What a lookup found, for the rows and for the shortcut in what's typed.
struct LbFound {
    std::wstring text, pill, site;  // site: the site search mode's shortcut the rows were found in
    std::vector<Suggestion> rows;
    std::vector<wss::IRandomAccessStream> icons;
    bool shortcut = false, exact = false;  // what's typed names a site search (exact: its whole shortcut)
    bool chat = false;                     // found in chat mode
    SiteSearchInfo shortcutSite;
    wss::IRandomAccessStream shortcutIcon{nullptr};
};

static void LightboxShow(const LbFound& f) {
    auto panel = t_lbPanel.get();
    if (!panel) return;
    t_lbItems = f.rows;
    t_lbFor = f.text;
    t_lbPill = f.pill;
    t_lbForSite = f.site;
    t_lbForChat = f.chat;
    t_lbShortcut = f.shortcut;
    t_lbShortcutExact = f.exact;
    t_lbShortcutSite = f.shortcutSite;
    t_lbShortcutIcon = f.shortcutIcon;
    t_lbSel = f.text.empty() && !InNewTabMode() && !InSiteMode() && !f.chat ? -1 : 0;  // the address as it is: no row until you move
    panel.Children().Clear();
    for (size_t i = 0; i < f.rows.size(); i++)
        panel.Children().Append(LightboxRow((int)i, f.rows[i], i < f.icons.size() ? f.icons[i] : nullptr));
    panel.Visibility(f.rows.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);
    // A hairline under the input and room around the rows, only while there are rows.
    if (auto host = muxm::VisualTreeHelper::GetParent(panel).try_as<muxc::Border>()) {
        double pad = f.rows.empty() ? 0 : 8;
        host.BorderThickness({0, f.rows.empty() ? 0.0 : 1.0, 0, 0});
        host.BorderBrush(muxm::SolidColorBrush(WithAlpha(LbInk(), 0x26)));
        host.Padding({pad, pad, pad, pad});
        panel.Spacing(0);
    }
    LightboxMark();
    LbSyncFlags();
}

static wss::IRandomAccessStream IconStream(const std::wstring& url) {
    auto bytes = Suggest_Favicon(url);
    if (bytes.empty()) return nullptr;
    wss::InMemoryRandomAccessStream s;
    wss::DataWriter w(s);
    w.WriteBytes(bytes);
    w.StoreAsync().get();
    w.DetachStream();
    s.Seek(0);
    return s;
}

// Look up rows for what's in the box now. With nothing typed: your most visited sites (for Ctrl+L / the
// address field with no row selected, so Enter on the address as it is still goes to Dia).
// In site search mode, or with Dia's own site search pill in the box: one row, what's typed searched there.
static void LightboxRefresh(bool recheck) {
    auto box = t_lbBox.get();
    if (!box || !t_lbPanel.get()) return;
    std::wstring text = TypedPart(box), pill = InSiteMode() ? L"" : PillLabel();
    LbSyncFlags();
    // Dia's pill comes in a frame or two after Dia takes the shortcut out of the text: look again then.
    if (recheck && !InSiteMode() && !t_lbChat && pill.empty() && text.size() <= 1) AfterFrames(3, [] { LightboxRefresh(false); });
    if (text == t_lbFor && pill == t_lbPill && t_lbSite.keyword == t_lbForSite && t_lbChat == t_lbForChat &&
        (!t_lbItems.empty() || !pill.empty()))
        return;
    if (t_lbChat) {  // chat mode: one row, nothing to look up
        ++g_lbGen;
        LbFound f;
        f.text = text;
        f.chat = true;
        Suggestion chat;
        chat.kind = SuggestKind::Chat;
        chat.title = text.empty() ? L"Ask Dia anything" : text;
        chat.detail = text.empty() ? L"Tab: back to search" : L"Ask Dia";
        f.rows.push_back(chat);
        f.icons.push_back(nullptr);
        LightboxShow(f);
        return;
    }
    unsigned gen = ++g_lbGen;
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    std::thread([gen, text, pill, site = t_lbSite, dq] {
        if (gen != g_lbGen) return;  // typed on since
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        LbFound f;
        f.text = text;
        f.pill = pill;
        f.site = site.keyword;
        try {
            if (!site.keyword.empty() || !pill.empty()) {
                Suggestion s;
                s.kind = SuggestKind::Site;  // with the site's icon
                if (!site.keyword.empty()) {
                    s.url = Suggest_SiteSearchFor(site, text);
                    s.title = text.empty() ? site.name : text;
                    s.detail = text.empty() ? PrettyUrl(s.url) : L"Search " + site.name;
                } else if (!text.empty()) {
                    s.url = Suggest_SiteSearchUrl(pill, text, &s.detail);
                    s.title = text;
                    s.detail = L"Search " + s.detail;
                }
                if (!s.url.empty()) f.rows.push_back(s);
            } else {
                f.rows = Suggest_Query(text, 5);
                // Last, as in Dia's own list: a chat with Dia about what's typed.
                if (std::any_of(text.begin(), text.end(), [](wchar_t c) { return !iswspace(c); })) {
                    Suggestion chat;
                    chat.kind = SuggestKind::Chat;
                    chat.title = text;
                    chat.detail = L"Ask Dia";
                    f.rows.push_back(chat);
                }
                if ((f.shortcut = Suggest_Shortcut(text, &f.shortcutSite))) {
                    std::wstring t = text;
                    while (!t.empty() && t.back() == L' ') t.pop_back();
                    CharLowerBuffW(t.data(), (DWORD)t.size());
                    f.exact = t == f.shortcutSite.keyword;
                    f.shortcutIcon = IconStream(Suggest_SiteSearchFor(f.shortcutSite, L""));
                }
            }
            for (auto& r : f.rows)
                f.icons.push_back(r.kind != SuggestKind::Search && r.kind != SuggestKind::Chat && gen == g_lbGen ? IconStream(r.url) : nullptr);
        } catch (...) {
            Log("lightbox: looking up '%ls' failed", text.c_str());
        }
        if (gen != g_lbGen) return;
        dq.TryEnqueue([gen, f = std::move(f)] {
            try {
                if (gen == g_lbGen) LightboxShow(f);
            } catch (...) {
            }
        });
    }).detach();
}

// The Arc look on Dia's own bar: a tall input with large text, rounder corners, a hairline over the list.
// Each value Dia had is kept, so the Dia look puts them all back.
struct ArcLookSaved {
    winrt::weak_ref<mux::DependencyObject> el;
    mux::DependencyProperty dp{nullptr};
    wf::IInspectable old{nullptr};
};
static thread_local std::vector<ArcLookSaved> t_arcLookSaved;

// The same value, for the kinds the Arc look sets (a new brush of the same color counts as the same).
static bool SameValue(const wf::IInspectable& a, const wf::IInspectable& b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (auto x = a.try_as<muxm::SolidColorBrush>()) {
        auto y = b.try_as<muxm::SolidColorBrush>();
        return y && x.Color() == y.Color() && x.Opacity() == y.Opacity();
    }
    auto same = [&]<typename T>(T*) -> std::optional<bool> {
        auto x = a.try_as<wf::IReference<T>>();
        auto y = b.try_as<wf::IReference<T>>();
        if (!x || !y) return std::nullopt;
        return x.Value() == y.Value();
    };
    for (auto r : {same((double*)nullptr), same((bool*)nullptr), same((mux::Thickness*)nullptr), same((mux::CornerRadius*)nullptr),
                   same((mux::VerticalAlignment*)nullptr), same((mux::GridLength*)nullptr)})
        if (r) return *r;
    return false;
}

static void ArcLookSet(const mux::DependencyObject& el, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
    if (!el) return;
    bool saved = false;
    for (auto& s : t_arcLookSaved)
        if (s.dp == dp && s.el.get() == el) saved = true;  // Dia's value already kept
    if (!saved) t_arcLookSaved.push_back({winrt::make_weak(el), dp, el.ReadLocalValue(dp)});
    // Set again whenever Dia has put its own back.
    if (!SameValue(el.ReadLocalValue(dp), v)) el.SetValue(dp, v);
}

static void ArcLookRestore() {
    for (auto& s : t_arcLookSaved)
        if (auto el = s.el.get()) {
            if (s.old == mux::DependencyProperty::UnsetValue()) el.ClearValue(s.dp);
            else el.SetValue(s.dp, s.old);
        }
    t_arcLookSaved.clear();
}

// Only what the Arc look changed inside this layout (it shows another popover now).
static void ArcLookRestoreIn(const mux::FrameworkElement& layout) {
    if (t_arcLookSaved.empty()) return;
    auto inside = [&](mux::DependencyObject d) {
        for (; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (d == layout) return true;
        return false;
    };
    std::erase_if(t_arcLookSaved, [&](const ArcLookSaved& s) {
        auto el = s.el.get();
        if (!el) return true;
        // Row definitions aren't in the visual tree: they go with the grid they belong to, a command bar's.
        if (!el.try_as<mux::UIElement>()) return false;
        if (!inside(el)) return false;
        if (s.old == mux::DependencyProperty::UnsetValue()) el.ClearValue(s.dp);
        else el.SetValue(s.dp, s.old);
        return true;
    });
}

static void ArcLook(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    std::erase_if(t_arcLookSaved, [](auto& s) { return !s.el.get(); });
    auto ink = LbInk();
    auto radius = box_value(mux::CornerRadius{12, 12, 12, 12});
    if (auto card = FindByName(layout, L"PopoverCard")) {
        ArcLookSet(card, muxc::Border::CornerRadiusProperty(), radius);
        ArcLookSet(card, muxc::Border::BorderThicknessProperty(), box_value(mux::Thickness{1, 1, 1, 1}));
        ArcLookSet(card, muxc::Border::BorderBrushProperty(), muxm::SolidColorBrush(WithAlpha(ink, 0x40)));
    }
    if (auto card = FindByName(bar, L"CommandBarCard")) {
        ArcLookSet(card, muxc::Border::CornerRadiusProperty(), radius);
        ArcLookSet(card, muxc::Border::PaddingProperty(), box_value(mux::Thickness{0, 0, 0, 0}));
    }
    if (auto grid = FindByName(bar, L"CommandBarContentGrid").try_as<muxc::Grid>()) {
        ArcLookSet(grid, mux::FrameworkElement::MinHeightProperty(), box_value(0.0));
        ArcLookSet(grid, muxc::Grid::RowSpacingProperty(), box_value(0.0));
        // Dia's rows keep room of their own for the parts hidden below: every row sizes to what it holds.
        for (auto const& r : grid.RowDefinitions()) {
            ArcLookSet(r, muxc::RowDefinition::HeightProperty(), box_value(mux::GridLengthHelper::Auto()));
            ArcLookSet(r, muxc::RowDefinition::MinHeightProperty(), box_value(0.0));
        }
        // Only the input and our list take room: everything else of Dia's under the input (attachments,
        // the toolbar strip, ...) is sized to nothing, so no empty band is left under the rows.
        for (auto const& c : grid.Children()) {
            auto fe = c.try_as<mux::FrameworkElement>();
            if (!fe || fe.Name() == L"InputContent" || fe.Name() == L"diatweaksLightbox") continue;
            ArcLookSet(fe, mux::FrameworkElement::MaxHeightProperty(), box_value(0.0));
            ArcLookSet(fe, mux::FrameworkElement::MarginProperty(), box_value(mux::Thickness{0, 0, 0, 0}));
            ArcLookSet(fe, mux::UIElement::IsHitTestVisibleProperty(), box_value(false));
        }
    }
    if (auto usage = FindByName(bar, L"ChatUsageCard")) ArcLookSet(usage, mux::FrameworkElement::MaxHeightProperty(), box_value(0.0));
    if (auto input = FindByName(bar, L"QueryInputArea")) {
        ArcLookSet(input, mux::FrameworkElement::MinHeightProperty(), box_value(48.0));
        ArcLookSet(input, muxc::Grid::PaddingProperty(), box_value(mux::Thickness{18, 0, 16, 0}));
    }
    for (auto name : {L"QueryIcon", L"QueryIconImage", L"QueryChatIconHost"})
        if (auto icon = FindByName(bar, name)) {
            ArcLookSet(icon, mux::FrameworkElement::VerticalAlignmentProperty(), box_value(mux::VerticalAlignment::Center));
            ArcLookSet(icon, mux::FrameworkElement::MarginProperty(), box_value(mux::Thickness{0, 0, 10, 0}));
        }
    // Not in Arc's bar: the clear button. Sized to nothing rather than collapsed, as Dia shows and hides it.
    if (auto clear = FindByName(bar, L"QueryClearButton")) {
        ArcLookSet(clear, mux::FrameworkElement::MaxWidthProperty(), box_value(0.0));
        ArcLookSet(clear, mux::UIElement::OpacityProperty(), box_value(0.0));
        ArcLookSet(clear, mux::UIElement::IsHitTestVisibleProperty(), box_value(false));
    }
    if (auto box = FindByName(bar, L"QueryTextBox")) {
        ArcLookSet(box, muxc::Control::FontSizeProperty(), box_value(15.0));
        // The text in the middle of the input, level with the icon (the box's template keeps it at least
        // 32px tall with the text at the top of that).
        ArcLookSet(box, mux::FrameworkElement::MinHeightProperty(), box_value(0.0));
        if (auto border = FindByName(box, L"BorderElement")) ArcLookSet(border, mux::FrameworkElement::MinHeightProperty(), box_value(0.0));
        for (mux::DependencyObject d = box; d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe || fe.Name() == L"QueryInputArea") break;
            ArcLookSet(fe, mux::FrameworkElement::VerticalAlignmentProperty(), box_value(mux::VerticalAlignment::Center));
        }
        // On the first open Dia builds the input's icon, and sets its own alignment on it, after this has
        // run: the look goes on again a few frames in.
        static thread_local void* checkedFor = nullptr;
        if (checkedFor != winrt::get_abi(layout)) {
            checkedFor = winrt::get_abi(layout);
            auto wbar = winrt::make_weak(bar);
            auto wl = winrt::make_weak(layout);
            for (int f : {2, 6, 12})
                AfterFrames(f, [wl, wbar] {
                    auto l = wl.get();
                    auto b = wbar.get();
                    if (l && b && l.Visibility() == mux::Visibility::Visible && LightboxWanted() && CommandBarIn(l) == b) ArcLook(l, b);
                });
        }
    }
}

// Our list in place of Dia's, in the bar's content grid (or Dia's list back when it isn't wanted).
static void LightboxAttach(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    auto sugg = FindByName(bar, L"SuggestionsContent");
    auto grid = sugg ? muxm::VisualTreeHelper::GetParent(sugg).try_as<muxc::Grid>() : nullptr;
    if (!grid) {
        static thread_local int warned = 0;
        if (LightboxWanted() && warned++ < 3) Log("lightbox: no SuggestionsContent in Dia's address box");
        return;
    }
    muxc::Border host{nullptr};
    for (auto const& c : grid.Children())
        if (auto b = c.try_as<muxc::Border>(); b && b.Name() == L"diatweaksLightbox") host = b;
    if (!LightboxWanted()) {
        if (host) {
            uint32_t i;
            if (grid.Children().IndexOf(host, i)) grid.Children().RemoveAt(i);
            sugg.MaxHeight(std::numeric_limits<double>::infinity());
            sugg.Opacity(1);
            sugg.IsHitTestVisible(true);
            Log("lightbox: Dia's suggestions back");
        }
        if (!t_arcLookSaved.empty()) ArcLookRestore();
        t_lbPanel = nullptr;
        LbSyncFlags();
        return;
    }
    // Hidden by size, not Visibility: Dia sets that itself as its list fills and empties.
    if (!t_lbShowDia && sugg.MaxHeight() != 0) sugg.MaxHeight(0), sugg.Opacity(0), sugg.IsHitTestVisible(false);
    if (!host) {
        host = muxc::Border();
        host.Name(L"diatweaksLightbox");
        muxc::Grid::SetRow(host, muxc::Grid::GetRow(sugg));
        muxc::Grid::SetColumn(host, muxc::Grid::GetColumn(sugg));
        muxc::Grid::SetColumnSpan(host, muxc::Grid::GetColumnSpan(sugg));
        muxc::StackPanel panel;
        panel.Visibility(mux::Visibility::Collapsed);
        host.Child(panel);
        grid.Children().Append(host);
        Log("lightbox: Arc-style suggestions in place");
    }
    t_lbPanel = winrt::make_weak(host.Child().as<muxc::StackPanel>());
    auto box = FindByName(bar, L"QueryTextBox").try_as<muxc::RichEditBox>();
    if (!box) return;
    t_lbBox = winrt::make_weak(box);
    ArcLook(layout, bar);
    std::erase_if(t_lbHooked, [](auto& w) { return !w.get(); });
    if (std::none_of(t_lbHooked.begin(), t_lbHooked.end(), [&](auto& w) { return w.get() == box; })) {
        t_lbHooked.push_back(winrt::make_weak(box));
        box.TextChanged([](auto&&, auto&&) {
            try {
                if (LightboxWanted()) LightboxRefresh();
            } catch (...) {
            }
        });
        box.GotFocus([](auto&&, auto&&) {
            try {
                LbSyncFlags();
            } catch (...) {
            }
        });
        box.LostFocus([](auto&&, auto&&) {
            try {
                LbSyncFlags();
            } catch (...) {
            }
        });
        box.SelectionChanged([](auto&&, auto&&) {
            try {
                LbSyncFlags();
            } catch (...) {
            }
        });
    }
    if (t_lbOpenLayout != winrt::get_abi(layout)) {  // just opened: nothing from last time stays listed
        t_lbOpenLayout = winrt::get_abi(layout);
        t_lbSite = {};
        t_lbSiteIcon = nullptr;
        if (t_lbChat) t_lbChat = false, SiteModeIndicator();
        t_lbPlaceholderBox = nullptr;
        t_lbItems.clear();
        t_lbFor.clear();
        LightboxShow(LbFound{});
        LightboxRefresh();
    }
    LbSyncFlags();
}

static void LightboxClosed(const mux::FrameworkElement& layout) {
    if (t_lbOpenLayout == winrt::get_abi(layout)) {
        t_lbOpenLayout = nullptr;
        SiteModeExit(false);
        ChatModeSet(false, false);
        g_lbActive = false;
        g_lbFocused = false;
        g_lbChat = false;
    }
}

static void LightboxMove(int delta) {
    int n = (int)t_lbItems.size();
    if (!n) return;
    t_lbSel = t_lbSel < 0 ? (delta > 0 ? 0 : n - 1) : ((t_lbSel + delta) % n + n) % n;
    LightboxMark();
}

// The chat row: Dia's own chat row is picked and Enter pressed, so Dia starts the chat as it does from its
// own list. Its list is hidden by size, which leaves its rows unbuilt: it gets its room back for the few
// frames it takes to find the row. The box is see-through meanwhile, and closes on the Enter anyway.
static void ChatHere(const muxc::RichEditBox& box) {
    t_newTabMode = false;  // (Dia starts the chat itself: no relay into a new tab)
    g_arcEnterSubmits = false;
    mux::FrameworkElement sugg{nullptr}, layout{nullptr};
    for (mux::DependencyObject d = box; d && !layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) {
            if (fe.Name() == L"CommandBarContainerRoot") sugg = FindByName(fe, L"SuggestionsContent");
            if (fe.Name() == L"PopoverLayoutRoot") layout = fe;
        }
    if (!sugg) return SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
    t_lbShowDia = true;
    double opacity = layout ? layout.Opacity() : 1;
    if (layout) layout.Opacity(0);
    sugg.MaxHeight(std::numeric_limits<double>::infinity());
    auto wb = winrt::make_weak(box);
    auto ws = winrt::make_weak(sugg);
    auto wl = layout ? winrt::make_weak(layout) : winrt::weak_ref<mux::FrameworkElement>{};
    auto typed = TypedPart(box);
    auto tries = std::make_shared<int>(0);
    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> self = step;  // (held by the waiting frame callback only)
    *step = [wb, ws, wl, typed, opacity, tries, self] {
        auto box = wb.get();
        auto sugg = ws.get();
        auto list = box ? SuggestionsFor(box) : nullptr;
        int at = -1, n = list ? (int)list.Items().Size() : 0;
        for (int i = 0; i < n && at < 0; i++)
            if (IsChatRowText(RowText(list, i), typed)) at = i;
        if (at < 0 && ++*tries < 12 && box && FocusedLightboxBox() == box)
            if (auto s = self.lock()) return AfterFrames(2, [s] { (*s)(); });  // look again
        t_lbShowDia = false;
        if (sugg) sugg.MaxHeight(0);
        AfterFrames(at < 0 ? 1 : 12, [wl, opacity] {
            if (auto l = wl.get()) l.Opacity(opacity);
        });
        if (!box || FocusedLightboxBox() != box) return;  // closed meanwhile
        if (at < 0) {
            Log("chat: Dia's chat row not found among %d, Dia takes what's in the box", n);
            return SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        }
        int from = (std::max)(0, list.SelectedIndex());
        Log("chat: Dia's row %d", at);
        for (int i = from; i != at; i += at > from ? 1 : -1)
            SendKeys({{(WORD)(at > from ? VK_DOWN : VK_UP), true}, {(WORD)(at > from ? VK_DOWN : VK_UP), false}});
        AfterFrames(4, [] {
            if (FocusedLightboxBox()) SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        });
    };
    AfterFrames(2, [step] { (*step)(); });
}

// A row (or the box's text) into a real new tab, the way the Ctrl+T bar's Enter does it.
static void LbOpenInNewTab(const std::wstring& url) {
    t_newTabMode = false;
    g_arcEnterSubmits = false;
    SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
    OpenTextInNewTab(url);
}

// This tab: the address goes in Dia's box, then Enter once Dia has taken it in.
static void LbOpenHere(const muxc::RichEditBox& box, const std::wstring& url) {
    box.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, url);
    AfterFrames(6, [] {
        if (FocusedLightboxBox()) SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
    });
}

static void LightboxActivate(int i) {
    auto box = t_lbBox.get();
    if (!box) return;
    // Enter before the rows for what's typed came in, or with no row selected (the address as it is): what's
    // typed goes to Dia as it is.
    std::wstring typed = TypedPart(box), pill = InSiteMode() ? L"" : PillLabel();
    if (t_lbChat) {  // chat mode: whatever is typed goes to Dia's chat
        if (std::none_of(typed.begin(), typed.end(), [](wchar_t c) { return !iswspace(c); })) return;
        Log("lightbox: asking Dia (chat mode)");
        ChatModeSet(false, false);
        return ChatHere(box);
    }
    bool stale = i < 0 || i >= (int)t_lbItems.size() || typed != t_lbFor || pill != t_lbPill || t_lbSite.keyword != t_lbForSite;
    if (InSiteMode()) {
        std::wstring url = stale ? Suggest_SiteSearchFor(t_lbSite, typed) : t_lbItems[i].url;
        if (url.empty()) return;
        Log("lightbox: searching %ls (%s)", t_lbSite.name.c_str(), InNewTabMode() ? "new tab" : "this tab");
        SiteModeExit(false);
        if (InNewTabMode()) return LbOpenInNewTab(url);
        return LbOpenHere(box, url);
    }
    if (!pill.empty()) {
        // Dia's site search pill. In this tab Dia's own Enter searches that site; a new tab gets the address.
        if (!InNewTabMode()) return SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        if (typed.empty()) return;  // nothing to search for yet
        std::wstring url = stale ? Suggest_SiteSearchUrl(pill, typed) : t_lbItems[0].url;
        if (!url.empty()) return LbOpenInNewTab(url);
    }
    if (stale) {
        Log("lightbox: %s, Dia takes what's in the box", i < 0 ? "no row selected" : "Enter before the rows were ready");
        if (InNewTabMode()) SubmitInNewTab();
        else SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        return;
    }
    if (t_lbItems[i].kind == SuggestKind::Chat) {
        Log("lightbox: asking Dia");
        return ChatHere(box);
    }
    std::wstring url = t_lbItems[i].url;
    Log("lightbox: opening row %d (%s)", i, InNewTabMode() ? "new tab" : "this tab");
    if (InNewTabMode()) return LbOpenInNewTab(url);
    LbOpenHere(box, url);
}

// ---- Darken the page behind the centered address box: one see-through black layer in the window-wide
// panel that holds Dia's popover layer, right under that layer (inside the popover's own canvas it doesn't
// draw). Clicks go through it, so a click on the page still closes the box as Dia does.
static thread_local std::vector<winrt::weak_ref<muxc::Border>> t_dims;

static double DimAmount() {
    try {
        return (std::clamp)(std::stod(Engine_TweakValue(L"floatingBarDarkness")), 0.0, 90.0) / 100.0;
    } catch (...) {
        return 0;
    }
}

static void SetCommandBarDim(const mux::FrameworkElement& layout, bool show) {
    mux::DependencyObject popRoot = layout;
    while (popRoot) {
        auto fe = popRoot.try_as<mux::FrameworkElement>();
        if (fe && fe.Name() == L"DynamicPopoverRoot") break;
        popRoot = muxm::VisualTreeHelper::GetParent(popRoot);
    }
    auto holder = popRoot ? muxm::VisualTreeHelper::GetParent(popRoot).try_as<muxc::Panel>() : nullptr;
    if (!holder) return;
    muxc::Border dim{nullptr};
    for (auto const& c : holder.Children())
        if (auto b = c.try_as<muxc::Border>(); b && b.Name() == L"diatweaksCommandBarDim") dim = b;
    double amount = show ? DimAmount() : 0;
    if (amount <= 0) {
        if (dim) dim.Visibility(mux::Visibility::Collapsed);
        return;
    }
    if (!dim) {
        dim = muxc::Border();
        dim.Name(L"diatweaksCommandBarDim");
        dim.IsHitTestVisible(false);
        if (auto g = holder.try_as<muxc::Grid>()) {
            muxc::Grid::SetRowSpan(dim, (std::max)(1, (int)g.RowDefinitions().Size()));
            muxc::Grid::SetColumnSpan(dim, (std::max)(1, (int)g.ColumnDefinitions().Size()));
        }
        uint32_t at = 0;
        holder.Children().IndexOf(popRoot.as<mux::UIElement>(), at);
        holder.Children().InsertAt(at, dim);  // just under the popover layer
        muxc::Canvas::SetZIndex(dim, muxc::Canvas::GetZIndex(popRoot.as<mux::UIElement>()));
        t_dims.push_back(winrt::make_weak(dim));
        Log("command bar: darkening layer in place (in a %ls)", std::wstring(winrt::get_class_name(holder)).c_str());
    }
    if (!holder.try_as<muxc::Grid>()) {  // (a Canvas or other panel doesn't stretch it: sized to the panel)
        auto hf = holder.as<mux::FrameworkElement>();
        if (std::abs(dim.Width() - hf.ActualWidth()) > 0.5 || std::isnan(dim.Width())) dim.Width(hf.ActualWidth());
        if (std::abs(dim.Height() - hf.ActualHeight()) > 0.5 || std::isnan(dim.Height())) dim.Height(hf.ActualHeight());
    }
    auto color = Rgba(0, 0, 0, (uint8_t)std::lround(amount * 255));
    auto cur = dim.Background().try_as<muxm::SolidColorBrush>();
    if (!cur || cur.Color() != color) dim.Background(muxm::SolidColorBrush(color));
    if (dim.Visibility() != mux::Visibility::Visible) dim.Visibility(mux::Visibility::Visible);
}

// Each tick: a darkening layer whose box has closed (or whose setting went to 0) goes away.
static void UpdateCommandBarDims() {
    std::erase_if(t_dims, [](auto& w) { return !w.get(); });
    if (t_dims.empty()) return;
    bool any = false;
    for (auto h : FindNodes(L"PopoverLayoutRoot"))
        if (auto l = Obj<mux::FrameworkElement>(h); l && l.Visibility() == mux::Visibility::Visible && CommandBarIn(l)) any = true;
    if (any && DimAmount() > 0) return;
    for (auto& w : t_dims)
        if (auto d = w.get(); d && d.Visibility() != mux::Visibility::Collapsed) d.Visibility(mux::Visibility::Collapsed);
}

static LRESULT CALLBACK ArcMsgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    try {
        if (msg == WM_ARC_CTRL_T) {
            Log("arc: Ctrl+T -> floating new tab bar");
            StartNewTabMode();
        } else if (msg == WM_ARC_ENTER) {
            // The hook went by a flag up to a tick old: focus left the box since, so give the Enter back.
            if (t_newTabMode && FocusedQueryBox()) SubmitInNewTab();
            else g_arcEnterSubmits = false, SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        } else if (msg == WM_LB_MOVE) {  // (lp: the key taken, given back if our list has gone since)
            if (LightboxActive()) LightboxMove(wp ? 1 : -1);
            else SendKeys({{(WORD)lp, true}, {(WORD)lp, false}});
            LbSyncFlags();
        } else if (msg == WM_LB_ENTER) {
            if (LightboxActive()) LightboxActivate(t_lbSel);
            else if (t_newTabMode && FocusedQueryBox()) SubmitInNewTab();
            else SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
            LbSyncFlags();
        } else if (msg == WM_LB_SITE) {
            if (wp) SiteModeEnter();
            else if (t_lbChat) ChatModeSet(false);
            else SiteModeExit();
        } else if (msg == WM_LB_CHAT) {
            if (t_lbBox.get() && FocusedLightboxBox() == t_lbBox.get()) ChatModeSet(!t_lbChat);
            else SendKeys({{VK_TAB, true}, {VK_TAB, false}});
        }
    } catch (...) {
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static bool DiaIsForeground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Low-level keyboard hook, on a thread of its own (see llhook.h): it must not touch XAML or the UI
// thread's state, only the atomics above. Set only while Floating New Tab is on; acts only while Dia is
// the active app.
static std::atomic<bool> g_floatCtrlT{false};  // Floating new tab bar is on: Ctrl+T opens it
static bool ShortcutClaims(DWORD vk);           // (the Shortcuts patch has this key: its hook decides)

static LRESULT CALLBACK ArcKeyHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        bool injected = k->flags & LLKHF_INJECTED;
        // Arc-style address box: its list's keys (only real presses: the keys we send on go to Dia).
        if (!injected && g_lbFocused && DiaIsForeground()) {
            bool ctrl = GetAsyncKeyState(VK_CONTROL) & 0x8000, alt = GetAsyncKeyState(VK_MENU) & 0x8000,
                 shift = GetAsyncKeyState(VK_SHIFT) & 0x8000;
            DWORD vk = k->vkCode;
            if (!ctrl && !alt) {
                // Site search mode: a shortcut ("yt", or "youtube" for youtube.com) and Tab, or the whole
                // shortcut and Space, go into it; Backspace in the empty box and Esc come out of it.
                if (!shift && !g_lbInSite && !g_lbChat && g_lbShortcut && g_lbActive && g_lbTypedIsFor &&
                    (vk == VK_TAB || (vk == VK_SPACE && g_lbShortcutExact))) {
                    PostMessageW(g_arcMsgWnd, WM_LB_SITE, 1, 0);
                    return 1;
                }
                if ((g_lbInSite || g_lbChat) && (vk == VK_ESCAPE || (vk == VK_BACK && g_lbBoxEmpty))) {
                    PostMessageW(g_arcMsgWnd, WM_LB_SITE, 0, 0);
                    return 1;
                }
                // Tab (either way): search <-> chat.
                if (vk == VK_TAB) {
                    PostMessageW(g_arcMsgWnd, WM_LB_CHAT, 0, 0);
                    return 1;
                }
                if (g_lbActive && (vk == VK_DOWN || vk == VK_UP)) {
                    PostMessageW(g_arcMsgWnd, WM_LB_MOVE, vk == VK_UP ? 0 : 1, vk);
                    return 1;
                }
                if (g_lbActive && vk == VK_RETURN && !shift) {
                    PostMessageW(g_arcMsgWnd, WM_LB_ENTER, 0, 0);
                    return 1;
                }
            }
        }
        // (Our own Ctrl+L / Alt+Enter never match below, so they can't loop.)
        if (((k->vkCode == 'T' && g_floatCtrlT && !(!injected && ShortcutClaims('T'))) || k->vkCode == VK_RETURN) &&
            DiaIsForeground()) {
            bool ctrl = GetAsyncKeyState(VK_CONTROL) & 0x8000, alt = GetAsyncKeyState(VK_MENU) & 0x8000,
                 shift = GetAsyncKeyState(VK_SHIFT) & 0x8000;
            if (k->vkCode == 'T' && ctrl && !alt && !shift && g_arcPassCtrlT.exchange(false)) {
                // our own new-tab request: Dia handles this one
            } else if (k->vkCode == 'T' && ctrl && !alt && !shift) {
                PostMessageW(g_arcMsgWnd, WM_ARC_CTRL_T, 0, 0);
                return 1;  // Dia never sees it: no New Tab page
            }
            if (k->vkCode == VK_RETURN && !ctrl && !alt && !shift && g_arcEnterSubmits.exchange(false)) {
                PostMessageW(g_arcMsgWnd, WM_ARC_ENTER, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static LowLevelHookThread g_arcHooks;
static DWORD g_arcThread = 0;  // the UI thread that owns the message window (and new-tab mode)

// The key hook while Floating New Tab is on; none (no cost to your typing) while it's off.
static void SetArcKeys(bool on) {
    if (!g_arcThread) {
        if (!on) return;
        WNDCLASSW wc{};
        wc.lpfnWndProc = ArcMsgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksArcKeys";
        RegisterClassW(&wc);
        g_arcMsgWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        g_arcThread = GetCurrentThreadId();
    }
    if (GetCurrentThreadId() != g_arcThread) return;
    static bool failed = false;  // (not tried again every tick: once more after the tweak is turned off and on)
    if (!on) failed = false;
    if (on == g_arcHooks.Running() || (on && failed)) return;
    if (!on) {
        g_arcHooks.Stop();
        g_arcPassCtrlT = false;
        g_arcEnterSubmits = false;
    } else if (!g_arcHooks.Start(nullptr, ArcKeyHook)) {
        failed = true;
        Log("Arc keys: hook failed %lu", g_arcHooks.Error());
    } else {
        Log("Arc keys: hook on");
    }
}

// ---------------------------------------------------------------- Ctrl+1–9 spaces, Undo closing a tab
// Two key tweaks after DiaTweaks' Switch Profiles with ⌘1–9 and Undo Closing a Tab (macOS), on one hook
// thread that runs only while either is on.
//
// Ctrl+1–9 spaces (#81): Dia switches spaces with Alt and a number, and goes to tab N with Ctrl and a
// number. The tweak swaps the two: Ctrl+1–9 switches spaces, Alt+1–9 goes to tabs. The key is taken
// from Dia and sent again with the other modifier (top-row digits only, no Shift or Win).
//
// Undo closing a tab: Ctrl+Z right after a tab closes brings it back (Dia's own Reopen Closed Tab,
// Ctrl+Shift+T), as long as you haven't typed or clicked since. A close is a tab row leaving the
// sidebar's lists (Ctrl+W, ✕, middle-click, the menu: all the same). In Dia's own text boxes (the
// address bar...) with something to undo, Ctrl+Z stays theirs.
static const ULONG_PTR kKeysTag = 0x44544B59;  // marks the keys we send ('DTKY'): the hook lets them by
static std::atomic<bool> g_spaceKeys{false}, g_undoClose{false};
static std::atomic<bool> g_undoArmed{false};  // a tab just closed and nothing typed or clicked since
static std::atomic<bool> g_textUndo{false};   // focus in Dia's own text box, with something to undo
static std::atomic<unsigned> g_swappedDigits{0};  // digits whose press we sent on: their release too

static void SendTagged(std::initializer_list<std::pair<WORD, bool>> keys) {  // (vk, down)
    INPUT in[16]{};
    UINT n = 0;
    for (auto& [vk, down] : keys) {
        if (n == 16) break;
        in[n].type = INPUT_KEYBOARD;
        in[n].ki.wVk = vk;
        in[n].ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        in[n++].ki.dwExtraInfo = kKeysTag;
    }
    SendInput(n, in, sizeof(INPUT));
}

static bool IsModifierKey(DWORD vk) {
    switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU: case VK_LWIN: case VK_RWIN: case VK_CAPITAL:
        return true;
    }
    return false;
}

static LRESULT CALLBACK SpaceKeysHook(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(nullptr, code, wp, lp);
    auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
    if (k->dwExtraInfo == kKeysTag) return CallNextHookEx(nullptr, code, wp, lp);
    bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
    DWORD vk = k->vkCode;
    bool digit = vk >= '1' && vk <= '9';
    unsigned bit = digit ? 1u << (vk - '0') : 0;
    if (!down) {
        if (bit && (g_swappedDigits.fetch_and(~bit) & bit)) return 1;  // (its press was sent on as another key)
        return CallNextHookEx(nullptr, code, wp, lp);
    }
    if (IsModifierKey(vk)) return CallNextHookEx(nullptr, code, wp, lp);
    bool armed = g_undoArmed.exchange(false);  // any key but a modifier: too late to undo after it
    bool ctrl = GetAsyncKeyState(VK_CONTROL) & 0x8000, alt = GetAsyncKeyState(VK_MENU) & 0x8000,
         shift = GetAsyncKeyState(VK_SHIFT) & 0x8000,
         win = (GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000;
    if (shift || win || ctrl == alt || !DiaIsForeground()) return CallNextHookEx(nullptr, code, wp, lp);
    if (vk == 'Z' && ctrl && armed && g_undoClose && !g_textUndo) {
        SendTagged({{VK_SHIFT, true}, {'T', true}, {'T', false}, {VK_SHIFT, false}});  // (Ctrl is held)
        return 1;
    }
    if (digit && g_spaceKeys) {
        WORD d = (WORD)vk;
        g_swappedDigits |= bit;
        // 0xE8 (unassigned) between: an Alt that goes up with no key since would open the window menu.
        if (ctrl) SendTagged({{VK_CONTROL, false}, {VK_MENU, true}, {d, true}, {d, false}, {VK_MENU, false}, {VK_CONTROL, true}});
        else SendTagged({{0xE8, true}, {0xE8, false}, {VK_MENU, false}, {VK_CONTROL, true}, {d, true}, {d, false},
                         {VK_CONTROL, false}, {VK_MENU, true}});
        return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static LRESULT CALLBACK SpaceMouseHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN || wp == WM_XBUTTONDOWN))
        g_undoArmed = false;  // a click: too late to undo after it (a click on ✕ closes after this)
    return CallNextHookEx(nullptr, code, wp, lp);
}

static LowLevelHookThread g_spaceHooks;
static bool PeekWindowShown();

static void SetSpaceKeys(bool spaces, bool undo) {
    g_spaceKeys = spaces;
    g_undoClose = undo;
    if (!undo) g_undoArmed = false;
    static DWORD owner = 0;  // (one UI thread starts and stops the hooks)
    if (!owner) {
        if (!spaces && !undo) return;
        owner = GetCurrentThreadId();
    }
    if (GetCurrentThreadId() != owner) return;
    static bool failed = false, mouse = false;
    bool on = spaces || undo;
    if (!on) failed = false;
    if (on && g_spaceHooks.Running() && mouse != undo) g_spaceHooks.Stop();  // (the mouse hook only for undo)
    if (on == g_spaceHooks.Running() || (on && failed)) return;
    if (!on) {
        g_spaceHooks.Stop();
        g_swappedDigits = 0;
    } else if (!g_spaceHooks.Start(undo ? SpaceMouseHook : nullptr, SpaceKeysHook)) {
        failed = true;
        Log("space keys: hook failed %lu", g_spaceHooks.Error());
    } else {
        mouse = undo;
        Log("space keys: hook on (spaces %d, undo close %d)", spaces, undo);
    }
}

// ---------------------------------------------------------------- Shortcuts: your own keys
// Ported from the old custom build (custom-tweaks: ui_settings.cpp). Your keys for Dia's main shortcuts:
// a keyboard hook (its own thread, running only while you have changed one) turns your keys into Dia's,
// and stops Dia's own keys for a shortcut you moved or switched off. Stored in tweaks.conf as
// `value: newTab=Ctrl+Shift+K|address=Off` under [shortcuts]; only changed ones are listed.
struct KeyCombo {
    UINT vk = 0;
    bool ctrl = false, alt = false, shift = false;
    bool off = false;  // switched off: no keys
    bool operator==(const KeyCombo& o) const {
        return vk == o.vk && ctrl == o.ctrl && alt == o.alt && shift == o.shift && off == o.off;
    }
};
struct Remap {
    KeyCombo from, to;  // your keys -> Dia's
};
struct ShortcutDef {
    const wchar_t* id;
    const wchar_t* title;
    const wchar_t* keys;  // Dia's own
};
static const ShortcutDef kShortcuts[] = {
    {L"newTab", L"New tab", L"Ctrl+T"},
    {L"closeTab", L"Close tab", L"Ctrl+W"},
    {L"reopenTab", L"Reopen closed tab", L"Ctrl+Shift+T"},
    {L"newWindow", L"New window", L"Ctrl+N"},
    {L"address", L"Address bar", L"Ctrl+L"},
    {L"reload", L"Reload", L"Ctrl+R"},
    {L"back", L"Back", L"Alt+Left"},
    {L"forward", L"Forward", L"Alt+Right"},
    {L"nextTab", L"Next tab", L"Ctrl+Tab"},
    {L"prevTab", L"Previous tab", L"Ctrl+Shift+Tab"},
    {L"find", L"Find on page", L"Ctrl+F"},
    {L"bookmark", L"Bookmark page", L"Ctrl+D"},
    {L"downloads", L"Downloads", L"Ctrl+J"},
};

static std::mutex g_keysMx;
static std::vector<Remap> g_remaps;
static std::vector<KeyCombo> g_blocked;  // Dia's keys for shortcuts you moved or switched off
static std::wstring g_remapSource = L"\x1";
static std::atomic<bool> g_shortcutsOn{false};
static std::atomic<int> g_physMods{0};         // held modifiers, from real key events (see ShortcutKeysHook)
static std::atomic<bool> g_capturing{false};   // the Patches page is waiting for keys: the hook keeps out
static const UINT WM_SHORTCUT = WM_APP + 0x3c1;
static HWND g_shortcutWnd = nullptr;

static std::wstring VkName(UINT vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, (wchar_t)vk);
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    static const std::pair<UINT, const wchar_t*> names[] = {
        {VK_TAB, L"Tab"},       {VK_RETURN, L"Enter"},    {VK_SPACE, L"Space"},   {VK_LEFT, L"Left"},
        {VK_RIGHT, L"Right"},   {VK_UP, L"Up"},           {VK_DOWN, L"Down"},     {VK_PRIOR, L"PageUp"},
        {VK_NEXT, L"PageDown"}, {VK_HOME, L"Home"},       {VK_END, L"End"},       {VK_INSERT, L"Insert"},
        {VK_DELETE, L"Delete"}, {VK_OEM_PLUS, L"="},      {VK_OEM_MINUS, L"-"},   {VK_OEM_COMMA, L","},
        {VK_OEM_PERIOD, L"."},  {VK_OEM_1, L";"},         {VK_OEM_2, L"/"},       {VK_OEM_3, L"`"},
        {VK_OEM_4, L"["},       {VK_OEM_5, L"\\"},        {VK_OEM_6, L"]"},       {VK_OEM_7, L"'"},
        {VK_MULTIPLY, L"Num*"}, {VK_ADD, L"Num+"},        {VK_SUBTRACT, L"Num-"}, {VK_DIVIDE, L"Num/"}};
    for (auto& [v, n] : names)
        if (v == vk) return n;
    wchar_t buf[16];
    swprintf(buf, 16, L"0x%02X", vk);
    return buf;
}

static std::wstring ComboText(const KeyCombo& c) {
    if (c.off) return L"Off";
    std::wstring s;
    if (c.ctrl) s += L"Ctrl+";
    if (c.alt) s += L"Alt+";
    if (c.shift) s += L"Shift+";
    return s + VkName(c.vk);
}

static bool ParseCombo(const std::wstring& text, KeyCombo& out) {
    out = {};
    if (text == L"Off") return out.off = true, true;
    std::wstring rest = text;
    for (;;) {
        if (rest.rfind(L"Ctrl+", 0) == 0) out.ctrl = true, rest.erase(0, 5);
        else if (rest.rfind(L"Alt+", 0) == 0) out.alt = true, rest.erase(0, 4);
        else if (rest.rfind(L"Shift+", 0) == 0) out.shift = true, rest.erase(0, 6);
        else break;
    }
    if (rest.rfind(L"0x", 0) == 0) {
        out.vk = (UINT)wcstoul(rest.c_str() + 2, nullptr, 16);
        return out.vk > 0 && out.vk < 256;
    }
    for (UINT v = 1; v < 256; v++)
        if (!IsModifierKey(v) && VkName(v) == rest) return out.vk = v, true;
    return false;
}

// Your changed shortcuts: id -> keys text ("Off" when switched off).
static std::map<std::wstring, std::wstring> ShortcutChanges() {
    std::map<std::wstring, std::wstring> m;
    std::wstring v = Engine_TweakValue(L"shortcuts");
    size_t start = 0;
    while (start <= v.size()) {
        size_t bar = v.find(L'|', start);
        std::wstring item = v.substr(start, bar == std::wstring::npos ? std::wstring::npos : bar - start);
        if (auto eq = item.find(L'='); eq != std::wstring::npos && eq > 0) m[item.substr(0, eq)] = item.substr(eq + 1);
        if (bar == std::wstring::npos) break;
        start = bar + 1;
    }
    return m;
}

// keys empty: back to Dia's own.
static void SaveShortcut(const std::wstring& id, const std::wstring& keys) {
    auto m = ShortcutChanges();
    if (keys.empty()) m.erase(id);
    else m[id] = keys;
    std::wstring value;
    for (auto& d : kShortcuts)
        if (auto it = m.find(d.id); it != m.end()) value += (value.empty() ? L"" : L"|") + std::wstring(d.id) + L"=" + it->second;
    Engine_SetTweak(L"shortcuts", true, &value);
}

// Rebuilds what the keyboard hook uses whenever the setting changes. True when there's anything to do.
static bool RefreshRemaps() {
    bool on = Engine_TweakOn(L"shortcuts");
    std::wstring source = on ? Engine_TweakValue(L"shortcuts") : L"";
    std::lock_guard<std::mutex> lk(g_keysMx);
    if (source != g_remapSource) {
        g_remapSource = source;
        g_remaps.clear();
        g_blocked.clear();
        if (on) {
            auto m = ShortcutChanges();
            for (auto& d : kShortcuts) {
                auto it = m.find(d.id);
                KeyCombo dia, mine;
                if (it == m.end() || !ParseCombo(d.keys, dia) || !ParseCombo(it->second, mine) || mine == dia) continue;
                g_blocked.push_back(dia);
                if (!mine.off) g_remaps.push_back({mine, dia});
            }
            Log("shortcuts: %d of your keys, %d of Dia's stopped", (int)g_remaps.size(), (int)g_blocked.size());
        }
    }
    return !g_remaps.empty() || !g_blocked.empty();
}

// From a hook: is this one of your keys (-> *to) or one of Dia's that you moved (-> blocked)?
static bool MatchRemap(const KeyCombo& pressed, KeyCombo* to, bool* blocked) {
    std::lock_guard<std::mutex> lk(g_keysMx);
    for (auto& r : g_remaps)
        if (r.from == pressed) return *to = r.to, *blocked = false, true;
    for (auto& b : g_blocked)
        if (b == pressed) return *blocked = true, true;
    return false;
}

static KeyCombo PhysicalCombo(DWORD vk) {
    KeyCombo c;
    c.vk = vk;
    int mods = g_physMods;
    c.ctrl = mods & 3;
    c.alt = mods & 12;
    c.shift = mods & 48;
    return c;
}

// The Shortcuts patch has this key, with the modifiers held now (Floating new tab's hook leaves it alone).
static bool ShortcutClaims(DWORD vk) {
    if (!g_shortcutsOn || g_capturing) return false;
    KeyCombo to;
    bool blocked = false;
    return MatchRemap(PhysicalCombo(vk), &to, &blocked);
}

// Presses Dia's keys for a shortcut: lets go of held modifiers it doesn't use, presses the ones it does.
static void SendCombo(const KeyCombo& t) {
    std::vector<INPUT> in;
    auto key = [&](WORD vk, bool down) {
        INPUT i{};
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = vk;
        if (!down) i.ki.dwFlags |= KEYEVENTF_KEYUP;
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT ||
            vk == VK_HOME || vk == VK_END || vk == VK_INSERT || vk == VK_DELETE)
            i.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        in.push_back(i);
    };
    bool hc = GetAsyncKeyState(VK_CONTROL) & 0x8000, ha = GetAsyncKeyState(VK_MENU) & 0x8000,
         hs = GetAsyncKeyState(VK_SHIFT) & 0x8000;
    if (hc && !t.ctrl) key(VK_CONTROL, false);
    if (ha && !t.alt) key(VK_MENU, false);
    if (hs && !t.shift) key(VK_SHIFT, false);
    if (t.ctrl && !hc) key(VK_CONTROL, true);
    if (t.alt && !ha) key(VK_MENU, true);
    if (t.shift && !hs) key(VK_SHIFT, true);
    key((WORD)t.vk, true);
    key((WORD)t.vk, false);
    if (t.shift && !hs) key(VK_SHIFT, false);
    if (t.alt && !ha) key(VK_MENU, false);
    if (t.ctrl && !hc) key(VK_CONTROL, false);
    SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}

static WPARAM PackCombo(const KeyCombo& c) {
    return c.vk | (c.ctrl ? 0x10000 : 0) | (c.alt ? 0x20000 : 0) | (c.shift ? 0x40000 : 0);
}
static KeyCombo UnpackCombo(WPARAM w) {
    KeyCombo c;
    c.vk = (UINT)(w & 0xffff);
    c.ctrl = w & 0x10000;
    c.alt = w & 0x20000;
    c.shift = w & 0x40000;
    return c;
}

static int ModBit(DWORD vk) {
    switch (vk) {
    case VK_LCONTROL: return 1;
    case VK_RCONTROL: return 2;
    case VK_LMENU: return 4;
    case VK_RMENU: return 8;
    case VK_LSHIFT: return 16;
    case VK_RSHIFT: return 32;
    }
    return 0;
}

// Low-level keyboard hook on its own thread (llhook.h): no XAML here, only the state above.
static LRESULT CALLBACK ShortcutKeysHook(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(nullptr, code, wp, lp);
    auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
    bool injected = k->flags & LLKHF_INJECTED;
    bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
    // Modifiers you're physically holding, from real key events only: a shortcut lets go of held modifiers
    // its target doesn't use (SendCombo), so Windows' own state can say "up" while you still hold them.
    if (int bit = ModBit(k->vkCode); bit && !injected) {
        if (down) g_physMods |= bit;
        else g_physMods &= ~bit;
    }
    if (!down || injected || IsModifierKey(k->vkCode) || g_capturing || !DiaIsForeground())
        return CallNextHookEx(nullptr, code, wp, lp);
    KeyCombo to;
    bool blocked = false;
    if (MatchRemap(PhysicalCombo(k->vkCode), &to, &blocked)) {
        if (!blocked) PostMessageW(g_shortcutWnd, WM_SHORTCUT, PackCombo(to), 0);
        return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static void StartNewTabMode();
static LRESULT CALLBACK ShortcutMsgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    try {
        if (msg == WM_SHORTCUT) {
            KeyCombo c = UnpackCombo(wp);
            // Your key for New tab gets the floating bar, as Dia's Ctrl+T does with Floating new tab bar on.
            if (c.vk == 'T' && c.ctrl && !c.alt && !c.shift && Engine_TweakOn(L"floatingNewTab")) StartNewTabMode();
            else SendCombo(c);
        }
    } catch (...) {
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LowLevelHookThread g_shortcutHooks;

// The hook while you've changed a shortcut (and the patch is on); none otherwise.
static void UpdateShortcutKeys() {
    bool on = Engine_TweakOn(L"shortcuts") && RefreshRemaps();
    g_shortcutsOn = on;
    static DWORD owner = 0;
    if (!owner) {
        if (!on) return;
        owner = GetCurrentThreadId();
        WNDCLASSW wc{};
        wc.lpfnWndProc = ShortcutMsgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksShortcutKeys";
        RegisterClassW(&wc);
        g_shortcutWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    }
    if (GetCurrentThreadId() != owner) return;
    static bool failed = false;
    if (!on) failed = false;
    if (on == g_shortcutHooks.Running() || (on && failed)) return;
    if (!on) {
        g_shortcutHooks.Stop();
        g_physMods = 0;
        Log("shortcuts: hook off");
    } else if (!g_shortcutHooks.Start(nullptr, ShortcutKeysHook)) {
        failed = true;
        Log("shortcuts: hook failed %lu", g_shortcutHooks.Error());
    } else {
        // Modifiers already held when the hook starts aren't seen going down: start from Windows' state.
        int mods = 0;
        if (GetAsyncKeyState(VK_LCONTROL) & 0x8000) mods |= 1;
        if (GetAsyncKeyState(VK_RCONTROL) & 0x8000) mods |= 2;
        if (GetAsyncKeyState(VK_LMENU) & 0x8000) mods |= 4;
        if (GetAsyncKeyState(VK_RMENU) & 0x8000) mods |= 8;
        if (GetAsyncKeyState(VK_LSHIFT) & 0x8000) mods |= 16;
        if (GetAsyncKeyState(VK_RSHIFT) & 0x8000) mods |= 32;
        g_physMods = mods;
        Log("shortcuts: hook on");
    }
}

// One shortcut's row on the Patches page: its name and Dia's keys, a button showing yours (press it, then
// the new keys), and Reset when it's changed.
static mux::FrameworkElement ShortcutRow(const ShortcutDef& d) {
    auto changes = ShortcutChanges();
    auto it = changes.find(d.id);
    std::wstring current = it != changes.end() ? it->second : d.keys;

    muxc::Grid row;
    row.Padding({16, 10, 16, 10});
    muxc::ColumnDefinition c0, c1, c2;
    c0.Width({1, mux::GridUnitType::Star});
    c1.Width(mux::GridLengthHelper::Auto());
    c2.Width(mux::GridLengthHelper::Auto());
    row.ColumnDefinitions().Append(c0);
    row.ColumnDefinitions().Append(c1);
    row.ColumnDefinitions().Append(c2);
    muxc::StackPanel text;
    text.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::TextBlock title;
    title.Text(d.title);
    muxc::TextBlock sub;
    sub.Text(std::wstring(L"Dia: ") + d.keys);
    sub.FontSize(12);
    sub.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
    text.Children().Append(title);
    text.Children().Append(sub);
    row.Children().Append(text);

    muxc::Button reset;
    reset.Content(box_value(L"Reset"));
    reset.Margin({0, 0, 8, 0});
    reset.VerticalAlignment(mux::VerticalAlignment::Center);
    reset.Visibility(it != changes.end() ? mux::Visibility::Visible : mux::Visibility::Collapsed);
    muxc::Grid::SetColumn(reset, 1);
    row.Children().Append(reset);

    muxc::Button keys;
    keys.MinWidth(130);
    keys.Content(box_value(current));
    keys.VerticalAlignment(mux::VerticalAlignment::Center);
    keys.IsEnabled(!Engine_SafeMode());
    muxc::Grid::SetColumn(keys, 2);
    row.Children().Append(keys);
    mux::Automation::AutomationProperties::SetName(keys, std::wstring(L"Keys for ") + d.title);

    std::wstring id = d.id, dia = d.keys;
    auto capturing = std::make_shared<bool>(false);
    auto wkeys = winrt::make_weak(keys);
    auto wreset = winrt::make_weak(reset);
    auto show = [wkeys, wreset, dia](const std::wstring& now) {
        if (auto k = wkeys.get()) k.Content(box_value(now));
        if (auto r = wreset.get()) r.Visibility(now != dia ? mux::Visibility::Visible : mux::Visibility::Collapsed);
    };
    keys.Click([capturing, wkeys](auto&&, auto&&) {
        *capturing = true;
        g_capturing = true;
        if (auto k = wkeys.get()) k.Content(box_value(L"Press keys\x2026 (Esc cancels, Backspace turns off)"));
    });
    auto stop = [capturing, id, dia, show](const std::wstring& saved) {
        *capturing = false;
        g_capturing = false;
        auto m = ShortcutChanges();
        auto it = m.find(id);
        show(!saved.empty() ? saved : it != m.end() ? it->second : dia);
    };
    keys.PreviewKeyDown([capturing, id, dia, stop, wkeys](auto&&, muxi::KeyRoutedEventArgs const& e) {
        if (!*capturing) return;
        e.Handled(true);
        UINT vk = (UINT)e.Key();
        if (IsModifierKey(vk)) return;  // wait for the key that goes with them
        if (vk == VK_ESCAPE) return stop(L"");
        KeyCombo c;
        if (vk == VK_BACK) {
            c.off = true;
        } else {
            c.vk = vk;
            c.ctrl = GetKeyState(VK_CONTROL) & 0x8000;
            c.alt = GetKeyState(VK_MENU) & 0x8000;
            c.shift = GetKeyState(VK_SHIFT) & 0x8000;
            // Alone (or with only Shift), the key is taken from typing everywhere in Dia. Fine for F-keys and
            // punctuation you choose to give up; not for letters, digits or keys you move with.
            bool typing = (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) ||
                          vk == VK_SPACE || vk == VK_RETURN || vk == VK_TAB || (vk >= VK_PRIOR && vk <= VK_DOWN) ||
                          vk == VK_INSERT || vk == VK_DELETE;
            if (!c.ctrl && !c.alt && typing) {
                if (auto k = wkeys.get()) k.Content(box_value(L"Letters, digits and Space need Ctrl or Alt (Esc cancels)"));
                return;
            }
        }
        std::wstring text = ComboText(c);
        SaveShortcut(id, text == dia ? L"" : text);
        stop(text);
    });
    keys.LostFocus([capturing, stop](auto&&, auto&&) {
        if (*capturing) stop(L"");
    });
    keys.Unloaded([capturing](auto&&, auto&&) {  // the page closed or was rebuilt mid-recording
        if (*capturing) *capturing = false, g_capturing = false;
    });
    reset.Click([id, dia, show](auto&&, auto&&) {
        SaveShortcut(id, L"");
        show(dia);
    });
    return row;
}

static mux::FrameworkElement ShortcutsSection() {
    std::vector<mux::FrameworkElement> rows;
    for (auto& t : Engine_Tweaks())
        if (t.key == L"shortcuts") {
            TweakInfo shown = t;
            shown.value.clear();  // the encoded keys aren't for editing as text; the rows below are
            rows.push_back(Row(shown));
        }
    if (rows.empty()) return nullptr;
    for (auto& d : kShortcuts) rows.push_back(ShortcutRow(d));
    return Section(L"Shortcuts", rows);
}

// Tab rows on this thread (all of them: other spaces' too, folders' too), counted when the tree changes.
static int CountTabRows() {
    std::set<void*> seen;
    for (auto h : FindNodes(L"RowsPanel"))
        if (auto rows = Obj<mux::FrameworkElement>(h))
            FirstIn(rows, [&](const mux::FrameworkElement& fe) {
                if (auto uc = fe.try_as<muxc::UserControl>())
                    if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5)
                        seen.insert(winrt::get_abi(fe));
                return false;
            });
    return (int)seen.size();
}

// Dia's own text box (or rich box) focused in the active window, with something to undo.
static bool FocusedTextCanUndo() {
    HWND fg = GetForegroundWindow();
    std::set<void*> roots;
    for (auto h : FindNodes(L"RowsPanel")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        auto root = fe ? fe.XamlRoot() : nullptr;
        if (!root || !roots.insert(winrt::get_abi(root)).second || TopWindowFor(root) != fg) continue;
        auto f = mux::Input::FocusManager::GetFocusedElement(root);
        if (auto tb = f.try_as<muxc::TextBox>()) return tb.CanUndo();
        if (auto rb = f.try_as<muxc::RichEditBox>()) return rb.Document().CanUndo();
        return false;
    }
    return false;
}

static void UpdateUndoClose() {
    static thread_local unsigned long long revision = 0;
    static thread_local int rows = -1;
    static thread_local ULONGLONG peekSeen = 0;
    if (!g_undoClose) {
        rows = -1;
        return;
    }
    if (PeekWindowShown()) peekSeen = GetTickCount64();  // (Peek closes its own tab: not one to bring back)
    if (g_undoArmed) g_textUndo = FocusedTextCanUndo();
    auto rev = Engine_TreeRevision();
    if (rev == revision && rows >= 0) return;
    revision = rev;
    int n = CountTabRows();
    if (rows >= 0 && n < rows && GetTickCount64() - peekSeen > 1500) {
        g_textUndo = FocusedTextCanUndo();
        g_undoArmed = true;
        Log("undo close: %d -> %d tab rows, Ctrl+Z reopens", rows, n);
    }
    rows = n;
}

// The empty-bar mode ends when the command bar closes. (And the key hook hears where it stands.)
static void UpdateNewTabMode() {
    if (t_newTabMode && !t_clearToken && !FocusedQueryBox()) t_newTabMode = false;
    g_arcEnterSubmits = t_newTabMode && !t_clearToken;  // (the box is focused: just checked)
}

// ---------------------------------------------------------------- Toolbar in the title bar
// Dia builds a toolbar into every tab's pane, inside the pane's rounded border, so it scales and shows the
// pane's outline when a side panel opens. Here the shown tab's whole toolbar (NavigationBarHost, the real
// element, so everything in it keeps working) moves into a row of its own at the top of the window grid,
// above the page and side panels; the pane's toolbar row is closed up, so the page card starts below it.
// Switching tabs moves the new tab's toolbar up and gives the old one back. Split view keeps Dia's own
// layout (a toolbar in each pane, in the sidebar's colors): while more than one pane shows, the toolbar
// goes back to its pane (TitleBarMoveOn is off then, and the rules have state!=split).

struct TopTabCanvasOffset {
    muxc::Canvas el{nullptr};
    SavedProp margin;
    int64_t token = 0;
    bool changing = false;
};

struct TitleBarState {
    winrt::weak_ref<muxc::Grid> main;       // the window grid holding ContentGroup
    muxc::Grid host{nullptr};               // our row
    winrt::weak_ref<mux::FrameworkElement> bar;   // the toolbar we moved
    winrt::weak_ref<muxc::Grid> from;       // its pane's NavigationChromeHost
    uint32_t index = 0;
    double rowMax = 0;                      // that pane's toolbar row's MaxHeight, as Dia had it (its Height
    // is held by Dia, so the row is capped at 0 instead). Held strongly: a weak reference to a
    // RowDefinition doesn't resolve, which left the row at 0 (no toolbar) after the tweak went off.
    muxc::RowDefinition row{nullptr};
    double barHeight = 0;                   // the toolbar's height in its pane: our row's MinHeight
    // The sidebar's top row (menu, space name, tab search), lifted as far as the toolbar so they stay level.
    winrt::weak_ref<mux::FrameworkElement> header;
    mux::Thickness headerDia{}, headerOurs{};  // its margin as Dia had it, and as we set it
    bool headerLifted = false;
    // Top tabs: borrow the whole native paging scroller (tabs, spaces and Tidy), not individual tabs.
    winrt::weak_ref<muxc::ScrollViewer> tabs;
    winrt::weak_ref<muxc::Panel> tabsFrom;
    uint32_t tabsIndex = 0;
    SavedProp tabsRow, toolbarGridRow, topBarMargin;
    mux::Thickness topBarBase{};
    muxc::StackPanel chrome{nullptr};
    winrt::weak_ref<muxc::Canvas> chromeFrom;
    std::vector<std::pair<muxc::Button, uint32_t>> chromeButtons;
    std::vector<TopTabCanvasOffset> tabCanvases;
    double tabCanvasInset = 0;
    std::vector<SavedProp> compact;
};
static thread_local std::vector<TitleBarState> t_titleBars;

static void RestoreTitleCompact(TitleBarState& st) {
    for (auto it = st.compact.rbegin(); it != st.compact.rend(); ++it) PutBack(*it);
    st.compact.clear();
    if (st.host && st.host.RowDefinitions().Size()) {
        auto row = st.host.RowDefinitions().GetAt(0);
        row.Height(mux::GridLengthHelper::Auto());
        row.MaxHeight(std::numeric_limits<double>::infinity());
        row.MinHeight(st.barHeight);
    }
}

static void TitleSet(TitleBarState& st, const mux::FrameworkElement& fe, const mux::DependencyProperty& dp,
                     const wf::IInspectable& value) {
    if (!fe) return;
    bool known = false;
    for (auto& saved : st.compact) if (saved.el.get() == fe && saved.dp == dp) { known = true; break; }
    if (!known) st.compact.push_back(SaveProp(fe, dp));
    fe.SetValue(dp, value);
}

static void RestoreTopTabInset(TitleBarState& st) {
    for (auto& offset : st.tabCanvases) {
        offset.el.UnregisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(), offset.token);
        PutBack(offset.margin);
    }
    st.tabCanvases.clear();
    st.tabCanvasInset = 0;
}

static void ReturnTopChrome(TitleBarState& st) {
    RestoreTopTabInset(st);
    if (st.chrome) {
        auto from = st.chromeFrom.get();
        for (auto& [button, index] : st.chromeButtons) {
            Detach(button, st.chrome);
            if (from) from.Children().InsertAt((std::min)(index, from.Children().Size()), button);
        }
        Detach(st.chrome, st.host);
    }
    st.chromeButtons.clear();
    st.chromeFrom = nullptr;
    st.chrome = nullptr;
}

static void PlaceTopChrome(TitleBarState& st, const mux::FrameworkElement& strip) {
    if (st.chrome && st.chromeFrom.get() && muxm::VisualTreeHelper::GetParent(st.chromeFrom.get()) == strip) return;
    ReturnTopChrome(st);
    muxc::Canvas canvas{nullptr};
    // Dia's first tab-strip canvas contains the native logo and chevron as its only direct buttons.
    // Its nested canvas holds the tabs; a separate overlay canvas holds the space picker.
    // Borrow only those two controls, keeping their own handlers, automation names and attached positions.
    std::vector<std::pair<muxc::Button, uint32_t>> buttons;
    int count = muxm::VisualTreeHelper::GetChildrenCount(strip);
    for (int c = 0; c < count; ++c) {
        auto candidate = muxm::VisualTreeHelper::GetChild(strip, c).try_as<muxc::Canvas>();
        if (!candidate) continue;
        buttons.clear();
        for (uint32_t i = 0; i < candidate.Children().Size(); ++i)
            if (auto button = candidate.Children().GetAt(i).try_as<muxc::Button>(); button && button.Name().empty())
                buttons.push_back({button, i});
        if (buttons.size() == 2) { canvas = candidate; break; }
    }
    if (!canvas) return;  // another native layout: leave its controls alone
    st.chrome = muxc::StackPanel();
    st.chrome.Name(L"diatweaksTopChrome");
    st.chrome.Orientation(muxc::Orientation::Horizontal);
    st.chrome.Spacing(4);
    st.chrome.HorizontalAlignment(mux::HorizontalAlignment::Left);
    st.chrome.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Canvas::SetZIndex(st.chrome, 110);
    st.chromeFrom = winrt::make_weak(canvas);
    st.chromeButtons = buttons;
    st.host.Children().Append(st.chrome);
    for (auto& [button, index] : st.chromeButtons) {
        Detach(button, canvas);
        st.chrome.Children().Append(button);
    }
}

static void RemoveTopTabInset(TitleBarState& st, const mux::FrameworkElement& strip) {
    auto content = st.chromeFrom.get();
    if (!content || !strip) return;
    auto grid = strip.try_as<muxc::Panel>();
    if (!grid) return;
    for (auto it = st.tabCanvases.begin(); it != st.tabCanvases.end();) {
        uint32_t index;
        if (grid.Children().IndexOf(it->el, index)) { ++it; continue; }
        it->el.UnregisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(), it->token);
        PutBack(it->margin);
        it = st.tabCanvases.erase(it);
    }
    if (st.tabCanvasInset <= 0) {
        // Canvas can have zero size while its positioned children remain visible. Measure the
        // first real item across both regular and pinned sections, ignoring their wrapper bounds.
        double first = std::numeric_limits<double>::infinity();
        std::function<void(const muxc::Canvas&, int)> scan = [&](const muxc::Canvas& canvas, int depth) {
            if (depth > 5) return;
            for (auto const& child : canvas.Children()) {
                auto fe = child.try_as<mux::FrameworkElement>();
                if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.Opacity() == 0) continue;
                if (auto nested = fe.try_as<muxc::Canvas>()) scan(nested, depth + 1);
                else if (fe.ActualWidth() > 0 && fe.ActualHeight() > 0)
                    first = (std::min)(first, (double)fe.TransformToVisual(strip).TransformPoint({0, 0}).X);
            }
        };
        scan(content, 0);
        if (!std::isfinite(first) || first <= 4) return;
        st.tabCanvasInset = first - 4;
    }
    // Pinned tabs, ordinary tabs, the picker and closing-tab animations share one coordinate system.
    // Shift every native layer together so their relative positions and hit areas stay aligned.
    for (auto const& child : grid.Children()) {
        auto canvas = child.try_as<muxc::Canvas>();
        if (!canvas) continue;
        bool known = false;
        for (auto& offset : st.tabCanvases) known |= offset.el == canvas;
        if (known) continue;
        TopTabCanvasOffset offset;
        offset.el = canvas;
        offset.margin = SaveProp(canvas, mux::FrameworkElement::MarginProperty());
        offset.token = canvas.RegisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(),
            [](mux::DependencyObject const& o, auto&&) {
                for (auto& state : t_titleBars)
                    for (auto& offset : state.tabCanvases) {
                        if (offset.el != o || offset.changing) continue;
                        offset.margin = SaveProp(offset.el, mux::FrameworkElement::MarginProperty());
                        auto margin = offset.el.Margin();
                        margin.Left -= state.tabCanvasInset;
                        offset.changing = true;
                        offset.el.Margin(margin);
                        offset.changing = false;
                    }
            });
        st.tabCanvases.push_back(offset);
        auto margin = canvas.Margin();
        margin.Left -= st.tabCanvasInset;
        st.tabCanvases.back().changing = true;
        canvas.Margin(margin);
        st.tabCanvases.back().changing = false;
    }
}

static double ToolbarHeightChoice() {
    auto value = Engine_TweakValue(L"toolbarHeight");
    if (value == L"32") return 32;
    if (value == L"36") return 36;
    if (value == L"40") return 40;
    return 36;
}

static void CompactTitleBar(TitleBarState& st) {
    auto bar = st.bar.get();
    if (!bar) { RestoreTitleCompact(st); return; }
    double height = ToolbarHeightChoice();
    // Match the compact toolbar in its native pane, with two pixels above and below.
    double controlHeight = (std::min)(32.0, height - 4);
    double hoverHeight = controlHeight;
    auto row = st.host.RowDefinitions().GetAt(0);
    if (row.MinHeight() > height) row.MinHeight(height);
    if (row.MaxHeight() != height) row.MaxHeight(height);
    if (row.MinHeight() != height) row.MinHeight(height);
    auto rowHeight = row.Height();
    if (rowHeight.GridUnitType != mux::GridUnitType::Pixel || rowHeight.Value != height)
        row.Height({height, mux::GridUnitType::Pixel});
    auto size = [&](const mux::FrameworkElement& fe, double height) {
        if (!fe) return;
        TitleSet(st, fe, mux::FrameworkElement::MinHeightProperty(), winrt::box_value(0.0));
        TitleSet(st, fe, mux::FrameworkElement::HeightProperty(), winrt::box_value(height));
        TitleSet(st, fe, mux::FrameworkElement::MaxHeightProperty(), winrt::box_value(height));
    };
    size(bar, height);
    if (auto navigation = FindByName(bar, L"NavigationBarContent").try_as<muxc::Grid>()) {
        auto padding = navigation.Padding();
        TitleSet(st, navigation, muxc::Grid::PaddingProperty(),
                 winrt::box_value(mux::Thickness{padding.Left, 0, padding.Right, 0}));
    }
    // Keep the address host's layout slot the same height as the controls.
    if (auto address = FindByName(bar, L"AssistantBarHost"))
        if (auto slot = muxm::VisualTreeHelper::GetParent(address).try_as<muxc::Grid>()) {
            size(slot, controlHeight);
            TitleSet(st, slot, mux::FrameworkElement::VerticalAlignmentProperty(),
                     winrt::box_value(mux::VerticalAlignment::Center));
        }
    for (auto name : {L"NavigationBarContent", L"diatweaksArcWinStrip", L"diatweaksArcWinPill", L"AssistantBarHost", L"AssistantBar", L"TitleGrid", L"UrlBarHitTarget"}) {
        auto fe = FindByName(bar, name);
        if (!fe) continue;
        auto elementName = std::wstring_view(name);
        size(fe, elementName == L"NavigationBarContent" ? height :
                 elementName == L"diatweaksArcWinPill" ? hoverHeight : controlHeight);
        // The centered URL layout owns the pill's margin and changes it as the site changes.
        if (elementName != L"diatweaksArcWinPill") {
            auto m = fe.Margin();
            // Dia gives its toolbar a right margin for the window buttons when it thinks they're beside it;
            // up here the title bar already leaves their room (ReserveTitleButtons), so it went twice and the
            // page buttons (downloads, chat) stood 120 px off the window buttons.
            double right = elementName == L"NavigationBarContent" ? 0 : m.Right;
            TitleSet(st, fe, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{m.Left, 0, right, 0}));
        }
        TitleSet(st, fe, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Center));
    }
    if (height == 32 && !Engine_TweakOn(L"arcUrlBar"))
        if (auto editor = FindByName(bar, L"AddressRichEditBox"))
            if (auto offset = editor.RenderTransform().try_as<muxm::TranslateTransform>(); offset && std::abs(offset.Y()) > 0.1) {
                muxm::TranslateTransform centered;
                centered.X(offset.X());
                centered.Y(0);
                TitleSet(st, editor, mux::UIElement::RenderTransformProperty(), centered);
            }
    std::function<void(const mux::DependencyObject&)> buttons = [&](const mux::DependencyObject& parent) {
        if (auto button = parent.try_as<muxc::Button>()) {
            size(button, controlHeight);
            TitleSet(st, button, muxc::Control::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
            if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
                TitleSet(st, root, muxc::Grid::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
            if (auto background = FindByName(button, L"BackgroundBorder")) {
                size(background, hoverHeight);
                TitleSet(st, background, muxc::Border::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
                auto margin = background.Margin();
                TitleSet(st, background, mux::FrameworkElement::MarginProperty(),
                    winrt::box_value(mux::Thickness{margin.Left, 0, margin.Right, 0}));
                TitleSet(st, background, mux::FrameworkElement::VerticalAlignmentProperty(),
                    winrt::box_value(mux::VerticalAlignment::Center));
            }
        }
        int n = muxm::VisualTreeHelper::GetChildrenCount(parent);
        for (int i = 0; i < n; ++i) buttons(muxm::VisualTreeHelper::GetChild(parent, i));
    };
    buttons(bar);
    for (auto& [button, index] : st.chromeButtons) {
        size(button, controlHeight);
        TitleSet(st, button, mux::FrameworkElement::MinWidthProperty(), winrt::box_value(0.0));
        TitleSet(st, button, mux::FrameworkElement::WidthProperty(), winrt::box_value(32.0));
        TitleSet(st, button, mux::FrameworkElement::MaxWidthProperty(), winrt::box_value(32.0));
        TitleSet(st, button, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{0, 0, 0, 0}));
        TitleSet(st, button, muxc::Control::PaddingProperty(), winrt::box_value(mux::Thickness{0, 0, 0, 0}));
        TitleSet(st, button, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Center));
        TitleSet(st, button, muxc::Control::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
        if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
            TitleSet(st, root, muxc::Grid::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
    }
}

static void ReturnTopTabs(TitleBarState& st) {
    RestoreTitleCompact(st);
    ReturnTopChrome(st);
    auto tabs = st.tabs.get();
    if (tabs) {
        Detach(tabs, st.host);
        PutBack(st.tabsRow);
        if (auto from = st.tabsFrom.get())
            from.Children().InsertAt((std::min)(st.tabsIndex, from.Children().Size()), tabs);
    }
    st.tabs = nullptr;
    st.tabsFrom = nullptr;
    st.tabsRow = {};
    if (st.host && st.host.RowDefinitions().Size() > 1) st.host.RowDefinitions().GetAt(1).MinHeight(0);
    PutBack(st.topBarMargin);
    st.topBarMargin = {};
}

// The strip is in a separate overlay beside the page grid. Moving its paging scroller into row 1 of
// our host makes that grid reserve both rows, while closing the old pane-toolbar row keeps the page at
// the same height. The scroller's controls and data bindings stay intact.
static bool PlaceTopTabs(TitleBarState& st, const mux::XamlRoot& root) {
    mux::FrameworkElement strip{nullptr};
    for (auto h : FindNodes(L"TabStripContentHost")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.XamlRoot() == root && ShownOnScreen(fe)) { strip = fe; break; }
    }
    muxc::ScrollViewer tabs{nullptr};
    for (mux::DependencyObject p = strip; p; p = muxm::VisualTreeHelper::GetParent(p))
        if (auto sv = p.try_as<muxc::ScrollViewer>(); sv && sv.Name() == L"SpacePagingScrollViewer") {
            tabs = sv;
            break;
        }
    if (!tabs) { ReturnTopTabs(st); return false; }
    if (st.tabs.get() == tabs) {
        // The original overlay can be hidden when Dia switches to its sidebar layout. The borrowed
        // scroller no longer inherits that visibility, so check the original ancestors as well. Their
        // size is intentionally ignored: removing the scroller can leave that overlay empty.
        auto from = st.tabsFrom.get();
        bool visible = from && from.IsLoaded() && from.XamlRoot() == root;
        for (mux::DependencyObject p = from; visible && p; p = muxm::VisualTreeHelper::GetParent(p))
            if (auto fe = p.try_as<mux::FrameworkElement>())
                visible = fe.Visibility() == mux::Visibility::Visible && fe.Opacity() > 0;
        if (!visible) { ReturnTopTabs(st); return false; }
    }
    if (st.tabs.get() != tabs) {
        ReturnTopTabs(st);
        auto from = muxm::VisualTreeHelper::GetParent(tabs).try_as<muxc::Panel>();
        uint32_t index;
        if (!from || !from.Children().IndexOf(tabs, index)) return false;
        double height = (std::max)(tabs.ActualHeight(), strip.ActualHeight());
        if (height < 1) return false;  // wait for Dia's native row to be measured before borrowing it
        st.tabs = winrt::make_weak(tabs);
        st.tabsFrom = winrt::make_weak(from);
        st.tabsIndex = index;
        st.tabsRow = SaveProp(tabs, muxc::Grid::RowProperty());
        // ScrollViewer reports zero desired height in an Auto row: retain the height its native row gave it.
        st.host.RowDefinitions().GetAt(1).MinHeight(height);
        from.Children().RemoveAt(index);
        muxc::Grid::SetRow(tabs, 1);
        st.host.Children().Append(tabs);
        Log("title bar: native top tabs moved below toolbar");
    }
    PlaceTopChrome(st, strip);
    RemoveTopTabInset(st, strip);
    return true;
}

static void ReserveTitleButtons(TitleBarState& st, const muxc::Grid& main, bool topTabs) {
    auto bar = st.bar.get();
    if (!bar) return;
    if (st.topBarMargin.el.get() != bar) {
        PutBack(st.topBarMargin);
        st.topBarMargin = SaveProp(bar, mux::FrameworkElement::MarginProperty());
        st.topBarBase = bar.Margin();
    }
    double reserve = 0;
    if (!Engine_TweakOn(L"hideWindowButtons"))
        for (auto h : FindNodes(L"MinimizeButton"))
            if (auto button = Obj<mux::FrameworkElement>(h); button && button.XamlRoot() == main.XamlRoot() &&
                button.ActualWidth() > 0) {
                reserve = (std::max)(0.0, main.ActualWidth() - button.TransformToVisual(main).TransformPoint({0, 0}).X);
                break;
            }
    auto want = st.topBarBase;
    if (topTabs && st.chrome) {
        st.chrome.Measure({std::numeric_limits<float>::infinity(), 32});
        double inset = 0;
        for (auto name : {L"SidebarToggleButton", L"BackButton", L"ForwardButton", L"ReloadButton"})
            if (auto first = FindByName(bar, name); first && first.Visibility() == mux::Visibility::Visible && first.ActualWidth() > 0) {
                inset = first.TransformToVisual(bar).TransformPoint({0, 0}).X;
                break;
            }
        want.Left += st.chrome.DesiredSize().Width + (std::max)(0.0, 4.0 - inset);
    }
    if (topTabs) want.Right += reserve;
    else want.Right = (std::max)(want.Right, reserve);
    auto cur = bar.Margin();
    if (std::abs(cur.Left - want.Left) > 0.5 || std::abs(cur.Right - want.Right) > 0.5) bar.Margin(want);
}

// lift: how far the toolbar was pulled up (0: not, or nothing up here). Dia's margin goes back at 0.
static void LiftSidebarHeader(TitleBarState& st, const mux::XamlRoot& root, double lift) {
    auto header = st.header.get();
    if (st.headerLifted && (!header || header.XamlRoot() != root)) {  // gone, or Dia made a new one
        if (header) header.Margin(st.headerDia);
        st.headerLifted = false, st.header = nullptr, header = nullptr;
    }
    if (lift < 0.5) {
        if (st.headerLifted && header) header.Margin(st.headerDia);
        st.headerLifted = false;
        return;
    }
    if (!header) {
        header = root ? FindInRoot(L"WindowDragHeader", root) : nullptr;
        if (!header) return;
        st.header = winrt::make_weak(header);
    }
    auto cur = header.Margin();
    auto same = [](const mux::Thickness& a, const mux::Thickness& b) {
        return std::abs(a.Left - b.Left) < 0.5 && std::abs(a.Top - b.Top) < 0.5 && std::abs(a.Right - b.Right) < 0.5 &&
               std::abs(a.Bottom - b.Bottom) < 0.5;
    };
    if (!st.headerLifted || !same(cur, st.headerOurs)) st.headerDia = cur;  // Dia's (or Dia set a new one)
    mux::Thickness want = st.headerDia;
    want.Top -= lift, want.Bottom += lift;
    st.headerOurs = want, st.headerLifted = true;
    if (!same(cur, want)) header.Margin(want);
}

static void ReturnTitleBar(TitleBarState& st) {
    RestoreTitleCompact(st);
    PutBack(st.topBarMargin);
    st.topBarMargin = {};
    auto bar = st.bar.get();
    auto from = st.from.get();
    if (bar) {
        if (auto cur = muxm::VisualTreeHelper::GetParent(bar).try_as<muxc::Panel>()) {
            uint32_t i;
            if (cur.Children().IndexOf(bar, i)) cur.Children().RemoveAt(i);
        }
        PutBack(st.toolbarGridRow);
        if (from) from.Children().InsertAt((std::min)(st.index, from.Children().Size()), bar);
    }
    st.toolbarGridRow = {};
    if (st.row) st.row.MaxHeight(st.rowMax);
    st.row = nullptr;
    st.bar = nullptr;
    st.from = nullptr;
}

// Dia keeps the window grid a few pixels below the window's top (the page card's margin; Edge-to-edge
// takes it away), and our row with it: the toolbar sat 4 px lower than the window buttons, with that much
// more above the page than Dia's own layout has. The row is pulled up level with the buttons, and the page
// follows (the row is Auto). Measured, not fixed: none with Edge-to-edge. Returns the lift (-1: unknown).
static double AlignTitleBarTop(TitleBarState& st, const muxc::Grid& main) {
    if (!st.host) return 0;
    double lift = 0;
    try {
        for (auto h : FindNodes(L"MinimizeButton")) {
            auto btn = Obj<mux::FrameworkElement>(h);
            if (!btn || btn.XamlRoot() != main.XamlRoot() || btn.ActualHeight() < 1) continue;
            double buttonsTop = btn.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;
            double gridTop = main.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;  // our margin doesn't move it
            lift = (std::max)(0.0, std::round(gridTop - buttonsTop));
            break;
        }
    } catch (...) {
        return -1;
    }
    if (std::abs(st.host.Margin().Top + lift) > 0.5) st.host.Margin({0, -lift, 0, 0});
    return lift;
}

static void RemoveTitleBar(TitleBarState& st) {
    if (auto main = st.main.get()) LiftSidebarHeader(st, main.XamlRoot(), 0);
    ReturnTopTabs(st);
    ReturnTitleBar(st);
    if (auto main = st.main.get(); main && st.host) {
        uint32_t i;
        if (main.Children().IndexOf(st.host, i)) main.Children().RemoveAt(i);
    }
    st.host = nullptr;
}

static void UpdateTitleBar() {
    if (!TitleBarMoveOn()) {
        for (auto& st : t_titleBars) RemoveTitleBar(st);
        if (!t_titleBars.empty()) Log("title bar: off");
        t_titleBars.clear();
        return;
    }
    t_titleBars.erase(std::remove_if(t_titleBars.begin(), t_titleBars.end(),
                                     [](TitleBarState& st) { return !st.main.get(); }),
                      t_titleBars.end());
    for (auto h : FindNodes(L"ContentGroup")) try {
        auto group = Obj<mux::FrameworkElement>(h);
        auto main = group ? muxm::VisualTreeHelper::GetParent(group).try_as<muxc::Grid>() : nullptr;
        if (!main || !main.XamlRoot()) continue;
        // ContentGroup sits in row 1 under an Auto row 0 (Dia's empty tab-strip inset): our row goes there.
        auto rows = main.RowDefinitions();
        if (rows.Size() < 2 || rows.GetAt(0).Height().GridUnitType != mux::GridUnitType::Auto ||
            muxc::Grid::GetRow(group) != 1)
            continue;
        auto it = std::find_if(t_titleBars.begin(), t_titleBars.end(), [&](TitleBarState& st) { return st.main.get() == main; });
        if (it == t_titleBars.end()) {
            TitleBarState st;
            st.main = winrt::make_weak(main);
            t_titleBars.push_back(st);
            it = std::prev(t_titleBars.end());
            Log("title bar: on");
        }
        auto& st = *it;
        if (!st.host) {
            st.host = muxc::Grid();
            st.host.Name(L"diatweaksTitleBar");
            st.host.VerticalAlignment(mux::VerticalAlignment::Top);
            muxc::RowDefinition toolbarRow, tabsRow;
            toolbarRow.Height(mux::GridLengthHelper::Auto());
            tabsRow.Height(mux::GridLengthHelper::Auto());
            st.host.RowDefinitions().Append(toolbarRow);
            st.host.RowDefinitions().Append(tabsRow);
            muxc::Grid::SetRow(st.host, 0);
            muxc::Grid::SetColumnSpan(st.host, (std::max)(1, (int)main.ColumnDefinitions().Size()));
            main.Children().Append(st.host);
        }
        // Every pane on screen in this window with a toolbar (its toolbar may be the one up here). A pane
        // counts while it's in the window's tree and shown: on a tab switch Dia drops the old tab's pane,
        // which can stay alive a while, detached, and would otherwise count as a second (split) pane.
        auto root = main.XamlRoot();
        auto paneOf = [](const mux::FrameworkElement& chrome) {
            return muxm::VisualTreeHelper::GetParent(chrome).try_as<mux::FrameworkElement>();
        };
        auto inWindow = [&](const mux::FrameworkElement& pane) {
            return pane && pane.IsLoaded() && pane.XamlRoot() == root && ShownOnScreen(pane);
        };
        std::vector<mux::FrameworkElement> bars;  // toolbars still in their panes
        for (auto bh : FindNodes(L"NavigationBarHost")) {
            auto b = Obj<mux::FrameworkElement>(bh);
            if (!b || b.XamlRoot() != root) continue;
            auto parent = muxm::VisualTreeHelper::GetParent(b).try_as<muxc::Grid>();
            if (!parent || parent.Name() != L"NavigationChromeHost") continue;
            if (inWindow(paneOf(parent))) bars.push_back(b);
        }
        auto ours = st.bar.get();
        mux::FrameworkElement oursPane{nullptr};
        if (auto from = st.from.get(); from && ours) oursPane = paneOf(from);
        bool oursShown = inWindow(oursPane);
        size_t shown = bars.size() + (oursShown ? 1 : 0);
        // None (its tab has left the screen: closed, or a page without a toolbar), or split view (the split
        // state can lag a pass behind): each pane keeps its own toolbar.
        if (shown != 1) {
            ReturnTopTabs(st);
            if (ours) {
                ReturnTitleBar(st);
                if (shown > 1) Log("title bar: split view, toolbar back in its pane");
            }
            LiftSidebarHeader(st, root, 0);
            continue;
        }
        auto active = oursShown ? ours : bars[0];
        if (active != ours) {
            if (!ToolbarReadyForMove(active)) continue;
            // Another tab's toolbar comes up: give back the one we have.
            auto from = muxm::VisualTreeHelper::GetParent(active).try_as<muxc::Grid>();
            uint32_t idx;
            if (!from || !from.Children().IndexOf(active, idx)) continue;
            ReturnTitleBar(st);
            from.Children().RemoveAt(idx);
            st.bar = winrt::make_weak(active);
            st.from = winrt::make_weak(from);
            st.index = idx;
            st.toolbarGridRow = SaveProp(active, muxc::Grid::RowProperty());
            int r = muxc::Grid::GetRow(active);
            muxc::Grid::SetRow(active, 0);
            // The toolbar's height as its pane gives it, kept up here: Centered (Arc for Windows) takes most of
            // its items into its strip, and in our Auto row the emptied toolbar shrank to a sliver (in the pane,
            // the row holds it). Never lowered: a tab's toolbar may come up already emptied.
            double barH = active.ActualHeight();
            // The pane's row holding the toolbar is closed up (its Height is Dia's, so its MaxHeight is capped).
            if (r >= 0 && (uint32_t)r < from.RowDefinitions().Size()) {
                auto row = from.RowDefinitions().GetAt(r);
                if (row.Height().GridUnitType == mux::GridUnitType::Pixel) barH = (std::max)(barH, row.Height().Value);
                st.rowMax = row.MaxHeight();
                st.row = row;
                row.MaxHeight(0);
                Log("title bar: moved; pane row %d capped (max %.0f -> %.0f), toolbar %.0f px", r, st.rowMax,
                    row.MaxHeight(), barH);
            }
            if (barH > st.barHeight) {
                st.barHeight = barH;
                st.host.RowDefinitions().GetAt(0).MinHeight(barH);
            }
            st.host.Children().Append(active);
        }
        bool topTabs = PlaceTopTabs(st, root);
        CompactTitleBar(st);
        ReserveTitleButtons(st, main, topTabs);
        double lift = AlignTitleBarTop(st, main);
        if (lift >= 0) {
            if (topTabs) {
                LiftSidebarHeader(st, root, 0);
                continue;
            }
            // The sidebar's top row (logo, space name...) is centered on the toolbar: Dia's own layout has it
            // 2 px higher than the toolbar's buttons (a 44 px row against a 40 px toolbar 4 px lower), so it's
            // measured rather than lifted by the toolbar's lift.
            double headerLift = lift;
            try {
                auto header = st.header.get();
                if (!header || header.XamlRoot() != root) header = FindInRoot(L"WindowDragHeader", root);
                if (header && active.ActualHeight() > 1 && header.ActualHeight() > 1) {
                    double ours = st.headerLifted ? st.headerDia.Top - header.Margin().Top : 0;  // already applied
                    double headerMid = header.TransformToVisual(nullptr).TransformPoint({0, 0}).Y +
                                       header.ActualHeight() / 2 + ours;
                    double barMid = active.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + active.ActualHeight() / 2;
                    double m = std::round(headerMid - barMid);
                    if (m >= 0 && m <= 12) headerLift = m;
                }
            } catch (...) {
            }
            LiftSidebarHeader(st, root, headerLift);
        }
    } catch (winrt::hresult_error const& e) {
        // One window's trouble stays here: the other windows, and the rest of the tick, carry on.
        static int logged = 0;
        if (logged < 20) logged++, Log("title bar: error 0x%08lx", (unsigned long)e.code());
    }
}

static thread_local bool t_titlePending = false;
static thread_local winrt::event_token t_titleToken{};
// A tab's view (with its own toolbar) just came in: move its toolbar up before the frame is drawn.
static void ScheduleTitleBar() {
    if (t_titlePending || !TitleBarMoveOn()) return;
    t_titlePending = true;
    t_titleToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_titleToken);
        t_titlePending = false;
        try {
            UpdateTitleBar();
        } catch (...) {
        }
    });
}

// The sidebar's "+ New tab" button does what Ctrl+T does: with Floating New Tab on, the floating bar
// (as in Arc, where the button and Ctrl+T are the same thing), not a New Tab page. It's Dia's unnamed
// Button right in the tab list's RowsPanel (after the pinned / today / tab rows). Dia's own click is
// stopped by taking the press's pointer capture away (a Button only clicks when the press it captured
// ends on it), so no tab is made; the release then opens the bar. Checked on every press, so turning
// the patch off gives the button back to Dia straight away. Keyboard (Space / Enter on it) stays Dia's.
static thread_local std::vector<winrt::weak_ref<muxc::Button>> t_newTabButtons;
static thread_local winrt::weak_ref<muxc::Button> t_newTabPress;

// Arc modes: the window moves only from the top, as in Arc. Dia also moves it when you drag empty space
// in the sidebar (its header row included), by moving the window itself on each pointer move (laggy,
// the window trails the pointer). That starts from a press Dia handles at the sidebar's border or above
// it; a press on empty space reaches there unhandled. Marked handled lower down, in the space pages'
// scroll viewer, Dia's handler never sees it. The header row's gaps (logo, toggle, name, ← → ↻) are
// registered as caption areas instead (ToolbarDragRects), so there Windows itself moves the window, as on
// a title bar: smooth, with snapping. Presses on tabs, buttons, boxes (anything with a press of its own)
// go through.
static thread_local std::set<void*> t_noDragSidebars;

// 0: not empty space (a tab, button, box...), 1: empty sidebar space, 2: empty space in the header row.
// (The header's gaps have no background: a press there lands on the space pages' own grid, so the row
// is found by where the press is, not by what was hit.)
static int PressOnEmptySidebar(const mux::DependencyObject& source, const mux::UIElement& sv,
                               mux::Input::PointerRoutedEventArgs const& e) {
    for (auto d = source; d && d != sv; d = muxm::VisualTreeHelper::GetParent(d))
        if (d.try_as<muxc::Primitives::ButtonBase>() || d.try_as<muxc::UserControl>() || d.try_as<muxc::TextBox>() ||
            d.try_as<muxc::RichEditBox>() || d.try_as<muxc::Primitives::ScrollBar>() || d.try_as<muxc::Primitives::Thumb>())
            return 0;
    int kind = 1;
    FirstIn(sv, [&](const mux::FrameworkElement& fe) {
        if (fe.Name() != L"WindowDragHeader" || !ShownOnScreen(fe)) return false;
        auto p = e.GetCurrentPoint(fe).Position();
        if (p.X >= 0 && p.Y >= 0 && p.X < fe.ActualWidth() && p.Y < fe.ActualHeight()) kind = 2;
        return kind == 2;
    });
    return kind;
}

static HWND TopWindowFor(const mux::XamlRoot& root);

static void UpdateSidebarNoDrag() {
    if (!ArcSidebarOn() && !ArcWindowsOn()) return;  // (checked again on each press: off gives Dia its drag back)
    for (auto h : FindNodes(L"SpacesScrollViewer")) {
        auto sv = Obj<mux::UIElement>(h);
        if (!sv || !t_noDragSidebars.insert(winrt::get_abi(sv)).second) continue;
        sv.AddHandler(
            mux::UIElement::PointerPressedEvent(),
            winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
                try {
                    if (e.Handled() || (!ArcSidebarOn() && !ArcWindowsOn())) return;
                    auto sv = s.try_as<mux::UIElement>();
                    if (!sv || !e.GetCurrentPoint(sv).Properties().IsLeftButtonPressed()) return;
                    auto src = e.OriginalSource().try_as<mux::DependencyObject>();
                    int kind = src ? PressOnEmptySidebar(src, sv, e) : 0;
                    if (!kind) return;
                    e.Handled(true);
                } catch (...) {
                }
            })),
            true);
        Log("arc: sidebar no longer drags the window");
    }
}

static void HookSidebarNewTabButtons() {
    if (!Engine_TweakOn(L"floatingNewTab")) return;
    std::erase_if(t_newTabButtons, [](auto& w) { return !w.get(); });
    for (auto h : FindNodes(L"RowsPanel")) {
        auto rows = Obj<muxc::StackPanel>(h);
        if (!rows) continue;
        for (auto const& c : rows.Children()) {
            auto btn = c.try_as<muxc::Button>();
            if (!btn) continue;
            bool known = false;
            for (auto& w : t_newTabButtons)
                if (w.get() == btn) known = true;
            if (known) continue;
            t_newTabButtons.push_back(winrt::make_weak(btn));
            btn.AddHandler(
                mux::UIElement::PointerPressedEvent(),
                winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
                    try {
                        auto b = s.try_as<muxc::Button>();
                        if (!b || !Engine_TweakOn(L"floatingNewTab")) return;
                        if (!e.GetCurrentPoint(b).Properties().IsLeftButtonPressed()) return;
                        b.ReleasePointerCaptures();  // no capture, no Click: Dia makes no tab
                        e.Handled(true);
                        t_newTabPress = winrt::make_weak(b);
                    } catch (...) {
                    }
                })),
                true);
            btn.AddHandler(
                mux::UIElement::PointerReleasedEvent(),
                winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
                    try {
                        auto b = s.try_as<muxc::Button>();
                        if (!b || t_newTabPress.get() != b) return;
                        t_newTabPress = nullptr;
                        if (!Engine_TweakOn(L"floatingNewTab")) return;
                        auto p = e.GetCurrentPoint(b).Position();
                        if (p.X < 0 || p.Y < 0 || p.X >= b.ActualWidth() || p.Y >= b.ActualHeight()) return;
                        e.Handled(true);
                        Log("arc: sidebar New tab -> floating new tab bar");
                        StartNewTabMode();
                    } catch (...) {
                    }
                })),
                true);
            Log("arc: sidebar New tab button hooked");
        }
    }
}

// ---------------------------------------------------------------- window buttons (minimize/maximize/close)
// Hidden window buttons must also stop being buttons: Dia registers their areas with Windows
// (InputNonClientPointerSource), so a click on the empty spot would still minimize or close Dia. While
// hidden, those regions are cleared; Dia's latest ones are put back when the buttons return.

namespace mui = winrt::Microsoft::UI::Input;

struct CaptionState {
    winrt::weak_ref<mux::FrameworkElement> grid;  // the grid holding Dia's three buttons
    mui::InputNonClientPointerSource src{nullptr};
    std::map<int, std::vector<winrt::Windows::Graphics::RectInt32>> saved;  // Dia's regions
    winrt::event_token token{};
    bool hidden = false, self = false;
    // Window-drag (caption) areas Dia registers for the toolbar's empty space. With the toolbar hidden
    // the page sits there, so they're trimmed back to the sidebar (pageLeft, in window pixels).
    std::vector<winrt::Windows::Graphics::RectInt32> diaCaption;
    bool captionTrimmed = false;
    int pageLeft = 0;
    double restBarTop = std::numeric_limits<double>::quiet_NaN();  // the toolbar strip's top at rest (DIPs)
    // Arc (Windows): the strip's empty space is a window-drag (caption) area, as in Arc's title bar.
    // Dia's own caption areas (kept, put back when off) and the full set we applied.
    std::vector<winrt::Windows::Graphics::RectInt32> arcDia, arcApplied;
    bool arcOn = false;
    // Arc URL bar in the sidebar: the header's buttons added to the title bar's passthrough (clickable) areas.
    // Dia's own areas (kept, put back when off) and the set we applied.
    std::vector<winrt::Windows::Graphics::RectInt32> passDia, passApplied;
    bool passOn = false;
    // The top resize border's hit-test window, hooked to hold resizing back while the toolbar hides (HookTopResize).
    HWND resizeSink = nullptr;
};
static thread_local std::map<InstanceHandle, CaptionState> t_caption;
static const mui::NonClientRegionKind kButtonKinds[] = {
    mui::NonClientRegionKind::Close, mui::NonClientRegionKind::Minimize, mui::NonClientRegionKind::Maximize};

void ProbeRegions(std::ostringstream& o) {
    for (auto& [h, c] : t_caption) {
        if (!c.src) continue;
        o << "pageLeft=" << c.pageLeft << " trimmed=" << c.captionTrimmed << "\n";
        const char* names[] = {"Close", "Maximize", "Minimize", "Icon", "Caption", "TopBorder", "LeftBorder",
                               "BottomBorder", "RightBorder", "Passthrough"};  // (NonClientRegionKind's order)
        for (int k = 0; k <= 9; k++) {
            auto rects = c.src.GetRegionRects((mui::NonClientRegionKind)k);
            if (!rects.size()) continue;
            o << "  " << names[k] << ":";
            for (auto r : rects) o << " [" << r.X << "," << r.Y << " " << r.Width << "x" << r.Height << "]";
            o << "\n";
        }
    }
}

static void TrimCaption(CaptionState& c) {
    if (!c.src) return;
    auto rects = c.src.GetRegionRects(mui::NonClientRegionKind::Caption);
    std::vector<winrt::Windows::Graphics::RectInt32> keep;
    bool changed = false;
    for (auto r : rects) {
        if (r.X >= c.pageLeft) { changed = true; continue; }            // over the page: drop
        if (r.X + r.Width > c.pageLeft) r.Width = c.pageLeft - r.X, changed = true;  // straddles: clip
        keep.push_back(r);
    }
    if (!changed) return;
    if (!c.captionTrimmed) c.diaCaption.assign(rects.begin(), rects.end());
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, keep);
    c.self = false;
    c.captionTrimmed = true;
}

static void UntrimCaption(CaptionState& c) {
    if (!c.src || !c.captionTrimmed) return;
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, c.diaCaption);
    c.self = false;
    c.captionTrimmed = false;
}

static void ClearButtonRegions(CaptionState& c) {
    if (!c.src) return;
    c.self = true;
    for (auto k : kButtonKinds) {
        auto rects = c.src.GetRegionRects(k);
        if (rects.size()) c.saved[(int)k] = std::vector<winrt::Windows::Graphics::RectInt32>(rects.begin(), rects.end());
        c.src.ClearRegionRects(k);
    }
    c.self = false;
}

static void RestoreButtonRegions(CaptionState& c) {
    if (!c.src) return;
    c.self = true;
    for (auto& [k, rects] : c.saved)
        if (!rects.empty()) c.src.SetRegionRects((mui::NonClientRegionKind)k, rects);
    c.self = false;
}

// Find the window-button grid for every browser window and remember it.
static void FindCaptions() {
    for (auto it = t_caption.begin(); it != t_caption.end();) {
        auto grid = it->second.grid.get();
        if (grid && grid.XamlRoot()) {
            ++it;
            continue;
        }
        if (it->second.src) {
            try {
                it->second.src.RegionsChanged(it->second.token);
            } catch (...) {
            }
        }
        it = t_caption.erase(it);
    }
    for (auto h : FindNodes(L"MinimizeButton")) {
        InstanceHandle grid = Engine_Parent(h);
        if (Engine_Name(grid) != L"RootGrid" || t_caption.count(grid)) continue;
        auto fe = Obj<mux::FrameworkElement>(grid);
        if (!fe) continue;
        auto root = fe.XamlRoot();
        if (!root) continue;
        CaptionState c;
        c.grid = winrt::make_weak(fe);
        try {
            auto environment = root.ContentIslandEnvironment();
            if (environment) c.src = mui::InputNonClientPointerSource::GetForWindowId(environment.AppWindowId());
        } catch (...) {
        }
        Log("window buttons: found grid, region source %s", c.src ? "ok" : "missing");
        t_caption[grid] = c;
        if (auto& cs = t_caption[grid]; cs.src) {
            cs.token = cs.src.RegionsChanged([grid](auto&&, mui::NonClientRegionsChangedEventArgs const&) {
                auto it = t_caption.find(grid);
                if (it == t_caption.end() || it->second.self) return;
                if (it->second.captionTrimmed) {
                    it->second.captionTrimmed = false;  // Dia set fresh ones: these are now Dia's
                    TrimCaption(it->second);
                }
                if (it->second.hidden) ClearButtonRegions(it->second);  // keep hidden buttons unclickable
            });
        }
    }
}

// The hidden toolbar's slide: quick coming down, a little slower going away.
static const double kShowMs = 130, kHideMs = 180;
static double SlideMs(bool show) { return show ? kShowMs : kHideMs; }

// Show or hide one window's buttons. `animate`: they slide up and back down by `dist` (the toolbar's
// height) with the toolbar, in its time and easing, fading as they go.
static void SetCaptionHidden(CaptionState& c, bool hide, bool animate, double dist) {
    auto fe = c.grid.get();
    if (!fe || c.hidden == hide) return;
    c.hidden = hide;
    try {
        using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
        ElementCompositionPreview::SetIsTranslationEnabled(fe, true);
        auto visual = ElementCompositionPreview::GetElementVisual(fe);
        float y = hide ? -(float)(std::max)(dist, 1.0) : 0.0f;
        if (animate) {
            auto comp = visual.Compositor();
            auto ease = comp.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f});
            auto ms = std::chrono::milliseconds((int)SlideMs(!hide));
            auto fade = comp.CreateScalarKeyFrameAnimation();
            fade.InsertKeyFrame(1.0f, hide ? 0.0f : 1.0f, ease);
            fade.Duration(ms);
            visual.StartAnimation(L"Opacity", fade);
            auto slide = comp.CreateVector3KeyFrameAnimation();  // from wherever it is now
            slide.InsertKeyFrame(1.0f, {0.0f, y, 0.0f}, ease);
            slide.Duration(ms);
            visual.StartAnimation(L"Translation", slide);
        } else {
            visual.StopAnimation(L"Opacity");
            visual.Opacity(hide ? 0.0f : 1.0f);
            visual.StopAnimation(L"Translation");
            visual.Properties().InsertVector3(L"Translation", {0.0f, 0.0f, 0.0f});  // hidden in place
        }
    } catch (...) {
    }
    fe.IsHitTestVisible(!hide);
    if (hide) ClearButtonRegions(c);
    else RestoreButtonRegions(c);
}

// Dia draws each button's hover background inset (4px from the top, and from the right on Close), so the
// buttons don't reach the window's corner. Stretch that background to fill the whole button. The buttons
// are also 4px taller than the toolbar strip behind them, so they're cut to its height.
// Close has a rounded top-right corner to follow the window's corner; when the window is maximized or full
// screen the window has square corners, so Close does too.
static bool WindowFillsScreen(const mux::FrameworkElement& el) {
    try {
        // An element can outlive its window and lose its XAML root during teardown.
        if (!el) return false;
        auto root = el.XamlRoot();
        if (!root) return false;
        auto environment = root.ContentIslandEnvironment();
        if (!environment) return false;
        auto id = environment.AppWindowId();
        HWND top = GetAncestor((HWND)(uintptr_t)id.Value, GA_ROOT);
        if (!top) return false;
        if (IsZoomed(top)) return true;
        MONITORINFO mi{sizeof(mi)};
        RECT r;
        if (!GetWindowRect(top, &r) || !GetMonitorInfoW(MonitorFromWindow(top, MONITOR_DEFAULTTONEAREST), &mi)) return false;
        return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
               r.bottom >= mi.rcMonitor.bottom;
    } catch (...) {
        return false;
    }
}

static void SetCloseCorner(const mux::DependencyObject& el, bool square) {
    static thread_local mux::CornerRadius diaRadius{0, 3, 0, 0};  // Dia's own, learned when first seen
    auto set = [&](mux::CornerRadius cur, auto apply) {
        bool isSquare = !cur.TopLeft && !cur.TopRight && !cur.BottomRight && !cur.BottomLeft;
        if (!isSquare && !square) diaRadius = cur;
        mux::CornerRadius want = square ? mux::CornerRadius{0, 0, 0, 0} : diaRadius;
        if (cur.TopLeft != want.TopLeft || cur.TopRight != want.TopRight || cur.BottomRight != want.BottomRight ||
            cur.BottomLeft != want.BottomLeft)
            apply(want);
    };
    if (auto c = el.try_as<muxc::Control>()) set(c.CornerRadius(), [&](mux::CornerRadius r) { c.CornerRadius(r); });
    else if (auto b = el.try_as<muxc::Border>()) set(b.CornerRadius(), [&](mux::CornerRadius r) { b.CornerRadius(r); });
}

// stripTop: the toolbar strip's top in window DIPs, where it rests (NaN when unknown).
static void GlueCaptionButtons(const mux::FrameworkElement& grid, double height, double stripTop) {
    bool square = WindowFillsScreen(grid);
    int n = muxm::VisualTreeHelper::GetChildrenCount(grid);
    for (int i = 0; i < n; i++) {
        auto child = muxm::VisualTreeHelper::GetChild(grid, i);
        auto btn = child.try_as<muxc::Button>();
        double inset = 0;  // from the button's top down to the strip's
        if (btn && height > 1) {
            if (!std::isnan(stripTop)) {
                try {
                    // Where the button rests: the grid's own slide (SetCaptionHidden) left out, so the inset
                    // stays the same while the buttons are slid away and back.
                    auto parent = muxm::VisualTreeHelper::GetParent(grid).try_as<mux::UIElement>();
                    if (!parent) throw winrt::hresult_error();
                    double top = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + grid.ActualOffset().y +
                                 btn.ActualOffset().y;
                    inset = std::round(stripTop - top);
                    if (inset < 0 || inset > 8) inset = 0;  // the strip slid away, or not this row
                } catch (...) {
                }
            }
            // As tall as the strip, plus the gap above it: the hover box matches the strip, and the button
            // still takes clicks up to the window's top edge.
            double want = height + inset;
            if (std::isnan(btn.Height()) || std::abs(btn.Height() - want) > 0.1) btn.Height(want);
            if (btn.VerticalAlignment() != mux::VerticalAlignment::Top) btn.VerticalAlignment(mux::VerticalAlignment::Top);
        }
        auto bg = FindVisual(child, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"BackgroundBorder";
        }).try_as<mux::FrameworkElement>();
        if (btn && btn.Name() == L"CloseButton") {
            SetCloseCorner(btn, square);
            if (bg) SetCloseCorner(bg, square);
        }
        if (!bg) continue;
        auto m = bg.Margin();
        if (m.Left || m.Top != inset || m.Right || m.Bottom) bg.Margin({0, inset, 0, 0});
        if (!std::isnan(bg.Width())) bg.Width(std::numeric_limits<double>::quiet_NaN());
        if (!std::isnan(bg.Height())) bg.Height(std::numeric_limits<double>::quiet_NaN());
        if (bg.HorizontalAlignment() != mux::HorizontalAlignment::Stretch) bg.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
        if (bg.VerticalAlignment() != mux::VerticalAlignment::Stretch) bg.VerticalAlignment(mux::VerticalAlignment::Stretch);
        // Dia's template sets the glyph 4 px down for its own inset: with another one (none with the toolbar
        // lifted, the thin Arc title bar) it sat off center. Shifted (a render offset, so layout doesn't
        // change) to the background's middle.
        auto cp = FindVisual(child, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"ContentPresenter";
        }).try_as<mux::FrameworkElement>();
        if (!cp || bg.ActualHeight() < 1 || cp.ActualHeight() < 1) continue;
        try {
            // Layout offsets in their shared parent (no transforms in them), so our own shift isn't measured.
            double bgMid = bg.ActualOffset().y + bg.ActualHeight() / 2;
            double cpMid = cp.ActualOffset().y + cp.ActualHeight() / 2;
            float dy = (float)std::round(bgMid - cpMid);
            auto t = cp.Translation();
            if (std::abs(t.y - dy) > 0.1f) cp.Translation({t.x, dy, t.z});
        } catch (...) {
        }
    }
}

// ---- Top resize border, held back while the toolbar hides. Windows' top resize strip is the window's
// top 3-4 px, answered by a child window WinUI lays along the edge (InputNonClientPointerSource, HTTOP).
// Reaching up for the hidden toolbar, the pointer lands in it and turns into the resize arrow. Until the
// pointer has stayed at the top edge for a moment, that strip lets it through to the page (the toolbar
// comes down as usual); after that it resizes as before. The corners always resize.
static constexpr ULONGLONG kTopResizeDwellMs = 1500;
static thread_local bool t_holdTopResize = false;  // the hidden toolbar is on (set each tick)

static LRESULT CALLBACK TopResizeProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCHITTEST) {
        LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (r != HTTOP || !t_holdTopResize || IsZoomed(GetAncestor(h, GA_ROOT))) return r;
        ULONGLONG at = Engine_PointerAtTopMs();
        static int logged = 0;
        if (logged < 20) logged++, Log("top resize: hit at %llu ms -> %s", at, at < kTopResizeDwellMs ? "held" : "resize");
        return at < kTopResizeDwellMs ? HTTRANSPARENT : r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, TopResizeProc, id);
    return DefSubclassProc(h, msg, wp, lp);
}

static HWND TopWindowFor(const mux::XamlRoot& root);

static void HookTopResize(CaptionState& c, const mux::XamlRoot& root) {
    if (c.resizeSink && IsWindow(c.resizeSink)) return;
    c.resizeSink = nullptr;
    HWND top = TopWindowFor(root);
    if (!top) return;
    HWND sink = FindWindowExW(top, nullptr, L"InputNonClientPointerSource", nullptr);
    if (!sink || GetWindowThreadProcessId(sink, nullptr) != GetCurrentThreadId()) return;  // must be its thread
    if (SetWindowSubclass(sink, TopResizeProc, 2, 0)) {
        c.resizeSink = sink;
        Log("top resize: hooked the border window");
    }
}

// ---- Toolbar in the title bar with the toolbar kept in the page card (Hide toolbar, the Arc URL bar in the
// sidebar). Without Edge-to-edge Dia keeps the page area a few pixels below the window's top, and the
// see-through toolbar strip with it: the title bar had that gap on top, so its contents sat low against the
// window buttons. As when the toolbar moves up into its own row (AlignTitleBarTop), the gap closes, but only
// while the toolbar is out: its slide ends that much higher (BarAnim::lift), so the strip comes down level
// with the window buttons, and goes back to Dia's gap as it hides. The sidebar's top row (logo, back,
// forward) sits up at the strip's middle all the time, so it's level with the toolbar when that comes down
// and nothing in the sidebar jumps.
static bool IsPeekRoot(const mux::XamlRoot& root);

struct TitleGap {
    double buttonsTop = std::numeric_limits<double>::quiet_NaN();  // the window buttons' top at rest
    winrt::weak_ref<mux::FrameworkElement> header;                  // the sidebar's WindowDragHeader
    double headerLift = 0;  // how far it goes up while the toolbar is out (measured)
    double headerY = 0;     // where it's been sent (0 = Dia's place)
};
static thread_local std::map<void*, TitleGap> t_titleGaps;  // by window (XamlRoot)

static bool TitleGapWanted() {
    return TitleBarOn() && !Ui_State(L"split") && !TitleBarMoveOn() && !Engine_TweakOn(L"edgeToEdge") &&
           (Engine_TweakOn(L"hideToolbar") || ArcSidebarOn());
}

// The gap to close in this window (0: none), from where the page area starts and the window buttons' top.
static double TitleGapFor(const mux::FrameworkElement& group, double groupTop) {
    if (!TitleGapWanted()) return 0;
    auto root = group.XamlRoot();
    if (!root || IsPeekRoot(root)) return 0;
    auto it = t_titleGaps.find(winrt::get_abi(root));
    if (it == t_titleGaps.end() || std::isnan(it->second.buttonsTop)) return 0;
    try {
        auto main = muxm::VisualTreeHelper::GetParent(group).try_as<mux::UIElement>();
        if (!main) return 0;
        double top = main.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + groupTop;  // the group's, unmoved
        double gap = std::round(top - it->second.buttonsTop);
        return gap > 0 && gap <= 8 ? gap : 0;
    } catch (...) {
        return 0;
    }
}

// Sends the sidebar's top row up (toolbar out) or back to Dia's place, sliding in `ms` (0: at once).
static void MoveTitleHeader(const mux::XamlRoot& root, bool up, double ms) {
    auto it = root ? t_titleGaps.find(winrt::get_abi(root)) : t_titleGaps.end();
    if (it == t_titleGaps.end()) return;
    auto& g = it->second;
    auto header = g.header.get();
    if (!header) return;
    double y = up ? -g.headerLift : 0;
    if (std::abs(y - g.headerY) < 0.5) return;
    g.headerY = y;
    try {
        using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
        ElementCompositionPreview::SetIsTranslationEnabled(header, true);
        auto v = ElementCompositionPreview::GetElementVisual(header);
        if (ms <= 0) {
            v.StopAnimation(L"Translation");
            v.Properties().InsertVector3(L"Translation", {0.0f, (float)y, 0.0f});
            return;
        }
        auto c = v.Compositor();
        auto anim = c.CreateVector3KeyFrameAnimation();  // from wherever it is now
        anim.InsertKeyFrame(1.0f, {0.0f, (float)y, 0.0f}, c.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f}));
        anim.Duration(std::chrono::milliseconds((int)ms));
        v.StartAnimation(L"Translation", anim);
    } catch (...) {
    }
}

// buttonsTop: the window buttons' top at rest (window DIPs). stripTop, barH: the toolbar strip where it
// rests when out.
static void UpdateTitleGap(const mux::XamlRoot& root, double buttonsTop, double stripTop, double barH) {
    void* key = winrt::get_abi(root);
    auto it = t_titleGaps.find(key);
    if (!TitleGapWanted() || std::isnan(buttonsTop)) {
        if (it != t_titleGaps.end()) MoveTitleHeader(root, false, 0), t_titleGaps.erase(it);
        return;
    }
    if (it == t_titleGaps.end()) it = t_titleGaps.emplace(key, TitleGap{}).first;
    auto& g = it->second;
    g.buttonsTop = buttonsTop;
    // The sidebar's top row, centered on the strip.
    if (std::isnan(stripTop) || barH < 1) return;
    auto header = g.header.get();
    if (!header || header.XamlRoot() != root) {
        header = FindInRoot(L"WindowDragHeader", root);
        if (!header) return;
        g.header = winrt::make_weak(header);
        g.headerLift = 0, g.headerY = 0;
    }
    auto btn = FindVisual(header, [](const mux::DependencyObject& d) {
        auto b = d.try_as<muxc::Button>();
        return b && b.Visibility() == mux::Visibility::Visible && b.ActualHeight() > 1;
    }).try_as<mux::FrameworkElement>();
    auto parent = muxm::VisualTreeHelper::GetParent(header).try_as<mux::UIElement>();
    if (!btn || !parent) return;
    try {
        // Layout positions only: the row's own lift (MoveTitleHeader) left out.
        // (and the button's own nudge, AlignSidebarHeader, which follows this lift)
        double mid = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + header.ActualOffset().y +
                     btn.TransformToVisual(header).TransformPoint({0, (float)(btn.ActualHeight() / 2)}).Y -
                     btn.Translation().y;
        double lift = std::round(mid - (stripTop + barH / 2));
        g.headerLift = lift > 0 && lift <= 12 ? lift : 0;
    } catch (...) {
    }
    // Always up, toolbar out or not, so nothing in the sidebar moves when it comes down.
    MoveTitleHeader(root, true, 0);
}

// ---- The sidebar's top row level with the toolbar. Dia's header buttons (the logo / app menu, ⋯ or
// Tidy's broom) draw their 32 px box 4 px below the top of the 44 px row, so their icons sit 2 px under
// the toolbar's (and the toolbar's height and place change with Toolbar height, Toolbar in the title bar
// and Hide toolbar). Each is nudged (Translation) so its box's middle is level with the toolbar buttons'.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_headerAligned;

// The middle of a button's hover box (BackgroundBorder; BackgroundRect in the space switcher), in window
// DIPs, with its own Translation.
static double BoxMid(const mux::FrameworkElement& b) {
    auto box = FindByName(b, L"BackgroundBorder").try_as<mux::FrameworkElement>();
    if (!box || box.ActualHeight() < 1) box = FindByName(b, L"BackgroundRect").try_as<mux::FrameworkElement>();
    if (!box || box.ActualHeight() < 1) box = b;
    return box.TransformToVisual(nullptr).TransformPoint({0, (float)(box.ActualHeight() / 2)}).Y;
}

static void AlignSidebarHeader() {
    bool on = Engine_TweakOn(L"toolbarHeight") || TitleBarOn() || Engine_TweakOn(L"arcUrlBar") ||
              Engine_TweakOn(L"hideToolbar");
    t_headerAligned.erase(std::remove_if(t_headerAligned.begin(), t_headerAligned.end(), [](auto& w) { return !w.get(); }),
                          t_headerAligned.end());
    if (!on) {
        for (auto& w : t_headerAligned)
            if (auto el = w.get()) el.Translation({0, 0, 0});
        t_headerAligned.clear();
        return;
    }
    for (auto h : FindNodes(L"WindowDragHeader")) {
        auto header = Obj<mux::FrameworkElement>(h);
        if (!header || !header.XamlRoot() || header.ActualHeight() < 1 || !ShownOnScreen(header)) continue;
        auto root = header.XamlRoot();
        if (IsPeekRoot(root)) continue;
        // The row's own lift (MoveTitleHeader, a composition offset that TransformToVisual leaves out).
        double lift = 0;
        if (auto it = t_titleGaps.find(winrt::get_abi(root)); it != t_titleGaps.end()) lift = it->second.headerY;
        double target = std::numeric_limits<double>::quiet_NaN();
        for (auto name : {L"BackButton", L"ReloadButton", L"ForwardButton"}) {
            for (auto th : FindNodes(name)) {
                auto tb = Obj<mux::FrameworkElement>(th);
                if (!tb || tb.XamlRoot() != root || tb.ActualHeight() < 1 || !ShownOnScreen(tb)) continue;
                target = BoxMid(tb) + (InsideOf(tb, header) ? lift : 0);  // (Arc for Mac moves them into the row)
                break;
            }
            if (!std::isnan(target)) break;
        }
        // No toolbar to measure (Hide toolbar has it away, as when Dia starts): the row's own middle, for
        // what hasn't been lined up yet; what has keeps its last nudge until the toolbar is back.
        double rowMid = header.TransformToVisual(nullptr).TransformPoint({0, (float)(header.ActualHeight() / 2)}).Y + lift;
        bool measured = !std::isnan(target) && std::abs(target - rowMid) <= 8;
        int n = muxm::VisualTreeHelper::GetChildrenCount(header);
        for (int i = 0; i < n; i++) {
            // Dia's buttons in the row, the space / profile name (HeaderContentHost), and Centered's
            // borrowed sidebar toggle container (diatweaksArcWinHeaderLeft).
            auto b = muxm::VisualTreeHelper::GetChild(header, i).try_as<mux::FrameworkElement>();
            if (!b) continue;
            auto nm = std::wstring_view(b.Name());
            bool arcHeaderToggle = nm == L"diatweaksArcWinHeaderLeft";
            if (!(b.try_as<muxc::Button>() || nm == L"HeaderContentHost" || arcHeaderToggle) ||
                (!arcHeaderToggle && nm.rfind(L"diatweaks", 0) == 0) ||
                b.Visibility() != mux::Visibility::Visible || b.ActualHeight() < 1)
                continue;
            bool known = std::any_of(t_headerAligned.begin(), t_headerAligned.end(), [&](auto& w) { return w.get() == b; });
            if (!measured && known) continue;
            float now = b.Translation().y;
            auto measure = b;
            if (arcHeaderToggle)
                if (auto btn = FindByName(b, L"SidebarToggleButton"); btn && btn.Visibility() == mux::Visibility::Visible && btn.ActualHeight() >= 1)
                    measure = btn;
            double mid = BoxMid(measure) - now + lift;
            double want = std::round(((measured ? target : rowMid) - mid) * 2) / 2;
            if (std::abs(want) > 6) continue;
            if (std::abs(now - want) > 0.25) b.Translation({0, (float)want, 0});
            if (!known) t_headerAligned.push_back(winrt::make_weak<mux::UIElement>(b));
        }
    }
}

// The window buttons are drawn above the toolbar strip: their branch of the window's tree comes after the
// one holding the page and its toolbar. Since Dia 1.7 the page's branch can end up painted above them
// (a higher z-index), and the shown toolbar then covers the buttons: they still work (the clicks go to
// their non-client regions) but can't be seen. Put the buttons' branch back just above the page's.
static void KeepCaptionAbove(const mux::FrameworkElement& grid, const mux::FrameworkElement& bar) {
    if (!grid || !bar) return;
    std::vector<mux::DependencyObject> barChain;
    for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d)) barChain.push_back(d);
    mux::DependencyObject mine = grid;
    for (auto parent = muxm::VisualTreeHelper::GetParent(mine); parent;
         mine = parent, parent = muxm::VisualTreeHelper::GetParent(parent)) {
        auto it = std::find(barChain.begin(), barChain.end(), parent);
        if (it == barChain.end()) continue;
        if (it == barChain.begin()) return;  // (the buttons inside the toolbar: nothing to do)
        auto panel = parent.try_as<muxc::Panel>();
        auto myLayer = mine.try_as<mux::UIElement>();
        auto barLayer = (*std::prev(it)).try_as<mux::UIElement>();
        if (!panel || !myLayer || !barLayer) return;
        uint32_t myIndex = 0, barIndex = 0;
        panel.Children().IndexOf(myLayer, myIndex);
        panel.Children().IndexOf(barLayer, barIndex);
        int myZ = muxc::Canvas::GetZIndex(myLayer), barZ = muxc::Canvas::GetZIndex(barLayer);
        bool covered = barZ > myZ || (barZ == myZ && barIndex > myIndex);
        if (!covered) return;
        static thread_local bool logged = false;
        if (!logged) {
            logged = true;
            Log("window buttons: under the page (z %d at %u, page z %d at %u): raised", myZ, myIndex, barZ, barIndex);
        }
        muxc::Canvas::SetZIndex(myLayer, barZ + 1);
        return;
    }
}

// For the "Hide window buttons" tweak (no animation) and for windows with no hidden toolbar.
// barShift: how far the window's hidden toolbar is moved from where it rests (0 if it isn't managed, NaN
// mid-slide).
static void UpdateCaptionButtons(const std::function<bool(const mux::FrameworkElement&)>& toolbarHidden,
                                 const std::function<double(const mux::FrameworkElement&)>& barShift) {
    FindCaptions();
    bool always = Engine_TweakOn(L"hideWindowButtons");
    t_holdTopResize = Engine_TweakOn(L"hideToolbar") || ArcSidebarOn();
    for (auto& [h, c] : t_caption) {
        auto fe = c.grid.get();
        if (!fe) continue;
        auto root = fe.XamlRoot();
        if (!root) continue;
        if (t_holdTopResize) HookTopResize(c, root);
        double barH = 0;  // this window's toolbar strip
        double barTop = std::numeric_limits<double>::quiet_NaN();
        for (auto bh : FindNodes(L"NavigationBarHost"))
            if (auto bar = Obj<mux::FrameworkElement>(bh); bar && bar.XamlRoot() == root && bar.ActualHeight() > 1) {
                barH = bar.ActualHeight();
                try {
                    KeepCaptionAbove(fe, bar);
                    // Where the strip rests: the hidden toolbar's slide moves it, and the buttons must not
                    // follow it there (they'd lose the inset mid-slide and jump when it settles).
                    double shift = barShift(fe);
                    barTop = std::isnan(shift) ? c.restBarTop : bar.TransformToVisual(nullptr).TransformPoint({0, 0}).Y - shift;
                    if (!std::isnan(shift)) c.restBarTop = barTop;
                } catch (...) {
                }
                break;
            }
        GlueCaptionButtons(fe, barH, barTop);
        try {
            // The buttons' top at rest (their own slide, SetCaptionHidden, left out).
            double buttonsTop = std::numeric_limits<double>::quiet_NaN();
            auto parent = muxm::VisualTreeHelper::GetParent(fe).try_as<mux::UIElement>();
            for (int i = 0, n = muxm::VisualTreeHelper::GetChildrenCount(fe); parent && i < n; i++)
                if (auto btn = muxm::VisualTreeHelper::GetChild(fe, i).try_as<muxc::Button>(); btn && btn.ActualHeight() > 1) {
                    buttonsTop = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + fe.ActualOffset().y +
                                 btn.ActualOffset().y;
                    break;
                }
            if (IsPeekRoot(root)) buttonsTop = std::numeric_limits<double>::quiet_NaN();  // left as Dia has it
            UpdateTitleGap(root, buttonsTop, barTop, barH);
        } catch (...) {
        }
        bool hide = always || toolbarHidden(fe);
        if (hide != c.hidden) SetCaptionHidden(c, hide, !always, barH);
    }
}

// ---------------------------------------------------------------- hidden toolbar (slides with the page)
// Hidden = the toolbar stays laid out but the page container (ContentGroup) is moved up by the toolbar's
// height, so the toolbar sits above the window. Showing/hiding animates that offset every frame.
// While sliding, the page keeps its size (only its position changes, which Dia passes on to its
// web-content window as a cheap move); the one resize happens at the start of a hide or the end of a
// show. It slides the toolbar with transforms instead of reflowing.

struct BarAnim {
    winrt::weak_ref<mux::FrameworkElement> group, bar;
    mux::Thickness saved{};
    double offset = 0;  // 0 = shown, -h = hidden
    double from = 0, to = 0;
    // Shown, the toolbar rests this much higher than Dia has it (-lift): the title bar's gap closed (TitleGapFor).
    double lift = 0;
    // Out on hover only: the page keeps its size while the toolbar is out (it only moves), so it isn't laid
    // out again each time the toolbar comes down. Held out (typing in it, sidebar open...), it fits the window.
    bool keepSize = false;
    double start = 0;
    bool animating = false, managed = false;
    bool gpu = false;  // this slide moves the page on the compositor (Dia's start page, see below)
    // Shown, the bar sits where Dia has it: under the page card's 4 px top margin (none with Edge-to-edge),
    // at the top of the page's card. Hidden, the whole card slides up behind that line: the group is cut
    // straight across at its old top edge, so the gap above the page stays and the toolbar doesn't show in
    // it. Dia's web page is drawn by another process and ignores the cut, but it never reaches above the line.
    muxm::RectangleGeometry clip{nullptr}, savedClip{nullptr};
    // The card's rounded top corners are its toolbar's, so hidden they go up with it. At the line the card
    // keeps them: the card (ContentHost) is cut there with its corner radius, and the web page, which Dia
    // draws square on top (the toolbar sits on it), takes the same radius on its own clip as it reaches the
    // line, shrinking to square as it moves a corner's height below it (by then the toolbar is under the curve).
    winrt::weak_ref<mux::FrameworkElement> host;
    winrt::Microsoft::UI::Composition::Visual hostVisual{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip hostClip{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip pageClip{nullptr};  // Dia's, on the web surface
    winrt::Windows::Foundation::Numerics::float2 pageTL{}, pageTR{};       // its own radii, put back
    bool overlay = false;  // "Over the page": the page stays put, only the toolbar slides (see below)
    // Over the page: the toolbar and its containers up to the group, raised above their siblings (Dia's
    // start page is XAML laid after it), with the z-index each had.
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> raised;
};
static constexpr float kCutRadius = 7;  // the card's (and the page's bottom corners')

static void UnroundCut(BarAnim& a) {
    if (a.hostVisual && a.hostVisual.Clip() == a.hostClip) a.hostVisual.Clip(nullptr);
    a.hostVisual = nullptr;
    a.hostClip = nullptr;
    a.host = nullptr;
    if (a.pageClip) {
        a.pageClip.TopLeftRadius(a.pageTL);
        a.pageClip.TopRightRadius(a.pageTR);
    }
    a.pageClip = nullptr;
}

// The current tab's web surface clip (see UpdateSidebarPageCorners), or null on Dia's start page.
static winrt::Microsoft::UI::Composition::RectangleClip PageClipIn(const mux::FrameworkElement& host) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    auto page = FindVisual(host, [](const mux::DependencyObject& n) {
        if (winrt::get_class_name(n) != L"NativeAppComponent.WindowlessContentsControl") return false;
        auto fe = n.try_as<mux::FrameworkElement>();
        return fe && fe.ActualHeight() > 1;
    }).try_as<mux::UIElement>();
    if (!page) return nullptr;
    auto v = ElementCompositionPreview::GetElementChildVisual(page);
    return v ? v.Clip().try_as<winrt::Microsoft::UI::Composition::RectangleClip>() : nullptr;
}

static void RoundCut(BarAnim& a, const mux::FrameworkElement& g, double h, float cut) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    if (Engine_TweakOn(L"squareCorners")) return UnroundCut(a);
    auto host = a.host.get();
    if (!host) {
        host = FindByName(g, L"ContentHost");
        if (!host) return;
        a.host = winrt::make_weak(host);
        a.hostVisual = ElementCompositionPreview::GetElementVisual(host);
        a.hostClip = a.hostVisual.Compositor().CreateRectangleClip();
        a.hostClip.TopLeftRadius({kCutRadius, kCutRadius});
        a.hostClip.TopRightRadius({kCutRadius, kCutRadius});
    }
    float top = cut - host.ActualOffset().y;
    a.hostClip.Left(0);
    a.hostClip.Top(top);
    a.hostClip.Right((float)host.ActualWidth());
    a.hostClip.Bottom((float)host.ActualHeight() + 100000.0f);
    if (a.hostVisual.Clip() != a.hostClip) a.hostVisual.Clip(a.hostClip);
    // The page: Dia swaps its clip with the tab, so follow the one on screen and give the last one its radii back.
    auto clip = PageClipIn(host);
    if (clip != a.pageClip) {
        if (a.pageClip) {
            a.pageClip.TopLeftRadius(a.pageTL);
            a.pageClip.TopRightRadius(a.pageTR);
        }
        a.pageClip = clip;
        if (clip) a.pageTL = clip.TopLeftRadius(), a.pageTR = clip.TopRightRadius();
    }
    if (!a.pageClip) return;
    double below = h - cut;  // how far the page's top is under the line
    float r = (float)(std::max)(0.0, kCutRadius - below);
    r = (std::max)(r, a.pageTL.x);
    // With Toolbar in the title bar the toolbar over the page is see-through: the page keeps its rounded
    // corners under it too (UpdateSidebarPageCorners), as Toolbar color = Sidebar had them.
    if (TitleBarOn() && !Ui_State(L"split") && !Engine_TweakOn(L"squareCorners")) r = (std::max)(r, kPageClipTop);
    if (a.pageClip.TopLeftRadius().x != r) {
        a.pageClip.TopLeftRadius({r, r});
        a.pageClip.TopRightRadius({r, r});
    }
}

static void ClipBarGroup(BarAnim& a, const mux::FrameworkElement& g, double h) {
    if (!a.clip) a.clip = muxm::RectangleGeometry();
    // The line the toolbar hides behind: the group's top as Dia has it while hidden, coming up by `lift` to
    // the window buttons' top as the toolbar comes out (its shown position is -lift), so it's never cut.
    double o = -a.offset, L = a.lift;
    double p = h > L ? std::clamp((o - L) / (h - L), 0.0, 1.0) : 1.0;  // 0 = out, 1 = hidden
    float cut = (float)(std::max)(0.0, o - L * (1 - p));
    wf::Rect r{-10000.0f, cut, 100000.0f, 100000.0f};
    auto cur = a.clip.Rect();
    if (cur.Y != r.Y || cur.X != r.X) a.clip.Rect(r);
    if (g.Clip() != a.clip) g.Clip(a.clip);
    RoundCut(a, g, h, cut);
}

// "Over the page" (hideToolbar = overlay): the page container stays moved up by the toolbar's height,
// hidden or shown, so the page never moves or resizes. Only the toolbar slides, by a translation that
// brings it back down over the top of the page. Web pages are Chromium windows above all of Dia's XAML,
// so the toolbar can't draw over them: while it's out, their top is cut away (a window region) by as
// much as the toolbar covers, and the toolbar shows (and takes clicks) there.
static bool OverlayToolbar() { return Engine_TweakValue(L"hideToolbar") == L"overlay"; }
static void UpdatePageClips();

static void RaiseBar(BarAnim& a, bool raise) {
    if (!raise) {
        for (auto& [w, z] : a.raised)
            if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
        a.raised.clear();
        return;
    }
    if (!a.raised.empty()) return;
    auto g = a.group.get();
    auto b = a.bar.get();
    if (!g || !b) return;
    for (mux::DependencyObject d = b; d && d != g;) {
        auto parent = muxm::VisualTreeHelper::GetParent(d);
        if (parent.try_as<muxc::Panel>())
            if (auto el = d.try_as<mux::UIElement>()) {
                a.raised.push_back({winrt::make_weak(el), muxc::Canvas::GetZIndex(el)});
                muxc::Canvas::SetZIndex(el, 1000);
            }
        d = parent;
    }
}

// Dia's start page (New Tab) is drawn in XAML with effects, so moving it by margin re-lays it out every
// frame and stutters. For it, the slide runs as a compositor translation and the margin is set once,
// at the end. Web pages are separate windows that only move, so they keep the margin slide.
static void SetTranslation(const mux::UIElement& el, float y, bool animateTo, double ms) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    ElementCompositionPreview::SetIsTranslationEnabled(el, true);
    auto v = ElementCompositionPreview::GetElementVisual(el);
    if (!animateTo) {
        v.StopAnimation(L"Translation");
        v.Properties().InsertVector3(L"Translation", {0.0f, y, 0.0f});
        return;
    }
    auto c = v.Compositor();
    auto anim = c.CreateVector3KeyFrameAnimation();
    anim.InsertKeyFrame(0.0f, {0.0f, 0.0f, 0.0f});
    anim.InsertKeyFrame(1.0f, {0.0f, y, 0.0f}, c.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f}));
    anim.Duration(std::chrono::milliseconds((int)ms));
    v.StartAnimation(L"Translation", anim);
}
static thread_local std::map<InstanceHandle, BarAnim> t_bars;
static thread_local winrt::event_token t_renderToken{};
static thread_local bool t_renderHooked = false;
// (The slide takes SlideMs: see SetCaptionHidden.)

static double NowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}

// The toolbar's pane row is outside what the rules reach. Use the selected height for the slide too,
// before a newly opened tab has completed layout.
static double RequestedPaneHeight() {
    return ToolbarHeightChoice();
}

static double BarHeight(BarAnim& a) {
    if (double height = RequestedPaneHeight()) return height;
    auto b = a.bar.get();
    double h = b ? b.ActualHeight() : 0;
    return h > 1 ? h : 40;
}

// Dia sets the row again on some tab switches: a watch reapplies the selected height before layout.
struct ThinRow {
    winrt::weak_ref<muxc::RowDefinition> row;
    mux::GridLength dia{};  // Dia's height, given back on off
    double applied = 0;
    int64_t token = 0;
    bool changing = false;
};
static thread_local std::map<void*, ThinRow> t_thinRows;

static void UpdateThinToolbar() {
    double height = RequestedPaneHeight();
    for (auto it = t_thinRows.begin(); it != t_thinRows.end();) {
        auto row = it->second.row.get();
        if (row && height) {
            ++it;
            continue;
        }
        if (row) {
            row.UnregisterPropertyChangedCallback(muxc::RowDefinition::HeightProperty(), it->second.token);
            auto current = row.Height();
            if (current.GridUnitType == mux::GridUnitType::Pixel && current.Value == it->second.applied)
                row.Height(it->second.dia);
        }
        it = t_thinRows.erase(it);
    }
    if (!height) return;
    for (auto h : FindNodes(L"NavigationChromeHost")) {
        auto grid = Obj<muxc::Grid>(h);
        if (!grid || grid.RowDefinitions().Size() == 0) continue;
        auto row = grid.RowDefinitions().GetAt(0);
        auto cur = row.Height();
        if (!t_thinRows.count(winrt::get_abi(row))) {
            if (cur.GridUnitType != mux::GridUnitType::Pixel || cur.Value <= 0) continue;
            auto key = winrt::get_abi(row);
            auto token = row.RegisterPropertyChangedCallback(muxc::RowDefinition::HeightProperty(),
                [key](mux::DependencyObject const& o, auto&&) {
                    auto it = t_thinRows.find(key);
                    auto r = o.try_as<muxc::RowDefinition>();
                    if (it == t_thinRows.end() || !r || it->second.changing) return;
                    auto v = r.Height();
                    if (v.GridUnitType == mux::GridUnitType::Pixel && v.Value == it->second.applied) return;
                    it->second.dia = v;
                    it->second.changing = true;
                    r.Height({it->second.applied, mux::GridUnitType::Pixel});
                    it->second.changing = false;
                });
            t_thinRows[key] = {winrt::make_weak(row), cur, height, token, false};
        }
        auto& state = t_thinRows.at(winrt::get_abi(row));
        state.applied = height;
        if (cur.Value != height || cur.GridUnitType != mux::GridUnitType::Pixel) {
            state.changing = true;
            row.Height({height, mux::GridUnitType::Pixel});
            state.changing = false;
        }
    }
}

// settled: fit the page to the window. Otherwise keep the page at its full (hidden-toolbar) height so
// moving it doesn't resize it.
static void ApplyOffset(BarAnim& a, double h, bool settled) {
    auto g = a.group.get();
    if (!g) return;
    if (a.overlay) {
        mux::Thickness m{a.saved.Left, a.saved.Top - h, a.saved.Right, a.saved.Bottom};
        auto cur = g.Margin();
        if (cur.Left != m.Left || cur.Top != m.Top || cur.Right != m.Right || cur.Bottom != m.Bottom) g.Margin(m);
        if (auto b = a.bar.get()) {
            float y = (float)(a.offset + h);
            if (b.Translation().y != y) b.Translation({0.0f, y, 0.0f});
        }
        RaiseBar(a, true);
        return;
    }
    double top = a.offset;
    // On Dia's start page the page keeps one height even when settled (it centers its content, so a
    // resize would make it jump); so does any page while the toolbar is only out on hover (keepSize).
    // Otherwise websites fit the window once the slide ends.
    bool constantHeight = !settled || a.keepSize || Ui_State(L"newTab");
    double bottom = constantHeight ? -(h + top) : 0;
    mux::Thickness m{a.saved.Left, a.saved.Top + top, a.saved.Right, a.saved.Bottom + bottom};
    auto cur = g.Margin();
    if (cur.Left != m.Left || cur.Top != m.Top || cur.Right != m.Right || cur.Bottom != m.Bottom) g.Margin(m);
    ClipBarGroup(a, g, h);
}

static void OnRendering(wf::IInspectable const&, wf::IInspectable const&);

static void EnsureRendering(bool on) {
    t_sliding = on;
    if (on && !t_renderHooked) {
        t_renderToken = muxm::CompositionTarget::Rendering(OnRendering);
        t_renderHooked = true;
    } else if (!on && t_renderHooked) {
        muxm::CompositionTarget::Rendering(t_renderToken);
        t_renderHooked = false;
    }
}

static void OnRendering(wf::IInspectable const&, wf::IInspectable const&) {
    bool any = false;
    double now = NowMs();
    for (auto& [hnd, a] : t_bars) {
        if (!a.animating) continue;
        double h = BarHeight(a);
        double t = (now - a.start) / SlideMs(a.to > a.from);
        if (t >= 1) {
            a.offset = a.to;
            a.animating = false;
            ApplyOffset(a, h, true);
            if (a.gpu) {
                // Same frame: the margin takes over from the translation, so nothing jumps.
                if (auto g = a.group.get()) SetTranslation(g, 0, false, 0);
                a.gpu = false;
            }
            continue;
        }
        double e = 1 - std::pow(1 - t, 3);  // ease-out cubic
        a.offset = a.from + (a.to - a.from) * e;
        if (!a.gpu) ApplyOffset(a, h, false);
        any = true;
    }
    UpdatePageClips();  // (the cut-away top of the page follows the sliding toolbar)
    for (auto& [h, st] : t_arc)
        if (st.address.get()) FlushArcTrailing(st);
    if (!any) EnsureRendering(false);
}

static bool FocusWithin(const mux::FrameworkElement& bar) {
    try {
        auto root = bar.XamlRoot();
        if (!root) return false;
        for (auto f = mux::Input::FocusManager::GetFocusedElement(root).try_as<mux::DependencyObject>(); f;
             f = muxm::VisualTreeHelper::GetParent(f))
            if (f == bar) return true;
    } catch (...) {
    }
    return false;
}

static void UpdateCaptionsForToolbar();

// Peek's preview is a Dia window shown clipped to its page: its toolbar stays where Dia puts it (so the
// page is laid out plainly under it, and the clip cuts the toolbar away).
static HWND TopWindowFor(const mux::XamlRoot& root);
static HWND t_peekWindow = nullptr;
void Ui_SetPeekWindow(HWND w) { t_peekWindow = w; }
static bool IsPeekRoot(const mux::XamlRoot& root) { return t_peekWindow && root && TopWindowFor(root) == t_peekWindow; }
static bool PeekWindowShown() { return t_peekWindow != nullptr; }

// Peek's preview window can't be resized, maximized or minimized (its edges, a double-click, Win+Up...).
// False until WinUI has made its AppWindow.
bool Ui_PeekFixedSize(HWND w) {
    try {
        auto app = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
            winrt::Microsoft::UI::WindowId{(uint64_t)(uintptr_t)w});
        if (!app) return false;
        auto presenter = app.Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
        if (!presenter) return false;
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(false);
        return true;
    } catch (...) {
        return false;
    }
}

static void UpdateHiddenToolbar() {
    UpdateThinToolbar();
    bool hide = Engine_TweakOn(L"hideToolbar") || ArcSidebarOn();
    bool show = (Engine_TweakOn(L"hideToolbar") && Engine_Hover()) ||
                (Engine_TweakOn(L"showToolbarWithSidebar") && Ui_State(L"sidebarOpen")) ||
                (Engine_TweakOn(L"showToolbarOnNewTab") && Ui_State(L"newTab"));
    bool hideAll = hide;
    for (auto gh : FindNodes(L"ContentGroup")) {
        auto& a = t_bars[gh];
        auto group = a.group.get();
        if (!group) {
            group = Obj<mux::FrameworkElement>(gh);
            if (!group) continue;
            a.group = winrt::make_weak(group);
            auto bar = FindVisual(group, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"NavigationBarHost";
            });
            if (auto fe = bar.try_as<mux::FrameworkElement>()) a.bar = winrt::make_weak(fe);
        }
        // Peek's preview window: left exactly as Dia lays it out (no hiding, no slide), so its page keeps
        // its size while Peek places it.
        bool peek = t_peekWindow && group.XamlRoot() && TopWindowFor(group.XamlRoot()) == t_peekWindow;
        hide = hideAll && !peek;
        if (!hide && !a.managed) continue;
        if (!a.managed) {
            a.saved = group.Margin();
            a.savedClip = group.Clip();
            a.managed = true;
            a.offset = 0;
            a.to = 0;
        }
        auto barEl = a.bar.get();
        // Over the page moves the toolbar itself, so it has to be the one on screen: Dia shows another
        // toolbar on its start page (the one found first is then left empty, with no size).
        if (a.overlay && (!barEl || barEl.ActualWidth() < 1)) {
            auto live = FindVisual(group, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"NavigationBarHost" && fe.ActualWidth() >= 1;
            }).try_as<mux::FrameworkElement>();
            if (live && live != barEl) {
                RaiseBar(a, false);
                if (barEl) barEl.Translation({0.0f, 0.0f, 0.0f});
                a.bar = winrt::make_weak(live);
                barEl = live;
                ApplyOffset(a, BarHeight(a), !a.animating);
            }
        }
        extern bool Tidy_Quiet();
        // Typing in the address bar (Ctrl+L) keeps it out; not while Tidy Tabs works its hidden chat (its
        // Chat button, in the toolbar, takes focus as the chat opens and gets it back as it closes).
        bool pillFocus = false;  // ☆ / ⋯ drawn in the sidebar are still in this toolbar
        for (auto& [h, st] : t_arc)
            if (auto address = st.address.get(); address && address.XamlRoot() == group.XamlRoot() && FocusWithin(address))
                pillFocus = true;
        bool focused = barEl && FocusWithin(barEl) && !pillFocus && !Tidy_Quiet();
        bool want = !hide || show || focused;
        double h = BarHeight(a);
        // Out for a while (typing in it, the sidebar open, a new tab): the page fits under it. Out on hover only:
        // the page keeps its size.
        bool held = focused || (Engine_TweakOn(L"showToolbarWithSidebar") && Ui_State(L"sidebarOpen")) ||
                    (Engine_TweakOn(L"showToolbarOnNewTab") && Ui_State(L"newTab"));
        a.keepSize = hide && !held;
        a.lift = hide ? TitleGapFor(group, a.saved.Top) : 0;
        double target = !hide ? 0 : want ? -a.lift : -h;
        // Over the page or pushing it down (switching the option, or the tweak going off, which hands the
        // page back to Dia's layout): finish any slide where it was heading, then carry on the new way.
        bool overlay = hide && Engine_TweakOn(L"hideToolbar") && OverlayToolbar();
        if (a.overlay != overlay) {
            if (a.gpu) SetTranslation(group, 0, false, 0), a.gpu = false;
            if (a.overlay && barEl) barEl.Translation({0.0f, 0.0f, 0.0f});
            if (a.overlay) RaiseBar(a, false);
            if (overlay) {
                if (group.Clip() == a.clip) group.Clip(a.savedClip);
                UnroundCut(a);
            }
            a.overlay = overlay;
            a.animating = false;
            a.offset = a.to;
            ApplyOffset(a, h, true);
        }
        if (!hide && !a.animating && a.offset > -0.5) {
            // Tweak off and the toolbar is fully back: hand Dia its own margin, clip and corners back.
            group.Margin(a.saved);
            if (group.Clip() == a.clip) group.Clip(a.savedClip);
            a.savedClip = nullptr;
            UnroundCut(a);
            a.managed = false;
            continue;
        }
        if (a.to == target && (a.animating || std::abs(a.offset - target) < 0.5)) {
            if (!a.animating) ApplyOffset(a, h, true);  // keep it put if Dia re-laid out the page
            continue;
        }
        if (a.gpu && a.animating) {
            // Changing direction mid-slide: settle where it is now, then start the new slide from there.
            ApplyOffset(a, h, false);
            SetTranslation(group, 0, false, 0);
        }
        a.from = a.offset;
        a.to = target;
        a.start = NowMs();
        a.animating = true;
        a.gpu = !a.overlay && Ui_State(L"newTab");
        if (!want || a.gpu) ApplyOffset(a, h, false);  // grow the page once up front; then it only moves
        if (a.gpu) SetTranslation(group, (float)(target - a.from), true, SlideMs(want));
        EnsureRendering(true);
    }
    for (auto it = t_bars.begin(); it != t_bars.end();)
        it = it->second.group.get() ? std::next(it) : t_bars.erase(it);
    UpdatePageClips();
    UpdateCaptionsForToolbar();
}

// ---- Over the page: the page windows' tops cut away under the toolbar.
// The windows given a region here, with the rects last cut from each (window pixels).
static thread_local std::map<HWND, std::vector<RECT>> t_pageClips;

static void UnclipPage(HWND w) {
    if (IsWindow(w)) SetWindowRgn(w, nullptr, TRUE);
}

static void UpdatePageClips() {
    // Where each window's overlaid toolbars are now, in screen pixels.
    std::map<HWND, std::vector<RECT>> bars;
    for (auto& [hnd, a] : t_bars) {
        if (!a.managed || !a.overlay) continue;
        auto g = a.group.get();
        auto b = a.bar.get();
        if (!g || !b) continue;
        auto root = g.XamlRoot();
        if (!root) continue;
        double h = BarHeight(a);
        double shown = a.offset + h;  // how much of the toolbar is in the window
        if (shown < 0.5) continue;
        HWND top = TopWindowFor(root);
        if (!top) continue;
        double sc = root.RasterizationScale();
        // The group sits a toolbar's height above where Dia would put it; the toolbar is at its top and
        // slides down by `shown`.
        auto at = g.TransformToVisual(nullptr).TransformPoint({0, 0});
        double barLeft = b.TransformToVisual(g).TransformPoint({0, 0}).X + at.X;
        POINT origin{0, 0};
        ClientToScreen(top, &origin);
        RECT r{origin.x + (LONG)std::floor(barLeft * sc), origin.y + (LONG)std::floor((at.Y + h) * sc),
               origin.x + (LONG)std::ceil((barLeft + b.ActualWidth()) * sc),
               origin.y + (LONG)std::ceil((at.Y + h + shown) * sc)};
        if (r.right > r.left && r.bottom > r.top) bars[top].push_back(r);
    }
    // Every page window (Dia's Chromium windows, not the Tidy Tabs chat kept hidden) under one of them.
    std::map<HWND, std::vector<RECT>> want;
    for (auto& [top, rects] : bars) {
        struct Ctx {
            HWND top;
            const std::vector<RECT>* rects;
            std::map<HWND, std::vector<RECT>>* want;
        } ctx{top, &rects, &want};
        EnumChildWindows(top, [](HWND w, LPARAM l) -> BOOL {
            auto& c = *(Ctx*)l;
            if (GetParent(w) != c.top) return TRUE;
            wchar_t cls[64];
            GetClassNameW(w, cls, 64);
            RECT wr, on;
            if (wcscmp(cls, L"Chrome_WidgetWin_1") || t_tidyMasked.count(w) || !IsWindowVisible(w) || !GetWindowRect(w, &wr))
                return TRUE;
            std::vector<RECT> cut;
            for (auto& r : *c.rects)
                if (IntersectRect(&on, &r, &wr)) cut.push_back({on.left - wr.left, on.top - wr.top, on.right - wr.left, on.bottom - wr.top});
            if (!cut.empty()) (*c.want)[w] = cut;
            return TRUE;
        }, (LPARAM)&ctx);
    }
    auto same = [](const std::vector<RECT>& x, const std::vector<RECT>& y) {
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); i++)
            if (!EqualRect(&x[i], &y[i])) return false;
        return true;
    };
    for (auto it = t_pageClips.begin(); it != t_pageClips.end();) {
        if (!want.count(it->first)) {
            UnclipPage(it->first);
            it = t_pageClips.erase(it);
        } else
            ++it;
    }
    for (auto& [w, cut] : want) {
        auto old = t_pageClips.find(w);
        if (old != t_pageClips.end() && same(old->second, cut)) continue;
        if (old == t_pageClips.end()) {
            // A shape someone else gave it (Dia's, or another tweak's): leave that window alone.
            HRGN cur = CreateRectRgn(0, 0, 0, 0);
            bool has = GetWindowRgn(w, cur) != ERROR;
            DeleteObject(cur);
            if (has) continue;
        }
        // Everything (the window can grow) but the toolbar.
        HRGN rgn = CreateRectRgn(-32768, -32768, 32767, 32767);
        for (auto& r : cut) {
            HRGN hole = CreateRectRgnIndirect(&r);
            CombineRgn(rgn, rgn, hole, RGN_DIFF);
            DeleteObject(hole);
        }
        SetWindowRgn(w, rgn, TRUE);  // the system now owns `rgn`
        t_pageClips[w] = cut;
    }
}

// Dia also lays an invisible window over the toolbar strip (BoostBrowser.WindowCaptionInputSink before
// Dia 1.6, BoostBrowser.NativeCaptionInputWindow since) that
// turns presses there into window drags. With the toolbar hidden the page sits under it, so its shape is
// cut down to the sidebar part; Dia's own shape is put back when the toolbar shows.
struct SinkState {
    HWND sink = nullptr;
    HRGN dia = nullptr;     // Dia's shape (owned copy), or null if it had none
    bool diaHadRegion = false;
    HRGN mine = nullptr;    // the shape we last applied (owned copy, for comparing)
};
static thread_local std::map<HWND, SinkState> t_sinks;  // keyed by top-level window

static HWND FindSink(HWND top) {
    struct Ctx { HWND found = nullptr; } ctx;
    EnumChildWindows(top, [](HWND h, LPARAM lp) -> BOOL {
        wchar_t cls[64];
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"BoostBrowser.WindowCaptionInputSink") == 0 ||
            wcscmp(cls, L"BoostBrowser.NativeCaptionInputWindow") == 0) {  // (its name since Dia 1.6)
            reinterpret_cast<Ctx*>(lp)->found = h;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.found;
}

static HRGN CopyRgn(HRGN r) {
    if (!r) return nullptr;
    HRGN c = CreateRectRgn(0, 0, 0, 0);
    CombineRgn(c, r, nullptr, RGN_COPY);
    return c;
}

static void RestoreSink(SinkState& st) {
    if (!st.sink || !IsWindow(st.sink)) return;
    HRGN current = CreateRectRgn(0, 0, 0, 0);
    bool ours = st.mine && GetWindowRgn(st.sink, current) != ERROR && EqualRgn(current, st.mine);
    DeleteObject(current);
    if (ours) SetWindowRgn(st.sink, st.diaHadRegion ? CopyRgn(st.dia) : nullptr, TRUE);
    if (st.mine) DeleteObject(st.mine), st.mine = nullptr;
}

// pageLeftPx: where the page starts, in the top-level window's client pixels.
static void TrimSink(HWND top, bool trim, int pageLeftPx) {
    auto& st = t_sinks[top];
    if (!st.sink || !IsWindow(st.sink)) st = SinkState{}, st.sink = FindSink(top);
    if (!st.sink) return;
    if (!trim) {
        if (st.mine) RestoreSink(st);
        return;
    }
    // What shape does the sink have now? If it's not the one we set, Dia changed it: that's Dia's.
    HRGN cur = CreateRectRgn(0, 0, 0, 0);
    bool has = GetWindowRgn(st.sink, cur) != ERROR;
    if (!st.mine || !has || !EqualRgn(cur, st.mine)) {
        if (st.dia) DeleteObject(st.dia);
        st.dia = has ? CopyRgn(cur) : nullptr;
        st.diaHadRegion = has;
        RECT wr;
        GetWindowRect(st.sink, &wr);
        POINT origin{0, 0};
        ClientToScreen(top, &origin);
        int keepW = pageLeftPx - (wr.left - origin.x);  // sidebar part, in the sink's own coordinates
        HRGN want = CreateRectRgn(0, 0, (std::max)(0, keepW), wr.bottom - wr.top);
        if (has) CombineRgn(want, want, cur, RGN_AND);
        if (st.mine) DeleteObject(st.mine);
        st.mine = CopyRgn(want);
        SetWindowRgn(st.sink, want, TRUE);  // the system now owns `want`
    }
    DeleteObject(cur);
}

// The top-level window owning this XAML root. Multiple windows can have the same client size.
static HWND TopWindowFor(const mux::XamlRoot& root) {
    if (!root) return nullptr;
    try {
        auto environment = root.ContentIslandEnvironment();
        if (!environment) return nullptr;
        auto id = environment.AppWindowId();
        HWND top = GetAncestor((HWND)(uintptr_t)id.Value, GA_ROOT);
        return top && IsWindow(top) ? top : nullptr;
    } catch (...) {
        return nullptr;
    }
}

static std::vector<winrt::Windows::Graphics::RectInt32> RegularToolbarClickRects(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root || ArcWindowsOn() || !TitleBarMoveOn()) return out;
    double scale = root.RasterizationScale();
    auto take = [&](const mux::FrameworkElement& fe, double x, double width) {
        auto at = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        int left = (int)std::floor(x * scale), right = (int)std::ceil((x + width) * scale);
        int top = (int)std::floor(at.Y * scale), bottom = (int)std::ceil((at.Y + fe.ActualHeight()) * scale);
        if (right > left && bottom > top) out.push_back({left, top, right - left, bottom - top});
    };
    for (auto& state : t_titleBars) {
        auto bar = state.bar.get();
        if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
        std::function<void(const mux::DependencyObject&, int)> buttons = [&](const mux::DependencyObject& d, int depth) {
            if (depth > 16) return;
            if (auto button = d.try_as<muxc::Primitives::ButtonBase>();
                button && button.ActualWidth() > 0 && button.ActualHeight() > 0 && ShownOnScreen(button)) {
                take(button, button.TransformToVisual(nullptr).TransformPoint({0, 0}).X, button.ActualWidth());
                return;
            }
            int count = muxm::VisualTreeHelper::GetChildrenCount(d);
            for (int i = 0; i < count; ++i) buttons(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
        };
        buttons(bar, 0);
        if (auto text = FindByName(bar, L"AddressRichEditBox").try_as<muxc::RichEditBox>();
            text && text.ActualWidth() > 0 && ShownOnScreen(text)) {
            winrt::hstring raw;
            text.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
            std::wstring displayed(raw);
            while (!displayed.empty() && iswspace(displayed.back())) displayed.pop_back();
            muxc::TextBlock measure;
            measure.Text(displayed);
            measure.FontFamily(text.FontFamily());
            measure.FontSize(text.FontSize());
            measure.FontWeight(text.FontWeight());
            measure.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
            double x = text.TransformToVisual(nullptr).TransformPoint({0, 0}).X + text.Padding().Left;
            double width = (std::min)(text.ActualWidth() - text.Padding().Left,
                (std::max)(64.0, std::ceil((double)measure.DesiredSize().Width) + 8));
            take(text, x, width);
        }
    }
    return out;
}

// ---- Edge-to-edge: a maximized window that sits inside the screen.
// Dia 1.8 can maximize its window onto the screen's exact rectangle (it covers the taskbar too)
// instead of hanging the window's frame off the screen's edges as Windows does. The frame is then
// inside the screen: an empty band all around the window with the desktop showing through, and the
// pointer at the very top of the screen is on that band, not on the window's top (so a hidden toolbar
// doesn't come back on hover). With edge-to-edge on, such a window's page fills all of it.
static bool InsideScreen(const RECT& win) {
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromRect(&win, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    const RECT& m = mi.rcMonitor;
    return win.left >= m.left && win.top >= m.top && win.right <= m.right && win.bottom <= m.bottom;
}

static const UINT_PTR kEdgeFrameId = 0x45324545;  // 'E2EE'

static LRESULT CALLBACK EdgeFrameProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCCALCSIZE && wp && IsZoomed(h)) {
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        RECT win = p->rgrc[0];  // the window's new rectangle (Dia's answer turns it into the page's)
        LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (InsideScreen(win)) p->rgrc[0] = win;
        return r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, EdgeFrameProc, id);
    return DefSubclassProc(h, msg, wp, lp);
}

static thread_local std::set<HWND> t_edgeFrames;

// Has Windows ask the window for its frame again (only when it's maximized inside the screen, the one
// case the answer changes).
static void RefreshFrame(HWND w) {
    RECT r;
    if (IsZoomed(w) && GetWindowRect(w, &r) && InsideScreen(r))
        SetWindowPos(w, nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}

static void UpdateEdgeFrames() {
    bool on = Engine_TweakOn(L"edgeToEdge");
    if (on) {
        std::vector<HWND> wins;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM lp) -> BOOL {
            wchar_t cls[64];
            GetClassNameW(h, cls, 64);
            if (!wcscmp(cls, L"WinUIDesktopWin32WindowClass") && h != t_peekWindow && FindSink(h))
                reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
            return TRUE;
        }, (LPARAM)&wins);
        for (HWND w : wins)
            if (!t_edgeFrames.count(w) && SetWindowSubclass(w, EdgeFrameProc, kEdgeFrameId, 0)) {
                t_edgeFrames.insert(w);
                RefreshFrame(w);
            }
    }
    for (auto it = t_edgeFrames.begin(); it != t_edgeFrames.end();) {
        if (IsWindow(*it) && on) {
            ++it;
            continue;
        }
        if (IsWindow(*it)) {
            RemoveWindowSubclass(*it, EdgeFrameProc, kEdgeFrameId);
            RefreshFrame(*it);  // (Dia's own frame back)
        }
        it = t_edgeFrames.erase(it);
    }
}

HWND Ui_TopWindowFor(const mux::XamlRoot& root) { return TopWindowFor(root); }  // (media.cpp)

// The empty space that drags the window, in window pixels, as in Arc's title bar: in Arc (Windows) the
// strip minus its left buttons, the centered group and its right buttons; in both Arc modes the sidebar's
// header row (logo, toggle, name, ← → ↻) minus its buttons and the name; with Toolbar in the title bar,
// the moved toolbar's empty space.
static std::vector<winrt::Windows::Graphics::RectInt32> ToolbarDragRects(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root) return out;
    double sc = root.RasterizationScale();
    if (ArcWindowsOn() || ArcSidebarOn()) {
        for (auto h : FindNodes(L"WindowDragHeader")) {
            auto header = Obj<mux::FrameworkElement>(h);
            if (!header || header.XamlRoot() != root || !ShownOnScreen(header) || header.ActualWidth() <= 0) continue;
            auto at = header.TransformToVisual(nullptr).TransformPoint({0, 0});
            if (at.X + header.ActualWidth() <= 0 || at.Y + header.ActualHeight() <= 0) continue;
            std::vector<std::pair<double, double>> taken;
            FirstIn(header, [&](const mux::FrameworkElement& fe) {
                bool hit = fe.try_as<muxc::Primitives::ButtonBase>() || fe.Name() == L"TitleTextPresenter";
                if (hit && fe.Visibility() == mux::Visibility::Visible && fe.ActualWidth() > 0 && ShownOnScreen(fe)) {
                    double x = fe.TransformToVisual(nullptr).TransformPoint({0, 0}).X;
                    taken.push_back({x - 2, x + fe.ActualWidth() + 2});
                }
                return false;
            });
            std::sort(taken.begin(), taken.end());
            double x = at.X, end = at.X + header.ActualWidth(), top = (std::max)(0.0, (double)at.Y), bottom = at.Y + header.ActualHeight();
            auto add = [&](double l, double r) {
                if (r - l < 4) return;
                out.push_back({(int)std::ceil(l * sc), (int)std::floor(top * sc), (int)std::floor((r - l) * sc), (int)std::floor((bottom - top) * sc)});
            };
            for (auto& [l, r] : taken) {
                if (l > x) add(x, (std::min)(l, end));
                x = (std::max)(x, r);
            }
            if (x < end) add(x, end);
        }
    }
    if (!ArcWindowsOn()) {
        auto clickable = RegularToolbarClickRects(root);
        if (!TitleBarMoveOn()) return out;
        for (auto& state : t_titleBars) {
            auto bar = state.bar.get();
            if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
            auto at = bar.TransformToVisual(nullptr).TransformPoint({0, 0});
            int first = (int)std::ceil(at.X * sc), end = (int)std::floor((at.X + bar.ActualWidth()) * sc);
            int top = (int)std::ceil((std::max)(0.0, (double)at.Y) * sc);
            int bottom = (int)std::floor((at.Y + bar.ActualHeight()) * sc);
            if (bottom <= top) continue;
            std::vector<std::pair<int, int>> occupied;
            for (auto rect : clickable)
                if (rect.Y < bottom && rect.Y + rect.Height > top)
                    occupied.push_back({rect.X, rect.X + rect.Width});
            std::sort(occupied.begin(), occupied.end());
            auto gap = [&](int left, int right) {
                if (right - left >= 2) out.push_back({left, top, right - left, bottom - top});
            };
            for (auto [left, right] : occupied) {
                if (left > first) gap(first, (std::min)(left, end));
                first = (std::max)(first, right);
            }
            if (first < end) gap(first, end);
        }
        return out;
    }
    for (auto& [h, b] : t_arcWin) {
        auto bar = b.toolbar.get();
        // (Not loaded: left in a tab's toolbar that Dia took out of the window. Its spot would be made up.)
        if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar) || bar.ActualWidth() <= 0) continue;
        auto at = bar.TransformToVisual(nullptr).TransformPoint({0, 0});
        double top = at.Y, bottom = at.Y + bar.ActualHeight();
        if (bottom <= 0) continue;  // slid away (Hide toolbar)
        std::vector<std::pair<double, double>> taken;  // x ranges with buttons
        auto take = [&](const mux::FrameworkElement& fe) {
            if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.ActualWidth() <= 0) return;
            double x = fe.TransformToVisual(nullptr).TransformPoint({0, 0}).X;
            taken.push_back({x, x + fe.ActualWidth()});
        };
        for (auto name : {L"diatweaksArcWinLeft", L"diatweaksArcWinRight"})
            if (auto p = FindByName(bar, name).try_as<muxc::Panel>())
                for (auto const& c : p.Children()) take(c.try_as<mux::FrameworkElement>());
        take(b.pill.get());
        for (auto& [w, tr] : b.moved) take(w.get());
        std::sort(taken.begin(), taken.end());
        double x = at.X, end = at.X + bar.ActualWidth();
        auto add = [&](double l, double r) {
            if (r - l < 2) return;
            out.push_back({(int)std::ceil(l * sc), (int)std::floor((std::max)(0.0, top) * sc), (int)std::floor((r - l) * sc),
                           (int)std::floor((bottom - (std::max)(0.0, top)) * sc)});
        };
        for (auto& [l, r] : taken) {
            if (l > x) add(x, (std::min)(l, end));
            x = (std::max)(x, r);
        }
        if (x < end) add(x, end);
    }
    return out;
}

static std::vector<winrt::Windows::Graphics::RectInt32> ArcHeaderButtons(const mux::XamlRoot& root);

static void UpdateArcWinCaption(CaptionState& c, const mux::XamlRoot& root) {
    if (!c.src) return;
    using R = winrt::Windows::Graphics::RectInt32;
    auto same = [](const std::vector<R>& a, const std::vector<R>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++)
            if (a[i].X != b[i].X || a[i].Y != b[i].Y || a[i].Width != b[i].Width || a[i].Height != b[i].Height) return false;
        return true;
    };
    auto curView = c.src.GetRegionRects(mui::NonClientRegionKind::Caption);
    std::vector<R> cur(curView.begin(), curView.end());
    auto mine = ToolbarDragRects(root);
    if (mine.empty()) {
        if (c.arcOn) {  // off (or the toolbar slid away): Dia's own areas back
            if (same(cur, c.arcApplied)) {
                c.self = true;
                c.src.SetRegionRects(mui::NonClientRegionKind::Caption, c.arcDia);
                c.self = false;
            }
            c.arcOn = false;
        }
        return;
    }
    if (!c.arcOn || !same(cur, c.arcApplied)) c.arcDia = cur;  // Dia set new ones (or first time)
    std::vector<R> want = c.arcDia;
    // Dia's saved caption regions can describe an earlier toolbar layout. In particular, switching
    // from Centered back to Dia's toolbar can leave them over the restored controls until a tab change.
    // Keep those native regions everywhere else, but give the current controls their pointer input.
    for (auto cut : ArcHeaderButtons(root)) {
        std::vector<R> pieces;
        for (auto rect : want) {
            int left = (std::max)(rect.X, cut.X), right = (std::min)(rect.X + rect.Width, cut.X + cut.Width);
            int top = (std::max)(rect.Y, cut.Y), bottom = (std::min)(rect.Y + rect.Height, cut.Y + cut.Height);
            if (left >= right || top >= bottom) { pieces.push_back(rect); continue; }
            if (rect.Y < top) pieces.push_back({rect.X, rect.Y, rect.Width, top - rect.Y});
            if (bottom < rect.Y + rect.Height) pieces.push_back({rect.X, bottom, rect.Width, rect.Y + rect.Height - bottom});
            if (rect.X < left) pieces.push_back({rect.X, top, left - rect.X, bottom - top});
            if (right < rect.X + rect.Width) pieces.push_back({right, top, rect.X + rect.Width - right, bottom - top});
        }
        want = std::move(pieces);
    }
    want.insert(want.end(), mine.begin(), mine.end());
    if (c.arcOn && same(want, cur)) return;
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, want);
    c.self = false;
    c.arcApplied = want;
    c.arcOn = true;
}

static bool SameRects(const std::vector<winrt::Windows::Graphics::RectInt32>& a,
                      const std::vector<winrt::Windows::Graphics::RectInt32>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].X != b[i].X || a[i].Y != b[i].Y || a[i].Width != b[i].Width || a[i].Height != b[i].Height) return false;
    return true;
}

// The Arc URL bar's header row in window pixels: the Dia logo, our sidebar / back / forward / reload
// buttons, the space name while it's there and Dia's ⌄.
static std::vector<winrt::Windows::Graphics::RectInt32> ArcHeaderButtons(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root) return out;
    double sc = root.RasterizationScale();
    auto take = [&](const mux::FrameworkElement& fe) {
        if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.ActualWidth() <= 0 || fe.ActualHeight() <= 0) return;
        if (fe.try_as<muxc::TextBlock>()) return;  // (the profile emoji: nothing to click)
        auto at = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        int left = (std::max)(0, (int)std::floor(at.X * sc));
        int top = (std::max)(0, (int)std::floor(at.Y * sc));
        int right = (int)std::ceil((at.X + fe.ActualWidth()) * sc);
        int bottom = (int)std::ceil((at.Y + fe.ActualHeight()) * sc);
        if (right > left && bottom > top) out.push_back({left, top, right - left, bottom - top});
    };
    for (auto& st : t_titleBars)
        if (st.chrome && st.chrome.XamlRoot() == root)
            for (auto& [button, index] : st.chromeButtons) take(button);
    auto regular = RegularToolbarClickRects(root);
    out.insert(out.end(), regular.begin(), regular.end());
    if (ArcWindowsOn())
        for (auto& [h, b] : t_arcWin) {
            auto bar = b.toolbar.get();
            if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
            // Dia's native title-bar regions still describe the buttons' old positions.
            take(b.pill.get());
            for (auto& [w, transform] : b.moved) take(w.get());
            for (auto name : {L"diatweaksArcWinLeft", L"diatweaksArcWinRight"})
                if (auto panel = FindByName(bar, name).try_as<muxc::Panel>())
                    for (auto const& child : panel.Children()) take(child.try_as<mux::FrameworkElement>());
        }
    // The native sidebar logo also needs passthrough with the regular and Centered toolbars. Dia's
    // caption region can cover it even though only Arc sidebar mode has an entry in t_arc.
    if (auto header = FindInRoot(L"WindowDragHeader", root); header && header.IsLoaded() && ShownOnScreen(header)) {
        auto logo = FindByName(header, L"AppMenuButton");
        if (logo && logo.IsLoaded() && ShownOnScreen(logo)) take(logo);
    }
    if (!ArcSidebarOn()) return out;
    for (auto& [h, st] : t_arc) {
        auto header = st.header.get();
        if (!header || header.XamlRoot() != root || !ShownOnScreen(header)) continue;
        for (auto const& child : header.Children()) {
            auto fe = child.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            if (auto panel = fe.try_as<muxc::Panel>(); panel && std::wstring_view(fe.Name()).starts_with(L"diatweaksArc"))
                for (auto const& c : panel.Children()) take(c.try_as<mux::FrameworkElement>());
            else take(fe);
        }
    }
    return out;
}

// The window's top 32 px are its title bar, which drags the window, except where Dia marks areas as
// passthrough (its buttons). Dia leaves out the sidebar header's buttons, so the top halves of the Dia logo
// (and, with the Arc URL bar, of the sidebar / back / forward / reload buttons put there) took no clicks.
// With the Arc URL bar the header's buttons are added; the gaps between them still drag.
static void UpdateArcHeaderPassthrough(CaptionState& c, const mux::XamlRoot& root) {
    if (!c.src) return;
    using R = winrt::Windows::Graphics::RectInt32;
    const auto kind = mui::NonClientRegionKind::Passthrough;
    auto set = [&](const std::vector<R>& rects) {
        c.self = true;
        if (rects.empty()) c.src.ClearRegionRects(kind);
        else c.src.SetRegionRects(kind, rects);
        c.self = false;
    };
    auto buttons = ArcHeaderButtons(root);
    auto curView = c.src.GetRegionRects(kind);
    std::vector<R> cur(curView.begin(), curView.end());
    if (buttons.empty()) {
        if (c.passOn) {
            if (SameRects(cur, c.passApplied)) set(c.passDia);
            c.passOn = false;
        }
        return;
    }
    if (!c.passOn || !SameRects(cur, c.passApplied)) c.passDia = cur;  // Dia set new ones (or first time)
    std::vector<R> want = c.passDia;
    // Native passthrough can still cover the whole old address field. Its empty ends now drag;
    // remove those pieces before adding the actual text and button click areas.
    for (auto cut : ToolbarDragRects(root)) {
        std::vector<R> pieces;
        for (auto rect : want) {
            int left = (std::max)(rect.X, cut.X), right = (std::min)(rect.X + rect.Width, cut.X + cut.Width);
            int top = (std::max)(rect.Y, cut.Y), bottom = (std::min)(rect.Y + rect.Height, cut.Y + cut.Height);
            if (left >= right || top >= bottom) { pieces.push_back(rect); continue; }
            if (rect.Y < top) pieces.push_back({rect.X, rect.Y, rect.Width, top - rect.Y});
            if (bottom < rect.Y + rect.Height) pieces.push_back({rect.X, bottom, rect.Width, rect.Y + rect.Height - bottom});
            if (rect.X < left) pieces.push_back({rect.X, top, left - rect.X, bottom - top});
            if (right < rect.X + rect.Width) pieces.push_back({right, top, rect.X + rect.Width - right, bottom - top});
        }
        want = std::move(pieces);
    }
    want.insert(want.end(), buttons.begin(), buttons.end());
    if (c.passOn && SameRects(want, cur)) return;
    set(want);
    c.passApplied = want;
    c.passOn = true;
}

// While a window's toolbar is hidden, its old drag areas over the page are trimmed away.
static void UpdateCaptionTrim() {
    for (auto& [h, c] : t_caption) {
        auto grid = c.grid.get();
        if (!grid || !c.src) continue;
        auto root = grid.XamlRoot();
        if (!root) continue;
        bool hiddenBar = false;
        double left = 0;
        for (auto& [bh, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            hiddenBar = a.to < -a.lift - 0.5;
            left = g.TransformToVisual(nullptr).TransformPoint({0, 0}).X * root.RasterizationScale();
        }
        HWND top = TopWindowFor(root);
        if (hiddenBar && !ArcWindowsOn()) UpdateArcWinCaption(c, root);
        if (hiddenBar) {
            int pl = (int)left;
            if (pl != c.pageLeft) {
                c.pageLeft = pl, UntrimCaption(c);  // sidebar resized: start from Dia's again
                if (top) TrimSink(top, false, pl);
            }
            TrimCaption(c);
        } else
            UntrimCaption(c);
        if (top) TrimSink(top, hiddenBar, c.pageLeft);
        if (!hiddenBar || ArcWindowsOn()) UpdateArcWinCaption(c, root);  // (the sidebar header's drag areas too)
        UpdateArcHeaderPassthrough(c, root);
    }
}

// Window buttons follow the toolbar: they fade out as it slides away and back in as it comes back.
static void UpdateCaptionsForToolbar() {
    UpdateCaptionButtons([](const mux::FrameworkElement& grid) {
        auto root = grid.XamlRoot();
        for (auto& [h, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            return a.to < -a.lift - 0.5;  // heading to (or at) hidden
        }
        return false;
    }, [](const mux::FrameworkElement& grid) {
        auto root = grid.XamlRoot();
        for (auto& [h, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            if (a.animating) return std::numeric_limits<double>::quiet_NaN();  // layout may lag a frame
            return a.offset + a.lift;  // the group's margin carries it (from where it rests out)
        }
        return 0.0;
    });
    UpdateCaptionTrim();
}

void Ui_StateApplied() {
    try {
        UpdateHiddenToolbar();
    } catch (...) {
    }
}

// ---------------------------------------------------------------- watching overridden properties
// When Dia sets a property that a tweak overrides, WinUI calls us synchronously, before the frame is
// drawn, so the engine can put the tweak's value straight back. Without this, Dia's value shows until
// the next re-assert (a visible flash, e.g. the page inset while the sidebar opens or closes).

static thread_local std::set<std::pair<InstanceHandle, std::wstring>> t_watched;

static std::wstring Num(double v) {
    wchar_t b[32];
    swprintf(b, 32, L"%g", v);
    return b;
}

static mux::DependencyProperty PropFor(const mux::DependencyObject& o, const std::wstring& prop) {
    if (prop == L"Margin") return mux::FrameworkElement::MarginProperty();
    if (prop == L"Visibility") return mux::UIElement::VisibilityProperty();
    if (prop == L"Opacity") return mux::UIElement::OpacityProperty();
    if (prop == L"Width") return mux::FrameworkElement::WidthProperty();
    if (prop == L"Height") return mux::FrameworkElement::HeightProperty();
    if (prop == L"CornerRadius") {
        if (o.try_as<muxc::Border>()) return muxc::Border::CornerRadiusProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::CornerRadiusProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::CornerRadiusProperty();
    }
    if (prop == L"BorderThickness") {
        if (o.try_as<muxc::Border>()) return muxc::Border::BorderThicknessProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::BorderThicknessProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::BorderThicknessProperty();
    }
    if (prop == L"Padding") {
        if (o.try_as<muxc::Border>()) return muxc::Border::PaddingProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::PaddingProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::PaddingProperty();
    }
    return nullptr;
}

static std::wstring ValueText(const wf::IInspectable& v) {
    if (!v) return {};
    if (auto t = v.try_as<wf::IReference<mux::Thickness>>()) {
        auto x = t.Value();
        return Num(x.Left) + L"," + Num(x.Top) + L"," + Num(x.Right) + L"," + Num(x.Bottom);
    }
    if (auto c = v.try_as<wf::IReference<mux::CornerRadius>>()) {
        auto x = c.Value();
        return Num(x.TopLeft) + L"," + Num(x.TopRight) + L"," + Num(x.BottomRight) + L"," + Num(x.BottomLeft);
    }
    if (auto d = v.try_as<wf::IReference<double>>()) return Num(d.Value());
    if (auto vis = v.try_as<wf::IReference<mux::Visibility>>())
        return vis.Value() == mux::Visibility::Visible ? L"Visible" : L"Collapsed";
    return {};
}

void Ui_WatchProperty(InstanceHandle h, const std::wstring& prop) {
    if (t_watched.count({h, prop})) return;
    try {
        auto o = Obj<mux::DependencyObject>(h);
        if (!o) return;
        auto dp = PropFor(o, prop);
        if (!dp) return;
        t_watched.insert({h, prop});
        o.RegisterPropertyChangedCallback(dp, [h, prop](mux::DependencyObject const& sender,
                                                        mux::DependencyProperty const& p) {
            try {
                Engine_OnDiaChanged(h, prop, ValueText(sender.ReadLocalValue(p)));
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

// Dia's data bindings on properties the rules override (Engine_* in tap.cpp): the engine can only put a
// value back, which would leave the property frozen at it, so the binding itself is kept here.
static thread_local std::map<std::pair<InstanceHandle, std::wstring>, mux::Data::BindingBase> t_savedBindings;

static mux::DependencyProperty BindingPropFor(const mux::DependencyObject& o, const std::wstring& prop) {
    if (auto dp = PropFor(o, prop)) return dp;
    if (prop == L"IsHitTestVisible") return mux::UIElement::IsHitTestVisibleProperty();
    if (prop == L"MaxWidth") return mux::FrameworkElement::MaxWidthProperty();
    if (prop == L"MinWidth") return mux::FrameworkElement::MinWidthProperty();
    if (prop == L"MaxHeight") return mux::FrameworkElement::MaxHeightProperty();
    if (prop == L"MinHeight") return mux::FrameworkElement::MinHeightProperty();
    if (prop == L"HorizontalAlignment") return mux::FrameworkElement::HorizontalAlignmentProperty();
    if (prop == L"VerticalAlignment") return mux::FrameworkElement::VerticalAlignmentProperty();
    return nullptr;
}

bool Ui_SaveBinding(InstanceHandle h, const std::wstring& prop) {
    try {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe) return false;
        auto dp = BindingPropFor(fe, prop);
        if (!dp) return false;
        auto be = fe.GetBindingExpression(dp);
        if (!be || !be.ParentBinding()) return false;
        t_savedBindings.insert_or_assign(std::make_pair(h, prop), be.ParentBinding());
        return true;
    } catch (...) {
        return false;
    }
}

bool Ui_RestoreBinding(InstanceHandle h, const std::wstring& prop) {
    auto it = t_savedBindings.find({h, prop});
    if (it == t_savedBindings.end()) return false;
    auto binding = it->second;
    t_savedBindings.erase(it);
    try {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe) return false;
        auto dp = BindingPropFor(fe, prop);
        if (!dp) return false;
        fe.SetBinding(dp, binding);
        return true;
    } catch (...) {
        return false;
    }
}

void Ui_ForgetBinding(InstanceHandle h, const std::wstring& prop) { t_savedBindings.erase({h, prop}); }

// Toolbar in the title bar: Dia's drag button over the address box is gone up there and the address text
// only displays (tweaks.conf), so a click on the field opens Dia's address box, as Ctrl+L does. Clicks on
// the field's own buttons (site menu, ...) stay theirs.
// The fields already hooked, by the element itself (a handle can be reused for a new one), and only while
// Dia keeps them: fields it has dropped (each tab brings its own) are let go as new ones come.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_addressClickHooked;

static void HookAddressClicks() {
    // (Centered keeps the address text a display itself and opens its own box on a click.)
    if (!TitleBarMoveOn() || ArcWindowsOn()) return;
    for (auto h : FindNodes(L"AssistantBar")) {
        auto bar = Obj<mux::UIElement>(h);
        if (!bar) continue;
        bool hooked = false;
        for (auto& w : t_addressClickHooked) hooked |= w.get() == bar;
        if (hooked) continue;
        t_addressClickHooked.erase(std::remove_if(t_addressClickHooked.begin(), t_addressClickHooked.end(),
                                                  [](auto& w) { return !w.get(); }),
                                   t_addressClickHooked.end());
        t_addressClickHooked.push_back(winrt::make_weak(bar));
        bar.AddHandler(mux::UIElement::PointerPressedEvent(),
                       winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& sender,
                                                                             mux::Input::PointerRoutedEventArgs const& e) {
                           try {
                               if (!TitleBarMoveOn() || ArcWindowsOn()) return;
                               auto bar = sender.try_as<mux::UIElement>();
                               if (!bar || !e.GetCurrentPoint(bar).Properties().IsLeftButtonPressed()) return;
                               for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                                    d = muxm::VisualTreeHelper::GetParent(d)) {
                                   if (d.try_as<muxc::Primitives::ButtonBase>()) return;
                                   if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"AssistantBar") break;
                               }
                               // Ctrl+L is sent as keys: with Shift or Alt held Dia would get another shortcut.
                               if ((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU)) & 0x8000) return;
                               e.Handled(true);
                               OpenCommandBar();
                           } catch (...) {
                           }
                       })),
                       true);
    }
}

// ---- Bookmark in ⋯ menu: Dia's ☆ button is hidden and its site menu (⋯, a MenuFlyout Dia fills in code)
// gets a first item that does what ☆ does: pressing the hidden ☆ opens Dia's own bookmark editor. The
// item copies ☆'s label and glyph each time the menu opens (they change once the page is bookmarked).
static thread_local std::vector<SavedProp> t_bookmarkHidden;  // ☆ buttons hidden here (not Centered's)
static thread_local std::vector<winrt::weak_ref<muxc::Button>> t_siteMenuHooked;
static thread_local std::vector<winrt::weak_ref<muxc::MenuFlyout>> t_siteFlyoutHooked;
static thread_local winrt::weak_ref<muxc::Button> t_bookmarkToPress;  // picked in the menu, pressed once it closes

// The ☆ next to a site menu button (both sit in Dia's UrlBarTrailingStack).
static muxc::Button BookmarkBeside(const mux::FrameworkElement& siteMenu) {
    if (auto stack = muxm::VisualTreeHelper::GetParent(siteMenu).try_as<mux::FrameworkElement>())
        return FindByName(stack, L"BookmarkButton").try_as<muxc::Button>();
    return nullptr;
}

// The editor has closed: ☆ back to hidden (by LayoutArcWin in Centered, else UpdateBookmarkInMenu).
static void EndBookmarkPress() {
    auto& p = t_bookmarkPress;
    if (!p.star) return;
    for (auto* s : {&p.minW, &p.maxW, &p.op, &p.hit}) PutBack(*s);
    p = {};
    LayoutArcWinSafe([](const ArcWinBar&) { return true; });
}

// Presses the hidden ☆ so Dia opens its bookmark editor. ☆ is shown for that (no width, see-through, not
// clickable), as the editor's anchor, until the editor closes (UpdateBookmarkInMenu watches for that).
static void PressPendingBookmark() {
    auto bookmark = t_bookmarkToPress.get();
    t_bookmarkToPress = nullptr;
    if (!bookmark) return;
    if (auto q = bookmark.DispatcherQueue())
        q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, [weak = winrt::make_weak(bookmark)] {
            auto b = weak.get();
            if (!b) return;
            EndBookmarkPress();
            auto& p = t_bookmarkPress;
            p.star = winrt::make_weak<mux::FrameworkElement>(b);
            p.minW = SaveProp(b, mux::FrameworkElement::MinWidthProperty());
            p.maxW = SaveProp(b, mux::FrameworkElement::MaxWidthProperty());
            p.op = SaveProp(b, mux::UIElement::OpacityProperty());
            p.hit = SaveProp(b, mux::UIElement::IsHitTestVisibleProperty());
            p.since = GetTickCount64();
            b.MinWidth(0), b.MaxWidth(0), b.Opacity(0), b.IsHitTestVisible(false);
            LayoutArcWinSafe([](const ArcWinBar&) { return true; });  // Centered gives ☆ its binding back
            if (b.Visibility() != mux::Visibility::Visible) b.Visibility(mux::Visibility::Visible);
            b.UpdateLayout();
            try {
                winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
                Log("bookmark in menu: ☆ pressed");
            } catch (winrt::hresult_error const& e) {
                Log("bookmark in menu: ☆ press failed 0x%08lx", (unsigned long)e.code());
                EndBookmarkPress();
            }
        });
}

// Dia's bookmark editor (a Flyout) still open for this window?
static bool FlyoutOpen(const mux::FrameworkElement& any) {
    if (!any || !any.XamlRoot()) return false;
    for (auto popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(any.XamlRoot()))
        if (popup.Child().try_as<muxc::FlyoutPresenter>()) return true;
    return false;
}

// Puts our item (and a separator under it) at the top of the menu's items, or takes it out when the
// option is off. `items` is the MenuFlyout's Items (or, failing that, its presenter's).
template <class Items>
static void FillSiteMenu(Items items, const muxc::Button& siteMenu) {
    for (int32_t i = (int32_t)items.Size() - 1; i >= 0; i--)
        if (auto fe = items.GetAt(i).template try_as<mux::FrameworkElement>();
            fe && (fe.Name() == L"diatweaksBookmarkItem" || fe.Name() == L"diatweaksBookmarkSep"))
            items.RemoveAt(i);
    if (!BookmarkInMenuOn()) return;
    auto bookmark = BookmarkBeside(siteMenu);
    if (!bookmark) return;
    namespace ap = winrt::Microsoft::UI::Xaml::Automation;
    muxc::FontIcon icon;
    icon.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(L"\xE734");
    if (auto star = FindByName(bookmark, L"BookmarkButtonIcon").try_as<muxc::FontIcon>()) icon.Glyph(star.Glyph());
    // Dia's label stays "Bookmark this page" once it's bookmarked; its glyph turns filled (E735).
    std::wstring text = ap::AutomationProperties::GetName(bookmark).c_str();
    if (icon.Glyph() == L"\xE735") text = L"Edit bookmark";
    else if (text.empty()) text = L"Bookmark this page";
    muxc::MenuFlyoutItem item;
    item.Name(L"diatweaksBookmarkItem");
    item.Text(text);
    item.Icon(icon);
    item.Click([weak = winrt::make_weak(bookmark)](auto&&, auto&&) { t_bookmarkToPress = weak; });
    muxc::MenuFlyoutSeparator sep;
    sep.Name(L"diatweaksBookmarkSep");
    items.InsertAt(0, sep);
    items.InsertAt(0, item);
}

// Dia's ⋯ menu: its own MenuFlyout when the button carries one; else the menu that's open after a click.
static void HookSiteMenu(const muxc::Button& siteMenu) {
    muxc::MenuFlyout flyout = siteMenu.Flyout().try_as<muxc::MenuFlyout>();
    if (!flyout) flyout = muxc::Primitives::FlyoutBase::GetAttachedFlyout(siteMenu).try_as<muxc::MenuFlyout>();
    if (flyout) {
        if (std::any_of(t_siteFlyoutHooked.begin(), t_siteFlyoutHooked.end(), [&](auto& w) { return w.get() == flyout; }))
            return;
        t_siteFlyoutHooked.push_back(winrt::make_weak(flyout));
        Log("bookmark in menu: hooked the site menu's MenuFlyout");
        flyout.Opened([weakBtn = winrt::make_weak(siteMenu)](wf::IInspectable const& s, auto&&) {
            auto f = s.try_as<muxc::MenuFlyout>();
            auto b = weakBtn.get();
            if (f && b) try { FillSiteMenu(f.Items(), b); } catch (...) {}
        });
        flyout.Closed([](auto&&, auto&&) { PressPendingBookmark(); });
        return;
    }
    // No flyout on the button: Dia builds and shows the menu in its click handler (which ran before ours).
    Log("bookmark in menu: site menu has no flyout property; using the open menu");
    siteMenu.Click([](wf::IInspectable const& s, auto&&) {
        auto b = s.try_as<muxc::Button>();
        if (!b || !b.XamlRoot()) return;
        auto fill = [weak = winrt::make_weak(b)] {
            auto b = weak.get();
            if (!b || !b.XamlRoot()) return;
            for (auto popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(b.XamlRoot())) {
                auto presenter = popup.Child().try_as<muxc::MenuFlyoutPresenter>();
                if (!presenter) continue;
                try {
                    if (auto src = presenter.ItemsSource().try_as<wf::Collections::IVector<muxc::MenuFlyoutItemBase>>())
                        FillSiteMenu(src, b);
                    else
                        FillSiteMenu(presenter.Items(), b);
                } catch (...) {
                }
                // The press waits for the menu to go (pressing ☆ while it closes would dismiss the editor too).
                popup.Closed([](auto&&, auto&&) { PressPendingBookmark(); });
            }
        };
        if (auto q = b.DispatcherQueue()) q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::High, fill);
    });
}

static void UpdateBookmarkInMenu() {
    bool on = BookmarkInMenuOn();
    if (auto star = t_bookmarkPress.star.get()) {
        // (the editor opens a moment after the press)
        if (!on || (GetTickCount64() - t_bookmarkPress.since > 800 && !FlyoutOpen(star))) EndBookmarkPress();
    } else if (t_bookmarkPress.star) {
        t_bookmarkPress = {};
    }
    // ☆ buttons Centered lays out are hidden there (LayoutArcWin); the rest here.
    std::vector<mux::FrameworkElement> centered;
    if (ArcWindowsOn())
        for (auto& [h, b] : t_arcWin)
            if (auto source = b.st.source.get())
                if (auto host = FindByName(source, L"AssistantBarHost"))
                    if (auto star = FindByName(host, L"BookmarkButton")) centered.push_back(star);
    auto isCentered = [&](const mux::FrameworkElement& fe) {
        return std::find(centered.begin(), centered.end(), fe) != centered.end();
    };
    for (auto it = t_bookmarkHidden.begin(); it != t_bookmarkHidden.end();) {
        auto el = it->el.get();
        if (!el || !on || isCentered(el)) {
            PutBack(*it);
            it = t_bookmarkHidden.erase(it);
        } else {
            if (!BookmarkPressing(el) && el.Visibility() != mux::Visibility::Collapsed) el.Visibility(mux::Visibility::Collapsed);
            ++it;
        }
    }
    if (!on) return;
    for (auto h : FindNodes(L"BookmarkButton")) {
        auto star = Obj<mux::FrameworkElement>(h);
        if (!star || isCentered(star)) continue;
        if (std::any_of(t_bookmarkHidden.begin(), t_bookmarkHidden.end(), [&](auto& s) { return s.el.get() == star; }))
            continue;
        t_bookmarkHidden.push_back(SaveProp(star, mux::UIElement::VisibilityProperty()));
        star.Visibility(mux::Visibility::Collapsed);
    }
    t_siteMenuHooked.erase(std::remove_if(t_siteMenuHooked.begin(), t_siteMenuHooked.end(), [](auto& w) { return !w.get(); }),
                           t_siteMenuHooked.end());
    for (auto h : FindNodes(L"SiteMenuButton")) {
        auto b = Obj<muxc::Button>(h);
        if (!b || std::any_of(t_siteMenuHooked.begin(), t_siteMenuHooked.end(), [&](auto& w) { return w.get() == b; }))
            continue;
        t_siteMenuHooked.push_back(winrt::make_weak(b));
        try {
            HookSiteMenu(b);
        } catch (...) {
        }
    }
}

// `diatweaks probe MENUITEM:<text>`: clicks the open menu's item with that text (for testing).
bool Ui_ClickMenuItem(const std::wstring& text) {
    for (auto h : FindNodes(L"SidebarBorder")) {
        auto any = Obj<mux::FrameworkElement>(h);
        if (!any || !any.XamlRoot()) continue;
        for (auto popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(any.XamlRoot()))
            if (auto presenter = popup.Child().try_as<muxc::MenuFlyoutPresenter>())
                for (auto const& o : presenter.Items())
                    if (auto item = o.try_as<muxc::MenuFlyoutItem>(); item && std::wstring(item.Text()) == text) {
                        winrt::Microsoft::UI::Xaml::Automation::Peers::MenuFlyoutItemAutomationPeer(item).Invoke();
                        return true;
                    }
        break;
    }
    return false;
}

// ---------------------------------------------------------------- tick

// ---- Chat button: no box behind it at rest in the title bar (Toolbar in the title bar, the Arc URL bar),
// like the toolbar's other buttons; Dia's own hover and pressed fill while the pointer is on it. Dia keeps
// the box in the button's BackgroundBorder, which is hidden while the pointer is away.
struct ChatHover {
    winrt::weak_ref<muxc::Button> button;
    winrt::weak_ref<mux::UIElement> border;
};
static thread_local std::vector<ChatHover> t_chatHover;

static void ShowChatBox(const muxc::Button& b) {
    for (auto& c : t_chatHover)
        if (c.button.get() == b)
            if (auto border = c.border.get()) {
                double want = b.IsPointerOver() ? 1.0 : 0.0;
                if (border.Opacity() != want) border.Opacity(want);
            }
}

// Chat button set to Icon: Dia's chat icon shape sits 1 px under the middle of its button, below the
// toolbar's other icons, so it's lifted.
static void LiftChatIcon(const muxc::Button& b, bool lift) {
    if (auto icon = FindByName(b, L"ChatButtonIcon")) {
        float want = lift ? -1.0f : 0.0f;
        if (icon.Translation().y != want) icon.Translation({0, want, 0});
    }
}

static void UpdateChatButtonHover() {
    bool chatOn = Engine_TweakOn(L"chatButton");
    std::wstring chat = chatOn ? Engine_TweakValue(L"chatButton") : L"";
    bool iconOnly = chat == L"icon";
    bool on = (TitleBarOn() || Engine_TweakOn(L"arcUrlBar") || iconOnly) && chat != L"none";
    t_chatHover.erase(std::remove_if(t_chatHover.begin(), t_chatHover.end(),
                                     [](const ChatHover& c) { return !c.button.get() || !c.border.get(); }),
                      t_chatHover.end());
    if (!on) {
        for (auto& c : t_chatHover) {
            if (auto border = c.border.get()) border.Opacity(1);
            if (auto b = c.button.get()) LiftChatIcon(b, false);
        }
        t_chatHover.clear();  // (the pointer handlers stay; they do nothing for a button not listed here)
        return;
    }
    if (!iconOnly)
        for (auto& c : t_chatHover)
            if (auto b = c.button.get()) LiftChatIcon(b, false);
    static thread_local std::vector<winrt::weak_ref<muxc::Button>> hooked;
    hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
    for (auto h : FindNodes(L"ChatButton")) {
        auto b = Obj<muxc::Button>(h);
        if (!b) continue;
        bool known = false;
        for (auto& c : t_chatHover)
            if (c.button.get() == b) known = true;
        if (known) {
            ShowChatBox(b);  // re-synced every pass: a button moved or hidden under the pointer gets no PointerExited
            if (iconOnly) LiftChatIcon(b, true);
            continue;
        }
        auto border = FindByName(b, L"BackgroundBorder");
        if (!border) continue;  // its template isn't built yet
        t_chatHover.push_back({winrt::make_weak(b), winrt::make_weak<mux::UIElement>(border)});
        if (iconOnly) LiftChatIcon(b, true);
        if (std::none_of(hooked.begin(), hooked.end(), [&](auto& w) { return w.get() == b; })) {
            hooked.push_back(winrt::make_weak(b));
            auto update = mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const&) {
                if (auto btn = s.try_as<muxc::Button>()) ShowChatBox(btn);
            });
            for (auto ev : {mux::UIElement::PointerEnteredEvent(), mux::UIElement::PointerExitedEvent(),
                            mux::UIElement::PointerCaptureLostEvent(), mux::UIElement::PointerCanceledEvent()})
                b.AddHandler(ev, winrt::box_value(update), true);
        }
        border.Opacity(b.IsPointerOver() ? 1.0 : 0.0);
    }
}

// ---- Page loading animation set to Simplified: keeps Dia's thin loading line at the bottom of the address
// field and clips away the glow above it, without changing its progress, timing or visibility.
struct LoadingClipState {
    winrt::weak_ref<mux::FrameworkElement> element;
    muxm::RectangleGeometry saved{nullptr};
    muxm::RectangleGeometry clip{nullptr};
    winrt::event_token sizeToken{};
};
static thread_local std::vector<LoadingClipState> t_loadingClips;

static void SizeLoadingClip(const mux::FrameworkElement& element, const muxm::RectangleGeometry& clip) {
    double height = (std::max)(0.0, element.ActualHeight());
    double line = (std::min)(2.0, height);
    clip.Rect({0, (float)(height - line), (float)(std::max)(0.0, element.ActualWidth()), (float)line});
}

static void UpdateLoadingClip() {
    if (!Engine_TweakOn(L"loadingAnimation") || Engine_TweakValue(L"loadingAnimation") != L"simplified") {
        for (auto& state : t_loadingClips)
            if (auto element = state.element.get()) {
                element.SizeChanged(state.sizeToken);
                if (element.Clip() == state.clip) element.Clip(state.saved);
            }
        t_loadingClips.clear();
        return;
    }
    t_loadingClips.erase(std::remove_if(t_loadingClips.begin(), t_loadingClips.end(),
                                        [](const LoadingClipState& state) { return !state.element.get(); }),
                         t_loadingClips.end());
    for (auto handle : FindNodes(L"LoadingIndicatorLayer")) {
        auto element = Obj<mux::FrameworkElement>(handle);
        if (!element) continue;
        if (std::any_of(t_loadingClips.begin(), t_loadingClips.end(),
                        [&](const LoadingClipState& state) { return state.element.get() == element; }))
            continue;
        LoadingClipState state{winrt::make_weak(element), element.Clip(), muxm::RectangleGeometry()};
        SizeLoadingClip(element, state.clip);
        auto clip = state.clip;
        state.sizeToken = element.SizeChanged([clip](const wf::IInspectable& sender, const mux::SizeChangedEventArgs&) {
            if (auto el = sender.try_as<mux::FrameworkElement>()) SizeLoadingClip(el, clip);
        });
        element.Clip(state.clip);
        t_loadingClips.push_back(std::move(state));
    }
}

// Dia uses the same hover color for the native address field and its buttons. When
// those colors coincide, give the hovered button a contrasting shade of that color.
struct AddressButtonHover {
    winrt::weak_ref<muxc::Button> button;
    winrt::weak_ref<muxc::Border> border;
    SavedProp background;
    muxm::SolidColorBrush fill{nullptr};
};
static thread_local std::vector<AddressButtonHover> t_addressButtonHover;

static void UpdateAddressButtonHover() {
    for (auto it = t_addressButtonHover.begin(); it != t_addressButtonHover.end();) {
        auto button = it->button.get();
        auto border = it->border.get();
        if (!button || !border || !button.IsPointerOver() || Engine_TweakOn(L"arcUrlBar") || TitleBarOn()) {
            PutBack(it->background);
            it = t_addressButtonHover.erase(it);
        } else {
            if (border.Background() != it->fill) border.Background(it->fill);
            ++it;
        }
    }
    if (Engine_TweakOn(L"arcUrlBar") || TitleBarOn()) return;
    for (auto name : {L"BookmarkButton", L"SiteMenuButton"})
        for (auto h : FindNodes(name)) {
            auto button = Obj<muxc::Button>(h);
            if (!button || !button.IsPointerOver()) continue;
            if (std::any_of(t_addressButtonHover.begin(), t_addressButtonHover.end(),
                            [&](auto& s) { return s.button.get() == button; })) continue;
            auto border = FindByName(button, L"BackgroundBorder").try_as<muxc::Border>();
            muxc::Border field{nullptr};
            for (auto p = muxm::VisualTreeHelper::GetParent(button); p; p = muxm::VisualTreeHelper::GetParent(p))
                if (auto fe = p.try_as<muxc::Border>(); fe && fe.Name() == L"AssistantBar") { field = fe; break; }
            auto fieldBrush = field ? field.Background().try_as<muxm::SolidColorBrush>() : nullptr;
            auto buttonBrush = border ? border.Background().try_as<muxm::SolidColorBrush>() : nullptr;
            if (!fieldBrush || !buttonBrush || fieldBrush.Color().A != 255 || fieldBrush.Color() != buttonBrush.Color()) continue;
            auto color = fieldBrush.Color();
            int delta = (int(color.R) * 299 + int(color.G) * 587 + int(color.B) * 114 < 128000) ? 32 : -32;
            auto shift = [delta](uint8_t c) { return static_cast<uint8_t>((std::clamp)(int(c) + delta, 0, 255)); };
            color.R = shift(color.R); color.G = shift(color.G); color.B = shift(color.B);
            AddressButtonHover state{winrt::make_weak(button), winrt::make_weak(border),
                                     SaveProp(border, muxc::Border::BackgroundProperty()), muxm::SolidColorBrush(color)};
            border.Background(state.fill);
            t_addressButtonHover.push_back(std::move(state));
        }
}

bool Ui_Tick() {
    static thread_local int tick = 0;
    tick++;
    if (tick == 20) {
        size_t n = 0;
        Engine_ForEachNode([&](const NodeRef&) { n++; });
        Log("ui running on thread %lu (%zu elements)", GetCurrentThreadId(), n);
    }
    bool changed = false;
    const char* stage = "states";  // which step failed, for the log
    try {
        if (tick % 2 == 0) changed = UpdateStates();
        UpdateAddressWheelHook();
        stage = "arc";
        UpdateAddressBars();
        stage = "startPages";
        StyleStartPages();
        UpdateNewTabEffect();
        stage = "hiddenToolbar";
        UpdateHiddenToolbar();
        UpdateAddressButtonHover();
        stage = "titleBar";
        // Guarded on its own: a failure here must not skip the rest of the tick (settings among them, where
        // the patch is switched off).
        try {
            UpdateTitleBar();
            HookAddressClicks();
            // (New popovers are hooked as Dia adds them, ScheduleAnchor, and every few ticks by the look pass.)
        } catch (winrt::hresult_error const& e) {
            static int logged = 0;
            if (logged < 20) logged++, Log("ui tick error 0x%08lx (titleBar)", (unsigned long)e.code());
        } catch (...) {
            static int logged = 0;
            if (logged < 20) logged++, Log("ui tick error (titleBar)");
        }
        stage = "commandBar";
        g_floatCtrlT = Engine_TweakOn(L"floatingNewTab");
        SetArcKeys(Engine_TweakOn(L"floatingNewTab") || LightboxWanted());
        if ((Engine_TweakOn(L"floatingNewTab") || ArcWindowsOn()) && !ArcSidebarOn())
            HookCommandBarPopovers();  // (Arc mode hooks them already)
        UpdateCommandBarDims();
        if (tick % 3 == 2) LbSyncFlags();
        stage = "shortcuts";
        UpdateShortcutKeys();
        stage = "spaceKeys";
        SetSpaceKeys(Engine_TweakOn(L"ctrlSpaces"), Engine_TweakOn(L"undoCloseTab"));
        UpdateUndoClose();
        stage = "newTab";
        UpdateNewTabMode();
        if (tick % 4 == 0) HookSidebarNewTabButtons(), UpdateSidebarNoDrag();
        stage = "peek";
        Peek_Tick();
        stage = "hoverCards";
        UpdateHoverCards();
        if (tick % 3 == 1) stage = "pinnedTabs", UpdatePinnedTabs(), UpdatePinnedMarks();
        UpdateCleanSearchBox();
        History_Tick();
        UpdateTidyTabs();
        stage = "media";
        Media_Tick();
        if (tick % 3 == 0) {
            stage = "look";
            UpdateWindowMaterial();
            UpdateEdgeFrames();
            UpdateToolbarLook();
            UpdateAddressField();
            UpdateProfileEmoji();
            UpdateSquareCorners();
            UpdateChatButtonHover();
            UpdateLoadingClip();
            UpdateBookmarkInMenu();
            AlignSidebarHeader();
        }
        stage = "downloads";
        UpdateDownloadsPopup();
        if (tick % 3 == 1) UpdateDownloadsFolderButton();
        if (tick % 5 == 0) {
            stage = "settings";
            ScanForSettings();
            SyncToggles();
            SyncUpdates();
            RunProbe();
        }
    } catch (winrt::hresult_error const& e) {
        Log("ui tick error 0x%08lx (%s)", (unsigned long)e.code(), stage);
    } catch (...) {
        Log("ui tick error (%s)", stage);
    }
    return changed;
}

// The address Dia shows at the bottom left of a window while the pointer is over a link: empty when the
// pointer isn't on one. Dia sets the text as soon as the pointer reaches a link and clears it when it
// leaves; the bubble itself only fades in a moment later, so its visibility isn't waited for.
std::wstring Ui_HoveredLink(HWND top) {
    try {
        for (auto h : FindNodes(L"StatusText")) {
            auto tb = Obj<muxc::TextBlock>(h);
            if (!tb || !tb.XamlRoot() || TopWindowFor(tb.XamlRoot()) != top) continue;
            std::wstring text(tb.Text());
            if (text.empty())
                for (auto const& in : tb.Inlines())
                    if (auto run = in.try_as<winrt::Microsoft::UI::Xaml::Documents::Run>()) text += run.Text();
            if (!text.empty()) return text;
        }
    } catch (...) {
    }
    return L"";
}

// ---------------------------------------------------------------- Peek: move the preview's tab

static mux::FrameworkElement FirstIn(const mux::DependencyObject& root,
                                     const std::function<bool(const mux::FrameworkElement&)>& want) {
    std::vector<mux::DependencyObject> st{root};
    int n = 0;
    while (!st.empty() && n++ < 5000) {
        auto d = st.back();
        st.pop_back();
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && want(fe)) return fe;
        int c = muxm::VisualTreeHelper::GetChildrenCount(d);
        for (int i = c - 1; i >= 0; i--) st.push_back(muxm::VisualTreeHelper::GetChild(d, i));
    }
    return nullptr;
}

static mux::FrameworkElement PeekTabLabelExact(const mux::FrameworkElement& list, HWND window);

// The window's tab list. A window can hold more than one (one left over from its first layout, still
// showing "New Tab"): the one whose tab is the window's page is preferred, then one that's shown.
static mux::FrameworkElement PeekTabList(HWND window) {
    std::vector<mux::FrameworkElement> lists;
    for (auto h : FindNodes(L"TabListPresenter")) {
        auto list = Obj<mux::FrameworkElement>(h);
        auto root = list ? list.XamlRoot() : nullptr;
        if (!root) continue;
        auto env = root.ContentIslandEnvironment();
        HWND top = env ? GetAncestor((HWND)(uintptr_t)env.AppWindowId().Value, GA_ROOT) : nullptr;
        if ((top ? top : TopWindowFor(root)) == window) lists.push_back(list);
    }
    if (lists.size() > 1) {
        for (auto& l : lists)
            if (PeekTabLabelExact(l, window)) return l;
        for (auto& l : lists)
            if (l.ActualWidth() > 1 && l.ActualHeight() > 1 && l.Visibility() == mux::Visibility::Visible) return l;
    }
    return lists.empty() ? nullptr : lists.front();
}

// Dia's menu labels, compared ignoring case: Dia 1.6 writes "Move to window" and "New window" where 1.5
// wrote "Move to Window" and "New Window".
static bool StartsWithNoCase(std::wstring_view s, std::wstring_view prefix) {
    return s.size() >= prefix.size() && _wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}
static bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix) {
    return s.size() >= suffix.size() && _wcsnicmp(s.data() + s.size() - suffix.size(), suffix.data(), suffix.size()) == 0;
}

// Is this tab label the tab a window title names? Either may be cut short (one starts the other). With
// more than one profile, Dia puts the profile's name before the page's in the window title ("Work: Apps |
// Dia Browser" for the tab "Apps | Dia Browser"), so the title is also tried without it.
static bool TabLabelMatches(const std::wstring& label, const std::wstring& title) {
    if (label.empty() || label == L"New Tab" || title.empty()) return false;
    if (label.starts_with(title) || title.starts_with(label)) return true;
    size_t colon = title.find(L": ");
    if (colon == std::wstring::npos) return false;
    std::wstring page = title.substr(colon + 2);
    return !page.empty() && (label.starts_with(page) || page.starts_with(label));
}

// The tab whose label is the window's title (its page), if the list shows it.
static mux::FrameworkElement PeekTabLabelExact(const mux::FrameworkElement& list, HWND window) {
    wchar_t title[512]{};
    GetWindowTextW(window, title, ARRAYSIZE(title));
    auto untrimmed = [](std::wstring text) {
        if (text.ends_with(L"…")) text.pop_back();
        else if (text.ends_with(L"...")) text.resize(text.size() - 3);
        return text;
    };
    std::wstring name = untrimmed(title);
    if (name.empty()) return nullptr;
    return FirstIn(list, [&](const mux::FrameworkElement& fe) {
        auto text = fe.try_as<muxc::TextBlock>();
        if (!text || fe.ActualWidth() <= 1 || fe.ActualHeight() <= 1) return false;
        return TabLabelMatches(untrimmed(std::wstring(text.Text())), name);
    });
}

static mux::FrameworkElement PeekTabLabel(const mux::FrameworkElement& list, HWND window) {
    wchar_t title[512]{};
    GetWindowTextW(window, title, ARRAYSIZE(title));
    auto untrimmed = [](std::wstring text) {
        if (text.ends_with(L"…")) text.pop_back();
        else if (text.ends_with(L"...")) text.resize(text.size() - 3);
        return text;
    };
    std::wstring name = untrimmed(title);
    if (name.empty()) return nullptr;
    auto match = FirstIn(list, [&](const mux::FrameworkElement& fe) {
        auto text = fe.try_as<muxc::TextBlock>();
        if (!text || fe.ActualWidth() <= 1 || fe.ActualHeight() <= 1) return false;
        return TabLabelMatches(untrimmed(std::wstring(text.Text())), name);
    });
    if (match) return match;
    // The preview's window holds one tab, whose label can lag its title (still "New Tab" a while after
    // the page has its own): its first label, then.
    return FirstIn(list, [&](const mux::FrameworkElement& fe) {
        auto text = fe.try_as<muxc::TextBlock>();
        return text && fe.ActualWidth() > 1 && fe.ActualHeight() > 1 && !text.Text().empty();
    });
}

bool Ui_PeekTabRow(HWND win, RECT& out) {
    try {
        auto list = PeekTabList(win);
        auto label = list ? PeekTabLabel(list, win) : nullptr;
        if (!label) return false;
        // (laid out now: a window kept off the screen can be a frame or more behind its new size)
        if (auto content = list.XamlRoot().Content()) content.UpdateLayout();
        // The tab's whole row (the widest element around its label, no taller than a row), not only its
        // text: a short title leaves little of the row to click.
        auto row = label;
        for (auto e = label; e && e != list; e = muxm::VisualTreeHelper::GetParent(e).try_as<mux::FrameworkElement>()) {
            if (e.Name() == L"RowsPanel") break;
            if (e.ActualHeight() <= label.ActualHeight() * 3 && e.ActualWidth() > row.ActualWidth()) row = e;
        }
        double scale = row.XamlRoot().RasterizationScale();
        auto o = row.TransformToVisual(nullptr).TransformPoint({0, 0});
        POINT origin{};
        if (!ClientToScreen(win, &origin)) return false;
        out.left = origin.x + (LONG)std::lround(o.X * scale);
        out.top = origin.y + (LONG)std::lround(o.Y * scale);
        out.right = out.left + (LONG)std::lround(row.ActualWidth() * scale);
        out.bottom = out.top + (LONG)std::lround(row.ActualHeight() * scale);
        return !IsRectEmpty(&out);
    } catch (...) {
        return false;
    }
}

std::wstring Ui_PeekTabInfo(HWND win) {
    std::wstring out;
    try {
        wchar_t title[256]{};
        GetWindowTextW(win, title, ARRAYSIZE(title));
        out = L"title '" + std::wstring(title) + L"'";
        auto list = PeekTabList(win);
        if (!list) return out + L", no tab list";
        out += L", labels:";
        int n = 0;
        FirstIn(list, [&](const mux::FrameworkElement& fe) {
            if (auto text = fe.try_as<muxc::TextBlock>(); text && !text.Text().empty()) {
                out += L" '" + std::wstring(text.Text()) + (fe.ActualWidth() <= 1 ? L"' (hidden)" : L"'");
                ++n;
            }
            return n >= 12;
        });
    } catch (...) {
    }
    return out;
}

std::wstring Ui_PeekMenuInfo(HWND win) {
    std::wstring out;
    try {
        auto list = PeekTabList(win);
        if (!list) return L"no tab list";
        auto pops = muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(list.XamlRoot());
        out = std::to_wstring(pops.Size()) + L" popups open";
        int n = 0;
        for (auto const& pop : pops) {
            auto child = pop.Child();
            if (!child) continue;
            FirstIn(child, [&](const mux::FrameworkElement& fe) {
                if (auto sub = fe.try_as<muxc::MenuFlyoutSubItem>()) out += L" [" + std::wstring(sub.Text()) + L" >]", ++n;
                else if (auto item = fe.try_as<muxc::MenuFlyoutItem>()) out += L" [" + std::wstring(item.Text()) + L"]", ++n;
                return n >= 20;
            });
        }
        wchar_t fg[128]{};
        GetWindowTextW(GetForegroundWindow(), fg, ARRAYSIZE(fg));
        out += L"; in front: '" + std::wstring(fg) + (GetForegroundWindow() == win ? L"' (the preview)" : L"'");
    } catch (...) {
    }
    return out;
}

bool Ui_PeekShowTabMenu(HWND window) {
    try {
        auto list = PeekTabList(window);
        auto label = list ? PeekTabLabel(list, window) : nullptr;
        for (auto element = label; element && element != list;
             element = muxm::VisualTreeHelper::GetParent(element).try_as<mux::FrameworkElement>()) {
            if (auto flyout = element.ContextFlyout().try_as<muxc::MenuFlyout>()) {
                flyout.ShowAt(element);
                return true;
            }
        }
    } catch (...) {
    }
    return false;
}

bool Ui_PeekMenuOpen(HWND win) {
    try {
        auto list = PeekTabList(win);
        return list && muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(list.XamlRoot()).Size() > 0;
    } catch (...) {
        return false;
    }
}

void Ui_PeekCloseTabMenu(HWND window) {
    try {
        if (auto list = PeekTabList(window))
            for (auto const& popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(list.XamlRoot()))
                popup.IsOpen(false);
    } catch (...) {
    }
}

// Dia's menu labels omit window IDs. Select the other window only when the menu and native
// windows make the destination unambiguous.
// Peek's split: in `win`'s tab list, the tab titled `title` (your tab before the Peek), its menu opened (0),
// then its "Open as split" chosen (1): Dia shows it beside the tab you're on (the Peek's). -1: can't.
int Ui_PeekSplitWith(HWND win, const std::wstring& title) {
    (void)title;
    try {
        auto list = PeekTabList(win);
        if (!list) return Log("peek: split: no tab list"), -1;
        // Its menu open: choose "Open as split".
        for (auto const& pop : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(list.XamlRoot())) {
            auto child = pop.Child();
            if (!child) continue;
            auto item = FirstIn(child, [](const mux::FrameworkElement& fe) {
                auto mi = fe.try_as<muxc::MenuFlyoutItem>();
                return mi && StartsWithNoCase(mi.Text(), L"Open as split");
            });
            if (!item) continue;
            auto mi = item.as<muxc::MenuFlyoutItem>();
            if (!mi.IsEnabled()) return Log("peek: split: Open as split is off"), -1;
            Log("peek: split: invoking Open as split");
            winrt::Microsoft::UI::Xaml::Automation::Peers::MenuFlyoutItemAutomationPeer(mi).Invoke();
            return 1;
        }
        return 0;  // (its menu not open yet: see Ui_PeekTabRowNamed)
    } catch (winrt::hresult_error const& e) {
        Log("peek: split: error 0x%08lx", (unsigned long)e.code());
        return -1;
    } catch (...) {
        return -1;
    }
}

// Where the tab titled `title` is in `win`'s tab list (screen pixels), for a right-click on it.
bool Ui_PeekTabRowNamed(HWND win, const std::wstring& title, RECT& out) {
    try {
        auto list = PeekTabList(win);
        if (!list) return false;
        auto untrimmed = [](std::wstring text) {
            if (text.ends_with(L"…")) text.pop_back();
            else if (text.ends_with(L"...")) text.resize(text.size() - 3);
            return text;
        };
        std::wstring name = untrimmed(title);
        if (name.empty()) return false;
        auto label = FirstIn(list, [&](const mux::FrameworkElement& fe) {
            auto text = fe.try_as<muxc::TextBlock>();
            if (!text || fe.ActualWidth() <= 1 || fe.ActualHeight() <= 1) return false;
            return TabLabelMatches(untrimmed(std::wstring(text.Text())), name);
        });
        if (!label) return false;
        double scale = label.XamlRoot().RasterizationScale();
        auto o = label.TransformToVisual(nullptr).TransformPoint({0, 0});
        POINT origin{};
        if (!ClientToScreen(win, &origin)) return false;
        out.left = origin.x + (LONG)std::lround(o.X * scale);
        out.top = origin.y + (LONG)std::lround(o.Y * scale);
        out.right = out.left + (LONG)std::lround(label.ActualWidth() * scale);
        out.bottom = out.top + (LONG)std::lround(label.ActualHeight() * scale);
        return !IsRectEmpty(&out);
    } catch (...) {
        return false;
    }
}

int Ui_PeekMoveTab(HWND win, HWND to) {
    try {
        auto list = PeekTabList(win);
        if (!list || !IsWindow(to)) return Log("peek: no tab list (%d)", list ? 1 : 0), -1;
        auto pops = muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(list.XamlRoot());
        for (auto const& pop : pops) {
            auto child = pop.Child();
            if (!child) continue;
            auto element = FirstIn(child, [](const mux::FrameworkElement& fe) {
                auto sub = fe.try_as<muxc::MenuFlyoutSubItem>();
                return sub && StartsWithNoCase(sub.Text(), L"Move to Window");
            });
            if (!element) continue;
            auto sub = element.as<muxc::MenuFlyoutSubItem>();
            namespace ap = winrt::Microsoft::UI::Xaml::Automation;
            auto peer = ap::Peers::FrameworkElementAutomationPeer::CreatePeerForElement(sub);
            auto pattern = peer ? peer.GetPattern(ap::Peers::PatternInterface::ExpandCollapse) : nullptr;
            auto provider = pattern.try_as<ap::Provider::IExpandCollapseProvider>();
            if (!provider) return Log("peek: Move to Window can't expand"), -1;
            if (provider.ExpandCollapseState() != ap::ExpandCollapseState::Expanded) {
                provider.Expand();
                return 0;
            }

            struct { HWND from, to; bool other = false; } windows{win, to};
            EnumWindows([](HWND h, LPARAM param) -> BOOL {
                auto& ctx = *reinterpret_cast<decltype(windows)*>(param);
                if (h == ctx.from || h == ctx.to || !IsWindowVisible(h)) return TRUE;
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                wchar_t cls[64]{};
                if (pid == GetCurrentProcessId() && GetClassNameW(h, cls, ARRAYSIZE(cls)) &&
                    wcscmp(cls, L"WinUIDesktopWin32WindowClass") == 0 && FindSink(h)) {
                    ctx.other = true;
                    return FALSE;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&windows));
            if (windows.other) {
                Log("peek: multiple possible destination windows");
                return -1;
            }

            std::vector<muxc::MenuFlyoutItem> destinations;
            for (auto const& item : sub.Items()) {
                auto candidate = item.try_as<muxc::MenuFlyoutItem>();
                if (candidate && _wcsicmp(candidate.Text().c_str(), L"New Window") != 0) destinations.push_back(candidate);
            }
            for (auto const& d : destinations)
                Log("peek: Move to Window item '%ls'%s", d.Text().c_str(), d.IsEnabled() ? "" : " (disabled)");
            if (destinations.size() == 2 && destinations[0].IsEnabled() != destinations[1].IsEnabled()) {
                destinations.erase(destinations.begin() + (destinations[0].IsEnabled() ? 1 : 0));
            }
            if (destinations.size() == 2) {
                // The source window holds only the preview's tab. When yours holds one tab too, the labels
                // can't tell them apart: Dia lists the window last active (the preview's) first.
                auto singleTab = [](const muxc::MenuFlyoutItem& item) {
                    return EndsWithNoCase(item.Text(), L" & 1 Tab");
                };
                bool firstIsSource = singleTab(destinations[0]), secondIsSource = singleTab(destinations[1]);
                if (firstIsSource == secondIsSource) firstIsSource = true;
                destinations.erase(destinations.begin() + (firstIsSource ? 0 : 1));
            }
            if (destinations.size() != 1 || !destinations.front().IsEnabled()) {
                Log("peek: no single destination (%zu)", destinations.size());
                return -1;
            }
            Log("peek: invoking Move to Window: %ls", destinations.front().Text().c_str());
            Peek_BeforeMove();  // (a still picture covers the page while it changes windows)
            ap::Peers::MenuFlyoutItemAutomationPeer(destinations.front()).Invoke();
            return 1;
        }
    } catch (winrt::hresult_error const& e) {
        Log("peek: tab menu error 0x%08lx", (unsigned long)e.code());
        return -1;
    } catch (...) {
        return -1;
    }
    return 0;
}

