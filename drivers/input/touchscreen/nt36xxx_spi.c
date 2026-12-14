// SPDX-License-Identifier: GPL-2.0
/*
 * Novatek NT36xxx SPI Touchscreen Driver for Infinix Zero 5G 2023 (X6815C / MT6877)
 *
 * Implements Multi-Touch Protocol Type B for Novatek NT36xxx on SPI4.
 * Universal cross-device hardening:
 *  - Stock-safe 8 MHz SPI clock (honors DT spi-max-frequency capped at 8 MHz)
 *  - Proper -EPROBE_DEFER propagation for GPIOs, pinctrl, and vtouch regulator
 *  - True SRAM running-firmware verification (EVENT_MAP_RESET_COMPLETE + FWINFO)
 *  - Generic Novatek ILM/DLM header parser for multi-batch vendor firmwares
 *  - Userspace /vendor/firmware/ priority (novatek_ts_fw.bin -> _01.bin -> _mp.bin)
 *    with non-shadowing built-in fallback (novatek_ts_fw_builtin.bin)
 *  - RAM firmware cache for fast, userspace-independent PM resume
 *  - Balanced IRQ enable/disable & wake tracking
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/spi/spi.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/gpio.h>
#include <linux/of_gpio.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/bitmap.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/platform_device.h>
#include <linux/of_platform.h>
#include <asm/unaligned.h>
#include <linux/kobject.h>
#include <linux/pm_wakeup.h>
#include <linux/ktime.h>
#include <linux/fb.h>
#include "../../../gpu/drm/mediatek/mi_disp/mi_disp_notifier.h"

#define NVT_TS_NAME             "mtk-tpd"
#define NVT_DRIVER_NAME         "novatek-nvt-ts-spi"
#define NVT_MAX_TOUCH_POINTS    10
#define NVT_TOUCH_PACKET_LEN    66
#define NVT_POINT_DATA_LEN      6

#define NVT_DEFAULT_X_MAX       1079
#define NVT_DEFAULT_Y_MAX       2459

#define NVT_DEF_SWRST_ADDR      0x03F0FE
#define NVT_DEF_FAST_RD_ADDR    0x03F310

/* Novatek NT36672C SRAM event-map registers for running-FW verification */
#define NVT_EVENT_MAP_RESET_COMPLETE  0x021C11
#define NVT_EVENT_MAP_FWINFO          0x021C78

#define NVT_CHUNK_SIZE          4096

/* Stock-safe SPI frequency (8 MHz max to prevent checksum corruption across boards) */
#define NVT_DEFAULT_SPI_SPEED_HZ 8000000
#define NVT_MAX_SPI_SPEED_HZ     8000000

/* Fallback MT6877 PIO lines for Infinix Zero 5G 2023 when DT omits them */
#define NVT_DEFAULT_RESET_GPIO  15
#define NVT_DEFAULT_IRQ_GPIO    14

/* Built-in fallback firmware (distinct name so /vendor/firmware/novatek_ts_fw.bin wins) */
#define NVT_BUILTIN_FW_NAME     "novatek_ts_fw_builtin.bin"

struct nvt_ts_data {
	struct spi_device *spi;
	struct input_dev *input_dev;
	struct regulator *vtouch;
	int reset_gpio;
	int irq_gpio;
	int irq;
	u32 swrst_n8_addr;
	u32 spi_rd_fast_addr;
	u32 max_x;
	u32 max_y;
	u8 *tx_buf;
	u8 *rx_buf;
	struct mutex lock;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pin_spi_mode;
	struct pinctrl_state *pin_active;
	struct pinctrl_state *pin_rst_low;
	struct pinctrl_state *pin_rst_high;
	u8 *fw_cache;
	size_t fw_cache_len;
	bool fw_loaded;
	bool boot_fw_preloaded;
	bool fw_from_userspace;
	bool double_tap2wake;
	bool irq_wake_enabled;
	bool irq_disabled;
	u64 last_tap_time;
	int last_tap_x;
	int last_tap_y;
	int last_x;
	int last_y;
	bool was_touching;
	bool suspended;
	struct notifier_block mi_disp_notifier;
	struct notifier_block fb_notifier;
};

/* Double Tap to Wake (DT2W) sysfs toggle: /sys/android_touch/double_tap2wake */
static struct kobject *android_touch_kobj;
static struct nvt_ts_data *g_nvt_ts;

static ssize_t double_tap2wake_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	bool val = g_nvt_ts ? g_nvt_ts->double_tap2wake : false;
	return sprintf(buf, "%d\n", val ? 1 : 0);
}

static ssize_t double_tap2wake_store(struct kobject *kobj,
				     struct kobj_attribute *attr,
				     const char *buf, size_t count)
{
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	if (g_nvt_ts)
		g_nvt_ts->double_tap2wake = !!val;

	return count;
}

static struct kobj_attribute double_tap2wake_attr =
	__ATTR(double_tap2wake, 0664, double_tap2wake_show, double_tap2wake_store);

/*
 * Stock CTP_SPI_READ:
 * Single full-duplex transfer of (len + 1) bytes.
 * tx_buf[0] = buf[0] & 0x7F, tx_buf[1..len] = 0x00.
 * rx_buf receives (len + 1) bytes.
 * On return, copies rx_buf + 2 to buf + 1 (len - 1 bytes).
 */
static int ctp_spi_read(struct nvt_ts_data *ts, u8 *buf, size_t len)
{
	struct spi_transfer xfer;
	struct spi_message msg;
	int ret;

	if (!buf || len == 0 || len >= 250)
		return -EINVAL;

	memset(ts->tx_buf, 0, len + 1);
	memset(ts->rx_buf, 0, len + 1);

	buf[0] &= 0x7F;
	memcpy(ts->tx_buf, buf, len);
	ts->tx_buf[len] = 0x00;

	memset(&xfer, 0, sizeof(xfer));
	xfer.tx_buf = ts->tx_buf;
	xfer.rx_buf = ts->rx_buf;
	xfer.len = len + 1;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);

	ret = spi_sync(ts->spi, &msg);
	if (ret < 0) {
		dev_err_ratelimited(&ts->spi->dev, "CTP_SPI_READ failed: %d\n", ret);
		return ret;
	}

	memcpy(buf + 1, ts->rx_buf + 2, len - 1);
	return 0;
}

