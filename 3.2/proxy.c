#define _POSIX_C_SOURCE 200809L
#include "proxy.h"
#include "http_util.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

enum {
    PORT_STR_CAP = 16,
    ERROR_BODY_CAP = 256,
    ERROR_HDR_CAP = 512,
    MAX_CLIENT_HDR_BYTES = 65536,
    MAX_RESPONSE_HDR_BYTES = 131072,
    UPSTREAM_REQ_BUF_SIZE = 16384,
    STATUS_LINE_CAP = 512,
    RAW_HEADERS_CAP = 8192,
    REWRITTEN_HEADERS_CAP = 8192,
    OUT_HDR_CAP = 16384
};

static void set_socket_timeout(int fd, int seconds) {
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int connect_upstream(const char *host, int port, int timeout_sec) {
    char port_str[PORT_STR_CAP];
    snprintf(port_str, sizeof(port_str), "%d", port);	//переводим int port в строку

    struct addrinfo hints;		//задаём IPv4 TCP
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {	//DNS запрос аполняет связный список res
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            continue;
        }
        set_socket_timeout(fd, timeout_sec);
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
            break;		//при успехе оставляет открытый fd
        }
        close(fd);		//при неудаче закрывает его
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static void send_error_response(int fd, int code, const char *msg) {
    char body[ERROR_BODY_CAP];
    int blen = snprintf(body, sizeof(body), "%d %s\r\n", code, msg);
    char hdr[ERROR_HDR_CAP];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.0 %d %s\r\n"
                        "Content-Type: text/plain\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n\r\n",
                        code, msg, blen);
    send_all(fd, hdr, (size_t)hlen);
    send_all(fd, body, (size_t)blen);
}

static const char *find_header_end(const char *buf, size_t *out_sep_len) {
    const char *end = strstr(buf, "\r\n\r\n");
    if (end) {
        *out_sep_len = 4;
        return end;
    }
    end = strstr(buf, "\n\n");
    if (end) {
        *out_sep_len = 2;
        return end;
    }
    *out_sep_len = 0;
    return NULL;
}

//читает заголовки ответа от up_fd
static int read_headers_bounded(int fd, size_t max_bytes, char **out_buf, size_t *out_len,
                                const char **out_hdr_end, size_t *out_sep_len) {
    char *buf = malloc(max_bytes + 1);
    if (!buf) {
        return -1;
    }
    size_t len = 0;
    const char *hdr_end = NULL;
    size_t sep_len = 0;

    while (len < max_bytes) {
        ssize_t n = recv(fd, buf + len, max_bytes - len, 0); 	//принимаем в buf со смещения len, максимум max_bytes - len байт.
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
        hdr_end = find_header_end(buf, &sep_len);
        if (hdr_end) {
            break;
        }
    }

    *out_buf = buf;
    *out_len = len;
    if (out_hdr_end) {
        *out_hdr_end = hdr_end;
    }
    if (out_sep_len) {
        *out_sep_len = sep_len;
    }
    return len > 0 ? 0 : -1;
}

static int read_until_headers_end(int fd, char **out_buf, size_t *out_len) {
    return read_headers_bounded(fd, MAX_CLIENT_HDR_BYTES, out_buf, out_len, NULL, NULL);
}

static void extract_status_and_headers(const char *hdr_block, size_t hdr_total,
                                       char *status_line, size_t status_cap,
                                       char *raw_headers, size_t raw_cap) {
    char *hcopy = malloc(hdr_total + 1);
    if (!hcopy) {
        snprintf(status_line, status_cap, "HTTP/1.0 200 OK");
        raw_headers[0] = '\0';
        return;
    }
    memcpy(hcopy, hdr_block, hdr_total);
    hcopy[hdr_total] = '\0';

    char *first_nl = strchr(hcopy, '\n');
    if (first_nl) {
        *first_nl = '\0';
        snprintf(status_line, status_cap, "%s", hcopy);
        size_t slen = strlen(status_line);
        if (slen > 0 && status_line[slen - 1] == '\r') {
            status_line[slen - 1] = '\0';
        }
        snprintf(raw_headers, raw_cap, "%s", first_nl + 1);
    } else {
        snprintf(status_line, status_cap, "%s", hcopy);
        raw_headers[0] = '\0';
    }
    free(hcopy);
}

static void normalize_status_line(char *status_line, size_t cap) {
    int code = parse_status_code(status_line);
    const char *reason = strchr(status_line, ' ');
    if (reason) {
        reason++;
        const char *r2 = strchr(reason, ' ');
        snprintf(status_line, cap, "HTTP/1.0 %d %s", code, r2 ? r2 + 1 : "OK");
    } else {
        snprintf(status_line, cap, "HTTP/1.0 %d", code);
    }
}

