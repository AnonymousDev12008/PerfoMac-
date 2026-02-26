#include <iostream>
#include <iomanip>
#include <chrono>
#include <thread>
#include <deque>
#include <cstring>
#include <atomic>
#include <cmath>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

// Link with -lws2_32 when using g++ (no pragma for MinGW)

struct PacketData {
    int seq;
    double send_time_ms;  // matches sender; not used in jitter calc yet
};

class JitterBuffer {
private:
    std::deque<PacketData> buffer;

    // jitter estimation (receiver-side, inter-arrival based)
    double avg_jitter_ms = 0.0;
    double last_arrival_ms = -1.0;

    // adaptive playout delay
    double target_delay_ms = 60.0;   // starting playout delay
    double min_delay_ms    = 30.0;   // minimum buffer delay
    double max_delay_ms    = 250.0;  // cap latency to avoid runaway

    // stats for buffer behaviour (for potential future use)
    uint64_t late_or_empty_plays = 0;

    int buffer_size() const { return static_cast<int>(buffer.size()); }

public:
    void enqueue(const PacketData& pd, double now_ms) {
        // Update jitter estimate based on inter-arrival at receiver
        if (last_arrival_ms >= 0.0) {
            double ia = now_ms - last_arrival_ms;     // inter-arrival time
            double deviation = ia - 20.0;             // expected spacing ~20ms
            avg_jitter_ms = 0.9 * avg_jitter_ms + 0.1 * std::abs(deviation);
        }
        last_arrival_ms = now_ms;
        buffer.push_back(pd);

        // Update dynamic target delay:
        // simple strategy: keep delay proportional to jitter with clamp
        double desired = std::max(min_delay_ms,
                                  std::min(max_delay_ms, avg_jitter_ms * 3.0 + 20.0));
        // Smooth adaptation to avoid jumps
        target_delay_ms = 0.9 * target_delay_ms + 0.1 * desired;
    }

    // Called by playout thread at fixed interval
    bool playNext() {
        if (buffer.empty()) {
            ++late_or_empty_plays;
            return false;
        }
        buffer.pop_front();
        return true;
    }

    void printStatus() {
        std::cout << "Buffer: " << buffer_size()
                  << " | Jitter: " << std::fixed << std::setprecision(1)
                  << avg_jitter_ms << " ms"
                  << " | Target delay: " << std::fixed << std::setprecision(1)
                  << target_delay_ms << " ms"
                  << "\n";
    }
};

std::atomic<uint64_t> packets{0}, drops{0}, played{0};
std::atomic<uint64_t> last_display_us{0};
JitterBuffer jb;
std::atomic<bool> running{true};

// Pin a thread to a specific core (0-based index)
void pin_thread_to_core(std::thread& th, int core_index) {
    HANDLE hThread = (HANDLE)th.native_handle();
    DWORD_PTR mask = 1ull << core_index;
    DWORD_PTR res = SetThreadAffinityMask(hThread, mask);
    if (res == 0) {
        std::cerr << "SetThreadAffinityMask failed for core " << core_index
                  << ", error: " << GetLastError() << "\n";
    } else {
        std::cout << "[INFO] Playout thread pinned to core " << core_index << "\n";
    }
}

void display_thread() {
    // initialize last_display_us
    auto now0 = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
    last_display_us.store(now0);

    while (running.load()) {
        auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count();

        uint64_t prev_us = last_display_us.exchange(now_us);
        uint64_t delta_us = now_us - prev_us;
        uint64_t pkt_count = packets.load();
        static uint64_t last_pkt_count = 0;

        uint64_t pkt_delta = pkt_count - last_pkt_count;
        last_pkt_count = pkt_count;

        double pps = (delta_us > 0)
            ? (static_cast<double>(pkt_delta) * 1e6 / delta_us)
            : 0.0;

        std::cout << "\033[2J\033[H\033[32m=== PerfoMac++ Live Stats ===\033[0m\n";
        std::cout << "PPS: \033[1;36m"
                  << std::fixed << std::setprecision(1) << pps
                  << "\033[0m\n";
        std::cout << "Packets: \033[1;32m" << pkt_count
                  << "\033[0m | Played: \033[1;32m" << played.load()
                  << "\033[0m | Drops: \033[1;31m" << drops.load()
                  << "\033[0m\n";

        jb.printStatus();

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

// Playout thread: consumes from jitter buffer at fixed 20ms interval
void playout_thread() {
    const int playout_interval_ms = 20;
    auto next_play = std::chrono::steady_clock::now();

    while (running.load()) {
        std::this_thread::sleep_until(next_play);

        if (jb.playNext()) {
            ++played;
        } else {
            ++drops; // count as playout underflow/drop
        }

        next_play += std::chrono::milliseconds(playout_interval_ms);
    }
}

int main() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2,2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        std::cerr << "socket() failed\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(12345); // match sender

    if (bind(sock, (sockaddr*)&server_addr, sizeof(server_addr)) == SOCKET_ERROR) {
        std::cerr << "bind() failed, error: " << WSAGetLastError() << "\n";
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    // Non-blocking recv
    u_long nonblock = 1;
    ioctlsocket(sock, FIONBIO, &nonblock);

    std::cout << "Receiver listening on UDP port 12345\n";

    std::thread display(display_thread);
    std::thread playout(playout_thread);

    // Pin playout thread to a chosen core 
    //pin_thread_to_core(playout, 6);

    char buffer[1024];
    sockaddr_in client_addr{};
    int addr_len = sizeof(client_addr);
    auto start_time = std::chrono::steady_clock::now();

    while (true) {
        int bytes = recvfrom(sock, buffer, sizeof(buffer), 0,
                             (sockaddr*)&client_addr, &addr_len);

        if (bytes == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::cerr << "recvfrom error: " << err << "\n";
            continue;
        }

        auto now = std::chrono::steady_clock::now();
        double now_ms = std::chrono::duration<double, std::milli>(
                            now - start_time
                        ).count();

        if (bytes >= (int)sizeof(PacketData)) {
            PacketData pd{};
            std::memcpy(&pd, buffer, sizeof(pd));

            jb.enqueue(pd, now_ms);
            ++packets;
        } else {
            ++drops;
        }
    }

    // not reached in current design, but kept for completeness
    running.store(false);
    playout.join();
    display.join();

    closesocket(sock);
    WSACleanup();
    return 0;
}