static int nvt_set_page(struct nvt_ts_data *ts, u32 addr)
{
	u8 addr_cmd[3];

	addr_cmd[0] = 0xFF;
	addr_cmd[1] = (addr >> 15) & 0xFF;
	addr_cmd[2] = (addr >> 7) & 0xFF;

	return spi_write(ts->spi, addr_cmd, sizeof(addr_cmd));
}

static int nvt_spi_read_addr(struct nvt_ts_data *ts, u32 addr, u8 *buf, size_t len)
{
	int ret;

	ret = nvt_set_page(ts, addr);
	if (ret < 0)
		return ret;

	memset(buf, 0, len);
	buf[0] = addr & 0x7F;
	return ctp_spi_read(ts, buf, len);
}

static irqreturn_t nvt_ts_irq_thread(int irq, void *dev_id)
{
	struct nvt_ts_data *ts = dev_id;
	u8 buf[68];
	int ret, i;
	u32 sum = 0;
	bool any_touch = false;
	DECLARE_BITMAP(active_slots, NVT_MAX_TOUCH_POINTS);

	bitmap_zero(active_slots, NVT_MAX_TOUCH_POINTS);

	mutex_lock(&ts->lock);

	memset(buf, 0, sizeof(buf));
	buf[0] = 0x00;

	/* Stock reads exactly 66 bytes via CTP_SPI_READ (len=66 -> transfer=67) */
	ret = ctp_spi_read(ts, buf, NVT_TOUCH_PACKET_LEN);
	if (ret < 0) {
		dev_err_ratelimited(&ts->spi->dev, "SPI touch packet read failed: %d\n", ret);
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	/* Stock checksum verification: ((-sum(buf[1..64])) & 0xff) == buf[65] */
	for (i = 1; i <= 64; i++)
		sum += buf[i];

	if (((-sum) & 0xff) != buf[65]) {
		dev_warn_ratelimited(&ts->spi->dev,
			"checksum error: sum=0x%02x, csum=0x%02x, expected=0x%02x\n",
			sum & 0xff, (-sum) & 0xff, buf[65]);
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	/* Drop multi-touch coordinate processing when display is suspended */
	if (ts->suspended && !(buf[1] == 0xF0 && buf[2] == 0x04)) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	/* Gesture key & Double Tap to Wake (DT2W) handling */
	if (buf[1] == 0xF0 && buf[2] == 0x04) {
		if (buf[3] == 0x02) {
			input_report_key(ts->input_dev, KEY_F14, 1);
			input_sync(ts->input_dev);
			input_report_key(ts->input_dev, KEY_F14, 0);
			input_sync(ts->input_dev);
			mutex_unlock(&ts->lock);
			return IRQ_HANDLED;
		} else if (buf[3] == 0x01) {
			if (ts->double_tap2wake) {
				input_report_key(ts->input_dev, KEY_WAKEUP, 1);
				input_sync(ts->input_dev);
				input_report_key(ts->input_dev, KEY_WAKEUP, 0);
				input_sync(ts->input_dev);
			}
			input_report_key(ts->input_dev, KEY_F13, 1);
			input_sync(ts->input_dev);
			input_report_key(ts->input_dev, KEY_F13, 0);
			input_sync(ts->input_dev);
			mutex_unlock(&ts->lock);
			return IRQ_HANDLED;
		}
	}

	for (i = 0; i < NVT_MAX_TOUCH_POINTS; i++) {
		int ppos = 1 + i * NVT_POINT_DATA_LEN;
		u8 id_byte = buf[ppos];
		int input_id = id_byte >> 3;
		u8 type = id_byte & 0x07;

		if (input_id < 1 || input_id > NVT_MAX_TOUCH_POINTS)
			continue;

		/* type 1 = DOWN, type 2 = CONTACT; ignore other states */
		if (type != 1 && type != 2)
			continue;

		{
			int slot = input_id - 1;
			int x = (buf[ppos + 1] << 4) | (buf[ppos + 3] >> 4);
			int y = (buf[ppos + 2] << 4) | (buf[ppos + 3] & 0x0f);
			int w = buf[ppos + 4];
			int p = buf[ppos + 5];

			if (x < 0) x = 0;
			if (x > (int)ts->max_x) x = ts->max_x;
			if (y < 0) y = 0;
			if (y > (int)ts->max_y) y = ts->max_y;
			if (w <= 0) w = 1;
			if (w > 100) w = 100;
			if (p <= 0) p = 1;
			if (p > 1000) p = 1000;

			input_mt_slot(ts->input_dev, slot);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, true);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_X, x);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y, y);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, w);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MINOR, w);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, p);

			if (!any_touch) {
				input_report_abs(ts->input_dev, ABS_X, x);
				input_report_abs(ts->input_dev, ABS_Y, y);
				input_report_abs(ts->input_dev, ABS_PRESSURE, p > 255 ? 255 : p);
				ts->last_x = x;
				ts->last_y = y;
			}
			__set_bit(slot, active_slots);
			any_touch = true;
		}
	}

	/* Synchronize lifted slots */
	for (i = 0; i < NVT_MAX_TOUCH_POINTS; i++) {
		if (!test_bit(i, active_slots)) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
		}
	}

	/* Software DT2W gesture recognition on tap release (when enabled) */
	if (ts->was_touching && !any_touch && ts->double_tap2wake) {
		u64 now = ktime_to_ms(ktime_get());
		if (now - ts->last_tap_time <= 450 && now - ts->last_tap_time >= 40) {
			int dx = abs(ts->last_x - ts->last_tap_x);
			int dy = abs(ts->last_y - ts->last_tap_y);
			if (dx < 150 && dy < 150) {
				input_report_key(ts->input_dev, KEY_WAKEUP, 1);
				input_sync(ts->input_dev);
				input_report_key(ts->input_dev, KEY_WAKEUP, 0);
				input_sync(ts->input_dev);
				ts->last_tap_time = 0;
			} else {
				ts->last_tap_time = now;
				ts->last_tap_x = ts->last_x;
				ts->last_tap_y = ts->last_y;
			}
		} else {
			ts->last_tap_time = now;
			ts->last_tap_x = ts->last_x;
			ts->last_tap_y = ts->last_y;
		}
	}
	ts->was_touching = any_touch;

	input_report_key(ts->input_dev, BTN_TOUCH, any_touch);
	if (!any_touch)
		input_report_abs(ts->input_dev, ABS_PRESSURE, 0);

	input_mt_sync_frame(ts->input_dev);
	input_sync(ts->input_dev);

	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static int nvt_check_chip_id(struct nvt_ts_data *ts)
{
	u8 buf[8];
	int ret;

	/* 1. Read chip ver trim at 0x01F64E */
	ret = nvt_spi_read_addr(ts, 0x01F64E, buf, 7);
	if (ret == 0 && buf[1] != 0x00 && buf[1] != 0xFF) {
		dev_info(&ts->spi->dev, "chip trim at 0x01F64E: 0x%02X 0x%02X 0x%02X 0x%02X 0x%02X 0x%02X\n",
			 buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);
		return 0;
	}

	/* 2. Alternative NT36528 / NT36672 check at 0x03F004 */
	ret = nvt_spi_read_addr(ts, 0x03F004, buf, 7);
	if (ret == 0 && buf[1] != 0x00 && buf[1] != 0xFF) {
		dev_info(&ts->spi->dev, "chip trim at 0x03F004: 0x%02X 0x%02X 0x%02X 0x%02X 0x%02X 0x%02X\n",
			 buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);
		return 0;
	}

	dev_warn(&ts->spi->dev, "chip trim check failed: 0x01F64E and 0x03F004 both invalid\n");
	return -ENODEV;
}

