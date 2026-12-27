/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gud.h>
#include <gud_protocol.h>
#include <sample_usbd.h>
#include <usbh_ch9.h>
#include <usbh_device.h>

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/ztest.h>

#define TEST_WIDTH   DT_PROP(DT_NODELABEL(test_display), width)
#define TEST_HEIGHT  DT_PROP(DT_NODELABEL(test_display), height)
#define TEST_BULK_EP 0x01

USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

static uint16_t framebuffer[TEST_HEIGHT][TEST_WIDTH];
static bool blanked;
static K_SEM_DEFINE(written, 0, 1);

static int test_display_write(const struct device *dev, const uint16_t x, const uint16_t y,
			      const struct display_buffer_descriptor *desc, const void *buf)
{
	const uint16_t *pixels = buf;

	for (size_t row = 0; row < desc->height; row++) {
		memcpy(&framebuffer[y + row][x], &pixels[row * desc->pitch],
		       desc->width * sizeof(*pixels));
	}

	k_sem_give(&written);

	return 0;
}

static int test_display_blanking_on(const struct device *dev)
{
	blanked = true;

	return 0;
}

static int test_display_blanking_off(const struct device *dev)
{
	blanked = false;

	return 0;
}

static void test_display_get_capabilities(const struct device *dev,
					  struct display_capabilities *caps)
{
	*caps = (struct display_capabilities){
		.x_resolution = TEST_WIDTH,
		.y_resolution = TEST_HEIGHT,
		.current_pixel_format = PIXEL_FORMAT_RGB_565,
	};
}

static DEVICE_API(display, test_display_api) = {
	.write = test_display_write,
	.blanking_on = test_display_blanking_on,
	.blanking_off = test_display_blanking_off,
	.get_capabilities = test_display_get_capabilities,
};

DEVICE_DT_DEFINE(DT_NODELABEL(test_display), NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_DISPLAY_INIT_PRIORITY, &test_display_api);

static void gud_thread(void *p1, void *p2, void *p3)
{
	while (true) {
		gud_process();
	}
}

K_THREAD_DEFINE(gud_tid, 2048, gud_thread, NULL, NULL, NULL, 5, 0, 0);

static struct usb_device *get_device(void)
{
	struct usb_device *udev = usbh_device_get_any(&uhs_ctx);

	zassert_not_null(udev, "No USB device available");

	return udev;
}

/* Returns the length of the response, or a negative error code */
static int gud_get(const uint8_t request, void *const data, const size_t len)
{
	const uint8_t type = (USB_REQTYPE_DIR_TO_HOST << 7) | (USB_REQTYPE_TYPE_VENDOR << 5) |
			     USB_REQTYPE_RECIPIENT_INTERFACE;
	struct usb_device *udev = get_device();
	struct net_buf *buf;
	int ret;

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf);

	k_mutex_lock(&udev->mutex, K_FOREVER);
	ret = usbh_req_setup(udev, type, request, 0, 0, len, buf);
	k_mutex_unlock(&udev->mutex);

	if (ret == 0) {
		ret = buf->len;
		memcpy(data, buf->data, min(buf->len, len));
	}

	usbh_xfer_buf_free(udev, buf);

	return ret;
}

static int gud_set(const uint8_t request, const void *const data, const size_t len)
{
	const uint8_t type = (USB_REQTYPE_DIR_TO_DEVICE << 7) | (USB_REQTYPE_TYPE_VENDOR << 5) |
			     USB_REQTYPE_RECIPIENT_INTERFACE;
	struct usb_device *udev = get_device();
	struct net_buf *buf;
	int err;

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf);
	net_buf_add_mem(buf, data, len);

	k_mutex_lock(&udev->mutex, K_FOREVER);
	err = usbh_req_setup(udev, type, request, 0, 0, len, buf);
	k_mutex_unlock(&udev->mutex);

	usbh_xfer_buf_free(udev, buf);

	return err;
}

static uint8_t gud_get_status(void)
{
	uint8_t status = UINT8_MAX;

	zassert_equal(gud_get(GUD_REQ_GET_STATUS, &status, sizeof(status)), sizeof(status));

	return status;
}

static int bulk_done(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	k_sem_give(xfer->priv);

	return 0;
}

static void send_pixels(const void *const pixels, const size_t len)
{
	struct usb_device *udev = get_device();
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	struct k_sem done;

	k_sem_init(&done, 0, 1);

	xfer = usbh_xfer_alloc(udev, TEST_BULK_EP, bulk_done, &done);
	zassert_not_null(xfer);
	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf);
	net_buf_add_mem(buf, pixels, len);

	zassert_ok(usbh_xfer_buf_add(udev, xfer, buf));
	zassert_ok(usbh_xfer_enqueue(udev, xfer));
	zassert_ok(k_sem_take(&done, K_SECONDS(1)), "Bulk transfer did not complete");
	zassert_ok(xfer->err);

	usbh_xfer_buf_free(udev, buf);
	(void)uhc_xfer_unref(xfer);
}

static int set_buffer(const uint32_t x, const uint32_t y, const uint32_t width,
		      const uint32_t height)
{
	const struct gud_set_buffer req = {
		.x = sys_cpu_to_le32(x),
		.y = sys_cpu_to_le32(y),
		.width = sys_cpu_to_le32(width),
		.height = sys_cpu_to_le32(height),
		.length = sys_cpu_to_le32(width * height * sizeof(uint16_t)),
	};

	return gud_set(GUD_REQ_SET_BUFFER, &req, sizeof(req));
}

