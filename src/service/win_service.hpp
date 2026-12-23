#pragma once

#include <atomic>
#include <functional>
#include <string>

namespace petrelmesh {

class ServiceManager {
public:
    using ServiceRunFn = std::function<void(std::atomic<bool>& stop_flag)>;

    static bool install(const std::string& service_name,
                        const std::string& display_name,
                        const std::string& config_path,
                        std::string& out_error,
                        const std::string& account = "",
                        const std::string& account_password = "");

    static bool uninstall(const std::string& service_name, std::string& out_error);
    static bool start_svc(const std::string& service_name, std::string& out_error);
    static bool stop_svc(const std::string& service_name, std::string& out_error);

    static int run_service_dispatcher(const std::string& service_name, ServiceRunFn fn);
    static void notify_service_running();
    static int run_foreground(ServiceRunFn fn);
};

} // namespace petrelmesh
