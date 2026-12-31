#pragma once

#include "faro/bmw_index.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace faro {

class HttpServer {
public:
    HttpServer(const BmwIndex& idx, std::string index_path);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    bool start(std::uint16_t port, std::string* err = nullptr);
    void serve_forever();
    void stop() noexcept;
    std::uint16_t bound_port() const noexcept { return bound_port_; }

private:
    void handle_client(int fd);
    std::string route_get(const std::string& target, std::string& content_type, int& status);

    const BmwIndex& idx_;
    std::string index_path_;
    int listen_fd_ = -1;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> running_{false};
    std::mutex q_mtx_;
    std::condition_variable q_cv_;
    std::queue<int> conn_q_;
};

std::string json_escape(const std::string& s);

}
