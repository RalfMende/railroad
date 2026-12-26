#ifndef CONFIG_DB_H
#define CONFIG_DB_H

#include <stddef.h>
#include <stdint.h>

#include "loco-state.h"

enum decoder_protocol {
    PROTOCOL_UNKNOWN,
    PROTOCOL_DCC,
    PROTOCOL_MM,
    PROTOCOL_MFX
};

struct loco_function {
    uint32_t type;		/* CS2 function icon, 0 = not present */
    uint16_t duration;		/* 0 = latching */
};

/* one entry of the locomotive list; names and UIDs need not be unique */
struct config_loco {
    unsigned int uid;
    enum decoder_protocol protocol;
    char *name;
    char *image;
    unsigned int max_speed;
    struct loco_function function[MAX_LOCO_FUNCTIONS];
};

struct config_loco_entry {
    int id;
    unsigned int uid;
    enum decoder_protocol protocol;
    const char *name;
};

struct config_loco_iter {
    struct sqlite3_stmt *rows;
    struct config_loco_entry loco;
};

/* Copies the image of a locomotive and returns the allocated new file name. */
typedef char *(*config_image_fn)(const char *image, void *context);

int config_db_init(void);
void config_db_close(void);
int config_db_replace_locos(const struct config_loco *locos, size_t count);
int config_loco_count(void);

int config_loco_iter_open(struct config_loco_iter *iter);
/* Returns 1 for a row, 0 at end, -1 on error; the row lasts until next/close. */
int config_loco_iter_next(struct config_loco_iter *iter, const struct config_loco_entry **loco);
void config_loco_iter_close(struct config_loco_iter *iter);

/* incremented by every successful replacement of the locomotive list */
uint64_t config_db_revision(void);
/* 1 if locomotives were added after since_revision, 0 if not, -1 on error */
int config_db_has_added(uint64_t since_revision);
/* Writes the Z21 app database with all locomotives added after since_revision. */
int config_db_export(const char *path, uint64_t since_revision, const char *ip,
		     config_image_fn copy_image, void *context);

#endif
