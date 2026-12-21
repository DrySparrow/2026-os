#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

void *thread1_func(void *arg) {
    sigset_t set;
    sigfillset(&set);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    while (1) {
        sleep(1);
    }
    return NULL;
}

void handle_sigint(int sig) {
    write(STDOUT_FILENO, "Thread 2: caught SIGINT\n", 24);
}

void *thread2_func(void *arg) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);

    struct sigaction sa;
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    while (1) {
        sleep(1);
    }
    return NULL;
}

void *thread3_func(void *arg) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGQUIT);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    int sig;
    while (1) {
        sigwait(&set, &sig);
        if (sig == SIGQUIT) {
            write(STDOUT_FILENO, "Thread 3: caught SIGQUIT via sigwait\n", 37);
        }
    }
    return NULL;
}

int main() {
    sigset_t block_all;
    sigfillset(&block_all);
    pthread_sigmask(SIG_BLOCK, &block_all, NULL);

    pthread_t t1, t2, t3;
    pthread_create(&t1, NULL, thread1_func, NULL);
    pthread_create(&t2, NULL, thread2_func, NULL);
    pthread_create(&t3, NULL, thread3_func, NULL);

    printf("PID: %d\n", getpid());

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    pthread_join(t3, NULL);

    return 0;
}
