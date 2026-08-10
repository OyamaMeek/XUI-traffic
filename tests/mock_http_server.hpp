#pragma once

// Minimal scripted HTTP/1.1 server used by the HTTP and 3X-UI tests so the
// libcurl code can be exercised end-to-end without any external network.
// Serves one planned response per accepted connection (sequential), records
// each request's method, target, Cookie header, Content-Type, and body, and
// supports a per-response delay (for timeout/retry tests) and an
// "immediate" mode that replies without reading the request (used to make
// TLS handshake failures deterministic). Listens on 127.0.0.1 with an
// ephemeral port; serving runs on a background thread.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mock {

struct PlannedResponse {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
    std::string set_cookie;   // raw Set-Cookie header value, e.g. "session=abc; Path=/"
    int delay_ms = 0;         // sleep before responding
    bool immediate = false;   // respond without reading/parsing the request
};

struct RequestRecord {
    std::string method;
    std::string target;          // path + optional query
    std::string cookie_header;   // raw Cookie header value ("" if none)
    std::string content_type;    // request Content-Type header ("" if none)
    std::string body;            // request body (form-encoded for login)
};

class MockHttpServer {
public:
    explicit MockHttpServer(std::vector<PlannedResponse> plan) : plan_(std::move(plan)) {}

    MockHttpServer(const MockHttpServer&) = delete;
    MockHttpServer& operator=(const MockHttpServer&) = delete;

    ~MockHttpServer() { stop(); }

    // Bind to 127.0.0.1 with an ephemeral port and start listening.
    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) {
            return false;
        }
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;  // ephemeral
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
            return false;
        }
        port_ = static_cast<int>(ntohs(addr.sin_port));
        if (::listen(listen_fd_, 16) < 0) {
            return false;
        }
        return true;
    }

    int port() const { return port_; }

    // Start the serving thread. Idempotent.
    void run() {
        if (running_) {
            return;
        }
        running_ = true;
        thread_ = std::thread(&MockHttpServer::serve_loop, this);
    }

    // Stop serving, join the serving thread, and join every per-connection
    // handler thread so no thread ever runs against a destroyed server.
    void stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        std::vector<std::thread> handlers;
        {
            std::lock_guard<std::mutex> lock(mu_);
            handlers.swap(handler_threads_);
        }
        for (auto& h : handlers) {
            if (h.joinable()) {
                h.join();
            }
        }
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    std::vector<RequestRecord> requests() const {
        std::lock_guard<std::mutex> lock(mu_);
        return requests_;
    }

private:
    void serve_loop() {
        while (!stop_.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_fd_, &rfds);
            timeval tv{0, 100000};  // 100 ms poll
            const int sel = ::select(listen_fd_ + 1, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) {
                continue;
            }
            const int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) {
                continue;
            }
            // Serve each connection on its own thread so a deliberately slow
            // response (delay_ms, used by the timeout/retry test) never blocks
            // accepting or serving a retried request. Threads are owned by the
            // server and joined in stop(), never detached.
            std::lock_guard<std::mutex> lock(mu_);
            handler_threads_.emplace_back(&MockHttpServer::handle_connection, this, cfd);
        }
    }

    PlannedResponse next_response() {
        std::lock_guard<std::mutex> lock(mu_);
        if (plan_index_ < plan_.size()) {
            return plan_[plan_index_++];
        }
        PlannedResponse r;
        r.status = 404;
        r.body = R"({"success":false,"msg":"no more planned responses"})";
        return r;
    }

    void handle_connection(int fd) {
        timeval rto{5, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto));
        timeval sto{5, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof(sto));
#if defined(SO_NOSIGPIPE)
        int nsp = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nsp, sizeof(nsp));
