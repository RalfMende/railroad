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
#include "cs2-core-internal.h"
#include "mfx.h"
#include "read-cs2-config.h"
#include "write-cs2-config.h"
#include "cs2-can-protocol.h"
#include "cs2-config-stream.h"
#include "cs2-config-request.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <strings.h>
#include <sys/timerfd.h>
#include <unistd.h>

void print_usage(char *prg) {
    fprintf(stderr, "\nUsage: %s -c <config_dir> -i <can interface>\n", prg);
    fprintf(stderr, "   Version 1.85\n\n");
    fprintf(stderr, "         -c <config_dir>     set the config directory\n");
    fprintf(stderr, "         -b <bcast_addr/int> broadcast address or interface - default 255.255.255.255/br-lan\n");
    fprintf(stderr, "         -i <can int>        CAN interface - default can0\n");
    fprintf(stderr, "         -k                  use a connected CAN member as config source\n");
    fprintf(stderr, "         -s                  cs2-core acts like a central station in slave mode to Mobile Station (default: master mode)\n");
    fprintf(stderr, "         -p <list>           track protocols in master mode, e.g. mm2,dcc (default if parameter not set: all)\n");
    fprintf(stderr, "         -x <cs2|cs3>        mfx function symbol table (default: cs2)\n");
    fprintf(stderr, "         -t <sec>            timeout starting %s in sec - default %d sec\n", prg, MAX_UDP_BCAST_RETRY);
    fprintf(stderr, "         -m                  doing MS1 workaround - default: don't do it\n");
    fprintf(stderr, "         -f                  running in foreground\n");
    fprintf(stderr, "         -v                  verbose output (in foreground)\n\n");
}

#ifndef CS2_CORE_NO_MAIN
int main(int argc, char **argv) {
    return gateway_run(argc, argv);
}
#endif

static char *CAN_FORMAT_STRG     = "      CAN->   0x%08X R [%d]";

static char *BROADCAST_C0NFIG_UPDATE = "broadcast_update.cs2";

enum cs2_ms2_stage {
    MS2_WAIT_VERSION, MS2_SEND_LIST, MS2_WAIT_LIST, MS2_SEND_COUNT,
    MS2_WAIT_COUNT, MS2_SEND_NAMES, MS2_WAIT_NAMES, MS2_SEND_INFO,
    MS2_WAIT_INFO, MS2_DONE
};

struct cs2_ms2_cv {
    uint16_t number;
    uint64_t requested, received;
    uint8_t values[64];
    int function_request;
    struct cs2_ms2_cv *next;
};

struct cs2_ms2_bind {
    uint32_t uid;
    uint16_t sid;
    char name[17];
    int in_flight;
    int dirty;
    int captured;
    int capture_failed;
    int list_seen;
    int discard_info;
    time_t capture_deadline;
    struct cs2_ms2_cv *cvs;
    struct cs2_ms2_bind *next;
};

struct cs2_ms2_sync {
    struct cs2_config_data_t rx;
    enum cs2_ms2_stage stage;
    uint16_t hash;
    int modern;
    unsigned int total, position;
    char **names;
    size_t count, index;
    time_t deadline;
    struct cs2_ms2_bind *binds;
    int refresh_pending;
    uint32_t *listed_uids;
    size_t listed_count;
};

static void cs2_ms2_service(struct cs2_core_t *core);
static void cs2_ms2_close(struct cs2_core_t *core);
static int cs2_ms2_frame(struct cs2_core_t *core, unsigned char *frame, uint32_t canid);
static void cs2_ms2_free_bind(struct cs2_ms2_bind *bind);

/* master mode: interval of the periodic CAN member ping in seconds */
#define PING_TIME 10

enum {
    CS2_CAN_COMMAND_SHIFT = 17,
    CS2_CAN_RESPONSE_BIT = 1U << 16
};

#define CS2_CAN_HASH_MASK		0x0000FFFFUL
#define CS2_CAN_ID_HEADER_MASK		0xFFFF0000UL
#define CS2_CAN_COMMAND_RESPONSE_MASK	((0xFFUL << CS2_CAN_COMMAND_SHIFT) | CS2_CAN_RESPONSE_BIT)
#define CS2_CAN_HASH_HIGH_MASK		0x0000FF00UL
#define CS2_CAN_COMMAND_ID(command)	((command) << CS2_CAN_COMMAND_SHIFT)

enum {
    CS2_CAN_SYSTEM_REQUEST = CS2_CAN_COMMAND_ID(CS2_CMD_SYSTEM),
    CS2_CAN_PING_REQUEST = CS2_CAN_COMMAND_ID(CS2_CMD_PING),
    CS2_CAN_PING_RESPONSE = CS2_CAN_PING_REQUEST | CS2_CAN_RESPONSE_BIT,
    CS2_CAN_CONFIG_REQUEST = CS2_CAN_COMMAND_ID(CS2_CMD_CONFIG_REQUEST),
    CS2_CAN_CONFIG_STREAM = CS2_CAN_COMMAND_ID(CS2_CMD_CONFIG_STREAM)
};

/* Existing compatibility signatures, not commands defined by the spec. */
enum {
    CS2_LEGACY_CONFIG_CHANGE_HASH_PREFIX = 0x4700
};

static void cs2_frame_init(unsigned char *frame, unsigned int command, int response,
			   uint16_t hash, unsigned char dlc) {
    uint32_t canid = htonl(CS2_CAN_COMMAND_ID((uint32_t)command) |
			   (response ? CS2_CAN_RESPONSE_BIT : 0) | hash);

    memset(frame, 0, CAN_ENCAP_SIZE);
    memcpy(frame, &canid, sizeof(canid));
    frame[4] = dlc;
}

static void cs2_frame_ping_answer(unsigned char *frame, uint16_t hash, uint32_t uid,
				  uint16_t version, uint16_t device_type) {
    uint32_t uid_be = htonl(uid);
    uint16_t version_be = htons(version);
    uint16_t type_be = htons(device_type);

    cs2_frame_init(frame, CS2_CMD_PING, 1, hash, 8);
    memcpy(&frame[5], &uid_be, sizeof(uid_be));
    memcpy(&frame[9], &version_be, sizeof(version_be));
    memcpy(&frame[11], &type_be, sizeof(type_be));
}

static void cs2_core_init_identity(struct cs2_core_t *core, uint32_t uid) {
    core->device_uid = uid;
    core->device_hash = generateHash(uid);
    core->cfg.guihash = core->device_hash;
    cs2_frame_init(core->bootloader_can_bound, CS2_CMD_BOOTLOADER_CAN_BOUND, 0, core->device_hash, 0);
    cs2_frame_init(core->member_ping, CS2_CMD_PING, 0, core->device_hash, 0);
    cs2_frame_ping_answer(core->master_ping_answer, core->device_hash, uid,
			  CS2_EMU_SW_VERSION, CS2_DEVICE_GUI_MASTER);
}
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
void print_pages(char **page_name);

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
    loco.direction = 1;
    loco.function_count = config->basic_function_count > MAX_LOCO_FUNCTIONS ?
	MAX_LOCO_FUNCTIONS : config->basic_function_count;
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

int cs2_core_persist_loco(struct cs2_core_t *core, struct loco_data_t *loco) {
    struct cs2_config_document *document = cs2_config_append_loco(core->loco_document, loco);

    if (!document)
	return -1;
    if (cs2_core_add_loco(loco, core) < 0) {
	cs2_config_document_free(document);
	return -1;
    }
    if (cs2_config_write_loco_file(core, document) < 0) {
	struct cs2_core_loco *added = &core->locos[--core->loco_count];
	cs2_core_free_loco(added);
	cs2_config_document_free(document);
	return -1;
    }
    cs2_config_document_free(core->loco_document);
    core->loco_document = document;
    if (add_loco(loco) != 0)
	syslog(LOG_ERR, "%s: can't add persisted MFX locomotive to legacy config model\n", __func__);
    return 0;
}

struct cs2_config_document *cs2_config_document_create(char *data, size_t length,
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

static int cs2_core_create_missing_config(const char *filename, const char *content) {
    size_t length = strlen(content), written = 0;
    int fd = open(filename, O_WRONLY | O_CREAT | O_EXCL, 0666);
    int error = 0;

    if (fd < 0) {
	if (errno == EEXIST)
	    return 0;
	syslog(LOG_ERR, "%s: can't create %s: %s\n", __func__, filename, strerror(errno));
	return -1;
    }
    while (written < length) {
	ssize_t result = write(fd, content + written, length - written);
	if (result < 0 && errno == EINTR)
	    continue;
	if (result <= 0) {
	    error = result < 0 ? errno : EIO;
	    break;
	}
	written += (size_t)result;
    }
    if (close(fd) < 0 && !error)
	error = errno;
    if (error) {
	syslog(LOG_ERR, "%s: can't write %s: %s\n", __func__, filename, strerror(error));
	if (unlink(filename) < 0)
	    syslog(LOG_ERR, "%s: can't remove incomplete %s: %s\n",
		   __func__, filename, strerror(errno));
	return -1;
    }
    syslog(LOG_NOTICE, "%s: created empty configuration %s\n", __func__, filename);
    return 0;
}

static int cs2_core_optional_config_exists(const char *filename) {
    int error;

    if (access(filename, F_OK) == 0)
	return 1;
    error = errno;
    fprintf(stderr, "%s: can't access %s: %s\n", __func__, filename, strerror(error));
    syslog(LOG_ERR, "%s: can't access %s: %s\n", __func__, filename, strerror(error));
    return 0;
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

struct cs2_session_location {
    size_t section_end;
    size_t value_start;
    size_t value_end;
    uint16_t value;
    int has_section;
    int has_value;
    int out_of_range;
};

static int cs2_core_find_session(const struct cs2_config_document *document,
				 struct cs2_session_location *session) {
    size_t pos = 0;
    int in_session = 0;

    memset(session, 0, sizeof(*session));
    session->section_end = document->count ? document->records[0].start : document->length;
    while (pos < document->length) {
	size_t line = pos, start, end;
	while (pos < document->length && document->data[pos] != '\n')
	    pos++;
	end = pos;
	if (pos < document->length)
	    pos++;
	start = line;
	while (start < end && (document->data[start] == ' ' || document->data[start] == '\t'))
	    start++;
	while (end > start && (document->data[end - 1] == '\r' ||
			       document->data[end - 1] == ' ' || document->data[end - 1] == '\t'))
	    end--;
	if (start == end)
	    continue;
	if (document->data[start] != '.') {
	    if (in_session) {
		session->section_end = line;
		in_session = 0;
	    }
	    if (end - start == 7 && memcmp(document->data + start, "session", 7) == 0) {
		if (session->has_section) {
		    syslog(LOG_ERR, "%s: duplicate session section\n", __func__);
		    return -1;
		}
		session->has_section = 1;
		session->section_end = document->length;
		in_session = 1;
	    }
	    continue;
	}
	if (in_session && end - start >= 4 &&
	    memcmp(document->data + start, ".id=", 4) == 0) {
	    size_t value_start = start + 4, i;
	    unsigned int value = 0;
	    if (session->has_value) {
		syslog(LOG_ERR, "%s: duplicate session.id\n", __func__);
		return -1;
	    }
	    while (value_start < end &&
		   (document->data[value_start] == ' ' || document->data[value_start] == '\t'))
		value_start++;
	    if (value_start == end) {
		syslog(LOG_ERR, "%s: empty session.id\n", __func__);
		return -1;
	    }
	    for (i = value_start; i < end; i++) {
		unsigned char digit = document->data[i];
		if (digit < '0' || digit > '9') {
		    syslog(LOG_ERR, "%s: invalid session.id\n", __func__);
		    return -1;
		}
		if (value <= UINT16_MAX)
		    value = value * 10U + (digit - '0');
	    }
	    if (value > UINT16_MAX) {
		session->out_of_range = 1;
		value = 0;
	    }
	    session->value = (uint16_t)value;
	    session->value_start = value_start;
	    session->value_end = end;
	    session->has_value = 1;
	}
    }
    return 0;
}

static int cs2_core_store_session(struct cs2_core_t *core, uint16_t value) {
    struct cs2_session_location session;
    struct cs2_config_document *document;
    FILE *output;
    char *data = NULL;
    size_t length = 0, start, end;
    int failed;

    if (cs2_core_find_session(core->loco_document, &session) < 0)
	return -1;
    start = session.has_value ? session.value_start : session.section_end;
    end = session.has_value ? session.value_end : start;
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't build session configuration:", strerror(errno));
	return -1;
    }
    failed = fwrite(core->loco_document->data, 1, start, output) != start;
    if (!failed && !session.has_value && start &&
	core->loco_document->data[start - 1] != '\n' && fputc('\n', output) == EOF)
	failed = 1;
    if (!failed && !session.has_section && fputs("session\n", output) == EOF)
	failed = 1;
    if (!failed && fprintf(output, session.has_value ? "%u" : " .id=%u\n", value) < 0)
	failed = 1;
    if (!failed && fwrite(core->loco_document->data + end, 1,
			  core->loco_document->length - end, output) != core->loco_document->length - end)
	failed = 1;
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(data);
	syslog(LOG_ERR, "%s: can't build session configuration\n", __func__);
	return -1;
    }
    document = cs2_config_document_create(data, length, "lokomotive");
    if (!document)
	return -1;
    if (cs2_config_write_loco_file(core, document) < 0) {
	cs2_config_document_free(document);
	return -1;
    }
    cs2_config_document_free(core->loco_document);
    core->loco_document = document;
    return 0;
}

static int cs2_core_load_session(struct cs2_core_t *core) {
    struct cs2_session_location session;

    if (cs2_core_find_session(core->loco_document, &session) < 0)
	return -1;
    if (session.has_value && !session.out_of_range) {
	core->mfx_session = session.value;
	return 0;
    }
    if (session.out_of_range)
	syslog(LOG_WARNING, "%s: session.id exceeds 65535; initializing to 1\n", __func__);
    else
	syslog(LOG_NOTICE, "%s: session.id missing; initializing to 1\n", __func__);
    if (cs2_core_store_session(core, 1) < 0)
	return -1;
    core->mfx_session = 1;
    return 0;
}

