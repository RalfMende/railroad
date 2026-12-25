/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _Z21_APP_CONFIG_SYNC_H_
#define _Z21_APP_CONFIG_SYNC_H_

#include <netinet/in.h>
#include <stdint.h>

struct z21_config_data_t;

int z21_app_config_sync_initialize(const struct z21_config_data_t *cfg);
int z21_app_config_sync_update(void);
void z21_app_config_sync_client(uint32_t ip);

#endif /* _Z21_APP_CONFIG_SYNC_H_ */
