// SPDX-License-Identifier: GPL-2.0+
/*
 * ZTE ZXHN G7615AV5 (ZX279133, VID=104) board support — Syzygy M6.19-OPEN
 *
 * Hardware facts taken from the unit's factory backup / ZTE Linux DTS:
 *   - SoC ZX279133 (4x Cortex-A53), 512 MiB DDR @0x80000000, 256 MiB SPI-NAND
 *   - 3 panel keys (active-low): RESET=GPIO25 (gpio1.9), WPS=GPIO47 (gpio2.15),
 *     WLAN=GPIO48 (gpio3.0)
 *   - 16-bit serial LED shift register (active-low):
 *       DATA=GPIO23 (gpio1.7), CLK=GPIO26 (gpio1.10), LATCH=GPIO27 (gpio1.11)
 *     bit1=wps, bit2=wlan, bit3=lan4, bit5=lan3, bit8=pon, bit9=los,
 *     bit10=net, bit11=fttr, bit12=lan1, bit13=lan2
 *   - ZX279133 pinctrl has a non-linear 70-pin mux table (gpio-ranges); the
 *     mux engine below is the same table ZTE's stock U-Boot/Linux use.
 *   - Recovery Ethernet: LAN2/LAN3/LAN4 = 3x internal GE PHY (MDIO0 0x0b..0x0d)
 *     via SMAC1..3.  LAN1 2.5G (RTL8226B behind ZX279201A companion switch)
 *     is left to Linux; it needs the ~60 KiB ZX279201A driver.
 */

#include <command.h>
#include <console.h>
#include <cpu_func.h>
#include <init.h>
#include <asm/armv8/mmu.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/system.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <env.h>
#include <linux/sizes.h>
#include "g7615_spinand.h"
#include "g7615_boot.h"
#include "syzygy_board_config.h"

DECLARE_GLOBAL_DATA_PTR;

/* Populated in lowlevel_init.S before relocation; must reside in .data (not .bss) */
u32 g_g7615_boot_mode __section(".data") = 0;

const char *g7615_boot_mode_str(void)
{
	if (g_g7615_boot_mode == 1)
		return "wps";
	if (g_g7615_boot_mode == 2)
		return "httpd-auto";
	if (g_g7615_boot_mode == 3)
		return "auto-directboot";
	if (g_g7615_boot_mode == 4)
		return "keys-pending";
	return "manual";
}

#define ZX279133_DDR_BASE		0x80000000UL
/* Stay below 0x9e000000 so stock Stage-2 (0x9ecf4000) & top reserved DDR stay untouched */
#define ZX279133_DDR_SAFE_SIZE		0x1e000000UL

#define ZX279133_TOPCRM_RESET_REG	0x10e10204UL
#define ZX279133_WDT_BASE		0x14f09000UL
#define ZX279133_WDT_STRIDE		0x1000UL
#define ZX279133_WDT_COUNT		4U
#define ZX279133_WDT_FEED		0x18
#define ZX279133_WDT_CONTROL		0x1c
#define ZX279133_WDT_KEY		0x12340000U
#define ZX279133_WDT_TOGGLE		0x0c

void g7615_wdt_kick(void)
{
	unsigned int i;

	for (i = 0; i < ZX279133_WDT_COUNT; i++) {
		void __iomem *wdt = (void __iomem *)(ZX279133_WDT_BASE + i * ZX279133_WDT_STRIDE);

		if (readl(wdt + ZX279133_WDT_CONTROL) & BIT(0))
			writel((readl(wdt + ZX279133_WDT_FEED) ^ ZX279133_WDT_TOGGLE) |
			       ZX279133_WDT_KEY, wdt + ZX279133_WDT_FEED);
	}
}

#define ZX279133_GPIO_BASE		0x10d10000UL
#define ZX279133_GPIO_BANK_STRIDE	0x40UL
#define ZX279133_GPIO_DIR		0x00
#define ZX279133_GPIO_DATA		0x14
#define ZX279133_GPIO_SET		0x18
#define ZX279133_GPIO_CLEAR		0x1c

