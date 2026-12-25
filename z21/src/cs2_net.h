/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return.
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

#ifndef _CS2_NET_H_
#define _CS2_NET_H_

#include <netinet/in.h>

#define MAXLINE       		256

extern const unsigned char MS_POWER_ON[13];
extern const unsigned char MS_POWER_OFF[13];
extern const unsigned char MS_SYSTEM_HALT[13];
extern const unsigned char MS_SYSTEM_STATUS[13];
extern const unsigned char MS_PING[13];
extern const unsigned char MS_LOCO_DRIVE[13];
extern const unsigned char MS_LOCO_DIRECTION[13];
extern const unsigned char MS_LOCO_FUNCTION[13];
extern const unsigned char MS_TURNOUT[13];

struct in_addr find_cs2(char *broadcast_ip, int retries);

#endif /* _CS2_NET_H_ */
