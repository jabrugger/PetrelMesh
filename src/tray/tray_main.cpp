#ifndef _WIN32
int main() { return 0; }
#else

#include "core/config.hpp"
#include "core/messages.hpp"

#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <winsvc.h>

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

// The About box needs version 6 of the common controls for its links.
#ifdef _MSC_VER
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
                        "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

namespace fs = std::filesystem;

namespace {

constexpr int IDI_PETRELMESH_ICON = 101;
constexpr UINT WM_TRAY_CALLBACK = WM_APP + 1;
constexpr UINT_PTR TIMER_POLL_ID = 1;

enum MenuCmd : UINT {
    CMD_OPEN_MONITOR = 1001,
    CMD_OPEN_NODES = 1002,
    CMD_OPEN_LINKS = 1003,
    CMD_OPEN_SETTINGS = 1004,
    CMD_OPEN_LOGS_UI = 1005,
    CMD_OPEN_LOGS_DIR = 1006,
    CMD_OPEN_CONFIG_FILE = 1007,
    CMD_LAUNCH_LOCAL_UI = 1008,
    CMD_SVC_START = 1009,
    CMD_SVC_STOP = 1010,
    CMD_SVC_RESTART = 1011,
    CMD_TOGGLE_AUTOSTART = 1012,
    CMD_EXIT = 1013,
    CMD_ABOUT = 1014
};

struct TrayState {
    HWND hwnd = nullptr;
    NOTIFYICONDATAW nid{};
    fs::path exe_dir;
    fs::path core_exe;
    fs::path config_path;
    std::wstring service_name = L"petrelmesh";
    std::wstring web_host = L"127.0.0.1";
    int web_port = 8090;
    std::string web_language = "auto";
    fs::path logs_dir = L"logs";
    DWORD last_svc_state = 0; // 0 = not installed / unknown
};

TrayState g_tray;

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring w(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
    return w;
}

std::wstring sanitize_service_name(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
            (c >= L'0' && c <= L'9') || c == L'_' || c == L'-' || c == L'.') {
            out.push_back(c);
        }
    }
    return out.empty() ? std::wstring(L"petrelmesh") : out;
}

std::wstring get_exe_path() {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2, L'\0');
    }
}

void reload_local_settings() {
    g_tray.web_host = L"127.0.0.1";
    g_tray.web_port = 8090;
    g_tray.web_language = "auto";
    g_tray.logs_dir = g_tray.exe_dir / L"logs";
    try {
        if (fs::exists(g_tray.config_path)) {
            std::ifstream ifs(g_tray.config_path, std::ios::binary);
            if (ifs) {
                std::ostringstream oss;
                oss << ifs.rdbuf();
                auto cfg = petrelmesh::parse_config_toml(oss.str());
                g_tray.web_host = (cfg.web.host.empty() || cfg.web.host == "0.0.0.0")
                    ? L"127.0.0.1"
                    : utf8_to_wide(cfg.web.host);
                g_tray.web_port = cfg.web.port > 0 ? cfg.web.port : 8090;
                g_tray.web_language = cfg.web.language.empty() ? std::string("auto") : cfg.web.language;
                if (!cfg.logging.dir.empty()) {
                    fs::path lp(utf8_to_wide(cfg.logging.dir));
                    g_tray.logs_dir = lp.is_absolute() ? lp : (g_tray.config_path.parent_path() / lp);
                }
            }
        }
    } catch (...) {}
}

bool is_spanish_ui() { return petrelmesh::language_from(g_tray.web_language) == petrelmesh::Language::Spanish; }

