#include "http.hpp"
#include "router.hpp"
#include "storage.hpp"
#include "thread_pool.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

std::atomic<bool> g_running{false};
int g_wake_fd = -1;

void handle_signal(int) {
    g_running.store(false);
    if (g_wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ignored = write(g_wake_fd, &one, sizeof(one));
        (void)ignored;
    }
}

void notify_epoll() {
    if (g_wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ignored = write(g_wake_fd, &one, sizeof(one));
        (void)ignored;
    }
}

bool set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

std::future<std::string> run_three_stage_pipeline(
    ThreadPool& pool,
    const Router& router,
    std::string raw_request)
{
    auto final_promise = std::make_shared<std::promise<std::string>>();
    auto final_future = final_promise->get_future();

    // Этап 1: парсинг HTTP-запроса (packaged_task -> future)
    pool.submit([&pool, &router, final_promise, raw = std::move(raw_request)]() mutable {
        try {
            ParseResult parsed = try_parse_http_request(raw);
            if (parsed.status != ParseStatus::Complete) {
                HttpResponse err{400, "{\"error\":\"bad request\"}", false};
                final_promise->set_value(serialize_http_response(err));
                notify_epoll();
                return;
            }

            // Этап 2: обработка бизнес-логики (8 ручек API)
            pool.submit([&pool, &router, final_promise, req = std::move(parsed.request)]() mutable {
                try {
                    HttpResponse resp = router.handle(req);

                    // Этап 3: сериализация ответа и запись в std::promise
                    pool.submit([final_promise, resp = std::move(resp)]() {
                        try {
                            final_promise->set_value(serialize_http_response(resp));
                        } catch (...) {
                            HttpResponse err{500, "{\"error\":\"internal error\"}", false};
                            final_promise->set_value(serialize_http_response(err));
                        }
                        notify_epoll();
                    });
                } catch (...) {
                    HttpResponse err{500, "{\"error\":\"internal error\"}", false};
                    final_promise->set_value(serialize_http_response(err));
                    notify_epoll();
                }
            });
        } catch (...) {
            HttpResponse err{500, "{\"error\":\"internal error\"}", false};
            final_promise->set_value(serialize_http_response(err));
            notify_epoll();
        }
    });

    return final_future;
}

struct Connection {
    int fd = -1;
    std::string read_buf;
    std::string write_buf;
    std::size_t write_offset = 0;
    bool in_flight = false;
    bool close_after_write = false;
    std::future<std::string> pending_response;
};

} // namespace

