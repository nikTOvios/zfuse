#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""zfuse 回归套件：边界 / 异常 / 超长路径 / 大头部 / 各档往返 / 单文件 / 参数校验 / 打包器

用法: python regress.py [core.exe] [workdir] [pack.exe]
默认从本文件所在目录的 build/ 里找 zfuse-core.exe 与 zfuse-pack.exe。
"""
import os, sys, shutil, subprocess, hashlib, random, ctypes, json

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "build", "zfuse-core.exe")
BASE = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "build", "rt")
PACK = sys.argv[3] if len(sys.argv) > 3 else os.path.join(HERE, "build", "zfuse-pack.exe")
LEVELS = [1, 2, 3, 4, 5]
FAILS = []
SKIPS = []


def ok(name, cond, detail=""):
    print(("  PASS  " if cond else "  FAIL  ") + name + (("  " + detail) if detail else ""))
    if not cond:
        FAILS.append(name)


def skip(name, detail=""):
    print("  SKIP  " + name + (("  " + detail) if detail else ""))
    SKIPS.append(name)


def run(args, exe=None, env_extra=None):
    # 两个程序的中文提示是 UTF-8 字节流，这里固定按 UTF-8 解，避免落到系统代码页上解码失败
    # 默认清掉 ZFUSE_PASS / ZFUSE_KDF_ITERS：机器上若设了全局密码变量，明文用例会被带偏
    env = dict(os.environ)
    env.pop("ZFUSE_PASS", None)
    env.pop("ZFUSE_KDF_ITERS", None)
    if env_extra:
        env.update(env_extra)
    p = subprocess.run([exe or EXE] + args, capture_output=True, text=True,
                       encoding="utf-8", errors="replace", env=env)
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


_K32 = ctypes.WinDLL('kernel32', use_last_error=True)
_K32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
                             ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
_K32.CreateFileW.restype = ctypes.c_void_p
_K32.CloseHandle.argtypes = [ctypes.c_void_p]
_K32.CloseHandle.restype = ctypes.c_int
_INVALID_HANDLE = ctypes.c_void_p(-1).value


def lock_exclusive(path):
    """独占打开文件（共享模式 0），让被测程序读它时必然失败。返回句柄或 None。"""
    GENERIC_READ = 0x80000000
    OPEN_EXISTING = 3
    h = _K32.CreateFileW(path, GENERIC_READ, 0, None, OPEN_EXISTING, 0, None)
    if h is None or h == _INVALID_HANDLE:
        return None
    return h


def close_handle(h):
    return _K32.CloseHandle(h)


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
        skip("锁定文件（无法加锁）", "OS refused exclusive open"); return
    zp = os.path.join(BASE, "lock.zp")
    if os.path.exists(zp): os.remove(zp)
    rc, so, se = run(["c", src, zp, "4", "2"])
    close_handle(h)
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
        exp_len = (13 + (2 + len(b"sub"))
                   + (2 + len(b"a.bin") + 8 + 100000)
                   + (2 + len(b"sub\\b.txt") + 8 + len("中文内容\n".encode("utf-8") * 500))
                   + (2 + len(b"empty.bin") + 8 + 0))
        ok("PACK1 长度精确=序列化长度", os.path.getsize(pak) == exp_len,
           "size=%d exp=%d" % (os.path.getsize(pak), exp_len))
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
        skip("打包器锁定文件（无法加锁）", "OS refused exclusive open")
    else:
        pak2 = os.path.join(BASE, "lock.pak")
        if os.path.exists(pak2): os.remove(pak2)
        rc, so, se = run(["c", lock_src, pak2], exe=PACK)
        close_handle(h)
        ok("打包器锁定文件报错退出", rc != 0, "exit=%d" % rc)
        ok("打包器不留半成品输出", (not os.path.exists(pak2)) or os.path.getsize(pak2) == 0,
           "size=%s" % (os.path.getsize(pak2) if os.path.exists(pak2) else "absent"))


def t_encrypt():
    print("[加密归档 ZPK3]")
    src = os.path.join(BASE, "enc_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(os.path.join(src, "sub"))
    rnd = random.Random(2026)
    open(os.path.join(src, "rnd.bin"), "wb").write(bytes(rnd.getrandbits(8) for _ in range(1200000)))
    open(os.path.join(src, "rep.txt"), "wb").write(b"the quick brown fox jumps over the lazy dog\n" * 60000)
    open(os.path.join(src, "sub", "cn.txt"), "wb").write(("加密归档测试\n" * 20000).encode("utf-8"))
    open(os.path.join(src, "empty.bin"), "wb").write(b"")
    a = digest(src)
    pw = "p@ss-中文-2026"

    for lv in (1, 2, 5):
        zp = os.path.join(BASE, "enc_l%d.zp" % lv)
        out = os.path.join(BASE, "enc_l%d_out" % lv)
        if os.path.exists(zp): os.remove(zp)
        if os.path.isdir(out): shutil.rmtree(out)
        rc, so, se = run(["c", src, zp, "4", str(lv)], env_extra={"ZFUSE_PASS": pw, "ZFUSE_KDF_ITERS": "1000"})
        if rc != 0 or not os.path.exists(zp):
            ok("加密 L%d 压缩" % lv, False, se.strip()[:120]); continue
        hdr = open(zp, "rb").read(52)
        ok("加密 L%d 容器头 ZPK3/版本/迭代数" % lv,
           hdr[:4] == b"ZPK3" and hdr[4:8] == b"\x01\x01\x01\x00" and int.from_bytes(hdr[8:12], "little") == 1000,
           "magic=%r iters=%d" % (hdr[:4], int.from_bytes(hdr[8:12], "little")))
        ok("加密 L%d 盐与 nonce 非全零" % lv, any(hdr[12:28]) and any(hdr[28:36]))
        rc, so, se = run(["d", zp, out], env_extra={"ZFUSE_PASS": pw})
        good = rc == 0 and os.path.isdir(out) and digest(out) == a
        ok("加密 L%d 往返" % lv, good, se.strip()[:120] if not good else "%d 项" % len(a))

    zp = os.path.join(BASE, "enc_l2.zp")
    rc, so, se = run(["d", zp, os.path.join(BASE, "enc_bad_pw")], env_extra={"ZFUSE_PASS": "wrong-pw"})
    ok("加密归档错口令被拒", rc != 0 and "wrong password" in se, se.strip()[:80])
    rc, so, se = run(["d", zp, os.path.join(BASE, "enc_no_pw")])
    ok("加密归档缺口令被拒", rc != 0 and "password" in se, se.strip()[:80])

    data = bytearray(open(zp, "rb").read())
    data[52 + 8 + 33] ^= 0x5A          # 改第 0 帧密文里的一个字节
    bad = os.path.join(BASE, "enc_tamper_data.zp"); open(bad, "wb").write(bytes(data))
    rc, so, se = run(["d", bad, os.path.join(BASE, "enc_bad1")], env_extra={"ZFUSE_PASS": pw})
    ok("加密归档篡改密文被拒", rc != 0 and "authentication" in se, se.strip()[:100])
    data = bytearray(open(zp, "rb").read())
    data[-1] ^= 0x01                   # 改最后一帧的标签
    bad2 = os.path.join(BASE, "enc_tamper_tag.zp"); open(bad2, "wb").write(bytes(data))
    rc, so, se = run(["d", bad2, os.path.join(BASE, "enc_bad2")], env_extra={"ZFUSE_PASS": pw})
    ok("加密归档篡改标签被拒", rc != 0, "exit=%d" % rc)
    trunc = os.path.join(BASE, "enc_trunc.zp"); open(trunc, "wb").write(open(zp, "rb").read()[:-7])
    rc, so, se = run(["d", trunc, os.path.join(BASE, "enc_bad3")], env_extra={"ZFUSE_PASS": pw})
    ok("加密归档截断被拒", rc != 0, "exit=%d" % rc)

    # 默认迭代数写进头部；解码端按头部派生，与编码端环境变量无关
    small = os.path.join(BASE, "enc_small_src")
    if os.path.isdir(small): shutil.rmtree(small)
    os.makedirs(small)
    open(os.path.join(small, "hello.txt"), "wb").write(b"hello encrypted\n" * 100)
    zpd = os.path.join(BASE, "enc_default.zp")
    rc, so, se = run(["c", small, zpd, "2", "1"], env_extra={"ZFUSE_PASS": "default-iters-pw"})
    hdr = open(zpd, "rb").read(12) if os.path.exists(zpd) else b""
    ok("默认 PBKDF2 迭代数 600000", rc == 0 and len(hdr) == 12 and int.from_bytes(hdr[8:12], "little") == 600000,
       "iters=%s" % (int.from_bytes(hdr[8:12], "little") if len(hdr) == 12 else "?"))
    outd = os.path.join(BASE, "enc_default_out")
    rc, so, se = run(["d", zpd, outd], env_extra={"ZFUSE_PASS": "default-iters-pw"})
    ok("默认迭代数归档可解", rc == 0 and os.path.isfile(os.path.join(outd, "hello.txt")), se.strip()[:80])

    # 明文归档不受 ZFUSE_PASS 环境变量影响（没有加密头就走明文路径）
    plain = os.path.join(BASE, "enc_plain.zp")
    rc, so, se = run(["c", small, plain, "2", "1"])
    head4 = open(plain, "rb").read(4) if os.path.exists(plain) else b""
    ok("无密码时不生成 ZPK3", rc == 0 and head4 != b"ZPK3", "head=%r" % head4)
    outd2 = os.path.join(BASE, "enc_plain_out")
    rc, so, se = run(["d", plain, outd2], env_extra={"ZFUSE_PASS": "ignored"})
    ok("明文归档在设了密码变量时仍可解", rc == 0 and os.path.isfile(os.path.join(outd2, "hello.txt")), se.strip()[:80])


def _zpk2_stored(dirs, files, bsz=2 * 1024 * 1024):
    """手工拼一个单帧、原样存储的 ZPK2 归档（用于喂恶意头部）：files=[(name, size)]"""
    body = b""
    for d in dirs:
        body += len(d).to_bytes(4, "little") + d
    for n, sz in files:
        body += len(n).to_bytes(4, "little") + n + sz.to_bytes(8, "little")
    total = 20 + len(body)
    raw = b"ZPK2" + len(files).to_bytes(4, "little") + len(dirs).to_bytes(4, "little") + \
          total.to_bytes(4, "little") + bsz.to_bytes(4, "little") + body
    rl = len(raw)
    return rl.to_bytes(4, "little") + rl.to_bytes(4, "little") + raw


def t_security():
    print("[安全：恶意路径与坏帧]")
    sec = os.path.join(BASE, "sec")
    if os.path.isdir(sec): shutil.rmtree(sec)
    os.makedirs(sec)
    marker = os.path.join(BASE, "evil.txt")
    if os.path.exists(marker): os.remove(marker)

    bad_names = [b"..\\evil.txt", b"..\\..\\evil.txt", b"a\\..\\..\\evil.txt", b"C:\\evil.txt",
                 b"C:evil.txt", b"/evil.txt", b"\\evil.txt", b"a\\\\b.txt", b"a\\.\\b.txt",
                 b"trail\\", b"a\\:stream", b"evil.txt\x00.png",
                 b"CON", b"sub\\nul.txt", b"aux.txt", b"COM1.log", b"lpt9", b"space ", b"dot.",
                 b"bad?.txt", b"a<b", b"a|b", b"a\x01b", b"\xff\xfe.txt"]
    for i, nm in enumerate(bad_names):
        p = os.path.join(sec, "bad%d.zp" % i)
        open(p, "wb").write(_zpk2_stored([], [(nm, 0)]))
        od = os.path.join(sec, "bad%d_out" % i)
        rc, so, se = run(["d", p, od])
        left = os.path.isdir(od) and any(os.scandir(od))
        ok("恶意文件名被拒 %r" % nm, rc != 0 and not os.path.exists(marker) and not left,
           se.strip().splitlines()[0][:60] if se.strip() else "")

    p = os.path.join(sec, "bad_dir.zp")
    open(p, "wb").write(_zpk2_stored([b"..\\..\\escaped"], []))
    rc, so, se = run(["d", p, os.path.join(sec, "bad_dir_out")])
    ok("恶意目录条目被拒", rc != 0 and not os.path.exists(os.path.join(BASE, "escaped")),
       se.strip().splitlines()[0][:60] if se.strip() else "")

    p = os.path.join(sec, "bad_mix.zp")
    open(p, "wb").write(_zpk2_stored([b"gooddir", b"..\\..\\bad"], []))
    od = os.path.join(sec, "bad_mix_out")
    rc, so, se = run(["d", p, od])
    ok("坏头部不留半截目录树", rc != 0 and not os.path.isdir(os.path.join(od, "gooddir")), "exit=%d" % rc)

    p = os.path.join(sec, "good.zp")
    open(p, "wb").write(_zpk2_stored([b"sub"], [(b"sub\\ok.txt", 0)]))
    od = os.path.join(sec, "good_out")
    rc, so, se = run(["d", p, od])
    ok("合法相对路径原样归档可解", rc == 0 and os.path.isfile(os.path.join(od, "sub", "ok.txt")), se.strip()[:80])

    for tag, label, blob in [("cl0", "cl==0", (64).to_bytes(4, "little") + (0).to_bytes(4, "little")),
                             ("rl0", "rl==0", (0).to_bytes(4, "little") + (0).to_bytes(4, "little")),
                             ("clgtrl", "cl>rl", (64).to_bytes(4, "little") + (128).to_bytes(4, "little")),
                             ("empty", "空文件", b""),
                             ("garbage", "垃圾字节", b"not an archive at all")]:
        p = os.path.join(sec, "frame_%s.zp" % tag)
        open(p, "wb").write(blob)
        rc, so, se = run(["d", p, os.path.join(sec, "frame_%s_out" % tag)])
        ok("坏归档被拒：%s" % label, rc != 0, "exit=%d" % rc)

    # 保留名的近似名字（不是保留名）必须仍然可解
    p = os.path.join(sec, "reserved_like.zp")
    open(p, "wb").write(_zpk2_stored([], [(b"console.txt", 0), (b"con_file.txt", 0)]))
    od = os.path.join(sec, "reserved_like_out")
    rc, so, se = run(["d", p, od])
    ok("保留名近似名字可解", rc == 0 and os.path.isfile(os.path.join(od, "console.txt")) and os.path.isfile(os.path.join(od, "con_file.txt")), se.strip()[:80])

    # 重复名 / 大小写冲突 / 文件目录同名 / 文件挡住子路径
    conflicts = [
        ("重复文件", [], [(b"dup.txt", 0), (b"dup.txt", 0)]),
        ("大小写冲突", [], [(b"A.txt", 0), (b"a.txt", 0)]),
        ("文件目录同名", [b"same"], [(b"same", 0)]),
        ("目录重复", [b"d", b"d"], []),
        ("文件挡住子路径", [b"p"], [(b"p", 0), (b"p\\c.txt", 0)]),
    ]
    for i, (label, dirs, files) in enumerate(conflicts):
        p = os.path.join(sec, "conf%d.zp" % i)
        open(p, "wb").write(_zpk2_stored(dirs, files))
        od = os.path.join(sec, "conf%d_out" % i)
        rc, so, se = run(["d", p, od])
        ok("头表冲突被拒：%s" % label, rc != 0 and not os.path.exists(od), se.strip().splitlines()[0][:60] if se.strip() else "")

    p = os.path.join(sec, "nested_ok.zp")
    open(p, "wb").write(_zpk2_stored([b"d1", b"d1\\d2"], [(b"d1\\d2\\ok.txt", 0)]))
    od = os.path.join(sec, "nested_ok_out")
    rc, so, se = run(["d", p, od])
    ok("合法嵌套目录可解", rc == 0 and os.path.isfile(os.path.join(od, "d1", "d2", "ok.txt")), se.strip()[:80])

    # 头部跨帧：8100 个文件头 2,122,220 B > 2 MiB，拆成两帧原样存储，首个文件内容在第二帧
    bsz = 2 * 1024 * 1024
    n = 8100
    fnames = []
    for i in range(n):
        fnames.append(("%05d_" % i).encode("ascii") + b"b" * 244)   # 250 字节
    body = b""
    for i, nm in enumerate(fnames):
        sz = 3 if i == 0 else 0
        body += len(nm).to_bytes(4, "little") + nm + sz.to_bytes(8, "little")
    htotal = 20 + len(body)
    assert htotal > bsz, htotal
    header = b"ZPK2" + n.to_bytes(4, "little") + (0).to_bytes(4, "little") + htotal.to_bytes(4, "little") + bsz.to_bytes(4, "little") + body
    stream = header + b"abc"
    frames = b""
    off = 0
    nframes = 0
    while off < len(stream):
        chunk = stream[off:off + bsz]
        frames += len(chunk).to_bytes(4, "little") + len(chunk).to_bytes(4, "little") + chunk
        off += len(chunk)
        nframes += 1
    p = os.path.join(sec, "cross_header.zp")
    open(p, "wb").write(frames)
    od = os.path.join(sec, "cross_header_out")
    rc, so, se = run(["d", p, od])
    got = os.listdir(od) if (rc == 0 and os.path.isdir(od)) else []
    first = os.path.join(od, fnames[0].decode("ascii"))
    ok("头部跨帧（2 帧）+ 末帧带数据", rc == 0 and nframes == 2 and len(got) == n and
       os.path.isfile(first) and open(first, "rb").read() == b"abc",
       "rc=%d frames=%d files=%d %s" % (rc, nframes, len(got), se.strip()[:50]))


def t_pack_encrypt():
    if not os.path.isfile(PACK):
        print("[打包器加密] 跳过：找不到 %s" % PACK)
        return
    print("[打包器加密 PAK2]")
    src = os.path.join(BASE, "pak_enc_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(os.path.join(src, "sub"))
    open(os.path.join(src, "a.bin"), "wb").write(b"A" * 200000)
    open(os.path.join(src, "sub", "b.txt"), "wb").write(("打包加密\n" * 3000).encode("utf-8"))
    a = digest(src)
    pw = "pak-密码-1"
    pak = os.path.join(BASE, "enc.pak")
    out = os.path.join(BASE, "pak_enc_out")
    if os.path.exists(pak): os.remove(pak)
    if os.path.isdir(out): shutil.rmtree(out)
    rc, so, se = run(["c", src, pak], exe=PACK, env_extra={"ZFUSE_PASS": pw, "ZFUSE_KDF_ITERS": "1000"})
    hdr = open(pak, "rb").read(12) if os.path.exists(pak) else b""
    ok("加密打包 magic=PAK2 且记下迭代数", rc == 0 and hdr[:4] == b"PAK2" and int.from_bytes(hdr[8:12], "little") == 1000,
       "rc=%d hdr=%r" % (rc, hdr[:4]))
    rc, so, se = run(["d", pak, out], exe=PACK, env_extra={"ZFUSE_PASS": pw})
    ok("加密打包往返", rc == 0 and os.path.isdir(out) and digest(out) == a, se.strip()[:120])
    rc, so, se = run(["d", pak, os.path.join(BASE, "pak_enc_bad")], exe=PACK, env_extra={"ZFUSE_PASS": "nope"})
    ok("加密打包错口令被拒", rc != 0 and "wrong password" in se, se.strip()[:80])
    rc, so, se = run(["d", pak, os.path.join(BASE, "pak_enc_nopw")], exe=PACK)
    ok("加密打包缺口令被拒", rc != 0 and "password" in se, se.strip()[:80])
    data = bytearray(open(pak, "rb").read()); data[-3] ^= 0x40
    bad = os.path.join(BASE, "pak_tamper.pak"); open(bad, "wb").write(bytes(data))
    rc, so, se = run(["d", bad, os.path.join(BASE, "pak_enc_tamper_out")], exe=PACK, env_extra={"ZFUSE_PASS": pw})
    ok("加密打包篡改被拒", rc != 0 and "authentication" in se, se.strip()[:100])

    # 多块：超过 64MB 输出缓冲 → 至少两块，块号/计数器连续
    big = os.path.join(BASE, "pak_big_src")
    if os.path.isdir(big): shutil.rmtree(big)
    os.makedirs(big)
    blob = (b"0123456789abcdef" * 4096) * 1040   # 68,157,440 字节
    open(os.path.join(big, "x.bin"), "wb").write(blob)
    bigpak = os.path.join(BASE, "pak_big.pak"); bigout = os.path.join(BASE, "pak_big_out")
    if os.path.exists(bigpak): os.remove(bigpak)
    if os.path.isdir(bigout): shutil.rmtree(bigout)
    rc, so, se = run(["c", big, bigpak], exe=PACK, env_extra={"ZFUSE_PASS": pw, "ZFUSE_KDF_ITERS": "1000"})
    sz_ok = os.path.exists(bigpak) and os.path.getsize(bigpak) > len(blob) + 52
    rc2, so2, se2 = run(["d", bigpak, bigout], exe=PACK, env_extra={"ZFUSE_PASS": pw})
    same = os.path.isdir(bigout) and digest(bigout) == digest(big)
    ok("加密打包多块往返（>64MB）", rc == 0 and rc2 == 0 and same and sz_ok, "rc=%d/%d" % (rc, rc2))

    # 恶意路径 PACK1
    sec = os.path.join(BASE, "pak_sec")
    if os.path.isdir(sec): shutil.rmtree(sec)
    os.makedirs(sec)
    for i, nm in enumerate([b"..\\evil.txt", b"C:\\evil.txt", b"a\\..\\..\\evil.txt", b"/abs.txt", b"a\\\\b.txt"]):
        b = b"PACK1" + (1).to_bytes(4, "little") + (0).to_bytes(4, "little") + \
            len(nm).to_bytes(2, "little") + nm + (0).to_bytes(8, "little")
        p = os.path.join(sec, "evil%d.pak" % i); open(p, "wb").write(b)
        od = os.path.join(sec, "evil%d_out" % i)
        rc, so, se = run(["d", p, od], exe=PACK)
        ok("打包器恶意路径被拒 %r" % nm, rc != 0 and not os.path.exists(os.path.join(BASE, "evil.txt")),
           se.strip().splitlines()[0][:60] if se.strip() else "")
    # 合法相对路径（原样存储：目录 sub + 零长度文件 sub\ok.txt）
    good = b"PACK1" + (1).to_bytes(4, "little") + (1).to_bytes(4, "little") + \
           (3).to_bytes(2, "little") + b"sub" + (10).to_bytes(2, "little") + b"sub\\ok.txt" + (0).to_bytes(8, "little")
    gp = os.path.join(sec, "good.pak"); open(gp, "wb").write(good)
    od = os.path.join(sec, "good_out")
    rc, so, se = run(["d", gp, od], exe=PACK)
    ok("打包器合法相对路径可解", rc == 0 and os.path.isfile(os.path.join(od, "sub", "ok.txt")), se.strip()[:80])


def t_probe():
    print("[probe 只读识别]")
    src = os.path.join(BASE, "probe_src")
    if os.path.isdir(src): shutil.rmtree(src)
    os.makedirs(src)
    open(os.path.join(src, "f.txt"), "wb").write(b"probe payload line\n" * 8000)
    for lv in (1, 2, 3, 4, 5):
        zp = os.path.join(BASE, "probe_l%d.zp" % lv)
        if os.path.exists(zp): os.remove(zp)
        rc, so, se = run(["c", src, zp, "2", str(lv)])
        rc2, so2, se2 = run(["probe", zp])
        ok("probe 明文 L%d → ZPK2" % lv, rc == 0 and rc2 == 0 and so2.strip() == "ZPK2",
           "rc=%d/%d out=%r" % (rc, rc2, so2.strip()))
    ezp = os.path.join(BASE, "probe_enc.zp")
    if os.path.exists(ezp): os.remove(ezp)
    rc, so, se = run(["c", src, ezp, "2", "4"], env_extra={"ZFUSE_PASS": "probe-pw", "ZFUSE_KDF_ITERS": "1000"})
    rc2, so2, se2 = run(["probe", ezp])       # 不提供口令也能识别
    ok("probe 加密归档 → ZPK3（不要口令）", rc == 0 and rc2 == 0 and so2.strip() == "ZPK3",
       "rc=%d/%d out=%r" % (rc, rc2, so2.strip()))
    bad = os.path.join(BASE, "probe_bad.bin")
    open(bad, "wb").write(b"not an archive at all")
    rc, so, se = run(["probe", bad])
    ok("probe 拒绝非归档", rc != 0 and so.strip() == "", "exit=%d" % rc)
    half = os.path.join(BASE, "probe_half.zp")
    open(half, "wb").write(open(ezp, "rb").read()[:20])
    rc, so, se = run(["probe", half])
    ok("probe 拒绝截断的加密头", rc != 0, "exit=%d" % rc)
    tzp = os.path.join(BASE, "probe_trunc.zp")
    open(tzp, "wb").write(open(os.path.join(BASE, "probe_l4.zp"), "rb").read()[:12])
    rc, so, se = run(["probe", tzp])
    ok("probe 拒绝截断的明文首帧", rc != 0, "exit=%d" % rc)
    rc, so, se = run(["probe"])
    ok("probe 缺参数报用法", rc != 0, "exit=%d" % rc)


def _leftover_tmp(directory):
    try:
        return [n for n in os.listdir(directory) if ".zfuse-tmp-" in n]
    except OSError:
        return []


def t_txn():
    print("[事务式输出与覆盖保护]")
    t = os.path.join(BASE, "txn")
    if os.path.isdir(t): shutil.rmtree(t)
    os.makedirs(t)
    src = os.path.join(t, "src")
    os.makedirs(os.path.join(src, "sub"))
    open(os.path.join(src, "a.txt"), "wb").write(b"transaction payload\n" * 2000)
    open(os.path.join(src, "sub", "b.txt"), "wb").write(("中文内容\n" * 1000).encode("utf-8"))
    a = digest(src)

    # --- core：已存在目标默认拒绝，-y 才覆盖 ---
    dst = os.path.join(t, "out.zp")
    open(dst, "wb").write(b"OLDDATA")
    rc, so, se = run(["c", src, dst, "2", "1"])
    ok("core 已有目标默认拒绝覆盖", rc != 0 and "exists" in se and open(dst, "rb").read() == b"OLDDATA" and not _leftover_tmp(t),
       se.strip()[:70])
    rc, so, se = run(["c", src, dst, "2", "1", "-y"])
    ok("core -y 覆盖成功且无临时残留", rc == 0 and open(dst, "rb").read() != b"OLDDATA" and not _leftover_tmp(t), se.strip()[:70])
    od = os.path.join(t, "out_core")
    rc, so, se = run(["d", dst, od])
    ok("core 覆盖后的归档往返", rc == 0 and digest(od) == a, se.strip()[:70])

    # 压缩失败（源文件被独占锁定）时旧目标原样保留、无临时文件
    lsrc = os.path.join(t, "lsrc")
    os.makedirs(lsrc)
    for i in range(4):
        open(os.path.join(lsrc, "f%d.bin" % i), "wb").write(b"L" * 4000)
    open(dst, "wb").write(b"KEEPME")
    h = lock_exclusive(os.path.join(lsrc, "f1.bin"))
    if h is None:
        skip("core 锁失败保留旧目标（无法加锁）", "OS refused exclusive open")
    else:
        rc, so, se = run(["c", lsrc, dst, "2", "1", "-y"])
        close_handle(h)
        ok("core 失败保留旧目标且无临时残留", rc != 0 and open(dst, "rb").read() == b"KEEPME" and not _leftover_tmp(t), se.strip()[:70])

    # 源=目标 / 目标在源目录内
    rc, so, se = run(["c", dst, dst, "2", "1", "-y"])
    ok("core 拒绝源=目标（同文件）", rc != 0 and "conflict" in se, se.strip()[:70])
    inside = os.path.join(src, "inside.zp")
    rc, so, se = run(["c", src, inside, "2", "1"])
    ok("core 拒绝输出写进源目录", rc != 0 and not os.path.exists(inside), se.strip()[:70])

    # --- core 解包：新目录失败不留目录；非空目录无 -y 拒绝；-y 合并 ---
    if os.path.exists(dst): os.remove(dst)
    rc, so, se = run(["c", src, dst, "2", "1"])
    merged = os.path.join(t, "merged")
    os.makedirs(merged)
    open(os.path.join(merged, "keep.txt"), "wb").write(b"keep")
    rc, so, se = run(["d", dst, merged])
    ok("core 非空目录无 -y 被拒且原内容未动", rc != 0 and "not empty" in se and open(os.path.join(merged, "keep.txt"), "rb").read() == b"keep"
       and not os.path.exists(os.path.join(merged, "a.txt")), se.strip()[:70])
    rc, so, se = run(["d", dst, merged, "-y"])
    ok("core 非空目录 -y 合并", rc == 0 and open(os.path.join(merged, "keep.txt"), "rb").read() == b"keep"
       and os.path.isfile(os.path.join(merged, "a.txt")), se.strip()[:70])
    trunc = os.path.join(t, "trunc.zp")
    open(trunc, "wb").write(open(dst, "rb").read()[:60])
    t_out = os.path.join(t, "trunc_out")
    rc, so, se = run(["d", trunc, t_out])
    ok("core 解包失败不留目录与临时对象", rc != 0 and not os.path.exists(t_out) and not _leftover_tmp(t), "exit=%d" % rc)
    empty = os.path.join(t, "emptyout")
    os.makedirs(empty)
    rc, so, se = run(["d", trunc, empty])
    ok("core 解到空目录失败原目录仍在且为空", rc != 0 and os.path.isdir(empty) and not os.listdir(empty) and not _leftover_tmp(t), "exit=%d" % rc)
    rc, so, se = run(["d", dst, empty])
    ok("core 解到已存在空目录成功", rc == 0 and digest(empty) == a, se.strip()[:70])

    # --- pack：同样的事务与覆盖规则 ---
    if os.path.isfile(PACK):
        psrc = os.path.join(t, "psrc")
        os.makedirs(os.path.join(psrc, "sub"))
        open(os.path.join(psrc, "a.bin"), "wb").write(b"P" * 50000)
        open(os.path.join(psrc, "sub", "b.txt"), "wb").write(("打包\n" * 500).encode("utf-8"))
        pa = digest(psrc)
        pak = os.path.join(t, "p.pak")
        open(pak, "wb").write(b"OLDPAK")
        rc, so, se = run(["c", psrc, pak], exe=PACK)
        ok("pack 已有目标默认拒绝覆盖", rc != 0 and "exists" in se and open(pak, "rb").read() == b"OLDPAK" and not _leftover_tmp(t), se.strip()[:70])
        rc, so, se = run(["c", psrc, pak, "-y"], exe=PACK)
        ok("pack -y 覆盖成功", rc == 0 and open(pak, "rb").read() != b"OLDPAK" and not _leftover_tmp(t), se.strip()[:70])
        pod = os.path.join(t, "pout")
        rc, so, se = run(["d", pak, pod], exe=PACK)
        ok("pack 覆盖后的归档往返", rc == 0 and digest(pod) == pa, se.strip()[:70])
        open(pak, "wb").write(b"KEEPPAK")
        plsrc = os.path.join(t, "plsrc")
        os.makedirs(plsrc)
        for i in range(4):
            open(os.path.join(plsrc, "g%d.bin" % i), "wb").write(b"Q" * 4000)
        h = lock_exclusive(os.path.join(plsrc, "g2.bin"))
        if h is None:
            skip("pack 锁失败保留旧目标（无法加锁）", "OS refused exclusive open")
        else:
            rc, so, se = run(["c", plsrc, pak, "-y"], exe=PACK)
            close_handle(h)
            ok("pack 失败保留旧目标且无临时残留", rc != 0 and open(pak, "rb").read() == b"KEEPPAK" and not _leftover_tmp(t), se.strip()[:70])
        rc, so, se = run(["c", pak, pak, "-y"], exe=PACK)
        ok("pack 拒绝源=目标", rc != 0 and open(pak, "rb").read() == b"KEEPPAK" and "conflict" in se, se.strip()[:70])
        pinside = os.path.join(psrc, "in.pak")
        rc, so, se = run(["c", psrc, pinside], exe=PACK)
        ok("pack 拒绝输出写进源目录", rc != 0 and not os.path.exists(pinside), se.strip()[:70])
        rc, so, se = run(["c", psrc, pak, "-y"], exe=PACK)     # 重建有效归档供下面的解包用例使用
        if rc != 0:
            ok("pack 重建归档", False, se.strip()[:70])
        pm = os.path.join(t, "pmerged"); os.makedirs(pm)
        open(os.path.join(pm, "keep.txt"), "wb").write(b"keep")
        rc, so, se = run(["d", pak, pm], exe=PACK)
        ok("pack 非空目录无 -y 被拒", rc != 0 and not os.path.exists(os.path.join(pm, "a.bin"))
           and open(os.path.join(pm, "keep.txt"), "rb").read() == b"keep", se.strip()[:70])
        rc, so, se = run(["d", pak, pm, "-y"], exe=PACK)
        ok("pack 非空目录 -y 合并", rc == 0 and os.path.isfile(os.path.join(pm, "a.bin"))
           and open(os.path.join(pm, "keep.txt"), "rb").read() == b"keep", se.strip()[:70])
        pnew = os.path.join(t, "pout2"); os.makedirs(pnew)
        rc, so, se = run(["d", pak, pnew], exe=PACK)
        ok("pack 解到已存在空目录成功", rc == 0 and os.path.isfile(os.path.join(pnew, "a.bin"))
           and not _leftover_tmp(t), se.strip()[:70])


def t_verify_script():
    print("[bench_verify 目录与内容断言]")
    bv = os.path.join(HERE, "bench_verify.py")
    a = os.path.join(BASE, "bv_a"); b = os.path.join(BASE, "bv_b")
    for d in (a, b):
        if os.path.isdir(d): shutil.rmtree(d)
    for d in (a, b):
        os.makedirs(os.path.join(d, "sub"))
        os.makedirs(os.path.join(d, "empty_a"))
        open(os.path.join(d, "x.bin"), "wb").write(b"same content\n" * 1000)
        open(os.path.join(d, "sub", "y.txt"), "wb").write(b"y")
    os.rename(os.path.join(b, "empty_a"), os.path.join(b, "empty_b"))
    def run_bv(x, y):
        p = subprocess.run([sys.executable, bv, x, y], capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        return p.returncode, p.stdout + p.stderr
    rc, so = run_bv(a, b)
    ok("空目录改名被检出", rc != 0 and "empty_b" in so, "exit=%d" % rc)
    shutil.rmtree(b); shutil.copytree(a, b)
    rc, so = run_bv(a, b)
    ok("完全一致时校验通过", rc == 0, "exit=%d" % rc)
    open(os.path.join(b, "x.bin"), "wb").write(b"changed content\n" * 1000)
    rc, so = run_bv(a, b)
    ok("等长内容被改被检出", rc != 0, "exit=%d" % rc)
    os.remove(os.path.join(b, "sub", "y.txt"))
    rc, so = run_bv(a, b)
    ok("缺失文件被检出", rc != 0, "exit=%d" % rc)


def t_gui_selftest():
    gui = os.path.join(HERE, "gui", "zfuse_gui.py")
    if not os.path.isfile(gui) or not os.path.isfile(EXE):
        print("[GUI 真实分派] 跳过")
        return
    env = dict(os.environ)
    env.pop("ZFUSE_PASS", None)
    env.pop("ZFUSE_KDF_ITERS", None)
    env["ZFUSE_BIN"] = os.path.dirname(os.path.abspath(EXE))
    p = subprocess.run([sys.executable, gui, "--selftest"], capture_output=True, text=True,
                       encoding="utf-8", errors="replace", env=env, timeout=300)
    out = p.stdout + p.stderr
    ok("GUI 自检（真实五档/加密/打包分派）", p.returncode == 0 and "SELFTEST OK" in out,
       out.strip().splitlines()[-1] if out.strip() else "no output")


def t_enum():
    print("[枚举与重解析点]")
    root = os.path.join(BASE, "enum")
    if os.path.isdir(root): shutil.rmtree(root)
    os.makedirs(os.path.join(root, "real"))
    open(os.path.join(root, "real", "f.txt"), "wb").write(b"payload\n" * 100)
    link = os.path.join(root, "link")
    try:
        subprocess.run(["cmd", "/c", "mklink", "/J", "link", "real"], cwd=root,
                       capture_output=True, timeout=30)
    except Exception:
        pass
    if not os.path.isdir(link):
        skip("重解析点枚举（无法创建 junction）", "mklink /J failed")
        return
    out = os.path.join(BASE, "enum_out.zp")
    if os.path.exists(out): os.remove(out)
    rc, so, se = run(["c", root, out, "2", "1"])
    ok("core 遇到重解析点报错且不留输出", rc != 0 and "reparse point" in se and not os.path.exists(out)
       and not _leftover_tmp(BASE), se.strip()[:80])
    if os.path.isfile(PACK):
        outp = os.path.join(BASE, "enum_out.pak")
        if os.path.exists(outp): os.remove(outp)
        rc, so, se = run(["c", root, outp], exe=PACK)
        ok("pack 遇到重解析点报错且不留输出", rc != 0 and "reparse point" in se and not os.path.exists(outp)
           and not _leftover_tmp(BASE), se.strip()[:80])


def t_cli():
    print("[命令行契约：test/list/--version/--threads/--json/--no-bwt]")
    t = os.path.join(BASE, "cli")
    if os.path.isdir(t): shutil.rmtree(t)
    os.makedirs(t)
    src = os.path.join(t, "src"); os.makedirs(os.path.join(src, "sub"))
    open(os.path.join(src, "a.txt"), "wb").write(b"cli payload\n" * 4000)
    open(os.path.join(src, "sub", "b.bin"), "wb").write(bytes(range(256)) * 600)
    a = digest(src)

    rc, so, se = run(["--version"])
    ok("core --version", rc == 0 and so.strip().startswith("zfuse-core ") and "1.6.0" in so, so.strip())
    if os.path.isfile(PACK):
        rc, so, se = run(["--version"], exe=PACK)
        ok("pack --version", rc == 0 and so.strip().startswith("zfuse-pack ") and "1.6.0" in so, so.strip())

    zp = os.path.join(t, "a.zp")
    rc, so, se = run(["c", src, zp, "2", "5", "--json"])
    lines = [l for l in so.strip().splitlines() if l.strip()]
    parsed = []
    for l in lines:
        try:
            parsed.append(json.loads(l))
        except Exception:
            parsed.append(None)
    ok("c --json 输出为逐行 JSON", rc == 0 and len(lines) >= 1 and all(isinstance(x, dict) for x in parsed),
       "lines=%d" % len(lines))
    fin = parsed[-1] if parsed and isinstance(parsed[-1], dict) else {}
    ok("c --json finish 事件", fin.get("event") == "finish" and fin.get("status") == "ok" and fin.get("op") == "compress" and fin.get("files") == 2,
       str(fin)[:80])

    rc, so, se = run(["test", zp])
    ok("test 明文归档 OK（只承诺结构）", rc == 0 and "OK: structure verified" in so and "no content checksum" in so, so.strip()[:100])
    rc, so, se = run(["test", zp, "--json"])
    jl = [l for l in so.strip().splitlines() if l.strip()]
    try:
        j = json.loads(jl[-1]) if jl else {}
    except Exception:
        j = {}
    ok("test --json 只输出 JSON 且 verification=structure", rc == 0 and len(jl) == 1 and j.get("verification") == "structure", str(j)[:90])
    rc, so, se = run(["list", zp])
    lines = so.splitlines()
    ok("list 列出目录与文件", rc == 0 and ("D\tsub" in lines) and any(l.startswith("F\t") and l.endswith("\ta.txt") for l in lines)
       and any(l.endswith("sub\\b.bin") for l in lines), str(lines[:3]))
    bad = os.path.join(t, "bad.zp"); open(bad, "wb").write(open(zp, "rb").read()[:-9])
    rc, so, se = run(["test", bad])
    ok("test 拒绝截断归档", rc != 0, "exit=%d" % rc)
    rc, so, se = run(["list", bad])
    ok("list 拒绝截断归档", rc != 0, "exit=%d" % rc)

    ezp = os.path.join(t, "e.zp")
    rc, so, se = run(["c", src, ezp, "--threads", "2", "4"], env_extra={"ZFUSE_PASS": "pw", "ZFUSE_KDF_ITERS": "1000"})
    ok("--threads N 形式可用", rc == 0 and os.path.exists(ezp), se.strip()[:80])
    rc, so, se = run(["test", ezp], env_extra={"ZFUSE_PASS": "pw"})
    ok("test 加密归档（HMAC）", rc == 0 and "authenticated by HMAC" in so, so.strip()[:100])
    rc, so, se = run(["list", ezp], env_extra={"ZFUSE_PASS": "pw"})
    ok("list 加密归档", rc == 0 and "\ta.txt" in so, so.strip()[:80])
    rc, so, se = run(["test", ezp])
    ok("test 加密归档缺口令失败", rc != 0, "exit=%d" % rc)

    nb = os.path.join(t, "nb.zp")
    rc, so, se = run(["c", src, nb, "2", "5", "--no-bwt"])
    od = os.path.join(t, "nb_out")
    rc2, so2, se2 = run(["d", nb, od])
    ok("--no-bwt 压缩并可解", rc == 0 and rc2 == 0 and digest(od) == a and "bwt :" not in se, se.strip()[:60])

    outs = []
    for thr in ("1", "2", "4"):
        od = os.path.join(t, "thr%s" % thr)
        rc, so, se = run(["d", zp, od, thr])
        outs.append((rc, digest(od) if os.path.isdir(od) else None))
    ok("d 1/2/4 线程还原一致", all(r == 0 for r, _ in outs) and outs[0][1] == outs[1][1] == outs[2][1] == a)
    rc, so, se = run(["d", zp, os.path.join(t, "thrflag"), "--threads", "2"])
    ok("d --threads 2", rc == 0 and digest(os.path.join(t, "thrflag")) == a, se.strip()[:60])

    rc, so, se = run(["c", src, os.path.join(t, "u.zp"), "2", "1", "-z"])
    ok("未知选项被拒", rc != 0 and not os.path.exists(os.path.join(t, "u.zp")), se.strip()[:60])
    rc, so, se = run(["c", src, os.path.join(t, "l.zp"), "2", "abc"])
    ok("非数字档位被拒", rc != 0 and "1..5" in se, se.strip()[:60])
    rc, so, se = run(["c", src, os.path.join(t, "th.zp"), "2x", "1"])
    ok("非数字线程数警告并回退", rc == 0 and "warning" in se, se.strip()[:70])

    if os.path.isfile(PACK):
        pak = os.path.join(t, "p.pak")
        rc, so, se = run(["c", src, pak], exe=PACK)
        ok("pack c", rc == 0)
        rc, so, se = run(["probe", pak], exe=PACK)
        ok("pack probe → PACK1", rc == 0 and so.strip() == "PACK1", so.strip())
        rc, so, se = run(["test", pak], exe=PACK)
        ok("pack test OK", rc == 0 and "structure verified" in so, so.strip()[:90])
        rc, so, se = run(["list", pak], exe=PACK)
        ok("pack list", rc == 0 and "D\tsub" in so.splitlines() and any(l.endswith("\ta.txt") for l in so.splitlines()), str(so.splitlines()[:3]))
        old = os.path.join(t, "old.pak")
        open(old, "wb").write(b"PACK1" + (0).to_bytes(4, "little") + (0).to_bytes(4, "little") + b"\x00" * 7)
        rc, so, se = run(["test", old], exe=PACK)
        ok("pack test 严格拒绝尾部多余字节", rc != 0 and "trailing" in se, se.strip()[:80])
        rc, so, se = run(["d", old, os.path.join(t, "old_out")], exe=PACK)
        ok("pack unpack 容忍旧尾部并警告", rc == 0 and "trailing" in se, se.strip()[:80])
        rc, so, se = run(["list", old], exe=PACK)
        ok("pack list 容忍旧尾部", rc == 0, se.strip()[:60])
        epak = os.path.join(t, "e.pak")
        rc, so, se = run(["c", src, epak], exe=PACK, env_extra={"ZFUSE_PASS": "pw", "ZFUSE_KDF_ITERS": "1000"})
        rc2, so2, se2 = run(["probe", epak], exe=PACK)
        ok("pack probe → PAK2", rc == 0 and rc2 == 0 and so2.strip() == "PAK2", so2.strip())
        rc, so, se = run(["test", epak], exe=PACK, env_extra={"ZFUSE_PASS": "pw"})
        ok("pack test 加密归档", rc == 0 and "HMAC" in so, so.strip()[:90])


def t_manifest():
    print("[zfuse_manifest 清单生成与校验]")
    tool = os.path.join(HERE, "zfuse_manifest.py")
    t = os.path.join(BASE, "manifest")
    if os.path.isdir(t): shutil.rmtree(t)
    src = os.path.join(t, "src"); os.makedirs(os.path.join(src, "sub"))
    open(os.path.join(src, "a.bin"), "wb").write(b"A" * 5000)
    open(os.path.join(src, "sub", "b.txt"), "wb").write(b"hello\n" * 100)
    mf = os.path.join(t, "m.json")
    def mrun(args):
        p = subprocess.run([sys.executable, tool] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        return p.returncode, p.stdout + p.stderr
    rc, so = mrun(["make", src, mf])
    ok("manifest make", rc == 0 and os.path.isfile(mf), so.strip()[:80])
    rc, so = mrun(["check", mf, src])
    ok("manifest check 一致", rc == 0 and "OK" in so, so.strip()[:80])
    cp = os.path.join(t, "copy"); shutil.copytree(src, cp)
    os.makedirs(os.path.join(cp, "extra_dir"))
    rc, so = mrun(["check", mf, cp])
    ok("manifest 检出多余目录", rc == 1 and "extra dir" in so, so.strip().splitlines()[1] if so.strip() else "")
    shutil.rmtree(os.path.join(cp, "extra_dir"))
    open(os.path.join(cp, "a.bin"), "wb").write(b"B" * 5000)   # 等长改内容
    rc, so = mrun(["check", mf, cp])
    ok("manifest 检出等长改写", rc == 1 and "content differs" in so, so.strip().splitlines()[1] if so.strip() else "")
    single = os.path.join(src, "a.bin"); smf = os.path.join(t, "s.json")
    rc, so = mrun(["make", single, smf]); rc2, so2 = mrun(["check", smf, single])
    ok("manifest 单文件模式", rc == 0 and rc2 == 0, so.strip()[:60])
    rc, so = mrun(["check", smf, os.path.join(cp, "a.bin")])
    ok("manifest 单文件改写被拒", rc == 1, so.strip()[:60])


def main():
    if not os.path.isfile(EXE):
        print("找不到 %s —— 先编译，或把路径作为第一个参数传进来" % EXE)
        return 2
    # 防止把外部参数当成可整体清空的工作区：拒绝指到仓库根或它的祖先目录
    base_abs = os.path.abspath(BASE)
    here_abs = os.path.abspath(HERE)
    sep = os.sep
    if base_abs == here_abs or here_abs.startswith(base_abs.rstrip(sep + '/') + sep):
        print("拒绝清空工作目录 %s：它包含仓库本身，请换一个独立的临时目录" % BASE)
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
    t_encrypt()
    t_security()
    t_probe()
    t_pack()
    t_pack_encrypt()
    t_txn()
    t_enum()
    t_verify_script()
    t_cli()
    t_manifest()
    t_gui_selftest()
    print("")
    if SKIPS:
        print("SKIP %d 项: %s" % (len(SKIPS), ", ".join(SKIPS)))
    if FAILS:
        print("FAIL %d 项: %s" % (len(FAILS), ", ".join(FAILS)))
        return 1
    print("全部 PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
