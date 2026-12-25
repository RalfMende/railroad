#ifndef CONFIG_DB_H
#define CONFIG_DB_H

#include <stdio.h>
#include <stdint.h>
#include <sqlite3.h>
#include "cs2-config.h"

enum config_protocol_result {
    CONFIG_PROTOCOL_NOT_FOUND = 0,
    CONFIG_PROTOCOL_FOUND = 1,
    CONFIG_PROTOCOL_DEFAULTED = 2
};

struct config_loco_iter {
    sqlite3_stmt *rows;
    sqlite3_stmt *functions;
    struct loco_data_t loco;
    struct mfxAdr_t mfx;
};

int config_db_init(void);
void config_db_close(void);
int config_db_replace_locos(const struct loco_data_t *locos);
int config_db_replace_magnets(const struct magnet_data_t *magnets);
enum config_protocol config_protocol_from_cs2(const char *type);
const char *config_function_image(unsigned int type);
int config_loco_iter_open(struct config_loco_iter *iter);
/* Returns 1 for a row, 0 at end, -1 on error; the row lasts until next/close. */
int config_loco_iter_next(struct config_loco_iter *iter, const struct loco_data_t **loco);
void config_loco_iter_close(struct config_loco_iter *iter);
int config_loco_count(void);
int config_magnet_count(void);
/* An unknown imported protocol returns DEFAULTED and supplies DCC. */
int config_loco_protocol(unsigned int uid, enum config_protocol *protocol);
int config_magnet_protocol(unsigned int id, enum config_protocol *protocol);
int config_delete_loco(const char *name);
int config_shrink_locos(const char *name);

#endif
