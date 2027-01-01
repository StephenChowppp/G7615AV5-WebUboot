/*
 * g7615av5-install-uboot.c — One-Command Syzygy Web U-Boot Installer for
 * ZTE ZXHN G7615AV5 (ZX279133, VID=104, stock Stage-2 V3.0.5P1N2).
 *
 * Usage inside the device's root shell (stock ZTE Linux or ZWRT):
 *   # 1. Read-only audit & dry-run (0 bytes written to Flash):
 *   /tmp/g7615av5-install-syzygy-uboot --ip 192.168.1.1
 *
 *   # 2. One-command backup + flash + full 3 MiB verification (+ optional --reboot):
 *   /tmp/g7615av5-install-syzygy-uboot --ip 192.168.1.1 --flash --reboot
 *
 *   # 3. Rollback to the backup created above (restores the whole 3 MiB mtd1):
 *   /tmp/g7615av5-install-syzygy-uboot --rollback /tmp/mtd1-g7615av5-stock-backup.bin
 *
 * Safety architecture:
 *   - Never touches Stage-1/Stage-2 (the stock G7615AV5 Stage-2 is encrypted and
 *     has no plaintext patchable hook).  Only 3 blocks of mtd1 are ever written:
 *       Slot B  0x220000..0x260000 (256 KiB, 2 blocks)
 *       Slot A  0x1c0000..0x200000 (256 KiB, 2 blocks)
 *       Env     0x280000..0x2a0000 (128 KiB, 1 block)
 *     Written in the power-fail-safe order Slot B -> Slot A -> Env.
 *   - Validates the 3 MiB mtd1 image before flashing: Stage-1 '133s' @+0x10,
 *     Stage-2 '133s' @+0x20010, Stage-2 end below Slot A (0x1c0000), valid or
 *     blank env block CRC32, slots either virgin 0xFF or valid ARM64 uImage.
 *   - Preserves every existing env var; updates bootdelay=3 and installs the
 *     cli_simple dual-slot hook:
 *       bootcmd=run o; run ub_orig_bootcmd
 *       o=run m6_a; run m6_b          (Slot A first, then Slot B)
 *       m6_go=dcache flush; icache flush; bootm go wps; go 81000000 wps
 *     `ub_orig_bootcmd` keeps the device's previous boot chain (stock `zxboot`,
 *     or a ZTE/ZWRT FIT chain, or ZWRT's own `ub_orig_bootcmd` when upgrading
 *     over the earlier ZWRT U-Boot) so the stock Stage-2 falls back to it if
 *     both Syzygy slots are unreadable.
 *   - Automatically saves & SHA-256 verifies the full 3 MiB mtd1 backup first.
 *   - Full 3 MiB readback byte-for-byte comparison against the precomputed image.
 *   - Also works on a plain file (--sim-file <mtd1.bin>) for offline testing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mtd/mtd-user.h>

#include "g7615av5_embedded.h"

#define MTD1_EXPECT_SIZE      0x00300000U /* 3 MiB */
#define MTD_ERASE_SIZE        0x00020000U /* 128 KiB */
#define MTD_WRITE_SIZE        0x00000800U /* 2048 B */
#define MTD1_NUM_BLOCKS       24U

#define OFF_S1_MAGIC          0x00000010U
#define OFF_S2_HDR            0x00020000U
#define OFF_S2_MAGIC          0x00020010U
#define OFF_SLOT_A            0x001c0000U
#define OFF_SLOT_B            0x00220000U
#define OFF_ENV               0x00280000U
#define SLOT_SPAN             0x00040000U /* 256 KiB */
#define ENV_SPAN              0x00020000U /* 128 KiB */
#define OFF_CFG_POOL          0x002a0000U
#define CFG_POOL_SPAN         0x00060000U /* Blk 21..23 */

#define DEFAULT_BACKUP        "/tmp/mtd1-g7615av5-stock-backup.bin"
#define UIMG_MAGIC            0x27051956U
#define UIMG_LOAD_ADDR        0x81000000U

/* ==================== Small helpers ==================== */
static bool buf_is_all_ff(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if (buf[i] != 0xff)
			return false;
	return true;
}

static inline uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t crc32_ieee(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320U & (uint32_t)-(int32_t)(crc & 1U));
	}
	return ~crc;
}

/* Compact SHA-256 (for backup/flash fingerprints) */
struct sha256_ctx { uint32_t h[8]; uint64_t bits; uint8_t buf[64]; size_t n; };

