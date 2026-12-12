#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse · Silesia 官方语料基准

用法：
    python bench_silesia.py <语料目录> [--exe zfuse-core.exe] [--seven 7z.exe]
                            [--threads 24] [--work <临时目录>] [--skip-7z] [--skip-zstd]

两种口径：
    整目录  把整个语料目录压成一个归档 —— zfuse 的原生用法，与 7-Zip 的固体 .7z 对等
    逐文件  每个文件单独压成一个归档，再把 N 个归档的大小相加
            —— 公开的 Silesia 排行榜用的就是这个口径

zstd 通过 Python 3.14 标准库 compression.zstd 调用，单线程，时间被低估。
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time

CW = 0x08000000 if sys.platform == 'win32' else 0


def dir_stats(path):
    n = 0
    total = 0
    for root, _dirs, files in os.walk(path):
        for f in files:
            n += 1
            total += os.path.getsize(os.path.join(root, f))
    return n, total


def rm(p):
    if os.path.isdir(p):
        shutil.rmtree(p, ignore_errors=True)
    elif os.path.exists(p):
        os.remove(p)


def run(cmd, timeout=7200):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True,
                       creationflags=CW, timeout=timeout)
    return time.perf_counter() - t0, r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('corpus')
    ap.add_argument('--exe', default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), 'zfuse-core.exe'))
    ap.add_argument('--seven', default='C:/Program Files/7-Zip/7z.exe')
    ap.add_argument('--threads', type=int, default=24)
    ap.add_argument('--work', default=None)
    ap.add_argument('--skip-7z', action='store_true')
    ap.add_argument('--skip-zstd', action='store_true')
    a = ap.parse_args()

    corpus = os.path.abspath(a.corpus)
    nfiles, total = dir_stats(corpus)
    names = sorted(f for f in os.listdir(corpus)
                   if os.path.isfile(os.path.join(corpus, f)))
    print('语料：%d 个文件 / %d 字节' % (nfiles, total))
    print('%-26s %14s %9s %10s %10s' % ('配置', '输出字节', '压缩比', '压缩 s', '解压 s'))
    print('-' * 76)

    work = a.work or tempfile.mkdtemp(prefix='zfuse-bench-')
    os.makedirs(work, exist_ok=True)
    try:
        # 逐文件口径需要「每个文件一个目录」，优先用硬链接避免复制
        perfile = os.path.join(work, 'perfile')
        for f in names:
            d = os.path.join(perfile, f)
            os.makedirs(d, exist_ok=True)
            link = os.path.join(d, f)
            if not os.path.exists(link):
                try:
                    os.link(os.path.join(corpus, f), link)
                except OSError:
                    shutil.copy2(os.path.join(corpus, f), link)

        def emit(label, size, ct, dt=None):
            print('%-26s %14d %8.4fx %10.2f %10s' % (
                label, size, total / size if size else 0, ct,
                ('%.2f' % dt) if dt is not None else '-'))
            sys.stdout.flush()

        # ---- zfuse · 整目录 ----
        for lv in (1, 2, 3, 4, 5):
            out = os.path.join(work, 'sn%d.zp' % lv)
            rm(out)
            ct, r = run([a.exe, 'c', corpus, out, str(a.threads), str(lv)])
            if r.returncode != 0 or not os.path.exists(out):
                print('zfuse L%d 失败：%s' % (lv, (r.stderr or r.stdout)[-200:]))
                continue
            size = os.path.getsize(out)
            od = os.path.join(work, 'sn%d_out' % lv)
            rm(od)
            dt, r2 = run([a.exe, 'd', out, od])
            emit('zfuse L%d（整目录）' % lv, size, ct,
                 dt if r2.returncode == 0 else None)
            rm(out)
            rm(od)

        # ---- zfuse · 逐文件 ----
        for lv in (1, 2, 3, 4, 5):
            tot = 0
            ct = 0.0
            ok = True
            for f in names:
                out = os.path.join(work, 'sp.zp')
                rm(out)
                t, r = run([a.exe, 'c', os.path.join(perfile, f), out,
                            str(a.threads), str(lv)])
                if r.returncode != 0 or not os.path.exists(out):
                    print('zfuse L%d %s 失败' % (lv, f))
                    ok = False
                    break
                tot += os.path.getsize(out)
                ct += t
            rm(os.path.join(work, 'sp.zp'))
            if ok:
                emit('zfuse L%d（逐文件）' % lv, tot, ct)

        # ---- 7-Zip ----
        if not a.skip_7z:
            if not os.path.isfile(a.seven):
                print('未找到 7-Zip：%s（用 --seven 指定，或 --skip-7z 跳过）' % a.seven)
            else:
                for mx in (1, 3, 5, 9):
                    out = os.path.join(work, 's7.7z')
                    rm(out)
                    ct, r = run([a.seven, 'a', '-y', '-mmt=%d' % a.threads,
                                 '-t7z', '-mx%d' % mx, out, corpus])
                    if r.returncode != 0 or not os.path.exists(out):
                        print('7-Zip -mx%d 失败：%s' % (mx, (r.stderr or r.stdout)[-200:]))
                        continue
                    size = os.path.getsize(out)
                    od = os.path.join(work, 's7_out')
                    rm(od)
                    dt, r2 = run([a.seven, 'x', '-y', '-mmt=%d' % a.threads,
                                  out, '-o' + od])
                    emit('7-Zip -mx%d（整目录）' % mx, size, ct,
                         dt if r2.returncode == 0 else None)
                    rm(out)
                    rm(od)

                for mx in (1, 3, 5, 9):
                    tot = 0
                    ct = 0.0
                    ok = True
                    for f in names:
                        out = os.path.join(work, 's7f.7z')
                        rm(out)
                        t, r = run([a.seven, 'a', '-y', '-mmt=%d' % a.threads,
                                    '-t7z', '-mx%d' % mx, out,
                                    os.path.join(perfile, f)])
                        if r.returncode != 0 or not os.path.exists(out):
                            print('7-Zip -mx%d %s 失败' % (mx, f))
                            ok = False
                            break
                        tot += os.path.getsize(out)
                        ct += t
                    rm(os.path.join(work, 's7f.7z'))
                    if ok:
                        emit('7-Zip -mx%d（逐文件）' % mx, tot, ct)

        # ---- zstd ----
        if not a.skip_zstd:
            try:
                from compression import zstd
            except ImportError:
                print('当前 Python 没有 compression.zstd（需 3.14+），跳过 zstd')
            else:
                print('zstd %s，单线程' % zstd.zstd_version)
                for lv in (1, 3, 9, 19):
                    tot = 0
                    ct = 0.0
                    for f in names:
                        out = os.path.join(work, 'sz.zst')
                        rm(out)
                        t0 = time.perf_counter()
                        with zstd.open(out, 'wb', level=lv) as fo, \
                                open(os.path.join(corpus, f), 'rb') as fi:
                            shutil.copyfileobj(fi, fo, 1 << 22)
                        ct += time.perf_counter() - t0
                        tot += os.path.getsize(out)
                    rm(os.path.join(work, 'sz.zst'))
                    emit('zstd -%d（逐文件，单线程）' % lv, tot, ct)
    finally:
        if a.work is None:
            shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
