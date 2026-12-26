#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#include "loco-state.h"

static struct loco_state *states;

struct loco_state *loco_state_find(unsigned int uid) {
    struct loco_state *state;
    HASH_FIND(hh, states, &uid, sizeof uid, state);
    return state;
}

struct loco_state *loco_state_get_or_create(unsigned int uid) {
    struct loco_state *state = loco_state_find(uid);
    if (!state) {
        state = calloc(1, sizeof *state);
        if (!state) {
            fprintf(stderr, "can't allocate locomotive state: %s\n", strerror(errno));
            return NULL;
        }
        state->uid = uid;
        HASH_ADD(hh, states, uid, sizeof state->uid, state);
    }
    return state;
}

uint8_t loco_get_direction(unsigned int uid) {
    struct loco_state *state = loco_state_get_or_create(uid);
    return state ? state->direction : 0;
}

int loco_save_direction(unsigned int uid, uint8_t direction) {
    struct loco_state *state = loco_state_get_or_create(uid);
    if (!state)
        return EXIT_FAILURE;
    state->direction = direction;
    return EXIT_SUCCESS;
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

int loco_state_stage(struct loco_state **staged, const struct loco_state *initial) {
    struct loco_state *state;
    HASH_FIND(hh, *staged, &initial->uid, sizeof initial->uid, state);
    if (!state) {
        state = malloc(sizeof *state);
        if (!state) {
            fprintf(stderr, "can't allocate imported locomotive state: %s\n", strerror(errno));
            return EXIT_FAILURE;
        }
        *state = *initial;
        HASH_ADD(hh, *staged, uid, sizeof state->uid, state);
    }
    return EXIT_SUCCESS;
}

void loco_state_discard(struct loco_state **staged) {
    struct loco_state *state, *tmp;
    HASH_ITER(hh, *staged, state, tmp) {
        HASH_DEL(*staged, state);
        free(state);
    }
}

void loco_state_commit(struct loco_state **staged) {
    struct loco_state *state, *tmp;
    HASH_ITER(hh, *staged, state, tmp) {
        HASH_DEL(*staged, state);
        if (loco_state_find(state->uid))
            free(state);
        else
            HASH_ADD(hh, states, uid, sizeof state->uid, state);
    }
}

void loco_state_stop_all(void) {
    struct loco_state *state, *tmp;
    HASH_ITER(hh, states, state, tmp)
        state->velocity = 0;
}

void loco_state_remove(unsigned int uid) {
    struct loco_state *state = loco_state_find(uid);
    if (state) {
        HASH_DEL(states, state);
        free(state);
    }
}
