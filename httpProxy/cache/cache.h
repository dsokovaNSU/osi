#pragma once
#include <string>
#include <vector>
#include <unordered_map>
#include <list>
#include <mutex>
#include <atomic>
#include <thread>
#include <condition_variable>
#include "thread_safe_queue.h"

struct CacheEntry {
    std::string url;
    ThreadSafeQueue<std::vector<char>> streaming_queue;
    std::vector<char> complete_data;
    std::string headers;
    std::atomic<bool> headers_ready{false};
    std::mutex headers_mutex;
    std::condition_variable headers_cv;
    std::mutex completion_mutex;
    std::condition_variable completion_cv;
    std::atomic<bool> is_stream_owner{false};
    std::atomic<bool> completed{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> uncacheable{false};
    std::atomic<int> reader_count{0};
    std::list<CacheEntry*>::iterator lru_pos;

    void wait_for_headers() {
        std::unique_lock<std::mutex> lock(headers_mutex);
        headers_cv.wait(lock, [this] {
            return headers_ready.load() || completed.load() || failed.load();
        });
    }
};

class Cache {
private:
    std::unordered_map<std::string, std::unique_ptr<CacheEntry>> map_;
    std::list<CacheEntry*> lru_list_;
    mutable std::mutex cache_mutex_;
    size_t max_entries_;
    size_t max_total_bytes_;
    size_t current_total_bytes_ = 0;

    std::thread gc_thread_;
    std::atomic<bool> is_running_{true};
    std::mutex gc_mutex_;
    std::condition_variable gc_cv_;

    void gc_worker();
    void evict_oldest_locked();

public:
    // Конструктор без дефолтных значений — они задаются в main.cpp
    explicit Cache(size_t max_entries, size_t max_total_bytes);
    ~Cache();

    std::pair<CacheEntry*, bool> get_or_create(const std::string& key);
    void release(const std::string& key);
    void remove_entry(const std::string& key);
    size_t size();
    size_t current_bytes() const;
    void add_bytes(size_t bytes);
};