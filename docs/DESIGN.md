# G7615AV5 Syzygy M6.19-OPEN 移植设计说明

本文记录把上游 Syzygy U-Boot M6.19-OPEN（SOBS v1.0，`zx279132_g7615` 基准）移植到 **ZTE ZXHN G7615AV5（ZX279133）** 的主要改动与原因。所有参数均来自实机备份（`mtd1_u-boot.bin`、`proc_mtd.txt`、`uboot_env_dump.txt`）与之前在该机型上的 ZWRT 端口结论。

## 1. 关键硬件参数

| 项目 | 取值 | 依据 |
|---|---|---|
| SoC | ZX279133（`zte,zx279133`） | `/proc/device-tree`、原厂 DTS |
| VID | 104 | 原厂 env `vid=104` |
| DDR | 512 MiB @ `0x80000000`（Syzygy 安全区上限 `0x1e000000`） | DTS memory 节点 |
| SPI-NAND | 256 MiB，page 2048 + OOB 128，块 128 KiB（64 页） | `/proc/mtd` |
| u-boot 分区 | `mtd1`，3 MiB（24 块） | `/proc/mtd` |
| 原厂 U-Boot | Stage-1 `133s`@`0x10`；Stage-2 V3.0.5P1N2（20240309165754），`133s`@`0x20010`，数据用到 `0x1b5d7f` | 备份 mtd1 |
| 原厂 env | `mtd1` 偏移 `0x280000`，128 KiB，前 4 字节 LE CRC32（标准 zlib 多项式）覆盖 `env[4:0x20000]`（含尾部 0 填充），其后为 NUL 分隔 `key=value\0` | Python 验证原厂备份与 ZWRT 写入的 env |
| 串口 | UART @ `0x10d0d000`，`zte,zx279132-uart` | 原厂 DTS 沿用 |

## 2. 设备树 / defconfig / 头文件

- `arch/arm/dts/zx279133-g7615av5.dts`：`model = "ZTE ZXHN G7615AV5 (ZX279133)"`，`compatible = "zte,g7615av5","zte,zx279133"`，memory `0x80000000`/512 MiB，nppt 以太网 `zte,zx279133-eth`。
- `configs/zte_g7615av5_defconfig`：`CONFIG_TARGET_ZTE_G7615AV5=y`，默认 DT `zx279133-g7615av5`，`CONFIG_IDENT_STRING=" G7615AV5-M6"`，命令行提示符 `G7615AV5-UBoot> `，启用 `CONFIG_ZTE_ZX279132_ETH`。
- `include/configs/zte_g7615av5.h`：默认 `ipaddr=192.168.1.1`、`serverip=192.168.1.108`。
- 板级目录 `board/zte/zx279133_g7615av5/`：`syzygy_board_config.h`（全部硬件常量）、`lowlevel_init.S`、`g7615.c`（GPIO/pinctrl/LED）、`g7615_spinand.c/.h`（NAND 驱动、分区、fence、原厂还原后端）、`g7615_httpd.c`（Web 服务）、`g7615_boot.c/.h`（直启引擎）、`Kconfig`、`Makefile`。
- `drivers/net/zte_zx279132_eth.c`：由上游 ZX279132 驱动改写的 ZX279133 版本（见 §5）；`drivers/serial/serial_zte_zx279132.c` 原样沿用。
- `patches/0001-zte-zx279133-g7615av5-kconfig-makefile.patch`：对 mainline v2025.01 的最小接入补丁（`arch/arm/Kconfig` 新增 `TARGET_ZTE_G7615AV5` 并 source 板级 Kconfig；`dts/Makefile`、`drivers/net/Kconfig|Makefile`、`drivers/serial/Kconfig|Makefile` 增加条目）。

## 3. mtd1 布局与围栏

```
0x000000..0x020000  Stage-1                      LOCKED
0x020000..0x1c0000  Stage-2（加密，无补丁）        LOCKED
0x1c0000..0x200000  Syzygy Slot A (256 KiB)       UBOOT-SAFE-UPDATE
0x200000..0x220000  gap                          LOCKED
0x220000..0x260000  Syzygy Slot B (256 KiB)       UBOOT-SAFE-UPDATE
0x260000..0x280000  gap                          LOCKED
0x280000..0x2a0000  原厂 env (128 KiB)            LOCKED（仅安装器重写）
0x2a0000..0x300000  G76P 配置池（Blk 21..23）      SYSTEM
```

