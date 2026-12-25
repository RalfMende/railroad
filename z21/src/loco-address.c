#include "loco-address.h"

uint16_t loco_address_mapping(uint16_t uid) {
    if (uid >= 0xc000)
	return uid - 0xc000 + 5000;
    if (uid >= 0x4000)
	return uid - 0x4000 + 1000;
    return uid;
}

uint16_t loco_address_demapping(uint16_t z21app_address) {
    if (z21app_address >= 5000)
	return z21app_address - 5000 + 0xc000;
    if (z21app_address >= 1000)
	return z21app_address - 1000 + 0x4000;
    return z21app_address;
}
