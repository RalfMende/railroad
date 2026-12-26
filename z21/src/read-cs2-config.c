/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "read-cs2-config.h"
#include "cs2-token.h"
#include "loco-state.h"

#define MAXSIZE		16384

#define DEBUG		0

#define debug_print(...) \
            do { if (DEBUG) fprintf(stdout, ##__VA_ARGS__); } while (0)

struct magnet_config {
    unsigned int id;
    enum decoder_protocol protocol;
    UT_hash_handle hh;
};

struct loco_list {
    struct config_loco *entries;
    size_t count;
};

char *loco_name   = { "lokomotive.cs2" };
char *magnet_name = { "magnetartikel.cs2" };

static struct magnet_config *magnets;

static char *fgets_buffer(char *dest, int max, char *src) {
    if (*src == 0 || max <= 1) {
	*dest = 0;
	return NULL;
    }
    while (*src && *src != '\n' && max-- > 1)
	*dest++ = *src++;
    *dest = 0;
    return *src == '\n' ? src + 1 : src;
}

/* Reads from the file, or from the text if there is no file. */
static char *next_line(char *line, FILE *fp, char **text) {
    char *next;

    if (fp)
	return fgets(line, MAXSIZE, fp);
    next = fgets_buffer(line, MAXSIZE, *text);
    if (next)
	*text = next;
    return next;
}

static void normalize_line(char *line) {
    char *start = line;

    line[strcspn(line, "\r\n")] = 0;
    while (isspace((unsigned char)*start))
	start++;
    if (*start == '.') {
	memmove(line + 1, start, strlen(start) + 1);
	line[0] = ' ';
    } else {
	memmove(line, start, strlen(start) + 1);
    }
}

static int get_char_index(const char **list, const char *str) {
    int index;

    for (index = 0; *list[index]; index++) {
	if (strstr(str, list[index]) == str)
	    return index;
    }
    return -1;
}

static enum decoder_protocol protocol_from_cs2(const char *type) {
    if (strcmp(type, "dcc") == 0)
	return PROTOCOL_DCC;
    if (strcmp(type, "mfx") == 0)
	return PROTOCOL_MFX;
    if (strcmp(type, "mm") == 0 || strcmp(type, "mm2") == 0 ||
	strcmp(type, "mm2_prg") == 0 || strcmp(type, "mm2_dil") == 0 ||
	strcmp(type, "mm2_dil8") == 0 || strcmp(type, "mmm2_lok") == 0)
	return PROTOCOL_MM;
    return PROTOCOL_UNKNOWN;
}

static int set_string(char **dest, const char *value) {
    free(*dest);
    *dest = strdup(value);
    if (!*dest) {
	fprintf(stderr, "can't allocate configuration string: %s\n", strerror(errno));
	return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static void free_locos(struct loco_list *list) {
    size_t i;

    for (i = 0; i < list->count; i++) {
	free(list->entries[i].name);
	free(list->entries[i].image);
    }
    free(list->entries);
}

/* The list takes over name and image of the locomotive. */
static int add_loco(struct loco_list *list, const struct config_loco *loco) {
    struct config_loco *entries;

    if (!loco->name) {
	fprintf(stderr, "locomotive configuration has no name\n");
	return EXIT_FAILURE;
    }
    entries = realloc(list->entries, (list->count + 1) * sizeof *entries);
    if (!entries) {
	fprintf(stderr, "can't allocate locomotive list: %s\n", strerror(errno));
	return EXIT_FAILURE;
    }
    list->entries = entries;
    list->entries[list->count++] = *loco;
    if (loco->protocol == PROTOCOL_UNKNOWN)
	fprintf(stderr, "unknown locomotive protocol for %s\n", loco->name);
    return EXIT_SUCCESS;
}

static int parse_loco_data(char *config_file, int config_type, struct loco_list *list,
			   struct loco_state **staged) {
    int l0_token_n, l1_token_n, l2_token_n, loco_complete = 0;
    FILE *fp = NULL;
    char line[MAXSIZE + 1];
    char *sret;
    int16_t function = -1, temp;
    struct config_loco loco = {0};
    struct loco_state initial = {0};
    int result = EXIT_SUCCESS;

    if (config_type & CONFIG_FILE) {
	if ((fp = fopen(config_file, "r")) == NULL) {
	    fprintf(stderr, "can't open config file %s: %s\n", config_file, strerror(errno));
	    return (EXIT_FAILURE);
	}
    }

    for (sret = next_line(line, fp, &config_file); sret; sret = next_line(line, fp, &config_file)) {
	normalize_line(line);
	if (line[0] != ' ') {
	    l0_token_n = get_char_index(l0_token, line);
	    switch (l0_token_n) {
	    case L00_LOCO:
	    case L00_LOCO_NUMBER:
	    case L0_VERSION:
	    case L0_SESSION:
		break;
	    case L00_LOCO_SHORT:
	    case L0_LOC:
	    case L0_LOCO:
		/* TODO: next loco */
		if (loco_complete) {
		    initial.uid = loco.uid;
		    if (add_loco(list, &loco) != EXIT_SUCCESS) {
			result = EXIT_FAILURE;
			goto cleanup;
		    }
		    memset(&loco, 0, sizeof loco);
		    if (loco_state_stage(staged, &initial) != EXIT_SUCCESS) {
			result = EXIT_FAILURE;
			goto cleanup;
		    }
		    memset(&initial, 0, sizeof initial);
		} else {
		    loco_complete = 1;
		}
		break;
	    default:
		printf(">>%s\n", line);
		break;
	    }
	    /* Level 1 */
	} else if (line[2] != '.') {
	    l1_token_n = get_char_index(l1_token, line);
	    switch (l1_token_n) {
	    case L1_FCT:
	    case L1_FCT2:
		function = (function + 1) & (MAX_LOCO_FUNCTIONS - 1);
		break;
	    case L1_DIRECTION:
		initial.direction = strtoul(&line[L1_DIRECTION_LENGTH], NULL, 10);
		debug_print("match direction: >%u<\n", initial.direction);
		break;
	    case L1_VELOCITY:
		initial.velocity = strtoul(&line[L1_VELOCITY_LENGTH], NULL, 10);
		debug_print("match velocity:  >%u<\n", initial.velocity);
		break;
	    case L1_UID:
		loco.uid = strtoul(&line[L1_UID_LENGTH], NULL, 16);
		debug_print("match uid:       >0x%04x<\n", loco.uid);
		break;
	    case L1_NAME:
		function = -1;
		/* we assume that the icon does have the same name
		   it will be overwritten by the token .icon anyway */
		if (set_string(&loco.name, &line[L1_NAME_LENGTH]) != EXIT_SUCCESS ||
		    set_string(&loco.image, loco.name) != EXIT_SUCCESS) {
		    result = EXIT_FAILURE;
		    goto cleanup;
		}
		debug_print("match name:      >%s<\n", loco.name);
		break;
	    case L1_TYPE:
		loco.protocol = protocol_from_cs2(&line[L1_TYPE_LENGTH]);
		debug_print("match protocol:  >%d<\n", loco.protocol);
		break;
	    case L1_ICON:
		if (set_string(&loco.image, &line[L1_ICON_LENGTH]) != EXIT_SUCCESS) {
		    result = EXIT_FAILURE;
		    goto cleanup;
		}
		debug_print("match icon:      >%s<\n", loco.image);
		break;
	    case L1_TMAX:
		loco.max_speed = strtoul(&line[L1_TMAX_LENGTH], NULL, 10);
		debug_print("match tmax:      >%u<\n", loco.max_speed);
		break;
	    default:
		/* other known tokens are not needed */
		if (l1_token_n < 0)
		    printf(">>%s<<\n", line);
		break;
	    }
	    /* Level 2 */
	} else {
	    l2_token_n = get_char_index(l2_token, line);
	    switch (l2_token_n) {
	    /* TODO function value check */
	    /* function token */
	    case L2_NUMBER:
		function = strtoul(&line[L2_NUMBER_LENGTH], NULL, 10) & 0x1f;
		break;
	    case L2_TYPE:
	    case L2_TYPE2:
		if (function >= 0) {
		    const char *value = &line[l2_token_n == L2_TYPE ? L2_TYPE_LENGTH : L2_TYPE2_LENGTH];
		    char *end;
		    unsigned long parsed;
		    errno = 0;
		    parsed = strtoul(value, &end, 10);
		    if (*value < '0' || *value > '9' || *end != '\0' ||
			errno == ERANGE || parsed > UINT32_MAX) {
			fprintf(stderr, "invalid CS2 function icon index: %s\n", value);
			result = EXIT_FAILURE;
			goto cleanup;
		    }
		    loco.function[function].type = (uint32_t)parsed;
		    debug_print(" loco function %2d type %3u\n", function, loco.function[function].type);
		}
		break;
	    case L2_DURATION:
	    case L2_DURATION2:
		if (function >= 0) {
		    temp = strtoul(&line[l2_token_n == L2_DURATION ? L2_DURATION_LENGTH : L2_DURATION2_LENGTH], NULL, 10);
		    loco.function[function].duration = temp;
		    debug_print(" loco function %2d duration %3d\n", function, temp);
		}
		break;
	    case L2_VALUE:
	    case L2_VALUE2:
		if (function >= 0) {
		    temp = strtoul(&line[l2_token_n == L2_VALUE ? L2_VALUE_LENGTH : L2_VALUE2_LENGTH], NULL, 10);
		    initial.values[function] = temp;
		    if (temp) initial.functions |= 1u << function;
		    else initial.functions &= ~(1u << function);
		    debug_print(" loco function %2d value %d\n", function, temp);
		}
		break;
	    default:
		debug_print(">>%s<<\n", line);
		break;
	    }
	}
    }
    if (fp && ferror(fp)) {
	fprintf(stderr, "can't read locomotive configuration: %s\n", strerror(errno));
	result = EXIT_FAILURE;
    } else if (loco_complete || loco.name) {
	initial.uid = loco.uid;
	if (add_loco(list, &loco) != EXIT_SUCCESS) {
	    result = EXIT_FAILURE;
	} else {
	    memset(&loco, 0, sizeof loco);
	    result = loco_state_stage(staged, &initial);
	}
    }
cleanup:
    free(loco.name);
    free(loco.image);
    if (fp)
	fclose(fp);
    return result;
}

/* UIDs of the current list which are missing in the new one */
static int find_removed_uids(const struct loco_list *list, unsigned int **uids, size_t *count) {
    struct config_loco_iter iter;
    const struct config_loco_entry *old;
    unsigned int *removed;
    size_t i;
    int next;

    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
	return EXIT_FAILURE;
    while ((next = config_loco_iter_next(&iter, &old)) > 0) {
	for (i = 0; i < list->count && list->entries[i].uid != old->uid; i++)
	    ;
	if (i < list->count)
	    continue;
	removed = realloc(*uids, (*count + 1) * sizeof *removed);
	if (!removed) {
	    fprintf(stderr, "can't record removed locomotive: %s\n", strerror(errno));
	    next = -1;
	    break;
	}
	*uids = removed;
	removed[(*count)++] = old->uid;
    }
    config_loco_iter_close(&iter);
    return next < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}

int read_loco_data(char *config_file, int config_type) {
    struct loco_list list = {0};
    struct loco_state *staged = NULL;
    unsigned int *removed = NULL;
    size_t i, removed_count = 0;
    int result = EXIT_FAILURE;

    if (parse_loco_data(config_file, config_type, &list, &staged) != EXIT_SUCCESS ||
	find_removed_uids(&list, &removed, &removed_count) != EXIT_SUCCESS ||
	config_db_replace_locos(list.entries, list.count) != EXIT_SUCCESS)
	goto cleanup;
    for (i = 0; i < removed_count; i++)
	loco_state_remove(removed[i]);
    loco_state_commit(&staged);
    result = EXIT_SUCCESS;
cleanup:
    free(removed);
    free_locos(&list);
    loco_state_discard(&staged);
    return result;
}

static void free_magnets(struct magnet_config **head) {
    struct magnet_config *m, *next;

    HASH_ITER(hh, *head, m, next) {
	HASH_DEL(*head, m);
	free(m);
    }
}

static int add_magnet(struct magnet_config **head, const struct magnet_config *magnet) {
    struct magnet_config *m;

    HASH_FIND(hh, *head, &magnet->id, sizeof magnet->id, m);
    if (m) {
	/* Preserve the existing merge behavior for the default MM value. */
	if (magnet->protocol != PROTOCOL_MM)
	    m->protocol = magnet->protocol;
	return EXIT_SUCCESS;
    }
    if (!magnet->id)
	return EXIT_FAILURE;
    m = malloc(sizeof *m);
    if (!m) {
	fprintf(stderr, "can't allocate magnet configuration: %s\n", strerror(errno));
	return EXIT_FAILURE;
    }
    *m = *magnet;
    HASH_ADD(hh, *head, id, sizeof m->id, m);
    return EXIT_SUCCESS;
}

static int parse_magnet_data(char *config_file, int config_type, struct magnet_config **staged) {
    int l0_token_n, l1_token_n, magnet_complete = 0;
    FILE *fp = NULL;
    char line[MAXSIZE + 1];
    char *sret;
    struct magnet_config magnet = { .protocol = PROTOCOL_MM };
    int result = EXIT_SUCCESS;

    if (config_type & CONFIG_FILE) {
	if ((fp = fopen(config_file, "r")) == NULL) {
	    fprintf(stderr, "can't open config file %s: %s\n", config_file, strerror(errno));
	    return (EXIT_FAILURE);
	}
    }

    for (sret = next_line(line, fp, &config_file); sret; sret = next_line(line, fp, &config_file)) {
	normalize_line(line);
	if (line[0] != ' ') {
	    l0_token_n = get_char_index(l0_token, line);
	    switch (l0_token_n) {
	    case L0_VERSION:
	    case L00_MAGNET:
		break;
	    case L0_ITEM:
		/* TODO: next magnet */
		if (magnet_complete) {
		    if (add_magnet(staged, &magnet) != EXIT_SUCCESS) {
			fprintf(stderr, "can't import magnet configuration\n");
			result = EXIT_FAILURE;
			goto cleanup;
		    }
		    memset(&magnet, 0, sizeof magnet);
		    magnet.protocol = PROTOCOL_MM;
		} else {
		    magnet_complete = 1;
		}
		break;
	    default:
		printf(">>%s\n", line);
		break;
	    }
	} else if (line[2] != '.') {
	    l1_token_n = get_char_index(l1_token, line);
	    switch (l1_token_n) {
	    case L1_ID:
		magnet.id = strtoul(&line[L1_ID_LENGTH], NULL, 10) << 1;
		debug_print("match id:        >%u<\n", magnet.id);
		break;
	    case L1_ODD:
		magnet.id++;
		break;
	    case L1_DECODER_TYPE:
		magnet.protocol = protocol_from_cs2(&line[L1_DECODER_TYPE_LENGTH]);
		debug_print("protocol:        >%d<\n", magnet.protocol);
		break;
	    default:
		/* other known tokens are not needed */
		if (l1_token_n < 0)
		    printf(">>%s<<\n", line);
		break;
	    }
	}
    }
    if (fp && ferror(fp)) {
	fprintf(stderr, "can't read magnet configuration: %s\n", strerror(errno));
	result = EXIT_FAILURE;
    } else if (magnet_complete && add_magnet(staged, &magnet) != EXIT_SUCCESS) {
	fprintf(stderr, "can't import magnet configuration\n");
	result = EXIT_FAILURE;
    }

cleanup:
    if (fp)
	fclose(fp);
    return result;
}

int read_magnet_data(char *config_file, int config_type) {
    struct magnet_config *staged = NULL, *m, *next;

    if (parse_magnet_data(config_file, config_type, &staged) != EXIT_SUCCESS) {
	free_magnets(&staged);
	return EXIT_FAILURE;
    }
    HASH_ITER(hh, staged, m, next) {
	if (m->protocol == PROTOCOL_UNKNOWN)
	    fprintf(stderr, "unknown magnet protocol for ID %u; using DCC on lookup\n", m->id);
    }
    free_magnets(&magnets);
    magnets = staged;
    return EXIT_SUCCESS;
}

int config_magnet_count(void) {
    return HASH_COUNT(magnets);
}

int config_magnet_protocol(unsigned int id, enum decoder_protocol *protocol) {
    struct magnet_config *m;

    HASH_FIND(hh, magnets, &id, sizeof id, m);
    if (!m)
	return 0;
    *protocol = m->protocol;
    return 1;
}
