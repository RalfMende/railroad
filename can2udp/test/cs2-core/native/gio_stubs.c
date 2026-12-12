/*
 * Definitions gio.c expects from can2lan.c, so gio.c can be built as a
 * shared library and its real transmit queue code tested with ctypes.
 */
#include "gateway.h"

char **page_name;
unsigned char netframe[MAXDG];
