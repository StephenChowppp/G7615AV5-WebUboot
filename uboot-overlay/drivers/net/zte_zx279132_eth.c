// SPDX-License-Identifier: GPL-2.0+
/*
 * ZTE ZXHN G7615AV5 (SoC ZX279133, VID=104) Bare-Metal NPU/IDM Ethernet Driver
 * (ported from the Syzygy G7615 V1 ZX279132 driver; Web Recovery ports only)
 *
 *   - lan2 / lan3 / lan4 (1GbE): SMAC1..3 (hw_port=2..4), internal GE PHY
 *     MDIO0 addresses 0x0b..0x0d.  These three ports carry Web Recovery
 *     (httpd), DHCP, TFTP, tftpboot etc.
 *   - lan1 (2.5GbE) is RTL8226B behind a ZX279201A companion switch on
 *     XMAC3/XPCS3/SerDes... and needs a ~60 KiB driver: NOT supported in
 *     U-Boot; Linux drives it normally.  Its GPIO16 PHY_RST is released here
 *     so the Linux probe sees a freshly reset PHY.
 *
 * ZX279133 SoC differences vs ZX279132 (taken from the ZWRT mainline
 * zx279133 eth driver register contract):
 *   - MDIO0 POR (LSP1_CRM+0x04 = 0x1380b -> 0x1381b, mdio_ctrl POR, LSP1_MDIO0
 *     pins are p2-10/p2-11 = pins 35/36 -> mux 0)
 *   - TOPCRM eth clock gate (+0x0c mux, +0x4c 0x00ff8000, 0x10e000c0=0x32d40200,
 *     +0x44 |= 0x311, +0x48 |= 0x1fd7)
 *   - internal GE PHY 0x0a paged tuning sequence before enabling AN on 0x0b..0x0d
 * The NPU/PPU/BMU/IDM engine init, 23-instruction PPU microcode, DMA rings and
 * TX/RX descriptor format are identical to the ZX279132 (and SR7420) driver.
 */
#include <command.h>
#include <dm.h>
#include <env.h>
#include <errno.h>
#include <net.h>
#include <time.h>
#include <asm/barriers.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/string.h>
#include "zx279133_zwrt_init.h"

/* Watchdog pet helper required by zx279133_zwrt_init.h (same as ZWRT board) */
noinline void zx_wdt_pet_all(void)
{
	ulong addr;

	for (addr = ZX_WDT0_BASE; addr < ZX_WDT0_BASE + 0x4000UL; addr += 0x1000UL) {
		if (readl((void __iomem *)(addr + 0x1c)) & BIT(0)) {
			u32 v = (readl((void __iomem *)(addr + 0x18)) ^ 0x3cU) | 0x12340000U;
			writel(v, (void __iomem *)(addr + 0x18));
		}
	}
}

/* ==================== SoC MMIO Base Addresses ==================== */
#define TOPCRM_BASE		0x10e10000UL
#define LOCAL_RESET_REG		0x10e10070UL
#define LSP1_CLK_BASE		0x14f00000UL
#define MDIO0_BASE		0x14f01000UL
#define UNI_SERDES_BASE		0x16100000UL
#define PPS_BASE		0x18000000UL
#define NPPT_BASE		0x19000000UL
#define IDM_BASE		0x19280000UL
#define XPCS1_BASE		0x1b000000UL

/* Dedicated 16 MiB Non-Cacheable DMA arena (mapped MT_NORMAL_NC in g7615.c).
 * Layout matches the ZWRT mainline ZX279133 U-Boot driver contract
 * (2048-entry BP0 free-buffer ring, 24 x 64 KiB RX descriptor regions, 4 KiB
 * RX buffers at +0x100, 1024-entry TX ring with 0x900 stride buffers). */
#define ZX_DMA_BASE		0x90000000U
#define ZX_DMA_POOL_CLEAR_LEN	0x00268000U
#define ZX_DMA_TX_DESC_OFF	0x00000000U	/* IDM+0x04 TX descriptor base register value (ZX_DMA_BASE) */
#define ZX_DMA_TX_RING1_OFF	0x00008000U	/* ZWRT ZX279133: CPU TX descriptors live at TX_DESC_BASE+0x8000 */
#define ZX_DMA_RX_DESC_OFF	0x00020000U	/* 24 queues x 64 KiB */
#define ZX_DMA_BP0_RING_OFF	0x001a0000U	/* 2048 x 4B = 8 KiB */
#define ZX_DMA_BP1_RING_OFF	0x001a4000U	/* 2048 x 4B = 8 KiB */
#define ZX_DMA_RLS0_OFF		0x001a8000U
#define ZX_DMA_RLS1_OFF		0x001e8000U
#define ZX_DMA_RLS2_OFF		0x00228000U
#define ZX_DMA_TX_BUF_OFF	0x00280000U	/* 512 x 0x900 */
#define ZX_DMA_RX_BUF_OFF	0x00400000U	/* 2048 x 0x1000, data @ +0x100 */

#define ZX_TX_RING_SIZE		1024U
#define ZX_RX_RING_SIZE		2048U
#define ZX_BP_RING_SIZE		2048U
#define ZX_RX_BUF_CNT		2048U
#define ZX_TX_BUF_CNT		512U
#define ZX_RX_BUF_STRIDE	0x1000U
#define ZX_RX_DATA_OFFSET	0x100U
#define ZX_TX_BUF_STRIDE	0x900U
#define ZX_TX_DATA_OFFSET	0x80U

/* Port HW indices */
#define HW_PORT_LAN2		2U	/* SMAC1, PHY 0xb */
#define HW_PORT_LAN3		3U	/* SMAC2, PHY 0xc */
#define HW_PORT_LAN4		4U	/* SMAC3, PHY 0xd */
#define HW_PORT_LAN1_2G5	6U	/* XMAC1, RTL8221B @ C45 0x1 */

