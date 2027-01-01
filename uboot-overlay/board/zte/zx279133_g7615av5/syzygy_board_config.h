/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Syzygy Open Boot Standard (SOBS v1.0) — Board & Platform Profile Header
 *
 * Target: ZTE ZXHN G7615AV5 (ZX279133, VID=104, 512 MiB DDR, 256 MiB SPI-NAND)
 *
 * Flash map (from the factory /proc/mtd, 256 MiB SPI-NAND, 128 KiB blocks):
 *   0x00000000..0x00300000  mtd1  u-boot          3 MiB  (Stage-1 + Stage-2 + env + slots)
 *   0x00300000..0x00500000  mtd2  others          2 MiB
 *   0x00500000..0x00700000  mtd3  parameter tags  2 MiB
 *   0x00700000..0x00900000  mtd4  wlan            2 MiB
 *   0x00900000..0x01100000  mtd5  usercfg         8 MiB
 *   0x01100000..0x01700000  mtd6  preplugin       6 MiB
 *   ---------------------------------------------------------------------------
 *   0x01700000..0x02700000  kernel (Syzygy OS pool) 16 MiB (inside mtd7 kernel1)
 *   0x02700000..0x0ff00000  ubi    (Syzygy OS pool) 216 MiB (rest of kernel1/2 +
 *                                 framework/framework1/plugin_data)
 *   0x0ff00000..0x10000000  tail 1 MiB (8 blocks) NAND BBT guard (LOCKED)
 *   ---------------------------------------------------------------------------
 *   0x00000000..0x001c0000  Stage-1 + stock Stage-2 (encrypted, NEVER written)
 *   0x001c0000..0x00200000  Syzygy U-Boot Slot A (256 KiB)
 *   0x00220000..0x00260000  Syzygy U-Boot Slot B (256 KiB)
 *   0x00280000..0x002a0000  Stock U-Boot env (128 KiB; installer rewrites it)
 *   0x002a0000..0x00300000  Zero-wear G76P config pool Blk 21..23
 */
#ifndef __SYZYGY_BOARD_CONFIG_H__
#define __SYZYGY_BOARD_CONFIG_H__

/* ==================== Bootloader Identity & Spec Version ==================== */
#define SYZYGY_UBOOT_VERSION		"M6.19-OPEN"
#define SYZYGY_SPEC_VERSION		"1.0"
#define SYZYGY_SOC_NAME			"zx279133"
#define SYZYGY_BOARD_MODEL		"ZTE ZXHN G7615AV5 (ZX279133)"
#define SYZYGY_DEFAULT_LAYOUT_NAME	"zwrt-16m-216m"

/* ==================== SPI-NAND Geometry & Hardware Fence ==================== */
#define SYZYGY_NAND_PAGE_SIZE		2048U
#define SYZYGY_NAND_OOB_SIZE		128U
#define SYZYGY_NAND_PAGES_PER_BLK	64U
#define SYZYGY_NAND_BLOCK_SIZE		(SYZYGY_NAND_PAGE_SIZE * SYZYGY_NAND_PAGES_PER_BLK) /* 128 KiB */
#define SYZYGY_DEFAULT_NAND_MIB		256U		/* Unknown-chip fallback size (MiB) */

#define SYZYGY_MTD1_SIZE		0x00300000U	/* 3 MiB stock u-boot MTD */
#define SYZYGY_STOCK_ENV_OFF		0x00280000U	/* Stock U-Boot env Blk 20 */
#define SYZYGY_STOCK_ENV_SIZE		0x00020000U	/* 128 KiB */
/* Immutable platform zone ends where stock mtd6 preplugin ends (23 MiB). */
#define SYZYGY_FENCE_MIN_OFF		0x01700000U	/* 23 MiB */
#define SYZYGY_BBT_TAIL_SIZE		0x00100000U	/* 1 MiB (8 blocks) tail BBT guard */
#define SYZYGY_FENCE_MAX_CAP_OFF	0x1ff00000U	/* Up to 511 MiB (chip_size - 1 MiB at boot) */

#define SYZYGY_FENCE_MIN_PAGE		(SYZYGY_FENCE_MIN_OFF / SYZYGY_NAND_PAGE_SIZE)
#define SYZYGY_FENCE_MIN_BLK		(SYZYGY_FENCE_MIN_OFF / SYZYGY_NAND_BLOCK_SIZE)
#define SYZYGY_FENCE_MAX_CAP_PAGE	(SYZYGY_FENCE_MAX_CAP_OFF / SYZYGY_NAND_PAGE_SIZE)
#define SYZYGY_FENCE_MAX_CAP_BLK	(SYZYGY_FENCE_MAX_CAP_OFF / SYZYGY_NAND_BLOCK_SIZE)

