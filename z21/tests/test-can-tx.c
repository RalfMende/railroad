#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/can.h>

#include "can-tx.h"
#include "utils.h"

static int mode;
static int calls;
static size_t tcp_bytes;
static struct timespec tcp_end, tcp_next, can_times[3];
static int can_sent;

ssize_t __real_send(int fd, const void *buf, size_t len, int flags);

ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags) {
    ssize_t result;

    ++calls;
    if (mode == 3 || (mode == 2 && calls <= 2)) {
	errno = ENOBUFS;
	return -1;
    }
    if (mode == 1 && calls <= 2) {
	errno = calls == 1 ? EINTR : EAGAIN;
	return -1;
    }
    if (mode == 1 && len > 3)
	len = 3;
    if (mode == 1 && tcp_bytes == CAN_TX_FRAME_SIZE)
	clock_gettime(CLOCK_MONOTONIC, &tcp_next);
    if (mode == 1 && tcp_bytes + len == CAN_TX_FRAME_SIZE)
	clock_gettime(CLOCK_MONOTONIC, &tcp_end);
    if (mode == 2)
	clock_gettime(CLOCK_MONOTONIC, &can_times[can_sent++]);
    result = __real_send(fd, buf, len, flags);
    if (result > 0 && mode == 1)
	tcp_bytes += (size_t)result;
    return result;
}

void frame_to_can(const unsigned char *netframe, struct can_frame *frame) {
    frame->can_id = ((uint32_t)netframe[0] << 24) | ((uint32_t)netframe[1] << 16) |
		    ((uint32_t)netframe[2] << 8) | netframe[3];
    frame->can_dlc = netframe[4];
    memcpy(frame->data, netframe + 5, 8);
}

void print_net_frame(char *format, unsigned char *frame, int verbose) {
    (void)format;
    (void)frame;
    (void)verbose;
}

static long long nanos_between(struct timespec a, struct timespec b) {
    return (long long)(b.tv_sec - a.tv_sec) * 1000000000LL + b.tv_nsec - a.tv_nsec;
}

static void read_exact(int fd, void *data, size_t length) {
    size_t used = 0;
    while (used < length) {
	ssize_t n = read(fd, (char *)data + used, length - used);
	assert(n > 0);
	used += (size_t)n;
    }
}

static void test_tcp(void) {
    int sockets[2];
    unsigned char frames[2][CAN_TX_FRAME_SIZE] = {
	{ 0, 0, 3, 0, 1, 42 }, { 0, 0, 4, 0, 1, 99 }
    };
    unsigned char received[sizeof frames];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    mode = 1;
    calls = 0;
    tcp_bytes = 0;
    assert(can_tx_start(sockets[0], 0) == EXIT_SUCCESS);
    assert(can_tx_enqueue(frames[0], 0) == EXIT_SUCCESS);
    assert(can_tx_enqueue(frames[1], 0) == EXIT_SUCCESS);
    read_exact(sockets[1], received, sizeof received);
    can_tx_stop();
    assert(memcmp(received, frames, sizeof frames) == 0);
    assert(nanos_between(tcp_end, tcp_next) >= 10000000LL);
    close(sockets[0]);
    close(sockets[1]);
}

static void test_socketcan(void) {
    int sockets[2], i;
    unsigned char frame[CAN_TX_FRAME_SIZE] = { 0, 0, 3, 0, 1 };
    struct can_frame received;
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets) == 0);
    mode = 2;
    calls = can_sent = 0;
    assert(can_tx_start(sockets[0], 1) == EXIT_SUCCESS);
    for (i = 0; i < 3; ++i) {
	frame[5] = i;
	assert(can_tx_enqueue(frame, 0) == EXIT_SUCCESS);
    }
    for (i = 0; i < 3; ++i) {
	assert(read(sockets[1], &received, sizeof received) == sizeof received);
	assert(received.can_id == (CAN_EFF_FLAG | 0x300));
	assert(received.can_dlc == 1 && received.data[0] == i);
    }
    can_tx_stop();
    assert(can_sent == 3 && calls == 5);
    assert(nanos_between(can_times[0], can_times[1]) >= 10000000LL);
    assert(nanos_between(can_times[1], can_times[2]) >= 10000000LL);
    close(sockets[0]);
    close(sockets[1]);
}

static void test_overflow(void) {
    int sockets[2], i;
    unsigned char frame[CAN_TX_FRAME_SIZE] = { 0 };
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets) == 0);
    mode = 3;
    assert(can_tx_start(sockets[0], 1) == EXIT_SUCCESS);
    for (i = 0; i < CAN_TX_CAPACITY; ++i)
	assert(can_tx_enqueue(frame, 0) == EXIT_SUCCESS);
    assert(can_tx_enqueue(frame, 0) == EXIT_FAILURE);
    can_tx_stop();
    close(sockets[0]);
    close(sockets[1]);
}

int main(void) {
    test_tcp();
    test_socketcan();
    test_overflow();
    puts("CAN transmit queue tests passed");
    return 0;
}
