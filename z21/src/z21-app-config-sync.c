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
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <uuid/uuid.h>

#include "z21-app-config-sync.h"
#include "net.h"
#include "config-db.h"
#include "z21-clients.h"
#include "utils.h"
#include "z21.h"

#define Z21PORT 5728

#define UUIDTEXTSIZE (sizeof(uuid_t) * 2) + 5

/* module-local copy of the config */
static struct z21_config_data_t z21_app_config;

/* locomotive list revision contained in the last full package */
static uint64_t package_revision;

struct transfer {
    struct sockaddr_in client;
    FILE *file;
    const char *name;
    uint64_t revision;
};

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

static enum sync_result send_tcp_data(struct sockaddr_in *client_sa, FILE *fp, const char *zip_name) {
    int n, st = -1, attempt;
    enum sync_result result = SYNC_FAILED;
    size_t b;
    struct sockaddr_in server_sa;
    char *offer = NULL;
    char buffer[1024];
    long filesize;
    struct timeval timeout = { 5, 0 };
    /* the user has to confirm the import in the app */
    struct timeval answer_timeout = { 60, 0 };

    if (fseek(fp, 0, SEEK_END) || (filesize = ftell(fp)) < 0 || fseek(fp, 0, SEEK_SET)) {
        fprintf(stderr, "can't determine Z21 data size: %s\n", strerror(errno));
        return SYNC_FAILED;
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
        if (setsockopt(st, SOL_SOCKET, SO_RCVTIMEO, &answer_timeout, sizeof answer_timeout) ||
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
            fprintf(stderr, "Z21 client declined %s: %s\n", zip_name,
                    n == 0 ? "connection closed" : strerror(errno));
            result = SYNC_DECLINED;
            goto done;
        }
        b += (size_t)n;
    }
    if (memcmp(buffer, "install", 7) != 0) {
        fprintf(stderr, "Z21 client did not accept %s\n", zip_name);
        result = SYNC_DECLINED;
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
    result = SYNC_DONE;
done:
    free(offer);
    if (st >= 0)
        close(st);
    return result;
}

static void *transfer_worker(void *arg) {
    struct transfer *item = arg;
    enum sync_result result = send_tcp_data(&item->client, item->file, item->name);

    subscriber_finish_sync(item->client.sin_addr.s_addr, item->revision, result);
    if (fclose(item->file) != 0)
        fprintf(stderr, "can't close Z21 transfer file: %s\n", strerror(errno));
    free(item);
    return NULL;
}

/* One thread per transfer: an unanswered offer must not delay other clients. */
static int queue_transfer(const struct sockaddr_in *client, const char *name,
                          uint64_t revision) {
    char path[128];
    pthread_t thread;
    int err;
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
    err = pthread_create(&thread, NULL, transfer_worker, item);
    if (err) {
        fprintf(stderr, "can't start Z21 transfer: %s\n", strerror(err));
        fclose(item->file);
        free(item);
        return EXIT_FAILURE;
    }
    pthread_detach(thread);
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

/* Copies the image of a locomotive into the export directory under a new name. */
static char *copy_loco_image(const char *image, void *context) {
    const char *z21_dir = context;
    uuid_t uuid;
    char uuidtext[UUIDTEXTSIZE];
    char *picture = NULL;
    char *loco_icon_s = NULL, *loco_icon_d = NULL;
    const char *icons_dir = z21_app_config.icons_dir ?
                            z21_app_config.icons_dir : z21_app_config.config_dir;
    const char *icons_suffix = z21_app_config.icons_dir ? "" : "/icons";

    uuid_generate(uuid);
    uuid_unparse_upper(uuid, uuidtext);
    if (asprintf(&picture, "%s.png", uuidtext) < 0) {
        picture = NULL;
        goto error;
    }
    if (asprintf(&loco_icon_d, "%s/%s", z21_dir, picture) < 0) {
        loco_icon_d = NULL;
        goto error;
    }
    if (asprintf(&loco_icon_s, "%s%s/%s.png", icons_dir, icons_suffix,
                 image ? image : "leeres Gleis") < 0) {
        loco_icon_s = NULL;
        goto error;
    }
    if (copy_file(loco_icon_s, loco_icon_d) == EXIT_FAILURE) {
        free(loco_icon_s);
        if (asprintf(&loco_icon_s, "%s%s/leeres Gleis.png", icons_dir, icons_suffix) < 0) {
            loco_icon_s = NULL;
            goto error;
        }
        copy_file(loco_icon_s, loco_icon_d);
    }
    free(loco_icon_s);
    free(loco_icon_d);
    return picture;
error:
    fprintf(stderr, "can't allocate locomotive image path: %s\n", strerror(errno));
    free(loco_icon_s);
    free(loco_icon_d);
    free(picture);
    return NULL;
}

static int z21_app_build_package(uint64_t since_revision) {
    int ret;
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

    if (asprintf(&sql_file, "%s/Loco.sqlite", z21_dir) < 0) {
        fprintf(stderr, "can't allocate Z21 database path\n");
        free(z21_dir);
        return EXIT_FAILURE;
    }
    ret = config_db_export(sql_file, since_revision, z21_app_config.ip_address,
                           copy_loco_image, z21_dir);
    free(sql_file);
    if (ret != EXIT_SUCCESS) {
        free(z21_dir);
        return EXIT_FAILURE;
    }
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
    uint64_t previous, revision = package_revision;

    if (!subscriber_begin_sync(ip, revision, &previous))
        return;
    if (previous) {
        int added = config_db_has_added(previous);
        if (added <= 0) {
            subscriber_finish_sync(ip, revision, added < 0 ? SYNC_FAILED : SYNC_DONE);
            return;
        }
    }
    client.sin_family = AF_INET;
    client.sin_addr.s_addr = ip;
    if ((previous && z21_app_build_package(previous) != EXIT_SUCCESS) ||
        queue_transfer(&client, previous ? "Data.z21loco" : "Data.z21", revision) != EXIT_SUCCESS) {
        fprintf(stderr, "can't queue Z21 configuration for %s\n",
                inet_ntoa(client.sin_addr));
        subscriber_finish_sync(ip, revision, SYNC_FAILED);
    }
}

int z21_app_config_sync_update(void) {
    if (z21_app_build_package(0) != EXIT_SUCCESS) {
        fprintf(stderr, "can't update Z21 locomotive packages\n");
        return EXIT_FAILURE;
    }
    package_revision = config_db_revision();
    return EXIT_SUCCESS;
}

int z21_app_config_sync_initialize(const struct z21_config_data_t *cfg) {
    z21_app_config = *cfg;
    return z21_app_config_sync_update();
}
