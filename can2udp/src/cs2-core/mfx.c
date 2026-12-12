/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#include "mfx.h"
#include "cs2-core-internal.h"
#include "mfx-symbols-cs2.h"
#include "mfx-symbols-cs3.h"
#include <fcntl.h>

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

static int cs2_core_mfx_next_block(struct cs2_core_t *core);

static int cs2_core_mfx_send(struct cs2_core_t *core, unsigned int command,
			     unsigned char dlc, const unsigned char *data) {
    unsigned char frame[CAN_ENCAP_SIZE] = { 0 };
    /* Use the same master identity as the CAN member ping. */
    uint16_t hash = cs2_core_master_hash();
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

static int cs2_core_mfx_function_icon(enum cs2_mfx_symbol_set set, const uint8_t symbol[3]) {
    size_t i;
    int pass;

    /* The group is optional in the symbol description: retry on S1/S2 only. */
    for (pass = 0; pass < 2; pass++) {
	if (set == CS2_MFX_SYMBOLS_CS2) {
	    for (i = 0; i < sizeof(cs2_mfx_symbols) / sizeof(cs2_mfx_symbols[0]); i++)
		if ((pass || cs2_mfx_symbols[i].g == (symbol[0] & 0x7F)) &&
		    cs2_mfx_symbols[i].s1 == symbol[1] && cs2_mfx_symbols[i].s2 == symbol[2])
		    return cs2_mfx_symbols[i].icon | (symbol[0] & 0x80);
	} else {
	    for (i = 0; i < sizeof(cs3_mfx_symbols) / sizeof(cs3_mfx_symbols[0]); i++)
		if ((pass || cs3_mfx_symbols[i].g == (symbol[0] & 0x7F)) &&
		    cs3_mfx_symbols[i].s1 == symbol[1] && cs3_mfx_symbols[i].s2 == symbol[2]) {
		    if (cs3_mfx_symbols[i].icon >= 128) {
			syslog(LOG_ERR, "%s: CS3 icon %u for MFX symbol %02x %02x %02x cannot be encoded unambiguously\n",
			       __func__, (unsigned int)cs3_mfx_symbols[i].icon,
			       (unsigned int)symbol[0], (unsigned int)symbol[1], (unsigned int)symbol[2]);
			return -1;
		    }
		    return cs3_mfx_symbols[i].icon | (symbol[0] & 0x80);
		}
	}
    }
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
	int icon = cs2_core_mfx_function_icon(core->mfx_symbol_set, core->mfx->function_symbols[i]);
	if (icon < 0)
	    return -1;
	loco.function[i].number = (uint8_t)i;
	loco.function[i].type = (uint8_t)icon;
	if (!loco.function[i].type && (core->mfx->function_symbols[i][1] || core->mfx->function_symbols[i][2]))
	    syslog(LOG_WARNING, "%s: no known %s icon for MFX function symbol %02x %02x %02x\n", __func__,
		   core->mfx_symbol_set == CS2_MFX_SYMBOLS_CS2 ? "CS2" : "CS3",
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

void cs2_core_handle_mfx_frame(struct cs2_core_t *core, uint32_t canid,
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

void cs2_core_mfx_service(struct cs2_core_t *core) {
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

void cs2_core_mfx_initialize(struct cs2_core_t *core) {
    core->mfx = calloc(1, sizeof(*core->mfx));
    if (!core->mfx) {
	fprint_syslog_wc(stderr, LOG_ERR, "can't allocate MFX state:", strerror(errno));
	return;
    }
    core->mfx->pending_tail = &core->mfx->pending;
}

void cs2_core_mfx_close(struct cs2_core_t *core) {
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
}
