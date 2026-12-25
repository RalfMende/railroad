#ifndef CAN_TX_H
#define CAN_TX_H

#include <stddef.h>

#define CAN_TX_FRAME_SIZE 13
#define CAN_TX_CAPACITY 256

int can_tx_start(int fd, int socketcan);
int can_tx_enqueue(const unsigned char *frame, int verbose);
void can_tx_stop(void);

#endif
