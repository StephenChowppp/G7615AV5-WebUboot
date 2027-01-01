# 构建说明

在 Linux（Ubuntu 22.04/24.04 及同类发行版）上从 mainline U-Boot v2025.01 复现 G7615AV5 版 Syzygy M6.19-OPEN uImage 与静态 ARM64 安装器。

## 1. 依赖

```bash
sudo apt-get update
sudo apt-get install -y build-essential gcc-aarch64-linux-gnu device-tree-compiler \
    bison flex python3 patch git u-boot-tools xxd file
```

- `aarch64-linux-gnu-gcc`：编译 U-Boot 与安装器（`-static` 需要 `libc6-dev-arm64-cross`，由 gcc-aarch64-linux-gnu 带入）。
- `gcc`（host）：仅用于编译 x86_64 仿真版安装器做离线测试。
- 可选：`pip install ziglang` 并设 `INSTALLER_USE_ZIG=1` 可改用 musl 静态。

## 2. 一键构建

```bash
# 方式 A：联网自动 clone mainline v2025.01
./scripts/build-g7615av5.sh

# 方式 B：离线，用本地已有的干净 U-Boot v2025.01 源码树
UBOOT_SRC=/path/to/u-boot-2025.01 BUILD_ROOT=/tmp/g7615av5-build OUT_DIR=out \
  JOBS=16 ./scripts/build-g7615av5.sh
```

脚本步骤：

1. 准备干净的 mainline U-Boot v2025.01 源码树（`git clone --branch v2025.01` 或复制 `UBOOT_SRC`；若 `UBOOT_SRC` 是 git 仓库且带 `v2025.01` tag 则 clone 后 checkout）。
2. `patch -p1 < uboot-overlay/patches/0001-zte-zx279133-g7615av5-kconfig-makefile.patch`，再把 `uboot-overlay/{arch,board,configs,drivers,include}` 覆盖进源码树。
3. `python3 scripts/gen_web_gz.py web/index.html board/zte/zx279133_g7615av5/g7615_web_gz.h`（确定性 gzip -9）。
4. `make zte_g7615av5_defconfig` + `make -j$JOBS u-boot.bin` → `out/g7615av5-raw.bin` → `mkimage -A arm64 -O u-boot -T standalone -C none -a 0x81000000 -e 0x81000000 -n 'G7615AV5-M6.19-OPEN'` → 检查 `<= 262144` B → 用 0xFF 补齐到 262,144 B（`out/g7615av5-syzygy-m619-uimg.bin`）。
5. `installer/build-installer-g7615av5.sh <uimg-256k.bin> out/g7615av5-install-syzygy-uboot`：生成 `g7615av5_embedded.h`（`g_g7615av5_uimg[]` / `g_g7615av5_uimg_len`），`aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -Werror` 编译并 strip；同时写出带日期的副本与 `out/SHA256SUMS`。

环境变量：`UBOOT_SRC`、`UBOOT_REPO`、`BUILD_ROOT`（默认 `./build`，内含 `u-boot-src` 与 `u-boot-out`）、`OUT_DIR`（默认 `./out`）、`CROSS_COMPILE`（默认 `aarch64-linux-gnu-`）、`DTC`、`JOBS`、`STAMP`、`INSTALLER_USE_ZIG`。

## 3. 手动复现（不经过脚本）

```bash
git clone --depth 1 --branch v2025.01 https://github.com/u-boot/u-boot.git u-boot-2025.01
cd u-boot-2025.01
patch -p1 < ../uboot-overlay/patches/0001-zte-zx279133-g7615av5-kconfig-makefile.patch
cp -a ../uboot-overlay/arch/. arch/
cp -a ../uboot-overlay/board/. board/
cp -a ../uboot-overlay/configs/. configs/
cp -a ../uboot-overlay/drivers/. drivers/
cp -a ../uboot-overlay/include/. include/
python3 ../scripts/gen_web_gz.py ../web/index.html board/zte/zx279133_g7615av5/g7615_web_gz.h
make O=../bld ARCH=arm CROSS_COMPILE=aarch64-linux-gnu- zte_g7615av5_defconfig
make O=../bld ARCH=arm CROSS_COMPILE=aarch64-linux-gnu- -j16 u-boot.bin
../bld/tools/mkimage -A arm64 -O u-boot -T standalone -C none -a 0x81000000 -e 0x81000000 \
    -n 'G7615AV5-M6.19-OPEN' -d ../bld/u-boot.bin ../out/g7615av5-unpadded.uimg
dd if=/dev/zero bs=262144 count=1 | tr '\0' '\377' > ../out/g7615av5-syzygy-m619-uimg.bin
dd if=../out/g7615av5-unpadded.uimg of=../out/g7615av5-syzygy-m619-uimg.bin conv=notrunc
../installer/build-installer-g7615av5.sh ../out/g7615av5-syzygy-m619-uimg.bin ../out/g7615av5-install-syzygy-uboot
```

## 4. 离线仿真测试（不需要设备）

```bash
# 1) 编译 x86_64 仿真版安装器（与 ARM64 版同一份源码）
python3 - out/g7615av5-syzygy-m619-uimg.bin /tmp/g7615av5_embedded.h <<'PY'
import sys, pathlib
d = pathlib.Path(sys.argv[1]).read_bytes()
with open(sys.argv[2], 'w') as f:
    f.write("#include <stddef.h>\n#include <stdint.h>\n")
    f.write(f"static const size_t g_g7615av5_uimg_len = {len(d)}U;\n")
    f.write("static const uint8_t g_g7615av5_uimg[] = {\n")
    for i in range(0, len(d), 32):
        f.write("  " + ",".join(f"0x{b:02x}" for b in d[i:i+32]) + ",\n")
    f.write("};\n")
PY
gcc -O2 -Wall -Wextra -Werror -I/tmp -o /tmp/inst-x86 installer/g7615av5-install-uboot.c

# 2) 用实机备份的 mtd1_u-boot.bin 做仿真
cp mtd1_u-boot.bin /tmp/mtd1_test.bin
/tmp/inst-x86 --sim-file /tmp/mtd1_test.bin --check
/tmp/inst-x86 --sim-file /tmp/mtd1_test.bin --flash --backup /tmp/mtd1_backup.bin
/tmp/inst-x86 --sim-file /tmp/mtd1_test.bin --rollback /tmp/mtd1_backup.bin
```

`--sim-file` 模式与真机路径共用同一套解析、env 生成、块写与整片回读比对逻辑，区别只在于用 `pwrite` 代替 `MEMERASE`/页写 MTD。结构校验脚本见 `tools/verify_mtd1.py`（`python3 tools/verify_mtd1.py flash <orig.bin> <new.bin> [uimg.bin]`）。

## 5. 已知构建注意点

- uImage 内嵌 `mkimage` 生成时间戳，重复构建的 uImage 哈希会变化；数据尺寸/余量不变。
- 内嵌 Web UI 使用 gzip -9 定长输出，改 `web/index.html` 后重新执行构建即可（`gen_web_gz.py` 同时输出压缩前后大小）。
- 若换用更新的 GCC 且开启 `-Werror`，安装器源码对格式化截断等告警敏感（`kvbuf[2048]` 已按最大 env 变量长度预留）。
- `u-boot.bin` 大小约 254,328 B；uImage 254,392 B，距 256 KiB 槽上限余 7,752 B（`configs/zte_g7615av5_defconfig` 已开启 `CONFIG_LTO=y`）。若明显增长导致超限，先检查是否误开了未使用的驱动/命令。
