zfuse {{VERSION}} · Windows 64 位

本包内容
────────────────────────────────────────
zfuse-gui.exe     图形界面（双击运行）
zfuse-core.exe    压缩 / 解压，五档（.zp 归档）
zfuse-pack.exe    只打包 / 解包，不压缩（.pak 归档）
zfuse_gui.py      图形界面的源码（可选，需要 Python 3 + tkinter）
LICENSE           MIT

命令行
────────────────────────────────────────
zfuse-core.exe c <文件夹或文件> <输出.zp> [线程数] [档位 1-5]
zfuse-core.exe d <归档.zp> <输出目录>

zfuse-pack.exe c <文件夹或文件> <输出.pak>
zfuse-pack.exe d <归档.pak> <输出目录>

线程数省略时取全部逻辑核（上限 24）；档位省略时为 1。
解压不需要指定档位，归档头里写了配置。

五档
────────────────────────────────────────
L1 极速      2 MB 块 · 哈希链 · 四路 Huffman
L2 均衡      2 MB 块 · BT4 · 区间编码
L3 高压缩    4 MB 块 · 4 MB 窗口
L4 极限      16 MB 块 · 16 MB 窗口 · BWT（解压慢）
L5 最优解析  4 MB 块 · 价格驱动最优解析 · BWT

自检
────────────────────────────────────────
zfuse-gui.exe --selftest
不开界面，检查能否找到两个程序，并打印将要执行的命令行。
冻结版没有控制台时，结果写到同目录的 zfuse-gui-selftest.txt。

注意
────────────────────────────────────────
· 只支持 Windows，依赖 Windows API。
· zfuse-core 只读 ZPK2 归档，更早的 ZPAK 归档会被拒绝。
· zfuse-pack 的路径受 MAX_PATH 限制，不支持超长路径。
· 归档本身不加密，不要把敏感文件放到不受信任的地方。