/*
 * Verify actual running firmware in volatile SRAM (NOT just ROM trim ID).
 * Checks EVENT_MAP_RESET_COMPLETE (0x21C11 == 0xA0..0xAF) and
 * EVENT_MAP_FWINFO (0x21C78: fw_ver + fw_ver_bar == 0xFF).
 * Caller must hold ts->lock or ensure exclusive SPI access.
 */
static int nvt_check_fw_running(struct nvt_ts_data *ts)
{
	u8 rst_buf[3];
	u8 fw_buf[20];
	int ret;
	u8 rst_state, fw_ver, fw_ver_bar;

	ret = nvt_spi_read_addr(ts, NVT_EVENT_MAP_RESET_COMPLETE, rst_buf, 2);
	if (ret < 0)
		return ret;

	rst_state = rst_buf[1];
	if ((rst_state & 0xF0) != 0xA0) {
		dev_info(&ts->spi->dev, "SRAM FW not running: reset_state=0x%02X\n", rst_state);
		return -ENODEV;
	}

	ret = nvt_spi_read_addr(ts, NVT_EVENT_MAP_FWINFO, fw_buf, 18);
	if (ret < 0)
		return ret;

	fw_ver = fw_buf[1];
	fw_ver_bar = fw_buf[2];
	if (fw_ver == 0x00 || fw_ver == 0xFF || ((u8)(fw_ver + fw_ver_bar) != 0xFF)) {
		dev_info(&ts->spi->dev, "SRAM FWINFO invalid: ver=0x%02X ver_bar=0x%02X (rst=0x%02X)\n",
			 fw_ver, fw_ver_bar, rst_state);
		return -ENODEV;
	}

	/* Restore event buffer page 0x21C00 for normal touch packet reads */
	nvt_set_page(ts, NVT_EVENT_MAP_RESET_COMPLETE);

	dev_info(&ts->spi->dev, "SRAM FW verified running: fw_ver=0x%02X (bar=0x%02X), rst=0x%02X\n",
		 fw_ver, fw_ver_bar, rst_state);
	return 0;
}

static int nvt_write_sram(struct nvt_ts_data *ts, const u8 *data, size_t file_offset, u32 sram_addr, size_t length)
{
	size_t remaining = length;
	u8 *xfer_buf;
	int ret = 0;

	xfer_buf = kmalloc(NVT_CHUNK_SIZE + 1, GFP_KERNEL);
	if (!xfer_buf)
		return -ENOMEM;

	while (remaining > 0) {
		size_t chunk_len = min_t(size_t, remaining, NVT_CHUNK_SIZE);

		ret = nvt_set_page(ts, sram_addr);
		if (ret < 0) {
			dev_err(&ts->spi->dev, "SPI addr_cmd failed at sram_addr 0x%06x: %d\n", sram_addr, ret);
			break;
		}

		xfer_buf[0] = sram_addr & 0x7F;
		memcpy(&xfer_buf[1], data + file_offset, chunk_len);
		ret = spi_write(ts->spi, xfer_buf, chunk_len + 1);
		if (ret < 0) {
			dev_err(&ts->spi->dev, "SPI stream payload failed at sram_addr 0x%06x, len %zu: %d\n",
				sram_addr, chunk_len, ret);
			break;
		}

		sram_addr += chunk_len;
		file_offset += chunk_len;
		remaining -= chunk_len;
	}

	kfree(xfer_buf);
	return ret;
}

static int nvt_boot_ic(struct nvt_ts_data *ts)
{
	u8 tx[2];
	u8 rx[2];
	u8 write_cmd[2];
	struct spi_transfer xfer;
	struct spi_message msg;
	int ret;

	ret = nvt_set_page(ts, ts->swrst_n8_addr);
	if (ret < 0) {
		dev_err(&ts->spi->dev, "SPI addr_cmd failed for swrst 0x%06x: %d\n", ts->swrst_n8_addr, ret);
		return ret;
	}

	memset(tx, 0, sizeof(tx));
	memset(rx, 0, sizeof(rx));
	tx[0] = ts->swrst_n8_addr & 0x7F;
	tx[1] = 0x00;

	memset(&xfer, 0, sizeof(xfer));
	xfer.tx_buf = tx;
	xfer.rx_buf = rx;
	xfer.len = 2;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);

	ret = spi_sync(ts->spi, &msg);
	if (ret < 0) {
		dev_err(&ts->spi->dev, "SPI read failed for swrst reg 0x%06x: %d\n", ts->swrst_n8_addr, ret);
		return ret;
	}

	write_cmd[0] = ts->swrst_n8_addr & 0x7F;
	write_cmd[1] = rx[1] | 0x80;
	ret = spi_write(ts->spi, write_cmd, sizeof(write_cmd));
	if (ret < 0) {
		dev_err(&ts->spi->dev, "SPI write failed for swrst reg 0x%06x: %d\n", ts->swrst_n8_addr, ret);
		return ret;
	}

	msleep(160);
	/* Restore event-buffer page so IRQ packet reads immediately hit 0x21C00 */
	nvt_set_page(ts, NVT_EVENT_MAP_RESET_COMPLETE);

	dev_info(&ts->spi->dev, "Touch IC boot triggered (reg 0x%06x: 0x%02x -> 0x%02x), msleep(160) completed\n",
		 ts->swrst_n8_addr, rx[1], write_cmd[1]);
	return 0;
}

