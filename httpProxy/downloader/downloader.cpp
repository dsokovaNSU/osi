#include "downloader.h"
#include "../parser/picohttpparser.h"
#include "../config.h"
#include <iostream>
#include <thread>
#include <cstring>
#include <vector>
#include <cctype>
#include <cerrno>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>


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

static int connect_to_origin(const std::string& host, int port) {
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    std::string port_str = std::to_string(port);
    int ret = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (ret != 0) {
        std::cerr << "[Downloader] DNS ошибка для " << host << ": "
                  << gai_strerror(ret) << "\n";
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { 
        freeaddrinfo(res); return -1; 
    }

    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        close(fd);
        freeaddrinfo(res); return -1;
    }
    freeaddrinfo(res);
    return fd;
}

static bool read_exact(int fd, char* buf, size_t n) {
    size_t total = 0;
    while (total < n) {
        ssize_t r = recv(fd, buf + total, n - total, 0);
        if (r <= 0) return false;
        total += r;
    }
    return true;
}

// chunked encoding
static bool read_line(int fd, std::string& out) {
    out.clear();
    char c;
    while (true) {
        ssize_t r = recv(fd, &c, 1, 0);
        if (r <= 0) {return false;}
        if (c == '\n') {
            if (!out.empty() && out.back() == '\r') out.pop_back();
            return true;
        }
        out.push_back(c);
    }
}

static long read_chunked_body(int fd, CacheEntry* entry, size_t& total_out) {
    total_out = 0;
    while (true) {
        std::string size_line;
        if (!read_line(fd, size_line)) {
            std::cerr << "[Downloader] Ошибка чтения chunk size\n";
            return -1;
        }
        size_t semicolon = size_line.find(';');
        if (semicolon != std::string::npos) {
             size_line = size_line.substr(0, semicolon);
        }
        long chunk_size = std::strtol(size_line.c_str(), nullptr, 16);
        if (chunk_size < 0) {
            std::cerr << "[Downloader] Некорректный chunk size: " << size_line << "\n";
            return -1;
        }
        if (chunk_size == 0) {
            std::string trailer;
            read_line(fd, trailer); 
            return 0;
        }

       
        std::vector<char> data(chunk_size);
        if (!read_exact(fd, data.data(), chunk_size)) {
            std::cerr << "[Downloader] Ошибка чтения chunk data\n";
            return -1;
        }

        char crlf[2];
        if (!read_exact(fd, crlf, 2)) {return -1;}

        entry->streaming_queue.push(data);
        entry->complete_data.insert(entry->complete_data.end(),data.begin(), data.end());
        total_out += chunk_size;
    }
}

static long safe_stol(const std::string& s, long def) {
    try { return std::stol(s); } catch (...) { return def; }
}

void Downloader::start_async(Cache& cache, CacheEntry* entry, const std::string& host, const std::string& path) {
    entry->reader_count++;
    std::thread(run, std::ref(cache), entry, host, path).detach();
}



static void handle_error(Cache& cache, CacheEntry* entry, int origin_fd) {
    entry->failed = true;
    entry->headers = "HTTP/1.0 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    entry->headers_ready = true;
    entry->headers_cv.notify_all();
    entry->streaming_queue.finish();
    {
        std::lock_guard<std::mutex> lock(entry->completion_mutex);
        entry->completed = true;
    }
    entry->completion_cv.notify_all();
    if (origin_fd >= 0) close(origin_fd);
    cache.release(entry->url);
}


static void send_request(int fd, const std::string& host, const std::string& path) {
    std::string req = "GET " + path + " HTTP/1.0\r\n"
                      "Host: " + host + "\r\n"
                      "User-Agent: StudyProxy/1.0\r\n"
                      "Connection: close\r\n\r\n";
    send_all(fd, req.c_str(), req.length());
}

static bool read_headers(int fd, std::vector<char>& header_buf) {
    header_buf.reserve(HEADER_BUFFER_SIZE);
    char tmp[1];
    while (true) {
        ssize_t r = recv(fd, tmp, 1, 0);
        if (r <= 0) return false;  
        header_buf.push_back(tmp[0]);
        size_t n = header_buf.size();
        if (n >= 4 && header_buf[n-4]=='\r' && header_buf[n-3]=='\n' &&
                     header_buf[n-2]=='\r' && header_buf[n-1]=='\n') {
            return true; 
        }
    }
}


