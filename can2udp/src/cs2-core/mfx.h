#ifndef CS2_MFX_H
#define CS2_MFX_H

#include "cs2-core.h"

void mfx_initialize(struct cs2_core_t *core);
void mfx_close(struct cs2_core_t *core);
void mfx_service(struct cs2_core_t *core);
void mfx_handle_frame(struct cs2_core_t *core, uint32_t canid, unsigned char *frame);
int mfx_function_icon(enum cs2_mfx_symbol_set set, const uint8_t symbol[3]);

#endif
