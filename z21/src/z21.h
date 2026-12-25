/*
 * base on:
 * Z21type.h
 * Created on: 16.04.2015
 *
 * Copyright (c) by Philipp Gahtow, year 2015
*/

/* Z21 LAN protocol specification */

#ifndef _Z21_H_
#define _Z21_H_

#include <stdint.h>
#include <netinet/in.h>

#define MAX(a,b)		((a) > (b) ? (a) : (b))
#define MAXDG			4096	/* maximum datagram size */
#define MAXIPLEN		40	/* maximum IP string length */
#define PRIMARY_UDP_PORT	21105
#define SECONDARY_UDP_PORT	21106
#define MAERKLIN_PORT		15731
#define MAXSIZE			16384
#define XPN_LAN_SOURCE		0
#define XPN_TTY_SOURCE		1


/* offset for the Z21 loco number
   0x0000 - 0x007F mm2_prg   Adresse + 0x0000
   0x0080 - 0x00FF mm2_dil   Adresse + 0x0080
     1000 -   4999 mfx       Adresse +   1000
     5000 -   9999 dcc       Adresse +   5000
*/

#define MM1_Z21EMU_OFFSET	0x0000
#define MFX_Z21EMU_OFFSET	0x0100
#define DCC_Z21EMU_OFFSET	0x2000

#define v_printf(verbose, ...) \
	do { if ((verbose)) { printf(__VA_ARGS__);} } while (0)

#define vas_printf(verbose, ...) \
	do { if ((verbose)) { asprintf(__VA_ARGS__);} } while (0)

struct z21data_t {
    int type;
    uint16_t length;
    uint16_t header;
    uint8_t *data;
};

struct z21_data_t {
    struct sockaddr_in spaddr;
    struct sockaddr_in ssaddr;
    struct sockaddr_in scaddr;
    struct sockaddr_in staddr;
    struct sockaddr_in client;	/* sender of the last UDP request */
    uint32_t bcf;
    int source;
    int sp;
    int ss;
    int sc;
    int st;
    int foreground;
    int turnout_enable;
    int turnout_type;
    int power;
    int emergency_stop;
    int short_circuit;
    /* last values reported by the Gleisbox */
    uint32_t gleisbox_uid;
    int16_t main_current;	/* mA */
    int16_t prog_current;	/* mA */
    int16_t temperature;	/* degree Celsius */
    uint16_t voltage;		/* mV */
    uint16_t loco_number;
    uint16_t magnet_number;
    char *format;
    unsigned char udpframe[MAXDG];
};

struct z21_config_data_t {
    int verbose;
    struct in_addr cs2_ip;
    int auto_timeout;
    char *name;
    char *directory;
    char *filename;
    char *config_dir;
    const char *icons_dir;
    char *ip_address;
};

#define LAN_GET_SERIAL_NUMBER		0x10
#define LAN_GET_CODE			0x18
#define LAN_GET_HWINFO			0x1A
#define LAN_LOGOFF			0x30
#define LAN_X_HEADER			0x40
#define LAN_X_GET_VERSION		0x21
#define LAN_X_GET_STATUS		0x24
#define LAN_X_SET_TRACK_POWER_OFF	0x80
#define LAN_X_SET_TRACK_POWER_ON	0x81
#define LAN_X_BC_TRACK_POWER		0x61
#define LAN_X_UNKNOWN_COMMAND		0x61
#define LAN_X_STATUS_CHANGED		0x62
#define LAN_X_SET_STOP			0x80  //AW: LAN_X_BC_STOPPED
#define LAN_X_BC_STOPPED		0x81
#define LAN_X_GET_FIRMWARE_VERSION	0xF1  //AW: 0xF3
#define LAN_SET_BROADCASTFLAGS		0x50
#define LAN_GET_BROADCASTFLAGS		0x51
#define LAN_SYSTEMSTATE_DATACHANGED	0x84
#define LAN_SYSTEMSTATE_GETDATA		0x85  //AW: LAN_SYSTEMSTATE_DATACHANGED
#define LAN_GET_LOCOMODE		0x60
#define LAN_SET_LOCOMODE		0x61
#define LAN_GET_TURNOUTMODE		0x70
#define LAN_SET_TURNOUTMODE		0x71
#define LAN_X_GET_LOCO_INFO		0xE3
#define LAN_X_SET_LOCO			0xE4  //X-Header
#define LAN_X_SET_LOCO_FUNCTION		0xF8  //DB0
#define LAN_X_LOCO_INFO			0xEF
#define LAN_X_GET_TURNOUT_INFO		0x43 
#define LAN_X_SET_TURNOUT		0x53
#define LAN_X_TURNOUT_INFO		0x43 
#define LAN_X_CV_READ			0x23
#define LAN_X_CV_WRITE			0x24
#define LAN_X_CV_NACK_SC		0x61
#define LAN_X_CV_NACK			0x61
#define LAN_X_CV_RESULT			0x64
#define LAN_RMBUS_DATACHANGED		0x80
#define LAN_RMBUS_GETDATA		0x81
#define LAN_RMBUS_PROGRAMMODULE		0x82

