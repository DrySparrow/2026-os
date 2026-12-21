#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queue_g.h"

void *qmonitor(void *arg) {
	queue_t *q = (queue_t *)arg;

	printf("qmonitor: [%d %d %d]\n", getpid(), getppid(), gettid());

	while (1) {
		queue_print_stats(q);
		sleep(1);
	}

	return NULL;
}

queue_t* queue_init(int max_count) {
	int err;

	queue_t *q = malloc(sizeof(queue_t));
	if (!q) {
		printf("Cannot allocate memory for a queue\n");
		abort();
	}

	q->first = NULL;
	q->last = NULL;
	q->max_count = max_count;
	q->count = 0;

	q->add_attempts = q->get_attempts = 0;
	q->add_count = q->get_count = 0;

	if (sem_init(&q->guard, 0, 1) != 0 ||
		sem_init(&q->items, 0, 0) != 0 ||
		sem_init(&q->spaces, 0, (unsigned int)max_count) != 0) {
		printf("queue_init: sem_init() failed: %s\n", strerror(errno));
		free(q);
		abort();
	}

	err = pthread_create(&q->qmonitor_tid, NULL, qmonitor, q);
	if (err) {
		printf("queue_init: pthread_create() failed: %s\n", strerror(err));
		sem_destroy(&q->spaces);
		sem_destroy(&q->items);
		sem_destroy(&q->guard);
		free(q);
		abort();
	}

	return q;
}

void queue_destroy(queue_t *q) {
	if (!q)
		return;

	pthread_cancel(q->qmonitor_tid);
	pthread_join(q->qmonitor_tid, NULL);

	sem_wait(&q->guard);
	qnode_t *prev = q->first;
	qnode_t *curr;

	while (prev != NULL) {
		curr = prev->next;
		free(prev);
		prev = curr;
	}
	q->first = NULL;
	q->last = NULL;
	q->count = 0;
	sem_post(&q->guard);

	sem_destroy(&q->spaces);
	sem_destroy(&q->items);
	sem_destroy(&q->guard);
	free(q);
}

int queue_add(queue_t *q, int val) {
	qnode_t *new_node = malloc(sizeof(qnode_t));
	if (!new_node) {
		printf("Cannot allocate memory for new node\n");
		abort();
	}
	new_node->val = val;
	new_node->next = NULL;

	/* Сначала ждём свободный слот, затем входим в критическую секцию */
	while (sem_wait(&q->spaces) != 0) {
		if (errno != EINTR) {
			perror("sem_wait spaces");
			abort();
		}
	}

	while (sem_wait(&q->guard) != 0) {
		if (errno != EINTR) {
			perror("sem_wait guard");
			abort();
		}
	}

	q->add_attempts++;
	assert(q->count < q->max_count);

	if (!q->first)
		q->first = q->last = new_node;
	else {
		q->last->next = new_node;
		q->last = new_node;
	}

	q->count++;
	q->add_count++;

	sem_post(&q->guard);
	sem_post(&q->items);

	return 1;
}

int queue_get(queue_t *q, int *val) {
	while (sem_wait(&q->items) != 0) {
		if (errno != EINTR) {
			perror("sem_wait items");
			abort();
		}
	}

	while (sem_wait(&q->guard) != 0) {
		if (errno != EINTR) {
			perror("sem_wait guard");
			abort();
		}
	}

	q->get_attempts++;
	assert(q->count > 0);

	qnode_t *tmp = q->first;
	int extracted = tmp->val;
	q->first = q->first->next;
	if (!q->first)
		q->last = NULL;

	q->count--;
	q->get_count++;

	sem_post(&q->guard);
	sem_post(&q->spaces);

	*val = extracted;
	free(tmp);

	return 1;
}

void queue_print_stats(queue_t *q) {
	while (sem_wait(&q->guard) != 0) {
		if (errno != EINTR) {
			perror("sem_wait guard");
			abort();
		}
	}

	int count = q->count;
	long add_attempts = q->add_attempts;
	long get_attempts = q->get_attempts;
	long add_count = q->add_count;
	long get_count = q->get_count;

	sem_post(&q->guard);

	printf("queue stats: current size %d; attempts: (%ld %ld %ld); counts (%ld %ld %ld)\n",
		count,
		add_attempts, get_attempts, add_attempts - get_attempts,
		add_count, get_count, add_count - get_count);
}
