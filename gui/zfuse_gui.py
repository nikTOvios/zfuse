# -*- coding: utf-8 -*-
"""zfuse 图形界面

驱动仓库里真实存在的两个程序：
  zfuse-core.exe  压缩 / 解压（.zp 归档，五档）
  zfuse-pack.exe  只打包 / 解包（.pak 归档，不压缩）

用法：
  python zfuse_gui.py             打开界面
  python zfuse_gui.py --selftest  不开界面：检查能否找到两个程序，并打印将要执行的命令行
"""
import os, sys, time, subprocess, threading
import tkinter as tk
from tkinter import ttk, filedialog, messagebox

CW = 0x08000000 if sys.platform == 'win32' else 0
ACCENT = '#0a84ff'
ACCENT_D = '#0066cc'
INK = '#1f2937'
MUT = '#6b7280'
GOOD = '#059669'
BAD = '#dc2626'
CARD = '#f7f8fa'
LINE = '#e3e6ea'

CORE_NAME = 'zfuse-core.exe'
PACK_NAME = 'zfuse-pack.exe'

LEVELS = [
    ('1', 'L1 极速', '2 MB 块 · 哈希链 · 四路 Huffman · 最快'),
    ('2', 'L2 均衡', '2 MB 块 · BT4 · 区间编码'),
    ('3', 'L3 高压缩', '4 MB 块 · 4 MB 窗口'),
    ('4', 'L4 极限', '16 MB 块 · 16 MB 窗口 · BWT · 解压慢'),
    ('5', 'L5 最优解析', '4 MB 块 · 价格驱动最优解析 · BWT'),
]


def base_dir():
    if getattr(sys, 'frozen', False):
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))


HERE = base_dir()


def find_exe(name):
    """按 冻结目录 → 环境变量 ZFUSE_BIN → ../build → ./build → PATH 的顺序找程序。"""
    cands = []
    env = os.environ.get('ZFUSE_BIN')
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
    """归档头判定：ZPK2 → zfuse-core，PACK1 → zfuse-pack。"""
    if head[:4] == b'ZPK2':
        return 'core'
    if head[:5] == b'PACK1':
        return 'pack'
    return None


def archive_kind(path):
    try:
        with open(path, 'rb') as f:
            return kind_of_magic(f.read(5))
    except OSError:
        return None


def build_cmd(prog, op, exe, src, dst, threads=None, level=None):
    """拼命令行。只有 zfuse-core 的压缩才带线程数与档位。"""
    cmd = [exe, op, src, dst]
    if prog == 'core' and op == 'c':
        if threads:
            cmd.append(str(threads))
        if level:
            cmd.append(str(level))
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


def selftest():
    """不开界面自检。冻结版没有控制台时把结果写到同目录文件。"""
    core = find_exe(CORE_NAME)
    pack = find_exe(PACK_NAME)
    lines = [
        'base_dir   : %s' % HERE,
        'zfuse-core : %s' % (core or 'NOT FOUND'),
        'zfuse-pack : %s' % (pack or 'NOT FOUND'),
        'magic ZPK2 : %s' % kind_of_magic(b'ZPK2\x00\x00'),
        'magic PACK1: %s' % kind_of_magic(b'PACK1\x00'),
        'magic other: %s' % kind_of_magic(b'XXXXX'),
    ]
    if core and pack:
        lines.append('cmd core c: %s' % ' '.join(build_cmd('core', 'c', core, 'SRC', 'OUT.zp', 8, 5)))
        lines.append('cmd core d: %s' % ' '.join(build_cmd('core', 'd', core, 'A.zp', 'OUTDIR')))
        lines.append('cmd pack c: %s' % ' '.join(build_cmd('pack', 'c', pack, 'SRC', 'OUT.pak')))
        lines.append('cmd pack d: %s' % ' '.join(build_cmd('pack', 'd', pack, 'A.pak', 'OUTDIR')))
    ok = bool(core) and bool(pack)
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


