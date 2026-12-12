/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

/* CS2 protocol emulation core (split out of can2lan.c):
 * CAN member ping handling, MFX locomotive registration, MS2 config data
 * requests/streams and the config clone state machine. The core never touches
 * sockets itself; it delegates all frame I/O to the gateway callbacks.
 */

#include "cs2-core.h"
#include "ascii-frame.h"
#include "read-cs2-config.h"
#include "mfx-symbols.h"
#include <fcntl.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <zlib.h>

static char *CAN_FORMAT_STRG     = "      CAN->   0x%08X R [%d]";
static char *NET_UDP_FORMAT_STRG = "      UDP->   0x%08X   [%d]";
static char *NET_TCP_FORMAT_STRG = "      TCP->   0x%08X   [%d]";

static char *BROADCAST_C0NFIG_UPDATE = "broadcast_update.cs2";

/* master mode: interval of the periodic CAN member ping in seconds */
#define PING_TIME 10

/* command 0x1B "Bootloader CAN gebunden" (service), sent before every CAN
   member ping with DLC 0 as observed on the CS2 */
static unsigned char M_BOOTLOADER_CAN_BOUND[] =
    { 0x00, 0x36, 0x4B, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
/* Gleisbox (60113) start frame: enable all loco protocols */
static unsigned char M_GLEISBOX_ALL_PROTO_ENABLE[] =
    { 0x00, 0x00, 0x03, 0x01, 0x06, 0x00, 0x00, 0x00, 0x00, 0x08, 0x07, 0x00, 0x00 };
/* command 0x18 "Softwarestand Anfrage / Teilnehmer Ping", DLC 0: query all
   CAN bus members (also sent to TCP clients with the periodic master ping) */
unsigned char M_SOFTWARE_VERSION_REQUEST_MEMBER_PING[] =
    { 0x00, 0x30, 0x4B, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
/* TODO: Replace the captured CS2 UID, hash and software version with a unique
   SRSEII identity. Do not use this identity on the same bus as that CS2. */
static unsigned char M_MASTER_PING_ANSWER[] =
    { 0x00, 0x31, 0x4B, 0x0F, 0x08, 0x03, 0xCC, 0x8A, 0xC3, 0x02, 0x06, 0xFF, 0xFF };
/* fake CS2 ping answers of further bus members, sent in slave mode */
static unsigned char M_CAN_PING_CS2_1[] =
    { 0x00, 0x31, 0x63, 0x4A, 0x08, 0x00, 0x00, 0x00, 0x00, 0x04, 0x02, 0xFF, 0xF0 };
static unsigned char M_CAN_PING_CS2_2[] =
    { 0x00, 0x31, 0x63, 0x4B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x03, 0x44, 0x00, 0x00 };
/* our CAN member ping answer (slave mode): response bit set, DLC 8,
   SW version 0x0402, device id 0xFFFF (CS2-GUI) */
static unsigned char M_CAN_PING_CS2_3[] =
    { 0x00, 0x31, 0x03, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x04, 0x02, 0xFF, 0xFF };
static unsigned char M_PING_RESPONSE[] =
    { 0x00, 0x30, 0x00, 0x00, 0x00 };

/* config data stream commands */
static unsigned char GETCONFIG[]      = { 0x00, 0x40, 0xaf, 0x7e, 0x08 };
static unsigned char GETCONFIG_DATA[] = { 0x00, 0x42, 0x03, 0x00, 0x08 };

/* config request name -> local config file */
static char *cs2_configs[][2] = {
    { "loks", "lokomotive.cs2" },
    { "mags", "magnetartikel.cs2" },
    { "fs", "fahrstrassen.cs2" },
    { "gbs", "gleisbild.cs2" },
    { "lokstat", "lokomotive.sr2" },
    { "magstat", "magnetartikel.sr2" },
    { "gbsstat", "gleisbild.sr2" },
    { "fsstat", "fahrstrassen.sr2" },
    { NULL, NULL },
};

char *ms2_configs[] = {
    "lokinfo",
    "loknamen",
    "maginfo",
    "lokdb",
    "lang",
    "ldbver",
    "langver",
    NULL
};

/* track pages of the local gleisbild.cs2, owned by the gateway */
extern char **page_name;

struct cs2_core_loco {
    struct loco_data_t config;
    unsigned int velocity;
    unsigned int direction;
};

struct cs2_config_record {
    size_t start;
    size_t end;
};

struct cs2_config_document {
    char *data;
    size_t length;
    struct cs2_config_record *records;
    size_t count;
};

enum cs2_mfx_stage {
    CS2_MFX_IDLE,
    CS2_MFX_WAIT_BIND,
    CS2_MFX_WAIT_VERIFY,
    CS2_MFX_WAIT_WRITE,
    CS2_MFX_WAIT_READ_DELAY,
    CS2_MFX_READING
};

struct cs2_mfx_registration {
    uint32_t uid;
    uint16_t sid;
    int is_new;
    int rebind;
    struct cs2_mfx_registration *next;
};

struct cs2_mfx_state {
    enum cs2_mfx_stage stage;
    struct cs2_mfx_registration *active;
    struct cs2_mfx_registration *pending;
    struct cs2_mfx_registration **pending_tail;
    uint64_t read_after_ms;
    uint32_t loc_id;
    uint16_t read_cv;
    uint8_t read_index;
    uint8_t ca_type;
    uint8_t block_type;
    uint8_t group_count;
    uint8_t ca_count;
    uint16_t block_start;
    uint8_t blocks[63];
    size_t block_count;
    size_t next_block;
    unsigned int block_starts[MAX_MFX_BLOCKS];
    uint8_t block_seen[MAX_MFX_BLOCKS];
    unsigned int block_map_count;
    int block_map_valid;
    char name[17];
    size_t name_length;
    size_t function_count;
    uint8_t current_function;
    uint8_t function_symbols[MAX_LOCO_FUNCTIONS][3];
};

struct cs2_loknamen_request {
    uint16_t hash;
    enum cs2_core_source source;
    int tcp_socket;
    enum { CS2_NAMES, CS2_INFO_NAME1, CS2_INFO_NAME2, CS2_MAGINFO } kind;
    char name[17];
    struct cs2_loknamen_request *next;
};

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

static void cs2_core_mfx_initialize(struct cs2_core_t *core);
static void cs2_core_mfx_service(struct cs2_core_t *core);
static int cs2_core_mfx_next_block(struct cs2_core_t *core);

static void cs2_core_free_loco(struct cs2_core_loco *loco) {
    free(loco->config.name);
    free(loco->config.surname);
    free(loco->config.type);
    free(loco->config.icon);
    free(loco->config.mfxAdr);
}

static int cs2_core_add_loco(const struct loco_data_t *config, void *arg) {
    struct cs2_core_t *core = arg;
    struct cs2_core_loco *locos, loco = { 0 };

    loco.config = *config;
    loco.config.name = strdup(config->name);
    loco.config.surname = config->surname ? strdup(config->surname) : NULL;
    loco.config.type = config->type ? strdup(config->type) : NULL;
    loco.config.icon = config->icon ? strdup(config->icon) : NULL;
    loco.config.mfxAdr = config->mfxAdr ? malloc(sizeof(*config->mfxAdr)) : NULL;
    memset(&loco.config.hh, 0, sizeof(loco.config.hh));
    memset(&loco.config.hha, 0, sizeof(loco.config.hha));
    if (!loco.config.name || (config->surname && !loco.config.surname) ||
	(config->type && !loco.config.type) || (config->icon && !loco.config.icon) ||
	(config->mfxAdr && !loco.config.mfxAdr)) {
	cs2_core_free_loco(&loco);
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive data:", strerror(errno));
	return -1;
    }
    if (config->mfxAdr)
	*loco.config.mfxAdr = *config->mfxAdr;
    if (core->loco_count == SIZE_MAX / sizeof(*core->locos)) {
	cs2_core_free_loco(&loco);
	fprint_syslog(stderr, LOG_ERR, "too many locomotives");
	return -1;
    }
    locos = realloc(core->locos, (core->loco_count + 1) * sizeof(*core->locos));
    if (!locos) {
	cs2_core_free_loco(&loco);
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive state:", strerror(errno));
	return -1;
    }
    core->locos = locos;
    if (!loco.config.sid && config->type && strncmp(config->type, "mfx", 3) == 0)
	loco.config.sid = config->uid & 0x3FFF;
    loco.direction = 1;
    core->locos[core->loco_count++] = loco;
    return 0;
}

static void cs2_config_document_free(struct cs2_config_document *document) {
    if (!document)
	return;
    free(document->records);
    free(document->data);
    free(document);
}

static struct cs2_config_document *cs2_config_document_create(char *data, size_t length,
							       const char *entry) {
    struct cs2_config_document *doc = calloc(1, sizeof(*doc));
    size_t pos = 0, entry_len = strlen(entry);

    if (!doc) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate configuration:", strerror(errno));
	free(data);
	return NULL;
    }
    doc->data = data;
    doc->length = length;
    while (pos < length) {
	size_t start = pos, line_len;
	struct cs2_config_record *records;
	while (pos < length && data[pos] != '\n')
	    pos++;
	line_len = pos - start;
	if (line_len >= MAXSIZE) {
	    syslog(LOG_ERR, "%s: configuration line exceeds parser limit\n", __func__);
	    cs2_config_document_free(doc);
	    return NULL;
	}
	if (line_len && data[start + line_len - 1] == '\r')
	    line_len--;
	if (pos < length)
	    pos++;
	if (line_len != entry_len || memcmp(data + start, entry, entry_len))
	    continue;
	if (doc->count == SIZE_MAX / sizeof(*records))
	    goto failed;
	records = realloc(doc->records, (doc->count + 1) * sizeof(*records));
	if (!records)
	    goto failed;
	doc->records = records;
	if (doc->count)
	    doc->records[doc->count - 1].end = start;
	doc->records[doc->count].start = start;
	doc->records[doc->count++].end = length;
    }
    return doc;
failed:
    fprint_syslog_wc(stderr, LOG_ERR, "can't index configuration:", strerror(errno));
    cs2_config_document_free(doc);
    return NULL;
}

static struct cs2_config_document *cs2_config_document_load(const char *filename,
							     const char *entry) {
    FILE *input = fopen(filename, "rb"), *output;
    char buffer[8192], *data = NULL;
    size_t length = 0, n;
    int failed = 0;

    if (!input) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't open configuration:", strerror(errno));
	return NULL;
    }
    output = open_memstream(&data, &length);
    if (!output) {
	fclose(input);
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate configuration:", strerror(errno));
	return NULL;
    }
    while ((n = fread(buffer, 1, sizeof(buffer), input)) != 0)
	if (fwrite(buffer, 1, n, output) != n) {
	    failed = 1;
	    break;
	}
    if (ferror(input))
	failed = 1;
    if (fclose(input) != 0)
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed || memchr(data, '\0', length)) {
	syslog(LOG_ERR, "%s: invalid or unreadable configuration %s\n", __func__, filename);
	free(data);
	return NULL;
    }
    return cs2_config_document_create(data, length, entry);
}

static int cs2_core_load_locos(struct cs2_core_t *core, char *filename) {
    int result;
    delete_all_loco_data();
    if (core->loco_document)
	result = read_loco_memory_with_callback(core->loco_document->data,
						core->loco_document->length, cs2_core_add_loco, core);
    else
	result = read_loco_data_with_callback(filename, CONFIG_FILE, cs2_core_add_loco, core);
    if (result != 0) {
	syslog(LOG_ERR, "%s: can't read locomotive data from %s\n", __func__, filename);
	delete_all_loco_data();
	return -1;
    }
    return 0;
}

static void cs2_core_update_loco(struct cs2_core_t *core, uint32_t canid, unsigned char *frame) {
    uint32_t uid;
    unsigned int command = (canid >> 17) & 0xFF;
    size_t i;

    if (!(canid & 0x10000) || !((command == 0x04 && frame[4] == 6) ||
				 (command == 0x05 && frame[4] == 5)))
	return;
    memcpy(&uid, &frame[5], sizeof(uid));
    uid = ntohl(uid);
    for (i = 0; i < core->loco_count; i++) {
	struct cs2_core_loco *loco = &core->locos[i];
	if (loco->config.uid != uid)
	    continue;
	if (command == 0x04) {
	    unsigned int velocity = ((unsigned int)frame[9] << 8) | frame[10];
	    if (velocity <= 1023)
		loco->velocity = velocity;
	} else if (frame[9] >= 1 && frame[9] <= 3) {
	    unsigned int direction = frame[9] == 3 ? 3 - loco->direction : frame[9];
	    if (loco->direction != direction)
		loco->velocity = 0;
	    loco->direction = direction;
	}
    }
}

typedef int (*cs2_config_send_fn)(void *arg, int destination, unsigned char *data, int length);

#define CHUNK 0x8000
#define windowBits 15
#define MAX_CONFIG_STREAM_SIZE (4 * 1024 * 1024)

static unsigned char GETCONFIG_RESPONSE[] = { 0x00, 0x42, 0x03, 0x00, 0x06 };
char *rmcrlf(char *s, int slen);
void print_pages(char **page_name);

