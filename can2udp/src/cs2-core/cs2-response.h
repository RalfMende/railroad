#ifndef CS2_RESPONSE_H
#define CS2_RESPONSE_H

#include "cs2-core.h"

enum cs2_response_destination {
    CS2_RESPONSE_UDP_SENT = 1,
    CS2_RESPONSE_TCP_SENT = 2
};

int cs2_response_tcp_frame(void *arg, int socket, unsigned char *data, int length);
int cs2_response_udp_frame(void *arg, int socket, unsigned char *data, int length);
int cs2_response_can(struct cs2_core_t *core, unsigned char *frame);
int cs2_core_send_config_response(struct cs2_core_t *core, enum cs2_core_source source,
				  int tcp_socket, unsigned char *frame);
int cs2_response_config_ack(struct cs2_core_t *core, enum cs2_core_source source,
			    int tcp_socket, unsigned char *frame);
void cs2_response_copy_ack(struct cs2_core_t *core, int tcp_socket, unsigned char *frame);
void cs2_response_config_stream(struct cs2_core_t *core, int tcp_socket, uint32_t canid,
				const char *name, const uint8_t *data, size_t length,
				int udp_ready, int tcp_ready);
int cs2_response_config_ready(struct cs2_core_t *core, enum cs2_core_source source,
			      int tcp_socket);

#endif
