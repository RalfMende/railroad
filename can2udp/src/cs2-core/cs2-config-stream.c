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
#include <limits.h>
#include <zlib.h>

#define windowBits 15

struct cs2_config_stream {
    unsigned char *data;
    size_t length;
    size_t offset;
    uint32_t canid;
    uint16_t crc;
    uint8_t header_dlc;
    uint8_t header_extra;
    int header_sent;
    struct cs2_config_stream *next;
};

static int cs2_config_stream_next(struct cs2_config_stream *stream, unsigned char *frame) {
    uint32_t value = htonl(stream->canid);
    size_t padded_length = (stream->length + 7) & ~(size_t)7;

    if (stream->header_sent && stream->offset >= padded_length)
	return 0;
    memset(frame, 0, CAN_ENCAP_SIZE);
    memcpy(frame, &value, 4);
    if (!stream->header_sent) {
	uint16_t crc = htons(stream->crc);
	value = htonl((uint32_t)stream->length);
	frame[4] = stream->header_dlc;
	memcpy(&frame[5], &value, 4);
	memcpy(&frame[9], &crc, 2);
	if (stream->header_dlc == 7)
	    frame[11] = stream->header_extra;
	stream->header_sent = 1;
    } else {
	frame[4] = 8;
	memcpy(&frame[5], stream->data + stream->offset, 8);
	stream->offset += 8;
    }
    return 1;
}

static int cs2_config_stream_abort(struct cs2_config_data_t *config_data,
				  cs2_config_send_fn send, void *arg,
				  cs2_config_complete_fn failed) {
    config_data->start = 0;
    config_data->stream = 0;
    free(config_data->stream_data);
    config_data->stream_data = NULL;
    free(config_data->decoded_data);
    config_data->decoded_data = NULL;
    if (failed)
	failed(config_data, send, arg);
    else
	config_data->state = CS2_STATE_INACTIVE;
    return 0;
}

static int cs2_config_stream_complete(struct cs2_config_data_t *config_data,
				      cs2_config_send_fn send, void *arg,
				      cs2_config_complete_fn complete,
				      cs2_config_complete_fn failed) {
    uint16_t crc = CRCCCITT(config_data->stream_data, config_data->stream_padded_size, 0xFFFF);
    z_stream strm = { 0 };
    int result;

    if (crc != config_data->crc) {
	syslog(LOG_ERR, "%s: config stream CRC mismatch: expected 0x%04x, got 0x%04x\n",
	       __func__, config_data->crc, crc);
	return cs2_config_stream_abort(config_data, send, arg, failed);
    }
    if (config_data->stream_encoding == CS2_CONFIG_ENCODING_RAW)
	config_data->decoded_size = config_data->stream_size;
    config_data->decoded_data = malloc(config_data->decoded_size ? config_data->decoded_size : 1);
    if (!config_data->decoded_data) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate decoded config stream:", strerror(errno));
	return cs2_config_stream_abort(config_data, send, arg, failed);
    }
    if (config_data->stream_encoding == CS2_CONFIG_ENCODING_RAW) {
	if (config_data->decoded_size)
	    memcpy(config_data->decoded_data, config_data->stream_data, config_data->decoded_size);
    } else {
	result = inflateInit(&strm);
	if (result != Z_OK) {
	    syslog(LOG_ERR, "%s: can't initialize config decompression: %d\n", __func__, result);
	    return cs2_config_stream_abort(config_data, send, arg, failed);
	}
	strm.avail_in = config_data->stream_size - 4;
	strm.avail_out = config_data->decoded_size ? config_data->decoded_size : 1;
	strm.next_in = config_data->stream_data + 4;
	strm.next_out = config_data->decoded_data;
	result = inflate(&strm, Z_FINISH);
	if (result != Z_STREAM_END ||
	    strm.total_out != (unsigned int)config_data->decoded_size ||
	    strm.total_in != (unsigned int)(config_data->stream_size - 4)) {
	    syslog(LOG_ERR, "%s: invalid compressed config stream: %d\n", __func__, result);
	    (void)inflateEnd(&strm);
	    return cs2_config_stream_abort(config_data, send, arg, failed);
	}
	result = inflateEnd(&strm);
	if (result != Z_OK) {
	    syslog(LOG_ERR, "%s: can't finish config decompression: %d\n", __func__, result);
	    return cs2_config_stream_abort(config_data, send, arg, failed);
	}
    }
    config_data->start = 0;
    config_data->stream = 0;
    result = complete(config_data, send, arg);
    free(config_data->stream_data);
    config_data->stream_data = NULL;
    free(config_data->decoded_data);
    config_data->decoded_data = NULL;
    return result;
}

