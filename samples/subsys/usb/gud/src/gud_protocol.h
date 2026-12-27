/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Subset of the GUD (Generic USB Display) protocol used by this sample. The
 * protocol is defined by include/drm/gud.h in the Linux kernel. All fields are
 * little-endian.
 */

#ifndef GUD_PROTOCOL_H_
#define GUD_PROTOCOL_H_

#include <stdint.h>

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* Vendor requests, addressed to the interface */
#define GUD_REQ_GET_STATUS                 0x00
#define GUD_REQ_GET_DESCRIPTOR             0x01
#define GUD_REQ_GET_FORMATS                0x40
#define GUD_REQ_GET_PROPERTIES             0x41
#define GUD_REQ_GET_CONNECTORS             0x50
#define GUD_REQ_GET_CONNECTOR_PROPERTIES   0x51
#define GUD_REQ_SET_CONNECTOR_FORCE_DETECT 0x53
#define GUD_REQ_GET_CONNECTOR_STATUS       0x54
#define GUD_REQ_GET_CONNECTOR_MODES        0x55
#define GUD_REQ_GET_CONNECTOR_EDID         0x56
#define GUD_REQ_SET_BUFFER                 0x60
#define GUD_REQ_SET_STATE_CHECK            0x61
#define GUD_REQ_SET_STATE_COMMIT           0x62
#define GUD_REQ_SET_CONTROLLER_ENABLE      0x63
#define GUD_REQ_SET_DISPLAY_ENABLE         0x64

/* Outcome of the previous request, reported by GUD_REQ_GET_STATUS */
#define GUD_STATUS_OK                    0x00
#define GUD_STATUS_REQUEST_NOT_SUPPORTED 0x02
#define GUD_STATUS_INVALID_PARAMETER     0x04
#define GUD_STATUS_ERROR                 0x05

#define GUD_DISPLAY_MAGIC   0x1d50614dUL
#define GUD_DISPLAY_VERSION 1U

#define GUD_PIXEL_FORMAT_RGB565 0x40

#define GUD_CONNECTOR_TYPE_PANEL       0U
#define GUD_CONNECTOR_STATUS_CONNECTED 1U

#define GUD_MODE_FLAG_PREFERRED BIT(10)

struct gud_display_descriptor {
	uint32_t magic;
	uint8_t version;
	uint32_t flags;
	uint8_t compression;
	uint32_t max_buffer_size;
	uint32_t min_width;
	uint32_t max_width;
	uint32_t min_height;
	uint32_t max_height;
} __packed;

struct gud_connector_descriptor {
	uint8_t connector_type;
	uint32_t flags;
} __packed;

struct gud_display_mode {
	/* Pixel clock in kHz */
	uint32_t pixel_clock;
	uint16_t hdisplay;
	uint16_t hsync_start;
	uint16_t hsync_end;
	uint16_t htotal;
	uint16_t vdisplay;
	uint16_t vsync_start;
	uint16_t vsync_end;
	uint16_t vtotal;
	uint32_t flags;
} __packed;

/* Followed by the properties, if the device reports any */
struct gud_state {
	struct gud_display_mode mode;
	uint8_t format;
	uint8_t connector;
} __packed;

struct gud_set_buffer {
	uint32_t x;
	uint32_t y;
	uint32_t width;
	uint32_t height;
	/* Length in bytes of the bulk transfer that follows */
	uint32_t length;
	uint8_t compression;
	uint32_t compressed_length;
} __packed;

#endif /* GUD_PROTOCOL_H_ */
