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

/* Build a Z21 export package.
 * Pass 0 for a full export and 1 for only new locomotives. */
int cs2toz21_build_package(int only_new);

/* Watch the local config directory and process changes in the main loop. */
int cs2toz21_watch_directory(const char *directory);
int cs2toz21_process_file_events(int fd, const char *loco_file,
                                 const char *magnet_file, int watch_magnets);
int cs2toz21_reload_url(const char *url);
int cs2toz21_initialize(void);

/* Called by z21emu when a new Z21 App client connects.
 * Sends the full Data.z21 package to the client via TCP. */
void cs2toz21_notify_new_client(struct sockaddr_in *client_addr);

/* Send a Z21 file (0=full, 1=incremental) to all currently known
 * Z21 App subscribers. */
void cs2toz21_send_to_all_clients(int which);

#endif /* _CS2TOZ21_H_ */
