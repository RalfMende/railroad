/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

/*
 * Z21 Emulation for Roco WiFi Mouse
 */

#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <libgen.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <sys/time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <linux/can.h>

#include "cs2_net.h"
#include "can-tx.h"
#include "net.h"
#include "read-cs2-config.h"
#include "z21-clients.h"
#include "uthash.h"
#include "loco-state.h"
#include "measurement.h"
#include "utils.h"
#ifndef NO_XPN_TTY
#include "xpn_tty.h"
#endif
#include "z21.h"
#include "z21-app-config-sync.h"

#define check_free(a) \
            do { if ( a ) free(a); } while (0)

extern struct knoten *messwert_knoten;

struct sockaddr_in *bsa;
extern pthread_mutex_t lock;

unsigned char udpframe[MAXDG];
struct z21_data_t z21_data;
struct z21_config_data_t config_data;
extern struct subscriber_t *subscriber;

#ifndef NO_XPN_TTY
struct xpn_tty_t xpn_tty;
static char *XPN_DST_STRG	= "  XPN->                      ";
#endif
static char *XPN_SRC_STRG	= "->XPN                        ";
static char *UDP_SRC_STRG	= "->UDP    len 0x%04x ID 0x%04x";
static char *UDP_DST_STRG	= "  UDP->  len 0x%04x ID 0x%04x";
static char *TCP_FORMAT_STRG	= "->TCP    CANID 0x%06X   [%d]";
static char *TCP_FORMATS_STRG	= "->TCP*   CANID 0x%06X   [%d]";
#ifndef NO_CAN
static char *CAN_SRC_STRG	= "->CAN    CANID 0x%06X   [%d]";
#endif

#define MAXLINE		256
#define INTERFACE_LIST "wlan0,br-lan,br0"
#define WLM_DELAY	180000
#define SUBCRIBER_TIMEOUT	60E6	/* clients communicate at least once a minute */
#define DEFAULT_CS2_SEARCH_TIMEOUT 10
#define CAN_TCP_FRAME_SIZE	CAN_TX_FRAME_SIZE

char cs2addr[32] = "127.0.0.1";
char config_dir[MAXLINE] = "/www/config/";

void print_usage(char *prg) {
    fprintf(stderr, "\nUsage: %s -c config_dir -p <port> -s <port>\n", prg);
    fprintf(stderr, "   Version 2.3\n\n");
    fprintf(stderr, "         -a <time_out>       try to find gateway for <time_out> seconds\n");
    fprintf(stderr, "         -c <config_dir>     set the config directory - default %s\n", config_dir);
    fprintf(stderr, "         -b <icons_dir>      directory containing locomotive images\n");
    fprintf(stderr, "         -p <port>           primary UDP port for the server - default %d\n", PRIMARY_UDP_PORT);
    fprintf(stderr, "         -s <port>           secondary UDP port for the server - default %d\n", SECONDARY_UDP_PORT);
    fprintf(stderr, "         -g <gateway addr>   gateway IP\n");
#ifndef NO_CAN
    fprintf(stderr, "         -i <CAN interface>  CAN interface\n");
#endif
#ifndef NO_XPN_TTY
    fprintf(stderr, "         -t                  use tty interface (e.g. /dev/ttyUSB0)\n");
#endif
    fprintf(stderr, "         -x                  enable turnout switching\n");
    fprintf(stderr, "         -m <1 2>            turnout type: MM=1 DCC=2\n");
    fprintf(stderr, "         -f                  running in foreground\n");
}

/*
	0x0000 - 0x007F mm2_prg   Adresse + 0x0000
	0x0080 - 0x00FF mm2_dil   Adresse + 0x0080
	  1000 -   4999 mfx       Adresse +   1000
	  5000 -   9999 dcc       Adresse +   5000
*/

/* The caller holds lock while the subscriber table is in use. */
static int send_z21_clients(unsigned char *udpframe, char *format, char *vchar) {
    int s;
    uint16_t length;
    struct subscriber_t *z21client, *tmp;

    length = le16(&udpframe[0]);

    /* check if BROACAST FLAGS indicates only directed answer to one client */
    if (z21_data.bcf == 0) {
	if (vchar) {
	    print_udp_frame(format, length, udpframe);
	    printf("%s", vchar);
	}
	z21client = find_z21c_client(&z21_data.client);
	if (z21client) {
	    s = sendto(z21_data.sp, udpframe, length, 0, (struct sockaddr *)&z21client->client_addr, sizeof z21client->client_addr);

	    if (s < 0) {
		fprintf(stderr, "UDP write error: %s\n", strerror(errno));
		return (EXIT_FAILURE);
	    }
	}
	return (EXIT_SUCCESS);
    }

    HASH_ITER(hh, subscriber, z21client, tmp) {
	if (z21_data.bcf & z21client->broadcast_flags) {
	    if (vchar) {
		print_udp_frame(format, length, udpframe);
		printf("%s", vchar);
	    }
	    s = sendto(z21_data.sp, udpframe, length, 0, (struct sockaddr *)&z21client->client_addr, sizeof z21client->client_addr);
	    if (s < 0) {
		fprintf(stderr, "UDP write error: %s\n", strerror(errno));
		return (EXIT_FAILURE);
	    }
	}
    }
    return (EXIT_SUCCESS);
}

int send_xpn(uint16_t header, const uint8_t *data, size_t size, char *vchar) {
    unsigned char udpxpn[Z21_MAX_FRAME_SIZE];
    char *format;
    size_t length = Z21_HEADER_SIZE + size;

    assert(length < sizeof udpxpn);
    memcpy(&udpxpn[Z21_HEADER_SIZE], data, size);
    if (header == LAN_X_HEADER)
	udpxpn[length++] = xor(&udpxpn[Z21_HEADER_SIZE], size);
    to_le16(&udpxpn[0], length);
    to_le16(&udpxpn[2], header);

    format = UDP_DST_STRG;
    pthread_mutex_lock(&lock);
    if (z21_data.source == XPN_LAN_SOURCE) {
	send_z21_clients(udpxpn, format, vchar);
    } else if (z21_data.source == XPN_TTY_SOURCE) {
	// printf("send via tty\n");
#ifndef NO_XPN_TTY
	memcpy(&xpn_tty.data[1], &udpxpn[4], length - 4);
	xpn_tty.data[0] = 0xe1;
	xpn_tty.length = length - 3;
	print_udp_frame(XPN_DST_STRG, length - 3, xpn_tty.data);
	printf("\n");
	xpn_tty_send(&xpn_tty);
#endif
    }
    pthread_mutex_unlock(&lock);
    return (EXIT_SUCCESS);
}

int send_can(const unsigned char *data, int verbose) {
    return can_tx_enqueue(data, verbose);
}

int send_xpn_loco_info(uint16_t uid, int verbose) {
    uint16_t loco_id = loco_address_mapping(uid);
    unsigned int functions = loco_get_func_summary(uid);
    unsigned int speed = loco_get_speed(uid);
    uint8_t forward = loco_get_direction(uid) == 1;
    /* TODO: convert according to the speed steps of the loco */
    uint8_t step = (speed > 0 && speed < 16) ? 2 : (speed >> 3) & 0xFF;
    const uint8_t data[] = {
	LAN_X_LOCO_INFO,
	Z21_BE16(loco_id),
	Z21_LOCO_STEPS_128,	/* TODO */
	forward << 7 | step,
	(functions & 1) << 4 | ((functions >> 1) & 0x0F),	/* F0, F4-F1 */
	(functions >> 5) & 0xFF,				/* F12-F5 */
	(functions >> 13) & 0xFF,				/* F20-F13 */
	(functions >> 21) & 0xFF,				/* F28-F21 */
	(functions >> 29) & 0x07				/* F31-F29 */
    };
    char *vchar = NULL;

    z21_data.bcf = Z21bcAll;
    vas_printf(verbose, &vchar, "LAN_X_LOCO_INFO LOC ID 0x%04X\n", loco_id);
    send_xpn(LAN_X_HEADER, data, sizeof data, vchar);
    check_free(vchar);
    return (EXIT_SUCCESS);
}

