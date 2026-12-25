/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef Z21_CLIENTS_H
#define Z21_CLIENTS_H

#include <sys/time.h>
#include <netinet/in.h>
#include <stddef.h>
#include "uthash.h"

#define	DEFAULT_BROADCAST_FLAGS	0x00000001

struct subscriber_t {
    uint32_t ip;
    uint32_t broadcast_flags;
    struct sockaddr_in client_addr;
    int active;
    struct timeval last_seen;
    uint64_t sent_revision;
    int in_flight;
    UT_hash_handle hh;
};

int add_z21c_ip(uint32_t ip, uint16_t port, int verbose);
int del_z21c_ip(uint32_t ip);
int set_z21c_bcf(uint32_t ip, uint32_t broadcast_flags);
void expire_z21c_clients(long timeout_us, int verbose);
int subscriber_active_ips(uint32_t **ips, size_t *count);
int subscriber_begin_sync(uint32_t ip, uint64_t revision, uint64_t *previous);
void subscriber_finish_sync(uint32_t ip, uint64_t revision, int success);


#endif /* Z21_CLIENTS_H */