static inline void rmw32(ulong addr, u32 clr, u32 set)
{
	u32 v = readl((void __iomem *)addr);

	writel((v & ~clr) | set, (void __iomem *)addr);
}

/* ==================== Section A: MDIO0 (C22, ZX279133 POR) ==================== */
#define MDIO_WDATA		(MDIO0_BASE + 0x04)
#define MDIO_RDATA		(MDIO0_BASE + 0x08)
#define MDIO_STATUS		(MDIO0_BASE + 0x10)
#define MDIO_CTRL		(MDIO0_BASE + 0x14)

extern void zx279133_pinctrl_mux_mdio0(void);
extern int zx279133_pinctrl_mux_gpio(unsigned int gpio);

static void zx_mdio_ctrl_por(void)
{
	u32 v;

	/* Stock ZX279133 U-Boot mdio_miiphy_init: clear go/bit15, clear IRQ,
	 * set bit12 (C45 mode), clear bit13, reset cfg. */
	v = readl((void __iomem *)MDIO_CTRL);
	v &= ~0x4000U;
	writel(v, (void __iomem *)MDIO_CTRL);
	v = readl((void __iomem *)MDIO_CTRL);
	v &= ~0x8000U;
	writel(v, (void __iomem *)MDIO_CTRL);
	writel(0, (void __iomem *)MDIO_STATUS);
	v = readl((void __iomem *)MDIO_CTRL);
	v |= 0x1000U;
	writel(v, (void __iomem *)MDIO_CTRL);
	v = readl((void __iomem *)MDIO_CTRL);
	v &= ~0x2000U;
	writel(v, (void __iomem *)MDIO_CTRL);
	writel(0, (void __iomem *)(MDIO0_BASE + 0x0c));
}

static void zx_mdio0_init(void)
{
	/* ZX279133 mdio0 pins p2-10/p2-11 (pins 35/36) -> MDIO0 */
	zx279133_pinctrl_mux_mdio0();
	rmw32(TOPCRM_BASE + 0x38, 0, 0x00b00000U);

	/* LSP1_CRM+0x04: bits[17:11]=0x27 (2.5 MHz MDIO clock), bit4=rst_n,
	 * bits 0/1/3 = clock enables (cold-boot reset value 0 clocks MDIO0 far
	 * above the internal GE PHY limit -> BMSR reads 0). */
	writel(0x0001380bU, (void __iomem *)(LSP1_CLK_BASE + 0x04));
	udelay(100);
	writel(0x0001381bU, (void __iomem *)(LSP1_CLK_BASE + 0x04));
	udelay(400);
	zx_mdio_ctrl_por();
}

static int zx_mdio_xfer(u32 ctrl)
{
	int i;

	writel(0, (void __iomem *)MDIO_STATUS);
	writel(ctrl | BIT(14), (void __iomem *)MDIO_CTRL);
	for (i = 0; i < 10000; i++) {
		if (readl((void __iomem *)MDIO_STATUS) & BIT(0)) {
			writel(0, (void __iomem *)MDIO_STATUS);
			writel(ctrl, (void __iomem *)MDIO_CTRL);
			return 0;
		}
		udelay(1);
	}
	writel(ctrl, (void __iomem *)MDIO_CTRL);
	return -ETIMEDOUT;
}

static int zx_mdio_c22_read(u8 phy, u8 reg)
{
	u32 ctrl = 0x1800U | (((u32)phy & 0x1fU) << 5) | (reg & 0x1fU);

	if (zx_mdio_xfer(ctrl))
		return -ETIMEDOUT;
	return readl((void __iomem *)MDIO_RDATA) & 0xffff;
}

static int zx_mdio_c22_write(u8 phy, u8 reg, u16 val)
{
	u32 ctrl = 0x1400U | (((u32)phy & 0x1fU) << 5) | (reg & 0x1fU);

	writel(val, (void __iomem *)MDIO_WDATA);
	return zx_mdio_xfer(ctrl);
}

static void zx_topcrm_enable_eth_clocks(void)
{
	/* ZX279133 ONLY: select the eth clock mux, gate GE PHY clock and release
	 * the GE PHY control block at 0x10e000c0 (stock ZX279133 GE init). */
	rmw32(TOPCRM_BASE + 0x0c, 0x07000000U, 0x06000000U);
	rmw32(TOPCRM_BASE + 0x4c, 0, 0x00ff8000U);
	writel(0x32d40200U, (void __iomem *)0x10e000c0UL);
	rmw32(TOPCRM_BASE + 0x44, 0, BIT(4) | BIT(8) | BIT(9));
	rmw32(TOPCRM_BASE + 0x48, 0, 0x1fd7);
}

void g7615_eth_get_lan1_phy_str(char *buf, size_t sz)
{
	snprintf(buf, sz, "RTL8226B via ZX279201A (LAN1 2.5G, Linux only)");
}

