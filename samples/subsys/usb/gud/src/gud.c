/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gud.h"
#include "gud_protocol.h"

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gud, LOG_LEVEL_INF);

#define BYTES_PER_PIXEL 2U
/* Nominal value, the panel is refreshed independently of the host */
#define REFRESH_RATE_HZ 60U

/*
 * The host announces each update with a GUD_REQ_SET_BUFFER request, then sends
 * the pixels on the bulk endpoint. The request is handled in the USB device
 * stack thread, the pixels are received and drawn by gud_process(). The host is
 * held off by NAKs until the buffer is ready to receive the next update.
 */
struct gud_update {
	uint16_t x;
	uint16_t y;
	uint16_t width;
	uint16_t height;
	uint32_t length;
};

struct gud_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor if0_out_ep;
	struct usb_ep_descriptor if0_hs_out_ep;
	struct usb_desc_header nil_desc;
};

struct gud_data {
	const struct device *display;
	struct gud_desc *desc;
	uint16_t width;
	uint16_t height;
	/* Display expects big-endian pixels */
	bool swap_bytes;
	/* Outcome of the previous request */
	uint8_t status;
};

/* Serializes display accesses of the USB device stack and main threads */
static K_MUTEX_DEFINE(gud_display_lock);
/* Only the most recent update is relevant */
K_MSGQ_DEFINE(gud_update_msgq, sizeof(struct gud_update), 1, sizeof(uint32_t));
/* Completed bulk transfers */
static K_FIFO_DEFINE(gud_rx_fifo);

/* Transfers are rounded up to a packet, which must fit at any speed */
UDC_STATIC_BUF_DEFINE(gud_pixels, ROUND_UP(CONFIG_SAMPLE_GUD_BUFFER_SIZE, 512));
UDC_BUF_POOL_DEFINE(gud_pool, 1, 0, sizeof(struct udc_buf_info), NULL);

static uint8_t gud_get_bulk_out(struct usbd_class_data *const c_data)
{
	struct gud_data *data = usbd_class_get_private(c_data);

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(usbd_class_get_ctx(c_data)) == USBD_SPEED_HS) {
		return data->desc->if0_hs_out_ep.bEndpointAddress;
	}

	return data->desc->if0_out_ep.bEndpointAddress;
}

static size_t gud_get_bulk_mps(struct usbd_class_data *const c_data)
{
	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(usbd_class_get_ctx(c_data)) == USBD_SPEED_HS) {
		return 512U;
	}

	return 64U;
}

static void gud_fill_mode(const struct gud_data *const data, struct gud_display_mode *const mode)
{
	const uint16_t width = sys_cpu_to_le16(data->width);
	const uint16_t height = sys_cpu_to_le16(data->height);

	/* The timings are not used, report them without any blanking */
	*mode = (struct gud_display_mode){
		.pixel_clock = sys_cpu_to_le32(
			DIV_ROUND_UP(data->width * data->height * REFRESH_RATE_HZ, MSEC_PER_SEC)),
		.hdisplay = width,
		.hsync_start = width,
		.hsync_end = width,
		.htotal = width,
		.vdisplay = height,
		.vsync_start = height,
		.vsync_end = height,
		.vtotal = height,
		.flags = sys_cpu_to_le32(GUD_MODE_FLAG_PREFERRED),
	};
}

static int gud_check_state(const struct gud_data *const data, const struct net_buf *const buf)
{
	const struct gud_state *state = (const void *)buf->data;

	if (buf->len < sizeof(*state)) {
		return -EINVAL;
	}

	if (sys_le16_to_cpu(state->mode.hdisplay) != data->width ||
	    sys_le16_to_cpu(state->mode.vdisplay) != data->height ||
	    state->format != GUD_PIXEL_FORMAT_RGB565 || state->connector != 0U) {
		return -EINVAL;
	}

	return 0;
}