static int send_rewritten_response_headers(int client_fd, const char *buf, size_t len,
                                           const char *hdr_end, size_t sep_len) {
    size_t hdr_total = (size_t)(hdr_end - buf);
    size_t body_start = hdr_total + sep_len;

    char status_line[STATUS_LINE_CAP];
    char raw_headers[RAW_HEADERS_CAP];
    char rewritten[REWRITTEN_HEADERS_CAP];

    extract_status_and_headers(buf, hdr_total, status_line, sizeof(status_line),
                               raw_headers, sizeof(raw_headers));
    normalize_status_line(status_line, sizeof(status_line));

	//преобразование полученных заголовков
    rewrite_response_headers(raw_headers, rewritten, sizeof(rewritten));
    char out_hdr[OUT_HDR_CAP];
    int hlen = snprintf(out_hdr, sizeof(out_hdr), "%s\r\n%s", status_line, rewritten);
    if (send_all(client_fd, out_hdr, (size_t)hlen) < 0) {
        return -1;
    }
    if (body_start < len && send_all(client_fd, buf + body_start, len - body_start) < 0) {
        return -1;
    }
    return 0;
}

static void stream_socket_body(int client_fd, int up_fd, size_t chunk_size) {
    unsigned char *chunk_buf = malloc(chunk_size);	//временный буфер под один блок данных
    if (!chunk_buf) {
        return;
    }

    while (1) {
        ssize_t n = recv(up_fd, chunk_buf, chunk_size, 0);	//забираем по chunk_size байт из up_fd
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        if (send_all(client_fd, chunk_buf, (size_t)n) < 0) {	//Пересылка клиенту client_fd, ssize_t n может быть -1
            break;
        }
    }

    free(chunk_buf);
}

static void forward_upstream_response(int client_fd, int up_fd, size_t chunk_size) {
    char *buf = NULL;
    size_t len = 0;
    const char *hdr_end = NULL;
    size_t sep_len = 0;

    if (read_headers_bounded(up_fd, MAX_RESPONSE_HDR_BYTES, &buf, &len, &hdr_end, &sep_len) < 0) {
        free(buf);
        return;
    }

    int hdr_ok = 0;
    if (hdr_end) {
		//отправляем клиенту исправленные заголовки
        hdr_ok = send_rewritten_response_headers(client_fd, buf, len, hdr_end, sep_len) == 0;
    } else {
        hdr_ok = send_all(client_fd, buf, len) == 0;
    }
    free(buf);

    if (hdr_ok) {
        stream_socket_body(client_fd, up_fd, chunk_size);
    }
}

void handle_single_client(int client_fd, size_t chunk_size, int timeout_sec) {
    set_socket_timeout(client_fd, timeout_sec);		//Таймаут приёма (SO_RCVTIMEO) и отправки (SO_SNDTIMEO)

    char *raw_req = NULL;
    size_t raw_len = 0;
    if (read_until_headers_end(client_fd, &raw_req, &raw_len) < 0) {
        free(raw_req);
        close(client_fd);
        return;
    }

    parsed_request_t req;
    if (parse_http_request(raw_req, raw_len, &req) < 0) {	//От клиента (client_fd)
        free(raw_req);
        send_error_response(client_fd, 400, "Bad Request");
        close(client_fd);
        return;
    }
    free(raw_req);

    if (strcmp(req.method, "GET") != 0) {		//клиент должен отправить GET запрос
        send_error_response(client_fd, 501, "Not Implemented");
        close(client_fd);
        return;
    }

    char *up_req = malloc(UPSTREAM_REQ_BUF_SIZE);	//parsed_request_t
    if (!up_req) {
        close(client_fd);
        return;
    }
    size_t up_len = build_http10_request(&req, up_req, UPSTREAM_REQ_BUF_SIZE);

    int up_fd = connect_upstream(req.host, req.port, timeout_sec);
    if (up_fd < 0) {
        send_error_response(client_fd, 502, "Bad Gateway");
        free(up_req);
        close(client_fd);
        return;
    }
	
	//Посылаем на up_fd готовый HTTP/1.0-запрос из буфера up_req длиной up_len байт
    if (send_all(up_fd, up_req, up_len) == 0) {
        forward_upstream_response(client_fd, up_fd, chunk_size);
    }

    close(up_fd);
    free(up_req);
    close(client_fd);
}