Syzygy 分区表（`g_g7615_parts[]`）：`stock-stage1-uboot`、`m5-uboot-slot`、`stock-uboot-env`、`syzygy-cfg`、`stock-factory-ro`（`0x300000..0x1700000`，LOCKED）、`kernel`（`0x1700000`, 16 MiB, WRITABLE）、`rootfs`（`0x2700000`, `0xd800000`, WRITABLE）、`nand-bbt-reserved`（动态 `fmax`, 1 MiB, LOCKED）。

- `SYZYGY_FENCE_MIN_OFF = 0x1700000`（23 MiB）；`fmax = chip_size - 1 MiB`（256 MiB 芯片为 `0xff00000`）。所有擦写经 Layer2/Layer3 围栏（`g7615_nand_*_fenced`、`spifc_exec`）检查。
- `SYZYGY_KERNEL_DATA_GAP = 0`、`SYZYGY_LEGACY_BOOTMETA_SIZE = 0`（Blk 21..23 初始全是 0xFF，没有旧 G76P 表）。
- 布局判定 `g7615_nand_parts_layout_name()`：`zwrt-16m-216m`（标准大内核 16M+216M）；`zwrt-full-12m`（Zwrt-Full 12M+220M）；`zwrt-full`；`openwrt-single-ubi`；自定义（`custom-g76p`）。
- 预设 `g7615_nand_parts_apply_preset()`：`default|reset|zwrt-16m-216m`（内置默认）、`prod-single-104|zwrt-16m-216m`、`zwrt-full-12m`（kernel 12M + ubi 到 fmax）、`openwrt-nand-ubi|zwrt-full`、`unified-242m|openwrt-16m-226m|unified-16m`、`openwrt-single-ubi`、以及自定义 `name:off:size,...`（`g7615nand part-spec <spec> [save]`）。Web 第 3 页预设按钮顺序：`zwrt-full-12m` → `zwrt-16m-216m` → `openwrt-single-ubi`。
- 围栏自检 `g7615nand test-fence`（帮助里写作 `test_fence`），含本机各锁定偏移。

## 4. 按键与 LED

### 按键（低有效）

| 按键 | GPIO | gpiochip 线 |
|---|---|---|
| RESET | 25 | gpio1.9 |
| 指示灯（代码沿用 `wps`） | 47 | gpio2.15 |
| 无线（`wlan`） | 48 | gpio3.0 |

- **不在 `lowlevel_init.S` 里提前采样**：ZX279133 上电早期 GPIO/复用寄存器状态不可靠（此前调试中 pre-MMU 读键无有效结果），所以入口只解析 `go 81000000 wps` 参数：`wps` → mode=4（延迟采样），`httpd` → 2，`boot` → 3，无参 → 0。
- `board_late_init` 中若 mode==4：调用 `g7615_any_key_pressed()` —— 先把 3 个脚复用为 GPIO 输入（`zx279133_pinctrl_mux_gpio`）、25 ms 去抖后读电平，任一为低则 mode=1（进 httpd 并点亮 WPS 灯），否则 mode=3（自动启动）。
- `zx279133_pinctrl_mux_gpio()` 使用从 ZWRT `board_zte_zx27913x_zx27913x_board.c` 移植的非线性 gpio→pin 映射表：`0→14`；`1..14→g-1`；`15→15`；`16..24→g`；`25..28→g+41`；`29..69→g-4`；注意 pin67(GPIO26) 的复用值为 2 而非 3；并保护 SPIFC 引脚 52..57。
- `zx279133_pinctrl_mux_mdio0()` 把 pins 35/36 复用为 MDIO0（供以太网驱动使用）。

### 面板 LED（16 位串行移位寄存器，低有效）

- DATA = GPIO23（gpio1.7）、CLK = GPIO26（gpio1.10）、LATCH = GPIO27（gpio1.11）。
- 位映射：wps=1、wlan=2、lan2=13、lan3=5、lan4=3、pon=8、los=9、net=10、fttr=11、lan1=12。
- `g7615.c` 提供 `g7615_sr_led_set()` / `g7615_sr_led_is_on()` / `g7615_sr_leds_clear_all()`。httpd/状态接口通过伪 id `0x100|bit` 访问（`SYZYGY_GPIO_LED_WPS = 0x100|1`、`SYZYGY_GPIO_LED_POWER = 0x100|8`）。
- Recovery 期间 WPS 灯慢闪（空闲）/快闪（上传）；启动失败回落等场景由 nand/led 辅助函数点亮 WPS 灯。

