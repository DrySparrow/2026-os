#define _POSIX_C_SOURCE 200809L
#include "proxy.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

enum {
    DEFAULT_PORT = 80,
    MAX_PORT = 65535,
    DEFAULT_TIMEOUT_SEC = 15,
    ACCEPT_POLL_TIMEOUT_USEC = 500000,
    INITIAL_QUEUE_CAPACITY = 256
};

static const size_t DEFAULT_CHUNK_SIZE = 16384u;
static const size_t DEFAULT_WORKER_COUNT = 16u;

typedef struct {
    int port;
    size_t chunk_size;
    int timeout_sec;
    size_t worker_count;
} proxy_config_t;

typedef struct {
    int *fds;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
    int closed;
    pthread_mutex_t mtx;
    pthread_cond_t not_empty;
} fd_queue_t;

typedef struct {
    fd_queue_t *queue;
    size_t chunk_size;
    int timeout_sec;
} worker_ctx_t;

static volatile sig_atomic_t g_running = 1;
static pthread_mutex_t g_listen_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_listen_fd = -1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void close_listen_socket(void) {
    pthread_mutex_lock(&g_listen_mtx);
    if (g_listen_fd >= 0) {
        shutdown(g_listen_fd, SHUT_RDWR);
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    pthread_mutex_unlock(&g_listen_mtx);
}

static void print_help(const char *prog) {
    printf("Usage: %s [options]\n"
           "  -h, --help            Show this help\n"
           "  -p, --port PORT       Listen port (default: %d)\n"
           "  -b, --chunk BYTES     Chunk size in bytes (default: %zu)\n"
           "  -t, --timeout SEC     Socket timeout in seconds (default: %d)\n"
           "  -w, --workers NUM     Worker threads in pool (default: %zu)\n",
           prog, DEFAULT_PORT, DEFAULT_CHUNK_SIZE, DEFAULT_TIMEOUT_SEC, DEFAULT_WORKER_COUNT);
}

static int parse_args(int argc, char **argv, proxy_config_t *cfg) {
    cfg->port = DEFAULT_PORT;
    cfg->chunk_size = DEFAULT_CHUNK_SIZE;
    cfg->timeout_sec = DEFAULT_TIMEOUT_SEC;
    cfg->worker_count = DEFAULT_WORKER_COUNT;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help(argv[0]);
            return 1;
        } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc) {
            cfg->port = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--chunk") == 0) && i + 1 < argc) {
            cfg->chunk_size = (size_t)strtoull(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--timeout") == 0) && i + 1 < argc) {
            cfg->timeout_sec = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--workers") == 0) && i + 1 < argc) {
            size_t w = (size_t)strtoull(argv[++i], NULL, 10);
            if (w > 0) {
                cfg->worker_count = w;
            }
        } else {
            print_help(argv[0]);
            return -1;
        }
    }
    if (cfg->port <= 0 || cfg->port > MAX_PORT || cfg->chunk_size == 0 || cfg->timeout_sec <= 0) {
        fprintf(stderr, "Invalid arguments\n");
        return -1;
    }
    return 0;
}

static int setup_signals(void) {
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGTERM, &sa, NULL) != 0 ||
        sigaction(SIGTSTP, &sa, NULL) != 0 ||
        sigaction(SIGQUIT, &sa, NULL) != 0) {
        perror("sigaction");
        return -1;
    }
    return 0;
}

static int create_listen_socket(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);	//IPv4, TCP, 0 - протокол по умолчанию для выбранного семейства и типа
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    int opt = 1;
    // уровень опций самого сокета, разрешает повторное использование локального адреса/порта
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct timeval tv;	//задаёт интервал времени
    tv.tv_sec = 0;
    tv.tv_usec = ACCEPT_POLL_TIMEOUT_USEC;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);	//слушать входящие подключения на всех локальных сетевых интерфейсах
    addr.sin_port = htons((uint16_t)port);		//номер порта, на котором будет слушать сокет

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    if (listen(fd, SOMAXCONN) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

static int queue_init(fd_queue_t *q, size_t initial_cap) {
    q->fds = malloc(initial_cap * sizeof(int));
    if (!q->fds) {
        return -1;
    }
    q->cap = initial_cap;
    q->head = 0;
    q->tail = 0;
    q->count = 0;
    q->closed = 0;
    pthread_mutex_init(&q->mtx, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    return 0;
}

static void queue_close(fd_queue_t *q) {
    pthread_mutex_lock(&q->mtx);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->mtx);
}

static void queue_destroy(fd_queue_t *q) {
    pthread_mutex_lock(&q->mtx);
    while (q->count > 0) {
        int fd = q->fds[q->head];
        q->head = (q->head + 1) % q->cap;
        q->count--;
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    pthread_mutex_unlock(&q->mtx);

    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->mtx);
    free(q->fds);
}

static int queue_push(fd_queue_t *q, int client_fd) {
    pthread_mutex_lock(&q->mtx);
    if (q->closed) {
        pthread_mutex_unlock(&q->mtx);
        return -1;
    }
    if (q->count == q->cap) {
        size_t new_cap = q->cap * 2;
        int *grown = malloc(new_cap * sizeof(int));
        if (!grown) {
            pthread_mutex_unlock(&q->mtx);
            return -1;
        }
        for (size_t i = 0; i < q->count; ++i) {
            grown[i] = q->fds[(q->head + i) % q->cap];
        }
        free(q->fds);
        q->fds = grown;
        q->cap = new_cap;
        q->head = 0;
        q->tail = q->count;
    }
    q->fds[q->tail] = client_fd;
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mtx);
    return 0;
}