static int gud_set_buffer(struct usbd_class_data *const c_data, const struct net_buf *const buf)
{
	const struct gud_set_buffer *req = (const void *)buf->data;
	struct gud_data *data = usbd_class_get_private(c_data);
	uint32_t x, y, width, height, length;
	struct gud_update update;

	if (buf->len < sizeof(*req) || req->compression != 0U) {
		return -EINVAL;
	}

	x = sys_le32_to_cpu(req->x);
	y = sys_le32_to_cpu(req->y);
	width = sys_le32_to_cpu(req->width);
	height = sys_le32_to_cpu(req->height);
	length = sys_le32_to_cpu(req->length);

	if (width == 0U || width > data->width || x > data->width - width || height == 0U ||
	    height > data->height || y > data->height - height ||
	    length != width * height * BYTES_PER_PIXEL || length > sizeof(gud_pixels)) {
		LOG_ERR("Invalid update %ux%u at %u,%u, %u bytes", width, height, x, y, length);
		return -EINVAL;
	}

	update = (struct gud_update){
		.x = x,
		.y = y,
		.width = width,
		.height = height,
		.length = length,
	};

	/* Drop the previous update if the host gave up on sending its pixels */
	k_msgq_purge(&gud_update_msgq);
	(void)usbd_ep_dequeue(usbd_class_get_ctx(c_data), gud_get_bulk_out(c_data));

	return k_msgq_put(&gud_update_msgq, &update, K_NO_WAIT);
}

static int gud_enable_display(struct gud_data *const data, const struct net_buf *const buf)
{
	int err;

	if (buf->len < 1U) {
		return -EINVAL;
	}

	k_mutex_lock(&gud_display_lock, K_FOREVER);
	if (buf->data[0] != 0U) {
		err = display_blanking_off(data->display);
	} else {
		err = display_blanking_on(data->display);
	}
	k_mutex_unlock(&gud_display_lock);

	/* Not all displays support blanking */
	return (err == -ENOSYS || err == -ENOTSUP) ? 0 : err;
}

static int gud_handle_set(struct usbd_class_data *const c_data,
			  const struct usb_setup_packet *const setup,
			  const struct net_buf *const buf)
{
	struct gud_data *data = usbd_class_get_private(c_data);

	switch (setup->bRequest) {
	case GUD_REQ_SET_CONNECTOR_FORCE_DETECT:
	case GUD_REQ_SET_STATE_COMMIT:
	case GUD_REQ_SET_CONTROLLER_ENABLE:
		/* Nothing to do for a single, always connected panel with a fixed mode */
		return 0;
	case GUD_REQ_SET_STATE_CHECK:
		return buf == NULL ? -EINVAL : gud_check_state(data, buf);
	case GUD_REQ_SET_BUFFER:
		return buf == NULL ? -EINVAL : gud_set_buffer(c_data, buf);
	case GUD_REQ_SET_DISPLAY_ENABLE:
		return buf == NULL ? -EINVAL : gud_enable_display(data, buf);
	default:
		return -ENOTSUP;
	}
}

static int gud_control_to_dev(struct usbd_class_data *const c_data,
			      const struct usb_setup_packet *const setup,
			      const struct net_buf *const buf)
{
	struct gud_data *data = usbd_class_get_private(c_data);
	int err;

	if (setup->RequestType.type != USB_REQTYPE_TYPE_VENDOR) {
		return -ENOTSUP;
	}

	if (setup->wLength != 0U && buf == NULL) {
		/* Allow the data OUT stage to be received */
		return 0;
	}

	err = gud_handle_set(c_data, setup, buf);
	switch (err) {
	case 0:
		data->status = GUD_STATUS_OK;
		break;
	case -ENOTSUP:
		data->status = GUD_STATUS_REQUEST_NOT_SUPPORTED;
		break;
	case -EINVAL:
		data->status = GUD_STATUS_INVALID_PARAMETER;
		break;
	default:
		data->status = GUD_STATUS_ERROR;
		break;
	}

	return err;
}