## 5. 以太网（`drivers/net/zte_zx279132_eth.c`）

保留上游 ZX279132 驱动的 NPU/PPU/BMU/IDM 引擎框架、23 条 PPU 微码、DMA 环、TX/RX 数据面与 SMAC1..3 GE 端口；针对 ZX279133 改写如下：

- **MDIO0**：`zx279133_pinctrl_mux_mdio0()`（pins 35/36 mux 0）、TOPCRM+0x38 |= `0xb00000`、LSP1+0x04 = `0x1381b`（含 MDIO 控制 POR）、`zx_topcrm_enable_eth_clocks()`（TOPCRM+0x0c 清 `0x07000000` 置 `0x06000000`；+0x4c |= `0xff8000`；`0x10e000c0 = 0x32d40200`；+0x44 |= `0x311`；+0x48 |= `0x1fd7`）。
- **GEPHY（LAN2/3/4）**：`zx_gephy_init_all()` 使用 ZX279133 序列——通过 PHY 0x0a 分页写表（0x10/0x11/…/0xbc04）、`0x16 |= 0x8000`、0x0a..0x0d 写 `reg0x10=0x8001 / reg0x11=0`、GPIO16（PHY_RST，bank1 bit0）复用并拉高释放、再写 0x0b..0x0d `0x17=0x2448 / 0x15=0 / BMCR AN`。
- **删除 LAN1 2.5G 全部代码**（RTL8221B/SerDes1/XPCS1/XMAC1）；`g7615_eth_get_lan1_phy_str()` 返回说明字符串 `"RTL8226B via ZX279201A (LAN1 2.5G, Linux only)"`，`lan1_up` 恒为 false；U-Boot 发送广播走 LAN2..4 三个口。
- `prepare_for_linux()` 不做 XMAC1 写入，只调用 `zx_topcrm_enable_eth_clocks()` 恢复时钟。
- `of_match` 增加 `zte,zx279133-eth`。
- 板级命令 `g7615net`：打印 MDIO0 STS/CTRL、PHY 0x0a..0x0d ID、同步各口状态、收发计数。

## 6. 启动链与无 PSCI 兜底

- 直启引擎沿用 G7615 V1 的逻辑：识别/校验内核（FIT/uImage/G76B Boot Bundle 等）、`Image.gz` 解压到 `0x80200000`、DTB 到 `0x83f00000`、停 NPU/以太网、关 cache/MMU、移交 Linux。
- **PSCI**：原厂 Stage-2 加密且不含明文 PSCI blob，`g7615_psci_capture()` 扫描不到已知 11,984 B 运行时（`g_psci_ready=false`）。因此 `g7615_boot.c`：
  - 去掉"无 PSCI 直接早退"的判断；`g7615_boot_bundle_ram()` 在 `!g_psci_ready` 时打印 "single-core EL2 fallback" 且不拷 PSCI/不初始化 SRAM PSCI，然后照常 `zx279132_enter_linux_el2(dtb, kernel)`；
  - 新增 `g7615_dtb_single_core_fixup(fdt)`：删除 `/psci` 节点、清掉 cpu 节点 `enable-method = "psci"`、bootargs 存在时追加 `maxcpus=1`；G76B 与通用分支都在 `g7615_fixup_dtb_partitions()` 之前调用；
  - 启动前通过串行 LED 关闭 WPS 灯（删除 G7615 V1 的 `gpio_b2`/`writew(BIT(6))` 写法）。
- 状态接口 `/status` 的 `psci_ready` 取自 `g7615_psci_is_ready()`，Web 显示"单核 EL2 回退(无 PSCI)"。

## 7. 双槽启动钩子（env）

安装器将 mtd1 env 重写为（ZTE CRC32 格式不变）：

