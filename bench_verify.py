#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 往返校验脚本 · 全量 SHA256

用法：
    python bench_verify.py <原始文件夹> <还原文件夹>

审计要求：
  - 目录集合、文件键集合、文件大小逐项比对；
  - **全量** SHA256 逐个比对（不是抽查）；
  - 任一不一致或枚举失败即判定 FAIL 并以非零退出码返回。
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


def _on_error(ex):
    raise ex


def walk(base):
    files, dirs = {}, set()
    for root, ds, fs in os.walk(base, onerror=_on_error):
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
            return 2

    try:
        fa, da = walk(src)
        fb, db = walk(dst)
    except OSError as ex:
        print('枚举失败，无法验证: %s' % ex)
        return 3

    missing_dirs = sorted(da - db)
    extra_dirs = sorted(db - da)
    missing_files = sorted(fa.keys() - fb.keys())
    extra_files = sorted(fb.keys() - fa.keys())
    common = sorted(fa.keys() & fb.keys())
    wrong_size = [k for k in common if fa[k] != fb[k]]
    candidates = [k for k in common if fa[k] == fb[k]]

    print('文件  %d / %d  %s' % (len(fa), len(fb), 'OK' if not missing_files and not extra_files else 'DIFF'))
    print('目录  %d / %d  %s' % (len(da), len(db), 'OK' if not missing_dirs and not extra_dirs else 'DIFF'))
    ba, bb = sum(fa.values()), sum(fb.values())
    print('字节  %s / %s  %s' % (format(ba, ','), format(bb, ','), 'OK' if ba == bb else 'DIFF'))
    for label, items in (('缺失目录', missing_dirs), ('多余目录', extra_dirs),
                         ('缺失文件', missing_files), ('多余文件', extra_files),
                         ('大小不一致', wrong_size)):
        if items:
            print('\n%s %d 个，例如:' % (label, len(items)))
            for k in items[:5]:
                print('  ' + k)

    print('\n全量 SHA256 比对（%d 个文件）…' % len(candidates))
    bad = []
    for i, rel in enumerate(candidates, 1):
        try:
            same = sha256_of(os.path.join(src, rel)) == sha256_of(os.path.join(dst, rel))
        except OSError as ex:
            print('  读取失败: %s (%s)' % (rel, ex))
            bad.append(rel)
            continue
        if not same:
            if len(bad) < 5:
                print('  不一致: %s' % rel)
            bad.append(rel)
        if i % 2000 == 0:
            print('  已比对 %d/%d' % (i, len(candidates)))

    print('\n内容不一致 %d 个' % len(bad))
    ok = (not missing_dirs and not extra_dirs and not missing_files and not extra_files
          and not wrong_size and not bad and ba == bb)
    print('结论：%s' % ('完整还原 ✅' if ok else 'FAIL ❌'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
