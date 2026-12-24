#define _POSIX_C_SOURCE 200809L
#include "http_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DEFAULT_HTTP_PORT = 80,
    MAX_PORT_VALUE = 65535,
    LINE_BUF_CAP = 8192
};

static int starts_with_ci(const char *s, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return 0;
        }
        ++s;
        ++prefix;
    }
    return 1;
}

static void trim_cr_lf(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

static int parse_host_port(const char *authority, char *host_out, size_t host_cap, int *port_out) {
    const char *colon = strchr(authority, ':');
    size_t host_len = colon ? (size_t)(colon - authority) : strlen(authority);
    if (host_len == 0 || host_len >= host_cap) {
        return -1;
    }
    memcpy(host_out, authority, host_len);
    host_out[host_len] = '\0';

    if (colon) {
        char *end = NULL;
        long port = strtol(colon + 1, &end, 10);
        if (end == colon + 1 || *end != '\0' || port <= 0 || port > MAX_PORT_VALUE) {
            return -1;
        }
        *port_out = (int)port;
    } else {
        *port_out = DEFAULT_HTTP_PORT;
    }
    return 0;
}

static int parse_request_target(const char *target, parsed_request_t *out) {
    const char *scheme = strstr(target, "://");
    if (scheme) {
        const char *auth = scheme + 3;
        const char *slash = strchr(auth, '/');
        char authority[sizeof(out->host) + 16];
        size_t auth_len = slash ? (size_t)(slash - auth) : strlen(auth);
        if (auth_len == 0 || auth_len >= sizeof(authority)) {
            return -1;
        }
        memcpy(authority, auth, auth_len);
        authority[auth_len] = '\0';

        if (parse_host_port(authority, out->host, sizeof(out->host), &out->port) < 0) {
            return -1;
        }
        snprintf(out->path, sizeof(out->path), "%s", slash ? slash : "/");
        return 0;
    }

    snprintf(out->path, sizeof(out->path), "%s", target[0] ? target : "/");
    return 0;
}

int parse_http_request(const char *buf, size_t len, parsed_request_t *out) {
    if (!buf || len == 0 || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->port = DEFAULT_HTTP_PORT;
    snprintf(out->path, sizeof(out->path), "/");

    size_t copy_len = len < sizeof(out->raw_headers) - 1 ? len : sizeof(out->raw_headers) - 1;
    char *copy = malloc(copy_len + 1);
    if (!copy) {
        return -1;
    }
    memcpy(copy, buf, copy_len);
    copy[copy_len] = '\0';

    char *saveptr = NULL;
    char *line = strtok_r(copy, "\n", &saveptr);
    if (!line) {
        free(copy);
        return -1;
    }
    trim_cr_lf(line);

    char *method = strtok_r(line, " ", &saveptr);
    char *target = strtok_r(NULL, " ", &saveptr);
    char *version = strtok_r(NULL, " ", &saveptr);
    if (!method || !target) {
        free(copy);
        return -1;
    }

    snprintf(out->method, sizeof(out->method), "%s", method);
    snprintf(out->target, sizeof(out->target), "%s", target);
    snprintf(out->version, sizeof(out->version), "%s", version ? version : "HTTP/1.0");

    if (parse_request_target(target, out) < 0) {
        free(copy);
        return -1;
    }

    size_t hdr_used = 0;
    char *hdr_line = NULL;
    while ((hdr_line = strtok_r(NULL, "\n", &saveptr)) != NULL) {
        trim_cr_lf(hdr_line);
        if (hdr_line[0] == '\0') {
            break;
        }
        if (starts_with_ci(hdr_line, "Host:")) {
            const char *val = hdr_line + 5;
            while (*val == ' ' || *val == '\t') {
                ++val;
            }
            if (out->host[0] == '\0') {
                parse_host_port(val, out->host, sizeof(out->host), &out->port);
            }
            continue;
        }
        if (starts_with_ci(hdr_line, "Connection:") ||
            starts_with_ci(hdr_line, "Proxy-Connection:") ||
            starts_with_ci(hdr_line, "Keep-Alive:")) {
            continue;
        }
        int n = snprintf(out->raw_headers + hdr_used, sizeof(out->raw_headers) - hdr_used,
                         "%s\r\n", hdr_line);
        if (n < 0 || (size_t)n >= sizeof(out->raw_headers) - hdr_used) {
            break;
        }
        hdr_used += (size_t)n;
    }

    free(copy);
    return out->host[0] != '\0' ? 0 : -1;
}

size_t build_http10_request(const parsed_request_t *req, char *dst, size_t dst_cap) {
    if (!req || !dst || dst_cap == 0) {
        return 0;
    }
    int n = snprintf(dst, dst_cap,
                     "%s %s HTTP/1.0\r\n"
                     "Host: %s\r\n"
                     "Connection: close\r\n"
                     "%s\r\n",
                     req->method, req->path, req->host, req->raw_headers);
    if (n < 0) {
        dst[0] = '\0';
        return 0;
    }
    size_t used = (size_t)n;
    return used < dst_cap ? used : dst_cap - 1;
}

int parse_status_code(const char *status_line) {
    if (!status_line) {
        return 200;
    }
    const char *sp = strchr(status_line, ' ');
    if (!sp) {
        return 200;
    }
    while (*sp == ' ') {
        ++sp;
    }
    int code = atoi(sp);
    return code > 0 ? code : 200;
}

static int is_hop_by_hop_header(const char *line) {
    static const char *const HOP_HEADERS[] = {
        "Connection:",
        "Proxy-Connection:",
        "Keep-Alive:",
        "Transfer-Encoding:",
        "TE:",
        "Trailer:",
        "Upgrade:"
    };
    for (size_t i = 0; i < sizeof(HOP_HEADERS) / sizeof(HOP_HEADERS[0]); ++i) {
        if (starts_with_ci(line, HOP_HEADERS[i])) {
            return 1;
        }
    }
    return 0;
}

void rewrite_response_headers(const char *raw_headers, char *out, size_t out_cap) {
    if (!out || out_cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!raw_headers) {
        snprintf(out, out_cap, "Connection: close\r\n\r\n");
        return;
    }

    size_t copy_len = strlen(raw_headers);
    char *copy = malloc(copy_len + 1);
    if (!copy) {
        snprintf(out, out_cap, "Connection: close\r\n\r\n");
        return;
    }
    memcpy(copy, raw_headers, copy_len + 1);

    size_t used = 0;
    char *saveptr = NULL;
    char *line = strtok_r(copy, "\n", &saveptr);
    while (line) {
        trim_cr_lf(line);
        if (line[0] != '\0' && !is_hop_by_hop_header(line)) {
            int n = snprintf(out + used, out_cap - used, "%s\r\n", line);
            if (n < 0 || (size_t)n >= out_cap - used) {
                break;
            }
            used += (size_t)n;
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }
    free(copy);

    snprintf(out + used, out_cap - used, "Connection: close\r\n\r\n");
}
