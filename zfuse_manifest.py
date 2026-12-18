#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 旁路清单：创建后验证（记录路径 / 类型 / 大小 / SHA-256）

用法：
    python zfuse_manifest.py make <文件夹|文件> <manifest.json>
    python zfuse_manifest.py check <manifest.json> <文件夹|文件>

说明：
  · 清单是独立 JSON：记录相对路径、目录、大小与全量 SHA-256；
  · 清单会暴露文件名，请与归档一并妥善保存（不建议放到不可信位置）；
  · 它验证的是“还原树与生成清单时的源树逐项一致”。若扫描源树时本身漏了文件，
    清单发现不了 —— 生成阶段会报告枚举错误并退出，不会悄悄写半份清单；
  · 退出码：0 一致；1 有差异/缺失/多余/被改；2 参数或读取/枚举错误。
"""
import sys, os, json, hashlib

CHUNK = 1 << 20


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _raise(ex):
    raise ex


def scan(root):
    if os.path.isfile(root):
        name = os.path.basename(root)
        return {'version': 1, 'root_kind': 'file', 'root_name': name,
                'dirs': [],
                'files': {name: {'size': os.path.getsize(root), 'sha256': sha256_file(root)}}}
    if os.path.isdir(root):
        dirs, files = [], {}
        for dp, dn, fn in os.walk(root, onerror=_raise):
            for d in dn:
                dirs.append(os.path.relpath(os.path.join(dp, d), root).replace('\\', '/'))
            for f in fn:
                p = os.path.join(dp, f)
                rel = os.path.relpath(p, root).replace('\\', '/')
                files[rel] = {'size': os.path.getsize(p), 'sha256': sha256_file(p)}
        dirs.sort()
        return {'version': 1, 'root_kind': 'dir',
                'root_name': os.path.basename(os.path.normpath(os.path.abspath(root))),
                'dirs': dirs, 'files': files}
    raise OSError('path not found: %s' % root)


def walk_target(target, kind):
    if kind == 'file':
        if not os.path.isfile(target):
            return set(), {}
        name = os.path.basename(target)
        return set(), {name: {'size': os.path.getsize(target), 'sha256': sha256_file(target)}}
    if not os.path.isdir(target):
        return None, None
    dirs, files = set(), {}
    for dp, dn, fn in os.walk(target, onerror=_raise):
        for d in dn:
            dirs.add(os.path.relpath(os.path.join(dp, d), target).replace('\\', '/'))
        for f in fn:
            p = os.path.join(dp, f)
            rel = os.path.relpath(p, target).replace('\\', '/')
            files[rel] = {'size': os.path.getsize(p), 'sha256': sha256_file(p)}
    return dirs, files


def check(man, target):
    if not isinstance(man, dict) or man.get('version') != 1:
        raise ValueError('unsupported manifest')
    kind = man.get('root_kind')
    if kind not in ('file', 'dir'):
        raise ValueError('bad root_kind')
    exp_dirs = set(man.get('dirs') or [])
    exp_files = man.get('files') or {}
    if not isinstance(exp_files, dict):
        raise ValueError('bad files table')

    if kind == 'file':
        if not os.path.isfile(target):
            return False, ['target file missing']
        name = os.path.basename(target)
        if name not in exp_files:
            return False, ['file name differs: expected %s got %s' % (man.get('root_name'), name)]
        if man.get('root_name') and name != man.get('root_name'):
            return False, ['file name differs: expected %s got %s' % (man.get('root_name'), name)]
        got_dirs, got_files = walk_target(target, 'file')
    else:
        if not os.path.isdir(target):
            return False, ['target directory missing']
        try:
            got_dirs, got_files = walk_target(target, 'dir')
        except OSError as ex:
            return False, ['enumeration failed: %s' % ex]

    problems = []
    for d in sorted(exp_dirs - got_dirs):
        problems.append('missing dir: ' + d)
    for d in sorted(got_dirs - exp_dirs):
        problems.append('extra dir: ' + d)
    for f in sorted(set(exp_files) - set(got_files)):
        problems.append('missing file: ' + f)
    for f in sorted(set(got_files) - set(exp_files)):
        problems.append('extra file: ' + f)
    for f in sorted(set(exp_files) & set(got_files)):
        ef, gf = exp_files[f], got_files[f]
        if not isinstance(ef, dict):
            problems.append('bad manifest entry: ' + f)
            continue
        if ef.get('size') != gf['size']:
            problems.append('size differs: %s (%s != %s)' % (f, gf['size'], ef.get('size')))
        elif ef.get('sha256') != gf['sha256']:
            problems.append('content differs: ' + f)
    return (not problems), problems


def main(argv):
    if len(argv) != 4 or argv[1] not in ('make', 'check'):
        print(__doc__)
        return 2
    cmd, a, b = argv[1], argv[2], argv[3]
    if cmd == 'make':
        try:
            man = scan(a)
            with open(b, 'w', encoding='utf-8') as f:
                json.dump(man, f, ensure_ascii=False, indent=1)
        except OSError as ex:
            print('生成清单失败: %s' % ex)
            return 2
        print('manifest written: %s (%d dirs, %d files)' % (b, len(man['dirs']), len(man['files'])))
        return 0
    try:
        with open(a, 'r', encoding='utf-8') as f:
            man = json.load(f)
        ok, problems = check(man, b)
    except (OSError, ValueError) as ex:
        print('读取清单/校验失败: %s' % ex)
        return 2
    if ok:
        print('OK: matches manifest')
        return 0
    print('MISMATCH %d 项:' % len(problems))
    for p in problems[:20]:
        print('  ' + p)
    if len(problems) > 20:
        print('  ...')
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
