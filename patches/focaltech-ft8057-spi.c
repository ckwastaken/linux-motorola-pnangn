// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPI driver for the flash-less ("0flash", PRAM/DRAM host download) FocalTech
 * FT8057 TDDI touch controller on Motorola Moto G 5G (2023) (pnangn, CSOT).
 *
 * Protocol derived from FocalTech's GPL reference driver (focaltech_0flash_mmi_v2):
 *   - SPI v2 protocol with Kermit CRC-16 read validation
 *   - 0x55 ROMBOOT entry -> PRAM write (0xAD/0xAE) -> DRAM write -> 0x08 start
 *   - 10-finger MT-B reporting from register 0x01
 *   - DRM panel follower (reloads firmware on every panel prepare/enable)
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include <drm/drm_panel.h>

#define FTS_SPI_BUF_LEN			(32 * 1024 + 16)
#define FTS_SPI_PACKET_LEN		(32 * 1024 - 16)
#define FTS_SPI_RETRY			3
#define FTS_CS_HIGH_DELAY_US		150

#define FTS_DATA_CRC_EN			0x20
#define FTS_WRITE_CMD			0x00
#define FTS_READ_CMD			(0x80 | FTS_DATA_CRC_EN)
#define FTS_SPI_DUMMY_BYTE		3

#define FTS_CMD_START1			0x55
#define FTS_CMD_READ_ID			0x90
#define FTS_ROMBOOT_CMD_SET_ADDR	0xAD
#define FTS_ROMBOOT_CMD_WRITE		0xAE
#define FTS_ROMBOOT_CMD_START_APP	0x08
#define FTS_ROMBOOT_CMD_ECC		0xCC
#define FTS_ROMBOOT_CMD_ECC_FINISH	0xCE
#define FTS_ROMBOOT_CMD_ECC_READ	0xCD

#define FTS_PRAM_SADDR			0x000000
#define FTS_DRAM_SADDR			0xD00000
#define FTS_APP_INFO_OFFSET		0x100
#define FTS_MIN_FW_LEN			0x120
#define FTS_AL2_FCS_COEF		0x8408
#define FTS_ECC_POLY			((1 << 15) + (1 << 10) + (1 << 3))
#define FTS_ECC_OK_A5			0xA5
#define FTS_ECC_TIMEOUT			100

#define FTS_REG_CHIP_ID_H		0xA3
#define FTS_REG_CHIP_ID_L		0x9F

#define FTS_MAX_FINGERS			10
#define FTS_ONE_TCH_LEN			6
#define FTS_TOUCH_DATA_LEN		(FTS_MAX_FINGERS * FTS_ONE_TCH_LEN + 2)
#define FTS_TOUCH_DOWN			0
#define FTS_TOUCH_UP			1
#define FTS_TOUCH_CONTACT		2

#define FTS_DEFAULT_FW			"focaltech/focaltech-csot-ft8057-07-0000-pnangn.bin"

struct fts_ft8057 {
	struct spi_device *spi;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset_gpio;
	const struct firmware *fw;
	const char *fw_name;

	struct mutex lock;
	u8 *tx_buf;
	u8 *rx_buf;

	struct drm_panel_follower follower;
	struct work_struct load_work;
	bool loaded;
};

static u16 fts_crc_kermit(const u8 *data, u32 len)
{
	u16 crc = 0xffff;
	u32 i, j;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (j = 0; j < 8; j++) {
			if (crc & 0x01)
				crc = (crc >> 1) ^ 0x8408;
			else
				crc >>= 1;
		}
	}

	return crc;
}

static u16 fts_ecc_host(const u8 *data, u32 len)
{
	u16 ecc = 0;
	u32 i, j;

	for (i = 0; i < len; i += 2) {
		ecc ^= ((u16)data[i] << 8) | data[i + 1];
		for (j = 0; j < 16; j++) {
			if (ecc & 0x01)
				ecc = (u16)((ecc >> 1) ^ FTS_ECC_POLY);
			else
				ecc >>= 1;
		}
	}

	return ecc;
}

static int fts_spi_xfer(struct fts_ft8057 *ts, u32 len)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx_buf,
		.rx_buf = ts->rx_buf,
		.len = len,
	};
	struct spi_message msg;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	return spi_sync(ts->spi, &msg);
}

