#include "cache.h"
#include <chrono>
#include <iostream>

Cache::Cache(size_t max_entries, size_t max_total_bytes)
    : max_entries_(max_entries), max_total_bytes_(max_total_bytes) {
    gc_thread_ = std::thread(&Cache::gc_worker, this);
}

Cache::~Cache() {
    is_running_ = false;
    gc_cv_.notify_one();
    if (gc_thread_.joinable()) gc_thread_.join();
}

void Cache::gc_worker() {
    while (is_running_.load()) {
        {
            std::unique_lock<std::mutex> lock(gc_mutex_);
            gc_cv_.wait_for(lock, std::chrono::seconds(1), [this] { return !is_running_.load(); });
        }
        if (!is_running_.load()) break;

        std::lock_guard<std::mutex> cache_lock(cache_mutex_);
        evict_oldest_locked();
    }
}

void Cache::evict_oldest_locked() {
    while (!lru_list_.empty()) {
        bool over_count = (lru_list_.size() > max_entries_);
        bool over_bytes = (current_total_bytes_ > max_total_bytes_);
        if (!over_count && !over_bytes) break;

        CacheEntry* oldest = lru_list_.back();
        if (oldest->reader_count.load() == 0) {
            current_total_bytes_ -= oldest->complete_data.size();
            lru_list_.pop_back();
            map_.erase(oldest->url);
            std::cerr << "[GC] Удалена запись: " << oldest->url  << " (освободилось " 
                      << oldest->complete_data.size() / 1024 / 1024 << " МБ)\n";
        } else {
            break;
        }
    }
}


std::pair<CacheEntry*, bool> Cache::get_or_create(const std::string& key) {
    std::lock_guard<std::mutex> lock(cache_mutex_);

    auto it = map_.find(key);
    if (it != map_.end()) {
        CacheEntry* entry = it->second.get();
        lru_list_.erase(entry->lru_pos);
        lru_list_.push_front(entry);
        entry->lru_pos = lru_list_.begin();
        entry->reader_count++;
        return {entry, false}; 
    }

    evict_oldest_locked();

    auto entry = std::make_unique<CacheEntry>();
    entry->url = key;
    lru_list_.push_front(entry.get());
    entry->lru_pos = lru_list_.begin();
    entry->reader_count = 1;

    CacheEntry* raw = entry.get();
    map_[key] = std::move(entry);
    return {raw, true}; 
}

void Cache::release(const std::string& key) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = map_.find(key);
    if (it != map_.end()) {
        it->second->reader_count--;
    }
}


void Cache::remove_entry(const std::string& key) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = map_.find(key);
    if (it == map_.end()) return;
    CacheEntry* entry = it->second.get();
    if (entry->reader_count.load() > 0){
         return;
    }
    
    current_total_bytes_ -= entry->complete_data.size();
    lru_list_.erase(entry->lru_pos);
    map_.erase(it);
}

void Cache::add_bytes(size_t bytes) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    current_total_bytes_ += bytes;
}