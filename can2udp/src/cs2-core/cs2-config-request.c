/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include "cs2-config-request.h"
#include "cs2-config-stream.h"
#include "cs2-core-internal.h"
#include "cs2-can-protocol.h"
#include "cs2-response.h"
#include <ctype.h>
#include <errno.h>

extern char **page_name;

struct cs2_config_request {
    uint16_t hash;
    enum cs2_core_source source;
    int tcp_socket;
    enum { CS2_NAMES, CS2_INFO_NAME1, CS2_INFO_NAME2, CS2_MAGINFO } kind;
    char name[17];
    struct cs2_config_request *next;
};

static int cs2_core_write_status_header(FILE *output, const char *section) {
    return fprintf(output, "[%s]\nversion\n .major=0\n .minor=1\n", section) < 0 ? -1 : 0;
}

static int cs2_core_serialize_status(struct cs2_core_t *core, const char *name,
				     struct cs2_config_document *document) {
    FILE *output = open_memstream(&document->data, &document->length);
    size_t i;
    int failed = 0;

    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate status stream:", strerror(errno));
	return -1;
    }
    if (strcmp(name, "lokomotive.sr2") == 0) {
	if (cs2_core_write_status_header(output, "lokstatus") < 0)
	    failed = 1;
	for (i = 0; !failed && i < core->loco_count; i++) {
	    const struct cs2_core_loco *loco = &core->locos[i];
	    unsigned int function;
	    if (strchr(loco->config.name, '\n') || strchr(loco->config.name, '\r') ||
		fprintf(output, "lokomotive\n .name=%s\n", loco->config.name) < 0) {
		failed = 1;
		break;
	    }
	    if ((loco->velocity && fprintf(output, " .velocity=%u\n", loco->velocity) < 0) ||
		(loco->direction && fprintf(output, " .richtung=%u\n", loco->direction) < 0)) {
		failed = 1;
		break;
	    }
	    for (function = 0; function < loco->function_count; function++) {
		if (fprintf(output, "funktionen\n ..nr=%u\n", function) < 0 ||
		    (loco->function_value[function] &&
		     fprintf(output, " ..wert=%u\n", loco->function_value[function]) < 0)) {
		    failed = 1;
		    break;
		}
	    }
	}
    } else if (strcmp(name, "magnetartikel.sr2") == 0) {
	if (cs2_core_write_status_header(output, "magnetartikel") < 0)
	    failed = 1;
	for (i = 0; !failed && i < core->magnet_status_count; i++) {
	    const struct cs2_core_status_value *status = &core->magnet_status[i];
	    if (fprintf(output, "artikel\n .id=%u\n", status->id) < 0 ||
		(status->value && fprintf(output, " .stellung=%u\n", status->value) < 0))
		failed = 1;
	}
    } else if (strcmp(name, "gleisbild.sr2") == 0) {
	if (cs2_core_write_status_header(output, "gleisbild") < 0)
	    failed = 1;
	for (i = 0; !failed && i < core->gbs_status_count; i++) {
	    const struct cs2_core_status_value *status = &core->gbs_status[i];
	    if (fprintf(output, "element\n .id=%u\n", status->id) < 0 ||
		(status->value && fprintf(output, " .zustand=%u\n", status->value) < 0))
		failed = 1;
	}
    } else if (strcmp(name, "fahrstrassen.sr2") == 0) {
	if (cs2_core_write_status_header(output, "fahrstrassen") < 0)
	    failed = 1;
	for (i = 0; !failed && i < core->fahrstrassen_status_count; i++) {
	    const struct cs2_core_status_value *status = &core->fahrstrassen_status[i];
	    if (fprintf(output, "fahrstrasse\n .id=%u\n", status->id) < 0 ||
		(status->value && fprintf(output, " .on=%u\n", status->value) < 0))
		failed = 1;
	}
    } else {
	failed = 1;
    }
    if (fclose(output) < 0)
	failed = 1;
    if (failed) {
	free(document->data);
	document->data = NULL;
	document->length = 0;
	fprint_syslog_wc(stderr, LOG_ERR, "can't serialize status stream:", strerror(errno));
	return -1;
    }
    return 0;
}