/* ==================== Section C: 3x 1G Ports (SMAC1..3, PHY 0xb..0xd) ==================== */
static void zx_gephy_init_all(void)
{
	/* Stock ZX279133 GE init: clocks first, then internal PHY 0x0a paged
	 * tuning writes, then 0x0a..0x0d reg 0x10/0x11 defaults, then AN. */
	static const u16 tune[][2] = {
		{ 0x10, 0xb407 }, { 0x11, 0x001c },
		{ 0x10, 0xb406 }, { 0x11, 0x0010 },
		{ 0x10, 0xb404 }, { 0x11, 0x0018 },
		{ 0x10, 0xb640 }, { 0x11, 0x0014 },
		{ 0x10, 0xb651 }, { 0x11, 0x0004 },
		{ 0x10, 0xb410 }, { 0x11, 0x0007 },
		{ 0x10, 0xb644 }, { 0x11, 0x0002 },
		{ 0x10, 0xbc01 }, { 0x11, 0x0000 },
		{ 0x10, 0xbc02 }, { 0x11, 0x0001 },
		{ 0x10, 0xbc03 }, { 0x11, 0x0001 },
		{ 0x10, 0xbc04 }, { 0x11, 0x0001 },
	};
	unsigned int i;
	u8 phy;
	int v;

	zx_topcrm_enable_eth_clocks();

	for (i = 0; i < ARRAY_SIZE(tune); i++)
		zx_mdio_c22_write(0x0a, (u8)tune[i][0], tune[i][1]);
	zx_mdio_c22_write(0x0a, 0x1e, 0x0000);
	v = zx_mdio_c22_read(0x0a, 0x16);
	if (v >= 0)
		zx_mdio_c22_write(0x0a, 0x16, (u16)(v | 0x8000));
	zx_mdio_c22_write(0x0a, 0x1e, 0x0000);

	for (i = 0; i < 4U; i++) {
		u8 p = (u8)(0x0aU + i);

		zx_mdio_c22_write(p, 0x10, 0x8001);
		zx_mdio_c22_write(p, 0x11, 0x0000);
	}
	/* Release LAN1 PHY reset (GPIO16 = bank1 bit0, active-low) so Linux probe starts clean */
	(void)zx279133_pinctrl_mux_gpio(16U);
	writew(BIT(0), (void __iomem *)(0x10d10040UL + 0x18));	/* bank1 SET bit0 -> high = released */
	writew((u16)(readw((void __iomem *)0x10d10040UL) | BIT(0)), (void __iomem *)0x10d10040UL);	/* DIR out */
	udelay(2000);

	for (phy = 0x0b; phy <= 0x0d; phy++) {
		int bmcr;

		zx_mdio_c22_write(phy, 0x17, 0x2448);
		zx_mdio_c22_write(phy, 0x15, 0x0000);
		bmcr = zx_mdio_c22_read(phy, 0x00);
		if (bmcr >= 0 && ((bmcr & 0x0800) || !(bmcr & 0x1000))) {
			bmcr &= ~BIT(11);
			bmcr |= BIT(12);
			zx_mdio_c22_write(phy, 0x00, (u16)bmcr);
		}
	}
}

static bool zx_gephy_poll(u8 phy, int *speed, bool *full_duplex)
{
	int bmsr, adv, lpa, gcr, gsr;

	(void)zx_mdio_c22_read(phy, 0x01);
	bmsr = zx_mdio_c22_read(phy, 0x01);
	if (bmsr < 0 || !(bmsr & BIT(2)))
		return false;

	gcr = zx_mdio_c22_read(phy, 0x09);
	gsr = zx_mdio_c22_read(phy, 0x0a);
	if (gcr >= 0 && gsr >= 0) {
		if ((gcr & BIT(9)) && (gsr & BIT(11))) {
			*speed = 1000;
			*full_duplex = true;
			return true;
		}
		if ((gcr & BIT(8)) && (gsr & BIT(10))) {
			*speed = 1000;
			*full_duplex = false;
			return true;
		}
	}

	adv = zx_mdio_c22_read(phy, 0x04);
	lpa = zx_mdio_c22_read(phy, 0x05);
	if (adv >= 0 && lpa >= 0) {
		int common = adv & lpa;

		if (common & BIT(8)) {
			*speed = 100;
			*full_duplex = true;
		} else if (common & BIT(7)) {
			*speed = 100;
			*full_duplex = false;
		} else if (common & BIT(6)) {
			*speed = 10;
			*full_duplex = true;
		} else {
			*speed = 10;
			*full_duplex = false;
		}
		return true;
	}

	*speed = 1000;
	*full_duplex = true;
	return true;
}

static void zx_smac_link_up(u8 mac_idx, int speed, bool full_duplex)
{
	ulong base = NPPT_BASE + 0x40000UL * (mac_idx + 1);
	u32 v, conf, gate;
	int i;

	rmw32(0x19200018, 0, BIT(12));
	rmw32(NPPT_BASE + 0x14 + 4 * mac_idx, (7U << 23), 0);
	v = readl((void __iomem *)(NPPT_BASE + 0x34 + 4 * mac_idx));
	if (!v)
		v = 0x01010080U;
	writel(v & ~BIT(18), (void __iomem *)(NPPT_BASE + 0x34 + 4 * mac_idx));

	gate = readl((void __iomem *)(NPPT_BASE + 0xb8));
	if (gate & BIT(4))
		writel(gate & ~BIT(4), (void __iomem *)(NPPT_BASE + 0xb8));
	writel(0, (void __iomem *)(0x190342b0UL + 4 * mac_idx));
	writel(0x00ba2200U, (void __iomem *)base);

	rmw32(0x192c0004, BIT(mac_idx), 0);
	udelay(1800);
	rmw32(0x192c0004, 0, BIT(mac_idx));

	writel(0x00003fffU, (void __iomem *)(base + 0x0004));
	writel(0x80000001U, (void __iomem *)(base + 0x0008));
	writel(0xffff0006U, (void __iomem *)(base + 0x0018));
	writel(0x00011200U, (void __iomem *)(base + 0x00e0));
	rmw32(base + 0x0b00, 0, BIT(9));
	rmw32(base + 0x0d00, 0, BIT(1));
	rmw32(base + 0x0d30, 0, BIT(5));

	conf = 0x00fa0203U;
	if (full_duplex)
		conf |= BIT(13);
	if (speed == 100)
		conf |= BIT(15) | BIT(14);
	else if (speed == 10)
		conf |= BIT(15);
	writel(conf, (void __iomem *)base);

	rmw32(0x190343f0, BIT(mac_idx), full_duplex ? 0 : BIT(mac_idx));
	for (i = 0; i < 10000; i++) {
		if (readl((void __iomem *)(0x19034294UL + 4 * mac_idx)) & BIT(0))
			break;
		udelay(1);
	}
	udelay(4350);
	writel(1, (void __iomem *)(0x190342b0UL + 4 * mac_idx));
	if (gate & BIT(4))
		writel(gate, (void __iomem *)(NPPT_BASE + 0xb8));
}