int send_xpn_loco_name(uint16_t loco_id, char *loco_name, uint8_t index, uint8_t n, int verbose) {
    size_t length = strnlen(loco_name, Z21_LOCO_NAME_LENGTH);
    uint16_t xpn_loco_id = loco_address_mapping(loco_id);
    uint8_t data[6 + Z21_LOCO_NAME_LENGTH] = {
	LAN_X_LOCO_NAME + length, LAN_X_LOCO_NAME_DB0, Z21_BE16(xpn_loco_id), index, n
    };
    char *vchar = NULL;

    memcpy(&data[6], loco_name, length);
    z21_data.bcf = 0x00000000;
    vas_printf(verbose, &vchar, " LAN_LOCO 0x%04X %s\n", loco_id, loco_name);
    send_xpn(LAN_X_HEADER, data, 6 + length, vchar);
    check_free(vchar);
    return (EXIT_SUCCESS);
}

int send_xpn_locos(struct z21_data_t *z21_data, int verbose) {
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    int result, i = 0;

    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
	return EXIT_FAILURE;
    while ((result = config_loco_iter_next(&iter, &l)) > 0) {
	send_xpn_loco_name(l->uid, l->name, i, z21_data->loco_number, verbose);
	v_printf(verbose, "\n");
	usec_sleep(WLM_DELAY);
	send_xpn_loco_name(l->uid, l->name, i, z21_data->loco_number, verbose);
	v_printf(verbose, "\n");
	usec_sleep(WLM_DELAY);
	i++;
    }
    config_loco_iter_close(&iter);
    return result < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}

int send_xpn_turnout_info(uint16_t FAdr, uint8_t zz, char *vchar) {
    const uint8_t data[] = { LAN_X_TURNOUT_INFO, Z21_BE16(FAdr), zz };

    z21_data.bcf = Z21bcAll;
    send_xpn(LAN_X_HEADER, data, sizeof data, vchar);
    return (EXIT_SUCCESS);
}

int send_xpn_lcn_detector(uint16_t id, uint8_t state, char *vchar) {
    const uint8_t data[] = { Z21_DETECTOR_TYPE_OCCUPANCY, Z21_LE16(id), state };

    z21_data.bcf = Z21bcLocoNetGBM;
    send_xpn(LAN_LOCONET_DETECTOR, data, sizeof data, vchar);
    return (EXIT_SUCCESS);
}

static uint8_t central_state(const struct z21_data_t *z21_data) {
    return (z21_data->emergency_stop ? Z21_CS_EMERGENCY_STOP : 0) |
	   (z21_data->power ? 0 : Z21_CS_TRACK_VOLTAGE_OFF) |
	   (z21_data->short_circuit ? Z21_CS_SHORT_CIRCUIT : 0);
}

int send_xpn_system_info(char *vchar) {
    uint8_t capabilities = Z21_CAP_DCC | Z21_CAP_MM | Z21_CAP_LOCO_CMDS |
			   (z21_data.turnout_enable ? Z21_CAP_ACCESSORY_CMDS : 0);
    const uint8_t data[] = {
	Z21_LE16(z21_data.main_current),
	Z21_LE16(z21_data.prog_current),
	Z21_LE16(z21_data.main_current),	/* filtered main current */
	Z21_LE16(z21_data.temperature),
	Z21_LE16(z21_data.voltage),		/* supply voltage */
	Z21_LE16(z21_data.voltage),		/* VCC, identical to track voltage */
	central_state(&z21_data),
	0x00,					/* CentralStateEx */
	0x00,					/* reserved */
	capabilities
    };

    z21_data.bcf = Z21bcNone;
    send_xpn(LAN_SYSTEMSTATE_DATACHANGED, data, sizeof data, vchar);
    return (EXIT_SUCCESS);
}

void set_loco_id(unsigned char *data, uint16_t loco_id) {
    uint16_t m_loco_id;

    m_loco_id = loco_address_demapping(loco_id);
    data[2] = m_loco_id >> 8;
    data[3] = m_loco_id & 0xff;
}

int send_can_loco_function(uint16_t loco_id, uint8_t function, uint8_t value, int verbose) {
    unsigned char udpframe[13];

    memcpy(udpframe, MS_LOCO_FUNCTION, 13);
    set_loco_id(&udpframe[5], loco_id);
    udpframe[9] = function;
    udpframe[10] = value;
    send_can(udpframe, verbose);
    v_printf(verbose, "\n");

    return (EXIT_SUCCESS);
}

int send_can_loco_drive(uint16_t loco_id, uint8_t direction, uint8_t step, uint8_t speed, int verbose) {
    unsigned char netframe[13];
    uint16_t mspeed;

    memcpy(netframe, MS_LOCO_DIRECTION, 13);
    set_loco_id(&netframe[5], loco_id);
    if (direction == 0)
	netframe[9] = 2;
    else if (direction == 1)
	netframe[9] = 1;
    if (netframe[9] != loco_get_direction(loco_address_demapping(loco_id))) {
	send_can(netframe, verbose);
    }

    memcpy(netframe, MS_LOCO_DRIVE, 13);
    set_loco_id(&netframe[5], loco_id);
    /* TODO */
    mspeed = speed << 3;
    if (mspeed > 1023)
	mspeed = 1023;
    netframe[9] = (mspeed >> 8) & 0x03;
    netframe[10] = mspeed & 0xFF;
    send_can(netframe, verbose);
    v_printf(verbose, "\n");
    return (EXIT_SUCCESS);
}

static int get_magnet_can_offset(unsigned int id, unsigned int *offset) {
    enum config_protocol protocol;
    int found;
    id = id << 1;
    found = config_magnet_protocol(id, &protocol);
    if (found < 0)
	return EXIT_FAILURE;
    if (found && protocol == CONFIG_PROTOCOL_MFX) {
	fprintf(stderr, "mfx magnet protocol is not supported for ID %u\n", id);
	return EXIT_FAILURE;
    }
    *offset = found && protocol == CONFIG_PROTOCOL_MM ? 0x3000 : 0x3800;
    return EXIT_SUCCESS;
}

int send_can_turnout(uint16_t id, uint8_t port, uint8_t activate, int verbose) {
    unsigned char udpframe[13];
    uint16_t new_id;
    unsigned int magnet_offset;

    memcpy(udpframe, MS_TURNOUT, 13);
    if (z21_data.turnout_type == 1)
	new_id = id + 0x3000;
    else if (z21_data.turnout_type == 2)
	new_id = id + 0x3800;
    else {
	if (get_magnet_can_offset(id + 1, &magnet_offset) != EXIT_SUCCESS)
	    return EXIT_FAILURE;
	new_id = id + magnet_offset;
    }
    udpframe[7] = new_id >> 8;
    udpframe[8] = new_id & 0xFF;
    udpframe[9] = port;
    udpframe[10] = activate;
    send_can(udpframe, verbose);

    return (EXIT_SUCCESS);
}

