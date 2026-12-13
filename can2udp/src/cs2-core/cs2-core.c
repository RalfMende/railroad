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
#include "cs2-response.h"
#include <ctype.h>
#include <errno.h>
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
    fprintf(stderr, "         -x <cs2|cs3>        mfx function symbol table (default: cs3)\n");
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
static char *NET_UDP_FORMAT_STRG = "      UDP->   0x%08X   [%d]";
static char *NET_TCP_FORMAT_STRG = "      TCP->   0x%08X   [%d]";

static char *BROADCAST_C0NFIG_UPDATE = "broadcast_update.cs2";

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
    CS2_LEGACY_CONFIG_CHANGE_HASH_PREFIX = 0x4700,
    CS2_LEGACY_MS1_MONITOR_HEADER = 0x0C000000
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
			  CS2_EMU_SW_VERSION, CS2_DEVICE_GUI);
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
    if (!loco.config.sid && config->type && strncmp(config->type, "mfx", 3) == 0)
	loco.config.sid = config->uid & 0x3FFF;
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

/*
 * Queue the Gleisbox (60113) start frame for CAN and send it to UDP and
 * connected TCP clients. Called before the gateway main loop runs.
 * Returns -1 if the frame could not be sent.
 */
int cs2_core_send_start_frames(struct cs2_core_t *core) {
    int ret = 0;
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
    if (core->io.udp_send(core->io.arg, frame, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP start frame");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, frame, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, frame, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP start frame");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, frame, core->cfg.verbose);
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

    if (core->io.can_enqueue(core->io.arg, core->bootloader_can_bound) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN bootloader service frame");
	ret = -1;
    } else {
	if (core->cfg.verbose) {
	    printf("                CAN bootloader service frame written\n");
	    print_can_frame(CAN_FORMAT_STRG, core->bootloader_can_bound, core->cfg.verbose);
	}
    }
    if (core->io.udp_send(core->io.arg, core->bootloader_can_bound, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP bootloader service frame");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, core->bootloader_can_bound, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, core->bootloader_can_bound, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP bootloader service frame");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, core->bootloader_can_bound, core->cfg.verbose);
    }
    if (core->io.can_enqueue(core->io.arg, core->member_ping) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't queue CAN ping");
	ret = -1;
    } else {
	if (core->cfg.verbose)
	    print_can_frame(CAN_FORMAT_STRG, core->member_ping, core->cfg.verbose);
    }
    if (core->io.udp_send(core->io.arg, core->member_ping, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send UDP ping");
	ret = -1;
    } else {
	print_can_frame(NET_UDP_FORMAT_STRG, core->member_ping, core->cfg.verbose);
    }
    if (core->io.tcp_send_all(core->io.arg, core->member_ping, CAN_ENCAP_SIZE) < 0) {
	fprint_syslog(stderr, LOG_ERR, "can't send TCP ping");
	ret = -1;
    } else {
	print_can_frame(NET_TCP_FORMAT_STRG, core->member_ping, core->cfg.verbose);
    }
    return ret;
}

/*
 * Answer a CAN member ping in slave mode: the answer carries the response
 * bit, DLC 8, the emulated SW version and device id 0xFFFF (CS2-GUI). It is
 * queued for the CAN bus (paced, non-blocking) and sent to the UDP broadcast
 * destination and all connected TCP clients. Returns -1 if a frame could
 * not be sent.
 */
