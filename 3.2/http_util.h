#ifndef HTTP_UTIL_H
#define HTTP_UTIL_H

#include <stddef.h>

typedef struct {
    char method[16];
    char target[2048];
    char version[16];
    char host[256];
    int port;
    char path[2048];
    char raw_headers[8192];
} parsed_request_t;

int parse_http_request(const char *buf, size_t len, parsed_request_t *out);
size_t build_http10_request(const parsed_request_t *req, char *dst, size_t dst_cap);
int parse_status_code(const char *status_line);
void rewrite_response_headers(const char *raw_headers, char *out, size_t out_cap);

#endif
