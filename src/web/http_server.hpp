#pragma once

#include "core/types.hpp"
#include "engine/coordinator.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace petrelmesh {

class HttpServer {
public:
    HttpServer(Coordinator& coordinator, const WebConfig& cfg);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void start();
    void stop();

    int actual_port() const noexcept { return actual_port_.load(); }
    bool is_running() const noexcept { return running_.load(); }

private:
    struct ClientSlot;
    void accept_loop(std::stop_token st);
    void reap_finished_clients();
    void handle_client(intptr_t client_sock);
    std::string route_request(const std::string& method,
                              const std::string& path,
                              const std::string& req_body,
                              const std::string& auth_header,
                              int& out_status,
                              std::string& out_content_type);

    Coordinator& coordinator_;
    WebConfig cfg_;
    std::atomic<intptr_t> listen_sock_{-1};
    std::atomic<int> actual_port_{0};
    std::atomic<bool> running_{false};
    std::atomic<int> active_clients_{0};
    std::mutex clients_mu_;
    std::vector<std::unique_ptr<ClientSlot>> clients_;
    std::jthread thread_;
};

} // namespace petrelmesh