static int cs2_core_status_path(char *path, size_t path_size,
				const char *config_dir, const char *name) {
    int length = snprintf(path, path_size, "%s%s", config_dir, name);

    if (length < 0 || (size_t)length >= path_size) {
	syslog(LOG_ERR, "%s: status file path is too long\n", __func__);
	return -1;
    }
    return 0;
}

static struct cs2_config_document *cs2_core_load_status_document(const char *path,
								 const char *entry) {
    struct cs2_config_document *document;

    if (access(path, F_OK) < 0) {
	if (errno != ENOENT) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't access status file:", strerror(errno));
	    return NULL;
	}
	syslog(LOG_NOTICE, "%s: status file %s is missing; starting with empty state\n",
	       __func__, path);
	{
	    char *empty = strdup("");
	    if (!empty) {
		fprint_syslog_wc(stderr, LOG_ERR, "can't allocate empty status data:", strerror(errno));
		return NULL;
	    }
	    document = cs2_config_document_create(empty, 0, entry);
	}
	if (!document)
	    syslog(LOG_ERR, "%s: can't allocate empty status document\n", __func__);
	return document;
    }
    return cs2_config_document_load(path, entry);
}

static int cs2_core_record_field(const struct cs2_config_document *document,
				 const struct cs2_config_record *record,
				 const char *field, char *value, size_t value_size) {
    size_t position = record->start;
    size_t field_length = strlen(field);

    while (position < record->end) {
	size_t start = position, end, value_start, value_length;
	while (position < record->end && document->data[position] != '\n')
	    position++;
	end = position;
	if (position < record->end)
	    position++;
	if (end > start && document->data[end - 1] == '\r')
	    end--;
	while (start < end && (document->data[start] == ' ' || document->data[start] == '\t'))
	    start++;
	if (end - start <= field_length ||
	    memcmp(document->data + start, field, field_length) != 0 ||
	    document->data[start + field_length] != '=')
	    continue;
	value_start = start + field_length + 1;
	while (value_start < end &&
	       (document->data[value_start] == ' ' || document->data[value_start] == '\t'))
	    value_start++;
	value_length = end - value_start;
	while (value_length &&
	       (document->data[value_start + value_length - 1] == ' ' ||
		document->data[value_start + value_length - 1] == '\t'))
	    value_length--;
	if (value_length >= value_size)
	    return -1;
	memcpy(value, document->data + value_start, value_length);
	value[value_length] = '\0';
	return 1;
    }
    return 0;
}

static int cs2_core_parse_u32(const char *text, uint32_t *value) {
    char *end;
    unsigned long parsed;

    if (!text[0] || text[0] == '-')
	return -1;
    errno = 0;
    parsed = strtoul(text, &end, 0);
    if (errno || end == text || *end || parsed > UINT32_MAX)
	return -1;
    *value = (uint32_t)parsed;
    return 0;
}

static int cs2_core_record_u32(const struct cs2_config_document *document,
			       const struct cs2_config_record *record,
			       const char *field, uint32_t *value) {
    char text[MAXLINE];
    int found = cs2_core_record_field(document, record, field, text, sizeof(text));

    if (found <= 0)
	return found;
    return cs2_core_parse_u32(text, value) < 0 ? -1 : 1;
}

static int cs2_core_set_status_value(struct cs2_core_status_value **values,
				     size_t *count, uint32_t id, uint32_t value) {
    struct cs2_core_status_value *resized;
    size_t i;

    for (i = 0; i < *count; i++) {
	if ((*values)[i].id == id) {
	    (*values)[i].value = value;
	    return 0;
	}
    }
    if (*count == SIZE_MAX / sizeof(**values)) {
	syslog(LOG_ERR, "%s: too many status entries\n", __func__);
	return -1;
    }
    resized = realloc(*values, (*count + 1) * sizeof(**values));
    if (!resized) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate status entry:", strerror(errno));
	return -1;
    }
    *values = resized;
    (*values)[*count].id = id;
    (*values)[*count].value = value;
    (*count)++;
    return 0;
}

static int cs2_core_load_status_values(const char *path, const char *entry,
				       const char *id_field, const char *value_field,
				       struct cs2_core_status_value **values,
				       size_t *count) {
    struct cs2_config_document *document;
    size_t i;

    document = cs2_core_load_status_document(path, entry);
    if (!document)
	return -1;
    for (i = 0; i < document->count; i++) {
	uint32_t id, value = 0;
	int found = cs2_core_record_u32(document, &document->records[i], id_field, &id);
	int value_found;
	if (found != 1) {
	    syslog(LOG_ERR, "%s: invalid or missing %s in %s\n", __func__, id_field, path);
	    cs2_config_document_free(document);
	    return -1;
	}
	value_found = cs2_core_record_u32(document, &document->records[i], value_field, &value);
	if (value_found < 0) {
	    syslog(LOG_ERR, "%s: invalid %s in %s\n", __func__, value_field, path);
	    cs2_config_document_free(document);
	    return -1;
	}
	if (cs2_core_set_status_value(values, count, id, value) < 0) {
	    cs2_config_document_free(document);
	    return -1;
	}
    }
    cs2_config_document_free(document);
    return 0;
}

static struct cs2_core_loco *cs2_core_find_loco_by_name(struct cs2_core_t *core,
							 const char *name) {
    size_t i;

    for (i = 0; i < core->loco_count; i++)
	if (strcmp(core->locos[i].config.name, name) == 0)
	    return &core->locos[i];
    return NULL;
}

static int cs2_core_load_loco_status(struct cs2_core_t *core, const char *path) {
    struct cs2_config_document *document;
    size_t i;

    document = cs2_core_load_status_document(path, "lokomotive");
    if (!document)
	return -1;
    for (i = 0; i < document->count; i++) {
	const struct cs2_config_record *record = &document->records[i];
	struct cs2_core_loco *loco;
	char name[MAXLINE];
	uint32_t value;
	int found = cs2_core_record_field(document, record, ".name", name, sizeof(name));
	size_t position = record->start;
	unsigned int function = UINT_MAX;
	int in_functions = 0;

	if (found != 1) {
	    syslog(LOG_ERR, "%s: missing locomotive name in %s\n", __func__, path);
	    cs2_config_document_free(document);
	    return -1;
	}
	loco = cs2_core_find_loco_by_name(core, name);
	if (!loco)
	    continue;
	found = cs2_core_record_u32(document, record, ".velocity", &value);
	if (found < 0 || (found == 1 && value > 1023)) {
	    syslog(LOG_ERR, "%s: invalid locomotive velocity in %s\n", __func__, path);
	    cs2_config_document_free(document);
	    return -1;
	}
	if (found == 1)
	    loco->velocity = value;
	found = cs2_core_record_u32(document, record, ".richtung", &value);
	if (found < 0 || (found == 1 && value > 3)) {
	    syslog(LOG_ERR, "%s: invalid locomotive direction in %s\n", __func__, path);
	    cs2_config_document_free(document);
	    return -1;
	}
	if (found == 1)
	    loco->direction = value;
	while (position < record->end) {
	    size_t start = position, end;
	    while (position < record->end && document->data[position] != '\n')
		position++;
	    end = position;
	    if (position < record->end)
		position++;
	    while (start < end && isspace((unsigned char)document->data[start]))
		start++;
	    if (end > start && document->data[end - 1] == '\r')
		end--;
	    while (end > start && isspace((unsigned char)document->data[end - 1]))
		end--;
	    if ((end - start == 10 && memcmp(document->data + start, "funktionen", 10) == 0) ||
		(end - start == 11 && memcmp(document->data + start, ".funktionen", 11) == 0)) {
		in_functions = 1;
		function = UINT_MAX;
		continue;
	    }
	    if (start < end && document->data[start] == '.' &&
		(start + 1 >= end || document->data[start + 1] != '.'))
		in_functions = 0;
	    if (!in_functions || end - start < 5)
		continue;
	    if (end - start >= 5 && memcmp(document->data + start, "..nr=", 5) == 0) {
		char text[MAXLINE];
		size_t length = end - start - 5;
		if (length >= sizeof(text)) {
		    cs2_config_document_free(document);
		    return -1;
		}
		memcpy(text, document->data + start + 5, length);
		text[length] = '\0';
		if (cs2_core_parse_u32(text, &value) < 0 || value >= MAX_LOCO_FUNCTIONS) {
		    syslog(LOG_ERR, "%s: invalid locomotive function number in %s\n", __func__, path);
		    cs2_config_document_free(document);
		    return -1;
		}
		function = value;
		continue;
	    }
	    if (function != UINT_MAX && end - start >= 7 &&
		memcmp(document->data + start, "..wert=", 7) == 0) {
		char text[MAXLINE];
		size_t length = end - start - 7;
		if (length >= sizeof(text)) {
		    cs2_config_document_free(document);
		    return -1;
		}
		memcpy(text, document->data + start + 7, length);
		text[length] = '\0';
		if (cs2_core_parse_u32(text, &value) < 0 || value > 31) {
		    syslog(LOG_ERR, "%s: invalid locomotive function value in %s\n", __func__, path);
		    cs2_config_document_free(document);
		    return -1;
		}
		loco->function_value[function] = value;
		if (loco->function_count <= function)
		    loco->function_count = function + 1;
	    }
	}
    }
    cs2_config_document_free(document);
    return 0;
}

static int cs2_core_add_gbs_mapping(struct cs2_core_t *core, uint32_t element_id,
				    uint32_t source_id, int is_contact) {
    struct cs2_core_gbs_mapping *resized;
    size_t i;

    for (i = 0; i < core->gbs_mapping_count; i++)
	if (core->gbs_mappings[i].element_id == element_id &&
	    core->gbs_mappings[i].is_contact == is_contact) {
	    core->gbs_mappings[i].source_id = source_id;
	    return 0;
	}
    if (core->gbs_mapping_count == SIZE_MAX / sizeof(*core->gbs_mappings))
	return -1;
    resized = realloc(core->gbs_mappings,
		      (core->gbs_mapping_count + 1) * sizeof(*core->gbs_mappings));
    if (!resized) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate track status mapping:", strerror(errno));
	return -1;
    }
    core->gbs_mappings = resized;
    core->gbs_mappings[core->gbs_mapping_count].element_id = element_id;
    core->gbs_mappings[core->gbs_mapping_count].source_id = source_id;
    core->gbs_mappings[core->gbs_mapping_count].is_contact = is_contact;
    core->gbs_mapping_count++;
    return 0;
}

static int cs2_core_load_gbs_mappings(struct cs2_core_t *core) {
    size_t page;

    if (!page_name)
	return 0;
    for (page = 0; page < MAX_TRACK_PAGE; page++) {
	char path[MAXLINE];
	struct cs2_config_document *document;
	size_t i;
	int length;

	if (!page_name[page])
	    continue;
	length = snprintf(path, sizeof(path), "%sgleisbilder/%s",
			  core->config_dir, page_name[page]);
	if (length < 0 || (size_t)length >= sizeof(path)) {
	    syslog(LOG_ERR, "%s: track page path is too long\n", __func__);
	    return -1;
	}
	if (access(path, F_OK) < 0) {
	    if (errno == ENOENT)
		continue;
	    fprint_syslog_wc(stderr, LOG_ERR, "can't access track page:", strerror(errno));
	    return -1;
	}
	document = cs2_config_document_load(path, "element");
	if (!document)
	    return -1;
	for (i = 0; i < document->count; i++) {
	    char type[MAXLINE];
	    uint32_t element_id, article, device_id, source_id;
	    int type_found = cs2_core_record_field(document, &document->records[i],
						   ".typ", type, sizeof(type));
	    int id_found, article_found, device_found;

	    if (type_found < 0) {
		cs2_config_document_free(document);
		return -1;
	    }
	    if (type_found != 1)
		continue;
	    id_found = cs2_core_record_u32(document, &document->records[i], ".id", &element_id);
	    article_found = cs2_core_record_u32(document, &document->records[i], ".artikel", &article);
	    if (id_found != 1 || article_found != 1)
		continue;
	    if (strcmp(type, "s88kontakt") == 0) {
		device_found = cs2_core_record_u32(document, &document->records[i],
						   ".deviceId", &device_id);
		if (device_found != 1 || article > UINT16_MAX || device_id > UINT16_MAX)
		    continue;
		source_id = (device_id << 16) | article;
	    } else {
		source_id = article;
	    }
	    if (cs2_core_add_gbs_mapping(core, element_id, source_id,
					 strcmp(type, "s88kontakt") == 0) < 0) {
		cs2_config_document_free(document);
		return -1;
	    }
	}
	cs2_config_document_free(document);
    }
    return 0;
}

static int cs2_core_load_status(struct cs2_core_t *core) {
    char path[MAXLINE];

    if (cs2_core_status_path(path, sizeof(path), core->config_dir, "lokomotive.sr2") < 0 ||
	cs2_core_load_loco_status(core, path) < 0)
	return -1;
    if (cs2_core_status_path(path, sizeof(path), core->config_dir, "magnetartikel.sr2") < 0 ||
	cs2_core_load_status_values(path, "artikel", ".id", ".stellung",
				    &core->magnet_status, &core->magnet_status_count) < 0)
	return -1;
    if (cs2_core_status_path(path, sizeof(path), core->config_dir, "gleisbild.sr2") < 0 ||
	cs2_core_load_status_values(path, "element", ".id", ".zustand",
				    &core->gbs_status, &core->gbs_status_count) < 0)
	return -1;
    if (cs2_core_status_path(path, sizeof(path), core->config_dir, "fahrstrassen.sr2") < 0 ||
	cs2_core_load_status_values(path, "fahrstrasse", ".id", ".on",
				    &core->fahrstrassen_status,
				    &core->fahrstrassen_status_count) < 0)
	return -1;
    return cs2_core_load_gbs_mappings(core);
}

