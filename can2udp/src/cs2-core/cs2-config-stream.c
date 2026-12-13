/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include "cs2-config-stream.h"
#include "cs2-core-internal.h"
#include "cs2-can-protocol.h"
#include "read-cs2-config.h"
#include <limits.h>
#include <zlib.h>

#define windowBits 15

#define CALL_ZLIB(x) do { \
    int status = (x); \
    if (status < 0) { \
        fprintf(stderr, "%s:%d: zlib error %d\n", __FILE__, __LINE__, status); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

struct cs2_config_stream {
    unsigned char *data;
    size_t length;
    size_t offset;
    uint32_t canid;
    uint16_t crc;
    uint8_t header_dlc;
    int header_sent;
    enum cs2_core_source source;
    int tcp_socket;
    struct cs2_config_stream *next;
};

int cs2_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *netframe,
			  cs2_config_send_fn send, void *arg, cs2_config_complete_fn complete) {
    unsigned int temp;
    uint16_t hash;

    if (netframe[0] != 0 || netframe[1] != (CS2_CMD_CONFIG_STREAM << 1))
	return 1;
    memcpy(&hash, &netframe[2], sizeof(hash));
    hash = ntohs(hash);
    if ((config_data->start || config_data->stream) && hash != config_data->stream_hash) {
	syslog(LOG_DEBUG, "%s: ignoring config stream frame with another hash 0x%04x\n", __func__, hash);
	return 1;
    }

    if ((netframe[4] == 6 && hash == config_data->guihash) || netframe[4] == 7) {
	memcpy(&temp, &netframe[5], 4);
	temp = ntohl(temp);
	if (temp > MAX_CONFIG_STREAM_SIZE) {
	    syslog(LOG_ERR, "%s: abort config data stream - announced deflated size 0x%08x exceeds limit\n",
		   __func__, temp);
	    config_data->start = 0;
	    config_data->stream = 0;
	    config_data->state = CS2_STATE_INACTIVE;
	    free(config_data->deflated_data);
	    config_data->deflated_data = NULL;
	    free(config_data->inflated_data);
	    config_data->inflated_data = NULL;
	    return 0;
	}
	config_data->deflated_size = temp;
	config_data->deflated_size_counter = config_data->deflated_size;

	memcpy(&temp, &netframe[9], 2);
	config_data->crc = ntohs(temp);
	if (config_data->verbose)
	    printf("\nstart of config - deflated size: 0x%08x crc 0x%04x\n", config_data->deflated_size, config_data->crc);

	config_data->start = 1;
	config_data->stream = 0;
	config_data->stream_hash = hash;
	/* we alloc 8 bytes more to be sure that it fits */
	config_data->deflated_data = realloc(config_data->deflated_data, config_data->deflated_size + 16);
	if (config_data->deflated_data == NULL) {
	    fprintf(stderr, "can't malloc deflated config data buffer - size 0x%04x\n", config_data->deflated_size + 8);
	    exit(EXIT_FAILURE);
	}
	/* deflated data index */
	config_data->ddi = 0;

    } else if (netframe[4] == 8) {
	if (config_data->start) {
	    memcpy(&temp, &netframe[5], 4);
	    temp = ntohl(temp);
	    if (temp > MAX_CONFIG_STREAM_SIZE) {
		syslog(LOG_ERR, "%s: abort config data stream - announced inflated size 0x%08x exceeds limit\n",
		       __func__, temp);
		config_data->start = 0;
		config_data->stream = 0;
		config_data->state = CS2_STATE_INACTIVE;
		free(config_data->deflated_data);
		config_data->deflated_data = NULL;
		free(config_data->inflated_data);
		config_data->inflated_data = NULL;
		return 0;
	    }
	    config_data->inflated_size = temp;
	    config_data->inflated_data = realloc(config_data->inflated_data,
						 config_data->inflated_size ? config_data->inflated_size : 1);
	    if (config_data->inflated_data == NULL) {
		fprintf(stderr, "can't malloc inflated config data buffer - size 0x%04x\n", config_data->inflated_size);
		exit(EXIT_FAILURE);
	    }
	    config_data->start = 0;
	    config_data->stream = 1;
	    memcpy(&config_data->deflated_data[0], &netframe[5], 8);
	    config_data->ddi = 8;
	    config_data->deflated_size_counter -= 8;
	} else if (config_data->stream) {
	    if (config_data->ddi + 8 > config_data->deflated_size + 16) {
		syslog(LOG_ERR, "%s: abort config data stream - received more data than announced\n", __func__);
		config_data->start = 0;
		config_data->stream = 0;
		config_data->state = CS2_STATE_INACTIVE;
		free(config_data->deflated_data);
		config_data->deflated_data = NULL;
		free(config_data->inflated_data);
		config_data->inflated_data = NULL;
		return 0;
	    }
	    memcpy(&config_data->deflated_data[config_data->ddi], &netframe[5], 8);
	    config_data->ddi += 8;
	    if (config_data->deflated_size_counter <= 8) {
		config_data->stream = 0;
		config_data->deflated_stream_size = config_data->ddi;
		return complete(config_data, send, arg);
	    } else {
		config_data->deflated_size_counter -= 8;
	    }
	}
    } else if ((config_data->start || config_data->stream) &&
	       (netframe[4] != 6) && (netframe[4] != 7) && (netframe[4] != 8)) {
	/* spec: only DLC 6/7 (stream start) and 8 (data) are valid - any other
	   DLC within a config data stream aborts the reception */
	syslog(LOG_ERR, "%s: abort config data stream - unexpected DLC %d\n", __func__, netframe[4]);
	config_data->start = 0;
	config_data->stream = 0;
	config_data->state = CS2_STATE_INACTIVE;
	free(config_data->deflated_data);
	config_data->deflated_data = NULL;
	free(config_data->inflated_data);
	config_data->inflated_data = NULL;
	return 0;
    }
    return 1;
}