static int nvt_cache_fw_locked(struct nvt_ts_data *ts, const u8 *data, size_t size, bool from_userspace)
{
	u8 *buf;

	if (!data || size < 0x200)
		return -EINVAL;

	buf = vmalloc(size);
	if (!buf)
		return -ENOMEM;

	memcpy(buf, data, size);
	vfree(ts->fw_cache);
	ts->fw_cache = buf;
	ts->fw_cache_len = size;
	ts->fw_from_userspace = from_userspace;
	return 0;
}

static int nvt_load_firmware_buf(struct nvt_ts_data *ts, const u8 *data, size_t size)
{
	u32 ilm_off, ilm_addr, ilm_len;
	u32 dlm_off, dlm_addr, dlm_len;
	bool header_valid;
	int ret;

	if (!data || size < 0x200) {
		dev_err(&ts->spi->dev, "firmware image invalid or truncated (size %zu)\n", size);
		return -EINVAL;
	}

	ilm_off  = get_unaligned_le32(data + 0);
	ilm_addr = get_unaligned_le32(data + 4);
	ilm_len  = get_unaligned_le32(data + 8);
	dlm_off  = get_unaligned_le32(data + 12);
	dlm_addr = get_unaligned_le32(data + 16);
	dlm_len  = get_unaligned_le32(data + 20);

	/* Generic Novatek .bin header validation across panel batches/variants */
	header_valid = (ilm_off >= 0x100 && ilm_len > 0 &&
			(size_t)ilm_off + (size_t)ilm_len <= size &&
			dlm_off > ilm_off && dlm_len > 0 &&
			(size_t)dlm_off + (size_t)dlm_len <= size);

	if (!header_valid) {
		if (size >= 0x18100 + 17791) {
			dev_warn(&ts->spi->dev,
				 "non-standard FW header (ilm=0x%x/%u dlm=0x%x/%u size=%zu); using stock fallback layout\n",
				 ilm_off, ilm_len, dlm_off, dlm_len, size);
			ilm_off = 0x100;
			ilm_addr = 0x00000000;
			ilm_len = 73095;
			dlm_off = 0x18100;
			dlm_addr = 0x00027140;
			dlm_len = 17791;
		} else {
			dev_err(&ts->spi->dev, "invalid FW header and size %zu too small for fallback\n", size);
			return -EINVAL;
		}
	}

	dev_info(&ts->spi->dev, "Streaming ILM (offset 0x%x, SRAM 0x%06x, len %u)...\n",
		 ilm_off, ilm_addr, ilm_len);
	ret = nvt_write_sram(ts, data, ilm_off, ilm_addr, ilm_len);
	if (ret) {
		dev_err(&ts->spi->dev, "Failed to stream ILM: %d\n", ret);
		return ret;
	}

	dev_info(&ts->spi->dev, "Streaming DLM (offset 0x%x, SRAM 0x%06x, len %u)...\n",
		 dlm_off, dlm_addr, dlm_len);
	ret = nvt_write_sram(ts, data, dlm_off, dlm_addr, dlm_len);
	if (ret) {
		dev_err(&ts->spi->dev, "Failed to stream DLM: %d\n", ret);
		return ret;
	}

	ret = nvt_boot_ic(ts);
	if (ret) {
		dev_err(&ts->spi->dev, "Failed to boot touch IC: %d\n", ret);
		return ret;
	}

	ts->fw_loaded = true;
	nvt_check_fw_running(ts);
	dev_info(&ts->spi->dev, "Novatek touchscreen firmware streamed and IC booted successfully\n");
	return 0;
}

static void nvt_ts_hw_reset(struct nvt_ts_data *ts)
{
	if (ts->pinctrl && !IS_ERR_OR_NULL(ts->pin_rst_low))
		pinctrl_select_state(ts->pinctrl, ts->pin_rst_low);
	if (gpio_is_valid(ts->reset_gpio)) {
		gpio_direction_output(ts->reset_gpio, 0);
		gpio_set_value(ts->reset_gpio, 0);
	}
	msleep(20);

	if (ts->pinctrl && !IS_ERR_OR_NULL(ts->pin_rst_high))
		pinctrl_select_state(ts->pinctrl, ts->pin_rst_high);
	if (gpio_is_valid(ts->reset_gpio)) {
		gpio_direction_output(ts->reset_gpio, 1);
		gpio_set_value(ts->reset_gpio, 1);
	}
	msleep(50);
	dev_info(&ts->spi->dev, "hardware reset completed (GPIO %d)\n", ts->reset_gpio);
}

static void nvt_apply_userspace_fw(struct nvt_ts_data *ts, const struct firmware *fw, const char *name)
{
	int ret;

	dev_info(&ts->spi->dev, "found userspace firmware %s (%zu bytes)\n", name, fw->size);

	mutex_lock(&ts->lock);
	ret = nvt_cache_fw_locked(ts, fw->data, fw->size, true);
	if (ret) {
		dev_err(&ts->spi->dev, "failed to cache %s in RAM: %d\n", name, ret);
		mutex_unlock(&ts->lock);
		return;
	}

	/*
	 * If LK already preloaded running firmware on boot and SRAM is alive,
	 * keep it running seamlessly without glitching; cached vendor FW will
	 * be streamed on the next resume. If SRAM was empty or running only the
	 * temporary built-in fallback, stream the user's vendor FW now.
	 */
	if (!ts->suspended && (!ts->boot_fw_preloaded || !ts->fw_loaded || nvt_check_fw_running(ts) != 0)) {
		dev_info(&ts->spi->dev, "streaming userspace %s to SRAM...\n", name);
		nvt_ts_hw_reset(ts);
		ret = nvt_load_firmware_buf(ts, ts->fw_cache, ts->fw_cache_len);
		if (ret)
			dev_err(&ts->spi->dev, "%s firmware load failed: %d\n", name, ret);
	} else {
		dev_info(&ts->spi->dev, "cached userspace %s in RAM for resume (active SRAM preserved)\n", name);
	}
	mutex_unlock(&ts->lock);
}

