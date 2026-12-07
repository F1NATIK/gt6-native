// Shows a page inside a launcher window with the WebView2 runtime that comes with Windows 10/11. No SDK or
// loader file: this asks the runtime's own DLL directly and declares only the few COM calls it uses, in the
// order the published ICoreWebView2 interfaces have them. If anything is missing or fails, the launcher opens
// the same page in the browser instead.
#include <windows.h>
#include <string>

namespace wv {

struct IEnv : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(HWND parent, IUnknown* handler) = 0;
};
struct IView : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_Settings(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Source(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR uri) = 0;
};
struct IController : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Bounds(RECT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Bounds(RECT) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ZoomFactor(double*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ZoomFactor(double) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(void*, __int64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(__int64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveFocus(int reason) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(void*, __int64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(__int64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GotFocus(void*, __int64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GotFocus(__int64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LostFocus(void*, __int64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LostFocus(__int64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(void*, __int64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(__int64) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND) = 0;
    virtual HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CoreWebView2(IView**) = 0;
};

constexpr GUID kEnvDone = {0x4E8A3389, 0xC9D8, 0x4BD2, {0xB6, 0xB5, 0x12, 0x4F, 0xEE, 0x6C, 0xC1, 0x4D}};
constexpr GUID kCtlDone = {0x6C4819F3, 0xC9B7, 0x4260, {0x81, 0x27, 0xC9, 0xF5, 0xBD, 0xE7, 0xF6, 0x8C}};

// One view in the launcher's window. The launcher has two: the Track Editor and the HUD page's Phone tab, each kept
// alive while the launcher runs, so switching pages never reloads either one (an unsaved course stays put).
struct View;
struct Done : IUnknown {
    const GUID* iid;
    View* view;
    Done(const GUID* i, View* v) : iid(i), view(v) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** out) override {
        if (r == IID_IUnknown || r == *iid) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // Both handlers live as long as their view, which lives for the whole run, so reference counts don't matter.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) = 0;
};
struct CtlDone : Done {
    explicit CtlDone(View* v) : Done(&kCtlDone, v) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) override;
};
struct EnvDone : Done {
    explicit EnvDone(View* v) : Done(&kEnvDone, v) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) override;
};
struct View {
    HWND parent = nullptr;
    IController* ctl = nullptr;
    bool busy = false, shown = false;
    RECT rect{};
    std::wstring url;
    void (*failed)() = nullptr;
    CtlDone ctl_done{this};
    EnvDone env_done{this};
    void fail() {
        busy = false;
        if (failed) failed();
    }
};
HRESULT STDMETHODCALLTYPE CtlDone::Invoke(HRESULT hr, IUnknown* result) {
    View& w = *view;
    if (FAILED(hr) || !result) { w.fail(); return S_OK; }
    IController* c = static_cast<IController*>(result);
    c->AddRef();
    IView* v = nullptr;
    if (FAILED(c->get_CoreWebView2(&v)) || !v) { c->Release(); w.fail(); return S_OK; }
    w.ctl = c;
    w.busy = false;
    c->put_Bounds(w.rect);
    c->put_IsVisible(w.shown);
    v->Navigate(w.url.c_str());
    v->Release();
    if (w.shown) c->MoveFocus(0);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE EnvDone::Invoke(HRESULT hr, IUnknown* result) {
    if (FAILED(hr) || !result) { view->fail(); return S_OK; }
    if (FAILED(static_cast<IEnv*>(result)->CreateCoreWebView2Controller(view->parent, &view->ctl_done))) view->fail();
    return S_OK;
}
View g_editor, g_phone;

// The runtime's DLL, from the place Windows records it (machine-wide first, then this user's).
std::wstring runtime_dll() {
    const wchar_t* const key = L"\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
    const struct { HKEY root; std::wstring path; } tries[] = {
        {HKEY_LOCAL_MACHINE, std::wstring(L"SOFTWARE\\WOW6432Node") + key}, {HKEY_CURRENT_USER, std::wstring(L"Software") + key}};
    for (auto& t : tries) {
        wchar_t pv[64] = {}, loc[MAX_PATH] = {};
        DWORD a = sizeof(pv), b = sizeof(loc);
        if (RegGetValueW(t.root, t.path.c_str(), L"pv", RRF_RT_REG_SZ, nullptr, pv, &a) != ERROR_SUCCESS || !pv[0] || !wcscmp(pv, L"0.0.0.0")) continue;
        if (RegGetValueW(t.root, t.path.c_str(), L"location", RRF_RT_REG_SZ, nullptr, loc, &b) != ERROR_SUCCESS) continue;
        std::wstring dll = std::wstring(loc) + L"\\" + pv + L"\\EBWebView\\x64\\EmbeddedBrowserWebView.dll";
        if (GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES) return dll;
    }
    return L"";
}

// Starts the view, or shows `url` in it if it's already there. False means it can't: use the browser. `failed` is
// called if it goes wrong later.
bool open(View& w, HWND parent, const RECT& r, const std::wstring& url, void (*failed)()) {
    w.parent = parent;
    w.failed = failed;
    w.shown = true;
    if (w.ctl) {
        if (url != w.url) {
            IView* v = nullptr;
            if (SUCCEEDED(w.ctl->get_CoreWebView2(&v)) && v) { v->Navigate(url.c_str()); v->Release(); }
        }
        w.url = url;
        return true;
    }
    w.rect = r;
    w.url = url;
    if (w.busy) return true;
    const std::wstring dll = runtime_dll();
    if (dll.empty()) return false;
    HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return false;
    typedef HRESULT(STDMETHODCALLTYPE * Create)(bool, int, PCWSTR, IUnknown*, IUnknown*);
    Create create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(m, "CreateWebViewEnvironmentWithOptionsInternal")));
    if (!create) return false;
    wchar_t data[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", data, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const std::wstring dir = std::wstring(data) + L"\\GT6 Launcher\\WebView2";
    w.busy = true;
    if (FAILED(create(true, 0, dir.c_str(), nullptr, &w.env_done))) { w.busy = false; return false; }
    return true;
}
// The view's place in the window, in device pixels (the launcher calls it on every paint; it only moves on a change).
void move(View& w, const RECT& r) {
    if (EqualRect(&r, &w.rect)) return;
    w.rect = r;
    if (w.ctl) w.ctl->put_Bounds(r);
}
void show(View& w, bool on) {
    if (on == w.shown) return;
    w.shown = on;
    if (w.ctl) {
        w.ctl->put_IsVisible(on);
        if (on) w.ctl->MoveFocus(0);
    }
}
// Loads the page again (the Phone tab after its layout file changed elsewhere).
void reload(View& w) {
    IView* v = nullptr;
    if (w.ctl && SUCCEEDED(w.ctl->get_CoreWebView2(&v)) && v) { v->Navigate(w.url.c_str()); v->Release(); }
}
void close(View& w) {
    if (w.ctl) {
        w.ctl->Close();
        w.ctl->Release();
        w.ctl = nullptr;
    }
    w.failed = nullptr;
}
// The Track Editor's view, as before.
bool open(HWND parent, const RECT& r, const std::wstring& url, void (*failed)()) { return open(g_editor, parent, r, url, failed); }
void move(const RECT& r) { move(g_editor, r); }
void show(bool on) { show(g_editor, on); }
void close() {
    close(g_editor);
    close(g_phone);
}

}  // namespace wv