static void strm_init(z_stream * strm) {
    strm->zalloc = Z_NULL;
    strm->zfree = Z_NULL;
    strm->opaque = Z_NULL;
    CALL_ZLIB(deflateInit2(strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY));
}

int cs2_config_send_stream_data(char *filename, char *config_dir, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg,
			   const struct cs2_config_document *document) {
    uint32_t temp32, canid_be, nbytes = 0;
    uint8_t *config;
    uint8_t *out;
    z_stream strm;
    uLong deflate_capacity;
    int inflated_size, deflated_size, padded_nbytes, i, src_i, n_packets;
    uint16_t crc, temp16;
    uint8_t netframe[MAXMTU];
    int rc = 0;

    if (document) {
	if (document->length > MAX_CONFIG_STREAM_SIZE ||
	    document->length > UINT32_MAX) {
	    syslog(LOG_ERR, "%s: configuration is too large\n", __func__);
	    return -1;
	}
	nbytes = (uint32_t)document->length;
	config = malloc(nbytes ? nbytes : 1);
	if (config)
	    memcpy(config, document->data, nbytes);
    } else {
	config = cs2_config_read_file(filename, config_dir, &nbytes);
    }
    if (config == NULL) {
	fprintf(stderr, "%s: error reading config %s\n", __func__, filename);
	syslog(LOG_ERR, "%s: error reading config %s\n", __func__, filename);
	return -1;
    }

    if (flags & COMPRESSED) {
	strm_init(&strm);
	deflate_capacity = deflateBound(&strm, nbytes);
	if (deflate_capacity > INT_MAX - 12 ||
	    deflate_capacity > SIZE_MAX - 11) {
	    deflateEnd(&strm);
	    syslog(LOG_ERR, "%s: compressed configuration is too large\n", __func__);
	    free(config);
	    return -1;
	}
	out = (uint8_t *)calloc((size_t)deflate_capacity + 11, 1);
	if (out == NULL) {
	    fprintf(stderr, "%s: error calloc failed creating deflation buffer\n", __func__);
	    syslog(LOG_ERR, "%s: error calloc failed creating deflation buffer\n", __func__);
	    deflateEnd(&strm);
	    free(config);
	    return -1;
	}
	strm.next_in = config;
	strm.avail_in = nbytes;
	strm.avail_out = (uInt)deflate_capacity;
	/* store deflated file beginning at byte 5 */
	strm.next_out = &out[4];
	i = deflate(&strm, Z_FINISH);
	deflated_size = (int)(deflate_capacity - strm.avail_out);
	deflateEnd(&strm);
	free(config);
	if (i != Z_STREAM_END) {
	    fprintf(stderr, "%s: bad status %d when compressing file %s\n", __func__, i, filename);
	    syslog(LOG_ERR, "%s: bad status %d when compressing file %s\n", __func__, i, filename);
	    free(out);
	    return -1;
	}

	/* now prepare the send buffer */
	inflated_size = htonl(nbytes);
	memcpy(out, &inflated_size, 4);
	/* prepare padding */
	padded_nbytes = deflated_size + 4;
	if (padded_nbytes % 8) {
	    padded_nbytes += 8 - (padded_nbytes % 8);
	}

	for (i = deflated_size + 4; i < padded_nbytes; i++) {
	    out[i] = 0;
	}

	crc = CRCCCITT(out, padded_nbytes, 0xffff);
	/* printf("%s: canid 0x%08x filesize %d deflated size: %d crc 0x%04x\n", __func__, canid, nbytes, deflated_size, crc); */
	memset(netframe, 0, MAXMTU);
	/* prepare first CAN frame   */
	/* delete response bit and set canid to config data stream */
	canid_be = htonl((canid & 0xFFFEFFFFUL) | 0x00020000UL);

	// repeat from here in case of broadcast
	for (int sn = 0; sn < socket_nmbr; sn++) {	/* check all clients for data */
	    if (socket_list[sn] < 0)
		continue;

	    memcpy(&netframe[0], &canid_be, 4);
	    /* CAN DLC is 6 */
	    netframe[4] = 0x06;
	    temp32 = htonl(deflated_size + 4);
	    memcpy(&netframe[5], &temp32, 4);
	    temp16 = htons(crc);
	    memcpy(&netframe[9], &temp16, 2);
	    netframe[11] = 0x00;
	    netframe[12] = 0x00;
	    if (flags & BCCHANGE) {
		netframe[4] = 0x07;
		netframe[11] = fill;
	    }
	    /* TCP frames are queued; UDP frames are sent individually. */
	    if (send(arg, socket_list[sn], netframe, CAN_ENCAP_SIZE)) {
		syslog(LOG_ERR, "%s: can't send config stream header for fd %d\n", __func__, socket_list[sn]);
		rc = -1;
		continue;
	    }

	    /* loop until all packets are queued */
	    src_i = 0;
	    do {
		n_packets = 0;
		i = 0;
		do {
		    memcpy(&netframe[i], &canid_be, 4);
		    i += 4;
		    /* CAN DLC is always 8 */
		    netframe[i] = 0x08;
		    i++;
		    memcpy(&netframe[i], &out[src_i], 8);
		    i += 8;
		    src_i += 8;
		    n_packets++;
		} while ((src_i < padded_nbytes) && (n_packets < packets_per_write));

		if (send(arg, socket_list[sn], netframe, i)) {
		    syslog(LOG_ERR, "%s: can't send config stream data for fd %d\n", __func__, socket_list[sn]);
		    rc = -1;
		    break;
		}
	    } while (src_i < padded_nbytes);
#if 0
	    /* print compressed data */
	    temp32 = i;
	    for (i = 0; i < temp32; i++) {
		if ((i % CAN_ENCAP_SIZE) == 0) {
		    printf("\n");
		}
		printf("%02x ", netframe[i]);
	    }
	    printf("\n");
#endif
	}
	free(out);
    }
    return rc;
}