static void cs2_core_update_status(struct cs2_core_t *core, uint32_t canid,
				  const unsigned char *frame) {
    unsigned int command = (canid >> 17) & 0xFF;

    if (!(canid & 0x10000))
	return;
    if (command == 0x0B && (frame[4] == 6 || frame[4] == 8)) {
	uint32_t id;
	size_t i;
	memcpy(&id, &frame[5], sizeof(id));
	id = ntohl(id);
	if (cs2_core_set_status_value(&core->magnet_status,
				      &core->magnet_status_count, id, frame[9]) < 0)
	    syslog(LOG_ERR, "%s: can't update magnet status\n", __func__);
	for (i = 0; i < core->gbs_mapping_count; i++)
	    if (!core->gbs_mappings[i].is_contact &&
		core->gbs_mappings[i].source_id == id) {
		if (cs2_core_set_status_value(&core->gbs_status,
					      &core->gbs_status_count,
					      core->gbs_mappings[i].element_id,
					      frame[9]) < 0)
		    syslog(LOG_ERR, "%s: can't update track status\n", __func__);
	    }
    } else if (command == 0x1D && frame[4] == 8) {
	uint32_t contact_uid;
	size_t i;
	memcpy(&contact_uid, &frame[5], sizeof(contact_uid));
	contact_uid = ntohl(contact_uid);
	for (i = 0; i < core->gbs_mapping_count; i++)
	    if (core->gbs_mappings[i].is_contact &&
		core->gbs_mappings[i].source_id == contact_uid) {
		if (cs2_core_set_status_value(&core->gbs_status,
					      &core->gbs_status_count,
					      core->gbs_mappings[i].element_id,
					      frame[10]) < 0)
		    syslog(LOG_ERR, "%s: can't update track status\n", __func__);
	    }
    }
}

static void cs2_core_update_loco(struct cs2_core_t *core, uint32_t canid, unsigned char *frame) {
    uint32_t uid;
    unsigned int command = (canid >> 17) & 0xFF;
    size_t i;

    if (!(canid & 0x10000) ||
	!((command == 0x04 && frame[4] == 6) ||
	  (command == 0x05 && frame[4] == 5) ||
	  (command == 0x06 && (frame[4] == 6 || frame[4] == 8))))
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
	} else if (command == 0x05 && frame[9] >= 1 && frame[9] <= 3) {
	    unsigned int direction = frame[9] == 3 ? 3 - loco->direction : frame[9];
	    if (loco->direction != direction)
		loco->velocity = 0;
	    loco->direction = direction;
	} else if (command == 0x06 && frame[9] < MAX_LOCO_FUNCTIONS) {
	    loco->function_value[frame[9]] = frame[10] ? 1 : 0;
	    if (loco->function_count <= frame[9])
		loco->function_count = frame[9] + 1;
	}
    }
}

/*
 * Initialize the core context, load local CS2 config data and store the
 * gateway I/O callbacks. The context must be zero-initialized by the
 * caller; options parsed before this call (slave mode, verbose, ...) are
 * preserved. The config clone state machine starts inactive.
 * Master mode: the 60113 start frame is sent to CAN, UDP and TCP first and
 * the periodic CAN member ping timer (PING_TIME seconds) is armed. Slave
 * mode: neither happens. Returns -1 if paths
 * are too long, configuration cannot be created or loaded, start frames
 * could not be sent, or the timer could not start.
 */
int cs2_core_init(struct cs2_core_t *core, const struct cs2_core_io *io, char *config_dir) {
    char track_file[MAXLINE];
    char route_file[MAXLINE];
    char loco_file[MAXLINE];
    char magnet_file[MAXLINE];
    size_t dir_len;
    int path_len, track_exists;
    struct itimerspec timer = { { PING_TIME, 0 }, { PING_TIME, 0 } };

    core->io = *io;
    cs2_core_init_identity(core, CS2_EMU_DEVICE_UID);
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
    path_len = snprintf(route_file, sizeof(route_file), "%sfahrstrassen.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(route_file)) {
	fprint_syslog(stderr, LOG_ERR, "route config file path is too long");
	return -1;
    }
    path_len = snprintf(loco_file, sizeof(loco_file), "%slokomotive.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(loco_file)) {
	fprint_syslog(stderr, LOG_ERR, "config file path is too long");
	return -1;
    }
    path_len = snprintf(magnet_file, sizeof(magnet_file), "%smagnetartikel.cs2", config_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(magnet_file)) {
	fprint_syslog(stderr, LOG_ERR, "magnet config file path is too long");
	return -1;
    }
    if (cs2_core_create_missing_config(loco_file,
	    "[lokomotive]\nversion\n .major=0\n .minor=3\nsession\n .id=1\n") < 0 ||
	cs2_core_create_missing_config(magnet_file,
	    "[magnetartikel]\nversion\n .major=0\n .minor=1\n") < 0)
	return -1;
    track_exists = cs2_core_optional_config_exists(track_file);
    cs2_core_optional_config_exists(route_file);
    core->loco_document = cs2_config_document_load(loco_file, "lokomotive");
    if (!core->loco_document || cs2_core_load_locos(core, loco_file) < 0) {
	cs2_core_close(core);
	return -1;
    }
    if (core->slave) {
	core->ms2_sync = calloc(1, sizeof(*core->ms2_sync));
	if (!core->ms2_sync) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 sync:", strerror(errno));
	    cs2_core_close(core);
	    return -1;
	}
	core->ms2_sync->rx.guihash = core->device_hash;
	if (cs2_core_enqueue_can_frame(core, core->member_ping) < 0) {
	    cs2_core_close(core);
	    return -1;
	}
	return 0;
    }
    core->magnet_document = cs2_config_document_load(magnet_file, "artikel");
    if (!core->loco_document || !core->magnet_document ||
	core->loco_document->count != core->loco_count) {
	syslog(LOG_ERR, "%s: inconsistent locomotive or magnet configuration\n", __func__);
	cs2_core_close(core);
	return -1;
    }
    if (cs2_core_load_session(core) < 0) {
	cs2_core_close(core);
	return -1;
    }
    mfx_initialize(core);
    if (!core->mfx) {
	cs2_core_close(core);
	return -1;
    }
    if (!page_name) {
	page_name = calloc(MAX_TRACK_PAGE + 1, sizeof(char *));
	if (!page_name) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate track page names:", strerror(errno));
	    cs2_core_close(core);
	    return -1;
	}
    }
    core->cfg.page_name = calloc(MAX_TRACK_PAGE + 1, sizeof(char *));
    if (!core->cfg.page_name) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate cloned track page names:", strerror(errno));
	cs2_core_close(core);
	return -1;
    }
    core->cfg.dir = config_dir;
    if (track_exists) {
	char **loaded_pages = cs2_config_read_track_file(track_file, page_name);
	if (loaded_pages)
	    page_name = loaded_pages;
    }
    if (cs2_core_load_status(core) < 0) {
	cs2_core_close(core);
	return -1;
    }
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
    cs2_ms2_close(core);
    mfx_close(core);
    cs2_config_stream_close(core);
    cs2_config_request_close(core);
    for (i = 0; i < core->loco_count; i++)
	cs2_core_free_loco(&core->locos[i]);
    free(core->locos);
    core->locos = NULL;
    core->loco_count = 0;
    free(core->magnet_status);
    core->magnet_status = NULL;
    core->magnet_status_count = 0;
    free(core->gbs_status);
    core->gbs_status = NULL;
    core->gbs_status_count = 0;
    free(core->fahrstrassen_status);
    core->fahrstrassen_status = NULL;
    core->fahrstrassen_status_count = 0;
    free(core->gbs_mappings);
    core->gbs_mappings = NULL;
    core->gbs_mapping_count = 0;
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

int cs2_core_parse_track_protocols(const char *text, uint8_t *protocols) {
    uint8_t mask = 0;
    const char *end;
    size_t len;

    if (!*text) {
	*protocols = 0;
	return 0;
    }
    do {
	end = strchr(text, ',');
	len = end ? (size_t)(end - text) : strlen(text);
	if (len == 3 && strncasecmp(text, "mm2", len) == 0)
	    mask |= CS2_PROT_MM2;
	else if (len == 3 && strncasecmp(text, "mfx", len) == 0)
	    mask |= CS2_PROT_MFX;
	else if (len == 3 && strncasecmp(text, "dcc", len) == 0)
	    mask |= CS2_PROT_DCC;
	else
	    return -1;
	text = end ? end + 1 : NULL;
    } while (text);
    *protocols = mask;
    return 0;
}

/* Queue the Gleisbox (60113) start frame for CAN before the gateway loop runs. */
int cs2_core_send_start_frames(struct cs2_core_t *core) {
    unsigned char frame[CAN_ENCAP_SIZE];

    cs2_frame_init(frame, CS2_CMD_SYSTEM, 0, core->device_hash, 6);
    /* Target UID 0 addresses all devices. */
    frame[9] = CS2_SUBCMD_SET_TRACK_PROTOCOLS;
    frame[10] = core->track_protocols ? core->track_protocols : CS2_PROT_ALL;
    if (core->io.can_enqueue(core->io.arg, frame) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't enable track protocols");
	return -1;
    } else {
	if (core->cfg.verbose) {
	    printf("                CAN enabled track protocols: 0x%02X\n", frame[10]);
	    print_can_frame(CAN_FORMAT_STRG, frame, core->cfg.verbose);
	}
    }
    return 0;
}

/*
 * Send a CAN member ping: the CAN-bound bootloader service frame (0x1B)
 * and the ping itself (0x18) are queued for the CAN bus (paced,
 * non-blocking). The gateway distributes the frames to network clients.
 * Returns -1 if a frame could not be sent.
 */
int cs2_core_send_ping(struct cs2_core_t *core) {
    int ret = 0;

    if (core->io.can_enqueue(core->io.arg, core->bootloader_can_bound) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN bootloader service frame");
	ret = -1;
    } else {
	if (core->cfg.verbose) {
	    printf("                CAN bootloader service frame written\n");
	    print_can_frame(CAN_FORMAT_STRG, core->bootloader_can_bound, core->cfg.verbose);
	}
    }
    if (core->io.can_enqueue(core->io.arg, core->member_ping) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN ping");
	ret = -1;
    } else {
	if (core->cfg.verbose)
	    print_can_frame(CAN_FORMAT_STRG, core->member_ping, core->cfg.verbose);
    }
    return ret;
}

/*
 * Start cloning the config from a CAN member. The answer is received as a
 * config data stream by the core, which then walks through the remaining
 * cs2_configs entries.
 */
int cs2_core_copy_config(struct cs2_core_t *core) {
    char *ptr;
    unsigned char newframe[CAN_ENCAP_SIZE];

    syslog(LOG_NOTICE, "%s %d: copy config request\n", __func__, __LINE__);
    /* strip old subdir if needed */
    ptr = strstr(core->cfg.dir, "gleisbilder/");
    if (ptr)
	*ptr = 0;
    cs2_frame_init(newframe, CS2_CMD_CONFIG_REQUEST, 0, core->device_hash, 8);

    if (core->cfg.verbose)
	printf("getting %s filename %s\n", cs2_configs[0][0], cs2_configs[0][1]);

    core->cfg.name = cs2_configs[0][1];
    memcpy(&newframe[5], cs2_configs[0][0], strlen(cs2_configs[0][0]));
    core->cfg.next = 1;

    if (core->io.can_enqueue(core->io.arg, newframe) < 0) {
	syslog(LOG_ERR, "%s: can't queue first config request\n", __func__);
	core->cfg.state = CS2_STATE_INACTIVE;
	return -1;
    }
    core->cfg.cs2_config_copy = 0;
    core->cfg.state = CS2_STATE_NORMAL_CONFIG;
    return 0;
}

/*
 * Logical processing of a frame received from the CAN bus. Forwarding to
 * UDP/TCP is done by the gateway.
 */
void cs2_core_handle_can_frame(struct cs2_core_t *core, struct can_frame *frame) {
    unsigned char netframe[CAN_ENCAP_SIZE];
    uint32_t canid;

    memset(netframe, 0, CAN_ENCAP_SIZE);
    canid = htonl(frame->can_id & CAN_EFF_MASK);
    memcpy(netframe, &canid, 4);
    netframe[4] = frame->can_dlc;
    memcpy(&netframe[5], frame->data, 8);
    cs2_core_handle_frame(core, netframe);
}

