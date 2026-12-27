/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GUD_H_
#define GUD_H_

/*
 * Get the display ready to be exposed to the host. Must be called before the
 * USB device support is enabled.
 */
int gud_init(void);

/* Receive one display update from the host and draw it. */
void gud_process(void);

#endif /* GUD_H_ */