static void send_xpn_bc_stopped(int verbose) {
    static const uint8_t stopped[] = { LAN_X_BC_STOPPED, LAN_X_BC_STOPPED_DB0 };
    char *vchar = NULL;

    z21_data.bcf = Z21bcAll;
    vas_printf(verbose, &vchar, "LAN_X_BC_STOPPED\n");
    send_xpn(LAN_X_HEADER, stopped, sizeof stopped, vchar);
    check_free(vchar);
}

/* the replies are processed in check_data_can() and reported with the next request */
static void query_gleisbox(int verbose) {
    static const uint8_t channels[] = { 1, 3, 4 };	/* current, voltage, temperature */
    unsigned char frame[13];
    uint32_t uid = htonl(z21_data.gleisbox_uid);
    size_t i;

    if (!z21_data.gleisbox_uid) {
	send_can(MS_PING, verbose);
	v_printf(verbose, "\n");
	return;
    }
    memcpy(frame, MS_SYSTEM_STATUS, sizeof frame);
    memcpy(&frame[5], &uid, sizeof uid);
    for (i = 0; i < sizeof channels; ++i) {
	frame[10] = channels[i];
	send_can(frame, verbose);
	v_printf(verbose, "\n");
    }
}

static int check_data_lan_x_header(struct z21_data_t *z21_data, unsigned char *udpframe,
				   size_t length, int verbose) {
    uint8_t activate, db0, tport, turnout, value, xheader, zz;
    uint16_t loco_id, FAdr;
    char *vchar;

    vchar = NULL;
    xheader = udpframe[4];
    switch (xheader) {
    case 0x21:
	db0 = udpframe[5];
	switch (db0) {
	case LAN_X_GET_VERSION: {
	    static const uint8_t version[] = {
		LAN_X_VERSION, LAN_X_VERSION_DB0, Z21_XBUS_VERSION, Z21_COMMAND_STATION_ID
	    };
	    v_printf(verbose, "LAN_X_GET_VERSION\n");
	    z21_data->bcf = 0x00000000;
	    vas_printf(verbose, &vchar, "LAN_X_VERSION\n");
	    send_xpn(LAN_X_HEADER, version, sizeof version, vchar);
	    break;
	}
	case LAN_X_GET_STATUS: {
	    const uint8_t status[] = {
		LAN_X_STATUS_CHANGED, LAN_X_STATUS_CHANGED_DB0, central_state(z21_data)
	    };
	    v_printf(verbose, "LAN_X_GET_STATUS\n");
	    z21_data->bcf = 0x00000000;
	    vas_printf(verbose, &vchar, "LAN_X_STATUS_CHANGED\n");
	    send_xpn(LAN_X_HEADER, status, sizeof status, vchar);
	    break;
	}
	case LAN_X_SET_TRACK_POWER_ON:
	    v_printf(verbose, "LAN_X_SET_TRACK_POWER_ON\n");
	    z21_data->power = 1;
	    z21_data->emergency_stop = 0;
	    send_can(MS_POWER_ON, verbose);
	    v_printf(verbose, "\n");
	    break;
	case LAN_X_SET_TRACK_POWER_OFF:
	    v_printf(verbose, "LAN_X_SET_TRACK_POWER_OFF\n");
	    z21_data->power = 0;
	    send_can(MS_POWER_OFF, verbose);
	    v_printf(verbose, "\n");
	    break;
	default:
	    v_printf(verbose, "LAN_X_HEADER type ?\n");
	    break;
	}
	break;
    case LAN_X_GET_LOCO_INFO:
	v_printf(verbose, "LAN_X_GET_LOCO_INFO\n");
	if (length == 9) {
	    loco_id = be16(&udpframe[6]) & 0x3FFF;
	    /* TODO */
	    vas_printf(verbose, &vchar, " LOC ID 0x%04X\n", loco_id);
	    /* TODO */
	    send_xpn_loco_info(loco_address_demapping(loco_id), verbose);
	}
	break;
    case LAN_X_SET_LOCO:
	if (length == 0x0A) {
	    loco_id = be16(&udpframe[6]) & 0x3FFF;
	    if (udpframe[5] == LAN_X_SET_LOCO_FUNCTION) {
		v_printf(verbose, "LAN_X_SET_LOCO_FUNCTION 0x%04X 0x%02X\n", loco_id, udpframe[8]);
		uint8_t function = (udpframe[8]) & 0x1F;
		uint8_t switchtype = (udpframe[8] >> 6) & 0x03;
		if (switchtype == 2)
		    value = loco_get_function(loco_address_demapping(loco_id), function) ^ 1;
		else
		    value = switchtype;
		send_can_loco_function(loco_id, function, value, z21_data->foreground);
	    } else if ((udpframe[5] & 0xF0) == 0x10) {
		/* LAN_X_SET_LOCO_DRIVE */
		v_printf(verbose, "LAN_X_SET_LOCO_DRIVE 0x%04X 0x%02X\n", loco_id, udpframe[8]);
		uint8_t step = udpframe[5] & 0x03;
		uint8_t direction = udpframe[8] >> 7;
		uint8_t speed = udpframe[8] & 0x7F;
		send_can_loco_drive(loco_id, direction, step, speed, z21_data->foreground);
	    }
	}
	/* LAN_X_SET_LOCO */
	break;
    case LAN_X_GET_TURNOUT_INFO:
	FAdr = be16(&udpframe[5]);
	if (length == 0x08) {
	    v_printf(verbose, "LAN_X_GET_TURNOUT_INFO 0x%04X\n", FAdr);
	} else if (length == 0x09) {
	    v_printf(verbose, "LAN_X_GET_TURNOUT_INFO 0x%04X\n", FAdr);
	    zz = udpframe[7];
	    vas_printf(verbose, &vchar, "LAN_X_TURNOUT_INFO 0x%04X 0x%02X\n", FAdr, zz);
	    /* TODO */
	    if (!zz) {
		zz = 0x01;
		z21_data->bcf = Z21bcAll;
		send_xpn_turnout_info(FAdr, zz, vchar);
	    }
	}
	break;
    case LAN_X_SET_TURNOUT:
	FAdr = be16(&udpframe[5]);
	turnout = udpframe[7];
	tport = turnout & 0x1;
	activate = (turnout >> 3) & 1;
	v_printf(verbose, "LAN_X_SET_TURNOUT 0x%04X\n", FAdr);
	if (z21_data->turnout_enable) {
	    send_can_turnout(FAdr, tport, activate, verbose);
	    v_printf(verbose, "\n");
	}
	break;
    case LAN_X_CV_READ:
	v_printf(verbose, "LAN_X_CV_READ CV %u *TODO*\n", be16(&udpframe[6]));
	break;
    case LAN_X_GET_FIRMWARE_VERSION: {
	static const uint8_t firmware[] = {
	    LAN_X_FIRMWARE_VERSION, LAN_X_FIRMWARE_VERSION_DB0, Z21_BE16(Z21_FIRMWARE_VERSION)
	};
	v_printf(verbose, "LAN_X_GET_FIRMWARE_VERSION\n");
	z21_data->bcf = 0x00000000;
	vas_printf(verbose, &vchar, "LAN_X_FIRMWARE_VERSION %x.%02x\n",
		   Z21_FIRMWARE_VERSION >> 8, Z21_FIRMWARE_VERSION & 0xFF);
	send_xpn(LAN_X_HEADER, firmware, sizeof firmware, vchar);
	break;
    }
    case LAN_X_SET_STOP:
	/* LAN_X_BC_STOPPED follows with the reply of the track processor */
	v_printf(verbose, "LAN_X_SET_STOP\n");
	z21_data->emergency_stop = 1;
	send_can(MS_SYSTEM_HALT, verbose);
	v_printf(verbose, "\n");
	break;
    default:
	v_printf(verbose, "\n");
	break;
    }
    check_free(vchar);
    return (EXIT_SUCCESS);
}