static int cs2_core_config_copy_advance(struct cs2_config_data_t *config_data,
					cs2_config_send_fn send, void *arg) {
    unsigned int state;
    unsigned char newframe[CAN_ENCAP_SIZE];
    char *filename;

    state = config_data->state;
    switch (state) {
    case CS2_STATE_INACTIVE:
        break;
    case CS2_STATE_NORMAL_CONFIG:
        if (cs2_configs[config_data->next][0]) {
        cs2_frame_init(newframe, CS2_CMD_CONFIG_REQUEST, 0, config_data->guihash, 8);
        if (config_data->verbose)
            printf("getting %s filename %s\n", cs2_configs[config_data->next][0], cs2_configs[config_data->next][1]);
        config_data->name = cs2_configs[config_data->next][1];
        syslog(LOG_NOTICE, "%s: getting %s filename %s\n", __func__, cs2_configs[config_data->next][0], config_data->name);
        memcpy(&newframe[5], cs2_configs[config_data->next][0], strlen(cs2_configs[config_data->next][0]));
        if (send(arg, -1, newframe, CAN_ENCAP_SIZE) < 0) {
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
        return 0;
        }
        int filename_length = snprintf(filename, MAXLINE, "%sgleisbild.cs2", config_data->dir);
        if (filename_length < 0 || filename_length >= MAXLINE) {
            syslog(LOG_ERR, "%s: track config path is too long\n", __func__);
            config_data->state = CS2_STATE_INACTIVE;
            free(filename);
            return 0;
        }
        if (config_data->verbose)
        printf("read track file %s dir %s\n", filename, config_data->dir);
        syslog(LOG_NOTICE, "%s: read track file %s dir %s\n", __func__, filename, config_data->dir);
        config_data->page_name = cs2_config_read_track_file(filename, config_data->page_name);
        if (config_data->page_name == NULL) {
        fprint_syslog(stderr, LOG_ERR, "can't finish CAN member copy config request");
        config_data->state = CS2_STATE_INACTIVE;
        free(filename);
        return 0;
        }
        if (config_data->verbose)
        printf("copy track file %s dir %s\n", filename, config_data->dir);
        syslog(LOG_NOTICE, "%s: track track file %s dir %s (global)\n", __func__, filename, config_data->dir);
        page_name = cs2_config_read_track_file(filename, config_data->page_name);

        if (config_data->page_name) {
        size_t page;
        static const char track_prefix[] = "gleisbilder/";
        for (page = 0; page < MAX_TRACK_PAGE; page++) {
            char *name = config_data->page_name[page];
            char *relative;
            size_t name_length, relative_length;
            if (!name)
                continue;
            name_length = strnlen(name, MAXLINE);
            if (name_length >= MAXLINE) {
                syslog(LOG_ERR, "%s: track page name is too long\n", __func__);
                config_data->state = CS2_STATE_INACTIVE;
                free(filename);
                return 0;
            }
            relative_length = sizeof(track_prefix) - 1 + name_length;
            if (relative_length >= MAXLINE)
                continue;
            relative = malloc(relative_length + 1);
            if (!relative) {
                fprint_syslog_wc(stderr, LOG_ERR, "can't allocate track page name:", strerror(errno));
                config_data->state = CS2_STATE_INACTIVE;
                free(filename);
                return 0;
            }
            snprintf(relative, relative_length + 1, "%s%s", track_prefix, name);
            free(name);
            config_data->page_name[page] = relative;
        }
        }
        if (config_data->verbose)
        print_pages(config_data->page_name);
        free(filename);
        config_data->track_index = 0;
        config_data->state = CS2_STATE_GET_TRACKS;
        /* falls through */
    case CS2_STATE_GET_TRACKS:
        if (config_data->track_index < MAX_TRACK_PAGE &&
            config_data->page_name &&
            config_data->page_name[config_data->track_index]) {
        cs2_frame_init(newframe, CS2_CMD_CONFIG_REQUEST, 0, config_data->guihash, 8);
        config_data->name = config_data->page_name[config_data->track_index];
        int request_length = snprintf((char *)&newframe[5], CAN_ENCAP_SIZE - 5,
                                      "gbs-%u", (unsigned int)config_data->track_index);
        if (request_length < 0 || request_length >= (int)(CAN_ENCAP_SIZE - 5)) {
            syslog(LOG_ERR, "%s: track request name is too long\n", __func__);
            config_data->state = CS2_STATE_INACTIVE;
            return 0;
        }
        if (config_data->verbose)
            printf("getting track %s filename %s\n", &newframe[5], config_data->name);
        syslog(LOG_NOTICE, "%s: getting track %s filename %s\n", __func__, &newframe[5], config_data->name);
        if (send(arg, -1, newframe, CAN_ENCAP_SIZE) < 0) {
            syslog(LOG_ERR, "%s: can't send track config request\n", __func__);
            config_data->state = CS2_STATE_INACTIVE;
            return 0;
        }
        config_data->track_index++;
        } else {
        config_data->state = CS2_STATE_INACTIVE;
        }
        break;
    case CS2_STATE_BROADCAST_UPDATE:
    default:
        config_data->state = CS2_STATE_INACTIVE;
        break;
    }
    return 1;
}

static int cs2_core_config_copy_failed(struct cs2_config_data_t *config_data,
				       cs2_config_send_fn send, void *arg) {
    if (config_data->state == CS2_STATE_NORMAL_CONFIG ||
	config_data->state == CS2_STATE_GET_TRACKS) {
	syslog(LOG_ERR, "%s: skipping failed config file %s\n", __func__,
	       config_data->name ? config_data->name : "(unknown)");
	return cs2_core_config_copy_advance(config_data, send, arg);
    }
    config_data->state = CS2_STATE_INACTIVE;
    return 0;
}

static int cs2_core_config_copy_next(struct cs2_config_data_t *config_data,
				     cs2_config_send_fn send, void *arg) {
    if (!cs2_config_write(config_data)) {
	cs2_core_config_copy_failed(config_data, send, arg);
	return 0;
    }
    return cs2_core_config_copy_advance(config_data, send, arg);
}

static int cs2_core_enqueue_config_frames(void *arg, int destination,
					  unsigned char *data, int length) {
    struct cs2_core_t *core = arg;
    int offset;

    (void)destination;
    if (length % CAN_ENCAP_SIZE) {
	syslog(LOG_ERR, "%s: invalid CAN stream length %d\n", __func__, length);
	return -1;
    }
    for (offset = 0; offset < length; offset += CAN_ENCAP_SIZE) {
	if (cs2_core_enqueue_can_frame(core, data + offset) < 0)
	    return -1;
    }
    return 0;
}

static int cs2_ms2_info_has_field(const char *text, const char *field, size_t length) {
    const char *line = text;
    while (*line) {
	const char *end = strchr(line, '\n');
	const char *content = line;
	size_t n = end ? (size_t)(end - line) : strlen(line);
	if (n && line[n - 1] == '\r')
	    n--;
	while (n && (*content == ' ' || *content == '\t')) {
	    content++;
	    n--;
	}
	if (n >= length && memcmp(content, field, length) == 0 &&
	    (n == length || content[length] == '='))
	    return 1;
	if (!end)
	    break;
	line = end + 1;
    }
    return 0;
}

static int cs2_ms2_preserved_section(const char *content, size_t length) {
    return (length == 4 && memcmp(content, ".fkt", 4) == 0) ||
	(length == 5 && memcmp(content, ".fkt2", 5) == 0) ||
	(length == 11 && memcmp(content, ".funktionen", 11) == 0) ||
	(length == 13 && memcmp(content, ".funktionen_2", 13) == 0) ||
	(length == 7 && memcmp(content, ".mfxAdr", 7) == 0);
}

static char *cs2_ms2_preserve_captured(const struct cs2_config_document *document,
				       size_t index, const char *info) {
    const struct cs2_config_record *record = &document->records[index];
    char *result = NULL;
    size_t length = 0, pos;
    FILE *output = open_memstream(&result, &length);
    int skip = 0, copy = 0, failed = 0;
    const char *line;

    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't preserve captured locomotive:", strerror(errno));
	return NULL;
    }
    for (line = info; *line && !failed;) {
	const char *next = strchr(line, '\n');
	const char *content = line;
	size_t n = next ? (size_t)(next - line) : strlen(line);
	size_t content_length;
	if (n && line[n - 1] == '\r')
	    n--;
	while ((size_t)(content - line) < n && (*content == ' ' || *content == '\t'))
	    content++;
	content_length = n - (size_t)(content - line);
	if (content_length && content[0] == '.' &&
	    (content_length == 1 || content[1] != '.'))
	    skip = cs2_ms2_preserved_section(content, content_length) ||
		(content_length >= 8 && memcmp(content, ".blocks=", 8) == 0);
	if (!skip && (fwrite(line, 1, n, output) != n || fputc('\n', output) == EOF))
	    failed = 1;
	if (!next)
	    break;
	line = next + 1;
    }
    pos = record->start;
    while (pos < record->end && document->data[pos] != '\n')
	pos++;
    if (pos < record->end)
	pos++;
    while (pos < record->end && !failed) {
	size_t start = pos, content, n, key_length;
	while (pos < record->end && document->data[pos] != '\n')
	    pos++;
	n = pos - start;
	if (pos < record->end)
	    pos++;
	if (n && document->data[start + n - 1] == '\r')
	    n--;
	content = start;
	while (content < start + n &&
	       (document->data[content] == ' ' || document->data[content] == '\t'))
	    content++;
	if (content < start + n && document->data[content] != '.')
	    break;
	if (content < start + n && document->data[content] == '.' &&
	    (content + 1 == start + n || document->data[content + 1] != '.')) {
	    key_length = 0;
	    while (content + key_length < start + n &&
		   document->data[content + key_length] != '=')
		key_length++;
	    copy = (key_length == 7 &&
		    memcmp(document->data + content, ".blocks", 7) == 0) ||
		cs2_ms2_preserved_section(document->data + content, n - (content - start)) ||
		!cs2_ms2_info_has_field(info, document->data + content, key_length);
	}
	if (copy && (fwrite(document->data + start, 1, n, output) != n ||
		     fputc('\n', output) == EOF))
	    failed = 1;
    }
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	syslog(LOG_ERR, "%s: can't preserve captured locomotive\n", __func__);
	free(result);
	return NULL;
    }
    return result;
}

static int cs2_ms2_import_loco(struct cs2_core_t *core, const char *text, size_t length,
			       const char *expected, int from_ms2) {
    struct cs2_core_t parsed = { 0 };
    struct cs2_core_loco *locos, *incoming;
    struct cs2_config_document *document;
    size_t index;
    char *merged_text = NULL, *old_name = NULL;
    int result = -1;

    if (read_loco_memory_pure(text, length, cs2_core_add_loco, &parsed) != 0 ||
	parsed.loco_count != 1) {
	syslog(LOG_ERR, "%s: invalid MS2 locomotive data\n", __func__);
	goto cleanup;
    }
    incoming = &parsed.locos[0];
    if (!incoming->config.name[0] ||
	(expected && strcmp(incoming->config.name, expected) != 0)) {
	syslog(LOG_ERR, "%s: MS2 locomotive does not match the request\n", __func__);
	goto cleanup;
    }
    if (expected && incoming->config.type &&
	strcmp(incoming->config.type, "mfx") == 0 && incoming->config.mfxuid) {
	struct cs2_ms2_bind *bind;
	for (bind = core->ms2_sync->binds; bind; bind = bind->next)
	    if (bind->uid == incoming->config.mfxuid && bind->discard_info) {
		syslog(LOG_NOTICE, "%s: ignoring stale MS2 locomotive response\n", __func__);
		result = 0;
		goto cleanup;
	    }
    }
    {
	struct cs2_ms2_bind *bind;
	for (bind = core->ms2_sync->binds; bind; bind = bind->next) {
	    if (expected && bind->in_flight && bind->name[0] &&
		strcmp(bind->name, expected) == 0 &&
		incoming->config.mfxuid != bind->uid) {
		syslog(LOG_WARNING, "%s: MS2 locomotive UID does not match the list\n",
		       __func__);
		goto cleanup;
	    }
	    if (bind->uid == incoming->config.mfxuid &&
		(bind->uid || (expected && bind->name[0] &&
			       strcmp(bind->name, expected) == 0)) &&
		incoming->config.uid != 0x4000U + bind->sid) {
		syslog(LOG_WARNING, "%s: stale MS2 locomotive SID for UID 0x%08x\n",
		       __func__, bind->uid);
		goto cleanup;
	    }
	}
    }
    for (index = 0; index < core->loco_count; index++)
	if (strcmp(core->locos[index].config.name, incoming->config.name) == 0)
	    break;
    if (incoming->config.type && strcmp(incoming->config.type, "mfx") == 0 &&
	incoming->config.mfxuid) {
	size_t other, uid_index = core->loco_count;
	for (other = 0; other < core->loco_count; other++) {
	    const struct loco_data_t *config = &core->locos[other].config;
	    if (config->type && strcmp(config->type, "mfx") == 0 &&
		config->mfxuid == incoming->config.mfxuid) {
		if (uid_index != core->loco_count) {
		    syslog(LOG_ERR, "%s: ambiguous MS2 decoder UID 0x%08x\n",
			   __func__, incoming->config.mfxuid);
		    goto cleanup;
		}
		uid_index = other;
	    }
	}
	if (uid_index != core->loco_count) {
	    if (index != core->loco_count && index != uid_index) {
		syslog(LOG_ERR, "%s: MS2 locomotive name belongs to another decoder\n", __func__);
		goto cleanup;
	    }
	    index = uid_index;
	} else if (index < core->loco_count && core->locos[index].config.type &&
		   strcmp(core->locos[index].config.type, "mfx") == 0 &&
		   core->locos[index].config.mfxuid &&
		   core->locos[index].config.mfxuid != incoming->config.mfxuid) {
	    syslog(LOG_ERR, "%s: MS2 locomotive name belongs to another decoder\n", __func__);
	    goto cleanup;
	}
    }
    if (index < core->loco_count) {
	size_t other;
	for (other = index + 1; other < core->loco_count; other++)
	    if (strcmp(core->locos[other].config.name, incoming->config.name) == 0) {
		syslog(LOG_ERR, "%s: ambiguous locomotive name %s\n",
		       __func__, incoming->config.name);
		goto cleanup;
	    }
    } else if (core->loco_count == SIZE_MAX / sizeof(*core->locos)) {
	syslog(LOG_ERR, "%s: too many locomotives\n", __func__);
	goto cleanup;
    }
    {
	unsigned int address;
	size_t other;
	if (cs2_mfx_loco_address(&incoming->config, &address))
	    for (other = 0; other < core->loco_count; other++)
		if (other != index && core->locos[other].config.uid == incoming->config.uid) {
		    syslog(LOG_WARNING, "%s: locomotive UID 0x%x is already assigned\n",
			   __func__, incoming->config.uid);
		    goto cleanup;
		}
    }
    if (core->loco_document->count != core->loco_count) {
	syslog(LOG_ERR, "%s: inconsistent locomotive document\n", __func__);
	goto cleanup;
    }
    if (index < core->loco_count &&
	strcmp(core->locos[index].config.name, incoming->config.name) != 0) {
	old_name = strdup(core->locos[index].config.name);
	if (!old_name) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't preserve locomotive name:", strerror(errno));
	    goto cleanup;
	}
    }
    if (from_ms2 && index < core->loco_count &&
	(!incoming->config.type || strcmp(incoming->config.type, "mfx") == 0) &&
	core->locos[index].config.type &&
	strcmp(core->locos[index].config.type, "mfx") == 0 &&
	core->locos[index].config.mfxuid &&
	(incoming->config.mfxuid == core->locos[index].config.mfxuid ||
	 (!incoming->config.mfxuid && incoming->config.uid == core->locos[index].config.uid)) &&
	core->locos[index].config.mfx_block_count) {
	merged_text = cs2_ms2_preserve_captured(core->loco_document, index, text);
	if (!merged_text)
	    goto cleanup;
	text = merged_text;
	length = strlen(text);
    } else if (index < core->loco_count && incoming->config.type &&
	strcmp(incoming->config.type, "mfx") == 0 &&
	core->locos[index].config.type &&
	strcmp(core->locos[index].config.type, "mfx") == 0 &&
	incoming->config.mfxuid &&
	incoming->config.mfxuid == core->locos[index].config.mfxuid &&
	!incoming->config.mfx_block_count && core->locos[index].config.mfx_block_count) {
	size_t merged_length = 0, i;
	FILE *output = open_memstream(&merged_text, &merged_length);
	int failed;
	if (!output) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't preserve MFX blocks:", strerror(errno));
	    goto cleanup;
	}
	failed = fwrite(text, 1, length, output) != length;
	if (!failed && length && text[length - 1] != '\n')
	    failed = fputc('\n', output) == EOF;
	if (!failed)
	    failed = fputs(" .blocks=", output) == EOF;
	for (i = 0; i < core->locos[index].config.mfx_block_count && !failed; i++)
	    failed = fprintf(output, "%s%u", i ? " " : "",
			     core->locos[index].config.mfx_blocks[i]) < 0;
	if (!failed)
	    failed = fputc('\n', output) == EOF;
	if (ferror(output))
	    failed = 1;
	if (fclose(output) != 0)
	    failed = 1;
	if (failed) {
	    syslog(LOG_ERR, "%s: can't preserve MFX blocks\n", __func__);
	    goto cleanup;
	}
	text = merged_text;
    }
    document = cs2_config_replace_loco(core->loco_document, index, text, &incoming->config);
    if (!document)
	goto cleanup;
    if (document->count != core->loco_count + (index == core->loco_count)) {
	syslog(LOG_ERR, "%s: inconsistent normalized locomotive document\n", __func__);
	cs2_config_document_free(document);
	goto cleanup;
    }
    {
	struct cs2_core_t normalized = { 0 };
	const struct cs2_config_record *record = &document->records[index];
	if (read_loco_memory_pure(document->data + record->start, record->end - record->start,
				  cs2_core_add_loco, &normalized) != 0 ||
	    normalized.loco_count != 1) {
	    syslog(LOG_ERR, "%s: invalid normalized locomotive data\n", __func__);
	    for (size_t i = 0; i < normalized.loco_count; i++)
		cs2_core_free_loco(&normalized.locos[i]);
	    free(normalized.locos);
	    cs2_config_document_free(document);
	    goto cleanup;
	}
	cs2_core_free_loco(incoming);
	*incoming = normalized.locos[0];
	free(normalized.locos);
    }
    if (index == core->loco_count) {
	locos = realloc(core->locos, (core->loco_count + 1) * sizeof(*locos));
	if (!locos) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive state:", strerror(errno));
	    cs2_config_document_free(document);
	    goto cleanup;
	}
	core->locos = locos;
    }
    if (cs2_config_write_loco_file(core, document) < 0) {
	cs2_config_document_free(document);
	goto cleanup;
    }
    if (index < core->loco_count) {
	incoming->velocity = core->locos[index].velocity;
	incoming->direction = core->locos[index].direction;
	incoming->ms2_delete_stage = core->locos[index].ms2_delete_stage;
	if (incoming->function_count < core->locos[index].function_count)
	    incoming->function_count = core->locos[index].function_count;
	memcpy(incoming->function_value, core->locos[index].function_value,
	       sizeof(incoming->function_value));
	cs2_core_free_loco(&core->locos[index]);
    } else {
	core->loco_count++;
    }
    core->locos[index] = *incoming;
    memset(incoming, 0, sizeof(*incoming));
    cs2_config_document_free(core->loco_document);
    core->loco_document = document;
    delete_loco_by_name(old_name ? old_name : core->locos[index].config.name);
    if (add_loco(&core->locos[index].config) != 0)
	syslog(LOG_ERR, "%s: can't update legacy locomotive data\n", __func__);
    {
	struct cs2_ms2_bind **link = &core->ms2_sync->binds;
	while (*link) {
	    struct cs2_ms2_bind *bind = *link;
	    if (bind->in_flight && !bind->dirty &&
		bind->uid == core->locos[index].config.mfxuid &&
		(bind->uid || (bind->name[0] &&
			       strcmp(bind->name, core->locos[index].config.name) == 0)) &&
		core->locos[index].config.uid == 0x4000U + bind->sid) {
		*link = bind->next;
		cs2_ms2_free_bind(bind);
	    } else {
		link = &bind->next;
	    }
	}
    }
    result = 0;
