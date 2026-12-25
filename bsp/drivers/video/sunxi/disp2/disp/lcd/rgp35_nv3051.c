/*
 * Powkiddy V20 (A133P) RGP35_NV3051 MIPI-DSI panel driver.
 *
 * Reconstructed from the vendor 4.9.191 kernel binary so the mainline-ish
 * Tina4 4.9.191 kernel can drive the same panel on the Powkiddy V20.
 */
#include "panels.h"

extern s32 dsi_turn_on_peripheral_command(__u32 sel);

struct __lcd_panel rgp35_nv3051_panel;

static void lcd_power_on(u32 sel);
static void lcd_power_off(u32 sel);
static void lcd_bl_open(u32 sel);
static void lcd_bl_close(u32 sel);
static void lcd_panel_init(u32 sel);
static void lcd_panel_exit(u32 sel);

static void lcd_cfg_panel_info(struct panel_extend_para *info)
{
	u32 i = 0, j = 0;
	u32 items;
	u8 lcd_gamma_tbl[][2] = {
		{0, 0},
		{15, 15},
		{30, 30},
		{45, 45},
		{60, 60},
		{75, 75},
		{90, 90},
		{105, 105},
		{120, 120},
		{135, 135},
		{150, 150},
		{165, 165},
		{180, 180},
		{195, 195},
		{210, 210},
		{225, 225},
		{240, 240},
		{255, 255},
	};
	u32 lcd_cmap_tbl[2][3][4] = {
		{
			{0x1, 0x4, 0x9, 0xc},
			{0x0, 0x6, 0x8, 0xe},
			{0x2, 0x5, 0xa, 0xd},
		},
		{
			{0xc, 0x9, 0x4, 0x1},
			{0xe, 0x8, 0x6, 0x0},
			{0xd, 0xa, 0x5, 0x2},
		},
	};

	items = sizeof(lcd_gamma_tbl) / 2;
	for (i = 0; i < items - 1; i++) {
		u32 num = lcd_gamma_tbl[i + 1][0] - lcd_gamma_tbl[i][0];

		for (j = 0; j < num; j++) {
			u32 value = lcd_gamma_tbl[i][1] +
				((lcd_gamma_tbl[i + 1][1] - lcd_gamma_tbl[i][1])
				 * j) / num;

			info->lcd_gamma_tbl[lcd_gamma_tbl[i][0] + j] =
				(value << 16) + (value << 8) + value;
		}
	}
	info->lcd_gamma_tbl[255] = (lcd_gamma_tbl[items - 1][1] << 16) +
		(lcd_gamma_tbl[items - 1][1] << 8) +
		lcd_gamma_tbl[items - 1][1];

	memcpy(info->lcd_cmap_tbl, lcd_cmap_tbl, sizeof(lcd_cmap_tbl));
}

struct lcm_setting_table {
	u8 cmd;
	u32 count;
	u8 para_list[64];
};

static struct lcm_setting_table lcm_init_table[] = {
	{0xe0, 2, {0xab, 0xba} },
	{0xe1, 2, {0xba, 0xab} },
	{0xb1, 4, {0x10, 0x01, 0x47, 0xff} },
	{0xb2, 6, {0x0c, 0x08, 0x04, 0x50, 0x50, 0x14} },
	{0xb3, 3, {0x56, 0x12, 0xe0} },
	{0xb4, 3, {0x33, 0x30, 0x04} },
	{0xb6, 7, {0xb0, 0x00, 0x00, 0x10, 0x00, 0x10, 0x00} },
	{0xb8, 5, {0x05, 0x12, 0x29, 0x49, 0x48} },
	{0xb9, 38, {
		0x7f, 0x63, 0x52, 0x45, 0x42, 0x34, 0x39, 0x24,
		0x3e, 0x3d, 0x3c, 0x59, 0x46, 0x4d, 0x3e, 0x3d,
		0x30, 0x22, 0x00, 0x7f, 0x63, 0x52, 0x45, 0x42,
		0x34, 0x39, 0x24, 0x3e, 0x3d, 0x3c, 0x59, 0x46,
		0x4d, 0x3e, 0x3d, 0x30, 0x22, 0x00} },
	{0xc0, 16, {
		0x32, 0x10, 0x12, 0x34, 0x22, 0x22, 0x22, 0x22,
		0x90, 0x04, 0x90, 0x04, 0x0f, 0x00, 0x00, 0xc1} },
	{0xc1, 10, {
		0x12, 0x9f, 0x8e, 0x89, 0x90, 0x04, 0x90, 0x04,
		0x54, 0x40} },
	{0xc2, 12, {
		0x77, 0x09, 0x08, 0x89, 0x08, 0x11, 0x22, 0x33,
		0x44, 0x87, 0x18, 0x00} },
	{0xc3, 22, {
		0x88, 0x4a, 0x24, 0x24, 0x1e, 0x1f, 0x12, 0x0c,
		0x0e, 0x10, 0x04, 0x06, 0x24, 0x24, 0x02, 0x02,
		0x02, 0x02, 0x02, 0x02, 0x02, 0x02} },
	{0xc4, 22, {
		0x09, 0x0b, 0x24, 0x24, 0x1e, 0x1f, 0x13, 0x0d,
		0x0f, 0x11, 0x05, 0x07, 0x24, 0x24, 0x02, 0x02,
		0x02, 0x02, 0x02, 0x02, 0x02, 0x02} },
	{0xc6, 2, {0x46, 0x55} },
	{0xc8, 6, {0x12, 0x00, 0x31, 0x42, 0x34, 0x16} },
	{0xca, 2, {0x18, 0x43} },
	{0xcd, 8, {0x0e, 0x64, 0x64, 0x2c, 0x16, 0x6b, 0x06, 0xb3} },
	{0xd2, 4, {0xe3, 0x2b, 0x38, 0x08} },
	{0xd4, 11, {0x00, 0x01, 0x00, 0x0e, 0x04, 0x44, 0x08, 0x10, 0x00, 0x00, 0x00} },
	{0xe6, 8, {0x80, 0x09, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff} },
	{0xf0, 5, {0x12, 0x03, 0x20, 0x00, 0xff} },
	{0xf3, 1, {0x03} },
	{0x11, 0, {0} },
	{0xfe, 0xfe, {0x78} },
	{0x29, 0, {0} },
	{0xfe, 0xfe, {0x14} },
	{0xff, 0xff, {0} },
};

