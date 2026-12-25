#pragma once
#include "../cache/cache.h"
#include <string>

class Downloader {
public:
  static void start_async(Cache &cache, CacheEntry *entry,
                          const std::string &host, const std::string &path);

private:
  static void run(Cache &cache, CacheEntry *entry, const std::string &host,
                  const std::string &path);
};