DWORD query_service_state(const std::wstring& svc_name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    SC_HANDLE svc = OpenServiceW(scm, svc_name.c_str(), SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return 0;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    DWORD state = 0;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
        state = ssp.dwCurrentState;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return state;
}

const wchar_t* svc_state_label(DWORD st, bool es) {
    if (es) {
        switch (st) {
            case SERVICE_RUNNING:       return L"Servicio activo";
            case SERVICE_STOPPED:       return L"Servicio detenido";
            case SERVICE_START_PENDING: return L"Iniciando el servicio...";
            case SERVICE_STOP_PENDING:  return L"Deteniendo el servicio...";
            default:                    return L"Servicio no instalado";
        }
    }
    switch (st) {
        case SERVICE_RUNNING:       return L"Service running";
        case SERVICE_STOPPED:       return L"Service stopped";
        case SERVICE_START_PENDING: return L"Starting service...";
        case SERVICE_STOP_PENDING:  return L"Stopping service...";
        default:                    return L"Service not installed";
    }
}

void set_tray_tip(const std::wstring& tip) {
    size_t n = std::min<size_t>(tip.size(), (sizeof(g_tray.nid.szTip) / sizeof(wchar_t)) - 1);
    std::wmemcpy(g_tray.nid.szTip, tip.data(), n);
    g_tray.nid.szTip[n] = L'\0';
}

void refresh_tooltip() {
    reload_local_settings();
    const bool es = is_spanish_ui();
    g_tray.last_svc_state = query_service_state(g_tray.service_name);
    std::wstring tip = std::wstring(L"PetrelMesh - ") + svc_state_label(g_tray.last_svc_state, es) +
                       L" (:" + std::to_wstring(g_tray.web_port) + L")";
    set_tray_tip(tip);
    g_tray.nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray.nid);
}

void open_web_tab(const std::wstring& hash) {
    reload_local_settings();
    std::wstring url = L"http://" + g_tray.web_host + L":" + std::to_wstring(g_tray.web_port) + L"/" + hash;
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void run_core_elevated(const std::wstring& args) {
    ShellExecuteW(nullptr, L"runas", g_tray.core_exe.c_str(), args.c_str(), g_tray.exe_dir.c_str(), SW_HIDE);
}

void launch_local_ui() {
    reload_local_settings();
    std::wstring args = L"ui --config \"" + g_tray.config_path.wstring() + L"\" --host " + g_tray.web_host +
                        L" --port " + std::to_wstring(g_tray.web_port);
    ShellExecuteW(nullptr, L"open", g_tray.core_exe.c_str(), args.c_str(), g_tray.exe_dir.c_str(), SW_SHOWMINNOACTIVE);
    Sleep(400);
    open_web_tab(L"#nodes");
}

bool is_autostart_enabled() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0, size = 0;
    LONG rc = RegQueryValueExW(hk, L"PetrelMeshTray", nullptr, &type, nullptr, &size);
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS;
}

