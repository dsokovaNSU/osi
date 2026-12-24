#include <iostream>
#include <csignal>
#include <atomic>
#include <memory>

#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <execinfo.h>
#include <cstdlib>

#include "cache/cache.h"
#include "server/thread_pool.h"
#include "server/http_handler.h"

std::atomic<bool> g_running{true};
int g_listen_fd = -1;

void signal_handler(int) {
    g_running = false;
    if (g_listen_fd != -1) shutdown(g_listen_fd, SHUT_RDWR);
}


void segfault_handler(int sig) {
    (void)sig; 
    void* array[50];
    int size = backtrace(array, 50);
    std::cerr << "Ошибка сегментирования! Backtrace:\n";
    backtrace_symbols_fd(array, size, STDERR_FILENO);
    exit(1);
}

int main() {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGSEGV, segfault_handler);
    std::signal(SIGPIPE, SIG_IGN);

    Cache cache(50, 4ULL * 1024 * 1024 * 1024); // максимум 50 записей, GC в отдельном потоке
    ThreadPool pool(8);

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(8080);

    if (bind(g_listen_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "bind failed\n"; return 1;
    }
    listen(g_listen_fd, 128);
    std::cout << "Прокси слушает :8080 (Ctrl+C для остановки)\n";

    while (g_running.load()) {
        sockaddr_in cli{}; 
        socklen_t len = sizeof(cli);
        int fd = accept(g_listen_fd, (sockaddr*)&cli, &len);// блокирующий системный вызов - цикл не холостой
        if (!g_running.load()) break;
        if (fd < 0) continue;
        pool.enqueue([fd, &cache]{ handle_client(fd, cache); });
    }

    close(g_listen_fd);
    std::cout << "Остановлен.\n";
    return 0;
}