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

    if (mask & MS2FKT)
	fprintf(file, "lok\n");
    else
	fprintf(file, "lokomotive\n");
    fprintf(file, " .name=%s\n", l->name);
    if (l->direction) fprintf(file, " .richtung=%u\n", l->direction);
    fprintf(file, " .uid=0x%x\n", l->uid);
    if (mask & MFXDEC)
	fprintf(file, " .adresse=%u\n", l->uid & 0xff);
    else if (mask & MFXHEX)
	fprintf(file, " .adresse=0x%x\n", l->uid & 0xff);
    else
	fprintf(file, " .adresse=0x%x\n", l->address);
    fprintf(file, " .typ=%s\n", l->type);
    if (l->sid)		fprintf(file, " .sid=0x%x\n", l->sid);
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
	    if (l->function[i].duration) fprintf(file, " ..dauer2=%u\n", l->function[i].duration);
	    if (l->function[i].forward) fprintf(file, " ..vorwaerts=0x%x\n", l->function[i].forward);
	    if (l->function[i].backward) fprintf(file, " ..rueckwaerts=0x%x\n", l->function[i].backward);
	} else {
	    if (l->function[i].type) fprintf(file, " ..typ=%u\n", l->function[i].type);
	    if (l->function[i].value) fprintf(file, " ..wert=%u\n", l->function[i].value);
	    if (l->function[i].duration) fprintf(file, " ..dauer=%u\n", l->function[i].duration);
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

struct cs2_config_document *cs2_config_replace_loco(const struct cs2_config_document *document,
						     size_t index, const char *info) {
    char *data = NULL;
    const char *line, *next;
    size_t length = 0, start, end;
    FILE *output;
    int failed, in_loco = 0;

    if (index > document->count) {
	syslog(LOG_ERR, "%s: invalid locomotive index\n", __func__);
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
	    failed = fputs("lokomotive\n", output) == EOF;
	} else if (in_loco) {
	    size_t content_length = n - (content - line);
	    if (content_length == 4 && memcmp(content, ".fkt", 4) == 0)
		failed = fputs(" .funktionen\n", output) == EOF;
	    else if (content_length == 5 && memcmp(content, ".fkt2", 5) == 0)
		failed = fputs(" .funktionen_2\n", output) == EOF;
	    else if (fwrite(line, 1, n, output) != n || fputc('\n', output) == EOF)
		failed = 1;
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

