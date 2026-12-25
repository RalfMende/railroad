/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <assert.h>
#include <libgen.h>

#include "read-cs2-config.h"
#include "loco-state.h"
#include "z21.h"

extern struct track_page_t *track_page;
extern struct track_data_t *track_data;
extern struct loco_names_t *loco_names;

uint8_t loco_get_direction(unsigned int uid) {
    struct loco_state *state = loco_state_get_or_create(uid);
    return state ? state->direction : 0;
}

int loco_save_direction(unsigned int uid, uint8_t direction) {
    struct loco_state *state = loco_state_get_or_create(uid);
    if (!state)
	return EXIT_FAILURE;
    state->direction = direction;
    return(EXIT_SUCCESS);
}

uint8_t loco_get_function(unsigned int uid, uint8_t function) {
    struct loco_state *state = loco_state_get_or_create(uid);
    function &= MAX_LOCO_FUNCTIONS - 1;
    return state ? state->values[function] : 0;
}

unsigned int loco_get_func_summary(unsigned int uid) {
    struct loco_state *state = loco_state_find(uid);
    return state ? state->functions : 0;
}

int loco_save_function(unsigned int uid, uint8_t function, uint8_t value) {
    struct loco_state *state = loco_state_get_or_create(uid);
    function &= MAX_LOCO_FUNCTIONS - 1;
    if (!state)
	return EXIT_FAILURE;
    if (value)
	state->functions |= 1u << function;
    else
	state->functions &= ~(1u << function);
    state->values[function] = value;
    return EXIT_SUCCESS;
}

int loco_toggle_function(unsigned int uid, uint8_t function) {
    struct loco_state *state = loco_state_get_or_create(uid);
    function &= MAX_LOCO_FUNCTIONS - 1;
    if (!state)
	return EXIT_FAILURE;
    state->functions ^= 1u << function;
    state->values[function] ^= 1;
    return EXIT_SUCCESS;
}

unsigned int loco_get_speed(unsigned int uid) {
    struct loco_state *state = loco_state_find(uid);
    return state ? state->velocity : 0;
}

int loco_save_speed(unsigned int uid, unsigned int speed) {
    struct loco_state *state = loco_state_get_or_create(uid);
    if (!state)
	return EXIT_FAILURE;
    state->velocity = speed;
    return EXIT_SUCCESS;
}

void print_locos_by_uid(void) {
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    int result;
    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
	return;
    while ((result = config_loco_iter_next(&iter, &l)) > 0) {
	printf("0x%08X %s\n", l->uid, l->name);
    }
    config_loco_iter_close(&iter);
}

int get_magnet_type(unsigned int id, unsigned int *type) {
    enum config_protocol protocol;
    int found;
    id = id << 1;
    found = config_magnet_protocol(id, &protocol);
    if (found < 0)
	return EXIT_FAILURE;
    if (found && protocol == CONFIG_PROTOCOL_MFX) {
	fprintf(stderr, "mfx magnet protocol is not supported for ID %u\n", id);
	return EXIT_FAILURE;
    }
    *type = found && protocol == CONFIG_PROTOCOL_MM ? 0x3000 : 0x3800;
    return EXIT_SUCCESS;
}