struct ParsedHeaders {
    long content_length = -1;
    bool is_chunked = false;
    std::string content_type = "application/octet-stream";
};


static ParsedHeaders extract_headers(struct phr_header* h, size_t num_h) {
    ParsedHeaders result;
    for (size_t i = 0; i < num_h; ++i) {
        std::string name(h[i].name, h[i].name_len);
        std::string value(h[i].value, h[i].value_len);
        for (auto& c : name) c = std::tolower(c);
        if (name == "content-length") {
            result.content_length = safe_stol(value, -1);
        } else if (name == "content-type") {
            result.content_type = value;
        } else if (name == "transfer-encoding") {
            for (auto& c : value) c = std::tolower(c);
            if (value.find("chunked") != std::string::npos) {
                result.is_chunked = true;
            }
        }
    }
    return result;
}


static void handle_non_200(Cache& cache, CacheEntry* entry, int origin_fd,
                           int status_code, const char* status, size_t msg_len,
                           const std::string& content_type) {
    entry->headers = "HTTP/1.0 " + std::to_string(status_code) + " "
                     + std::string(status ? status : "", 0, msg_len) + "\r\n"
                     "Content-Type: " + content_type + "\r\n"
                     "Connection: close\r\n\r\n";
    entry->headers_ready = true;
    entry->headers_cv.notify_all();

    char buf[CHUNK_SIZE];
    while (true) {
        ssize_t r = recv(origin_fd, buf, sizeof(buf), 0);
        if (r <= 0) break;
        entry->streaming_queue.push(std::vector<char>(buf, buf + r));
    }

    entry->streaming_queue.finish();
    {
        std::lock_guard<std::mutex> lock(entry->completion_mutex);
        entry->completed = true;
    }
    entry->completion_cv.notify_all();
    close(origin_fd);
    cache.release(entry->url);
}


static void handle_uncacheable(Cache& cache, CacheEntry* entry, int origin_fd,
                               long content_length, const std::string& content_type) {
    std::cerr  << "[Downloader] Файл " << content_length / 1024 / 1024
              << " МБ больше лимита (" << MAX_CACHEABLE_SIZE / 1024 / 1024
              << " МБ). НЕ кэшируем, только стримим.\n";

    std::string out_headers = "HTTP/1.0 200 OK\r\n"
                              "Content-Type: " + content_type + "\r\n"
                              "Content-Length: " + std::to_string(content_length) + "\r\n"
                              "Connection: close\r\n\r\n";
    entry->headers = out_headers;
    entry->headers_ready = true;
    entry->headers_cv.notify_all();

    long remaining = content_length;
    char buf[CHUNK_SIZE];
    size_t total_streamed = 0;

    while (remaining > 0) {
        size_t to_read = (remaining < (long)CHUNK_SIZE) ? (size_t)remaining : CHUNK_SIZE;
        ssize_t r = recv(origin_fd, buf, to_read, 0);
        if (r <= 0) break;
        entry->streaming_queue.push(std::vector<char>(buf, buf + r));
        total_streamed += r;
        remaining -= r;
    }

    close(origin_fd);
    entry->streaming_queue.finish();
    entry->uncacheable = true;
    {
        std::lock_guard<std::mutex> lock(entry->completion_mutex);
        entry->completed = true;
    }
    entry->completion_cv.notify_all();

    std::cerr  << "[Downloader] Стриминг завершён ("
              << total_streamed / 1024 / 1024 << " МБ), НЕ закэшировано.\n";
    cache.release(entry->url);
}

static void handle_chunked(Cache& cache, CacheEntry* entry, int origin_fd,
                           const std::string& content_type) {
    std::cerr  << "[Downloader] Chunked encoding — декодирую...\n";
    size_t total = 0;
    long rc = read_chunked_body(origin_fd, entry, total);
    close(origin_fd);

    if (rc < 0) {
        entry->failed = true;
        entry->headers = "HTTP/1.0 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    } else {
        entry->headers = "HTTP/1.0 200 OK\r\n"
                         "Content-Type: " + content_type + "\r\n"
                         "Content-Length: " + std::to_string(total) + "\r\n"
                         "Connection: close\r\n\r\n";
    }
    entry->headers_ready = true;
    entry->headers_cv.notify_all();
    entry->streaming_queue.finish();
    {
        std::lock_guard<std::mutex> lock(entry->completion_mutex);
        entry->completed = true;
    }
    entry->completion_cv.notify_all();
    std::cerr  << "[Downloader] Chunked декодировано, " << total << " байт.\n";
    cache.release(entry->url);
}

