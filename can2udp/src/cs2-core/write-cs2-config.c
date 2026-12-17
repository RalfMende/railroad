/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#define _GNU_SOURCE
#include "cs2-core-internal.h"
#include "write-cs2-config.h"
#include <fcntl.h>
#include <limits.h>

extern struct track_page_t *track_page;
extern struct track_data_t *track_data;
extern struct loco_data_t *loco_data;
extern struct loco_names_t *loco_names;

void print_track_pages(void) {
    struct track_page_t *s;

    for (s = track_page; s != NULL; s = s->hh.next) {
	printf("page %2u: name %s\n", s->id, s->name);
    }
}

void print_gbstats(void) {
    struct track_data_t *t;

    printf("[gleisbild]\n");
    printf("version\n");
    printf(" .major=1\n");

    for (t = track_data; t != NULL; t = t->hh.next) {
	printf("element\n");
	printf(" .id=0x%x\n", t->id);
	if (t->state)
	    printf(" .zustand=%d\n", t->state);
    }
}

void print_tracks(void) {
    struct track_data_t *t;

    for (t = track_data; t != NULL; t = t->hh.next) {
	printf("element\n");
	printf(" .id=0x%05x\n", t->id);
	printf(" .artikel=%d\n", t->item);
    }
}

void print_loco(FILE *file, struct loco_data_t *l, unsigned int mask) {
    int extended_present, functions, i;
    unsigned int address = l->address, sid = l->sid, mfx_address;
    int mfx = cs2_mfx_loco_address(l, &mfx_address);

    if (mfx)
	address = sid = mfx_address;

    if (mask & MS2FKT)
	fprintf(file, "lok\n");
    else
	fprintf(file, "lokomotive\n");
    fprintf(file, " .name=%s\n", l->name);
    if (l->direction) fprintf(file, " .richtung=%ld\n", (long)l->direction);
    fprintf(file, " .uid=0x%x\n", l->uid);
    if (mask & MFXDEC)
	fprintf(file, " .adresse=%u\n", mfx ? address : l->uid & 0xff);
    else if (mask & MFXHEX)
	fprintf(file, " .adresse=0x%x\n", mfx ? address : l->uid & 0xff);
    else
	fprintf(file, " .adresse=0x%x\n", address);
    fprintf(file, " .typ=%s\n", l->type);
    if (sid)		fprintf(file, " .sid=0x%x\n", sid);
    if (l->mfxuid)	fprintf(file, " .mfxuid=0x%x\n", l->mfxuid);
    if (l->icon)	fprintf(file, " .icon=%s\n", l->icon);
    if (l->symbol)	fprintf(file, " .symbol=%u\n", l->symbol);
    if (l->acc_delay)	fprintf(file, " .av=%u\n", l->acc_delay);
    if (l->slow_down_delay) fprintf(file, " .bv=%u\n", l->slow_down_delay);
    if (l->volume)	fprintf(file, " .volume=%u\n", l->volume);
    if (l->progmask)	fprintf(file, " .progmask=0x%x\n", l->progmask);
    fprintf(file, " .tachomax=%u\n", l->tmax);
    if (l->vmax)	fprintf(file, " .vmax=%u\n", l->vmax);
    if (l->vmin)	fprintf(file, " .vmin=%u\n", l->vmin);
    if (l->xprot)	fprintf(file, " .xprotokoll=%u\n", l->xprot);
    fprintf(file, " .stand=%u\n", l->location);
    fprintf(file, " .fahrt=%u\n", l->journey);
    if (l->spm) fprintf(file, " .spm=%u\n", l->spm);
    if (l->ft) fprintf(file, " .ft=0x%x\n", l->ft);
    if (l->mfxtype) fprintf(file, " .mfxtyp=%u\n", l->mfxtype);
    /* check for extended funktions */
    extended_present = 0;
    for (i = 16; i < MAX_LOCO_FUNCTIONS; i++)
	extended_present |= l->function[i].type;

    if (extended_present)
	functions = MAX_LOCO_FUNCTIONS;
    else
	functions = 16;
    for (i = 0; i < functions; i++) {
	if ((i < 16) || (mask & TCWA)) {
	    if (mask & MS2FKT)
		fprintf(file, " .fkt\n");
	    else
		fprintf(file, " .funktionen\n");
	} else {
	    if (mask & MS2FKT)
		fprintf(file, " .fkt2\n");
	    else
		fprintf(file, " .funktionen_2\n");
	}
	fprintf(file, " ..nr=%d\n", i);
	if ((mask & MS2FKT) && !(mask & TCWA) && (i >= 16)) {
	    if (l->function[i].type) fprintf(file, " ..typ2=%u\n", l->function[i].type);
	    if (l->function[i].value) fprintf(file, " ..wert2=%u\n", l->function[i].value);
	    if (l->function[i].duration) fprintf(file, " ..dauer2=%ld\n", (long)l->function[i].duration);
	    if (l->function[i].forward) fprintf(file, " ..vorwaerts=0x%x\n", l->function[i].forward);
	    if (l->function[i].backward) fprintf(file, " ..rueckwaerts=0x%x\n", l->function[i].backward);
	} else {
	    if (l->function[i].type) fprintf(file, " ..typ=%u\n", l->function[i].type);
	    if (l->function[i].value) fprintf(file, " ..wert=%u\n", l->function[i].value);
	    if (l->function[i].duration) fprintf(file, " ..dauer=%ld\n", (long)l->function[i].duration);
	    if (l->function[i].forward) fprintf(file, " ..vorwaerts=0x%x\n", l->function[i].forward);
	    if (l->function[i].backward) fprintf(file, " ..rueckwaerts=0x%x\n", l->function[i].backward);
	}
    }
    if (!(mask & MS2FKT) && l->mfx_block_count) {
	fprintf(file, " .blocks=");
	for (i = 0; i < l->mfx_block_count && i < MAX_MFX_BLOCKS; i++)
	    fprintf(file, "%s%u", i ? " " : "", l->mfx_blocks[i]);
	fputc('\n', file);
    }
    if (l->intraction) fprintf(file, " .inTraktion=0x%08x\n", l->intraction);
}

