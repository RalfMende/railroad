/*
 * The locomotive list, kept in RAM in the database schema of the Z21 app.
 * The app export is a copy of this database.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config-db.h"
#include "Empty_Z21_sqlite.h"
#include "fmapping-cs2-icons.h"
#include "loco-address.h"

/* data missing in the app schema; a backup does not copy temporary tables */
#define CREATE_CS2_TABLE \
    "CREATE TEMP TABLE cs2_vehicle(vehicle_id INTEGER PRIMARY KEY, uid INTEGER NOT NULL, " \
    "protocol INTEGER NOT NULL, added_revision INTEGER NOT NULL)"

/* locomotives of an export; the app can't use UID 0 */
#define EXPORTED_IDS \
    "SELECT vehicle_id FROM temp.cs2_vehicle WHERE uid<>0 AND added_revision>?"

struct previous_loco {
    unsigned int uid;
    char *name;
    sqlite3_int64 added_revision;
    int matched;
};

static sqlite3 *database;
static uint64_t revision;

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

static int prepare(sqlite3_stmt **stmt, const char *sql) {
    if (sqlite3_prepare_v2(database, sql, -1, stmt, NULL) != SQLITE_OK)
        return report_error("prepare");
    return EXIT_SUCCESS;
}

/* Runs a prepared modification and makes the statement reusable. */
static int step_done(sqlite3_stmt *stmt) {
    int result = EXIT_SUCCESS;
    if (sqlite3_step(stmt) != SQLITE_DONE)
        result = report_error("write");
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    return result;
}

static int bind_text(sqlite3_stmt *stmt, int index, const char *value) {
    return sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT);
}

