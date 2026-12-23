// SPDX-License-Identifier: GPL-2.0-only
/*
 * Motorola Moto G 5G (2023) (pnangn) 6.53" 720x1600 120 Hz video mode panels
 *
 * Supports both shipping panel variants verified from stock dtbo.img:
 *   - CSOT FT8057  ("csot,ft8057-hdplus-653",  fragment@84)
 *   - DJN  NT36528 ("djn,nt36528-hdplus-653",  fragment@83)
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>

struct pnangn_panel_desc {
	const struct drm_display_mode mode;
	void (*init_seq)(struct mipi_dsi_multi_context *dsi_ctx);
	void (*off_seq)(struct mipi_dsi_multi_context *dsi_ctx);
	bool bl_lsb_first_shift1;
	u16 bl_max;
	u16 bl_default;
};

struct pnangn_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct pnangn_panel_desc *desc;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
};

static const struct regulator_bulk_data pnangn_panel_supplies[] = {
	{ .supply = "vddio" },	/* 1.8 V IO */
	{ .supply = "vsp" },	/* +5.5 V LCD bias (AVDD) */
	{ .supply = "vsn" },	/* -5.5 V LCD bias (AVEE) */
};

static inline struct pnangn_panel *to_pnangn_panel(struct drm_panel *panel)
{
	return container_of(panel, struct pnangn_panel, panel);
}

/*
 * Stock reset sequence: <0 3>, <1 3>, <0 3>, <1 11> (in logical panel-reset
 * polarity where 1 = deasserted/high, 0 = asserted/low).
 * Our DT reset-gpios uses GPIO_ACTIVE_LOW, so gpiod 1 = asserted (low) and
 * gpiod 0 = deasserted (high).
 */
static int pnangn_panel_power_on(struct pnangn_panel *ctx)
{
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(pnangn_panel_supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			while (--i >= 0)
				regulator_disable(ctx->supplies[i].consumer);
			return ret;
		}
		usleep_range(i ? 3000 : 10000, i ? 4000 : 11000);
	}

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(11000, 12000);

	return 0;
}

static void pnangn_panel_power_off(struct pnangn_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	regulator_bulk_disable(ARRAY_SIZE(pnangn_panel_supplies), ctx->supplies);
}

/* CSOT FT8057: exact DCS init sequence from pnangn dtbo fragment@84 */
static void csot_ft8057_init_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x80, 0x57, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x80, 0x57);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0xb2);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xca, 0x0b);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0xb5);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xca, 0x04);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x55, 0x01);
	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 100);
	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
}

static void csot_ft8057_off_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_set_display_off_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 100);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf7, 0x5a, 0xa5, 0x95, 0x27);
}

/* DJN NT36528: exact DCS init sequence from pnangn dtbo fragment@83 */
static void djn_nt36528_init_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x10);
	mipi_dsi_msleep(dsi_ctx, 1);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x68, 0x04);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x55, 0x01);
	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 90);
}

static void djn_nt36528_off_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_set_display_off_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 60);
}

static int pnangn_panel_prepare(struct drm_panel *panel)
{
	struct pnangn_panel *ctx = to_pnangn_panel(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	int ret;

	ret = pnangn_panel_power_on(ctx);
	if (ret)
		return ret;

	ctx->desc->init_seq(&dsi_ctx);
	if (dsi_ctx.accum_err) {
		pnangn_panel_power_off(ctx);
		return dsi_ctx.accum_err;
	}

	return 0;
}

static int pnangn_panel_unprepare(struct drm_panel *panel)
{
	struct pnangn_panel *ctx = to_pnangn_panel(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->desc->off_seq(&dsi_ctx);
	pnangn_panel_power_off(ctx);

	return dsi_ctx.accum_err;
}

static int pnangn_panel_get_modes(struct drm_panel *panel,
				  struct drm_connector *connector)
{
	struct pnangn_panel *ctx = to_pnangn_panel(panel);

	return drm_connector_helper_get_modes_fixed(connector, &ctx->desc->mode);
}

static const struct drm_panel_funcs pnangn_panel_funcs = {
	.prepare = pnangn_panel_prepare,
	.unprepare = pnangn_panel_unprepare,
	.get_modes = pnangn_panel_get_modes,
};

static int pnangn_panel_bl_update_status(struct backlight_device *bl)
{
	struct pnangn_panel *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	u8 payload[3];

	payload[0] = MIPI_DCS_SET_DISPLAY_BRIGHTNESS;
	if (ctx->desc->bl_lsb_first_shift1) {
		/*
		 * CSOT FT8057: qcom,mdss-dsi-bl-level-align = <1>,
		 * HBM off = 51 CC 0C (0x0666 << 1 = 0x0CCC, LSB first),
		 * HBM on  = 51 FF 0E.
		 */
		u16 val = brightness << 1;

		payload[1] = val & 0xff;
		payload[2] = (val >> 8) & 0xff;
	} else {
		/*
		 * DJN NT36528: big-endian 11-bit DCS 0x51,
		 * HBM off = 51 06 66, HBM on = 51 07 FF.
		 */
		payload[1] = (brightness >> 8) & 0xff;
		payload[2] = brightness & 0xff;
	}

	return mipi_dsi_dcs_write_buffer(ctx->dsi, payload, sizeof(payload));
}

static const struct backlight_ops pnangn_panel_bl_ops = {
	.update_status = pnangn_panel_bl_update_status,
};

static struct backlight_device *pnangn_panel_create_backlight(struct pnangn_panel *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = ctx->desc->bl_default,
		.max_brightness = ctx->desc->bl_max,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
					      &pnangn_panel_bl_ops, &props);
}

static int pnangn_panel_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct pnangn_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct pnangn_panel, panel,
				   &pnangn_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = of_device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(pnangn_panel_supplies),
					    pnangn_panel_supplies, &ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;
	ctx->panel.backlight = pnangn_panel_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to create backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret < 0)
		return ret;

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");

	return 0;
}

