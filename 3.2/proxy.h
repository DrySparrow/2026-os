#ifndef PROXY_H
#define PROXY_H

#include <stddef.h>

void handle_single_client(int client_fd, size_t chunk_size, int timeout_sec);

#endif