static struct net_buf *gud_control_to_host(struct usbd_class_data *const c_data,
					   const struct usb_setup_packet *const setup)
{
	struct gud_data *data = usbd_class_get_private(c_data);
	union {
		uint8_t byte;
		struct gud_display_descriptor desc;
		struct gud_connector_descriptor connector;
		struct gud_display_mode mode;
	} rsp;
	struct net_buf *buf;
	size_t len;

	if (setup->RequestType.type != USB_REQTYPE_TYPE_VENDOR) {
		return NULL;
	}

	switch (setup->bRequest) {
	case GUD_REQ_GET_STATUS:
		rsp.byte = data->status;
		len = sizeof(rsp.byte);
		break;
	case GUD_REQ_GET_DESCRIPTOR:
		rsp.desc = (struct gud_display_descriptor){
			.magic = sys_cpu_to_le32(GUD_DISPLAY_MAGIC),
			.version = GUD_DISPLAY_VERSION,
			.max_buffer_size = sys_cpu_to_le32(sizeof(gud_pixels)),
			.min_width = sys_cpu_to_le32(data->width),
			.max_width = sys_cpu_to_le32(data->width),
			.min_height = sys_cpu_to_le32(data->height),
			.max_height = sys_cpu_to_le32(data->height),
		};
		len = sizeof(rsp.desc);
		break;
	case GUD_REQ_GET_FORMATS:
		rsp.byte = GUD_PIXEL_FORMAT_RGB565;
		len = sizeof(rsp.byte);
		break;
	case GUD_REQ_GET_CONNECTORS:
		rsp.connector = (struct gud_connector_descriptor){
			.connector_type = GUD_CONNECTOR_TYPE_PANEL,
		};
		len = sizeof(rsp.connector);
		break;
	case GUD_REQ_GET_CONNECTOR_STATUS:
		rsp.byte = GUD_CONNECTOR_STATUS_CONNECTED;
		len = sizeof(rsp.byte);
		break;
	case GUD_REQ_GET_CONNECTOR_MODES:
		gud_fill_mode(data, &rsp.mode);
		len = sizeof(rsp.mode);
		break;
	case GUD_REQ_GET_PROPERTIES:
	case GUD_REQ_GET_CONNECTOR_PROPERTIES:
	case GUD_REQ_GET_CONNECTOR_EDID:
		/* An empty response means that there are none */
		len = 0U;
		break;
	default:
		data->status = GUD_STATUS_REQUEST_NOT_SUPPORTED;
		return NULL;
	}

	len = min(len, setup->wLength);
	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		data->status = GUD_STATUS_ERROR;
		return NULL;
	}

	net_buf_add_mem(buf, &rsp, len);
	data->status = GUD_STATUS_OK;

	return buf;
}

static int gud_request(struct usbd_class_data *const c_data, struct net_buf *const buf,
		       const int err)
{
	if (err != 0) {
		/* Cancelled, do not draw partial data */
		net_buf_reset(buf);
	}

	k_fifo_put(&gud_rx_fifo, buf);

	return 0;
}

static void gud_disable(struct usbd_class_data *const c_data)
{
	k_msgq_purge(&gud_update_msgq);
}

static int gud_class_init(struct usbd_class_data *const c_data)
{
	return 0;
}

/* clang-format off */
static struct gud_desc gud_descriptors = {
	.if0 = {
		.bLength = sizeof(struct usb_if_descriptor),
		.bDescriptorType = USB_DESC_INTERFACE,
		.bInterfaceNumber = 0,
		.bAlternateSetting = 0,
		.bNumEndpoints = 1,
		.bInterfaceClass = USB_BCC_VENDOR,
		.bInterfaceSubClass = 0,
		.bInterfaceProtocol = 0,
		.iInterface = 0,
	},

	.if0_out_ep = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x01,
		.bmAttributes = USB_EP_TYPE_BULK,
		.wMaxPacketSize = sys_cpu_to_le16(64U),
		.bInterval = 0x00,
	},

	.if0_hs_out_ep = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x01,
		.bmAttributes = USB_EP_TYPE_BULK,
		.wMaxPacketSize = sys_cpu_to_le16(512U),
		.bInterval = 0x00,
	},

	/* Termination descriptor */
	.nil_desc = {
		.bLength = 0,
		.bDescriptorType = 0,
	},
};
/* clang-format on */

static const struct usb_desc_header *const gud_fs_desc[] = {
	(struct usb_desc_header *)&gud_descriptors.if0,
	(struct usb_desc_header *)&gud_descriptors.if0_out_ep,
	(struct usb_desc_header *)&gud_descriptors.nil_desc,
};

static const struct usb_desc_header *const gud_hs_desc[] = {
	(struct usb_desc_header *)&gud_descriptors.if0,
	(struct usb_desc_header *)&gud_descriptors.if0_hs_out_ep,
	(struct usb_desc_header *)&gud_descriptors.nil_desc,
};

static const void *gud_get_desc(struct usbd_class_data *const c_data, const enum usbd_speed speed)
{
	if (USBD_SUPPORTS_HIGH_SPEED && speed == USBD_SPEED_HS) {
		return gud_hs_desc;
	}

	return gud_fs_desc;
}

