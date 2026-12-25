/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

/*
 * CS2 lokomotive.cs2 to Z21 App (SQLite) converter
 * Integrated as optional module into z21emu.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "uthash.h"
#include <sqlite3.h>
#include <uuid/uuid.h>

#include "cs2toz21.h"
#include "net.h"
#include "read-cs2-config.h"
#include "subscriber.h"
#include "utils.h"
#include "z21.h"
#include "Empty_Z21_sqlite.h"

#define Z21PORT 5728

#define UUIDTEXTSIZE (sizeof(uuid_t) * 2) + 5

/* module-local copy of the config */
static struct z21_config_data_t cs2toz21_config;

extern struct z21_data_t z21_data;
extern struct subscriber_t *subscriber;
extern pthread_mutex_t lock;

#define SQL_EXEC(SQL)                                    \
    do {                                                 \
        ret = sqlite3_exec(db, (SQL), 0, 0, &err_msg);   \
        if (ret != SQLITE_OK) {                          \
            fprintf(stderr, "SQL error: %s\n", err_msg); \
            sqlite3_free(err_msg);                       \
            return EXIT_FAILURE;                         \
        }                                                \
    } while (0)

struct known_uid_t {
    unsigned int uid;
    uint64_t generation;
    UT_hash_handle hh;
};
static struct known_uid_t *known_uids = NULL;
static uint64_t next_uid_generation;
static uint64_t uid_revision;

struct known_client {
    uint32_t ip;
    int full_sent;
    int in_flight;
    int dirty;
    uint64_t checked_revision;
    uint64_t pending_revision;
    struct known_uid_t *sent_uids;
    UT_hash_handle hh;
};
static struct known_client *known_clients;

struct transfer {
    struct sockaddr_in client;
    FILE *file;
    const char *name;
    struct known_client *known_client;
    struct known_uid_t *uids;
    int full;
    uint64_t revision;
    struct transfer *next;
};

static pthread_mutex_t transfer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t transfer_ready = PTHREAD_COND_INITIALIZER;
static struct transfer *transfer_head, *transfer_tail;
static int transfer_pipe[2] = { -1, -1 };

static void free_uids(struct known_uid_t **uids) {
    struct known_uid_t *entry, *next;
    HASH_ITER(hh, *uids, entry, next) {
        HASH_DEL(*uids, entry);
        free(entry);
    }
}

static int send_all(int fd, const void *data, size_t length) {
    const char *p = data;
    while (length) {
        ssize_t sent = send(fd, p, length, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0) {
            fprintf(stderr, "error sending Z21 data: %s\n", strerror(errno));
            return EXIT_FAILURE;
        }
        p += sent;
        length -= (size_t)sent;
    }
    return EXIT_SUCCESS;
}

