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
#include <ctype.h>
#include <errno.h>

extern char **page_name;

static void cs2_core_queue_config_response_stream(struct cs2_core_t *core, uint32_t canid,
						  const char *name, const uint8_t *data,
						  size_t length) {
    struct cs2_config_stream *stream =
	cs2_core_make_compressed_config_stream(canid, (const char *)data, length);

    if (!stream) {
	syslog(LOG_ERR, "%s: failed to create config stream for %s\n", __func__, name);
	return;
    }
    cs2_config_stream_enqueue(core, stream);
}

struct cs2_config_request {
    uint16_t hash;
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

static int cs2_core_loco_field_matches(const char *value, const char *line_end,
					unsigned int expected, int base) {
    char *end;
    unsigned long parsed;

    if (value == line_end || *value == '-' || *value == '+')
	return 0;
    errno = 0;
    parsed = strtoul(value, &end, base);
    if (errno || end == value || parsed != expected)
	return 0;
    while (end < line_end && (*end == ' ' || *end == '\t' || *end == '\r'))
	end++;
    return end == line_end;
}

static int cs2_core_serialize_locos(struct cs2_core_t *core,
				    struct cs2_config_document *document) {
    const struct cs2_config_document *source = core->loco_document;
    FILE *output;
    size_t i, pos = 0;
    int failed = 0;

    if (source->count != core->loco_count) {
	syslog(LOG_ERR, "%s: inconsistent locomotive document\n", __func__);
	return -1;
    }
    output = open_memstream(&document->data, &document->length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate locomotive stream:", strerror(errno));
	return -1;
    }
    for (i = 0; i < source->count && !failed; i++) {
	size_t start = source->records[i].start, end = source->records[i].end;
	size_t header_end, scan, record_end;
	unsigned int address;
	int has_address = 0, has_sid = 0;

	if (fwrite(source->data + pos, 1, start - pos, output) != start - pos) {
	    failed = 1;
	    break;
	}
	if (!cs2_mfx_loco_address(&core->locos[i].config, &address)) {
	    failed = fwrite(source->data + start, 1, end - start, output) != end - start;
	    pos = end;
	    continue;
	}
	header_end = start;
	while (header_end < end && source->data[header_end] != '\n')
	    header_end++;
	if (header_end < end)
	    header_end++;
	record_end = header_end;
	while (record_end < end) {
	    size_t line = record_end, content = line;
	    while (record_end < end && source->data[record_end] != '\n')
		record_end++;
	    while (content < record_end &&
		   (source->data[content] == ' ' || source->data[content] == '\t'))
		content++;
	    if (content < record_end && source->data[content] != '.' &&
		source->data[content] != '\r') {
		record_end = line;
		break;
	    }
	    if (record_end - content >= 9 &&
		memcmp(source->data + content, ".adresse=", 9) == 0)
		has_address = 1;
	    if (record_end - content >= 5 &&
		memcmp(source->data + content, ".sid=", 5) == 0)
		has_sid = 1;
	    if (record_end < end)
		record_end++;
	}
	failed = fwrite(source->data + start, 1, header_end - start, output) != header_end - start;
	if (!failed && !has_address)
	    failed = fprintf(output, " .adresse=0x%x\n", address) < 0;
	if (!failed && !has_sid)
	    failed = fprintf(output, " .sid=0x%x\n", address) < 0;
	for (scan = header_end; scan < record_end && !failed;) {
	    size_t line = scan, content = line, line_end;
	    while (scan < record_end && source->data[scan] != '\n')
		scan++;
	    line_end = scan;
	    if (scan < record_end)
		scan++;
	    while (content < line_end &&
		   (source->data[content] == ' ' || source->data[content] == '\t'))
		content++;
	    if (line_end - content >= 9 &&
		memcmp(source->data + content, ".adresse=", 9) == 0) {
		if (cs2_core_loco_field_matches(source->data + content + 9,
						source->data + line_end, address, 0))
		    failed = fwrite(source->data + line, 1, scan - line, output) != scan - line;
		else
		    failed = fprintf(output, " .adresse=0x%x\n", address) < 0;
	    }
	    else if (line_end - content >= 5 &&
		     memcmp(source->data + content, ".sid=", 5) == 0) {
		if (cs2_core_loco_field_matches(source->data + content + 5,
						source->data + line_end, address, 16))
		    failed = fwrite(source->data + line, 1, scan - line, output) != scan - line;
		else
		    failed = fprintf(output, " .sid=0x%x\n", address) < 0;
	    }
	    else
		failed = fwrite(source->data + line, 1, scan - line, output) != scan - line;
	}
	if (!failed)
	    failed = fwrite(source->data + record_end, 1, end - record_end, output) != end - record_end;
	pos = end;
    }
    if (!failed)
	failed = fwrite(source->data + pos, 1, source->length - pos, output) != source->length - pos;
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(document->data);
	document->data = NULL;
	document->length = 0;
	syslog(LOG_ERR, "%s: can't serialize locomotive stream\n", __func__);
	return -1;
    }
    return 0;
}

