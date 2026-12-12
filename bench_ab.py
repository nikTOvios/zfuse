#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 基准复现脚本 · 交替 A/B

用法：
    python bench_ab.py <待压缩文件夹> <程序A> <线程A> <程序B> <线程B> [轮数]

要点（本项目踩过的坑）：
  1. 两种配置**交替执行**，让磁盘缓存状态对双方一致，否则会得出相反结论；
  2. 每配置多轮取**最小值**，消除后台干扰；
  3. 输出体积与耗时同时报，缺一不可。
"""
import os, sys, subprocess, time

CW = 0x08000000 if sys.platform == 'win32' else 0


def run_once(exe, src, out, thr):
    if os.path.exists(out):
        os.remove(out)
    t0 = time.perf_counter()
    subprocess.run([exe, 'c', src, out, thr], capture_output=True,
                   timeout=86400, creationflags=CW)
    dt = time.perf_counter() - t0
    sz = os.path.getsize(out) if os.path.exists(out) else 0
    if os.path.exists(out):
        os.remove(out)
    return dt, sz


def main():
    if len(sys.argv) < 6:
        print(__doc__)
        return 1
    src = sys.argv[1]
    a_exe, a_thr = sys.argv[2], sys.argv[3]
    b_exe, b_thr = sys.argv[4], sys.argv[5]
    rep = int(sys.argv[6]) if len(sys.argv) > 6 else 5

    total = 0
    for r, _, fs in os.walk(src):
        for f in fs:
            try:
                total += os.path.getsize(os.path.join(r, f))
            except Exception:
                pass
    print('数据集 %s 字节' % format(total, ','))
    print('%d 轮交替执行…' % rep)

    ta, tb = [], []
    sa = sb = 0
    tmp = os.path.join(os.path.dirname(os.path.abspath(__file__)), '_ab_tmp.bin')
    for i in range(rep):
        d, s = run_once(a_exe, src, tmp, a_thr)
        ta.append(d); sa = s
        print('  轮%d A %.2fs' % (i + 1, d))
        d, s = run_once(b_exe, src, tmp, b_thr)
        tb.append(d); sb = s
        print('  轮%d B %.2fs' % (i + 1, d))

    ba, bb = min(ta), min(tb)
    print('\n%-6s %14s %9s %8s' % ('配置', '输出', '压缩比', '最快耗时'))
    print('-' * 42)
    print('%-6s %14s %8.4fx %7.2fs' % ('A', format(sa, ','), total / sa, ba))
    print('%-6s %14s %8.4fx %7.2fs' % ('B', format(sb, ','), total / sb, bb))
    print('\nB 相对 A：体积 %+.2f%%，耗时 %+.1f%%' % (
        (sa - sb) / sa * 100, (bb / ba - 1) * 100))
    return 0


if __name__ == '__main__':
    sys.exit(main())
