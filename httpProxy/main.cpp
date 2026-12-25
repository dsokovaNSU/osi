#include <iostream>
#include <csignal>
#include <atomic>
#include <memory>
#include <string>
#include <cstring>
#include <thread>
#include <chrono>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <arpa/inet.h>
#include "cache/cache.h"
#include "server/thread_pool.h"
#include "server/http_handler.h"
#include "config.h"

std::atomic<bool> g_running{true};
int g_listen_fd = -1;

void signal_handler(int) {
    g_running = false;
    if (g_listen_fd != -1) shutdown(g_listen_fd, SHUT_RDWR);
}

void print_usage(const char* program) {
    std::cerr << "Использование: " << program << " [ПАРАМЕТРЫ]\n"
              << "Параметры:\n"
              << "  --port PORT        Порт для прослушивания (по умолчанию: " << DEFAULT_PORT << ")\n"
              << "  --cache-entries N  Макс. количество записей в кэше (по умолчанию: " << DEFAULT_CACHE_ENTRIES << ")\n"
              << "  --cache-bytes N    Макс. размер кэша в байтах (по умолчанию: " << DEFAULT_CACHE_BYTES << ")\n"
              << "  --threads N        Размер пула потоков (по умолчанию: " << THREAD_POOL_SIZE << ")\n"
              << "  --help             Показать эту справку\n";
}

struct Config {
    int port = DEFAULT_PORT;
    size_t cache_entries = DEFAULT_CACHE_ENTRIES;
    size_t cache_bytes = DEFAULT_CACHE_BYTES;
    size_t threads = THREAD_POOL_SIZE;
};

Config parse_args(int argc, char* argv[]) {
    Config config;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help") {
            print_usage(argv[0]);
            exit(0);
        } else if (arg == "--port" && i + 1 < argc) {
            config.port = std::stoi(argv[++i]);
        } else if (arg == "--cache-entries" && i + 1 < argc) {
            config.cache_entries = std::stoul(argv[++i]);
        } else if (arg == "--cache-bytes" && i + 1 < argc) {
            config.cache_bytes = std::stoull(argv[++i]);
        } else if (arg == "--threads" && i + 1 < argc) {
            config.threads = std::stoul(argv[++i]);
        } else {
            std::cerr << "Неизвестный параметр: " << arg << "\n";
            print_usage(argv[0]);
            exit(1);
        }
    }
    return config;
}

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    Config config = parse_args(argc, argv);

    Cache cache(config.cache_entries, config.cache_bytes);
    ThreadPool pool(config.threads);

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        std::cerr << "Ошибка создания сокета\n";
        return 1;
    }

    int opt = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(config.port);

    if (bind(g_listen_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "Ошибка bind на порту " << config.port << "\n";
        close(g_listen_fd);
        return 1;
    }

    if (listen(g_listen_fd, LISTEN_BACKLOG) < 0) {
        std::cerr << "Ошибка listen\n";
        close(g_listen_fd);
        return 1;
    }

    std::cerr << "Прокси слушает порт " << config.port
              << " (Ctrl+C для остановки)\n";

    while (g_running.load()) {
        sockaddr_in cli{};
        socklen_t len = sizeof(cli);
        int fd = accept(g_listen_fd, (sockaddr*)&cli, &len);
        
        if (!g_running.load()) break;
        
        if (fd < 0) {
            if (errno == EINTR) continue;
            std::cerr << "Ошибка accept: " << strerror(errno) << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        pool.enqueue([fd, &cache] { handle_client(fd, cache); });
    }

    close(g_listen_fd);
    std::cerr << "Сервер остановлен\n";
    return 0;
}