static void zx_smac_link_down(u8 mac_idx)
{
	ulong base = NPPT_BASE + 0x40000UL * (mac_idx + 1);

	writel(0, (void __iomem *)(0x190342b0UL + 4 * mac_idx));
	rmw32(base, 0x3, 0);
}

/* ==================== Section D: Bare-Metal NPU / PPU / BMU / IDM Engine ==================== */

/* Stock-verified 23-instruction bare-metal PPU microcode (routes hw_ports 1..7 <-> CPU IDM) */
struct zx_eth_priv {
	bool engine_ready;
	bool phy_inited;
	u8 mac[6];

	/* DMA rings (all inside Non-Cacheable ZX_DMA_BASE) */
	u32 tx_sw_sent;
	u32 tx_desc_idx;
	u32 tx_buf_idx;
	u32 bp0_prod;
	u32 rx_idx[24];
	bool rx_synced[24];

	/* Last delivered RX buffer awaiting free_pkt() */
	bool rx_pending;
	u8 rx_pend_q;
	u32 rx_pend_baddr;

	/* Port link state tracking */
	u32 active_port_mask;	/* bitmask of hw_port (bits 2,3,4,6) */
	u8 last_rx_hw_port;

	/* Cached link parameters to avoid needless re-init */
	bool lan1_up;
	int lan1_speed;
	bool lan1_duplex;
	bool lan1_is_2500;
	bool lan1_led_on;
	ulong lan1_led_ms;

	bool ge_up[3];		/* indices 0..2 -> SMAC1..3 (lan2..4) */
	int ge_speed[3];
	bool ge_duplex[3];

	/* Stats */
	u64 tx_pkts;
	u64 rx_pkts;
	u64 rx_by_port[8];
};

static struct zx_eth_priv *g_zx_eth;
bool g_zx_eth_fast_handoff;

static void zx_idm_drain_stale_rx_counts(void)
{
	u32 q;

	for (q = 0; q < 24U; q++) {
		u32 reg = readl((void __iomem *)(IDM_BASE + 0xc4UL + (q >> 1) * 4UL));
		u32 cnt = (q & 1U) ? (reg >> 16) : (reg & 0xffffU);
		int guard = 2048;

		while (cnt > 0U && guard-- > 0) {
			int t;

			for (t = 200; t > 0; t--) {
				if (!(readl((void __iomem *)(IDM_BASE + 0x88)) & BIT(31)))
					break;
				udelay(1);
			}
			writel((q << 12) | 1U, (void __iomem *)(IDM_BASE + 0x88));
			reg = readl((void __iomem *)(IDM_BASE + 0xc4UL + (q >> 1) * 4UL));
			cnt = (q & 1U) ? (reg >> 16) : (reg & 0xffffU);
		}
	}
}

static void zx_write_mac_hw(const u8 mac[6])
{
	u32 lo = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
		 ((u32)mac[4] << 8) | mac[5];
	u32 hi = ((u32)mac[0] << 8) | mac[1];

	writel(lo, (void __iomem *)0x19008300);
	writel(hi, (void __iomem *)0x19008304);
}

static struct zx279133_eth g_zx_zeth;
static struct net_device g_zx_ndev;

