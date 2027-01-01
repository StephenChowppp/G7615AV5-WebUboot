# 验证记录（2027-01-02）

本文件记录构建、二进制审计与离线仿真测试的结果。**当前状态（2027-01-02 更新）：编译、离线仿真与真机验证全部通过 —— 真机刷入、按键进 Web Recovery、页面与接口实测见第 5、6 节；第 1～4 节为首次上机前的离线审计/仿真记录，其中镜像大小是当时的快照，最终数值以第 5 节和 `out/SHA256SUMS` 为准。**

## 1. 构建

| 项目 | 结果 |
|---|---|
| 工具链 | `aarch64-linux-gnu-gcc` 13.3.0（U-Boot、安装器）；host `gcc`（x86_64 仿真版） |
| 源码基线 | mainline U-Boot v2025.01 + `uboot-overlay/` |
| 构建方式 | `scripts/build-g7615av5.sh`（干净源码树从头构建，`JOBS=32`），返回码 0 |
| 编译告警/错误 | `warning:` 0 条，`error:` 0 条 |
| `u-boot.bin` | 253,272 B |
| uImage（未补齐） | 253,336 B（Data Size 253,272 B，64 B 头），距 256 KiB 槽余量 **8,808 B** |
| uImage（补齐 0xFF） | 262,144 B，`g7615av5-syzygy-m619-uimg.bin` |
| 安装器（ARM64 static） | 925,688 B，ELF 64-bit LSB executable, ARM aarch64, statically linked, stripped |

`mkimage -l` 输出（`out/g7615av5-syzygy-m619-uimg.bin`）：

```
Image Name:   G7615AV5-M6.19-OPEN
Created:      Sat Jan  2 00:47:36 2027
Image Type:   AArch64 U-Boot Standalone Program (uncompressed)
Data Size:    253272 Bytes = 247.34 KiB = 0.24 MiB
Load Address: 81000000
Entry Point:  81000000
```

uImage 内字符串审计（全部命中）：`G7615AV5-M6.19-OPEN`、`SOBS-1.0`、`ZTE ZXHN G7615AV5 (ZX279133)`、`zwrt-16m-216m`、`FENCED`、`factory-restore`、`G7615AV5 Web Recovery`。

最终成品校验（`out/SHA256SUMS`，`sha256sum -c` 全部 OK）：

```
a19347132104894de72115f3a624922ab84c98b41c5018a127cac86c2288b637  g7615av5-install-syzygy-uboot
1a2375cd05fa676304d3a85090c3783d7d2018ff7ef1f6740d18213f2b908aed  g7615av5-raw.bin
be6703722a3c6af77bac393a1af0a1e5a16b4075f6042d9ebe3b789566c00fff  g7615av5-syzygy-m619-uimg.bin
0f639212ed9df8b6c34c58c03787e2e3427b8f15991a961837d01c112d168d02  g7615av5-unpadded.uimg
```

## 2. 安装器离线仿真（`--sim-file`）

测试对象：实机备份 `D:\Downloads\G7615AV5_...\mtd1_u-boot.bin`（sha256 `863890c7…f307e0`，3,145,728 B，未改动的原厂 mtd1）。x86_64 仿真版由同一份 `installer/g7615av5-install-uboot.c` 编译（`-Wall -Wextra -Werror`，0 告警）。

完整日志：[`docs/logs/installer-sim-test.log`](logs/installer-sim-test.log)。9 组测试全部通过（日志中唯一 `FAIL` 行来自 TEST 8 故意破坏 env 的负向用例）：