int cs2_config_send_stream(char *filename, char *config_dir, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg) {
    return cs2_config_send_stream_data(filename, config_dir, canid, socket_list, socket_nmbr,
				       flags, fill, packets_per_write, send, arg, NULL);
}


struct cs2_config_stream *cs2_core_make_config_stream(
	uint32_t canid, char *data, size_t length, uint8_t header_dlc) {
    struct cs2_config_stream *stream;
    unsigned char *padded;
    size_t padded_length;

    if (length > UINT32_MAX - 7 || length > SIZE_MAX - 7) {
	syslog(LOG_ERR, "%s: config stream is too large\n", __func__);
	free(data);
	return NULL;
    }
    padded_length = (length + 7) & ~(size_t)7;
    padded = realloc(data, padded_length ? padded_length : 1);
    if (!padded) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate config stream:", strerror(errno));
	free(data);
	return NULL;
    }
    memset(padded + length, 0, padded_length - length);
    stream = calloc(1, sizeof(*stream));
    if (!stream) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate config stream state:", strerror(errno));
	free(padded);
	return NULL;
    }
    stream->data = padded;
    stream->length = length;
    stream->canid = (canid & 0xFFFEFFFFUL) | 0x00020000UL;
    stream->crc = CRCCCITT(padded, padded_length, 0xFFFF);
    stream->header_dlc = header_dlc;
    return stream;
}

