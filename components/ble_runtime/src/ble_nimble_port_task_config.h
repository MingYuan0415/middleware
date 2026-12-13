#ifndef __BLE_NIMBLE_PORT_TASK_CONFIG_H__
#define __BLE_NIMBLE_PORT_TASK_CONFIG_H__

/* The deadline sweep can synchronously retire an indication flow and retain
 * provisional-bond cleanup. That path crosses the TX scheduler, link service,
 * and NimBLE store helpers, so the owner needs substantially more than the
 * 1 KiB suitable for a timer-only task. */
#define BLE_NIMBLE_PORT_LINK_TIMER_STACK_BYTES 4096U

_Static_assert(BLE_NIMBLE_PORT_LINK_TIMER_STACK_BYTES >= 4096U,
               "Link timer stack must retain the audited Security cleanup floor");

#endif /* __BLE_NIMBLE_PORT_TASK_CONFIG_H__ */