static const struct usbd_class_api gud_api = {
	.control_to_dev = gud_control_to_dev,
	.control_to_host = gud_control_to_host,
	.request = gud_request,
	.disable = gud_disable,
	.init = gud_class_init,
	.get_desc = gud_get_desc,
};

static struct gud_data gud_instance = {
	.display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display)),
	.desc = &gud_descriptors,
};

USBD_DEFINE_CLASS(gud, &gud_api, &gud_instance, NULL);

static int gud_receive(struct usbd_class_data *const c_data, const struct gud_update *const update,
		       struct net_buf **const buf)
{
	/*
	 * The transfer ends either with a short packet or when the buffer is
	 * full, the size must therefore be the length rounded up to a packet.
	 */
	const size_t size = ROUND_UP(update->length, gud_get_bulk_mps(c_data));
	struct udc_buf_info *bi;
	int err;

	*buf = net_buf_alloc_with_data(&gud_pool, gud_pixels, size, K_NO_WAIT);
	if (*buf == NULL) {
		return -ENOMEM;
	}

	net_buf_reset(*buf);
	bi = udc_get_buf_info(*buf);
	bi->ep = gud_get_bulk_out(c_data);

	err = usbd_ep_enqueue(c_data, *buf);
	if (err != 0) {
		net_buf_unref(*buf);
		return err;
	}

	*buf = k_fifo_get(&gud_rx_fifo, K_FOREVER);

	return 0;
}

void gud_process(void)
{
	struct gud_data *data = &gud_instance;
	struct display_buffer_descriptor desc;
	struct gud_update update;
	struct net_buf *buf;
	int err;

	err = k_msgq_get(&gud_update_msgq, &update, K_FOREVER);
	if (err != 0) {
		/* Purging the queue also wakes up the reader */
		return;
	}

	err = gud_receive(&gud, &update, &buf);
	if (err != 0) {
		LOG_ERR("Failed to receive update (%d)", err);
		return;
	}

	if (buf->len != update.length) {
		LOG_WRN("Incomplete update, %u of %u bytes", buf->len, update.length);
		net_buf_unref(buf);
		return;
	}

	if (data->swap_bytes) {
		for (size_t i = 0; i < buf->len; i += BYTES_PER_PIXEL) {
			sys_mem_swap(&buf->data[i], BYTES_PER_PIXEL);
		}
	}

	desc = (struct display_buffer_descriptor){
		.buf_size = buf->len,
		.width = update.width,
		.height = update.height,
		.pitch = update.width,
	};

	k_mutex_lock(&gud_display_lock, K_FOREVER);
	err = display_write(data->display, update.x, update.y, &desc, buf->data);
	k_mutex_unlock(&gud_display_lock);
	if (err != 0) {
		LOG_ERR("Failed to write to display (%d)", err);
	}

	net_buf_unref(buf);
}

int gud_init(void)
{
	struct gud_data *data = &gud_instance;
	struct display_capabilities caps;

	if (!device_is_ready(data->display)) {
		LOG_ERR_DEVICE_NOT_READY(data->display);
		return -ENODEV;
	}

	display_get_capabilities(data->display, &caps);

	if (caps.current_pixel_format != PIXEL_FORMAT_RGB_565 &&
	    caps.current_pixel_format != PIXEL_FORMAT_RGB_565X) {
		if (display_set_pixel_format(data->display, PIXEL_FORMAT_RGB_565) != 0 &&
		    display_set_pixel_format(data->display, PIXEL_FORMAT_RGB_565X) != 0) {
			LOG_ERR("Display does not support RGB565");
			return -ENOTSUP;
		}

		display_get_capabilities(data->display, &caps);
	}

	if (caps.x_resolution * BYTES_PER_PIXEL > sizeof(gud_pixels)) {
		LOG_ERR("Buffer is too small for a line of %u pixels", caps.x_resolution);
		return -ENOMEM;
	}

	data->width = caps.x_resolution;
	data->height = caps.y_resolution;
	data->swap_bytes = caps.current_pixel_format == PIXEL_FORMAT_RGB_565X;

	LOG_INF("Display %s, %ux%u", data->display->name, data->width, data->height);

	return 0;
}
