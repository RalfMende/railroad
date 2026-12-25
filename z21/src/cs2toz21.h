/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _CS2TOZ21_H_
#define _CS2TOZ21_H_

#include <netinet/in.h>

struct z21_config_data_t;

/* Store a module-local copy of the current cs2toz21 configuration. */
void cs2toz21_set_config(const struct z21_config_data_t *cfg);

/* Watch the local config directory and process changes in the main loop. */
int cs2toz21_watch_directory(const char *directory);
int cs2toz21_process_file_events(int fd, const char *loco_file,
                                 const char *magnet_file);
int cs2toz21_initialize(void);

/* Synchronize a client using its successfully transferred UID snapshot. */
void cs2toz21_sync_client(struct sockaddr_in *client_addr, int reconnected);
int cs2toz21_transfer_fd(void);
int cs2toz21_process_transfers(void);

#endif /* _CS2TOZ21_H_ */