#define CALL_ZLIB(x) do { \
    int status = (x); \
    if (status < 0) { \
        fprintf(stderr, "%s:%d: zlib error %d\n", __FILE__, __LINE__, status); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static char **cs2_config_read_track_file(char *filename, char **page_name) {
    FILE *fp;
    int id = 0;
    int page = 0;
    char line[MAXLINE];

    syslog(LOG_NOTICE, "%s: read %s", __func__, filename);

    if ((fp = fopen(filename, "r")) != NULL) {
	while (fgets(line, MAXLINE, fp) != NULL) {
	    if (strstr(line, "seite") == line) {
		page = 1;
	    } else if (strstr(line, " .id=") == line) {
		id = strtoul(&line[5], NULL, 0);
	    } else if (strstr(line, " .name=") == line) {
		rmcrlf(line, MAXLINE);
		if (page) {
		    page_name[id] = calloc(strlen(&line[7]) + 5, 1);
		    if (page_name[id] == NULL) {
			fprint_syslog_wc(stderr, LOG_ERR, "error calloc failed creating config buffer for", filename);
			return NULL;
		    }
		    strcpy(page_name[id], &line[7]);
		    strcat(page_name[id], ".cs2");
		}
	    }
	}
	fclose(fp);
	/* EOF found, normal exit */
	return page_name;
    } else {
	fprintf(stderr, "%s: error reading file %s: %s\n", __func__, filename, strerror(errno));
	syslog(LOG_ERR, "%s: error reading file %s: %s\n", __func__, filename, strerror(errno));
	return NULL;
    }
}

static int cs2_config_inflate(struct cs2_config_data_t *config_data) {
    int ret;
    z_stream strm;

    if (config_data->deflated_size < 4)
	return Z_DATA_ERROR;

    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    strm.avail_in = 0;
    strm.next_in = Z_NULL;
    ret = inflateInit(&strm);
    if (ret != Z_OK)
	return ret;
    strm.avail_in = config_data->deflated_size - 4;
    strm.avail_out = config_data->inflated_size ? config_data->inflated_size : 1;
    strm.next_in = config_data->deflated_data + 4;
    strm.next_out = config_data->inflated_data;
    ret = inflate(&strm, Z_FINISH);
    if (ret == Z_STREAM_END && strm.total_out == (unsigned int)config_data->inflated_size &&
	strm.total_in == (unsigned int)(config_data->deflated_size - 4))
	ret = Z_OK;
    else if (ret >= Z_OK)
	ret = Z_DATA_ERROR;
    (void)inflateEnd(&strm);
    return ret;
}

static int cs2_config_write(struct cs2_config_data_t *config_data) {
    FILE *config_fp;
    uint16_t crc;
    int i, write_error = 0, saved_errno = 0;
    size_t written;
    char *filename;

    if (config_data->name == NULL) {
	fprintf(stderr, "\nunexpected config data stream received\n");
	syslog(LOG_ERR, "%s: unexpected config data stream received\n", __func__);
	free(config_data->deflated_data);
	config_data->deflated_data = NULL;
	free(config_data->inflated_data);
	config_data->inflated_data = NULL;
	return 0;
    }

    filename = calloc(MAXLINE, 1);
    if (filename == NULL) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't calloc:", strerror(errno));
	exit(EXIT_FAILURE);
    }
    strcpy(filename, config_data->dir);
    strcat(filename, config_data->name);

    crc = CRCCCITT(config_data->deflated_data, config_data->deflated_stream_size, 0xFFFF);

    if (config_data->verbose)
	printf("\n  writing to %s - size 0x%04x crc exp 0x%04x calc 0x%04x\n", config_data->name,
	       config_data->deflated_stream_size, config_data->crc, crc);

    if (crc != config_data->crc) {
	fprintf(stderr, "\n%s: CRC mismatch for %s - expected 0x%04x calculated 0x%04x, not writing file\n",
		__func__, config_data->name, config_data->crc, crc);
	syslog(LOG_ERR, "%s: CRC mismatch for %s - expected 0x%04x calculated 0x%04x, not writing file\n",
	       __func__, config_data->name, config_data->crc, crc);
	free(filename);
	free(config_data->deflated_data);
	config_data->deflated_data = NULL;
	free(config_data->inflated_data);
	config_data->inflated_data = NULL;
	return 0;
    }

    i = cs2_config_inflate(config_data);
    if (config_data->verbose)
	printf("inflate returned code %i\n", i);
    if (i != 0) {
	fprintf(stderr, "\n%s: inflate failed for %s - error %d, not writing file\n", __func__, config_data->name, i);
	syslog(LOG_ERR, "%s: inflate failed for %s - error %d, not writing file\n", __func__, config_data->name, i);
	free(filename);
	free(config_data->deflated_data);
	config_data->deflated_data = NULL;
	free(config_data->inflated_data);
	config_data->inflated_data = NULL;
	return 0;
    }

    config_fp = fopen(filename, "wb");
    if (!config_fp) {
	fprintf(stderr, "\ncan't open file %s for writing - error: %s\n", filename, strerror(errno));
	syslog(LOG_ERR, "%s: can't open file %s for writing - error: %s\n", __func__, filename, strerror(errno));
	free(filename);
	free(config_data->deflated_data);
	config_data->deflated_data = NULL;
	free(config_data->inflated_data);
	config_data->inflated_data = NULL;
	return 0;
    } else if (config_data->verbose) {
	for (i = 0; i < config_data->deflated_stream_size; i++) {
	    if ((i % 8) == 0)
		printf("\n");
	    printf("%02x ", config_data->deflated_data[i]);
	}
	printf("\n");
    }
    errno = 0;
    written = fwrite(config_data->inflated_data, 1, config_data->inflated_size, config_fp);
    if (written != (size_t)config_data->inflated_size || ferror(config_fp)) {
	write_error = 1;
	saved_errno = errno ? errno : EIO;
    }
    if (fclose(config_fp) != 0 && !write_error) {
	write_error = 1;
	saved_errno = errno ? errno : EIO;
    }
    if (write_error) {
	fprintf(stderr, "\n%s: can't write file %s: %s\n", __func__, filename, strerror(saved_errno));
	syslog(LOG_ERR, "%s: can't write file %s: %s\n", __func__, filename, strerror(saved_errno));
    }
    free(filename);
    free(config_data->deflated_data);
    config_data->deflated_data = NULL;
    free(config_data->inflated_data);
    config_data->inflated_data = NULL;
    return !write_error;
}