static int validate_xpn(const unsigned char *data, size_t actual_len) {
    size_t pos = 0;
    if (actual_len < 4 || actual_len > MAXDG) {
	fprintf(stderr, "invalid Z21 datagram length: %zu\n", actual_len);
	return EXIT_FAILURE;
    }
    while (pos < actual_len) {
	size_t remaining = actual_len - pos;
	size_t length, minimum = 4, maximum = MAXDG;
	uint16_t header;

	if (remaining < 4) {
	    fprintf(stderr, "incomplete Z21 header at offset %zu\n", pos);
	    return EXIT_FAILURE;
	}
	length = le16(&data[pos]);
	if (length < 4 || length > remaining) {
	    fprintf(stderr, "invalid Z21 frame length %zu at offset %zu (remaining %zu)\n",
		    length, pos, remaining);
	    return EXIT_FAILURE;
	}
	header = le16(&data[pos + 2]);
	switch (header) {
	case LAN_GET_SERIAL_NUMBER:
	case LAN_GET_CODE:
	case LAN_GET_HWINFO:
	case LAN_LOGOFF:
	case LAN_SYSTEMSTATE_GETDATA:
	case LAN_GET_STORE1:
	case LAN_GET_STORE2:
	    maximum = 4;
	    break;
	case LAN_GET_LOCOMODE:
	    minimum = maximum = 6;
	    break;
	case LAN_SET_BROADCASTFLAGS:
	    minimum = maximum = 8;
	    break;
	case LAN_LOCONET_DETECTOR:
	    minimum = maximum = 7;
	    break;
	case LAN_X_HEADER:
	    minimum = 6;
	    if (length >= minimum) {
		switch (data[pos + 4]) {
		case 0x21:
		case LAN_X_GET_FIRMWARE_VERSION:
		    minimum = maximum = 7;
		    break;
		case LAN_X_GET_TURNOUT_INFO:
		    minimum = 8;
		    maximum = 9;
		    break;
		case LAN_X_SET_TURNOUT:
		case LAN_X_CV_READ:
		case LAN_X_GET_LOCO_INFO:
		    minimum = maximum = 9;
		    break;
		case LAN_X_SET_LOCO:
		    minimum = maximum = 10;
		    break;
		case LAN_X_SET_STOP:
		    maximum = 6;
		    break;
		default:
		    break;
		}
	    }
	    break;
	default:
	    break;
	}
	if (length < minimum || length > maximum) {
	    fprintf(stderr, "invalid Z21 frame 0x%04x length at offset %zu: %zu (expected %zu..%zu)\n",
		    header, pos, length, minimum, maximum);
	    return EXIT_FAILURE;
	}
	/* XOR over the X-BUS data including its checksum byte is zero */
	if (header == LAN_X_HEADER &&
	    xor(&data[pos + Z21_HEADER_SIZE], length - Z21_HEADER_SIZE) != 0) {
	    fprintf(stderr, "invalid X-BUS checksum at offset %zu\n", pos);
	    return EXIT_FAILURE;
	}
	pos += length;
    }
    return EXIT_SUCCESS;
}

static int check_data_xpn(struct z21_data_t *z21_data, size_t udplength, int verbose,
			  const struct sockaddr_in *client) {
    uint32_t flags;
    size_t i = 0;
    uint16_t length, header, address;
    uint8_t type;
    char *vchar = NULL;

    if (validate_xpn(z21_data->udpframe, udplength) != EXIT_SUCCESS)
	return EXIT_FAILURE;
    if (client) {
	z21_data->client = *client;
	if (add_z21c_client(client, verbose) != EXIT_SUCCESS)
	    return EXIT_FAILURE;
    }

    while (i < udplength) {
	length = le16(&z21_data->udpframe[i]);
	header = le16(&z21_data->udpframe[i + 2]);
	if (verbose) {
	    if (z21_data->source == XPN_TTY_SOURCE)
		print_udp_frame(XPN_SRC_STRG, length, &z21_data->udpframe[i]);
	    else
		print_udp_frame(UDP_SRC_STRG, length, &z21_data->udpframe[i]);
	}
	switch (header) {
	case LAN_GET_SERIAL_NUMBER:
	    if (length == 4) {
		static const uint8_t serial[] = { Z21_LE32(Z21_SERIAL_NUMBER) };
		v_printf(verbose, "LAN_GET_SERIAL_NUMBER\n");
		z21_data->bcf = 0x00000000;
		vas_printf(verbose, &vchar, "LAN_SERIAL_NUMBER 0x%08X\n", Z21_SERIAL_NUMBER);
		send_xpn(LAN_GET_SERIAL_NUMBER, serial, sizeof serial, vchar);
	    }
	    break;
	case LAN_GET_CODE: {
	    static const uint8_t code[] = { Z21_CODE_NO_LOCK };
	    z21_data->bcf = 0x00000000;
	    v_printf(verbose, "LAN_GET_CODE\n");
	    vas_printf(verbose, &vchar, "LAN_GET_CODE_RESPONSE\n");
	    send_xpn(LAN_GET_CODE, code, sizeof code, vchar);
	    break;
	}
	case LAN_GET_HWINFO:
	    if (length == 4) {
		static const uint8_t hwinfo[] = {
		    Z21_LE32(Z21_HW_TYPE), Z21_LE32(Z21_FIRMWARE_VERSION)
		};
		v_printf(verbose, "LAN_GET_HWINFO\n");
		z21_data->bcf = 0x00000000;
		vas_printf(verbose, &vchar, "LAN HWINFO 0x%04X %x.%02x\n", Z21_HW_TYPE,
			   Z21_FIRMWARE_VERSION >> 8, Z21_FIRMWARE_VERSION & 0xFF);
		send_xpn(LAN_GET_HWINFO, hwinfo, sizeof hwinfo, vchar);
	    }
	    break;
	case LAN_LOGOFF:
	    del_z21c_client(&z21_data->client);
	    v_printf(verbose, "LAN_LOGOFF");
	    break;
	case LAN_GET_LOCOMODE:
	    v_printf(verbose, "LAN_GET_LOCO_MODE 0x%04X *TODO*\n", be16(&z21_data->udpframe[i + 4]));
	    break;
	case LAN_SET_BROADCASTFLAGS:
	    flags = le32(&z21_data->udpframe[i + 4]);
	    set_z21c_bcf(&z21_data->client, flags);
	    v_printf(verbose, "LAN_SET_BROADCASTFLAGS 0x%08X\n", flags);
	    break;
	case LAN_X_HEADER:
	    check_data_lan_x_header(z21_data, &z21_data->udpframe[i], length, verbose);
	    break;
	case LAN_SYSTEMSTATE_GETDATA:
	    v_printf(verbose, "LAN_SYSTEMSTATE_GETDATA\n");
	    vas_printf(verbose, &vchar, " LAN_SYSTEMSTATE_DATACHANGED\n");
	    send_xpn_system_info(vchar);
	    query_gleisbox(verbose);
	    break;
	case LAN_GET_STORE1:
	    if (length == 0x04) {
		static const uint8_t store1[] = Z21_STORE1_DATA;
		vas_printf(verbose, &vchar, "LAN_GET_STORE1?\n");
		z21_data->bcf = 0x00000000;
		send_xpn(LAN_GET_STORE1, store1, sizeof store1, vchar);
	    }
	    break;
	case LAN_GET_STORE2:
	    if (length == 0x04) {
		static const uint8_t store2[] = Z21_STORE2_DATA;
		vas_printf(verbose, &vchar, "LAN_GET_STORE2?\n");
		z21_data->bcf = 0x00000000;
		send_xpn(LAN_GET_STORE2, store2, sizeof store2, vchar);
	    }
	    break;
	case LAN_SYSTEMSTATE_DATACHANGED:
	    /* ignore self sent data */
	    break;
	case LAN_LOCONET_DETECTOR:
	    if (length == 0x07) {
		v_printf(verbose, "LAN_LOCONET_DETECTOR ");
		type = z21_data->udpframe[i + 4];
		address = le16(&z21_data->udpframe[i + 5]);
		switch (type) {
		case (0x80):
		    v_printf(verbose, "get SIC %u\n", address);
		    break;
		case (0x81):
		    v_printf(verbose, "get ULB %u\n", address);
		    break;
		case (0x82):
		    v_printf(verbose, "get LISSY %u\n", address);
		    break;
		default:
		    v_printf(verbose, "0x%02x get %u\n", type, address);
		    break;
		}
		z21_data->bcf = 0x00000000;
	    }
	    break;
	default:
	    v_printf(verbose, "XPN unknown\n");
	    break;
	}
	check_free(vchar);
	vchar = NULL;
	i += length;
    }
    if (client)
	z21_app_config_sync_client(client->sin_addr.s_addr);
    return (EXIT_SUCCESS);
}