cleanup:
    free(merged_text);
    free(old_name);
    if (parsed.locos) {
	for (index = 0; index < parsed.loco_count; index++)
	    cs2_core_free_loco(&parsed.locos[index]);
	free(parsed.locos);
    }
    return result;
}

static struct cs2_ms2_cv *cs2_ms2_cv(struct cs2_ms2_bind *bind, uint16_t number,
				     int create) {
    struct cs2_ms2_cv *cv;
    for (cv = bind->cvs; cv; cv = cv->next)
	if (cv->number == number)
	    return cv;
    if (!create)
	return NULL;
    cv = calloc(1, sizeof(*cv));
    if (!cv) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 decoder CV:", strerror(errno));
	return NULL;
    }
    cv->number = number;
    cv->next = bind->cvs;
    bind->cvs = cv;
    return cv;
}

static void cs2_ms2_clear_cvs(struct cs2_ms2_bind *bind) {
    struct cs2_ms2_cv *cv = bind->cvs;
    while (cv) {
	struct cs2_ms2_cv *next = cv->next;
	free(cv);
	cv = next;
    }
    bind->cvs = NULL;
}

static void cs2_ms2_free_bind(struct cs2_ms2_bind *bind) {
    cs2_ms2_clear_cvs(bind);
    free(bind);
}

static void cs2_ms2_capture_fail(struct cs2_ms2_bind *bind) {
    if (!bind->capture_failed)
	syslog(LOG_WARNING, "%s: MS2 MFX capture failed for UID 0x%08x\n",
	       __func__, bind->uid);
    bind->capture_failed = 1;
    cs2_ms2_clear_cvs(bind);
}

static int cs2_ms2_capture_deadline(struct cs2_ms2_bind *bind) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 capture clock:", strerror(errno));
	return -1;
    }
    /* Use the existing clone-ms2-loco transaction watchdog. */
    bind->capture_deadline = now.tv_sec + 60;
    return 0;
}

static int cs2_ms2_cv_has(const struct cs2_ms2_cv *cv, unsigned int index) {
    return cv && (cv->received & (UINT64_C(1) << index));
}

static void cs2_ms2_capture_complete(struct cs2_core_t *core, struct cs2_ms2_bind *bind) {
    if (!bind->captured && core->ms2_sync->stage == MS2_WAIT_INFO)
	bind->discard_info = 1;
    bind->captured = 1;
}

static int cs2_ms2_capture_import(struct cs2_core_t *core, struct cs2_ms2_bind *bind) {
    struct cs2_ms2_cv *table = cs2_ms2_cv(bind, 4, 0);
    struct cs2_ms2_cv *name_cv = cs2_ms2_cv(bind, 3, 0);
    struct loco_data_t loco = { 0 };
    unsigned int starts[MAX_MFX_BLOCKS] = { 0 }, i, count = 16;
    uint32_t functions = 0;
    unsigned int fields = 0;
    char name[64], *info;
    size_t index, name_length = 0;
    int result;

    if (!cs2_ms2_cv_has(table, 0) || table->values[0] != 0x17 ||
	!cs2_ms2_cv_has(name_cv, 0) || name_cv->values[0] != 0x18)
	return 0;
    for (i = 1; i <= 16; i++) {
	uint8_t value;
	if (!cs2_ms2_cv_has(name_cv, i))
	    return 0;
	value = name_cv->values[i];
	if (!value)
	    break;
	if (value < 0x20 || value == 0x7f) {
	    syslog(LOG_WARNING, "%s: invalid MS2 decoder name\n", __func__);
	    return -1;
	}
	name[name_length++] = (char)value;
    }
    if (!name_length)
	return -1;
    name[name_length] = '\0';
    for (i = 1; i < 64; i++) {
	struct cs2_ms2_cv *header;
	unsigned int start, type;
	if (!cs2_ms2_cv_has(table, i))
	    return 0;
	if (!table->values[i])
	    break;
	start = (unsigned int)table->values[i] * 4U;
	header = cs2_ms2_cv(bind, start, 0);
	if (!cs2_ms2_cv_has(header, 0) || !cs2_ms2_cv_has(header, 1))
	    return 0;
	type = header->values[1];
	if (header->values[0] != 1 || !type || type >= MAX_MFX_BLOCKS ||
	    starts[type]) {
	    syslog(LOG_WARNING, "%s: invalid MS2 decoder block table\n", __func__);
	    return -1;
	}
	starts[type] = start;
	if (count <= type)
	    count = type + 1;
    }
    if (i == 64)
	return 0;
    if (!starts[4])
	return 0;
    if (starts[4] > 1022 || starts[5] > 1020 ||
	starts[7] > 1011 || starts[8] > 1022) {
	syslog(LOG_WARNING, "%s: MS2 decoder block address out of range\n", __func__);
	return -1;
    }
    if (starts[5]) {
	struct cs2_ms2_cv *accel = cs2_ms2_cv(bind, starts[5] + 2, 0);
	struct cs2_ms2_cv *speed = cs2_ms2_cv(bind, starts[5] + 3, 0);
	struct cs2_ms2_cv *tacho = cs2_ms2_cv(bind, starts[5] + 4, 0);
	if (cs2_ms2_cv_has(accel, 0) && accel->values[0] == 0x13 &&
	    cs2_ms2_cv_has(accel, 1) && cs2_ms2_cv_has(accel, 2)) {
	    loco.acc_delay = accel->values[1];
	    loco.slow_down_delay = accel->values[2];
	    fields |= CS2_MFX_CAPTURE_AV | CS2_MFX_CAPTURE_BV;
	}
	if (cs2_ms2_cv_has(speed, 0) && speed->values[0] == 0x17 &&
	    cs2_ms2_cv_has(speed, 1) && cs2_ms2_cv_has(speed, 2)) {
	    loco.vmin = speed->values[1];
	    loco.vmax = speed->values[2];
	    fields |= CS2_MFX_CAPTURE_VMIN | CS2_MFX_CAPTURE_VMAX;
	}
	if (cs2_ms2_cv_has(tacho, 0) && tacho->values[0] == 0x18 &&
	    cs2_ms2_cv_has(tacho, 1) && cs2_ms2_cv_has(tacho, 2)) {
	    loco.tmax = tacho->values[1] | ((unsigned int)tacho->values[2] << 8);
	    fields |= CS2_MFX_CAPTURE_TACHOMAX;
	}
    }
    if (starts[8]) {
	struct cs2_ms2_cv *volume = cs2_ms2_cv(bind, starts[8] + 1, 0);
	if (cs2_ms2_cv_has(volume, 0) && volume->values[0] == 0x10 &&
	    cs2_ms2_cv_has(volume, 1)) {
	    loco.volume = volume->values[1];
	    fields |= CS2_MFX_CAPTURE_VOLUME;
	}
    }
    /*
     * The observed MS2 fast registration reads 32 consecutive function
     * symbols with index 1 and count 3, without reading their CA types.
     * Other layouts are not imported without a verified mapping.
     */
    for (i = 0; i < MAX_LOCO_FUNCTIONS; i++) {
	struct cs2_ms2_cv *cv = cs2_ms2_cv(bind, starts[4] + 1U + i, 0);
	uint8_t symbol[3];
	int icon;
	if (!cv || !cv->function_request ||
	    (cs2_ms2_cv_has(cv, 0) && cv->values[0] != 0x10) ||
	    (cv->requested & UINT64_C(0xe)) != UINT64_C(0xe) ||
	    (cv->received & UINT64_C(0xe)) != UINT64_C(0xe))
	    return 0;
	memcpy(symbol, cv->values + 1, sizeof(symbol));
	icon = mfx_function_icon(core->mfx_symbol_set, symbol);
	if (icon < 0)
	    return -1;
	if (!icon && (symbol[0] || symbol[1] || symbol[2])) {
	    syslog(LOG_WARNING, "%s: unknown MS2 MFX function symbol %02x %02x %02x\n",
		   __func__, symbol[0], symbol[1], symbol[2]);
	    return -1;
	}
	loco.function[i].number = i;
	loco.function[i].type = icon;
	loco.function[i].duration = (symbol[0] & 0x80) ? -1 : 0;
	functions |= UINT32_C(1) << i;
    }
    for (index = 0; index < core->loco_count; index++)
	if (core->locos[index].config.type &&
	    strcmp(core->locos[index].config.type, "mfx") == 0 &&
	    core->locos[index].config.mfxuid == bind->uid)
	    break;
    for (i = 0; i < core->loco_count; i++)
	if (i != index && core->locos[i].config.uid == 0x4000U + bind->sid) {
	    syslog(LOG_WARNING, "%s: MS2 SID %u is already assigned\n", __func__, bind->sid);
	    return 0;
	}
    if (index < core->loco_count) {
	size_t other;
	const struct mfxAdr_t *adr = core->locos[index].config.mfxAdr;
	for (other = index + 1; other < core->loco_count; other++)
	    if (core->locos[other].config.type &&
		strcmp(core->locos[other].config.type, "mfx") == 0 &&
		core->locos[other].config.mfxuid == bind->uid) {
		syslog(LOG_ERR, "%s: ambiguous MS2 decoder UID 0x%08x\n", __func__, bind->uid);
		return -1;
	    }
	if (adr && ((!starts[7] && adr->address) ||
		    (!starts[5] && (adr->xcel || adr->speedtable)))) {
	    syslog(LOG_WARNING, "%s: incomplete blocks for existing MFX addresses\n", __func__);
	    return -1;
	}
	loco.name = core->locos[index].config.name;
    } else {
	unsigned int suffix = 0;
	char decoder_name[17];
	strcpy(decoder_name, name);
	for (;;) {
	    size_t other;
	    for (other = 0; other < core->loco_count; other++)
		if (strcmp(core->locos[other].config.name, name) == 0)
		    break;
	    if (other == core->loco_count)
		break;
	    if (++suffix > 9999) {
		syslog(LOG_ERR, "%s: can't generate a unique MFX name\n", __func__);
		return -1;
	    }
	    snprintf(name, sizeof(name), "%s (MFX %u)", decoder_name, suffix);
	}
	loco.name = name;
    }
    loco.type = "mfx";
    loco.uid = 0x4000U + bind->sid;
    loco.sid = loco.address = bind->sid;
    loco.mfxuid = bind->uid;
    loco.mfx_block_count = count;
    memcpy(loco.mfx_blocks, starts, sizeof(starts));
    if (index < core->loco_count) {
	const struct loco_data_t *old = &core->locos[index].config;
	int same = old->uid == loco.uid && old->mfx_block_count == count &&
	    memcmp(old->mfx_blocks, loco.mfx_blocks, count * sizeof(starts[0])) == 0 &&
	    (!(fields & CS2_MFX_CAPTURE_AV) || old->acc_delay == loco.acc_delay) &&
	    (!(fields & CS2_MFX_CAPTURE_BV) || old->slow_down_delay == loco.slow_down_delay) &&
	    (!(fields & CS2_MFX_CAPTURE_VMIN) || old->vmin == loco.vmin) &&
	    (!(fields & CS2_MFX_CAPTURE_VMAX) || old->vmax == loco.vmax) &&
	    (!(fields & CS2_MFX_CAPTURE_VOLUME) || old->volume == loco.volume) &&
	    (!(fields & CS2_MFX_CAPTURE_TACHOMAX) || old->tmax == loco.tmax);
	if (same && old->mfxAdr)
	    same = (!old->mfxAdr->address || old->mfxAdr->address == starts[7] + 12) &&
		(!old->mfxAdr->xcel || old->mfxAdr->xcel == starts[5] + 2) &&
		(!old->mfxAdr->speedtable || old->mfxAdr->speedtable == starts[5] + 3) &&
		(!old->mfxAdr->function || old->mfxAdr->function == starts[4] + 1) &&
		(!old->mfxAdr->volume ||
		 old->mfxAdr->volume == (starts[8] ? starts[8] + 1 : 0));
	for (i = 0; i < MAX_LOCO_FUNCTIONS && same; i++)
	    if ((functions & (UINT32_C(1) << i)) &&
		(old->function[i].type != loco.function[i].type ||
		 old->function[i].duration != loco.function[i].duration))
		same = 0;
	if (same && bind->captured) {
	    return 1;
	}
    }
    info = cs2_config_merge_mfx_loco(core->loco_document, index, &loco, functions, fields);
    if (!info)
	return -1;
    bind->dirty = 1;
    result = cs2_ms2_import_loco(core, info, strlen(info), NULL, 0);
    free(info);
    if (result < 0)
	return -1;
    cs2_ms2_capture_complete(core, bind);
    if (cs2_ms2_capture_deadline(bind) < 0)
	bind->capture_deadline = 0;
    syslog(LOG_NOTICE, "%s: captured MS2 MFX decoder 0x%08x SID %u\n",
	   __func__, bind->uid, bind->sid);
    return 1;
}