/* ==================== Dual U-Boot Slots (mtd1) ==================== */
#define SYZYGY_UBOOT_SLOT_A_OFF		0x001c0000U
#define SYZYGY_UBOOT_SLOT_B_OFF		0x00220000U
#define SYZYGY_UBOOT_SLOT_MAX_LEN	0x00040000U	/* 256 KiB per slot */
#define SYZYGY_UBOOT_REGION_SIZE	(SYZYGY_STOCK_ENV_OFF - SYZYGY_UBOOT_SLOT_A_OFF) /* 768 KiB */
#define SYZYGY_UBOOT_SLOT_A_MIN_PAGE	(SYZYGY_UBOOT_SLOT_A_OFF / SYZYGY_NAND_PAGE_SIZE)
#define SYZYGY_UBOOT_SLOT_A_MAX_PAGE	((SYZYGY_UBOOT_SLOT_A_OFF + SYZYGY_UBOOT_SLOT_MAX_LEN) / SYZYGY_NAND_PAGE_SIZE)
#define SYZYGY_UBOOT_SLOT_B_MIN_PAGE	(SYZYGY_UBOOT_SLOT_B_OFF / SYZYGY_NAND_PAGE_SIZE)
#define SYZYGY_UBOOT_SLOT_B_MAX_PAGE	((SYZYGY_UBOOT_SLOT_B_OFF + SYZYGY_UBOOT_SLOT_MAX_LEN) / SYZYGY_NAND_PAGE_SIZE)

/* ==================== Zero-Wear Config Pool (mtd1 Tail) ==================== */
#define SYZYGY_CFG_MIN_BLK		21U
#define SYZYGY_CFG_MAX_BLK		24U		/* Blk 23 -> 22 -> 21 (reverse priority) */
#define SYZYGY_CFG_POOL_OFF		(SYZYGY_CFG_MIN_BLK * SYZYGY_NAND_BLOCK_SIZE)
#define SYZYGY_CFG_POOL_SIZE		((SYZYGY_CFG_MAX_BLK - SYZYGY_CFG_MIN_BLK) * SYZYGY_NAND_BLOCK_SIZE)

/* G7615AV5 has no legacy G76P bootmeta area (Blk 21..23 hold no old table) */
#define SYZYGY_LEGACY_BOOTMETA_OFF	0x00000000U
#define SYZYGY_LEGACY_BOOTMETA_SIZE	0U

/* ==================== Default OS Pool Geometry (Derived from FENCE_MIN) ==================== */
#define SYZYGY_DEFAULT_KERNEL_OFF	SYZYGY_FENCE_MIN_OFF		/* 0x01700000 */
#define SYZYGY_DEFAULT_KERNEL_SIZE	0x01000000U	/* 16 MiB (kernel1 start, ZWRT layout) */
#define SYZYGY_KERNEL_DATA_GAP		0U
#define SYZYGY_DEFAULT_DATA_OFF		(SYZYGY_DEFAULT_KERNEL_OFF + SYZYGY_DEFAULT_KERNEL_SIZE) /* 0x02700000 */
#define SYZYGY_DEFAULT_ROOTFS_SIZE	0x0d800000U	/* 216 MiB = 0x0ff00000 - 0x02700000 */
#define SYZYGY_DEFAULT_DATA2_OFF	(SYZYGY_DEFAULT_DATA_OFF + SYZYGY_DEFAULT_ROOTFS_SIZE) /* 0x0ff00000 */

/* ==================== Zero-Wear Warm-Reboot Cookie (DDR) ==================== */
#define SYZYGY_WARM_COOKIE_ADDR		0x9fffff80UL
#define SYZYGY_WARM_COOKIE_SIZE		0x00000020U
#define SYZYGY_WARM_HTTPD_M0		0x53595a48U	/* "SYZH" */
#define SYZYGY_WARM_HTTPD_M1		0xaca6a5b7U	/* ~0x53595a48 */

/* ==================== Board GPIOs (ZX279133: keys active-low, LED via SR) ==================== */
#define SYZYGY_GPIO_BASE		0x10d10000UL
#define SYZYGY_GPIO_KEY_RESET		25U	/* gpio1.9  (bank1 bit9)  */
#define SYZYGY_GPIO_KEY_WPS		47U	/* gpio2.15 (bank2 bit15) */
#define SYZYGY_GPIO_KEY_WLAN		48U	/* gpio3.0  (bank3 bit0)  */

/*
 * Front-panel LEDs are a 16-bit serial shift register (74HC595-style, active-low):
 *   DATA = gpio1.7 (GPIO 23), CLK = gpio1.10 (GPIO 26), LATCH = gpio1.11 (GPIO 27)
 * Bit map (from the ZTE G7615AV5 Linux DTS):
 *   1 wps, 2 wlan, 3 lan4, 5 lan3, 8 pon, 9 los, 10 net, 11 ftrr, 12 lan1, 13 lan2
 */
#define SYZYGY_SR_DATA_GPIO		23U
#define SYZYGY_SR_CLK_GPIO		26U
#define SYZYGY_SR_LATCH_GPIO		27U
#define SYZYGY_SR_NUM_LEDS		16U
#define SYZYGY_SR_BIT_WPS		1U
#define SYZYGY_SR_BIT_WLAN		2U
#define SYZYGY_SR_BIT_PON		8U
#define SYZYGY_SR_BIT_NET		10U

/* Pseudo "GPIO" ids used by shared httpd/status helpers to address SR LEDs */
#define SYZYGY_LED_ID_SR_BASE		0x100U
#define SYZYGY_GPIO_LED_WPS		(SYZYGY_LED_ID_SR_BASE | SYZYGY_SR_BIT_WPS)
#define SYZYGY_GPIO_LED_POWER		(SYZYGY_LED_ID_SR_BASE | SYZYGY_SR_BIT_PON)

#endif /* __SYZYGY_BOARD_CONFIG_H__ */