static void store_measurement(struct z21_data_t *z21_data, const struct messwert_t *messwert,
			      uint16_t raw) {
    float value = messwert_value(messwert, raw);
    const char *unit = messwert->einheit;

    if (strcmp(unit, "A") == 0) {
	if (strncmp(messwert->name, "PROG", 4) == 0)
	    z21_data->prog_current = value * 1000;
	else
	    z21_data->main_current = value * 1000;
    } else if (strcmp(unit, "V") == 0) {
	z21_data->voltage = value * 1000;
    } else if (strchr(unit, 'C')) {
	z21_data->temperature = value;
    }
}

int check_data_can(struct z21_data_t *z21_data, uint8_t * data, int verbose) {
    uint32_t uid;
    uint16_t id, wert;
    uint8_t function, tport, tpower, value, state;
    char *vchar;
    struct can_frame frame;

    vchar = NULL;
    uid = be32(&data[5]);
    switch ((be32(data) & 0x00FF0000UL) >> 16) {
    case 0x01:
	switch (data[9]) {
	case 0x00: {
	    static const uint8_t power_off[] = { LAN_X_BC_TRACK_POWER, LAN_X_BC_TRACK_POWER_OFF_DB0 };
	    if (uid)
		v_printf(verbose, "System: UID 0x%08X Stop\n", uid);
	    else
		v_printf(verbose, "System: alle Stop\n");
	    z21_data->bcf = Z21bcAll;
	    vas_printf(verbose, &vchar, "LAN_X_BC_TRACK_POWER_OFF\n");
	    send_xpn(LAN_X_HEADER, power_off, sizeof power_off, vchar);
	    z21_data->power = 0;
	    break;
	}
	case 0x01: {
	    static const uint8_t power_on[] = { LAN_X_BC_TRACK_POWER, LAN_X_BC_TRACK_POWER_ON_DB0 };
	    if (uid)
		v_printf(verbose, "System: UID 0x%08X Go\n", uid);
	    else
		v_printf(verbose, "System: alle Go\n");
	    z21_data->bcf = Z21bcAll;
	    vas_printf(verbose, &vchar, "LAN_X_BC_TRACK_POWER_ON\n");
	    send_xpn(LAN_X_HEADER, power_on, sizeof power_on, vchar);
	    z21_data->power = 1;
	    z21_data->emergency_stop = 0;
	    z21_data->short_circuit = 0;
	    break;
	}
	/* system halt: all locos stop, track voltage remains on */
	case 0x02:
	    v_printf(verbose, "System: Halt\n");
	    z21_data->emergency_stop = 1;
	    loco_state_stop_all();
	    send_xpn_bc_stopped(verbose);
	    break;
	/* emergency stop */
	case 0x03:
	    if (uid) {
		loco_save_speed(uid, 0);
		v_printf(verbose, "\n");
		send_xpn_loco_info(uid, verbose);
	    }
	    break;
	/* overload reported by the track processor */
	case 0x0a:
	    v_printf(verbose, "System: UID 0x%08X Overload\n", uid);
	    z21_data->short_circuit = 1;
	    z21_data->power = 0;
	    break;
	/* measurement */
	case 0x0b:
	    if (data[4] == 8) {
		if (IS_GLEISBOX(uid))
		    z21_data->gleisbox_uid = uid;
		wert = be16(&data[11]);
		struct messwert_t *c_messwert = suche_messwert(messwert_knoten, uid, data[10]);
		v_printf(verbose, "System: Statusabfrage UID 0x%08X Kanal %d Messwert", uid, data[10]);
		if (c_messwert && c_messwert->einheit) {
		    store_measurement(z21_data, c_messwert, wert);
		    if (verbose) {
			char *s = berechne_messwert(c_messwert, wert);
			printf(" %s", s);
			free(s);
		    }
		} else {
		    v_printf(verbose, " 0x%04X", wert);
		}
		v_printf(verbose, "\n");
	    }
	    break;
	default:
	    break;
	}
	break;
    /* ping reply */
    case 0x31:
	if (IS_GLEISBOX(uid))
	    z21_data->gleisbox_uid = uid;
	v_printf(verbose, "\n");
	break;
    case 0x09:
	loco_save_speed(uid, be16(&data[9]));
	v_printf(verbose, "\n");
	send_xpn_loco_info(uid, verbose);
	break;
    /* Lokinfo (Loco ID 0x0001 & F2 Trigger */
    case 0x0C:
	if ((uid == 0x01) && (data[9] == 2)) {
	    v_printf(verbose, "Send Loco names\n");
	    send_xpn_locos(z21_data, verbose);
	} else {
	    v_printf(verbose, "\n");
	}
	break;
    /* loc functions */
    case 0x0D:
	function = data[9];
	value = data[10];
	loco_save_function(uid, function, value);
	v_printf(verbose, "\n");
	send_xpn_loco_info(uid, verbose);
	break;
    case 0x0B:
	/* v_printf(verbose, "loco uid 0x%08X : actual direction %u - saved direction %u", uid, data[9], loco_get_direction(uid)); */
	if (data[9] != loco_get_direction(uid)) {
	    loco_save_direction(uid, data[9]);
	    v_printf(verbose, "\n");
	    send_xpn_loco_info(uid, verbose);
	}
	break;
    /* turnout */
    case 0x17:
	/* TODO */
	uid = be16(&data[7]) & 0x3FFF;
	if (uid > 0x37FF)
	    uid -= 0x3800;
	if (uid > 0x2FFF)
	    uid -= 0x3000;
	tport = 1 << (data[9] & 0x01);
	tpower = data[10];
	v_printf(verbose, "\n");
	vas_printf(verbose, &vchar, "LAN_X_TURNOUT_INFO 0x%04X 0x%02X\n", uid, tport);
	if (!tpower)
	    send_xpn_turnout_info(uid, tport, vchar);
	break;
    /* S88 Event */
    case 0x23:
	v_printf(verbose, "\n");
	id = be16(&data[7]);
	state = data[10];
	/* we use the simplest GBM */
	vas_printf(verbose, &vchar, "LAN_LOCONET_DETECTOR %d state %d\n", id, state);
	send_xpn_lcn_detector(id, state, vchar);
	break;
    /* Statusdaten Konfiguration / Messwerte */
    case 0x3A:
    case 0x3B:
	frame_to_can(data, &frame);
	decode_cs2_can_channels(&frame);
	break;
    default:
	v_printf(verbose, "\n");
	break;
    }
    check_free(vchar);
    return (EXIT_SUCCESS);
}