void toggle_autostart() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_WRITE, &hk) != ERROR_SUCCESS) {
        return;
    }
    if (is_autostart_enabled()) {
        RegDeleteValueW(hk, L"PetrelMeshTray");
    } else {
        std::wstring cmd = L"\"" + get_exe_path() + L"\" --config \"" + g_tray.config_path.wstring() +
                           L"\" --name \"" + g_tray.service_name + L"\"";
        RegSetValueExW(hk, L"PetrelMeshTray", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(hk);
}

HRESULT CALLBACK about_callback(HWND, UINT msg, WPARAM, LPARAM lp, LONG_PTR) {
    if (msg == TDN_HYPERLINK_CLICKED) {
        ShellExecuteW(nullptr, L"open", reinterpret_cast<LPCWSTR>(lp), nullptr, nullptr, SW_SHOWNORMAL);
    }
    return S_OK;
}

void show_about() {
    static bool open = false; // the tray icon keeps answering while the box is up
    if (open) return;
    open = true;
    reload_local_settings();
    const bool es = is_spanish_ui();
    const wchar_t* title = es ? L"Acerca de PetrelMesh" : L"About PetrelMesh";
    const std::wstring version = (es ? L"Versión " : L"Version ") + utf8_to_wide(PETRELMESH_VERSION) +
                                 L"\nJorge Andrés Brugger · ideaworks";
    const std::wstring repo = es ? L"Código fuente: " : L"Source code: ";
    const wchar_t* license = es ? L"Licencia MIT" : L"MIT License";

    const std::wstring content =
        version + L"\n\n<a href=\"https://ideaworks.com.ar/software/petrelmesh/\">ideaworks.com.ar/software/petrelmesh/</a>\n" +
        repo + L"<a href=\"https://github.com/jabrugger/PetrelMesh\">github.com/jabrugger/PetrelMesh</a>\n\n" + license;

    // A button of our own: the standard one comes in the language of Windows, not in the one of the tray.
    const TASKDIALOG_BUTTON close{IDCANCEL, es ? L"Cerrar" : L"Close"};

    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hInstance = GetModuleHandleW(nullptr);
    cfg.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    cfg.pButtons = &close;
    cfg.cButtons = 1;
    cfg.pszWindowTitle = title;
    cfg.pszMainIcon = MAKEINTRESOURCEW(IDI_PETRELMESH_ICON);
    cfg.pszMainInstruction = L"PetrelMesh";
    cfg.pszContent = content.c_str();
    cfg.pfCallback = about_callback;

    // Looked up at run time, so that the tray still starts where version 6 is not there.
    HMODULE comctl = LoadLibraryW(L"comctl32.dll");
    auto task_dialog = comctl ? reinterpret_cast<decltype(&TaskDialogIndirect)>(
                                    reinterpret_cast<void*>(GetProcAddress(comctl, "TaskDialogIndirect")))
                              : nullptr;
    if (!task_dialog || FAILED(task_dialog(&cfg, nullptr, nullptr, nullptr))) {
        const std::wstring plain = version + L"\n\nhttps://ideaworks.com.ar/software/petrelmesh/\n" + repo +
                                   L"https://github.com/jabrugger/PetrelMesh\n\n" + license;
        MessageBoxW(nullptr, plain.c_str(), title, MB_OK | MB_ICONINFORMATION);
    }
    if (comctl) FreeLibrary(comctl);
    open = false;
}

void show_context_menu(HWND hwnd) {
    refresh_tooltip();
    const bool es = is_spanish_ui();
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    std::wstring status_hdr = std::wstring(es ? L"Estado: " : L"Status: ") +
                              svc_state_label(g_tray.last_svc_state, es);
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, status_hdr.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, CMD_OPEN_MONITOR, es ? L"Abrir el monitor web" : L"Open Web Monitor");
    SetMenuDefaultItem(menu, CMD_OPEN_MONITOR, FALSE);
    AppendMenuW(menu, MF_STRING, CMD_OPEN_NODES, es ? L"Configurador: nodos" : L"Configurator: Nodes");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_LINKS, es ? L"Configurador: enlaces y tablas" : L"Configurator: Links & Tables");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_SETTINGS, es ? L"Configurador: configuración general" : L"Configurator: General Settings");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_LOGS_UI, es ? L"Ver el log en tiempo real" : L"View Live Logs");
    if (g_tray.last_svc_state != SERVICE_RUNNING) {
        AppendMenuW(menu, MF_STRING, CMD_LAUNCH_LOCAL_UI,
                    es ? L"Iniciar el configurador web local (sin servicio)" : L"Launch Local Web Configurator (no service)");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_OPEN_LOGS_DIR, es ? L"Abrir la carpeta de logs" : L"Open Logs Folder");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_CONFIG_FILE, es ? L"Abrir petrelmesh.toml" : L"Open petrelmesh.toml");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    UINT start_flags = MF_STRING | ((g_tray.last_svc_state == SERVICE_STOPPED) ? 0 : MF_GRAYED);
    UINT stop_flags = MF_STRING | ((g_tray.last_svc_state == SERVICE_RUNNING) ? 0 : MF_GRAYED);
    AppendMenuW(menu, start_flags, CMD_SVC_START, es ? L"Iniciar el servicio" : L"Start Service");
    AppendMenuW(menu, stop_flags, CMD_SVC_STOP, es ? L"Detener el servicio" : L"Stop Service");
    AppendMenuW(menu, stop_flags, CMD_SVC_RESTART, es ? L"Reiniciar el servicio" : L"Restart Service");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, CMD_ABOUT, es ? L"Acerca de PetrelMesh" : L"About PetrelMesh");
    UINT auto_flags = MF_STRING | (is_autostart_enabled() ? MF_CHECKED : 0);
    AppendMenuW(menu, auto_flags, CMD_TOGGLE_AUTOSTART, es ? L"Iniciar este icono con Windows" : L"Start tray with Windows");
    AppendMenuW(menu, MF_STRING, CMD_EXIT, es ? L"Cerrar este icono" : L"Close tray");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TRAY_CALLBACK:
            if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
                if (query_service_state(g_tray.service_name) == SERVICE_RUNNING) {
                    open_web_tab(L"#monitor");
                } else {
                    launch_local_ui();
                }
            } else if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
                show_context_menu(hwnd);
            }
            return 0;

        case WM_TIMER:
            if (wp == TIMER_POLL_ID) refresh_tooltip();
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case CMD_OPEN_MONITOR: open_web_tab(L"#monitor"); break;
                case CMD_OPEN_NODES: open_web_tab(L"#nodes"); break;
                case CMD_OPEN_LINKS: open_web_tab(L"#links"); break;
                case CMD_OPEN_SETTINGS: open_web_tab(L"#settings"); break;
                case CMD_OPEN_LOGS_UI: open_web_tab(L"#logs"); break;
                case CMD_LAUNCH_LOCAL_UI: launch_local_ui(); break;
                case CMD_OPEN_LOGS_DIR: {
                    std::error_code ec;
                    fs::create_directories(g_tray.logs_dir, ec);
                    ShellExecuteW(nullptr, L"explore", g_tray.logs_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                }
                case CMD_OPEN_CONFIG_FILE:
                    ShellExecuteW(nullptr, L"open", g_tray.config_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                case CMD_SVC_START:
                    run_core_elevated(L"service start --name \"" + g_tray.service_name + L"\"");
                    break;
                case CMD_SVC_STOP:
                    run_core_elevated(L"service stop --name \"" + g_tray.service_name + L"\"");
                    break;
                case CMD_SVC_RESTART: {
                    std::wstring cmd = L"/c \"\"" + g_tray.core_exe.wstring() + L"\" service stop --name \"" + g_tray.service_name +
                                       L"\" & timeout /t 2 /nobreak >nul & \"" + g_tray.core_exe.wstring() + L"\" service start --name \"" +
                                       g_tray.service_name + L"\"\"";
                    ShellExecuteW(nullptr, L"runas", L"cmd.exe", cmd.c_str(), g_tray.exe_dir.c_str(), SW_HIDE);
                    break;
                }
                case CMD_TOGGLE_AUTOSTART:
                    toggle_autostart();
                    break;
                case CMD_ABOUT:
                    show_about();
                    break;
                case CMD_EXIT:
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POLL_ID);
            Shell_NotifyIconW(NIM_DELETE, &g_tray.nid);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void parse_args() {
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wargv) return;
    for (int i = 1; i + 1 < argc; ++i) {
        std::wstring k = wargv[i];
        std::wstring v = wargv[i + 1];
        if (k == L"--config") g_tray.config_path = v;
        else if (k == L"--name") g_tray.service_name = sanitize_service_name(v);
    }
    LocalFree(wargv);
}

} // namespace

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\PetrelMeshTrayMutex");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    fs::path exe_p(get_exe_path());
    g_tray.exe_dir = exe_p.parent_path();
    g_tray.core_exe = g_tray.exe_dir / L"petrelmesh.exe";
    g_tray.config_path = g_tray.exe_dir / L"petrelmesh.toml";
    if (!fs::exists(g_tray.config_path) && fs::exists(L"petrelmesh.toml")) {
        g_tray.config_path = fs::absolute(L"petrelmesh.toml");
    }
    parse_args();
    reload_local_settings();

    WNDCLASSW wc{};
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"PetrelMeshTrayWindow";
    RegisterClassW(&wc);

    g_tray.hwnd = CreateWindowExW(0, wc.lpszClassName, L"PetrelMesh Tray", 0,
                                  0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);

    HICON icon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_PETRELMESH_ICON));
    if (!icon) icon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));

    g_tray.nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_tray.nid.hWnd = g_tray.hwnd;
    g_tray.nid.uID = 1;
    g_tray.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray.nid.uCallbackMessage = WM_TRAY_CALLBACK;
    g_tray.nid.hIcon = icon;
    set_tray_tip(L"PetrelMesh");
    Shell_NotifyIconW(NIM_ADD, &g_tray.nid);

    refresh_tooltip();
    SetTimer(g_tray.hwnd, TIMER_POLL_ID, 5000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (mutex) CloseHandle(mutex);
    return 0;
}

#endif