static void handle_normal(Cache& cache, CacheEntry* entry, int origin_fd,
                          long content_length, const std::string& content_type) {
    std::string out_headers = "HTTP/1.0 200 OK\r\n"
                              "Content-Type: " + content_type + "\r\n";
    if (content_length >= 0) {
        out_headers += "Content-Length: " + std::to_string(content_length) + "\r\n";
    }
    out_headers += "Connection: close\r\n\r\n";

    entry->headers = out_headers;
    entry->headers_ready = true;
    entry->headers_cv.notify_all();
    std::cerr  << "[Downloader] Заголовки готовы, начинаю стриминг тела.\n";

    long remaining = content_length;
    char buf[CHUNK_SIZE];
    size_t total_downloaded = 0;

    while (true) {
        size_t to_read = CHUNK_SIZE;
        if (remaining >= 0) {
            if (remaining == 0) break;
            if ((long)to_read > remaining) to_read = (size_t)remaining;
        }
        ssize_t r = recv(origin_fd, buf, to_read, 0);
        if (r <= 0) break;

        std::vector<char> chunk(buf, buf + r);
        entry->streaming_queue.push(chunk);
        entry->complete_data.insert(entry->complete_data.end(),
                                    chunk.begin(), chunk.end());
        cache.add_bytes(r);
        total_downloaded += r;
        if (remaining >= 0) remaining -= r;
    }

    close(origin_fd);
    entry->streaming_queue.finish();
    {
        std::lock_guard<std::mutex> lock(entry->completion_mutex);
        entry->completed = true;
    }
    entry->completion_cv.notify_all();
    std::cerr  << "[Downloader] Скачивание завершено ("
              << total_downloaded << " байт).\n";
    cache.release(entry->url);
}

void Downloader::run(Cache& cache, CacheEntry* entry,
    const std::string& host, const std::string& path) {
    std::cerr  << "[Downloader] Поток начал скачивание: http://" << host << path << "\n";

    
    int origin_fd = connect_to_origin(host, DEFAULT_ORIGIN_PORT);
    if (origin_fd < 0) {
        handle_error(cache, entry, -1);  
        return;
    }

    send_request(origin_fd, host, path);

    
    std::vector<char> header_buf;
    if (!read_headers(origin_fd, header_buf)) {
        handle_error(cache, entry, origin_fd);
        return;
    }

    const char* status = nullptr;
    int minor = 0, status_code = 0;
    struct phr_header h[MAX_HEADERS_COUNT];
    size_t num_h = MAX_HEADERS_COUNT;
    size_t msg_len = 0;
    ssize_t parsed = phr_parse_response(header_buf.data(), header_buf.size(),&minor, &status_code, &status,
                        &msg_len, h, &num_h, 0);
    if (parsed < 0) {
        handle_error(cache, entry, origin_fd);
        return;
    }


    ParsedHeaders ph = extract_headers(h, num_h);
    std::cerr  << "[Downloader] Статус: " << status_code << ", CL: " << ph.content_length  << ", chunked: " << (ph.is_chunked ? "yes" : "no") << "\n";

   
    if (status_code != 200) {
    // ошибка от сервера 
        handle_non_200(cache, entry, origin_fd, status_code, status, msg_len, ph.content_type);
    } else if (ph.content_length > (long)MAX_CACHEABLE_SIZE) {
    //файл больше 1 ГБ 
        handle_uncacheable(cache, entry, origin_fd, ph.content_length, ph.content_type);
    } else if (ph.is_chunked) {
    // chunked encoding 
        handle_chunked(cache, entry, origin_fd, ph.content_type);
    } else {
    //обычный случай 
        handle_normal(cache, entry, origin_fd, ph.content_length, ph.content_type);
    }
}