#endif

        PlannedResponse resp = next_response();

        if (resp.immediate) {
            if (resp.delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(resp.delay_ms));
            }
            send_response(fd, resp);
            return;
        }

        std::string head;
        std::size_t header_end = std::string::npos;
        char tmp[4096];
        while (header_end == std::string::npos) {
            const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                return;  // EOF / receive timeout
            }
            head.append(tmp, static_cast<std::size_t>(n));
            header_end = head.find("\r\n\r\n");
        }

        const std::size_t eol = head.find("\r\n");
        std::string request_line = head.substr(0, eol);
        const std::size_t sp1 = request_line.find(' ');
        const std::size_t sp2 = request_line.rfind(' ');
        std::string method = (sp1 == std::string::npos) ? "" : request_line.substr(0, sp1);
        std::string target = (sp1 == std::string::npos || sp2 == std::string::npos || sp2 < sp1)
                                 ? ""
                                 : request_line.substr(sp1 + 1, sp2 - sp1 - 1);

        std::string cookie_header;
        std::string request_content_type;
        std::size_t content_length = 0;
        std::size_t pos = eol + 2;
        while (pos < header_end) {
            std::size_t he = head.find("\r\n", pos);
            if (he == std::string::npos || he > header_end) {
                he = header_end;
            }
            const std::string line = head.substr(pos, he - pos);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = line.substr(0, colon);
                std::string value = line.substr(colon + 1);
                const std::size_t vs = value.find_first_not_of(' ');
                if (vs != std::string::npos) {
                    value = value.substr(vs);
                }
                for (char& c : name) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                if (name == "cookie") {
                    cookie_header = value;
                } else if (name == "content-type") {
                    request_content_type = value;
                } else if (name == "content-length") {
                    try {
                        content_length = static_cast<std::size_t>(std::stoull(value));
                    } catch (...) {
                        content_length = 0;
                    }
                }
            }
            if (he == header_end) {
                break;
            }
            pos = he + 2;
        }

        std::string body;
        if (content_length > 0) {
            const std::size_t body_off = header_end + 4;
            if (head.size() > body_off) {
                const std::size_t have = head.size() - body_off;
                body = (have < content_length) ? head.substr(body_off)
                                               : head.substr(body_off, content_length);
            }
            while (body.size() < content_length) {
                const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
                if (n <= 0) {
                    break;
                }
                body.append(tmp, static_cast<std::size_t>(n));
            }
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            RequestRecord rec;
            rec.method = std::move(method);
            rec.target = std::move(target);
            rec.cookie_header = std::move(cookie_header);
            rec.content_type = std::move(request_content_type);
            rec.body = std::move(body);
            requests_.push_back(std::move(rec));
        }

        if (resp.delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(resp.delay_ms));
        }
        send_response(fd, resp);
        ::close(fd);
    }

    static void send_response(int fd, const PlannedResponse& resp) {
        const char* status_text = "Response";
        if (resp.status == 200) {
            status_text = "OK";
        } else if (resp.status == 401) {
            status_text = "Unauthorized";
        } else if (resp.status == 404) {
            status_text = "Not Found";
        } else if (resp.status == 500) {
            status_text = "Internal Server Error";
        }
        std::string out = "HTTP/1.1 " + std::to_string(resp.status) + " " + status_text + "\r\n";
        out += "Content-Type: " + resp.content_type + "\r\n";
        out += "Content-Length: " + std::to_string(resp.body.size()) + "\r\n";
        out += "Connection: close\r\n";
        if (!resp.set_cookie.empty()) {
            out += "Set-Cookie: " + resp.set_cookie + "\r\n";
        }
        out += "\r\n";
        out += resp.body;
        (void)::send(fd, out.data(), out.size(), 0);
    }

    std::vector<PlannedResponse> plan_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    std::vector<RequestRecord> requests_;
    std::size_t plan_index_ = 0;  // guarded by mu_
    std::vector<std::thread> handler_threads_;  // guarded by mu_
    std::thread thread_;
    bool running_ = false;
};

// Open an ephemeral TCP listener on 127.0.0.1, close it, and return the port.
// The port is very likely closed, which is useful for connection-refused tests.
inline int closed_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        ::close(fd);
        return 0;
    }
    const int p = static_cast<int>(ntohs(addr.sin_port));
    ::close(fd);
    return p;
}

}  // namespace mock
