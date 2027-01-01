# G7615AV5-WebUboot

ZTE ZXHN G7615AV5（ZX279133，VID=104，512 MiB DDR，256 MiB SPI-NAND）专用 **Syzygy U-Boot M6.19-OPEN / SOBS v1.0** 适配方案与预编译产物。

基于上游 [ASDguy9527/Syzygy](https://github.com/ASDguy9527/Syzygy)（M6.19-OPEN / SOBS v1.0），板级移植、分区围栏、Web Recovery 界面与"导入原厂分区一键刷回原厂"功能由本仓库维护者完成；移植时参考了同平台的 G7615A-WebUboot 端口。

> **验证状态（2027-01-02）**：已在 G7615AV5 真机（ZWRT 25.12 / 内核 7.3.10）上刷入并验证通过：安装器 `check` 与 `--flash --reboot` 多次成功（3 MiB 回读逐字节一致）；不按键自动直启 ZWRT（SSH 正常）；断电按住 无线键 / 指示灯键 上电进入 Web Recovery，`ping 192.168.1.1`、`GET /`（200 gzip 页面）与 `GET /status` 均正常；Web 页面 5 个页签可正常打开。安装器另在 x86_64 主机上以 `--sim-file` 对实机备份完成 9 组模拟测试（只读检查、模拟刷写+逐字节校验、二次检查、回滚、`--ip` 改写、FIT 链 env、空 env、损坏 env 拒绝、ZWRT `ub_*` env 升级），日志见 [`docs/logs/installer-sim-test.log`](docs/logs/installer-sim-test.log)；真机记录见 [`docs/VERIFICATION.md`](docs/VERIFICATION.md) 第 5～6 节。

## 特性

- **面板按键进 Web Recovery**：断电后按住 RESET / 无线 / 指示灯 任一键上电，进入 Syzygy U-Boot，浏览器打开 `http://192.168.1.1`（网线接 **LAN2 / LAN3 / LAN4**；LAN1 为 2.5G 口，U-Boot 阶段不驱动）。不按按键则按 `bootcmd` 正常启动。（代码与日志中沿用上游命名 reset / wlan / wps，`wps` 即面板上的指示灯键。）
- **不动原厂 Stage-1/Stage-2**：G7615AV5 原厂 Stage-2（U-Boot V3.0.5P1N2）为加密固件、无明文可打补丁的启动钩子，因此采用"仅写 mtd1 内 3 个保留块"的方案：Slot B → Slot A → Env。原厂 Stage-2 的 `bootcmd` 被 env 钩子转为 `run o; run ub_orig_bootcmd`，先尝试 Syzygy 双槽，失败再回落到原启动链（`ub_orig_bootcmd`）。
- **双槽不死 U-Boot**：Slot A `0x1c0000`（256 KiB）/ Slot B `0x220000`（256 KiB），Web 端 `/uboot-update` 可双槽同写。
- **Web Recovery 全套功能**：状态面板、固件刷写（FIT/uImage/UBI 组合）、分区表管理（含 Zwrt-Full 12M 内核 / 标准大内核 16M / 纯单 UBI 三种预设与自定义）、NAND 健康检查、**还原原厂分区**（第 5 个页签）。
- **还原原厂分区（新功能）**：在 Web 页面里直接选择原厂备份目录里的 `mtd1_u-boot.bin … mtd11_plugin_data.bin`（多选或单个），按文件名自动匹配、校验大小与签名后逐个刷回对应 NAND 分区；`mtd1` 额外校验 `0x10` / `0x20010` 两处 `133s` 签名并要求二次确认。
- **无 PSCI 单核兜底**：抓不到 EL3 PSCI 运行时（原厂 Stage-2 加密）时，自动按单核 EL2 启动并把 `maxcpus=1` 追加进 bootargs，状态页显示"单核 EL2 回退(无 PSCI)"。

## 界面截图（G7615AV5 实机 Web Recovery）

> 以下均为 G7615AV5 真机进入 Web Recovery 后抓取的 1600 px 全页截图，页面数据是设备实时返回的内容。

**1. 启动与状态**

![1. 启动与状态](docs/screenshots/web-1-status.png)

**2. 固件刷写 / U-Boot 升级**

![2. 固件刷写 / U-Boot 升级](docs/screenshots/web-2-firmware.png)

**3. 分区表与只读备份**（预设按钮顺序：Zwrt-Full 布局 12M 内核 + UBI 220M → 标准大内核布局 16M + 216M → OpenWrt 纯单 UBI）

![3. 分区表与只读备份](docs/screenshots/web-3-layout.png)

**4. NAND 健康体检**（点击「开始全片只读体检」后的结果）

![4. NAND 健康体检](docs/screenshots/web-4-nand-health.png)

**5. 还原原厂分区（回原厂）**（导入原厂 `mtd1_u-boot.bin … mtd11_plugin_data.bin` 直接刷回）

![5. 还原原厂分区](docs/screenshots/web-5-factory-restore.png)

## 硬件与分区表（实机备份核对）

| MTD | 名称 | 偏移 | 大小 | 说明 |
|---|---|---|---|---|
| mtd1 | u-boot | `0x0000000` | 3 MiB | Stage-1 + Stage-2 + env + 双槽 + G76P 配置池 |
| mtd2 | others | `0x0300000` | 2 MiB | 原厂数据 |
| mtd3 | parameter tags | `0x0500000` | 2 MiB | 区域参数（含设备标识，丢失会变砖/丢 MAC，务必备份） |
| mtd4 | wlan | `0x0700000` | 2 MiB | 无线校准 |
| mtd5 | usercfg | `0x0900000` | 8 MiB | 用户配置 |
| mtd6 | preplugin | `0x1100000` | 6 MiB | 预置插件 |
| mtd7 | kernel1 | `0x1700000` | 48 MiB | 固件刷写后归 Syzygy OS 池使用 |
| mtd8 | kernel2 | `0x4700000` | 48 MiB | 同上 |
| mtd9 | framework | `0x7700000` | 16 MiB | 同上 |
| mtd10 | framework1 | `0x8700000` | 16 MiB | 同上 |
| mtd11 | plugin_data | `0x9700000` | 104 MiB | 同上 |
| mtd12/13 | rootfs1/rootfs2 | — | — | kernel1/kernel2 的别名，不在原厂还原白名单内 |

**mtd1（3 MiB）内部结构**

| 区间 | 用途 |
|---|---|
| `0x000000..0x020000` | 原厂 Stage-1（不动） |
| `0x020000..0x1c0000` | 原厂 Stage-2（V3.0.5P1N2，加密；已用到 `0x1b5d7f`，**永不写入**） |
| `0x1c0000..0x200000` | **Syzygy Slot A**（256 KiB，2 块） |
| `0x200000..0x220000` | 空隙（保持 0xFF） |
| `0x220000..0x260000` | **Syzygy Slot B**（256 KiB，2 块） |
| `0x260000..0x280000` | 空隙（保持 0xFF） |
| `0x280000..0x2a0000` | 原厂 env（128 KiB，ZTE 格式：LE CRC32 + NUL 分隔 `key=value`） |
| `0x2a0000..0x300000` | G76P 零磨损配置池（Blk 21..23） |

**Syzygy 运行区（布局示例：标准大内核布局 `zwrt-16m-216m`）**

- 不可变围栏 `FENCE_MIN = 0x1700000`（23 MiB，保护 u-boot/others/parameter tags/wlan/usercfg/preplugin）。
- 尾部 1 MiB（`0xff00000..0x10000000`）为 NAND BBT 保留区（LOCKED）。
- kernel `0x1700000` 16 MiB → rootfs(UBI) `0x2700000` 216 MiB（到 `0xff00000`）。

Web 第 3 页签「标准预设分区表」按顺序提供 3 个预设：**Zwrt-Full 布局**（`zwrt-full-12m`，kernel `0x1700000` 12 MiB + ubi `0x2300000` 220 MiB）、**标准大内核布局**（`zwrt-16m-216m`，kernel 16 MiB + ubi 216 MiB）、**OpenWrt 纯单 UBI**（`openwrt-single-ubi`，单一 ubi 从 23 MiB 到 `0xff00000`）；也可用 `/part-table?preset=<id>&save=1` 接口或 U-Boot 命令行 `g7615nand part-preset <preset> [save]` 切换（另兼容 `default|reset`、`prod-single-104`、`openwrt-nand-ubi|zwrt-full`、`unified-242m|openwrt-16m-226m|unified-16m` 等别名）。

## 软件包内容

| 路径 | 说明 |
|---|---|
| `out/g7615av5-syzygy-m619-uimg.bin` | 预编译 uImage（补 0xFF 到 256 KiB 槽，uImage 本体 254,392 B，余量 7,752 B），AArch64 standalone，加载/入口 `0x81000000`，名称 `G7615AV5-M6.19-OPEN`，内含 gzip Web UI（`CONFIG_LTO=y` 编译） |
| `out/g7615av5-install-syzygy-uboot` | 静态 ARM64（glibc static，`aarch64-linux-gnu-gcc -static -Os`）一键安装器，内嵌上述 256 KiB uImage |
| `out/g7615av5-raw.bin` / `out/g7615av5-unpadded.uimg` | `u-boot.bin` 原始镜像（254,328 B）与未补齐 uImage |
| `out/SHA256SUMS` | 上述成品校验和 |
| `installer/g7615av5-install-uboot.c` | 安装器源码 |
| `installer/build-installer-g7615av5.sh` | 安装器打包脚本（嵌入 uImage → `g7615av5_embedded.h` → 静态编译 → strip） |
| `scripts/build-g7615av5.sh` | 一键构建脚本：mainline U-Boot v2025.01 + 补丁 + overlay → `u-boot.bin` → uImage → 安装器 |
| `scripts/gen_web_gz.py` | `web/index.html` → 确定性 gzip -9 C 头文件 |
| `web/index.html` | Web Recovery 单页（5 个页签，含"还原原厂分区"） |
| `uboot-overlay/` | 板级适配源码：`board/zte/zx279133_g7615av5/`、`arch/arm/dts/zx279133-g7615av5.dts`、`configs/zte_g7615av5_defconfig`、`drivers/net/zte_zx279132_eth.c`、`drivers/net/zx279133_zwrt_init.h` 与 `board/zte/zx27913x/`（ZXWRT 主线 ZX279133 引擎初始化头）、`drivers/serial/serial_zte_zx279132.c`、接入补丁 `patches/0001-zte-zx279133-g7615av5-kconfig-makefile.patch` |
| `tools/syzygy-bootctl` | Linux 侧读取 `/chosen/syzygy,*` 的辅助脚本（上游原样） |
| `docs/DESIGN.md` | 移植设计：按键、LED、以太网、启动链、分区围栏、原厂还原后端 |
| `docs/BUILD.md` | 构建与复现步骤 |
| `docs/VERIFICATION.md` | 编译/模拟验证记录与结果 |
| `docs/logs/` | 模拟测试日志、`mkimage -l` 输出 |
| `docs/screenshots/` | Web Recovery 5 个页签的 G7615AV5 真机截图（见「界面截图」一节） |
| `LICENSE` | 上游 Syzygy 的 `MITNC-1.0` 许可证 |

## 快速使用

### 1. 首次刷入（设备 root shell，原厂系统或 ZWRT 均可）

把 `out/g7615av5-install-syzygy-uboot` 传到设备 `/tmp/`（`scp`/`wget`/`tftp`/U 盘均可）：

```sh
chmod +x /tmp/g7615av5-install-syzygy-uboot

# 1) 只读检查（0 字节写入）：校验 mtd1 结构、槽位、env CRC、内嵌 uImage，并打印改动摘要
/tmp/g7615av5-install-syzygy-uboot check

# 2) 一键备份 + 刷入 + 3 MiB 回读逐字节校验 + 重启进入 Syzygy
/tmp/g7615av5-install-syzygy-uboot --flash --reboot

# 3) 后悔了：用安装器自动生成的 3 MiB 备份整片还原 mtd1
/tmp/g7615av5-install-syzygy-uboot --rollback /tmp/mtd1-g7615av5-stock-backup.bin
```

说明：

- **不需要** `--ip`（默认恢复 IP 就是 `192.168.1.1`，与设备原厂地址一致）；如需别段地址可用 `--ip 192.168.<0..254>.1`，安装器会改写 uImage 内嵌的 `G7615IP` 记录并重算 uImage 数据/头 CRC32。
- `mtd1` 若为只读，安装器会提示先加载 `mtd-rw`（`insmod /tmp/mtd-rw.ko i_want_a_brick=1`）。
- 写入顺序（掉电安全）：**Slot B 两块(`0x220000`, `0x240000`) → Slot A 两块(`0x1c0000`, `0x1e0000`) → Env(`0x280000`)**；每块擦除+写入后立即回读校验 128 KiB；最后整片 3 MiB 回读与目标镜像逐字节比对，输出 `FLASH_VERIFIED_OK`。
- 备份默认 `/tmp/mtd1-g7615av5-stock-backup.bin`（`--backup <path>` 可改），写后即刻回读+打印 SHA-256。**请把该备份转存到电脑**；即使丢失，也可用原厂备份 `mtd1_u-boot.bin` 在 Web 的"还原原厂分区"页签刷回。
- 升级已有 Syzygy/ZWRT 环境：重复执行 `--flash` 即可（幂等），env 里的 `ub_orig_bootcmd` 会保留最初的回落链，不会被二次包装。

| 参数 | 说明 |
|---|---|
| `check` / `--check` / `--dry-run` | 只读审计（默认模式） |
| `--flash` | 备份并刷写 Slot B → Slot A → Env，再整片回读校验 |
| `--reboot` | 校验通过后 `reboot(RB_AUTOBOOT)` |
| `--backup <path>` | 备份路径，默认 `/tmp/mtd1-g7615av5-stock-backup.bin` |
| `--ip 192.168.<0..254>.1` | 改写 uImage 内嵌恢复 IP |
| `--uimg <file>` | 用外部 256 KiB uImage 替代内嵌版本（会重新校验） |
| `--rollback <3m.bin>` / `--uninstall [3m.bin]` | 用 3 MiB mtd1 备份整片还原（先写 `>= 0x1c0000`，最后写 Stage-1/2），并回读校验 |
| `--sim-file <mtd1.bin>` | 对普通文件做离线仿真（不碰 MTD，用于测试） |

### 2. 进入 Web Recovery

1. 断电，按住 **无线** / **指示灯** 面板键或 **RESET** 针孔键。
2. 上电并保持按住约 15–30 秒后松手。原厂 Stage-2 在 `bootdelay=3` 倒计时后执行 `run o` → 读 Slot A → `go 81000000 wps` 进入 Syzygy；按键在 `board_late_init` 阶段（GPIO 已复用为输入后）做 25 ms 去抖判定，任一键按下即进入 httpd 并点亮 指示灯（16 位串行 LED 第 1 位，代码中沿用 `wps` 命名）。
3. 电脑网线接 **LAN2/LAN3/LAN4**，网卡 DHCP（或静态 `192.168.1.x`），访问 **http://192.168.1.1**。

不按按键：`bootcmd = run o; run ub_orig_bootcmd` —— Syzygy 依次尝试 Slot A、Slot B 中的 U-Boot 接管；若都无效，回到 `ub_orig_bootcmd`（原厂 `zxboot`，或你之前 ZWRT/FIT 启动链）。

### 3. Web 界面

| 页签 | 功能 |
|---|---|
| 状态 | 版本、板型、布局、PSCI（`psci_ready`，本机为单核 EL2 回退）、NAND 健康、槽位、按键状态等 |
| 固件刷写 | 上传固件（FIT/UBI/uImage 组合）、写 kernel/rootfs、写 U-Boot 双槽 |
| 分区表 | 查看/应用预设布局、备份关键区域（`factory-23m` 23 MiB 原厂只读区、`mtd1-uboot`、`mtd3-paramtag`、`m6-slot`、`syzygy-cfg`）、按原厂文件名精确下载任一白名单分区 |
| 健康 | NAND 坏块/ECC/扫描 |
| 还原原厂分区 | 导入原厂备份文件刷回对应分区（见下） |

常用接口：`GET /`、`GET /status`、`GET /flash`、`POST /upload`（multipart 或 raw，最大 192 MiB）、`POST /flash`、`POST /flash-combo`、`POST /flash-write`、`POST /uboot-update`、`POST /part-table`、`POST /boot-ctrl`、`POST /reboot`、`GET /dump`、`GET /factory-parts`、`POST /factory-restore`、`GET /nand-health`。

### 4. 还原原厂分区（Web 端导入刷入）

"还原原厂分区"页签（`#s4`）操作：

1. 打开页面自动读取 `GET /factory-parts`，列出白名单分区、原厂文件名、偏移、大小。
2. **批量还原**：点"选择原厂备份文件"，一次多选 `mtd1_u-boot.bin` ~ `mtd11_plugin_data.bin`（文件名须与下表一致，大小须精确相等）；页面逐个文件做匹配与校验并显示状态，然后按 `mtd2 → … → mtd11 → mtd1` 顺序自动执行：`POST /upload`（原始字节流）→ 取返回的 `sha256` 前 8 位 → `POST /factory-restore?target=mtdN&confirm=<前8位>`；进度条逐项推进，任何一步失败即停止并显示错误。
3. **单分区还原**：下拉选 `mtdN`，选择对应文件，上传刷入；`mtd1` 需要额外勾选确认。
4. 刷完重启即回到原厂分区数据。

后端白名单（`g_g7615_factory_parts[]`，文件名/偏移/长度必须精确匹配，越界直接 `FENCE_BLOCKED`）：

| target | 文件 | 偏移 | 长度 |
|---|---|---|---|
| mtd1 | `mtd1_u-boot.bin` | `0x0000000` | 3 MiB（`0x300000`；额外校验 `+0x10` 与 `+0x20010` 均为 `133s`） |
| mtd2 | `mtd2_others.bin` | `0x0300000` | 2 MiB |
| mtd3 | `mtd3_parameter_tags.bin` | `0x0500000` | 2 MiB |
| mtd4 | `mtd4_wlan.bin` | `0x0700000` | 2 MiB |
| mtd5 | `mtd5_usercfg.bin` | `0x0900000` | 8 MiB |
| mtd6 | `mtd6_preplugin.bin` | `0x1100000` | 6 MiB |
| mtd7 | `mtd7_kernel1.bin` | `0x1700000` | 48 MiB |
| mtd8 | `mtd8_kernel2.bin` | `0x4700000` | 48 MiB |
| mtd9 | `mtd9_framework.bin` | `0x7700000` | 16 MiB |
| mtd10 | `mtd10_framework1.bin` | `0x8700000` | 16 MiB |
| mtd11 | `mtd11_plugin_data.bin` | `0x9700000` | 104 MiB |
| — | （mtd12/mtd13 为 kernel1/2 别名，不在白名单） | | |

实现要点（详见 `docs/DESIGN.md`）：刷写走独立的一次性"原厂写窗口"（`G7615_FACTORY_ARM_TOKEN`，每次 `factory-restore` 重新 arm 并在结束后清除），只允许窗口内的页/块被擦写；擦除前跳过坏块并标记新坏块、带尾块处理；写入后逐页校验并返回 `blocks_erased/tail_erased/bad_skipped/bad_marked/pages_verified/ms/sha256`。误写/错误数据不会污染当前 Syzygy 布局判断：成功后内存态分区表回落到默认。

接口细节：

- `GET /factory-parts` → `{ok, board, fence_min, fence_max, guard, max_upload, parts:[{target,file,offset,size,order}]}`
- `POST /factory-restore?target=mtdN&confirm=<upload sha256 前 8 位>`（需先 `POST /upload` 同一文件）→ 成功 `{ok:true,target,file,offset,write_len,written,upload_size,blocks_erased,tail_erased,bad_skipped,bad_marked,pages_verified,ms,sha256}`；失败 `{ok:false,error:"FENCE_BLOCKED|SIZE_OR_TARGET_INVALID|flash_failed",...}`
- `GET /dump?target=mtdN`：按原厂文件名/偏移/大小原样导出任一白名单分区；`GET /dump?target=factory-23m` 导出 23 MiB 原厂只读区（`g7615av5-factory-locked-23m.bin`，兼容旧名 `factory-13m`）；`off=&len=` 原始导出上限 96 MiB（128 KiB 对齐）。
- 注意：`mtd11_plugin_data.bin` 为 104 MiB，超过 `/dump` 单次 96 MiB 上限（设备端不能一次导出），但不影响 Web 端上传/还原（上传上限 192 MiB）。

## 从源码构建

```bash
# 依赖：aarch64-linux-gnu-gcc、host gcc、bison/flex、python3、patch、dtc、u-boot-tools
./scripts/build-g7615av5.sh
# 产物：out/g7615av5-syzygy-m619-uimg.bin、out/g7615av5-install-syzygy-uboot（以及 raw/unpadded 与日期副本）
```

可用环境变量：`UBOOT_SRC=<本地干净的 U-Boot v2025.01 源码目录>`（不设则 `git clone` 上游 tag v2025.01）、`BUILD_ROOT=<中间目录>`、`OUT_DIR=<产物目录>`、`CROSS_COMPILE=aarch64-linux-gnu-`、`DTC=<host dtc>`、`JOBS=16`、`INSTALLER_USE_ZIG=1`（可选 musl 静态）。详细步骤与手动复现见 [`docs/BUILD.md`](docs/BUILD.md)。

## 预编译文件校验（`out/SHA256SUMS`）

```text
e1fe547481b2ae567a659d92b358073e7b48d9446299f94e69fcfd2ea24bccf7  g7615av5-install-syzygy-uboot   (925,688 B)
5e382a34470304bf995b39debe473c68b8b80667852f230d593f15b11e47e385  g7615av5-raw.bin                (254,328 B)
ef622537ef1384ba9b43c756733436e3cf1d87080e9d38c6c185e1770736f6f1  g7615av5-syzygy-m619-uimg.bin   (262,144 B)
cd0adea58b48add90140093d2ae63e82fc19932e2e987b92d080eb2e8a581381  g7615av5-unpadded.uimg          (254,392 B)
```

## 已知限制

- **LAN1 2.5G 口在 U-Boot 阶段不可用**：U-Boot 只初始化 ZX279133 内置 GEPHY（LAN2/3/4），LAN1（RTL8226B via ZX279201A）仅在进入 Linux 后由内核驱动；恢复/刷机请接 LAN2/3/4。
- **单核启动兜底**：无 PSCI 可用时（本机原厂 Stage-2 加密，抓不到 EL3 PSCI 运行时），U-Boot 以单核 EL2 方式起 Linux 并把 `maxcpus=1` 追加到 bootargs。`/status` 的 `psci_ready` 为 `false` 属预期。
- `mtd11` 104 MiB 无法通过 `/dump` 一次性导出（96 MiB 上限）；原厂该分区的完好副本可用原厂备份文件直接上传还原。
- 刷写前请先跑安装器 `check`（0 字节写入）。本仓库的“原厂还原”写入是真实的 NAND 擦写，请确认选对文件（文件名+大小会校验，但内容由用户负责）。
- Web「还原原厂分区」页签的上传/刷回流程尚未在真机实操（页面与接口已就绪，建议先备份并用小分区试写）；DHCP 由 httpd 内置服务提供（计数显示有收到并回复请求），本次页面验证用的是 PC 静态 `192.168.1.9`。

## 致谢

- **上游项目**：[ASDguy9527/Syzygy](https://github.com/ASDguy9527/Syzygy) —— Syzygy Open Boot (SOBS v1.0) / M6.19-OPEN 的原始开发方与规范作者；`LICENSE` 沿用上游 `MITNC-1.0`。
- **同平台移植参考**：G7615A-WebUboot（板级 profile 写法、安装器参考、Web UI 风格）。
- 本仓库的 G7615AV5 板级移植、ZX279133 外设适配（pinctrl/MDIO0/GEPHY/串行 LED）、共享分区围栏、原厂分区还原后端与 Web 页签、安装器与文档由仓库维护者完成。

## 更新记录（2027-01-02 实机验证）

- 实机验证完成（详见 `docs/VERIFICATION.md` 第 5～6 节）：安装器多次刷入均 3 MiB 回读一致；不按键自动进 ZWRT；按住无线键/指示灯键上电进 Web Recovery；`ping`、`GET /`（200、gzip）、`GET /status` 正常。
- 以太网改为 ZWRT 主线 ZX279133 初始化（新增 `uboot-overlay/drivers/net/zx279133_zwrt_init.h` 与 `uboot-overlay/board/zte/zx27913x/`：`zx279133_tm_prepare` / `np_prepare` / `route_set`），CPU TX 描述符环改到 `TX_DESC_BASE+0x8000`；`CONFIG_LTO=y` 控制体积。
- 修复 httpd 响应缓冲 8192 < 内嵌 gzip 页面 9958 导致网页无响应的问题（`HTTPD_RESP_BUF_SZ` → 16384）。
- Web 第 3 页新增 `zwrt-full-12m`（Zwrt-Full 布局：12M 内核 + UBI 220M）预设；原「G7615AV5 默认布局」改名「标准大内核布局」，按钮顺序为 Zwrt-Full → 标准大内核 → 纯单 UBI。
- 面板按键为 RESET / 无线 / 指示灯（代码与日志中沿用上游 `wps` 命名），无 WPS 键。
- 最终产物：uImage `ef622537ef1384ba9b43c756733436e3cf1d87080e9d38c6c185e1770736f6f1`（254,392 B），安装器 `e1fe547481b2ae567a659d92b358073e7b48d9446299f94e69fcfd2ea24bccf7`。