void print_all_locos(FILE *file, unsigned int mask) {
    struct loco_data_t *l;

    l = loco_data;
    fprintf(file, "[lokomotive]\n");
    fprintf(file, "version\n");
    if (l->major) fprintf(file, " .major=%u\n", l->major);
    fprintf(file, " .minor=%u\n", l->minor);
    fprintf(file, "session\n");
    fprintf(file, " .id=%u\n", l->id);

    for (l = loco_data; l != NULL; l = l->hh.next)
	print_loco(file, l, mask);
}

void print_loco_by_name(FILE *file, char *name, unsigned int mask) {
    struct loco_data_t *l;
    HASH_FIND_STR(loco_data, name, l);
    if (l) {
	if (mask & MS2FKT)
	    fprintf(file, "[lokomotive]\n");
	print_loco(file, l, mask);
    }
}

void print_loco_names(FILE *file) {
    struct loco_names_t *l;

    for (l = loco_names; l != NULL; l = l->hh.next) {
	fprintf(file, "[lok]\n");
	fprintf(file, " .name=%s\n", l->name);
	if (l->number) fprintf(file, " .nr=%u\n", l->number);
    }
}

void print_ll_locos_short(FILE *file) {
    struct loco_data_t *l;

    for (l = loco_data; l != NULL; l = l->hh.next) {
	fprintf(file, "%16s 0x%04x\n", l->name, l->uid);
    }
}

int show_loco_list(FILE *file, int maxnmbr) {
    int i = 0;
    struct loco_data_t *l;

    fprintf(file, "[lokliste]\n .dv=0\n");
    for (l = loco_data; l != NULL; l = l->hh.next) {
	fprintf(file, " .idx=%i\n .llindex=%i\n", i, i);
	fprintf(file, " .name=%s\n", l->name);
/*      fprintf(file, " .crc=%u\n", ...         TODO: where comes the CRC from? */
	if (++i >= maxnmbr)
	    break;
    }
    return i;
/*
[lokliste]
 .dv=0
 .idx=0
 .llindex=0
 .name=DB AG 245 006
 .crc=15244
*/
}

