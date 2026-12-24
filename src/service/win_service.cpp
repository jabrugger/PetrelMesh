#include "service/win_service.hpp"
#include "core/logger.hpp"

#include <cctype>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <winsvc.h>
#endif

namespace fs = std::filesystem;

namespace petrelmesh {

namespace {

std::atomic<bool>* g_fg_stop = nullptr;
std::atomic<bool> g_fg_done{true};

#ifdef _WIN32
SERVICE_STATUS_HANDLE g_svc_handle = nullptr;
SERVICE_STATUS g_svc_status{};
DWORD g_svc_checkpoint = 1;
std::atomic<bool> g_svc_stop{false};
std::string g_svc_name;
ServiceManager::ServiceRunFn g_svc_fn;

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        if (g_fg_stop) g_fg_stop->store(true);
        if (ctrl_type == CTRL_CLOSE_EVENT) {
            for (int i = 0; i < 90 && !g_fg_done.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        return TRUE;
    }
    return FALSE;
}

void report_svc_status(DWORD state, DWORD exit_code, DWORD wait_hint) {
    if (!g_svc_handle) return;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwWin32ExitCode = exit_code;
    g_svc_status.dwWaitHint = wait_hint;
    if (state == SERVICE_START_PENDING) {
        g_svc_status.dwControlsAccepted = 0;
    } else {
        g_svc_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    }
    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) {
        g_svc_status.dwCheckPoint = 0;
    } else {
        g_svc_status.dwCheckPoint = g_svc_checkpoint++;
    }
    SetServiceStatus(g_svc_handle, &g_svc_status);
}

void WINAPI service_ctrl_handler(DWORD ctrl) {
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report_svc_status(SERVICE_STOP_PENDING, NO_ERROR, 10000);
            g_svc_stop.store(true);
            break;
        default:
            break;
    }
}

void WINAPI service_main(DWORD argc, LPSTR* argv) {
    (void)argc;
    (void)argv;
    g_svc_handle = RegisterServiceCtrlHandlerA(g_svc_name.c_str(), service_ctrl_handler);
    if (!g_svc_handle) return;

    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwServiceSpecificExitCode = 0;
    report_svc_status(SERVICE_START_PENDING, NO_ERROR, 5000);
    g_svc_stop.store(false);

    try {
        if (g_svc_fn) g_svc_fn(g_svc_stop);
        report_svc_status(SERVICE_STOPPED, NO_ERROR, 0);
    } catch (const std::exception& ex) {
        Logger::instance().error("Service", std::string("Fatal service error: ") + ex.what());
        report_svc_status(SERVICE_STOPPED, ERROR_GEN_FAILURE, 0);
    }
}

std::string win32_err(DWORD code) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::string out = "Win32 error " + std::to_string(code);
    if (msg) {
        out.assign(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, msg, -1, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, msg, -1, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
        while (!out.empty() && out.back() == '\0') out.pop_back();
        LocalFree(msg);
    }
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) out.pop_back();
    return out;
}
#else
void posix_sig_handler(int) {
    if (g_fg_stop) g_fg_stop->store(true);
}
#endif

} // namespace

