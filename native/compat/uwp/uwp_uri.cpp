/*
 * xbased — the Xbox build's protocol (XBASED_UWP, uwp.h): a front end's
 * xbased:?cmd=xbased.exe "<the game's path>"&launchOnExit=<its own URI>.
 */
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#include "native/core/nc.h"

#include <windows.h>
#include <asyncinfo.h>
#include <roapi.h>
#include <windows.applicationmodel.core.h>
#include <windows.ui.core.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <stdio.h>
#include <string>

using namespace ABI::Windows::ApplicationModel::Core;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::UI::Core;
using ABI::Windows::ApplicationModel::Activation::IActivatedEventArgs;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HString;

/* IProtocolActivatedEventArgs and ILauncherStatics, which MinGW's headers lack
 * (in an anonymous namespace the compiler would devirtualize their calls) */
static const GUID k_iid_protocol = {0x6095f4dd, 0xb7c0, 0x46ab, {0x81, 0xfe, 0xd9, 0x0f, 0x36, 0xd0, 0x0d, 0x24}};
struct UwpProtocolArgs : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Uri(IUriRuntimeClass **uri) = 0;
};
static const GUID k_iid_launcher = {0x277151c3, 0x9e3e, 0x42f6, {0x91, 0xa4, 0x5d, 0xfd, 0xeb, 0x23, 0x24, 0x51}};
struct UwpLauncher : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE LaunchFileAsync(IInspectable *file, IInspectable **op) = 0;
    virtual HRESULT STDMETHODCALLTYPE LaunchFileWithOptionsAsync(IInspectable *file, IInspectable *options,
                                                                 IInspectable **op) = 0;
    virtual HRESULT STDMETHODCALLTYPE LaunchUriAsync(IUriRuntimeClass *uri, IInspectable **op) = 0;
};

namespace {

std::string g_game;
HString g_return;

template <class T> HRESULT factory(const wchar_t *name, const GUID &iid, ComPtr<T> &f)
{
    HString cls;
    const HRESULT hr = cls.Set(name);
    return FAILED(hr) ? hr : RoGetActivationFactory(cls, iid, (void **)f.GetAddressOf());
}

HRESULT core_application(ComPtr<ICoreApplication> &app)
{
    return factory(L"Windows.ApplicationModel.Core.CoreApplication", __uuidof(ICoreApplication), app);
}

HString param(IWwwFormUrlDecoderRuntimeClass *query, const wchar_t *name)
{
    HString key, value;
    key.Set(name);
    query->GetFirstValueByName(key, value.GetAddressOf());
    return value;
}

/* what follows the program's name, without its quotes */
std::string game_of(HSTRING cmd)
{
    UINT32 len = 0;
    const wchar_t *w = WindowsGetStringRawBuffer(cmd, &len);
    std::string s((size_t)WideCharToMultiByte(CP_UTF8, 0, w, (int)len, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, s.data(), (int)s.size(), nullptr, nullptr);
    const size_t start = s.find_first_not_of(" \"", s.find(' '));
    return start == std::string::npos ? "" : s.substr(start, s.find_last_not_of(" \"") + 1 - start);
}

void activated(IActivatedEventArgs *args)
{
    ComPtr<UwpProtocolArgs> protocol;
    ComPtr<IUriRuntimeClass> uri;
    ComPtr<IWwwFormUrlDecoderRuntimeClass> query;
    if (FAILED(args->QueryInterface(k_iid_protocol, (void **)protocol.GetAddressOf())) ||
        FAILED(protocol->get_Uri(uri.GetAddressOf())) || FAILED(uri->get_QueryParsed(query.GetAddressOf()))) {
        return;
    }
    const std::string game = game_of(param(query.Get(), L"cmd"));
    if (!game.empty()) {
        nc_log("xbased-app", "a game from another app: %s", game.c_str());
        g_game = game;
        g_return = param(query.Get(), L"launchOnExit");
    }
}

using ActivatedHandler = ITypedEventHandler<CoreApplicationView *, IActivatedEventArgs *>;

class OnActivated final : public ActivatedHandler {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void **p) override
    {
        const bool ok = IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, __uuidof(ActivatedHandler));
        *p = ok ? this : nullptr;
        return ok ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }

    STDMETHODIMP Invoke(ICoreApplicationView *, IActivatedEventArgs *args) override
    {
        activated(args);
        return S_OK;
    }
} g_activated;

