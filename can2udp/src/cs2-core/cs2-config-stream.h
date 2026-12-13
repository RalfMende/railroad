#ifndef CS2_CONFIG_STREAM_H
#define CS2_CONFIG_STREAM_H

#include "cs2-core.h"

#define MAX_CONFIG_STREAM_SIZE (4 * 1024 * 1024)

typedef int (*cs2_config_send_fn)(void *arg, int destination, unsigned char *data, int length);
typedef int (*cs2_config_complete_fn)(struct cs2_config_data_t *config_data,
				      cs2_config_send_fn send, void *arg);

struct cs2_config_document;
struct cs2_config_stream;

int cs2_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *netframe,
			  cs2_config_send_fn send, void *arg, cs2_config_complete_fn complete);
int cs2_config_send_stream_data(char *filename, char *config_dir, uint32_t canid,
				int *socket_list, int socket_nmbr, int flags, uint8_t fill,
				int packets_per_write, cs2_config_send_fn send, void *arg,
				const struct cs2_config_document *document);
int cs2_config_send_stream(char *filename, char *config_dir, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg);
/* Takes ownership of data, including on failure. */
struct cs2_config_stream *cs2_core_make_config_stream(uint32_t canid, char *data,
						      size_t length, uint8_t header_dlc);
struct cs2_config_stream *cs2_core_make_compressed_config_stream(uint32_t canid,
								 const char *data, size_t length);
int cs2_core_queue_config_stream(struct cs2_core_t *core, struct cs2_config_stream *stream,
				 enum cs2_core_source source, int tcp_socket, unsigned char *frame);
void cs2_config_stream_close(struct cs2_core_t *core);
void cs2_config_stream_disconnected(struct cs2_core_t *core, int tcp_socket);
void cs2_config_stream_service(struct cs2_core_t *core);

#endif