int cs2_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *netframe,
			  enum cs2_config_encoding encoding, cs2_config_send_fn send,
			  void *arg, cs2_config_complete_fn complete,
			  cs2_config_complete_fn failed) {
    uint32_t length;
    uint16_t hash, crc;
    size_t padded_length;

    if (netframe[0] != 0 || netframe[1] != (CS2_CMD_CONFIG_STREAM << 1))
	return 1;
    if (encoding != CS2_CONFIG_ENCODING_RAW && encoding != CS2_CONFIG_ENCODING_ZLIB) {
	syslog(LOG_ERR, "%s: invalid config stream encoding\n", __func__);
	return cs2_config_stream_abort(config_data, send, arg, failed);
    }
    memcpy(&hash, &netframe[2], sizeof(hash));
    hash = ntohs(hash);
    if ((config_data->start || config_data->stream) && hash != config_data->stream_hash) {
	syslog(LOG_DEBUG, "%s: ignoring config stream frame with another hash 0x%04x\n", __func__, hash);
	return 1;
    }
    if ((config_data->start || config_data->stream) && encoding != config_data->stream_encoding) {
	syslog(LOG_ERR, "%s: config stream encoding changed during reception\n", __func__);
	return cs2_config_stream_abort(config_data, send, arg, failed);
    }
    if ((netframe[4] == 6 && hash == config_data->guihash) || netframe[4] == 7) {
	memcpy(&length, &netframe[5], sizeof(length));
	length = ntohl(length);
	if (length > MAX_CONFIG_STREAM_SIZE ||
	    (encoding == CS2_CONFIG_ENCODING_ZLIB && length < 4)) {
	    syslog(LOG_ERR, "%s: invalid config stream size %u\n", __func__, length);
	    return cs2_config_stream_abort(config_data, send, arg, failed);
	}
	padded_length = ((size_t)length + 7) & ~(size_t)7;
	free(config_data->stream_data);
	free(config_data->decoded_data);
	config_data->decoded_data = NULL;
	config_data->stream_data = malloc(padded_length ? padded_length : 1);
	if (!config_data->stream_data) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate config stream:", strerror(errno));
	    return cs2_config_stream_abort(config_data, send, arg, failed);
	}
	memcpy(&crc, &netframe[9], sizeof(crc));
	config_data->crc = ntohs(crc);
	config_data->stream_size = length;
	config_data->stream_remaining = length;
	config_data->stream_padded_size = padded_length;
	config_data->stream_hash = hash;
	config_data->stream_encoding = encoding;
	config_data->stream_offset = 0;
	config_data->start = 1;
	config_data->stream = 0;
	if (!length)
	    return cs2_config_stream_complete(config_data, send, arg, complete, failed);
    } else if (netframe[4] == 8 && (config_data->start || config_data->stream)) {
	if (config_data->start && encoding == CS2_CONFIG_ENCODING_ZLIB) {
	    memcpy(&length, &netframe[5], sizeof(length));
	    length = ntohl(length);
	    if (length > MAX_CONFIG_STREAM_SIZE) {
		syslog(LOG_ERR, "%s: decoded config stream size %u exceeds limit\n", __func__, length);
		return cs2_config_stream_abort(config_data, send, arg, failed);
	    }
	    config_data->decoded_size = length;
	}
	memcpy(config_data->stream_data + config_data->stream_offset, &netframe[5], 8);
	config_data->stream_offset += 8;
	config_data->start = 0;
	config_data->stream = 1;
	if (config_data->stream_remaining <= 8)
	    return cs2_config_stream_complete(config_data, send, arg, complete, failed);
	config_data->stream_remaining -= 8;
    } else if ((config_data->start || config_data->stream) &&
	       netframe[4] != 6 && netframe[4] != 7 && netframe[4] != 8) {
	syslog(LOG_ERR, "%s: abort config data stream - unexpected DLC %d\n", __func__, netframe[4]);
	return cs2_config_stream_abort(config_data, send, arg, failed);
    }
    return 1;
}