/* one of SDL's objects, its calls passed on */
template <class T> class Wrapper : public T {
public:
    T *sdl = nullptr;

    STDMETHODIMP QueryInterface(REFIID iid, void **p) override
    {
        if (IsEqualIID(iid, __uuidof(T))) {
            *p = this;
            return S_OK;
        }
        return sdl->QueryInterface(iid, p);
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP GetIids(ULONG *n, IID **iids) override { return sdl->GetIids(n, iids); }
    STDMETHODIMP GetRuntimeClassName(HSTRING *name) override { return sdl->GetRuntimeClassName(name); }
    STDMETHODIMP GetTrustLevel(TrustLevel *level) override { return sdl->GetTrustLevel(level); }
};

class View final : public Wrapper<IFrameworkView> {
public:
    STDMETHODIMP Initialize(ICoreApplicationView *view) override
    {
        EventRegistrationToken token;
        view->add_Activated(&g_activated, &token);
        return sdl->Initialize(view);
    }
    STDMETHODIMP SetWindow(ICoreWindow *window) override { return sdl->SetWindow(window); }
    STDMETHODIMP Load(HSTRING entry) override { return sdl->Load(entry); }
    STDMETHODIMP Run() override { return sdl->Run(); }
    STDMETHODIMP Uninitialize() override { return sdl->Uninitialize(); }
} g_view;

class ViewSource final : public Wrapper<IFrameworkViewSource> {
public:
    STDMETHODIMP CreateView(IFrameworkView **view) override
    {
        const HRESULT hr = sdl->CreateView(&g_view.sdl);
        *view = SUCCEEDED(hr) ? &g_view : nullptr;
        return hr;
    }
} g_view_source;

using RunFn = HRESULT(STDMETHODCALLTYPE *)(ICoreApplication *, IFrameworkViewSource *);
RunFn g_run;

HRESULT STDMETHODCALLTYPE run(ICoreApplication *app, IFrameworkViewSource *source)
{
    g_view_source.sdl = source;
    return g_run(app, &g_view_source);
}

} // namespace

/* A start's own activation comes before SDL runs the app, and SDL keeps the
 * game to itself: CoreApplication's Run, which SDL calls, goes through run. */
void uwp_uri_listen(void)
{
    const int k_run = 13;   /* (ICoreApplication's vtable) */
    ComPtr<ICoreApplication> app;
    RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(core_application(app))) {
        return;
    }
    RunFn *slot = *(RunFn **)app.Get() + k_run;
    DWORD old;
    if (VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) {
        g_run = *slot;
        *slot = run;
        VirtualProtect(slot, sizeof(*slot), old, &old);
    }
}

bool uwp_game_asked(char *buf, size_t n, bool take)
{
    snprintf(buf, n, "%s", g_game.c_str());
    if (take) {
        g_game.clear();
    }
    return buf[0] != 0;
}

bool uwp_returns(void)
{
    return g_return && g_game.empty();
}

void uwp_return(void)
{
    if (!g_return) {
        return;
    }
    ComPtr<ICoreWindowStatic> windows;
    ComPtr<ICoreWindow> window;
    ComPtr<ICoreDispatcher> events;
    ComPtr<IUriRuntimeClassFactory> uris;
    ComPtr<IUriRuntimeClass> uri;
    ComPtr<UwpLauncher> launcher;
    ComPtr<IInspectable> op;
    ComPtr<IAsyncInfo> info;
    HRESULT hr = factory(L"Windows.UI.Core.CoreWindow", __uuidof(ICoreWindowStatic), windows);
    if (SUCCEEDED(hr)) {
        hr = windows->GetForCurrentThread(window.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = window ? window->get_Dispatcher(events.GetAddressOf()) : E_NOINTERFACE;
    }
    if (SUCCEEDED(hr)) {
        hr = factory(L"Windows.Foundation.Uri", __uuidof(IUriRuntimeClassFactory), uris);
    }
    if (SUCCEEDED(hr)) {
        hr = uris->CreateUri(g_return, uri.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = factory(L"Windows.System.Launcher", k_iid_launcher, launcher);
    }
    if (SUCCEEDED(hr)) {
        hr = launcher->LaunchUriAsync(uri.Get(), op.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = op->QueryInterface(__uuidof(IAsyncInfo), (void **)info.GetAddressOf());
    }
    /* (not SDL_PumpEvents: it waits for good once the other app has the screen) */
    AsyncStatus st = AsyncStatus::Started;
    for (int i = 0; SUCCEEDED(hr) && st == AsyncStatus::Started && i < 500; i++) {
        events->ProcessEvents(CoreProcessEventsOption_ProcessAllIfPresent);
        Sleep(10);
        hr = info->get_Status(&st);
    }
    nc_log("xbased-app", "back to the app that asked for the game: %08lx, status %d", (unsigned long)hr, (int)st);
}

#endif /* XBASED_UWP */