void show_loco_names(FILE *file, int low, int nmbr) {
    int i = 0;
    struct loco_data_t *l;

    int high = low + nmbr - 1;
    fprintf(file, "[lokomotive]\n");
    for (l = loco_data; l != NULL; l = l->hh.next) {
	if ((i >= low) && (i <= high)) {
	    fprintf(file, "lok\n");
	    if (l->number)
		fprintf(file, " .nr=%u\n", l->number);
	    else if (i)
		fprintf(file, " .nr=%u\n", i);
	    fprintf(file, " .name=%s\n", l->name);
	}
	i++;
    }
    fprintf(file, "numloks\n");
    fprintf(file, " .wert=%d\n", i);
}

static int cs2_config_replace_file(const char *filename, const void *data, size_t length) {
    struct stat original, current;
    char *resolved = NULL, *temporary = NULL;
    FILE *file = NULL;
    int fd = -1, exists = 0, temp_created = 0, result = 0, saved_errno;
    mode_t mode;

    if (stat(filename, &original) == 0) {
	exists = 1;
	if (!S_ISREG(original.st_mode)) {
	    errno = EINVAL;
	    goto failed;
	}
	resolved = realpath(filename, NULL);
    } else if (errno == ENOENT) {
	if (lstat(filename, &current) == 0) {
	    errno = EINVAL;
	    goto failed;
	}
	if (errno != ENOENT)
	    goto failed;
	resolved = strdup(filename);
    } else {
	goto failed;
    }
    if (!resolved || asprintf(&temporary, "%s.tmp.XXXXXX", resolved) < 0)
	goto failed;
    fd = mkstemp(temporary);
    if (fd < 0)
	goto failed;
    temp_created = 1;
    if (exists) {
	if (fstat(fd, &current) < 0 ||
	    ((current.st_uid != original.st_uid || current.st_gid != original.st_gid) &&
	     fchown(fd, original.st_uid, original.st_gid) < 0))
	    goto failed;
	mode = original.st_mode & 07777;
    } else {
	mode_t mask = umask(0);
	umask(mask);
	mode = 0666 & ~mask;
    }
    if (fchmod(fd, mode) < 0)
	goto failed;
    file = fdopen(fd, "wb");
    if (!file)
	goto failed;
    fd = -1;
    if (fwrite(data, 1, length, file) != length ||
	fflush(file) != 0 || fsync(fileno(file)) < 0)
	goto failed;
    if (fclose(file) != 0) {
	file = NULL;
	goto failed;
    }
    file = NULL;
    if (rename(temporary, resolved) < 0)
	goto failed;
    temp_created = 0;
    result = 1;
    goto cleanup;

failed:
    saved_errno = errno ? errno : EIO;
    fprintf(stderr, "%s: can't replace config file %s: %s\n",
	    __func__, filename, strerror(saved_errno));
    syslog(LOG_ERR, "%s: can't replace config file %s: %s\n",
	   __func__, filename, strerror(saved_errno));
cleanup:
    if (file && fclose(file) != 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close temporary config:", strerror(errno));
    if (fd >= 0 && close(fd) < 0)
	fprint_syslog_wc(stderr, LOG_ERR, "can't close temporary config:", strerror(errno));
    if (temp_created && unlink(temporary) < 0 && errno != ENOENT)
	fprint_syslog_wc(stderr, LOG_ERR, "can't remove temporary config:", strerror(errno));
    free(temporary);
    free(resolved);
    return result;
}

int cs2_config_write(struct cs2_config_data_t *config_data) {
    int i, result;
    char *filename;

    if (config_data->name == NULL) {
	fprintf(stderr, "\nunexpected config data stream received\n");
	syslog(LOG_ERR, "%s: unexpected config data stream received\n", __func__);
	return 0;
    }

    if (asprintf(&filename, "%s%s", config_data->dir, config_data->name) < 0) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't calloc:", strerror(errno));
	return 0;
    }
    if (config_data->verbose) {
	for (i = 0; i < config_data->stream_padded_size; i++) {
	    if ((i % 8) == 0)
		printf("\n");
	    printf("%02x ", config_data->stream_data[i]);
	}
	printf("\n");
    }
    result = cs2_config_replace_file(filename, config_data->decoded_data, config_data->decoded_size);
    free(filename);
    return result;
}

