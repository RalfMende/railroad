/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _READ_CS2_CONFIG_H
#define _READ_CS2_CONFIG_H

#include "config-db.h"

#define CONFIG_STRING	0x00
#define CONFIG_FILE	0x01

extern char *loco_name;
extern char *magnet_name;

/* config_type CONFIG_FILE: config_file is a path, else the content itself */
int read_loco_data(char *config_file, int config_type);
int read_magnet_data(char *config_file, int config_type);
int config_magnet_count(void);
/* Returns 1 and the protocol if the magnet is configured, else 0. */
int config_magnet_protocol(unsigned int id, enum decoder_protocol *protocol);

#endif /* _READ_CS2_CONFIG_H */
