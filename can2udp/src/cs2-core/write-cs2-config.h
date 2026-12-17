/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _WRITE_CS2_CONFIG_H
#define _WRITE_CS2_CONFIG_H

#include <stdio.h>
#include <stdint.h>
#include "cs2-config.h"

#define BIT(x)		(1UL << (x))
#define MFXDEC		BIT(1)
#define MFXHEX		BIT(2)
#define MS2FKT		BIT(3)
#define TCWA		BIT(4)

struct cs2_config_data_t;
struct cs2_config_document;
struct cs2_core_t;

enum cs2_mfx_captured_field {
    CS2_MFX_CAPTURE_AV = 1U << 0,
    CS2_MFX_CAPTURE_BV = 1U << 1,
    CS2_MFX_CAPTURE_VMIN = 1U << 2,
    CS2_MFX_CAPTURE_VMAX = 1U << 3,
    CS2_MFX_CAPTURE_VOLUME = 1U << 4,
    CS2_MFX_CAPTURE_TACHOMAX = 1U << 5
};

void print_track_pages(void);
void print_gbstats(void);
void print_tracks(void);
void print_loco(FILE *file, struct loco_data_t *l, unsigned int mask);
void print_loco_by_name(FILE *file, char *name, unsigned int mask);
void print_all_locos(FILE *file, unsigned int mask);
void print_loco_names(FILE *file);
void print_ll_locos_short(FILE *file);
int show_loco_list(FILE *file, int maxnmbr);
void show_loco_names(FILE *file, int low, int nmbr);
/* Writes data already verified and decoded by the stream receiver. */
int cs2_config_write(struct cs2_config_data_t *config_data);
struct cs2_config_document *cs2_config_append_loco(const struct cs2_config_document *document,
						    struct loco_data_t *loco);
struct cs2_config_document *cs2_config_replace_loco(const struct cs2_config_document *document,
						     size_t index, const char *info,
						     const struct loco_data_t *loco);
char *cs2_config_merge_mfx_loco(const struct cs2_config_document *document,
				size_t index, const struct loco_data_t *loco,
				uint32_t functions, unsigned int fields);
int cs2_config_write_loco_file(struct cs2_core_t *core,
			       const struct cs2_config_document *document);

#endif /* _WRITE_CS2_CONFIG_H */