struct cs2_config_document *cs2_config_append_loco(const struct cs2_config_document *document,
						    struct loco_data_t *loco) {
    FILE *output;
    char *data = NULL;
    size_t length = 0, content_length, line_start, line_end, pos;
    int failed;

    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't build locomotive configuration:", strerror(errno));
	return NULL;
    }
    content_length = document->length;
    while (content_length) {
	line_end = content_length;
	if (document->data[line_end - 1] == '\n')
	    line_end--;
	line_start = line_end;
	while (line_start && document->data[line_start - 1] != '\n')
	    line_start--;
	for (pos = line_start; pos < line_end; pos++)
	    if (document->data[pos] != ' ' &&
		document->data[pos] != '\t' &&
		document->data[pos] != '\r')
		break;
	if (pos != line_end)
	    break;
	content_length = line_start;
    }
    failed = fwrite(document->data, 1, content_length, output) != content_length;
    if (!failed && content_length &&
	document->data[content_length - 1] != '\n' &&
	fputc('\n', output) == EOF)
	failed = 1;
    if (!failed)
	print_loco(output, loco, 0);
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(data);
	syslog(LOG_ERR, "%s: can't build locomotive configuration\n", __func__);
	return NULL;
    }
    return cs2_config_document_create(data, length, "lokomotive");
}

static const char *loco_line_content(const char *line) {
    while (*line == ' ' || *line == '\t')
	line++;
    return line;
}

static int loco_info_has_field(const char *info, const char *field) {
    const char *line = info;
    size_t len = strlen(field);

    while (*line) {
	const char *content = loco_line_content(line);
	const char *next = strchr(line, '\n');
	if (strncmp(content, field, len) == 0)
	    return 1;
	if (!next)
	    break;
	line = next + 1;
    }
    return 0;
}

static int loco_info_valid_uid(const char *info, unsigned int uid) {
    const char *line = info;
    int found = 0;

    while (*line) {
	const char *content = loco_line_content(line);
	const char *next = strchr(line, '\n');
	if (strncmp(content, ".uid=", 5) == 0) {
	    const char *value = content + 5;
	    char *end;
	    unsigned long parsed;
	    int invalid;
	    errno = 0;
	    parsed = strtoul(value, &end, 16);
	    invalid = end == value || *value == '-' || *value == '+';
	    while (*end == ' ' || *end == '\t' || *end == '\r')
		end++;
	    if (found || invalid || errno ||
		(*end && *end != '\n') || parsed > 0xffff || parsed != uid)
		return -1;
	    found = 1;
	}
	if (!next)
	    break;
	line = next + 1;
    }
    return found;
}

static int loco_missing_address(const char *info, const struct loco_data_t *loco,
				unsigned int *address) {
    unsigned int base;
    int valid_uid;

    if (loco_info_has_field(info, ".adresse="))
	return 0;
    valid_uid = loco_info_valid_uid(info, loco->uid);
    if (valid_uid < 0) {
	syslog(LOG_ERR, "%s: invalid locomotive UID\n", __func__);
	return -1;
    }
    if (!valid_uid || !loco->type)
	goto unknown;
    if (loco->uid <= 0x03ff && strncmp(loco->type, "mm", 2) == 0)
	base = 0;
    else if (loco->uid >= 0x0800 && loco->uid <= 0x0bff &&
	     strcmp(loco->type, "sx1") == 0)
	base = 0x0800;
    else if (loco->uid > 0x4000 && loco->uid <= 0x7fff &&
	     strncmp(loco->type, "mfx", 3) == 0)
	base = 0x4000;
    else if (loco->uid >= 0x8000 && loco->uid <= 0xbfff &&
	     strcmp(loco->type, "sx2") == 0)
	base = 0x8000;
    else if (loco->uid >= 0xc000 && loco->uid <= 0xffff &&
	     strcmp(loco->type, "dcc") == 0)
	base = 0xc000;
    else
	goto unknown;
    *address = loco->uid - base;
    return 1;

unknown:
    syslog(LOG_WARNING, "%s: cannot derive missing locomotive address from UID and type\n",
	   __func__);
    return 0;
}

