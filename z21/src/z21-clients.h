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
#include "z21.h"

#define	DEFAULT_BROADCAST_FLAGS	Z21bcAll

/* one Z21 session per client IP address and port */
struct subscriber_t {
    uint64_t key;
    uint32_t broadcast_flags;
    struct sockaddr_in client_addr;
    struct timeval last_seen;
    UT_hash_handle hh;
};

/* app configuration export, kept per device (IP address) beyond its sessions */
struct sync_state_t {
    uint32_t ip;
    uint64_t sent_revision;
    uint64_t declined_revision;	/* not offered again until the config changes or the app restarts */
    int in_flight;
    UT_hash_handle hh;
};

enum sync_result { SYNC_FAILED, SYNC_DONE, SYNC_DECLINED };

int add_z21c_client(const struct sockaddr_in *client, int verbose);
int del_z21c_client(const struct sockaddr_in *client);
int set_z21c_bcf(const struct sockaddr_in *client, uint32_t broadcast_flags);
/* the caller has to hold lock */
struct subscriber_t *find_z21c_client(const struct sockaddr_in *client);
void expire_z21c_clients(long timeout_us, int verbose);
int subscriber_active_ips(uint32_t **ips, size_t *count);
int subscriber_begin_sync(uint32_t ip, uint64_t revision, uint64_t *previous);
void subscriber_finish_sync(uint32_t ip, uint64_t revision, enum sync_result result);


#endif /* Z21_CLIENTS_H */
