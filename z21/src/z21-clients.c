/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <pthread.h>

#include "z21-clients.h"
#include "uthash.h"
#include "z21.h"

struct subscriber_t *subscriber = NULL;
pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

int add_z21c_ip(uint32_t ip, uint16_t port, int verbose) {
    struct subscriber_t *sub;
    struct timeval now;

    if (gettimeofday(&now, NULL) != 0) {
	fprintf(stderr, "can't get subscriber time: %s\n", strerror(errno));
	return EXIT_FAILURE;
    }
    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (!sub) {
	sub = (struct subscriber_t *)calloc(1, sizeof(struct subscriber_t));
	if (!sub) {
	    fprintf(stderr, "%s: can't calloc subscriber IP: %s\n", __func__, strerror(errno));
	    pthread_mutex_unlock(&lock);
	    return (EXIT_FAILURE);
	}
	sub->ip = ip;
	sub->broadcast_flags = DEFAULT_BROADCAST_FLAGS;
	sub->client_addr.sin_family = AF_INET;
	sub->client_addr.sin_addr.s_addr = ip;
	HASH_ADD(hh, subscriber, ip, sizeof(uint32_t), sub);
    }
    if (!sub->active) {
	sub->broadcast_flags = DEFAULT_BROADCAST_FLAGS;
	if (verbose)
	    printf("Client IP added %s\n", inet_ntoa(sub->client_addr.sin_addr));
    }
    sub->active = 1;
    sub->last_seen = now;
    sub->client_addr.sin_port = port;
    pthread_mutex_unlock(&lock);
    return EXIT_SUCCESS;
}

int set_z21c_bcf(uint32_t ip, uint32_t broadcast_flags) {
    struct subscriber_t *sub;

    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub && sub->active) {
	sub->broadcast_flags = broadcast_flags;
	pthread_mutex_unlock(&lock);
	return EXIT_SUCCESS;
    }
    pthread_mutex_unlock(&lock);
    return(EXIT_FAILURE);
}

int del_z21c_ip(uint32_t ip) {
    struct subscriber_t *sub;
    int result = EXIT_FAILURE;

    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub && sub->active) {
	sub->active = 0;
	result = EXIT_SUCCESS;
    }
    pthread_mutex_unlock(&lock);
    return result;
}

void expire_z21c_clients(long timeout_us, int verbose) {
    struct subscriber_t *sub, *tmp;
    struct timeval now;

    pthread_mutex_lock(&lock);
    if (gettimeofday(&now, NULL) != 0) {
	fprintf(stderr, "can't get subscriber time: %s\n", strerror(errno));
	pthread_mutex_unlock(&lock);
	return;
    }
    HASH_ITER(hh, subscriber, sub, tmp) {
	int64_t elapsed = ((int64_t)now.tv_sec - sub->last_seen.tv_sec) * 1000000 +
			  (now.tv_usec - sub->last_seen.tv_usec);
	if (sub->active && elapsed > timeout_us) {
	    v_printf(verbose, "Client IP deleted %s\n", inet_ntoa(sub->client_addr.sin_addr));
	    sub->active = 0;
	}
    }
    pthread_mutex_unlock(&lock);
}

int subscriber_active_ips(uint32_t **ips, size_t *count) {
    struct subscriber_t *sub, *tmp;
    size_t n = 0;
    *ips = NULL;
    *count = 0;
    pthread_mutex_lock(&lock);
    HASH_ITER(hh, subscriber, sub, tmp)
	if (sub->active)
	    ++n;
    if (n) {
	*ips = malloc(n * sizeof **ips);
	if (!*ips) {
	    fprintf(stderr, "can't allocate active client list: %s\n", strerror(errno));
	    pthread_mutex_unlock(&lock);
	    return EXIT_FAILURE;
	}
	HASH_ITER(hh, subscriber, sub, tmp)
	    if (sub->active)
		(*ips)[(*count)++] = sub->ip;
    }
    pthread_mutex_unlock(&lock);
    return EXIT_SUCCESS;
}

int subscriber_begin_sync(uint32_t ip, uint64_t revision, uint64_t *previous) {
    struct subscriber_t *sub;
    int ready = 0;
    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub && sub->active && !sub->in_flight && sub->sent_revision < revision) {
	*previous = sub->sent_revision;
	sub->in_flight = 1;
	ready = 1;
    }
    pthread_mutex_unlock(&lock);
    return ready;
}

void subscriber_finish_sync(uint32_t ip, uint64_t revision, int success) {
    struct subscriber_t *sub;
    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub && sub->in_flight) {
	if (success)
	    sub->sent_revision = revision;
	sub->in_flight = 0;
    } else {
	fprintf(stderr, "can't finish synchronization for unknown client\n");
    }
    pthread_mutex_unlock(&lock);
}