#define G7615_GPIO_KEY_WLAN		SYZYGY_GPIO_KEY_WLAN
#define G7615_GPIO_KEY_WPS		SYZYGY_GPIO_KEY_WPS
#define G7615_GPIO_KEY_RESET		SYZYGY_GPIO_KEY_RESET
#define G7615_GPIO_LED_WPS_G		SYZYGY_GPIO_LED_WPS
#define G7615_GPIO_LED_POWER		SYZYGY_GPIO_LED_POWER

static struct mm_region zx279133_mem_map[] = {
	{
		/* SoC MMIO peripherals (UART0, GPIO, TOPCRM, SPIFC, GIC, WDT) */
		.virt = 0x00000000UL,
		.phys = 0x00000000UL,
		.size = 0x40000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE |
			 PTE_BLOCK_PXN | PTE_BLOCK_UXN
	}, {
		/* Low 256 MiB DDR4 (cached) */
		.virt = 0x80000000UL,
		.phys = 0x80000000UL,
		.size = 0x10000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_INNER_SHARE
	}, {
		/* 16 MiB Non-Cacheable NPU/IDM DMA Arena */
		.virt = 0x90000000UL,
		.phys = 0x90000000UL,
		.size = 0x01000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL_NC) |
			 PTE_BLOCK_NON_SHARE
	}, {
		/* Upper 240 MiB DDR4 (cached, relocated U-Boot @ ~0x9dfxxxxx) */
		.virt = 0x91000000UL,
		.phys = 0x91000000UL,
		.size = 0x0f000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_INNER_SHARE
	}, {
		0,
	}
};

struct mm_region *mem_map = zx279133_mem_map;

static inline void __iomem *g7615_gpio_bank(unsigned int gpio)
{
	return (void __iomem *)(ZX279133_GPIO_BASE +
				(unsigned long)(gpio >> 4) * ZX279133_GPIO_BANK_STRIDE);
}

static int g7615_gpio_get_dir(unsigned int gpio)
{
	u16 v = readw(g7615_gpio_bank(gpio) + ZX279133_GPIO_DIR);

	return !!(v & BIT(gpio & 0xf));
}

static int g7615_gpio_get(unsigned int gpio)
{
	u16 v = readw(g7615_gpio_bank(gpio) + ZX279133_GPIO_DATA);

	return !!(v & BIT(gpio & 0xf));
}

static void g7615_gpio_dir_in(unsigned int gpio)
{
	void __iomem *bank = g7615_gpio_bank(gpio);
	u16 dir = readw(bank + ZX279133_GPIO_DIR);

	writew(dir & ~BIT(gpio & 0xf), bank + ZX279133_GPIO_DIR);
}

static void g7615_gpio_set_raw(unsigned int gpio, int high)
{
	void __iomem *bank = g7615_gpio_bank(gpio);
	u16 mask = BIT(gpio & 0xf);

	writew(mask, bank + (high ? ZX279133_GPIO_SET : ZX279133_GPIO_CLEAR));
}

static void g7615_gpio_dir_out(unsigned int gpio, int high)
{
	void __iomem *bank = g7615_gpio_bank(gpio);
	u16 mask = BIT(gpio & 0xf);
	u16 dir;

	g7615_gpio_set_raw(gpio, high);
	dir = readw(bank + ZX279133_GPIO_DIR);
	writew(dir | mask, bank + ZX279133_GPIO_DIR);
}

/* ==================== ZX279133 pinctrl (70-pin non-linear mux table) ==================== */
#define ZX133_PINCTRL_BASE	0x10e20000UL
#define ZX133_NUM_PINS		70U

struct zx133_pin_desc {
	u8 offset;
	u8 shift;
	u8 width;
	u8 gpio_mux;
};

struct zx133_mux_range {
	u8 count;
	u8 width;
};

struct zx133_gpio_mux_range {
	u8 start;
	u8 count;
	u8 value;
};

