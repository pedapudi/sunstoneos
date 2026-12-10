#ifndef SUNSTONE_LWIP_PORT_H
#define SUNSTONE_LWIP_PORT_H

void sunstone_reass_advance(unsigned ticks);
unsigned sunstone_reass_next_ticks(void);
void sunstone_reass_clear(void);

#endif