#define LAN_RAILCOM_DATACHANGED		0x88
#define LAN_RAILCOM_GETDATA		0x89

#define LAN_LOCONET_Z21_RX		0xA0
#define LAN_LOCONET_Z21_TX		0xA1
#define LAN_LOCONET_FROM_LAN		0xA2
#define LAN_LOCONET_DISPATCH_ADDR	0xA3
#define LAN_LOCONET_DETECTOR		0xA4

#define LAN_X_CV_POM			0xE6 	/* X-Header */

/* since Z21 FW Version 1.23	*/
#define LAN_X_MM_WRITE_BYTE		0x24

/* ab Z21 FW Version 1.25	*/
#define LAN_X_DCC_READ_REGISTER		0x22
#define LAN_X_DCC_WRITE_REGISTER	0x23

/**************************************************************/
/* Z21 frame: DataLen (LE16), Header (LE16), Data.
 * X-BUS frames (LAN_X_HEADER) end with an XOR byte over Data.
 */
#define Z21_HEADER_SIZE			4
#define Z21_MAX_FRAME_SIZE		64

/* initializers for multi byte fields */
#define Z21_LE16(v)			((v) & 0xFF), (((v) >> 8) & 0xFF)
#define Z21_BE16(v)			(((v) >> 8) & 0xFF), ((v) & 0xFF)
#define Z21_LE32(v)			Z21_LE16(v), Z21_LE16((v) >> 16)

/* identity reported to the clients */
#define Z21_SERIAL_NUMBER		0x0002C14D
#define Z21_HW_TYPE			0x00000201	/* black Z21 (2013) */
#define Z21_FIRMWARE_VERSION		0x0148		/* BCD: 1.48 */
#define Z21_XBUS_VERSION		0x03
#define Z21_COMMAND_STATION_ID		0x00
#define Z21_CODE_NO_LOCK		0x00

/* replies: X-Header and DB0 */
#define LAN_X_VERSION			0x63
#define LAN_X_VERSION_DB0		0x21
#define LAN_X_STATUS_CHANGED_DB0	0x22
#define LAN_X_FIRMWARE_VERSION		0xF3
#define LAN_X_FIRMWARE_VERSION_DB0	0x0A
#define LAN_X_LOCO_NAME			0xE5		/* plus name length */
#define LAN_X_LOCO_NAME_DB0		0xF1
#define LAN_X_BC_TRACK_POWER_OFF_DB0	0x00
#define LAN_X_BC_TRACK_POWER_ON_DB0	0x01
#define LAN_X_BC_STOPPED_DB0		0x00

#define Z21_LOCO_NAME_LENGTH		10
#define Z21_LOCO_STEPS_128		0x04
#define Z21_DETECTOR_TYPE_OCCUPANCY	0x01

/* CentralState */
#define Z21_CS_EMERGENCY_STOP		0x01
#define Z21_CS_TRACK_VOLTAGE_OFF	0x02
#define Z21_CS_SHORT_CIRCUIT		0x04

/* SystemState capabilities */
#define Z21_CAP_DCC			0x01
#define Z21_CAP_MM			0x02
#define Z21_CAP_LOCO_CMDS		0x10
#define Z21_CAP_ACCESSORY_CMDS		0x20

/* undocumented requests of the Z21 app and their fixed replies */
#define LAN_GET_STORE1			0x12
#define LAN_GET_STORE2			0x16
#define Z21_STORE1_DATA { 0x01, 0x00, 0x01, 0x03, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 }
#define Z21_STORE2_DATA { 0x19, 0x06, 0x07, 0x01, 0x05, 0x14, 0x88, 0x13, \
			  0x10, 0x27, 0x32, 0x00, 0x50, 0x46, 0x20, 0x4E }

/**************************************************************/
/* Z21 BC Flags (LAN_SET_BROADCASTFLAGS, little endian) */
#define Z21bcNone		0x00000000
#define Z21bcAll		0x00000001	/* Fahren und Schalten */
#define Z21bcRBus		0x00000002
#define Z21bcRailcom		0x00000004
#define Z21bcSystemInfo		0x00000100
#define Z21bcNetAll		0x00010000	/* Alles, auch alle Loks ohne vorher die Lokadresse abonnieren zu muesen (fuer PC Steuerung) */
#define Z21bcCanBooster		0x00020000
#define Z21bcRailcomAll		0x00040000
#define Z21bcCanDetector	0x00080000
#define Z21bcLocoNet		0x01000000	/* LocoNet Meldungen an LAN Client weiterleiten (ohne Loks und Weichen) */
#define Z21bcLocoNetLocos	0x02000000	/* Lok-spezifische LocoNet Meldungen an LAN Client weiterleiten */
#define Z21bcLocoNetSwitches	0x04000000	/* Weichen-spezifische LocoNet Meldungen an LAN Client weiterleiten */
#define Z21bcLocoNetGBM		0x08000000	/* Status-Meldungen von Gleisbesetztmeldern am LocoNet-Bus */

//-----------------------------------------

#endif /* _Z21_H_ */