/* ZX279133 pin-mux register layout (bank 0..5 -> pm0..pm5, 4-byte stride) */
static const struct zx133_mux_range g_zx133_mux_ranges[6][8] = {
	{ { 5, 3 }, { 1, 2 }, { 2, 1 }, { 2, 2 }, { 2, 1 }, { 3, 2 } },
	{ { 2, 3 }, { 3, 2 }, { 3, 3 }, { 2, 2 } },
	{ { 2, 2 }, { 7, 1 }, { 2, 2 }, { 1, 3 }, { 6, 1 } },
	{ { 6, 3 }, { 7, 2 } },
	{ { 2, 2 }, { 8, 1 } },
	{ { 4, 2 } },
};
static const u8 g_zx133_mux_range_cnts[6] = { 6, 4, 5, 2, 2, 1 };

/* GPIO-mux code per pin (reconstructed from zx279133.dtsi gpio-ranges) */
static const struct zx133_gpio_mux_range g_zx133_gpio_mux_ranges[] = {
	{ 0, 5, 3 }, { 5, 3, 1 }, { 8, 2, 3 }, { 10, 2, 1 },
	{ 12, 2, 3 }, { 14, 1, 1 }, { 15, 2, 3 }, { 17, 2, 1 },
	{ 19, 4, 3 }, { 23, 1, 1 }, { 24, 1, 2 }, { 25, 2, 3 },
	{ 27, 7, 1 }, { 34, 2, 2 }, { 36, 1, 3 }, { 37, 6, 1 },
	{ 43, 6, 3 }, { 49, 2, 2 }, { 51, 1, 1 }, { 52, 4, 2 },
	{ 56, 2, 2 }, { 58, 8, 1 }, { 66, 1, 3 }, { 67, 1, 2 },
	{ 68, 2, 3 },
};

static struct zx133_pin_desc g_zx133_pin_tbl[ZX133_NUM_PINS];
static bool g_zx133_pin_tbl_ready;

/* Exact zx279133.dtsi non-linear gpio-ranges translation */
static int zx133_gpio_to_pin(unsigned int gpio)
{
	if (gpio == 0U)
		return 14;
	if (gpio <= 14U)
		return (int)(gpio - 1U);
	if (gpio == 15U)
		return 15;
	if (gpio <= 24U)
		return (int)gpio;
	if (gpio <= 28U)
		return (int)(gpio + 41U);	/* 25..28 -> 66..69 */
	if (gpio <= 69U)
		return (int)(gpio - 4U);	/* 29..69 -> 25..65 */
	return -1;
}

static void zx133_pinctrl_ensure_table(void)
{
	unsigned int bank, idx = 0, r, e, p;

	if (g_zx133_pin_tbl_ready)
		return;
	memset(g_zx133_pin_tbl, 0, sizeof(g_zx133_pin_tbl));
	for (r = 0; r < ARRAY_SIZE(g_zx133_gpio_mux_ranges); r++) {
		const struct zx133_gpio_mux_range *gr = &g_zx133_gpio_mux_ranges[r];

		for (p = gr->start; p < (unsigned int)(gr->start + gr->count) && p < ZX133_NUM_PINS; p++)
			g_zx133_pin_tbl[p].gpio_mux = gr->value;
	}
	for (bank = 0; bank < 6U; bank++) {
		unsigned int shift = 0;

		for (r = 0; r < g_zx133_mux_range_cnts[bank]; r++) {
			const struct zx133_mux_range *mr = &g_zx133_mux_ranges[bank][r];

			for (e = 0; e < mr->count && idx < ZX133_NUM_PINS; e++, idx++) {
				g_zx133_pin_tbl[idx].offset = (u8)(bank * 4U);
				g_zx133_pin_tbl[idx].shift = (u8)(shift + e * mr->width);
				g_zx133_pin_tbl[idx].width = mr->width;
			}
			shift += mr->count * mr->width;
		}
	}
	g_zx133_pin_tbl_ready = true;
}

