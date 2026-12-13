#ifndef CS2_CONFIG_REQUEST_H
#define CS2_CONFIG_REQUEST_H

#include "cs2-core.h"

enum cs2_config_request_state {
    CS2_CONFIG_REQUEST_NONE,
    CS2_CONFIG_REQUEST_PENDING,
    CS2_CONFIG_REQUEST_NAME_FOLLOWUP
};

enum cs2_config_request_state cs2_config_request_pending(struct cs2_core_t *core,
	enum cs2_core_source source, int tcp_socket, uint32_t canid);
int cs2_config_is_version_request(const unsigned char *data);
void cs2_config_handle_info_request(struct cs2_core_t *core, uint32_t canid,
	enum cs2_core_source source, int tcp_socket, unsigned char *frame);
void cs2_config_handle_lokliste(struct cs2_core_t *core, uint32_t canid,
	enum cs2_core_source source, int tcp_socket, unsigned char *frame);
int cs2_config_is_status_request(const char *name);
void cs2_config_handle_can_status(struct cs2_core_t *core, uint32_t canid, unsigned char *frame);
void cs2_config_handle_network_request(struct cs2_core_t *core, enum cs2_core_source source,
	int tcp_socket, uint32_t canid, unsigned char *frame);
void cs2_config_request_disconnected(struct cs2_core_t *core, int tcp_socket);
void cs2_config_request_close(struct cs2_core_t *core);

#endif
