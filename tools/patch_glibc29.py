#!/usr/bin/env python3
"""把 armv7 版 sherpa-onnx 预编译库的 libm 版本需求从 GLIBC_2.29 降为 GLIBC_2.4。

背景：官方 armv7 库在 glibc>=2.29 环境构建，`.gnu.version_r` 里记录
「libm.so.6 需要 GLIBC_2.29」（只涉及 exp/log/log2/pow 四个符号）；目标板
Debian 10 是 glibc 2.28，动态装载器按「文件+版本名+hash」校验，缺该节点即失败。
符号本身（exp/log/log2/pow）在 2.28 的 libm 有 GLIBC_2.4 版本，故把这条版本需求
改指 GLIBC_2.4 即可：改 `vna_hash` 与版本名字符串（同长度填充，不动文件布局）。

用法：python3 tools/patch_glibc29.py <so>...
幂等：不存在 GLIBC_2.29 需求时输出「无需适配」。
"""

import struct
import sys

SHT_GNU_VERNEED = 0x6FFFFFFE
SHT_GNU_VERDEF = 0x6FFFFFFD
OLD = b"GLIBC_2.29"
NEW = b"GLIBC_2.4"


def elf_hash(name: bytes) -> int:
    h = 0
    for c in name:
        h = (h << 4) + c
        g = h & 0xF0000000
        if g:
            h ^= g >> 24
        h &= ~g
    return h & 0xFFFFFFFF


OLD_HASH = elf_hash(OLD)
NEW_HASH = elf_hash(NEW)


def patch(path: str) -> int:
    data = bytearray(open(path, "rb").read())
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit(f"{path}: 仅支持 32 位小端 ELF")

    e_shoff, = struct.unpack_from("<I", data, 0x20)
    e_shentsize, = struct.unpack_from("<H", data, 0x2E)
    e_shnum, = struct.unpack_from("<H", data, 0x30)

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_type, = struct.unpack_from("<I", data, off + 4)
        sh_offset, = struct.unpack_from("<I", data, off + 16)
        sh_size, = struct.unpack_from("<I", data, off + 20)
        sh_link, = struct.unpack_from("<I", data, off + 24)
        sections.append((sh_type, sh_offset, sh_size, sh_link))

    patched = 0
    for sh_type, sh_offset, sh_size, sh_link in sections:
        if sh_type != SHT_GNU_VERNEED:
            continue
        # 版本名字符串在 .dynstr（verneed.sh_link 指向它）
        _, dynstr_off, dynstr_size, _ = sections[sh_link]
        # 先改 hash（按旧 hash+旧名字双条件定位），再改字符串
        vn = 0
        while vn < sh_size:
            base = sh_offset + vn
            vn_cnt, = struct.unpack_from("<H", data, base + 2)
            vn_aux, = struct.unpack_from("<I", data, base + 8)
            vn_next, = struct.unpack_from("<I", data, base + 12)
            aux = 0
            for _ in range(vn_cnt):
                a = base + vn_aux + aux
                a_hash, = struct.unpack_from("<I", data, a)
                a_name, = struct.unpack_from("<I", data, a + 8)
                a_next, = struct.unpack_from("<I", data, a + 12)
                s_off = dynstr_off + a_name
                end = data.find(b"\x00", s_off, dynstr_off + dynstr_size)
                name = bytes(data[s_off:end]) if end != -1 else b""
                if a_hash == OLD_HASH and name == OLD:
                    struct.pack_into("<I", data, a, NEW_HASH)
                    # 同长度改写：GLIBC_2.29 -> GLIBC_2.4\0\0（11 字节不变）
                    new_padded = NEW + b"\x00" * (len(OLD) - len(NEW))
                    data[s_off:s_off + len(OLD)] = new_padded
                    patched += 1
                aux += a_next
                if a_next == 0:
                    break
            vn += vn_next
            if vn_next == 0:
                break

    if patched:
        open(path, "wb").write(data)
    return patched


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip().splitlines()[0], file=sys.stderr)
        return 2
    for path in argv[1:]:
        n = patch(path)
        print(f"{path}: {'改写 ' + str(n) + ' 条 libm 版本需求' if n else '无需适配'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