static int cs2_ms2_update_bound_sid(struct cs2_core_t *core, struct cs2_ms2_bind *bind) {
    size_t index, other;
    struct loco_data_t loco;
    char *info;
    int result;

    for (index = 0; index < core->loco_count; index++)
	if (core->locos[index].config.type &&
	    strcmp(core->locos[index].config.type, "mfx") == 0 &&
	    core->locos[index].config.mfxuid == bind->uid)
	    break;
    if (index == core->loco_count)
	return 0;
    for (other = 0; other < core->loco_count; other++)
	if (other != index && core->locos[other].config.uid == 0x4000U + bind->sid) {
	    syslog(LOG_WARNING, "%s: MS2 SID %u is already assigned\n", __func__, bind->sid);
	    return -1;
	}
    for (other = index + 1; other < core->loco_count; other++)
	if (core->locos[other].config.type &&
	    strcmp(core->locos[other].config.type, "mfx") == 0 &&
	    core->locos[other].config.mfxuid == bind->uid) {
	    syslog(LOG_ERR, "%s: ambiguous MS2 decoder UID 0x%08x\n", __func__, bind->uid);
	    return -1;
	}
    if (core->locos[index].config.uid == 0x4000U + bind->sid)
	return 0;
    loco = core->locos[index].config;
    loco.uid = 0x4000U + bind->sid;
    loco.address = loco.sid = bind->sid;
    info = cs2_config_merge_mfx_loco(core->loco_document, index, &loco, 0, 0);
    if (!info)
	return -1;
    bind->dirty = 1;
    result = cs2_ms2_import_loco(core, info, strlen(info), NULL, 0);
    free(info);
    return result;
}

static void cs2_ms2_capture_read(struct cs2_core_t *core, uint32_t canid,
				 const unsigned char *frame) {
    struct cs2_ms2_bind *bind, *match = NULL;
    struct cs2_ms2_cv *cv;
    uint32_t loc_id;
    uint16_t encoded;
    unsigned int index;
    int response = (canid & CS2_CAN_RESPONSE_BIT) != 0;

    if (frame[4] < 6)
	return;
    memcpy(&loc_id, frame + 5, sizeof(loc_id));
    loc_id = ntohl(loc_id);
    for (bind = core->ms2_sync->binds; bind; bind = bind->next)
	if (!bind->capture_failed && loc_id == 0x4000U + bind->sid) {
	    if (match) {
		syslog(LOG_WARNING, "%s: ambiguous MS2 decoder SID\n", __func__);
		return;
	    }
	    match = bind;
	}
    if (!match)
	return;
    if ((!response && frame[4] != 7) || (response && frame[4] != 6 && frame[4] != 7))
	return;
    encoded = ((uint16_t)frame[9] << 8) | frame[10];
    index = encoded >> 10;
    cv = cs2_ms2_cv(match, encoded & 0x3ff, !response);
    if (!cv) {
	if (!response)
	    cs2_ms2_capture_fail(match);
	return;
    }
    if (!response) {
	unsigned int count = frame[11], i;
	if (!count || count > 63 || index + count > 64) {
	    syslog(LOG_WARNING, "%s: invalid MS2 decoder read length\n", __func__);
	    cs2_ms2_capture_fail(match);
	    return;
	}
	for (i = index; i < index + count; i++)
	    cv->requested |= UINT64_C(1) << i;
	if (match->captured)
	    for (i = index; i < index + count; i++)
		cv->received &= ~(UINT64_C(1) << i);
	if (index == 1 && count == 3)
	    cv->function_request = 1;
    } else if (cv->requested & (UINT64_C(1) << index)) {
	if (frame[4] == 6) {
	    syslog(LOG_WARNING, "%s: MS2 decoder CV read failed\n", __func__);
	    if (!match->captured)
		cs2_ms2_capture_fail(match);
	    return;
	}
	cv->values[index] = frame[11];
	cv->received |= UINT64_C(1) << index;
	if (cs2_ms2_capture_import(core, match) < 0) {
	    cs2_ms2_capture_fail(match);
	    return;
	}
    } else {
	return;
    }
    if (!match->captured && cs2_ms2_capture_deadline(match) < 0)
	cs2_ms2_capture_fail(match);
}

static void cs2_ms2_clear_names(struct cs2_ms2_sync *sync) {
    size_t i;
    for (i = 0; i < sync->count; i++)
	free(sync->names[i]);
    free(sync->names);
    sync->names = NULL;
    sync->count = sync->index = 0;
}

static void cs2_ms2_begin_batch(struct cs2_ms2_sync *sync) {
    struct cs2_ms2_bind *bind;
    for (bind = sync->binds; bind; bind = bind->next) {
	bind->in_flight = 1;
	bind->dirty = 0;
	bind->name[0] = '\0';
    }
    sync->refresh_pending = 0;
}

static void cs2_ms2_record_bind(struct cs2_core_t *core, uint32_t uid, uint16_t sid) {
    struct cs2_ms2_sync *sync = core->ms2_sync;
    struct cs2_ms2_bind *bind;
    int changed;
    for (bind = sync->binds; bind && bind->uid != uid; bind = bind->next)
	;
    if (!bind) {
	bind = calloc(1, sizeof(*bind));
	if (!bind) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't record MS2 bind:", strerror(errno));
	    return;
	}
	bind->uid = uid;
	bind->next = sync->binds;
	sync->binds = bind;
    }
    changed = bind->sid && bind->sid != sid;
    bind->sid = sid;
    bind->dirty = 1;
    if (!uid) {
	cs2_ms2_capture_fail(bind);
    } else if (changed && bind->captured) {
	if (cs2_ms2_update_bound_sid(core, bind) < 0 ||
	    cs2_ms2_capture_import(core, bind) < 0)
	    cs2_ms2_capture_fail(bind);
    } else {
	if (!bind->captured && cs2_ms2_update_bound_sid(core, bind) < 0)
	    cs2_ms2_capture_fail(bind);
	if (changed && bind->cvs && !bind->capture_failed &&
	    cs2_ms2_capture_import(core, bind) < 0)
	    cs2_ms2_capture_fail(bind);
	if (cs2_ms2_capture_deadline(bind) < 0)
	    cs2_ms2_capture_fail(bind);
    }
}

static void cs2_ms2_next_loco(struct cs2_ms2_sync *sync) {
    struct cs2_ms2_bind *bind;
    for (bind = sync->binds; bind; bind = bind->next)
	bind->discard_info = 0;
    if (sync->index < sync->count)
	sync->index++;
    sync->stage = sync->index < sync->count ? MS2_SEND_INFO : MS2_DONE;
}

static int cs2_ms2_add_name(struct cs2_ms2_sync *sync, const char *name) {
    char **names, *copy;
    size_t i, length = strlen(name);

    if (!length)
	return 0;
    if (length > 16) {
	syslog(LOG_ERR, "%s: MS2 locomotive name exceeds 16 bytes\n", __func__);
	return -1;
    }
    for (i = 0; i < sync->count; i++)
	if (strcmp(sync->names[i], name) == 0)
	    return 0;
    copy = strdup(name);
    if (!copy) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 locomotive name:", strerror(errno));
	return -1;
    }
    names = realloc(sync->names, (sync->count + 1) * sizeof(*names));
    if (!names) {
	free(copy);
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 locomotive names:", strerror(errno));
	return -1;
    }
    sync->names = names;
    sync->names[sync->count++] = copy;
    return 0;
}

static int cs2_ms2_list_name(struct cs2_ms2_sync *sync, const char *name,
			     int has_uid, uint32_t uid) {
    struct cs2_ms2_bind *bind;
    if (!name || !*name)
	return 0;
    if (strlen(name) > 16)
	return cs2_ms2_add_name(sync, name);
    if (has_uid)
	for (bind = sync->binds; bind; bind = bind->next)
	    if (bind->uid == uid) {
		if (bind->in_flight)
		    strcpy(bind->name, name);
		if (!bind->captured || !bind->list_seen) {
		    bind->list_seen = 1;
		    bind->dirty = 1;
		    return 0;
		}
	    }
    return cs2_ms2_add_name(sync, name);
}

static int cs2_ms2_parse_list(struct cs2_ms2_sync *sync, char *text) {
    char *line, *save = NULL, *name = NULL;
    uint32_t uid = 0;
    int header = 0, has_uid = 0;

    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
	char *end;
	while (*line == ' ' || *line == '\t' || *line == '\r')
	    line++;
	end = line + strlen(line);
	while (end > line && end[-1] == '\r')
	    *--end = '\0';
	if (strcmp(line, "[lokliste]") == 0) {
	    header = 1;
	} else if (strncmp(line, ".idx=", 5) == 0 ||
		   (name && strncmp(line, ".name=", 6) == 0)) {
	    if (cs2_ms2_list_name(sync, name, has_uid, uid) < 0)
		return -1;
	    name = NULL;
	    has_uid = 0;
	    if (strncmp(line, ".name=", 6) == 0)
		name = line + 6;
	} else if (strncmp(line, ".name=", 6) == 0) {
	    name = line + 6;
	} else if (strncmp(line, ".mfxuid=", 8) == 0) {
	    char *tail;
	    unsigned long value;
	    errno = 0;
	    value = strtoul(line + 8, &tail, 16);
	    if (line[8] == '-' || line[8] == '+' || errno || tail == line + 8 ||
		*tail || value > UINT32_MAX || has_uid) {
		syslog(LOG_ERR, "%s: invalid MS2 mfx UID\n", __func__);
		return -1;
	    }
	    uid = (uint32_t)value;
	    has_uid = 1;
	}
    }
    if (!header || cs2_ms2_list_name(sync, name, has_uid, uid) < 0) {
	syslog(LOG_ERR, "%s: invalid MS2 locomotive list\n", __func__);
	return -1;
    }
    return 0;
}

static int cs2_ms2_remove_loco(struct cs2_core_t *core, size_t index) {
    struct cs2_config_document *old = core->loco_document, *document;
    struct cs2_ms2_bind **link;
    size_t start, end, pos, length;
    char *data;
    uint32_t uid;

    if (index >= core->loco_count || old->count != core->loco_count) {
	syslog(LOG_ERR, "%s: inconsistent locomotive document\n", __func__);
	return -1;
    }
    start = old->records[index].start;
    end = old->records[index].end;
    pos = start;
    while (pos < end && old->data[pos] != '\n')
	pos++;
    if (pos < end)
	pos++;
    while (pos < end) {
	size_t line = pos;
	while (pos < end && old->data[pos] != '\n')
	    pos++;
	if (old->data[line] != ' ' && old->data[line] != '\t' &&
	    old->data[line] != '.' && old->data[line] != '\r' &&
	    old->data[line] != '\n') {
	    end = line;
	    break;
	}
	if (pos < end)
	    pos++;
    }
    length = old->length - (end - start);
    data = malloc(length + 1);
    if (!data) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't remove MS2 locomotive:", strerror(errno));
	return -1;
    }
    memcpy(data, old->data, start);
    memcpy(data + start, old->data + end, old->length - end);
    data[length] = '\0';
    document = cs2_config_document_create(data, length, "lokomotive");
    if (!document)
	return -1;
    if (document->count != core->loco_count - 1 ||
	cs2_config_write_loco_file(core, document) < 0) {
	syslog(LOG_ERR, "%s: can't persist MS2 locomotive removal\n", __func__);
	cs2_config_document_free(document);
	return -1;
    }
    uid = core->locos[index].config.mfxuid;
    delete_loco_by_name(core->locos[index].config.name);
    cs2_core_free_loco(&core->locos[index]);
    memmove(&core->locos[index], &core->locos[index + 1],
	    (core->loco_count - index - 1) * sizeof(*core->locos));
    core->loco_count--;
    core->loco_document = document;
    cs2_config_document_free(old);
    link = &core->ms2_sync->binds;
    while (*link) {
	struct cs2_ms2_bind *bind = *link;
	if (bind->uid == uid) {
	    *link = bind->next;
	    cs2_ms2_free_bind(bind);
	} else {
	    link = &bind->next;
	}
    }
    return 0;
}

