#ifndef MODBUS_TCP_SLAVE_H
#define MODBUS_TCP_SLAVE_H

#include <stdint.h>

/**
 * Start the Modbus TCP slave listener.
 *
 * @param unit Modbus unit ID (1..247)
 * @return 0 on success, -EINVAL if unit is out of range
 */
int modbus_slave_start(uint8_t unit);

#endif /* MODBUS_TCP_SLAVE_H */
