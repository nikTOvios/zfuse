#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse · Silesia 官方语料基准（带失败淘汰与还原校验）

用法：
    python bench_silesia.py <语料目录> [--exe build/zfuse-core.exe] [--seven 7z.exe]
                            [--threads 24] [--work <父目录>] [--skip-7z] [--skip-zstd]
                            [--compress-only] [--no-verify] [--standard]

两种口径：
    整目录  把整个语料目录压成一个归档 —— zfuse 的原生用法，与 7-Zip 的固体 .7z 对等
    逐文件  每个文件单独压成一个归档，再把 N 个归档的大小相加
            —— 公开的 Silesia 排行榜用的就是这个口径

约定：
    · 默认找脚本同目录下的 build/zfuse-core.exe（可用 --exe 覆盖）
    · 每轮在唯一的临时子目录里工作，绝不落在语料树内；--work 只作为父目录
    · 子进程返回码非 0 / 输出缺失 / 还原校验失败 都记为 FAIL 并让脚本退出非零
    · 第三方工具只有用户显式 --skip-7z / --skip-zstd 才记为 SKIP；找不到也算 FAIL
    · --compress-only 只测压缩不还原；--no-verify 还原但不比对内容
    · --standard 要求语料恰好是 Silesia 的 12 个文件、总计 211,938,580 字节
zstd 通过 Python 3.14 标准库 compression.zstd 调用，单线程，时间被低估。
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import time

CW = 0x08000000 if sys.platform == 'win32' else 0
SILESIA_NAMES = {'dickens', 'mozilla', 'mr', 'nci', 'ooffice', 'osdb', 'reymont',
                 'samba', 'sao', 'webster', 'x-ray', 'xml'}
SILESIA_TOTAL = 211938580


def sha256_file(path, chunk=1 << 20):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _raise(ex):
    raise ex


def walk_tree(base):
    dirs, files = set(), {}
    for root, ds, fs in os.walk(base, onerror=_raise):
        for d in ds:
            dirs.add(os.path.relpath(os.path.join(root, d), base).replace('\\', '/'))
        for f in fs:
            p = os.path.join(root, f)
            files[os.path.relpath(p, base).replace('\\', '/')] = os.path.getsize(p)
    return dirs, files


def rm(p):
    if os.path.isdir(p):
        shutil.rmtree(p, ignore_errors=True)
    elif os.path.exists(p):
        os.remove(p)


def run(cmd, timeout=7200):
    t0 = time.perf_counter()
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8',
                           errors='replace', creationflags=CW, timeout=timeout)
        return time.perf_counter() - t0, r.returncode, r.stdout, r.stderr
    except Exception as ex:
        class R:
            stdout = ''
            stderr = 'can not run: %s' % ex
        return time.perf_counter() - t0, -1, '', R.stderr


def list_corpus(corpus, standard):
    files = []
    for root, _ds, fs in os.walk(corpus, onerror=_raise):
        for f in fs:
            p = os.path.join(root, f)
            files.append((os.path.relpath(p, corpus).replace('\\', '/'), os.path.getsize(p)))
    files.sort()
    if standard:
        top = set(os.path.dirname(rel) or rel for rel, _ in files)
        # 要求全部位于语料根下，名字正好是 12 个
        if any('/' in rel for rel, _ in files):
            raise ValueError('standard 模式要求 12 个文件都在语料根目录下')
        if {rel for rel, _ in files} != SILESIA_NAMES:
            raise ValueError('standard 模式：文件名/数量与 Silesia 12 项不一致')
        total = sum(sz for _, sz in files)
        if total != SILESIA_TOTAL:
            raise ValueError('standard 模式：总字节 %d 与官方 %d 不一致' % (total, SILESIA_TOTAL))
    return files


