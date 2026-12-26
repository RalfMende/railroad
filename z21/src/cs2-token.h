/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _CS2_TOKEN_H_
#define _CS2_TOKEN_H_

enum {
    L00_DEVICES = 0,
    L00_TRACK_PAGE,
    L00_TRACK,
    L00_LOCO_SHORT,
    L00_LOCO,
    L00_LOCO_NUMBER,
    L00_MAGNET,
    L00_ATRACK,
    L0_DEVICE,
    L0_LOCO,
    L0_LOC,
    L0_ATRACK,
    L0_VERSION,
    L0_SESSION,
    L0_ITEM,
    L0_ELEMENT,
    L0_SIZE,
    L0_LAST_USED,
    L0_PAGE
};

const char *l0_token [] = {
    "[geraete]",
    "[gleisbildseite]",
    "[gleisbild]",
    "[lok]",
    "[lokomotive]",
    "[numloks]",
    "[magnetartikel]",
    "[fahrstrassen]",
    "device",
    "lokomotive",
    "lok",
    "fahrstrasse",
    "version",
    "session",
    "artikel",
    "element",
    "groesse",
    "zuletztBenutzt",
    "seite",
    "\0"
};

enum {
    L1_DV = 0,
    L1_FUNCTION,
    L1_FUNCTION2,
    L1_FCT,
    L1_FCT2,
    L1_MFXADR,
    L1_MAJOR,
    L1_MINOR,
    L1_ID,
    L1_UID,
    L1_NICKNAME,
    L1_RECOGNITION,
    L1_DIRECTION,
    L1_CHANNEL,
    L1_VALUE,
    L1_NR,
    L1_VELOCITY,
    L1_ADDRESS,
    L1_SID,
    L1_MFXUID,
    L1_SYMBOL,
    L1_ICON,
    L1_AV,
    L1_BV,
    L1_VOLUME,
    L1_PROGMASK,
    L1_VMIN,
    L1_VMAX,
    L1_XPROT,
    L1_XPROTOCOL,
    L1_LOCATION,
    L1_JOURNEY,
    L1_TMAX,
    L1_SPM,
    L1_FT,
    L1_MFXTYPE,
    L1_NAME,
    L1_SURNAME,
    L1_TYPE,
    L1_ROTATION,
    L1_ITEM,
    L1_XOFFSET,
    L1_YOFFSET,
    L1_WIDTH,
    L1_HEIGHT,
    L1_TEXT,
    L1_STATE,
    L1_DEVICEID,
    L1_INTRACTION,
    L1_DECODER,
    L1_DECODER_TYPE,
    L1_SWITCHTIME,
    L1_POSITION,
    L1_ODD
};

const char *l1_token [] = {
    " .dv",
    " .funktionen",
    " .funktionen_2",
    " .fkt",
    " .fkt2",
    " .mfxAdr",
    " .major=",
    " .minor=",
    " .id=",
    " .uid=",
    " .nickname=",
    " .kennung=",
    " .richtung=",
    " .kanal=",
    " .wert=",
    " .nr=",
    " .velocity=",
    " .adresse=",
    " .sid=",
    " .mfxuid=",
    " .symbol=",
    " .icon=",
    " .av=",
    " .bv=",
    " .volume=",
    " .progmask=",
    " .vmin=",
    " .vmax=",
    " .xprot=",
    " .xprotokoll=",
    " .stand=",
    " .fahrt=",
    " .tachomax=",
    " .spm=",
    " .ft=",
    " .mfxtyp=",
    " .name=",
    " .vorname=",
    " .typ=",
    " .drehung=",
    " .artikel=",
    " .xoffset=",
    " .yoffset=",
    " .width=",
    " .height=",
    " .text=",
    " .zustand=",
    " .deviceId=",
    " .inTraktion=",
    " .decoder=",
    " .dectyp=",
    " .schaltzeit=",
    " .stellung=",
    " .ungerade=",
    "\0"
};