class App:
    def __init__(self, root):
        self.root = root
        root.title('zfuse')
        root.geometry('760x800+60+20')
        root.minsize(720, 720)
        root.configure(bg='#eef1f5')

        self.busy = False
        self.t0 = None
        self.proc = None
        self.cancelled = False
        self.stat = None

        self.core = find_exe(CORE_NAME)
        self.pack = find_exe(PACK_NAME)

        st = ttk.Style()
        try:
            st.theme_use('clam')
        except Exception:
            pass
        st.configure('TFrame', background='#eef1f5')
        st.configure('TLabel', background='white', foreground=INK,
                     font=('Microsoft YaHei UI', 10))
        st.configure('TButton', font=('Microsoft YaHei UI', 10))
        st.configure('TEntry', fieldbackground='white')
        st.configure('TCheckbutton', background='white')
        st.configure('P.Horizontal.TProgressbar', background=ACCENT,
                     troughcolor='#e8eaed', bordercolor='#e8eaed',
                     lightcolor=ACCENT, darkcolor=ACCENT, thickness=12)

        # 顶栏
        hb = tk.Frame(root, bg=ACCENT, height=64)
        hb.pack(fill='x')
        hb.pack_propagate(False)
        tk.Label(hb, text='zfuse', bg=ACCENT, fg='white',
                 font=('Microsoft YaHei UI', 22, 'bold')).pack(side='left', padx=22)
        tk.Label(hb, text='文件夹无损压缩 · 五档', bg=ACCENT, fg='#dbeafe',
                 font=('Microsoft YaHei UI', 11)).pack(side='left')
        self.v_state = tk.StringVar(value='就绪')
        tk.Label(hb, textvariable=self.v_state, bg=ACCENT, fg='white',
                 font=('Microsoft YaHei UI', 11)).pack(side='right', padx=22)

        body = tk.Frame(root, bg='#eef1f5')
        body.pack(fill='both', expand=True, padx=18, pady=14)

        # 输入卡
        c1 = tk.Frame(body, bg='white', highlightbackground=LINE, highlightthickness=1)
        c1.pack(fill='x', pady=(0, 12))
        inner = tk.Frame(c1, bg='white')
        inner.pack(fill='x', padx=18, pady=16)

        self.v_src = tk.StringVar()
        self.v_dst = tk.StringVar()
        r = tk.Frame(inner, bg='white'); r.pack(fill='x', pady=4)
        tk.Label(r, text='源路径', bg='white', fg=MUT, width=9, anchor='w',
                 font=('Microsoft YaHei UI', 10)).pack(side='left')
        ttk.Entry(r, textvariable=self.v_src).pack(side='left', fill='x', expand=True)
        ttk.Button(r, text='文件夹', width=7, command=self.pick_src_dir).pack(side='left', padx=(6, 0))
        ttk.Button(r, text='文件', width=6, command=self.pick_src_file).pack(side='left', padx=(4, 0))

        r = tk.Frame(inner, bg='white'); r.pack(fill='x', pady=4)
        tk.Label(r, text='目标', bg='white', fg=MUT, width=9, anchor='w',
                 font=('Microsoft YaHei UI', 10)).pack(side='left')
        ttk.Entry(r, textvariable=self.v_dst).pack(side='left', fill='x', expand=True)
        ttk.Button(r, text='另存为…', command=self.pick_dst_file).pack(side='left', padx=(6, 0))
        ttk.Button(r, text='目录', width=6, command=self.pick_dst_dir).pack(side='left', padx=(4, 0))

        self.lbl_scan = tk.Label(inner, text='', bg='white', fg=GOOD,
                                 font=('Microsoft YaHei UI', 9), anchor='w')
        self.lbl_scan.pack(fill='x', pady=(6, 0))
        self.v_src.trace_add('write', lambda *a: self.scan_async())

        # 参数卡
        c2 = tk.Frame(body, bg='white', highlightbackground=LINE, highlightthickness=1)
        c2.pack(fill='x', pady=(0, 12))
        in2 = tk.Frame(c2, bg='white')
        in2.pack(fill='x', padx=18, pady=16)

        r = tk.Frame(in2, bg='white'); r.pack(fill='x')
        tk.Label(r, text='程序', bg='white', fg=MUT, width=9, anchor='w',
                 font=('Microsoft YaHei UI', 10)).pack(side='left')
        self.v_prog = tk.StringVar(value='core')
        ttk.Radiobutton(r, text='zfuse-core（压缩）', value='core', variable=self.v_prog,
                        command=self.on_prog).pack(side='left')
        ttk.Radiobutton(r, text='zfuse-pack（只打包）', value='pack', variable=self.v_prog,
                        command=self.on_prog).pack(side='left', padx=(12, 0))

        r = tk.Frame(in2, bg='white'); r.pack(fill='x', pady=(10, 0))
        tk.Label(r, text='档位', bg='white', fg=MUT, width=9, anchor='w',
                 font=('Microsoft YaHei UI', 10)).pack(side='left')
        self.v_level = tk.StringVar(value=LEVELS[0][1])
        self.cb = ttk.Combobox(r, values=[l[1] for l in LEVELS], width=14,
                               textvariable=self.v_level, state='readonly')
        self.cb.pack(side='left')
        self.cb.bind('<<ComboboxSelected>>', lambda e: self.on_level())
        tk.Label(r, text='线程', bg='white', fg=MUT,
                 font=('Microsoft YaHei UI', 10)).pack(side='left', padx=(24, 4))
        self.v_thr = tk.IntVar(value=os.cpu_count() or 8)
        self.spin = ttk.Spinbox(r, from_=1, to=24, width=5, textvariable=self.v_thr)
        self.spin.pack(side='left')

        self.lbl_level = tk.Label(in2, text='', bg='white', fg=MUT, anchor='w',
                                  font=('Microsoft YaHei UI', 9))
        self.lbl_level.pack(fill='x', pady=(8, 0))

        self.lbl_missing = tk.Label(in2, text='', bg='white', fg=BAD, anchor='w',
                                    font=('Microsoft YaHei UI', 9))
        self.lbl_missing.pack(fill='x', pady=(4, 0))

        # 操作卡
        c3 = tk.Frame(body, bg='white', highlightbackground=LINE, highlightthickness=1)
        c3.pack(fill='x', pady=(0, 12))
        in3 = tk.Frame(c3, bg='white')
        in3.pack(fill='x', padx=18, pady=14)

        r = tk.Frame(in3, bg='white'); r.pack(fill='x')
        self.btn_c = tk.Button(r, text='开始压缩', command=self.do_compress,
                               bg=ACCENT, fg='white', activebackground=ACCENT_D,
                               activeforeground='white', relief='flat', bd=0,
                               font=('Microsoft YaHei UI', 11, 'bold'),
                               width=13, cursor='hand2')
        self.btn_c.pack(side='left', ipady=7)
        self.btn_d = tk.Button(r, text='解压', command=self.do_decompress,
                               bg='#e8eaed', fg=INK, activebackground='#d8dbe0',
                               relief='flat', bd=0,
                               font=('Microsoft YaHei UI', 11), width=9, cursor='hand2')
        self.btn_d.pack(side='left', padx=8, ipady=7)
        self.btn_x = tk.Button(r, text='停止', command=self.do_cancel,
                               bg='#e8eaed', fg='#c0c4c9', activebackground='#fecaca',
                               relief='flat', bd=0, state='disabled',
                               font=('Microsoft YaHei UI', 11), width=7)
        self.btn_x.pack(side='left', padx=(0, 8), ipady=7)

        self.v_time = tk.StringVar(value='0.00 s')
        tk.Label(r, textvariable=self.v_time, bg='white', fg=ACCENT,
                 font=('Consolas', 20, 'bold')).pack(side='right')

        pr = tk.Frame(in3, bg='white'); pr.pack(fill='x', pady=(12, 0))
        self.pb = ttk.Progressbar(pr, mode='determinate', maximum=100, length=100,
                                  style='P.Horizontal.TProgressbar')
        self.pb.pack(side='left', fill='x', expand=True)
        self.v_pct = tk.StringVar(value='')
        tk.Label(pr, textvariable=self.v_pct, bg='white', fg=MUT, width=6,
                 font=('Microsoft YaHei UI', 9)).pack(side='left', padx=(8, 0))

        # 结果仪表盘
        c4 = tk.Frame(body, bg='white', highlightbackground=LINE, highlightthickness=1)
        c4.pack(fill='x', pady=(0, 12))
        in4 = tk.Frame(c4, bg='white')
        in4.pack(fill='x', padx=8, pady=14)
        self.cells = {}
        defs = [('orig', '原始大小'), ('out', '压缩后'), ('ratio', '压缩比'),
                ('save', '节省'), ('speed', '速度'), ('time', '耗时')]
        for i in range(3):
            in4.grid_columnconfigure(i, weight=1)
        for i, (k, title) in enumerate(defs):
            cell = tk.Frame(in4, bg='white')
            cell.grid(row=i // 3, column=i % 3, sticky='nsew', padx=8, pady=6)
            tk.Label(cell, text=title, bg='white', fg=MUT,
                     font=('Microsoft YaHei UI', 9)).pack(anchor='center')
            v = tk.StringVar(value='—')
            tk.Label(cell, textvariable=v, bg='white', fg=INK,
                     font=('Microsoft YaHei UI', 15, 'bold')).pack(anchor='center', pady=(2, 0))
            self.cells[k] = v

        # 日志卡
        c5 = tk.Frame(body, bg='white', highlightbackground=LINE, highlightthickness=1)
        c5.pack(fill='both', expand=True)
        in5 = tk.Frame(c5, bg='white')
        in5.pack(fill='both', expand=True, padx=14, pady=12)
        tk.Label(in5, text='日志', bg='white', fg=MUT, anchor='w',
                 font=('Microsoft YaHei UI', 9)).pack(fill='x')
        self.log = tk.Text(in5, height=6, font=('Consolas', 9), wrap='word',
                           relief='flat', bg=CARD, fg='#374151', bd=0,
                           padx=8, pady=6)
        sb = ttk.Scrollbar(in5, command=self.log.yview)
        self.log.configure(yscrollcommand=sb.set)
        self.log.pack(side='left', fill='both', expand=True, pady=(4, 0))
        sb.pack(side='right', fill='y', pady=(4, 0))

        self.on_prog()
        self.root.after(80, self.tick)

    # ---------- 小工具 ----------
    def pt(self, s):
        self.log.insert('end', s + '\n')
        self.log.see('end')

    def prog(self):
        return self.v_prog.get()

    def exe_for(self, prog):
        return self.core if prog == 'core' else self.pack

    def level(self):
        for code, name, _ in LEVELS:
            if name == self.v_level.get():
                return code
        return '1'

    def on_prog(self):
        is_core = self.prog() == 'core'
        self.cb.configure(state='readonly' if is_core else 'disabled')
        self.spin.configure(state='normal' if is_core else 'disabled')
        self.on_level()
        missing = []
        if not self.core:
            missing.append(CORE_NAME)
        if not self.pack:
            missing.append(PACK_NAME)
        self.lbl_missing.configure(
            text=('找不到：%s（把 exe 放到本程序同目录，或设环境变量 ZFUSE_BIN）' % '、'.join(missing))
            if missing else '')

    def on_level(self):
        if self.prog() != 'core':
            self.lbl_level.configure(text='zfuse-pack 只打包不压缩，没有档位。')
            return
        for code, name, desc in LEVELS:
            if name == self.v_level.get():
                self.lbl_level.configure(text=desc)
                return

    # ---------- 选择路径 ----------
    def pick_src_dir(self):
        p = filedialog.askdirectory(title='选择要压缩的文件夹')
        if p:
            self.v_src.set(p)
            ext = '.zp' if self.prog() == 'core' else '.pak'
            self.v_dst.set(p.rstrip('\\/') + ext)

    def pick_src_file(self):
        p = filedialog.askopenfilename(title='选择文件（压缩源 或 待解压的归档）')
        if p:
            self.v_src.set(p)
            if archive_kind(p):
                self.v_dst.set('')
            else:
                ext = '.zp' if self.prog() == 'core' else '.pak'
                self.v_dst.set(p + ext)

    def pick_dst_file(self):
        ext = '.zp' if self.prog() == 'core' else '.pak'
        p = filedialog.asksaveasfilename(title='保存为', defaultextension=ext)
        if p:
            self.v_dst.set(p)

    def pick_dst_dir(self):
        p = filedialog.askdirectory(title='解压到')
        if p:
            self.v_dst.set(p)

    def scan_async(self):
        p = self.v_src.get().strip()
        if not p or not os.path.exists(p):
            self.lbl_scan.configure(text='')
            self.stat = None
            return
        threading.Thread(target=self._scan, args=(p,), daemon=True).start()

    def _scan(self, p):
        n = 0
        t = 0
        try:
            if os.path.isdir(p):
                for r, _, fs in os.walk(p):
                    for f in fs:
                        try:
                            t += os.path.getsize(os.path.join(r, f)); n += 1
                        except OSError:
                            pass
            else:
                t = os.path.getsize(p); n = 1
        except OSError:
            return
        self.stat = (n, t)
        self.root.after(0, lambda: self.lbl_scan.configure(
            text='已扫描 %s 个文件 · %s' % (format(n, ','), human(t))))
        self.root.after(0, lambda: self.cells['orig'].set(human(t)))

    # ---------- 运行 ----------
    def tick(self):
        if self.busy and self.t0:
            self.v_time.set('%.2f s' % (time.perf_counter() - self.t0))
        self.root.after(80, self.tick)

    def set_busy(self, b, indeterminate=False):
        self.busy = b
        self.btn_c.configure(state='disabled' if b else 'normal',
                             bg='#9fc7f5' if b else ACCENT)
        self.btn_d.configure(state='disabled' if b else 'normal')
        if b:
            self.btn_x.configure(state='normal', bg='#dc2626', fg='white', cursor='hand2')
        else:
            self.btn_x.configure(state='disabled', bg='#e8eaed', fg='#c0c4c9', cursor='')
        self.v_state.set('运行中…' if b else '就绪')
        self.pb.stop()
        self.pb.configure(mode='indeterminate' if indeterminate else 'determinate')
        self.pb['value'] = 0
        if b and indeterminate:
            self.pb.start(60)
        self.v_pct.set('')

    def reset_cells(self):
        for k in self.cells:
            if k != 'orig':
                self.cells[k].set('—')
        if self.stat:
            self.cells['orig'].set(human(self.stat[1]))

    def set_prog(self, pct):
        pct = max(0.0, min(100.0, pct))
        self.pb['value'] = pct
        self.v_pct.set('%.0f%%' % pct)

    def run(self, cmd):
        """跑子进程，返回 (退出码, 去掉 PROG 行的输出)。PROG 行只喂进度条。"""
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, encoding='utf-8', errors='replace',
                                     creationflags=CW, bufsize=1)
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
                                v = d * 100.0 / t
                                self.root.after(0, lambda x=v: self.set_prog(x))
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
        self.cancelled = True
        if self.proc and self.proc.poll() is None:
            try:
                subprocess.call(['taskkill', '/F', '/T', '/PID', str(self.proc.pid)],
                                creationflags=CW,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except Exception:
                pass
            try:
                self.proc.terminate()
            except Exception:
                pass
        self.pt('已停止')

    def _show_cancel(self):
        self.set_busy(False)
        self.v_state.set('已停止')
        self.cells['ratio'].set('已停止')
        if self.t0:
            self.cells['time'].set('%.2f s' % (time.perf_counter() - self.t0))

    def _show_ok(self, orig, out):
        dt = max(1e-6, time.perf_counter() - self.t0)
        self.cells['orig'].set(human(orig))
        self.cells['out'].set(human(out))
        self.cells['ratio'].set('%.3fx' % (orig / out)) if out else self.cells['ratio'].set('—')
        self.cells['save'].set('%.1f%%' % ((orig - out) / orig * 100)) if orig else self.cells['save'].set('—')
        self.cells['speed'].set('%.0f MB/s' % (orig / dt / 1048576))
        self.cells['time'].set('%.2f s' % dt)
        self.v_state.set('完成')
        self.pt('完成')

    def q_put_err(self, msg='失败'):
        self.root.after(0, lambda: self.pt(msg))
        self.root.after(0, lambda: self.cells['ratio'].set('失败'))
        self.root.after(0, lambda: self.v_state.set('失败'))

    # ---------- 压缩 ----------
    def do_compress(self):
        if self.busy:
            return
        prog = self.prog()
        exe = self.exe_for(prog)
        if not exe:
            messagebox.showerror('zfuse', '找不到 %s' % (CORE_NAME if prog == 'core' else PACK_NAME))
            return
        src = self.v_src.get().strip()
        dst = self.v_dst.get().strip()
        if not src or not os.path.exists(src):
            messagebox.showerror('zfuse', '请选择要压缩的文件夹或文件')
            return
        if not dst:
            messagebox.showerror('zfuse', '请填写输出归档路径')
            return
        if os.path.isdir(dst):
            messagebox.showerror('zfuse', '输出路径是目录，请改成归档文件名')
            return
        self.reset_cells()
        self.cancelled = False
        self.set_busy(True, indeterminate=(prog != 'core'))
        self.t0 = time.perf_counter()
        threading.Thread(target=self._cw, args=(prog, exe, src, dst), daemon=True).start()

    def _cw(self, prog, exe, src, dst):
        try:
            if os.path.exists(dst):
                os.remove(dst)
            self.pt('压缩：%s → %s' % (src, dst))
            cmd = build_cmd(prog, 'c', exe, src, dst, self.v_thr.get(), self.level())
            rc, log = self.run(cmd)
            if self.cancelled:
                try:
                    if os.path.exists(dst):
                        os.remove(dst)
                except OSError:
                    pass
                self.root.after(0, self._show_cancel)
                return
            for line in (log or '').strip().splitlines()[-6:]:
                if line.strip():
                    self.pt(line.strip())
            if rc != 0 or not os.path.exists(dst) or os.path.getsize(dst) == 0:
                self.q_put_err('压缩失败（退出码 %d）' % rc)
                return
            orig = path_size(src)
            self.root.after(0, lambda: self._show_ok(orig, os.path.getsize(dst)))
        except Exception as ex:
            self.pt('异常：%s' % ex)
            self.q_put_err('失败')
        finally:
            self.root.after(0, lambda: self.set_busy(False))

    # ---------- 解压 ----------
    def do_decompress(self):
        if self.busy:
            return
        src = self.v_src.get().strip()
        if not src or not os.path.isfile(src):
            messagebox.showerror('zfuse', '请把「源路径」选成要解压的归档文件')
            return
        kind = archive_kind(src)
        if not kind:
            messagebox.showerror('zfuse', '这不是 zfuse 归档（文件头不是 ZPK2 或 PACK1）')
            return
        exe = self.exe_for(kind)
        if not exe:
            messagebox.showerror('zfuse', '找不到 %s' % (CORE_NAME if kind == 'core' else PACK_NAME))
            return
        out = self.v_dst.get().strip()
        if not out:
            out = filedialog.askdirectory(title='解压到')
            if not out:
                return
            self.v_dst.set(out)
        if os.path.isfile(out):
            messagebox.showerror('zfuse', '目标路径是文件，请改成输出目录')
            return
        self.reset_cells()
        self.cancelled = False
        self.set_busy(True, indeterminate=(kind != 'core'))
        self.t0 = time.perf_counter()
        threading.Thread(target=self._dw, args=(kind, exe, src, out), daemon=True).start()

    def _dw(self, kind, exe, src, out):
        try:
            os.makedirs(out, exist_ok=True)
            self.pt('解压：%s → %s' % (src, out))
            rc, log = self.run([exe, 'd', src, out])
            for line in (log or '').strip().splitlines()[-6:]:
                if line.strip():
                    self.pt(line.strip())
            if self.cancelled:
                self.root.after(0, self._show_cancel)
                return
            if rc != 0:
                self.q_put_err('解压失败（退出码 %d）' % rc)
                return
            dt = max(1e-6, time.perf_counter() - self.t0)
            self.root.after(0, lambda: self.cells['time'].set('%.2f s' % dt))
            self.root.after(0, lambda: self.v_state.set('完成'))
            self.root.after(0, lambda: self.pt('已解压到 %s' % out))
        except Exception as ex:
            self.pt('异常：%s' % ex)
            self.q_put_err('失败')
        finally:
            self.root.after(0, lambda: self.set_busy(False))


def main():
    if '--selftest' in sys.argv[1:]:
        return selftest()
    root = tk.Tk()
    App(root)
    root.mainloop()
    return 0


if __name__ == '__main__':
    sys.exit(main())