int cs2_core_answer_ping(struct cs2_core_t *core) {
    unsigned char netframe[CAN_ENCAP_SIZE];
    int ret = 0;

    cs2_frame_ping_answer(netframe, core->device_hash, core->device_uid,
			  CS2_EMU_SW_VERSION, CS2_DEVICE_GUI);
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
	cs2_frame_init(newframe, CS2_CMD_CONFIG_REQUEST, 0, core->device_hash, 8);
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

static int cs2_core_config_copy_next(struct cs2_config_data_t *config_data,
				     cs2_config_send_fn send, void *arg) {
    unsigned int state;
    unsigned char newframe[CAN_ENCAP_SIZE];
    char *filename;
    char *ptr;

    if (!cs2_config_write(config_data)) {
	syslog(LOG_ERR, "%s: abort config copy after stream processing failed\n", __func__);
	config_data->state = CS2_STATE_INACTIVE;
	return 0;
    }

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
        cs2_frame_init(newframe, CS2_CMD_CONFIG_REQUEST, 0, config_data->guihash, 8);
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
    return 1;
}

void cs2_core_tcp_disconnected(struct cs2_core_t *core, int tcp_socket) {
    cs2_config_stream_disconnected(core, tcp_socket);
    cs2_config_request_disconnected(core, tcp_socket);
}

void cs2_core_service(struct cs2_core_t *core) {
    mfx_service(core);
    cs2_config_stream_service(core, cs2_response_config_ready, cs2_core_send_config_response);
}

/*
 * Logical processing of a received 13-byte frame, regardless of whether it
 * arrived via UDP, TCP or the CAN bus: answer CAN member pings, handle
 * master-mode MFX/MS2 requests, serve config file requests from local config
 * files and status requests from current runtime state, feed config data
 * streams to the core's stream receiver,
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
    enum cs2_config_request_state pending = CS2_CONFIG_REQUEST_NONE;

    memcpy(&canid, netframe, 4);
    canid = ntohl(canid);

    if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST && netframe[4] == 8)
	pending = cs2_config_request_pending(core, src, tcp_socket, canid);

    if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST && netframe[4] == 8 &&
	(pending != CS2_CONFIG_REQUEST_NAME_FOLLOWUP) &&
	cs2_config_is_version_request(&netframe[5])) {
	syslog(LOG_NOTICE, "%s: MS2 version request %.8s is not supported\n",
	       __func__, (char *)&netframe[5]);
	return;
    }

    /* frames from the CAN bus: a config change broadcast from a CAN member
       triggers a config data stream to all TCP clients */
    if (src == CS2_SRC_CAN) {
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
		cs2_response_can(core, reply);
	    }
	}
	cs2_core_update_loco(core, canid, netframe);
	cs2_core_update_status(core, canid, netframe);
	mfx_handle_frame(core, canid, netframe);
	if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST &&
	    netframe[4] == 8) {
	    char name[9];
	    memcpy(name, &netframe[5], 8);
	    name[8] = '\0';
	    if (cs2_config_is_status_request(name)) {
		cs2_config_handle_can_status(core, canid, netframe);
		return;
	    }
	}
	if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST && netframe[4] == 8) {
	    if ((pending != CS2_CONFIG_REQUEST_NAME_FOLLOWUP) &&
		memcmp(&netframe[5], "lokliste", 8) == 0)
		cs2_config_handle_lokliste(core, canid, src, tcp_socket, netframe);
	    else
		cs2_config_handle_info_request(core, canid, src, tcp_socket, netframe);
	}
	if ((canid & (CS2_CAN_COMMAND_RESPONSE_MASK | CS2_CAN_HASH_HIGH_MASK)) ==
	    (CS2_CAN_CONFIG_STREAM | CS2_CAN_RESPONSE_BIT | CS2_LEGACY_CONFIG_CHANGE_HASH_PREFIX) &&
	    netframe[4] == 8) {
	    uint8_t fill = canid & 0xFF;
	    uint32_t length;
	    uint8_t *data;
	    int *clients;
	    int count;
	    strncpy(config_name, (char *)&netframe[5], 8);
	    config_name[8] = '\0';
	    syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
	    count = core->io.tcp_clients(core->io.arg, &clients);
	    data = cs2_config_read_file(config_name, core->config_dir, &length);
	    if (!data) {
		syslog(LOG_ERR, "%s: failed to read config change %s\n", __func__, config_name);
		return;
	    }
	    if (cs2_config_send_stream_data(data, length, canid, clients, count,
				       CRC | COMPRESSED | BCCHANGE, fill, MAX_PACKETS,
				       cs2_response_tcp_frame, core) < 0)
		syslog(LOG_ERR, "%s: failed to send config change stream for %s\n", __func__, config_name);
	    free(data);
	    return;
	}
	if ((canid & CS2_CAN_ID_HEADER_MASK) == CS2_CAN_PING_REQUEST) {
	    if (core->slave && netframe[4] == 0) {
		if (core->cfg.verbose)
		    printf("                received CAN ping\n");
		cs2_core_answer_ping(core);
	    } else if (netframe[4] == 0) {
		cs2_response_can(core, core->master_ping_answer);
	    }
	}
	return;
    }

    if (!core->slave && (canid & CS2_CAN_COMMAND_RESPONSE_MASK) == CS2_CAN_CONFIG_REQUEST && netframe[4] == 8) {
	int known = memcmp(&netframe[5], "loknamen", 8) == 0 ||
	    memcmp(&netframe[5], "lokinfo\0", 8) == 0 ||
	    memcmp(&netframe[5], "maginfo\0", 8) == 0;
	if ((pending != CS2_CONFIG_REQUEST_NAME_FOLLOWUP) &&
	    memcmp(&netframe[5], "lokliste", 8) == 0) {
	    cs2_config_handle_lokliste(core, canid, src, tcp_socket, netframe);
	    return;
	}
	if (known || pending != CS2_CONFIG_REQUEST_NONE) {
	    cs2_config_handle_info_request(core, canid, src, tcp_socket, netframe);
	    return;
	}
    }

    switch (canid & CS2_CAN_ID_HEADER_MASK) {
    case CS2_CAN_PING_REQUEST:
	/* slave mode: answer CAN member pings on CAN, UDP and all TCP clients */
	if (core->slave && netframe[4] == 0) {
	    if (core->cfg.verbose)
		printf("                received CAN ping\n");
	    cs2_core_answer_ping(core);
	}
	break;
    case CS2_CAN_PING_RESPONSE:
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
		    cs2_frame_init(netframe, CS2_CMD_PING, 0, core->device_hash, 0);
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
		/* Legacy simulation, not real device identities: UID 0 is the broadcast address. */
		enum {
		    EMULATED_MEMBER_HASH = 0x634A,
		    EMULATED_MEMBER_VERSION = 0x0402,
		    EMULATED_MEMBER_TYPE = 0xFFF0,
		    EMULATED_GFP_HASH = 0x634B,
		    EMULATED_GFP_VERSION = 0x0344,
		    EMULATED_GFP_TYPE = 0x0000,
		    EMULATED_DEVICE_UID = 0
		};
		if (core->cfg.verbose)
		    printf("                received CAN ping\n");
		cs2_frame_ping_answer(netframe, EMULATED_MEMBER_HASH, EMULATED_DEVICE_UID,
				      EMULATED_MEMBER_VERSION, EMULATED_MEMBER_TYPE);
		if (core->io.udp_send(core->io.arg, netframe, CAN_ENCAP_SIZE)) {
		    fprint_syslog_wc(stderr, LOG_ERR, "sending UDP data (CAN Ping fake memeber) error:", strerror(errno));
		} else {
		    print_can_frame(NET_UDP_FORMAT_STRG, netframe, core->cfg.verbose);
		    if (core->cfg.verbose)
			printf("                replied CAN ping (fake member)\n");
		}
		cs2_frame_ping_answer(netframe, EMULATED_GFP_HASH, EMULATED_DEVICE_UID,
				      EMULATED_GFP_VERSION, EMULATED_GFP_TYPE);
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
    case CS2_CAN_CONFIG_REQUEST:
	cs2_config_handle_network_request(core, src, tcp_socket, canid, netframe);
	break;
    case CS2_CAN_CONFIG_STREAM:
	if (src == CS2_SRC_TCP) {
	    /* check for bordcast config change: DLC = 7 */
	    if (netframe[4] == 7 &&
		(!(core->cfg.start || core->cfg.stream) ||
		 core->cfg.stream_hash == (canid & CS2_CAN_HASH_MASK))) {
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
	    cs2_config_reassemble(&core->cfg, netframe, CS2_CONFIG_ENCODING_ZLIB,
				  cs2_response_tcp_frame, core,
				  cs2_core_config_copy_next);
	    print_can_frame(NET_TCP_FORMAT_STRG, netframe, core->cfg.verbose);
	}
	break;
	/* fake cyclic MS1 slave monitoring response: the modified frame
	   is forwarded by the gateway */
    case CS2_LEGACY_MS1_MONITOR_HEADER:
	if (src == CS2_SRC_TCP && core->ms1_workaround)
	    netframe[5] = 0x03;
	break;
    default:
	break;
    }
}