static int zx133_pinctrl_set_pin_mux(unsigned int pin, u8 mux)
{
	const struct zx133_pin_desc *d;
	u32 mask, v;

	zx133_pinctrl_ensure_table();
	if (pin >= ZX133_NUM_PINS)
		return -EINVAL;
	/* Never touch the SPI-NAND controller pads (pins 52..57) */
	if (pin >= 52U && pin <= 57U)
		return -EPERM;
	d = &g_zx133_pin_tbl[pin];
	if (!d->width || mux >= BIT(d->width))
		return -EINVAL;
	mask = ((1U << d->width) - 1U) << d->shift;
	v = readl((void __iomem *)(ZX133_PINCTRL_BASE + d->offset));
	if (((v & mask) >> d->shift) != mux) {
		v = (v & ~mask) | ((u32)mux << d->shift);
		writel(v, (void __iomem *)(ZX133_PINCTRL_BASE + d->offset));
	}
	return 0;
}

int zx279133_pinctrl_mux_gpio(unsigned int gpio)
{
	int pin = zx133_gpio_to_pin(gpio);

	if (pin < 0)
		return -EINVAL;
	zx133_pinctrl_ensure_table();
	return zx133_pinctrl_set_pin_mux((unsigned int)pin, g_zx133_pin_tbl[pin].gpio_mux);
}

void zx279133_pinctrl_mux_mdio0(void)
{
	/* ZX279133 mdio0_pins: p2-10, p2-11 = pins 35, 36 -> mux 0 */
	(void)zx133_pinctrl_set_pin_mux(35U, 0U);
	(void)zx133_pinctrl_set_pin_mux(36U, 0U);
}

/* ==================== 16-bit serial LED shift register ==================== */
static u16 g_sr_led_mask;
static bool g_sr_led_inited;

static void g7615_sr_flush(void)
{
	unsigned int i;

	g7615_gpio_dir_out(SYZYGY_SR_LATCH_GPIO, 0);
	for (i = 0; i < SYZYGY_SR_NUM_LEDS; i++) {
		g7615_gpio_dir_out(SYZYGY_SR_DATA_GPIO, (~(g_sr_led_mask >> i)) & 1);
		g7615_gpio_dir_out(SYZYGY_SR_CLK_GPIO, 0);
		g7615_gpio_dir_out(SYZYGY_SR_CLK_GPIO, 1);
	}
	g7615_gpio_dir_out(SYZYGY_SR_LATCH_GPIO, 1);
}

void g7615_sr_led_set(unsigned int bit, bool on)
{
	u16 next;

	if (bit >= SYZYGY_SR_NUM_LEDS)
		return;
	next = on ? (u16)(g_sr_led_mask | BIT(bit)) : (u16)(g_sr_led_mask & ~BIT(bit));
	if (g_sr_led_inited && next == g_sr_led_mask)
		return;
	g_sr_led_mask = next;
	g_sr_led_inited = true;
	g7615_sr_flush();
}

int g7615_sr_led_is_on(unsigned int bit)
{
	return !!(g_sr_led_mask & BIT(bit));
}

void g7615_sr_leds_clear_all(void)
{
	g_sr_led_mask = 0;
	g_sr_led_inited = true;
	g7615_sr_flush();
}

/* ==================== Keys / pin setup ==================== */
static void g7615_keys_prepare(void)
{
	(void)zx279133_pinctrl_mux_gpio(G7615_GPIO_KEY_RESET);
	(void)zx279133_pinctrl_mux_gpio(G7615_GPIO_KEY_WPS);
	(void)zx279133_pinctrl_mux_gpio(G7615_GPIO_KEY_WLAN);
	g7615_gpio_dir_in(G7615_GPIO_KEY_RESET);
	g7615_gpio_dir_in(G7615_GPIO_KEY_WPS);
	g7615_gpio_dir_in(G7615_GPIO_KEY_WLAN);
}

