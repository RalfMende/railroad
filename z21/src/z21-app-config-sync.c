/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

/*
 * Z21 app configuration export and synchronization.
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

#include "z21-app-config-sync.h"
#include "net.h"
#include "read-cs2-config.h"
#include "z21-clients.h"
#include "utils.h"
#include "z21.h"
#include "Empty_Z21_sqlite.h"

#define Z21PORT 5728

#define UUIDTEXTSIZE (sizeof(uuid_t) * 2) + 5

/* module-local copy of the config */
static struct z21_config_data_t z21_app_config;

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
static uint64_t uid_revision;

struct transfer {
    struct sockaddr_in client;
    FILE *file;
    const char *name;
    uint64_t revision;
    struct transfer *next;
};

static pthread_mutex_t transfer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t transfer_ready = PTHREAD_COND_INITIALIZER;
static struct transfer *transfer_head, *transfer_tail;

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
    v_printf(z21_app_config.verbose, "Filesize %ld \n", filesize);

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
    v_printf(z21_app_config.verbose, "send TCP\n%s", offer);
    if (send_all(st, offer, strlen(offer)) != EXIT_SUCCESS)
        goto done;

    v_printf(z21_app_config.verbose, "Waiting for <install> from client\n");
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
    v_printf(z21_app_config.verbose, "data send complete\n");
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
        subscriber_finish_sync(item->client.sin_addr.s_addr, item->revision, success);
        if (fclose(item->file) != 0)
            fprintf(stderr, "can't close Z21 transfer file: %s\n", strerror(errno));
        free(item);
    }
    return NULL;
}

static int queue_transfer(const struct sockaddr_in *client, const char *name,
                          uint64_t revision) {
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
    item->revision = revision;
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
    if (uid_revision == UINT64_MAX) {
        fprintf(stderr, "Z21 configuration revision overflow\n");
        return EXIT_FAILURE;
    }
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
        e->generation = old ? old->generation : uid_revision + 1;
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
    const char *icons_dir = z21_app_config.icons_dir ?
                            z21_app_config.icons_dir : z21_app_config.config_dir;
    const char *icons_suffix = z21_app_config.icons_dir ? "" : "/icons";
    uint16_t loco_address;

    uuid_generate(uuid);
    uuid_unparse_upper(uuid, uuidtext);
    asprintf(&picture, "%s.png", uuidtext);
    asprintf(&loco_icon_d, "%s/%s", z21_dir, picture);

    if (asprintf(&loco_icon_s, "%s%s/%s.png", icons_dir, icons_suffix,
                 l->icon ? l->icon : "leeres Gleis") < 0) {
        fprintf(stderr, "can't allocate locomotive image path: %s\n", strerror(errno));
        free(loco_icon_d);
        free(picture);
        return EXIT_FAILURE;
    }
    if (copy_file(loco_icon_s, loco_icon_d) == EXIT_FAILURE) {
        free(loco_icon_s);
        if (asprintf(&loco_icon_s, "%s%s/leeres Gleis.png", icons_dir, icons_suffix) < 0) {
            fprintf(stderr, "can't allocate default locomotive image path: %s\n", strerror(errno));
            free(loco_icon_d);
            free(picture);
            return EXIT_FAILURE;
        }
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
                            uint64_t since_revision) {
    int next, veh_idx = 1, func_idx = 1;
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
        return EXIT_FAILURE;
    while ((next = config_loco_iter_next(&iter, &l)) > 0) {
        if (l->uid == 0)
            continue;
        if (since_revision) {
            struct known_uid_t *entry;
            HASH_FIND(hh, known_uids, &l->uid, sizeof l->uid, entry);
            if (!entry || entry->generation <= since_revision)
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

static int z21_app_build_package(uint64_t since_revision) {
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
        sql_insert_locos(db, z21_dir, z21_app_config.ip_address, since_revision) != EXIT_SUCCESS) {
        sqlite3_close(db);
        free(sql_file);
        free(z21_dir);
        return EXIT_FAILURE;
    }
    sqlite3_close(db);
    free(sql_file);

    const char *zip_name = since_revision ? "Data.z21loco" : "Data.z21";
    if (asprintf(&systemcmd, "cd /tmp && minizip -i -o %s.tmp export/%s/*", zip_name, local_uuidtext) < 0) {
        fprintf(stderr, "can't allocate Z21 packaging command\n");
        free(z21_dir);
        return EXIT_FAILURE;
    }
    v_printf(z21_app_config.verbose, "Zipping %s\n", systemcmd);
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

void z21_app_config_sync_client(uint32_t ip) {
    struct sockaddr_in client = {0};
    struct known_uid_t *entry, *next;
    uint64_t previous, revision = uid_revision;
    int has_new = 0;

    if (!subscriber_begin_sync(ip, revision, &previous))
        return;
    if (previous) {
        HASH_ITER(hh, known_uids, entry, next) {
            if (entry->generation > previous) {
                has_new = 1;
                break;
            }
        }
        if (!has_new) {
            subscriber_finish_sync(ip, revision, 1);
            return;
        }
    }
    client.sin_family = AF_INET;
    client.sin_addr.s_addr = ip;
    if ((previous && z21_app_build_package(previous) != EXIT_SUCCESS) ||
        queue_transfer(&client, previous ? "Data.z21loco" : "Data.z21", revision) != EXIT_SUCCESS) {
        fprintf(stderr, "can't queue Z21 configuration for %s\n",
                inet_ntoa(client.sin_addr));
        subscriber_finish_sync(ip, revision, 0);
    }
}

int z21_app_config_sync_update(void) {
    if (z21_app_build_package(0) != EXIT_SUCCESS ||
        remember_current_uids() != EXIT_SUCCESS) {
        fprintf(stderr, "can't update Z21 locomotive packages\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int z21_app_config_sync_initialize(const struct z21_config_data_t *cfg) {
    pthread_t thread;
    int err;
    z21_app_config = *cfg;
    if (z21_app_config_sync_update() != EXIT_SUCCESS)
        return EXIT_FAILURE;
    err = pthread_create(&thread, NULL, transfer_worker, NULL);
    if (err) {
        fprintf(stderr, "can't start Z21 transfer worker: %s\n", strerror(err));
        return EXIT_FAILURE;
    }
    pthread_detach(thread);
    return EXIT_SUCCESS;
}