def verify_tree(expected_hashes, dst_base):
    try:
        dirs, files = walk_tree(dst_base)
    except OSError as ex:
        return False, 'enumeration failed: %s' % ex
    exp_dirs = set()
    for rel in expected_hashes:
        parts = rel.split('/')[:-1]
        for i in range(1, len(parts) + 1):
            exp_dirs.add('/'.join(parts[:i]))
    exp_files = set(expected_hashes)
    if dirs != exp_dirs:
        return False, 'dirs differ: missing=%d extra=%d' % (len(exp_dirs - dirs), len(dirs - exp_dirs))
    if set(files) != exp_files:
        return False, 'files differ: missing=%d extra=%d' % (len(exp_files - set(files)), len(set(files) - exp_files))
    for rel, want in expected_hashes.items():
        if files[rel] != want[0]:
            return False, 'size differs: %s' % rel
        try:
            got = sha256_file(os.path.join(dst_base, rel))
        except OSError as ex:
            return False, 'read failed: %s (%s)' % (rel, ex)
        if got != want[1]:
            return False, 'content differs: %s' % rel
    return True, ''


def main():
    ap = argparse.ArgumentParser()
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument('corpus')
    ap.add_argument('--exe', default=os.path.join(here, 'build', 'zfuse-core.exe'))
    ap.add_argument('--seven', default='C:/Program Files/7-Zip/7z.exe')
    ap.add_argument('--threads', type=int, default=24)
    ap.add_argument('--work', default=None)
    ap.add_argument('--skip-7z', action='store_true')
    ap.add_argument('--skip-zstd', action='store_true')
    ap.add_argument('--compress-only', action='store_true')
    ap.add_argument('--no-verify', action='store_true')
    ap.add_argument('--standard', action='store_true')
    a = ap.parse_args()

    if a.threads < 1:
        print('--threads 必须 >= 1')
        return 2
    if not os.path.isfile(a.exe):
        print('找不到 zfuse-core：%s（用 --exe 指定）' % a.exe)
        return 2
    corpus = os.path.abspath(a.corpus)
    if not os.path.isdir(corpus):
        print('语料目录不存在: %s' % corpus)
        return 2
    try:
        files = list_corpus(corpus, a.standard)
    except (OSError, ValueError) as ex:
        print('语料枚举/校验失败: %s' % ex)
        return 2
    names = [rel for rel, _ in files]
    total = sum(sz for _, sz in files)
    print('语料：%d 个文件 / %d 字节' % (len(files), total))
    print('程序：%s  threads=%d' % (a.exe, a.threads))
    print('%-26s %14s %9s %10s %10s  %s' % ('配置', '输出字节', '压缩比', '压缩 s', '解压 s', '状态'))
    print('-' * 92)

    failures, skipped = [], []

    # 语料内容哈希（只算一次，供所有还原校验复用）
    want_hash = {}
    if not a.compress_only and not a.no_verify:
        try:
            for rel, sz in files:
                want_hash[rel] = (sz, sha256_file(os.path.join(corpus, rel)))
        except OSError as ex:
            print('读取语料失败: %s' % ex)
            return 2

    # 唯一工作目录，且不得落在语料树内
    parent = a.work or tempfile.gettempdir()
    if a.work:
        os.makedirs(a.work, exist_ok=True)
    parent_r = os.path.realpath(parent)
    corpus_r = os.path.realpath(corpus)
    try:
        if os.path.commonpath([parent_r, corpus_r]) == corpus_r:
            print('--work 目录不能位于语料目录内')
            return 2
    except ValueError:
        pass
    work = tempfile.mkdtemp(prefix='zfuse-bench-', dir=parent_r)
    try:
        perfile = os.path.join(work, 'perfile')
        src_for = {}
        for i, (rel, _sz) in enumerate(files):
            d = os.path.join(perfile, 'f%03d' % i)
            os.makedirs(d, exist_ok=True)
            src = os.path.join(corpus, rel)
            link = os.path.join(d, os.path.basename(rel))
            if not os.path.exists(link):
                try:
                    os.link(src, link)
                except OSError:
                    shutil.copy2(src, link)
            src_for[rel] = link

        def emit(label, size, ct, dt=None, status='OK'):
            print('%-26s %14d %8.4fx %10.2f %10s  %s' % (
                label, size, total / size if size else 0, ct,
                ('%.2f' % dt) if dt is not None else '-', status))
            sys.stdout.flush()

        def fail(label, msg):
            failures.append('%s: %s' % (label, msg))
            print('失败 %s %s' % (label, msg[-220:]))

        # ---- zfuse · 整目录 ----
        for lv in (1, 2, 3, 4, 5):
            label = 'zfuse L%d（整目录）' % lv
            out = os.path.join(work, 'sn%d.zp' % lv)
            rm(out)
            ct, rc, so, se = run([a.exe, 'c', corpus, out, str(a.threads), str(lv)])
            if rc != 0 or not os.path.exists(out) or os.path.getsize(out) <= 0:
                fail(label, 'compress: %s' % (se or so).strip()[-200:])
                continue
            size = os.path.getsize(out)
            if a.compress_only:
                emit(label, size, ct, None, 'OK(compress-only)')
                continue
            od = os.path.join(work, 'sn%d_out' % lv)
            rm(od)
            dt, rc2, so2, se2 = run([a.exe, 'd', out, od])
            if rc2 != 0:
                fail(label, 'extract: %s' % (se2 or so2).strip()[-200:])
                continue
            if not a.no_verify:
                ok, why = verify_tree(want_hash, od)
                if not ok:
                    fail(label, 'verify: %s' % why)
                    continue
            emit(label, size, ct, dt)
            rm(out); rm(od)

        # ---- zfuse · 逐文件 ----
        for lv in (1, 2, 3, 4, 5):
            label = 'zfuse L%d（逐文件）' % lv
            tot = 0
            ct = 0.0
            ok = True
            for rel, sz in files:
                out = os.path.join(work, 'sp.zp')
                rm(out)
                t, rc, so, se = run([a.exe, 'c', src_for[rel], out, str(a.threads), str(lv)])
                if rc != 0 or not os.path.exists(out):
                    fail(label, '%s compress: %s' % (rel, (se or so).strip()[-160:]))
                    ok = False
                    break
                tot += os.path.getsize(out)
                ct += t
                if not a.compress_only and not a.no_verify:
                    od = os.path.join(work, 'sp_out')
                    rm(od)
                    dt2, rc2, so2, se2 = run([a.exe, 'd', out, od])
                    if rc2 != 0:
                        fail(label, '%s extract: %s' % (rel, (se2 or so2).strip()[-160:]))
                        ok = False
                        break
                    got = os.path.join(od, os.path.basename(rel))
                    try:
                        good = os.path.isfile(got) and os.path.getsize(got) == sz and sha256_file(got) == want_hash[rel][1]
                    except OSError:
                        good = False
                    if not good:
                        fail(label, '%s verify mismatch' % rel)
                        ok = False
                        break
                    rm(od)
            rm(os.path.join(work, 'sp.zp'))
            if ok:
                emit(label, tot, ct, None)

        # ---- 7-Zip ----
        if a.skip_7z:
            skipped.append('7-Zip（--skip-7z）')
        elif not os.path.isfile(a.seven):
            fail('7-Zip', '未找到：%s（用 --seven 指定，或 --skip-7z 跳过）' % a.seven)
        else:
            for mx in (1, 3, 5, 9):
                label = '7-Zip -mx%d（整目录）' % mx
                out = os.path.join(work, 's7.7z')
                rm(out)
                ct, rc, so, se = run([a.seven, 'a', '-y', '-mmt=%d' % a.threads,
                                      '-t7z', '-mx%d' % mx, out, corpus])
                if rc != 0 or not os.path.exists(out) or os.path.getsize(out) <= 0:
                    fail(label, 'compress: %s' % (se or so).strip()[-200:])
                    continue
                size = os.path.getsize(out)
                if a.compress_only:
                    emit(label, size, ct, None, 'OK(compress-only)')
                    continue
                od = os.path.join(work, 's7_out')
                rm(od)
                dt, rc2, so2, se2 = run([a.seven, 'x', '-y', '-mmt=%d' % a.threads,
                                         out, '-o' + od])
                if rc2 != 0:
                    fail(label, 'extract: %s' % (se2 or so2).strip()[-200:])
                    continue
                if not a.no_verify:
                    root = os.path.join(od, os.path.basename(corpus))
                    base = root if os.path.isdir(root) else od
                    ok, why = verify_tree(want_hash, base)
                    if not ok:
                        fail(label, 'verify: %s' % why)
                        continue
                emit(label, size, ct, dt)
                rm(out); rm(od)

            for mx in (1, 3, 5, 9):
                label = '7-Zip -mx%d（逐文件）' % mx
                tot = 0
                ct = 0.0
                ok = True
                for rel, sz in files:
                    out = os.path.join(work, 's7f.7z')
                    rm(out)
                    t, rc, so, se = run([a.seven, 'a', '-y', '-mmt=%d' % a.threads,
                                         '-t7z', '-mx%d' % mx, out, src_for[rel]])
                    if rc != 0 or not os.path.exists(out):
                        fail(label, '%s compress: %s' % (rel, (se or so).strip()[-160:]))
                        ok = False
                        break
                    tot += os.path.getsize(out)
                    ct += t
                    if not a.compress_only and not a.no_verify:
                        od = os.path.join(work, 's7f_out')
                        rm(od)
                        dt2, rc2, so2, se2 = run([a.seven, 'x', '-y', '-mmt=%d' % a.threads,
                                                  out, '-o' + od])
                        if rc2 != 0:
                            fail(label, '%s extract: %s' % (rel, (se2 or so2).strip()[-160:]))
                            ok = False
                            break
                        found = None
                        for r2, _d, fs2 in os.walk(od):
                            if os.path.basename(rel) in fs2:
                                found = os.path.join(r2, os.path.basename(rel))
                                break
                        try:
                            good = (found is not None and os.path.getsize(found) == sz
                                    and sha256_file(found) == want_hash[rel][1])
                        except OSError:
                            good = False
                        if not good:
                            fail(label, '%s verify mismatch' % rel)
                            ok = False
                            break
                        rm(od)
                rm(os.path.join(work, 's7f.7z'))
                if ok:
                    emit(label, tot, ct, None)

        # ---- zstd ----
        if a.skip_zstd:
            skipped.append('zstd（--skip-zstd）')
        else:
            try:
                from compression import zstd
            except ImportError:
                fail('zstd', '当前 Python 没有 compression.zstd（需 3.14+）')
            else:
                print('zstd %s，单线程' % zstd.zstd_version)
                for lv in (1, 3, 9, 19):
                    label = 'zstd -%d（逐文件，单线程）' % lv
                    tot = 0
                    ct = 0.0
                    ok = True
                    for rel, sz in files:
                        out = os.path.join(work, 'sz.zst')
                        rm(out)
                        try:
                            t0 = time.perf_counter()
                            with zstd.open(out, 'wb', level=lv) as fo, \
                                    open(os.path.join(corpus, rel), 'rb') as fi:
                                shutil.copyfileobj(fi, fo, 1 << 22)
                            ct += time.perf_counter() - t0
                            tot += os.path.getsize(out)
                            if not a.no_verify:
                                h = hashlib.sha256()
                                with zstd.open(out, 'rb') as fz:
                                    while True:
                                        b = fz.read(1 << 20)
                                        if not b:
                                            break
                                        h.update(b)
                                if h.hexdigest() != want_hash[rel][1]:
                                    fail(label, '%s decompressed hash mismatch' % rel)
                                    ok = False
                                    break
                        except Exception as ex:
                            fail(label, '%s: %s' % (rel, ex))
                            ok = False
                            break
                    rm(os.path.join(work, 'sz.zst'))
                    if ok:
                        emit(label, tot, ct, None)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print()
    for s in skipped:
        print('SKIP  %s' % s)
    if failures:
        print('FAIL %d 项：' % len(failures))
        for f in failures:
            print('  ' + f)
        return 1
    print('全部配置完成')
    return 0


if __name__ == '__main__':
    sys.exit(main())
