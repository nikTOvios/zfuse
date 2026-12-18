#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 基准复现脚本 · 交替 A/B（带档位、失败淘汰与摘要校验）

用法：
    python bench_ab.py <待压缩文件夹> <exeA> <线程A> <档位A> <exeB> <线程B> <档位B> [轮数]

要点：
  1. 两种配置**交替执行**（每轮 AB / BA 轮换顺序），让磁盘缓存状态对双方公平；
  2. 每配置多轮取**最小值**，且耗时/大小/摘要必须来自同一条有效记录；
  3. 子进程返回码非 0、输出缺失/为空、大小 <= 0、摘要不一致都判为无效样本并标记失败，
     不参与汇总，也不做除零；存在无效样本时脚本以非零退出。
"""
import os, sys, subprocess, time, hashlib, tempfile, shutil

CW = 0x08000000 if sys.platform == 'win32' else 0


def sha256_of(path, chunk=1 << 20):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def run_once(exe, src, out, thr, level):
    if os.path.exists(out):
        os.remove(out)
    rec = {'exe': exe, 'threads': thr, 'level': level, 'ok': False, 'time': None,
           'size': 0, 'sha256': '', 'error': ''}
    t0 = time.perf_counter()
    try:
        p = subprocess.run([exe, 'c', src, out, str(thr), str(level)],
                           capture_output=True, text=True, encoding='utf-8',
                           errors='replace', timeout=86400, creationflags=CW)
    except Exception as ex:
        rec['error'] = 'can not run: %s' % ex
        return rec
    rec['time'] = time.perf_counter() - t0
    if p.returncode != 0:
        rec['error'] = 'exit %d: %s' % (p.returncode, (p.stderr or p.stdout).strip()[-200:])
        return rec
    if not os.path.exists(out) or os.path.getsize(out) <= 0:
        rec['error'] = 'output missing or empty'
        return rec
    rec['size'] = os.path.getsize(out)
    rec['sha256'] = sha256_of(out)
    rec['ok'] = True
    if os.path.exists(out):
        os.remove(out)
    return rec


def source_total(src):
    if os.path.isfile(src):
        return os.path.getsize(src)
    total = 0
    for root, _dirs, files in os.walk(src, onerror=lambda e: (_ for _ in ()).throw(e)):
        for f in files:
            total += os.path.getsize(os.path.join(root, f))
    return total


def main():
    if len(sys.argv) not in (8, 9):
        print(__doc__)
        return 1
    src = sys.argv[1]
    a_exe, a_thr, a_lv = sys.argv[2], sys.argv[3], sys.argv[4]
    b_exe, b_thr, b_lv = sys.argv[5], sys.argv[6], sys.argv[7]
    try:
        rep = int(sys.argv[8]) if len(sys.argv) > 8 else 5
        a_thr_i, a_lv_i = int(a_thr), int(a_lv)
        b_thr_i, b_lv_i = int(b_thr), int(b_lv)
    except ValueError:
        print('线程数/档位/轮数必须是整数')
        return 1
    if rep < 1 or a_thr_i < 1 or b_thr_i < 1 or not (1 <= a_lv_i <= 5) or not (1 <= b_lv_i <= 5):
        print('线程数 >= 1，档位 1..5，轮数 >= 1')
        return 1
    if not os.path.exists(src):
        print('源路径不存在: %s' % src)
        return 1
    for exe in (a_exe, b_exe):
        if not os.path.isfile(exe):
            print('找不到程序: %s' % exe)
            return 1

    total = source_total(src)
    print('数据集 %s 字节' % format(total, ','))
    print('A: %s  threads=%d level=%d' % (a_exe, a_thr_i, a_lv_i))
    print('B: %s  threads=%d level=%d' % (b_exe, b_thr_i, b_lv_i))
    print('%d 轮交替执行（AB / BA 轮换）…' % rep)

    work = tempfile.mkdtemp(prefix='zfuse-ab-')
    tmp = os.path.join(work, 'out.zp')
    ra, rb = [], []
    try:
        for i in range(rep):
            order = [('A', a_exe, a_thr_i, a_lv_i, ra), ('B', b_exe, b_thr_i, b_lv_i, rb)]
            if i % 2 == 1:
                order.reverse()
            for tag, exe, thr, lv, bag in order:
                rec = run_once(exe, src, tmp, thr, lv)
                rec['round'] = i + 1
                bag.append(rec)
                if rec['ok']:
                    print('  轮%d %s %.3fs size=%d sha=%s' % (i + 1, tag, rec['time'], rec['size'], rec['sha256'][:16]))
                else:
                    print('  轮%d %s INVALID: %s' % (i + 1, tag, rec['error']))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    bad_total = 0
    for tag, bag in (('A', ra), ('B', rb)):
        good = [r for r in bag if r['ok']]
        shas = set(r['sha256'] for r in good)
        if good and len(shas) > 1:
            print('警告：配置 %s 多轮输出摘要不一致（编码可能不确定）' % tag)
        if len(good) != len(bag) or len(shas) > 1:
            bad_total += 1

    good_a = [r for r in ra if r['ok']]
    good_b = [r for r in rb if r['ok']]
    if not good_a or not good_b:
        print('\n至少一个配置没有有效样本，无法比较（A 有效 %d/%d，B 有效 %d/%d）' %
              (len(good_a), len(ra), len(good_b), len(rb)))
        return 2
    best_a = min(good_a, key=lambda r: r['time'])
    best_b = min(good_b, key=lambda r: r['time'])
    sa, sb = best_a['size'], best_b['size']
    ba, bb = best_a['time'], best_b['time']
    if total and sa and sb:
        print('\n%-6s %14s %9s %8s %s' % ('配置', '输出', '压缩比', '最快耗时', '摘要'))
        print('-' * 72)
        print('%-6s %14s %8.4fx %7.2fs %s' % ('A', format(sa, ','), total / sa, ba, best_a['sha256'][:16]))
        print('%-6s %14s %8.4fx %7.2fs %s' % ('B', format(sb, ','), total / sb, bb, best_b['sha256'][:16]))
        print('\nB 相对 A：体积 %+.2f%%，耗时 %+.1f%%' % ((sa - sb) / sa * 100, (bb / ba - 1) * 100))
    else:
        print('\n输出大小为 0 或数据集为空，跳过比率/百分比')
    if bad_total or any(len([r for r in bag if not r['ok']]) for bag in (ra, rb)):
        print('存在无效或不确定样本，结果不可直接采信')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