/* Send an update and check that it changes the matching area, and only it */
static void check_update(const uint16_t x, const uint16_t y, const uint16_t width,
			 const uint16_t height)
{
	static uint16_t expected[TEST_HEIGHT][TEST_WIDTH];
	static uint16_t pixels[TEST_HEIGHT * TEST_WIDTH];
	static uint16_t seed;
	size_t count = 0;

	memcpy(expected, framebuffer, sizeof(expected));
	for (size_t row = y; row < y + height; row++) {
		for (size_t col = x; col < x + width; col++) {
			seed = seed * 31U + 0x1234U;
			expected[row][col] = seed;
			pixels[count] = sys_cpu_to_le16(seed);
			count++;
		}
	}

	zassert_ok(set_buffer(x, y, width, height));
	send_pixels(pixels, count * sizeof(pixels[0]));
	zassert_ok(k_sem_take(&written, K_SECONDS(1)), "Display was not updated");
	zassert_mem_equal(framebuffer, expected, sizeof(expected));
}

ZTEST(gud, test_probe)
{
	struct gud_display_descriptor desc;
	struct gud_connector_descriptor connector;
	struct gud_display_mode mode;
	uint8_t byte;

	zassert_equal(gud_get(GUD_REQ_GET_DESCRIPTOR, &desc, sizeof(desc)), sizeof(desc));
	zassert_equal(sys_le32_to_cpu(desc.magic), GUD_DISPLAY_MAGIC);
	zassert_equal(desc.version, GUD_DISPLAY_VERSION);
	zassert_equal(sys_le32_to_cpu(desc.max_width), TEST_WIDTH);
	zassert_equal(sys_le32_to_cpu(desc.max_height), TEST_HEIGHT);

	zassert_equal(gud_get(GUD_REQ_GET_FORMATS, &byte, sizeof(byte)), sizeof(byte));
	zassert_equal(byte, GUD_PIXEL_FORMAT_RGB565);

	zassert_equal(gud_get(GUD_REQ_GET_CONNECTORS, &connector, sizeof(connector)),
		      sizeof(connector));
	zassert_equal(gud_get(GUD_REQ_GET_CONNECTOR_STATUS, &byte, sizeof(byte)), sizeof(byte));
	zassert_equal(byte, GUD_CONNECTOR_STATUS_CONNECTED);

	zassert_equal(gud_get(GUD_REQ_GET_CONNECTOR_MODES, &mode, sizeof(mode)), sizeof(mode));
	zassert_equal(sys_le16_to_cpu(mode.hdisplay), TEST_WIDTH);
	zassert_equal(sys_le16_to_cpu(mode.vdisplay), TEST_HEIGHT);
}

ZTEST(gud, test_state_check)
{
	struct gud_state state = {
		.format = GUD_PIXEL_FORMAT_RGB565,
	};

	zassert_equal(gud_get(GUD_REQ_GET_CONNECTOR_MODES, &state.mode, sizeof(state.mode)),
		      sizeof(state.mode));
	zassert_ok(gud_set(GUD_REQ_SET_STATE_CHECK, &state, sizeof(state)));
	zassert_equal(gud_get_status(), GUD_STATUS_OK);

	state.mode.hdisplay = sys_cpu_to_le16(TEST_WIDTH / 2);
	zassert_equal(gud_set(GUD_REQ_SET_STATE_CHECK, &state, sizeof(state)), -EPIPE);
	zassert_equal(gud_get_status(), GUD_STATUS_INVALID_PARAMETER);
}

ZTEST(gud, test_display_enable)
{
	uint8_t enable = 0U;

	zassert_ok(gud_set(GUD_REQ_SET_DISPLAY_ENABLE, &enable, sizeof(enable)));
	zassert_true(blanked);

	enable = 1U;
	zassert_ok(gud_set(GUD_REQ_SET_DISPLAY_ENABLE, &enable, sizeof(enable)));
	zassert_false(blanked);
}

ZTEST(gud, test_update)
{
	/* Shorter than a packet, a whole packet, several packets, last pixel */
	check_update(3, 5, 7, 2);
	check_update(16, 16, 16, 16);
	check_update(0, 0, TEST_WIDTH, 20);
	check_update(TEST_WIDTH - 1, TEST_HEIGHT - 1, 1, 1);
}

ZTEST(gud, test_update_out_of_bounds)
{
	zassert_equal(set_buffer(1, 0, TEST_WIDTH, 1), -EPIPE);
	zassert_equal(gud_get_status(), GUD_STATUS_INVALID_PARAMETER);

	check_update(0, 0, 8, 8);
}

ZTEST(gud, test_update_abandoned)
{
	/* The pixels of the first update are never sent */
	zassert_ok(set_buffer(0, 0, 32, 32));

	check_update(8, 8, 4, 4);
}

static void *gud_setup(void)
{
	struct usbd_context *usbd_ctx;

	zassert_ok(usbh_init(&uhs_ctx));
	zassert_ok(usbh_enable(&uhs_ctx));
	zassert_ok(uhc_bus_reset(uhs_ctx.dev));
	zassert_ok(uhc_bus_resume(uhs_ctx.dev));
	zassert_ok(uhc_sof_enable(uhs_ctx.dev));

	zassert_ok(gud_init());
	usbd_ctx = sample_usbd_init_device(NULL);
	zassert_not_null(usbd_ctx);
	zassert_ok(usbd_enable(usbd_ctx));

	/* Allow the host time to enumerate the device */
	k_msleep(200);

	return NULL;
}

ZTEST_SUITE(gud, NULL, gud_setup, NULL, NULL, NULL);