void run_http_server(uint16_t port, std::size_t threads) {
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        throw std::runtime_error("socket() failed");
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblocking(listen_fd);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(listen_fd);
        throw std::runtime_error("bind() failed");
    }

    if (listen(listen_fd, SOMAXCONN) < 0) {
        close(listen_fd);
        throw std::runtime_error("listen() failed");
    }

    g_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (g_wake_fd < 0 || epoll_fd < 0) {
        if (g_wake_fd >= 0) close(g_wake_fd);
        if (epoll_fd >= 0) close(epoll_fd);
        close(listen_fd);
        g_wake_fd = -1;
        throw std::runtime_error("epoll/eventfd failed");
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, listen_fd, &ev);

    ev.events = EPOLLIN;
    ev.data.fd = g_wake_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, g_wake_fd, &ev);

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    Storage storage;
    Router router(storage);
    ThreadPool pool(threads);

    g_running.store(true);
    std::cout << "v0.3 server listening on port " << port << " with " << threads << " threads\n";

    std::unordered_map<int, Connection> conns;
    std::vector<epoll_event> events(256);

    auto close_conn = [&](int fd) {
        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
        close(fd);
        conns.erase(fd);
    };

    auto try_start_request = [&](Connection& c) {
        if (c.in_flight || !c.write_buf.empty() || c.read_buf.empty()) return;

        ParseResult probe = try_parse_http_request(c.read_buf);
        if (probe.status == ParseStatus::Incomplete) {
            return;
        }
        if (probe.status == ParseStatus::Error) {
            HttpResponse bad{400, "{\"error\":\"bad request\"}", false};
            c.write_buf = serialize_http_response(bad);
            c.write_offset = 0;
            c.close_after_write = true;
            c.read_buf.clear();
            epoll_event mod{};
            mod.events = EPOLLIN | EPOLLOUT;
            mod.data.fd = c.fd;
            epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c.fd, &mod);
            return;
        }

        std::string raw_req = c.read_buf.substr(0, probe.bytes_consumed);
        c.read_buf.erase(0, probe.bytes_consumed);
        c.close_after_write = !probe.request.keep_alive;
        c.in_flight = true;
        c.pending_response = run_three_stage_pipeline(pool, router, std::move(raw_req));
    };

    while (g_running.load() || !conns.empty()) {
        int n = epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), 100);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (!g_running.load() && listen_fd >= 0) {
            epoll_ctl(epoll_fd, EPOLL_CTL_DEL, listen_fd, nullptr);
            close(listen_fd);
            listen_fd = -1;

            std::vector<int> idle_fds;
            for (const auto& [fd, c] : conns) {
                if (!c.in_flight && c.write_buf.empty() && c.read_buf.empty()) {
                    idle_fds.push_back(fd);
                }
            }
            for (int fd : idle_fds) close_conn(fd);
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t mask = events[i].events;

            if (fd == g_wake_fd) {
                uint64_t val = 0;
                while (read(g_wake_fd, &val, sizeof(val)) > 0) {}
                continue;
            }

            if (fd == listen_fd) {
                while (g_running.load()) {
                    sockaddr_in client_addr{};
                    socklen_t len = sizeof(client_addr);
                    int cfd = accept(listen_fd, reinterpret_cast<sockaddr*>(&client_addr), &len);
                    if (cfd < 0) break;
                    set_nonblocking(cfd);
                    int nodelay = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

                    Connection conn;
                    conn.fd = cfd;
                    conns.emplace(cfd, std::move(conn));

                    epoll_event cev{};
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, cfd, &cev);
                }
                continue;
            }

            auto it = conns.find(fd);
            if (it == conns.end()) continue;
            Connection& c = it->second;

            if (mask & (EPOLLERR | EPOLLHUP)) {
                if (!c.in_flight) {
                    close_conn(fd);
                }
                continue;
            }

            if (mask & EPOLLIN) {
                char buf[8192];
                bool peer_closed = false;
                while (true) {
                    ssize_t r = recv(fd, buf, sizeof(buf), 0);
                    if (r > 0) {
                        c.read_buf.append(buf, static_cast<std::size_t>(r));
                    } else if (r == 0) {
                        peer_closed = true;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        peer_closed = true;
                        break;
                    }
                }
                try_start_request(c);
                if (peer_closed && !c.in_flight && c.write_buf.empty()) {
                    close_conn(fd);
                    continue;
                }
            }

            if (mask & EPOLLOUT) {
                while (c.write_offset < c.write_buf.size()) {
                    ssize_t w = send(fd, c.write_buf.data() + c.write_offset,
                                     c.write_buf.size() - c.write_offset, MSG_NOSIGNAL);
                    if (w > 0) {
                        c.write_offset += static_cast<std::size_t>(w);
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        c.close_after_write = true;
                        c.write_offset = c.write_buf.size();
                        break;
                    }
                }
                if (c.write_offset == c.write_buf.size()) {
                    c.write_buf.clear();
                    c.write_offset = 0;
                    if (c.close_after_write || !g_running.load()) {
                        close_conn(fd);
                        continue;
                    }
                    epoll_event mod{};
                    mod.events = EPOLLIN;
                    mod.data.fd = fd;
                    epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &mod);
                    try_start_request(c);
                }
            }
        }

        for (auto& [fd, c] : conns) {
            if (c.in_flight && c.pending_response.valid() &&
                c.pending_response.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                c.write_buf = c.pending_response.get();
                c.write_offset = 0;
                c.in_flight = false;

                epoll_event mod{};
                mod.events = EPOLLIN | EPOLLOUT;
                mod.data.fd = fd;
                epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &mod);
            }
        }
    }

    pool.shutdown();
    if (listen_fd >= 0) close(listen_fd);
    close(g_wake_fd);
    close(epoll_fd);
    g_wake_fd = -1;
}