static int queue_pop(fd_queue_t *q, int *out_fd) {
    pthread_mutex_lock(&q->mtx);
    while (q->count == 0 && !q->closed) {
        pthread_cond_wait(&q->not_empty, &q->mtx);
    }
    if (q->count == 0 && q->closed) {
        pthread_mutex_unlock(&q->mtx);
        return -1;
    }
    *out_fd = q->fds[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_mutex_unlock(&q->mtx);
    return 0;
}

static void *worker_loop(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;
    int client_fd = -1;
    while (queue_pop(ctx->queue, &client_fd) == 0) {
        handle_single_client(client_fd, ctx->chunk_size, ctx->timeout_sec);
    }
    return NULL;
}

static int start_workers(pthread_t **threads_out, size_t count, worker_ctx_t *ctx) {
    pthread_t *threads = calloc(count, sizeof(pthread_t));
    if (!threads) {
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        if (pthread_create(&threads[i], NULL, worker_loop, ctx) != 0) {
            perror("pthread_create");
            queue_close(ctx->queue);
            for (size_t j = 0; j < i; ++j) {
                pthread_join(threads[j], NULL);
            }
            free(threads);
            return -1;
        }
    }
    *threads_out = threads;
    return 0;
}

static void stop_workers(pthread_t *workers, size_t count, fd_queue_t *queue) {
    queue_close(queue);
    for (size_t i = 0; i < count; ++i) {
        pthread_join(workers[i], NULL);
    }
    free(workers);
}

static void accept_loop(int listen_fd, fd_queue_t *queue) {
    while (g_running) {
        int cli_fd = accept(listen_fd, NULL, NULL);		//адрес клиента не сохраняется, нужен только дескриптор cli_fd
        if (cli_fd < 0) {
			//EAGAIN / EWOULDBLOCK — сработал SO_RCVTIMEO; цикл продолжается, чтобы перепроверить g_running.
			//EINTR — системный вызов прерван сигналом; тоже повторяем попытку.
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            if (g_running) {
                perror("accept");
            }
            break;
        }
        if (queue_push(queue, cli_fd) != 0) {	//чтобы свободный рабочий поток забрал его и обслужил запрос.
            shutdown(cli_fd, SHUT_RDWR);
            close(cli_fd);
        }
    }
}

static int run_proxy(const proxy_config_t *cfg) {
    fd_queue_t queue;
    pthread_t *workers = NULL;
    worker_ctx_t ctx = {&queue, cfg->chunk_size, cfg->timeout_sec};

    if (setup_signals() != 0) {
        return 1;
    }
    int listen_fd = create_listen_socket(cfg->port);
    if (listen_fd < 0) {
        return 1;
    }
    pthread_mutex_lock(&g_listen_mtx);	//потокобезопасно защитить доступ к общему дескриптору слушающего сокета g_listen_fd
    g_listen_fd = listen_fd;
    pthread_mutex_unlock(&g_listen_mtx);

    if (queue_init(&queue, INITIAL_QUEUE_CAPACITY) != 0) {
        close_listen_socket();
        return 1;
    }
    if (start_workers(&workers, cfg->worker_count, &ctx) != 0) {
        queue_destroy(&queue);
        close_listen_socket();
        return 1;
    }

    accept_loop(listen_fd, &queue);
    close_listen_socket();
    stop_workers(workers, cfg->worker_count, &queue);
    queue_destroy(&queue);
    return 0;
}

int main(int argc, char **argv) {
    proxy_config_t cfg;
    int rc = parse_args(argc, argv, &cfg);
    if (rc != 0) {
        return rc > 0 ? 0 : 1;
    }
    return run_proxy(&cfg);
}