static void lcd_panel_init(u32 sel)
{
	struct lcm_setting_table *tbl;

	sunxi_lcd_dsi_clk_enable(sel);
	sunxi_lcd_delay_ms(120);
	pr_info(" >>>>> RGP35 LCD <<<<<\n");

	for (tbl = lcm_init_table; tbl->count != 0xff; tbl++) {
		if (tbl->count == 0xfe)
			sunxi_lcd_delay_ms(tbl->para_list[0]);
		else
			sunxi_lcd_dsi_gen_write(sel, tbl->cmd,
						tbl->para_list, tbl->count);
	}
	dsi_turn_on_peripheral_command(sel);
	sunxi_lcd_delay_ms(50);
}

static void lcd_panel_exit(u32 sel)
{
	/* Keep panel state as-is; the vendor driver has an empty exit hook. */
}

static void lcd_power_on(u32 sel)
{
	sunxi_lcd_power_enable(sel, 0);
	sunxi_lcd_delay_ms(10);
	sunxi_lcd_power_enable(sel, 1);
	sunxi_lcd_delay_ms(10);
	sunxi_lcd_pin_cfg(sel, 1);
	sunxi_lcd_delay_ms(50);
	sunxi_lcd_gpio_set_value(sel, 0, 1);
	sunxi_lcd_delay_ms(100);
	sunxi_lcd_gpio_set_value(sel, 0, 0);
	sunxi_lcd_delay_ms(100);
	sunxi_lcd_gpio_set_value(sel, 0, 1);
	sunxi_lcd_delay_ms(100);
}

static void lcd_power_off(u32 sel)
{
	sunxi_lcd_pin_cfg(sel, 0);
	sunxi_lcd_delay_ms(20);
	sunxi_lcd_gpio_set_value(sel, 0, 0);
	sunxi_lcd_delay_ms(5);
	sunxi_lcd_power_disable(sel, 1);
	sunxi_lcd_delay_ms(5);
	sunxi_lcd_power_disable(sel, 0);
}

static void lcd_bl_open(u32 sel)
{
	sunxi_lcd_pwm_enable(sel);
	sunxi_lcd_backlight_enable(sel);
}

static void lcd_bl_close(u32 sel)
{
	sunxi_lcd_backlight_disable(sel);
	sunxi_lcd_pwm_disable(sel);
}

static s32 lcd_open_flow(u32 sel)
{
	LCD_OPEN_FUNC(sel, lcd_power_on, 10);
	LCD_OPEN_FUNC(sel, lcd_panel_init, 10);
	LCD_OPEN_FUNC(sel, sunxi_lcd_tcon_enable, 50);
	LCD_OPEN_FUNC(sel, lcd_bl_open, 0);
	return 0;
}

static s32 lcd_close_flow(u32 sel)
{
	LCD_CLOSE_FUNC(sel, lcd_bl_close, 0);
	LCD_CLOSE_FUNC(sel, sunxi_lcd_tcon_disable, 0);
	LCD_CLOSE_FUNC(sel, lcd_panel_exit, 200);
	LCD_CLOSE_FUNC(sel, lcd_power_off, 500);
	return 0;
}

static s32 lcd_user_defined_func(u32 sel, u32 para1, u32 para2, u32 para3)
{
	return 0;
}

struct __lcd_panel rgp35_nv3051_panel = {
	.name = "RGP35_NV3051",
	.func = {
		.cfg_panel_info = lcd_cfg_panel_info,
		.cfg_open_flow = lcd_open_flow,
		.cfg_close_flow = lcd_close_flow,
		.lcd_user_defined_func = lcd_user_defined_func,
	},
};