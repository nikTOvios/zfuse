/* zfuse-bwt.h —— 独立的 BWT 块编解码模块（公开接口）
 *
 * 设计目标：作为 zfuse 的第三种块模式，与现有 LZ77 + Huffman / LZ77 + 区间编码
 * 两条路线并列对比压缩比。
 *
 * 编解码流程：
 *   1. 后缀排序：SA-IS（Nong-Zhang-Chan，线性时间），块最大 16 MB。
 *   2. BWT：取最后一列 L[i] = S[(SA[i]-1) mod n]，主索引 p = SA[p] == 0 的行号。
 *   3. L 按游程（RLE）切成 (长度, 符号) 序列。
 *   4. 熵编码：模块自带的 LZMA 式自适应二进制区间编码器（11 位概率、每次移 5 位
 *      更新）；符号用 order-1 上下文（上一个 BWT 字节）自适应二叉树编码，
 *      游程长度用"桶"模型编码（桶号 + 桶内负载位）。
 *
 * 线程安全：模块内没有任何全局可变状态，所有状态都在栈上或每次调用内
 * malloc/free，因此可以被多个线程并发调用。
 */
#ifndef ZFUSE_BWT_H
#define ZFUSE_BWT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 压缩一个块。
 *   src/n  = 原始数据（n 可达 16 MB）
 *   dst/cap = 输出缓冲（调用方给 n + n/8 + 4096）
 * 返回压缩后字节数；失败或不适合压缩（压不小）时返回 0，调用方会直接存原始数据。 */
size_t zfuse_bwt_encode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap);

/* 解压。
 *   sn = 压缩长度，dn = 期望还原的原始长度（必须精确还原）。
 * 成功返回 0，失败返回非 0。 */
int zfuse_bwt_decode(const uint8_t *src, size_t sn, uint8_t *dst, size_t dn);

#ifdef __cplusplus
}
#endif

#endif /* ZFUSE_BWT_H */