void *z21_periodic_tasks(void *ptr) {
    int old_cancel_state;

    while (1) {
	/* A cancelled close must not leave the subscriber mutex locked. */
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel_state);
	expire_z21c_clients(SUBCRIBER_TIMEOUT, z21_data.foreground);
	pthread_setcancelstate(old_cancel_state, NULL);
	pthread_mutex_lock(&lock);
#ifndef NO_XPN_TTY
	if (xpn_tty.fd) {
	    xpn_tty.data[0] = 0x41;
	    xpn_tty.length = 1;
	    xpn_tty_send(&xpn_tty);
	}
#endif
	pthread_mutex_unlock(&lock);
	usec_sleep(1E6);
    }
}

static void print_locos_by_uid(void) {
    struct config_loco_iter iter;
    const struct loco_data_t *l;
    int result;
    if (config_loco_iter_open(&iter) != EXIT_SUCCESS)
	return;
    while ((result = config_loco_iter_next(&iter, &l)) > 0) {
	printf("0x%08X %s\n", l->uid, l->name);
    }
    config_loco_iter_close(&iter);
}

static char *z21_app_default_config_dir(void) {
	size_t len = strlen(config_dir);

	if (len >= 8 && strcmp(config_dir + len - 8, "/config/") == 0)
	    return strndup(config_dir, len - 8);
	if (len >= 7 && strcmp(config_dir + len - 7, "/config") == 0)
	    return strndup(config_dir, len - 7);
	return strdup(config_dir);
}

static int load_locomotives(char *path) {
    int count;
    if (read_loco_data(path, CONFIG_FILE) != EXIT_SUCCESS) {
	fprintf(stderr, "can't load locomotive configuration\n");
	return EXIT_FAILURE;
    }
    count = config_loco_count();
    if (count < 0)
	return EXIT_FAILURE;
    z21_data.loco_number = count;
    return EXIT_SUCCESS;
}

static int load_magnets(char *path) {
    int count;
    if (read_magnet_data(path, CONFIG_FILE) != EXIT_SUCCESS) {
	fprintf(stderr, "can't load magnet configuration\n");
	return EXIT_FAILURE;
    }
    count = config_magnet_count();
    if (count < 0)
	return EXIT_FAILURE;
    z21_data.magnet_number = count;
    return EXIT_SUCCESS;
}

static int watch_config_directory(const char *directory) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
	fprintf(stderr, "inotify_init failed: %s\n", strerror(errno));
	return -1;
    }
    if (inotify_add_watch(fd, directory, IN_CLOSE_WRITE | IN_MOVED_TO |
			 IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
	fprintf(stderr, "can't watch %s: %s\n", directory, strerror(errno));
	if (close(fd) < 0)
	    fprintf(stderr, "can't close configuration watch: %s\n", strerror(errno));
	return -1;
    }
    return fd;
}

static int sync_active_clients(void) {
    uint32_t *ips;
    size_t count, i;
    if (subscriber_active_ips(&ips, &count) != EXIT_SUCCESS)
	return EXIT_FAILURE;
    for (i = 0; i < count; ++i)
	z21_app_config_sync_client(ips[i]);
    free(ips);
    return EXIT_SUCCESS;
}

