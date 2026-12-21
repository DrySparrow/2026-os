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

//если за seconds секунд не получим ответа, то обработка текущего клиентского запроса завершится
static void set_socket_timeout(int fd, int seconds) {
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

//гарантирует, что весь буфер buf длиной len байт будет записан
//в сокет fd до конца, даже если один вызов send() отправит только часть данных.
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
    char port_str[16];	//буфер-строка с номером порта
    //записывает число port в строку port_str
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    //переводит доменное имя host или port_str в список готовых адресов (struct addrinfo)
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {	//если функция вернула не 0, но res = NULL
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
		//сокет создаётся в kernel space, туда прилетают полученные байты с сервера
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);	//возвращает целое число (номер дескриптора)
        if (fd < 0) {
            continue;
        }
        set_socket_timeout(fd, timeout_sec);
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static void send_error_response(int fd, int code, const char *msg) {
    char body[256];
    int blen = snprintf(body, sizeof(body), "%d %s\r\n", code, msg);
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.0 %d %s\r\n"
                        "Content-Type: text/plain\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n\r\n",
                        code, msg, blen);
    send_all(fd, hdr, (size_t)hlen);
    send_all(fd, body, (size_t)blen);
}

static int read_until_headers_end(int fd, char **out_buf, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;		//длина ответа
    char *buf = malloc(cap);	//буфер для байтов ответа
    if (!buf) {
        return -1;
    }
    while (len < 65536) {
        if (len + 1024 >= cap) {
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (!grown) {
                free(buf);
                return -1;
            }
            buf = grown;
        }
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);	//знаковый целочисленный тип
        // n > 0 сколько байт прочитано за этот вызов
        // n == 0 противоположная сторона корректно закрыла соединение
        // n < 0 произошла ошибка чтения
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
        //Проверяем, пришёл ли уже конец блока HTTP-заголовков в буфере buf 
        //после чего начинаются данные тела сообщения
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n")) {
            break;
        }
    }
    *out_buf = buf;
    *out_len = len;
    return len > 0 ? 0 : -1;
}

static void forward_upstream_response(int client_fd, int up_fd, size_t chunk_size) {
    size_t cap = 8192;
    size_t len = 0;
    //пользовательский буфер для чтения из up_fd
    char *buf = malloc(cap);
    if (!buf) {
        return;
    }

    char *hdr_end = NULL;
    size_t sep_len = 0;
    while (len < 131072) {
        if (len + 2048 >= cap) {
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (!grown) {
                free(buf);
                return;
            }
            buf = grown;
        }
        //читает входящие данные из буфера приёма сокета в памяти ядра в наш буфер buf начиная со смещения len
        ssize_t n = recv(up_fd, buf + len, cap - len - 1, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) {
            sep_len = 4;
            break;
        }
        hdr_end = strstr(buf, "\n\n");
        if (hdr_end) {
            sep_len = 2;
            break;
        }
    }

    if (len == 0) {
        free(buf);
        return;
    }
	
	//проверяется, найден ли конец блока HTTP-заголовков в буфере
    if (hdr_end) {		//"\r\n\r\n" или "\n\n"
        size_t hdr_total = (size_t)(hdr_end - buf);
        size_t body_start = hdr_total + sep_len;
        char status_line[512];
        char raw_headers[8192];
        char rewritten[8192];

        char *hcopy = malloc(hdr_total + 1);
        if (hcopy) {
            memcpy(hcopy, buf, hdr_total);
            hcopy[hdr_total] = '\0';
            char *first_nl = strchr(hcopy, '\n');
            if (first_nl) {
                *first_nl = '\0';
                snprintf(status_line, sizeof(status_line), "%s", hcopy);
                size_t slen = strlen(status_line);
                if (slen > 0 && status_line[slen - 1] == '\r') {
                    status_line[slen - 1] = '\0';
                }
                snprintf(raw_headers, sizeof(raw_headers), "%s", first_nl + 1);
            } else {
                snprintf(status_line, sizeof(status_line), "%s", hcopy);
                raw_headers[0] = '\0';
            }
            free(hcopy);
        } else {
            snprintf(status_line, sizeof(status_line), "HTTP/1.0 200 OK");
            raw_headers[0] = '\0';
        }

        int code = parse_status_code(status_line);
        const char *reason = strchr(status_line, ' ');
        if (reason) {
            reason++;
            const char *r2 = strchr(reason, ' ');
            snprintf(status_line, sizeof(status_line), "HTTP/1.0 %d %s", code, r2 ? r2 + 1 : "OK");
        } else {
            snprintf(status_line, sizeof(status_line), "HTTP/1.0 %d", code);
        }

        rewrite_response_headers(raw_headers, rewritten, sizeof(rewritten));
        char out_hdr[16384];
        int hlen = snprintf(out_hdr, sizeof(out_hdr), "%s\r\n%s", status_line, rewritten);
        if (send_all(client_fd, out_hdr, (size_t)hlen) < 0) {
            free(buf);
            return;
        }

        if (body_start < len) {
            if (send_all(client_fd, buf + body_start, len - body_start) < 0) {
                free(buf);
                return;
            }
        }
    } else {
        if (send_all(client_fd, buf, len) < 0) {
            free(buf);
            return;
        }
    }

    free(buf);

    unsigned char *chunk_buf = malloc(chunk_size);
    if (!chunk_buf) {
        return;
    }

    while (1) {
        ssize_t n = recv(up_fd, chunk_buf, chunk_size, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        if (send_all(client_fd, chunk_buf, (size_t)n) < 0) {
            break;
        }
    }

    free(chunk_buf);
}

void handle_single_client(int client_fd, size_t chunk_size, int timeout_sec) {
    set_socket_timeout(client_fd, timeout_sec);

    char *raw_req = NULL;
    size_t raw_len = 0;
    if (read_until_headers_end(client_fd, &raw_req, &raw_len) < 0) {
        free(raw_req);
        close(client_fd);
        return;
    }

    parsed_request_t req;
    if (parse_http_request(raw_req, raw_len, &req) < 0) {
        free(raw_req);
        send_error_response(client_fd, 400, "Bad Request");
        close(client_fd);
        return;
    }
    free(raw_req);

    if (strcmp(req.method, "GET") != 0) {
        send_error_response(client_fd, 501, "Not Implemented");
        close(client_fd);
        return;
    }

    char *up_req = malloc(16384);
    if (!up_req) {
        close(client_fd);
        return;
    }
    size_t up_len = build_http10_request(&req, up_req, 16384);

    int up_fd = connect_upstream(req.host, req.port, timeout_sec);
    if (up_fd < 0) {
        send_error_response(client_fd, 502, "Bad Gateway");
        free(up_req);
        close(client_fd);
        return;
    }

    if (send_all(up_fd, up_req, up_len) == 0) {
        forward_upstream_response(client_fd, up_fd, chunk_size);
    }

    close(up_fd);
    free(up_req);
    close(client_fd);
}
