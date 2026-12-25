#include "http_handler.h"
#include "../downloader/downloader.h"
#include "../parser/picohttpparser.h"
#include "../config.h"
#include <iostream>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <sys/socket.h>



// Надёжная отправка всего буфера (send может отправить меньше, чем запрошено)
static bool send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, data + sent, len - sent, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        sent += r;
    }
    return true;
}

bool parse_proxy_target(const std::string& raw_path,  const std::string& host_header,
                        std::string& out_host, std::string& out_path) {
    if (raw_path.rfind("http://", 0) == 0) {
        std::string rest = raw_path.substr(7);
        size_t slash = rest.find('/');
        if (slash == std::string::npos) {
            out_host = rest;
            out_path = "/";
        } else {
            out_host = rest.substr(0, slash);
            out_path = rest.substr(slash);
        }
        return true;
    }
    if (!host_header.empty()) {
        out_host = host_header;
        out_path = raw_path.empty() ? "/" : raw_path;
        return true;
    }
    return false;
}


struct ParsedRequest {
    std::string method;
    std::string path;
    std::string host;
    std::string origin_path;
};


static bool parse_and_validate_request(int client_fd,
                                       const char* buffer, size_t bytes_read,
                                       ParsedRequest& out) {
    const char* method; size_t method_len;
    const char* path;   size_t path_len;
    int minor;
    struct phr_header headers[MAX_HEADERS_COUNT];
    size_t num_headers = MAX_HEADERS_COUNT; 

    ssize_t pr = phr_parse_request(buffer, bytes_read, &method, &method_len,
                                   &path, &path_len, &minor,
                                   headers, &num_headers, -1);
    if (pr < 0) return false; 

    out.method.assign(method, method_len);
    out.path.assign(path, path_len);

    // Поддерживаем только GET (Требование 4)
    if (out.method != "GET") {
        std::string err = "HTTP/1.0 501 Not Implemented\r\n"
                          "Content-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(client_fd, err.c_str(), err.length());
        return false;
    }

    
    std::string host_header;
    for (size_t i = 0; i < num_headers; ++i) {
        std::string name(headers[i].name, headers[i].name_len);
        for (auto& c : name) c = std::tolower(c);
        if (name == "host") {
            host_header.assign(headers[i].value, headers[i].value_len);
            break;
        }
    }

    
    if (!parse_proxy_target(out.path, host_header, out.host, out.origin_path)) {
        std::string err = "HTTP/1.0 400 Bad Request\r\n"
                          "Content-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(client_fd, err.c_str(), err.length());
        return false;
    }

    return true;
}


static std::pair<CacheEntry*, bool> get_or_refresh_entry(Cache& cache,
                                                         const std::string& cache_key) {
    auto [entry, is_new] = cache.get_or_create(cache_key);

    // Если старая запись помечена uncacheable — удаляем и пересоздаём
    if (!is_new && entry->uncacheable.load()) {
        std::cerr  << "[Client] Старая запись uncacheable — удаляем и пересоздаём.\n";
        cache.release(cache_key);
        cache.remove_entry(cache_key);
        auto result = cache.get_or_create(cache_key);
        entry = result.first;
        is_new = result.second;
    }

    return {entry, is_new};
}

static bool send_headers(int client_fd, CacheEntry* entry,
                         Cache& cache, const std::string& cache_key) {
    if (entry->headers.empty()) return true;  // нет заголовков — пропускаем

    if (!send_all(client_fd, entry->headers.c_str(), entry->headers.size())) {
        std::cerr << "[Client] Отправка заголовков не удалась — клиент отвалился.\n";
        cache.release(cache_key);
        close(client_fd);
        return false;
    }
    return true;
}


static void send_cached_body(int client_fd, CacheEntry* entry) {
    if (!entry->complete_data.empty()) {
        if (!send_all(client_fd, entry->complete_data.data(), entry->complete_data.size())) {
            std::cerr << "[Client] send() тела не удался.\n";
        }
    }
}

static void stream_body_from_queue(int client_fd, CacheEntry* entry) {
    std::cerr  << "[Client] Стриминг из очереди...\n";
    size_t total_sent = 0;
    while (true) {
        auto chunk = entry->streaming_queue.pop();
        if (!chunk.has_value()) break;
        if (!send_all(client_fd, chunk->data(), chunk->size())) {
            std::cerr << "[Client] Клиент отвалился во время стриминга.\n";
            break;
        }
        total_sent += chunk->size();
    }
    std::cerr  << "[Client] Отправлено " << total_sent / 1024 / 1024
              << " МБ через стриминг.\n";
}

static void wait_and_send_cached_body(int client_fd, CacheEntry* entry) {
    std::cerr  << "[Client] Жду завершения скачивания другим потоком...\n";
    std::unique_lock<std::mutex> lock(entry->completion_mutex);
    entry->completion_cv.wait(lock, [&entry] {
        return entry->completed.load() || entry->failed.load();
    });
    lock.unlock();

    if (!entry->failed.load() && !entry->uncacheable.load()
        && !entry->complete_data.empty()) {
        if (!send_all(client_fd, entry->complete_data.data(), entry->complete_data.size())) {
            std::cerr << "[Client] send() тела не удался после ожидания.\n";
        }
        std::cerr  << "[Client] Отправлено "
                  << entry->complete_data.size() / 1024 / 1024
                  << " МБ после ожидания.\n";
    } else {
        std::cerr << "[Client] Загрузка завершилась ошибкой или uncacheable.\n";
    }
}

static void send_body(int client_fd, CacheEntry* entry, bool is_new) {
    if (entry->completed.load() && !entry->uncacheable.load() && !entry->failed.load()) {
        send_cached_body(client_fd, entry);
    } else if (is_new) {
        stream_body_from_queue(client_fd, entry);
    } else {
        wait_and_send_cached_body(client_fd, entry);
    }
}


void handle_client(int client_fd, Cache& cache) {
    char buffer[CLIENT_BUFFER_SIZE];
    ssize_t bytes_read = recv(client_fd, buffer, sizeof(buffer) - 1, 0);
    if (bytes_read <= 0) { close(client_fd); return; }
    buffer[bytes_read] = '\0';

    ParsedRequest req;
    if (!parse_and_validate_request(client_fd, buffer, bytes_read, req)) {
        close(client_fd);
        return;
    }

    std::string cache_key = "http://" + req.host + req.origin_path;
    std::cerr  << "[Client] Запрос: " << cache_key << "\n";

    auto [entry, is_new] = get_or_refresh_entry(cache, cache_key);

    if (is_new) {
        std::cerr  << "[Client] CACHE MISS — запускаю отдельный поток-загрузчик.\n";
        Downloader::start_async(cache, entry, req.host, req.origin_path);
    } else {
        std::cerr  << "[Client] Подключаюсь к существующей записи (reader_count="
                  << entry->reader_count.load() << ").\n";
    }

    if (!entry->completed.load() && !entry->failed.load()) {
        entry->wait_for_headers();
    }

    if (!send_headers(client_fd, entry, cache, cache_key)) {
        return; 
    }
    send_body(client_fd, entry, is_new);

    cache.release(cache_key);
    close(client_fd);
}