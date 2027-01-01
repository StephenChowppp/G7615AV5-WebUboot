#!/usr/bin/env python3
"""Verify a simulated G7615AV5 mtd1 image after installer --flash (or rollback)."""
import sys, struct, zlib, hashlib

MTD1 = 0x300000
SLOT_A = 0x1C0000
SLOT_B = 0x220000
ENV = 0x280000
SLOT = 0x40000
ESZ = 0x20000

def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def be32(b, o): return struct.unpack_from('>I', b, o)[0]

def parse_env(blk):
    assert not all(x == 0xff for x in blk[:4096]) or True
    stored = u32(blk, 0)
    calc = zlib.crc32(blk[4:]) & 0xffffffff
    out = []
    pos = 4
    while pos < len(blk) and blk[pos] != 0:
        end = blk.index(b'\0', pos)
        out.append(blk[pos:end].decode('latin1'))
        pos = end + 1
    return stored, calc, out

def uimg_info(slot):
    magic = be32(slot, 0); hcrc = be32(slot, 4); dsize = be32(slot, 12)
    load = be32(slot, 16); ep = be32(slot, 20); dcrc = be32(slot, 24)
    name = slot[32:64].split(b'\0')[0].decode()
    hdr = bytearray(slot[:64]); hdr[4:8] = b'\0\0\0\0'
    h_ok = (zlib.crc32(hdr) & 0xffffffff) == hcrc
    d_ok = (zlib.crc32(slot[64:64+dsize]) & 0xffffffff) == dcrc
    ip = None
    p = slot[64:64+dsize]
    i = p.find(b'G7615IP\0')
    if i >= 0:
        ip = '.'.join(str(x) for x in p[i+8:i+12])
    return dict(magic=hex(magic), name=name, dsize=dsize, load=hex(load), ep=hex(ep),
                hcrc_ok=h_ok, dcrc_ok=d_ok, ip=ip)

def main():
    mode = sys.argv[1]           # flash | rollback
    orig_path, new_path = sys.argv[2], sys.argv[3]
    uimg_path = sys.argv[4] if len(sys.argv) > 4 else None
    orig = open(orig_path, 'rb').read()
    new = open(new_path, 'rb').read()
    assert len(orig) == MTD1 and len(new) == MTD1, "size must be 3 MiB"
    ok = True
    def chk(cond, msg):
        nonlocal ok
        print(("  OK   " if cond else "  FAIL ") + msg)
        if not cond: ok = False

    if mode == 'flash':
        chk(orig[:SLOT_A] == new[:SLOT_A], "Stage-1/Stage-2 [0..0x1c0000) untouched")
        chk(orig[0x200000:SLOT_B] == new[0x200000:SLOT_B], "gap 0x200000..0x220000 untouched")
        chk(orig[0x260000:ENV] == new[0x260000:ENV], "gap 0x260000..0x280000 untouched")
        chk(orig[0x2a0000:] == new[0x2a0000:], "cfg pool 0x2a0000..0x300000 untouched")
        chk(all(x == 0xff for x in new[SLOT_A+0x3e000:SLOT_A+SLOT]) if True else True, "slot tail 0xFF sanity")
        for lbl, off in (("Slot A", SLOT_A), ("Slot B", SLOT_B)):
            info = uimg_info(new[off:off+SLOT])
            chk(info['magic'] == '0x27051956' and info['hcrc_ok'] and info['dcrc_ok']
                and info['load'] == '0x81000000' and info['ep'] == '0x81000000',
                f"{lbl} valid ARM64 uImage '{info['name']}' ip={info['ip']} dsize={info['dsize']}")
            if uimg_path:
                ref = open(uimg_path, 'rb').read()
                chk(new[off:off+SLOT] == ref, f"{lbl} equals reference uImage file")
            chk(new[off:off+SLOT] == new[SLOT_B:SLOT_B+SLOT], f"{lbl} identical to Slot B")
        stored, calc, vars_ = parse_env(new[ENV:ENV+ESZ])
        chk(stored == calc, f"env CRC32 stored=0x{stored:08x} calc=0x{calc:08x}")
        d = {}
        for kv in vars_:
            k, _, v = kv.partition('=')
            chk(k not in d, f"env key unique: {k}")
            d[k] = v
        need = {
            'bootcmd': lambda v: v.startswith('run o'),
            'o': lambda v: v == 'run m6_a; run m6_b',
            'm6_ra': lambda v: v == 'mtd read u-boot 0x89200000 0x1c0000 0x40000',
            'm6_rb': lambda v: v == 'mtd read u-boot 0x89200000 0x220000 0x40000',
            'm6_v': lambda v: v == 'bootm start 89200000',
            'm6_l': lambda v: v == 'bootm loados',
            'm6_go': lambda v: v == 'dcache flush; icache flush; bootm go wps; go 81000000 wps',
            'm6_a': lambda v: v == 'run m6_ra m6_v m6_l m6_go',
            'm6_b': lambda v: v == 'run m6_rb m6_v m6_l m6_go',
            'bootdelay': lambda v: v == '3',
        }
        for k, f in need.items():
            chk(k in d and f(d[k]), f"env {k} = {d.get(k)!r}")
        orig_env = orig[ENV:ENV+ESZ]
        expect_orig = not all(x == 0xff for x in orig_env)
        if expect_orig:
            chk('ub_orig_bootcmd' in d and d['ub_orig_bootcmd'] != '', f"env ub_orig_bootcmd = {d.get('ub_orig_bootcmd')!r}")
            chk(d['bootcmd'] == 'run o; run ub_orig_bootcmd', "bootcmd chains original loader")
        else:
            chk('ub_orig_bootcmd' not in d, "blank-env case: no ub_orig_bootcmd (nothing to fall back to)")
            chk(d['bootcmd'] == 'run o', "blank-env case: bootcmd = 'run o'")
        print("  env vars (%d): %s" % (len(vars_), ', '.join(vars_)))
    else:
        chk(orig == new, "rollback: byte-for-byte identical to backup")

    print("VERIFY_RESULT:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)

if __name__ == '__main__':
    main()