static void nvt_ts_mp_callback(const struct firmware *fw, void *context)
{
	struct nvt_ts_data *ts = context;

	if (!fw) {
		dev_info(&ts->spi->dev, "no userspace novatek_ts_mp.bin found; retaining built-in fallback cache\n");
		return;
	}

	nvt_apply_userspace_fw(ts, fw, "novatek_ts_mp.bin");
	release_firmware(fw);
}

static void nvt_ts_fw01_callback(const struct firmware *fw, void *context)
{
	struct nvt_ts_data *ts = context;

	if (!fw) {
		dev_info(&ts->spi->dev, "novatek_ts_fw_01.bin not found; trying novatek_ts_mp.bin\n");
		request_firmware_nowait(THIS_MODULE, true, "novatek_ts_mp.bin",
					&ts->spi->dev, GFP_KERNEL, ts, nvt_ts_mp_callback);
		return;
	}

	nvt_apply_userspace_fw(ts, fw, "novatek_ts_fw_01.bin");
	release_firmware(fw);
}

static void nvt_ts_fw_callback(const struct firmware *fw, void *context)
{
	struct nvt_ts_data *ts = context;

	if (!fw) {
		dev_info(&ts->spi->dev, "novatek_ts_fw.bin not found; trying novatek_ts_fw_01.bin\n");
		request_firmware_nowait(THIS_MODULE, true, "novatek_ts_fw_01.bin",
					&ts->spi->dev, GFP_KERNEL, ts, nvt_ts_fw01_callback);
		return;
	}

	nvt_apply_userspace_fw(ts, fw, "novatek_ts_fw.bin");
	release_firmware(fw);
}

static int nvt_ts_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct nvt_ts_data *ts = spi_get_drvdata(spi);
	int i;

	if (!ts || ts->suspended)
		return 0;

	dev_info(dev, "Novatek touchscreen suspending (DT2W=%d)...\n", ts->double_tap2wake);

	mutex_lock(&ts->lock);
	ts->suspended = true;

	/* Release all active touch slots to prevent stuck touch points */
	for (i = 0; i < NVT_MAX_TOUCH_POINTS; i++) {
		input_mt_slot(ts->input_dev, i);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
	}
	input_report_key(ts->input_dev, BTN_TOUCH, 0);
	input_report_abs(ts->input_dev, ABS_PRESSURE, 0);
	input_mt_sync_frame(ts->input_dev);
	input_sync(ts->input_dev);
	ts->was_touching = false;
	mutex_unlock(&ts->lock);

	if (ts->double_tap2wake) {
		if (!ts->irq_wake_enabled && ts->irq > 0) {
			enable_irq_wake(ts->irq);
			ts->irq_wake_enabled = true;
		}
	} else {
		if (!ts->irq_disabled && ts->irq > 0) {
			disable_irq(ts->irq);
			ts->irq_disabled = true;
		}
	}

	return 0;
}

static int nvt_ts_resume(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct nvt_ts_data *ts = spi_get_drvdata(spi);
	int ret;

	if (!ts || !ts->suspended)
		return 0;

	dev_info(dev, "Novatek touchscreen resuming...\n");

	if (ts->irq_wake_enabled && ts->irq > 0) {
		disable_irq_wake(ts->irq);
		ts->irq_wake_enabled = false;
	}

	mutex_lock(&ts->lock);

	/*
	 * Verify actual running SRAM firmware (NOT ROM trim ID).
	 * On No-Flash TDDI panels, bias power-down drops volatile SRAM;
	 * immediately re-stream from RAM cache without touching userspace!
	 */
	ret = nvt_check_fw_running(ts);
	if (ret != 0) {
		dev_info(dev, "Touch IC SRAM firmware absent on resume (ret=%d); resetting and streaming cached FW\n", ret);
		nvt_ts_hw_reset(ts);

		if (ts->fw_cache && ts->fw_cache_len > 0) {
			ret = nvt_load_firmware_buf(ts, ts->fw_cache, ts->fw_cache_len);
			if (ret)
				dev_err(dev, "resume cached firmware load failed: %d\n", ret);
			else
				dev_info(dev, "resume firmware reloaded from RAM cache (%s, %zu bytes)\n",
					 ts->fw_from_userspace ? "vendor" : "builtin", ts->fw_cache_len);
		} else {
			dev_err(dev, "no cached touch firmware available on resume\n");
		}
	} else {
		dev_info(dev, "Novatek touchscreen resumed; SRAM firmware intact\n");
	}

	ts->was_touching = false;
	ts->last_tap_time = 0;
	ts->suspended = false;
	mutex_unlock(&ts->lock);

	if (ts->irq_disabled && ts->irq > 0) {
		enable_irq(ts->irq);
		ts->irq_disabled = false;
	}

	return 0;
}

#if defined(CONFIG_DRM)
static int nvt_drm_notifier_callback(struct notifier_block *self,
				     unsigned long event, void *data)
{
	struct nvt_ts_data *ts = container_of(self, struct nvt_ts_data, mi_disp_notifier);
	struct mi_disp_notifier *ev = data;

	if (!ev || ev->disp_id != MI_DISPLAY_PRIMARY)
		return 0;

	if (event == MI_DISP_DPMS_EVENT) {
		int blank = (int)(unsigned long)ev->data;
		if (blank == MI_DISP_DPMS_POWERDOWN || blank == MI_DISP_DPMS_SUSPEND) {
			nvt_ts_suspend(&ts->spi->dev);
		} else if (blank == MI_DISP_DPMS_ON) {
			nvt_ts_resume(&ts->spi->dev);
		}
	}
	return 0;
}
#endif

#if defined(CONFIG_FB)
static int nvt_fb_notifier_callback(struct notifier_block *self,
				    unsigned long event, void *data)
{
	struct nvt_ts_data *ts = container_of(self, struct nvt_ts_data, fb_notifier);
	struct fb_event *ev = data;

	if (event == FB_EVENT_BLANK && ev && ev->data) {
		int blank = *(int *)ev->data;
		if (blank == FB_BLANK_POWERDOWN || blank == FB_BLANK_HSYNC_SUSPEND) {
			nvt_ts_suspend(&ts->spi->dev);
		} else if (blank == FB_BLANK_UNBLANK) {
			nvt_ts_resume(&ts->spi->dev);
		}
	}
	return 0;
}
#endif

