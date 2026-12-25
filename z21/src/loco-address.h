#ifndef LOCO_ADDRESS_H
#define LOCO_ADDRESS_H

#include <stdint.h>

uint16_t loco_address_mapping(uint16_t uid);
uint16_t loco_address_demapping(uint16_t address);

#endif
