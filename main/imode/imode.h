/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * i-mode adaptor (SCPH-10180) emulation for the PS2. The port commands are handled in imode_dev.c, the HTTP traffic
 * goes through the Bluetooth PAN link (bluetooth/pan.c) to the replacement server.
 */

#ifndef _IMODE_H_
#define _IMODE_H_

#include "sdkconfig.h"

#ifdef CONFIG_BLUERETRO_IMODE

/* Index of the controller port with the adaptor */
#define IMODE_PORT_ID (CONFIG_BLUERETRO_IMODE_PORT - 1)

void imode_init(void);

#endif

#endif /* _IMODE_H_ */
