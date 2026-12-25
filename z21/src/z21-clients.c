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
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <pthread.h>

#include "z21-clients.h"
#include "uthash.h"
#include "z21.h"

struct subscriber_t *subscriber = NULL;
static struct sync_state_t *sync_states = NULL;
pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

static uint64_t client_key(const struct sockaddr_in *client) {
    return (uint64_t)client->sin_addr.s_addr << 16 | client->sin_port;
}

struct subscriber_t *find_z21c_client(const struct sockaddr_in *client) {
    struct subscriber_t *sub;
    uint64_t key = client_key(client);

    HASH_FIND(hh, subscriber, &key, sizeof key, sub);
    return sub;
}

/* the caller has to hold lock */
static int has_session(uint32_t ip) {
    struct subscriber_t *sub, *tmp;

    HASH_ITER(hh, subscriber, sub, tmp)
	if (sub->client_addr.sin_addr.s_addr == ip)
	    return 1;
    return 0;
}

int add_z21c_client(const struct sockaddr_in *client, int verbose) {
    struct subscriber_t *sub;
    struct sync_state_t *state;
    struct timeval now;

    if (gettimeofday(&now, NULL) != 0) {
	fprintf(stderr, "can't get subscriber time: %s\n", strerror(errno));
	return EXIT_FAILURE;
    }
    pthread_mutex_lock(&lock);
    sub = find_z21c_client(client);
    if (!sub) {
	sub = (struct subscriber_t *)calloc(1, sizeof(struct subscriber_t));
	if (!sub) {
	    fprintf(stderr, "%s: can't calloc subscriber: %s\n", __func__, strerror(errno));
	    pthread_mutex_unlock(&lock);
	    return (EXIT_FAILURE);
	}
	/* a restarted app gets a declined configuration offered again */
	if (!has_session(client->sin_addr.s_addr)) {
	    HASH_FIND_INT(sync_states, &client->sin_addr.s_addr, state);
	    if (state)
		state->declined_revision = 0;
	}
	sub->key = client_key(client);
	sub->broadcast_flags = DEFAULT_BROADCAST_FLAGS;
	sub->client_addr = *client;
	HASH_ADD(hh, subscriber, key, sizeof sub->key, sub);
	v_printf(verbose, "Client added %s:%u\n", inet_ntoa(client->sin_addr), ntohs(client->sin_port));
    }
    sub->last_seen = now;
    pthread_mutex_unlock(&lock);
    return EXIT_SUCCESS;
}

int set_z21c_bcf(const struct sockaddr_in *client, uint32_t broadcast_flags) {
    struct subscriber_t *sub;
    int result = EXIT_FAILURE;

    pthread_mutex_lock(&lock);
    sub = find_z21c_client(client);
    if (sub) {
	sub->broadcast_flags = broadcast_flags;
	result = EXIT_SUCCESS;
    }
    pthread_mutex_unlock(&lock);
    return result;
}

int del_z21c_client(const struct sockaddr_in *client) {
    struct subscriber_t *sub;
    int result = EXIT_FAILURE;

    pthread_mutex_lock(&lock);
    sub = find_z21c_client(client);
    if (sub) {
	HASH_DEL(subscriber, sub);
	free(sub);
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
	if (elapsed > timeout_us) {
	    v_printf(verbose, "Client deleted %s:%u\n", inet_ntoa(sub->client_addr.sin_addr),
		     ntohs(sub->client_addr.sin_port));
	    HASH_DEL(subscriber, sub);
	    free(sub);
	}
    }
    pthread_mutex_unlock(&lock);
}

int subscriber_active_ips(uint32_t **ips, size_t *count) {
    struct subscriber_t *sub, *tmp;
    size_t n, i;

    *ips = NULL;
    *count = 0;
    pthread_mutex_lock(&lock);
    n = HASH_COUNT(subscriber);
    if (n) {
	*ips = malloc(n * sizeof **ips);
	if (!*ips) {
	    fprintf(stderr, "can't allocate active client list: %s\n", strerror(errno));
	    pthread_mutex_unlock(&lock);
	    return EXIT_FAILURE;
	}
	HASH_ITER(hh, subscriber, sub, tmp) {
	    uint32_t ip = sub->client_addr.sin_addr.s_addr;
	    for (i = 0; i < *count && (*ips)[i] != ip; ++i)
		;
	    if (i == *count)
		(*ips)[(*count)++] = ip;
	}
    }
    pthread_mutex_unlock(&lock);
    return EXIT_SUCCESS;
}

int subscriber_begin_sync(uint32_t ip, uint64_t revision, uint64_t *previous) {
    struct sync_state_t *state = NULL;
    int ready = 0;

    pthread_mutex_lock(&lock);
    if (has_session(ip)) {
	HASH_FIND_INT(sync_states, &ip, state);
	if (!state) {
	    state = calloc(1, sizeof *state);
	    if (state) {
		state->ip = ip;
		HASH_ADD_INT(sync_states, ip, state);
	    } else {
		fprintf(stderr, "can't allocate synchronization state: %s\n", strerror(errno));
	    }
	}
    }
    if (state && !state->in_flight && state->sent_revision < revision &&
	state->declined_revision < revision) {
	*previous = state->sent_revision;
	state->in_flight = 1;
	ready = 1;
    }
    pthread_mutex_unlock(&lock);
    return ready;
}

void subscriber_finish_sync(uint32_t ip, uint64_t revision, enum sync_result result) {
    struct sync_state_t *state;

    pthread_mutex_lock(&lock);
    HASH_FIND_INT(sync_states, &ip, state);
    if (state && state->in_flight) {
	if (result == SYNC_DONE)
	    state->sent_revision = revision;
	else if (result == SYNC_DECLINED)
	    state->declined_revision = revision;
	state->in_flight = 0;
    } else {
	fprintf(stderr, "can't finish synchronization for unknown client\n");
    }
    pthread_mutex_unlock(&lock);
}