| # | 场景 | 结果 |
|---|---|---|
| 1 | `--check`（只读审计） | `CHECK PASS`：Stage-1/2 两个 `133s` 签名 OK；Stage-2 数据止于 `0x1b5d7f`（距 Slot A 余 41,600 B）；Slot A/B 为全 0xFF；cfg 池 3 块全 0xFF；env CRC `0xea211bfb`，16 个变量；`ub_orig_bootcmd='zxboot'`；`bootcmd='run o; run ub_orig_bootcmd'`；输入文件 0 字节变化 |
| 2 | `--flash`（模拟刷写 + 备份） | 备份生成并回读校验；5 块写入+回读校验；整片 3 MiB 回读逐字节一致（目标 sha256 `a015a8a0…eaa10`）；`verify_mtd1.py` 全项 PASS：Stage-1/2、空隙、cfg 池未动；Slot A/B 均为合法 ARM64 uImage `G7615AV5-M6.19-OPEN` 且与参考文件逐字节相同；env CRC `0x261c0c25`，25 个变量键唯一，`m6_*`/`o`/`bootdelay=3`/`ub_orig_bootcmd=zxboot`/`bootcmd=run o; run ub_orig_bootcmd` 全部符合 |
| 3 | 对已刷镜像再次 `--check` | `CHECK PASS`，Slot A/B 识别为现有 uImage `G7615AV5-M6.19-OPEN`，目标镜像 sha 与当前一致（幂等） |
| 4 | `--rollback <备份>` | 只回写 5 个变化块（`0x1c0000/0x1e0000/0x220000/0x240000/0x280000`），`ROLLBACK_VERIFIED_OK`，与原始备份逐字节一致（sha256 回到 `863890c7…f307e0`） |
| 5 | `--ip 192.168.13.1 --flash` | uImage `G7615IP` 记录改为 `c0 a8 0d 01`，数据/头 CRC 重算后校验通过；两槽内容一致；env 不受影响 |
| 6 | 输入 env = ZTE 阶段 ZWRT env（`flash_staging/new_uboot_env.bin`，FIT 链 `…; zxboot`） | `ub_orig_bootcmd` 取整条 FIT 链；`bootcmd='run o; run ub_orig_bootcmd'`；env CRC `0x922f3931`，26 个变量 |
| 7 | 输入 env 块全 0xFF（空白 env） | `env @0x280000: blank 0xFF` → 生成含默认 `mtdparts`/MAC/ip 等种子变量 + `m6_*` 的 env；无 `ub_orig_bootcmd`，`bootcmd='run o'`；CRC `0xb02da5f0`，20 个变量 |
| 8 | 输入 env 被改坏 1 字节（CRC 不符） | 拒绝：`[FAIL] env @0x280000: env CRC32 mismatch (stored=0xea211bfb calc=0x0e8819ee)` → `REFUSED: mtd1 image failed validation (1 error(s))`，rc=1；输入文件未被修改；未创建备份 |
| 9 | 输入 env 为 ZWRT 双槽版 `ub_*` env（合成，含 `ub_orig_bootcmd`） | 取 `ub_orig_bootcmd`（剥离 `ub_boot` 循环）；旧 `ub_*` 变量保留但不再被 `bootcmd` 引用；`bootcmd='run o; run ub_orig_bootcmd'`；CRC `0x2ab31ef8`，23 个变量 |

## 3. Web UI 静态检查

`tools/check_web.py`（对 `web/index.html`）：

- 28,344 B；`id` 共 45 个，脚本引用的 38 个 ID 全部存在（`missing: []`）；
- 包含第 5 页签"还原原厂分区"以及 `facRestoreAll` / `facRestoreOne` / `/factory-parts` / `/factory-restore` / `/upload` 逻辑；
- 内联脚本括号配平（`{}` 241/241，`()` 486/486）。

## 4. 尚未验证 / 首次上机清单

- ❌ 未在真机刷入：U-Boot 外设初始化（GEPHY LAN2/3/4 链路、按键上电判定、串行 LED）、Web 页面与 `/factory-parts`、`/factory-restore` 的真实表现待实机确认。
- 首次上机建议顺序：
  1. 设备原厂/ZWRT root shell：`/tmp/g7615av5-install-syzygy-uboot check`，核对 Stage-2 末偏移、槽位、env CRC、`ub_orig_bootcmd` 是否符合预期。
  2. `--flash --reboot`，确认输出 5 个块 OK 与 `FLASH_VERIFIED_OK`。
  3. 重启后不按键能否回到原系统（`run ub_orig_bootcmd`）；断电按住 WPS/RESET 上电能否进入 `http://192.168.1.1`（接 LAN2/3/4）。
  4. 浏览器查看"还原原厂分区"页签能否列出 11 个分区；先备份（`/dump?target=...`）再考虑试点还原某一个小分区（如 mtd2/mtd3），最后再决定是否整机还原。
- 已知未决：LAN1 2.5G 口 U-Boot 不驱动；无 PSCI 时单核启动；`mtd11` 104 MiB 超出单次 `/dump` 96 MiB 上限。

## 5. 真机验证与以太网修复（2027-01-02 深夜）

真机（G7615AV5，ZWRT 25.12 / 内核 7.3.10，`mtd-rw-7.3.10.ko`）上通过安装器 `--flash --reboot` 共刷入多次，回读 3 MiB 校验一致。不按键自动进 ZWRT（SSH 正常）；按住无线键/指示灯键上电进 `G7615AV5 Web Recovery (httpd)`。夜间的三处问题与修复：