static int zx_npu_engine_init(struct zx_eth_priv *priv)
{
	struct zx279133_eth *zeth = &g_zx_zeth;
	struct net_device *ndev = &g_zx_ndev;
	u32 i;
	int ret;

	/* ZWRT ZX279133 engine bring-up: TM/QMG/RED/PPU microcode/NP/SPA/route */
	writel(0x00200020U, (void __iomem *)(ZX_IDM_CCI_BASE + 0x00));
	writel(0x00200020U, (void __iomem *)(ZX_IDM_CCI_BASE + 0x04));
	zx_topcrm_enable_eth_clocks();

	memset(ndev, 0, sizeof(*ndev));
	memcpy(ndev->dev_addr, priv->mac, 6);
	memset(zeth, 0, sizeof(*zeth));
	zeth->active_global_wan_port = ZX279133_WAN_PORT_NONE;
	zeth->base = (void __iomem *)ZX_NPPT_BASE;
	zeth->bmu_base = (phys_addr_t)ZWRT_ETH_BMU_BASE;
	zeth->bmu_mem = (void __iomem *)ZWRT_ETH_BMU_BASE;
	zeth->has_pon_port = true;
	zeth->multi_port_mode = true;
	zeth->multi_wan_ports = BIT(6);
	zeth->ndev = ndev;
	zeth->pon_route = ZX_PON_ROUTE_REG;
	zeth->pps_base = (void __iomem *)ZX_PPS_BASE;
	zeth->primary_hw_port = 5;
	zeth->primary_xmac_index = 0;
	zeth->se_hash_base = (phys_addr_t)ZWRT_ETH_SE_HASH_BASE;
	zeth->se_hash_mem = (void __iomem *)ZWRT_ETH_SE_HASH_BASE;
	zeth->se_hash_size = (phys_addr_t)0x01000000UL;
	zeth->zx201_tagging = false;
	zeth->phys_ports[0].ndev = ndev; zeth->phys_ports[0].mac_index = 1U; zeth->phys_ports[0].hw_port = 2U;
	zeth->phys_ports[1].ndev = ndev; zeth->phys_ports[1].mac_index = 2U; zeth->phys_ports[1].hw_port = 3U;
	zeth->phys_ports[2].ndev = ndev; zeth->phys_ports[2].mac_index = 3U; zeth->phys_ports[2].hw_port = 4U;

	ret = zx279133_tm_prepare(zeth);
	if (ret) {
		printf("zx_eth: zx279133_tm_prepare failed (%d)\n", ret);
		return ret;
	}
	ret = zx279133_np_prepare(zeth);
	if (ret) {
		printf("zx_eth: zx279133_np_prepare failed (%d)\n", ret);
		return ret;
	}
	zx279133_route_set(zeth, true);


	/* 5. IDM ring & Non-Cacheable DMA arena setup (ZWRT ZX279133 IDM contract) */
	zx_idm_drain_stale_rx_counts();
	memset((void *)(uintptr_t)ZX_DMA_BASE, 0, ZX_DMA_POOL_CLEAR_LEN);
	dsb();

	{
		u16 hw_done = (u16)(readl((void __iomem *)(IDM_BASE + 0xac)) & 0xffffU);

		priv->tx_sw_sent = hw_done;
		priv->tx_desc_idx = hw_done & 0x3ffU;
		priv->tx_buf_idx = 0;
	}

	writel((readl((void __iomem *)(IDM_BASE + 0x00)) & 0xf00fffffU) | 0x00ff3007U,
	       (void __iomem *)(IDM_BASE + 0x00));
	{
		static const struct { u16 off; u32 val; } idm_a[] = {
			{ 0x54, 0x06060606U }, { 0x58, 0x00060606U },
			{ 0x5c, 0x07070707U }, { 0x60, 0x07070707U },
			{ 0x5c0, 0x00000007U },
			{ 0x90, 0x00000014U }, { 0x94, 0x00000001U },
			{ 0x3fc, 0x00000f49U }, { 0x74, 0x00000210U },
		};
		static const struct { u16 off; u32 val; } idm_b[] = {
			{ 0x38, 0x0000c350U }, { 0x10, 0x00000080U },
			{ 0x124, 0x00000000U }, { 0x10c, 0x00003d00U },
			{ 0x110, 0x00003d00U },
			{ 0x40c, 0x00003d00U },
			{ 0x104, (u32)(ZX_DMA_BASE + ZX_DMA_BP0_RING_OFF) },
			{ 0x108, (u32)(ZX_DMA_BASE + ZX_DMA_BP1_RING_OFF) },
			{ 0x118, (u32)(ZX_DMA_BASE + ZX_DMA_RLS0_OFF) },
			{ 0x11c, (u32)(ZX_DMA_BASE + ZX_DMA_RLS1_OFF) },
			{ 0x408, (u32)(ZX_DMA_BASE + ZX_DMA_RLS2_OFF) },
			{ 0xc0, 0U },
		};
		static const struct { u16 off; u32 val; } idm_c[] = {
			{ 0x70, 0x000007ffU }, { 0x08, (u32)(ZX_DMA_BASE + ZX_DMA_RX_DESC_OFF) },
			{ 0x0c, 0U },
			{ 0x40, 0x07ffffffU },
			{ 0x44, 0x0000f00fU }, { 0x48, 0x00ff0000U },
			{ 0x4c, 0U }, { 0x50, 0x00000ff0U },
			{ 0x6c, 0x000007c1U },
			{ 0x04, (u32)ZX_DMA_BASE },
		};
		u32 k;

		for (k = 0; k < ARRAY_SIZE(idm_a); k++)
			writel(idm_a[k].val, (void __iomem *)(IDM_BASE + idm_a[k].off));
		for (k = 0; k < 9; k++)
			writel(0x00800080U, (void __iomem *)(IDM_BASE + 0x14 + k * 4));
		for (k = 0; k < ARRAY_SIZE(idm_b); k++)
			writel(idm_b[k].val, (void __iomem *)(IDM_BASE + idm_b[k].off));
		writel((readl((void __iomem *)(IDM_BASE + 0x00)) & 0x800fffffU) | 0x10ff3007U,
		       (void __iomem *)(IDM_BASE + 0x00));
		for (k = 0; k < ARRAY_SIZE(idm_c); k++)
			writel(idm_c[k].val, (void __iomem *)(IDM_BASE + idm_c[k].off));
	}

	for (i = 0; i < ZX_RX_BUF_CNT; i++) {
		u32 paddr = ZX_DMA_BASE + ZX_DMA_RX_BUF_OFF + 0x100U + i * ZX_RX_BUF_STRIDE;

		writel(cpu_to_be32(paddr), (void __iomem *)(uintptr_t)(ZX_DMA_BASE + ZX_DMA_BP0_RING_OFF + (ulong)i * 4));
	}
	priv->bp0_prod = 0x800U;
	dsb();
	writel(0x800U, (void __iomem *)(IDM_BASE + 0x100));

	memset(priv->rx_idx, 0, sizeof(priv->rx_idx));
	memset(priv->rx_synced, 0, sizeof(priv->rx_synced));
	priv->rx_pending = false;

	zx_write_mac_hw(priv->mac);

	/* Release SIPC (ZX279133: SIPC_SCH_MODE = 3) */
	writel((readl((void __iomem *)(NPPT_BASE + 0x4000UL)) & ~7U) | 3U,
	       (void __iomem *)(NPPT_BASE + 0x4000UL));

	priv->engine_ready = true;
	return 0;
}

