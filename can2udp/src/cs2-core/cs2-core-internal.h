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
    int ms2_delete_stage;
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

struct cs2_config_record {
    size_t start;
    size_t end;
};

struct cs2_config_document {
    char *data;
    size_t length;
    struct cs2_config_record *records;
    size_t count;
};

int cs2_core_persist_loco(struct cs2_core_t *core, struct loco_data_t *loco);
static inline int cs2_core_enqueue_can_frame(struct cs2_core_t *core, unsigned char *frame) {
    if (core->io.can_enqueue(core->io.arg, frame) < 0) {
	syslog(LOG_ERR, "%s: can't queue CAN response\n", __func__);
	return -1;
    }
    return 0;
}
struct cs2_config_document *cs2_config_document_create(char *data, size_t length, const char *entry);
#endif
