/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include "cs2-response.h"
#include "cs2-config-stream.h"

int cs2_response_tcp_frame(void *arg, int socket, unsigned char *data, int length) {
    struct cs2_core_t *core = arg;
    return core->io.tcp_send(core->io.arg, socket, data, length);
}

int cs2_response_udp_frame(void *arg, int socket, unsigned char *data, int length) {
    struct cs2_core_t *core = arg;
    (void)socket;
    return core->io.udp_send(core->io.arg, data, length);
}

int cs2_response_can(struct cs2_core_t *core, unsigned char *frame) {
    int can_result = core->io.can_enqueue(core->io.arg, frame);
    if (can_result < 0)
	syslog(LOG_ERR, "%s: can't queue CAN response\n", __func__);
    if (core->io.udp_send(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send UDP response\n", __func__);
    if (core->io.tcp_send_all(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send TCP response\n", __func__);
    return can_result;
}

int cs2_core_send_config_response(struct cs2_core_t *core, enum cs2_core_source source,
				  int tcp_socket, unsigned char *frame) {
    int failed = 0;
    if (source == CS2_SRC_CAN)
	return cs2_response_can(core, frame);
    if (cs2_response_udp_frame(core, -1, frame, CAN_ENCAP_SIZE) < 0) {
	syslog(LOG_ERR, "%s: can't send UDP response\n", __func__);
	failed = 1;
    }
    if (source == CS2_SRC_TCP &&
	cs2_response_tcp_frame(core, tcp_socket, frame, CAN_ENCAP_SIZE) < 0) {
	syslog(LOG_ERR, "%s: can't send TCP response\n", __func__);
	failed = 1;
    }
    return failed ? -1 : 0;
}

int cs2_response_config_ack(struct cs2_core_t *core, enum cs2_core_source source,
			    int tcp_socket, unsigned char *frame) {
    int sent = 0;
    if (cs2_response_udp_frame(core, -1, frame, CAN_ENCAP_SIZE) >= 0)
	sent |= CS2_RESPONSE_UDP_SENT;
    else
	syslog(LOG_ERR, "%s: failed to send UDP config acknowledgement\n", __func__);
    if (source == CS2_SRC_TCP) {
	if (cs2_response_tcp_frame(core, tcp_socket, frame, CAN_ENCAP_SIZE) >= 0)
	    sent |= CS2_RESPONSE_TCP_SENT;
	else
	    syslog(LOG_ERR, "%s: failed to send TCP config acknowledgement\n", __func__);
    }
    return sent;
}

void cs2_response_copy_ack(struct cs2_core_t *core, int tcp_socket, unsigned char *frame) {
    if (cs2_response_tcp_frame(core, tcp_socket, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: failed to send TCP copy acknowledgement\n", __func__);
    if (cs2_response_udp_frame(core, -1, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: failed to send UDP copy acknowledgement\n", __func__);
}

void cs2_response_config_stream(struct cs2_core_t *core, int tcp_socket, uint32_t canid,
				const char *name, const uint8_t *data, size_t length,
				int udp_ready, int tcp_ready) {
    int udp_destination = 0;
    if (udp_ready && cs2_config_send_stream_data(data, length, canid, &udp_destination, 1,
						 CRC | COMPRESSED, 0, 1,
						 cs2_response_udp_frame, core) < 0)
	syslog(LOG_ERR, "%s: failed to send UDP config stream for %s\n", __func__, name);
    if (tcp_ready && cs2_config_send_stream_data(data, length, canid, &tcp_socket, 1,
						 CRC | COMPRESSED, 0, MAX_PACKETS,
						 cs2_response_tcp_frame, core) < 0)
	syslog(LOG_ERR, "%s: failed to send TCP config stream for %s\n", __func__, name);
}

int cs2_response_config_ready(struct cs2_core_t *core, enum cs2_core_source source,
			      int tcp_socket) {
    return (source != CS2_SRC_CAN || core->io.can_free(core->io.arg) > 0) &&
	(source != CS2_SRC_TCP ||
	 core->io.tcp_pending(core->io.arg, tcp_socket) < TCP_TX_QUEUE_MAX / 2);
}