static int send_tcp_data(struct sockaddr_in *client_sa, FILE *fp, const char *zip_name) {
    int n, st = -1, attempt, result = EXIT_FAILURE;
    size_t b;
    struct sockaddr_in server_sa;
    char *offer = NULL;
    char buffer[1024];
    long filesize;
    struct timeval timeout = { 5, 0 };

    if (fseek(fp, 0, SEEK_END) || (filesize = ftell(fp)) < 0 || fseek(fp, 0, SEEK_SET)) {
        fprintf(stderr, "can't determine Z21 data size: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    v_printf(cs2toz21_config.verbose, "Filesize %ld \n", filesize);

    memset(&server_sa, 0, sizeof server_sa);
    server_sa.sin_family = AF_INET;
    /* copy IP address from UDP request */
    memcpy(&server_sa.sin_addr.s_addr, &client_sa->sin_addr.s_addr, 4);
    server_sa.sin_port = htons(Z21PORT);

    for (attempt = 0; attempt < 5; attempt++) {
        int error;
        st = socket(AF_INET, SOCK_STREAM, 0);
        if (st < 0) {
            fprintf(stderr, "can't create TCP socket: %s\n", strerror(errno));
            goto done;
        }
        if (setsockopt(st, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
            setsockopt(st, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)) {
            fprintf(stderr, "can't set Z21 transfer timeout: %s\n", strerror(errno));
            goto done;
        }
        if (connect(st, (struct sockaddr *)&server_sa, sizeof server_sa) == 0)
            break;
        error = errno;
        close(st);
        st = -1;
        if (error != ECONNREFUSED || attempt == 4) {
            fprintf(stderr, "can't connect to Z21 client: %s\n", strerror(error));
            goto done;
        }
        usleep(250000);
    }
    if (asprintf(&offer,
             "{\"owningDevice\":{\"os\":\"android\",\"appVersion\":\"1.4.7\",\"deviceName\":\"Z21 Emulator\",\"deviceType\":\"OpenWRT\","
             "\"request\":\"device_information_request\",\"buildNumber\":6076,\"apiVersion\":1},\"fileName\":\"%s\","
             "\"request\":\"file_transfer_info\",\"fileSize\":%ld}\n",
             zip_name, filesize) < 0) {
        fprintf(stderr, "can't allocate Z21 transfer offer\n");
        goto done;
    }
    v_printf(cs2toz21_config.verbose, "send TCP\n%s", offer);
    if (send_all(st, offer, strlen(offer)) != EXIT_SUCCESS)
        goto done;

    v_printf(cs2toz21_config.verbose, "Waiting for <install> from client\n");
    b = 0;
    while (b < 7) {
        n = recv(st, buffer + b, sizeof buffer - b, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            fprintf(stderr, "error receiving install response: %s\n",
                    n == 0 ? "connection closed" : strerror(errno));
            goto done;
        }
        b += (size_t)n;
    }
    if (memcmp(buffer, "install", 7) != 0) {
        fprintf(stderr, "Z21 client did not accept %s\n", zip_name);
        goto done;
    }
    while ((b = fread(buffer, 1, sizeof buffer, fp)) > 0) {
        if (send_all(st, buffer, b) != EXIT_SUCCESS)
            goto done;
    }
    if (ferror(fp)) {
        fprintf(stderr, "error reading Z21 data file: %s\n", strerror(errno));
        goto done;
    }
    if (shutdown(st, SHUT_WR) != 0) {
        fprintf(stderr, "error finishing Z21 data transfer: %s\n", strerror(errno));
        goto done;
    }
    v_printf(cs2toz21_config.verbose, "data send complete\n");
    result = EXIT_SUCCESS;
done:
    free(offer);
    if (st >= 0)
        close(st);
    return result;
}

static void *transfer_worker(void *arg) {
    (void)arg;
    for (;;) {
        struct transfer *item;
        pthread_mutex_lock(&transfer_lock);
        while (!transfer_head)
            pthread_cond_wait(&transfer_ready, &transfer_lock);
        item = transfer_head;
        transfer_head = item->next;
        if (!transfer_head)
            transfer_tail = NULL;
        pthread_mutex_unlock(&transfer_lock);
        int success = send_tcp_data(&item->client, item->file, item->name) == EXIT_SUCCESS;
        int wake = 0;
        pthread_mutex_lock(&transfer_lock);
        if (success) {
            struct known_uid_t *entry, *next, *sent;
            HASH_ITER(hh, item->uids, entry, next) {
                HASH_DEL(item->uids, entry);
                HASH_FIND(hh, item->known_client->sent_uids, &entry->uid, sizeof entry->uid, sent);
                if (sent) {
                    if (sent->generation < entry->generation)
                        sent->generation = entry->generation;
                    free(entry);
                } else {
                    HASH_ADD(hh, item->known_client->sent_uids, uid, sizeof entry->uid, entry);
                }
            }
            if (item->full)
                item->known_client->full_sent = 1;
            item->known_client->checked_revision = item->revision;
        }
        wake = item->known_client->dirty;
        item->known_client->in_flight = 0;
        pthread_mutex_unlock(&transfer_lock);
        if (wake) {
            ssize_t written;
            do {
                written = write(transfer_pipe[1], "x", 1);
            } while (written < 0 && errno == EINTR);
            if (written < 0 && errno != EAGAIN)
                fprintf(stderr, "can't notify Z21 transfer completion: %s\n", strerror(errno));
        }
        free_uids(&item->uids);
        fclose(item->file);
        free(item);
    }
    return NULL;
}

static int queue_transfer(const struct sockaddr_in *client, const char *name,
                          struct known_client *known, struct known_uid_t *uids, int full) {
    char path[128];
    struct transfer *item = calloc(1, sizeof *item);
    if (!item) {
        fprintf(stderr, "can't allocate Z21 transfer: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    snprintf(path, sizeof path, "/tmp/%s", name);
    item->file = fopen(path, "rb");
    if (!item->file) {
        fprintf(stderr, "can't open Z21 data %s: %s\n", path, strerror(errno));
        free(item);
        return EXIT_FAILURE;
    }
    item->client = *client;
    item->name = name;
    item->known_client = known;
    item->uids = uids;
    item->full = full;
    item->revision = known->pending_revision;
    pthread_mutex_lock(&transfer_lock);
    if (transfer_tail)
        transfer_tail->next = item;
    else
        transfer_head = item;
    transfer_tail = item;
    pthread_cond_signal(&transfer_ready);
    pthread_mutex_unlock(&transfer_lock);
    return EXIT_SUCCESS;
}

static int remember_current_uids(void) {
    struct known_uid_t *new_uids = NULL, *e, *old;
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    int next;
    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
        return EXIT_FAILURE;
    while ((next = config_loco_iter_next(&iter, &l)) > 0) {
        if (!l->uid)
            continue;
        HASH_FIND(hh, new_uids, &l->uid, sizeof l->uid, e);
        if (e)
            continue;
        e = calloc(1, sizeof *e);
        if (!e) {
            fprintf(stderr, "can't record locomotive UID: %s\n", strerror(errno));
            next = -1;
            break;
        }
        e->uid = l->uid;
        HASH_FIND(hh, known_uids, &l->uid, sizeof l->uid, old);
        /* Re-added UIDs need a new generation even if a client saw them before. */
        e->generation = old ? old->generation : ++next_uid_generation;
        HASH_ADD(hh, new_uids, uid, sizeof e->uid, e);
    }
    config_loco_iter_close(&iter);
    if (next < 0) {
        free_uids(&new_uids);
        return EXIT_FAILURE;
    }
    free_uids(&known_uids);
    known_uids = new_uids;
    uid_revision++;
    return EXIT_SUCCESS;
}

/*
 * Create the export directory hierarchy below basedir using the
 * given UUID string. Returns the full path of the leaf directory
 * or NULL on error.
 */
static char *cs2_create_directory(char *basedir, char *uuidtext) {
    struct stat st;
    char *dir;

    memset(&st, 0, sizeof st);
    if (stat(basedir, &st)) {
        fprintf(stderr, "%s: basedir \'%s\' doesn't exist\n", __func__, basedir);
        return NULL;
    }

    memset(&st, 0, sizeof st);
    asprintf(&dir, "%s/export", basedir);
    if (stat(dir, &st) == -1) {
        if (mkdir(dir, 0775)) {
            fprintf(stderr, "%s: can't create %s\n", __func__, dir);
            free(dir);
            return NULL;
        }
    }
    free(dir);

    asprintf(&dir, "%s/export/%s", basedir, uuidtext);
    if (mkdir(dir, 0775)) {
        fprintf(stderr, "%s: can't create %s\n", __func__, dir);
        free(dir);
        return NULL;
    }
    return dir;
}

/*
 * Copy the contents of the file src to dst using a simple
 * buffered read/write loop. Returns EXIT_SUCCESS on success.
 */
static int copy_file(char *src, char *dst) {
    char c[4096];
    FILE *fd_in, *fd_out;

    fd_in = fopen(src, "r");
    if (!fd_in) {
        fprintf(stderr, "%s: can't fopen %s\n", __func__, src);
        return EXIT_FAILURE;
    }

    fd_out = fopen(dst, "w");
    if (!fd_out) {
        fprintf(stderr, "%s: can't fopen %s\n", __func__, dst);
        fclose(fd_in);
        return EXIT_FAILURE;
    }

    while (!feof(fd_in)) {
        size_t bytes = fread(c, 1, sizeof c, fd_in);
        if (bytes) {
            fwrite(c, 1, bytes, fd_out);
        }
    }

    fclose(fd_in);
    fclose(fd_out);
    return EXIT_SUCCESS;
}

/*
 * Update the update_history table in the Z21 SQLite database
 * with the current timestamp and fixed version information.
 */
static int sql_update_history(sqlite3 *db) {
    int ret;
    char *err_msg;
    char *time_st;
    time_t t = time(NULL);
    struct tm tm = *localtime(&t);

    char *sql = "DELETE FROM update_history;";
    SQL_EXEC(sql);
    asprintf(&time_st, "INSERT INTO update_history VALUES(1, \'ios\', \'%02d.%02d.%02d, %02d:%02d:%02d Mitteleuropäische Normalzeit\', \'1.4.7\', 1000, 100);",
             tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    SQL_EXEC(time_st);
    free(time_st);
    sql = "PRAGMA user_version = 15";
    SQL_EXEC(sql);
    return EXIT_SUCCESS;
}

/* internal helper: insert one loco and its functions */
static int sql_insert_one_loco(sqlite3 *db, char *z21_dir, char *ip_s,
                           const struct loco_data_t *l, int vehicle_index, int *func_index_ptr) {
    char *err_msg;
    int button, n, ret;
    char *sql;
    const char *z21_fstring;
    uuid_t uuid;
    char uuidtext[UUIDTEXTSIZE];
    char *picture;
    char *loco_icon_s, *loco_icon_d;
    uint16_t loco_address;

    uuid_generate(uuid);
    uuid_unparse_upper(uuid, uuidtext);
    asprintf(&picture, "%s.png", uuidtext);
    asprintf(&loco_icon_d, "%s/%s", z21_dir, picture);

    asprintf(&loco_icon_s, "%s/icons/%s.png", cs2toz21_config.config_dir, l->icon ? l->icon : "leeres Gleis");
    if (copy_file(loco_icon_s, loco_icon_d) == EXIT_FAILURE) {
        free(loco_icon_s);
        asprintf(&loco_icon_s, "%s/icons/leeres Gleis.png", cs2toz21_config.config_dir);
        copy_file(loco_icon_s, loco_icon_d);
    }

    loco_address = loco_address_mapping(l->uid);
    sql = sqlite3_mprintf("INSERT INTO vehicles VALUES(%d, '%q', '%q', 0, %d, %d, 1, %d, '', '', 0, '', '', '', '', '', '', '', '', '', '', '', "
                   "0, '', 0, '%s', 0, 0, 0, 786, 0, 0, 1024, '', 0, 0);",
             vehicle_index, l->name, picture, l->tmax, loco_address, vehicle_index - 1, ip_s);
    if (!sql) {
        fprintf(stderr, "can't allocate locomotive SQL statement\n");
        free(loco_icon_s);
        free(loco_icon_d);
        free(picture);
        return EXIT_FAILURE;
    }
    SQL_EXEC(sql);
    sqlite3_free(sql);
    free(loco_icon_s);
    free(loco_icon_d);
    free(picture);
    for (n = 0; n < 32; n++) {
        if (l->function[n].type) {
            z21_fstring = config_function_image(l->function[n].type);
            button = l->function[n].duration ? 2 : 0;
            asprintf(&sql, "INSERT INTO functions VALUES( %d, %d, %d, '', %d.0, %d, \"%s\", %d, %d, %d);",
                     *func_index_ptr, vehicle_index, button, l->function[n].duration, n, z21_fstring, n, 1, 0);
            SQL_EXEC(sql);
            free(sql);
            (*func_index_ptr)++;
        }
    }
    return EXIT_SUCCESS;
}

static int sql_insert_locos(sqlite3 *db, char *z21_dir, char *ip_s,
                            int only_new, struct known_uid_t *selected) {
    int next, veh_idx = 1, func_idx = 1;
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
        return EXIT_FAILURE;
    while ((next = config_loco_iter_next(&iter, &l)) > 0) {
        if (l->uid == 0)
            continue;
        if (only_new) {
            struct known_uid_t *entry;
            HASH_FIND(hh, selected, &l->uid, sizeof l->uid, entry);
            if (!entry)
                continue;
        }
        if (sql_insert_one_loco(db, z21_dir, ip_s, l, veh_idx, &func_idx) != EXIT_SUCCESS) {
            next = -1;
            break;
        }
        veh_idx++;
    }
    config_loco_iter_close(&iter);
    return next < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}

static int cs2toz21_build_package(int only_new, struct known_uid_t *selected) {
    int ret;
    sqlite3 *db;
    FILE *fp;
    char *z21_dir, *sql_file, *systemcmd;
    uuid_t local_uuid;
    char local_uuidtext[UUIDTEXTSIZE];

    uuid_generate(local_uuid);
    uuid_unparse_upper(local_uuid, local_uuidtext);
    z21_dir = cs2_create_directory("/tmp", local_uuidtext);
    if (!z21_dir) {
        fprintf(stderr, "problems creating export directory\n");
        return EXIT_FAILURE;
    }

    asprintf(&sql_file, "%s/Loco.sqlite", z21_dir);
    fp = fopen(sql_file, "w");
    if (!fp) {
        fprintf(stderr, "Cannot open empty Z21 database file for writing: %s\n", sql_file);
        free(z21_dir);
        return EXIT_FAILURE;
    }
    if (fwrite(Empty_Z21_sqlite, 1, sizeof Empty_Z21_sqlite, fp) != sizeof Empty_Z21_sqlite) {
        fprintf(stderr, "Cannot write Z21 empty database file: %s\n", sql_file);
        fclose(fp);
        free(z21_dir);
        return EXIT_FAILURE;
    }
    fclose(fp);

    ret = sqlite3_open(sql_file, &db);
    if (ret != SQLITE_OK) {
        fprintf(stderr, "Cannot open database: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        free(sql_file);
        free(z21_dir);
        return EXIT_FAILURE;
    }
    if (sql_update_history(db) != EXIT_SUCCESS ||
        sql_insert_locos(db, z21_dir, cs2toz21_config.ip_address, only_new, selected) != EXIT_SUCCESS) {
        sqlite3_close(db);
        free(sql_file);
        free(z21_dir);
        return EXIT_FAILURE;
    }
    sqlite3_close(db);
    free(sql_file);

    const char *zip_name = only_new ? "Data.z21loco" : "Data.z21";
    if (asprintf(&systemcmd, "cd /tmp && minizip -i -o %s.tmp export/%s/*", zip_name, local_uuidtext) < 0) {
        fprintf(stderr, "can't allocate Z21 packaging command\n");
        free(z21_dir);
        return EXIT_FAILURE;
    }
    v_printf(cs2toz21_config.verbose, "Zipping %s\n", systemcmd);
    ret = system(systemcmd);
    free(systemcmd);
    if (asprintf(&systemcmd, "rm -rf /tmp/export/%s", local_uuidtext) >= 0) {
        int cleanup = system(systemcmd);
        if (cleanup == -1 || !WIFEXITED(cleanup) || WEXITSTATUS(cleanup) != 0)
            fprintf(stderr, "can't clean Z21 export directory %s\n", z21_dir);
        free(systemcmd);
    } else {
        fprintf(stderr, "can't allocate Z21 cleanup command\n");
    }
    free(z21_dir);
    if (ret == -1 || !WIFEXITED(ret) || WEXITSTATUS(ret) != 0) {
        fprintf(stderr, "failed to create %s\n", zip_name);
        return EXIT_FAILURE;
    }
    char tmp_path[128], final_path[128];
    snprintf(tmp_path, sizeof tmp_path, "/tmp/%s.tmp", zip_name);
    snprintf(final_path, sizeof final_path, "/tmp/%s", zip_name);
    if (rename(tmp_path, final_path) != 0) {
        fprintf(stderr, "can't publish %s: %s\n", final_path, strerror(errno));
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

void cs2toz21_sync_client(struct sockaddr_in *client_addr, int reconnected) {
    struct known_client *client;
    struct known_uid_t *entry, *next, *sent, *copy, *selected = NULL;
    int full;

    pthread_mutex_lock(&transfer_lock);
    HASH_FIND(hh, known_clients, &client_addr->sin_addr.s_addr,
              sizeof client_addr->sin_addr.s_addr, client);
    if (!client) {
        client = calloc(1, sizeof *client);
        if (!client) {
            fprintf(stderr, "can't record Z21 client: %s\n", strerror(errno));
            pthread_mutex_unlock(&transfer_lock);
            return;
        }
        client->ip = client_addr->sin_addr.s_addr;
        HASH_ADD(hh, known_clients, ip, sizeof client->ip, client);
    }
    if (client->in_flight) {
        if (reconnected || client->pending_revision != uid_revision)
            client->dirty = 1;
        pthread_mutex_unlock(&transfer_lock);
        return;
    }
    full = !client->full_sent;
    if (!full && client->checked_revision == uid_revision) {
        pthread_mutex_unlock(&transfer_lock);
        return;
    }
    client->dirty = 0;
    HASH_ITER(hh, known_uids, entry, next) {
        HASH_FIND(hh, client->sent_uids, &entry->uid, sizeof entry->uid, sent);
        if (!full && sent && sent->generation == entry->generation)
            continue;
        copy = malloc(sizeof *copy);
        if (!copy) {
            fprintf(stderr, "can't record Z21 transfer UID: %s\n", strerror(errno));
            free_uids(&selected);
            pthread_mutex_unlock(&transfer_lock);
            return;
        }
        copy->uid = entry->uid;
        copy->generation = entry->generation;
        HASH_ADD(hh, selected, uid, sizeof copy->uid, copy);
    }
    if (!full && !selected) {
        client->checked_revision = uid_revision;
        pthread_mutex_unlock(&transfer_lock);
        return;
    }
    client->in_flight = 1;
    client->pending_revision = uid_revision;
    pthread_mutex_unlock(&transfer_lock);

    if ((!full && cs2toz21_build_package(1, selected) != EXIT_SUCCESS) ||
        queue_transfer(client_addr, full ? "Data.z21" : "Data.z21loco",
                       client, selected, full) != EXIT_SUCCESS) {
        fprintf(stderr, "can't queue Z21 configuration for %s\n",
                inet_ntoa(client_addr->sin_addr));
        free_uids(&selected);
        pthread_mutex_lock(&transfer_lock);
        client->in_flight = 0;
        pthread_mutex_unlock(&transfer_lock);
    }
}

static void sync_active_clients(void) {
    struct subscriber_t *sub, *tmp;
    pthread_mutex_lock(&lock);
    HASH_ITER(hh, subscriber, sub, tmp)
        cs2toz21_sync_client(&sub->client_addr, 0);
    pthread_mutex_unlock(&lock);
}

int cs2toz21_transfer_fd(void) {
    return transfer_pipe[0];
}

int cs2toz21_process_transfers(void) {
    char buffer[128];
    ssize_t count;
    do {
        count = read(transfer_pipe[0], buffer, sizeof buffer);
    } while (count > 0 || (count < 0 && errno == EINTR));
    if (count < 0 && errno != EAGAIN) {
        fprintf(stderr, "can't read Z21 transfer notification: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    sync_active_clients();
    return EXIT_SUCCESS;
}

static int reload_locos(char *source) {
    int count;

    if (read_loco_data(source, CONFIG_FILE) != EXIT_SUCCESS) {
        fprintf(stderr, "can't reload locomotive configuration\n");
        return EXIT_FAILURE;
    }
    count = config_loco_count();
    if (count < 0)
        return EXIT_FAILURE;
    z21_data.loco_number = count;
    if (cs2toz21_build_package(0, NULL) != EXIT_SUCCESS ||
        remember_current_uids() != EXIT_SUCCESS) {
        fprintf(stderr, "can't update Z21 locomotive packages\n");
        return EXIT_FAILURE;
    }
    sync_active_clients();
    return EXIT_SUCCESS;
}

int cs2toz21_watch_directory(const char *directory) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "inotify_init failed: %s\n", strerror(errno));
        return -1;
    }
    if (inotify_add_watch(fd, directory, IN_CLOSE_WRITE | IN_MOVED_TO |
                          IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        fprintf(stderr, "can't watch %s: %s\n", directory, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int cs2toz21_process_file_events(int fd, const char *loco_file,
                                 const char *magnet_file) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    int len, i, reload_loco = 0, reload_magnet = 0;
    while ((len = read(fd, buf, sizeof buf)) > 0) {
        for (i = 0; i < len;) {
            struct inotify_event *event = (struct inotify_event *)&buf[i];
            if (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) {
                fprintf(stderr, "configuration directory watch was removed\n");
                return EXIT_FAILURE;
            }
            if (event->mask & IN_Q_OVERFLOW) {
                fprintf(stderr, "configuration watch overflow; reloading files\n");
                reload_loco = reload_magnet = 1;
            } else if (event->len && (event->mask & (IN_CLOSE_WRITE | IN_MOVED_TO))) {
                if (strcmp(event->name, loco_name) == 0)
                    reload_loco = 1;
                if (strcmp(event->name, magnet_name) == 0)
                    reload_magnet = 1;
            }
            i += sizeof *event + event->len;
        }
    }
    if (len < 0 && errno != EAGAIN) {
        fprintf(stderr, "can't read configuration watch: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    if (reload_loco && loco_file &&
        reload_locos((char *)loco_file) != EXIT_SUCCESS)
        fprintf(stderr, "locomotive configuration update failed\n");
    if (reload_magnet) {
        if (read_magnet_data((char *)magnet_file, CONFIG_FILE) != EXIT_SUCCESS) {
            fprintf(stderr, "magnet configuration update failed\n");
        } else {
            int count = config_magnet_count();
            if (count < 0)
                return EXIT_FAILURE;
            z21_data.magnet_number = count;
        }
    }
    return EXIT_SUCCESS;
}

int cs2toz21_initialize(void) {
    pthread_t thread;
    int err;
    if (cs2toz21_build_package(0, NULL) != EXIT_SUCCESS ||
        remember_current_uids() != EXIT_SUCCESS)
        return EXIT_FAILURE;
    if (pipe2(transfer_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        fprintf(stderr, "can't create Z21 transfer notification pipe: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    err = pthread_create(&thread, NULL, transfer_worker, NULL);
    if (err) {
        fprintf(stderr, "can't start Z21 transfer worker: %s\n", strerror(err));
        close(transfer_pipe[0]);
        close(transfer_pipe[1]);
        transfer_pipe[0] = transfer_pipe[1] = -1;
        return EXIT_FAILURE;
    }
    pthread_detach(thread);
    return EXIT_SUCCESS;
}

void cs2toz21_set_config(const struct z21_config_data_t *cfg) {
    cs2toz21_config = *cfg;
}
