#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 回归套件：边界 / 异常 / 超长路径 / 大头部 / 各档往返 / 单文件 / 参数校验 / 打包器

用法: python regress.py [core.exe] [workdir] [pack.exe]
默认从本文件所在目录的 build/ 里找 zfuse-core.exe 与 zfuse-pack.exe。
"""
import os, sys, shutil, subprocess, hashlib, random, ctypes

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "build", "zfuse-core.exe")
BASE = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "build", "rt")
PACK = sys.argv[3] if len(sys.argv) > 3 else os.path.join(HERE, "build", "zfuse-pack.exe")
LEVELS = [1, 2, 3, 4, 5]
FAILS = []


def ok(name, cond, detail=""):
    print(("  PASS  " if cond else "  FAIL  ") + name + (("  " + detail) if detail else ""))
    if not cond:
        FAILS.append(name)


def run(args, exe=None):
    # 两个程序的中文提示是 UTF-8 字节流，这里固定按 UTF-8 解，避免落到系统代码页上解码失败
    p = subprocess.run([exe or EXE] + args, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    return p.returncode, p.stdout, p.stderr


def sha(path):
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def digest(root):
    h = {}
    for dp, dn, fn in os.walk(root):
        for d in dn:
            h[os.path.relpath(os.path.join(dp, d), root) + "/"] = "DIR"
        for f in fn:
            p = os.path.join(dp, f)
            h[os.path.relpath(p, root)] = sha(p)
    return h


def lock_exclusive(path):
    """独占打开文件（共享模式 0），让被测程序读它时必然失败。返回句柄或 None。"""
    GENERIC_READ = 0x80000000
    OPEN_EXISTING = 3
    h = ctypes.windll.kernel32.CreateFileW(path, GENERIC_READ, 0, None, OPEN_EXISTING, 0, None)
    if h is None or h == -1 or h == 0xFFFFFFFFFFFFFFFF:
        return None
    return h


def roundtrip(tag, src, levels=LEVELS):
    a = digest(src)
    for lv in levels:
        zp = os.path.join(BASE, "%s_l%d.zp" % (tag, lv))
        out = os.path.join(BASE, "%s_l%d_out" % (tag, lv))
        if os.path.exists(zp): os.remove(zp)
        if os.path.isdir(out): shutil.rmtree(out)
        rc, so, se = run(["c", src, zp, "4", str(lv)])
        if rc != 0:
            ok("%s L%d 压缩" % (tag, lv), False, se.strip()[:120]); continue
        rc, so, se = run(["d", zp, out])
        if rc != 0:
            ok("%s L%d 解压" % (tag, lv), False, se.strip()[:120]); continue
        b = digest(out)
        same = (a == b)
        ok("%s L%d 往返" % (tag, lv), same,
           "%d 项" % len(a) if same else "差异 %d 项" % len(set(a.items()) ^ set(b.items())))


def t_boundary():
    print("[边界树]")
    src = os.path.join(BASE, "bnd")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(os.path.join(src, "a", "b", "c"))
    rnd = random.Random(12345)
    def w(rel, data):
        p = os.path.join(src, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, "wb").write(data)
    w("empty.bin", b"")
    w("one.bin", b"\x42")
    w("zeros.bin", b"\x00" * 100000)
    w("same.bin", b"A" * 300000)
    w("rand.bin", bytes(rnd.getrandbits(8) for _ in range(200000)))
    w("a/b/c/deep.bin", b"deep" * 1000)
    w("name with space.txt", b"hello world\n" * 500)
    w("\u4e2d\u6587\u540d.txt", ("\u4e2d\u6587").encode("utf-8") * 500)
    w("block2m.bin", bytes(rnd.getrandbits(8) for _ in range(2 * 1024 * 1024)))
    w("block2m_p1.bin", b"X" * (2 * 1024 * 1024 + 1))
    w("tail.bin", b"tail" * 3)
    roundtrip("bnd", src)


def t_empty_dir():
    print("[空目录]")
    src = os.path.join(BASE, "emptydir")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(src)
    roundtrip("emptydir", src, levels=[1, 2])


def t_longpath():
    print("[超长路径]")
    src = os.path.join(BASE, "lp")
    if os.path.isdir(src): shutil.rmtree(src)
    p = src
    while len(p) < 330:
        p = os.path.join(p, "d" * 20)
    os.makedirs(p)
    open(os.path.join(p, "f" * 40 + ".bin"), "wb").write(b"long path payload\n" * 2000)
    roundtrip("lp", src, levels=[1, 2])


def t_bighdr():
    print("[12000 文件大头部]")
    src = os.path.join(BASE, "big")
    if os.path.isdir(src): shutil.rmtree(src)
    for i in range(120):
        os.makedirs(os.path.join(src, "dir%03d" % i), exist_ok=True)
    for i in range(120):
        for j in range(100):
            open(os.path.join(src, "dir%03d" % i, "f%03d_%03d.txt" % (i, j)), "wb").write(
                ("payload %d-%d\n" % (i, j)).encode() * 20)
    roundtrip("big", src, levels=[1, 2])


def t_single_file():
    print("[单文件源]")
    src = os.path.join(BASE, "single_src.bin")
    rnd = random.Random(7)
    open(src, "wb").write(bytes(rnd.getrandbits(8) for _ in range(300000)) + b"tail" * 1000)
    want = sha(src)
    for lv in LEVELS:
        zp = os.path.join(BASE, "single_l%d.zp" % lv)
        out = os.path.join(BASE, "single_l%d_out" % lv)
        if os.path.exists(zp): os.remove(zp)
        if os.path.isdir(out): shutil.rmtree(out)
        rc, so, se = run(["c", src, zp, "4", str(lv)])
        if rc != 0:
            ok("单文件 L%d 压缩" % lv, False, se.strip()[:120]); continue
        rc, so, se = run(["d", zp, out])
        if rc != 0:
            ok("单文件 L%d 解压" % lv, False, se.strip()[:120]); continue
        got = os.path.join(out, os.path.basename(src))
        good = os.path.isfile(got) and sha(got) == want
        ok("单文件 L%d 往返" % lv, good, "" if good else "内容不一致或文件缺失")


def t_args():
    print("[参数校验]")
    rc, so, se = run([])
    ok("无参数打印用法并退出", rc != 0 and "usage" in se.lower(), "exit=%d" % rc)
    rc, so, se = run(["x", BASE, os.path.join(BASE, "x.zp")])
    ok("未知子命令被拒", rc != 0, "exit=%d" % rc)

    src = os.path.join(BASE, "args_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(src)
    open(os.path.join(src, "f.bin"), "wb").write(b"payload" * 1000)
    zp = os.path.join(BASE, "args.zp")
    if os.path.exists(zp): os.remove(zp)

    rc, so, se = run(["c", src, zp, "4", "9"])
    ok("非法档位被拒", rc != 0 and "1..5" in se, "exit=%d" % rc)
    ok("非法档位不留输出", not os.path.exists(zp))

    rc, so, se = run(["c", src, zp, "0", "1"])
    ok("线程数非法时回退全部核", rc == 0 and os.path.exists(zp), "exit=%d" % rc)
    if os.path.exists(zp): os.remove(zp)


def t_zpak():
    print("[旧 ZPAK 归档]")
    # 构造一个"帧头合法、载荷是旧 ZPAK 魔数"的归档，让它走到解码分派而不是被帧头挡掉
    zp = os.path.join(BASE, "old.zpak")
    payload = b"ZPAK" + b"\x00" * 60
    frame = (1024).to_bytes(4, "little") + len(payload).to_bytes(4, "little") + payload
    open(zp, "wb").write(frame)
    rc, so, se = run(["d", zp, os.path.join(BASE, "old_out")])
    ok("旧 ZPAK 被拒绝", rc != 0 and "ZPK2" in se, se.strip()[:80])


def t_truncated():
    print("[截断归档]")
    src = os.path.join(BASE, "trunc_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(src)
    for i in range(50):
        open(os.path.join(src, "f%03d.bin" % i), "wb").write(bytes((i * 7 + k) & 0xFF for k in range(40000)))
    zp = os.path.join(BASE, "trunc.zp")
    rc, so, se = run(["c", src, zp, "4", "2"])
    if rc != 0:
        ok("截断前置压缩", False, se.strip()[:80]); return
    data = open(zp, "rb").read()
    half = zp + ".half"
    open(half, "wb").write(data[:len(data) // 2])
    rc, so, se = run(["d", half, os.path.join(BASE, "trunc_out")])
    ok("截断归档报错退出", rc != 0, "exit=%d" % rc)


def t_locked():
    print("[锁定文件]")
    src = os.path.join(BASE, "lock_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(src)
    for i in range(10):
        open(os.path.join(src, "f%02d.bin" % i), "wb").write(b"ok %d\n" % i * 5000)
    locked = os.path.join(src, "f05.bin")
    h = lock_exclusive(locked)
    if h is None:
        ok("锁定文件（无法加锁，跳过）", True); return
    zp = os.path.join(BASE, "lock.zp")
    if os.path.exists(zp): os.remove(zp)
    rc, so, se = run(["c", src, zp, "4", "2"])
    ctypes.windll.kernel32.CloseHandle(h)
    ok("锁定文件报错退出", rc != 0, "exit=%d" % rc)
    ok("锁定时不留半成品输出", (not os.path.exists(zp)) or os.path.getsize(zp) == 0,
       "size=%s" % (os.path.getsize(zp) if os.path.exists(zp) else "absent"))


def t_badpath():
    print("[不存在的路径]")
    rc, so, se = run(["c", os.path.join(BASE, "no_such_dir"), os.path.join(BASE, "x.zp"), "4", "2"])
    ok("不存在路径报错退出", rc != 0, "exit=%d" % rc)


def t_pack():
    if not os.path.isfile(PACK):
        print("[打包器] 跳过：找不到 %s" % PACK)
        return
    print("[打包器]")

    rc, so, se = run([], exe=PACK)
    ok("打包器无参数打印用法并退出", rc != 0 and "usage" in se.lower(), "exit=%d" % rc)

    src = os.path.join(BASE, "pak_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(os.path.join(src, "sub"))
    open(os.path.join(src, "a.bin"), "wb").write(b"A" * 100000)
    open(os.path.join(src, "sub", "b.txt"), "wb").write("中文内容\n".encode("utf-8") * 500)
    open(os.path.join(src, "empty.bin"), "wb").write(b"")
    a = digest(src)
    pak = os.path.join(BASE, "t.pak")
    out = os.path.join(BASE, "pak_out")
    if os.path.exists(pak): os.remove(pak)
    if os.path.isdir(out): shutil.rmtree(out)
    rc, so, se = run(["c", src, pak], exe=PACK)
    ok("打包", rc == 0 and os.path.exists(pak), se.strip()[:120])
    if rc == 0:
        rc, so, se = run(["d", pak, out], exe=PACK)
        ok("解包", rc == 0, se.strip()[:120])
        same = digest(out) == a
        ok("打包往返", rc == 0 and same,
           "%d 项" % len(a) if same else "内容不一致")

    one = os.path.join(BASE, "pak_one.bin")
    open(one, "wb").write(b"single file payload\n" * 2000)
    pak1 = os.path.join(BASE, "one.pak")
    out1 = os.path.join(BASE, "one_out")
    if os.path.exists(pak1): os.remove(pak1)
    if os.path.isdir(out1): shutil.rmtree(out1)
    rc, so, se = run(["c", one, pak1], exe=PACK)
    ok("打包单文件", rc == 0 and os.path.exists(pak1), se.strip()[:120])
    if rc == 0:
        rc, so, se = run(["d", pak1, out1], exe=PACK)
        got = os.path.join(out1, os.path.basename(one))
        ok("单文件打包往返", rc == 0 and os.path.isfile(got) and sha(got) == sha(one),
           se.strip()[:120])

    lock_src = os.path.join(BASE, "pak_lock")
    if os.path.isdir(lock_src): shutil.rmtree(lock_src)
    os.makedirs(lock_src)
    for i in range(5):
        open(os.path.join(lock_src, "f%02d.bin" % i), "wb").write(b"payload %d\n" % i * 3000)
    h = lock_exclusive(os.path.join(lock_src, "f02.bin"))
    if h is None:
        ok("打包器锁定文件（无法加锁，跳过）", True)
    else:
        pak2 = os.path.join(BASE, "lock.pak")
        if os.path.exists(pak2): os.remove(pak2)
        rc, so, se = run(["c", lock_src, pak2], exe=PACK)
        ctypes.windll.kernel32.CloseHandle(h)
        ok("打包器锁定文件报错退出", rc != 0, "exit=%d" % rc)
        ok("打包器不留半成品输出", (not os.path.exists(pak2)) or os.path.getsize(pak2) == 0,
           "size=%s" % (os.path.getsize(pak2) if os.path.exists(pak2) else "absent"))


def main():
    if not os.path.isfile(EXE):
        print("找不到 %s —— 先编译，或把路径作为第一个参数传进来" % EXE)
        return 2
    if os.path.isdir(BASE): shutil.rmtree(BASE)
    os.makedirs(BASE)
    t_boundary()
    t_empty_dir()
    t_longpath()
    t_bighdr()
    t_single_file()
    t_args()
    t_zpak()
    t_truncated()
    t_locked()
    t_badpath()
    t_pack()
    print("")
    if FAILS:
        print("FAIL %d 项: %s" % (len(FAILS), ", ".join(FAILS)))
        return 1
    print("全部 PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