static void zx_sync_all_ports(struct zx_eth_priv *priv, bool verbose)
{
	int speed = 0;
	bool duplex = true;
	u32 mask = 0;
	int idx;

	if (!priv->phy_inited) {
		zx_mdio0_init();
		zx_gephy_init_all();
		priv->phy_inited = true;
	}

	/* lan1 2.5G (RTL8226B/ZX279201A) is not driven from U-Boot */
	priv->lan1_up = false;

	/* 2. Check 3x 1G ports lan2..lan4 (SMAC1..3, hw_port=2..4, PHY 0xb..0xd) */
	for (idx = 0; idx < 3; idx++) {
		u8 mac_idx = idx + 1;
		u8 phy = 0x0b + idx;
		u8 hw_port = mac_idx + 1;

		if (zx_gephy_poll(phy, &speed, &duplex)) {
			if (!priv->ge_up[idx] ||
			    priv->ge_speed[idx] != speed ||
			    priv->ge_duplex[idx] != duplex) {
				zx_smac_link_up(mac_idx, speed, duplex);
				priv->ge_up[idx] = true;
				priv->ge_speed[idx] = speed;
				priv->ge_duplex[idx] = duplex;
			}
			if (verbose)
				printf("  lan%d (1G SMAC%u, hw=%u, phy=0x%x): UP %dM/%s\n",
				       idx + 2, mac_idx, hw_port, phy,
				       speed, duplex ? "Full" : "Half");
			mask |= BIT(hw_port);
		} else {
			if (priv->ge_up[idx]) {
				zx_smac_link_down(mac_idx);
				priv->ge_up[idx] = false;
			}
			if (verbose)
				printf("  lan%d (1G SMAC%u, hw=%u, phy=0x%x): down\n",
				       idx + 2, mac_idx, hw_port, phy);
		}
	}

	priv->active_port_mask = mask;
}

/* Periodic hot-plug link poll exported for bare-metal Web Recovery (`httpd`) */
void zx_eth_poll_links(void)
{
	u32 prev;

	if (!g_zx_eth || !g_zx_eth->engine_ready)
		return;
	prev = g_zx_eth->active_port_mask;
	zx_sync_all_ports(g_zx_eth, false);
	if (g_zx_eth->active_port_mask != prev) {
		printf("zx_eth: link change mask 0x%x -> 0x%x (lan1=%s lan2=%s lan3=%s lan4=%s)\n",
		       prev, g_zx_eth->active_port_mask,
		       g_zx_eth->lan1_up ? "UP" : "down",
		       g_zx_eth->ge_up[0] ? "UP" : "down",
		       g_zx_eth->ge_up[1] ? "UP" : "down",
		       g_zx_eth->ge_up[2] ? "UP" : "down");
	}
}

static void zx_idm_release_rx_buf(struct zx_eth_priv *priv, u8 queue, u32 baddr)
{
	u32 idx = priv->bp0_prod & 0xfffU;
	u32 t;

	priv->bp0_prod = (idx + 1U) & 0xfffU;
	writel(cpu_to_be32(baddr), (void __iomem *)(ZX_DMA_BASE + ZX_DMA_BP0_RING_OFF + idx * 4UL));
	dsb();

	for (t = 200; t > 0; t--) {
		if (!(readl((void __iomem *)(IDM_BASE + 0x88)) & BIT(31)))
			break;
		udelay(1);
	}
	writel(((u32)queue << 12) | 1U, (void __iomem *)(IDM_BASE + 0x88));
	for (t = 200; t > 0; t--) {
		if (!(readl((void __iomem *)(IDM_BASE + 0x88)) & BIT(31)))
			break;
		udelay(1);
	}
	writel(1U, (void __iomem *)(IDM_BASE + 0x100));
}


/*
 * Strictly quiesce any active U-Boot NPU/IDM DMA AND ensure the ZX279133 MDIO0 /
 * internal GEPHY / TOPCRM clocks are ready before handing off to Linux.
 * Guarantees ZERO DMA writes into 0x90000000 during Linux early boot!
 */
void zx_eth_prepare_for_linux(void)
{
	u8 idx;

	/* 1. Ensure ZX279133 TOPCRM/GE-PHY clocks are active FIRST */
	zx_topcrm_enable_eth_clocks();

	/* 2. UNCONDITIONALLY quiesce SMAC1..3, SIPC, BMU & IDM DMA (cold OR warm handoff!) */
	for (idx = 1; idx <= 3; idx++)
		zx_smac_link_down(idx);
	writel(2, (void __iomem *)0x19004000);		/* SIPC hold */
	writel(0, (void __iomem *)0x1903c000);		/* BMU disable */
	writel(0x01ffffffU, (void __iomem *)(IDM_BASE + 0x0040)); /* Mask all IDM IRQs */
	writel(0, (void __iomem *)(IDM_BASE + 0x0000));	/* Halt IDM DMA */
	dsb();
	mdelay(15);
	if (g_zx_eth) {
		g_zx_eth->engine_ready = false;
		g_zx_eth->lan1_up = false;
		g_zx_eth->ge_up[0] = g_zx_eth->ge_up[1] = g_zx_eth->ge_up[2] = false;
	}

	/* 3. Ensure MDIO0 + GEPHY 25 MHz refclk are warm (ZERO DMA armed, ~2 ms);
	 * the Linux zx279133 driver then re-probes the internal GEPHYs and the
	 * LAN1 RTL8226B/ZX279201A chain itself. */
	if (!g_zx_eth || !g_zx_eth->phy_inited) {
		zx_mdio0_init();
		zx_gephy_init_all();
	}
	printf("zx_eth: unconditional DMA quiesced & PHY/MDIO ready for Linux handoff\n");
}

/* ==================== U-Boot DM Ethernet Ops ==================== */

static int zx_eth_recv(struct udevice *dev, int flags, uchar **packetp);
static int zx_eth_free_pkt(struct udevice *dev, uchar *packet, int length);