static void cs2_core_send_config(struct cs2_core_t *core, int tcp_socket,
				 char *name, uint32_t canid, int udp_ready, int tcp_ready) {
    const struct cs2_config_document *document = NULL;
    struct cs2_config_document status_document = { 0 };
    uint8_t *file_data = NULL;
    const uint8_t *data;
    uint32_t file_length;
    size_t length;
    int is_status = strcmp(name, "lokomotive.sr2") == 0 ||
	strcmp(name, "magnetartikel.sr2") == 0 ||
	strcmp(name, "gleisbild.sr2") == 0 ||
	strcmp(name, "fahrstrassen.sr2") == 0;

    if (!core->slave && strcmp(name, "lokomotive.cs2") == 0)
	document = core->loco_document;
    else if (!core->slave && strcmp(name, "magnetartikel.cs2") == 0)
	document = core->magnet_document;
    else if (is_status && (udp_ready || tcp_ready)) {
	if (cs2_core_serialize_status(core, name, &status_document) < 0)
	    return;
	document = &status_document;
    }
    if (!udp_ready && !tcp_ready)
	return;
    if (document) {
	data = (const uint8_t *)document->data;
	length = document->length;
    } else {
	file_data = cs2_config_read_file(name, core->config_dir, &file_length);
	if (!file_data) {
	    syslog(LOG_ERR, "%s: failed to read config %s\n", __func__, name);
	    return;
	}
	data = file_data;
	length = file_length;
    }
    cs2_response_config_stream(core, tcp_socket, canid, name, data, length, udp_ready, tcp_ready);
    free(file_data);
    free(status_document.data);
}