static inline uint32_t ror32(uint32_t x, unsigned int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(struct sha256_ctx *c, const uint8_t d[64])
{
	static const uint32_t K[64] = {
		0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
		0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
		0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
		0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
		0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
		0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
		0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
		0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
	};
	uint32_t w[64], a, b, cc, dd, e, f, g, h;

	for (int i = 0; i < 16; i++)
		w[i] = rd_be32(d + i * 4);
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->h[0]; b = c->h[1]; cc = c->h[2]; dd = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + S1 + ch + K[i] + w[i];
		uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = dd + t1; dd = cc; cc = b; b = a; a = t1 + t2;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += dd;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_buf(const uint8_t *buf, size_t len, char hex_out[65])
{
	static const char hx[] = "0123456789abcdef";
	struct sha256_ctx c;
	uint8_t tail[128];
	size_t rem, pad;

	c.h[0] = 0x6a09e667; c.h[1] = 0xbb67ae85; c.h[2] = 0x3c6ef372; c.h[3] = 0xa54ff53a;
	c.h[4] = 0x510e527f; c.h[5] = 0x9b05688c; c.h[6] = 0x1f83d9ab; c.h[7] = 0x5be0cd19;
	c.bits = (uint64_t)len * 8U;
	size_t off = 0;
	while (len - off >= 64) { sha256_block(&c, buf + off); off += 64; }
	rem = len - off;
	memcpy(tail, buf + off, rem);
	tail[rem++] = 0x80;
	pad = (rem <= 56) ? 56 - rem : 120 - rem;
	memset(tail + rem, 0, pad);
	rem += pad;
	for (int i = 0; i < 8; i++)
		tail[rem + i] = (uint8_t)(c.bits >> (56 - i * 8));
	sha256_block(&c, tail);
	if (rem + 8 > 64) sha256_block(&c, tail + 64);
	for (int i = 0; i < 8; i++) {
		for (int j = 0; j < 4; j++) {
			uint8_t b = (uint8_t)(c.h[i] >> (24 - j * 8));
			hex_out[i * 8 + j * 2] = hx[b >> 4];
			hex_out[i * 8 + j * 2 + 1] = hx[b & 15];
		}
	}
	hex_out[64] = '\0';
}

static int pread_full(int fd, uint8_t *buf, size_t len, off_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t r = pread(fd, buf + done, len - done, off + (off_t)done);

		if (r < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (r == 0) { errno = EIO; return -1; }
		done += (size_t)r;
	}
	return 0;
}

static int pwrite_full(int fd, const uint8_t *buf, size_t len, off_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t w = pwrite(fd, buf + done, len - done, off + (off_t)done);

		if (w < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (w == 0) { errno = EIO; return -1; }
		done += (size_t)w;
	}
	return 0;
}

static int write_pages_mtd(int fd, const uint8_t *buf, size_t len, off_t off)
{
	if ((len % MTD_WRITE_SIZE) != 0 || (off % MTD_WRITE_SIZE) != 0) {
		errno = EINVAL;
		return -1;
	}
	for (size_t done = 0; done < len; done += MTD_WRITE_SIZE) {
		if (lseek(fd, off + (off_t)done, SEEK_SET) < 0)
			return -1;
		size_t left = MTD_WRITE_SIZE;
		const uint8_t *p = buf + done;
		while (left > 0) {
			ssize_t w = write(fd, p, left);

			if (w < 0) {
				if (errno == EINTR) continue;
				return -1;
			}
			if (w == 0) { errno = EIO; return -1; }
			p += (size_t)w;
			left -= (size_t)w;
		}
	}
	return 0;
}

/* ==================== uImage validation & IP patch ==================== */
static int validate_arm64_uimage(const uint8_t *buf, size_t len, uint32_t *out_dsize, char name_out[33])
{
	if (len < 64 || len > SLOT_SPAN) {
		fprintf(stderr, "uImage error: invalid length %zu\n", len);
		return -1;
	}
	uint32_t magic = rd_be32(buf + 0);
	uint32_t hcrc = rd_be32(buf + 4);
	uint32_t dsize = rd_be32(buf + 12);
	uint32_t load = rd_be32(buf + 16);
	uint32_t ep = rd_be32(buf + 20);
	uint32_t dcrc = rd_be32(buf + 24);
	uint8_t os = buf[28], arch = buf[29], type = buf[30], comp = buf[31];

	if (magic != UIMG_MAGIC || os != 17 /* IH_OS_U_BOOT */ || load != UIMG_LOAD_ADDR ||
	    ep != UIMG_LOAD_ADDR || arch != 22 || type != 1 || comp != 0) {
		fprintf(stderr, "uImage error: bad header (magic=0x%08x os=%u arch=%u type=%u comp=%u load=0x%08x ep=0x%08x)\n",
			magic, os, arch, type, comp, load, ep);
		return -1;
	}
	if (dsize < 4096 || (size_t)64 + dsize > len) {
		fprintf(stderr, "uImage error: truncated payload (dsize=%u len=%zu)\n", dsize, len);
		return -1;
	}
	if ((rd_le32(buf + 64) & 0xfc000000U) != 0x14000000U) {
		fprintf(stderr, "uImage error: payload does not start with an ARM64 branch\n");
		return -1;
	}
	uint8_t hdr[64];
	memcpy(hdr, buf, 64);
	memset(hdr + 4, 0, 4);
	uint32_t calc_hcrc = crc32_ieee(hdr, 64);
	if (calc_hcrc != hcrc) {
		fprintf(stderr, "uImage error: header CRC32 mismatch (got 0x%08x want 0x%08x)\n", calc_hcrc, hcrc);
		return -1;
	}
	uint32_t calc_dcrc = crc32_ieee(buf + 64, dsize);
	if (calc_dcrc != dcrc) {
		fprintf(stderr, "uImage error: data CRC32 mismatch (got 0x%08x want 0x%08x)\n", calc_dcrc, dcrc);
		return -1;
	}
	if (out_dsize) *out_dsize = dsize;
	if (name_out) {
		memcpy(name_out, buf + 32, 32);
		name_out[32] = '\0';
	}
	return 0;
}

/* Build a 256 KiB slot image from a uImage (padded with 0xFF).  When new_ip is
 * non-NULL, patch the unique G7615IP\0 record and recompute both CRCs. */
static int prepare_slot_image(const uint8_t *src, size_t src_len, const uint8_t *new_ip,
			      uint8_t out[SLOT_SPAN], char *name_out, size_t name_sz)
{
	uint32_t dsize = 0;
	char name[33];

	if (src_len < 64 || src_len > SLOT_SPAN)
		return -1;
	if (validate_arm64_uimage(src, src_len, &dsize, name) < 0)
		return -1;
	if (name_out) {
		snprintf(name_out, name_sz, "%s", name);
	}
	memset(out, 0xff, SLOT_SPAN);
	memcpy(out, src, 64U + (size_t)dsize);

	if (new_ip) {
		size_t hit_off = 0;
		int hits = 0;
		const uint8_t *payload = out + 64;

		for (size_t off = 0; off + 16 <= dsize; off += 4) {
			if (memcmp(payload + off, "G7615IP\0", 8) == 0 &&
			    payload[off + 12] == 0 && payload[off + 13] == 0 &&
			    payload[off + 14] == 0 && payload[off + 15] == 0) {
				hit_off = off;
				hits++;
			}
		}
		if (hits != 1) {
			fprintf(stderr, "uImage error: expected 1 G7615IP record, found %d\n", hits);
			return -1;
		}
		uint8_t *rec = out + 64 + hit_off;
		if (rec[8] != 192 || rec[9] != 168 || rec[11] != 1) {
			fprintf(stderr, "uImage error: unexpected LAN IP record %u.%u.%u.%u\n",
				rec[8], rec[9], rec[10], rec[11]);
			return -1;
		}
		printf("[UIMG] LAN IP %u.%u.%u.%u -> %u.%u.%u.%u (patched in uImage, CRCs recomputed)\n",
		       rec[8], rec[9], rec[10], rec[11], new_ip[0], new_ip[1], new_ip[2], new_ip[3]);
		rec[8] = new_ip[0]; rec[9] = new_ip[1]; rec[10] = new_ip[2]; rec[11] = new_ip[3];
		uint32_t dcrc = crc32_ieee(out + 64, dsize);
		wr_be32(out + 24, dcrc);
		wr_be32(out + 4, 0);
		uint32_t hcrc = crc32_ieee(out, 64);
		wr_be32(out + 4, hcrc);
		if (validate_arm64_uimage(out, SLOT_SPAN, NULL, NULL) < 0)
			return -1;
	}
	return 0;
}

static int parse_lan_ip(const char *s, uint8_t out[4])
{
	unsigned int a = 0, b = 0, c = 0, d = 0;
	char extra = 0;

	if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4)
		return -1;
	if (a != 192 || b != 168 || c > 254 || d != 1)
		return -1;
	out[0] = (uint8_t)a; out[1] = (uint8_t)b; out[2] = (uint8_t)c; out[3] = (uint8_t)d;
	return 0;
}

/* ==================== Env block (ZTE format: LE CRC32 + NUL separated k=v) ==================== */
#define ENV_MAX_VARS 160

struct env_list { char *v[ENV_MAX_VARS]; int n; };

static void env_free(struct env_list *l)
{
	for (int i = 0; i < l->n; i++) free(l->v[i]);
	l->n = 0;
}

static bool kv_is(const char *kv, const char *key)
{
	size_t n = strlen(key);

	return strncmp(kv, key, n) == 0 && kv[n] == '=';
}

/* value pointer (after '=') or NULL */
static const char *env_get(const struct env_list *l, const char *key)
{
	size_t n = strlen(key);

	for (int i = 0; i < l->n; i++) {
		if (strncmp(l->v[i], key, n) == 0 && l->v[i][n] == '=')
			return l->v[i] + n + 1;
	}
	return NULL;
}

static int env_push(struct env_list *l, const char *kv)
{
	if (l->n >= ENV_MAX_VARS)
		return -1;
	l->v[l->n] = strdup(kv);
	if (!l->v[l->n])
		return -1;
	l->n++;
	return 0;
}

/* Parse a 128 KiB ZTE env block.  Blank (all 0xFF) -> empty list. */
static int env_parse(const uint8_t block[ENV_SPAN], struct env_list *l, bool *was_blank, char *err, size_t errsz)
{
	l->n = 0;
	*was_blank = buf_is_all_ff(block, ENV_SPAN);
	if (*was_blank)
		return 0;
	uint32_t stored = rd_le32(block);
	uint32_t calc = crc32_ieee(block + 4, ENV_SPAN - 4);
	if (stored != calc) {
		snprintf(err, errsz, "env CRC32 mismatch (stored=0x%08x calc=0x%08x)", stored, calc);
		return -1;
	}
	size_t pos = 4;
	while (pos < ENV_SPAN && block[pos] != 0) {
		size_t len = strnlen((const char *)block + pos, ENV_SPAN - pos);
		if (len == 0 || len >= ENV_SPAN - pos || !memchr(block + pos, '=', len)) {
			snprintf(err, errsz, "malformed env variable at offset 0x%zx", pos);
			env_free(l);
			return -1;
		}
		if (l->n >= ENV_MAX_VARS || env_push(l, (const char *)block + pos) < 0) {
			snprintf(err, errsz, "env has too many variables (>%d)", ENV_MAX_VARS);
			env_free(l);
			return -1;
		}
		pos += len + 1;
	}
	return 0;
}

static const char *const k_managed_keys[] = {
	"bootdelay", "m6_ra", "m6_rb", "m6_v", "m6_l", "m6_go", "m6_a", "m6_b", "o",
	"ub_orig_bootcmd", "bootcmd",
};

static bool env_key_managed(const char *kv)
{
	for (size_t i = 0; i < sizeof(k_managed_keys) / sizeof(k_managed_keys[0]); i++)
		if (kv_is(kv, k_managed_keys[i]))
			return true;
	return false;
}

struct env_plan {
	char orig_chain[768];
	char new_bootcmd[1024];
	bool had_ub_orig;
	int kept, total_orig;
};

#define BOOT_HOOK_M6_RA   "mtd read u-boot 0x89200000 0x1c0000 0x40000"
#define BOOT_HOOK_M6_RB   "mtd read u-boot 0x89200000 0x220000 0x40000"
#define BOOT_HOOK_M6_V    "bootm start 89200000"
#define BOOT_HOOK_M6_L    "bootm loados"
#define BOOT_HOOK_M6_GO   "dcache flush; icache flush; bootm go wps; go 81000000 wps"
#define BOOT_HOOK_M6_A    "run m6_ra m6_v m6_l m6_go"
#define BOOT_HOOK_M6_B    "run m6_rb m6_v m6_l m6_go"
#define BOOT_HOOK_O       "run m6_a; run m6_b"

static int env_write_raw(const struct env_list *l, uint8_t out[ENV_SPAN])
{
	size_t pos = 4;

	memset(out, 0, ENV_SPAN);
	for (int i = 0; i < l->n; i++) {
		size_t len = strlen(l->v[i]);

		if (pos + len + 1 > ENV_SPAN) {
			fprintf(stderr, "FATAL: new env exceeds 128 KiB (%zu vars)\n", (size_t)l->n);
			return -1;
		}
		memcpy(out + pos, l->v[i], len + 1);
		pos += len + 1;
	}
	wr_le32(out, crc32_ieee(out + 4, ENV_SPAN - 4));
	return 0;
}

static int env_build(const uint8_t orig_block[ENV_SPAN], uint8_t out_block[ENV_SPAN],
		     struct env_plan *plan, struct env_list *out_list)
{
	struct env_list in = {0};
	bool blank = false;
	char err[160];
	char kvbuf[2048];

	if (env_parse(orig_block, &in, &blank, err, sizeof(err)) < 0) {
		fprintf(stderr, "FATAL: %s\n", err);
		return -1;
	}
	memset(plan, 0, sizeof(*plan));
	plan->total_orig = in.n;

	if (blank) {
		/* Fresh env for a virgin / erased env block: seed stock G7615AV5 basics
		 * so `mtd read u-boot` keeps working without any fallback chain. */
		static const char *const seed[] = {
			"baudrate=115200",
			"ethact=eth0",
			"ethaddr=00:29:47:00:00:32",
			"ipaddr=192.168.1.1",
			"serverip=192.168.1.100",
			"stderr=serial",
			"stdin=serial",
			"stdout=serial",
			"mtdids=nand0=spi-nand0",
			"mtdparts=mtdparts=spi-nand0:256m@0x0(whole flash),3m@0x0(u-boot),2m@0x300000(others),2m@0x500000(parameter tags),2m@0x700000(wlan),8m@0x900000(usercfg),6m@0x1100000(preplugin),48m@0x1700000(kernel1),48m@0x4700000(kernel2),16m@0x7700000(framework),16m@0x8700000(framework1),104m@0x9700000(plugin_data),48m@0x1700000(rootfs1),48m@0x4700000(rootfs2)",
		};
		for (size_t i = 0; i < sizeof(seed) / sizeof(seed[0]); i++)
			if (env_push(&in, seed[i]) < 0) goto oom;
	} else {
		const char *u = env_get(&in, "ub_orig_bootcmd");
		const char *b = env_get(&in, "bootcmd");

		if (u && u[0]) {
			plan->had_ub_orig = true;
			snprintf(plan->orig_chain, sizeof(plan->orig_chain), "%s", u);
		} else if (b && b[0]) {
			snprintf(plan->orig_chain, sizeof(plan->orig_chain), "%s", b);
		}
	}

	if (plan->orig_chain[0])
		snprintf(plan->new_bootcmd, sizeof(plan->new_bootcmd),
			 "run o; run ub_orig_bootcmd");
	else
		snprintf(plan->new_bootcmd, sizeof(plan->new_bootcmd), "run o");

	out_list->n = 0;
	for (int i = 0; i < in.n; i++) {
		if (env_key_managed(in.v[i]))
			continue;
		if (env_push(out_list, in.v[i]) < 0) goto oom;
		plan->kept++;
	}

#define PUSH_KV(fmt, ...) do { \
		snprintf(kvbuf, sizeof(kvbuf), fmt, ##__VA_ARGS__); \
		if (env_push(out_list, kvbuf) < 0) goto oom; \
	} while (0)
	PUSH_KV("bootdelay=3");
	PUSH_KV("m6_ra=%s", BOOT_HOOK_M6_RA);
	PUSH_KV("m6_rb=%s", BOOT_HOOK_M6_RB);
	PUSH_KV("m6_v=%s", BOOT_HOOK_M6_V);
	PUSH_KV("m6_l=%s", BOOT_HOOK_M6_L);
	PUSH_KV("m6_go=%s", BOOT_HOOK_M6_GO);
	PUSH_KV("m6_a=%s", BOOT_HOOK_M6_A);
	PUSH_KV("m6_b=%s", BOOT_HOOK_M6_B);
	PUSH_KV("o=%s", BOOT_HOOK_O);
	if (plan->orig_chain[0])
		PUSH_KV("ub_orig_bootcmd=%s", plan->orig_chain);
	PUSH_KV("bootcmd=%s", plan->new_bootcmd);
#undef PUSH_KV
	env_free(&in);
	if (env_write_raw(out_list, out_block) < 0)
		return -1;
	return 0;
oom:
	fprintf(stderr, "FATAL: out of memory building env\n");
	env_free(&in);
	return -1;
}

/* ==================== mtd1 analysis ==================== */
struct mtd1_info {
	uint32_t s2_last_used;		/* last non-0xFF byte offset in [0x20000..0x1c0000) */
	int slot_a_kind, slot_b_kind;	/* 0 virgin 0xFF, 1 valid ARM64 uImage, 2 foreign data */
	char slot_a_name[40], slot_b_name[40];
	int cfg_virgin, cfg_g76p, cfg_foreign;	/* blocks 21..23 */
	bool env_blank;
	int env_vars;
	char env_err[160];
	struct env_plan plan;
	int hard_errors, warnings;
};

static void slot_inspect(const uint8_t *slot, int *kind, char name[40])
{
	*name = '\0';
	if (buf_is_all_ff(slot, SLOT_SPAN)) {
		*kind = 0;
		return;
	}
	if (validate_arm64_uimage(slot, SLOT_SPAN, NULL, name) == 0) {
		*kind = 1;
		return;
	}
	*kind = 2;
	snprintf(name, 40, "(non-uImage data)");
}

static void analyze_mtd1(const uint8_t *m, struct mtd1_info *in)
{
	memset(in, 0, sizeof(*in));
	if (memcmp(m + OFF_S1_MAGIC, "133s", 4) != 0) {
		fprintf(stderr, "  [FAIL] Stage-1 magic '133s' missing at 0x%x\n", OFF_S1_MAGIC);
		in->hard_errors++;
	} else {
		printf("  [PASS] Stage-1 magic '133s' @0x%05x\n", OFF_S1_MAGIC);
	}
	if (memcmp(m + OFF_S2_MAGIC, "133s", 4) != 0) {
		fprintf(stderr, "  [FAIL] Stage-2 magic '133s' missing at 0x%x\n", OFF_S2_MAGIC);
		in->hard_errors++;
	} else {
		int32_t i;
		for (i = (int32_t)OFF_SLOT_A - 1; i >= (int32_t)OFF_S2_HDR; i--)
			if (m[i] != 0xff) break;
		in->s2_last_used = (uint32_t)i;
		if (in->s2_last_used >= OFF_SLOT_A) {
			fprintf(stderr, "  [FAIL] Stage-2 data runs into Slot A (0x%x >= 0x%x)\n",
				in->s2_last_used, OFF_SLOT_A);
			in->hard_errors++;
		} else {
			printf("  [PASS] Stage-2 '133s' @0x%05x, used up to 0x%06x (headroom %u B to Slot A)\n",
			       OFF_S2_MAGIC, in->s2_last_used, OFF_SLOT_A - in->s2_last_used - 1);
		}
	}
	slot_inspect(m + OFF_SLOT_A, &in->slot_a_kind, in->slot_a_name);
	slot_inspect(m + OFF_SLOT_B, &in->slot_b_kind, in->slot_b_name);
	const char *sn[] = { "virgin 0xFF", "existing ARM64 uImage", "foreign non-uImage data" };
	if (in->slot_a_kind)
		printf("  [INFO] Slot A 0x%06x: %s '%s'\n", OFF_SLOT_A, sn[in->slot_a_kind], in->slot_a_name);
	else
		printf("  [INFO] Slot A 0x%06x: %s\n", OFF_SLOT_A, sn[0]);
	if (in->slot_b_kind)
		printf("  [INFO] Slot B 0x%06x: %s '%s'\n", OFF_SLOT_B, sn[in->slot_b_kind], in->slot_b_name);
	else
		printf("  [INFO] Slot B 0x%06x: %s\n", OFF_SLOT_B, sn[0]);
	if (in->slot_a_kind == 2 || in->slot_b_kind == 2) {
		printf("  [WARN] foreign bootloader data in slot(s) will be overwritten by Syzygy\n");
		in->warnings++;
	}

	for (uint32_t b = 0; b < CFG_POOL_SPAN; b += MTD_ERASE_SIZE) {
		const uint8_t *blk = m + OFF_CFG_POOL + b;

		if (buf_is_all_ff(blk, MTD_ERASE_SIZE)) in->cfg_virgin++;
		else if (memcmp(blk, "G76P", 4) == 0) in->cfg_g76p++;
		else in->cfg_foreign++;
	}
	printf("  [%s] cfg pool (Blk 21..23 @0x%06x): %d virgin, %d G76P table(s), %d foreign\n",
	       in->cfg_foreign ? "WARN" : "PASS", OFF_CFG_POOL,
	       in->cfg_virgin, in->cfg_g76p, in->cfg_foreign);
	if (in->cfg_foreign) in->warnings++;

	{
		struct env_list l = {0};
		bool blank = false;
		char err[160] = {0};

		if (env_parse(m + OFF_ENV, &l, &blank, err, sizeof(err)) < 0) {
			fprintf(stderr, "  [FAIL] env @0x%06x: %s\n", OFF_ENV, err);
			snprintf(in->env_err, sizeof(in->env_err), "%s", err);
			in->hard_errors++;
		} else {
			in->env_blank = blank;
			in->env_vars = l.n;
			printf("  [PASS] env @0x%06x: %s (CRC32=0x%08x, %d vars)\n", OFF_ENV,
			       blank ? "blank 0xFF" : "CRC32 valid",
			       blank ? 0U : rd_le32(m + OFF_ENV), l.n);
			{
				struct env_list ol = {0};
				uint8_t outb[ENV_SPAN];

				if (env_build(m + OFF_ENV, outb, &in->plan, &ol) < 0)
					in->hard_errors++;
				else {
					printf("  [HOOK] ub_orig_bootcmd = '%s'\n",
					       in->plan.orig_chain[0] ? in->plan.orig_chain : "(none)");
					printf("  [HOOK] bootcmd         = '%s'\n", in->plan.new_bootcmd);
					printf("  [HOOK] new env CRC32=0x%08x, %d kept + managed = %d vars\n",
					       rd_le32(outb), in->plan.kept, ol.n);
				}
				env_free(&ol);
			}
			env_free(&l);
		}
	}
}

/* ==================== Block-level MTD/file writer ==================== */
static int program_block(int fd, bool is_sim, const char *label, uint32_t off, const uint8_t *data)
{
	if ((off % MTD_ERASE_SIZE) != 0 || off + MTD_ERASE_SIZE > MTD1_EXPECT_SIZE) {
		fprintf(stderr, "FENCE REFUSED: off=0x%x not a valid mtd1 block\n", off);
		return -1;
	}
	if (off < OFF_SLOT_A) {
		fprintf(stderr, "FENCE REFUSED: off=0x%x is inside the immutable Stage-1/Stage-2 area\n", off);
		return -1;
	}
	if (!is_sim) {
		loff_t bo = (loff_t)off;

		if (ioctl(fd, MEMGETBADBLOCK, &bo) != 0) {
			fprintf(stderr, "REFUSED: block @0x%x is marked bad!\n", off);
			return -1;
		}
		struct erase_info_user ei = { .start = off, .length = MTD_ERASE_SIZE };

		if (ioctl(fd, MEMERASE, &ei) < 0) {
			fprintf(stderr, "FATAL: MEMERASE @0x%06x failed: %s\n", off, strerror(errno));
			if (errno == EROFS || errno == EACCES || errno == EPERM)
				fprintf(stderr, "HINT: mtd1 is write-protected.  Load mtd-rw first:\n"
					"      insmod /tmp/mtd-rw.ko i_want_a_brick=1   (or insmod mtd-rw i_want_a_brick=1)\n");
			return -2;
		}
		if (write_pages_mtd(fd, data, MTD_ERASE_SIZE, (off_t)off) < 0) {
			fprintf(stderr, "FATAL: write @0x%06x failed: %s\n", off, strerror(errno));
			return -3;
		}
	} else {
		uint8_t ff[MTD_ERASE_SIZE];

		memset(ff, 0xff, sizeof(ff));
		if (pwrite_full(fd, ff, sizeof(ff), (off_t)off) < 0 ||
		    pwrite_full(fd, data, MTD_ERASE_SIZE, (off_t)off) < 0) {
			perror("sim pwrite");
			return -3;
		}
	}
	fsync(fd);

	uint8_t *rb = malloc(MTD_ERASE_SIZE);
	char sha[65];

	if (!rb)
		return -4;
	if (pread_full(fd, rb, MTD_ERASE_SIZE, (off_t)off) < 0 || memcmp(rb, data, MTD_ERASE_SIZE) != 0) {
		fprintf(stderr, "FATAL: readback mismatch on %s @0x%06x!\n", label, off);
		free(rb);
		return -5;
	}
	sha256_buf(rb, MTD_ERASE_SIZE, sha);
	free(rb);
	printf("  [OK] %-14s block @0x%06x (128 KiB) written+verified sha256=%.16s...\n", label, off, sha);
	return 0;
}

static int find_uboot_mtd(char *path, size_t path_sz)
{
	FILE *f = fopen("/proc/mtd", "r");
	char line[512];

	if (!f) {
		perror("open /proc/mtd");
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		unsigned int num = 0, size = 0, esize = 0;
		char name[128] = {0};

		if (sscanf(line, "mtd%u: %x %x \"%127[^\"]\"", &num, &size, &esize, name) == 4) {
			if (strcmp(name, "u-boot") == 0) {
				snprintf(path, path_sz, "/dev/mtd%u", num);
				printf("Target MTD : %s (name='u-boot', size=%u KiB, erase=%u KiB)\n",
				       path, size / 1024, esize / 1024);
				fclose(f);
				if (size != MTD1_EXPECT_SIZE || esize != MTD_ERASE_SIZE) {
					fprintf(stderr, "REFUSED: unexpected u-boot MTD geometry\n");
					return -1;
				}
				return 0;
			}
		}
	}
	fclose(f);
	fprintf(stderr, "REFUSED: no MTD named 'u-boot' found in /proc/mtd\n");
	return -1;
}

/* ==================== Rollback (whole 3 MiB mtd1 restore) ==================== */
static int do_rollback(const char *backup_path, const char *sim_file)
{
	bool is_sim = (sim_file != NULL);
	const char *dev = is_sim ? sim_file : NULL;
	char mtdpath[64];
	int fd = -1, bfd = -1, rc = 1;
	uint8_t *bak = NULL, *cur = NULL, *tgt = NULL;
	char sha[65];

	if (!dev) {
		if (find_uboot_mtd(mtdpath, sizeof(mtdpath)) < 0)
			return 1;
		dev = mtdpath;
	}
	struct stat st;
	if (stat(backup_path, &st) < 0 || (size_t)st.st_size != MTD1_EXPECT_SIZE) {
		fprintf(stderr, "REFUSED: rollback backup '%s' must be an exact 3 MiB file\n", backup_path);
		return 1;
	}
	bak = malloc(MTD1_EXPECT_SIZE);
	cur = malloc(MTD1_EXPECT_SIZE);
	tgt = malloc(MTD1_EXPECT_SIZE);
	if (!bak || !cur || !tgt) goto out;

	bfd = open(backup_path, O_RDONLY);
	if (bfd < 0 || pread_full(bfd, bak, MTD1_EXPECT_SIZE, 0) < 0) {
		perror("read rollback backup");
		goto out;
	}
	if (memcmp(bak + OFF_S1_MAGIC, "133s", 4) != 0 || memcmp(bak + OFF_S2_MAGIC, "133s", 4) != 0) {
		fprintf(stderr, "REFUSED: backup is not a G7615AV5 mtd1 image (missing '133s' magic)\n");
		goto out;
	}
	fd = open(dev, O_RDWR | O_SYNC);
	if (fd < 0) { perror("open mtd1 for rollback"); goto out; }
	if (!is_sim) {
		struct mtd_info_user mi;
		if (ioctl(fd, MEMGETINFO, &mi) < 0 || mi.size != MTD1_EXPECT_SIZE ||
		    mi.erasesize != MTD_ERASE_SIZE) {
			fprintf(stderr, "REFUSED: mtd geometry check failed for rollback\n");
			goto out;
		}
	}
	if (pread_full(fd, cur, MTD1_EXPECT_SIZE, 0) < 0) { perror("read current mtd1"); goto out; }
	if (memcmp(cur, bak, MTD1_EXPECT_SIZE) == 0) {
		printf("nothing to do: mtd1 already equals the backup\n");
		rc = 0;
		goto out;
	}
	/* Write order: everything >= Slot A first, Stage-1/Stage-2 area last. */
	memcpy(tgt, cur, MTD1_EXPECT_SIZE);
	/* Phase 1: everything from Slot A upwards */
	for (uint32_t off = OFF_SLOT_A; off < MTD1_EXPECT_SIZE; off += MTD_ERASE_SIZE) {
		if (memcmp(tgt + off, bak + off, MTD_ERASE_SIZE) == 0) continue;
		if (program_block(fd, is_sim, "rollback", off, bak + off) != 0) goto out;
		memcpy(tgt + off, bak + off, MTD_ERASE_SIZE);
	}
	/* Phase 2: Stage-1/Stage-2 blocks (0..0x1c0000) last */
	for (uint32_t off = 0; off < OFF_SLOT_A; off += MTD_ERASE_SIZE) {
		if (memcmp(tgt + off, bak + off, MTD_ERASE_SIZE) == 0) continue;
		if (!is_sim) {
			struct erase_info_user ei = { .start = off, .length = MTD_ERASE_SIZE };
			if (ioctl(fd, MEMERASE, &ei) < 0 ||
			    write_pages_mtd(fd, bak + off, MTD_ERASE_SIZE, (off_t)off) < 0) {
				fprintf(stderr, "FATAL: rollback Stage-1/2 write @0x%06x failed: %s\n", off, strerror(errno));
				goto out;
			}
		} else if (pwrite_full(fd, bak + off, MTD_ERASE_SIZE, (off_t)off) < 0) {
			perror("sim rollback write");
			goto out;
		}
		memcpy(tgt + off, bak + off, MTD_ERASE_SIZE);
	}
	if (pread_full(fd, cur, MTD1_EXPECT_SIZE, 0) < 0 || memcmp(cur, bak, MTD1_EXPECT_SIZE) != 0) {
		fprintf(stderr, "FATAL: full 3 MiB rollback verification failed!\n");
		goto out;
	}
	sha256_buf(cur, MTD1_EXPECT_SIZE, sha);
	printf("=== ROLLBACK_VERIFIED_OK: full 3 MiB mtd1 restored (sha256=%s) ===\n", sha);
	rc = 0;
out:
	if (fd >= 0) close(fd);
	if (bfd >= 0) close(bfd);
	free(bak); free(cur); free(tgt);
	return rc;
}

/* ==================== Usage ==================== */
static void print_usage(const char *prog)
{
	fprintf(stderr,
		"G7615AV5 One-Command Syzygy Web U-Boot Installer (embedded G7615AV5 M6.19-OPEN)\n"
		"Usage:\n"
		"  %s [check] [--ip 192.168.<0..254>.1] [--dry-run | --flash] [--reboot]\n"
		"     [--backup <path>] [--uimg <custom_uimg.bin>] [--sim-file <mtd1.bin>]\n"
		"  %s --rollback <backup_3m.bin> [--sim-file <mtd1.bin>]\n"
		"  %s --uninstall [backup_3m.bin] [--sim-file <mtd1.bin>]\n"
		"\n"
		"Defaults:\n"
		"  --ip      192.168.1.1 (optional: patch the uImage LAN IP)\n"
		"  mode      check / --dry-run (read-only audit; pass --flash to write Flash)\n"
		"  --backup  %s\n"
		"  --sim-file operate on a plain 3 MiB mtd1 dump file instead of /dev/mtdN\n"
		"\n"
		"Examples:\n"
		"  %s check                                 # Read-only audit (0 bytes written)\n"
		"  %s --flash --reboot                      # Backup, flash M6.19-OPEN, verify, reboot\n"
		"  %s --ip 192.168.13.1 --flash --reboot     # Same with recovery IP 192.168.13.1\n"
		"  %s --rollback %s\n",
		prog, prog, prog, DEFAULT_BACKUP, prog, prog, prog, prog, DEFAULT_BACKUP);
}

/* ==================== Main ==================== */
int main(int argc, char **argv)
{
	const char *prog = argv[0] ? argv[0] : "g7615av5-install-syzygy-uboot";
	bool do_check = false, do_flash = false, do_reboot = false, do_uninst = false;
	const char *backup_path = DEFAULT_BACKUP;
	const char *uimg_path = NULL;
	const char *rollback_path = NULL;
	const char *sim_file = NULL;
	const char *ip_str = NULL;
	uint8_t new_ip[4];
	bool have_ip = false;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			print_usage(prog);
			return 0;
		} else if (!strcmp(a, "check") || !strcmp(a, "--check") || !strcmp(a, "--dry-run")) {
			do_check = true;
		} else if (!strcmp(a, "--flash")) {
			do_flash = true;
		} else if (!strcmp(a, "--reboot")) {
			do_reboot = true;
		} else if (!strcmp(a, "--uninstall")) {
			do_uninst = true;
			if (i + 1 < argc && argv[i + 1][0] != '-')
				rollback_path = argv[++i];
		} else if (!strcmp(a, "--rollback") && i + 1 < argc) {
			rollback_path = argv[++i];
		} else if (!strcmp(a, "--ip") && i + 1 < argc) {
			ip_str = argv[++i];
		} else if (!strcmp(a, "--backup") && i + 1 < argc) {
			backup_path = argv[++i];
		} else if (!strcmp(a, "--uimg") && i + 1 < argc) {
			uimg_path = argv[++i];
		} else if (!strcmp(a, "--sim-file") && i + 1 < argc) {
			sim_file = argv[++i];
		} else {
			fprintf(stderr, "unknown argument: %s\n", a);
			print_usage(prog);
			return 2;
		}
	}
	if (do_check && do_flash) {
		fprintf(stderr, "REFUSED: cannot combine read-only 'check' with '--flash'\n");
		return 2;
	}
	if (ip_str) {
		if (parse_lan_ip(ip_str, new_ip) < 0) {
			fprintf(stderr, "REFUSED: --ip must strictly match 192.168.<0..254>.1 (got '%s')\n", ip_str);
			return 2;
		}
		have_ip = true;
	}

	/* ---------- Rollback / uninstall mode ---------- */
	if (rollback_path || do_uninst) {
		const char *rp = rollback_path ? rollback_path : DEFAULT_BACKUP;
		int rc = do_rollback(rp, sim_file);

		if (rc == 0 && do_reboot && !sim_file) {
			sync();
			reboot(RB_AUTOBOOT);
		}
		return rc;
	}

	/* ---------- Load & validate the uImage payload ---------- */
	uint8_t *uimg_raw = NULL;
	size_t uimg_raw_len = 0;
	if (uimg_path) {
		struct stat st;
		int ufd = open(uimg_path, O_RDONLY);

		if (ufd < 0 || fstat(ufd, &st) < 0) { perror("open --uimg"); return 1; }
		uimg_raw_len = (size_t)st.st_size;
		uimg_raw = malloc(uimg_raw_len);
		if (!uimg_raw || pread_full(ufd, uimg_raw, uimg_raw_len, 0) < 0) { perror("read --uimg"); return 1; }
		close(ufd);
	} else {
		uimg_raw = malloc(g_g7615av5_uimg_len);
		if (!uimg_raw) return 1;
		memcpy(uimg_raw, g_g7615av5_uimg, g_g7615av5_uimg_len);
		uimg_raw_len = g_g7615av5_uimg_len;
	}
	uint8_t *slot_img = malloc(SLOT_SPAN);
	char slot_name[40] = {0};
	if (!slot_img || prepare_slot_image(uimg_raw, uimg_raw_len, have_ip ? new_ip : NULL,
					    slot_img, slot_name, sizeof(slot_name)) < 0) {
		fprintf(stderr, "REFUSED: embedded/external uImage is invalid\n");
		return 1;
	}
	{
		char usha[65];
		sha256_buf(slot_img, SLOT_SPAN, usha);
		printf("Payload : '%s' (uImage %zu B, 256 KiB slot, sha256=%.32s...)\n",
		       slot_name, uimg_raw_len, usha);
		if (!strstr(slot_name, "G7615AV5")) {
			if (!uimg_path) {
				fprintf(stderr, "REFUSED: embedded uImage name does not match G7615AV5\n");
				return 1;
			}
			printf("  [WARN] external uImage name '%s' does not contain 'G7615AV5'\n", slot_name);
		}
	}
	free(uimg_raw);

	/* ---------- Open target & read mtd1 ---------- */
	bool is_sim = (sim_file != NULL);
	char mtdpath[64];
	const char *dev = sim_file;
	int fd = -1;
	int rc = 1;
	uint8_t *orig = NULL, *tgt = NULL, *new_env = NULL;

	if (!dev) {
		if (find_uboot_mtd(mtdpath, sizeof(mtdpath)) < 0)
			goto early_out;
		dev = mtdpath;
	}
	fd = open(dev, O_RDWR | O_SYNC);
	if (fd < 0) {
		perror("open target");
		if (errno == EACCES)
			fprintf(stderr, "HINT: run as root (and load mtd-rw if the partition is read-only)\n");
		goto early_out;
	}
	if (!is_sim) {
		struct mtd_info_user mi;

		if (ioctl(fd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); goto early_out; }
		printf("MTD info   : size=%u KiB erasesize=%u KiB writesize=%u B flags=0x%x\n",
		       mi.size / 1024, mi.erasesize / 1024, mi.writesize, mi.flags);
		if (mi.size != MTD1_EXPECT_SIZE || mi.erasesize != MTD_ERASE_SIZE || mi.writesize != MTD_WRITE_SIZE) {
			fprintf(stderr, "REFUSED: unexpected MTD geometry\n");
			goto early_out;
		}
		if (!(mi.flags & MTD_WRITEABLE)) {
			fprintf(stderr, "REFUSED: %s is read-only (flags=0x%x).\n"
				"  Unlock it first, e.g. on ZWRT:\n"
				"    insmod /tmp/mtd-rw.ko i_want_a_brick=1\n"
				"  or rewrite the env permanently via Web UI / factory restore.\n",
				dev, mi.flags);
			goto early_out;
		}
	}
	orig = malloc(MTD1_EXPECT_SIZE);
	tgt = malloc(MTD1_EXPECT_SIZE);
	new_env = malloc(ENV_SPAN);
	if (!orig || !tgt || !new_env) goto early_out;
	if (pread_full(fd, orig, MTD1_EXPECT_SIZE, 0) < 0) { perror("read mtd1"); goto early_out; }

	/* ---------- Analyze ---------- */
	struct mtd1_info info;
	printf("=== [1/3] Inspecting mtd1 (%u KiB) ===\n", MTD1_EXPECT_SIZE / 1024);
	analyze_mtd1(orig, &info);
	if (info.hard_errors) {
		fprintf(stderr, "REFUSED: mtd1 image failed validation (%d error(s))\n", info.hard_errors);
		goto early_out;
	}

	/* ---------- Build new env & target image ---------- */
	struct env_list env_out = {0};
	if (env_build(orig + OFF_ENV, new_env, &info.plan, &env_out) < 0)
		goto early_out;
	env_free(&env_out);
	memcpy(tgt, orig, MTD1_EXPECT_SIZE);
	memcpy(tgt + OFF_SLOT_A, slot_img, SLOT_SPAN);
	memcpy(tgt + OFF_SLOT_B, slot_img, SLOT_SPAN);
	memcpy(tgt + OFF_ENV, new_env, ENV_SPAN);

	{
		char osha[65], tsha[65];
		sha256_buf(orig, MTD1_EXPECT_SIZE, osha);
		sha256_buf(tgt, MTD1_EXPECT_SIZE, tsha);
		printf("=== [2/3] Target image prepared ===\n");
		printf("  changed blocks: Slot B 0x220000/0x240000, Slot A 0x1c0000/0x1e0000, Env 0x280000\n");
		printf("  untouched     : Stage-1/Stage-2 [0x000000..0x1c0000), gaps 0x200000/0x260000, cfg pool 0x2a0000..0x300000\n");
		printf("  current mtd1 sha256=%s\n  target  mtd1 sha256=%s\n", osha, tsha);
	}

	if (!do_flash) {
		printf("=== CHECK PASS: read-only audit OK (%d warning(s)).  Use --flash to write. ===\n", info.warnings);
		rc = 0;
		goto early_out;
	}

	/* ---------- Backup ---------- */
	char bak_path[512];
	if (is_sim && strcmp(backup_path, DEFAULT_BACKUP) == 0) {
		snprintf(bak_path, sizeof(bak_path), "%s.bak", sim_file);
		backup_path = bak_path;
	}
	printf("=== [3/3] Backup -> flash (Slot B -> Slot A -> Env) -> verify ===\n");
	{
		int bfd = open(backup_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
		uint8_t *rb = malloc(MTD1_EXPECT_SIZE);
		char sha[65];

		if (bfd < 0 || !rb) { perror("create backup"); if (bfd >= 0) close(bfd); free(rb); goto early_out; }
		if (write(bfd, orig, MTD1_EXPECT_SIZE) != (ssize_t)MTD1_EXPECT_SIZE) {
			perror("write backup"); close(bfd); free(rb); goto early_out;
		}
		fsync(bfd);
		if (pread_full(bfd, rb, MTD1_EXPECT_SIZE, 0) < 0 || memcmp(rb, orig, MTD1_EXPECT_SIZE) != 0) {
			fprintf(stderr, "FATAL: backup verification failed!\n");
			close(bfd); free(rb); goto early_out;
		}
		sha256_buf(rb, MTD1_EXPECT_SIZE, sha);
		close(bfd); free(rb);
		printf("  backup: %s (%u KiB, sha256=%s) verified\n", backup_path, MTD1_EXPECT_SIZE / 1024, sha);
		printf("  If this backup is lost you can still re-flash the factory mtd1 with the Web UI\n"
		       "  \"还原原厂分区\" tab (import mtd1_u-boot.bin) or re-run --rollback with this file.\n");
	}

	{
		const uint32_t w_offs[5] = {
			OFF_SLOT_B, OFF_SLOT_B + MTD_ERASE_SIZE,
			OFF_SLOT_A, OFF_SLOT_A + MTD_ERASE_SIZE,
			OFF_ENV
		};
		const char *w_lbl[5] = { "slot-b0", "slot-b1", "slot-a0", "slot-a1", "env" };

		for (int i = 0; i < 5; i++) {
			uint32_t off = w_offs[i];
			if (program_block(fd, is_sim, w_lbl[i], off, tgt + off) != 0)
				goto early_out;
		}
	}
	{
		uint8_t *rb = malloc(MTD1_EXPECT_SIZE);
		char sha[65];

		if (!rb) goto early_out;
		if (pread_full(fd, rb, MTD1_EXPECT_SIZE, 0) < 0) { perror("readback"); free(rb); goto early_out; }
		if (memcmp(rb, tgt, MTD1_EXPECT_SIZE) != 0) {
			for (uint32_t off = 0; off < MTD1_EXPECT_SIZE; off += MTD_ERASE_SIZE) {
				if (memcmp(rb + off, tgt + off, MTD_ERASE_SIZE) != 0)
					fprintf(stderr, "  mismatch block @0x%06x\n", off);
			}
			fprintf(stderr, "FATAL: full 3 MiB readback verification FAILED!\n");
			free(rb);
			goto early_out;
		}
		sha256_buf(rb, MTD1_EXPECT_SIZE, sha);
		free(rb);
		printf("=== FLASH_VERIFIED_OK: 3 MiB mtd1 readback byte-for-byte identical (sha256=%s) ===\n", sha);
		printf("DONE! Reboot now to enter Syzygy M6.19-OPEN: recovery http://%u.%u.%u.%u (LAN2/3/4)\n",
		       have_ip ? new_ip[0] : 192, have_ip ? new_ip[1] : 168,
		       have_ip ? new_ip[2] : 1, have_ip ? new_ip[3] : 1);
	}
	rc = 0;
	if (do_reboot && !is_sim) {
		sync();
		printf("Rebooting...\n");
		reboot(RB_AUTOBOOT);
	} else if (do_reboot && is_sim) {
		printf("(simulation: skipped reboot)\n");
	}
	if (rc == 0) {
		printf("  To roll back to the previous bootloader:\n    %s --rollback %s\n", prog, backup_path);
	}

early_out:
	if (fd >= 0) close(fd);
	free(orig); free(tgt); free(new_env); free(slot_img);
	return rc;
}