```
bootdelay=3
m6_ra=mtd read u-boot 0x89200000 0x1c0000 0x40000
m6_rb=mtd read u-boot 0x89200000 0x220000 0x40000
m6_v=bootm start 89200000
m6_l=bootm loados
m6_go=dcache flush; icache flush; bootm go wps; go 81000000 wps
m6_a=run m6_ra m6_v m6_l m6_go
m6_b=run m6_rb m6_v m6_l m6_go
o=run m6_a; run m6_b
ub_orig_bootcmd=<原启动链>
bootcmd=run o; run ub_orig_bootcmd
```

- `ub_orig_bootcmd` 取值优先级：现有 `ub_orig_bootcmd` → 现有 `bootcmd`；若原 env 为空（全 0xFF）则使用内置原厂 `mtdparts`/MAC/ipaddr 等种子变量且 `bootcmd=run o`。
- 其余原有变量（`mtdparts`、`bootargs`、`ethaddr`、`versioninfo` 等）按原顺序保留；已存在的 `bootdelay/m6_*/o/ub_orig_bootcmd/bootcmd` 会被替换并追加到末尾。
- 写入后 env 为 128 KiB 零填充区，前 4 字节为 `crc32(env[4:])` 的小端值。
- 该逻辑对三类输入均验证过：原厂 env（`zxboot`）、ZTE 阶段刷 ZWRT 时写入的 FIT 链 env（`…; zxboot`）、ZWRT 双槽版本的 `ub_*` env（取 `ub_orig_bootcmd` 剥离 `run ub_boot` 循环）。

## 8. 安装器（`installer/g7615av5-install-uboot.c`）

- 仅写 5 个 128 KiB 块：`0x220000`、`0x240000`（Slot B）→ `0x1c0000`、`0x1e0000`（Slot A）→ `0x280000`（Env）。内置硬围栏：任何 `< 0x1c0000` 的写请求直接拒绝。
- 校验流程：3 MiB 大小、`133s`@`0x10`/`0x20010`、Stage-2 末尾不越过 Slot A、槽位为全 0xFF 或合法 ARM64 uImage（非 uImage 外来数据仅告警并被覆盖）、cfg 池为全 0xFF 或 `G76P`、env 空白或 CRC32 正确、内嵌 uImage 合法（magic/OS=u-boot/arch=arm64/type=standalone/load=ep=0x81000000/头与数据 CRC/名称含 G7615AV5）。
- MTD 访问：解析 `/proc/mtd` 找 `"u-boot"` 分区 → 打开 `/dev/mtdN`（`O_RDWR|O_SYNC`）→ `MEMGETINFO` 校验几何（3 MiB/128 KiB/2048 B）与 `MTD_WRITEABLE`（只读时提示 `insmod mtd-rw.ko i_want_a_brick=1`）→ 每块 `MEMGETBADBLOCK` + `MEMERASE` + 按 2 KiB 页 `write()` → `fsync` → 回读比对。
- 备份：先写 3 MiB 备份文件并回读比对、打印 SHA-256；再写 Flash。最终整片 3 MiB 回读与目标镜像（原镜像 + 双槽 + 新 env）逐字节比对，打印 `FLASH_VERIFIED_OK` 与 sha256。
- `--ip 192.168.<x>.1`：在 uImage payload 中找唯一的 `G7615IP\0` 16 字节记录（+8 为 IP），改写后重算 `ih_dcrc` 与 `ih_hcrc`。
- `--rollback/--uninstall <3m.bin>`：校验备份 3 MiB 且带 `133s` 签名 → 先写 `>= 0x1c0000` 的变化块，最后写 `0..0x1c0000`（Stage-1/2）→ 整片回读比对。
- `--sim-file <mtd1.bin>`：把同一套逻辑作用在普通文件上（用 `pwrite` 模拟擦写），用于离线测试。

## 9. 原厂分区还原后端（`g7615_spinand.c` / `g7615_httpd.c`）

