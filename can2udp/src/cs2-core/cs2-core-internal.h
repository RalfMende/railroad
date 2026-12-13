#ifndef CS2_CORE_INTERNAL_H
#define CS2_CORE_INTERNAL_H

#include "cs2-core.h"
#include "read-cs2-config.h"

struct cs2_core_loco {
    struct loco_data_t config;
    unsigned int velocity;
    unsigned int direction;
    unsigned int function_count;
    unsigned int function_value[MAX_LOCO_FUNCTIONS];
};

struct cs2_core_status_value {
    uint32_t id;
    uint32_t value;
};

struct cs2_core_gbs_mapping {
    uint32_t element_id;
    uint32_t source_id;
    int is_contact;
};

struct cs2_config_document {
    char *data;
    size_t length;
    struct cs2_config_record *records;
    size_t count;
};

int cs2_core_persist_loco(struct cs2_core_t *core, struct loco_data_t *loco);
struct cs2_config_document *cs2_config_document_create(char *data, size_t length, const char *entry);
int cs2_core_send_config_response(struct cs2_core_t *core, enum cs2_core_source source,
			       int tcp_socket, unsigned char *frame);
#endif