static int cs2_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *netframe,
			  cs2_config_send_fn send, void *arg) {
    unsigned int state, temp;
    uint16_t hash;
    unsigned char newframe[CAN_ENCAP_SIZE];
    char *filename;
    char *ptr;

    if (memcmp(netframe, GETCONFIG_DATA, 2) != 0)
	return 1;
    memcpy(&hash, &netframe[2], sizeof(hash));
    hash = ntohs(hash);
    if ((config_data->start || config_data->stream) && hash != config_data->stream_hash) {
	syslog(LOG_DEBUG, "%s: ignoring config stream frame with another hash 0x%04x\n", __func__, hash);
	return 1;
    }

    if ((memcmp(netframe, GETCONFIG_RESPONSE, 5) == 0) || netframe[4] == 7) {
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
		if (!cs2_config_write(config_data)) {
		    syslog(LOG_ERR, "%s: abort config copy after stream processing failed\n", __func__);
		    config_data->state = CS2_STATE_INACTIVE;
		    return 0;
		}
		/* TODO next */
		state = config_data->state;
		switch (state) {
		case CS2_STATE_INACTIVE:
		    break;
		case CS2_STATE_NORMAL_CONFIG:
		    if (cs2_configs[config_data->next][0]) {
			memset(newframe, 0, CAN_ENCAP_SIZE);
			memcpy(newframe, GETCONFIG, 5);
			if (config_data->verbose)
			    printf("getting %s filename %s\n", cs2_configs[config_data->next][0], cs2_configs[config_data->next][1]);
			config_data->name = cs2_configs[config_data->next][1];
			syslog(LOG_NOTICE, "%s: getting %s filename %s\n", __func__, cs2_configs[config_data->next][0], config_data->name);
			memcpy(&newframe[5], cs2_configs[config_data->next][0], strlen(cs2_configs[config_data->next][0]));
			/* print_can_frame(NET_TCP_FORMAT_STRG, newframe, 1); */
			if (send(arg, config_data->cs2_tcp_socket, newframe, CAN_ENCAP_SIZE) < 0) {
			    syslog(LOG_ERR, "%s: can't send next config request\n", __func__);
			    config_data->state = CS2_STATE_INACTIVE;
			    return 0;
			}
			config_data->next++;
			break;
		    } else {
			/* list is done if no entry is left */
			config_data->state = CS2_STATE_TRACK_SUM;
		    }
		    /* falls through */
		case CS2_STATE_TRACK_SUM:
		    filename = calloc(MAXLINE, 1);
		    if (filename == NULL) {
			fprintf(stderr, "can't calloc in %s: %s\n", __func__, strerror(errno));
			config_data->state = CS2_STATE_INACTIVE;
			return (EXIT_FAILURE);
		    }
		    strcpy(filename, config_data->dir);
		    strcat(filename, "gleisbild.cs2");
		    if (config_data->verbose)
			printf("read track file %s dir %s\n", filename, config_data->dir);
		    syslog(LOG_NOTICE, "%s: read track file %s dir %s\n", __func__, filename, config_data->dir);
		    config_data->page_name = cs2_config_read_track_file(filename, config_data->page_name);
		    if (config_data->page_name == NULL) {
			fprint_syslog(stderr, LOG_ERR, "can't finish CAN member copy config request");
			config_data->state = CS2_STATE_INACTIVE;
			return (EXIT_FAILURE);
		    }
		    if (config_data->verbose)
			printf("copy track file %s dir %s\n", filename, config_data->dir);
		    syslog(LOG_NOTICE, "%s: track track file %s dir %s (global)\n", __func__, filename, config_data->dir);
		    page_name = cs2_config_read_track_file(filename, config_data->page_name);

		    strcat(config_data->dir, "gleisbilder/");
		    if (config_data->verbose)
			print_pages(config_data->page_name);
		    free(filename);
		    config_data->track_index = 0;
		    config_data->state = CS2_STATE_GET_TRACKS;
		    /* falls through */
		case CS2_STATE_GET_TRACKS:
		    if (config_data->page_name[config_data->track_index]) {
			memset(newframe, 0, CAN_ENCAP_SIZE);
			memcpy(newframe, GETCONFIG, 5);
			config_data->name = config_data->page_name[config_data->track_index];
			sprintf((char *)&newframe[5], "gbs-%d", config_data->track_index);
			if (config_data->verbose)
			    printf("getting track %s filename %s\n", &newframe[5], config_data->name);
			syslog(LOG_NOTICE, "%s: getting track %s filename %s\n", __func__, &newframe[5], config_data->name);
			if (send(arg, config_data->cs2_tcp_socket, newframe, CAN_ENCAP_SIZE) < 0) {
			    syslog(LOG_ERR, "%s: can't send track config request\n", __func__);
			    config_data->state = CS2_STATE_INACTIVE;
			    return 0;
			}
			config_data->track_index++;
		    } else {
			/* reset dir */
			ptr = strstr(config_data->dir, "gleisbilder/");
			if (ptr)
			    *ptr = 0;
			config_data->state = CS2_STATE_INACTIVE;
		    }
		    break;
		case CS2_STATE_BROADCAST_UPDATE:
		default:
		    config_data->state = CS2_STATE_INACTIVE;
		    break;
		}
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

static uint8_t *cs2_config_read_file(char *filename, char *config_dir, uint32_t * nbytes) {
    int rc;
    struct stat st;
    FILE *fp;
    uint8_t *config;
    char *file_name;

    file_name = calloc(MAXLINE, 1);
    if (!file_name)
	return NULL;

    strncat(file_name, config_dir, MAXLINE - 1);
    strcat(file_name, filename);

    /* printf("%s: try reading file %s\n", __func__, file_name); */

    rc = stat(file_name, &st);
    if (rc < 0) {
	fprintf(stderr, "%s: error stat failed for file %s\n", __func__, filename);
	syslog(LOG_ERR, "%s: error stat failed for file %s\n", __func__, filename);
	goto read_error1;
    }
    fp = fopen(file_name, "rb");
    if (fp == NULL) {
	fprintf(stderr, "%s: error fopen failed for file %s\n", __func__, filename);
	syslog(LOG_ERR, "%s: error fopen failed for file %s\n", __func__, filename);
	goto read_error1;
    }
    *nbytes = st.st_size;
    config = (uint8_t *) calloc(*nbytes, 1);
    if (config == NULL) {
	fprintf(stderr, "%s: error calloc failed creating config buffer for %s\n", __func__, filename);
	syslog(LOG_ERR, "%s: error calloc failed creating config buffer for %s\n", __func__, filename);
	goto read_error2;
    }
    rc = fread((void *)config, 1, *nbytes, fp);
    if (((unsigned int)rc != *nbytes)) {
	fprintf(stderr, "%s: error fread failed reading %s\n", __func__, filename);
	syslog(LOG_ERR, "%s: error fread failed reading %s\n", __func__, filename);
	free(config);
	goto read_error2;
    }
    fclose(fp);
    free(file_name);
    return config;

read_error2:
    fclose(fp);
read_error1:
    free(file_name);
    return NULL;
}

static void strm_init(z_stream * strm) {
    strm->zalloc = Z_NULL;
    strm->zfree = Z_NULL;
    strm->opaque = Z_NULL;
    CALL_ZLIB(deflateInit2(strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY));
}

static int cs2_config_send_stream_data(char *filename, char *config_dir, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg,
			   const struct cs2_config_document *document) {
    uint32_t temp32, canid_be, nbytes = 0;
    uint8_t *config;
    uint8_t *out;
    z_stream strm;
    int inflated_size, deflated_size, padded_nbytes, i, src_i, n_packets;
    uint16_t crc, temp16;
    uint8_t netframe[MAXMTU];
    int rc = 0;

    if (document) {
	if (document->length > UINT32_MAX) {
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
	/* we need some more bytes to prepare send data (includes inflated file size and padding)    */
	/* assuming that out[CHUNK] is large enough to compress the whole file, otherwise don't send */
	out = (uint8_t *) calloc(CHUNK + 12, 1);
	if (out == NULL) {
	    fprintf(stderr, "%s: error calloc failed creating deflation buffer\n", __func__);
	    syslog(LOG_ERR, "%s: error calloc failed creating deflation buffer\n", __func__);
	    free(config);
	    return -1;
	}
	strm_init(&strm);
	strm.next_in = config;
	strm.avail_in = nbytes;
	strm.avail_out = CHUNK;
	/* store deflated file beginning at byte 5 */
	strm.next_out = &out[4];
	i = deflate(&strm, Z_FINISH);
	deflated_size = CHUNK - strm.avail_out;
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

static int cs2_config_send_stream(char *filename, char *config_dir, uint32_t canid,
			   int *socket_list, int socket_nmbr, int flags, uint8_t fill,
			   int packets_per_write, cs2_config_send_fn send, void *arg) {
    return cs2_config_send_stream_data(filename, config_dir, canid, socket_list, socket_nmbr,
				       flags, fill, packets_per_write, send, arg, NULL);
}


/*
 * Initialize the core context, load local CS2 config data and store the
 * gateway I/O callbacks. The context must be zero-initialized by the
 * caller; options parsed before this call (slave mode, verbose, ...) are
 * preserved. The config clone state machine starts inactive.
 * Master mode: the 60113 start frame is sent to CAN, UDP and TCP first and
 * the periodic CAN member ping timer (PING_TIME seconds) is armed. Slave
 * mode: neither happens - the core only answers pings. Returns -1 if paths
 * are too long, start frames could not be sent, or the timer could not start.
 */
int cs2_core_init(struct cs2_core_t *core, const struct cs2_core_io *io, char *config_dir) {
    char track_file[MAXLINE];
    char loco_file[MAXLINE];
    char magnet_file[MAXLINE];
    size_t dir_len;
    int path_len;
    struct itimerspec timer = { { PING_TIME, 0 }, { PING_TIME, 0 } };

    core->io = *io;
    core->config_dir = config_dir;
    core->event_fd = -1;
    core->cfg.state = CS2_STATE_INACTIVE;
    core->cfg.track_index = MAX_TRACK_PAGE;
    if (!config_dir)
	return -1;
    if (!config_dir[0])
	strcpy(config_dir, ".");
    dir_len = strlen(config_dir);
    if (config_dir[dir_len - 1] != '/') {
	if (dir_len + 1 >= MAXLINE) {
	    fprint_syslog(stderr, LOG_ERR, "config directory path is too long");
	    return -1;
	}
	config_dir[dir_len++] = '/';
	config_dir[dir_len] = '\0';
    }
    path_len = snprintf(track_file, sizeof(track_file), "%sgleisbild.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(track_file)) {
	fprint_syslog(stderr, LOG_ERR, "track config file path is too long");
	return -1;
    }
    path_len = snprintf(loco_file, sizeof(loco_file), "%slokomotive.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(loco_file)) {
	fprint_syslog(stderr, LOG_ERR, "config file path is too long");
	return -1;
    }
    if (!core->slave)
	core->loco_document = cs2_config_document_load(loco_file, "lokomotive");
    if ((!core->slave && !core->loco_document) || cs2_core_load_locos(core, loco_file) < 0) {
	cs2_core_close(core);
	return -1;
    }
    if (core->slave)
	return 0;
    path_len = snprintf(magnet_file, sizeof(magnet_file), "%smagnetartikel.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(magnet_file)) {
	fprint_syslog(stderr, LOG_ERR, "magnet config file path is too long");
	cs2_core_close(core);
	return -1;
    }
    core->magnet_document = cs2_config_document_load(magnet_file, "artikel");
    if (!core->loco_document || !core->magnet_document ||
	core->loco_document->count != core->loco_count) {
	syslog(LOG_ERR, "%s: inconsistent locomotive or magnet configuration\n", __func__);
	cs2_core_close(core);
	return -1;
    }
    cs2_core_mfx_initialize(core);
    if (!core->mfx) {
	cs2_core_close(core);
	return -1;
    }
    if (!page_name) {
	page_name = calloc(MAX_TRACK_PAGE, sizeof(char *));
	if (!page_name) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate track page names:", strerror(errno));
	    cs2_core_close(core);
	    return -1;
	}
    }
    core->cfg.page_name = calloc(MAX_TRACK_PAGE, sizeof(char *));
    if (!core->cfg.page_name) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate cloned track page names:", strerror(errno));
	cs2_core_close(core);
	return -1;
    }
    core->cfg.dir = config_dir;
    page_name = cs2_config_read_track_file(track_file, page_name);
    if (cs2_core_send_start_frames(core) < 0) {
	cs2_core_close(core);
	return -1;
    }
    core->event_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (core->event_fd < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create core timer:", strerror(errno));
	cs2_core_close(core);
	return -1;
    }
    if (core->event_fd >= FD_SETSIZE) {
	fprint_syslog(stderr, LOG_ERR, "core event descriptor exceeds select limit");
	cs2_core_close(core);
	return -1;
    }
    if (timerfd_settime(core->event_fd, 0, &timer, NULL) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't start core timer:", strerror(errno));
	cs2_core_close(core);
	return -1;
    }
    return 0;
}

int cs2_core_handle_event(struct cs2_core_t *core) {
    uint64_t expirations;
    ssize_t n = read(core->event_fd, &expirations, sizeof(expirations));

    if (n < 0 && (errno == EINTR || errno == EAGAIN))
	return 0;
    if (n != sizeof(expirations)) {
	if (n < 0)
	    fprint_syslog_wc(stderr, LOG_ERR, "can't read core timer:", strerror(errno));
	else
	    fprint_syslog(stderr, LOG_ERR, "short read from core timer");
	return -1;
    }
    if (expirations > 1)
	syslog(LOG_WARNING, "%s: missed %llu ping timer intervals\n",
	       __func__, (unsigned long long)(expirations - 1));
    cs2_core_send_ping(core);
    return 0;
}

void cs2_core_close(struct cs2_core_t *core) {
    size_t i;
    if (core->mfx) {
	if (core->mfx->active)
	    free(core->mfx->active);
	while (core->mfx->pending) {
	    struct cs2_mfx_registration *registration = core->mfx->pending;
	    core->mfx->pending = registration->next;
	    free(registration);
	}
	free(core->mfx);
	core->mfx = NULL;
    }
    while (core->loknamen_requests) {
	struct cs2_loknamen_request *request = core->loknamen_requests;
	core->loknamen_requests = request->next;
	free(request);
    }
    while (core->config_streams) {
	struct cs2_config_stream *stream = core->config_streams;
	core->config_streams = stream->next;
	free(stream->data);
	free(stream);
    }
    for (i = 0; i < core->loco_count; i++)
	cs2_core_free_loco(&core->locos[i]);
    free(core->locos);
    core->locos = NULL;
    core->loco_count = 0;
    cs2_config_document_free(core->loco_document);
    cs2_config_document_free(core->magnet_document);
    core->loco_document = NULL;
    core->magnet_document = NULL;
    if (core->event_fd >= 0) {
	if (close(core->event_fd) < 0)
	    fprint_syslog_wc(stderr, LOG_ERR, "can't close core timer:", strerror(errno));
	core->event_fd = -1;
    }
}

/*
 * Queue the Gleisbox (60113) start frame for CAN and send it to UDP and
 * connected TCP clients. Called before the gateway main loop runs.
 * Returns -1 if the frame could not be sent.
 */
int cs2_core_send_start_frames(struct cs2_core_t *core) {
    int ret = 0;

    if (core->io.can_enqueue(core->io.arg, M_GLEISBOX_ALL_PROTO_ENABLE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't enable all loco protos");
	return -1;
    } else {
	if (core->cfg.verbose) {
	    printf("                CAN enabled all loco protos\n");
	    print_can_frame(CAN_FORMAT_STRG, M_GLEISBOX_ALL_PROTO_ENABLE, core->cfg.verbose);
	}
    }
    if (core->io.udp_send(core->io.arg, M_GLEISBOX_ALL_PROTO_ENABLE, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP start frame");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, M_GLEISBOX_ALL_PROTO_ENABLE, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, M_GLEISBOX_ALL_PROTO_ENABLE, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP start frame");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, M_GLEISBOX_ALL_PROTO_ENABLE, core->cfg.verbose);
    }
    return ret;
}

/*
 * Send a CAN member ping: the CAN-bound bootloader service frame (0x1B)
 * and the ping itself (0x18) are queued for the CAN bus (paced,
 * non-blocking). Both frames also go to UDP and all connected TCP clients.
 * Returns -1 if a frame could not be sent.
 */
int cs2_core_send_ping(struct cs2_core_t *core) {
    int ret = 0;

    if (core->io.can_enqueue(core->io.arg, M_BOOTLOADER_CAN_BOUND) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN bootloader service frame");
	ret = -1;
    } else {
	if (core->cfg.verbose) {
	    printf("                CAN bootloader service frame written\n");
	    print_can_frame(CAN_FORMAT_STRG, M_BOOTLOADER_CAN_BOUND, core->cfg.verbose);
	}
    }
    if (core->io.udp_send(core->io.arg, M_BOOTLOADER_CAN_BOUND, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP bootloader service frame");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, M_BOOTLOADER_CAN_BOUND, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, M_BOOTLOADER_CAN_BOUND, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP bootloader service frame");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, M_BOOTLOADER_CAN_BOUND, core->cfg.verbose);
    }
    if (core->io.can_enqueue(core->io.arg, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN ping");
	ret = -1;
    } else {
	if (core->cfg.verbose)
	    print_can_frame(CAN_FORMAT_STRG, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING, core->cfg.verbose);
    }
    if (core->io.udp_send(core->io.arg, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP ping");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP ping");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING, core->cfg.verbose);
    }
    return ret;
}

/*
 * Answer a CAN member ping in slave mode: the answer carries the response
 * bit, DLC 8, SW version 0x0402 and the device id 0xFFFF (CS2-GUI). It is
 * queued for the CAN bus (paced, non-blocking) and sent to the UDP broadcast
 * destination and all connected TCP clients. Returns -1 if a frame could
 * not be sent.
 */
int cs2_core_answer_ping(struct cs2_core_t *core) {
    unsigned char netframe[CAN_ENCAP_SIZE];
    int ret = 0;

    memcpy(netframe, M_CAN_PING_CS2_3, CAN_ENCAP_SIZE);
    if (core->io.can_enqueue(core->io.arg, netframe) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN ping answer");
	ret = -1;
    } else {
	print_can_frame(CAN_FORMAT_STRG, netframe, core->cfg.verbose);
    }
    if (core->io.udp_send(core->io.arg, netframe, CAN_ENCAP_SIZE)) {
	fprint_syslog_wc(stderr, LOG_ERR, "sending UDP data (CAN ping answer) error:", strerror(errno));
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, netframe, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, netframe, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP ping answer");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, netframe, core->cfg.verbose);
    }
    if (core->cfg.verbose)
	printf("                replied CAN ping (slave)\n");
    return ret;
}

/*
 * Start cloning the config from a connected CAN member: request the first
 * config file (lokomotive.cs2) via its TCP connection; the answer is
 * received as config data stream by the core, which then
 * walks through the remaining cs2_configs entries. Does nothing if no CAN
 * member TCP connection is known yet.
 */
int cs2_core_copy_config(struct cs2_core_t *core) {
    char *ptr;
    unsigned char newframe[CAN_ENCAP_SIZE];

    syslog(LOG_NOTICE, "%s %d: copy config request\n", __func__, __LINE__);
    if (core->cfg.cs2_tcp_socket) {
	/* strip old subdir if needed */
	ptr = strstr(core->cfg.dir, "gleisbilder/");
	if (ptr)
	    *ptr = 0;
	memset(newframe, 0, CAN_ENCAP_SIZE);
	memcpy(newframe, GETCONFIG, 5);
	/* TODO */

	if (core->cfg.verbose)
	    printf("getting %s filename %s\n", cs2_configs[0][0], cs2_configs[0][1]);

	core->cfg.name = cs2_configs[0][1];
	memcpy(&newframe[5], cs2_configs[0][0], strlen(cs2_configs[0][0]));
	core->cfg.next = 1;

	if (core->cfg.verbose)
	    printf("send to CAN member ...\n");
	core->io.tcp_send(core->io.arg, core->cfg.cs2_tcp_socket, newframe, CAN_ENCAP_SIZE);
	/* done - don't copy again */
	core->cfg.cs2_config_copy = 0;
	core->cfg.state = CS2_STATE_NORMAL_CONFIG;
    } else {
	if (core->cfg.verbose)
	    fprintf(stderr, "can't clone CAN member config - no CAN member TCP connection yet\n");
	syslog(LOG_ERR, "%s: can't clone CAN member config - no CAN member TCP connection yet\n", __func__);
    }
    return 0;
}

/*
 * Logical processing of a frame received from the CAN bus: convert it to
 * the 13-byte network format and let cs2_core_handle_frame() answer
 * requests. Forwarding to UDP/TCP is done by the gateway.
 */
void cs2_core_handle_can_frame(struct cs2_core_t *core, struct can_frame *frame) {
    unsigned char netframe[CAN_ENCAP_SIZE];
    uint32_t canid;

    memset(netframe, 0, CAN_ENCAP_SIZE);
    canid = htonl(frame->can_id & CAN_EFF_MASK);
    memcpy(netframe, &canid, 4);
    netframe[4] = frame->can_dlc;
    memcpy(&netframe[5], frame->data, 8);
    cs2_core_handle_frame(core, CS2_SRC_CAN, -1, netframe);
}

static int cs2_core_tcp_config_frame(void *arg, int socket, unsigned char *data, int length) {
    struct cs2_core_t *core = arg;
    return core->io.tcp_send(core->io.arg, socket, data, length);
}

static int cs2_core_udp_config_frame(void *arg, int socket, unsigned char *data, int length) {
    struct cs2_core_t *core = arg;
    (void)socket;
    return core->io.udp_send(core->io.arg, data, length);
}

static void cs2_core_send_config(struct cs2_core_t *core, int tcp_socket,
				 char *name, uint32_t canid, int udp_ready, int tcp_ready) {
    int udp_destination = 0;
    const struct cs2_config_document *document = NULL;
    if (!core->slave && strcmp(name, "lokomotive.cs2") == 0)
	document = core->loco_document;
    else if (!core->slave && strcmp(name, "magnetartikel.cs2") == 0)
	document = core->magnet_document;
    if (udp_ready && cs2_config_send_stream_data(name, core->config_dir, canid, &udp_destination, 1,
					    CRC | COMPRESSED, 0, 1, cs2_core_udp_config_frame, core, document) < 0)
	syslog(LOG_ERR, "%s: failed to send UDP config stream for %s\n", __func__, name);
    if (tcp_ready && cs2_config_send_stream_data(name, core->config_dir, canid, &tcp_socket, 1,
					    CRC | COMPRESSED, 0, MAX_PACKETS, cs2_core_tcp_config_frame, core, document) < 0)
	syslog(LOG_ERR, "%s: failed to send TCP config stream for %s\n", __func__, name);
}

static int cs2_core_send_can_response(struct cs2_core_t *core, unsigned char *frame) {
    int can_result = core->io.can_enqueue(core->io.arg, frame);
    if (can_result < 0)
	syslog(LOG_ERR, "%s: can't queue CAN response\n", __func__);
    if (core->io.udp_send(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send UDP response\n", __func__);
    if (core->io.tcp_send_all(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send TCP response\n", __func__);
    return can_result;
}

static int cs2_core_send_ms2_response(struct cs2_core_t *core, enum cs2_core_source source,
				      int tcp_socket, unsigned char *frame) {
    int failed = 0;
    if (source == CS2_SRC_CAN)
	return cs2_core_send_can_response(core, frame);
    if (core->io.udp_send(core->io.arg, frame, CAN_ENCAP_SIZE) < 0) {
	syslog(LOG_ERR, "%s: can't send UDP response\n", __func__);
	failed = 1;
    }
    if (source == CS2_SRC_TCP &&
	core->io.tcp_send(core->io.arg, tcp_socket, frame, CAN_ENCAP_SIZE) < 0) {
	syslog(LOG_ERR, "%s: can't send TCP response\n", __func__);
	failed = 1;
    }
    return failed ? -1 : 0;
}

static int cs2_core_mfx_send(struct cs2_core_t *core, unsigned int command,
			     unsigned char dlc, const unsigned char *data) {
    unsigned char frame[CAN_ENCAP_SIZE] = { 0 };
    /* Use the same master identity as the CAN member ping. */
    uint16_t hash = ((uint16_t)M_MASTER_PING_ANSWER[2] << 8) | M_MASTER_PING_ANSWER[3];
    uint32_t canid = htonl(((uint32_t)command << 17) | hash);
    int result;

    memcpy(frame, &canid, sizeof(canid));
    frame[4] = dlc;
    if (data)
	memcpy(&frame[5], data, 8);
    result = core->io.can_enqueue(core->io.arg, frame);
    if (result < 0)
	syslog(LOG_ERR, "%s: can't queue MFX command 0x%02x\n", __func__, command);
    if (core->io.udp_send(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send MFX command to UDP\n", __func__);
    if (core->io.tcp_send_all(core->io.arg, frame, CAN_ENCAP_SIZE) < 0)
	syslog(LOG_ERR, "%s: can't send MFX command to TCP\n", __func__);
    return result;
}

static struct cs2_core_loco *cs2_core_find_mfx_loco(struct cs2_core_t *core, uint32_t uid) {
    size_t i;
    for (i = 0; i < core->loco_count; i++)
	if (core->locos[i].config.mfxuid == uid)
	    return &core->locos[i];
    return NULL;
}

static int cs2_core_mfx_sid_in_use(struct cs2_core_t *core, uint16_t sid) {
    struct cs2_mfx_registration *registration;
    size_t i;
    for (i = 0; i < core->loco_count; i++)
	if (core->locos[i].config.sid == sid)
	    return 1;
    if (core->mfx->active && core->mfx->active->sid == sid)
	return 1;
    for (registration = core->mfx->pending; registration; registration = registration->next)
	if (registration->sid == sid)
	    return 1;
    return 0;
}

static uint16_t cs2_core_mfx_allocate_sid(struct cs2_core_t *core) {
    uint32_t sid;
    for (sid = 1; sid <= 0x3FFF; sid++)
	if (!cs2_core_mfx_sid_in_use(core, (uint16_t)sid))
	    return (uint16_t)sid;
    return 0;
}

static int cs2_core_mfx_send_verify(struct cs2_core_t *core) {
    unsigned char data[8] = { 0 };
    uint32_t uid = htonl(core->mfx->active->uid);

    memcpy(data, &uid, sizeof(uid));
    data[4] = (unsigned char)(core->mfx->active->sid >> 8);
    data[5] = (unsigned char)core->mfx->active->sid;
    if (cs2_core_mfx_send(core, 0x03, 6, data) < 0)
	return -1;
    core->mfx->stage = CS2_MFX_WAIT_VERIFY;
    return 0;
}

static int cs2_core_mfx_send_bind(struct cs2_core_t *core) {
    unsigned char data[8] = { 0 };
    uint32_t uid = htonl(core->mfx->active->uid);

    memcpy(data, &uid, sizeof(uid));
    data[4] = (unsigned char)(core->mfx->active->sid >> 8);
    data[5] = (unsigned char)core->mfx->active->sid;
    if (cs2_core_mfx_send(core, 0x02, 6, data) < 0)
	return -1;
    core->mfx->stage = CS2_MFX_WAIT_BIND;
    return 0;
}

static int cs2_core_mfx_send_write_config(struct cs2_core_t *core) {
    unsigned char data[8] = { 0 };
    uint32_t loc_id = htonl(core->mfx->loc_id);

    memcpy(data, &loc_id, sizeof(loc_id));
    data[5] = 0;
    data[6] = 0x03;
    data[7] = 0x80;
    if (cs2_core_mfx_send(core, 0x08, 8, data) < 0)
	return -1;
    core->mfx->stage = CS2_MFX_WAIT_WRITE;
    return 0;
}

static int cs2_core_mfx_send_read_config(struct cs2_core_t *core, uint16_t cv, uint8_t index) {
    unsigned char data[8] = { 0 };
    uint32_t loc_id = htonl(core->mfx->loc_id);
    uint16_t cv_index = (uint16_t)(((uint16_t)index << 10) | (cv & 0x03FF));

    if (cv > 0x03FF || index > 63) {
	syslog(LOG_ERR, "%s: MFX CV/index out of range\n", __func__);
	return -1;
    }
    memcpy(data, &loc_id, sizeof(loc_id));
    data[4] = (unsigned char)(cv_index >> 8);
    data[5] = (unsigned char)cv_index;
    data[6] = 4;
    if (cs2_core_mfx_send(core, 0x07, 7, data) < 0)
	return -1;
    core->mfx->read_cv = cv;
    core->mfx->read_index = index;
    core->mfx->stage = CS2_MFX_READING;
    return 0;
}

static int cs2_core_mfx_write_loco_file(struct cs2_core_t *core,
					const struct cs2_config_document *document) {
    char filename[MAXLINE], temporary[MAXLINE], buffer[8192];
    char *resolved = NULL, *directory = NULL, *latest = NULL, *slash;
    struct stat original, current, path_stat, temp_stat;
    FILE *file = NULL;
    int input = -1, fd = -1, dir = -1, result = -1, temp_created = 0;
    int path_length, temp_length;
    size_t pos = 0;
    ssize_t n;

    path_length = snprintf(filename, sizeof(filename), "%slokomotive.cs2", core->config_dir);
    if (path_length < 0 || (size_t)path_length >= sizeof(filename)) {
	syslog(LOG_ERR, "%s: locomotive config path is too long\n", __func__);
	return -1;
    }
    resolved = realpath(filename, NULL);
    if (!resolved) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't resolve locomotive config:", strerror(errno));
	goto cleanup;
    }
    directory = strdup(resolved);
    if (!directory) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive config path:", strerror(errno));
	goto cleanup;
    }
    slash = strrchr(directory, '/');
    if (slash == directory)
	slash[1] = '\0';
    else
	*slash = '\0';
    temp_length = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", resolved);
    if (temp_length < 0 || (size_t)temp_length >= sizeof(temporary)) {
	syslog(LOG_ERR, "%s: temporary locomotive config path is too long\n", __func__);
	goto cleanup;
    }
    input = open(resolved, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (input < 0 || fstat(input, &original) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't open locomotive config:", strerror(errno));
	goto cleanup;
    }
    if (!S_ISREG(original.st_mode)) {
	syslog(LOG_ERR, "%s: locomotive config is not a regular file\n", __func__);
	goto cleanup;
    }
    dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't open locomotive config directory:", strerror(errno));
	goto cleanup;
    }
    fd = mkstemp(temporary);
    if (fd < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create temporary locomotive config:", strerror(errno));
	goto cleanup;
    }
    temp_created = 1;
    if (fstat(fd, &temp_stat) < 0 ||
	((temp_stat.st_uid != original.st_uid || temp_stat.st_gid != original.st_gid) &&
	 fchown(fd, original.st_uid, original.st_gid) < 0) ||
	fchmod(fd, original.st_mode & 07777) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't preserve locomotive config permissions:", strerror(errno));
	goto cleanup;
    }
    file = fdopen(fd, "w");
    if (!file) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't open temporary locomotive config:", strerror(errno));
	goto cleanup;
    }
    fd = -1;
    if (fwrite(document->data, 1, document->length, file) != document->length ||
	fflush(file) != 0 || fsync(fileno(file)) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't write locomotive config:", strerror(errno));
	goto cleanup;
    }
    if (fclose(file) != 0) {
	file = NULL;
	fprint_syslog_wc(stderr, LOG_ERR, "can't close temporary locomotive config:", strerror(errno));
	goto cleanup;
    }
    file = NULL;
    while ((n = read(input, buffer, sizeof(buffer))) != 0) {
	if (n < 0) {
	    if (errno == EINTR)
		continue;
	    fprint_syslog_wc(stderr, LOG_ERR, "can't verify locomotive config:", strerror(errno));
	    goto cleanup;
	}
	if ((size_t)n > core->loco_document->length - pos ||
	    memcmp(buffer, core->loco_document->data + pos, (size_t)n) != 0) {
	    syslog(LOG_ERR, "%s: locomotive config changed externally; refusing to overwrite\n", __func__);
	    goto cleanup;
	}
	pos += (size_t)n;
    }
    latest = realpath(filename, NULL);
    if (!latest || fstat(input, &current) < 0 || lstat(resolved, &path_stat) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't verify locomotive config:", strerror(errno));
	goto cleanup;
    }
    if (strcmp(latest, resolved) != 0 || pos != core->loco_document->length ||
	current.st_dev != original.st_dev || current.st_ino != original.st_ino ||
	current.st_size != original.st_size ||
	current.st_mtim.tv_sec != original.st_mtim.tv_sec ||
	current.st_mtim.tv_nsec != original.st_mtim.tv_nsec ||
	current.st_ctim.tv_sec != original.st_ctim.tv_sec ||
	current.st_ctim.tv_nsec != original.st_ctim.tv_nsec ||
	path_stat.st_dev != original.st_dev || path_stat.st_ino != original.st_ino) {
	syslog(LOG_ERR, "%s: locomotive config changed externally; refusing to overwrite\n", __func__);
	goto cleanup;
    }
    if (rename(temporary, resolved) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't replace locomotive config:", strerror(errno));
	goto cleanup;
    }
    temp_created = 0;
    result = 0;
    if (fsync(dir) < 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't sync locomotive config directory:", strerror(errno));
cleanup:
    if (file && fclose(file) != 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close temporary locomotive config:", strerror(errno));
    if (fd >= 0 && close(fd) < 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close temporary locomotive config:", strerror(errno));
    if (input >= 0 && close(input) < 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close locomotive config:", strerror(errno));
    if (dir >= 0 && close(dir) < 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close locomotive config directory:", strerror(errno));
    if (temp_created && unlink(temporary) < 0 && errno != ENOENT)
	fprint_syslog_wc(stderr, LOG_ERR, "can't remove temporary locomotive config:", strerror(errno));
    free(latest);
    free(directory);
    free(resolved);
    return result;
}

static int cs2_core_mfx_name_in_use(struct cs2_core_t *core, const char *name) {
    size_t i;
    for (i = 0; i < core->loco_count; i++)
	if (strcmp(core->locos[i].config.name, name) == 0)
	    return 1;
    return 0;
}

static uint8_t cs2_core_mfx_function_icon(const uint8_t symbol[3]) {
	size_t i;
	int pass;

	/* The group is optional in the symbol description: retry on S1/S2 only. */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < sizeof(cs2_mfx_symbols) / sizeof(cs2_mfx_symbols[0]); i++)
			if ((pass || cs2_mfx_symbols[i].g == (symbol[0] & 0x7F)) &&
			    cs2_mfx_symbols[i].s1 == symbol[1] && cs2_mfx_symbols[i].s2 == symbol[2])
				return (uint8_t)(cs2_mfx_symbols[i].icon | (symbol[0] & 0x80));
	return 0;
}

static int cs2_core_mfx_save_loco(struct cs2_core_t *core) {
    struct loco_data_t loco;
    struct mfxAdr_t mfx_adr;
    struct cs2_config_document *document;
    FILE *output;
    char *data = NULL;
    size_t length = 0, content_length, line_start, line_end, pos;
    int failed;
    char name[64];
    const char *decoder_name = core->mfx->name;
    size_t i;
    unsigned int suffix = 0;

    if (!decoder_name[0]) {
	snprintf(name, sizeof(name), "MFX %04X", core->mfx->active->sid);
    } else {
	snprintf(name, sizeof(name), "%s", decoder_name);
    }
    while (cs2_core_mfx_name_in_use(core, name)) {
	if (++suffix > 9999) {
	    syslog(LOG_ERR, "%s: can't generate a unique MFX locomotive name\n", __func__);
	    return -1;
	}
	snprintf(name, sizeof(name), "%.*s (MFX %u)",
		 16, decoder_name[0] ? decoder_name : "MFX", suffix);
    }

    memset(&loco, 0, sizeof(loco));
    memset(&mfx_adr, 0, sizeof(mfx_adr));
    loco.name = name;
    loco.type = "mfx";
    loco.mfxAdr = &mfx_adr;
    loco.uid = 0x4000U + core->mfx->active->sid;
    loco.address = core->mfx->active->sid;
    loco.sid = core->mfx->active->sid;
    loco.mfxuid = core->mfx->active->uid;
    syslog(LOG_WARNING, "%s: MFX decoder type is unknown for UID 0x%08x; .mfxtyp omitted\n",
	   __func__, loco.mfxuid);
    if (core->mfx->block_map_valid) {
	memcpy(loco.mfx_blocks, core->mfx->block_starts, sizeof(loco.mfx_blocks));
	loco.mfx_block_count = core->mfx->block_map_count;
    }
    loco.basic_function_count = 16;
    for (i = 0; i < core->mfx->function_count && i < MAX_LOCO_FUNCTIONS; i++) {
	loco.function[i].number = (uint8_t)i;
	loco.function[i].type = cs2_core_mfx_function_icon(core->mfx->function_symbols[i]);
	if (!loco.function[i].type && (core->mfx->function_symbols[i][1] || core->mfx->function_symbols[i][2]))
	    syslog(LOG_WARNING, "%s: no known CS2 icon for MFX function symbol %02x %02x %02x\n", __func__,
		   core->mfx->function_symbols[i][0], core->mfx->function_symbols[i][1],
		   core->mfx->function_symbols[i][2]);
    }
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't build locomotive configuration:", strerror(errno));
	return -1;
    }
    content_length = core->loco_document->length;
    while (content_length) {
	line_end = content_length;
	if (core->loco_document->data[line_end - 1] == '\n')
	    line_end--;
	line_start = line_end;
	while (line_start && core->loco_document->data[line_start - 1] != '\n')
	    line_start--;
	for (pos = line_start; pos < line_end; pos++)
	    if (core->loco_document->data[pos] != ' ' &&
		core->loco_document->data[pos] != '\t' &&
		core->loco_document->data[pos] != '\r')
		break;
	if (pos != line_end)
	    break;
	content_length = line_start;
    }
    failed = fwrite(core->loco_document->data, 1, content_length, output) != content_length;
    if (!failed && content_length &&
	core->loco_document->data[content_length - 1] != '\n' &&
	fputc('\n', output) == EOF)
	failed = 1;
    if (!failed)
	print_loco(output, &loco, 0);
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(data);
	syslog(LOG_ERR, "%s: can't build locomotive configuration\n", __func__);
	return -1;
    }
    document = cs2_config_document_create(data, length, "lokomotive");
    if (!document)
	return -1;
    if (cs2_core_add_loco(&loco, core) < 0) {
	cs2_config_document_free(document);
	return -1;
    }
    if (cs2_core_mfx_write_loco_file(core, document) < 0) {
	struct cs2_core_loco *added = &core->locos[--core->loco_count];
	cs2_core_free_loco(added);
	cs2_config_document_free(document);
	return -1;
    }
    cs2_config_document_free(core->loco_document);
    core->loco_document = document;
    if (add_loco(&loco) != 0)
	syslog(LOG_ERR, "%s: can't add persisted MFX locomotive to legacy config model\n", __func__);
    syslog(LOG_NOTICE, "%s: imported MFX locomotive %s (SID %u)\n",
	   __func__, name, core->mfx->active->sid);
    return 0;
}

static void cs2_core_mfx_start_next(struct cs2_core_t *core);

static void cs2_core_mfx_finish(struct cs2_core_t *core, int imported) {
    if (!core->mfx)
	return;
    if (core->mfx->active) {
	if (!imported && core->mfx->active->is_new)
	    syslog(LOG_WARNING, "%s: MFX import for UID 0x%08x was not completed\n",
		   __func__, core->mfx->active->uid);
	free(core->mfx->active);
	core->mfx->active = NULL;
    }
    core->mfx->stage = CS2_MFX_IDLE;
    core->mfx->block_count = 0;
    core->mfx->next_block = 0;
    core->mfx->name[0] = '\0';
    core->mfx->name_length = 0;
    core->mfx->function_count = 0;
    core->mfx->current_function = UINT8_MAX;
    memset(core->mfx->function_symbols, 0, sizeof(core->mfx->function_symbols));
    cs2_core_mfx_start_next(core);
}

static void cs2_core_mfx_start_next(struct cs2_core_t *core) {
    struct cs2_mfx_registration *registration;

    while (core->mfx && !core->mfx->active && core->mfx->pending) {
	registration = core->mfx->pending;
	core->mfx->pending = registration->next;
	if (!core->mfx->pending)
	    core->mfx->pending_tail = &core->mfx->pending;
	registration->next = NULL;
	core->mfx->active = registration;
	if ((registration->is_new ? cs2_core_mfx_send_bind(core) :
	     cs2_core_mfx_send_verify(core)) == 0)
	    return;
	free(core->mfx->active);
	core->mfx->active = NULL;
    }
}

static void cs2_core_mfx_enqueue(struct cs2_core_t *core, uint32_t uid) {
    struct cs2_mfx_registration *registration, **tail;
    struct cs2_core_loco *loco;
    uint16_t sid;

    if (core->mfx->active && core->mfx->active->uid == uid)
	return;
    for (registration = core->mfx->pending; registration; registration = registration->next)
	if (registration->uid == uid)
	    return;

    loco = cs2_core_find_mfx_loco(core, uid);
    sid = loco && loco->config.sid ? loco->config.sid : cs2_core_mfx_allocate_sid(core);
    if (!sid) {
	syslog(LOG_ERR, "%s: no free MFX SID for UID 0x%08x\n", __func__, uid);
	return;
    }
    registration = calloc(1, sizeof(*registration));
    if (!registration) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MFX registration:", strerror(errno));
	return;
    }
    registration->uid = uid;
    registration->sid = sid;
    registration->is_new = loco == NULL;
    tail = core->mfx->pending_tail;
    *tail = registration;
    core->mfx->pending_tail = &registration->next;
    cs2_core_mfx_start_next(core);
}

static int cs2_core_mfx_next_index(struct cs2_core_t *core) {
    if (core->mfx->read_index >= 63) {
	syslog(LOG_ERR, "%s: MFX CV index overflow\n", __func__);
	return -1;
    }
    core->mfx->read_index++;
    if ((core->mfx->read_index & 0x03) == 0)
	return cs2_core_mfx_send_read_config(core, core->mfx->read_cv,
					     core->mfx->read_index);
    return 0;
}

static int cs2_core_mfx_next_ca(struct cs2_core_t *core) {
    uint32_t block_end = (uint32_t)core->mfx->block_start + 1U +
	(uint32_t)core->mfx->group_count * core->mfx->ca_count;

    if ((core->mfx->read_index & 0x03) != 0x03)
	return cs2_core_mfx_next_index(core);
    if ((uint32_t)core->mfx->read_cv + 1U < block_end)
	return cs2_core_mfx_send_read_config(core, core->mfx->read_cv + 1, 0);
    return cs2_core_mfx_next_block(core);
}

static int cs2_core_mfx_next_block(struct cs2_core_t *core) {
    if ((core->mfx->read_index & 0x03) != 0x03)
	return cs2_core_mfx_next_index(core);
    if (core->mfx->next_block < core->mfx->block_count) {
	core->mfx->block_start = (uint16_t)core->mfx->blocks[core->mfx->next_block++] * 4U;
	core->mfx->block_type = 0;
	core->mfx->group_count = 0;
	core->mfx->ca_count = 0;
	return cs2_core_mfx_send_read_config(core, core->mfx->block_start, 0);
    }
    return 1;
}

static int cs2_core_mfx_parse_byte(struct cs2_core_t *core, uint8_t value) {
    struct cs2_mfx_state *mfx = core->mfx;
    size_t i;

    if (mfx->read_index == 0)
	mfx->ca_type = value;
    if (mfx->ca_type == 0x01) {
	switch (mfx->read_index) {
	case 0:
	    if (mfx->read_cv != mfx->block_start || (mfx->read_cv & 0x03))
		return -1;
	    return cs2_core_mfx_next_index(core);
	case 1:
	    mfx->block_type = value;
	    if (!value || value >= MAX_MFX_BLOCKS || mfx->block_seen[value]) {
		syslog(LOG_WARNING, "%s: unsupported or duplicate MFX block type %u at CV %u\n",
		       __func__, value, mfx->block_start);
		mfx->block_map_valid = 0;
	    } else {
		mfx->block_seen[value] = 1;
		mfx->block_starts[value] = mfx->block_start;
		if (mfx->block_map_count <= value)
		    mfx->block_map_count = value + 1U;
	    }
	    return cs2_core_mfx_next_index(core);
	case 2:
	case 3:
	    return cs2_core_mfx_next_index(core);
	case 4:
	    mfx->group_count = value;
	    return cs2_core_mfx_next_index(core);
	case 5:
	    mfx->ca_count = value;
	    if ((uint32_t)mfx->block_start + 1U +
		(uint32_t)mfx->group_count * mfx->ca_count > 0x400U)
		return -1;
	    if (mfx->block_type != 1 && mfx->block_type != 4)
		return cs2_core_mfx_next_block(core);
	    return cs2_core_mfx_next_ca(core);
	case 6:
	case 7:
	    if (mfx->block_type != 1 && mfx->block_type != 4)
		return cs2_core_mfx_next_block(core);
	    return cs2_core_mfx_next_ca(core);
	default:
	    return -1;
	}
    }
    if (mfx->read_cv == mfx->block_start)
	return -1;

    if (mfx->block_type == 1 && mfx->ca_type == 0x17) {
	if (mfx->read_index == 0)
	    return cs2_core_mfx_next_index(core);
	if (value == 0)
	    return cs2_core_mfx_next_ca(core);
	for (i = 0; i < mfx->block_count; i++)
	    if (mfx->blocks[i] == value)
		return cs2_core_mfx_next_index(core);
	if (mfx->block_count >= sizeof(mfx->blocks))
	    return -1;
	mfx->blocks[mfx->block_count++] = value;
	return cs2_core_mfx_next_index(core);
    }
    if (mfx->block_type == 1 && mfx->ca_type == 0x18) {
	if (mfx->read_index > 19)
	    return -1;
	if (mfx->read_index == 0)
	    mfx->name_length = 0;
	else {
	    if (mfx->read_index <= 16 && value >= 0x20 && value != 0x7F) {
		mfx->name[mfx->name_length++] = (char)value;
		mfx->name[mfx->name_length] = '\0';
	    }
	    if (value == 0 || mfx->read_index >= 16)
		return cs2_core_mfx_next_ca(core);
	}
	return cs2_core_mfx_next_index(core);
    }
    if (mfx->block_type == 4 && mfx->ca_type == 0x10) {
	if (mfx->read_index == 0) {
	    if (mfx->function_count < MAX_LOCO_FUNCTIONS) {
		mfx->current_function = (uint8_t)mfx->function_count;
		mfx->function_count++;
	    } else {
		mfx->current_function = UINT8_MAX;
	    }
	    return cs2_core_mfx_next_index(core);
	}
	if (mfx->current_function < MAX_LOCO_FUNCTIONS)
	    mfx->function_symbols[mfx->current_function][mfx->read_index - 1] = value;
	if (mfx->read_index == 3)
	    return cs2_core_mfx_next_ca(core);
	if (mfx->read_index < 3)
	    return cs2_core_mfx_next_index(core);
	return -1;
    }
    return cs2_core_mfx_next_ca(core);
}

static void cs2_core_mfx_handle_read(struct cs2_core_t *core, unsigned char *frame) {
    uint32_t loc_id;
    uint16_t cv_index;
    int result;

    if (core->mfx->stage != CS2_MFX_READING || !core->mfx->active ||
	frame[4] < 6)
	return;
    memcpy(&loc_id, &frame[5], sizeof(loc_id));
    loc_id = ntohl(loc_id);
    cv_index = ((uint16_t)frame[9] << 8) | frame[10];
    if (loc_id != core->mfx->loc_id ||
	(cv_index & 0x03FF) != core->mfx->read_cv ||
	(cv_index >> 10) != core->mfx->read_index)
	return;
    if (frame[4] != 7) {
	syslog(LOG_WARNING, "%s: MFX CV read failed at CV %u index %u\n",
	       __func__, core->mfx->read_cv, core->mfx->read_index);
	cs2_core_mfx_finish(core, 0);
	return;
    }
    result = cs2_core_mfx_parse_byte(core, frame[11]);
    if (result < 0) {
	syslog(LOG_WARNING, "%s: invalid MFX decoder CV data at CV %u index %u\n",
	       __func__, core->mfx->read_cv, core->mfx->read_index);
	cs2_core_mfx_finish(core, 0);
    } else if (result > 0) {
	if (cs2_core_mfx_save_loco(core) < 0)
	    cs2_core_mfx_finish(core, 0);
	else
	    cs2_core_mfx_finish(core, 1);
    }
}

static void cs2_core_handle_mfx_frame(struct cs2_core_t *core, uint32_t canid,
				      unsigned char *frame) {
    struct cs2_mfx_registration *active;
    unsigned int command = (canid >> 17) & 0xFF;
    uint32_t uid;
    uint16_t sid;

    if (!core->mfx || core->slave)
	return;
    if (command == 0x01 && (canid & 0x10000) && frame[4] == 5 &&
	(frame[9] == 32 || frame[9] == 96)) {
	memcpy(&uid, &frame[5], sizeof(uid));
	cs2_core_mfx_enqueue(core, ntohl(uid));
	return;
    }
    active = core->mfx->active;
    /* Discovery and programming responses can have different sender hashes. */
    if (!active || !(canid & 0x10000))
	return;
    if (command == 0x02 && core->mfx->stage == CS2_MFX_WAIT_BIND &&
	frame[4] == 6) {
	memcpy(&uid, &frame[5], sizeof(uid));
	sid = ((uint16_t)frame[9] << 8) | frame[10];
	if (ntohl(uid) == active->uid && sid == active->sid) {
	    if (cs2_core_mfx_send_verify(core) < 0)
		cs2_core_mfx_finish(core, 0);
	}
	return;
    }
    if (command == 0x03 && core->mfx->stage == CS2_MFX_WAIT_VERIFY &&
	(frame[4] == 6 || frame[4] == 7)) {
	memcpy(&uid, &frame[5], sizeof(uid));
	sid = ((uint16_t)frame[9] << 8) | frame[10];
	if (ntohl(uid) != active->uid)
	    return;
	if (frame[4] == 6 && sid == 0) {
	    if (!active->is_new && !active->rebind) {
		active->rebind = 1;
		if (cs2_core_mfx_send_bind(core) < 0)
		    cs2_core_mfx_finish(core, 0);
	    } else {
		syslog(LOG_WARNING, "%s: MFX verify failed for UID 0x%08x SID %u\n",
		       __func__, active->uid, active->sid);
		cs2_core_mfx_finish(core, 0);
	    }
	    return;
	}
	if (frame[4] != 7 || sid != active->sid)
	    return;
	if (!active->is_new) {
	    cs2_core_mfx_finish(core, 1);
	    return;
	}
	core->mfx->loc_id = 0x4000U + active->sid;
	if (cs2_core_mfx_send_write_config(core) < 0)
	    cs2_core_mfx_finish(core, 0);
	return;
    }
    if (command == 0x08 && core->mfx->stage == CS2_MFX_WAIT_WRITE &&
	frame[4] == 8) {
	uint32_t loc_id;
	memcpy(&loc_id, &frame[5], sizeof(loc_id));
	loc_id = ntohl(loc_id);
	if (loc_id != core->mfx->loc_id || frame[9] != 0 || frame[10] != 0 ||
	    frame[11] != 0x03)
	    return;
	if (!(frame[12] & 0x80)) {
	    cs2_core_mfx_finish(core, 0);
	    return;
	}
	core->mfx->stage = CS2_MFX_WAIT_READ_DELAY;
	core->mfx->read_after_ms = 0;
	return;
    }
    if (command == 0x07 && (core->mfx->stage == CS2_MFX_READING))
	cs2_core_mfx_handle_read(core, frame);
}

static void cs2_core_mfx_service(struct cs2_core_t *core) {
    struct timespec now;
    uint64_t now_ms;

    if (!core->mfx || core->mfx->stage != CS2_MFX_WAIT_READ_DELAY)
	return;
    if (!core->mfx->read_after_ms) {
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't get MFX read time:", strerror(errno));
	cs2_core_mfx_finish(core, 0);
	return;
    }
	core->mfx->read_after_ms = (uint64_t)now.tv_sec * 1000U +
	    (uint64_t)now.tv_nsec / 1000000U + 1000U;
	return;
    }
	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't get MFX read time:", strerror(errno));
	    cs2_core_mfx_finish(core, 0);
	    return;
	}
    now_ms = (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
    if (now_ms < core->mfx->read_after_ms)
	return;
    core->mfx->read_after_ms = 0;
    core->mfx->block_start = 0;
    core->mfx->block_type = 0;
    core->mfx->group_count = 0;
    core->mfx->ca_count = 0;
    core->mfx->block_count = 0;
    core->mfx->next_block = 0;
    memset(core->mfx->block_starts, 0, sizeof(core->mfx->block_starts));
    memset(core->mfx->block_seen, 0, sizeof(core->mfx->block_seen));
    core->mfx->block_map_count = 16;
    core->mfx->block_map_valid = 1;
    core->mfx->name[0] = '\0';
    core->mfx->name_length = 0;
    core->mfx->function_count = 0;
    core->mfx->current_function = UINT8_MAX;
    memset(core->mfx->function_symbols, 0, sizeof(core->mfx->function_symbols));
    if (cs2_core_mfx_send_read_config(core, 0, 0) < 0)
	cs2_core_mfx_finish(core, 0);
}

static void cs2_core_mfx_initialize(struct cs2_core_t *core) {
    core->mfx = calloc(1, sizeof(*core->mfx));
    if (!core->mfx) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MFX state:", strerror(errno));
	return;
    }
    core->mfx->pending_tail = &core->mfx->pending;
}

static int cs2_core_parse_loknamen_range(const unsigned char *data, size_t *first, size_t *count) {
    char text[9], *end;
    unsigned long value;
    size_t i;

    memcpy(text, data, 8);
    text[8] = '\0';
    for (i = 0; i < 8 && text[i]; i++)
	;
    for (; i < 8; i++)
	if (text[i] != '\0' && text[i] != ' ')
	    return -1;
    if (!isdigit((unsigned char)text[0]))
	return -1;
    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno || *end != ' ')
	return -1;
    *first = value;
    while (*end == ' ')
	end++;
    if (!isdigit((unsigned char)*end))
	return -1;
    errno = 0;
    value = strtoul(end, &end, 10);
    if (errno)
	return -1;
    *count = value;
    while (*end == ' ')
	end++;
    return *end == '\0' ? 0 : -1;
}

static struct cs2_config_stream *cs2_core_make_config_stream(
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

static struct cs2_config_stream *cs2_core_make_loknamen_stream(
	struct cs2_core_t *core, uint32_t canid, size_t first, size_t count) {
    char *data = NULL;
    size_t length = 0, i;
    int failed = 0;
    FILE *output = open_memstream(&data, &length);

    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create locomotive name stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[lokomotive]\n") < 0)
	failed = 1;
    for (i = 0; i < core->loco_count; i++) {
	if (i >= first && i - first < count &&
	    fprintf(output, "lok\n .nr=%zu\n .name=%s\n", i, core->locos[i].config.name) < 0)
	    failed = 1;
    }
    if (fprintf(output, "numloks\n .wert=%zu\n", core->loco_count) < 0)
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	syslog(LOG_ERR, "%s: can't build locomotive name stream\n", __func__);
	free(data);
	return NULL;
    }
    return cs2_core_make_config_stream(canid, data, length, 6);
}

static struct cs2_config_stream *cs2_core_make_lokliste_stream(
	struct cs2_core_t *core, uint32_t canid) {
    char *data = NULL;
    size_t length = 0, i, count = core->loco_count < 40 ? core->loco_count : 40;
    int failed = 0;
    FILE *output = open_memstream(&data, &length);

    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create locomotive list stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[lokliste]\n .dv=0\n") < 0)
	failed = 1;
    for (i = 0; i < count; i++) {
	if (fprintf(output, " .idx=%zu\n .llindex=%zu\n .name=%s\n",
		    i, i, core->locos[i].config.name) < 0)
	    failed = 1;
    }
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	syslog(LOG_ERR, "%s: can't build locomotive list stream\n", __func__);
	free(data);
	return NULL;
    }
    return cs2_core_make_config_stream(canid, data, length, 7);
}

static int cs2_record_line(const char *line, size_t length, const char *prefix) {
    size_t n = strlen(prefix);
    return length >= n && memcmp(line, prefix, n) == 0;
}

static int cs2_record_id(const struct cs2_config_document *doc, size_t index,
			 unsigned long *id) {
    size_t pos = doc->records[index].start, end = doc->records[index].end;
    while (pos < end) {
	size_t start = pos, len;
	char number[32], *tail;
	while (pos < end && doc->data[pos] != '\n')
	    pos++;
	len = pos - start;
	if (len && doc->data[start + len - 1] == '\r')
	    len--;
	if (pos < end)
	    pos++;
	if (!cs2_record_line(doc->data + start, len, " .id="))
	    continue;
	if (len <= 5 || len - 5 >= sizeof(number))
	    return -1;
	memcpy(number, doc->data + start + 5, len - 5);
	number[len - 5] = '\0';
	if (!isdigit((unsigned char)number[0]))
	    return -1;
	errno = 0;
	*id = strtoul(number, &tail, 10);
	return errno || *tail ? -1 : 0;
    }
    return -1;
}

static struct cs2_config_stream *cs2_core_make_maginfo_stream(
	struct cs2_core_t *core, uint32_t canid, size_t first, size_t count) {
    struct cs2_config_document *doc = core->magnet_document;
    char *data = NULL;
    size_t length = 0, i;
    int failed = 0;
    FILE *output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create magnet stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[magnetartikel]\n") < 0)
	failed = 1;
    for (i = 0; i < doc->count; i++) {
	unsigned long id;
	size_t start = doc->records[i].start, end = doc->records[i].end;
	if (cs2_record_id(doc, i, &id) < 0) {
	    syslog(LOG_ERR, "%s: magnet record %zu has invalid id\n", __func__, i);
	    failed = 1;
	    break;
	}
	if (id >= first && id - first < count &&
	    fwrite(doc->data + start, 1, end - start, output) != end - start)
	    failed = 1;
    }
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	syslog(LOG_ERR, "%s: can't build magnet stream\n", __func__);
	free(data);
	return NULL;
    }
    return cs2_core_make_config_stream(canid, data, length, 6);
}

static int cs2_core_finish_info_function(FILE *output, int extended, int has_number, int has_type) {
    if (!has_number) {
	syslog(LOG_WARNING, "%s: locomotive function has no number\n", __func__);
	return -1;
    }
    if (!has_type && fprintf(output, extended ? " ..typ2=0\n" : " ..typ=0\n") < 0)
	return -1;
    return 0;
}

static int cs2_core_write_mfx_addresses(FILE *output, const struct loco_data_t *loco) {
    const unsigned int *blocks = loco->mfx_blocks;
    static const unsigned int required[] = { 4, 5, 7, 8 };
    size_t i;

    if (loco->mfx_block_count <= 8)
	return -1;
    for (i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
	unsigned int block = blocks[required[i]];
	if (!block || block % 4 != 0)
	    return -1;
    }
    if (blocks[4] > 1022 || blocks[5] > 1020 ||
	blocks[7] > 1011 || blocks[8] > 1022)
	return -1;
    return fprintf(output,
		   " .mfxAdr\n ..target=2\n ..name=3\n ..addr=%u\n"
		   " ..xcel=%u\n ..speedtable=%u\n ..volume=%u\n"
		   " ..numfunc=%u\n ..func=%u\n",
		   blocks[7] + 12, blocks[5] + 2, blocks[5] + 3,
		   blocks[8] + 1, loco->basic_function_count, blocks[4] + 1) < 0 ? -1 : 0;
}

static struct cs2_config_stream *cs2_core_make_lokinfo_stream(
	struct cs2_core_t *core, uint32_t canid, const char *name) {
    static const char *fields[] = {
	" .dv=", " .uid=", " .name=", " .adresse=", " .typ=", " .mfxuid=",
	" .symbol=", " .av=", " .bv=", " .volume=", " .vmax=", " .vmin="
    };
    static const char *mfx_fields[] = {
	" ..target=", " ..name=", " ..addr=", " ..xcel=",
	" ..speedtable=", " ..volume=", " ..numfunc=", " ..func="
    };
    struct cs2_config_document *doc = core->loco_document;
    struct cs2_core_loco *loco = NULL;
    size_t i, index = 0, pos, end, length = 0;
    unsigned int mfx_found = 0, fields_found = 0;
    int in_function = 0, extended = 0, in_mfx = 0, saw_mfx = 0, failed = 0;
    int function_number = 0, function_type = 0;
    char *data = NULL;
    FILE *output;

    if (!*name) {
	syslog(LOG_WARNING, "%s: empty locomotive name\n", __func__);
	return NULL;
    }
    for (i = 0; i < core->loco_count; i++)
	if (strncmp(core->locos[i].config.name, name, strlen(name)) == 0) {
	    if (loco) {
		syslog(LOG_WARNING, "%s: ambiguous locomotive name %s\n", __func__, name);
		return NULL;
	    }
	    loco = &core->locos[i];
	    index = i;
	}
    if (!loco) {
	syslog(LOG_WARNING, "%s: unknown locomotive %s\n", __func__, name);
	return NULL;
    }
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create locomotive info stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[lokomotive]\nlok\n") < 0)
	failed = 1;
    pos = doc->records[index].start;
    end = doc->records[index].end;
    while (pos < end) {
	size_t start = pos, len;
	const char *line;
	while (pos < end && doc->data[pos] != '\n')
	    pos++;
	len = pos - start;
	if (len && doc->data[start + len - 1] == '\r')
	    len--;
	if (pos < end)
	    pos++;
	line = doc->data + start;
	if (in_function && len >= 2 && line[0] == ' ' && line[1] == '.' &&
	    (len < 3 || line[2] != '.')) {
	    if (cs2_core_finish_info_function(output, extended, function_number, function_type) < 0)
		failed = 1;
	    in_function = 0;
	}
	if (cs2_record_line(line, len, " .funktionen")) {
	    in_function = 1;
	    function_number = function_type = 0;
	    in_mfx = 0;
	    extended = cs2_record_line(line, len, " .funktionen_2");
	    if (fprintf(output, "%s\n", extended ? " .fkt2" : " .fkt") < 0)
		failed = 1;
	    continue;
	}
	if (cs2_record_line(line, len, " .mfxAdr") && len == strlen(" .mfxAdr")) {
	    in_function = 0;
	    in_mfx = 1;
	    saw_mfx = 1;
	    if (fprintf(output, " .mfxAdr\n") < 0)
		failed = 1;
	    continue;
	}
	if (len >= 2 && line[0] == ' ' && line[1] == '.' &&
	    (len < 3 || line[2] != '.')) {
	    in_function = in_mfx = 0;
	    for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
		if (cs2_record_line(line, len, fields[i])) {
		    fields_found |= 1U << i;
		    if (fprintf(output, "%.*s\n", (int)len, line) < 0)
			failed = 1;
		    break;
		}
	} else if (in_function &&
		   (cs2_record_line(line, len, " ..nr=") ||
		    cs2_record_line(line, len, " ..typ=") ||
		    cs2_record_line(line, len, " ..nr2=") ||
		    cs2_record_line(line, len, " ..typ2="))) {
	    if (cs2_record_line(line, len, " ..nr=") || cs2_record_line(line, len, " ..nr2="))
		function_number = 1;
	    else
		function_type = 1;
	    if (extended && cs2_record_line(line, len, " ..nr=")) {
		if (fprintf(output, " ..nr2=%.*s\n", (int)(len - 6), line + 6) < 0)
		    failed = 1;
	    } else if (extended && cs2_record_line(line, len, " ..typ=")) {
		if (fprintf(output, " ..typ2=%.*s\n", (int)(len - 7), line + 7) < 0)
		    failed = 1;
	    } else if (fprintf(output, "%.*s\n", (int)len, line) < 0) {
		failed = 1;
	    }
	} else if (in_mfx) {
	    for (i = 0; i < sizeof(mfx_fields) / sizeof(mfx_fields[0]); i++)
		if (cs2_record_line(line, len, mfx_fields[i]) && len > strlen(mfx_fields[i])) {
		    size_t j = strlen(mfx_fields[i]);
		    for (; j < len && isdigit((unsigned char)line[j]); j++)
			;
		    if (j != len) {
			syslog(LOG_WARNING, "%s: invalid mfx address for %s\n", __func__, loco->config.name);
			failed = 1;
		    } else {
			mfx_found |= 1U << i;
		    }
		    if (fprintf(output, "%.*s\n", (int)len, line) < 0)
			failed = 1;
		    break;
		}
	}
    }
    if (in_function && cs2_core_finish_info_function(output, extended, function_number, function_type) < 0)
	failed = 1;
    if (loco->config.type && strncmp(loco->config.type, "mfx", 3) == 0 &&
	!saw_mfx && cs2_core_write_mfx_addresses(output, &loco->config) == 0)
	mfx_found = 0xff;
    if (fclose(output) != 0)
	failed = 1;
    if ((fields_found & 0x1e) != 0x1e) {
	syslog(LOG_WARNING, "%s: incomplete locomotive data for %s\n", __func__, loco->config.name);
	failed = 1;
    }
    if (loco->config.type && strncmp(loco->config.type, "mfx", 3) == 0 && mfx_found != 0xff) {
	syslog(LOG_WARNING, "%s: missing mfx address data for %s\n", __func__, loco->config.name);
	failed = 1;
    }
    if (failed) {
	free(data);
	return NULL;
    }
    return cs2_core_make_config_stream(canid, data, length, 6);
}

static int cs2_core_queue_config_stream(struct cs2_core_t *core,
					struct cs2_config_stream *stream,
					enum cs2_core_source source, int tcp_socket,
					unsigned char *frame) {
    struct cs2_config_stream **tail;

    frame[1] |= 1;
    if (cs2_core_send_ms2_response(core, source, tcp_socket, frame) < 0) {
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

static int cs2_core_is_ms2_version_request(const unsigned char *data) {
    static const char names[][8] = {
	"langver", "ldbver", "mfxver", "mfxbver",
	"ms2ver", "ms2xver", "ms2yver", "gb2ver"
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
	if (memcmp(data, names[i], 8) == 0)
	    return 1;
    return 0;
}

static void cs2_core_handle_loknamen(struct cs2_core_t *core, uint32_t canid,
				     enum cs2_core_source source, int tcp_socket,
				     unsigned char *frame) {
    struct cs2_loknamen_request **slot = &core->loknamen_requests;
    struct cs2_loknamen_request *request;
    struct cs2_config_stream *stream;
    unsigned char reply[CAN_ENCAP_SIZE];
    size_t first, count;
    uint16_t hash = canid & 0xFFFF;

    while (*slot && ((*slot)->hash != hash || (*slot)->source != source ||
		     (source == CS2_SRC_TCP && (*slot)->tcp_socket != tcp_socket)))
	slot = &(*slot)->next;
    if (*slot && ((*slot)->kind == CS2_INFO_NAME1 || (*slot)->kind == CS2_INFO_NAME2))
	goto followup;
    if (memcmp(&frame[5], "lokinfo\0", 8) == 0 ||
	memcmp(&frame[5], "maginfo\0", 8) == 0) {
	if (!*slot) {
	    *slot = calloc(1, sizeof(**slot));
	    if (!*slot) {
		fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 config request:", strerror(errno));
		return;
	    }
	    (*slot)->hash = hash;
	    (*slot)->source = source;
	    (*slot)->tcp_socket = tcp_socket;
	}
	(*slot)->kind = frame[5] == 'l' ? CS2_INFO_NAME1 : CS2_MAGINFO;
	memset((*slot)->name, 0, sizeof((*slot)->name));
	return;
    }
    if (memcmp(&frame[5], "loknamen", 8) == 0) {
	if (!*slot) {
	    request = calloc(1, sizeof(*request));
	    if (!request) {
		fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive request:", strerror(errno));
		return;
	    }
	    request->hash = hash;
	    request->source = source;
	    request->tcp_socket = tcp_socket;
	    *slot = request;
	}
	(*slot)->kind = CS2_NAMES;
	memcpy(reply, frame, CAN_ENCAP_SIZE);
	reply[1] |= 1;
	if (cs2_core_send_ms2_response(core, source, tcp_socket, reply) < 0) {
	    request = *slot;
	    *slot = request->next;
	    free(request);
	}
	return;
    }
followup:
    if (!*slot)
	return;
    if ((*slot)->kind == CS2_INFO_NAME1) {
	memcpy((*slot)->name, &frame[5], 8);
	(*slot)->kind = CS2_INFO_NAME2;
	return;
    }
    if ((*slot)->kind == CS2_INFO_NAME2) {
	size_t i;
	int terminated = 0, invalid = 0;
	request = *slot;
	*slot = request->next;
	memcpy(request->name + 8, &frame[5], 8);
	for (i = 0; i < 16; i++) {
	    if (!request->name[i])
		terminated = 1;
	    else if (terminated)
		invalid = 1;
	}
	if (invalid) {
	    syslog(LOG_WARNING, "%s: invalid locomotive name request\n", __func__);
	    free(request);
	    return;
	}
	stream = cs2_core_make_lokinfo_stream(core, canid, request->name);
	free(request);
	if (!stream)
	    return;
	memcpy(reply, frame, CAN_ENCAP_SIZE);
	memcpy(&reply[2], &M_SOFTWARE_VERSION_REQUEST_MEMBER_PING[2], 2);
	(void)cs2_core_queue_config_stream(core, stream, source, tcp_socket, reply);
	return;
    }
    if ((*slot)->kind == CS2_NAMES && !isdigit(frame[5]))
	return;
    request = *slot;
    *slot = request->next;
    if (cs2_core_parse_loknamen_range(&frame[5], &first, &count) < 0) {
	syslog(LOG_WARNING, "%s: invalid config range\n", __func__);
	free(request);
	return;
    }
    if (request->kind == CS2_MAGINFO)
	stream = cs2_core_make_maginfo_stream(core, canid, first, count);
    else
	stream = cs2_core_make_loknamen_stream(core, canid, first, count);
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    if (request->kind == CS2_MAGINFO)
	memcpy(&reply[2], &M_SOFTWARE_VERSION_REQUEST_MEMBER_PING[2], 2);
    free(request);
    if (!stream)
	return;
    (void)cs2_core_queue_config_stream(core, stream, source, tcp_socket, reply);
}

static void cs2_core_handle_lokliste(struct cs2_core_t *core, uint32_t canid,
				     enum cs2_core_source source, int tcp_socket,
				     unsigned char *frame) {
    struct cs2_config_stream *stream;
    unsigned char reply[CAN_ENCAP_SIZE];

    stream = cs2_core_make_lokliste_stream(core, canid);
    if (!stream)
	return;
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    (void)cs2_core_queue_config_stream(core, stream, source, tcp_socket, reply);
}

void cs2_core_service(struct cs2_core_t *core) {
    cs2_core_mfx_service(core);
    while (core->config_streams &&
	   (core->config_streams->source != CS2_SRC_CAN || core->io.can_free(core->io.arg) > 0)) {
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
	if (cs2_core_send_ms2_response(core, stream->source, stream->tcp_socket, frame) < 0 ||
	    stream->offset >= padded_length) {
	    core->config_streams = stream->next;
	    free(stream->data);
	    free(stream);
	}
    }
}

/*
 * Logical processing of a received 13-byte frame, regardless of whether it
 * arrived via UDP, TCP or the CAN bus: answer CAN member pings, handle
 * master-mode MFX/MS2 requests, serve config file
 * requests (loks/mags/gbs/fs and the *stat files) from the local config
 * directory, feed config data streams to the core's stream receiver,
 * distribute config change broadcasts and apply the MS1 workaround. Config
 * answers go to UDP and, for TCP requests, also to the sending TCP client.
 * The frame may be modified in place (e.g. MS1 workaround).
 * Forwarding the frame is the gateway's job - every frame is
 * forwarded, regardless of what is answered here.
 */
void cs2_core_handle_frame(struct cs2_core_t *core, enum cs2_core_source src, int tcp_socket, unsigned char *netframe) {
    uint32_t canid;
    unsigned char reply[CAN_ENCAP_SIZE];
    char config_name[9];
    char gbs_name[MAXLINE];
    int udp_ready, tcp_ready;
    struct cs2_loknamen_request *pending = NULL;

    gbs_name[0] = '\0';

    memcpy(&canid, netframe, 4);
    canid = ntohl(canid);

    if (!core->slave && (canid & 0x01FF0000UL) == 0x00400000UL && netframe[4] == 8)
	for (pending = core->loknamen_requests; pending; pending = pending->next)
	    if (pending->hash == (canid & 0xffff) && pending->source == src &&
		(src != CS2_SRC_TCP || pending->tcp_socket == tcp_socket))
		break;

    if (!core->slave && (canid & 0x01FF0000UL) == 0x00400000UL && netframe[4] == 8 &&
	(!pending || (pending->kind != CS2_INFO_NAME1 && pending->kind != CS2_INFO_NAME2)) &&
	cs2_core_is_ms2_version_request(&netframe[5])) {
	syslog(LOG_NOTICE, "%s: MS2 version request %.8s is not supported\n",
	       __func__, (char *)&netframe[5]);
	return;
    }

    /* frames from the CAN bus: a config change broadcast from a CAN member
       triggers a config data stream to all TCP clients */
    if (src == CS2_SRC_CAN) {
	cs2_core_update_loco(core, canid, netframe);
	cs2_core_handle_mfx_frame(core, canid, netframe);
	if (!core->slave && (canid & 0x01FF0000UL) == 0x00400000UL && netframe[4] == 8) {
	    if ((!pending || (pending->kind != CS2_INFO_NAME1 && pending->kind != CS2_INFO_NAME2)) &&
		memcmp(&netframe[5], "lokliste", 8) == 0)
		cs2_core_handle_lokliste(core, canid, src, tcp_socket, netframe);
	    else
		cs2_core_handle_loknamen(core, canid, src, tcp_socket, netframe);
	}
	if (((canid & 0x1FFFF00UL) == 0x0434700UL) && (netframe[4] == 8)) {
	    uint8_t fill = canid & 0xFF;
	    int *clients;
	    int count;
	    strncpy(config_name, (char *)&netframe[5], 8);
	    config_name[8] = '\0';
	    syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
	    count = core->io.tcp_clients(core->io.arg, &clients);
	    if (cs2_config_send_stream(config_name, core->config_dir, canid, clients, count,
				       CRC | COMPRESSED | BCCHANGE, fill, MAX_PACKETS,
				       cs2_core_tcp_config_frame, core) < 0)
		syslog(LOG_ERR, "%s: failed to send config change stream for %s\n", __func__, config_name);
	    return;
	}
	if ((canid & 0xFFFF0000UL) == 0x00300000UL) {
	    if (core->slave) {
		if (core->cfg.verbose)
		    printf("                received CAN ping\n");
		cs2_core_answer_ping(core);
	    } else if (netframe[4] == 0) {
		cs2_core_send_can_response(core, M_MASTER_PING_ANSWER);
	    }
	}
	return;
    }

    if (!core->slave && (canid & 0x01FF0000UL) == 0x00400000UL && netframe[4] == 8) {
	int known = memcmp(&netframe[5], "loknamen", 8) == 0 ||
	    memcmp(&netframe[5], "lokinfo\0", 8) == 0 ||
	    memcmp(&netframe[5], "maginfo\0", 8) == 0;
	if ((!pending || (pending->kind != CS2_INFO_NAME1 && pending->kind != CS2_INFO_NAME2)) &&
	    memcmp(&netframe[5], "lokliste", 8) == 0) {
	    cs2_core_handle_lokliste(core, canid, src, tcp_socket, netframe);
	    return;
	}
	if (known || pending) {
	    cs2_core_handle_loknamen(core, canid, src, tcp_socket, netframe);
	    return;
	}
    }

    switch (canid & 0xFFFF0000UL) {
    case (0x00300000UL):
	/* slave mode: answer CAN member pings on CAN, UDP and all TCP clients */
	if (core->slave) {
	    if (core->cfg.verbose)
		printf("                received CAN ping\n");
	    cs2_core_answer_ping(core);
	}
	break;
    case (0x00310000UL):	/* CAN ping */
	if (src == CS2_SRC_TCP) {
	    /* looking for CAN member ping answer */
	    print_can_frame(NET_TCP_FORMAT_STRG, netframe, core->cfg.verbose);
	    if ((netframe[11] == 0xFF) && (netframe[12] == 0xFF)) {
		if (core->cfg.verbose)
		    printf("got CAN member TCP ping - copy config var: %d\n", core->cfg.cs2_config_copy);
		syslog(LOG_NOTICE, "%s: got CAN member TCP ping - copy config var: %d\n", __func__, core->cfg.cs2_config_copy);
		core->cfg.cs2_tcp_socket = tcp_socket;
		if (core->cfg.cs2_config_copy)
		    cs2_core_copy_config(core);
	    }
	} else {
	    if ((netframe[11] == 0xEE) && (netframe[12] == 0xEE)) {
		if (core->slave) {
		    if (core->cfg.verbose)
			printf("                received CAN ping\n");
		    memcpy(netframe, M_PING_RESPONSE, 5);
		    if (core->io.udp_send(core->io.arg, netframe, CAN_ENCAP_SIZE)) {
			fprint_syslog_wc(stderr, LOG_ERR, "sending UDP data (CAN Ping) error:", strerror(errno));
		    } else {
			print_can_frame(NET_UDP_FORMAT_STRG, netframe, core->cfg.verbose);
			if (core->cfg.verbose)
			    printf("                replied CAN ping\n");
		    }
		}
		if (core->cfg.cs2_config_copy)
		    cs2_core_copy_config(core);
	    }
	    if (core->slave) {
		if (core->cfg.verbose)
		    printf("                received CAN ping\n");
		memcpy(netframe, M_CAN_PING_CS2_1, 13);
		if (core->io.udp_send(core->io.arg, netframe, CAN_ENCAP_SIZE)) {
		    fprint_syslog_wc(stderr, LOG_ERR, "sending UDP data (CAN Ping fake memeber) error:", strerror(errno));
		} else {
		    print_can_frame(NET_UDP_FORMAT_STRG, netframe, core->cfg.verbose);
		    if (core->cfg.verbose)
			printf("                replied CAN ping (fake member)\n");
		}
		memcpy(netframe, M_CAN_PING_CS2_2, 13);
		if (core->io.udp_send(core->io.arg, netframe, CAN_ENCAP_SIZE)) {
		    fprint_syslog_wc(stderr, LOG_ERR, "sending UDP data (CAN Ping fake member) error:", strerror(errno));
		} else {
		    print_can_frame(NET_UDP_FORMAT_STRG, netframe, core->cfg.verbose);
		    if (core->cfg.verbose)
			printf("                replied CAN ping (fake GFP)\n");
		}
	    }
	}
	break;
    case (0x00400000UL):	/* config data */
	if (src == CS2_SRC_TCP && core->slave)
	    break;
	if (netframe[4] != 8) {
	    syslog(LOG_WARNING, "%s: ignoring config request with DLC %u\n", __func__, netframe[4]);
	    break;
	}
	if (src == CS2_SRC_UDP) {
	    /* check for initiated config request */
	    if (canid == 0x0040af7e) {
		if (core->cfg.verbose)
		    printf("copy config request\n");
		syslog(LOG_NOTICE, "%s %d: copy config request\n", __func__, __LINE__);
		core->cfg.cs2_config_copy = 1;
		cs2_core_copy_config(core);
		break;
	    }
	    if (core->slave)
		break;
	}
	memcpy(reply, netframe, CAN_ENCAP_SIZE);
	reply[1] |= 1;
	/* check for special copy request */
	if (canid == 0x0040af7e) {
	    reply[4] = 4;
	    strcpy((char *)&reply[5], "copy");
	    if (core->io.tcp_send(core->io.arg, tcp_socket, reply, CAN_ENCAP_SIZE) < 0)
		syslog(LOG_ERR, "%s: failed to send TCP copy acknowledgement\n", __func__);
	    if (core->io.udp_send(core->io.arg, reply, CAN_ENCAP_SIZE) < 0)
		syslog(LOG_ERR, "%s: failed to send UDP copy acknowledgement\n", __func__);
	    if (core->cfg.verbose)
		printf("CAN member copy request\n");
	    syslog(LOG_NOTICE, "%s: CAN member copy request\n", __func__);
	    core->cfg.cs2_config_copy = 1;
	} else {
	    strncpy(config_name, (char *)&netframe[5], 8);
	    config_name[8] = '\0';
	    syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
	    if (core->cfg.verbose)
		printf("%s ID 0x%08x %s\n", __func__, canid, config_name);
	    udp_ready = core->io.udp_send(core->io.arg, reply, CAN_ENCAP_SIZE) >= 0;
	    if (!udp_ready)
		syslog(LOG_ERR, "%s: failed to send UDP config acknowledgement\n", __func__);
	    tcp_ready = 0;
	    if (src == CS2_SRC_TCP) {
		tcp_ready = core->io.tcp_send(core->io.arg, tcp_socket, reply, CAN_ENCAP_SIZE) >= 0;
		if (!tcp_ready)
		    syslog(LOG_ERR, "%s: failed to send TCP config acknowledgement\n", __func__);
	    }
	    if (strcmp("loks", config_name) == 0) {
		syslog(LOG_NOTICE, "%s: sending lokomotive.cs2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "lokomotive.cs2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strcmp("mags", config_name) == 0) {
		syslog(LOG_NOTICE, "%s: sending magnetartikel.cs2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "magnetartikel.cs2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strncmp("gbs-", config_name, 4) == 0) {
		char *end;
		long page_number = strtol(&config_name[4], &end, 10);
		if (isdigit((unsigned char)config_name[4]) && *end == '\0' &&
		    page_number < MAX_TRACK_PAGE && page_name && page_name[page_number]) {
		    int path_len = snprintf(gbs_name, sizeof(gbs_name), "gleisbilder/%s", page_name[page_number]);
		    if (path_len < 0 || (size_t)path_len >= sizeof(gbs_name)) {
			syslog(LOG_ERR, "%s: track page path is too long\n", __func__);
			break;
		    }
		    syslog(LOG_NOTICE, "%s: sending %s\n", __func__, gbs_name);
		    cs2_core_send_config(core, tcp_socket, gbs_name, canid, udp_ready, tcp_ready);
		    break;
		}
		syslog(LOG_NOTICE, "%s: can't send config page %s\n", __func__, config_name);
		break;
	    } else if (strcmp("gbs", config_name) == 0) {
		syslog(LOG_NOTICE, "%s: sending gleisbild.cs2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "gleisbild.cs2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strcmp("fs", config_name) == 0) {
		syslog(LOG_NOTICE, "%s: sending fahrstrassen.cs2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "fahrstrassen.cs2", canid, udp_ready, tcp_ready);
		break;
	    }
	    /* TODO : these files depends on different internal states */
	    else if (strcmp("lokstat", config_name) == 0) {
		/* fprintf(stderr, "%s: lokstat (lokomotive.sr2) not implemented yet\n", __func__); */
		syslog(LOG_NOTICE, "%s: sending lokomotive.sr2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "lokomotive.sr2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strcmp("magstat", config_name) == 0) {
		/* fprintf(stderr, "%s: magstat (magnetartikel.sr2) not implemented yet\n\n", __func__); */
		syslog(LOG_NOTICE, "%s: sending magnetartikel.sr2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "magnetartikel.sr2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strcmp("gbsstat", config_name) == 0) {
		/* fprintf(stderr, "%s: gbsstat (gleisbild.sr2) not implemented yet\n\n", __func__); */
		syslog(LOG_NOTICE, "%s: sending gleisbild.sr2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "gleisbild.sr2", canid, udp_ready, tcp_ready);
		break;
	    } else if (strcmp("fsstat", config_name) == 0) {
		/* fprintf(stderr, "%s: fsstat (fahrstrassen.sr2) not implemented yet\n\n", __func__); */
		syslog(LOG_NOTICE, "%s: sending fahrstrassen.sr2\n", __func__);
		cs2_core_send_config(core, tcp_socket, "fahrstrassen.sr2", canid, udp_ready, tcp_ready);
		break;
	    }
	    break;
	}
	break;
    case (0x00420000UL):
	if (src == CS2_SRC_TCP) {
	    /* check for bordcast config change: DLC = 7 */
	    if (netframe[4] == 7 &&
		(!(core->cfg.start || core->cfg.stream) ||
		 core->cfg.stream_hash == (canid & 0xFFFF))) {
		/* TODO */
		syslog(LOG_NOTICE, "%s: broadcast config change", __func__);
		if (!core->cfg.dir) {
		    syslog(LOG_WARNING, "%s: config directory is not initialized\n", __func__);
		    break;
		}
		core->cfg.name = BROADCAST_C0NFIG_UPDATE;
		core->cfg.state = CS2_STATE_BROADCAST_UPDATE;
	    }
	    /* check for initiated copy request or brodcast update */
	    cs2_config_reassemble(&core->cfg, netframe, cs2_core_tcp_config_frame, core);
	    print_can_frame(NET_TCP_FORMAT_STRG, netframe, core->cfg.verbose);
	}
	break;
	/* fake cyclic MS1 slave monitoring response: the modified frame
	   is forwarded by the gateway */
    case (0x0C000000UL):
	if (src == CS2_SRC_TCP && core->ms1_workaround)
	    netframe[5] = 0x03;
	break;
    default:
	break;
    }
}

int cs2_core_handle_ascii_frame(struct cs2_core_t *core, int tcp_socket, unsigned char *netframe, int length) {
    (void)core;
    return decode_ascii_frame(tcp_socket, netframe, length);
}
