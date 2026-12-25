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
#include <unistd.h>

#include "subscriber.h"
#include "uthash.h"
#include "z21.h"

struct subscriber_t *subscriber = NULL;
pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

/* The caller holds lock; no subscriber pointers may escape the lock. */
static int remove_z21c_locked(struct subscriber_t *sub) {
    int result = EXIT_SUCCESS;
    HASH_DEL(subscriber, sub);
    if (close(sub->client_socket) < 0) {
	fprintf(stderr, "can't close subscriber socket for %s: %s\n",
		inet_ntoa(sub->client_addr.sin_addr), strerror(errno));
	result = EXIT_FAILURE;
    }
    free(sub);
    return result;
}

int add_z21c_ip(uint32_t ip, uint16_t port, int verbose) {
    struct subscriber_t *sub;
    int reconnected = 0;

    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub) {
	gettimeofday(&sub->last_seen, NULL);
	sub->client_addr.sin_port = port;
    } else {
	reconnected = 1;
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
	sub->client_addr.sin_port = port;
	sub->client_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sub->client_socket < 0) {
	    fprintf(stderr, "primary sending UDP socket error: %s\n", strerror(errno));
	    free(sub);
	    pthread_mutex_unlock(&lock);
	    exit(EXIT_FAILURE);
	}
	gettimeofday(&(sub->last_seen), NULL);

	if (verbose)
	    printf("Client IP added %s\n", inet_ntoa(sub->client_addr.sin_addr));
	HASH_ADD(hh, subscriber, ip, sizeof(uint32_t), sub);
    }
    z21_sync_client(ip, reconnected);

    pthread_mutex_unlock(&lock);
    return EXIT_SUCCESS;
}

int set_z21c_bcf(uint32_t ip, uint32_t broadcast_flags) {
    struct subscriber_t *sub;

    pthread_mutex_lock(&lock);
    HASH_FIND_INT(subscriber, &ip, sub);
    if (sub) {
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
    if (sub)
	result = remove_z21c_locked(sub);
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
	    v_printf(verbose, "Client IP deleted %s\n", inet_ntoa(sub->client_addr.sin_addr));
	    remove_z21c_locked(sub);
	}
    }
    pthread_mutex_unlock(&lock);
}