/* caller holds ts->lock */
static int fts_write(struct fts_ft8057 *ts, const u8 *buf, u32 len)
{
	u32 datalen = len - 1;
	u32 txlen;
	int i, ret = -EIO;

	if (!len || len + 8 > FTS_SPI_BUF_LEN)
		return -EINVAL;

	txlen = 4;
	ts->tx_buf[0] = buf[0];
	ts->tx_buf[1] = FTS_WRITE_CMD;
	ts->tx_buf[2] = (datalen >> 8) & 0xff;
	ts->tx_buf[3] = datalen & 0xff;
	if (datalen > 0) {
		memset(ts->tx_buf + 4, 0, FTS_SPI_DUMMY_BYTE);
		memcpy(ts->tx_buf + 4 + FTS_SPI_DUMMY_BYTE, buf + 1, datalen);
		txlen += FTS_SPI_DUMMY_BYTE + datalen;
	}

	for (i = 0; i < FTS_SPI_RETRY; i++) {
		ret = fts_spi_xfer(ts, txlen);
		if (!ret && !(ts->rx_buf[3] & 0xa0))
			return 0;
		ret = -EIO;
		udelay(FTS_CS_HIGH_DELAY_US);
	}

	return ret;
}

/* caller holds ts->lock */
static int fts_read(struct fts_ft8057 *ts, u8 cmd, u8 *out, u32 rlen)
{
	u32 txlen = 4 + FTS_SPI_DUMMY_BYTE + rlen + 2;
	u16 crc_calc, crc_read;
	int i, ret = -EIO;

	if (txlen > FTS_SPI_BUF_LEN)
		return -EINVAL;

	memset(ts->tx_buf, 0, txlen);
	ts->tx_buf[0] = cmd;
	ts->tx_buf[1] = FTS_READ_CMD;
	ts->tx_buf[2] = (rlen >> 8) & 0xff;
	ts->tx_buf[3] = rlen & 0xff;

	for (i = 0; i < FTS_SPI_RETRY; i++) {
		ret = fts_spi_xfer(ts, txlen);
		if (!ret && !(ts->rx_buf[3] & 0xa0)) {
			u8 *data = ts->rx_buf + 4 + FTS_SPI_DUMMY_BYTE;

			crc_calc = fts_crc_kermit(data, rlen);
			crc_read = ((u16)data[rlen + 1] << 8) | data[rlen];
			if (crc_calc == crc_read) {
				memcpy(out, data, rlen);
				return 0;
			}
		}
		ret = -EIO;
		udelay(FTS_CS_HIGH_DELAY_US);
	}

	return ret;
}

static void fts_reset_to_boot(struct fts_ft8057 *ts)
{
	if (!ts->reset_gpio)
		return;

	/* active-low reset */
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	usleep_range(1000, 2000);
}

static int fts_enter_boot(struct fts_ft8057 *ts)
{
	u8 cmd = FTS_CMD_START1;
	u8 id[2];
	int i, j, ret;

	for (i = 0; i < 20; i++) {
		fts_reset_to_boot(ts);
		msleep(8 + i);

		for (j = 0; j < 3; j++) {
			ret = fts_write(ts, &cmd, 1);
			if (ret)
				continue;
			msleep(8);
			ret = fts_read(ts, FTS_CMD_READ_ID, id, sizeof(id));
			if (!ret && id[0] != 0x00 && id[0] != 0xff) {
				dev_info(&ts->spi->dev,
					 "romboot id: %02x %02x (try %d)\n",
					 id[0], id[1], i);
				return 0;
			}
		}
	}

	return -EIO;
}

