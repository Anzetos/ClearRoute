#include "core/app.hpp"
#include "core/mcp_server.hpp"
#include "core/win_system.hpp"
#include "ui/d2d_window.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace {
bool has_flag(const std::vector<std::string>& args, const std::string& flag) {
    for (const auto& a : args) if (a == flag) return true;
    return false;
}
} // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    int argc = 0;
    LPWSTR* argv_w = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(cr::wide_to_utf8(argv_w[i]));
    if (argv_w) LocalFree(argv_w);

    if (has_flag(args, "--mcp")) {
        cr::ClearRouteApp app;
        cr::run_mcp_server(app);
        return 0;
    }

    if (!has_flag(args, "--no-elevate") && !cr::is_admin()) {
        try {
            std::string cmd = "--no-elevate";
            for (const auto& a : args) cmd += " " + cr::quote_windows_argument(a);
            cr::elevate_self(cmd);
            return 0;
        } catch (...) {
            // Fall through and launch non-elevated if user declined UAC
        }
    }

    // Enable Per-Monitor V2 DPI awareness if supported
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using SetDpiCtxFn = BOOL(WINAPI*)(void*);
        auto fn = reinterpret_cast<SetDpiCtxFn>(reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn) fn(reinterpret_cast<void*>(static_cast<intptr_t>(-4)));
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool com_inited = SUCCEEDED(com_hr);
    int exit_code = 0;
    {
        cr::ClearRouteApp app;
        cr::ui::ClearRouteWindow window(app);
        if (window.create_and_show()) {
            exit_code = window.run_message_loop();
        }
    }
    if (com_inited) CoUninitialize();
    return exit_code;
}