static int loco_section_number(const char *line, unsigned int fallback,
			       unsigned int *number) {
    int found = 0;

    *number = fallback;
    while (*line) {
	const char *content = loco_line_content(line);
	const char *next = strchr(line, '\n');
	const char *value;
	char *end;
	unsigned long parsed;

	if (*content != '\n' && *content != '\r' && *content &&
	    (content[0] != '.' || content[1] != '.'))
	    break;
	if (strncmp(content, "..nr=", 5) == 0)
	    value = content + 5;
	else if (strncmp(content, "..nr2=", 6) == 0)
	    value = content + 6;
	else
	    value = NULL;
	if (value) {
	    if (found || *value < '0' || *value > '9')
		return -1;
	    errno = 0;
	    parsed = strtoul(value, &end, 10);
	    while (*end == ' ' || *end == '\t' || *end == '\r')
		end++;
	    if (errno || (*end && *end != '\n') || parsed >= MAX_LOCO_FUNCTIONS)
		return -1;
	    *number = parsed;
	    found = 1;
	}
	if (!next)
	    break;
	line = next + 1;
    }
    return *number < MAX_LOCO_FUNCTIONS ? 0 : -1;
}

char *cs2_config_merge_mfx_loco(const struct cs2_config_document *document,
				size_t index, const struct loco_data_t *loco,
				uint32_t functions, unsigned int fields) {
    const struct {
	const char *name;
	unsigned int mask, value;
    } captured[] = {
	{ ".av=", CS2_MFX_CAPTURE_AV, loco->acc_delay },
	{ ".bv=", CS2_MFX_CAPTURE_BV, loco->slow_down_delay },
	{ ".vmin=", CS2_MFX_CAPTURE_VMIN, loco->vmin },
	{ ".vmax=", CS2_MFX_CAPTURE_VMAX, loco->vmax },
	{ ".volume=", CS2_MFX_CAPTURE_VOLUME, loco->volume },
	{ ".tachomax=", CS2_MFX_CAPTURE_TACHOMAX, loco->tmax }
    };
    const struct {
	const char *name;
	unsigned int block, offset;
    } addresses[] = {
	{ "..addr=", 7, 12 }, { "..xcel=", 5, 2 },
	{ "..speedtable=", 5, 3 }, { "..volume=", 8, 1 },
	{ "..func=", 4, 1 }
    };
    char *data = NULL;
    size_t length = 0, pos, end, field;
    unsigned int basic = 0, extended = 16, number = 0, used = 0;
    int failed = 0, in_function = 0, in_mfx = 0;
    FILE *output;

    if (index > document->count) {
	syslog(LOG_ERR, "%s: invalid locomotive index\n", __func__);
	return NULL;
    }
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't build MFX locomotive:", strerror(errno));
	return NULL;
    }
    if (fprintf(output, "lokomotive\n .uid=0x%x\n", loco->uid) < 0)
	failed = 1;
    if (index == document->count) {
	if (!failed && fprintf(output, " .name=%s\n .typ=mfx\n .mfxuid=0x%x\n",
			       loco->name, loco->mfxuid) < 0)
	    failed = 1;
	pos = end = 0;
    } else {
	pos = document->records[index].start;
	end = document->records[index].end;
	while (pos < end && document->data[pos] != '\n')
	    pos++;
	if (pos < end)
	    pos++;
    }
    while (pos < end && !failed) {
	size_t start = pos, content, n;
	int is_basic, is_extended;
	while (pos < end && document->data[pos] != '\n')
	    pos++;
	n = pos - start;
	if (pos < end)
	    pos++;
	content = start;
	while (content < start + n &&
	       (document->data[content] == ' ' || document->data[content] == '\t'))
	    content++;
	if (content < start + n && document->data[content] != '.')
	    break;
	is_basic = n - (content - start) == 11 &&
	    memcmp(document->data + content, ".funktionen", 11) == 0;
	is_extended = n - (content - start) == 13 &&
	    memcmp(document->data + content, ".funktionen_2", 13) == 0;
	if (is_basic || is_extended) {
	    unsigned int fallback = is_basic ? basic++ : extended++;
	    if (loco_section_number(document->data + pos, fallback, &number) < 0 ||
		(is_basic && number >= 16) || (is_extended && number < 16) ||
		(used & (1U << number))) {
		syslog(LOG_ERR, "%s: invalid locomotive function number\n", __func__);
		failed = 1;
		break;
	    }
	    used |= 1U << number;
	    in_function = 1;
	    in_mfx = 0;
	    if (fwrite(document->data + start, 1, n, output) != n ||
		fputc('\n', output) == EOF ||
		((functions & (1U << number)) &&
		 fprintf(output, " ..typ=%u\n ..dauer=%ld\n",
			 loco->function[number].type,
			 (long)loco->function[number].duration) < 0))
		failed = 1;
	    continue;
	}
	if (content < start + n && document->data[content] == '.' &&
	    (content + 1 == start + n || document->data[content + 1] != '.')) {
	    in_function = 0;
	    in_mfx = n - (content - start) == 7 &&
		memcmp(document->data + content, ".mfxAdr", 7) == 0;
	}
	if (in_mfx && functions) {
	    if (n - (content - start) >= 10 &&
		memcmp(document->data + content, "..numfunc=", 10) == 0) {
		if (fprintf(output, " ..numfunc=16\n") < 0)
		    failed = 1;
		continue;
	    }
	    for (field = 0; field < sizeof(addresses) / sizeof(addresses[0]); field++) {
		size_t field_length = strlen(addresses[field].name);
		unsigned int block = addresses[field].block;
		if (n - (content - start) >= field_length &&
		    memcmp(document->data + content, addresses[field].name, field_length) == 0 &&
		    block < loco->mfx_block_count &&
		    (loco->mfx_blocks[block] || block == 8)) {
		    unsigned int value = loco->mfx_blocks[block] ?
			loco->mfx_blocks[block] + addresses[field].offset : 0;
		    if (fprintf(output, " %s%u\n", addresses[field].name, value) < 0)
			failed = 1;
		    break;
		}
	    }
	    if (field < sizeof(addresses) / sizeof(addresses[0]))
		continue;
	}
	for (field = 0; field < sizeof(captured) / sizeof(captured[0]); field++) {
	    size_t field_length = strlen(captured[field].name);
	    if ((fields & captured[field].mask) && n - (content - start) >= field_length &&
		memcmp(document->data + content, captured[field].name, field_length) == 0)
		break;
	}
	if (field < sizeof(captured) / sizeof(captured[0]))
	    continue;
	if ((n - (content - start) >= 5 &&
	     memcmp(document->data + content, ".uid=", 5) == 0) ||
	    (n - (content - start) >= 8 &&
	     memcmp(document->data + content, ".blocks=", 8) == 0) ||
	    (in_function && (functions & (1U << number)) &&
	     ((n - (content - start) >= 6 &&
	       memcmp(document->data + content, "..typ=", 6) == 0) ||
	      (n - (content - start) >= 8 &&
	       memcmp(document->data + content, "..dauer=", 8) == 0))))
	    continue;
	if (fwrite(document->data + start, 1, n, output) != n ||
	    fputc('\n', output) == EOF)
	    failed = 1;
    }
    for (field = 0; field < sizeof(captured) / sizeof(captured[0]) && !failed; field++)
	if ((fields & captured[field].mask) &&
	    fprintf(output, " %s%u\n", captured[field].name, captured[field].value) < 0)
	    failed = 1;
    if (!failed && loco->mfx_block_count) {
	unsigned int i;
	if (fputs(" .blocks=", output) == EOF)
	    failed = 1;
	for (i = 0; i < loco->mfx_block_count && !failed; i++)
	    if (fprintf(output, "%s%u", i ? " " : "", loco->mfx_blocks[i]) < 0)
		failed = 1;
	if (!failed && fputc('\n', output) == EOF)
	    failed = 1;
    }
    for (number = 0; number < MAX_LOCO_FUNCTIONS && !failed; number++) {
	if ((functions & (1U << number)) && !(used & (1U << number)) &&
	    fprintf(output, " .%s\n ..nr=%u\n ..typ=%u\n ..dauer=%ld\n",
		    number < 16 ? "funktionen" : "funktionen_2",
		    number, loco->function[number].type,
		    (long)loco->function[number].duration) < 0)
	    failed = 1;
    }
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(data);
	syslog(LOG_ERR, "%s: can't merge MFX locomotive configuration\n", __func__);
	return NULL;
    }
    return data;
}

