#ifndef CS2_MFX_H
#define CS2_MFX_H

#include "cs2-core.h"

void cs2_core_mfx_initialize(struct cs2_core_t *core);
void cs2_core_mfx_close(struct cs2_core_t *core);
void cs2_core_mfx_service(struct cs2_core_t *core);
void cs2_core_handle_mfx_frame(struct cs2_core_t *core, uint32_t canid, unsigned char *frame);

#endif