bool ServiceManager::install(const std::string& service_name,
                             const std::string& display_name,
                             const std::string& config_path,
                             std::string& out_error,
                             const std::string& account,
                             const std::string& account_password)
{
#ifdef _WIN32
    // Account: empty/"system" => LocalSystem (legacy default, keeps upgrades working);
    // "localservice"/"networkservice" => least-privilege built-in accounts;
    // anything else => explicit DOMAIN\user (needs account_password).
    std::string acct_name;
    const char* acct_user = nullptr;
    const char* acct_pwd = nullptr;
    {
        std::string al;
        for (char c : account) al += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (al.empty() || al == "system" || al == "localsystem") {
            // null => LocalSystem
        } else if (al == "localservice") {
            acct_name = "NT AUTHORITY\\LocalService";
            acct_user = acct_name.c_str();
            acct_pwd = "";
        } else if (al == "networkservice") {
            acct_name = "NT AUTHORITY\\NetworkService";
            acct_user = acct_name.c_str();
            acct_pwd = "";
        } else {
            acct_name = account;
            acct_user = acct_name.c_str();
            acct_pwd = account_password.c_str();
        }
    }

    char exe_buf[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) == 0) {
        out_error = win32_err(GetLastError());
        return false;
    }
    std::string abs_cfg = fs::absolute(config_path).string();
    std::string bin_path = std::string("\"") + exe_buf + "\" service run --name \"" + service_name +
                           "\" --config \"" + abs_cfg + "\"";

    SC_HANDLE scm = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        out_error = win32_err(GetLastError());
        return false;
    }

    SC_HANDLE svc = CreateServiceA(
        scm,
        service_name.c_str(),
        display_name.c_str(),
        SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START,
        SERVICE_ERROR_NORMAL,
        bin_path.c_str(),
        nullptr, nullptr, nullptr, acct_user, acct_pwd);

    if (!svc) {
        out_error = win32_err(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }

    SERVICE_DESCRIPTIONA desc{};
    std::string dstr = "Multi-master replicator for Firebird 3, 4 and 5";
    desc.lpDescription = dstr.data();
    ChangeServiceConfig2A(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SC_ACTION actions[3]{
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 15000},
        {SC_ACTION_RESTART, 60000}
    };
    SERVICE_FAILURE_ACTIONSA fail_act{};
    fail_act.dwResetPeriod = 86400;
    fail_act.cActions = 3;
    fail_act.lpsaActions = actions;
    ChangeServiceConfig2A(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fail_act);

    // Apply recovery actions also when the service stops with a non-zero exit code (not only on crash).
    SERVICE_FAILURE_ACTIONS_FLAG fail_flag{};
    fail_flag.fFailureActionsOnNonCrashFailures = TRUE;
    ChangeServiceConfig2A(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &fail_flag);

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return true;
#else
    (void)service_name; (void)display_name; (void)config_path;
    out_error = "Windows Service installation is only supported on Windows (use systemd on Linux).";
    return false;
#endif
}

bool ServiceManager::uninstall(const std::string& service_name, std::string& out_error) {
#ifdef _WIN32
    SC_HANDLE scm = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { out_error = win32_err(GetLastError()); return false; }
    SC_HANDLE svc = OpenServiceA(scm, service_name.c_str(), DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        out_error = win32_err(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 40; ++i) {
        if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    BOOL ok = DeleteService(svc);
    if (!ok) out_error = win32_err(GetLastError());
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok != FALSE;
#else
    (void)service_name;
    out_error = "Windows Service uninstall is only supported on Windows.";
    return false;
#endif
}

bool ServiceManager::start_svc(const std::string& service_name, std::string& out_error) {
#ifdef _WIN32
    SC_HANDLE scm = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { out_error = win32_err(GetLastError()); return false; }
    SC_HANDLE svc = OpenServiceA(scm, service_name.c_str(), SERVICE_START);
    if (!svc) {
        out_error = win32_err(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }
    BOOL ok = StartServiceA(svc, 0, nullptr);
    if (!ok) out_error = win32_err(GetLastError());
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok != FALSE;
#else
    (void)service_name;
    out_error = "Windows Service start is only supported on Windows.";
    return false;
#endif
}

bool ServiceManager::stop_svc(const std::string& service_name, std::string& out_error) {
#ifdef _WIN32
    SC_HANDLE scm = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { out_error = win32_err(GetLastError()); return false; }
    SC_HANDLE svc = OpenServiceA(scm, service_name.c_str(), SERVICE_STOP);
    if (!svc) {
        out_error = win32_err(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS st{};
    BOOL ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    if (!ok) out_error = win32_err(GetLastError());
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok != FALSE;
#else
    (void)service_name;
    out_error = "Windows Service stop is only supported on Windows.";
    return false;
#endif
}

int ServiceManager::run_service_dispatcher(const std::string& service_name, ServiceRunFn fn) {
#ifdef _WIN32
    g_svc_name = service_name;
    g_svc_fn = std::move(fn);
    SERVICE_TABLE_ENTRYA table[] = {
        { const_cast<LPSTR>(g_svc_name.c_str()), service_main },
        { nullptr, nullptr }
    };
    if (!StartServiceCtrlDispatcherA(table)) {
        return 1;
    }
    return 0;
#else
    (void)service_name;
    return run_foreground(std::move(fn));
#endif
}

void ServiceManager::notify_service_running() {
#ifdef _WIN32
    report_svc_status(SERVICE_RUNNING, NO_ERROR, 0);
#endif
}

int ServiceManager::run_foreground(ServiceRunFn fn) {
    std::atomic<bool> stop_flag{false};
    g_fg_stop = &stop_flag;
    g_fg_done.store(false);
    struct DoneGuard {
        ~DoneGuard() {
            g_fg_done.store(true);
            g_fg_stop = nullptr;
        }
    } done_guard;
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    std::signal(SIGINT, posix_sig_handler);
    std::signal(SIGTERM, posix_sig_handler);
#endif
    fn(stop_flag);
    return 0;
}

} // namespace petrelmesh