1. Stage-2 `bootm go wps` 把整条 argv 传入 → `lowlevel_init.S` 改取 `argv[argc-1]` 判模式（此前已修）。
2. U-Boot 内建以太网（GE LAN2/3/4）原为 ZX279132 派生驱动：能发（TX）但 RX 恒 0。改用 ZWRT 主线 ZX279133 初始化：引入 `drivers/net/zx279133_zwrt_init.h`（`zx279133_tm_prepare` / `zx279133_np_prepare` / `zx279133_route_set`）及 `board/zte/zx27913x/` 板级头，配套 ZX279133 的 IDM/BP0 环/24×64KiB RX 队列/TX 描述符写法。之后 RX 恢复（实测 `rx=413`）。TX 失败则因 CPU 发送描述符环实际位于 `TX_DESC_BASE + 0x8000`（`0x90008000`），修正后 ping 通。
3. httpd 响应缓冲 `HTTPD_RESP_BUF_SZ` 为 8192，而内嵌 gzip 页面 9958 B → 组装响应被跳过（`html_resp_len=0`），一个字节都不发。扩到 16384 后页面正常返回。

为控制尺寸在 `zte_g7615av5_defconfig` 开启 `CONFIG_LTO=y`：uImage 248192 B / 262144（余 13952 B）。

### 最终实测（PC 192.168.1.9 直连 LAN4 → 192.168.1.1）

- ping：3/3，TTL=64，<1 ms；ARP：`192.168.1.1 → 00:d0:d0:61:62:63`
- `GET /`：`HTTP/1.1 200 OK`、`Content-Encoding: gzip`、`Content-Length: 9958`，解压 23681 字符，`<title>Syzygy Open Boot (M6.19) — ZTE G7615AV5 (ZX279133) 零磨损不死 U-Boot</title>`
- `GET /status`：`SOBS-1.0`，`boot_mode:"wps"`、`recovery_reason:"wps_key"`、`keys:reset/wps/wlan up`、`wps_led:"ON"`、`active_slot:"A"`（FIT 7592680 B）、`cfg_good_blks:3`、`zero_boot_writes:true`
- 修复后计数：`http_reqs:24, arp:5, icmp:2, dhcp:1`（DHCP 未用独立客户端实测，计数显示收到并回复过 1 个请求）

### 最终 sha256（见 `out/SHA256SUMS`）

- `out/g7615av5-syzygy-m619-uimg.bin`：`ef622537ef1384ba9b43c756733436e3cf1d87080e9d38c6c185e1770736f6f1`（uImage 254,392 B，最终版）
- `out/g7615av5-install-syzygy-uboot`：`e1fe547481b2ae567a659d92b358073e7b48d9446299f94e69fcfd2ea24bccf7`
- 刷入后 mtd1 sha256：`7ef737547a7f17bef4b255982f06a37e610c95d790878730a0d777a9be9b0b98`（最终版）
- 注：第 5 节记录的是加入 Web 布局预设之前的中间版（uImage `942a4137…` / 安装器 `35a17aba…` / mtd1 `b9a929ce…`）；之后又做了两次 Web 预设调整（第 6 节），产物哈希以 `out/SHA256SUMS` 为准。
- 未在真机实测：Web"还原原厂分区"页签的上传/刷回流程（接口 `/factory-parts`、`/upload`、`/factory-restore` 本次未实际操作）；LAN1 2.5G 仍不驱动。


## 6. 布局预设调整（2027-01-02 收尾）

- Web 第 3 页签「标准预设分区表」新增 `zwrt-full-12m`（**Zwrt-Full 布局**）：kernel `0x01700000` 12 MiB + ubi `0x02300000` 220 MiB（到围栏尾 `0x0ff00000`）。
- 原「G7615AV5 默认布局 (kernel 16M + UBI 216M)」按钮改名「标准大内核布局 (kernel 16M + UBI 216M)」（预设 id 仍为 `zwrt-16m-216m`，内置默认表不变）。
- 按钮顺序调整为：Zwrt-Full 布局（12M 内核 + UBI 220M）→ 标准大内核布局（16M + 216M）→ OpenWrt 纯单 UBI → 恢复内置默认。
- `g7615_nand_parts_active_name()` 增加识别：kernel `0x01700000` 12 MiB + ubi `0x02300000` 时「来源」显示 `zwrt-full-12m`。
- 这两次调整基于同一份源码重编并再次 `--flash --reboot`（3 MiB 回读一致，自动回 ZWRT 正常）；真机点击新预设按钮的界面表现为用户侧确认，未另行抓包记录。
