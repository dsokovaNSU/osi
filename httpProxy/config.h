#pragma once

constexpr int DEFAULT_PORT = 8080;
constexpr int DEFAULT_ORIGIN_PORT = 80;
constexpr int LISTEN_BACKLOG = 128;

constexpr size_t THREAD_POOL_SIZE = 8;

constexpr size_t CLIENT_BUFFER_SIZE = 8192;      
constexpr size_t HEADER_BUFFER_SIZE = 8192;      
constexpr size_t MAX_HEADERS_COUNT = 100;        


constexpr size_t DEFAULT_CACHE_ENTRIES = 50;     
constexpr size_t DEFAULT_CACHE_BYTES = 4ULL * 1024 * 1024 * 1024; 


constexpr size_t CHUNK_SIZE = 64 * 1024;
constexpr size_t MAX_CACHEABLE_SIZE = 1024 * 1024 * 1024; 