static int process_config_events(int fd, char *loco_file, char *magnet_file) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t len;
    int reload_loco = 0, reload_magnet = 0;
    while ((len = read(fd, buf, sizeof buf)) > 0) {
	size_t i;
	for (i = 0; i < (size_t)len;) {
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
    if (reload_loco) {
	if (load_locomotives(loco_file) != EXIT_SUCCESS ||
	    z21_app_config_sync_update() != EXIT_SUCCESS ||
	    sync_active_clients() != EXIT_SUCCESS)
	    fprintf(stderr, "locomotive configuration update failed\n");
    }
    if (reload_magnet && load_magnets(magnet_file) != EXIT_SUCCESS)
	fprintf(stderr, "magnet configuration update failed\n");
    return EXIT_SUCCESS;
}


int main(int argc, char **argv) {
    pid_t pid;
	pthread_t pth;
	int ret, opt, max_fds;
    struct ifreq ifr;
    struct sockaddr_in src_addr;
    fd_set readfds;
    int primary_port = PRIMARY_UDP_PORT;
    int secondary_port = SECONDARY_UDP_PORT;
    unsigned char recvline[MAXSIZE];
    size_t recv_used = 0;
    char *loco_file = NULL;
    char *magnet_file;
	char *interface_list;
#ifndef NO_CAN
    struct sockaddr_can caddr;
    socklen_t caddrlen = sizeof caddr;
#endif
    socklen_t slen = sizeof src_addr;
	int gateway_addr_set = 0;
    int watch_fd = -1;
    int using_can_interface = 0;

#ifndef NO_XPN_TTY
    memset(&xpn_tty, 0, sizeof(struct xpn_tty_t));
#endif
    memset(&z21_data, 0, sizeof z21_data);
    memset(&ifr, 0, sizeof ifr);
    memset(&config_data, 0, sizeof config_data);
    messwert_knoten = calloc(1, sizeof (struct knoten));

#ifndef NO_XPN_TTY
    while ((opt = getopt(argc, argv, "a:c:p:s:b:g:i:t:xm:hfC:A:?")) != -1) {
#else
    while ((opt = getopt(argc, argv, "a:c:p:s:b:g:i:xm:hfC:A:?")) != -1) {
#endif
	switch (opt) {
	case 'a':
	    config_data.auto_timeout = atoi(optarg);
	    break;
	case 'b':
	    if (!*optarg) {
		fprintf(stderr, "locomotive image directory must not be empty\n");
		exit(EXIT_FAILURE);
	    }
	    config_data.icons_dir = optarg;
	    break;
	case 'c':
	    if (strnlen(optarg, MAXLINE) < MAXLINE) {
		strncpy(config_dir, optarg, sizeof config_dir - 1);
	    } else {
		fprintf(stderr, "config file dir to long\n");
		exit(EXIT_FAILURE);
	    }
	    break;
	case 'p':
	    primary_port = strtoul(optarg, (char **)NULL, 10);
	    break;
	case 's':
	    secondary_port = strtoul(optarg, (char **)NULL, 10);
	    break;
	case 'g':
	    strncpy(cs2addr, optarg, sizeof cs2addr - 1);
	    gateway_addr_set = 1;
	    break;
#ifndef NO_XPN_TTY
	case 't':
	    strncpy(xpn_tty.interface, optarg, sizeof xpn_tty.interface - 1);
	    break;
#endif
#ifndef NO_CAN
	case 'i':
	    strncpy(ifr.ifr_name, optarg, sizeof ifr.ifr_name - 1);
	    break;
#endif
	case 'f':
	    z21_data.foreground = 1;
		config_data.verbose = 1;
	    break;
	case 'x':
	    z21_data.turnout_enable = 1;
	    break;
	case 'm':
	    z21_data.turnout_type = atoi(optarg);
	    if ((z21_data.turnout_type == 1) || (z21_data.turnout_type == 2)) {
	    } else {
		fprintf(stderr, "turnout type either 1 (MM) or 2 (DCC)\n");
		exit(EXIT_FAILURE);
	    }
	    break;
	case 'h':
	    print_usage(basename(argv[0]));
	    exit(EXIT_SUCCESS);
	case '?':
	    print_usage(basename(argv[0]));
	    exit(optopt == 0 || optopt == '?' ? EXIT_SUCCESS : EXIT_FAILURE);
	default:
	    fprintf(stderr, "Unknown option %c\n", opt);
	    print_usage(basename(argv[0]));
	    exit(EXIT_FAILURE);
	}
    }

#ifndef NO_XPN_TTY
    if (xpn_tty.interface[0]) {
	xpn_tty.fd = open(xpn_tty.interface, O_RDWR);
	if (xpn_tty.fd < 0) {
	    fprintf(stderr, "Failed to open %s - %s\n", xpn_tty.interface, strerror(errno));
	    exit(EXIT_FAILURE);
	}
	xpn_tty_init(&xpn_tty);
    }
#endif

    config_data.config_dir = z21_app_default_config_dir();
    if (!config_data.config_dir) {
	fprintf(stderr, "can't allocate configuration directory\n");
	exit(EXIT_FAILURE);
    }
    interface_list = strdup(INTERFACE_LIST);
    config_data.verbose = z21_data.foreground;

    /* determine CS2 IP: not needed with a CAN interface, else use -g or auto-discover */
    if (ifr.ifr_name[0]) {
	v_printf(config_data.verbose, "using CAN interface %s\n", ifr.ifr_name);
    } else if (gateway_addr_set) {
	if (inet_aton(cs2addr, &config_data.cs2_ip) == 0) {
	    fprintf(stderr, "invalid gateway address: %s\n", cs2addr);
	    exit(EXIT_FAILURE);
	}
	v_printf(config_data.verbose, "using gateway address %s\n", cs2addr);
    } else {
	int timeout = config_data.auto_timeout ? config_data.auto_timeout : DEFAULT_CS2_SEARCH_TIMEOUT;
	char *broadcast_ip = find_first_ip(interface_list, BROADCAST_IP);
	if (!broadcast_ip) {
	    fprintf(stderr, "can't find a valid broadcast IP on list: %s\n", interface_list);
	    exit(EXIT_FAILURE);
	}
	config_data.cs2_ip = find_cs2(broadcast_ip, timeout);
	if (config_data.cs2_ip.s_addr) {
	    strncpy(cs2addr, inet_ntoa(config_data.cs2_ip), sizeof cs2addr - 1);
	    v_printf(config_data.verbose, "discovered CS2 at %s\n", cs2addr);
	} else {
	    fprintf(stderr, "can't find CS2 on interfaces: %s\n", interface_list);
	    exit(EXIT_FAILURE);
	}
    }

    /* determine local IP address */
    config_data.ip_address = find_first_ip(interface_list, 0);
    if (!config_data.ip_address)
	config_data.ip_address = strdup("127.0.0.1");

    /* prepare primary UDP socket for z21 communication */
    z21_data.sp = setup_udp_socket(&z21_data.spaddr, NULL, primary_port, UDP_READING);
    if (z21_data.sp < 0) {
	fprintf(stderr, "problem to setup primary UDP socket\n");
	exit(EXIT_FAILURE);
    }

    /* prepare secondary UDP socket for z21 communication */
    z21_data.ss = setup_udp_socket(&z21_data.ssaddr, NULL, secondary_port, UDP_READING);
    if (z21_data.ss < 0) {
	fprintf(stderr, "problem to setup secondary UDP socket\n");
	if (close(z21_data.sp) < 0)
	    fprintf(stderr, "error closing primary UDP socket: %s\n", strerror(errno));
	exit(EXIT_FAILURE);
    }

	if (strlen(ifr.ifr_name)) {
#ifndef NO_CAN
	using_can_interface = 1;
	/* prepare CAN socket */
	printf("ifr.ifr_name: >%s<\n", ifr.ifr_name);
	if ((z21_data.sc = socket(PF_CAN, SOCK_RAW, CAN_RAW)) < 0) {
	    fprintf(stderr, "error creating CAN socket: %s on >%s<\n", strerror(errno), ifr.ifr_name);
	    exit(EXIT_FAILURE);
	}
	caddr.can_family = AF_CAN;
	if (ioctl(z21_data.sc, SIOCGIFINDEX, &ifr) < 0) {
	    fprintf(stderr, "setup CAN socket error: %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
	caddr.can_ifindex = ifr.ifr_ifindex;

	if (bind(z21_data.sc, (struct sockaddr *)&caddr, caddrlen) < 0) {
	    fprintf(stderr, "error binding CAN socket: %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
#endif
    } else {
	int on = 1;
	/* prepare TCP client socket */
	if ((z21_data.st = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
	    fprintf(stderr, "can't create TCP socket: %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}

	memset(&z21_data.staddr, 0, sizeof z21_data.staddr);
	z21_data.staddr.sin_family = AF_INET;

	if (inet_aton(cs2addr, (struct in_addr *)&z21_data.staddr.sin_addr.s_addr) == 0) {
	    fprintf(stderr, "invalid address : %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}

	z21_data.staddr.sin_port = htons(MAERKLIN_PORT);

	if (connect(z21_data.st, (struct sockaddr *)&z21_data.staddr, sizeof z21_data.staddr)) {
	    fprintf(stderr, "can't connect to TCP socket : %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
	if (setsockopt(z21_data.st, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) < 0) {
	    fprintf(stderr, "error disabling Nagle - TCP_NODELAY on: %s\n", strerror(errno));
	    exit(EXIT_FAILURE);
	}
    }

    if (pthread_mutex_init(&lock, NULL)) {
	fprintf(stderr, "can't init mutex %s\n", strerror(errno));
	exit(EXIT_FAILURE);
    }
    if (!z21_data.foreground) {
	pid = fork();
	if (pid < 0)
	    exit(EXIT_FAILURE);
	if (pid > 0) {
	    printf("Going into background ...\n");
	    exit(EXIT_SUCCESS);
	}
    }
    if (config_db_init() != EXIT_SUCCESS)
	exit(EXIT_FAILURE);
    watch_fd = watch_config_directory(config_dir);
    if (watch_fd < 0)
	exit(EXIT_FAILURE);
    if (asprintf(&loco_file, "%s/%s", config_dir, loco_name) < 0) {
	fprintf(stderr, "can't alloc buffer for loco_name: %s\n", strerror(errno));
	exit(EXIT_FAILURE);
    }
    if (load_locomotives(loco_file) != EXIT_SUCCESS) {
	exit(EXIT_FAILURE);
    }
    v_printf(z21_data.foreground, "loco data: %u\n", z21_data.loco_number);
    if (z21_data.foreground) {
	print_locos_by_uid();
	printf("\n");
    }
    if (asprintf(&magnet_file, "%s/%s", config_dir, magnet_name) < 0) {
	fprintf(stderr, "can't alloc buffer for magnet_name: %s\n", strerror(errno));
	exit(EXIT_FAILURE);
    }

    load_magnets(magnet_file);
    v_printf(z21_data.foreground, "magnet data: %u\n", z21_data.magnet_number);

    /* send_xpn_locos(&z21_data, z21_data.foreground); */

    if (can_tx_start(using_can_interface ? z21_data.sc : z21_data.st, using_can_interface) != EXIT_SUCCESS)
	exit(EXIT_FAILURE);

    ret = pthread_create(&pth, NULL, z21_periodic_tasks, &z21_data);
    if (ret) {
	fprintf(stderr, "can't create periodic thread: %s\n", strerror(ret));
	exit(EXIT_FAILURE);
    }

    if (z21_app_config_sync_initialize(&config_data) != EXIT_SUCCESS) {
	fprintf(stderr, "Z21 app configuration synchronization initialization failed\n");
	exit(EXIT_FAILURE);
    }
    v_printf(z21_data.foreground, "Z21 app configuration synchronization started\n");














    while (1) {
	FD_ZERO(&readfds);
	FD_SET(z21_data.sp, &readfds);
	FD_SET(z21_data.ss, &readfds);
	max_fds = MAX(z21_data.sp, z21_data.ss);
	if (watch_fd >= 0) {
	    FD_SET(watch_fd, &readfds);
	    max_fds = MAX(max_fds, watch_fd);
	}
	if (!using_can_interface) {
	    FD_SET(z21_data.st, &readfds);
	    max_fds = MAX(max_fds, z21_data.st);
	} else {
	    FD_SET(z21_data.sc, &readfds);
	    max_fds = MAX(max_fds, z21_data.sc);
	}
#ifndef NO_XPN_TTY
	if (xpn_tty.fd) {
	    FD_SET(xpn_tty.fd, &readfds);
	    max_fds = MAX(max_fds, xpn_tty.fd);
	}
#endif
	if (select(max_fds + 1, &readfds, NULL, NULL, NULL) < 0) {
	    fprintf(stderr, "select error: %s\n", strerror(errno));
	    break;
	}
	if (watch_fd >= 0 && FD_ISSET(watch_fd, &readfds) &&
	    process_config_events(watch_fd, loco_file, magnet_file) != EXIT_SUCCESS)
	    break;
#ifndef NO_CAN
	if (using_can_interface && FD_ISSET(z21_data.sc, &readfds)) {
	    struct can_frame frame;
	    ssize_t n = read(z21_data.sc, &frame, sizeof frame);
	    if (n == sizeof frame) {
		/* Maerklin CAN uses extended data frames only */
		if (frame.can_dlc > CAN_MAX_DLEN) {
		    fprintf(stderr, "invalid CAN frame length: %u\n", frame.can_dlc);
		} else if ((frame.can_id & (CAN_EFF_FLAG | CAN_RTR_FLAG | CAN_ERR_FLAG)) == CAN_EFF_FLAG) {
		    unsigned char netframe[CAN_TCP_FRAME_SIZE];
		    can_to_frame(&frame, netframe);
		    print_net_frame(CAN_SRC_STRG, netframe, z21_data.foreground);
		    check_data_can(&z21_data, netframe, z21_data.foreground);
		}
	    } else if (n >= 0 || (errno != EINTR && errno != EAGAIN)) {
		fprintf(stderr, "CAN read error: %s\n", strerror(errno));
		break;
	    }
	}
#endif

	/* received a UDP packet on primary */
	if (FD_ISSET(z21_data.sp, &readfds)) {
	    memset(&src_addr, 0, sizeof src_addr);
	    slen = sizeof src_addr;
	    ret = recvfrom(z21_data.sp, z21_data.udpframe, MAXDG, MSG_TRUNC,
			   (struct sockaddr *)&src_addr, &slen);
	    if (ret < 0) {
		fprintf(stderr, "UDP read error: %s\n", strerror(errno));
		break;
	    } else {
		check_data_xpn(&z21_data, (size_t)ret, z21_data.foreground, &src_addr);
	    }
	}
	/* received a UDP packet on secondary */
	if (FD_ISSET(z21_data.ss, &readfds)) {
	    memset(&src_addr, 0, sizeof src_addr);
	    slen = sizeof src_addr;
	    ret = recvfrom(z21_data.ss, z21_data.udpframe, MAXDG, MSG_TRUNC,
			   (struct sockaddr *)&src_addr, &slen);
	    if (ret < 0) {
		fprintf(stderr, "UDP read error: %s\n", strerror(errno));
		break;
	    } else {
		check_data_xpn(&z21_data, (size_t)ret, z21_data.foreground, &src_addr);
	    }
	}

	if (!using_can_interface && FD_ISSET(z21_data.st, &readfds)) {
	    ssize_t n;
	    size_t read_pos = 0;
	    n = recv(z21_data.st, recvline + recv_used, sizeof recvline - recv_used, 0);
	    if (n > 0) {
		recv_used += (size_t)n;
		while (recv_used - read_pos >= CAN_TCP_FRAME_SIZE) {
		    print_net_frame(read_pos ? TCP_FORMATS_STRG : TCP_FORMAT_STRG,
				    &recvline[read_pos], z21_data.foreground);
		    check_data_can(&z21_data, &recvline[read_pos], z21_data.foreground);
		    read_pos += CAN_TCP_FRAME_SIZE;
		}
		recv_used -= read_pos;
		if (recv_used && read_pos)
		    memmove(recvline, recvline + read_pos, recv_used);
	    } else if (n == 0) {
		fprintf(stderr, "CAN gateway closed TCP connection");
		if (recv_used)
		    fprintf(stderr, " with %zu bytes of an incomplete frame", recv_used);
		fprintf(stderr, "\n");
		break;
	    } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
		fprintf(stderr, "CAN gateway TCP read error: %s\n", strerror(errno));
		break;
	    }
	}
#ifndef NO_XPN_TTY
	/* received a packet on XpressNet TTY interface */
	if (FD_ISSET(xpn_tty.fd, &readfds)) {
	    /* we are going to put the data into a standard frame */
	    ssize_t length = read(xpn_tty.fd, z21_data.udpframe + 4, MAXDG - 4);
	    if (length < 0) {
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
		    continue;
		fprintf(stderr, "XpressNet TTY read error: %s\n", strerror(errno));
		break;
	    }
	    if (length == 0) {
		fprintf(stderr, "XpressNet TTY connection closed\n");
		break;
	    }
	    to_le16(z21_data.udpframe, (uint16_t) length + 4);
	    z21_data.source = XPN_TTY_SOURCE;
	    z21_data.udpframe[2] = 0x40;
	    z21_data.udpframe[3] = 0;
	    check_data_xpn(&z21_data, (size_t)length + 4, z21_data.foreground, NULL);
	    z21_data.source = XPN_LAN_SOURCE;
	}
#endif
    }
    pthread_cancel(pth);
    pthread_join(pth, NULL);
    can_tx_stop();
    close(z21_data.sp);
    close(z21_data.ss);
    close(using_can_interface ? z21_data.sc : z21_data.st);
    if (watch_fd >= 0)
	close(watch_fd);
    config_db_close();
    /* if we reach this point, there was an error */
    return EXIT_FAILURE;
}
