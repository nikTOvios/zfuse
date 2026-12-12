#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 往返校验脚本 · 全量 SHA256

用法：
    python bench_verify.py <原始文件夹> <还原文件夹>

审计要求：
  - 文件数、目录数、总字节逐项比对；
  - **全量** SHA256 逐个比对（不是抽查）；
  - 任一不一致即判定 FAIL 并以非零退出码返回。
"""
import os, sys, hashlib


def sha256_of(path, chunk=1 << 20):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def walk(base):
    files, dirs = {}, set()
    for root, ds, fs in os.walk(base):
        for d in ds:
            dirs.add(os.path.relpath(os.path.join(root, d), base))
        for f in fs:
            p = os.path.join(root, f)
            files[os.path.relpath(p, base)] = os.path.getsize(p)
    return files, dirs


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    src, dst = sys.argv[1], sys.argv[2]
    for p in (src, dst):
        if not os.path.isdir(p):
            print('目录不存在: %s' % p)
            return 1

    fa, da = walk(src)
    fb, db = walk(dst)

    print('文件  %d / %d  %s' % (len(fa), len(fb), 'OK' if len(fa) == len(fb) else 'DIFF'))
    print('目录  %d / %d  %s' % (len(da), len(db), 'OK' if len(da) == len(db) else 'DIFF'))
    ba, bb = sum(fa.values()), sum(fb.values())
    print('字节  %s / %s  %s' % (format(ba, ','), format(bb, ','),
                                 'OK' if ba == bb else 'DIFF'))

    missing = [k for k in fa if k not in fb]
    if missing:
        print('\n缺失 %d 个，例如:' % len(missing))
        for k in missing[:5]:
            print('  ' + k)

    print('\n全量 SHA256 比对（%d 个文件）…' % len(fb))
    bad = 0
    for i, (rel, sz) in enumerate(fb.items(), 1):
        if rel not in fa:
            bad += 1
            continue
        if sha256_of(os.path.join(src, rel)) != sha256_of(os.path.join(dst, rel)):
            if bad < 5:
                print('  不一致: %s' % rel)
            bad += 1
        if i % 2000 == 0:
            print('  已比对 %d/%d' % (i, len(fb)))

    print('\n不一致 %d 个' % bad)
    ok = (len(fa) == len(fb)) and (len(da) == len(db)) and (ba == bb) and bad == 0
    print('结论：%s' % ('完整还原 ✅' if ok else 'FAIL ❌'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