static int zx_eth_start(struct udevice *dev)
{
	struct zx_eth_priv *priv = dev_get_priv(dev);
	int wait;

	if (!priv->engine_ready) {
		int ret = zx_npu_engine_init(priv);

		if (ret)
			return ret;
	} else {
		/* Re-entering net/httpd after idle CLI: drain stale RX frames BEFORE link sync */
		uchar *stale = NULL;
		int drained = 0;

		while (drained < 1024) {
			int slen = zx_eth_recv(dev, 0, &stale);

			if (slen <= 0)
				break;
			zx_eth_free_pkt(dev, stale, slen);
			drained++;
		}
	}

	zx_write_mac_hw(priv->mac);
	zx_sync_all_ports(priv, false);

	/* Wait briefly (up to 2.5s) if copper AN is still finishing on cold boot */
	for (wait = 0; !g_zx_eth_fast_handoff && wait < 25 && !priv->active_port_mask; wait++) {
		mdelay(100);
		zx_sync_all_ports(priv, false);
	}

	printf("zx_eth: active ports mask=0x%x (lan1=%s lan2=%s lan3=%s lan4=%s)\n",
	       priv->active_port_mask,
	       priv->lan1_up ? "UP" : "down",
	       priv->ge_up[0] ? "UP" : "down",
	       priv->ge_up[1] ? "UP" : "down",
	       priv->ge_up[2] ? "UP" : "down");
	return 0;
}

static void zx_eth_stop(struct udevice *dev)
{
	/* Keep NPU engine & active links warm between U-Boot net commands */
}

static void zx_emit_tx_one(struct zx_eth_priv *priv, void *packet, int length,
			   u8 dest_hw_port)
{
	u32 desc_idx = priv->tx_desc_idx;
	u32 buf_idx = priv->tx_buf_idx;
	u32 pkt_addr = ZX_DMA_BASE + ZX_DMA_TX_BUF_OFF + buf_idx * ZX_TX_BUF_STRIDE +
		       ZX_TX_DATA_OFFSET;
	u32 desc_addr = ZX_DMA_BASE + ZX_DMA_TX_RING1_OFF + desc_idx * 32U;
	u8 *dst = (u8 *)(uintptr_t)pkt_addr;
	u32 pad_len = (length < 60) ? 60U : (u32)length;
	int t;

	for (t = 5000; t > 0; t--) {
		u16 hw_done = (u16)(readl((void __iomem *)(IDM_BASE + 0xac)) & 0xffffU);

		if ((u16)(priv->tx_sw_sent - hw_done) <= 0x1dfU)
			break;
		udelay(1);
	}

	priv->tx_desc_idx = (desc_idx + 1U) & 0x3ffU;
	priv->tx_buf_idx = (buf_idx + 1U) & 0x1ffU;

	memcpy(dst, packet, length);
	if (pad_len > (u32)length)
		memset(dst + length, 0, pad_len - length);

	memset((void *)(uintptr_t)desc_addr, 0, 32);
	writel(pkt_addr, (void __iomem *)(uintptr_t)(desc_addr + 0));
	writel((pad_len << 1) | 0x0f000000U, (void __iomem *)(uintptr_t)(desc_addr + 4));
	writel((((u32)dest_hw_port & 0xffU) << 16) | 0x00400000U,
	       (void __iomem *)(uintptr_t)(desc_addr + 8));
	writel(0U, (void __iomem *)(uintptr_t)(desc_addr + 24));
	priv->tx_sw_sent++;
	priv->tx_pkts++;
}

static int zx_eth_send(struct udevice *dev, void *packet, int length)
{
	struct zx_eth_priv *priv = dev_get_priv(dev);
	const u8 *pkt = packet;
	static const u8 hw_ports[3] = { HW_PORT_LAN2, HW_PORT_LAN3, HW_PORT_LAN4 };
	u32 queued = 0, i;

	if (length < 1 || length > 1536)
		return -EINVAL;
	if (!priv->active_port_mask)
		zx_sync_all_ports(priv, false);
	if (!priv->active_port_mask)
		return -ENETDOWN;

	if (!(pkt[0] & 1) && priv->last_rx_hw_port &&
	    (priv->active_port_mask & BIT(priv->last_rx_hw_port))) {
		zx_emit_tx_one(priv, packet, length, priv->last_rx_hw_port);
		queued = 1;
	} else {
		for (i = 0; i < ARRAY_SIZE(hw_ports); i++) {
			if (priv->active_port_mask & BIT(hw_ports[i])) {
				zx_emit_tx_one(priv, packet, length, hw_ports[i]);
				queued++;
			}
		}
	}
	if (queued) {
		dsb();
		writel(queued << 17, (void __iomem *)(IDM_BASE + 0xa0));
	}
	return 0;
}

static int zx_eth_recv_one_queue(struct zx_eth_priv *priv, u32 q, uchar **packetp)
{
	ulong qbase = ZX_DMA_BASE + ZX_DMA_RX_DESC_OFF + ((ulong)q << 16);
	ulong desc = qbase + (priv->rx_idx[q] * 32UL);
	u32 baddr = readl((void __iomem *)desc);
	u32 meta, plen, scan;
	u8 hw_p;

	if (!baddr && !priv->rx_synced[q]) {
		for (scan = 0; scan < 2048U; scan++) {
			if (readl((void __iomem *)(qbase + (ulong)scan * 32UL)) != 0U) {
				u32 back = 0;

				while (back < 2047U) {
					u32 prev = (scan - 1U) & 0x7ffU;

					if (!readl((void __iomem *)(qbase + (ulong)prev * 32UL)))
						break;
					scan = prev;
					back++;
				}
				priv->rx_idx[q] = scan;
				priv->rx_synced[q] = true;
				desc = qbase + (ulong)scan * 32UL;
				baddr = readl((void __iomem *)desc);
				break;
			}
		}
	}
	if (!baddr)
		return -EAGAIN;

	priv->rx_synced[q] = true;
	meta = readl((void __iomem *)(desc + 4));
	writel(0, (void __iomem *)desc);
	priv->rx_idx[q] = (priv->rx_idx[q] + 1U) & 0x7ffU;

	plen = meta & 0x3fffU;
	hw_p = (meta >> 16) & 0x3fU;
	if (hw_p >= 0x38U && hw_p <= 0x3aU)
		hw_p = HW_PORT_LAN1_2G5;

	if (plen < 14U || (meta & (BIT(14) | BIT(15)))) {
		zx_idm_release_rx_buf(priv, (u8)q, baddr);
		return 0;
	}

	*packetp = (uchar *)(uintptr_t)baddr;
	if (hw_p < 8)
		priv->rx_by_port[hw_p]++;
	if ((hw_p >= HW_PORT_LAN2 && hw_p <= HW_PORT_LAN4) || hw_p == HW_PORT_LAN1_2G5)
		priv->last_rx_hw_port = hw_p;

	priv->rx_pkts++;
	priv->rx_pending = true;
	priv->rx_pend_q = (u8)q;
	priv->rx_pend_baddr = baddr;
	return (int)plen;
}