static void cs2_core_send_config(struct cs2_core_t *core, char *name, uint32_t canid) {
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

    if (!core->slave && strcmp(name, "lokomotive.cs2") == 0) {
	if (cs2_core_serialize_locos(core, &status_document) < 0)
	    return;
	document = &status_document;
    } else if (!core->slave && strcmp(name, "magnetartikel.cs2") == 0)
	document = core->magnet_document;
    else if (is_status) {
	if (cs2_core_serialize_status(core, name, &status_document) < 0)
	    return;
	document = &status_document;
    }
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
    cs2_core_queue_config_response_stream(core, canid, name, data, length);
    free(file_data);
    free(status_document.data);
}

static int cs2_core_queue_config_stream(struct cs2_core_t *core, struct cs2_config_stream *stream,
					unsigned char *frame) {
    frame[1] |= 1;
    if (cs2_core_enqueue_can_frame(core, frame) < 0) {
	cs2_config_stream_free(stream);
	return -1;
    }
    cs2_config_stream_enqueue(core, stream);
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

static int cs2_core_function_has_number(const char *data, size_t pos, size_t end) {
    while (pos < end) {
	size_t start = pos, len;
	while (pos < end && data[pos] != '\n')
	    pos++;
	len = pos - start;
	if (len && data[start + len - 1] == '\r')
	    len--;
	if (pos < end)
	    pos++;
	if (len && data[start] != ' ')
	    break;
	if (len >= 2 && data[start] == ' ' && data[start + 1] == '.' &&
	    (len < 3 || data[start + 2] != '.'))
	    break;
	if (cs2_record_line(data + start, len, " ..nr=") ||
	    cs2_record_line(data + start, len, " ..nr2="))
	    return 1;
    }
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
    unsigned int mfx_address;
    int in_function = 0, extended = 0, in_mfx = 0, saw_mfx = 0, failed = 0;
    int function_number = 0, function_type = 0;
    unsigned int basic_index = 0, extended_index = 16, fallback_number = 0;
    int mfx;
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
    mfx = cs2_mfx_loco_address(&loco->config, &mfx_address);
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't create locomotive info stream:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "[lokomotive]\nlok\n") < 0)
	failed = 1;
    if (mfx) {
	if (fprintf(output, " .adresse=0x%x\n", mfx_address) < 0)
	    failed = 1;
	fields_found |= 1U << 3;
    }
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
	    fallback_number = extended ? extended_index++ :
		(basic_index < 16 ? basic_index++ : MAX_LOCO_FUNCTIONS);
	    if (fprintf(output, "%s\n", extended ? " .fkt2" : " .fkt") < 0)
		failed = 1;
	    if (!cs2_core_function_has_number(doc->data, pos, end)) {
		if (fallback_number >= MAX_LOCO_FUNCTIONS ||
		    fprintf(output, extended ? " ..nr2=%u\n" : " ..nr=%u\n", fallback_number) < 0)
		    failed = 1;
		else
		    function_number = 1;
	    }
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
		    if (!(mfx && i == 3) && fprintf(output, "%.*s\n", (int)len, line) < 0)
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
	    if (cs2_record_line(line, len, " ..name") && len > 7 && line[7] != '=') {
		size_t j;
		for (j = 7; j < len && isdigit((unsigned char)line[j]); j++)
		    ;
		if (j == len) {
		    mfx_found |= 1U << 1;
		    if (fprintf(output, " ..name=%.*s\n", (int)(len - 7), line + 7) < 0)
			failed = 1;
		} else {
		    syslog(LOG_WARNING, "%s: invalid mfx address for %s\n", __func__, loco->config.name);
		    failed = 1;
		}
		continue;
	    }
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
				     unsigned char *frame) {
    struct cs2_config_request **slot = &core->config_requests;
    struct cs2_config_request *request;
    struct cs2_config_stream *stream;
    unsigned char reply[CAN_ENCAP_SIZE];
    size_t first, count;
    uint16_t hash = canid & 0xFFFF;

    while (*slot && (*slot)->hash != hash)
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
	    *slot = request;
	}
	(*slot)->kind = CS2_NAMES;
	memcpy(reply, frame, CAN_ENCAP_SIZE);
	reply[1] |= 1;
	if (cs2_core_enqueue_can_frame(core, reply) < 0) {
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
	(void)cs2_core_queue_config_stream(core, stream, reply);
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
    (void)cs2_core_queue_config_stream(core, stream, reply);
}

void cs2_config_handle_lokliste(struct cs2_core_t *core, uint32_t canid,
				     unsigned char *frame) {
    struct cs2_config_stream *stream;
    unsigned char reply[CAN_ENCAP_SIZE];

    stream = cs2_core_make_lokliste_stream(core, canid);
    if (!stream)
	return;
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    (void)cs2_core_queue_config_stream(core, stream, reply);
}

enum cs2_config_request_state cs2_config_request_pending(struct cs2_core_t *core,
	uint32_t canid) {
    struct cs2_config_request *request;
    for (request = core->config_requests; request; request = request->next) {
	if (request->hash != (canid & 0xFFFF))
	    continue;
	return request->kind == CS2_INFO_NAME1 || request->kind == CS2_INFO_NAME2 ?
	    CS2_CONFIG_REQUEST_NAME_FOLLOWUP : CS2_CONFIG_REQUEST_PENDING;
    }
    return CS2_CONFIG_REQUEST_NONE;
}

void cs2_config_handle_request(struct cs2_core_t *core, uint32_t canid,
			       unsigned char *frame) {
    enum { CS2_CAN_RESPONSE_BIT = 1U << 16 };
    unsigned char reply[CAN_ENCAP_SIZE];
    char config_name[9];
    char gbs_name[MAXLINE];
    int supported;

    if (core->slave)
	return;
    if (frame[4] != 8) {
	syslog(LOG_WARNING, "%s: ignoring config request with DLC %u\n", __func__, frame[4]);
	return;
    }
    memcpy(reply, frame, CAN_ENCAP_SIZE);
    reply[1] |= CS2_CAN_RESPONSE_BIT >> 16;
    strncpy(config_name, (char *)&frame[5], 8);
    config_name[8] = '\0';
    syslog(LOG_NOTICE, "%s: config request >%s<\n", __func__, config_name);
    if (core->cfg.verbose)
	printf("%s ID 0x%08x %s\n", __func__, canid, config_name);
    supported = strcmp(config_name, "loks") == 0 ||
	strcmp(config_name, "mags") == 0 ||
	strcmp(config_name, "gbs") == 0 ||
	strncmp(config_name, "gbs-", 4) == 0 ||
	strcmp(config_name, "fs") == 0 ||
	strcmp(config_name, "lokstat") == 0 ||
	strcmp(config_name, "magstat") == 0 ||
	strcmp(config_name, "gbsstat") == 0 ||
	strcmp(config_name, "fsstat") == 0;
    if (!supported)
	return;
    if (cs2_core_enqueue_can_frame(core, reply) < 0)
	return;
    if (strcmp("loks", config_name) == 0) {
	syslog(LOG_NOTICE, "%s: sending lokomotive.cs2\n", __func__);
	cs2_core_send_config(core, "lokomotive.cs2", canid);
	return;
    } else if (strcmp("mags", config_name) == 0) {
	syslog(LOG_NOTICE, "%s: sending magnetartikel.cs2\n", __func__);
	cs2_core_send_config(core, "magnetartikel.cs2", canid);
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
	    cs2_core_send_config(core, gbs_name, canid);
	    return;
	}
	syslog(LOG_NOTICE, "%s: can't send config page %s\n", __func__, config_name);
	return;
    } else if (strcmp("gbs", config_name) == 0) {
	syslog(LOG_NOTICE, "%s: sending gleisbild.cs2\n", __func__);
	cs2_core_send_config(core, "gleisbild.cs2", canid);
	return;
    } else if (strcmp("fs", config_name) == 0) {
	syslog(LOG_NOTICE, "%s: sending fahrstrassen.cs2\n", __func__);
	cs2_core_send_config(core, "fahrstrassen.cs2", canid);
	return;
    }
    /* TODO : these files depends on different internal states */
    else if (strcmp("lokstat", config_name) == 0) {
	/* fprintf(stderr, "%s: lokstat (lokomotive.sr2) not implemented yet\n", __func__); */
	syslog(LOG_NOTICE, "%s: sending lokomotive.sr2\n", __func__);
	cs2_core_send_config(core, "lokomotive.sr2", canid);
	return;
    } else if (strcmp("magstat", config_name) == 0) {
	/* fprintf(stderr, "%s: magstat (magnetartikel.sr2) not implemented yet\n\n", __func__); */
	syslog(LOG_NOTICE, "%s: sending magnetartikel.sr2\n", __func__);
	cs2_core_send_config(core, "magnetartikel.sr2", canid);
	return;
    } else if (strcmp("gbsstat", config_name) == 0) {
	/* fprintf(stderr, "%s: gbsstat (gleisbild.sr2) not implemented yet\n\n", __func__); */
	syslog(LOG_NOTICE, "%s: sending gleisbild.sr2\n", __func__);
	cs2_core_send_config(core, "gleisbild.sr2", canid);
	return;
    } else if (strcmp("fsstat", config_name) == 0) {
	/* fprintf(stderr, "%s: fsstat (fahrstrassen.sr2) not implemented yet\n\n", __func__); */
	syslog(LOG_NOTICE, "%s: sending fahrstrassen.sr2\n", __func__);
	cs2_core_send_config(core, "fahrstrassen.sr2", canid);
	return;
    }
}

void cs2_config_request_close(struct cs2_core_t *core) {
    while (core->config_requests) {
	struct cs2_config_request *request = core->config_requests;
	core->config_requests = request->next;
	free(request);
    }
}