/* TODO : use strlen macro */
#define L1_DV_LENGTH		5
#define L1_MAJOR_LENGTH		8
#define L1_MINOR_LENGTH		8
#define L1_ID_LENGTH		5
#define L1_UID_LENGTH		6
#define L1_NICKNAME_LENGTH	11
#define L1_RECOGNITION_LENGTH	10
#define L1_DIRECTION_LENGTH	11
#define L1_CHANNEL_LENGTH	8
#define L1_VALUE_LENGTH		7
#define L1_NR_LENGTH		5
#define L1_VELOCITY_LENGTH	11
#define L1_ADDRESS_LENGTH	10
#define L1_SID_LENGTH		6
#define L1_MFXUID_LENGTH	9
#define L1_SYMBOL_LENGTH	9
#define L1_ICON_LENGTH		7
#define L1_AV_LENGTH		5
#define L1_BV_LENGTH		5
#define L1_VOLUME_LENGTH	9
#define L1_PROGMASK_LENGTH	11
#define L1_VMIN_LENGTH		7
#define L1_VMAX_LENGTH		7
#define L1_XPROT_LENGTH		8
#define L1_XPROTOCOL_LENGTH	13
#define L1_LOCATION_LENGTH	8
#define L1_JOURNEY_LENGTH	8
#define L1_TMAX_LENGTH		11
#define L1_SPM_LENGTH		6
#define L1_FT_LENGTH		5
#define L1_MFXTYPE_LENGTH	9
#define L1_NAME_LENGTH		7
#define L1_SURNAME_LENGTH	10
#define L1_TYPE_LENGTH		6
#define L1_ROTATION_LENGTH	10
#define L1_ITEM_LENGTH		10
#define L1_XOFFSET_LENGTH	10
#define L1_YOFFSET_LENGTH	10
#define L1_WIDTH_LENGTH		8
#define L1_HEIGHT_LENGTH	9
#define L1_TEXT_LENGTH		7
#define L1_STATE_LENGTH		10
#define L1_DEVICEID_LENGTH	11
#define L1_INTRACTION_LENGTH	13
#define L1_DECODER_LENGTH	10
#define L1_DECODER_TYPE_LENGTH	9
#define L1_SWITCHTIME_LENGTH	13
#define L1_POSITION_LENGTH	11
#define L1_ODD_LENGTH		11

enum {
    L2_NUMBER = 0,
    L2_TYPE,
    L2_TYPE2,
    L2_DURATION,
    L2_DURATION2,
    L2_VALUE,
    L2_VALUE2,
    L2_TARGET,
    L2_NAME,
    L2_ADDRESS,
    L2_XCEL,
    L2_SPEEDTABLE,
    L2_VOLUME,
    L2_NUMFUNCTION,
    L2_FUNCTION,
    L2_FORWARD,
    L2_BACKWARD
};
    
const char *l2_token [] = {
    " ..nr=",
    " ..typ=",
    " ..typ2=",
    " ..dauer=",
    " ..dauer2=",
    " ..wert=",
    " ..wert2=",
    " ..target=",
    " ..name",
    " ..addr=",
    " ..xcel=",
    " ..speedtable=",
    " ..volume=",
    " ..numfunc=",
    " ..func=",
    " ..vorwaerts=",
    " ..rueckwaerts=",
    "\0"
};

/* TODO : use strlen macro */
#define L2_NUMBER_LENGTH	6
#define L2_TYPE_LENGTH		7
#define L2_TYPE2_LENGTH		8
#define L2_DURATION_LENGTH	9
#define L2_DURATION2_LENGTH	10
#define L2_VALUE_LENGTH		8
#define L2_VALUE2_LENGTH	9
#define L2_TARGET_LENGTH	10
#define L2_NAME_LENGTH		7
#define L2_ADDRESS_LENGTH	8
#define L2_XCEL_LENGTH		8
#define L2_SPEEDTABLE_LENGTH	14
#define L2_VOLUME_LENGTH	10
#define L2_NUMFUNCTION_LENGTH	11
#define L2_FUNCTION_LENGTH	8
#define L2_FOWARD_LENGTH	13
#define L2_BACKWARD_LENGTH	15

#endif /* _CS2_TOKEN_H_ */