struct cs2_ms2_list_entry {
    char *name;
    uint32_t uid;
    int has_uid;
};

static int cs2_ms2_apply_list(struct cs2_core_t *core, char *text) {
    struct cs2_ms2_sync *sync = core->ms2_sync;
    struct cs2_ms2_list_entry *entries = NULL, *expanded;
    size_t count = 0, i, j, uid_count = 0;
    uint32_t *uids = NULL;
    char *line, *save = NULL, *name = NULL;
    uint32_t uid = 0;
    int has_uid = 0, result = -1;

    for (line = strtok_r(text, "\n", &save);; line = strtok_r(NULL, "\n", &save)) {
	char *end;
	while (line && (*line == ' ' || *line == '\t' || *line == '\r'))
	    line++;
	if (line) {
	    end = line + strlen(line);
	    while (end > line && end[-1] == '\r')
		*--end = '\0';
	}
	if (!line || strncmp(line, ".idx=", 5) == 0 ||
	    (name && strncmp(line, ".name=", 6) == 0)) {
	    if (name && *name) {
		if (count == SIZE_MAX / sizeof(*entries))
		    goto failed;
		expanded = realloc(entries, (count + 1) * sizeof(*entries));
		if (!expanded)
		    goto failed;
		entries = expanded;
		entries[count++] = (struct cs2_ms2_list_entry){ name, uid, has_uid };
	    }
	    name = NULL;
	    uid = 0;
	    has_uid = 0;
	}
	if (!line)
	    break;
	if (strncmp(line, ".name=", 6) == 0)
	    name = line + 6;
	else if (strncmp(line, ".mfxuid=", 8) == 0) {
	    uid = (uint32_t)strtoul(line + 8, NULL, 16);
	    has_uid = 1;
	}
    }
    if (count) {
	uids = malloc(count * sizeof(*uids));
	if (!uids)
	    goto failed;
    }
    for (i = 0; i < count; i++)
	if (entries[i].has_uid && entries[i].uid)
	    uids[uid_count++] = entries[i].uid;
    for (i = 0; i < core->loco_count;) {
	struct cs2_core_loco *loco = &core->locos[i];
	int found = 0;
	if (loco->ms2_delete_stage == 2) {
	    for (j = 0; j < count; j++)
		if ((entries[j].has_uid && entries[j].uid == loco->config.mfxuid) ||
		    strcmp(entries[j].name, loco->config.name) == 0) {
		    found = 1;
		    break;
		}
	    if (!found) {
		if (cs2_ms2_remove_loco(core, i) < 0)
		    goto cleanup;
		continue;
	    }
	}
	loco->ms2_delete_stage = 0;
	i++;
    }
    free(sync->listed_uids);
    sync->listed_uids = uids;
    sync->listed_count = uid_count;
    uids = NULL;
    result = 0;
    goto cleanup;
failed:
    fprint_syslog_wc(stderr, LOG_ERR, "can't record MS2 locomotive list:", strerror(errno));
cleanup:
    free(uids);
    free(entries);
    return result;
}

static int cs2_ms2_process_list(struct cs2_core_t *core, char *text) {
    char *copy = strdup(text);
    int result;
    if (!copy) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't copy MS2 locomotive list:", strerror(errno));
	return -1;
    }
    result = cs2_ms2_parse_list(core->ms2_sync, copy);
    free(copy);
    if (result == 0)
	result = cs2_ms2_apply_list(core, text);
    return result;
}

static int cs2_ms2_parse_names(struct cs2_ms2_sync *sync, char *text, int need_count) {
    char *line, *save = NULL;
    int header = 0, count_found = 0;

    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
	char *end;
	while (*line == ' ' || *line == '\t' || *line == '\r')
	    line++;
	end = line + strlen(line);
	while (end > line && end[-1] == '\r')
	    *--end = '\0';
	if (strcmp(line, sync->modern ? "[lokliste]" : "[lokomotive]") == 0)
	    header = 1;
	else if (!need_count && strncmp(line, ".name=", 6) == 0) {
	    if (cs2_ms2_add_name(sync, line + 6) < 0)
		return -1;
	} else if (need_count && strncmp(line, ".wert=", 6) == 0) {
	    unsigned long total;
	    char *tail;
	    errno = 0;
	    total = strtoul(line + 6, &tail, 10);
	    if (errno || tail == line + 6 || *tail || total > 100) {
		syslog(LOG_ERR, "%s: invalid MS2 locomotive count\n", __func__);
		return -1;
	    }
	    sync->total = total;
	    count_found = 1;
	}
    }
    if (!header || (need_count && !count_found)) {
	syslog(LOG_ERR, "%s: invalid MS2 locomotive list\n", __func__);
	return -1;
    }
    return 0;
}

static size_t cs2_ms2_unpack(char *text, size_t length) {
    size_t input = 0, output = 0;

    while (input < length) {
	char byte = text[input++];
	text[output++] = byte;
	if (byte == '\n' && input % 8) {
	    size_t end = (input + 7) & ~(size_t)7;
	    size_t i;
	    if (end > length)
		end = length;
	    for (i = input; i < end && text[i] == ' '; i++)
		;
	    if (i == end)
		input = end;
	}
    }
    text[output] = '\0';
    return output;
}

static int cs2_ms2_complete(struct cs2_config_data_t *rx, cs2_config_send_fn send, void *arg) {
    struct cs2_core_t *core = arg;
    struct cs2_ms2_sync *sync = core->ms2_sync;
    char *text;
    size_t length = rx->decoded_size;
    int valid;

    (void)send;
    text = malloc(length + 1);
    if (!text) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MS2 config:", strerror(errno));
	goto failed;
    }
    memcpy(text, rx->decoded_data, length);
    text[length] = '\0';
    if (memchr(text, '\0', length)) {
	syslog(LOG_ERR, "%s: NUL in MS2 config data\n", __func__);
	free(text);
	goto failed;
    }
    length = cs2_ms2_unpack(text, length);
    if (strncmp(text, "[lokliste]", 10) == 0 && sync->stage != MS2_WAIT_LIST) {
	if (sync->stage == MS2_DONE || sync->stage == MS2_SEND_LIST) {
	    cs2_ms2_clear_names(sync);
	    cs2_ms2_begin_batch(sync);
	    valid = cs2_ms2_process_list(core, text) == 0;
	    sync->stage = valid && sync->count ? MS2_SEND_INFO : MS2_DONE;
	} else {
	    sync->refresh_pending = 1;
	    valid = 1;
	}
    } else if (sync->stage == MS2_WAIT_INFO || sync->stage == MS2_DONE) {
	const char *expected = sync->stage == MS2_WAIT_INFO ? sync->names[sync->index] : NULL;
	valid = strncmp(text, "[lokomotive]", 12) == 0 &&
	    cs2_ms2_import_loco(core, text, length, expected, 1) == 0;
	if (!valid)
	    syslog(LOG_ERR, "%s: ignoring invalid MS2 locomotive stream\n", __func__);
	if (sync->stage == MS2_WAIT_INFO)
	    cs2_ms2_next_loco(sync);
    } else {
	valid = (sync->stage == MS2_WAIT_LIST ?
		 cs2_ms2_process_list(core, text) :
		 cs2_ms2_parse_names(sync, text, sync->stage == MS2_WAIT_COUNT)) == 0;
	if (!valid) {
	    sync->stage = MS2_DONE;
	} else if (sync->stage == MS2_WAIT_COUNT) {
	    sync->stage = sync->total ? MS2_SEND_NAMES : MS2_DONE;
	} else if (sync->stage == MS2_WAIT_NAMES) {
	    sync->position += sync->position == 0 ? 1 : 2;
	    sync->stage = sync->position < sync->total ? MS2_SEND_NAMES :
		(sync->count ? MS2_SEND_INFO : MS2_DONE);
	} else {
	    sync->stage = sync->count ? MS2_SEND_INFO : MS2_DONE;
	}
    }
    free(text);
    return valid;
failed:
    if (sync->stage == MS2_WAIT_INFO)
	cs2_ms2_next_loco(sync);
    else
	sync->stage = MS2_DONE;
    return 0;
}

static int cs2_ms2_failed(struct cs2_config_data_t *rx, cs2_config_send_fn send, void *arg) {
    struct cs2_ms2_sync *sync = ((struct cs2_core_t *)arg)->ms2_sync;
    (void)rx;
    (void)send;
    syslog(LOG_ERR, "%s: invalid MS2 config stream\n", __func__);
    if (sync->stage == MS2_WAIT_INFO)
	cs2_ms2_next_loco(sync);
    else
	sync->stage = MS2_DONE;
    return 0;
}

static void cs2_ms2_service(struct cs2_core_t *core) {
    struct cs2_ms2_sync *sync = core->ms2_sync;
    unsigned char frame[CAN_ENCAP_SIZE];
    struct timespec now;
    int frames, i;

    if (!sync)
	return;
    {
	struct cs2_ms2_bind **link = &sync->binds;
	while (*link) {
	    struct cs2_ms2_bind *bind = *link;
	    if (bind->captured && !bind->in_flight && bind->capture_deadline) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
		    fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 capture clock:", strerror(errno));
		} else if (now.tv_sec >= bind->capture_deadline) {
		    *link = bind->next;
		    cs2_ms2_free_bind(bind);
		    continue;
		}
	    }
	    if (!bind->captured && !bind->capture_failed && bind->capture_deadline) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
		    fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 capture clock:", strerror(errno));
		    cs2_ms2_capture_fail(bind);
		} else if (now.tv_sec >= bind->capture_deadline) {
		    syslog(LOG_WARNING, "%s: incomplete MS2 MFX capture for UID 0x%08x\n",
			   __func__, bind->uid);
		    cs2_ms2_capture_fail(bind);
		}
	    }
	    link = &bind->next;
	}
    }
    if (sync->deadline) {
	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
	    fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 sync clock:", strerror(errno));
	    sync->stage = MS2_DONE;
	    sync->deadline = 0;
	    return;
	}
	if (now.tv_sec >= sync->deadline) {
	    syslog(LOG_ERR, "%s: MS2 config response timed out\n", __func__);
	    free(sync->rx.stream_data);
	    sync->rx.stream_data = NULL;
	    free(sync->rx.decoded_data);
	    sync->rx.decoded_data = NULL;
	    sync->rx.start = sync->rx.stream = 0;
	    sync->deadline = 0;
	    if (sync->stage == MS2_WAIT_INFO)
		cs2_ms2_next_loco(sync);
	    else
		sync->stage = MS2_DONE;
	}
    }
    if (sync->rx.start || sync->rx.stream)
	return;
    if (sync->stage == MS2_DONE) {
	struct cs2_ms2_bind *bind;
	for (bind = sync->binds; bind; bind = bind->next) {
	    if (bind->in_flight && !bind->dirty && !bind->captured)
		syslog(LOG_WARNING, "%s: MS2 locomotive UID 0x%08x SID %u not synchronized\n",
		       __func__, bind->uid, bind->sid);
	    bind->in_flight = 0;
	}
    }
    if (sync->stage == MS2_DONE && sync->refresh_pending) {
	cs2_ms2_clear_names(sync);
	sync->total = sync->position = 0;
	sync->stage = sync->modern ? MS2_SEND_LIST : MS2_SEND_COUNT;
    }
    switch (sync->stage) {
    case MS2_SEND_LIST: frames = 1; break;
    case MS2_SEND_COUNT:
    case MS2_SEND_NAMES: frames = 2; break;
    case MS2_SEND_INFO: frames = 3; break;
    default: return;
    }
    if (core->io.can_free(core->io.arg) < frames)
	return;
    for (i = 0; i < frames; i++) {
	cs2_frame_init(frame, CS2_CMD_CONFIG_REQUEST, 0, core->device_hash, 8);
	if (sync->stage == MS2_SEND_LIST)
	    memcpy(frame + 5, "lokliste", 8);
	else if (sync->stage == MS2_SEND_INFO) {
	    if (i == 0)
		memcpy(frame + 5, "lokinfo", 7);
	    else {
		const char *name = sync->names[sync->index];
		size_t length = strlen(name), offset = (i - 1) * 8;
		if (length > offset)
		    memcpy(frame + 5, name + offset, length - offset > 8 ? 8 : length - offset);
	    }
	} else if (i == 0)
	    memcpy(frame + 5, "loknamen", 8);
	else if (sync->stage == MS2_SEND_COUNT)
	    memcpy(frame + 5, "0 0", 3);
	else
	    snprintf((char *)frame + 5, 8, "%u %u", sync->position,
		     sync->position == 0 ? 1 : 2);
	if (cs2_core_enqueue_can_frame(core, frame) < 0) {
	    sync->stage = MS2_DONE;
	    return;
	}
    }
    if (sync->stage == MS2_SEND_LIST || sync->stage == MS2_SEND_COUNT)
	cs2_ms2_begin_batch(sync);
    switch (sync->stage) {
    case MS2_SEND_LIST: sync->stage = MS2_WAIT_LIST; break;
    case MS2_SEND_COUNT: sync->stage = MS2_WAIT_COUNT; break;
    case MS2_SEND_NAMES: sync->stage = MS2_WAIT_NAMES; break;
    case MS2_SEND_INFO: sync->stage = MS2_WAIT_INFO; break;
    default: break;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 sync clock:", strerror(errno));
	sync->stage = MS2_DONE;
	return;
    }
    /* clone-ms2-loco uses a 60-second watchdog for the complete transaction. */
    sync->deadline = now.tv_sec + 60;
}

