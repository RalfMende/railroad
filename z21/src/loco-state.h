#ifndef LOCO_STATE_H
#define LOCO_STATE_H

#include <stdint.h>
#include <stdio.h>
#include "uthash.h"

/* must be power of 2 */
#define MAX_LOCO_FUNCTIONS	32

struct loco_state {
    unsigned int uid;
    unsigned int direction;
    unsigned int velocity;
    unsigned int functions;
    uint16_t values[MAX_LOCO_FUNCTIONS];
    UT_hash_handle hh;
};

struct loco_state *loco_state_find(unsigned int uid);
struct loco_state *loco_state_get_or_create(unsigned int uid);
uint8_t loco_get_direction(unsigned int uid);
int loco_save_direction(unsigned int uid, uint8_t direction);
uint8_t loco_get_function(unsigned int uid, uint8_t function);
unsigned int loco_get_func_summary(unsigned int uid);
int loco_save_function(unsigned int uid, uint8_t function, uint8_t value);
int loco_toggle_function(unsigned int uid, uint8_t function);
unsigned int loco_get_speed(unsigned int uid);
int loco_save_speed(unsigned int uid, unsigned int speed);
int loco_state_stage(struct loco_state **staged, const struct loco_state *initial);
void loco_state_discard(struct loco_state **staged);
void loco_state_commit(struct loco_state **staged);
void loco_state_remove(unsigned int uid);
void loco_state_stop_all(void);

#endif