static int zx_eth_recv(struct udevice *dev, int flags, uchar **packetp)
{
	struct zx_eth_priv *priv = dev_get_priv(dev);
	u32 pair;

	(void)flags;
	if (priv->rx_pending || (readl((void __iomem *)(IDM_BASE + 0x88)) & BIT(31)))
		return -EAGAIN;

	for (pair = 0; pair < 12; pair++) {
		u32 qstat = readl((void __iomem *)(IDM_BASE + 0xc4 + pair * 4));
		int rc;

		if (!qstat)
			continue;
		if (qstat & 0xffffU) {
			rc = zx_eth_recv_one_queue(priv, pair * 2U, packetp);
			if (rc > 0)
				return rc;
		}
		if (qstat >> 16) {
			rc = zx_eth_recv_one_queue(priv, pair * 2U + 1U, packetp);
			if (rc > 0)
				return rc;
		}
	}
	return -EAGAIN;
}

static int zx_eth_free_pkt(struct udevice *dev, uchar *packet, int length)
{
	struct zx_eth_priv *priv = dev_get_priv(dev);

	(void)packet;
	(void)length;
	if (priv->rx_pending) {
		zx_idm_release_rx_buf(priv, priv->rx_pend_q, priv->rx_pend_baddr);
		priv->rx_pending = false;
	}
	return 0;
}

static int zx_eth_write_hwaddr(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct zx_eth_priv *priv = dev_get_priv(dev);

	memcpy(priv->mac, pdata->enetaddr, 6);
	if (priv->engine_ready)
		zx_write_mac_hw(priv->mac);
	return 0;
}

static int zx_eth_read_rom_hwaddr(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	static const u8 def_mac[6] = { 0x00, 0xd0, 0xd0, 0x61, 0x62, 0x63 };

	memcpy(pdata->enetaddr, def_mac, 6);
	return 0;
}

static int zx_eth_probe(struct udevice *dev)
{
	struct zx_eth_priv *priv = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);

	memset(priv, 0, sizeof(*priv));
	memcpy(priv->mac, pdata->enetaddr, 6);
	g_zx_eth = priv;
	return 0;
}

static const struct eth_ops zx_eth_ops = {
	.start = zx_eth_start,
	.send = zx_eth_send,
	.recv = zx_eth_recv,
	.free_pkt = zx_eth_free_pkt,
	.stop = zx_eth_stop,
	.write_hwaddr = zx_eth_write_hwaddr,
	.read_rom_hwaddr = zx_eth_read_rom_hwaddr,
};

static const struct udevice_id zx_eth_ids[] = {
	{ .compatible = "zte,zx279133-eth" },
	{ .compatible = "zte,zx279132-eth" },
	{ }
};

U_BOOT_DRIVER(zte_zx279132_eth) = {
	.name = "zte_zx279132_eth",
	.id = UCLASS_ETH,
	.of_match = zx_eth_ids,
	.probe = zx_eth_probe,
	.ops = &zx_eth_ops,
	.priv_auto = sizeof(struct zx_eth_priv),
	.plat_auto = sizeof(struct eth_pdata),
};

/* ==================== Diagnostic CLI Command: g7615net ==================== */
static int do_g7615net(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	struct udevice *dev;
	struct zx_eth_priv *priv;

	if (!g_zx_eth) {
		if (uclass_first_device_err(UCLASS_ETH, &dev)) {
			printf("zx_eth: no ethernet device probed\n");
			return CMD_RET_FAILURE;
		}
	}
	priv = g_zx_eth;
	if (!priv)
		return CMD_RET_FAILURE;

	if (!priv->engine_ready) {
		int ret = zx_npu_engine_init(priv);

		if (ret)
			return CMD_RET_FAILURE;
	}

	printf("G7615AV5 Ethernet Status (ZX279133, engine=%s, DMA=0x%08x NC):\n",
	       priv->engine_ready ? "READY" : "off", ZX_DMA_BASE);
	printf("  MDIO0_STS=0x%08x CTRL=0x%08x  PHY 0x0a..0x0d ID: %04x %04x %04x %04x\n",
	       readl((void __iomem *)(MDIO0_BASE + 0x10)),
	       readl((void __iomem *)(MDIO0_BASE + 0x14)),
	       zx_mdio_c22_read(0x0a, 2) & 0xffff, zx_mdio_c22_read(0x0b, 2) & 0xffff,
	       zx_mdio_c22_read(0x0c, 2) & 0xffff, zx_mdio_c22_read(0x0d, 2) & 0xffff);
	zx_sync_all_ports(priv, true);
	printf("  Stats: tx=%llu rx=%llu (last_rx_hw=%u; hw2=%llu hw3=%llu hw4=%llu)\n",
	       priv->tx_pkts, priv->rx_pkts, priv->last_rx_hw_port,
	       priv->rx_by_port[2], priv->rx_by_port[3], priv->rx_by_port[4]);
	return 0;
}

U_BOOT_CMD(
	g7615net, 2, 0, do_g7615net,
	"init/inspect G7615AV5 Ethernet ports (3x1G lan2..lan4 internal GEPHY)",
	""
);