static void close_database(void) {
    if (database) {
        if (sqlite3_close(database) != SQLITE_OK)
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
    result = exec_sql(CREATE_CS2_TABLE);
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

void config_db_close(void) {
    close_database();
}

static const char *function_image(unsigned int type) {
    return type < sizeof cs2_icon_mapping / sizeof cs2_icon_mapping[0] &&
           cs2_icon_mapping[type] ? cs2_icon_mapping[type] : "none";
}

static void free_previous(struct previous_loco *previous, size_t count) {
    while (count)
        free(previous[--count].name);
    free(previous);
}

static int read_previous(struct previous_loco **previous, size_t *count) {
    sqlite3_stmt *stmt = NULL;
    struct previous_loco *list = NULL, *grown;
    size_t used = 0;
    int rc, result = EXIT_FAILURE;

    if (prepare(&stmt, "SELECT c.uid,v.name,c.added_revision FROM vehicles v "
                       "JOIN cs2_vehicle c ON c.vehicle_id=v.id ORDER BY v.id") != EXIT_SUCCESS)
        return EXIT_FAILURE;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        grown = realloc(list, (used + 1) * sizeof *list);
        if (!grown) {
            fprintf(stderr, "can't record previous locomotives: %s\n", strerror(errno));
            goto cleanup;
        }
        list = grown;
        list[used].uid = (unsigned int)sqlite3_column_int64(stmt, 0);
        list[used].added_revision = sqlite3_column_int64(stmt, 2);
        list[used].matched = 0;
        list[used].name = strdup(name ? name : "");
        if (!list[used].name) {
            fprintf(stderr, "can't record previous locomotive: %s\n", strerror(errno));
            goto cleanup;
        }
        used++;
    }
    if (rc != SQLITE_DONE) {
        report_error("read previous locomotives");
        goto cleanup;
    }
    result = EXIT_SUCCESS;
cleanup:
    sqlite3_finalize(stmt);
    if (result != EXIT_SUCCESS) {
        free_previous(list, used);
        list = NULL;
        used = 0;
    }
    *previous = list;
    *count = used;
    return result;
}

/*
 * A locomotive is new if there are more entries with its UID than before.
 * The name decides which of them are the old ones, so a rename is not new.
 */
static void assign_revisions(const struct config_loco *locos, size_t count,
                             struct previous_loco *previous, size_t previous_count,
                             sqlite3_int64 *added) {
    size_t i, j;
    int by_name;

    for (i = 0; i < count; i++)
        added[i] = 0;
    for (by_name = 1; by_name >= 0; by_name--) {
        for (i = 0; i < count; i++) {
            if (added[i])
                continue;
            for (j = 0; j < previous_count; j++) {
                if (previous[j].matched || previous[j].uid != locos[i].uid ||
                    (by_name && strcmp(previous[j].name, locos[i].name) != 0))
                    continue;
                previous[j].matched = 1;
                added[i] = previous[j].added_revision;
                break;
            }
        }
    }
    for (i = 0; i < count; i++) {
        if (!added[i])
            added[i] = (sqlite3_int64)revision + 1;
    }
}

int config_db_replace_locos(const struct config_loco *locos, size_t count) {
    sqlite3_stmt *vehicle = NULL, *cs2 = NULL, *function = NULL;
    struct previous_loco *previous = NULL;
    sqlite3_int64 *added = NULL, function_id = 0;
    size_t i, previous_count = 0;
    int n, rc, result = EXIT_FAILURE;

    if (config_db_init() != EXIT_SUCCESS || exec_sql("BEGIN") != EXIT_SUCCESS)
        return EXIT_FAILURE;
    added = malloc((count ? count : 1) * sizeof *added);
    if (!added) {
        fprintf(stderr, "can't allocate locomotive revisions: %s\n", strerror(errno));
        goto cleanup;
    }
    if (read_previous(&previous, &previous_count) != EXIT_SUCCESS)
        goto cleanup;
    assign_revisions(locos, count, previous, previous_count, added);
    if (exec_sql("DELETE FROM functions; DELETE FROM vehicles; DELETE FROM cs2_vehicle;") != EXIT_SUCCESS ||
        prepare(&vehicle, "INSERT INTO vehicles VALUES(?1,?2,?3,0,?4,?5,1,?1-1,'','',0,'','','','','',"
                          "'','','','','','',0,'',0,'',0,0,0,786,0,0,1024,'',0,0)") != EXIT_SUCCESS ||
        prepare(&cs2, "INSERT INTO cs2_vehicle VALUES(?,?,?,?)") != EXIT_SUCCESS ||
        prepare(&function, "INSERT INTO functions(id,vehicle_id,button_type,time,position,"
                           "image_name,function) VALUES(?1,?2,?3,?4,?5,?6,?5)") != EXIT_SUCCESS)
        goto cleanup;

    for (i = 0; i < count; i++) {
        const struct config_loco *l = &locos[i];
        sqlite3_int64 id = (sqlite3_int64)i + 1;

        rc = sqlite3_bind_int64(vehicle, 1, id);
        rc |= bind_text(vehicle, 2, l->name);
        rc |= bind_text(vehicle, 3, l->image);
        rc |= sqlite3_bind_int64(vehicle, 4, l->max_speed);
        rc |= sqlite3_bind_int(vehicle, 5, loco_address_mapping(l->uid));
        rc |= sqlite3_bind_int64(cs2, 1, id);
        rc |= sqlite3_bind_int64(cs2, 2, l->uid);
        rc |= sqlite3_bind_int(cs2, 3, l->protocol);
        rc |= sqlite3_bind_int64(cs2, 4, added[i]);
        if (rc != SQLITE_OK || step_done(vehicle) != EXIT_SUCCESS || step_done(cs2) != EXIT_SUCCESS) {
            fprintf(stderr, "can't store locomotive %s\n", l->name);
            goto cleanup;
        }
        for (n = 0; n < MAX_LOCO_FUNCTIONS; n++) {
            const struct loco_function *f = &l->function[n];
            char duration[32];
            if (!f->type)
                continue;
            snprintf(duration, sizeof duration, "%u.0", (unsigned int)f->duration);
            rc = sqlite3_bind_int64(function, 1, ++function_id);
            rc |= sqlite3_bind_int64(function, 2, id);
            rc |= sqlite3_bind_int(function, 3, f->duration ? 2 : 0);
            rc |= bind_text(function, 4, duration);
            rc |= sqlite3_bind_int(function, 5, n);
            rc |= bind_text(function, 6, function_image(f->type));
            if (rc != SQLITE_OK || step_done(function) != EXIT_SUCCESS) {
                fprintf(stderr, "can't store functions of locomotive %s\n", l->name);
                goto cleanup;
            }
        }
    }
    if (exec_sql("COMMIT") == EXIT_SUCCESS) {
        revision++;
        result = EXIT_SUCCESS;
    }
cleanup:
    sqlite3_finalize(vehicle);
    sqlite3_finalize(cs2);
    sqlite3_finalize(function);
    if (result != EXIT_SUCCESS)
        exec_sql("ROLLBACK");
    free_previous(previous, previous_count);
    free(added);
    return result;
}

/* Returns the first column of a query with at most one parameter, -1 on error. */
static int query_int(const char *sql, sqlite3_int64 parameter) {
    sqlite3_stmt *stmt = NULL;
    int value = -1;
    if (config_db_init() != EXIT_SUCCESS || prepare(&stmt, sql) != EXIT_SUCCESS)
        return -1;
    if (sqlite3_bind_parameter_count(stmt))
        sqlite3_bind_int64(stmt, 1, parameter);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        value = sqlite3_column_int(stmt, 0);
    else
        report_error("query");
    sqlite3_finalize(stmt);
    return value;
}

int config_loco_count(void) {
    return query_int("SELECT count(*) FROM vehicles", 0);
}

uint64_t config_db_revision(void) {
    return revision;
}

int config_db_has_added(uint64_t since_revision) {
    return query_int("SELECT EXISTS(" EXPORTED_IDS ")", (sqlite3_int64)since_revision);
}

int config_loco_iter_open(struct config_loco_iter *iter) {
    memset(iter, 0, sizeof *iter);
    if (config_db_init() != EXIT_SUCCESS)
        return EXIT_FAILURE;
    return prepare(&iter->rows, "SELECT v.id,c.uid,c.protocol,v.name FROM vehicles v "
                                "JOIN cs2_vehicle c ON c.vehicle_id=v.id ORDER BY v.id");
}

int config_loco_iter_next(struct config_loco_iter *iter, const struct config_loco_entry **loco) {
    int rc = sqlite3_step(iter->rows);
    *loco = NULL;
    if (rc == SQLITE_DONE)
        return 0;
    if (rc != SQLITE_ROW) {
        report_error("read locomotive");
        return -1;
    }
    iter->loco.id = sqlite3_column_int(iter->rows, 0);
    iter->loco.uid = (unsigned int)sqlite3_column_int64(iter->rows, 1);
    iter->loco.protocol = sqlite3_column_int(iter->rows, 2);
    iter->loco.name = (const char *)sqlite3_column_text(iter->rows, 3);
    *loco = &iter->loco;
    return 1;
}

void config_loco_iter_close(struct config_loco_iter *iter) {
    sqlite3_finalize(iter->rows);
    iter->rows = NULL;
}

static int copy_database(const char *path) {
    sqlite3 *copy = NULL;
    sqlite3_backup *backup;
    int result = EXIT_FAILURE;

    if (unlink(path) != 0 && errno != ENOENT) {
        fprintf(stderr, "can't remove %s: %s\n", path, strerror(errno));
        return EXIT_FAILURE;
    }
    if (sqlite3_open(path, &copy) == SQLITE_OK &&
        (backup = sqlite3_backup_init(copy, "main", database, "main"))) {
        int rc = sqlite3_backup_step(backup, -1);
        if (sqlite3_backup_finish(backup) == SQLITE_OK && rc == SQLITE_DONE)
            result = EXIT_SUCCESS;
    }
    if (result != EXIT_SUCCESS)
        fprintf(stderr, "can't copy configuration database to %s: %s\n", path, sqlite3_errmsg(copy));
    sqlite3_close(copy);
    return result;
}

static int delete_not_exported(sqlite3_int64 since_revision) {
    static const char *const statements[] = {
        "DELETE FROM export.functions WHERE vehicle_id NOT IN (" EXPORTED_IDS ")",
        "DELETE FROM export.vehicles WHERE id NOT IN (" EXPORTED_IDS ")"
    };
    size_t i;

    for (i = 0; i < sizeof statements / sizeof statements[0]; i++) {
        sqlite3_stmt *stmt = NULL;
        int result;
        if (prepare(&stmt, statements[i]) != EXIT_SUCCESS)
            return EXIT_FAILURE;
        sqlite3_bind_int64(stmt, 1, since_revision);
        result = step_done(stmt);
        sqlite3_finalize(stmt);
        if (result != EXIT_SUCCESS)
            return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

/*
 * The app gets consecutive IDs starting with 1. The unchanged source is read in
 * ascending order, so a new ID never collides with an ID still to be moved.
 */
static int adjust_vehicles(sqlite3_int64 since_revision, const char *ip,
                           config_image_fn copy_image, void *context) {
    sqlite3_stmt *source = NULL, *vehicle = NULL, *functions = NULL;
    int id = 0, rc, result = EXIT_FAILURE;

    if (prepare(&source, "SELECT id,image_name FROM main.vehicles WHERE id IN (" EXPORTED_IDS ") "
                         "ORDER BY id") != EXIT_SUCCESS ||
        prepare(&vehicle, "UPDATE export.vehicles SET id=?1,position=?1-1,image_name=?2,ip=?3 "
                          "WHERE id=?4") != EXIT_SUCCESS ||
        prepare(&functions, "UPDATE export.functions SET vehicle_id=? WHERE vehicle_id=?") != EXIT_SUCCESS)
        goto cleanup;
    sqlite3_bind_int64(source, 1, since_revision);
    while ((rc = sqlite3_step(source)) == SQLITE_ROW) {
        sqlite3_int64 old_id = sqlite3_column_int64(source, 0);
        char *image = copy_image((const char *)sqlite3_column_text(source, 1), context);
        if (!image)
            goto cleanup;
        id++;
        rc = sqlite3_bind_int(vehicle, 1, id);
        rc |= bind_text(vehicle, 2, image);
        rc |= bind_text(vehicle, 3, ip);
        rc |= sqlite3_bind_int64(vehicle, 4, old_id);
        rc |= sqlite3_bind_int(functions, 1, id);
        rc |= sqlite3_bind_int64(functions, 2, old_id);
        free(image);
        if (rc != SQLITE_OK || step_done(vehicle) != EXIT_SUCCESS || step_done(functions) != EXIT_SUCCESS)
            goto cleanup;
    }
    if (rc != SQLITE_DONE) {
        report_error("read exported locomotives");
        goto cleanup;
    }
    result = EXIT_SUCCESS;
cleanup:
    sqlite3_finalize(source);
    sqlite3_finalize(vehicle);
    sqlite3_finalize(functions);
    return result;
}

static int adjust_function_ids(sqlite3_int64 since_revision) {
    sqlite3_stmt *source = NULL, *update = NULL;
    int id = 0, rc, result = EXIT_FAILURE;

    if (prepare(&source, "SELECT id FROM main.functions WHERE vehicle_id IN (" EXPORTED_IDS ") "
                         "ORDER BY id") != EXIT_SUCCESS ||
        prepare(&update, "UPDATE export.functions SET id=? WHERE id=?") != EXIT_SUCCESS)
        goto cleanup;
    sqlite3_bind_int64(source, 1, since_revision);
    while ((rc = sqlite3_step(source)) == SQLITE_ROW) {
        sqlite3_bind_int(update, 1, ++id);
        sqlite3_bind_int64(update, 2, sqlite3_column_int64(source, 0));
        if (step_done(update) != EXIT_SUCCESS)
            goto cleanup;
    }
    if (rc != SQLITE_DONE) {
        report_error("read exported functions");
        goto cleanup;
    }
    result = EXIT_SUCCESS;
cleanup:
    sqlite3_finalize(source);
    sqlite3_finalize(update);
    return result;
}

static int set_update_history(void) {
    char date[32];
    time_t now = time(NULL);
    struct tm tm;
    char *sql;
    int result;

    localtime_r(&now, &tm);
    strftime(date, sizeof date, "%d.%m.%Y, %H:%M:%S", &tm);
    sql = sqlite3_mprintf("DELETE FROM export.update_history;"
                          "INSERT INTO export.update_history VALUES(1,'ios','%q Mitteleuropäische Normalzeit',"
                          "'1.4.7',1000,100);"
                          "PRAGMA export.user_version=15;", date);
    if (!sql) {
        fprintf(stderr, "can't allocate Z21 history statement\n");
        return EXIT_FAILURE;
    }
    result = exec_sql(sql);
    sqlite3_free(sql);
    return result;
}

int config_db_export(const char *path, uint64_t since_revision, const char *ip,
                     config_image_fn copy_image, void *context) {
    sqlite3_stmt *attach = NULL;
    sqlite3_int64 since = (sqlite3_int64)since_revision;
    int result = EXIT_FAILURE;

    if (config_db_init() != EXIT_SUCCESS || copy_database(path) != EXIT_SUCCESS ||
        prepare(&attach, "ATTACH DATABASE ? AS export") != EXIT_SUCCESS)
        return EXIT_FAILURE;
    bind_text(attach, 1, path);
    result = step_done(attach);
    sqlite3_finalize(attach);
    if (result != EXIT_SUCCESS)
        return EXIT_FAILURE;

    result = EXIT_FAILURE;
    if (exec_sql("BEGIN") == EXIT_SUCCESS) {
        if (delete_not_exported(since) == EXIT_SUCCESS &&
            adjust_vehicles(since, ip, copy_image, context) == EXIT_SUCCESS &&
            adjust_function_ids(since) == EXIT_SUCCESS &&
            set_update_history() == EXIT_SUCCESS &&
            exec_sql("COMMIT") == EXIT_SUCCESS)
            result = EXIT_SUCCESS;
        else
            exec_sql("ROLLBACK");
    }
    /* drop the pages of deleted locomotives from the file */
    if (result == EXIT_SUCCESS)
        result = exec_sql("VACUUM export");
    if (exec_sql("DETACH DATABASE export") != EXIT_SUCCESS)
        result = EXIT_FAILURE;
    return result;
}
