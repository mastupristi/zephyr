/*
 * SPDX-FileCopyrightText: Copyright 2026 Massimiliano Cialdi
 * SPDX-License-Identifier: Apache-2.0
 */

/* A boot keyboard and a boot mouse on the virtual bus, read by the host class. */

#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/usb/class/usbd_hid.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/ztest.h>

#define MOUSE_BUTTON_RIGHT BIT(1)

USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));
USBD_DEVICE_DEFINE(uds_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 0x2fe3, 0xffff);
USBD_CONFIGURATION_DEFINE(fs_config, 0, 50, NULL);

static const struct device *const keyboard = DEVICE_DT_GET(DT_NODELABEL(keyboard));
static const struct device *const mouse = DEVICE_DT_GET(DT_NODELABEL(mouse));

static const uint8_t keyboard_desc[] = HID_KEYBOARD_REPORT_DESC(HID_KEY_MENU);
static const uint8_t mouse_desc[] = HID_MOUSE_REPORT_DESC(3);

K_MSGQ_DEFINE(events, sizeof(struct input_event), 16, 4);
static K_SEM_DEFINE(ready, 0, 2);

static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_SYN) {
		(void)k_msgq_put(&events, evt, K_NO_WAIT);
	}
}
INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);

static int get_report(const struct device *dev, const uint8_t type, const uint8_t id,
		      const uint16_t len, uint8_t *const buf)
{
	return 0;
}

static void set_protocol(const struct device *dev, const uint8_t proto)
{
}

/* Last request of the host class before it starts polling. */
static void set_idle(const struct device *dev, const uint8_t id, const uint32_t duration)
{
	k_sem_give(&ready);
}

static const struct hid_device_ops ops = {
	.get_report = get_report,
	.set_protocol = set_protocol,
	.set_idle = set_idle,
};

static void send_report(const struct device *dev, uint8_t *const report, uint16_t len)
{
	zassert_ok(hid_device_submit_report(dev, len, report));
}

static void expect_event(uint16_t code, int32_t value)
{
	struct input_event evt;

	zassert_ok(k_msgq_get(&events, &evt, K_SECONDS(1)), "No event for code %u value %d", code,
		   value);
	zassert_equal(evt.type, INPUT_EV_KEY);
	zassert_equal(evt.code, code, "Got code %u, expected %u", evt.code, code);
	zassert_equal(evt.value, value, "Got value %d for code %u", evt.value, code);
}

static void expect_no_event(void)
{
	struct input_event evt = {0};

	zassert_not_ok(k_msgq_get(&events, &evt, K_MSEC(100)), "Unexpected code %u", evt.code);
}

static void *setup(void)
{
	zassert_ok(usbh_init(&uhs_ctx));
	zassert_ok(usbh_enable(&uhs_ctx));

	zassert_ok(hid_device_register(keyboard, keyboard_desc, sizeof(keyboard_desc), &ops));
	zassert_ok(hid_device_register(mouse, mouse_desc, sizeof(mouse_desc), &ops));

	zassert_ok(usbd_add_configuration(&uds_ctx, USBD_SPEED_FS, &fs_config));
	zassert_ok(usbd_register_all_classes(&uds_ctx, USBD_SPEED_FS, 1, NULL));
	zassert_ok(usbd_init(&uds_ctx));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&ready);
	zassert_ok(usbd_enable(&uds_ctx));
	zassert_ok(k_sem_take(&ready, K_SECONDS(5)), "First interface not ready");
	zassert_ok(k_sem_take(&ready, K_SECONDS(5)), "Second interface not ready");
	k_msgq_purge(&events);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Fails if the test has already disconnected the device. */
	(void)usbd_disable(&uds_ctx);
	k_msleep(100);
}

ZTEST(usbh_hid_boot, test_keyboard_disconnected_with_keys_held)
{
	uint8_t __aligned(sizeof(void *)) report[] = {
		HID_KBD_MODIFIER_LEFT_SHIFT, 0, HID_KEY_A, HID_KEY_B, 0, 0, 0, 0,
	};

	send_report(keyboard, report, sizeof(report));
	expect_event(INPUT_KEY_LEFTSHIFT, 1);
	expect_event(INPUT_KEY_A, 1);
	expect_event(INPUT_KEY_B, 1);

	/* Only what is still held at the disconnection has to be released. */
	report[3] = 0;
	send_report(keyboard, report, sizeof(report));
	expect_event(INPUT_KEY_B, 0);

	zassert_ok(usbd_disable(&uds_ctx));
	expect_event(INPUT_KEY_LEFTSHIFT, 0);
	expect_event(INPUT_KEY_A, 0);
	expect_no_event();
}

ZTEST(usbh_hid_boot, test_mouse_disconnected_with_button_held)
{
	uint8_t __aligned(sizeof(void *)) report[] = {MOUSE_BUTTON_RIGHT, 0, 0};

	send_report(mouse, report, sizeof(report));
	expect_event(INPUT_BTN_RIGHT, 1);

	zassert_ok(usbd_disable(&uds_ctx));
	expect_event(INPUT_BTN_RIGHT, 0);
	expect_no_event();
}

ZTEST(usbh_hid_boot, test_disconnected_with_nothing_held)
{
	zassert_ok(usbd_disable(&uds_ctx));
	expect_no_event();
}

ZTEST_SUITE(usbh_hid_boot, NULL, setup, before, after, NULL);