static bool g7615_any_key_pressed(void)
{
	u16 rst, wps, wlan;

	g7615_keys_prepare();
	mdelay(25);	/* debounce */
	(void)g7615_gpio_get(G7615_GPIO_KEY_RESET);
	rst = g7615_gpio_get(G7615_GPIO_KEY_RESET);
	wps = g7615_gpio_get(G7615_GPIO_KEY_WPS);
	wlan = g7615_gpio_get(G7615_GPIO_KEY_WLAN);
	return (!rst || !wps || !wlan);
}

static const char *g7615_pressed_key_name(void)
{
	if (!g7615_gpio_get(G7615_GPIO_KEY_RESET))
		return "reset";
	if (!g7615_gpio_get(G7615_GPIO_KEY_WPS))
		return "wps";
	if (!g7615_gpio_get(G7615_GPIO_KEY_WLAN))
		return "wlan";
	return "none";
}

static void g7615_print_gpio_status(void)
{
	int rst = g7615_gpio_get(G7615_GPIO_KEY_RESET);
	int wps = g7615_gpio_get(G7615_GPIO_KEY_WPS);
	int wlan = g7615_gpio_get(G7615_GPIO_KEY_WLAN);

	printf("G7615AV5 Keys (active-low):\n");
	printf("  RESET (GPIO %2u, dir=%d): raw=%d -> %s\n",
	       G7615_GPIO_KEY_RESET, g7615_gpio_get_dir(G7615_GPIO_KEY_RESET),
	       rst, rst ? "released" : "PRESSED");
	printf("  WPS   (GPIO %2u, dir=%d): raw=%d -> %s\n",
	       G7615_GPIO_KEY_WPS, g7615_gpio_get_dir(G7615_GPIO_KEY_WPS),
	       wps, wps ? "released" : "PRESSED");
	printf("  WLAN  (GPIO %2u, dir=%d): raw=%d -> %s\n",
	       G7615_GPIO_KEY_WLAN, g7615_gpio_get_dir(G7615_GPIO_KEY_WLAN),
	       wlan, wlan ? "released" : "PRESSED");
	printf("G7615AV5 LEDs: 16-bit serial SR (DATA=GPIO%u CLK=GPIO%u LATCH=GPIO%u) mask=0x%04x\n",
	       SYZYGY_SR_DATA_GPIO, SYZYGY_SR_CLK_GPIO, SYZYGY_SR_LATCH_GPIO, g_sr_led_mask);
}

int print_cpuinfo(void)
{
	printf("CPU:   ZTE ZX279133 (4x Cortex-A53, running at EL%u)\n",
	       current_el());
	return 0;
}

static void g7615_board_leds_init(void)
{
	(void)zx279133_pinctrl_mux_gpio(SYZYGY_SR_DATA_GPIO);
	(void)zx279133_pinctrl_mux_gpio(SYZYGY_SR_CLK_GPIO);
	(void)zx279133_pinctrl_mux_gpio(SYZYGY_SR_LATCH_GPIO);
	g7615_sr_leds_clear_all();
}

int board_init(void)
{
	g7615_keys_prepare();
	g7615_board_leds_init();
	return 0;
}

int dram_init(void)
{
	gd->ram_size = ZX279133_DDR_SAFE_SIZE;
	return 0;
}

int dram_init_banksize(void)
{
	gd->bd->bi_dram[0].start = ZX279133_DDR_BASE;
	gd->bd->bi_dram[0].size = ZX279133_DDR_SAFE_SIZE;
	return 0;
}

/* Flash-time configurable recovery LAN IP (unique 16-byte record in .data;
 * patchable offline OR live via POST /uboot-update?ip=a.b.c.d with uImage CRC32 update) */
struct g7615_lan_ip_cfg {
	char magic[8];
	u8   ip[4];
	u8   reserved[4];
};

volatile struct g7615_lan_ip_cfg g_g7615_lan_ip_cfg = {
	.magic = { 'G', '7', '6', '1', '5', 'I', 'P', '\0' },
	.ip = { 192, 168, 1, 1 },
	.reserved = { 0, 0, 0, 0 },
};

