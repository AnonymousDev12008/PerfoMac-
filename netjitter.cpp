#ifdef _WIN32
    #ifndef _WIN32_WINNT
        #define _WIN32_WINNT 0x0600
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    #define close closesocket
#else
    #include <arpa/inet.h>
    #include <sys/socket.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <netinet/in.h>
#endif

#include <iostream>
#include <chrono>
#include <thread>
#include <cstring>
#include <csignal>
#include <atomic>
#include <string>
#include <random>

struct PacketData {
    int seq;
    double send_time_ms; // ms since start
};

struct Config {
    std::string mode = "normal";
    std::string receiver_ip = "127.0.0.1";
    int port = 12345;
};

struct MobileProfile {
    double loss_prob       = 1.0 / 15.0; // ~6-7%
    double spike_prob      = 1.0 / 7.0;
    double burst_prob      = 1.0 / 10.0;
    int spike_min_ms       = 80;
    int spike_max_ms       = 170;
    int base_interval_ms   = 20;
    int burst_interval_ms  = 8;
    int burst_gap_min_ms   = 2;
    int burst_gap_max_ms   = 6;
};

std::atomic<bool> running(true);

void signal_handler(int) {
    running = false;
}

Config parse_args(int argc, char* argv[]) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc) {
            cfg.mode = argv[++i];
        } else if (arg == "--receiver-ip" && i + 1 < argc) {
            cfg.receiver_ip = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.port = std::atoi(argv[++i]);
        }
    }
    return cfg;
}

int create_udp_socket() {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::cerr << "Socket creation failed\n";
        return -1;
    }

#ifdef _WIN32
    u_long mode_nonblock = 1;
    ioctlsocket(sock, FIONBIO, &mode_nonblock);
#else
    fcntl(sock, F_SETFL, O_NONBLOCK);
#endif
    return sock;
}

bool setup_destination(const std::string& ip, int port, sockaddr_in& dest) {
    dest = {};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &dest.sin_addr) != 1) {
        std::cerr << "Invalid receiver IP: " << ip << "\n";
        return false;
    }
    return true;
}

struct MobileEvent {
    bool lost = false;
    bool burst = false;
    int extra_delay_ms = 0;
};

MobileEvent generate_mobile_event(const MobileProfile& prof,
                                  std::mt19937& rng) {
    std::uniform_real_distribution<double> prob_dist(0.0, 1.0);
    std::uniform_int_distribution<int> spike_dist(prof.spike_min_ms,
                                                  prof.spike_max_ms);
    std::uniform_int_distribution<int> burst_gap_dist(prof.burst_gap_min_ms,
                                                      prof.burst_gap_max_ms);

    MobileEvent ev;

    if (prob_dist(rng) < prof.loss_prob) {
        ev.lost = true;
    }
    if (prob_dist(rng) < prof.spike_prob) {
        ev.extra_delay_ms = spike_dist(rng);
    }
    if (prob_dist(rng) < prof.burst_prob) {
        ev.burst = true;
    }

    // store burst gap as extra_delay_ms when burst, will be used locally
    if (ev.burst && !ev.lost) {
        ev.extra_delay_ms = ev.extra_delay_ms; // keep spike if any
    }

    return ev;
}

void send_packet(int sock,
                 const sockaddr_in& dest,
                 const PacketData& pkt) {
    char buffer[sizeof(PacketData)];
    std::memcpy(buffer, &pkt, sizeof(PacketData));
    socklen_t dest_len = sizeof(dest);
    sendto(sock, buffer, sizeof(buffer), 0,
           reinterpret_cast<const sockaddr*>(&dest), dest_len);
}

int main(int argc, char* argv[]) {
    Config cfg = parse_args(argc, argv);
    bool is_mobile = (cfg.mode == "mobile");

#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
#endif

    int sock = create_udp_socket();
    if (sock < 0) {
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    sockaddr_in dest{};
    if (!setup_destination(cfg.receiver_ip, cfg.port, dest)) {
        close(sock);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    std::cout << "UDP Sender started (Ctrl+C to stop)\n";
    std::cout << "Mode: " << (is_mobile ? "MOBILE (bursts, spikes, loss)" : "Normal") << "\n";
    std::cout << "Sending to: " << cfg.receiver_ip << ":" << cfg.port << "\n\n";

    signal(SIGINT, signal_handler);

    auto program_start = std::chrono::steady_clock::now();
    auto next_send_time = std::chrono::steady_clock::now();
    int seq = 1;
    int sent_count = 0;

    std::random_device rd;
    std::mt19937 rng(rd());
    MobileProfile mobile_prof;

    while (running) {
        std::this_thread::sleep_until(next_send_time);

        MobileEvent ev;
        if (is_mobile) {
            ev = generate_mobile_event(mobile_prof, rng);
        }

        if (!ev.lost) {
            auto now = std::chrono::steady_clock::now();
            double send_time_ms =
                std::chrono::duration<double, std::milli>(now - program_start).count();

            PacketData pkt{seq, send_time_ms};
            send_packet(sock, dest, pkt);
            sent_count++;

            if (ev.burst) {
                // send one extra packet with small gap
                seq++;
                now = std::chrono::steady_clock::now();
                send_time_ms =
                    std::chrono::duration<double, std::milli>(now - program_start).count();

                PacketData burst_pkt{seq, send_time_ms};

                std::uniform_int_distribution<int> burst_gap_dist(
                    mobile_prof.burst_gap_min_ms,
                    mobile_prof.burst_gap_max_ms
                );
                int burst_gap_ms = burst_gap_dist(rng);
                std::this_thread::sleep_for(std::chrono::milliseconds(burst_gap_ms));

                send_packet(sock, dest, burst_pkt);
                sent_count++;
            }
        }

        seq++;

        if (is_mobile && ev.extra_delay_ms > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(ev.extra_delay_ms)
            );
        }

        int interval_ms =
            (is_mobile && ev.burst) ? mobile_prof.burst_interval_ms
                                    : mobile_prof.base_interval_ms;

        next_send_time += std::chrono::milliseconds(interval_ms);

        if (sent_count % 40 == 0 && sent_count > 0) {
            std::cout << "Sent packet #" << sent_count << "   \r" << std::flush;
        }
    }

    close(sock);
#ifdef _WIN32
    WSACleanup();
#endif
    std::cout << "\nStopped. Total sent: " << sent_count << std::endl;
    return 0;
}
