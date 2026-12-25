#pragma once
#include "../cache/cache.h"
#include <string>

void handle_client(int client_fd, Cache &cache);

bool parse_proxy_target(const std::string &raw_path,
                        const std::string &host_header, std::string &out_host,
                        std::string &out_path);