int board_late_init(void)
{
	const struct g7615_nand_info *ni;

	g7615_wdt_kick();

	/* Mode 4 (`go 81000000 wps`): deferred key sampling now that our own
	 * pinctrl/GPIO setup is live (ZX279133 cannot sample keys pre-MMU). */
	if (g_g7615_boot_mode == 4) {
		bool pressed = g7615_any_key_pressed();

		if (pressed) {
			g_g7615_boot_mode = 1;
			printf("G7615AV5: key '%s' held at boot -> Web Recovery!\n",
			       g7615_pressed_key_name());
			g7615_sr_led_set(SYZYGY_SR_BIT_WPS, true);
		} else {
			g_g7615_boot_mode = 3;
		}
	}

	printf("G7615AV5 (ZX279133, VID=104) Syzygy Mainline U-Boot " SYZYGY_UBOOT_VERSION
	       " Direct-Boot & Web Recovery (Fenced SPI-NAND) ready (EL%u, mode=%s)\n",
	       current_el(), g7615_boot_mode_str());
	g7615_print_gpio_status();

	if (!g7615_nand_init()) {
		char fstr[48];

		ni = g7615_nand_get_info();
		g7615_nand_fence_str(fstr, sizeof(fstr));
		printf("SPI-NAND (%s, %s): %s (%02x:%02x:%02x, %u MiB, timing=0x%08x, ECC=%s)\n",
		       g7615_nand_parts_active_name(), fstr, ni->model,
		       ni->id[0], ni->id[1], ni->id[2], ni->size_mib,
		       ni->spifc_timing, (ni->sr2 & BIT(4)) ? "ON" : "OFF");
		g7615_psci_capture();
	}

	/* Apply embedded flash-time recovery LAN IP before httpd / shell starts */
	{
		u8 a = g_g7615_lan_ip_cfg.ip[0], b = g_g7615_lan_ip_cfg.ip[1];
		u8 c = g_g7615_lan_ip_cfg.ip[2], d = g_g7615_lan_ip_cfg.ip[3];

		if (a == 192 && b == 168 && c <= 254 && d == 1) {
			char ipbuf[20], srvbuf[20];

			snprintf(ipbuf, sizeof(ipbuf), "192.168.%u.1", c);
			snprintf(srvbuf, sizeof(srvbuf), "192.168.%u.108", c);
			env_set("ipaddr", ipbuf);
			env_set("serverip", srvbuf);
		}
	}

	if (g_g7615_boot_mode == 1) {
		g7615_set_recovery_reason("wps_key");
		printf("G7615AV5: key held at boot -> auto-launching Web Recovery (`httpd`)!\n");
		env_set("bootcmd", "httpd");
	} else if (g_g7615_boot_mode == 2) {
		g7615_set_recovery_reason("forced_httpd_arg");
		printf("G7615AV5: forced `httpd` boot arg -> auto-launching Web Recovery (`httpd 90`)!\n");
		env_set("bootcmd", "httpd 90");
	} else if (g_g7615_boot_mode == 3) {
		printf("G7615AV5: auto-directboot mode -> launching `g7615boot auto`!\n");
		env_set("bootcmd", "g7615boot auto");
	} else {
		g7615_set_recovery_reason("manual_shell");
		env_set("bootcmd", NULL);
	}
	return 0;
}

void reset_cpu(void)
{
	/* Same TOPCRM reset register as G7615 V1 / G7615A: writel(1, 0x10e10204) */
	writel(1, (void __iomem *)ZX279133_TOPCRM_RESET_REG);
	while (1)
		asm volatile("wfi");
}

