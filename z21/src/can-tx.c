#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <linux/can.h>

#include "can-tx.h"
#include "utils.h"

#define CAN_TX_INTERVAL_NS 10000000L

struct queued_frame {
    unsigned char data[CAN_TX_FRAME_SIZE];
    int verbose;
};

static struct {
    pthread_mutex_t mutex;
    pthread_cond_t available;
    pthread_t thread;
    struct queued_frame frames[CAN_TX_CAPACITY];
    size_t head;
    size_t count;
    int fd;
    int socketcan;
    int stopping;
} tx = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .available = PTHREAD_COND_INITIALIZER
};

static int stopping(void) {
    int result;
    pthread_mutex_lock(&tx.mutex);
    result = tx.stopping;
    pthread_mutex_unlock(&tx.mutex);
    return result;
}

static int wait_interval(void) {
    struct timespec remaining = { 0, CAN_TX_INTERVAL_NS };

    while (nanosleep(&remaining, &remaining) < 0) {
	if (errno != EINTR)
	    return -1;
    }
    return 0;
}

static int wait_writable(void) {
    struct pollfd pfd = { .fd = tx.fd, .events = POLLOUT };
    int result;

    do {
	result = poll(&pfd, 1, 100);
	if (result > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
	    errno = EIO;
	    return -1;
	}
	if (result < 0 && errno != EINTR)
	    return -1;
    } while (result <= 0 && !stopping());
    return 0;
}

static int transmit(const unsigned char *data) {
    struct can_frame can;
    const unsigned char *bytes = data;
    size_t length = CAN_TX_FRAME_SIZE, offset = 0;

    if (tx.socketcan) {
	memset(&can, 0, sizeof can);
	frame_to_can(data, &can);
	can.can_id |= CAN_EFF_FLAG;
	bytes = (const unsigned char *)&can;
	length = sizeof can;
    }
    while (offset < length && !stopping()) {
	ssize_t n = send(tx.fd, bytes + offset, length - offset, MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n > 0) {
	    if (tx.socketcan && (size_t)n != length) {
		errno = EIO;
		return -1;
	    }
	    offset += (size_t)n;
	} else if (n == 0) {
	    errno = EPIPE;
	    return -1;
	} else if (errno == EINTR) {
	    continue;
	} else if (errno == ENOBUFS && tx.socketcan) {
	    if (wait_interval() < 0)
		return -1;
	} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
	    if (wait_writable() < 0)
		return -1;
	} else {
	    return -1;
	}
    }
    return offset == length ? 0 : 1;
}

static void *send_frames(void *unused) {
    int sent_previous = 0;
    struct timespec next_send;
    (void)unused;

    for (;;) {
	struct queued_frame frame;
	int result;

	pthread_mutex_lock(&tx.mutex);
	while (!tx.count && !tx.stopping)
	    pthread_cond_wait(&tx.available, &tx.mutex);
	if (tx.stopping) {
	    pthread_mutex_unlock(&tx.mutex);
	    return NULL;
	}
	frame = tx.frames[tx.head];
	pthread_mutex_unlock(&tx.mutex);

	if (sent_previous) {
	    do {
		result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_send, NULL);
	    } while (result == EINTR);
	    if (result) {
		fprintf(stderr, "CAN transmit timing error: %s; terminating\n", strerror(result));
		exit(EXIT_FAILURE);
	    }
	}
	if (stopping())
	    return NULL;
	result = transmit(frame.data);
	if (result < 0) {
	    fprintf(stderr, "CAN transmit error: %s; terminating\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
	if (result > 0)
	    return NULL;
	if (clock_gettime(CLOCK_MONOTONIC, &next_send) < 0) {
	    fprintf(stderr, "CAN transmit timing error: %s; terminating\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
	next_send.tv_nsec += CAN_TX_INTERVAL_NS;
	if (next_send.tv_nsec >= 1000000000L) {
	    ++next_send.tv_sec;
	    next_send.tv_nsec -= 1000000000L;
	}
	print_net_frame(tx.socketcan ? "  CAN->  CANID 0x%06X   [%d]" :
			"  TCP->  CANID 0x%06X   [%d]", frame.data, frame.verbose);
	pthread_mutex_lock(&tx.mutex);
	tx.head = (tx.head + 1) % CAN_TX_CAPACITY;
	--tx.count;
	pthread_mutex_unlock(&tx.mutex);
	sent_previous = 1;
    }
}

int can_tx_start(int fd, int socketcan) {
    int err;
    tx.head = 0;
    tx.count = 0;
    tx.stopping = 0;
    tx.fd = fd;
    tx.socketcan = socketcan;
    err = pthread_create(&tx.thread, NULL, send_frames, NULL);
    if (err) {
	fprintf(stderr, "can't start CAN sender: %s\n", strerror(err));
	return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int can_tx_enqueue(const unsigned char *frame, int verbose) {
    size_t tail;
    pthread_mutex_lock(&tx.mutex);
    if (tx.count == CAN_TX_CAPACITY || tx.stopping) {
	pthread_mutex_unlock(&tx.mutex);
	fprintf(stderr, "CAN transmit queue full or stopping; frame rejected\n");
	return EXIT_FAILURE;
    }
    tail = (tx.head + tx.count) % CAN_TX_CAPACITY;
    memcpy(tx.frames[tail].data, frame, CAN_TX_FRAME_SIZE);
    tx.frames[tail].verbose = verbose;
    ++tx.count;
    pthread_cond_signal(&tx.available);
    pthread_mutex_unlock(&tx.mutex);
    return EXIT_SUCCESS;
}

void can_tx_stop(void) {
    pthread_mutex_lock(&tx.mutex);
    tx.stopping = 1;
    pthread_cond_signal(&tx.available);
    pthread_mutex_unlock(&tx.mutex);
    pthread_join(tx.thread, NULL);
    if (tx.count)
	fprintf(stderr, "CAN sender stopped with %zu unsent frame(s)\n", tx.count);
}