int cs2_config_send_stream_data(const uint8_t *data, size_t length, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg) {
    struct cs2_config_stream *stream;
    unsigned char frames[MAXMTU];
    int rc = 0;

    if (packets_per_write < 1 || packets_per_write > MAXMTU / CAN_ENCAP_SIZE) {
	syslog(LOG_ERR, "%s: invalid packet batch size %d\n", __func__, packets_per_write);
	return -1;
    }
    if ((!data && length) || length > MAX_CONFIG_STREAM_SIZE) {
	syslog(LOG_ERR, "%s: invalid or oversized configuration data\n", __func__);
	return -1;
    }
    if (flags & COMPRESSED) {
	stream = cs2_core_make_compressed_config_stream(canid, data ? (const char *)data : "", length);
    } else {
	char *copy = malloc(length ? length : 1);
	if (!copy) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate config stream:", strerror(errno));
	    return -1;
	}
	if (length)
	    memcpy(copy, data, length);
	stream = cs2_core_make_config_stream(canid, copy, length, 6);
    }
    if (!stream)
	return -1;
    if (flags & BCCHANGE) {
	stream->header_dlc = 7;
	stream->header_extra = fill;
    }
    for (int sn = 0; sn < socket_nmbr; sn++) {
	int n_packets;
	if (socket_list[sn] < 0)
	    continue;
	stream->header_sent = 0;
	stream->offset = 0;
	cs2_config_stream_next(stream, frames);
	if (send(arg, socket_list[sn], frames, CAN_ENCAP_SIZE)) {
	    syslog(LOG_ERR, "%s: can't send config stream header for fd %d\n",
		   __func__, socket_list[sn]);
	    rc = -1;
	    continue;
	}
	do {
	    n_packets = 0;
	    while (n_packets < packets_per_write &&
		   cs2_config_stream_next(stream, frames + n_packets * CAN_ENCAP_SIZE))
		n_packets++;
	    if (n_packets && send(arg, socket_list[sn], frames, n_packets * CAN_ENCAP_SIZE)) {
		syslog(LOG_ERR, "%s: can't send config stream data for fd %d\n",
		       __func__, socket_list[sn]);
		rc = -1;
		break;
	    }
	} while (n_packets == packets_per_write);
    }
    free(stream->data);
    free(stream);
    return rc;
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

struct cs2_config_stream *cs2_core_make_compressed_config_change_stream(
	uint32_t canid, const char *data, size_t length, uint8_t fill) {
    struct cs2_config_stream *stream =
	cs2_core_make_compressed_config_stream(canid, data, length);

    if (stream) {
	stream->header_dlc = 7;
	stream->header_extra = fill;
    }
    return stream;
}

void cs2_config_stream_free(struct cs2_config_stream *stream) {
    free(stream->data);
    free(stream);
}

void cs2_config_stream_enqueue(struct cs2_core_t *core, struct cs2_config_stream *stream) {
    struct cs2_config_stream **tail;
    tail = &core->config_streams;
    while (*tail)
	tail = &(*tail)->next;
    *tail = stream;
}

void cs2_config_stream_close(struct cs2_core_t *core) {
    while (core->config_streams) {
	struct cs2_config_stream *stream = core->config_streams;
	core->config_streams = stream->next;
	cs2_config_stream_free(stream);
    }
}

void cs2_config_stream_service(struct cs2_core_t *core) {
    while (core->config_streams && core->io.can_free(core->io.arg) > 0) {
	struct cs2_config_stream *stream = core->config_streams;
	unsigned char frame[CAN_ENCAP_SIZE];
	size_t padded_length = (stream->length + 7) & ~(size_t)7;

	cs2_config_stream_next(stream, frame);
	if (cs2_core_enqueue_can_frame(core, frame) < 0 ||
	    stream->offset >= padded_length) {
	    core->config_streams = stream->next;
	    cs2_config_stream_free(stream);
	}
    }
}
