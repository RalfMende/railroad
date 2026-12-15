#ifndef CS2_CONFIG_STREAM_H
#define CS2_CONFIG_STREAM_H

#include "cs2-core.h"

#define MAX_CONFIG_STREAM_SIZE (4 * 1024 * 1024)

typedef int (*cs2_config_send_fn)(void *arg, int destination, unsigned char *data, int length);
/* Decoded data is borrowed and valid only until the completion callback returns. */
typedef int (*cs2_config_complete_fn)(struct cs2_config_data_t *config_data,
				      cs2_config_send_fn send, void *arg);

struct cs2_config_stream;

int cs2_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *netframe,
			  enum cs2_config_encoding encoding, cs2_config_send_fn send,
			  void *arg, cs2_config_complete_fn complete,
			  cs2_config_complete_fn failed);
int cs2_config_send_stream_data(const uint8_t *data, size_t length, uint32_t canid,
				int *socket_list, int socket_nmbr, int flags, uint8_t fill,
				int packets_per_write, cs2_config_send_fn send, void *arg);
/* Takes ownership of data, including on failure. */
struct cs2_config_stream *cs2_core_make_config_stream(uint32_t canid, char *data,
						      size_t length, uint8_t header_dlc);
struct cs2_config_stream *cs2_core_make_compressed_config_stream(uint32_t canid,
								 const char *data, size_t length);
struct cs2_config_stream *cs2_core_make_compressed_config_change_stream(
	uint32_t canid, const char *data, size_t length, uint8_t fill);
void cs2_config_stream_free(struct cs2_config_stream *stream);
void cs2_config_stream_enqueue(struct cs2_core_t *core, struct cs2_config_stream *stream);
void cs2_config_stream_close(struct cs2_core_t *core);
void cs2_config_stream_service(struct cs2_core_t *core);

#endif