/*
 * CSOT FT8057: 720x1600 @ 120 Hz
 * htotal = 720 + 52 + 4 + 20 = 796
 * vtotal = 1600 + 350 + 6 + 28 = 1984
 * clock  = 796 * 1984 * 120 / 1000 = 189512 kHz
 */
static const struct pnangn_panel_desc csot_ft8057_desc = {
	.mode = {
		.clock = (720 + 52 + 4 + 20) * (1600 + 350 + 6 + 28) * 120 / 1000,
		.hdisplay = 720,
		.hsync_start = 720 + 52,
		.hsync_end = 720 + 52 + 4,
		.htotal = 720 + 52 + 4 + 20,
		.vdisplay = 1600,
		.vsync_start = 1600 + 350,
		.vsync_end = 1600 + 350 + 6,
		.vtotal = 1600 + 350 + 6 + 28,
		.width_mm = 68,
		.height_mm = 151,
	},
	.init_seq = csot_ft8057_init_seq,
	.off_seq = csot_ft8057_off_seq,
	.bl_lsb_first_shift1 = true,
	.bl_max = 1638,
	.bl_default = 739,
};

/*
 * DJN NT36528: 720x1600 @ 120 Hz
 * htotal = 720 + 20 + 4 + 60 = 804
 * vtotal = 1600 + 341 + 4 + 20 = 1965
 * clock  = 804 * 1965 * 120 / 1000 = 189583 kHz
 */
static const struct pnangn_panel_desc djn_nt36528_desc = {
	.mode = {
		.clock = (720 + 20 + 4 + 60) * (1600 + 341 + 4 + 20) * 120 / 1000,
		.hdisplay = 720,
		.hsync_start = 720 + 20,
		.hsync_end = 720 + 20 + 4,
		.htotal = 720 + 20 + 4 + 60,
		.vdisplay = 1600,
		.vsync_start = 1600 + 341,
		.vsync_end = 1600 + 341 + 4,
		.vtotal = 1600 + 341 + 4 + 20,
		.width_mm = 68,
		.height_mm = 151,
	},
	.init_seq = djn_nt36528_init_seq,
	.off_seq = djn_nt36528_off_seq,
	.bl_lsb_first_shift1 = false,
	.bl_max = 1638,
	.bl_default = 739,
};

static const struct of_device_id pnangn_panel_of_match[] = {
	{ .compatible = "csot,ft8057-hdplus-653", .data = &csot_ft8057_desc },
	{ .compatible = "djn,nt36528-hdplus-653", .data = &djn_nt36528_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pnangn_panel_of_match);

static struct mipi_dsi_driver pnangn_panel_driver = {
	.probe = pnangn_panel_probe,
	.driver = {
		.name = "panel-motorola-pnangn",
		.of_match_table = pnangn_panel_of_match,
	},
};
module_mipi_dsi_driver(pnangn_panel_driver);

MODULE_DESCRIPTION("Motorola Moto G 5G (2023) pnangn DSI panel driver");
MODULE_LICENSE("GPL");
