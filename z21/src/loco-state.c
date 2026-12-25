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