static int cs2_core_queue_config_stream(struct cs2_core_t *core, struct cs2_config_stream *stream,
					enum cs2_core_source source, int tcp_socket,
					unsigned char *frame) {
    frame[1] |= 1;
    if (cs2_core_send_config_response(core, source, tcp_socket, frame) < 0) {
	cs2_config_stream_free(stream);
	return -1;
    }
    cs2_config_stream_enqueue(core, stream, source, tcp_socket);
    return 0;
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
    size_t length = 0, i;
    int failed = 0;
    FILE *output = open_memstream(&data, &length);

    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create locomotive list stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[lokliste]\n .dv=0\n") < 0)
	failed = 1;
    for (i = 0; i < core->loco_count; i++) {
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
    static const unsigned int required[] = { 4, 5, 7 };
    size_t i;

    if (loco->mfx_block_count <= 8)
	return -1;
    for (i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
	unsigned int block = blocks[required[i]];
	if (!block || block % 4 != 0)
	    return -1;
    }
    if (blocks[8] % 4 != 0 || blocks[4] > 1022 || blocks[5] > 1020 ||
	blocks[7] > 1011 || blocks[8] > 1022)
	return -1;
    /* A missing sound block uses the project's zero-address convention. */
    return fprintf(output,
		   " .mfxAdr\n ..target=2\n ..name=3\n ..addr=%u\n"
		   " ..xcel=%u\n ..speedtable=%u\n ..volume=%u\n"
		   " ..numfunc=%u\n ..func=%u\n",
		   blocks[7] + 12, blocks[5] + 2, blocks[5] + 3,
		   blocks[8] ? blocks[8] + 1 : 0, loco->basic_function_count, blocks[4] + 1) < 0 ? -1 : 0;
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

int cs2_config_is_version_request(const unsigned char *data) {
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

void cs2_config_handle_info_request(struct cs2_core_t *core, uint32_t canid,
				     enum cs2_core_source source, int tcp_socket,
				     unsigned char *frame) {
    struct cs2_config_request **slot = &core->config_requests;
    struct cs2_config_request *request;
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
		fprint_syslog_wc(stderr, LOG_ERR, "can't allocate config request:", strerror(errno));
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
	if (cs2_core_send_config_response(core, source, tcp_socket, reply) < 0) {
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
	memcpy(&reply[2], &core->member_ping[2], 2);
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
	memcpy(&reply[2], &core->member_ping[2], 2);
    free(request);
    if (!stream)
	return;
    (void)cs2_core_queue_config_stream(core, stream, source, tcp_socket, reply);
}

void cs2_config_handle_lokliste(struct cs2_core_t *core, uint32_t canid,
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

enum cs2_config_request_state cs2_config_request_pending(struct cs2_core_t *core,
	enum cs2_core_source source, int tcp_socket, uint32_t canid) {
    struct cs2_config_request *request;
    for (request = core->config_requests; request; request = request->next) {
	if (request->hash != (canid & 0xFFFF) || request->source != source ||
	    (source == CS2_SRC_TCP && request->tcp_socket != tcp_socket))
	    continue;
	return request->kind == CS2_INFO_NAME1 || request->kind == CS2_INFO_NAME2 ?
	    CS2_CONFIG_REQUEST_NAME_FOLLOWUP : CS2_CONFIG_REQUEST_PENDING;
    }
    return CS2_CONFIG_REQUEST_NONE;
}

static char *cs2_core_status_filename(const char *name) {
    if (strcmp(name, "lokstat") == 0)
	return "lokomotive.sr2";
    if (strcmp(name, "magstat") == 0)
	return "magnetartikel.sr2";
    if (strcmp(name, "gbsstat") == 0)
	return "gleisbild.sr2";
    if (strcmp(name, "fsstat") == 0)
	return "fahrstrassen.sr2";
    return NULL;
}

void cs2_config_handle_can_status(struct cs2_core_t *core,
						uint32_t canid,
						unsigned char *frame) {
    char name[9];
    char *filename;
    struct cs2_config_document document = { 0 };
    struct cs2_config_stream *stream;
    unsigned char reply[CAN_ENCAP_SIZE];

    memcpy(name, &frame[5], 8);
    name[8] = '\0';
    filename = cs2_core_status_filename(name);
    if (!filename)
	return;
    if (cs2_core_serialize_status(core, filename, &document) < 0)
	return;
    stream = cs2_core_make_compressed_config_stream(canid, document.data,
						    document.length);
    free(document.data);
    if (!stream) {
	syslog(LOG_ERR, "%s: can't create CAN status stream for %s\n", __func__, name);
	return;
    }
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    if (cs2_core_queue_config_stream(core, stream, CS2_SRC_CAN, -1, reply) < 0)
	return;
}

int cs2_config_is_status_request(const char *name) {
    return cs2_core_status_filename(name) != NULL;
}

void cs2_config_handle_network_request(struct cs2_core_t *core,
	enum cs2_core_source source, int tcp_socket, uint32_t canid, unsigned char *frame) {
    enum { CS2_LEGACY_COPY_TRIGGER_HASH = 0xAF7E,
	   CS2_CAN_CONFIG_REQUEST = CS2_CMD_CONFIG_REQUEST << 17,
	   CS2_CAN_RESPONSE_BIT = 1U << 16 };
    unsigned char reply[CAN_ENCAP_SIZE];
    char config_name[9];
    char gbs_name[MAXLINE];
    int udp_ready, tcp_ready;

    if (source == CS2_SRC_TCP && core->slave)
	return;
    if (frame[4] != 8) {
	syslog(LOG_WARNING, "%s: ignoring config request with DLC %u\n", __func__, frame[4]);
	return;
    }
    if (source == CS2_SRC_UDP) {
	/* check for initiated config request */
	if (canid == (CS2_CAN_CONFIG_REQUEST | CS2_LEGACY_COPY_TRIGGER_HASH)) {
	    if (core->cfg.verbose)
		printf("copy config request\n");
	    syslog(LOG_NOTICE, "%s %d: copy config request\n", __func__, __LINE__);
	    core->cfg.cs2_config_copy = 1;
	    cs2_core_copy_config(core);
	    return;
	}
	if (core->slave)
	    return;
    }
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    reply[1] |= CS2_CAN_RESPONSE_BIT >> 16;
    /* check for special copy request */
    if (canid == (CS2_CAN_CONFIG_REQUEST | CS2_LEGACY_COPY_TRIGGER_HASH)) {
	reply[4] = 4;
	strcpy((char *)&reply[5], "copy");
	cs2_response_copy_ack(core, tcp_socket, reply);
	if (core->cfg.verbose)
	    printf("CAN member copy request\n");
	syslog(LOG_NOTICE, "%s: CAN member copy request\n", __func__);
	core->cfg.cs2_config_copy = 1;
    } else {
	strncpy(config_name, (char *)&frame[5], 8);
	config_name[8] = '\0';
	syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
	if (core->cfg.verbose)
	    printf("%s ID 0x%08x %s\n", __func__, canid, config_name);
	int sent = cs2_response_config_ack(core, source, tcp_socket, reply);
	udp_ready = (sent & CS2_RESPONSE_UDP_SENT) != 0;
	tcp_ready = (sent & CS2_RESPONSE_TCP_SENT) != 0;
	if (strcmp("loks", config_name) == 0) {
	    syslog(LOG_NOTICE, "%s: sending lokomotive.cs2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "lokomotive.cs2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strcmp("mags", config_name) == 0) {
	    syslog(LOG_NOTICE, "%s: sending magnetartikel.cs2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "magnetartikel.cs2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strncmp("gbs-", config_name, 4) == 0) {
	    char *end;
	    long page_number = strtol(&config_name[4], &end, 10);
	    if (isdigit((unsigned char)config_name[4]) && *end == '\0' &&
		page_number < MAX_TRACK_PAGE && page_name && page_name[page_number]) {
		int path_len = snprintf(gbs_name, sizeof(gbs_name), "gleisbilder/%s", page_name[page_number]);
		if (path_len < 0 || (size_t)path_len >= sizeof(gbs_name)) {
		    syslog(LOG_ERR, "%s: track page path is too long\n", __func__);
		    return;
		}
		syslog(LOG_NOTICE, "%s: sending %s\n", __func__, gbs_name);
		cs2_core_send_config(core, tcp_socket, gbs_name, canid, udp_ready, tcp_ready);
		return;
	    }
	    syslog(LOG_NOTICE, "%s: can't send config page %s\n", __func__, config_name);
	    return;
	} else if (strcmp("gbs", config_name) == 0) {
	    syslog(LOG_NOTICE, "%s: sending gleisbild.cs2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "gleisbild.cs2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strcmp("fs", config_name) == 0) {
	    syslog(LOG_NOTICE, "%s: sending fahrstrassen.cs2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "fahrstrassen.cs2", canid, udp_ready, tcp_ready);
	    return;
	}
	/* TODO : these files depends on different internal states */
	else if (strcmp("lokstat", config_name) == 0) {
	    /* fprintf(stderr, "%s: lokstat (lokomotive.sr2) not implemented yet\n", __func__); */
	    syslog(LOG_NOTICE, "%s: sending lokomotive.sr2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "lokomotive.sr2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strcmp("magstat", config_name) == 0) {
	    /* fprintf(stderr, "%s: magstat (magnetartikel.sr2) not implemented yet\n\n", __func__); */
	    syslog(LOG_NOTICE, "%s: sending magnetartikel.sr2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "magnetartikel.sr2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strcmp("gbsstat", config_name) == 0) {
	    /* fprintf(stderr, "%s: gbsstat (gleisbild.sr2) not implemented yet\n\n", __func__); */
	    syslog(LOG_NOTICE, "%s: sending gleisbild.sr2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "gleisbild.sr2", canid, udp_ready, tcp_ready);
	    return;
	} else if (strcmp("fsstat", config_name) == 0) {
	    /* fprintf(stderr, "%s: fsstat (fahrstrassen.sr2) not implemented yet\n\n", __func__); */
	    syslog(LOG_NOTICE, "%s: sending fahrstrassen.sr2\n", __func__);
	    cs2_core_send_config(core, tcp_socket, "fahrstrassen.sr2", canid, udp_ready, tcp_ready);
	    return;
	}
	return;
    }
    return;
}

void cs2_config_request_close(struct cs2_core_t *core) {
    while (core->config_requests) {
	struct cs2_config_request *request = core->config_requests;
	core->config_requests = request->next;
	free(request);
    }
}

void cs2_config_request_disconnected(struct cs2_core_t *core, int tcp_socket) {
    struct cs2_config_request **request = &core->config_requests;

    while (*request) {
	struct cs2_config_request *current = *request;
	if (current->source != CS2_SRC_TCP || current->tcp_socket != tcp_socket) {
	    request = &current->next;
	    continue;
	}
	*request = current->next;
	free(current);
    }
}