struct cs2_config_stream *cs2_core_make_compressed_config_stream(
	uint32_t canid, const char *data, size_t length) {
    z_stream strm = { 0 };
    unsigned char *compressed;
    uLong capacity;
    size_t compressed_length;
    uint32_t inflated_length;
    int result;

    if (length > MAX_CONFIG_STREAM_SIZE || length > UINT_MAX) {
	syslog(LOG_ERR, "%s: status stream is too large\n", __func__);
	return NULL;
    }
    result = deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
			  windowBits, 8, Z_DEFAULT_STRATEGY);
    if (result != Z_OK) {
	syslog(LOG_ERR, "%s: can't initialize status compression: %d\n", __func__, result);
	return NULL;
    }
    capacity = deflateBound(&strm, (uLong)length);
    if (capacity > UINT_MAX - 4 || capacity > SIZE_MAX - 4) {
	deflateEnd(&strm);
	syslog(LOG_ERR, "%s: compressed status stream is too large\n", __func__);
	return NULL;
    }
    compressed = malloc((size_t)capacity + 4);
    if (!compressed) {
	deflateEnd(&strm);
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate compressed status stream:", strerror(errno));
	return NULL;
    }
    inflated_length = htonl((uint32_t)length);
    memcpy(compressed, &inflated_length, sizeof(inflated_length));
    strm.next_in = (Bytef *)data;
    strm.avail_in = (uInt)length;
    strm.next_out = compressed + 4;
    strm.avail_out = (uInt)capacity;
    result = deflate(&strm, Z_FINISH);
    compressed_length = (size_t)capacity - strm.avail_out;
    if (deflateEnd(&strm) != Z_OK || result != Z_STREAM_END) {
	syslog(LOG_ERR, "%s: can't compress status stream: %d\n", __func__, result);
	free(compressed);
	return NULL;
    }
    return cs2_core_make_config_stream(canid, (char *)compressed,
				       compressed_length + 4, 6);
}

int cs2_core_queue_config_stream(struct cs2_core_t *core,
					struct cs2_config_stream *stream,
					enum cs2_core_source source, int tcp_socket,
					unsigned char *frame) {
    struct cs2_config_stream **tail;

    frame[1] |= 1;
    if (cs2_core_send_config_response(core, source, tcp_socket, frame) < 0) {
	free(stream->data);
	free(stream);
	return -1;
    }
    stream->source = source;
    stream->tcp_socket = tcp_socket;
    tail = &core->config_streams;
    while (*tail)
	tail = &(*tail)->next;
    *tail = stream;
    return 0;
}

void cs2_config_stream_close(struct cs2_core_t *core) {
    while (core->config_streams) {
	struct cs2_config_stream *stream = core->config_streams;
	core->config_streams = stream->next;
	free(stream->data);
	free(stream);
    }
}

void cs2_config_stream_disconnected(struct cs2_core_t *core, int tcp_socket) {
    struct cs2_config_stream **stream = &core->config_streams;

    while (*stream) {
	struct cs2_config_stream *current = *stream;
	if (current->source != CS2_SRC_TCP || current->tcp_socket != tcp_socket) {
	    stream = &current->next;
	    continue;
	}
	*stream = current->next;
	free(current->data);
	free(current);
    }
}

void cs2_config_stream_service(struct cs2_core_t *core) {
    /* Leave TCP queue space for other traffic while a large stream drains. */
    while (core->config_streams &&
	   (core->config_streams->source != CS2_SRC_CAN || core->io.can_free(core->io.arg) > 0) &&
	   (core->config_streams->source != CS2_SRC_TCP ||
	    core->io.tcp_pending(core->io.arg, core->config_streams->tcp_socket) <
		TCP_TX_QUEUE_MAX / 2)) {
	struct cs2_config_stream *stream = core->config_streams;
	unsigned char frame[CAN_ENCAP_SIZE] = { 0 };
	uint32_t value = htonl(stream->canid);
	size_t padded_length = (stream->length + 7) & ~(size_t)7;

	memcpy(frame, &value, 4);
	if (!stream->header_sent) {
	    uint16_t crc = htons(stream->crc);
	    value = htonl((uint32_t)stream->length);
	    frame[4] = stream->header_dlc;
	    memcpy(&frame[5], &value, 4);
	    memcpy(&frame[9], &crc, 2);
	    stream->header_sent = 1;
	} else {
	    frame[4] = 8;
	    memcpy(&frame[5], stream->data + stream->offset, 8);
	    stream->offset += 8;
	}
	if (cs2_core_send_config_response(core, stream->source, stream->tcp_socket, frame) < 0 ||
	    stream->offset >= padded_length) {
	    core->config_streams = stream->next;
	    free(stream->data);
	    free(stream);
	}
    }
}
