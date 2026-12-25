#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config-db.h"
#include "Empty_Z21_sqlite.h"
#include "fmapping.h"
#include "loco-address.h"

struct magnet_config {
    unsigned int id;
    unsigned int decoder;
    UT_hash_handle hh;
};

static sqlite3 *database;
static struct magnet_config *magnet_configs;

static int report_error(const char *operation) {
    fprintf(stderr, "configuration database %s: %s\n", operation,
            database ? sqlite3_errmsg(database) : "not initialized");
    return EXIT_FAILURE;
}

static int exec_sql(const char *sql) {
    char *message = NULL;
    if (sqlite3_exec(database, sql, NULL, NULL, &message) != SQLITE_OK) {
        fprintf(stderr, "configuration database: %s\n",
                message ? message : sqlite3_errmsg(database));
        sqlite3_free(message);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static void close_database(void) {
    if (database) {
        int rc = sqlite3_close(database);
        if (rc != SQLITE_OK)
            report_error("close");
        else
            database = NULL;
    }
}

/* The template alone is written temporarily; imported configuration stays in RAM. */
int config_db_init(void) {
    char path[] = "/tmp/z21-schema-XXXXXX";
    sqlite3 *template = NULL;
    sqlite3_backup *backup = NULL;
    FILE *file = NULL;
    int fd = -1, created = 0, rc, result = EXIT_FAILURE;

    if (database)
        return EXIT_SUCCESS;
    if (sqlite3_open(":memory:", &database) != SQLITE_OK) {
        report_error("open");
        goto cleanup;
    }
    fd = mkstemp(path);
    if (fd >= 0)
        created = 1;
    if (fd < 0 || !(file = fdopen(fd, "wb"))) {
        fprintf(stderr, "can't create Z21 schema template: %s\n", strerror(errno));
        goto cleanup;
    }
    fd = -1;
    if (fwrite(Empty_Z21_sqlite, 1, sizeof Empty_Z21_sqlite, file) != sizeof Empty_Z21_sqlite) {
        fprintf(stderr, "can't write Z21 schema template: %s\n", strerror(errno));
        goto cleanup;
    }
    rc = fclose(file);
    file = NULL;
    if (rc != 0) {
        fprintf(stderr, "can't close Z21 schema template: %s\n", strerror(errno));
        goto cleanup;
    }
    if (sqlite3_open_v2(path, &template, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(stderr, "can't open Z21 schema template: %s\n", sqlite3_errmsg(template));
        goto cleanup;
    }
    backup = sqlite3_backup_init(database, "main", template, "main");
    if (!backup) {
        report_error("initialize schema backup");
        goto cleanup;
    }
    rc = sqlite3_backup_step(backup, -1);
    if (rc != SQLITE_DONE) {
        report_error("copy schema");
        goto cleanup;
    }
    rc = sqlite3_backup_finish(backup);
    backup = NULL;
    if (rc != SQLITE_OK) {
        report_error("finish schema backup");
        goto cleanup;
    }
    result = EXIT_SUCCESS;
cleanup:
    if (backup)
        sqlite3_backup_finish(backup);
    if (template)
        sqlite3_close(template);
    if (file && fclose(file) != 0)
        fprintf(stderr, "can't close Z21 schema template: %s\n", strerror(errno));
    if (fd >= 0)
        close(fd);
    if (created && unlink(path) != 0) {
        fprintf(stderr, "can't remove Z21 schema template %s: %s\n", path, strerror(errno));
        result = EXIT_FAILURE;
    }
    if (result != EXIT_SUCCESS)
        close_database();
    return result;
}

static void free_magnets(struct magnet_config **head) {
    struct magnet_config *m, *next;
    HASH_ITER(hh, *head, m, next) {
        HASH_DEL(*head, m);
        free(m);
    }
}

void config_db_close(void) {
    free_magnets(&magnet_configs);
    close_database();
}

static int prepare(sqlite3_stmt **stmt, const char *sql) {
    if (sqlite3_prepare_v2(database, sql, -1, stmt, NULL) != SQLITE_OK)
        return report_error("prepare");
    return EXIT_SUCCESS;
}

static int bind_text(sqlite3_stmt *stmt, int index, const char *value) {
    return sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT);
}

const char *config_function_image(unsigned int type) {
    return type < sizeof fmapping / sizeof fmapping[0] ? fmapping[type] : "none";
}

int config_db_replace_locos(const struct loco_data_t *locos) {
    sqlite3_stmt *row = NULL, *function = NULL, *exists = NULL;
    const struct loco_data_t *l;
    sqlite3_int64 ordinal = 0, function_id = 0;
    int i, rc, result = EXIT_FAILURE;

    if (config_db_init() != EXIT_SUCCESS || exec_sql("BEGIN") != EXIT_SUCCESS)
        return EXIT_FAILURE;
    if (exec_sql("DELETE FROM functions; DELETE FROM vehicles;") != EXIT_SUCCESS ||
        prepare(&exists, "SELECT 1 FROM vehicles WHERE name=?") != EXIT_SUCCESS ||
        prepare(&row, "INSERT INTO vehicles(id,name,image_name,type,max_speed,address,active,position) "
                      "VALUES(?,?,?,0,?,?,1,?)") != EXIT_SUCCESS ||
        prepare(&function, "INSERT INTO functions(id,vehicle_id,button_type,time,position,"
                           "image_name,function) VALUES(?,?,?,?,?,?,?)") != EXIT_SUCCESS)
        goto cleanup;

    for (l = locos; l; l = l->hh.next) {
        sqlite3_int64 loco_id;
        if (!l->name) {
            fprintf(stderr, "locomotive configuration has no name\n");
            goto cleanup;
        }
        rc = bind_text(exists, 1, l->name);
        if (rc != SQLITE_OK || (rc = sqlite3_step(exists)) != SQLITE_DONE) {
            if (rc == SQLITE_ROW)
                fprintf(stderr, "duplicate locomotive name: %s\n", l->name);
            else
                report_error("check locomotive name");
            goto cleanup;
        }
        if (sqlite3_reset(exists) != SQLITE_OK || sqlite3_clear_bindings(exists) != SQLITE_OK) {
            report_error("reset locomotive name check");
            goto cleanup;
        }
        if (++ordinal > 0x7fffffff) {
            fprintf(stderr, "too many locomotives in configuration\n");
            goto cleanup;
        }
        /* IDs are opaque to the app export; retain the full CS2 UID in their low 32 bits. */
        loco_id = (ordinal << 32) | (sqlite3_int64)l->uid;
        rc = sqlite3_bind_int64(row, 1, loco_id);
        rc |= bind_text(row, 2, l->name);
        rc |= bind_text(row, 3, l->icon);
        rc |= sqlite3_bind_int64(row, 4, l->tmax);
        rc |= sqlite3_bind_int(row, 5, loco_address_mapping(l->uid));
        rc |= sqlite3_bind_int64(row, 6, ordinal - 1);
        if (rc != SQLITE_OK || sqlite3_step(row) != SQLITE_DONE ||
            sqlite3_reset(row) != SQLITE_OK || sqlite3_clear_bindings(row) != SQLITE_OK) {
            report_error("insert locomotive");
            goto cleanup;
        }
        for (i = 0; i < MAX_LOCO_FUNCTIONS; i++) {
            const struct loco_func *f = &l->function[i];
            char duration[32];
            if (!f->type)
                continue;
            snprintf(duration, sizeof duration, "%u.0", (unsigned int)f->duration);
            /* Keep the source function type in the opaque primary key for conversion. */
            function_id++;
            rc = sqlite3_bind_int64(function, 1, (function_id << 8) | f->type);
            rc |= sqlite3_bind_int64(function, 2, loco_id);
            rc |= sqlite3_bind_int(function, 3, f->duration ? 2 : 0);
            rc |= bind_text(function, 4, duration);
            rc |= sqlite3_bind_int(function, 5, i);
            rc |= bind_text(function, 6, config_function_image(f->type));
            rc |= sqlite3_bind_int(function, 7, i);
            if (rc != SQLITE_OK || sqlite3_step(function) != SQLITE_DONE ||
                sqlite3_reset(function) != SQLITE_OK ||
                sqlite3_clear_bindings(function) != SQLITE_OK) {
                report_error("insert locomotive function");
                goto cleanup;
            }
        }
    }
    if (exec_sql("COMMIT") == EXIT_SUCCESS)
        result = EXIT_SUCCESS;
cleanup:
    sqlite3_finalize(exists);
    sqlite3_finalize(row);
    sqlite3_finalize(function);
    if (result != EXIT_SUCCESS)
        exec_sql("ROLLBACK");
    return result;
}

int config_db_replace_magnets(const struct magnet_data_t *magnets) {
    const struct magnet_data_t *m;
    struct magnet_config *staged = NULL, *entry;
    for (m = magnets; m; m = m->hh.next) {
        HASH_FIND_INT(staged, &m->id, entry);
        if (entry) {
            fprintf(stderr, "duplicate magnet id: %u\n", m->id);
            free_magnets(&staged);
            return EXIT_FAILURE;
        }
        entry = malloc(sizeof *entry);
        if (!entry) {
            fprintf(stderr, "can't allocate magnet configuration: %s\n", strerror(errno));
            free_magnets(&staged);
            return EXIT_FAILURE;
        }
        entry->id = m->id;
        entry->decoder = m->decoder_type;
        HASH_ADD_INT(staged, id, entry);
    }
    free_magnets(&magnet_configs);
    magnet_configs = staged;
    return EXIT_SUCCESS;
}

static void clear_iter_loco(struct config_loco_iter *iter) {
    free(iter->loco.name);
    free(iter->loco.type);
    free(iter->loco.icon);
    memset(&iter->loco, 0, sizeof iter->loco);
    memset(&iter->mfx, 0, sizeof iter->mfx);
}

int config_loco_iter_open(struct config_loco_iter *iter) {
    memset(iter, 0, sizeof *iter);
    if (config_db_init() != EXIT_SUCCESS ||
        prepare(&iter->rows, "SELECT id,name,image_name,max_speed FROM vehicles ORDER BY position") != EXIT_SUCCESS ||
        prepare(&iter->functions, "SELECT position,id,time FROM functions "
                "WHERE vehicle_id=? ORDER BY position") != EXIT_SUCCESS) {
        config_loco_iter_close(iter);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static int copy_column(sqlite3_stmt *stmt, int index, char **dest) {
    const unsigned char *text = sqlite3_column_text(stmt, index);
    *dest = NULL;
    if (sqlite3_column_type(stmt, index) == SQLITE_NULL)
        return EXIT_SUCCESS;
    if (!text || !(*dest = strdup((const char *)text))) {
        fprintf(stderr, "can't allocate configuration text\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int config_loco_iter_next(struct config_loco_iter *iter, const struct loco_data_t **loco) {
    int rc;
    sqlite3_int64 rowid;
    clear_iter_loco(iter);
    *loco = NULL;
    rc = sqlite3_step(iter->rows);
    if (rc == SQLITE_DONE)
        return 0;
    if (rc != SQLITE_ROW) {
        report_error("read locomotive");
        return -1;
    }
    rowid = sqlite3_column_int64(iter->rows, 0);
    iter->loco.uid = (uint32_t)rowid;
    if (copy_column(iter->rows, 1, &iter->loco.name) != EXIT_SUCCESS ||
        copy_column(iter->rows, 2, &iter->loco.icon) != EXIT_SUCCESS)
        return -1;
    iter->loco.tmax = sqlite3_column_int64(iter->rows, 3);
    iter->loco.mfxAdr = &iter->mfx;
    if (sqlite3_bind_int64(iter->functions, 1, rowid) != SQLITE_OK) {
        report_error("bind locomotive functions");
        return -1;
    }
    while ((rc = sqlite3_step(iter->functions)) == SQLITE_ROW) {
        int n = sqlite3_column_int(iter->functions, 0);
        struct loco_func *f;
        if (n < 0 || n >= MAX_LOCO_FUNCTIONS) {
            fprintf(stderr, "invalid function index in configuration database\n");
            return -1;
        }
        f = &iter->loco.function[n];
        f->number = n;
        f->type = sqlite3_column_int64(iter->functions, 1) & 0xff;
        f->duration = sqlite3_column_int(iter->functions, 2);
    }
    if (rc != SQLITE_DONE || sqlite3_reset(iter->functions) != SQLITE_OK ||
        sqlite3_clear_bindings(iter->functions) != SQLITE_OK) {
        report_error("read locomotive functions");
        return -1;
    }
    *loco = &iter->loco;
    return 1;
}

void config_loco_iter_close(struct config_loco_iter *iter) {
    sqlite3_finalize(iter->rows);
    sqlite3_finalize(iter->functions);
    clear_iter_loco(iter);
    iter->rows = iter->functions = NULL;
}

int config_loco_count(void) {
    sqlite3_stmt *stmt = NULL;
    int count = -1;
    if (config_db_init() != EXIT_SUCCESS ||
        prepare(&stmt, "SELECT count(*) FROM vehicles") != EXIT_SUCCESS)
        return -1;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    else
        report_error("count");
    sqlite3_finalize(stmt);
    return count;
}

int config_magnet_count(void) {
    return HASH_COUNT(magnet_configs);
}

int config_magnet_decoder(unsigned int id, unsigned int *decoder) {
    struct magnet_config *entry;
    HASH_FIND_INT(magnet_configs, &id, entry);
    if (!entry)
        return 0;
    *decoder = entry->decoder;
    return 1;
}

static int delete_by_name(const char *condition, const char *name) {
    sqlite3_stmt *stmt = NULL;
    char *sql = NULL;
    int result = EXIT_FAILURE;
    if (config_db_init() != EXIT_SUCCESS || exec_sql("BEGIN") != EXIT_SUCCESS)
        return EXIT_FAILURE;
    sql = sqlite3_mprintf("DELETE FROM functions WHERE vehicle_id IN "
                          "(SELECT id FROM vehicles WHERE %s)", condition);
    if (!sql || prepare(&stmt, sql) != EXIT_SUCCESS)
        goto cleanup;
    sqlite3_free(sql);
    sql = NULL;
    if (bind_text(stmt, 1, name) != SQLITE_OK || sqlite3_step(stmt) != SQLITE_DONE) {
        report_error("delete locomotive functions");
        goto cleanup;
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    sql = sqlite3_mprintf("DELETE FROM vehicles WHERE %s", condition);
    if (!sql || prepare(&stmt, sql) != EXIT_SUCCESS)
        goto cleanup;
    if (bind_text(stmt, 1, name) != SQLITE_OK || sqlite3_step(stmt) != SQLITE_DONE) {
        report_error("delete locomotive");
        goto cleanup;
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (exec_sql("COMMIT") == EXIT_SUCCESS)
        result = EXIT_SUCCESS;
cleanup:
    if (!sql)
        fprintf(stderr, "can't allocate locomotive deletion statement\n");
    sqlite3_free(sql);
    sqlite3_finalize(stmt);
    if (result != EXIT_SUCCESS)
        exec_sql("ROLLBACK");
    return result;
}

int config_delete_loco(const char *name) {
    return delete_by_name("name=?", name);
}

int config_shrink_locos(const char *name) {
    return delete_by_name("length(name)=0 OR substr(?,1,length(name))!=name", name);
}
