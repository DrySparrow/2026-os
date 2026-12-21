#define _GNU_SOURCE
#include <pthread.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queue_f.h"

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

	err = pthread_mutex_init(&q->lock, NULL);
	if (err) {
		printf("queue_init: pthread_mutex_init() failed: %s\n", strerror(err));
		free(q);
		abort();
	}

	err = pthread_cond_init(&q->not_empty, NULL);
	if (err) {
		printf("queue_init: pthread_cond_init(not_empty) failed: %s\n", strerror(err));
		pthread_mutex_destroy(&q->lock);
		free(q);
		abort();
	}

	err = pthread_cond_init(&q->not_full, NULL);
	if (err) {
		printf("queue_init: pthread_cond_init(not_full) failed: %s\n", strerror(err));
		pthread_cond_destroy(&q->not_empty);
		pthread_mutex_destroy(&q->lock);
		free(q);
		abort();
	}

	err = pthread_create(&q->qmonitor_tid, NULL, qmonitor, q);
	if (err) {
		printf("queue_init: pthread_create() failed: %s\n", strerror(err));
		pthread_cond_destroy(&q->not_full);
		pthread_cond_destroy(&q->not_empty);
		pthread_mutex_destroy(&q->lock);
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

	pthread_mutex_lock(&q->lock);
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
	pthread_mutex_unlock(&q->lock);

	pthread_cond_destroy(&q->not_full);
	pthread_cond_destroy(&q->not_empty);
	pthread_mutex_destroy(&q->lock);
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

	pthread_mutex_lock(&q->lock);

	while (q->count == q->max_count) {
		q->add_attempts++;
		pthread_cond_wait(&q->not_full, &q->lock);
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

	pthread_cond_signal(&q->not_empty);
	pthread_mutex_unlock(&q->lock);

	return 1;
}

int queue_get(queue_t *q, int *val) {
	pthread_mutex_lock(&q->lock);

	while (q->count == 0) {
		q->get_attempts++;
		pthread_cond_wait(&q->not_empty, &q->lock);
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

	pthread_cond_signal(&q->not_full);
	pthread_mutex_unlock(&q->lock);

	*val = extracted;
	free(tmp);

	return 1;
}

void queue_print_stats(queue_t *q) {
	pthread_mutex_lock(&q->lock);
	int count = q->count;
	long add_attempts = q->add_attempts;
	long get_attempts = q->get_attempts;
	long add_count = q->add_count;
	long get_count = q->get_count;
	pthread_mutex_unlock(&q->lock);

	printf("queue stats: current size %d; attempts: (%ld %ld %ld); counts (%ld %ld %ld)\n",
		count,
		add_attempts, get_attempts, add_attempts - get_attempts,
		add_count, get_count, add_count - get_count);
}