struct cs2_config_document *cs2_config_replace_loco(const struct cs2_config_document *document,
						     size_t index, const char *info,
						     const struct loco_data_t *loco) {
    char *data = NULL;
    const char *line, *next;
    size_t length = 0, start, end;
    FILE *output;
    unsigned int address = 0, mfx_address, basic = 0, extended = 16, used = 0;
    int failed, in_loco = 0, in_function = 0, in_mfx = 0, address_seen = 0, sid_seen = 0;
    int name_seen = 0;
    int mfx = cs2_mfx_loco_address(loco, &mfx_address);
    int add_address = loco_missing_address(info, loco, &address);

    if (add_address < 0)
	return NULL;
    if (loco->type && strncmp(loco->type, "mfx", 3) == 0 &&
	loco_info_valid_uid(info, loco->uid) < 0) {
	syslog(LOG_ERR, "%s: invalid locomotive UID\n", __func__);
	return NULL;
    }
    if (index > document->count) {
	syslog(LOG_ERR, "%s: invalid locomotive index\n", __func__);
	return NULL;
    }
    if (!loco->name || !*loco->name) {
	syslog(LOG_ERR, "%s: missing locomotive name\n", __func__);
	return NULL;
    }
    start = index == document->count ? document->length : document->records[index].start;
    end = index == document->count ? document->length : document->records[index].end;
    if (index < document->count) {
	size_t pos = start;
	while (pos < end && document->data[pos] != '\n')
	    pos++;
	if (pos < end)
	    pos++;
	while (pos < end) {
	    size_t line_start = pos;
	    while (pos < end && document->data[pos] != '\n')
		pos++;
	    if (document->data[line_start] != ' ' && document->data[line_start] != '\t' &&
		document->data[line_start] != '.' && document->data[line_start] != '\r' &&
		document->data[line_start] != '\n') {
		end = line_start;
		break;
	    }
	    if (pos < end)
		pos++;
	}
    }
    output = open_memstream(&data, &length);
    if (!output) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't build locomotive configuration:", strerror(errno));
	return NULL;
    }
    failed = fwrite(document->data, 1, start, output) != start;
    if (!failed && start && document->data[start - 1] != '\n' &&
	fputc('\n', output) == EOF)
	failed = 1;
    for (line = info; *line && !failed; line = next) {
	const char *content = line;
	size_t n;
	next = strchr(line, '\n');
	if (next)
	    n = next++ - line;
	else {
	    n = strlen(line);
	    next = line + n;
	}
	while (n && line[n - 1] == '\r')
	    n--;
	while ((size_t)(content - line) < n && (*content == ' ' || *content == '\t'))
	    content++;
	if (!in_loco && ((n - (content - line) == 3 && memcmp(content, "lok", 3) == 0) ||
			 (n - (content - line) == 10 && memcmp(content, "lokomotive", 10) == 0))) {
	    in_loco = 1;
	    failed = fprintf(output, "lokomotive\n .name=%s\n", loco->name) < 0;
	    if (!failed && mfx)
		failed = fprintf(output, " .adresse=0x%x\n .sid=0x%x\n",
				 mfx_address, mfx_address) < 0;
	    else if (!failed && add_address)
		failed = fprintf(output, " .adresse=0x%x\n", address) < 0;
	} else if (in_loco) {
	    size_t content_length = n - (content - line);
	    int is_basic = (content_length == 4 && memcmp(content, ".fkt", 4) == 0) ||
			   (content_length == 11 && memcmp(content, ".funktionen", 11) == 0);
	    int is_extended = (content_length == 5 && memcmp(content, ".fkt2", 5) == 0) ||
			      (content_length == 13 && memcmp(content, ".funktionen_2", 13) == 0);
	    if (content_length >= 6 && memcmp(content, ".name=", 6) == 0) {
		if (name_seen++) {
		    syslog(LOG_ERR, "%s: duplicate locomotive name\n", __func__);
		    failed = 1;
		}
	    } else if (content_length >= 9 && memcmp(content, ".adresse=", 9) == 0) {
		const char *value = content + 9;
		char *end;
		unsigned long parsed;
		errno = 0;
		parsed = strtoul(value, &end, 0);
		while (end < line + n && (*end == ' ' || *end == '\t'))
		    end++;
		if (address_seen || *value < '0' || *value > '9' || errno ||
		    end != line + n || parsed > UINT_MAX) {
		    syslog(LOG_ERR, "%s: invalid locomotive address\n", __func__);
		    failed = 1;
		} else {
		    address_seen = 1;
		    if (!mfx)
			failed = fprintf(output, " .adresse=0x%lx\n", parsed) < 0;
		}
	    } else if (mfx && content_length >= 5 && memcmp(content, ".sid=", 5) == 0) {
		const char *value = content + 5;
		char *end;
		unsigned long parsed;
		int invalid;
		errno = 0;
		parsed = strtoul(value, &end, 16);
		invalid = end == value || *value == '-' || *value == '+';
		while (end < line + n && (*end == ' ' || *end == '\t'))
		    end++;
		if (sid_seen || invalid || errno ||
		    end != line + n || parsed > UINT_MAX) {
		    syslog(LOG_ERR, "%s: invalid locomotive SID\n", __func__);
		    failed = 1;
		} else
		    sid_seen = 1;
	    } else if (is_basic || is_extended) {
		unsigned int number, fallback = is_basic ? basic++ : extended++;
		in_function = 1;
		if ((is_basic && fallback >= 16) ||
		    (is_extended && fallback >= MAX_LOCO_FUNCTIONS) ||
		    loco_section_number(next, fallback, &number) < 0 ||
		    (is_basic && number >= 16) ||
		    (is_extended && number < 16) ||
		    (used & (1U << number))) {
		    syslog(LOG_ERR, "%s: invalid or duplicate locomotive function number\n", __func__);
		    failed = 1;
		} else {
		    used |= 1U << number;
		    failed = fprintf(output, " .%s\n ..nr=%u\n",
				     is_basic ? "funktionen" : "funktionen_2", number) < 0;
		}
	    } else if (in_function &&
		       (strncmp(content, "..nr=", 5) == 0 ||
			strncmp(content, "..nr2=", 6) == 0)) {
		continue;
	    } else if (in_function && content[0] == '.' && content[1] == '.' &&
		       ((content_length >= 7 && memcmp(content, "..typ2=", 7) == 0) ||
			(content_length >= 8 && memcmp(content, "..wert2=", 8) == 0) ||
			(content_length >= 9 && memcmp(content, "..dauer2=", 9) == 0))) {
		const char *equals = memchr(content, '=', content_length);
		size_t prefix = equals - content;
		failed = fputs(" ", output) == EOF ||
			 fwrite(content, 1, prefix - 1, output) != prefix - 1 ||
			 fwrite(equals, 1, content_length - prefix, output) != content_length - prefix ||
			 fputc('\n', output) == EOF;
	    }
	    else if (in_mfx && content_length > 6 && memcmp(content, "..name", 6) == 0 &&
		     content[6] >= '0' && content[6] <= '9') {
		size_t i;
		for (i = 6; i < content_length && content[i] >= '0' && content[i] <= '9'; i++)
		    ;
		if (i == content_length)
		    failed = fprintf(output, " ..name=%.*s\n", (int)(content_length - 6),
				     content + 6) < 0;
		else if (fwrite(line, 1, n, output) != n || fputc('\n', output) == EOF)
		    failed = 1;
	    } else if (fwrite(line, 1, n, output) != n || fputc('\n', output) == EOF)
		failed = 1;
	    if (content[0] == '.' && content[1] != '.') {
		in_mfx = content_length == 7 && memcmp(content, ".mfxAdr", 7) == 0;
		if (!is_basic && !is_extended)
		    in_function = 0;
	    }
	}
    }
    if (!in_loco)
	failed = 1;
    if (!failed && fwrite(document->data + end, 1, document->length - end, output) !=
		    document->length - end)
	failed = 1;
    if (ferror(output))
	failed = 1;
    if (fclose(output) != 0)
	failed = 1;
    if (failed) {
	free(data);
	syslog(LOG_ERR, "%s: can't build locomotive configuration\n", __func__);
	return NULL;
    }
    return cs2_config_document_create(data, length, "lokomotive");
}

int cs2_config_write_loco_file(struct cs2_core_t *core,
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