- 白名单表 `g_g7615_factory_parts[]`（`target, file, offset, write_len`）：mtd1..mtd11 共 11 项（见 README 表）。
- 写窗口：`g7615_nand_factory_write_part(target, src, len, &res, &written, &file)`
  1. 目标必须存在于白名单且 `len == write_len`，否则 `-EINVAL`（HTTP `SIZE_OR_TARGET_INVALID`）。
  2. 目标范围必须完全位于 `[FENCE_MIN?, fmax]` 保护规则内（`.1` 的 `mtd1` 偏移 0 是白名单特例，但 Stage-2 保护由签名与长度精确 3 MiB 保证）；越界返回 `-EROFS`（HTTP `FENCE_BLOCKED`）。
  3. `mtd1` 额外要求 `src+0x10 == "133s"` 且 `src+0x20010 == "133s"`。
  4. arm 一次性 token（`G7615_FACTORY_ARM_TOKEN 0x41355646`）并设定 `min_page/max_page` 窗口 → 调 `g7615_nand_write_range_common(..., factory_unlock=true)` → 清除 token。
  5. 写过程：按块擦除（遇坏块跳过并标记，含尾块处理 tail erase）、按页写、逐页校验；fill `struct g7615_nand_write_res{written_bytes, blocks_erased, tail_erased, bad_skipped, bad_marked, pages_verified, elapsed_ms, offset, fail_off, err}`。
- 围栏接入点：`spifc_exec` 的 Layer3（`in_factory` 窗口判定）与 `g7615_nand_mark_bad/erase_block/program_page_fenced` 的 Layer2（`g7615_factory_page_allowed/block_allowed`）。
- 成功后 httpd 调用 `g7615_nand_parts_apply_preset("default", false)` 重置内存态布局（避免把刚还原的原厂数据误当成 Syzygy 布局）。
- httpd 侧：`GET /factory-parts`、`POST /factory-restore?target=&confirm=`；`/upload` 支持 raw `application/octet-stream` 与 multipart，返回 JSON（含 `sha256` 等），`confirm` 必须是 `upload_sha256` 前 8 位（不区分大小写）。
- `/dump` 增强：`target=mtdN` 命中白名单时按原文件名/原偏移/原大小返回；`factory-23m` 返回 23 MiB 锁定区（兼容 `factory-13m`）；`off=&len=` 上限 96 MiB（128 KiB 对齐）。

## 10. Web UI（`web/index.html`）

5 个页签：`状态` / `固件刷写` / `分区表` / `健康` / `还原原厂分区`。新页签逻辑：

- `ldFac()`（`GET /factory-parts`）填充分区表、单选下拉、导出下拉（`size ≤ 96 MiB`）。
- `facMatch()`：`<input type=file multiple>`，按 `basename` 精确匹配白名单文件名并校验 `file.size === part.size`，合格文件存入 `gFacFiles[target]`，逐行显示"待刷/大小不符/未知文件"。
- `facRestoreAll()`：顺序 `mtd2..mtd11` 再 `mtd1`；每项 `POST /upload`(raw) → 取 `sha256` 前 8 位 → `POST /factory-restore?target=&confirm=`；进度条 `#facBar`，出错即停。
- `facRestoreOne()`：单分区下拉 + 文件上传刷入；`mtd1` 需勾选确认框。

---

上游 Syzygy 的其余机制（SOBS v1.0 规范、G76P 配置池、bootctl、Web 素材管线）未改动，说明见上游仓库。


## 补充（2027-01-02）：以太网引擎初始化改为 ZWRT 主线 ZX279133 序列

- 真机调试发现：上游 ZX279132 派生的简化引擎初始化在 ZX279133 上 TX 可发、RX 恒 0。最终改为直接引入 ZWRT 主线头文件 `drivers/net/zx279133_zwrt_init.h`（`zx279133_tm_prepare` / `zx279133_np_prepare` / `zx279133_route_set`，配套 `board/zte/zx27913x/` 板级头），然后按 ZX279133 的 IDM 2048 项 BP0 环、24×64 KiB RX 描述符队列、4096 B RX 缓冲（数据 +0x100）与 TX 描述符格式收尾。
- CPU TX 描述符环位于 `TX_DESC_BASE + 0x8000`（`0x90008000`），而 IDM+0x04 寄存器写 `0x90000000`；两者不同，写错会导致 TX 静默丢弃。
- 打开 `CONFIG_LTO=y` 压缩体积（uImage 254,392 B，槽余量 7,752 B）。
- httpd 响应缓冲 `HTTPD_RESP_BUF_SZ` 由 8192 提到 16384：内嵌 gzip 页面 9958～9997 B，超过旧缓冲时响应会整段被跳过（`html_resp_len=0`），表现为网络全通但网页无响应。
