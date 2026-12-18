#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse GUI —— English-first bilingual (English / 简体中文) interface with a Settings window.

  python zfuse_gui.py              open the window
  python zfuse_gui.py --selftest   headless self-test (finds engines, runs real archives)

Drives zfuse-core.exe (.zp archives, five levels) and zfuse-pack.exe (.pak archives, no compression).
The password is passed to child processes only through the ZFUSE_PASS environment variable.
Settings are stored in %APPDATA%/zfuse/settings.json (language, default level/threads, confirmations).
"""
import os, sys, time, subprocess, threading, queue, json, glob, shutil, tempfile
import tkinter as tk
from tkinter import ttk, filedialog, messagebox, simpledialog

# --------------------------------------------------------------------------- paths / constants
def base_dir():
    if getattr(sys, 'frozen', False):
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))

HERE = base_dir()
CORE_NAME = 'zfuse-core.exe'
PACK_NAME = 'zfuse-pack.exe'
CW = 0x08000000 if sys.platform == 'win32' else 0

# palette
BG = '#eef2f7'
CARD = '#ffffff'
INK = '#0f172a'
MUT = '#64748b'
LINE = '#dbe3ec'
ACCENT = '#2563eb'
ACCENT_D = '#1d4ed8'
ACCENT_SOFT = '#dbeafe'
GOOD = '#059669'
BAD = '#dc2626'
WARN = '#b45309'
NAVY = '#0f172a'
DARK = '#0f172a'
DARK_INK = '#e2e8f0'
CARD_ALT = '#f8fafc'

UI_FONT = ('Microsoft YaHei UI', 10)
UI_FONT_SMALL = ('Microsoft YaHei UI', 9)
UI_FONT_B = ('Microsoft YaHei UI', 10, 'bold')
TITLE_FONT = ('Microsoft YaHei UI', 18, 'bold')
METRIC_FONT = ('Microsoft YaHei UI', 14, 'bold')
MONO_FONT = ('Consolas', 9)

LEVELS = [
    ('1', 'lv1_name', 'lv1_desc'),
    ('2', 'lv2_name', 'lv2_desc'),
    ('3', 'lv3_name', 'lv3_desc'),
    ('4', 'lv4_name', 'lv4_desc'),
    ('5', 'lv5_name', 'lv5_desc'),
]

# --------------------------------------------------------------------------- i18n
I18N = {
    'window_title': {'en': 'zfuse — lossless compressor', 'zh': 'zfuse — 无损压缩器'},
    'tagline': {'en': 'Lossless archiver for file trees', 'zh': '为文件树设计的无损压缩器'},
    'btn_settings': {'en': 'Settings', 'zh': '设置'},
    'status_ready': {'en': 'Ready', 'zh': '就绪'},
    'status_running': {'en': 'Working…', 'zh': '运行中…'},
    'status_cancelling': {'en': 'Cancelling…', 'zh': '正在取消…'},
    'status_done': {'en': 'Done', 'zh': '完成'},
    'status_failed': {'en': 'Failed', 'zh': '失败'},
    'status_stopped': {'en': 'Stopped', 'zh': '已停止'},

    'card_source': {'en': 'SOURCE & DESTINATION', 'zh': '源与目标'},
    'lbl_source': {'en': 'Source', 'zh': '源路径'},
    'lbl_dest': {'en': 'Destination', 'zh': '目标'},
    'btn_folder': {'en': 'Folder…', 'zh': '文件夹'},
    'btn_file': {'en': 'File…', 'zh': '文件'},
    'btn_save_as': {'en': 'Save as…', 'zh': '另存为…'},
    'btn_out_dir': {'en': 'Folder…', 'zh': '目录'},
    'ph_source': {'en': 'Folder or file to compress — or an archive to extract', 'zh': '要压缩的文件夹或文件，或要解压的归档'},
    'ph_dest': {'en': 'Output archive (.zp / .pak) or extraction folder', 'zh': '输出归档（.zp / .pak）或解压目录'},
    'scan_scanning': {'en': 'Scanning files…', 'zh': '正在统计文件…'},
    'scan_partial': {'en': 'Scanning… {n} items · {size}', 'zh': '正在统计文件，已找到 {n} 项 · {size}'},
    'scan_done': {'en': '{n} files · {size}', 'zh': '已扫描 {n} 个文件 · {size}'},
    'scan_failed': {'en': 'Scan failed: {msg}', 'zh': '统计失败：{msg}'},

    'card_options': {'en': 'OPTIONS', 'zh': '参数'},
    'lbl_engine': {'en': 'Engine', 'zh': '程序'},
    'seg_core': {'en': 'Compress · core', 'zh': '压缩 · core'},
    'seg_pack': {'en': 'Pack only · pack', 'zh': '只打包 · pack'},
    'lbl_level': {'en': 'Level', 'zh': '档位'},
    'lbl_threads': {'en': 'Threads', 'zh': '线程'},
    'threads_hint': {'en': '1–24', 'zh': '1–24'},
    'lbl_password': {'en': 'Password', 'zh': '密码'},
    'chk_show_pw': {'en': 'Show', 'zh': '显示'},
    'pw_encrypt_hint': {'en': 'Encryption on: archives will be {kind} (AES-256-CTR + HMAC-SHA256, PBKDF2 600k). A lost password cannot be recovered.', 'zh': '将生成加密归档（{kind}，AES-256-CTR + HMAC-SHA256，PBKDF2 600k 轮）。忘记密码无法恢复。'},
    'pw_empty_hint': {'en': 'Leave empty for no encryption. For encrypted archives enter the password here or you will be prompted.', 'zh': '留空 = 不加密；解压加密归档时在此填写口令，留空会弹窗询问。'},
    'pack_no_level': {'en': 'zfuse-pack only packs (no compression) — there is no level.', 'zh': 'zfuse-pack 只打包不压缩，没有档位。'},
    'lv1_name': {'en': 'L1 · Fast', 'zh': 'L1 极速'},
    'lv2_name': {'en': 'L2 · Balanced', 'zh': 'L2 均衡'},
    'lv3_name': {'en': 'L3 · High', 'zh': 'L3 高压缩'},
    'lv4_name': {'en': 'L4 · Extreme', 'zh': 'L4 极限'},
    'lv5_name': {'en': 'L5 · Optimal', 'zh': 'L5 最优解析'},
    'lv1_desc': {'en': '2 MB blocks · hash chain · 4-way Huffman · fastest', 'zh': '2 MB 块 · 哈希链 · 四路 Huffman · 最快'},
    'lv2_desc': {'en': '2 MB blocks · BT4 · range coder', 'zh': '2 MB 块 · BT4 · 区间编码'},
    'lv3_desc': {'en': '4 MB blocks · 4 MB window', 'zh': '4 MB 块 · 4 MB 窗口'},
    'lv4_desc': {'en': '16 MB blocks · 16 MB window · BWT', 'zh': '16 MB 块 · 16 MB 窗口 · BWT'},
    'lv5_desc': {'en': '4 MB blocks · price-driven optimal parse · BWT', 'zh': '4 MB 块 · 价格驱动最优解析 · BWT'},
    'lbl_missing': {'en': 'Missing: {names} — put the exe next to this program (ZFUSE_BIN only in source mode)', 'zh': '找不到：{names}（把 exe 放到本程序同目录；源码运行时才可用环境变量 ZFUSE_BIN）'},

    'btn_compress': {'en': 'Compress', 'zh': '开始压缩'},
    'btn_extract': {'en': 'Extract', 'zh': '解压'},
    'btn_stop': {'en': 'Stop', 'zh': '停止'},

    'res_original': {'en': 'Original size', 'zh': '原始大小'},
    'res_output': {'en': 'Archive size', 'zh': '压缩后'},
    'res_ratio': {'en': 'Ratio', 'zh': '压缩比'},
    'res_saved': {'en': 'Saved', 'zh': '节省'},
    'res_speed': {'en': 'Speed', 'zh': '速度'},
    'res_time': {'en': 'Elapsed', 'zh': '耗时'},
    'dash': {'en': '—', 'zh': '—'},

    'card_log': {'en': 'LOG', 'zh': '日志'},
    'card_results': {'en': 'RESULT', 'zh': '结果'},
    'card_actions': {'en': 'ACTIONS', 'zh': '操作'},

    # dialogs & log lines
    'dlg_missing_title': {'en': 'zfuse', 'zh': 'zfuse'},
    'dlg_missing_exe': {'en': 'Cannot find {name}', 'zh': '找不到 {name}'},
    'dlg_need_src': {'en': 'Choose a folder or file to compress', 'zh': '请选择要压缩的文件夹或文件'},
    'dlg_need_dst': {'en': 'Enter an output archive path', 'zh': '请填写输出归档路径'},
    'dlg_dst_is_dir': {'en': 'The destination is a folder — enter an archive file name', 'zh': '输出路径是目录，请改成归档文件名'},
    'dlg_confirm_overwrite_title': {'en': 'Overwrite?', 'zh': '覆盖确认'},
    'dlg_confirm_overwrite': {'en': 'The destination already exists:\n{dst}\n\nOverwrite it? The old file is replaced only after compression succeeds.', 'zh': '目标已存在：\n{dst}\n\n覆盖它吗？（只有压缩成功才会替换旧文件）'},
    'dlg_arch_src': {'en': 'Select the archive file as Source first', 'zh': '请把「源路径」选成要解压的归档文件'},
    'dlg_not_archive': {'en': 'Not a zfuse archive (expected ZPK2 / ZPK3 / PACK1 / PAK2)', 'zh': '这不是 zfuse 归档（文件头不是 ZPK2/ZPK3/PACK1/PAK2）'},
    'dlg_dst_file': {'en': 'The destination is a file — choose an output folder', 'zh': '目标路径是文件，请改成输出目录'},
    'dlg_confirm_merge_title': {'en': 'Merge into non-empty folder?', 'zh': '合并到非空目录？'},
    'dlg_confirm_merge': {'en': 'The destination folder is not empty:\n{dir}\n\nNew files will be written into it and same-named files will be overwritten. A failure midway does not roll back already-written files. Continue?', 'zh': '目标目录非空：\n{dir}\n\n新文件会写入该目录，同名文件会被覆盖；中途失败不会回滚已写入的文件。继续吗？'},
    'dlg_pwd_title': {'en': 'Password required', 'zh': '需要密码'},
    'dlg_pwd_prompt': {'en': 'This archive is encrypted. Enter its password:', 'zh': '这是加密归档，请输入密码：'},
    'dlg_pwd_needed': {'en': 'An encrypted archive needs a password to extract', 'zh': '加密归档需要密码才能解压'},
    'log_compress': {'en': 'Compress: {src} → {dst}{enc}', 'zh': '压缩：{src} → {dst}{enc}'},
    'log_extract': {'en': 'Extract: {src} → {dst}{enc}', 'zh': '解压：{src} → {dst}{enc}'},
    'log_enc_suffix': {'en': '  (encrypted)', 'zh': '（加密）'},
    'log_enc_archive_suffix': {'en': '  (encrypted archive)', 'zh': '（加密归档）'},
    'log_done': {'en': 'Done', 'zh': '完成'},
    'log_extracted': {'en': 'Extracted to {dir}', 'zh': '已解压到 {dir}'},
    'log_cancelling': {'en': 'Cancelling… temporary objects are cleaned when the process exits', 'zh': '正在取消…进程结束后会清理临时对象'},
    'log_cancelled': {'en': 'Stopped', 'zh': '已停止'},
    'log_failed_compress': {'en': 'Compression failed (exit code {rc}); the existing file was not replaced', 'zh': '压缩失败（退出码 {rc}）；旧文件未被替换'},
    'log_failed_extract': {'en': 'Extraction failed (exit code {rc})', 'zh': '解压失败（退出码 {rc}）'},
    'log_error': {'en': 'Error: {msg}', 'zh': '异常：{msg}'},
    'st_stopped': {'en': 'Stopped', 'zh': '已停止'},
    'st_failed': {'en': 'Failed', 'zh': '失败'},

    # settings window
    'set_title': {'en': 'Settings', 'zh': '设置'},
    'set_language': {'en': 'LANGUAGE', 'zh': '语言'},
    'set_lang_en': {'en': 'English', 'zh': 'English'},
    'set_lang_zh': {'en': '简体中文', 'zh': '简体中文'},
    'set_lang_hint': {'en': 'English is the default. The interface switches immediately after saving.', 'zh': '默认英文界面，保存后立即生效。'},
    'set_defaults': {'en': 'DEFAULTS', 'zh': '默认参数'},
    'set_default_level': {'en': 'Default compression level', 'zh': '默认压缩档位'},
    'set_default_threads': {'en': 'Default threads', 'zh': '默认线程数'},
    'set_threads_auto': {'en': '0 = auto (all logical cores, capped at 24)', 'zh': '0 = 自动（全部逻辑核，上限 24）'},
    'set_behavior': {'en': 'BEHAVIOUR', 'zh': '行为'},
    'set_confirm_overwrite': {'en': 'Ask before overwriting an existing archive', 'zh': '覆盖已有归档前先确认'},
    'set_confirm_merge': {'en': 'Ask before extracting into a non-empty folder', 'zh': '解压到非空目录前先确认'},
    'set_save': {'en': 'Save', 'zh': '保存'},
    'set_cancel': {'en': 'Cancel', 'zh': '取消'},
    'set_saved': {'en': 'Settings saved', 'zh': '设置已保存'},
}

_current_lang = 'en'


def set_language(lang):
    global _current_lang
    _current_lang = lang if lang in ('en', 'zh') else 'en'


def tr(key, **kw):
    ent = I18N.get(key, {})
    s = ent.get(_current_lang) or ent.get('en') or key
    if kw:
        try:
            return s.format(**kw)
        except Exception:
            return s
    return s


# --------------------------------------------------------------------------- settings
DEFAULT_SETTINGS = {'language': 'en', 'level': '1', 'threads': 0,
                    'confirm_overwrite': True, 'confirm_merge': True}


def settings_path():
    base = os.environ.get('APPDATA') or os.path.expanduser('~')
    return os.path.join(base, 'zfuse', 'settings.json')


def load_settings():
    s = dict(DEFAULT_SETTINGS)
    try:
        with open(settings_path(), 'r', encoding='utf-8') as f:
            raw = json.load(f)
        if isinstance(raw, dict):
            if raw.get('language') in ('en', 'zh'):
                s['language'] = raw['language']
            if str(raw.get('level')) in ('1', '2', '3', '4', '5'):
                s['level'] = str(raw['level'])
            try:
                t = int(raw.get('threads', 0))
                if 0 <= t <= 24:
                    s['threads'] = t
            except Exception:
                pass
            s['confirm_overwrite'] = bool(raw.get('confirm_overwrite', True))
            s['confirm_merge'] = bool(raw.get('confirm_merge', True))
    except Exception:
        pass
    return s


def save_settings(s):
    p = settings_path()
    try:
        os.makedirs(os.path.dirname(p), exist_ok=True)
        tmp = p + '.tmp'
        with open(tmp, 'w', encoding='utf-8') as f:
            json.dump(s, f, ensure_ascii=False, indent=1)
        os.replace(tmp, p)
        return True
    except Exception:
        return False


# --------------------------------------------------------------------------- helpers (kept API)
def find_exe(name):
    """Find the program next to this GUI. Frozen builds trust only the same folder; source runs may use ZFUSE_BIN."""
    cands = []
    env = os.environ.get('ZFUSE_BIN')
    if getattr(sys, 'frozen', False):
        cands.append(os.path.join(HERE, name))
    else:
        if env:
            cands.append(os.path.join(env, name))
        cands.append(os.path.join(HERE, name))
        cands.append(os.path.join(HERE, '..', 'build', name))
        cands.append(os.path.join(HERE, 'build', name))
    for c in cands:
        if os.path.isfile(c):
            return os.path.abspath(c)
    from shutil import which
    w = which(name)
    return os.path.abspath(w) if w else None


def kind_of_magic(head):
    """Coarse prefix check: ZPK2/ZPK3 -> zfuse-core, PACK1/PAK2 -> zfuse-pack.
    Plain .zp stores ZPK2 after the first frame header, so real dispatch must use archive_kind()."""
    if head[:4] in (b'ZPK2', b'ZPK3'):
        return 'core'
    if head[:5] == b'PACK1' or head[:4] == b'PAK2':
        return 'pack'
    return None


def is_encrypted(path):
    try:
        with open(path, 'rb') as f:
            return f.read(4) in (b'ZPK3', b'PAK2')
    except OSError:
        return False


_kind_cache = {}


def _probe_core(path):
    core = find_exe(CORE_NAME)
    if not core:
        return None
    try:
        p = subprocess.run([core, 'probe', path], capture_output=True, timeout=20)
    except Exception:
        return None
    if p.returncode == 0:
        out = p.stdout.decode('utf-8', 'replace').strip()
        if out in ('ZPK2', 'ZPK3'):
            return 'core'
    return None


def archive_kind(path):
    """Real archive dispatch: PACK1/PAK2 by prefix; ZPK3 via probe header check; others (plain .zp) via probe first frame."""
    try:
        st = os.stat(path)
        key = (os.path.abspath(path), st.st_size, st.st_mtime_ns)
    except OSError:
        return None
    if key in _kind_cache:
        return _kind_cache[key]
    try:
        with open(path, 'rb') as f:
            head = f.read(5)
    except OSError:
        return None
    if head[:4] == b'ZPK3':
        kind = _probe_core(path)
    else:
        kind = kind_of_magic(head)
        if kind is None:
            kind = _probe_core(path)
    _kind_cache[key] = kind
    return kind


def cleanup_tmp(path):
    """Remove transactional temp objects left behind for path (e.g. after a forced kill)."""
    for p in glob.glob(glob.escape(path) + '.zfuse-tmp-*'):
        try:
            if os.path.isdir(p):
                shutil.rmtree(p, ignore_errors=True)
            else:
                os.remove(p)
        except OSError:
            pass


def child_env(pw):
    env = dict(os.environ)
    if pw:
        env['ZFUSE_PASS'] = pw
    else:
        env.pop('ZFUSE_PASS', None)
    return env


def build_cmd(prog, op, exe, src, dst, threads=None, level=None, flags=None):
    cmd = [exe, op, src, dst]
    if prog == 'core' and op == 'c':
        if threads:
            cmd.append(str(threads))
        if level:
            cmd.append(str(level))
    for f in (flags or []):
        cmd.append(f)
    return cmd


def human(n):
    if n >= 1 << 30:
        return '%.2f GB' % (n / (1 << 30))
    if n >= 1 << 20:
        return '%.1f MB' % (n / (1 << 20))
    if n >= 1 << 10:
        return '%.1f KB' % (n / (1 << 10))
    return '%d B' % n


def path_size(p):
    total = 0
    if os.path.isdir(p):
        for r, _, fs in os.walk(p):
            for f in fs:
                try:
                    total += os.path.getsize(os.path.join(r, f))
                except OSError:
                    pass
    else:
        try:
            total = os.path.getsize(p)
        except OSError:
            total = 0
    return total


# --------------------------------------------------------------------------- headless self-test
def selftest():
    """Headless self-test (English fixed): locate engines and verify real archives through the GUI dispatch."""
    core = find_exe(CORE_NAME)
    pack = find_exe(PACK_NAME)
    lines = [
        'base_dir   : %s' % HERE,
        'zfuse-core : %s' % (core or 'NOT FOUND'),
        'zfuse-pack : %s' % (pack or 'NOT FOUND'),
        'magic ZPK2 : %s' % kind_of_magic(b'ZPK2\x00\x00'),
        'magic ZPK3 : %s' % kind_of_magic(b'ZPK3\x00\x00'),
        'magic PACK1: %s' % kind_of_magic(b'PACK1\x00'),
        'magic PAK2 : %s' % kind_of_magic(b'PAK2\x00\x00'),
        'magic other: %s' % kind_of_magic(b'XXXXX'),
    ]
    ok = bool(core) and bool(pack)
    if ok:
        lines.append('cmd core c: %s' % ' '.join(build_cmd('core', 'c', core, 'SRC', 'OUT.zp', 8, 5)))
        lines.append('cmd core d: %s' % ' '.join(build_cmd('core', 'd', core, 'A.zp', 'OUTDIR')))
        lines.append('cmd pack c: %s' % ' '.join(build_cmd('pack', 'c', pack, 'SRC', 'OUT.pak')))
        lines.append('cmd pack d: %s' % ' '.join(build_cmd('pack', 'd', pack, 'A.pak', 'OUTDIR')))
        tmp = tempfile.mkdtemp(prefix='zfuse-selftest-')
        try:
            src = os.path.join(tmp, 'in')
            os.makedirs(os.path.join(src, 'sub'))
            open(os.path.join(src, 'a.txt'), 'wb').write(
                b'the quick brown fox jumps over the lazy dog 0123456789\n' * 4000)
            open(os.path.join(src, 'sub', 'b.bin'), 'wb').write(
                bytes((i * 37 + 11) & 0xFF for i in range(70000)))
            env = dict(os.environ)
            env.pop('ZFUSE_PASS', None)
            env.pop('ZFUSE_BIN', None)
            env['ZFUSE_KDF_ITERS'] = '1000'

            def run_cmd(exe, args, extra=None):
                e = dict(env)
                if extra:
                    e.update(extra)
                return subprocess.run([exe] + args, capture_output=True, text=True,
                                      encoding='utf-8', errors='replace', env=e, timeout=120,
                                      creationflags=CW)

            want_a = open(os.path.join(src, 'a.txt'), 'rb').read()
            for lv in ('1', '2', '3', '4', '5'):
                zp = os.path.join(tmp, 'l%s.zp' % lv)
                r = run_cmd(core, ['c', src, zp, '2', lv])
                k = archive_kind(zp)
                lines.append('self plain L%s: rc=%d kind=%s' % (lv, r.returncode, k))
                if r.returncode != 0 or k != 'core':
                    ok = False
            zp5 = os.path.join(tmp, 'l5.zp')
            od = os.path.join(tmp, 'out5')
            r = run_cmd(core, ['d', zp5, od])
            good = r.returncode == 0 and os.path.isfile(os.path.join(od, 'a.txt')) and \
                open(os.path.join(od, 'a.txt'), 'rb').read() == want_a
            lines.append('self plain L5 roundtrip: rc=%d ok=%s' % (r.returncode, good))
            if not good:
                ok = False
            zpe = os.path.join(tmp, 'e4.zp')
            r = run_cmd(core, ['c', src, zpe, '2', '4'],
                        extra={'ZFUSE_PASS': 'selftest-pw', 'ZFUSE_KDF_ITERS': '1000'})
            k = archive_kind(zpe)
            lines.append('self enc L4: rc=%d kind=%s' % (r.returncode, k))
            if r.returncode != 0 or k != 'core':
                ok = False
            ode = os.path.join(tmp, 'oute')
            r = run_cmd(core, ['d', zpe, ode], extra={'ZFUSE_PASS': 'selftest-pw'})
            good = r.returncode == 0 and os.path.isfile(os.path.join(ode, 'a.txt')) and \
                open(os.path.join(ode, 'a.txt'), 'rb').read() == want_a
            lines.append('self enc L4 roundtrip: rc=%d ok=%s' % (r.returncode, good))
            if not good:
                ok = False
            pakp = os.path.join(tmp, 'p.pak')
            r = run_cmd(pack, ['c', src, pakp])
            k = archive_kind(pakp)
            lines.append('self pack: rc=%d kind=%s' % (r.returncode, k))
            if r.returncode != 0 or k != 'pack':
                ok = False
            odp = os.path.join(tmp, 'outp')
            r = run_cmd(pack, ['d', pakp, odp])
            good = r.returncode == 0 and os.path.isfile(os.path.join(odp, 'a.txt')) and \
                open(os.path.join(odp, 'a.txt'), 'rb').read() == want_a
            lines.append('self pack roundtrip: rc=%d ok=%s' % (r.returncode, good))
            if not good:
                ok = False
            bad = os.path.join(tmp, 'bad.zp')
            open(bad, 'wb').write(b'not an archive')
            k = archive_kind(bad)
            lines.append('self garbage kind: %s' % k)
            if k is not None:
                ok = False
        except Exception as ex:
            lines.append('self error: %s' % ex)
            ok = False
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    lines.append('SELFTEST %s' % ('OK' if ok else 'FAILED'))
    text = '\n'.join(lines) + '\n'
    out = sys.stdout
    if out is not None:
        out.write(text)
        out.flush()
    else:
        with open(os.path.join(HERE, 'zfuse-gui-selftest.txt'), 'w', encoding='utf-8') as f:
            f.write(text)
    return 0 if ok else 1

# --------------------------------------------------------------------------- main window
class App:
    LOG_MAX_LINES = 400

    def __init__(self, root):
        self.root = root
        self.settings = load_settings()
        set_language(self.settings.get('language', 'en'))
        self.busy = False
        self.t0 = None
        self.proc = None
        self.cancelled = False
        self.stat = None
        self._uiq = queue.Queue()
        self._scan_gen = 0
        self._scan_after = None
        self._task_token = None
        self._status = ('status_ready', '#1e293b', '#cbd5e1')
        self._texts = []          # (widget, fn returning localized text)
        self.set_window = None
        self.core = find_exe(CORE_NAME)
        self.pack = find_exe(PACK_NAME)
        self.prog_code = 'core'
        self.level_code = self.settings.get('level', '1')
        self.thr_default = self.settings.get('threads', 0)
        self._setup_style()
        self._build()
        self.retranslate()
        self._style_segments()
        self.on_prog()
        self.on_level()
        self.on_pw_hint()
        self.center(1100, 900)
        self.root.after(80, self.tick)

    # ---------- setup ----------
    def _setup_style(self):
        st = ttk.Style()
        try:
            st.theme_use('clam')
        except Exception:
            pass
        st.configure('TFrame', background=BG)
        st.configure('TLabel', background=CARD, foreground=INK, font=UI_FONT)
        st.configure('Muted.TLabel', background=CARD, foreground=MUT, font=UI_FONT_SMALL)
        st.configure('M.TEntry', fieldbackground=CARD_ALT, foreground=INK, bordercolor=LINE,
                     lightcolor=LINE, darkcolor=LINE, padding=4)
        st.map('M.TEntry', bordercolor=[('focus', ACCENT)], lightcolor=[('focus', ACCENT)],
               darkcolor=[('focus', ACCENT)])
        st.configure('M.TCombobox', fieldbackground=CARD_ALT, background=CARD_ALT, foreground=INK,
                     arrowcolor=INK, bordercolor=LINE, lightcolor=LINE, darkcolor=LINE, padding=4)
        st.map('M.TCombobox', fieldbackground=[('readonly', CARD_ALT)], bordercolor=[('focus', ACCENT)])
        for sty in ('TSpinbox',):
            try:
                st.configure(sty, fieldbackground=CARD_ALT, background=CARD_ALT, foreground=INK,
                             arrowcolor=INK, bordercolor=LINE, lightcolor=LINE, darkcolor=LINE, padding=4)
            except Exception:
                pass
        st.configure('M.Horizontal.TProgressbar', background=ACCENT, troughcolor='#e2e8f0',
                     bordercolor='#e2e8f0', lightcolor=ACCENT, darkcolor=ACCENT, thickness=10)

    def center(self, w, h):
        sw = self.root.winfo_screenwidth()
        sh = self.root.winfo_screenheight()
        x = max(0, (sw - w) // 2)
        y = max(0, (sh - h) // 3)
        self.root.geometry('%dx%d+%d+%d' % (w, h, x, y))
        self.root.minsize(980, 800)

    def _reg(self, widget, key, **kw):
        widget.configure(text=tr(key, **kw) if kw else tr(key))
        if kw:
            self._texts.append((widget, lambda k=key, a=kw: tr(k, **a)))
        else:
            self._texts.append((widget, lambda k=key: tr(k)))
        return widget

    def _tlabel(self, parent, key, **kw):
        lbl = tk.Label(parent, bg=kw.pop('bg', CARD), fg=kw.pop('fg', MUT),
                       font=kw.pop('font', UI_FONT_SMALL), anchor=kw.pop('anchor', 'w'))
        lbl.configure(**kw)
        return self._reg(lbl, key)

    def _card(self, parent, title_key):
        card = tk.Frame(parent, bg=CARD, highlightbackground=LINE, highlightthickness=1)
        ttl = tk.Label(card, bg=CARD, fg=MUT, font=('Microsoft YaHei UI', 8, 'bold'), anchor='w')
        ttl.pack(fill='x', padx=16, pady=(8, 0))
        self._reg(ttl, title_key)
        body = tk.Frame(card, bg=CARD)
        body.pack(fill='both', expand=True, padx=16, pady=(4, 10))
        return card, body

    def _btn(self, parent, key, command, kind='secondary', width=None):
        colors = {
            'primary': (ACCENT, ACCENT_D, '#ffffff'),
            'secondary': ('#eef2f7', '#e2e8f0', INK),
            'ghost': (CARD, '#f1f5f9', INK),
            'danger': ('#fee2e2', '#fecaca', BAD),
        }[kind]
        bg, hover, fg = colors
        b = tk.Button(parent, command=command, bg=bg, fg=fg, activebackground=hover,
                      activeforeground=fg, relief='flat', bd=0, highlightthickness=0,
                      font=UI_FONT_B if kind == 'primary' else UI_FONT, cursor='hand2',
                      padx=12, pady=5)
        if width:
            b.configure(width=width)
        self._reg(b, key)

        def on_enter(_e, b=b, h=hover):
            try:
                if str(b['state']) != 'disabled':
                    b.configure(bg=h)
            except Exception:
                pass

        def on_leave(_e, b=b, n=bg):
            try:
                if str(b['state']) != 'disabled':
                    b.configure(bg=getattr(b, '_base_bg', n))
            except Exception:
                pass

        b.bind('<Enter>', on_enter)
        b.bind('<Leave>', on_leave)
        b._base_bg = bg
        return b

    # ---------- build ----------
    def _build(self):
        self.root.configure(bg=BG)

        # header
        hdr = tk.Frame(self.root, bg=NAVY, height=64)
        hdr.pack(fill='x')
        hdr.pack_propagate(False)
        left = tk.Frame(hdr, bg=NAVY)
        left.pack(side='left', padx=22, pady=8)
        brand = tk.Label(left, text='zfuse', bg=NAVY, fg='#ffffff', font=TITLE_FONT)
        brand.pack(side='left')
        self.lbl_tagline = tk.Label(left, bg=NAVY, fg='#94a3b8', font=UI_FONT)
        self.lbl_tagline.pack(side='left', padx=(12, 0), pady=(7, 0))
        right = tk.Frame(hdr, bg=NAVY)
        right.pack(side='right', padx=20)
        self.lbl_state = tk.Label(right, bg='#1e293b', fg='#cbd5e1', font=UI_FONT_SMALL, padx=12, pady=5)
        self.lbl_state.pack(side='left', padx=(0, 10))
        self.btn_settings = tk.Button(right, command=self.open_settings, bg='#1e293b', fg='#e2e8f0',
                                      activebackground='#334155', activeforeground='#ffffff',
                                      relief='flat', bd=0, highlightthickness=0,
                                      font=UI_FONT, cursor='hand2', padx=14, pady=5)
        self.btn_settings.pack(side='left')
        tk.Frame(self.root, bg=ACCENT, height=3).pack(fill='x')

        main = tk.Frame(self.root, bg=BG)
        main.pack(fill='both', expand=True, padx=18, pady=10)
        main.grid_columnconfigure(0, weight=3, uniform='cols')
        main.grid_columnconfigure(1, weight=2, uniform='cols')
        main.grid_rowconfigure(0, weight=1)
        colL = tk.Frame(main, bg=BG)
        colL.grid(row=0, column=0, sticky='nsew', padx=(0, 12))
        colR = tk.Frame(main, bg=BG)
        colR.grid(row=0, column=1, sticky='nsew')

        # ---- source / destination card
        card, body = self._card(colL, 'card_source')
        card.pack(fill='x', pady=(0, 8))
        self.v_src = tk.StringVar()
        self.v_dst = tk.StringVar()
        r = tk.Frame(body, bg=CARD); r.pack(fill='x', pady=3)
        self._tlabel(r, 'lbl_source', width=11, bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(0, 8))
        self.btn_pick_file = self._btn(r, 'btn_file', self.pick_src_file, 'secondary')
        self.btn_pick_file.pack(side='right', padx=(6, 0))
        self.btn_pick_dir = self._btn(r, 'btn_folder', self.pick_src_dir, 'secondary')
        self.btn_pick_dir.pack(side='right')
        ttk.Entry(r, textvariable=self.v_src, width=8, style='M.TEntry').pack(side='left', fill='x', expand=True, padx=(0, 8))
        r = tk.Frame(body, bg=CARD); r.pack(fill='x', pady=3)
        self._tlabel(r, 'lbl_dest', width=11, bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(0, 8))
        self._btn(r, 'btn_out_dir', self.pick_dst_dir, 'secondary').pack(side='right', padx=(6, 0))
        self._btn(r, 'btn_save_as', self.pick_dst_file, 'secondary').pack(side='right')
        ttk.Entry(r, textvariable=self.v_dst, width=8, style='M.TEntry').pack(side='left', fill='x', expand=True, padx=(0, 8))
        self.lbl_scan = tk.Label(body, text='', bg=CARD, fg=GOOD, font=UI_FONT_SMALL, anchor='w')
        self.lbl_scan.pack(fill='x', pady=(2, 0))
        self.v_src.trace_add('write', lambda *a: self.scan_async())

        # ---- options card
        card, body = self._card(colL, 'card_options')
        card.pack(fill='x', pady=(0, 8))
        r = tk.Frame(body, bg=CARD); r.pack(fill='x', pady=(0, 1))
        self._tlabel(r, 'lbl_engine', width=11, bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(0, 8))
        self.b_core = self._btn(r, 'seg_core', lambda: self.set_prog('core'), 'secondary')
        self.b_core.pack(side='left')
        self.b_pack = self._btn(r, 'seg_pack', lambda: self.set_prog('pack'), 'secondary')
        self.b_pack.pack(side='left', padx=(8, 0))

        r = tk.Frame(body, bg=CARD); r.pack(fill='x', pady=1)
        self._tlabel(r, 'lbl_level', width=11, bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(0, 8))
        self.v_level_text = tk.StringVar()
        self.cb = ttk.Combobox(r, textvariable=self.v_level_text, state='readonly', width=14, style='M.TCombobox')
        self.cb.pack(side='left')
        self.cb.bind('<<ComboboxSelected>>', self.on_level_pick)
        self._tlabel(r, 'lbl_threads', bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(14, 4))
        self.v_thr = tk.IntVar(value=self._default_threads_ui())
        self.spin = ttk.Spinbox(r, from_=1, to=24, width=5, textvariable=self.v_thr)
        self.spin.pack(side='left')
        self.lbl_thr_hint = self._tlabel(r, 'threads_hint', bg=CARD, fg=MUT, font=UI_FONT_SMALL)
        self.lbl_thr_hint.pack(side='left', padx=(8, 0))
        self.lbl_level = tk.Label(body, text='', bg=CARD, fg=MUT, anchor='w', font=UI_FONT_SMALL)
        self.lbl_level.pack(fill='x', pady=(1, 0))

        r = tk.Frame(body, bg=CARD); r.pack(fill='x', pady=(3, 0))
        self._tlabel(r, 'lbl_password', width=11, bg=CARD, fg=MUT, font=UI_FONT).pack(side='left', padx=(0, 8))
        self.v_pw = tk.StringVar()
        self.v_pw_show = tk.BooleanVar(value=False)
        self.e_pw = ttk.Entry(r, textvariable=self.v_pw, show='●', width=18, style='M.TEntry')
        self.e_pw.pack(side='left')
        self.chk_show_pw = tk.Checkbutton(r, variable=self.v_pw_show, command=self.on_pw_show,
                                          bg=CARD, fg=INK, activebackground=CARD, activeforeground=INK,
                                          selectcolor=CARD, highlightthickness=0, font=UI_FONT_SMALL,
                                          cursor='hand2')
        self.chk_show_pw.pack(side='left', padx=(8, 0))
        self._reg(self.chk_show_pw, 'chk_show_pw')
        self.lbl_pw = tk.Label(body, text='', bg=CARD, fg=MUT, anchor='w', font=UI_FONT_SMALL,
                               justify='left', wraplength=560)
        self.lbl_pw.pack(fill='x', pady=(2, 0))
        self.v_pw.trace_add('write', lambda *a: self.on_pw_hint())
        self.lbl_missing = tk.Label(body, text='', bg=CARD, fg=BAD, anchor='w', font=UI_FONT_SMALL)
        self.lbl_missing.pack(fill='x', pady=(2, 0))

        # ---- actions card
        card, body = self._card(colL, 'card_actions')
        card.pack(fill='x', pady=(0, 8))
        # The card title is intentionally blank in the layout; remove empty title space by using a plain card.
        r = tk.Frame(body, bg=CARD); r.pack(fill='x')
        self.btn_compress = self._btn(r, 'btn_compress', self.do_compress, 'primary')
        self.btn_compress.pack(side='left', ipadx=10, ipady=3)
        self.btn_extract = self._btn(r, 'btn_extract', self.do_decompress, 'secondary')
        self.btn_extract.pack(side='left', padx=(8, 0), ipadx=8, ipady=3)
        self.btn_stop = self._btn(r, 'btn_stop', self.do_cancel, 'danger')
        self.btn_stop.pack(side='left', padx=(8, 0), ipady=3)
        self.btn_stop.configure(state='disabled', bg='#f1f5f9', fg='#94a3b8')
        self.v_time = tk.StringVar(value='0.00 s')
        tk.Label(r, textvariable=self.v_time, bg=CARD, fg=ACCENT,
                 font=('Microsoft YaHei UI', 19, 'bold')).pack(side='right')
        pr = tk.Frame(body, bg=CARD); pr.pack(fill='x', pady=(5, 0))
        self.pb = ttk.Progressbar(pr, mode='determinate', maximum=100, length=100,
                                  style='M.Horizontal.TProgressbar')
        self.pb.pack(side='left', fill='x', expand=True)
        self.v_pct = tk.StringVar(value='')
        tk.Label(pr, textvariable=self.v_pct, bg=CARD, fg=MUT, width=6,
                 font=UI_FONT_SMALL).pack(side='left', padx=(8, 0))

        # ---- results card (full-width strip below both columns)
        card, body = self._card(main, 'card_results')
        card.grid(row=1, column=0, columnspan=2, sticky='ew', pady=(8, 0))
        self.cells = {}
        defs = [('orig', 'res_original'), ('out', 'res_output'), ('ratio', 'res_ratio'),
                ('save', 'res_saved'), ('speed', 'res_speed'), ('time', 'res_time')]
        for i in range(6):
            body.grid_columnconfigure(i, weight=1, uniform='res')
        for i, (k, key) in enumerate(defs):
            cell = tk.Frame(body, bg=CARD_ALT, highlightbackground=LINE, highlightthickness=1)
            cell.grid(row=0, column=i, sticky='nsew', padx=4, pady=0)
            self._tlabel(cell, key, bg=CARD_ALT, fg=MUT, font=UI_FONT_SMALL, anchor='center').pack(
                fill='x', pady=(3, 0))
            v = tk.StringVar(value='—')
            tk.Label(cell, textvariable=v, bg=CARD_ALT, fg=INK, font=METRIC_FONT).pack(anchor='center', pady=(0, 3))
            self.cells[k] = v

        # ---- log card (right column)
        card = tk.Frame(colR, bg=CARD, highlightbackground=LINE, highlightthickness=1)
        card.pack(fill='both', expand=True)
        ttl = tk.Label(card, bg=CARD, fg=MUT, font=('Microsoft YaHei UI', 8, 'bold'), anchor='w')
        ttl.pack(fill='x', padx=14, pady=(11, 0))
        self._reg(ttl, 'card_log')
        wrap = tk.Frame(card, bg=CARD)
        wrap.pack(fill='both', expand=True, padx=12, pady=(8, 12))
        self.log = tk.Text(wrap, height=8, width=32, font=MONO_FONT, wrap='word', relief='flat',
                           bg=DARK, fg=DARK_INK, bd=0, padx=10, pady=8,
                           insertbackground=DARK_INK, highlightthickness=0)
        sb = ttk.Scrollbar(wrap, command=self.log.yview)
        self.log.configure(yscrollcommand=sb.set)
        sb.pack(side='right', fill='y')
        self.log.pack(side='left', fill='both', expand=True)

    def _default_threads_ui(self):
        if self.thr_default and 1 <= self.thr_default <= 24:
            return self.thr_default
        return min(os.cpu_count() or 8, 24)

    # ---------- language / dynamic text ----------
    def retranslate(self):
        self.root.title(tr('window_title'))
        self.lbl_tagline.configure(text=tr('tagline'))
        self.btn_settings.configure(text='⚙  ' + tr('btn_settings'))
        for w, fn in list(self._texts):
            try:
                w.configure(text=fn())
            except Exception:
                pass
        self._refresh_level_values()
        self._refresh_status()
        self.on_prog()
        self.on_level()
        self.on_pw_hint()

    def _refresh_level_values(self):
        names = {c: tr(n) for c, n, _ in LEVELS}
        self.cb.configure(values=[names[c] for c, _, _ in LEVELS])
        self.v_level_text.set(names.get(self.level_code, names['1']))

    def on_level_pick(self, _evt=None):
        sel = self.v_level_text.get()
        for c, n, _ in LEVELS:
            if tr(n) == sel:
                self.level_code = c
                break
        self.on_level()

    def on_level(self):
        if self.prog_code != 'core':
            self.lbl_level.configure(text=tr('pack_no_level'))
            return
        for c, n, d in LEVELS:
            if c == self.level_code:
                self.lbl_level.configure(text=tr(d))
                return

    def on_pw_show(self):
        self.e_pw.configure(show='' if self.v_pw_show.get() else '●')

    def on_pw_hint(self):
        if self.v_pw.get():
            kind = 'ZPK3' if self.prog_code == 'core' else 'PAK2'
            self.lbl_pw.configure(text=tr('pw_encrypt_hint', kind=kind))
        else:
            self.lbl_pw.configure(text=tr('pw_empty_hint'))

    def on_prog(self):
        is_core = self.prog_code == 'core'
        self.cb.configure(state='readonly' if is_core else 'disabled')
        self.spin.configure(state='normal' if is_core else 'disabled')
        self._style_segments()
        missing = []
        if not self.core:
            missing.append(CORE_NAME)
        if not self.pack:
            missing.append(PACK_NAME)
        self.lbl_missing.configure(text=tr('lbl_missing', names=' / '.join(missing)) if missing else '')
        self.on_level()
        self.on_pw_hint()

    def set_prog(self, code):
        if self.prog_code != code:
            self.prog_code = code
            self.on_prog()

    def _style_segments(self):
        for b, active in ((self.b_core, self.prog_code == 'core'), (self.b_pack, self.prog_code == 'pack')):
            try:
                b.configure(bg=ACCENT if active else '#eef2f7', fg='#ffffff' if active else INK,
                            activebackground=ACCENT_D if active else '#e2e8f0')
                b._base_bg = ACCENT if active else '#eef2f7'
            except Exception:
                pass

    # ---------- log ----------
    def pt(self, s):
        self.log.insert('end', s + '\n')
        try:
            lines = int(self.log.index('end-1c').split('.')[0])
            if lines > self.LOG_MAX_LINES:
                self.log.delete('1.0', '%d.0' % (lines - self.LOG_MAX_LINES))
        except Exception:
            pass
        self.log.see('end')

    # ---------- path pickers ----------
    def pick_src_dir(self):
        p = filedialog.askdirectory(title=tr('lbl_source'))
        if p:
            self.v_src.set(p)
            ext = '.zp' if self.prog_code == 'core' else '.pak'
            self.v_dst.set(p.rstrip('\\/') + ext)

    def pick_src_file(self):
        p = filedialog.askopenfilename(title=tr('lbl_source'))
        if p:
            self.v_src.set(p)
            if archive_kind(p):
                self.v_dst.set('')
            else:
                ext = '.zp' if self.prog_code == 'core' else '.pak'
                self.v_dst.set(p + ext)

    def pick_dst_file(self):
        ext = '.zp' if self.prog_code == 'core' else '.pak'
        p = filedialog.asksaveasfilename(title=tr('btn_save_as'), defaultextension=ext)
        if p:
            self.v_dst.set(p)

    def pick_dst_dir(self):
        p = filedialog.askdirectory(title=tr('btn_out_dir'))
        if p:
            self.v_dst.set(p)

    # ---------- scanning (debounced + request ids) ----------
    def scan_async(self):
        self._scan_gen += 1
        gen = self._scan_gen
        if self._scan_after is not None:
            try:
                self.root.after_cancel(self._scan_after)
            except Exception:
                pass
        self._scan_after = self.root.after(300, lambda: self._scan_start(gen))

    def _scan_start(self, gen):
        if gen != self._scan_gen:
            return
        p = self.v_src.get().strip()
        if not p or not os.path.exists(p):
            self.lbl_scan.configure(text='')
            self.stat = None
            return
        self.lbl_scan.configure(text=tr('scan_scanning'))
        threading.Thread(target=self._scan, args=(p, gen), daemon=True).start()

    def _scan(self, p, gen):
        n = 0
        t = 0
        err = ''
        try:
            if os.path.isdir(p):
                def onerr(ex):
                    raise ex
                for r, _, fs in os.walk(p, onerror=onerr):
                    for f in fs:
                        t += os.path.getsize(os.path.join(r, f)); n += 1
                    if n and n % 2000 == 0:
                        self._uiq.put(('scan_partial', gen, n, t))
            else:
                t = os.path.getsize(p); n = 1
        except OSError as ex:
            err = str(ex)
        self._uiq.put(('scan_done', gen, n, t, err))

    # ---------- UI queue & state ----------
    def tick(self):
        self._drain_ui()
        if self.busy and self.t0:
            self.v_time.set('%.2f s' % (time.perf_counter() - self.t0))
        self.root.after(80, self.tick)

    def _drain_ui(self):
        for _ in range(300):
            try:
                ev = self._uiq.get_nowait()
            except queue.Empty:
                break
            typ = ev[0]
            if typ == 'log':
                self.pt(ev[1])
            elif typ == 'prog':
                self.set_progress(ev[1])
            elif typ == 'scan_partial':
                _, gen, n, t = ev
                if gen == self._scan_gen:
                    self.lbl_scan.configure(text=tr('scan_partial', n=format(n, ','), size=human(t)))
            elif typ == 'scan_done':
                _, gen, n, t, err = ev
                if gen != self._scan_gen:
                    continue
                if err:
                    self.lbl_scan.configure(text=tr('scan_failed', msg=err))
                    self.stat = None
                else:
                    self.stat = (n, t)
                    self.lbl_scan.configure(text=tr('scan_done', n=format(n, ','), size=human(t)))
                    self.cells['orig'].set(human(t))
            elif typ == 'done':
                self._apply_done(ev[1])

    def _set_status(self, key, color='#1e293b', fg='#cbd5e1'):
        self._status = (key, color, fg)
        self._refresh_status()

    def _refresh_status(self):
        key, color, fg = self._status
        try:
            self.lbl_state.configure(text=tr(key), bg=color, fg=fg)
        except Exception:
            pass

    def set_busy(self, b, indeterminate=False):
        self.busy = b
        self.btn_compress.configure(state='disabled' if b else 'normal',
                                    bg='#93c5fd' if b else ACCENT)
        self.btn_extract.configure(state='disabled' if b else 'normal')
        if b:
            self.btn_stop.configure(state='normal', bg='#fee2e2', fg=BAD, cursor='hand2')
            self._set_status('status_running', '#1e3a8a')
            self.pb.stop()
            self.pb.configure(mode='indeterminate' if indeterminate else 'determinate')
            self.pb['value'] = 0
            self.v_pct.set('')
            if indeterminate:
                self.pb.start(60)
        else:
            self.btn_stop.configure(state='disabled', bg='#f1f5f9', fg='#94a3b8', cursor='')
            self.pb.stop()
            self.pb.configure(mode='determinate')

    def reset_cells(self):
        for k in self.cells:
            if k != 'orig':
                self.cells[k].set('—')
        if self.stat:
            self.cells['orig'].set(human(self.stat[1]))

    def set_progress(self, pct):
        pct = max(0.0, min(100.0, pct))
        self.pb['value'] = pct
        self.v_pct.set('%.0f%%' % pct)

    def run(self, cmd, env=None):
        """Run a child process in a worker thread; progress goes through the UI queue only."""
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, encoding='utf-8', errors='replace',
                                     creationflags=CW, bufsize=1, env=env)
        keep = []
        try:
            for raw in self.proc.stdout:
                line = raw.rstrip('\r\n')
                if line.startswith('PROG '):
                    f = line.split()
                    if len(f) >= 3:
                        try:
                            d, t = int(f[1]), int(f[2])
                            if t > 0:
                                self._uiq.put(('prog', d * 100.0 / t))
                        except ValueError:
                            pass
                    continue
                if line.strip():
                    keep.append(line)
        except Exception:
            pass
        rc = self.proc.wait()
        self.proc = None
        return rc, '\n'.join(keep)

    def do_cancel(self):
        if not self.busy:
            return
        self.cancelled = True
        self._set_status('status_cancelling', '#78350f')
        self.btn_stop.configure(state='disabled')
        proc = self.proc
        if proc and proc.poll() is None:
            try:
                proc.terminate()
            except Exception:
                pass
            try:
                subprocess.call(['taskkill', '/F', '/T', '/PID', str(proc.pid)],
                                creationflags=CW, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except Exception:
                pass
        self.pt(tr('log_cancelling'))

    def _apply_done(self, res):
        if res.get('token') is not self._task_token:
            return
        self._task_token = None
        self.set_busy(False)
        kind = res.get('kind')
        if res.get('cancelled'):
            self._set_status('status_stopped', '#334155')
            self.cells['ratio'].set(tr('st_stopped'))
            if self.t0:
                self.cells['time'].set('%.2f s' % (time.perf_counter() - self.t0))
            self.pt(tr('log_cancelled'))
            return
        if res.get('ok'):
            self.pb['value'] = 100
            self.v_pct.set('100%')
            if kind == 'compress':
                self._show_ok(res.get('orig', 0), res.get('out', 0))
            else:
                dt = max(1e-6, time.perf_counter() - self.t0)
                self.cells['time'].set('%.2f s' % dt)
                self._set_status('status_done', '#065f46', '#d1fae5')
                self.pt(tr('log_extracted', dir=res.get('outdir', '')))
            return
        self.pt(res.get('msg') or tr('st_failed'))
        self.cells['ratio'].set(tr('st_failed'))
        self._set_status('status_failed', '#7f1d1d', '#fecaca')

    def _show_ok(self, orig, out):
        dt = max(1e-6, time.perf_counter() - self.t0)
        self.cells['orig'].set(human(orig))
        self.cells['out'].set(human(out))
        self.cells['ratio'].set('%.3fx' % (orig / out)) if out else self.cells['ratio'].set('—')
        self.cells['save'].set('%.1f%%' % ((orig - out) / orig * 100)) if orig else self.cells['save'].set('—')
        self.cells['speed'].set('%.0f MB/s' % (orig / dt / 1048576))
        self.cells['time'].set('%.2f s' % dt)
        self._set_status('status_done', '#065f46', '#d1fae5')
        self.pt(tr('log_done'))

    # ---------- compress / extract ----------
    def do_compress(self):
        if self.busy:
            return
        prog = self.prog_code
        exe = self.core if prog == 'core' else self.pack
        if not exe:
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_missing_exe', name=CORE_NAME if prog == 'core' else PACK_NAME))
            return
        src = self.v_src.get().strip()
        dst = self.v_dst.get().strip()
        if not src or not os.path.exists(src):
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_need_src'))
            return
        if not dst:
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_need_dst'))
            return
        if os.path.isdir(dst):
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_dst_is_dir'))
            return
        force = False
        if os.path.exists(dst):
            if self.settings.get('confirm_overwrite', True):
                if not messagebox.askyesno(tr('dlg_confirm_overwrite_title'),
                                           tr('dlg_confirm_overwrite', dst=dst)):
                    return
            force = True
        self.reset_cells()
        self.cancelled = False
        self.set_busy(True, indeterminate=(prog != 'core'))
        self.t0 = time.perf_counter()
        pw = self.v_pw.get()
        try:
            thr = int(self.v_thr.get())
        except Exception:
            thr = 1
        thr = max(1, min(24, thr))
        self.v_thr.set(thr)
        lvl = self.level_code
        token = object()
        self._task_token = token
        threading.Thread(target=self._cw, args=(prog, exe, src, dst, pw, bool(force), thr, lvl, token),
                         daemon=True).start()

    def _cw(self, prog, exe, src, dst, pw='', force=False, thr=None, lvl=None, token=None):
        res = {'kind': 'compress', 'token': token, 'ok': False, 'cancelled': False, 'msg': ''}
        try:
            self._uiq.put(('log', tr('log_compress', src=src, dst=dst, enc=tr('log_enc_suffix') if pw else '')))
            flags = ['-y'] if force else []
            cmd = build_cmd(prog, 'c', exe, src, dst, thr, lvl, flags)
            rc, log = self.run(cmd, env=child_env(pw))
            cleanup_tmp(dst)
            for line in (log or '').strip().splitlines()[-6:]:
                if line.strip():
                    self._uiq.put(('log', line.strip()))
            if self.cancelled:
                res['cancelled'] = True
            elif rc != 0 or not os.path.exists(dst) or os.path.getsize(dst) == 0:
                res['msg'] = tr('log_failed_compress', rc=rc)
            else:
                res['ok'] = True
                res['orig'] = path_size(src)
                res['out'] = os.path.getsize(dst)
        except Exception as ex:
            res['msg'] = tr('log_error', msg=ex)
        finally:
            self._uiq.put(('done', res))

    def do_decompress(self):
        if self.busy:
            return
        src = self.v_src.get().strip()
        if not src or not os.path.isfile(src):
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_arch_src'))
            return
        kind = archive_kind(src)
        if not kind:
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_not_archive'))
            return
        exe = self.core if kind == 'core' else self.pack
        if not exe:
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_missing_exe', name=CORE_NAME if kind == 'core' else PACK_NAME))
            return
        out = self.v_dst.get().strip()
        if not out:
            out = filedialog.askdirectory(title=tr('btn_out_dir'))
            if not out:
                return
            self.v_dst.set(out)
        if os.path.isfile(out):
            messagebox.showerror(tr('dlg_missing_title'), tr('dlg_dst_file'))
            return
        force = False
        if os.path.isdir(out):
            try:
                nonempty = any(os.scandir(out))
            except OSError:
                nonempty = False
            if nonempty:
                if self.settings.get('confirm_merge', True):
                    if not messagebox.askyesno(tr('dlg_confirm_merge_title'), tr('dlg_confirm_merge', dir=out)):
                        return
                force = True
        encrypted = is_encrypted(src)
        pw = self.v_pw.get()
        if encrypted and not pw:
            pw = simpledialog.askstring(tr('dlg_pwd_title'), tr('dlg_pwd_prompt'),
                                        show='●', parent=self.root) or ''
            if not pw:
                messagebox.showerror(tr('dlg_missing_title'), tr('dlg_pwd_needed'))
                return
        self.reset_cells()
        self.cancelled = False
        self.set_busy(True, indeterminate=(kind != 'core'))
        self.t0 = time.perf_counter()
        token = object()
        self._task_token = token
        threading.Thread(target=self._dw, args=(kind, exe, src, out, pw if encrypted else '', force, token),
                         daemon=True).start()

    def _dw(self, kind, exe, src, out, pw='', force=False, token=None):
        res = {'kind': 'extract', 'token': token, 'ok': False, 'cancelled': False, 'msg': '', 'outdir': out}
        try:
            self._uiq.put(('log', tr('log_extract', src=src, dst=out, enc=tr('log_enc_archive_suffix') if pw else '')))
            cmd = [exe, 'd', src, out] + (['-y'] if force else [])
            rc, log = self.run(cmd, env=child_env(pw))
            cleanup_tmp(out)
            for line in (log or '').strip().splitlines()[-6:]:
                if line.strip():
                    self._uiq.put(('log', line.strip()))
            if self.cancelled:
                res['cancelled'] = True
            elif rc != 0:
                res['msg'] = tr('log_failed_extract', rc=rc)
            else:
                res['ok'] = True
        except Exception as ex:
            res['msg'] = tr('log_error', msg=ex)
        finally:
            self._uiq.put(('done', res))

    # ---------- settings window ----------
    def open_settings(self):
        if self.set_window is not None:
            try:
                self.set_window.lift()
            except Exception:
                pass
            return
        win = tk.Toplevel(self.root)
        self.set_window = win
        win.title(tr('set_title'))
        win.configure(bg=BG)
        win.resizable(False, False)
        win.transient(self.root)
        try:
            win.grab_set()
        except Exception:
            pass
        win.protocol('WM_DELETE_WINDOW', self._close_settings)

        body = tk.Frame(win, bg=BG)
        body.pack(fill='both', expand=True, padx=18, pady=16)

        def section(title_key):
            card = tk.Frame(body, bg=CARD, highlightbackground=LINE, highlightthickness=1)
            card.pack(fill='x', pady=(0, 12))
            t = tk.Label(card, text=tr(title_key), bg=CARD, fg=MUT, font=('Microsoft YaHei UI', 8, 'bold'), anchor='w')
            t.pack(fill='x', padx=14, pady=(10, 2))
            inner = tk.Frame(card, bg=CARD)
            inner.pack(fill='x', padx=14, pady=(4, 12))
            return inner

        # language
        sec = section('set_language')
        v_lang = tk.StringVar(value=self.settings.get('language', 'en'))
        r = tk.Frame(sec, bg=CARD); r.pack(fill='x')
        tk.Radiobutton(r, text=tr('set_lang_en'), value='en', variable=v_lang, bg=CARD, fg=INK,
                       activebackground=CARD, activeforeground=INK, selectcolor=CARD,
                       highlightthickness=0, font=UI_FONT).pack(side='left')
        tk.Radiobutton(r, text=tr('set_lang_zh'), value='zh', variable=v_lang, bg=CARD, fg=INK,
                       activebackground=CARD, activeforeground=INK, selectcolor=CARD,
                       highlightthickness=0, font=UI_FONT).pack(side='left', padx=(16, 0))
        tk.Label(sec, text=tr('set_lang_hint'), bg=CARD, fg=MUT, font=UI_FONT_SMALL, anchor='w').pack(fill='x', pady=(6, 0))

        # defaults
        sec = section('set_defaults')
        r = tk.Frame(sec, bg=CARD); r.pack(fill='x', pady=2)
        tk.Label(r, text=tr('set_default_level'), bg=CARD, fg=INK, font=UI_FONT, width=24, anchor='w').pack(side='left')
        lvl_names = {c: tr(n) for c, n, _ in LEVELS}
        v_set_lvl = tk.StringVar(value=lvl_names.get(self.level_code, lvl_names['1']))
        cb = ttk.Combobox(r, textvariable=v_set_lvl, values=[lvl_names[c] for c, _, _ in LEVELS],
                          state='readonly', width=18, style='M.TCombobox')
        cb.pack(side='left')
        r = tk.Frame(sec, bg=CARD); r.pack(fill='x', pady=2)
        tk.Label(r, text=tr('set_default_threads'), bg=CARD, fg=INK, font=UI_FONT, width=24, anchor='w').pack(side='left')
        v_set_thr = tk.IntVar(value=int(self.settings.get('threads', 0)))
        ttk.Spinbox(r, from_=0, to=24, width=5, textvariable=v_set_thr).pack(side='left')
        tk.Label(sec, text=tr('set_threads_auto'), bg=CARD, fg=MUT, font=UI_FONT_SMALL, anchor='w').pack(fill='x', pady=(4, 0))

        # behaviour
        sec = section('set_behavior')
        v_co = tk.BooleanVar(value=bool(self.settings.get('confirm_overwrite', True)))
        v_cm = tk.BooleanVar(value=bool(self.settings.get('confirm_merge', True)))
        tk.Checkbutton(sec, text=tr('set_confirm_overwrite'), variable=v_co, bg=CARD, fg=INK,
                       activebackground=CARD, activeforeground=INK, selectcolor=CARD,
                       highlightthickness=0, font=UI_FONT, anchor='w').pack(fill='x', pady=2)
        tk.Checkbutton(sec, text=tr('set_confirm_merge'), variable=v_cm, bg=CARD, fg=INK,
                       activebackground=CARD, activeforeground=INK, selectcolor=CARD,
                       highlightthickness=0, font=UI_FONT, anchor='w').pack(fill='x', pady=2)

        btns = tk.Frame(body, bg=BG)
        btns.pack(fill='x', pady=(4, 0))
        tk.Button(btns, text=tr('set_save'), command=lambda: self._save_settings(
            win, v_lang.get(), v_set_lvl.get(), lvl_names, v_set_thr.get(), v_co.get(), v_cm.get()),
            bg=ACCENT, fg='white', activebackground=ACCENT_D, activeforeground='white',
            relief='flat', bd=0, font=UI_FONT_B, padx=18, pady=7, cursor='hand2').pack(side='right')
        tk.Button(btns, text=tr('set_cancel'), command=self._close_settings,
                  bg='#e2e8f0', fg=INK, activebackground='#cbd5e1', relief='flat', bd=0,
                  font=UI_FONT, padx=16, pady=7, cursor='hand2').pack(side='right', padx=(0, 8))
        win.update_idletasks()
        try:
            x = self.root.winfo_rootx() + (self.root.winfo_width() - win.winfo_width()) // 2
            y = self.root.winfo_rooty() + 90
            win.geometry('+%d+%d' % (max(0, x), max(0, y)))
        except Exception:
            pass

    def _close_settings(self):
        if self.set_window is not None:
            try:
                self.set_window.grab_release()
            except Exception:
                pass
            try:
                self.set_window.destroy()
            except Exception:
                pass
            self.set_window = None

    def _save_settings(self, win, lang, lvl_text, lvl_names, threads, co, cm):
        chosen = None
        for c, name in lvl_names.items():
            if name == lvl_text:
                chosen = c
                break
        if chosen is None:
            chosen = self.level_code
        try:
            t = int(threads)
        except Exception:
            t = 0
        t = max(0, min(24, t))
        st = dict(self.settings)
        st.update({'language': lang if lang in ('en', 'zh') else 'en', 'level': chosen,
                   'threads': t, 'confirm_overwrite': bool(co), 'confirm_merge': bool(cm)})
        self.settings = st
        save_settings(st)
        set_language(st['language'])
        self.level_code = chosen
        self.thr_default = t
        self.v_thr.set(self._default_threads_ui())
        self._close_settings()
        self.retranslate()
        self.pt(tr('set_saved'))


def main():
    if '--selftest' in sys.argv[1:]:
        return selftest()
    root = tk.Tk()
    App(root)
    root.mainloop()
    return 0


if __name__ == '__main__':
    sys.exit(main())
