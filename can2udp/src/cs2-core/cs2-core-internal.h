#ifndef CS2_CORE_INTERNAL_H
#define CS2_CORE_INTERNAL_H

#include "cs2-core.h"
#include "read-cs2-config.h"

struct cs2_core_loco {
    struct loco_data_t config;
    unsigned int velocity;
    unsigned int direction;
};

struct cs2_config_document {
    char *data;
    size_t length;
    struct cs2_config_record *records;
    size_t count;
};

void cs2_core_free_loco(struct cs2_core_loco *loco);
int cs2_core_add_loco(const struct loco_data_t *config, void *arg);
void cs2_config_document_free(struct cs2_config_document *document);
struct cs2_config_document *cs2_config_document_create(char *data, size_t length, const char *entry);
uint16_t cs2_core_master_hash(void);

#endif
