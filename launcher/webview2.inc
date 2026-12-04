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

HWND g_parent = nullptr;
IController* g_ctl = nullptr;
bool g_busy = false, g_shown = false;
RECT g_rect{};
std::wstring g_url;
void (*g_failed)() = nullptr;

void fail() {
    g_busy = false;
    if (g_failed) g_failed();
}

// Completion handlers. Both live for the whole run, so reference counts don't matter.
struct Done : IUnknown {
    const GUID* iid;
    explicit Done(const GUID* i) : iid(i) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** out) override {
        if (r == IID_IUnknown || r == *iid) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) = 0;
};
struct CtlDone : Done {
    CtlDone() : Done(&kCtlDone) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) override {
        if (FAILED(hr) || !result) { fail(); return S_OK; }
        IController* c = static_cast<IController*>(result);
        c->AddRef();
        IView* v = nullptr;
        if (FAILED(c->get_CoreWebView2(&v)) || !v) { c->Release(); fail(); return S_OK; }
        g_ctl = c;
        g_busy = false;
        c->put_Bounds(g_rect);
        c->put_IsVisible(g_shown);
        v->Navigate(g_url.c_str());
        v->Release();
        if (g_shown) c->MoveFocus(0);
        return S_OK;
    }
};
CtlDone g_ctl_done;
struct EnvDone : Done {
    EnvDone() : Done(&kEnvDone) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, IUnknown* result) override {
        if (FAILED(hr) || !result) { fail(); return S_OK; }
        if (FAILED(static_cast<IEnv*>(result)->CreateCoreWebView2Controller(g_parent, &g_ctl_done))) fail();
        return S_OK;
    }
};
EnvDone g_env_done;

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

// Starts the view. False means it can't: use the browser. `failed` is called if it goes wrong later.
bool open(HWND parent, const RECT& r, const std::wstring& url, void (*failed)()) {
    g_parent = parent;
    g_rect = r;
    g_url = url;
    g_failed = failed;
    g_shown = true;
    if (g_ctl || g_busy) return true;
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
    g_busy = true;
    if (FAILED(create(true, 0, dir.c_str(), nullptr, &g_env_done))) { g_busy = false; return false; }
    return true;
}
// The view's place in the window, in device pixels (the launcher calls it on every paint; it only moves on a change).
void move(const RECT& r) {
    if (EqualRect(&r, &g_rect)) return;
    g_rect = r;
    if (g_ctl) g_ctl->put_Bounds(r);
}
void show(bool on) {
    if (on == g_shown) return;
    g_shown = on;
    if (g_ctl) {
        g_ctl->put_IsVisible(on);
        if (on) g_ctl->MoveFocus(0);
    }
}
void close() {
    if (g_ctl) {
        g_ctl->Close();
        g_ctl->Release();
        g_ctl = nullptr;
    }
    g_failed = nullptr;
}

}  // namespace wv