static int do_g7615key(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	if (argc >= 2 && !strcmp(argv[1], "watch")) {
		unsigned long sec = 5;
		unsigned long loops, i;
		int prev_rst, prev_wps, prev_wlan;

		if (argc >= 3)
			sec = simple_strtoul(argv[2], NULL, 10);
		if (sec == 0 || sec > 60)
			sec = 5;

		printf("Watching G7615AV5 keys for %lu s (Ctrl-C to stop)...\n", sec);
		prev_rst = g7615_gpio_get(G7615_GPIO_KEY_RESET);
		prev_wps = g7615_gpio_get(G7615_GPIO_KEY_WPS);
		prev_wlan = g7615_gpio_get(G7615_GPIO_KEY_WLAN);
		printf("  initial: RESET=%d WPS=%d WLAN=%d\n",
		       prev_rst, prev_wps, prev_wlan);

		loops = sec * 50;
		for (i = 0; i < loops; i++) {
			int r = g7615_gpio_get(G7615_GPIO_KEY_RESET);
			int w = g7615_gpio_get(G7615_GPIO_KEY_WPS);
			int l = g7615_gpio_get(G7615_GPIO_KEY_WLAN);

			if (r != prev_rst) {
				printf("  [t=%lums] RESET -> %s (raw=%d)\n",
				       i * 20, r ? "released" : "PRESSED", r);
				prev_rst = r;
			}
			if (w != prev_wps) {
				printf("  [t=%lums] WPS   -> %s (raw=%d)\n",
				       i * 20, w ? "released" : "PRESSED", w);
				prev_wps = w;
			}
			if (l != prev_wlan) {
				printf("  [t=%lums] WLAN  -> %s (raw=%d)\n",
				       i * 20, l ? "released" : "PRESSED", l);
				prev_wlan = l;
			}
			if (ctrlc()) {
				printf("  stopped by Ctrl-C\n");
				break;
			}
			mdelay(20);
		}
		return 0;
	}

	g7615_print_gpio_status();
	return 0;
}

U_BOOT_CMD(
	g7615key, 3, 0, do_g7615key,
	"read G7615AV5 physical buttons (Reset/WPS/WLAN) state",
	"         - print current GPIO state\n"
	"g7615key watch [sec] - live watch button press/release (default 5s)"
);

static int do_g7615led(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	unsigned int bit;
	const char *name;

	if (argc < 3)
		return CMD_RET_USAGE;

	if (!strcmp(argv[1], "wps")) {
		bit = SYZYGY_SR_BIT_WPS;
		name = "WPS";
	} else if (!strcmp(argv[1], "wlan")) {
		bit = SYZYGY_SR_BIT_WLAN;
		name = "WLAN";
	} else if (!strcmp(argv[1], "pon")) {
		bit = SYZYGY_SR_BIT_PON;
		name = "PON";
	} else if (!strcmp(argv[1], "net")) {
		bit = SYZYGY_SR_BIT_NET;
		name = "NET";
	} else if (!strcmp(argv[1], "all")) {
		if (!strcmp(argv[2], "on"))
			g7615_sr_leds_clear_all(), g_sr_led_mask = 0xffff, g7615_sr_flush();
		else if (!strcmp(argv[2], "off"))
			g7615_sr_leds_clear_all();
		else
			return CMD_RET_USAGE;
		printf("LED ALL: mask=0x%04x\n", g_sr_led_mask);
		return 0;
	} else {
		return CMD_RET_USAGE;
	}

	if (!strcmp(argv[2], "on")) {
		g7615_sr_led_set(bit, true);
	} else if (!strcmp(argv[2], "off")) {
		g7615_sr_led_set(bit, false);
	} else if (!strcmp(argv[2], "toggle")) {
		g7615_sr_led_set(bit, !g7615_sr_led_is_on(bit));
	} else if (!strcmp(argv[2], "blink")) {
		int i;

		for (i = 0; i < 3; i++) {
			g7615_sr_led_set(bit, true);
			mdelay(200);
			g7615_sr_led_set(bit, false);
			mdelay(200);
		}
	} else {
		return CMD_RET_USAGE;
	}
	printf("LED %s (SR bit %u): mask=0x%04x -> %s\n",
	       name, bit, g_sr_led_mask, g7615_sr_led_is_on(bit) ? "ON" : "OFF");
	return 0;
}

U_BOOT_CMD(
	g7615led, 3, 0, do_g7615led,
	"control G7615AV5 serial-SR panel LEDs (wps/wlan/pon/net/all)",
	"<wps|wlan|pon|net|all> <on|off|toggle|blink>"
);
