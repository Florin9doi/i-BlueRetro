/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Bluetooth PAN, PANU role: BlueRetro connects to a NAP (a PC or a phone sharing its connection) and gets an IP
 * network through BNEP, which is passed to lwIP as an Ethernet interface. Used by the i-mode adaptor.
 *
 * Pairing: BlueRetro is discoverable and accepts connections from devices which aren't peripherals. The device that pairs with it
 * is stored as the NAP, BlueRetro connects to it from then on.
 */

#ifndef _BT_PAN_H_
#define _BT_PAN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

struct bt_dev;
struct bt_hci_pkt;

#ifdef CONFIG_BLUERETRO_IMODE

/* Classic Bluetooth name of BlueRetro in this build */
#define BT_PAN_DEVICE_NAME "i-Mode adapter"

void bt_pan_init(void);

/* Connects to the NAP soon, if not connected. Any context. */
void bt_pan_request_connect(void);

/* Called every 20 ms from the host task: starts connections. */
void bt_pan_poll(void);

/* The device of the PAN connection, or NULL if there is none. */
struct bt_dev *bt_pan_get_dev(void);
bool bt_pan_is_dev(const struct bt_dev *device);

/* Gateway address from DHCP, false while there is none. */
bool bt_pan_get_gateway(char *buf, size_t size);

/* A connection request: true if it is for the PAN (anything but a peripheral, which pairs as the NAP). */
bool bt_pan_conn_request(const uint8_t *bdaddr, const uint8_t *dev_class);

/* HCI events for the PAN device. */
void bt_pan_conn_complete(struct bt_dev *device, uint8_t status, uint16_t handle);
void bt_pan_auth_complete(struct bt_dev *device, uint8_t status);
/* A new link key was stored: the device is the NAP from now on. */
void bt_pan_link_key(struct bt_dev *device);
void bt_pan_encrypt_change(struct bt_dev *device, uint8_t status);
void bt_pan_disconnected(struct bt_dev *device);

/* L2CAP: the BNEP channel is configured, or closed. */
void bt_pan_l2cap_ready(struct bt_dev *device);
void bt_pan_l2cap_closed(struct bt_dev *device);

/* A complete L2CAP frame on the BNEP channel. */
void bt_pan_rx(struct bt_dev *device, const uint8_t *data, uint32_t len);

#else

static inline void bt_pan_poll(void) {}
static inline struct bt_dev *bt_pan_get_dev(void) { return NULL; }
static inline bool bt_pan_is_dev(const struct bt_dev *device) { (void)device; return false; }

#endif

#endif /* _BT_PAN_H_ */
