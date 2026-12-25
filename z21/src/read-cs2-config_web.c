#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "geturl.h"
#include "read-cs2-config.h"
#include "uthash.h"
#include "z21.h"

extern struct subscriber_t *subscriber;
struct z21_config_data_t config_data;

int main() {
    char *ptr = NULL;
    int count, result = 0;

    ptr = get_url("http://192.168.0.30/config/lokomotive.cs2", NULL, NULL);
    if (ptr) {
	if (read_loco_data(ptr, 0) != 0 || (count = config_loco_count()) < 0)
	    result = 1;
	else
	    printf("locos in CS2 File: %d\n", count);
	free(ptr);
    }
    ptr = get_url("http://192.168.0.30/config/magnetartikel.cs2", NULL, NULL);
    if (ptr) {
	if (read_magnet_data(ptr, 0) != 0 || (count = config_magnet_count()) < 0)
	    result = 1;
	else
	    printf("magnets in CS2 File: %d\n", count);
	free(ptr);
    }
    config_db_close();
    return result;
}
