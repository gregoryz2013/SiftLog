#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include "../storage/log_entry.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

// Zero-dependency RFC 3164 / RFC 5424 UDP Syslog receiver
class SyslogServer {
public:
    using OnEntryFn = std::function<void(LogEntry)>;

    SyslogServer(int port, OnEntryFn on_entry)
        : port_(port), on_entry_(std::move(on_entry)) {}

    ~SyslogServer() { stop(); }

    void start() {
        if (port_ <= 0) return;
        running_ = true;
        thread_ = std::thread([this]() { run_udp(); });
    }

    void stop() {
        bool expected = true;
        if (running_.compare_exchange_strong(expected, false)) {
#if defined(_WIN32)
            if (sock_ != INVALID_SOCKET) {
                closesocket(sock_);
                sock_ = INVALID_SOCKET;
            }
#else
            if (sock_ >= 0) {
                close(sock_);
                sock_ = -1;
            }
#endif
            if (thread_.joinable()) thread_.join();
        }
    }

    static LogEntry parse_syslog_line(std::string_view line) {
        LogEntry entry;
        entry.timestamp = LogEntry::now_ms();
        entry.service = "syslog";
        entry.level = "INFO";

        // Parse PRI <num> -> severity (pri & 7): 0..3 = ERROR/FATAL, 4 = WARN, 5..6 = INFO, 7 = DEBUG
        if (!line.empty() && line.front() == '<') {
            auto gt = line.find('>');
            if (gt != std::string_view::npos && gt <= 5) {
                int pri = 14;
                try { pri = std::stoi(std::string(line.substr(1, gt - 1))); } catch (...) {}
                int sev = pri & 7;
                if (sev <= 2) entry.level = "FATAL";
                else if (sev == 3) entry.level = "ERROR";
                else if (sev == 4) entry.level = "WARN";
                else if (sev == 7) entry.level = "DEBUG";
                else entry.level = "INFO";
                line = line.substr(gt + 1);
            }
        }

        // Extract tag/program name before ": " if present
        auto colon = line.find(": ");
        if (colon != std::string_view::npos && colon < 80) {
            std::string_view header = line.substr(0, colon);
            auto sp = header.rfind(' ');
            std::string_view prog = (sp == std::string_view::npos) ? header : header.substr(sp + 1);
            auto br = prog.find('[');
            if (br != std::string_view::npos) prog = prog.substr(0, br);
            if (!prog.empty() && prog != "-") entry.service = std::string(prog);
            entry.message = std::string(line.substr(colon + 2));
        } else {
            entry.message = std::string(line);
        }

        entry.raw_json = nlohmann::json{
            {"timestamp", entry.timestamp},
            {"service", entry.service},
            {"level", entry.level},
            {"message", entry.message}
        }.dump();
        return entry;
    }

private:
    void run_udp() {
#if defined(_WIN32)
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ == INVALID_SOCKET) return;
#else
        sock_ = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock_ < 0) return;
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(port_));

        if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::cerr << "[syslog] failed to bind UDP port " << port_ << std::endl;
            return;
        }
        std::cout << "[syslog] UDP receiver listening on port " << port_ << std::endl;

        char buf[8192];
        while (running_) {
            sockaddr_in src{};
            socklen_t slen = sizeof(src);
            int n = recvfrom(sock_, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&src), &slen);
            if (n <= 0) continue;
            std::string_view pkt(buf, static_cast<size_t>(n));
            while (!pkt.empty() && (pkt.back() == '\n' || pkt.back() == '\r')) pkt.remove_suffix(1);
            if (!pkt.empty() && on_entry_) {
                on_entry_(parse_syslog_line(pkt));
            }
        }
    }

    int port_;
    OnEntryFn on_entry_;
    std::atomic<bool> running_{false};
    std::thread thread_;
#if defined(_WIN32)
    SOCKET sock_ = INVALID_SOCKET;
#else
    int sock_ = -1;
#endif
};
