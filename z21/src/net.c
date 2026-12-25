/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include "utils.h"
#include "net.h"

int setup_udp_socket(struct sockaddr_in *addr, char *dst_address, int port, int type) {
    int on = 1, s, saved_errno;

    memset(addr, 0, sizeof(struct sockaddr_in));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);

    if (type == UDP_SENDING) {
	if (!dst_address || inet_pton(AF_INET, dst_address, &(addr->sin_addr)) != 1) {
	    fprintf(stderr, "IP invalid: %s\n", dst_address ? dst_address : "(null)");
	    errno = EINVAL;
	    return -1;
	}

	s = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0) {
	    saved_errno = errno;
	    fprintf(stderr, "error creating UDP sending socket: %s\n", strerror(saved_errno));
	    errno = saved_errno;
	    return -1;
	}
	if (setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on)) < 0) {
	    saved_errno = errno;
	    fprintf(stderr, "error setup UDP broadcast option: %s\n", strerror(saved_errno));
	    goto error;
	}
    } else if (type == UDP_READING) {
	addr->sin_addr.s_addr = htonl(INADDR_ANY);
	s = socket(PF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
	    saved_errno = errno;
	    fprintf(stderr, "creating UDP reading socket error: %s\n", strerror(saved_errno));
	    errno = saved_errno;
	    return -1;
	}
	if (bind(s, (struct sockaddr *)addr, sizeof *addr) < 0) {
	    saved_errno = errno;
	    fprintf(stderr, "binding UDP reading socket error: %s\n", strerror(saved_errno));
	    goto error;
	}
    } else {
	fprintf(stderr, "invalid UDP socket type: %d\n", type);
	errno = EINVAL;
	return -1;
    }
    return s;

error:
    if (close(s) < 0)
	fprintf(stderr, "error closing UDP socket: %s\n", strerror(errno));
    errno = saved_errno;
    return -1;
}