static int cs2_ms2_frame(struct cs2_core_t *core, unsigned char *frame, uint32_t canid) {
    struct cs2_ms2_sync *sync = core->ms2_sync;
    uint16_t hash = canid & CS2_CAN_HASH_MASK;
    unsigned int header = canid & CS2_CAN_ID_HEADER_MASK;

    if (!sync)
	return 0;
    if (hash == sync->hash &&
	header == CS2_CAN_COMMAND_ID(CS2_CMD_MFX_VERIFY) && frame[4] == 6 &&
	frame[5] == 0 && frame[6] == 0 && frame[7] == 0 && frame[8] == 0) {
	uint16_t sid = ((uint16_t)frame[9] << 8) | frame[10];
	size_t i, j, match = SIZE_MAX;
	for (i = 0; i < core->loco_count; i++) {
	    struct cs2_core_loco *loco = &core->locos[i];
	    if (!sid || !loco->config.type || strcmp(loco->config.type, "mfx") != 0 ||
		loco->config.uid != 0x4000U + sid || !loco->config.mfxuid)
		continue;
	    if (match != SIZE_MAX) {
		syslog(LOG_WARNING, "%s: ambiguous MS2 locomotive SID %u\n", __func__, sid);
		return 0;
	    }
	    match = i;
	}
	if (match != SIZE_MAX) {
	    struct cs2_core_loco *loco = &core->locos[match];
	    for (j = 0; j < sync->listed_count; j++)
		if (sync->listed_uids[j] == loco->config.mfxuid) {
		    loco->ms2_delete_stage = 1;
		    break;
		}
	}
    } else if (hash == sync->hash && header == CS2_CAN_SYSTEM_REQUEST &&
	       frame[4] == 5 && frame[9] == CS2_SUBCMD_LOCO_CYCLE_STOP) {
	uint32_t loc_id;
	size_t i;
	memcpy(&loc_id, frame + 5, sizeof(loc_id));
	loc_id = ntohl(loc_id);
	for (i = 0; i < core->loco_count; i++)
	    if (core->locos[i].ms2_delete_stage == 1 &&
		core->locos[i].config.uid == loc_id)
		core->locos[i].ms2_delete_stage = 2;
    }
    if (header == (CS2_CAN_COMMAND_ID(CS2_CMD_MFX_BIND) | CS2_CAN_RESPONSE_BIT) &&
	frame[4] == 6) {
	uint32_t uid;
	uint16_t sid = ((uint16_t)frame[9] << 8) | frame[10];
	size_t i;
	memcpy(&uid, &frame[5], sizeof(uid));
	uid = ntohl(uid);
	for (i = 0; i < core->loco_count; i++)
	    if (core->locos[i].config.mfxuid == uid)
		core->locos[i].ms2_delete_stage = 0;
	if (sid > 0 && sid <= 0x3fff)
	    cs2_ms2_record_bind(core, uid, sid);
	return 0;
    }
    if ((canid & (0xffU << CS2_CAN_COMMAND_SHIFT)) ==
	CS2_CAN_COMMAND_ID(CS2_CMD_READ_CONFIG))
	cs2_ms2_capture_read(core, canid, frame);
    if (header == CS2_CAN_PING_RESPONSE && frame[4] == 8 &&
	frame[11] == 0 && frame[12] >= 0x30 && frame[12] <= 0x3f &&
	sync->stage == MS2_WAIT_VERSION) {
	sync->hash = hash;
	sync->modern = frame[9] >= 3;
	sync->stage = sync->modern ? MS2_SEND_LIST : MS2_SEND_COUNT;
    } else if (header == CS2_CAN_COMMAND_ID(CS2_CMD_BOOTLOADER_CAN_BOUND) &&
	       frame[4] == 5 && frame[9] == 0x11 && sync->stage == MS2_WAIT_VERSION) {
	if (cs2_core_enqueue_can_frame(core, core->member_ping) < 0)
	    syslog(LOG_ERR, "%s: can't discover MS2 after CAN boot\n", __func__);
    } else if (header == CS2_CAN_CONFIG_STREAM && sync->stage != MS2_WAIT_VERSION) {
	if (frame[4] == 7) {
	    if (hash != sync->hash && !(hash == 0 && sync->stage != MS2_DONE))
		return 0;
	} else if (frame[4] == 6) {
	    if (hash != core->device_hash || sync->stage == MS2_DONE)
		return 0;
	} else if (!(sync->rx.start || sync->rx.stream) || hash != sync->rx.stream_hash) {
	    return 0;
	}
	if ((frame[4] == 6 || frame[4] == 7) && (sync->rx.start || sync->rx.stream)) {
	    syslog(LOG_ERR, "%s: overlapping MS2 config streams\n", __func__);
	    free(sync->rx.stream_data);
	    sync->rx.stream_data = NULL;
	    sync->rx.start = sync->rx.stream = 0;
	    sync->deadline = 0;
	    cs2_ms2_failed(&sync->rx, cs2_core_enqueue_config_frames, core);
	    return 1;
	}
	cs2_config_reassemble(&sync->rx, frame, CS2_CONFIG_ENCODING_RAW,
			      cs2_core_enqueue_config_frames, core,
			      cs2_ms2_complete, cs2_ms2_failed);
	if (!(sync->rx.start || sync->rx.stream)) {
	    if (sync->stage != MS2_WAIT_LIST && sync->stage != MS2_WAIT_COUNT &&
		sync->stage != MS2_WAIT_NAMES && sync->stage != MS2_WAIT_INFO)
		sync->deadline = 0;
	} else if (!sync->deadline) {
	    struct timespec now;
	    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
		fprint_syslog_wc(stderr, LOG_ERR, "can't read MS2 sync clock:", strerror(errno));
		free(sync->rx.stream_data);
		sync->rx.stream_data = NULL;
		sync->rx.start = sync->rx.stream = 0;
	    } else {
		sync->deadline = now.tv_sec + 60;
	    }
	}
	return 1;
    }
    return 0;
}

static void cs2_ms2_close(struct cs2_core_t *core) {
    struct cs2_ms2_sync *sync = core->ms2_sync;
    struct cs2_ms2_bind *bind, *next;
    if (!sync)
	return;
    cs2_ms2_clear_names(sync);
    for (bind = sync->binds; bind; bind = next) {
	next = bind->next;
	cs2_ms2_free_bind(bind);
    }
    free(sync->rx.stream_data);
    free(sync->rx.decoded_data);
    free(sync->listed_uids);
    free(sync);
    core->ms2_sync = NULL;
}

void cs2_core_service(struct cs2_core_t *core) {
    mfx_service(core);
    cs2_config_stream_service(core);
    cs2_ms2_service(core);
}

/* Process a received CAN frame; network transport and forwarding belong to the gateway. */
void cs2_core_handle_frame(struct cs2_core_t *core, unsigned char *netframe) {
    uint32_t canid;
    unsigned char reply[CAN_ENCAP_SIZE];
    char config_name[9];
    enum cs2_config_request_state pending = CS2_CONFIG_REQUEST_NONE;

    memcpy(&canid, netframe, 4);
    canid = ntohl(canid);

    if (core->slave) {
	if (cs2_ms2_frame(core, netframe, canid))
	    return;
    }

    if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST &&
	netframe[4] == 8) {
	pending = cs2_config_request_pending(core, canid);
	if (pending != CS2_CONFIG_REQUEST_NAME_FOLLOWUP &&
	    cs2_config_is_version_request(&netframe[5])) {
	    syslog(LOG_NOTICE, "%s: MS2 version request %.8s is not supported\n",
		   __func__, (char *)&netframe[5]);
	    return;
	}
	if ((pending != CS2_CONFIG_REQUEST_NAME_FOLLOWUP) &&
	    memcmp(&netframe[5], "lokliste", 8) == 0) {
	    cs2_config_handle_lokliste(core, canid, netframe);
	    return;
	}
	if (pending != CS2_CONFIG_REQUEST_NONE ||
	    memcmp(&netframe[5], "loknamen", 8) == 0 ||
	    memcmp(&netframe[5], "lokinfo\0", 8) == 0 ||
	    memcmp(&netframe[5], "maginfo\0", 8) == 0 ||
	    isdigit((unsigned char)netframe[5])) {
	    cs2_config_handle_info_request(core, canid, netframe);
	    return;
	}
	cs2_config_handle_request(core, canid, netframe);
	return;
    }

    if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_SYSTEM_REQUEST &&
	netframe[4] == 7 && netframe[9] == CS2_SUBCMD_SET_MFX_REGISTRATION_COUNTER) {
	uint16_t session = ((uint16_t)netframe[10] << 8) | netframe[11];
	if (cs2_core_store_session(core, session) < 0) {
	    syslog(LOG_ERR, "%s: can't persist MFX session %u\n",
		   __func__, session);
	} else {
	    core->mfx_session = session;
	    memcpy(reply, netframe, CAN_ENCAP_SIZE);
	    reply[1] |= CS2_CAN_RESPONSE_BIT >> 16;
	    cs2_core_enqueue_can_frame(core, reply);
	}
    }

    cs2_core_update_loco(core, canid, netframe);
    cs2_core_update_status(core, canid, netframe);
    mfx_handle_frame(core, canid, netframe);

    if ((canid & (CS2_CAN_COMMAND_RESPONSE_MASK | CS2_CAN_HASH_HIGH_MASK)) ==
	(CS2_CAN_CONFIG_STREAM | CS2_CAN_RESPONSE_BIT |
	 CS2_LEGACY_CONFIG_CHANGE_HASH_PREFIX) && netframe[4] == 8) {
	uint8_t fill = canid & 0xFF;
	uint32_t length;
	uint8_t *data;
	struct cs2_config_stream *stream;

	memcpy(config_name, &netframe[5], 8);
	config_name[8] = '\0';
	syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
	data = cs2_config_read_file(config_name, core->config_dir, &length);
	if (!data) {
	    syslog(LOG_ERR, "%s: failed to read config change %s\n", __func__, config_name);
	    return;
	}
	stream = cs2_core_make_compressed_config_change_stream(canid,
							       (const char *)data,
							       length, fill);
	free(data);
	if (!stream) {
	    syslog(LOG_ERR, "%s: failed to create config change stream for %s\n",
		   __func__, config_name);
	    return;
	}
	cs2_config_stream_enqueue(core, stream);
	return;
    }

    if (!core->slave && (canid & CS2_CAN_ID_HEADER_MASK) == CS2_CAN_PING_REQUEST &&
	netframe[4] == 0) {
	cs2_core_enqueue_can_frame(core, core->master_ping_answer);
	return;
    }

    switch (canid & CS2_CAN_ID_HEADER_MASK) {
    case CS2_CAN_PING_RESPONSE:
	if (netframe[11] == 0xFF && netframe[12] == 0xFF &&
	    core->cfg.cs2_config_copy) {
	    syslog(LOG_NOTICE, "%s: got CAN member ping; starting config clone\n", __func__);
	    cs2_core_copy_config(core);
	}
	if (netframe[11] == 0xEE && netframe[12] == 0xEE && core->slave) {
	    cs2_frame_init(reply, CS2_CMD_PING, 0, core->device_hash, 0);
	    if (cs2_core_enqueue_can_frame(core, reply) == 0 && core->cfg.verbose)
		printf("                replied CAN ping\n");
	}
	if (core->slave) {
	    /* Legacy simulation, not real device identities: UID 0 is the broadcast address. */
	    enum {
		EMULATED_MEMBER_HASH = 0x634A,
		EMULATED_MEMBER_VERSION = 0x0402,
		EMULATED_MEMBER_TYPE = CS2_DEVICE_GUI_SLAVE,
		EMULATED_GFP_HASH = 0x634B,
		EMULATED_GFP_VERSION = 0x0344,
		EMULATED_GFP_TYPE = CS2_DEVICE_GFP_BOOSTER,
		EMULATED_DEVICE_UID = 0
	    };
	    cs2_frame_ping_answer(reply, EMULATED_MEMBER_HASH, EMULATED_DEVICE_UID,
				  EMULATED_MEMBER_VERSION, EMULATED_MEMBER_TYPE);
	    cs2_core_enqueue_can_frame(core, reply);
	    cs2_frame_ping_answer(reply, EMULATED_GFP_HASH, EMULATED_DEVICE_UID,
				  EMULATED_GFP_VERSION, EMULATED_GFP_TYPE);
	    cs2_core_enqueue_can_frame(core, reply);
	}
	break;
    case CS2_CAN_CONFIG_STREAM:
	if (netframe[4] == 7 &&
	    (core->cfg.state == CS2_STATE_NORMAL_CONFIG ||
	     core->cfg.state == CS2_STATE_GET_TRACKS)) {
	    syslog(LOG_NOTICE, "%s: ignoring broadcast stream during config copy\n", __func__);
	    break;
	}
	if (netframe[4] == 7 &&
	    (!(core->cfg.start || core->cfg.stream) ||
	     core->cfg.stream_hash == (canid & CS2_CAN_HASH_MASK))) {
	    syslog(LOG_NOTICE, "%s: broadcast config change\n", __func__);
	    if (!core->cfg.dir) {
		syslog(LOG_WARNING, "%s: config directory is not initialized\n", __func__);
		break;
	    }
	    core->cfg.name = BROADCAST_C0NFIG_UPDATE;
	    core->cfg.state = CS2_STATE_BROADCAST_UPDATE;
	}
	cs2_config_reassemble(&core->cfg, netframe, CS2_CONFIG_ENCODING_ZLIB,
			      cs2_core_enqueue_config_frames, core,
			      cs2_core_config_copy_next, cs2_core_config_copy_failed);
	break;
    default:
	break;
    }
}