static int nvt_get_gpio_prop(struct device_node *np, const char *prop, int *out_gpio)
{
	int gpio;

	if (!np)
		return -ENOENT;

	gpio = of_get_named_gpio(np, prop, 0);
	if (gpio == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (gpio_is_valid(gpio)) {
		*out_gpio = gpio;
		return 0;
	}
	return -ENOENT;
}

static int nvt_ts_spi_probe(struct spi_device *spi)
{
	struct device_node *np = spi->dev.of_node;
	struct device_node *np_touch = NULL;
	struct platform_device *pdev_touch = NULL;
	struct device *dev_touch = NULL;
	const struct firmware *fw_builtin = NULL;
	struct nvt_ts_data *ts;
	int ret;

	dev_info(&spi->dev, "Novatek NT36xxx SPI touchscreen driver probing...\n");

	ts = devm_kzalloc(&spi->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->spi = spi;
	ts->reset_gpio = -ENOENT;
	ts->irq_gpio = -ENOENT;
	mutex_init(&ts->lock);

	ts->tx_buf = devm_kzalloc(&spi->dev, 256, GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(&spi->dev, 256, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->max_x = NVT_DEFAULT_X_MAX;
	ts->max_y = NVT_DEFAULT_Y_MAX;
	ts->swrst_n8_addr = NVT_DEF_SWRST_ADDR;
	ts->spi_rd_fast_addr = NVT_DEF_FAST_RD_ADDR;

	/* Parse Device Tree properties with strict -EPROBE_DEFER propagation */
	if (np) {
		ret = nvt_get_gpio_prop(np, "novatek,reset-gpio", &ts->reset_gpio);
		if (ret == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		if (!gpio_is_valid(ts->reset_gpio)) {
			ret = nvt_get_gpio_prop(np, "reset-gpio", &ts->reset_gpio);
			if (ret == -EPROBE_DEFER)
				return -EPROBE_DEFER;
		}
		if (!gpio_is_valid(ts->reset_gpio)) {
			ret = nvt_get_gpio_prop(np, "reset-gpios", &ts->reset_gpio);
			if (ret == -EPROBE_DEFER)
				return -EPROBE_DEFER;
		}

		ret = nvt_get_gpio_prop(np, "novatek,irq-gpio", &ts->irq_gpio);
		if (ret == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		if (!gpio_is_valid(ts->irq_gpio)) {
			ret = nvt_get_gpio_prop(np, "irq-gpio", &ts->irq_gpio);
			if (ret == -EPROBE_DEFER)
				return -EPROBE_DEFER;
		}
		if (!gpio_is_valid(ts->irq_gpio)) {
			ret = nvt_get_gpio_prop(np, "irq-gpios", &ts->irq_gpio);
			if (ret == -EPROBE_DEFER)
				return -EPROBE_DEFER;
		}

		of_property_read_u32(np, "novatek,swrst-n8-addr", &ts->swrst_n8_addr);
		of_property_read_u32(np, "novatek,spi-rd-fast-addr", &ts->spi_rd_fast_addr);
	}

	/* Check /touch node for overlay properties (mediatek,touch) */
	np_touch = of_find_node_by_path("/touch");
	if (np_touch) {
		u32 res[2];

		pdev_touch = of_find_device_by_node(np_touch);
		if (pdev_touch)
			dev_touch = &pdev_touch->dev;

		if (!gpio_is_valid(ts->reset_gpio)) {
			ret = nvt_get_gpio_prop(np_touch, "reset-gpio", &ts->reset_gpio);
			if (ret == -EPROBE_DEFER)
				goto err_put_touch;
		}
		if (!gpio_is_valid(ts->irq_gpio)) {
			ret = nvt_get_gpio_prop(np_touch, "irq-gpio", &ts->irq_gpio);
			if (ret == -EPROBE_DEFER)
				goto err_put_touch;
		}
		if (of_property_read_u32_array(np_touch, "tpd-resolution", res, 2) == 0) {
			if (res[0] > 0 && res[1] > 0) {
				ts->max_x = res[0] - 1;
				ts->max_y = res[1] - 1;
			}
		}
	}

	/* Fallback to stock MT6877 PIO lines ONLY if DT truly omitted them */
	if (!gpio_is_valid(ts->reset_gpio))
		ts->reset_gpio = NVT_DEFAULT_RESET_GPIO;
	if (!gpio_is_valid(ts->irq_gpio))
		ts->irq_gpio = NVT_DEFAULT_IRQ_GPIO;

	dev_info(&spi->dev, "DT config: reset_gpio=%d, irq_gpio=%d, res=%ux%u, swrst=0x%06x, fast_rd=0x%06x\n",
		 ts->reset_gpio, ts->irq_gpio, ts->max_x, ts->max_y, ts->swrst_n8_addr, ts->spi_rd_fast_addr);

	/* Pinctrl initialization with -EPROBE_DEFER propagation */
	if (dev_touch) {
		ts->pinctrl = devm_pinctrl_get(dev_touch);
		if (PTR_ERR(ts->pinctrl) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_put_touch;
		}
	}
	if (IS_ERR_OR_NULL(ts->pinctrl)) {
		ts->pinctrl = devm_pinctrl_get(&spi->dev);
		if (PTR_ERR(ts->pinctrl) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_put_touch;
		}
	}
	if (IS_ERR_OR_NULL(ts->pinctrl) && spi->dev.parent) {
		ts->pinctrl = devm_pinctrl_get(spi->dev.parent);
		if (PTR_ERR(ts->pinctrl) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_put_touch;
		}
	}

	if (!IS_ERR_OR_NULL(ts->pinctrl)) {
		ts->pin_spi_mode = pinctrl_lookup_state(ts->pinctrl, "state_spi_mode");
		if (IS_ERR(ts->pin_spi_mode))
			ts->pin_spi_mode = pinctrl_lookup_state(ts->pinctrl, "spimode_default");
		if (IS_ERR(ts->pin_spi_mode))
			ts->pin_spi_mode = pinctrl_lookup_state(ts->pinctrl, "gt9896s_spi_mode");
		if (IS_ERR(ts->pin_spi_mode))
			ts->pin_spi_mode = pinctrl_lookup_state(ts->pinctrl, "pmx_ts_spi_mode");
		if (!IS_ERR_OR_NULL(ts->pin_spi_mode)) {
			ret = pinctrl_select_state(ts->pinctrl, ts->pin_spi_mode);
			dev_info(&spi->dev, "Selected pinctrl state_spi_mode: %d\n", ret);
		}

		ts->pin_active = pinctrl_lookup_state(ts->pinctrl, "state_eint_as_int");
		if (IS_ERR(ts->pin_active))
			ts->pin_active = pinctrl_lookup_state(ts->pinctrl, "eint@0");
		if (IS_ERR(ts->pin_active))
			ts->pin_active = pinctrl_lookup_state(ts->pinctrl, "gt9896s_int_active");
		if (IS_ERR(ts->pin_active))
			ts->pin_active = pinctrl_lookup_state(ts->pinctrl, "pmx_ts_active");
		if (IS_ERR(ts->pin_active))
			ts->pin_active = pinctrl_lookup_state(ts->pinctrl, PINCTRL_STATE_DEFAULT);
		if (!IS_ERR_OR_NULL(ts->pin_active)) {
			ret = pinctrl_select_state(ts->pinctrl, ts->pin_active);
			dev_info(&spi->dev, "Selected pinctrl state_eint_as_int: %d\n", ret);
		}

		ts->pin_rst_low = pinctrl_lookup_state(ts->pinctrl, "state_rst_output0");
		ts->pin_rst_high = pinctrl_lookup_state(ts->pinctrl, "state_rst_output1");
	} else {
		ts->pinctrl = NULL;
	}

	/* Power management: enable vtouch regulator with -EPROBE_DEFER propagation */
	if (dev_touch) {
		ts->vtouch = devm_regulator_get_optional(dev_touch, "vtouch");
		if (PTR_ERR(ts->vtouch) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_put_touch;
		}
	}
	if (IS_ERR_OR_NULL(ts->vtouch)) {
		ts->vtouch = devm_regulator_get_optional(&spi->dev, "vtouch");
		if (PTR_ERR(ts->vtouch) == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto err_put_touch;
		}
	}

	if (!IS_ERR_OR_NULL(ts->vtouch)) {
		ret = regulator_enable(ts->vtouch);
		if (ret)
			dev_warn(&spi->dev, "regulator_enable vtouch failed: %d\n", ret);
		else
			dev_info(&spi->dev, "vtouch regulator enabled successfully\n");
		msleep(20);
	} else {
		ts->vtouch = NULL;
	}

	if (gpio_is_valid(ts->reset_gpio)) {
		ret = devm_gpio_request_one(&spi->dev, ts->reset_gpio, GPIOF_OUT_INIT_HIGH, "nvt_reset_gpio");
		if (ret == -EPROBE_DEFER)
			goto err_put_touch;
		if (ret)
			dev_warn(&spi->dev, "devm_gpio_request_one failed for reset_gpio %d: %d\n", ts->reset_gpio, ret);
	}

	if (gpio_is_valid(ts->irq_gpio)) {
		ret = devm_gpio_request_one(&spi->dev, ts->irq_gpio, GPIOF_IN, "nvt_irq_gpio");
		if (ret == -EPROBE_DEFER)
			goto err_put_touch;
		if (ret)
			dev_warn(&spi->dev, "devm_gpio_request_one failed for irq_gpio %d: %d\n", ts->irq_gpio, ret);
	}

	/* Honor DT spi-max-frequency capped at stock-safe 8 MHz */
	if (!spi->max_speed_hz || spi->max_speed_hz > NVT_MAX_SPI_SPEED_HZ)
		spi->max_speed_hz = NVT_DEFAULT_SPI_SPEED_HZ;
	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret < 0) {
		dev_err(&spi->dev, "spi_setup failed: %d\n", ret);
		goto err_put_touch;
	}

	/* Confirm Novatek IC presence on SPI4 (log trim ID for diagnostics) */
	nvt_check_chip_id(ts);

	/* Pre-cache built-in fallback firmware in RAM (for recovery / early resume safety) */
	ret = request_firmware(&fw_builtin, NVT_BUILTIN_FW_NAME, &spi->dev);
	if (ret == 0 && fw_builtin) {
		mutex_lock(&ts->lock);
		nvt_cache_fw_locked(ts, fw_builtin->data, fw_builtin->size, false);
		mutex_unlock(&ts->lock);
		release_firmware(fw_builtin);
		dev_info(&spi->dev, "pre-cached built-in fallback %s (%zu bytes)\n",
			 NVT_BUILTIN_FW_NAME, ts->fw_cache_len);
	}

	/*
	 * Verify whether LK/bootloader already preloaded RUNNING firmware in SRAM.
	 * Unlike nvt_check_chip_id() (which reads ROM trim), nvt_check_fw_running()
	 * verifies EVENT_MAP_RESET_COMPLETE + EVENT_MAP_FWINFO checksum.
	 */
	mutex_lock(&ts->lock);
	ret = nvt_check_fw_running(ts);
	if (ret == 0) {
		dev_info(&spi->dev, "Preserving running SRAM firmware preloaded by bootloader\n");
		ts->fw_loaded = true;
		ts->boot_fw_preloaded = true;
	} else {
		dev_info(&spi->dev, "SRAM firmware not active on boot (ret=%d); resetting and streaming fallback\n", ret);
		nvt_ts_hw_reset(ts);
		if (ts->fw_cache && ts->fw_cache_len > 0) {
			ret = nvt_load_firmware_buf(ts, ts->fw_cache, ts->fw_cache_len);
			if (ret)
				dev_err(&spi->dev, "built-in fallback firmware load failed: %d\n", ret);
		}
	}
	mutex_unlock(&ts->lock);

	/*
	 * Always request user's own /vendor/firmware/novatek_ts_fw.bin asynchronously
	 * (falls back to novatek_ts_fw_01.bin -> novatek_ts_mp.bin) so every X6815C
	 * hardware revision gets its native vendor touch firmware cached in RAM.
	 */
	request_firmware_nowait(THIS_MODULE, true, "novatek_ts_fw.bin",
				&spi->dev, GFP_KERNEL, ts, nvt_ts_fw_callback);

	/* Standalone input device named "mtk-tpd" matching exact stock contract */
	ts->input_dev = devm_input_allocate_device(&spi->dev);
	if (!ts->input_dev) {
		ret = -ENOMEM;
		goto err_put_touch;
	}

	ts->input_dev->name = NVT_TS_NAME;
	ts->input_dev->id.bustype = BUS_SPI;
	ts->input_dev->dev.parent = &spi->dev;

	__set_bit(INPUT_PROP_DIRECT, ts->input_dev->propbit);
	__set_bit(EV_SYN, ts->input_dev->evbit);
	__set_bit(EV_KEY, ts->input_dev->evbit);
	__set_bit(EV_ABS, ts->input_dev->evbit);

	__set_bit(BTN_TOUCH, ts->input_dev->keybit);
	__set_bit(KEY_F13, ts->input_dev->keybit);
	__set_bit(KEY_F14, ts->input_dev->keybit);
	__set_bit(KEY_WAKEUP, ts->input_dev->keybit);

	input_set_abs_params(ts->input_dev, ABS_X, 0, ts->max_x + 1, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_Y, 0, ts->max_y + 1, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_PRESSURE, 0, 255, 0, 0);

	input_set_abs_params(ts->input_dev, ABS_MT_SLOT, 0, NVT_MAX_TOUCH_POINTS - 1, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_X, 0, ts->max_x, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_Y, 0, ts->max_y, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0, 100, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_TOUCH_MINOR, 0, 100, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_PRESSURE, 0, 1000, 0, 0);

	ret = input_mt_init_slots(ts->input_dev, NVT_MAX_TOUCH_POINTS, INPUT_MT_DIRECT);
	if (ret) {
		dev_err(&spi->dev, "input_mt_init_slots failed: %d\n", ret);
		goto err_put_touch;
	}

	ret = input_register_device(ts->input_dev);
	if (ret) {
		dev_err(&spi->dev, "input_register_device failed: %d\n", ret);
		goto err_put_touch;
	}

	if (gpio_is_valid(ts->irq_gpio))
		ts->irq = gpio_to_irq(ts->irq_gpio);
	if (ts->irq <= 0 && spi->irq > 0)
		ts->irq = spi->irq;
	if (ts->irq <= 0 && np_touch)
		ts->irq = irq_of_parse_and_map(np_touch, 0);

	if (ts->irq <= 0) {
		dev_err(&spi->dev, "Invalid IRQ number: %d\n", ts->irq);
		ret = -EINVAL;
		goto err_put_touch;
	}

	/* Matching hardware INT line: interrupts = <0xE 0x2> -> IRQF_TRIGGER_FALLING | IRQF_ONESHOT */
	ret = devm_request_threaded_irq(&spi->dev, ts->irq, NULL, nvt_ts_irq_thread,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					"NVT-ts", ts);
	if (ret) {
		dev_err(&spi->dev, "request_threaded_irq failed on %d: %d\n", ts->irq, ret);
		goto err_put_touch;
	}

	spi_set_drvdata(spi, ts);

	g_nvt_ts = ts;
	ts->double_tap2wake = false;
	device_init_wakeup(&spi->dev, true);

	if (!android_touch_kobj) {
		android_touch_kobj = kobject_create_and_add("android_touch", NULL);
		if (android_touch_kobj) {
			ret = sysfs_create_file(android_touch_kobj, &double_tap2wake_attr.attr);
			if (ret)
				dev_warn(&spi->dev, "sysfs_create_file double_tap2wake failed: %d\n", ret);
		}
	}

#if defined(CONFIG_DRM)
	ts->mi_disp_notifier.notifier_call = nvt_drm_notifier_callback;
	ret = mi_disp_register_client(&ts->mi_disp_notifier);
	if (ret)
		dev_warn(&spi->dev, "mi_disp_register_client failed: %d\n", ret);
	else
		dev_info(&spi->dev, "mi_disp_notifier registered successfully\n");
#endif

#if defined(CONFIG_FB)
	ts->fb_notifier.notifier_call = nvt_fb_notifier_callback;
	ret = fb_register_client(&ts->fb_notifier);
	if (ret)
		dev_warn(&spi->dev, "fb_register_client failed: %d\n", ret);
	else
		dev_info(&spi->dev, "fb_notifier registered successfully\n");
#endif

	if (dev_touch)
		put_device(dev_touch);
	if (np_touch)
		of_node_put(np_touch);

	dev_info(&spi->dev, "Novatek NT36xxx SPI touchscreen registered (IRQ %d, SPI %u Hz, DT2W opt-in)\n",
		 ts->irq, spi->max_speed_hz);
	return 0;

err_put_touch:
	if (ts->fw_cache) {
		vfree(ts->fw_cache);
		ts->fw_cache = NULL;
	}
	if (dev_touch)
		put_device(dev_touch);
	if (np_touch)
		of_node_put(np_touch);
	return ret;
}

static const struct of_device_id nvt_ts_spi_of_match[] = {
	{ .compatible = "novatek,NVT-ts-spi" },
	{ .compatible = "novatek,NVT-ts" },
	{ .compatible = "novatek,nt36xxx-spi" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, nvt_ts_spi_of_match);

static const struct spi_device_id nvt_ts_spi_id[] = {
	{ "NVT-ts-spi", 0 },
	{ "NVT-ts", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, nvt_ts_spi_id);

static int nvt_ts_spi_remove(struct spi_device *spi)
{
	struct nvt_ts_data *ts = spi_get_drvdata(spi);

	if (ts) {
#if defined(CONFIG_DRM)
		mi_disp_unregister_client(&ts->mi_disp_notifier);
#endif
#if defined(CONFIG_FB)
		fb_unregister_client(&ts->fb_notifier);
#endif
		if (android_touch_kobj) {
			sysfs_remove_file(android_touch_kobj, &double_tap2wake_attr.attr);
		}
		if (ts->fw_cache) {
			vfree(ts->fw_cache);
			ts->fw_cache = NULL;
		}
		if (g_nvt_ts == ts)
			g_nvt_ts = NULL;
	}
	return 0;
}

static const struct dev_pm_ops nvt_ts_pm_ops = {
	.suspend = nvt_ts_suspend,
	.resume  = nvt_ts_resume,
};

static struct spi_driver nvt_ts_spi_driver = {
	.driver = {
		.name           = NVT_DRIVER_NAME,
		.of_match_table = nvt_ts_spi_of_match,
		.pm             = &nvt_ts_pm_ops,
	},
	.probe  = nvt_ts_spi_probe,
	.remove = nvt_ts_spi_remove,
	.id_table = nvt_ts_spi_id,
};

module_spi_driver(nvt_ts_spi_driver);

MODULE_AUTHOR("rag12ghu-design");
MODULE_DESCRIPTION("Novatek NT36xxx SPI Touchscreen Driver");
MODULE_LICENSE("GPL v2");