static int fts_dpram_write(struct fts_ft8057 *ts, u32 base,
			   const u8 *buf, u32 len)
{
	u8 *pkt;
	u32 offset = 0;
	int ret = 0;

	pkt = kmalloc(FTS_SPI_PACKET_LEN + 1, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	while (offset < len) {
		u32 chunk = min_t(u32, FTS_SPI_PACKET_LEN, len - offset);
		u32 addr = base + offset;
		u8 acmd[4] = {
			FTS_ROMBOOT_CMD_SET_ADDR,
			(addr >> 16) & 0xff,
			(addr >> 8) & 0xff,
			addr & 0xff,
		};

		ret = fts_write(ts, acmd, sizeof(acmd));
		if (ret)
			break;

		pkt[0] = FTS_ROMBOOT_CMD_WRITE;
		memcpy(pkt + 1, buf + offset, chunk);
		ret = fts_write(ts, pkt, chunk + 1);
		if (ret)
			break;

		offset += chunk;
	}

	kfree(pkt);
	return ret;
}

static int fts_ecc_check(struct fts_ft8057 *ts, const u8 *buf, u32 len, u32 base)
{
	u8 cmd[7] = {
		FTS_ROMBOOT_CMD_ECC,
		(base >> 16) & 0xff,
		(base >> 8) & 0xff,
		base & 0xff,
		(len >> 16) & 0xff,
		(len >> 8) & 0xff,
		len & 0xff,
	};
	u8 val[2];
	u16 ecc_host, ecc_tp;
	int i, ret;

	ret = fts_write(ts, cmd, sizeof(cmd));
	if (ret)
		return ret;
	usleep_range(2000, 3000);

	for (i = 0; i < FTS_ECC_TIMEOUT; i++) {
		ret = fts_read(ts, FTS_ROMBOOT_CMD_ECC_FINISH, val, 1);
		if (ret)
			return ret;
		if (val[0] == FTS_ECC_OK_A5 || val[0] == 0x00)
			break;
		usleep_range(1000, 1500);
	}
	if (i >= FTS_ECC_TIMEOUT) {
		dev_err(&ts->spi->dev, "ecc finish timeout (0x%02x)\n", val[0]);
		return -ETIMEDOUT;
	}

	ret = fts_read(ts, FTS_ROMBOOT_CMD_ECC_READ, val, 2);
	if (ret)
		return ret;

	ecc_tp = ((u16)val[0] << 8) | val[1];
	ecc_host = fts_ecc_host(buf, len & ~1U);
	if (ecc_tp != ecc_host) {
		dev_warn(&ts->spi->dev,
			 "ecc mismatch @0x%x: tp=0x%04x host=0x%04x\n",
			 base, ecc_tp, ecc_host);
		return -EIO;
	}

	return 0;
}

static int fts_download_fw(struct fts_ft8057 *ts)
{
	const u8 *buf;
	u32 len, pram_len, dram_len;
	u16 code_len, code_len_n, const_len, const_len_n;
	u8 start_cmd = FTS_ROMBOOT_CMD_START_APP;
	u8 id[2] = {};
	int ret;

	if (!ts->fw) {
		ret = request_firmware(&ts->fw, ts->fw_name, &ts->spi->dev);
		if (ret) {
			dev_err(&ts->spi->dev, "firmware %s load failed: %d\n",
				ts->fw_name, ret);
			return ret;
		}
	}

	buf = ts->fw->data;
	len = ts->fw->size;
	if (len < FTS_MIN_FW_LEN)
		return -EINVAL;

	/* Verified on pnangn FT8057 firmware: length_coefficient = 2 */
	code_len = ((u16)buf[FTS_APP_INFO_OFFSET + 0] << 8) |
		   buf[FTS_APP_INFO_OFFSET + 1];
	code_len_n = ((u16)buf[FTS_APP_INFO_OFFSET + 2] << 8) |
		     buf[FTS_APP_INFO_OFFSET + 3];
	if ((u16)(code_len + code_len_n) != 0xffff) {
		dev_err(&ts->spi->dev, "bad pram code len %04x/%04x\n",
			code_len, code_len_n);
		return -EINVAL;
	}
	pram_len = (u32)code_len * 2;
	if (pram_len < FTS_MIN_FW_LEN || pram_len > len)
		return -EINVAL;

	ret = fts_enter_boot(ts);
	if (ret)
		return ret;

	ret = fts_dpram_write(ts, FTS_PRAM_SADDR, buf, pram_len);
	if (ret)
		return ret;

	ret = fts_ecc_check(ts, buf, pram_len, FTS_PRAM_SADDR);
	if (ret)
		return ret;

	const_len = ((u16)buf[FTS_APP_INFO_OFFSET + 8] << 8) |
		    buf[FTS_APP_INFO_OFFSET + 9];
	const_len_n = ((u16)buf[FTS_APP_INFO_OFFSET + 10] << 8) |
		      buf[FTS_APP_INFO_OFFSET + 11];
	if ((u16)(const_len + const_len_n) == 0xffff && const_len > 0) {
		dram_len = (u32)const_len * 2;
		if (pram_len + dram_len <= len) {
			ret = fts_dpram_write(ts, FTS_DRAM_SADDR,
					      buf + pram_len, dram_len);
			if (ret)
				return ret;
			ret = fts_ecc_check(ts, buf + pram_len, dram_len,
					    FTS_DRAM_SADDR);
			if (ret)
				return ret;
		}
	}

	ret = fts_write(ts, &start_cmd, 1);
	if (ret)
		return ret;
	msleep(20);

	fts_read(ts, FTS_REG_CHIP_ID_H, &id[0], 1);
	fts_read(ts, FTS_REG_CHIP_ID_L, &id[1], 1);
	dev_info(&ts->spi->dev,
		 "FT8057 fw loaded (pram=%u B, chip id=%02x%02x)\n",
		 pram_len, id[0], id[1]);

	return 0;
}

static void fts_load_work(struct work_struct *work)
{
	struct fts_ft8057 *ts = container_of(work, struct fts_ft8057, load_work);
	int ret;

	mutex_lock(&ts->lock);
	ret = fts_download_fw(ts);
	if (!ret) {
		ts->loaded = true;
		enable_irq(ts->spi->irq);
	} else {
		dev_err(&ts->spi->dev, "firmware download failed: %d\n", ret);
	}
	mutex_unlock(&ts->lock);
}

static irqreturn_t fts_irq_handler(int irq, void *dev_id)
{
	struct fts_ft8057 *ts = dev_id;
	u8 buf[FTS_TOUCH_DATA_LEN];
	int i, ret;

	mutex_lock(&ts->lock);
	if (!ts->loaded) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	ret = fts_read(ts, 0x01, buf, sizeof(buf));
	mutex_unlock(&ts->lock);
	if (ret)
		return IRQ_HANDLED;

	if (buf[1] == 0xef && buf[2] == 0xef && buf[3] == 0xef) {
		schedule_work(&ts->load_work);
		return IRQ_HANDLED;
	}

	for (i = 0; i < FTS_MAX_FINGERS; i++) {
		u32 base = FTS_ONE_TCH_LEN * i + 2;
		u8 id = buf[base + 2] >> 4;
		u8 flag = buf[base] >> 6;
		u16 x, y;
		u8 p;

		if (id >= FTS_MAX_FINGERS)
			break;

		x = ((u16)(buf[base] & 0x0f) << 8) | buf[base + 1];
		y = ((u16)(buf[base + 2] & 0x0f) << 8) | buf[base + 3];
		p = buf[base + 4];

		input_mt_slot(ts->input, id);
		if (flag == FTS_TOUCH_DOWN || flag == FTS_TOUCH_CONTACT) {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
			input_report_abs(ts->input, ABS_MT_PRESSURE, p ? p : 0x3f);
		} else if (flag == FTS_TOUCH_UP) {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return IRQ_HANDLED;
}

static int fts_panel_prepared(struct drm_panel_follower *follower)
{
	struct fts_ft8057 *ts = container_of(follower, struct fts_ft8057, follower);

	schedule_work(&ts->load_work);
	return 0;
}

static int fts_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct fts_ft8057 *ts = container_of(follower, struct fts_ft8057, follower);

	cancel_work_sync(&ts->load_work);
	mutex_lock(&ts->lock);
	if (ts->loaded) {
		disable_irq(ts->spi->irq);
		ts->loaded = false;
	}
	mutex_unlock(&ts->lock);

	return 0;
}

static const struct drm_panel_follower_funcs fts_follower_funcs = {
	.panel_prepared = fts_panel_prepared,
	.panel_unpreparing = fts_panel_unpreparing,
};

static int fts_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct fts_ft8057 *ts;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->spi = spi;
	ts->fw_name = FTS_DEFAULT_FW;
	device_property_read_string(dev, "firmware-name", &ts->fw_name);

	mutex_init(&ts->lock);
	INIT_WORK(&ts->load_work, fts_load_work);

	ts->tx_buf = devm_kmalloc(dev, FTS_SPI_BUF_LEN, GFP_KERNEL | GFP_DMA);
	ts->rx_buf = devm_kmalloc(dev, FTS_SPI_BUF_LEN, GFP_KERNEL | GFP_DMA);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return PTR_ERR(ts->reset_gpio);

	spi->bits_per_word = 8;
	spi->mode = SPI_MODE_0;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "FocalTech FT8057 SPI Touchscreen";
	ts->input->id.bustype = BUS_SPI;

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 720, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 1600, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);

	ret = input_mt_init_slots(ts->input, FTS_MAX_FINGERS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, fts_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT |
					IRQF_NO_AUTOEN,
					"focaltech-ft8057", ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ\n");

	spi_set_drvdata(spi, ts);

	ts->follower.funcs = &fts_follower_funcs;
	ret = drm_panel_add_follower(dev, &ts->follower);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register panel follower\n");

	return 0;
}

static void fts_remove(struct spi_device *spi)
{
	struct fts_ft8057 *ts = spi_get_drvdata(spi);

	drm_panel_remove_follower(&ts->follower);
	cancel_work_sync(&ts->load_work);
	release_firmware(ts->fw);
}

static const struct of_device_id fts_of_match[] = {
	{ .compatible = "focaltech,ft8057-spi" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, fts_of_match);

static struct spi_driver fts_driver = {
	.driver = {
		.name = "focaltech-ft8057-spi",
		.of_match_table = fts_of_match,
	},
	.probe = fts_probe,
	.remove = fts_remove,
};
module_spi_driver(fts_driver);

MODULE_DESCRIPTION("FocalTech FT8057 0flash SPI touchscreen driver");
MODULE_LICENSE("GPL");
