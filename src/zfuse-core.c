/* zfuse-core.c —— 打包 + 压缩合并 v2（读盘与压缩并行）
 *
 * 相比 v1：
 *   压缩比
 *     · LZ 层由"单槽哈希表 + 无惰性匹配"换成哈希链（head + prev）+ 惰性匹配；
 *     · 输出由字节级 LZ77 码流换成四路独立 canonical Huffman：
 *       字面量(256) / 字面量游程(36) / 匹配长度(36) / 偏移(24)，码长上限 11 位；
 *     · 游程、匹配长度、偏移都按"基值 + 额外位"编码，整块码表只花 361 字节。
 *   速度
 *     · 读盘由单线程顺序读改成按块并行读（默认 8 个读线程），直接读进块缓冲；
 *     · 压缩线程不再等生产者，24 核下 CPU 利用率从约 5% 提到满载。
 *   格式
 *     · 魔数 ZPAK → ZPK2（旧归档直接拒绝）；头部可跨多个块（不再有 2 MB 元数据上限）；
 *       名字长度 u16 → u32；路径统一加 \\?\ 前缀，支持超长路径。
 *   正确性
 *     · 读不到文件不再静默跳过：直接报错并删除半成品输出；
 *     · 解码全程边界检查（长度、偏移、码表 Kraft 和、位流消费量）。
 *
 * 归档格式：
 *   块帧：u32 rl, u32 cl, cl 字节负载；cl == rl 表示原样存储。
 *   数据流 = 头部(H 字节) + 各文件内容首尾相接，按 BSZ 切块，每块一帧。
 *   头部： "ZPK2" u32 nfiles u32 ndirs u32 hdrlen u32 bsz
 *          目录表：u32 len + UTF-8 相对路径
 *          文件表：u32 len + UTF-8 相对路径 + u64 size
 *   压缩块负载 = 361 字节头 + 位流：
 *          u8 mode(=1) u32 nseq u32 trail
 *          字面量码长[256] 游程码长[36] 匹配长度码长[36] 偏移码长[24]
 *          LSB-first 位流，码值按位反转写入；每序列依次：
 *            游程码+额外位、匹配长度码+额外位、偏移码+额外位、ll 个字面量码；
 *          最后 trail 个字面量码，末尾补 0 到字节边界。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <wctype.h>
#include <errno.h>
#include <limits.h>
#include <windows.h>
#include <shellapi.h>
#include "zfuse-bwt.h"
#include "zfuse-crypto.h"

#define ZFUSE_VERSION "1.6.0"
static int g_json=0;             /* --json：stdout 输出逐行 JSON 事件 */

#ifdef ZDBG
#define DBG(...) fprintf(stderr,__VA_ARGS__)
#else
#define DBG(...) do{}while(0)
#endif

#ifndef BLK_MB
#define BLK_MB 2
#endif
#define BSZ ((uint32_t)BLK_MB<<20)
#if BLK_MB > 16
#error "BLK_MB 过大：偏移码只有 24 个符号（窗口上限 16 MB）"
#endif
#ifndef NBLK
#define NBLK 32
#endif
#ifndef MAXTHR
#define MAXTHR 24
#endif
#ifndef RDTHR
#define RDTHR 8
#endif
#ifndef HBITS
#define HBITS 18
#endif
#ifndef CHAIN_DEPTH
#define CHAIN_DEPTH 32
#endif
#define HSIZE     (1u<<HBITS)
#define MINMATCH  4
#ifndef LAZY_MAX
#define LAZY_MAX  32
#endif
#define NICE_LEN  512
#ifndef WIN_KB
#define WIN_KB   256        /* 匹配窗口 KB：256 KB 时每线程工作集能进 L2，多线程最快 */
#endif
#define WINSZ     ((size_t)WIN_KB*1024)
#define WINMASK   (WINSZ-1)
#define MAXOFF    (WINSZ-1)
#define NLEN      36
#define NOFF      24
#define MAXCLEN   11
#define HDRSZ     (9+256+NLEN+NLEN+NOFF)
#define CMPCAP    ((size_t)BSZ + BSZ/16 + 65536)
#define PATHSZ    8192
#ifndef LEN_CAP
#define LEN_CAP    273     /* DP 逐长度松弛的上限；更长的匹配只试全长，避免 O(n·len) 爆炸 */
#endif
#define MAXBLK    (1u<<24)

/* ---------- 运行时档位参数（原编译期宏的运行期版本） ---------- */
static uint32_t g_bsz     = (uint32_t)BLK_MB<<20;   /* 块大小 */
static size_t   g_winsz   = (size_t)WIN_KB*1024;    /* 匹配窗口 */
static size_t   g_winmask = ((size_t)WIN_KB*1024)-1;
static size_t   g_maxoff  = ((size_t)WIN_KB*1024)-1;
static size_t   g_cmpcap  = 0;                      /* 压缩缓冲上限，apply_level 里算 */
static int      g_hbits   = HBITS;                /* 哈希桶位宽：桶数须随窗口放大，否则链遍历全是缓存缺失 */
static uint32_t g_hsize   = (1u<<HBITS);
static int      g_chain   = CHAIN_DEPTH;
static size_t   g_lazy    = LAZY_MAX;
static size_t   g_lencap  = LEN_CAP;
static int      g_level   = 1;
static int      g_use_rc  = 0;   /* 1 = 区间编码（否则四路 Huffman） */
static int      g_use_rep = 0;   /* 1 = 解析器主动优先 rep 距离 */
static int      g_use_opt = 0;   /* 1 = 最优解析（实验档） */
static int      g_use_bt4 = 0;   /* 1 = BT4 二叉树匹配器；0 = 哈希链（L1/L2 贪心路径用） */
static int      g_use_bwt = 0;   /* 1 = LZ77 明显压不动的块再试 BWT 块模式 */
static int      g_no_bwt = 0;    /* --no-bwt：实验性关闭 BWT（面向频繁还原的对照选项） */
static long     g_bwt_tried=0,g_bwt_won=0;
static uint64_t g_bwt_saved=0;
/* 加密：压缩路径的全局开关；工作线程只读密钥材料，各自加密并计算标签 */
static int      g_encrypt=0;
static ZfCrypto g_pack_crypto;
static uint8_t  g_pack_hdr[ZFUSE_CRYPTO_HDR];

/* 档位预设：1 极速 / 2 均衡 / 3 高压缩 / 4 极限 / 5 最优解析(实验) */
static void apply_level(int lv){
    uint32_t bsz=(uint32_t)BLK_MB<<20;
    size_t   win=(size_t)WIN_KB*1024;
    int      chain=CHAIN_DEPTH; size_t lazy=LAZY_MAX;
    g_use_rc=0; g_use_rep=0; g_use_opt=0;
    switch(lv){
    case 1: chain=32; break;
    case 2: g_use_rc=1; g_use_rep=1; chain=16; break;
    case 3: g_use_rc=1; g_use_rep=1;
            bsz=4u<<20; win=(size_t)4096*1024; chain=32; lazy=64; break;
    case 4: g_use_rc=1; g_use_rep=1;
            bsz=16u<<20; win=(size_t)16384*1024; chain=48; lazy=64; break;
    case 5: g_use_rc=1; g_use_opt=1;
            bsz=4u<<20; win=(size_t)4096*1024; chain=64; lazy=64; break;
    default: g_use_rc=1; g_use_rep=1; break;
    }
    if(win>bsz) win=bsz;            /* 块独立，窗口不可能超过块 */
    g_bsz=bsz; g_winsz=win; g_winmask=win-1; g_maxoff=win-1;
    g_cmpcap=(size_t)bsz + bsz/16 + 65536;
    g_chain=chain; g_lazy=lazy;
    /* BT4 把"插入"也做成完整树下降，贪心路径上比哈希链慢 2~3 倍。
     * 实测：L1 用哈希链严格更优（3.5132x@1.64s vs BT4 的 3.5127x@3.54s，比率相同快 2.2 倍）；
     * L2 用哈希链要 1% 比率换 2 倍时间（3.9374x@2.45s vs 3.9585x@4.17s），按比率优先保留 BT4。 */
    g_use_bt4=(lv>=2);
    /* BWT 是一次全块后缀排序（约 0.27 s/MB），每块都试要 2 倍时间换约 +3% 比率。
     * 实测 L3+BWT（4.3688x@18.6s）被 L4（4.7013x@14.8s）双向碾压，所以只给 L4/L5。 */
    g_use_bwt=(lv>=4);
    if(g_no_bwt) g_use_bwt=0;
    /* 桶数跟着窗口走：每桶保持 2~4 个候选，链遍历才不会退化成缓存缺失风暴 */
    {   int hb=18;
        while(hb<24 && ((size_t)1<<(hb+2))<=win) hb++;
        if(hb>22) hb=22;
        g_hbits=hb; g_hsize=(1u<<hb);
    }
    g_level=lv;
}
#define MAXHDR    (1u<<28)

#define ST_EMPTY 0
#define ST_READ  1
#define ST_FILL  2
#define ST_CLAIM 3
#define ST_DONE  4
#define ST_WRITE 5

static double qpc_freq=0.0;
#ifdef ZPROF
static volatile LONG64 g_tk_read=0,g_tk_comp=0,g_tk_write=0,g_tk_scan=0;
static volatile LONG64 g_tk_parse=0,g_tk_tab=0,g_tk_emit=0;
static inline int64_t ptk(void){ LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
#define PADD(c,d) InterlockedAdd64(&(c),(LONG64)(d))
#endif
static inline double qnow(void){
    LARGE_INTEGER t;
    if(qpc_freq==0.0){ LARGE_INTEGER f; QueryPerformanceFrequency(&f); qpc_freq=(double)f.QuadPart; }
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart/qpc_freq;
}

/* ---------- 小工具 ---------- */
static inline uint32_t rd32(const uint8_t*p){uint32_t v;memcpy(&v,p,4);return v;}
static inline uint64_t rd64(const uint8_t*p){uint64_t v;memcpy(&v,p,8);return v;}
static inline void put32(uint8_t*p,uint32_t v){memcpy(p,&v,4);}
static inline void put64(uint8_t*p,uint64_t v){memcpy(p,&v,8);}

#if defined(_MSC_VER)
#include <intrin.h>
static inline uint32_t nbits32(uint32_t v){ unsigned long i; _BitScanReverse(&i,v); return (uint32_t)i; }
#else
static inline uint32_t nbits32(uint32_t v){ return 31u-(uint32_t)__builtin_clz(v); }  /* v>=1 */
#endif

/* ---------- 码表 ---------- */
/* 游程/匹配长度：n<16 直接编码；否则 code=16+(b-4)，额外 b 位，b=floor(log2 n */
static inline uint32_t len_code(uint32_t n){ return n<16 ? n : 16+(nbits32(n)-4); }
static inline void len_parts(uint32_t n,uint32_t*c,uint32_t*e,uint32_t*nb){
    if(n<16){ *c=n; *e=0; *nb=0; }
    else{ uint32_t b=nbits32(n); *c=16+(b-4); *e=n-(1u<<b); *nb=b; }
}
/* 偏移：code=floor(log2 off)，额外 code 位 */
static inline void off_parts(uint32_t off,uint32_t*c,uint32_t*e,uint32_t*nb){
    uint32_t b=nbits32(off); *c=b; *e=off-(1u<<b); *nb=b;
}

/* canonical Huffman 码长，带长度上限（超限后按 Kraft 和逐步修平） */
static void huff_lengths(const uint32_t*freq,int n,int maxlen,uint8_t*out){
    int idx[256],ns=0,i;
    for(i=0;i<n;i++) if(freq[i]) idx[ns++]=i;
    memset(out,0,(size_t)n);
    if(ns==0) return;
    if(ns==1){ out[idx[0]]=1; return; }
    for(i=1;i<ns;i++){                       /* 按频率升序，稳定插入排序 */
        int k=idx[i]; uint32_t f=freq[k]; int j=i-1;
        while(j>=0 && freq[idx[j]]>f){ idx[j+1]=idx[j]; j--; }
        idx[j+1]=k;
    }
    uint64_t F[512]; int L[512],R[512],D[512];
    for(i=0;i<ns;i++){ F[i]=freq[idx[i]]; L[i]=R[i]=-1; }
    int li=0,ii=ns,k=ns,nn=2*ns-1;
    for(int m=0;m<ns-1;m++){                 /* 双队列建树 */
        int a=-1,b=-1;
        for(int t=0;t<2;t++){
            int pick;
            if(li<ns && (ii>=k || F[li]<=F[ii])) pick=li++; else pick=ii++;
            if(a<0) a=pick; else b=pick;
        }
        F[k]=F[a]+F[b]; L[k]=a; R[k]=b; k++;
    }
    D[nn-1]=0;
    for(int t=nn-1;t>=ns;t--){ D[L[t]]=D[t]+1; D[R[t]]=D[t]+1; }
    uint32_t kraft=0,full=1u<<maxlen;
    for(i=0;i<ns;i++){
        int d=D[i]; if(d>maxlen) d=maxlen;
        out[idx[i]]=(uint8_t)d; kraft+=1u<<(maxlen-d);
    }
    for(int guard=0;kraft>full && guard<100000;guard++){
        int best=-1;
        for(i=0;i<ns;i++){
            int d=out[idx[i]];
            if(d<maxlen && (best<0 || d>out[idx[best]])) best=i;
        }
        if(best<0) break;
        int d=out[idx[best]];
        kraft-=1u<<(maxlen-d);
        out[idx[best]]=(uint8_t)(d+1);
        kraft+=1u<<(maxlen-d-1);
    }
}

/* canonical 码值，按位反转（LSB-first 位流用） */
static void huff_codes(const uint8_t*len,int n,uint16_t*rev){
    int cnt[16],i; uint32_t next[16],c=0;
    memset(cnt,0,sizeof(cnt));
    for(i=0;i<n;i++) cnt[len[i]]++;
    cnt[0]=0;
    for(int b=1;b<16;b++){ c=(c+(uint32_t)cnt[b-1])<<1; next[b]=c; }
    for(i=0;i<n;i++){
        int L=len[i]; if(!L){ rev[i]=0; continue; }
        uint32_t code=next[L]++,r=0;
        for(int b=0;b<L;b++){ r=(r<<1)|(code&1); code>>=1; }
        rev[i]=(uint16_t)r;
    }
}

/* 解码表：单级 2^bits 项，项 = (符号<<4)|码长；码长 0 表示非法 */
static int build_dtab(const uint8_t*len,int n,uint16_t*tab,int*bits){
    int i,maxl=0; uint32_t kraft=0;
    for(i=0;i<n;i++){
        if(len[i]>MAXCLEN) return -1;
        if(len[i]>maxl) maxl=len[i];
    }
    *bits=maxl;
    if(maxl==0) return 0;
    for(i=0;i<n;i++) if(len[i]) kraft+=1u<<(MAXCLEN-len[i]);
    if(kraft>(1u<<MAXCLEN)) return -1;
    int cnt[16]; uint32_t next[16],c=0;
    memset(cnt,0,sizeof(cnt));
    for(i=0;i<n;i++) cnt[len[i]]++;
    cnt[0]=0;
    for(int b=1;b<16;b++){ c=(c+(uint32_t)cnt[b-1])<<1; next[b]=c; }
    memset(tab,0,sizeof(uint16_t)<<maxl);
    for(i=0;i<n;i++){
        int L=len[i]; if(!L) continue;
        uint32_t code=next[L]++,r=0;
        for(int b=0;b<L;b++){ r=(r<<1)|(code&1); code>>=1; }
        for(uint32_t e=r;e<(1u<<maxl);e+=(1u<<L)) tab[e]=(uint16_t)((i<<4)|L);
    }
    return 0;
}

/* ---------- 自适应二进制区间编码（LZMA 式模型） ----------
 * 每块一套模型，概率 11 位、每次移 5 位更新；序列结构与 LZMA 一致：
 *   每步先读 1 位 isMatch[state][posState]：0 = 一个字面量，1 = 一个匹配。
 *   匹配分"普通匹配"（长度 + 距离）和"重复距离匹配"（最近 4 个距离之一）。
 * 长度模型在 LZMA 的 3 段结构外加一个逃逸段，用于 >273 的超长匹配。
 */
#define RCBITS   11
#define RCTOTAL  (1u<<RCBITS)        /* 概率空间总量，只用于更新公式（LZMA 的 kBitModelTotal） */
#define RCINIT   (1u<<(RCBITS-1))    /* 初始概率 0.5；写成 1<<RCBITS 会让 range 归零并死循环 */
#define RCMOVE   5
#define POS_BITS 2
#define POS_MASK ((1u<<POS_BITS)-1)
#define LIT_BITS 3
#define LIT_SIZE (0x300<<LIT_BITS)
#define MAXLEN0  (1u<<24)

typedef struct { uint64_t low; uint32_t range; uint8_t cache; uint64_t cacheSize; uint8_t *out; size_t op,cap; int err; } RCE;
typedef struct { uint32_t range,code; const uint8_t *in; size_t ip,sn; int err; } RCD;

typedef struct {
    uint16_t choice,choice2,escBit;
    uint16_t low[1<<POS_BITS][8],mid[1<<POS_BITS][8];
    uint16_t high[256];
    uint16_t esc[32];
} LenModel;

typedef struct {
    uint16_t isMatch[12][1<<POS_BITS];
    uint16_t isRep[12],isRepG0[12],isRepG1[12],isRepG2[12];
    uint16_t isRep0Long[12][1<<POS_BITS];
    uint16_t lit[LIT_SIZE];
    LenModel len[2];                 /* 0 = 普通匹配，1 = 重复距离匹配 */
    uint16_t posSlot[4][64];
    uint16_t specPos[115];
    uint16_t align[16];
} Model;

static void model_init(Model*m){
    uint16_t*q=(uint16_t*)m; size_t n=sizeof(*m)/sizeof(uint16_t);
    for(size_t i=0;i<n;i++) q[i]=RCINIT;
}

static void rce_init(RCE*c,uint8_t*out,size_t cap){
    c->low=0; c->range=0xFFFFFFFFu; c->cache=0; c->cacheSize=1;
    c->out=out; c->op=0; c->cap=cap; c->err=0;
}
static void rce_shift(RCE*c){
    if((uint32_t)c->low < 0xFF000000u || (uint32_t)(c->low>>32)!=0){
        uint8_t carry=(uint8_t)(c->low>>32);
        uint8_t t=c->cache;
        do{
            if(c->op<c->cap) c->out[c->op++]=(uint8_t)(t+carry); else c->err=1;
            t=0xFF;                       /* 挂起字节视为全 1，进位才能正确传播 */
        }while(--c->cacheSize!=0);
        c->cache=(uint8_t)((uint32_t)c->low>>24);
    }
    c->cacheSize++;
    c->low=(uint64_t)(((uint32_t)c->low)<<8);
}
static void rce_bit(RCE*c,uint16_t*pr,uint32_t bit){
    uint32_t bound=(c->range>>RCBITS)*(uint32_t)*pr;
    if(!bit){ c->range=bound; *pr=(uint16_t)(*pr+((RCTOTAL-*pr)>>RCMOVE)); }
    else { c->low+=bound; c->range-=bound; *pr=(uint16_t)(*pr-(*pr>>RCMOVE)); }
    while(c->range < (1u<<24)){ if(!c->range){ c->err=1; return; } c->range<<=8; rce_shift(c); }
}
static void rce_direct(RCE*c,uint32_t bit){
    c->range>>=1;
    if(bit) c->low+=c->range;
    while(c->range < (1u<<24)){ if(!c->range){ c->err=1; return; } c->range<<=8; rce_shift(c); }
}
static void rce_flush(RCE*c){ for(int i=0;i<5;i++) rce_shift(c); }

static void rcd_init(RCD*d,const uint8_t*in,size_t sn){
    d->range=0xFFFFFFFFu; d->code=0; d->in=in; d->ip=0; d->sn=sn; d->err=0;
    for(int i=0;i<5;i++){
        if(d->ip<sn) d->code=(d->code<<8)|in[d->ip++];
        else { d->code<<=8; d->err=1; }      /* 输入不足 5 字节：不要用 0 冒充码流 */
    }
}
static uint32_t rcd_bit(RCD*d,uint16_t*pr){
    uint32_t bound=(d->range>>RCBITS)*(uint32_t)*pr,bit;
    if(d->code<bound){ d->range=bound; *pr=(uint16_t)(*pr+((RCTOTAL-*pr)>>RCMOVE)); bit=0; }
    else { d->code-=bound; d->range-=bound; *pr=(uint16_t)(*pr-(*pr>>RCMOVE)); bit=1; }
    while(d->range < (1u<<24)){
        d->range<<=8;
        if(d->ip<d->sn) d->code=(d->code<<8)|d->in[d->ip++];
        else { d->code<<=8; d->err=1; }      /* 码流耗尽：标记错误，由解码端拒绝 */
    }
    return bit;
}
static uint32_t rcd_direct(RCD*d){
    d->range>>=1;
    uint32_t bit=(d->code>=d->range);
    if(bit) d->code-=d->range;
    while(d->range < (1u<<24)){
        d->range<<=8;
        if(d->ip<d->sn) d->code=(d->code<<8)|d->in[d->ip++];
        else { d->code<<=8; d->err=1; }
    }
    return bit;
}

/* 位树：正向（高位在前）与反向（低位在前） */
static void tree_enc(RCE*c,uint16_t*pr,int nb,uint32_t v){
    uint32_t sym=1;
    for(int i=nb-1;i>=0;i--){ uint32_t b=(v>>i)&1; rce_bit(c,&pr[sym],b); sym=(sym<<1)|b; }
}
static uint32_t tree_dec(RCD*d,uint16_t*pr,int nb){
    uint32_t sym=1;
    for(int i=0;i<nb;i++) sym=(sym<<1)|rcd_bit(d,&pr[sym]);
    return sym-(1u<<nb);
}
static void rtree_enc(RCE*c,uint16_t*pr,int nb,uint32_t v){
    uint32_t sym=1;
    for(int i=0;i<nb;i++){ uint32_t b=(v>>i)&1; rce_bit(c,&pr[sym],b); sym=(sym<<1)|b; }
}
static uint32_t rtree_dec(RCD*d,uint16_t*pr,int nb){
    /* 第 i 个解码位对应值的第 i 位（LSB 优先），与 rtree_enc 对称 */
    uint32_t m=1,v=0;
    for(int i=0;i<nb;i++){ uint32_t bit=rcd_bit(d,&pr[m]); m=(m<<1)|bit; v|=(bit<<i); }
    return v;
}

static inline uint32_t st_lit(uint32_t s){ return s<4?0:(s<10?s-3:s-6); }
static inline uint32_t st_match(uint32_t s){ return s<7?7:10; }
static inline uint32_t st_rep(uint32_t s){ return s<7?8:11; }
static inline uint32_t st_short(uint32_t s){ return s<7?9:11; }

/* 字面量：state>=7 时用 rep0 处的字节做上下文，位相同就继续用带偏移的上下文 */
static void lit_enc(RCE*c,uint16_t*lit,uint8_t prev,uint8_t cur,uint8_t mb,int useMb){
    uint16_t*pr=lit+0x300*(prev>>(8-LIT_BITS));
    uint32_t sym=1;
    if(useMb){
        int i=7;
        for(;i>=0;i--){
            uint32_t mbit=(mb>>i)&1,bit=(cur>>i)&1;
            rce_bit(c,&pr[((1+mbit)<<8)+sym],bit);
            sym=(sym<<1)|bit;
            if(mbit!=bit) break;
        }
        i--;
        for(;i>=0;i--){ uint32_t bit=(cur>>i)&1; rce_bit(c,&pr[sym],bit); sym=(sym<<1)|bit; }
    } else {
        for(int i=7;i>=0;i--){ uint32_t bit=(cur>>i)&1; rce_bit(c,&pr[sym],bit); sym=(sym<<1)|bit; }
    }
}
static uint8_t lit_dec(RCD*d,uint16_t*lit,uint8_t prev,uint8_t mb,int useMb){
    uint16_t*pr=lit+0x300*(prev>>(8-LIT_BITS));
    uint32_t sym=1;
    if(useMb){
        int i=7;
        for(;i>=0;i--){
            uint32_t mbit=(mb>>i)&1,bit=rcd_bit(d,&pr[((1+mbit)<<8)+sym]);
            sym=(sym<<1)|bit;
            if(mbit!=bit) break;
        }
        i--;
        for(;i>=0;i--) sym=(sym<<1)|rcd_bit(d,&pr[sym]);
    } else {
        for(int i=7;i>=0;i--) sym=(sym<<1)|rcd_bit(d,&pr[sym]);
    }
    return (uint8_t)sym;
}

/* 长度：len0 = 实际长度 - MINMATCH（解析器最短匹配即 MINMATCH，不浪费码位） */
static void len_enc(RCE*c,LenModel*lm,uint32_t len0,uint32_t ps){
    if(len0<8){ rce_bit(c,&lm->choice,0); tree_enc(c,lm->low[ps],3,len0); }
    else if(len0<16){ rce_bit(c,&lm->choice,1); rce_bit(c,&lm->choice2,0); tree_enc(c,lm->mid[ps],3,len0-8); }
    else {
        uint32_t t=len0-16;
        rce_bit(c,&lm->choice,1); rce_bit(c,&lm->choice2,1);
        if(t<256){ rce_bit(c,&lm->escBit,0); tree_enc(c,lm->high,8,t); }
        else {
            uint32_t b=nbits32(t),k=b-7;
            rce_bit(c,&lm->escBit,1);
            tree_enc(c,lm->esc,5,k);
            uint32_t r=t-(1u<<b);
            for(int i=(int)b-1;i>=0;i--) rce_direct(c,(r>>i)&1);
        }
    }
}
static uint32_t len_dec(RCD*d,LenModel*lm,uint32_t ps){
    if(!rcd_bit(d,&lm->choice)) return tree_dec(d,lm->low[ps],3);
    if(!rcd_bit(d,&lm->choice2)) return 8+tree_dec(d,lm->mid[ps],3);
    if(!rcd_bit(d,&lm->escBit)) return 16+tree_dec(d,lm->high,8);
    {
        uint32_t k=tree_dec(d,lm->esc,5);
        if(k<1||k>17) return 0xFFFFFFFFu;      /* 非法 */
        uint32_t b=k+7,r=0;
        for(uint32_t i=0;i<b;i++) r=(r<<1)|rcd_direct(d);
        return 16+(1u<<b)+r;
    }
}

static inline uint32_t dist_slot(uint32_t d){
    if(d<4) return d;
    uint32_t b=nbits32(d);
    return (b<<1)|((d>>(b-1))&1);
}
/* 距离：dist 已减 1（LZMA 约定），lenState = min(len0,3) */
static void dist_enc(RCE*c,Model*m,uint32_t dist,uint32_t ls){
    uint32_t slot=dist_slot(dist);
    tree_enc(c,m->posSlot[ls],6,slot);
    if(slot<4) return;
    uint32_t nb=(slot>>1)-1,base=(2|(slot&1))<<nb,extra=dist-base;
    if(slot<14){
        rtree_enc(c,m->specPos+base-slot,(int)nb,extra);
    } else {
        uint32_t direct=extra>>4;
        for(int i=(int)nb-5;i>=0;i--) rce_direct(c,(direct>>i)&1);
        rtree_enc(c,m->align,4,extra&15);
    }
}
static uint32_t dist_dec(RCD*d,Model*m,uint32_t ls){
    uint32_t slot=tree_dec(d,m->posSlot[ls],6);
    if(slot<4) return slot;
    uint32_t nb=(slot>>1)-1,base=(2|(slot&1))<<nb,extra;
    if(slot<14){
        extra=rtree_dec(d,m->specPos+base-slot,(int)nb);
    } else {
        uint32_t direct=0;
        for(uint32_t i=0;i<nb-4;i++) direct=(direct<<1)|rcd_direct(d);
        extra=(direct<<4)|rtree_dec(d,m->align,4);
    }
    return base+extra;
}

/* ---------- LZ 解析（哈希链 + 惰性匹配） ---------- */
typedef struct { uint32_t ll, ml, off; } Seq;

typedef struct {
    uint32_t *head;      /* HSIZE 项，存 base+pos+1；0 表示空，<=base 表示上一块残留 */
    uint32_t *son;       /* 2*窗口 项，BT4 二叉树的左右子节点（g_use_bt4 时才分配） */
    uint32_t *prev;      /* 窗口 项，哈希链的前驱（!g_use_bt4 时才分配） */
    uint32_t  base;
    Seq      *seq;
    size_t    seqcap, nseq, trail;
    uint32_t  fl[256], fll[NLEN], fml[NLEN], fof[NOFF];
    Model     model;
} Matcher;

static int matcher_init(Matcher*m){
    m->head=(uint32_t*)malloc(sizeof(uint32_t)*g_hsize);
    /* 按档位只分配用得上的那份：BT4 的 son 要 2*窗口 项，哈希链的 prev 只要 1*窗口 项 */
    m->son=NULL; m->prev=NULL;
    if(g_use_bt4) m->son =(uint32_t*)calloc(g_winsz*2,sizeof(uint32_t));  /* 环形：只需覆盖窗口 */
    else          m->prev=(uint32_t*)calloc(g_winsz,  sizeof(uint32_t));
    m->seqcap=1u<<14;
    m->seq=(Seq*)malloc(sizeof(Seq)*m->seqcap);
    m->base=0; m->nseq=0; m->trail=0;
    if(!m->head||!m->seq||(g_use_bt4?!m->son:!m->prev)) return 0;
    memset(m->head,0,sizeof(uint32_t)*g_hsize);
    return 1;
}
static void matcher_free(Matcher*m){ free(m->head); free(m->son); free(m->prev); free(m->seq); }

static inline uint32_t h4(uint32_t v){ return (v*2654435761u)>>(32-g_hbits); }

#ifndef REP_SLACK
#define REP_SLACK 3          /* rep 匹配比普通匹配短几个字节以内仍优先用 rep */
#endif
#ifndef REP_MAXLEN
#define REP_MAXLEN 4096      /* rep 匹配长度上限，防止长匹配处重复扫全串 */
#endif

/* pos 处、距离 dist 的实际匹配长度（cap 为上限，0 表示用 REP_MAXLEN） */
static inline size_t match_len_cap(const uint8_t*src,size_t n,size_t pos,size_t dist,size_t cap){
    const uint8_t*a=src+pos-dist,*b=src+pos;
    size_t l=0,lim=n-pos;
    if(lim>cap) lim=cap;
    while(l+8<=lim && rd64(a+l)==rd64(b+l)) l+=8;
    while(l<lim && a[l]==b[l]) l++;
    return l;
}
static inline size_t match_len_at(const uint8_t*src,size_t n,size_t pos,size_t dist){
    return match_len_cap(src,n,pos,dist,(size_t)REP_MAXLEN);
}



/* BT4 二叉树匹配器：查找与插入一次完成（LZMA GetMatchesSpec1 的形状）。
 * 输出长度严格递增的 (长度, 距离) 候选表。g_chain 当下降深度上限（cutValue），
 * g_lencap 当长度上限（命中即收工，等价 LZMA 的 numFastBytes）。
 * len0/len1 记录两条分支上已确认的公共前缀，下一层直接从 min(len0,len1) 接着比 ——
 * 这是 BT4 快过深哈希链的关键。 */
static int bt4_search(Matcher*m,const uint8_t*src,size_t n,size_t pos,uint32_t cur,
                      uint32_t*ml,uint32_t*md,int cap){
    uint32_t *son=m->son;
    const uint32_t base=m->base;
    const uint32_t h=h4(cur);
    uint32_t curMatch=m->head[h];
    uint32_t *ptr0=son+(((uint32_t)pos&g_winmask)<<1)+1;
    uint32_t *ptr1=son+(((uint32_t)pos&g_winmask)<<1);
    uint32_t len0=0,len1=0,best=0;
    const uint8_t*b=src+pos;
    size_t lim=n-pos; if(lim>g_lencap) lim=g_lencap;
    int cnt=0,depth=g_chain;
    while(depth-->0){
        if(curMatch<=base) break;
        uint32_t p=curMatch-base-1;
        uint32_t delta=(uint32_t)pos-p;
        if(delta>g_maxoff) break;
        uint32_t *pair=son+((p&g_winmask)<<1);
        const uint8_t*a=src+p;
        uint32_t len=len0<len1?len0:len1;
        while(len<lim && a[len]==b[len]) len++;
        if(len>best){
            best=len;
            if(cnt<cap){ ml[cnt]=len; md[cnt]=delta; cnt++; }
        }
        if(len>=lim){ *ptr1=pair[0]; *ptr0=pair[1]; goto done; }
        if(a[len]<b[len]){ *ptr1=curMatch; ptr1=pair+1; curMatch=*ptr1; len1=len; }
        else            { *ptr0=curMatch; ptr0=pair;   curMatch=*ptr0; len0=len; }
    }
    *ptr0=0; *ptr1=0;
done:
    m->head[h]=base+(uint32_t)pos+1;
    return cnt;
}

/* 哈希链匹配器：L1/L2 用。插入只要两次写，匹配内部不必每个位置都做树下降 ——
 * BT4 在贪心路径上慢 3 倍就是因为它把"插入"也做成了完整下降。
 * 输出同样是长度严格递增的 (长度, 距离) 候选表，和 bt4_search 可互换。 */
static int chain_search(Matcher*m,const uint8_t*src,size_t n,size_t pos,uint32_t cur,
                        uint32_t*ml,uint32_t*md,int cap){
    uint32_t *prev=m->prev;
    const uint32_t base=m->base;
    const uint32_t h=h4(cur);
    uint32_t cand=m->head[h];
    const uint8_t*b=src+pos;
    size_t lim=n-pos; if(lim>g_lencap) lim=g_lencap;
    int cnt=0,depth=g_chain;
    uint32_t best=0;
    while(depth-->0){
        if(cand<=base) break;
        uint32_t p=cand-base-1;
        uint32_t delta=(uint32_t)pos-p;
        if(delta>g_maxoff) break;          /* 出了窗口：链上更早的也都出了 */
        const uint8_t*a=src+p;
        uint32_t len=0;
        while(len<lim && a[len]==b[len]) len++;
        if(len>best){
            best=len;
            if(cnt<cap){ ml[cnt]=len; md[cnt]=delta; cnt++; }
            if(len>=lim) break;
        }
        cand=prev[p&g_winmask];
    }
    prev[pos&g_winmask]=m->head[h];
    m->head[h]=base+(uint32_t)pos+1;
    return cnt;
}
static inline void chain_insert(Matcher*m,size_t pos,uint32_t cur){
    const uint32_t h=h4(cur);
    m->prev[pos&g_winmask]=m->head[h];
    m->head[h]=m->base+(uint32_t)pos+1;
}

/* rep 距离状态：按“实际编码的距离”更新，与 encode_block_rc 的分类规则一一对应 */
static volatile LONG g_rep_mismatch=0;
static inline int rep_find(const uint32_t rep[4],uint32_t dist){
    for(int k=0;k<4;k++) if(rep[k]==dist) return k;
    return -1;
}
static inline void rep_update(uint32_t rep[4],uint32_t dist){
    int k=rep_find(rep,dist);
    if(k<0){ rep[3]=rep[2]; rep[2]=rep[1]; rep[1]=rep[0]; rep[0]=dist; }
    else { uint32_t dv=rep[k]; for(int z=k;z>0;z--) rep[z]=rep[z-1]; rep[0]=dv; }
}

static size_t parse_block(Matcher*m,const uint8_t*src,size_t n){
    size_t ip=0,anchor=0,ns=0;
    uint32_t rep[4]={0,0,0,0};
    const int useRep=g_use_rep;
    uint32_t cl[32],cd[32];
    memset(m->fl,0,sizeof(m->fl));
    memset(m->fll,0,sizeof(m->fll));
    memset(m->fml,0,sizeof(m->fml));
    memset(m->fof,0,sizeof(m->fof));
    while(ip+12<=n){
        int nm=g_use_bt4 ? bt4_search(m,src,n,ip,rd32(src+ip),cl,cd,32)
                         : chain_search(m,src,n,ip,rd32(src+ip),cl,cd,32);
        size_t ml=0,off=0;
        if(nm>0){ ml=cl[nm-1]; off=cd[nm-1]; }
        int take=(ml>=MINMATCH);

        /* rep 距离候选：编码只要 2~4 bit，普通距离要 10~20 bit，短几个字节也值得 */
        int repk=-1;
        if(useRep){
            size_t repl=0;
            for(int k=0;k<4;k++){
                size_t d=(size_t)rep[k]+1;
                if(d>ip) continue;
                size_t l=match_len_at(src,n,ip,d);
                if(l<MINMATCH) continue;
                if(l>repl){ repl=l; repk=k; }
            }
            if(repk>=0 && repl+REP_SLACK>=ml){ ml=repl; off=(size_t)rep[repk]+1; take=1; }
        }

        int lazyran=0;
        if(take && ml<g_lazy && ip+13<=n){
            size_t ml2=0,off2=0;
            int nm2=g_use_bt4 ? bt4_search(m,src,n,ip+1,rd32(src+ip+1),cl,cd,32)
                              : chain_search(m,src,n,ip+1,rd32(src+ip+1),cl,cd,32);
            if(nm2>0){ ml2=cl[nm2-1]; off2=cd[nm2-1]; }
            lazyran=1;                        /* ip+1 已经被插进树里 */
            if(ml2>ml){                       /* 惰性：ip+1 处更长，ip 当字面量 */
                ip++; ml=ml2; off=off2; repk=-1; lazyran=0;
            }
        }
        if(!take){ ip++; continue; }
        {
            /* rep 状态按最终选中的距离更新：预测端和实际编码器共用同一分类规则。
             * 预测 repk 与最终距离分类不一致时只做计数（ZFUSE_REP_LOG 可查看），不影响正确性。 */
            uint32_t distv=(uint32_t)off-1;
            int effk=rep_find(rep,distv);
            int predk=(repk>=0)?repk:-1;
            if(predk!=effk) InterlockedIncrement(&g_rep_mismatch);
            rep_update(rep,distv);
            size_t ll=ip-anchor;
            if(ns==m->seqcap){
                size_t nc=m->seqcap*2;
                Seq*nq=(Seq*)realloc(m->seq,sizeof(Seq)*nc);
                if(!nq) return 0;
                m->seq=nq; m->seqcap=nc;
            }
            m->seq[ns].ll=(uint32_t)ll; m->seq[ns].ml=(uint32_t)ml; m->seq[ns].off=(uint32_t)off;
            ns++;
            for(size_t k=0;k<ll;k++) m->fl[src[anchor+k]]++;
            m->fll[len_code((uint32_t)ll)]++;
            m->fml[len_code((uint32_t)(ml-MINMATCH))]++;
            m->fof[nbits32((uint32_t)off)]++;
            size_t end=ip+ml;
            /* BT4 的插入就是查找，匹配内部每个位置都要走一次下降 —— 这正是贪心路径
             * 慢 3 倍的来源，所以 L1/L2 走哈希链，插入只要两次写。
             * 惰性探测已经插过 ip+1 的情况要跳过，否则会重复插入把树/链带歪 */
            if(g_use_bt4){
                for(size_t k=ip+1+lazyran;k<end && k+4<=n;k++)
                    bt4_search(m,src,n,k,rd32(src+k),cl,cd,1);
            }else{
                for(size_t k=ip+1+lazyran;k<end && k+4<=n;k++)
                    chain_insert(m,k,rd32(src+k));
            }
            ip=end; anchor=end;
        }
    }
    m->nseq=ns; m->trail=n-anchor;
    for(size_t k=anchor;k<n;k++) m->fl[src[k]]++;   /* 尾随字面量也要计入频率 */
    return ns;
}

#define PUT(v,nb_) do{ bb|=(uint64_t)(v)<<bc; bc+=(unsigned)(nb_); }while(0)
#define FLUSH()   do{ while(bc>=8){ out[op++]=(uint8_t)bb; bb>>=8; bc-=8; } }while(0)

static size_t encode_block(Matcher*m,const uint8_t*src,size_t n,uint8_t*dst,size_t cap){
    uint8_t lit_len[256],ll_len[NLEN],ml_len[NLEN],of_len[NOFF];
    uint16_t lit_rev[256],ll_rev[NLEN],ml_rev[NLEN],of_rev[NOFF];
    if(n<64||cap<HDRSZ+64) return 0;
#ifdef ZPROF
    int64_t pa0=ptk();
#endif
    if(parse_block(m,src,n)==0) return 0;
#ifdef ZPROF
    int64_t pa1=ptk(); PADD(g_tk_parse,pa1-pa0);
#endif
    if((uint64_t)m->base+g_bsz>0xFFFFFFFFull){ memset(m->head,0,sizeof(uint32_t)*g_hsize); m->base=0; }
    else m->base+=g_bsz;
    huff_lengths(m->fl,256,MAXCLEN,lit_len);
    huff_lengths(m->fll,NLEN,MAXCLEN,ll_len);
    huff_lengths(m->fml,NLEN,MAXCLEN,ml_len);
    huff_lengths(m->fof,NOFF,MAXCLEN,of_len);
    huff_codes(lit_len,256,lit_rev);
    huff_codes(ll_len,NLEN,ll_rev);
    huff_codes(ml_len,NLEN,ml_rev);
#ifdef ZPROF
    int64_t pa2=ptk(); PADD(g_tk_tab,pa2-pa1);
#endif
    huff_codes(of_len,NOFF,of_rev);
    dst[0]=1;
    put32(dst+1,(uint32_t)m->nseq);
    put32(dst+5,(uint32_t)m->trail);
    memcpy(dst+9,lit_len,256);
    memcpy(dst+9+256,ll_len,NLEN);
    memcpy(dst+9+256+NLEN,ml_len,NLEN);
    memcpy(dst+9+256+2*NLEN,of_len,NOFF);
    uint8_t *out=dst+HDRSZ;
    size_t lim=cap-HDRSZ,op=0,anchor=0;
    uint64_t bb=0; unsigned bc=0;
    for(size_t s=0;s<m->nseq;s++){
        uint32_t ll=m->seq[s].ll,ml=m->seq[s].ml,off=m->seq[s].off;
        uint32_t c,e,nb;
        if(op+24+ll+ll/2>lim) return 0;
        len_parts(ll,&c,&e,&nb);      PUT(ll_rev[c],ll_len[c]); if(nb) PUT(e,nb); FLUSH();
        len_parts(ml-MINMATCH,&c,&e,&nb); PUT(ml_rev[c],ml_len[c]); if(nb) PUT(e,nb); FLUSH();
        off_parts(off,&c,&e,&nb);     PUT(of_rev[c],of_len[c]); if(nb) PUT(e,nb); FLUSH();
        const uint8_t*lp=src+anchor;
        uint32_t k=0;
        while(k+4<=ll){
            PUT(lit_rev[lp[k]],lit_len[lp[k]]);
            PUT(lit_rev[lp[k+1]],lit_len[lp[k+1]]);
            PUT(lit_rev[lp[k+2]],lit_len[lp[k+2]]);
            PUT(lit_rev[lp[k+3]],lit_len[lp[k+3]]);
            FLUSH(); k+=4;
        }
        while(k<ll){ PUT(lit_rev[lp[k]],lit_len[lp[k]]); FLUSH(); k++; }
        anchor+=(size_t)ll+ml;
    }
    {
        size_t trail=m->trail;
        if(op+8+trail+trail/2>lim) return 0;
        const uint8_t*lp=src+anchor;
        size_t k=0;
        while(k+4<=trail){
            PUT(lit_rev[lp[k]],lit_len[lp[k]]);
            PUT(lit_rev[lp[k+1]],lit_len[lp[k+1]]);
            PUT(lit_rev[lp[k+2]],lit_len[lp[k+2]]);
            PUT(lit_rev[lp[k+3]],lit_len[lp[k+3]]);
            FLUSH(); k+=4;
        }
        while(k<trail){ PUT(lit_rev[lp[k]],lit_len[lp[k]]); FLUSH(); k++; }
    }
#ifdef ZPROF
    PADD(g_tk_emit,ptk()-pa2);
#endif
    FLUSH();
    if(bc){ out[op++]=(uint8_t)bb; bb=0; bc=0; }
    return HDRSZ+op;
}

/* ---------- 解码 ---------- */
static inline void copy_match(uint8_t*dst,size_t op,size_t off,size_t ml){
    const uint8_t*from=dst+op-off;
    uint8_t*to=dst+op;
    if(off>=8){
        size_t k=0;
        for(;k+8<=ml;k+=8) memcpy(to+k,from+k,8);
        for(;k<ml;k++) to[k]=from[k];
    } else if(off==1){
        memset(to,to[-1],ml);
    } else {
        for(size_t k=0;k<ml;k++) to[k]=from[k];
    }
}

#define REFILL() do{ \
    if(ip+8<=sn){ bb|=rd64(src+ip)<<bc; unsigned adv=(63-bc)>>3; ip+=adv; bc+=adv<<3; } \
    else { while(bc<=56 && ip<sn){ bb|=(uint64_t)src[ip]<<bc; bc+=8; ip++; } } \
}while(0)
#define NEED(nb_) do{ if(bc<(unsigned)(nb_)){ REFILL(); if(bc<(unsigned)(nb_)) return -1; } }while(0)
/* 取一个符号：位不足 11 位时先补；码长超过实际可用位数即判为流被截断 */
#define GETSYM(tab,mask,dst) do{ \
    if(bc<MAXCLEN) REFILL(); \
    uint32_t e_=(tab)[bb&(mask)]; unsigned L_=e_&15; \
    if(!L_||L_>bc) return -1; \
    bb>>=L_; bc-=L_; (dst)=e_>>4; }while(0)

static int decode_block(const uint8_t*src,size_t sn,uint8_t*dst,size_t dn){
    uint16_t tl[1<<MAXCLEN],tll[1<<MAXCLEN],tml[1<<MAXCLEN],tof[1<<MAXCLEN];
    int bl,bll,bml,bof;
    if(sn<HDRSZ) return -1;
    if(src[0]!=1) return -1;
    uint32_t nseq,trail;
    memcpy(&nseq,src+1,4); memcpy(&trail,src+5,4);
    if((uint64_t)nseq>dn/4+1 || (uint64_t)trail>dn) return -1;
    if(build_dtab(src+9,256,tl,&bl)) return -1;
    if(build_dtab(src+9+256,NLEN,tll,&bll)) return -1;
    if(build_dtab(src+9+256+NLEN,NLEN,tml,&bml)) return -1;
    if(build_dtab(src+9+256+2*NLEN,NOFF,tof,&bof)) return -1;
    if(bll==0||bml==0||bof==0) return -1;
    const uint32_t mlit=(1u<<bl)-1,mll=(1u<<bll)-1,mml=(1u<<bml)-1,mof=(1u<<bof)-1;
    size_t ip=HDRSZ,op=0;
    uint64_t bb=0; unsigned bc=0;
    for(uint32_t s=0;s<nseq;s++){
        uint32_t ll,ml,off,c,b;
        GETSYM(tll,mll,ll);
        if(ll>=16){ b=ll-12; if(b>23) return -1; NEED(b); ll=(1u<<b)+(uint32_t)(bb&((1u<<b)-1)); bb>>=b; bc-=b; }
        GETSYM(tml,mml,ml);
        if(ml>=16){ b=ml-12; if(b>23) return -1; NEED(b); ml=(1u<<b)+(uint32_t)(bb&((1u<<b)-1)); bb>>=b; bc-=b; }
        ml+=MINMATCH;
        GETSYM(tof,mof,c);
        if(c>=NOFF) return -1;
        NEED(c); off=(1u<<c)+(uint32_t)(bb&((1u<<c)-1)); bb>>=c; bc-=c;
        if(op+ll>dn) return -1;
        for(uint32_t k=0;k<ll;k++){
            GETSYM(tl,mlit,c);
            dst[op++]=(uint8_t)c;
        }
        if(off==0||off>op) return -1;
        if(op+ml>dn) return -1;
        copy_match(dst,op,off,ml);
        op+=ml;
    }
    if(op+trail!=dn) return -1;
    {   uint32_t c;
        for(uint32_t k=0;k<trail;k++){
            GETSYM(tl,mlit,c);
            dst[op++]=(uint8_t)c;
        }
    }
    if(op!=dn) return -1;
    {   /* 位流必须刚好用到最后一字节（只剩补零） */
        size_t used=ip*8-bc;
        if(used>sn*8 || sn*8-used>7) return -1;
    }
    return 0;
}


/* ---------- 最优解析 + 区间编码（L3 / L4） ----------
 * 每个窗口（NUMOPT 字节）做一次前向 DP：opt[i] = 到达窗口内第 i 个字节的最小累计价格。
 * 价格来自当前区间编码模型的概率（单位 1/16 bit），每 PRICE_REFRESH 字节刷新一次价格表。
 * 回溯出最优路径后直接编码进区间编码器，模型随之更新 —— 解析与编码共用同一套模型，
 * 所以价格始终反映真实编码代价（LZMA 的做法）。
 */
#ifndef NUMOPT
#define NUMOPT 2048
#endif
#ifndef PRICE_REFRESH
#define PRICE_REFRESH 4096
#endif
#ifndef MAXCAND
#define MAXCAND 32
#endif
#define LENSYM     272
#define PRICE_INF  0xFFFFFFFFu

typedef struct {
    uint32_t price;
    uint32_t len;
    uint32_t dist;
    uint32_t reps[4];
    uint16_t prev;
    uint8_t  state;
    uint8_t  repk;
} Opt;

typedef struct {
    Opt      opt[NUMOPT+1];
    uint32_t lit_price[1<<LIT_BITS][256];
    uint32_t len_price[2][1<<POS_BITS][LENSYM];
    uint32_t slot_price[4][64];
    uint32_t full_price[4][128];
    uint32_t align_price[16];
} OptCtx;

/* 位价格表：BP0[p] = 以概率 p/2048 编码 bit 0 的代价（1/16 bit） */
static uint32_t g_bp0[2049],g_bp1[2049];
static void bp_init(void){
    for(int p=1;p<2048;p++){
        double x=(double)p/2048.0;
        g_bp0[p]=(uint32_t)(-log(x)/log(2.0)*16.0+0.5);
        g_bp1[p]=(uint32_t)(-log(1.0-x)/log(2.0)*16.0+0.5);
    }
    g_bp0[0]=g_bp0[1]; g_bp1[0]=g_bp1[1];
    g_bp0[2048]=g_bp0[2047]; g_bp1[2048]=g_bp1[2047];
}
#define BP0(p) (g_bp0[(p)])
#define BP1(p) (g_bp1[(p)])

static uint32_t tree_price(const uint16_t*pr,int nb,uint32_t v){
    uint32_t sym=1,p=0;
    for(int i=nb-1;i>=0;i--){ uint32_t b=(v>>i)&1; p+=b?BP1(pr[sym]):BP0(pr[sym]); sym=(sym<<1)|b; }
    return p;
}
static uint32_t rtree_price(const uint16_t*pr,int nb,uint32_t v){
    uint32_t sym=1,p=0;
    for(int i=0;i<nb;i++){ uint32_t b=(v>>i)&1; p+=b?BP1(pr[sym]):BP0(pr[sym]); sym=(sym<<1)|b; }
    return p;
}
static uint32_t len_price_of(const LenModel*lm,uint32_t len0,uint32_t ps){
    uint32_t p;
    if(len0<8)  { p=BP0(lm->choice); return p+tree_price(lm->low[ps],3,len0); }
    if(len0<16) { p=BP1(lm->choice)+BP0(lm->choice2); return p+tree_price(lm->mid[ps],3,len0-8); }
    {
        uint32_t t=len0-16;
        p=BP1(lm->choice)+BP1(lm->choice2);
        if(t<256){ p+=BP0(lm->escBit); return p+tree_price(lm->high,8,t); }
        { uint32_t b=nbits32(t),k=b-7; return p+BP1(lm->escBit)+tree_price(lm->esc,5,k)+b*16; }
    }
}
static void opt_fill_prices(OptCtx*oc,const Model*md){
    for(int c=0;c<(1<<LIT_BITS);c++){
        const uint16_t*pr=md->lit+0x300*c;
        for(int j=0;j<256;j++){
            uint32_t sym=(uint32_t)j|0x100,p=0;
            do { p+=((sym>>7)&1)?BP1(pr[sym>>8]):BP0(pr[sym>>8]); sym<<=1; } while(sym<0x10000);
            oc->lit_price[c][j]=p;
        }
    }
    for(int r=0;r<2;r++)
        for(int ps=0;ps<(1<<POS_BITS);ps++)
            for(int l=0;l<LENSYM;l++)
                oc->len_price[r][ps][l]=len_price_of(&md->len[r],(uint32_t)l,(uint32_t)ps);
    for(int ls=0;ls<4;ls++)
        for(int s=0;s<64;s++) oc->slot_price[ls][s]=tree_price(md->posSlot[ls],6,(uint32_t)s);
    for(int ls=0;ls<4;ls++)
        for(int d=0;d<128;d++){
            uint32_t slot=dist_slot((uint32_t)d),p=oc->slot_price[ls][slot];
            if(slot>=4){
                uint32_t nb=(slot>>1)-1,bs=(2|(slot&1))<<nb;
                p+=rtree_price(md->specPos+bs-slot,(int)nb,(uint32_t)d-bs);
            }
            oc->full_price[ls][d]=p;
        }
    for(int a=0;a<16;a++) oc->align_price[a]=rtree_price(md->align,4,(uint32_t)a);
}
static uint32_t opt_dist_price(const OptCtx*oc,uint32_t dist,uint32_t ls){
    if(dist<128) return oc->full_price[ls][dist];
    {
        uint32_t slot=dist_slot(dist);
        uint32_t nb=(slot>>1)-1,bs=(2|(slot&1))<<nb,extra=dist-bs;
        return oc->slot_price[ls][slot]+(nb-4)*16+oc->align_price[extra&15];
    }
}
static uint32_t opt_rep_price(const Model*md,uint32_t st,uint32_t ps,uint32_t k){
    uint32_t p=BP1(md->isRep[st]);
    if(k==0) return p+BP0(md->isRepG0[st])+BP1(md->isRep0Long[st][ps]);
    p+=BP1(md->isRepG0[st]);
    if(k==1) return p+BP0(md->isRepG1[st]);
    p+=BP1(md->isRepG1[st]);
    return p+((k==2)?BP0(md->isRepG2[st]):BP1(md->isRepG2[st]));
}

static size_t encode_block_opt(Matcher*m,OptCtx*oc,const uint8_t*src,size_t n,uint8_t*dst,size_t cap){
    if(n<64||cap<64) return 0;
    if((uint64_t)m->base+g_bsz>0xFFFFFFFFull){ memset(m->head,0,sizeof(uint32_t)*g_hsize); m->base=0; }
    else m->base+=g_bsz;
    Model*md=&m->model;
    model_init(md);
    RCE c; rce_init(&c,dst+9,cap-9);
    uint32_t state=0,rep[4]={0,0,0,0};
    size_t pos=0,next_fill=0;
    uint32_t ml[MAXCAND],mdst[MAXCAND];
    uint32_t seqlen[NUMOPT],seqdist[NUMOPT]; uint8_t seqrep[NUMOPT];

    while(pos+12<=n && !c.err){
        size_t avail=n-pos-4; if(avail>NUMOPT) avail=NUMOPT;   /* 留 4 字节：DP 内 rd32(src+q) 不越界 */
        if(avail<MINMATCH+1) break;
        if(pos>=next_fill){ opt_fill_prices(oc,md); next_fill=pos+PRICE_REFRESH; }

        Opt*opt=oc->opt;
        for(size_t i=0;i<=avail;i++) opt[i].price=PRICE_INF;
        opt[0].price=0; opt[0].state=(uint8_t)state; opt[0].len=0; opt[0].prev=0; opt[0].repk=0;
        opt[0].reps[0]=rep[0]; opt[0].reps[1]=rep[1]; opt[0].reps[2]=rep[2]; opt[0].reps[3]=rep[3];

        for(size_t p=0;p<avail;p++){
            size_t q=pos+p;
            /* 每个位置都必须插进树里，所以查找不能被 price 不可达跳过 */
            int nm=bt4_search(m,src,n,q,rd32(src+q),ml,mdst,MAXCAND);
            Opt*o=&opt[p];
            if(o->price==PRICE_INF) continue;
            uint32_t st=o->state, ps=(uint32_t)(q&POS_MASK);

            {   /* 字面量 */
                uint32_t ctx=(q>0?src[q-1]:0)>>(8-LIT_BITS);
                uint32_t pr=o->price+BP0(md->isMatch[st][ps])+oc->lit_price[ctx][src[q]];
                Opt*t=&opt[p+1];
                if(pr<t->price){ t->price=pr; t->len=1; t->dist=0; t->repk=0;
                                 t->state=(uint8_t)st_lit(st); t->prev=(uint16_t)p;
                                 t->reps[0]=o->reps[0]; t->reps[1]=o->reps[1];
                                 t->reps[2]=o->reps[2]; t->reps[3]=o->reps[3]; }
            }
            {   /* rep 匹配：距离已知，只需 2~4 bit */
                uint32_t mp=o->price+BP1(md->isMatch[st][ps]);
                for(uint32_t k=0;k<4;k++){
                    size_t d=(size_t)o->reps[k]+1;
                    if(d>q) continue;
                    /* 长度上限取 LEN_CAP：价格表只覆盖到 272，再长也用不上；
                     * 不设上限的话，重复数据上每个位置都要重扫几千字节，退化成二次复杂度 */
                    size_t l=match_len_cap(src,n,q,d,g_lencap);
                    if(l<MINMATCH) continue;
                    if(l>avail-p) l=avail-p;
                    if(l<MINMATCH) continue;
                    uint32_t rp=mp+opt_rep_price(md,st,ps,k);
                    size_t cap=(l>g_lencap)?g_lencap:l;
                    for(size_t L=MINMATCH;L<=cap+(l>g_lencap?1:0);L++){
                        size_t LL=(L>cap)?l:L;          /* 超出价格表的长匹配只试全长 */
                        uint32_t li=(uint32_t)(LL-MINMATCH);
                        uint32_t pr=rp+oc->len_price[1][ps][li<LENSYM?li:LENSYM-1];
                        Opt*t=&opt[p+LL];
                        if(pr<t->price){ t->price=pr; t->len=(uint32_t)LL; t->dist=(uint32_t)d;
                                         t->repk=(uint8_t)(k+1); t->state=(uint8_t)st_rep(st);
                                         t->prev=(uint16_t)p;
                                         /* 必须先整体拷贝：只写 0..k 会让 k+1..3 残留上一窗口的值 */
                                         t->reps[0]=o->reps[0]; t->reps[1]=o->reps[1];
                                         t->reps[2]=o->reps[2]; t->reps[3]=o->reps[3];
                                         uint32_t dv=t->reps[k];
                                         if(k>=3) t->reps[3]=t->reps[2];
                                         if(k>=2) t->reps[2]=t->reps[1];
                                         if(k>=1) t->reps[1]=t->reps[0];
                                         t->reps[0]=dv; }
                    }
                }
            }
            if(nm>0){   /* 普通匹配：候选按长度严格递增（链从近到远遍历），所以长度 L 的最便宜距离
                        * 就是"第一个长度 ≥ L 的候选"。每种长度只试一次即可；原来每个候选都从
                        * MINMATCH 扫到自己的长度，工作量是 Σ(ml[j]-3)，改后是 ml[last]-3。
                        * 这一处就是档位 5 比贪心慢 50 倍的主因。 */
                uint32_t mp=o->price+BP1(md->isMatch[st][ps])+BP0(md->isRep[st]);
                size_t prevLen=MINMATCH-1;
                for(int j=0;j<nm;j++){
                    size_t l=ml[j]; uint32_t d=mdst[j];
                    if(l>avail-p) l=avail-p;
                    if(l<=prevLen) continue;              /* 被窗口截断后不再产生新长度 */
                    uint32_t dp[4];
                    for(int ls=0;ls<4;ls++) dp[ls]=opt_dist_price(oc,d-1,(uint32_t)ls);
                    size_t cap=(l>g_lencap)?g_lencap:l;
                    for(size_t L=prevLen+1;L<=cap;L++){
                        uint32_t li=(uint32_t)(L-MINMATCH);
                        uint32_t pr=mp+oc->len_price[0][ps][li<LENSYM?li:LENSYM-1]+dp[li<3?li:3];
                        Opt*t=&opt[p+L];
                        if(pr<t->price){ t->price=pr; t->len=(uint32_t)L; t->dist=d; t->repk=0;
                                         t->state=(uint8_t)st_match(st); t->prev=(uint16_t)p;
                                         t->reps[3]=o->reps[2]; t->reps[2]=o->reps[1];
                                         t->reps[1]=o->reps[0]; t->reps[0]=d-1; }
                    }
                    if(l>cap){                            /* 超出价格表的长匹配：只试全长 */
                        uint32_t li=(uint32_t)(l-MINMATCH);
                        uint32_t pr=mp+oc->len_price[0][ps][li<LENSYM?li:LENSYM-1]+dp[li<3?li:3];
                        Opt*t=&opt[p+l];
                        if(pr<t->price){ t->price=pr; t->len=(uint32_t)l; t->dist=d; t->repk=0;
                                         t->state=(uint8_t)st_match(st); t->prev=(uint16_t)p;
                                         t->reps[3]=o->reps[2]; t->reps[2]=o->reps[1];
                                         t->reps[1]=o->reps[0]; t->reps[0]=d-1; }
                    }
                    prevLen=l;
                }
            }
        }
        if(opt[avail].price==PRICE_INF) break;

        int nq=0;
        for(size_t q=avail;q>0;){
            Opt*t=&opt[q];
            seqlen[nq]=t->len; seqdist[nq]=t->dist; seqrep[nq]=t->repk;
            nq++; q=t->prev;
        }
        for(int i=nq-1;i>=0 && !c.err;i--){
            uint32_t L=seqlen[i];
            uint32_t ps=(uint32_t)(pos&POS_MASK);
#ifdef ZDBG
            fprintf(stderr,"E %llu %u %u %u st=%u b=%u rep=%u,%u,%u,%u\n",(unsigned long long)pos,L,seqdist[i],seqrep[i],state,(L==1&&seqrep[i]==0)?src[pos]:0u,rep[0],rep[1],rep[2],rep[3]);
#endif
            if(L==1 && seqrep[i]==0){
                rce_bit(&c,&md->isMatch[state][ps],0);
                { int useMb=(state>=7 && pos>rep[0]);
                  lit_enc(&c,md->lit,pos>0?src[pos-1]:0,src[pos],useMb?src[pos-rep[0]-1]:0,useMb); }
                state=st_lit(state); pos++;
                continue;
            }
            {
                uint32_t len0=L-MINMATCH;
                rce_bit(&c,&md->isMatch[state][ps],1);
                if(seqrep[i]==0){
                    uint32_t dist=seqdist[i]-1;
                    rce_bit(&c,&md->isRep[state],0);
                    len_enc(&c,&md->len[0],len0,ps);
                    dist_enc(&c,md,dist,len0<3?len0:3);
                    for(int z=3;z>0;z--) rep[z]=rep[z-1];
                    rep[0]=dist;
                    state=st_match(state);
                } else {
                    uint32_t k=seqrep[i]-1;
                    rce_bit(&c,&md->isRep[state],1);
                    if(k==0){ rce_bit(&c,&md->isRepG0[state],0);
                              rce_bit(&c,&md->isRep0Long[state][ps],1); }
                    else {
                        rce_bit(&c,&md->isRepG0[state],1);
                        rce_bit(&c,&md->isRepG1[state],k==1?0:1);
                        if(k>1) rce_bit(&c,&md->isRepG2[state],k==2?0:1);
                        uint32_t dv=rep[k];
                        for(uint32_t z=k;z>0;z--) rep[z]=rep[z-1];
                        rep[0]=dv;
                    }
                    len_enc(&c,&md->len[1],len0,ps);
                    state=st_rep(state);
                }
                pos+=L;
            }
        }
    }
    while(pos<n && !c.err){     /* 尾随字面量 */
        uint32_t ps=(uint32_t)(pos&POS_MASK);
#ifdef ZDBG
        fprintf(stderr,"E %llu 1 0 0 st=%u b=%u\n",(unsigned long long)pos,state,src[pos]);
#endif
        rce_bit(&c,&md->isMatch[state][ps],0);
        { int useMb=(state>=7 && pos>rep[0]);
          lit_enc(&c,md->lit,pos>0?src[pos-1]:0,src[pos],useMb?src[pos-rep[0]-1]:0,useMb); }
        state=st_lit(state); pos++;
    }
    rce_flush(&c);
    if(c.err||pos!=n) return 0;
    dst[0]=2; put32(dst+1,0); put32(dst+5,0);   /* 解码端自终止，nseq/trail 不再需要 */
    return 9+c.op;
}

/* 模式 2 的块编码：复用同一个 LZ 解析，只换熵编码 */
static size_t encode_block_rc(Matcher*m,const uint8_t*src,size_t n,uint8_t*dst,size_t cap){
    if(n<64||cap<64) return 0;
    if(parse_block(m,src,n)==0) return 0;
    if((uint64_t)m->base+g_bsz>0xFFFFFFFFull){ memset(m->head,0,sizeof(uint32_t)*g_hsize); m->base=0; }
    else m->base+=g_bsz;
    dst[0]=2;
    put32(dst+1,(uint32_t)m->nseq);
    put32(dst+5,(uint32_t)m->trail);
    RCE c; rce_init(&c,dst+9,cap-9);
    Model*md=&m->model;
    model_init(md);   /* 每块独立模型：多线程各自持模型，沿用会让解码端失步 */
    uint32_t state=0,rep[4]={0,0,0,0};
    size_t pos=0,anchor=0;
    for(size_t s=0;s<m->nseq && !c.err;s++){
        uint32_t ll=m->seq[s].ll,ml=m->seq[s].ml,dist=m->seq[s].off-1;
        for(uint32_t k=0;k<ll;k++){
            uint32_t ps=(uint32_t)(pos&POS_MASK);
            rce_bit(&c,&md->isMatch[state][ps],0);
            int useMb=(state>=7 && pos>rep[0]);
            lit_enc(&c,md->lit,pos>0?src[pos-1]:0,src[pos],useMb?src[pos-rep[0]-1]:0,useMb);
            state=st_lit(state); pos++;
        }
        uint32_t ps=(uint32_t)(pos&POS_MASK);
        rce_bit(&c,&md->isMatch[state][ps],1);
        uint32_t len0=ml-MINMATCH;
        int ri=-1;
        for(int k=0;k<4;k++) if(rep[k]==dist){ ri=k; break; }
        if(ri<0){
            rce_bit(&c,&md->isRep[state],0);
            len_enc(&c,&md->len[0],len0,ps);
            dist_enc(&c,md,dist,len0<3?len0:3);
            for(int k=3;k>0;k--) rep[k]=rep[k-1];
            rep[0]=dist;
            state=st_match(state);
        } else {
            rce_bit(&c,&md->isRep[state],1);
            if(ri==0){
                rce_bit(&c,&md->isRepG0[state],0);
                rce_bit(&c,&md->isRep0Long[state][ps],1);
            } else {
                rce_bit(&c,&md->isRepG0[state],1);
                rce_bit(&c,&md->isRepG1[state],ri==1?0:1);
                if(ri>1) rce_bit(&c,&md->isRepG2[state],ri==2?0:1);
                uint32_t dv=rep[ri];
                for(int k=ri;k>0;k--) rep[k]=rep[k-1];
                rep[0]=dv;
            }
            len_enc(&c,&md->len[1],len0,ps);
            state=st_rep(state);
        }
        pos+=ml;
        anchor=pos;
    }
    for(size_t k=0;k<m->trail && !c.err;k++){
        uint32_t ps=(uint32_t)(pos&POS_MASK);
        rce_bit(&c,&md->isMatch[state][ps],0);
        int useMb=(state>=7 && pos>rep[0]);
        lit_enc(&c,md->lit,pos>0?src[pos-1]:0,src[pos],useMb?src[pos-rep[0]-1]:0,useMb);
        state=st_lit(state); pos++;
    }
    (void)anchor;
    rce_flush(&c);
    if(c.err||pos!=n) return 0;
    return 9+c.op;
}

static int decode_block_rc(const uint8_t*src,size_t sn,uint8_t*dst,size_t dn){
    /* 自终止：一直读符号直到填满 dn。头部 nseq/trail 仅作兼容保留，不再参与解码。 */
    if(sn<14||src[0]!=2) return -1;
    Model md; model_init(&md);
    RCD d; rcd_init(&d,src+9,sn-9);
    if(d.err) return -1;
    uint32_t state=0,rep[4]={0,0,0,0};
    size_t pos=0;
    while(pos<dn){
        uint32_t ps=(uint32_t)(pos&POS_MASK);
        if(d.err) return -1;
        if(!rcd_bit(&d,&md.isMatch[state][ps])){
            int useMb=(state>=7 && pos>rep[0]);
            dst[pos]=lit_dec(&d,md.lit,pos>0?dst[pos-1]:0,useMb?dst[pos-rep[0]-1]:0,useMb);
#ifdef ZDBG
            fprintf(stderr,"D %llu 1 0 0 st=%u b=%u\n",(unsigned long long)pos,state,dst[pos]);
#endif
            state=st_lit(state); pos++;
            continue;
        }
        uint32_t len0,dist;
        if(!rcd_bit(&d,&md.isRep[state])){
            len0=len_dec(&d,&md.len[0],ps);
            if(len0==0xFFFFFFFFu||(uint64_t)len0+MINMATCH>dn){ DBG("len0 bad pos=%llu len0=%u dn=%llu\n",(unsigned long long)pos,len0,(unsigned long long)dn); return -1; }
            dist=dist_dec(&d,&md,len0<3?len0:3);
            for(int k=3;k>0;k--) rep[k]=rep[k-1];
            rep[0]=dist;
            state=st_match(state);
        } else {
            uint32_t ri;
            if(!rcd_bit(&d,&md.isRepG0[state])){
                if(rcd_bit(&d,&md.isRep0Long[state][ps])){ ri=0; len0=len_dec(&d,&md.len[1],ps); }
                else {                          /* 短 rep：长度 1 */
                    if(pos<=rep[0]) return -1;
                    dst[pos]=dst[pos-rep[0]-1]; pos++;
                    state=st_short(state);
                    continue;
                }
            } else {
                if(!rcd_bit(&d,&md.isRepG1[state])) ri=1;
                else ri=rcd_bit(&d,&md.isRepG2[state])?3:2;
                len0=len_dec(&d,&md.len[1],ps);
                if(len0==0xFFFFFFFFu) return -1;
                uint32_t dv=rep[ri];
                for(uint32_t k=ri;k>0;k--) rep[k]=rep[k-1];
                rep[0]=dv;
            }
            if((uint64_t)len0+MINMATCH>dn){ DBG("rep len0 bad pos=%llu len0=%u\n",(unsigned long long)pos,len0); return -1; }
            dist=rep[0];
            state=st_rep(state);
        }
        uint32_t ml=len0+MINMATCH;
#ifdef ZDBG
        fprintf(stderr,"D %llu %u %u %u st=%u b=0\n",(unsigned long long)pos,ml,dist,0u,state);
#endif
        if(dist+1>pos){ DBG("dist too far pos=%llu dist=%u state=%u\n",(unsigned long long)pos,dist,state); return -1; }
        if(pos+ml>dn){ DBG("match overrun pos=%llu ml=%u dn=%llu\n",(unsigned long long)pos,ml,(unsigned long long)dn); return -1; }
        copy_match(dst,pos,(size_t)dist+1,ml);
        pos+=ml;
    }
    if(d.err) return -1;
    return 0;
}

/* ---------- 路径（统一 \\?\ 前缀，支持超长路径） ---------- */
typedef struct { wchar_t p[PATHSZ]; size_t len; } Root;

static int root_set(Root*r,const wchar_t*path){
    wchar_t full[PATHSZ];
    DWORD n=GetFullPathNameW(path,PATHSZ,full,NULL);
    if(n==0||n>=PATHSZ){ size_t l=wcslen(path); if(l>=PATHSZ) return 0; memcpy(full,path,l*sizeof(wchar_t)); full[l]=0; }
    size_t L=wcslen(full);
    while(L>1 && (full[L-1]==L'\\'||full[L-1]==L'/')) L--;
    full[L]=0;
    int unc=(full[0]==L'\\' && full[1]==L'\\');
    const wchar_t*pre=unc?L"\\\\?\\UNC\\":L"\\\\?\\";
    size_t pl=wcslen(pre),skip=unc?2:0;
    if(pl+(L-skip)+1>PATHSZ) return 0;
    memcpy(r->p,pre,pl*sizeof(wchar_t));
    memcpy(r->p+pl,full+skip,(L-skip+1)*sizeof(wchar_t));
    r->len=pl+(L-skip);
    return 1;
}
static int root_join(const Root*r,wchar_t*dst,size_t cap,const wchar_t*rel){
    size_t rl=wcslen(rel);
    if(r->len+1+rl+1>cap) return 0;
    memcpy(dst,r->p,r->len*sizeof(wchar_t));
    dst[r->len]=L'\\';
    memcpy(dst+r->len+1,rel,(rl+1)*sizeof(wchar_t));
    return 1;
}
static void mkdirs_w(const wchar_t*p){
    wchar_t tmp[PATHSZ];
    size_t n=wcslen(p);
    if(n>=PATHSZ) return;
    memcpy(tmp,p,(n+1)*sizeof(wchar_t));
    for(size_t i=0;i<n;i++){
        if(tmp[i]==L'\\'||tmp[i]==L'/'){
            wchar_t c=tmp[i]; tmp[i]=0;
            if(tmp[0]) CreateDirectoryW(tmp,NULL);
            tmp[i]=c;
        }
    }
    CreateDirectoryW(tmp,NULL);
}


/* 递归删除目录（只用于本程序刚建出来的暂存目录） */
static void rmtree_w(const wchar_t*p){
    wchar_t pat[PATHSZ];
    size_t n=wcslen(p);
    if(n+3>=PATHSZ) return;
    memcpy(pat,p,(n+1)*sizeof(wchar_t));
    pat[n]=L'\\'; pat[n+1]=L'*'; pat[n+2]=0;
    WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileExW(pat,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
    if(h!=INVALID_HANDLE_VALUE){
        do{
            if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L"..")) continue;
            wchar_t sub[PATHSZ];
            size_t nl=wcslen(fd.cFileName);
            if(n+1+nl+1>=PATHSZ) continue;
            memcpy(sub,p,(n+1)*sizeof(wchar_t));
            sub[n]=L'\\';
            memcpy(sub+n+1,fd.cFileName,(nl+1)*sizeof(wchar_t));
            if((fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)){
                rmtree_w(sub);
            } else {
                SetFileAttributesW(sub,FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(sub);
            }
        }while(FindNextFileW(h,&fd));
        FindClose(h);
    }
    RemoveDirectoryW(p);
}

/* 规范化为绝对路径；lower!=0 时按 towlower 折叠大小写（用于路径比较） */
static int full_path_w(const wchar_t*in,wchar_t*out,size_t cap,int lower){
    DWORD n=GetFullPathNameW(in,(DWORD)cap,out,NULL);
    if(n==0||n>=cap) return 0;
    size_t L=wcslen(out);
    while(L>1 && (out[L-1]==L'\\'||out[L-1]==L'/')) out[--L]=0;
    if(lower) for(size_t i=0;i<L;i++) out[i]=(wchar_t)towlower(out[i]);
    return 1;
}

/* 两个已存在对象是否为同一个（卷序列号 + 文件索引；覆盖硬链接/别名） */
static int same_existing_obj(const wchar_t*a,const wchar_t*b){
    HANDLE ha=CreateFileW(a,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                          NULL,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,NULL);
    if(ha==INVALID_HANDLE_VALUE) return 0;
    int same=0;
    HANDLE hb=CreateFileW(b,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                          NULL,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,NULL);
    if(hb!=INVALID_HANDLE_VALUE){
        BY_HANDLE_FILE_INFORMATION ia,ib;
        if(GetFileInformationByHandle(ha,&ia)&&GetFileInformationByHandle(hb,&ib))
            same = ia.dwVolumeSerialNumber==ib.dwVolumeSerialNumber &&
                   ia.nFileIndexHigh==ib.nFileIndexHigh && ia.nFileIndexLow==ib.nFileIndexLow;
        CloseHandle(hb);
    }
    CloseHandle(ha);
    return same;
}

/* 压缩输出与源冲突：目标是源本身，或目标落在源目录内部 → 1 */
static int output_conflicts_with_source(const wchar_t*wsrc,const wchar_t*wout,int src_is_dir){
    wchar_t sa[PATHSZ],ta[PATHSZ],sb[PATHSZ],tb[PATHSZ];
    if(!full_path_w(wsrc,sa,PATHSZ,1)||!full_path_w(wout,ta,PATHSZ,1)) return 1;
    if(!full_path_w(wsrc,sb,PATHSZ,0)||!full_path_w(wout,tb,PATHSZ,0)) return 1;
    if(wcscmp(sa,ta)==0) return 1;
    if(same_existing_obj(sb,tb)) return 1;
    if(src_is_dir){
        size_t sl=wcslen(sa);
        if(wcsncmp(ta,sa,sl)==0 && ta[sl]==L'\\') return 1;
    }
    return 0;
}

/* 在 base 同目录下拼临时对象名：<base>.zfuse-tmp-<pid>-<rnd8>；stagep 可空 */
static int make_temp_root(const Root*base,Root*out,wchar_t*stagep){
    uint8_t rnd[4];
    if(zfuse_random(rnd,4)!=0) return 0;
    memcpy(out->p,base->p,(base->len+1)*sizeof(wchar_t));
    int add=_snwprintf(out->p+base->len,PATHSZ-base->len,L".zfuse-tmp-%lx-%02x%02x%02x%02x",
                       (unsigned long)GetCurrentProcessId(),rnd[0],rnd[1],rnd[2],rnd[3]);
    if(add<=0 || base->len+(size_t)add>=PATHSZ) return 0;
    out->len=base->len+(size_t)add;
    if(stagep) wcscpy(stagep,out->p);
    return 1;
}

/* 解包输出目录策略：
 *   目标不存在 / 已存在且为空 → 建同父目录的暂存目录（*staging=1），成功后改名提交；
 *   目标已存在且非空       → 必须 force，才允许直接合并写入（*staging=0）。
 * 成功返回 0，失败 -1（已打印原因）。 */
static int prepare_outdir(const Root*oroot,int force,Root*wroot,int*staging,int*existed_empty,wchar_t*stagep){
    DWORD oat=GetFileAttributesW(oroot->p);
    *staging=0; *existed_empty=0; stagep[0]=0;
    if(oat!=INVALID_FILE_ATTRIBUTES){
        if(!(oat & FILE_ATTRIBUTE_DIRECTORY)){ fprintf(stderr,"output path is a file\n"); return -1; }
        int nonempty=0;
        wchar_t pat[PATHSZ];
        if(oroot->len+3>=PATHSZ){ fprintf(stderr,"bad output path\n"); return -1; }
        memcpy(pat,oroot->p,(oroot->len+1)*sizeof(wchar_t));
        pat[oroot->len]=L'\\'; pat[oroot->len+1]=L'*'; pat[oroot->len+2]=0;
        WIN32_FIND_DATAW fd;
        HANDLE h=FindFirstFileExW(pat,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
        if(h!=INVALID_HANDLE_VALUE){
            do{ if(wcscmp(fd.cFileName,L".")&&wcscmp(fd.cFileName,L"..")){ nonempty=1; break; } }while(FindNextFileW(h,&fd));
            FindClose(h);
        } else {
            DWORD e=GetLastError();
            if(e!=ERROR_FILE_NOT_FOUND && e!=ERROR_NO_MORE_FILES){ fprintf(stderr,"cannot list output directory\n"); return -1; }
        }
        if(nonempty){
            if(!force){ fprintf(stderr,"output directory not empty (use -y to merge)\n"); return -1; }
            *wroot=*oroot;
            return 0;
        }
        *staging=1; *existed_empty=1;
    } else {
        *staging=1;
    }
    {
        wchar_t parent[PATHSZ];
        memcpy(parent,oroot->p,(oroot->len+1)*sizeof(wchar_t));
        wchar_t *sl=wcsrchr(parent,L'\\');
        if(!sl){ fprintf(stderr,"bad output path\n"); return -1; }
        *sl=0;
        size_t pl=wcslen(parent);
        if(pl && parent[pl-1]!=L':') mkdirs_w(parent);
    }
    for(int attempt=0;attempt<8;attempt++){
        Root tmp;
        if(!make_temp_root(oroot,&tmp,stagep)){ fprintf(stderr,"bad output path\n"); return -1; }
        if(CreateDirectoryW(tmp.p,NULL)){ *wroot=tmp; return 0; }
        if(GetLastError()!=ERROR_ALREADY_EXISTS){ fprintf(stderr,"cannot create staging directory\n"); return -1; }
    }
    fprintf(stderr,"cannot create staging directory\n");
    return -1;
}

/* 输出盘剩余空间是否够放 expect 字节（查询失败时不拦截） */
static int free_space_ok(const Root*root,uint64_t need){
    ULARGE_INTEGER avail,total,freeb;
    if(!GetDiskFreeSpaceExW(root->p,&avail,&total,&freeb)) return 1;
    return avail.QuadPart>=need;
}

/* ---------- 枚举 ---------- */
typedef struct { wchar_t **v; uint64_t *sz; int n,cap; } WList;
static void wl_add(WList*l,const wchar_t*s,uint64_t z){
    if(l->n>=l->cap){ l->cap=l->cap?l->cap*2:1024;
        l->v=(wchar_t**)realloc(l->v,sizeof(wchar_t*)*(size_t)l->cap);
        l->sz=(uint64_t*)realloc(l->sz,sizeof(uint64_t)*(size_t)l->cap);
        if(!l->v||!l->sz){ fprintf(stderr,"out of memory\n"); exit(1); } }
    size_t L=wcslen(s);
    l->v[l->n]=(wchar_t*)malloc((L+1)*sizeof(wchar_t));
    if(!l->v[l->n]){ fprintf(stderr,"out of memory\n"); exit(1); }
    memcpy(l->v[l->n],s,(L+1)*sizeof(wchar_t));
    l->sz[l->n]=z; l->n++;
}
static void wl_free(WList*l){ for(int i=0;i<l->n;i++) free(l->v[i]); free(l->v); free(l->sz); }

typedef struct { wchar_t *p; size_t len,cap; } PB;
static int scan_dir(PB*pb,size_t relbase,WList*f,WList*d,int depth){
    size_t base=pb->len;
    if(depth>256){ fprintf(stderr,"directory too deep\n"); return -1; }
    if(base+2>=pb->cap){ fprintf(stderr,"path too long while scanning\n"); return -1; }
    pb->p[base]=L'\\'; pb->p[base+1]=L'*'; pb->p[base+2]=0;
    WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileExW(pb->p,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
    if(h==INVALID_HANDLE_VALUE){
        DWORD e=GetLastError();
        pb->p[base]=0; pb->len=base;
        if(e==ERROR_FILE_NOT_FOUND) return 0;       /* 空目录 */
        fprintf(stderr,"cannot list directory (error %lu): %ls\n",(unsigned long)e,pb->p);
        return -1;
    }
    int rc=0;
    for(;;){
        if(wcscmp(fd.cFileName,L".")&&wcscmp(fd.cFileName,L"..")){
            pb->p[base]=0; pb->len=base;            /* 目录路径复位，便于报错与拼接 */
            size_t nl=wcslen(fd.cFileName);
            if(base+1+nl+2>pb->cap){
                fprintf(stderr,"path too long under: %ls\n",pb->p);
                rc=-1; break;
            }
            if(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT){
                fprintf(stderr,"unsupported reparse point: %ls\\%ls\n",pb->p,fd.cFileName);
                rc=-1; break;
            }
            pb->p[base]=L'\\';
            memcpy(pb->p+base+1,fd.cFileName,(nl+1)*sizeof(wchar_t));
            pb->len=base+1+nl;
            const wchar_t*rel=pb->p+relbase;
            if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY){
                wl_add(d,rel,0);
                if(scan_dir(pb,relbase,f,d,depth+1)!=0){ rc=-1; break; }
            } else {
                wl_add(f,rel,((uint64_t)fd.nFileSizeHigh<<32)|fd.nFileSizeLow);
            }
        }
        if(!FindNextFileW(h,&fd)){
            DWORD e=GetLastError();
            if(e!=ERROR_NO_MORE_FILES){
                fprintf(stderr,"directory enumeration failed (error %lu)\n",(unsigned long)e);
                rc=-1;
            }
            break;
        }
    }
    FindClose(h);
    pb->p[base]=0; pb->len=base;
    return rc;
}

static int w2u8(const wchar_t*w,char*o,int cap){
    int n=WideCharToMultiByte(CP_UTF8,0,w,-1,o,cap,NULL,NULL);
    return n<=1?0:n-1;
}
static wchar_t*u8to_w(const uint8_t*s,uint32_t L){
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)s,(int)L,NULL,0);
    if(n<=0) return NULL;
    wchar_t*w=(wchar_t*)malloc(sizeof(wchar_t)*((size_t)n+1));
    if(!w) return NULL;
    if(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)s,(int)L,w,n)!=n){ free(w); return NULL; }
    w[n]=0;
    return w;
}

/* ---------- 按扩展名排序（零成本提升同质性） ---------- */
static WList g_f={0},g_d={0};
static int g_sort_by_ext=1;
static int ext_cmp(const void*A,const void*B){
    int ia=*(const int*)A,ib=*(const int*)B;
    const wchar_t*a=g_f.v[ia],*b=g_f.v[ib];
    const wchar_t*ea=wcsrchr(a,L'.'),*eb=wcsrchr(b,L'.');
    if(ea && wcschr(ea,L'\\')) ea=NULL;
    if(eb && wcschr(eb,L'\\')) eb=NULL;
    if(ea||eb){
        if(!ea) return 1;
        if(!eb) return -1;
        int c=_wcsicmp(ea,eb);
        if(c) return c;
    }
    return _wcsicmp(a,b);
}
static void sort_files_by_ext(void){
    if(!g_sort_by_ext||g_f.n<2) return;
    int*idx=(int*)malloc(sizeof(int)*(size_t)g_f.n);
    if(!idx) return;
    for(int i=0;i<g_f.n;i++) idx[i]=i;
    qsort(idx,(size_t)g_f.n,sizeof(int),ext_cmp);
    wchar_t**nv=(wchar_t**)malloc(sizeof(wchar_t*)*(size_t)g_f.n);
    uint64_t*ns=(uint64_t*)malloc(sizeof(uint64_t)*(size_t)g_f.n);
    if(!nv||!ns){ free(idx); free(nv); free(ns); return; }
    for(int i=0;i<g_f.n;i++){ nv[i]=g_f.v[idx[i]]; ns[i]=g_f.sz[idx[i]]; }
    free(g_f.v); free(g_f.sz);
    g_f.v=nv; g_f.sz=ns;
    free(idx);
}

/* ---------- 归档头（可跨多个块） ---------- */
static uint8_t*build_header(uint32_t*H){
    size_t total=20;
    char*u8=(char*)malloc(PATHSZ*4);
    if(!u8) return NULL;
    for(int i=0;i<g_d.n;i++){ int L=w2u8(g_d.v[i],u8,PATHSZ*4); if(L<=0){ free(u8); return NULL; } total+=4+(size_t)L; }
    for(int i=0;i<g_f.n;i++){ int L=w2u8(g_f.v[i],u8,PATHSZ*4); if(L<=0){ free(u8); return NULL; } total+=4+(size_t)L+8; }
    if(total>MAXHDR){ free(u8); return NULL; }
    uint8_t*h=(uint8_t*)malloc(total);
    if(!h){ free(u8); return NULL; }
    memcpy(h,"ZPK2",4);
    put32(h+4,(uint32_t)g_f.n); put32(h+8,(uint32_t)g_d.n);
    put32(h+12,(uint32_t)total); put32(h+16,g_bsz);
    size_t p=20;
    for(int i=0;i<g_d.n;i++){ int L=w2u8(g_d.v[i],u8,PATHSZ*4); put32(h+p,(uint32_t)L); p+=4; memcpy(h+p,u8,(size_t)L); p+=(size_t)L; }
    for(int i=0;i<g_f.n;i++){ int L=w2u8(g_f.v[i],u8,PATHSZ*4); put32(h+p,(uint32_t)L); p+=4; memcpy(h+p,u8,(size_t)L); p+=(size_t)L; put64(h+p,g_f.sz[i]); p+=8; }
    free(u8);
    *H=(uint32_t)total;
    return h;
}

/* ---------- 并行读盘 + 压缩 + 按序写盘 ---------- */
/* x86 BCJ 预过滤器：把 E8/E9 后的相对跳转目标改成与位置无关的值，让重复的代码段
 * 真正逐字节相同，LZ77 才抓得到。判定用"高字节是 0x00 或 0xFF"（小幅正负偏移）
 * 作为"这确实是条跳转"的启发式。
 *
 * 核心设计：变换只写 d[i+1..i+3]（低 24 位），d[i+4] 永远不动。
 *   - 判定标记 d[i+4] 因此在编解码两侧永远是同一个原值 → 解码端一定认得出变换点；
 *   - 只加减低 24 位 → 严格可逆。把高字节强制成符号扩展（LZMA SDK 的写法）反而有损：
 *     只有变换后高字节恰为 00/FF 时才可逆，否则解码端会差 2^24；
 *   - 位置无关性几乎全保留：rel = T-i-5，low24(rel)+i ≡ low24(T-5) (mod 2^24)。
 *
 * 剩下唯一的污染风险：变换写 d[i+1..i+3]，而位置 q ∈ [i-3,i-1] 的判定字节正是 d[q+4]，
 * 落在 [i+1,i+3] 里。用 mask 记"最近 3 个未变换的 E8/E9"，mask!=0 就放弃本次变换，
 * 于是未变换的 E8/E9 的判定字节永远不会被别人改写。
 * 写 d[i] 只会来自 [i-4,i-1] 处的变换，而那会把 i 跳过 → 判定点上 d[i] 永远是原值。
 *
 * 判定只依赖 d[i]、d[i+4]、mask，三者编解码完全一致，绝不依赖变换后的值。
 * 暴力验证：本地测试程序 bcjtest.c（未随仓库分发），3004 例（含 88MB 真实机器码）往返 0 失败。 */
static void bcj_apply(uint8_t*d,size_t n,int enc){
    if(n<5) return;
    size_t i=0;
    unsigned mask=0;                 /* bit k = 位置 i-1-k 是未变换的 E8/E9 */
    while(i+5<=n){
        if((d[i]&0xFE)==0xE8){
            uint8_t hi=d[i+4];
            if((hi==0x00||hi==0xFF) && mask==0){
                uint32_t lo=(uint32_t)d[i+1]|((uint32_t)d[i+2]<<8)|((uint32_t)d[i+3]<<16);
                /* 编码：相对偏移 + 自身地址 = 绝对目标，两处调用同一目标才逐字节相同。
                 * （写成减号会让压缩比全线变差 —— 同一个目标在不同位置反而变得不一样。） */
                lo = enc ? lo+(uint32_t)i : lo-(uint32_t)i;
                d[i+1]=(uint8_t)lo; d[i+2]=(uint8_t)(lo>>8); d[i+3]=(uint8_t)(lo>>16);
                i+=5; mask=0;
                continue;
            }
            mask=((mask<<1)|1u)&7u;
            i++;
            continue;
        }
        mask=(mask<<1)&7u;
        i++;
    }
}
static void bcj_encode(uint8_t*d,size_t n){ bcj_apply(d,n,1); }
static void bcj_decode(uint8_t*d,size_t n){ bcj_apply(d,n,0); }

typedef struct { uint8_t *raw,*cmp; uint8_t tag[ZFUSE_CRYPTO_TAG]; size_t rl,cl; int st,stored,filt,bwt; } Blk;
static Blk g_b[NBLK];
static int g_nslots=NBLK;                 /* 实际槽数：按块数与内存预算收敛 */
static int g_user_nt=1;                   /* 用户请求的线程数（签名阶段也受它限制） */
static int g_bwt_permits=0,g_bwt_inuse=0; /* BWT 试算并发许可；0 = 不限 */
static CONDITION_VARIABLE g_cv_bwt;
static CRITICAL_SECTION g_cs;
static CONDITION_VARIABLE g_cv_slot,g_cv_work,g_cw;
static long g_next=0,g_write_i=0,g_nblocks=0;
static volatile int g_abort=0;
static Root g_root;
/* g_level 已在 LZ 解析段前定义 */
static uint8_t*g_hdr=NULL; static uint32_t g_hdrlen=0;
static uint64_t*g_fstart=NULL;
static uint64_t g_total=0;
static int g_bwtlog=0;

/* 失败收敛到一处：置位并唤醒所有等待者 */
static void pack_fail(void){
    EnterCriticalSection(&g_cs);
    g_abort=1;
    WakeAllConditionVariable(&g_cv_slot);
    WakeAllConditionVariable(&g_cv_work);
    WakeAllConditionVariable(&g_cw);
    WakeAllConditionVariable(&g_cv_bwt);
    LeaveCriticalSection(&g_cs);
}

/* 每读取线程一个小的文件句柄缓存：跨块读同一文件时不再反复 CreateFile/Close */
#ifndef RHCACHE
#define RHCACHE 4
#endif
typedef struct { int idx[RHCACHE]; HANDLE h[RHCACHE]; int next; } RCache;
static void rcache_init(RCache*c){
    for(int i=0;i<RHCACHE;i++){ c->idx[i]=-1; c->h[i]=INVALID_HANDLE_VALUE; }
    c->next=0;
}
static void rcache_close(RCache*c){
    for(int i=0;i<RHCACHE;i++){ if(c->h[i]!=INVALID_HANDLE_VALUE){ CloseHandle(c->h[i]); c->h[i]=INVALID_HANDLE_VALUE; } c->idx[i]=-1; }
}
static HANDLE rcache_get(RCache*c,int i){
    for(int k=0;k<RHCACHE;k++) if(c->idx[k]==i) return c->h[k];
    wchar_t fp[PATHSZ];
    if(!root_join(&g_root,fp,PATHSZ,g_f.v[i])) return INVALID_HANDLE_VALUE;
    HANDLE h=CreateFileW(fp,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open: %ls\n",fp); return INVALID_HANDLE_VALUE; }
    int slot=-1;
    for(int k=0;k<RHCACHE;k++) if(c->h[k]==INVALID_HANDLE_VALUE){ slot=k; break; }
    if(slot<0){
        slot=c->next; c->next=(c->next+1)%RHCACHE;
        CloseHandle(c->h[slot]); c->h[slot]=INVALID_HANDLE_VALUE; c->idx[slot]=-1;
    }
    c->h[slot]=h; c->idx[slot]=i;
    return h;
}
static int read_range(RCache*c,int i,uint64_t inoff,uint8_t*dst,size_t want){
    HANDLE h=rcache_get(c,i);
    if(h==INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER li; li.QuadPart=(LONGLONG)inoff;
    if(!SetFilePointerEx(h,li,NULL,FILE_BEGIN)) return -1;
    size_t got=0;
    while(got<want){
        DWORD ask=(DWORD)((want-got>0x40000000u)?0x40000000u:(want-got)),r=0;
        if(!ReadFile(h,dst+got,ask,&r,NULL)||r==0) return -1;
        got+=r;
    }
    return 0;
}

/* 内存预算：物理内存的一半，夹在 256 MiB 到 8 GiB 之间 */
static size_t mem_budget_bytes(void){
    MEMORYSTATUSEX ms; ms.dwLength=sizeof(ms);
    if(!GlobalMemoryStatusEx(&ms) || ms.ullTotalPhys==0) return (size_t)8<<30;
    size_t half=(size_t)(ms.ullTotalPhys/2);
    if(half>((size_t)8<<30)) half=(size_t)8<<30;
    if(half<((size_t)256<<20)) half=(size_t)256<<20;
    return half;
}

static int find_file(uint64_t fo){
    int lo=0,hi=g_f.n;
    while(lo<hi){ int mid=lo+((hi-lo)>>1); if(g_fstart[mid+1]<=fo) lo=mid+1; else hi=mid; }
    return lo;
}

/* 这个块里机器码占比过半就套 BCJ。文件已经按内容类别聚过，块基本是同质的。 */
static unsigned char *g_fcode=NULL,*g_bfilt=NULL;
static int block_is_code(long k){
    uint64_t off=(uint64_t)k*g_bsz, end=off+g_bsz;
    uint64_t code=0,tot=0;
    if(off<g_hdrlen){
        uint64_t left=g_hdrlen-off;
        uint64_t take=left<(uint64_t)g_bsz?left:(uint64_t)g_bsz;
        tot+=take; off+=take;
    }
    if(off>=end||!g_fcode) return 0;
    uint64_t fo=off-g_hdrlen, fe=end-g_hdrlen;
    int i=find_file(fo);
    while(i<g_f.n && g_fstart[i]<fe){
        uint64_t a=g_fstart[i]>fo?g_fstart[i]:fo;
        uint64_t b=g_fstart[i+1]<fe?g_fstart[i+1]:fe;
        if(b>a){ tot+=b-a; if(g_fcode[i]) code+=b-a; }
        i++;
    }
    return tot && code*2>tot;
}

/* 第 k 块 = 数据流 [k*BSZ, (k+1)*BSZ) */
static int read_block(RCache*cache,long k,uint8_t*buf,size_t cap,size_t*outn){
    uint64_t off=(uint64_t)k*g_bsz;
    size_t used=0;
    if(off<g_hdrlen){
        uint64_t left=g_hdrlen-off;
        size_t take=(size_t)(left<cap?left:cap);
        memcpy(buf,g_hdr+off,take);
        used=take; off+=take;
    }
    if(used>=cap){ *outn=used; return 0; }
    uint64_t fo=off-g_hdrlen;
    int i=find_file(fo);
    while(used<cap && i<g_f.n){
        uint64_t avail=g_fstart[i+1]-fo;
        size_t room=cap-used;
        size_t want=(size_t)(avail<room?avail:room);
        if(want==0){ i++; fo=g_fstart[i]; continue; }
        if(read_range(cache,i,fo-g_fstart[i],buf+used,want)!=0) return -1;
        used+=want; fo+=want;
        if(fo>=g_fstart[i+1]) i++;
    }
    *outn=used;
    return 0;
}

static DWORD WINAPI reader(LPVOID p){
    (void)p;
    RCache cache; rcache_init(&cache);
    int stop=0;
    while(!stop){
        long idx;
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort||g_next>=g_nblocks){ LeaveCriticalSection(&g_cs); stop=1; break; }
            if(g_b[g_next%g_nslots].st==ST_EMPTY){ idx=g_next++; g_b[idx%g_nslots].st=ST_READ; break; }
            SleepConditionVariableCS(&g_cv_slot,&g_cs,20);
        }
        if(stop) break;
        LeaveCriticalSection(&g_cs);
#ifdef ZPROF
        int64_t pr0=ptk();
#endif
        size_t n=0;
        int rc=read_block(&cache,idx,g_b[idx%g_nslots].raw,g_bsz,&n);
#ifdef ZPROF
        PADD(g_tk_read,ptk()-pr0);
#endif
        EnterCriticalSection(&g_cs);
        Blk*b=&g_b[idx%g_nslots];
        if(rc!=0||n==0){
            g_abort=1; b->rl=0; b->cl=0; b->stored=1; b->st=ST_DONE;
            WakeAllConditionVariable(&g_cv_work); WakeAllConditionVariable(&g_cv_slot);
            WakeAllConditionVariable(&g_cw); WakeAllConditionVariable(&g_cv_bwt);
        } else {
            b->rl=n; b->st=ST_FILL;
            WakeConditionVariable(&g_cv_work);   /* 一次只唤醒一个压缩线程 */
        }
        LeaveCriticalSection(&g_cs);
    }
    rcache_close(&cache);
    return 0;
}

static DWORD WINAPI worker(LPVOID p){
    Matcher*m=(Matcher*)p;
    OptCtx*oc=NULL;
    uint8_t*bwtbuf=NULL;                 /* BWT 试算用的独立缓冲，输了不用重编 LZ77 */
    if(g_use_opt){
        oc=(OptCtx*)malloc(sizeof(OptCtx));
        if(!oc){ fprintf(stderr,"out of memory (OptCtx)\n"); pack_fail(); return 0; }
    }
    for(;;){
        long idx=-1;
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort){ LeaveCriticalSection(&g_cs); free(oc); free(bwtbuf); return 0; }
            for(long i=g_write_i;i<g_next;i++)
                if(g_b[i%g_nslots].st==ST_FILL){ idx=i; break; }
            if(idx>=0) break;
            if(g_write_i>=g_nblocks){ LeaveCriticalSection(&g_cs); free(oc); free(bwtbuf); return 0; }
            SleepConditionVariableCS(&g_cv_work,&g_cs,20);
        }
        Blk*b=&g_b[idx%g_nslots];
        b->st=ST_CLAIM;
        size_t rl=b->rl;
        int filt=g_bfilt?g_bfilt[idx]:0;
        LeaveCriticalSection(&g_cs);
        if(filt) bcj_encode(b->raw,rl);          /* 就地过滤，失败回落存原始数据时也一致 */

#ifdef ZPROF
        int64_t pc0=ptk();
#endif
        size_t cl;
        if(g_use_opt && oc) cl=encode_block_opt(m,oc,b->raw,rl,b->cmp,g_cmpcap);
        else if(g_use_rc)   cl=encode_block_rc(m,b->raw,rl,b->cmp,g_cmpcap);
        else                 cl=encode_block(m,b->raw,rl,b->cmp,g_cmpcap);
#ifdef ZPROF
        PADD(g_tk_comp,ptk()-pc0);
#endif
        int stored=0,bwt=0,bwt_tried=0;
        uint64_t bwt_saved=0;
        size_t bcl=0;
        const char *skipwhy="";
        /* BWT 块模式：L4/L5 且 LZ77 已有正收益、原长在 64 KiB..16 MiB 时试。
         * 可压缩比上限直接收紧到 cl-1：只有严格更小才收，编码器提前止损。 */
        if(g_use_bwt && cl>0 && cl<rl && rl>=65536 && rl<=(size_t)0x1000000){
            size_t bcap=g_bsz+g_bsz/8+4096;
            if(!bwtbuf) bwtbuf=(uint8_t*)malloc(bcap);
            if(bwtbuf){
                int permit=0;
                if(g_bwt_permits>0){
                    EnterCriticalSection(&g_cs);
                    while(g_bwt_inuse>=g_bwt_permits && !g_abort) SleepConditionVariableCS(&g_cv_bwt,&g_cs,20);
                    if(!g_abort){ g_bwt_inuse++; permit=1; }
                    LeaveCriticalSection(&g_cs);
                }
                if(!g_abort){
                    size_t lim=(cl>1)?(cl-1):0;
                    if(lim>bcap) lim=bcap;
                    if(lim>=28) bcl=zfuse_bwt_encode(b->raw,rl,bwtbuf,lim);
                    bwt_tried=1;
                }
                if(permit){ EnterCriticalSection(&g_cs); g_bwt_inuse--; WakeConditionVariable(&g_cv_bwt); LeaveCriticalSection(&g_cs); }
            } else skipwhy="nomem";
        } else if(g_use_bwt){
            skipwhy = (cl==0||cl>=rl) ? "lz-fallback" : (rl<65536 ? "small" : "too-big");
        } else skipwhy="level";
        if(getenv("ZBWTDBG") && bwt_tried)
            fprintf(stderr,"BLK rl=%zu lz=%zu lzratio=%.3f bwt=%zu bwtratio=%.3f %s\n",
                rl,cl,(double)rl/(double)cl,bcl,bcl?((double)rl/(double)bcl):0.0,
                (bcl>0&&bcl<cl)?"WIN":"-");
        if(g_bwtlog)
            fprintf(stderr,"BWTLOG blk=%ld rl=%zu lz=%zu bwt=%zu tried=%d win=%d skip=%s\n",
                    idx,rl,cl,bcl,bwt_tried,(bcl>0&&bcl<cl),skipwhy);
        if(bcl>0 && bcl<cl){
            memcpy(b->cmp,bwtbuf,bcl);
            bwt_saved=(uint64_t)(cl-bcl);
            cl=bcl; bwt=1;
        }
        if(cl==0||cl>=rl){ memcpy(b->cmp,b->raw,rl); cl=rl; stored=1; bwt=0; }

        /* 加密与认证就在压缩线程里做：各块并行、不拖慢主写线程；标签覆盖帧头与密文 */
        if(g_encrypt){
            uint8_t hd[8];
            put32(hd,(uint32_t)rl|(filt?0x80000000u:0u)|(bwt?0x40000000u:0u));
            put32(hd+4,(uint32_t)cl);
            zfuse_crypto_ctr(&g_pack_crypto,(uint32_t)idx,b->cmp,cl);
            zfuse_crypto_tag(&g_pack_crypto,(uint32_t)idx,hd,b->cmp,cl,b->tag);
        }

        EnterCriticalSection(&g_cs);
        g_bwt_tried+=bwt_tried; g_bwt_won+=bwt; g_bwt_saved+=bwt_saved;
        b->cl=cl; b->stored=stored; b->filt=filt; b->bwt=bwt; b->st=ST_DONE;
        WakeConditionVariable(&g_cw);
        LeaveCriticalSection(&g_cs);
    }
}

/* ---------- 相似度排序 ----------
 * 块独立 + 窗口 <= 块大小，跨文件重复离得远就等于白丢（实测这个 520MB 数据集上
 * 有 4.76% 的字节是距离超过 16MB 的精确重复，档位 3 的 4MB 窗口够不着 11.12%）。
 * 先按内容类别分组（机器码 / 字节码 / 文本 / 其他）保持块内统计同质，再在类别内
 * 按 CDC 块签名的重叠度做贪心链式排序，把重复内容拉进同一个窗口。
 * 顺序本来就写在归档头里，解码器不需要任何改动。 */
#define SIM_MINCHUNK 512
#define SIM_MAXCHUNK 65536
#define SIM_MAXMULT  64            /* 出现次数过多的块（模板内容）不参与打分 */
#define SIM_MAXCHUNK_PER_FILE 8192
#define SIM_HSZ (1u<<18)

typedef struct { uint64_t h; int cnt,dense,w; unsigned char used; } SimSlot;
static SimSlot *sim_tab=NULL;
static uint64_t sim_gear[256];

static void sim_gear_init(void){
    uint64_t s=0x1234567;
    for(int i=0;i<256;i++){ s=s*6364136223846793005ull+1442695040888963407ull; sim_gear[i]=s; }
}
static SimSlot* sim_find(uint64_t h){
    uint32_t i=(uint32_t)(h>>17)&(SIM_HSZ-1);
    for(int k=0;k<256;k++){ SimSlot*s=&sim_tab[i]; if(!s->used) return NULL; if(s->h==h) return s; i=(i+1)&(SIM_HSZ-1); }
    return NULL;
}
static SimSlot* sim_ins(uint64_t h){
    uint32_t i=(uint32_t)(h>>17)&(SIM_HSZ-1);
    for(int k=0;k<256;k++){
        SimSlot*s=&sim_tab[i];
        if(!s->used){ s->used=1; s->h=h; s->cnt=0; s->dense=-1; s->w=0; return s; }
        if(s->h==h) return s;
        i=(i+1)&(SIM_HSZ-1);
    }
    return NULL;
}
static int sim_u64cmp(const void*a,const void*b){
    uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
    return x<y?-1:(x>y?1:0);
}
static int sim_class(const wchar_t*path){
    const wchar_t*e=wcsrchr(path,L'.');
    if(!e||wcschr(e,L'\\')) return 3;
    static const wchar_t*code[]={L".dll",L".exe",L".pyd",L".so",L".o",L".obj",L".a",L".lib",L".dylib",NULL};
    static const wchar_t*bc[]={L".pyc",L".pyo",NULL};
    static const wchar_t*txt[]={L".py",L".pyi",L".html",L".htm",L".js",L".txt",L".c",L".h",
                                L".cc",L".cpp",L".md",L".json",L".css",L".rst",L".cfg",L".toml",L".ini",NULL};
    for(int i=0;code[i];i++) if(!_wcsicmp(e,code[i])) return 0;
    for(int i=0;bc[i];i++)   if(!_wcsicmp(e,bc[i]))   return 1;
    for(int i=0;txt[i];i++)  if(!_wcsicmp(e,txt[i]))  return 2;
    return 3;
}

typedef struct { int lo,hi; uint64_t *hash; size_t n,cap,taken; int *cnt; int oom; } SigJob;

static int sig_push(SigJob*j,uint64_t h){
    if(j->n==j->cap){
        if(j->cap>((size_t)1<<28)){ j->oom=1; return 0; }
        size_t nc=j->cap?j->cap*2:4096;
        uint64_t*nh=(uint64_t*)realloc(j->hash,sizeof(uint64_t)*nc);
        if(!nh){ j->oom=1; return 0; }
        j->hash=nh; j->cap=nc;
    }
    j->hash[j->n++]=h;
    return 1;
}

static DWORD WINAPI sig_worker(LPVOID p){
    SigJob*j=(SigJob*)p;
    wchar_t fp[PATHSZ];
    uint8_t rd[1<<16];
    uint8_t cbuf[SIM_MAXCHUNK];
    for(int i=j->lo;i<j->hi;i++){
        j->cnt[i-j->lo]=0;
        if(g_f.sz[i]<SIM_MINCHUNK) continue;
        if(!root_join(&g_root,fp,PATHSZ,g_f.v[i])){ j->oom=1; return 0; }
        HANDLE h=CreateFileW(fp,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
        if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open: %ls\n",fp); j->oom=1; return 0; }
        size_t start=j->n, clen=0; uint64_t hs=0;
        int stop=0;
        while(!stop){
            DWORD got=0;
            if(!ReadFile(h,rd,sizeof rd,&got,NULL)){ CloseHandle(h); fprintf(stderr,"read fail while hashing\n"); j->oom=1; return 0; }
            if(got==0) break;
            for(DWORD q=0;q<got;q++){
                cbuf[clen++]=rd[q]; hs=(hs<<1)+sim_gear[rd[q]];
                if((clen>=SIM_MINCHUNK && ((hs>>40)&0xFFF)==0) || clen>=SIM_MAXCHUNK){
                    uint64_t ch=1469598103934665603ull;
                    for(size_t k=0;k<clen;k++){ ch^=cbuf[k]; ch*=1099511628211ull; }
                    if(!sig_push(j,ch)){ CloseHandle(h); return 0; }
                    clen=0; hs=0;
                }
            }
            if(j->n-start>=(size_t)SIM_MAXCHUNK_PER_FILE) stop=1;
        }
        CloseHandle(h);
        if(clen){
            uint64_t ch=1469598103934665603ull;
            for(size_t k=0;k<clen;k++){ ch^=cbuf[k]; ch*=1099511628211ull; }
            if(!sig_push(j,ch)) return 0;
        }
        size_t cnt=j->n-start;
        if(cnt>1){                     /* 文件内去重，避免同一块重复计分 */
            qsort(j->hash+start,cnt,sizeof(uint64_t),sim_u64cmp);
            size_t w=1;
            for(size_t k=1;k<cnt;k++) if(j->hash[start+k]!=j->hash[start+w-1]) j->hash[start+w++]=j->hash[start+k];
            j->n=start+w; cnt=w;
        }
        j->cnt[i-j->lo]=(int)cnt;
    }
    return 0;
}

/* 类别内选最高分的索引二叉堆：原位更新，避免每步线性扫描的 O(m^2)。
 * 同分时按“当前活动数组位置”排序，等价于旧版线性扫描的稳定选择顺序（保持归档可比）。 */
typedef struct { int *heap,*pos,*score,*act,*apos; int n; } ScoreHeap;
static int sh_better(const ScoreHeap*h,int a,int b){
    if(h->score[a]!=h->score[b]) return h->score[a]>h->score[b];
    return h->apos[a]<h->apos[b];
}
static void sh_swap(ScoreHeap*h,int i,int k){
    int a=h->heap[i],b=h->heap[k];
    h->heap[i]=b; h->heap[k]=a;
    h->pos[b]=i; h->pos[a]=k;
}
static void sh_up(ScoreHeap*h,int p){
    while(p>0){
        int par=(p-1)>>1;
        if(!sh_better(h,h->heap[p],h->heap[par])) break;
        sh_swap(h,p,par); p=par;
    }
}
static void sh_down(ScoreHeap*h,int p){
    for(;;){
        int l=2*p+1; if(l>=h->n) break;
        int r=l+1,best=l;
        if(r<h->n && sh_better(h,h->heap[r],h->heap[l])) best=r;
        if(!sh_better(h,h->heap[best],h->heap[p])) break;
        sh_swap(h,best,p); p=best;
    }
}
static void sh_update(ScoreHeap*h,int f){
    int p=h->pos[f]; if(p<0) return;
    if(p>0 && sh_better(h,h->heap[p],h->heap[(p-1)>>1])) sh_up(h,p);
    else sh_down(h,p);
}
static void sh_remove(ScoreHeap*h,int f){
    int p=h->pos[f]; if(p<0) return;
    h->n--;
    h->pos[f]=-1;
    if(p<h->n){
        int moved=h->heap[h->n];
        h->heap[p]=moved; h->pos[moved]=p;
        if(p>0 && sh_better(h,moved,h->heap[(p-1)>>1])) sh_up(h,p);
        else sh_down(h,p);
    }
}

static int order_files(void){
    sort_files_by_ext();
    int n=g_f.n;
    if(g_level<3||n<2) return 0;          /* 小窗口下相似度排序没有意义 */
    sim_gear_init();

    /* 1. 并行签名：线程数受用户线程上限约束（上限 MAXTHR），每线程至少 1 个文件 */
    int nt=g_user_nt;
    if(nt<1) nt=1;
    if(nt>MAXTHR) nt=MAXTHR;
    if(nt>n) nt=n;
    int per=(n+nt-1)/nt;
    SigJob*jobs=(SigJob*)calloc((size_t)nt,sizeof(SigJob));
    HANDLE*th=(HANDLE*)calloc((size_t)nt,sizeof(HANDLE));
    if(!jobs||!th){ free(jobs); free(th); return -1; }
    int fail=0;
    for(int k=0;k<nt;k++){
        jobs[k].lo=k*per; jobs[k].hi=(k+1)*per; if(jobs[k].hi>n) jobs[k].hi=n;
        if(jobs[k].lo>=n) jobs[k].hi=jobs[k].lo;
        jobs[k].cnt=(int*)calloc((size_t)(jobs[k].hi-jobs[k].lo+1),sizeof(int));
        if(!jobs[k].cnt){ fail=1; break; }
    }
    if(!fail){
        for(int k=0;k<nt;k++){
            th[k]=CreateThread(NULL,0,sig_worker,&jobs[k],0,NULL);
            if(!th[k]){ fail=1; break; }
        }
    }
    for(int k=0;k<nt;k++) if(th[k]) WaitForSingleObject(th[k],INFINITE);
    for(int k=0;k<nt;k++) if(th[k]) CloseHandle(th[k]);
    for(int k=0;k<nt;k++) if(jobs[k].oom) fail=1;
    if(fail){
        for(int k=0;k<nt;k++){ free(jobs[k].hash); free(jobs[k].cnt); }
        free(jobs); free(th);
        return -1;
    }

    /* 2. 合并成扁平数组 */
    int*off=(int*)malloc(sizeof(int)*(size_t)(n+1));
    size_t tot=0; for(int k=0;k<nt;k++) tot+=jobs[k].n;
    uint64_t*all=(uint64_t*)malloc(sizeof(uint64_t)*(tot?tot:1));
    int *cls=NULL,*order=NULL,*score=NULL,*act=NULL,*qf=NULL,*heap=NULL,*hpos=NULL,*apos=NULL;
    unsigned char *placed=NULL;
    int *rs=NULL,*rf=NULL,*fill=NULL;
    uint64_t*qo=NULL;
    SimSlot*stab=NULL;
    if(!off||!all){ fail=1; goto cleanup; }
    off[0]=0; { size_t p=0;
        for(int i=0;i<n;i++){
            int k=i/per; if(k>=nt) k=nt-1;
            int c=jobs[k].cnt[i-jobs[k].lo];
            if(c>0){ memcpy(all+p,jobs[k].hash+jobs[k].taken,sizeof(uint64_t)*(size_t)c);
                     jobs[k].taken+=(size_t)c; p+=(size_t)c; }
            off[i+1]=(int)p;
        } }
    for(int k=0;k<nt;k++){ free(jobs[k].hash); free(jobs[k].cnt); }
    free(jobs); free(th); jobs=NULL; th=NULL;

    /* 3. 倒排索引（只保留出现 2~SIM_MAXMULT 次的块） */
    stab=(SimSlot*)calloc(SIM_HSZ,sizeof(SimSlot));
    if(!stab){ fail=1; goto cleanup; }
    sim_tab=stab;
    for(size_t k=0;k<tot;k++){ SimSlot*s=sim_ins(all[k]); if(s) s->cnt++; }
    int nq=0; size_t nref=0;
    for(uint32_t i=0;i<SIM_HSZ;i++){
        SimSlot*s=&sim_tab[i]; if(!s->used) continue;
        if(s->cnt>=2&&s->cnt<=SIM_MAXMULT){ s->dense=nq++; nref+=(size_t)s->cnt; } else s->dense=-1;
    }
    rs=(int*)malloc(sizeof(int)*(size_t)(nq+1));
    rf=(int*)malloc(sizeof(int)*(nref?nref:1));
    fill=(int*)calloc((size_t)(nq?nq:1),sizeof(int));
    if(!rs||!rf||!fill){ fail=1; goto cleanup; }
    { int p=0; for(uint32_t i=0;i<SIM_HSZ;i++){ SimSlot*s=&sim_tab[i]; if(!s->used||s->dense<0) continue;
        rs[s->dense]=p; p+=s->cnt; } rs[nq]=p; }
    for(int i=0;i<n;i++) for(int k=off[i];k<off[i+1];k++){
        SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
        rf[rs[s->dense]+fill[s->dense]++]=i;
    }
    free(fill); fill=NULL;

    /* 4. 数组 */
    cls=(int*)malloc(sizeof(int)*(size_t)n);
    order=(int*)malloc(sizeof(int)*(size_t)n);
    score=(int*)calloc((size_t)n,sizeof(int));
    placed=(unsigned char*)calloc((size_t)n,1);
    act=(int*)malloc(sizeof(int)*(size_t)n);
    qf=(int*)malloc(sizeof(int)*(size_t)n);
    qo=(uint64_t*)malloc(sizeof(uint64_t)*(size_t)n);
    heap=(int*)malloc(sizeof(int)*(size_t)n);
    hpos=(int*)malloc(sizeof(int)*(size_t)n);
    apos=(int*)malloc(sizeof(int)*(size_t)n);
    if(!cls||!order||!score||!placed||!act||!qf||!qo||!heap||!hpos||!apos){ fail=1; goto cleanup; }
    for(int i=0;i<n;i++){ cls[i]=sim_class(g_f.v[i]); hpos[i]=-1; apos[i]=-1; }

    /* 5. 类别内贪心链：索引堆选最高分，避免线性选优的 O(m^2) */
    uint64_t win=g_winsz; if(win<(4u<<20)) win=(4u<<20);
    int norder=0;
    ScoreHeap sh;
    sh.heap=heap; sh.pos=hpos; sh.score=score; sh.act=act; sh.apos=apos;
    for(int c=0;c<4;c++){
        for(int i=0;i<n;i++) if(cls[i]==c && !placed[i]) score[i]=0;   /* 清掉上一类别残留的分数 */
        int nact=0;
        for(int i=0;i<n;i++){
            if(cls[i]==c && !placed[i]){
                act[nact]=i; apos[i]=nact; heap[nact]=i; hpos[i]=nact; nact++;
            }
        }
        sh.n=nact;
        for(int p=sh.n/2-1;p>=0;p--) sh_down(&sh,p);
        int qh=0,qt=0; uint64_t stream=0;
        while(nact>0){
            if(sh.n<=0) break;
            int f=sh.heap[0];
            int bi=apos[f];
            int last=act[nact-1];
            sh_remove(&sh,f);
            nact--;
            if(bi!=nact){ act[bi]=last; apos[last]=bi; if(hpos[last]>=0) sh_update(&sh,last); }
            if(placed[f]) continue;
            placed[f]=1; order[norder++]=f;
            while(qh<qt && stream-qo[qh]>win){          /* 滑出窗口 */
                int g=qf[qh++];
                for(int k=off[g];k<off[g+1];k++){
                    SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
                    if(--s->w==0){ int d=s->dense;
                        for(int r=rs[d];r<rs[d+1];r++){ int h2=rf[r];
                            if(!placed[h2] && cls[h2]==c){ score[h2]--; sh_update(&sh,h2); } } }
                }
            }
            for(int k=off[f];k<off[f+1];k++){             /* 进入窗口 */
                SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
                if(s->w++==0){ int d=s->dense;
                    for(int r=rs[d];r<rs[d+1];r++){ int h2=rf[r];
                        if(!placed[h2] && cls[h2]==c){ score[h2]++; sh_update(&sh,h2); } } }
            }
            qf[qt]=f; qo[qt]=stream; qt++;
            stream+=g_f.sz[f];
        }
        /* 类别结束：清空本类窗口里计数过的签名，避免污染下一类别 */
        for(int k=0;k<qt;k++){
            int g=qf[k];
            for(int t=off[g];t<off[g+1];t++){
                SimSlot*s=sim_find(all[t]); if(!s||s->dense<0) continue;
                s->w=0;
            }
        }
    }
    for(int i=0;i<n;i++) if(!placed[i]) order[norder++]=i;

    /* 6. 应用新顺序 */
    {
        wchar_t**nv=(wchar_t**)malloc(sizeof(wchar_t*)*(size_t)n);
        uint64_t*nsz=(uint64_t*)malloc(sizeof(uint64_t)*(size_t)n);
        if(!nv||!nsz){ free(nv); free(nsz); fail=1; goto cleanup; }
        for(int i=0;i<n;i++){ nv[i]=g_f.v[order[i]]; nsz[i]=g_f.sz[order[i]]; }
        free(g_f.v); free(g_f.sz); g_f.v=nv; g_f.sz=nsz;
    }
cleanup:
    free(cls);free(order);free(score);free(placed);free(act);free(qf);free(qo);free(heap);free(hpos);free(apos);
    free(rs);free(rf);free(fill);free(off);free(all);
    if(stab){ free(stab); sim_tab=NULL; }
    if(jobs){ for(int k=0;k<nt;k++){ free(jobs[k].hash); free(jobs[k].cnt); } free(jobs); }
    free(th);
    return fail ? -1 : 0;
}

static int run_pack(const wchar_t*wsrc,const wchar_t*wout,int nt,
                    const uint8_t*pw,size_t pwlen,uint32_t kdf_iters,int force){
    double t0=qnow();
    bp_init();   /* 位价格表必须在线程启动前建好 */
    if(nt<1) nt=1;
    if(nt>MAXTHR) nt=MAXTHR;
    int req_nt=nt;                    /* 用户请求的线程数（摘要里与实际上限一起报告） */
    g_user_nt=nt;
    g_bwtlog=getenv("ZFUSE_BWT_LOG")?1:0;
    g_rep_mismatch=0;
    g_encrypt=0;
    memset(&g_pack_crypto,0,sizeof(g_pack_crypto));
    DWORD at=GetFileAttributesW(wsrc);
    if(at==INVALID_FILE_ATTRIBUTES){ fprintf(stderr,"path not found\n"); return 1; }
    int src_is_dir=(at & FILE_ATTRIBUTE_DIRECTORY)?1:0;
    if(src_is_dir && (at & FILE_ATTRIBUTE_REPARSE_POINT)){ fprintf(stderr,"unsupported reparse point: source root\n"); return 1; }

    /* 输出预检：不得覆盖源本身或写进源目录；已存在的目标必须先有 -y */
    if(output_conflicts_with_source(wsrc,wout,src_is_dir)){
        fprintf(stderr,"output path conflicts with source (same file or inside source folder)\n");
        return 1;
    }
    Root oroot;
    if(!root_set(&oroot,wout)){ fprintf(stderr,"bad output path\n"); return 1; }
    {
        DWORD oat=GetFileAttributesW(oroot.p);
        if(oat!=INVALID_FILE_ATTRIBUTES){
            if(oat & FILE_ATTRIBUTE_DIRECTORY){ fprintf(stderr,"output path is a directory\n"); return 1; }
            if(!force){ fprintf(stderr,"output exists (use -y to overwrite)\n"); return 1; }
        }
    }
    Root troot;
    if(!make_temp_root(&oroot,&troot,NULL)){ fprintf(stderr,"bad output path\n"); return 1; }

    if(pwlen>0){
        if(zfuse_crypto_seal_header((const uint8_t*)"ZPK3",pw,pwlen,kdf_iters,g_pack_hdr,&g_pack_crypto)!=0){
            fprintf(stderr,"encryption setup failed\n");
            return 1;
        }
        g_encrypt=1;
    }
    if(src_is_dir){
        if(!root_set(&g_root,wsrc)){ fprintf(stderr,"bad path\n"); return 1; }
        PB pb; pb.p=(wchar_t*)malloc(PATHSZ*sizeof(wchar_t)); pb.cap=PATHSZ;
        if(!pb.p){ fprintf(stderr,"out of memory\n"); return 1; }
        memcpy(pb.p,g_root.p,(g_root.len+1)*sizeof(wchar_t));
        pb.len=g_root.len;
        int sr=scan_dir(&pb,g_root.len+1,&g_f,&g_d,0);
        free(pb.p);
        if(sr!=0){ wl_free(&g_f); wl_free(&g_d); return 1; }
    } else {
        wchar_t parent[PATHSZ];
        size_t l=wcslen(wsrc);
        if(l>=PATHSZ){ fprintf(stderr,"path too long\n"); return 1; }
        memcpy(parent,wsrc,(l+1)*sizeof(wchar_t));
        wchar_t*sl=wcsrchr(parent,L'\\');
        const wchar_t*bn=wcsrchr(wsrc,L'\\');
        bn=bn?bn+1:wsrc;
        if(sl) *sl=0; else wcscpy(parent,L".");
        if(!root_set(&g_root,parent)){ fprintf(stderr,"bad path\n"); return 1; }
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if(!GetFileAttributesExW(wsrc,GetFileExInfoStandard,&fa)){ fprintf(stderr,"cannot read file attributes\n"); return 1; }
        if(fa.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT){ fprintf(stderr,"unsupported reparse point: %ls\n",wsrc); return 1; }
        uint64_t sz=((uint64_t)fa.nFileSizeHigh<<32)|fa.nFileSizeLow;
        wl_add(&g_f,bn,sz);
    }
    if(order_files()!=0){ fprintf(stderr,"out of memory while ordering files\n"); wl_free(&g_f); wl_free(&g_d); return 1; }
    double ts=qnow()-t0;

    uint64_t datatot=0;
    for(int i=0;i<g_f.n;i++) datatot+=g_f.sz[i];
    g_hdr=build_header(&g_hdrlen);
    if(!g_hdr){ fprintf(stderr,"header too large\n"); return 1; }
    g_fstart=(uint64_t*)malloc(sizeof(uint64_t)*((size_t)g_f.n+1));
    if(!g_fstart){ fprintf(stderr,"out of memory\n"); return 1; }
    g_fstart[0]=0;
    for(int i=0;i<g_f.n;i++) g_fstart[i+1]=g_fstart[i]+g_f.sz[i];
    g_total=g_hdrlen+datatot;
    g_nblocks=(long)((g_total+g_bsz-1)/g_bsz);
    if(g_nblocks<1) g_nblocks=1;

    /* 并发、槽位按实际块数和内存预算收敛：小任务不再按满额申请 */
    long K=g_nblocks;
    int eff_nt=(nt>(int)K)?(int)K:nt; if(eff_nt<1) eff_nt=1;
    int slots=eff_nt+2; if(slots>NBLK) slots=NBLK; if(slots>K) slots=(int)K; if(slots<1) slots=1;
    size_t slot_per=(size_t)g_bsz+g_cmpcap;
    size_t thr_per=(size_t)g_hsize*4 + (g_use_bt4? g_winsz*8 : g_winsz*4) + 16384*sizeof(Seq)
                   + (g_use_opt? sizeof(OptCtx) : 0) + (g_use_bwt? ((size_t)g_bsz+g_bsz/8+4096) : 0);
    size_t budget=mem_budget_bytes();
    size_t need=0;
    for(;;){
        need=(size_t)slots*slot_per + (size_t)eff_nt*thr_per;
        if(need<=budget) break;
        if(slots>eff_nt && slots>2){ slots--; continue; }
        if(eff_nt>1){ eff_nt--; if(slots>eff_nt+2) slots=eff_nt+2; continue; }
        break;
    }
    g_nslots=slots; g_bwt_permits=0; g_bwt_inuse=0;
    if(g_use_bwt){
        size_t bwt_per=(size_t)g_bsz*10 + (2u<<20);
        size_t remain=budget>need? budget-need : 0;
        int permits=(int)(remain/bwt_per);
        if(permits<1) permits=1;
        if(permits>=eff_nt) permits=0;          /* 预算足够：不限 BWT 并发 */
        g_bwt_permits=permits;
    }
    int bwt_workers=g_use_bwt? (g_bwt_permits? g_bwt_permits : eff_nt) : 0;
    size_t est_peak=need + (size_t)bwt_workers*((size_t)g_bsz*10 + (2u<<20));
    nt=eff_nt;

    g_fcode=(unsigned char*)malloc((size_t)(g_f.n?g_f.n:1));
    g_bfilt=(unsigned char*)malloc((size_t)(g_nblocks>0?g_nblocks:1));
    if(!g_fcode||!g_bfilt){ fprintf(stderr,"out of memory\n"); return 1; }
    for(int i=0;i<g_f.n;i++) g_fcode[i]=(unsigned char)(sim_class(g_f.v[i])==0);
    for(long k=0;k<g_nblocks;k++) g_bfilt[k]=(unsigned char)block_is_code(k);

    int rthr=(nt>=8)?RDTHR:((nt>=2)?2:1);
    if(rthr>16) rthr=16;
    if(rthr>g_nslots) rthr=g_nslots;
    if(rthr<1) rthr=1;

    for(int i=0;i<g_nslots;i++){
        g_b[i].raw=(uint8_t*)malloc(g_bsz);
        g_b[i].cmp=(uint8_t*)malloc(g_cmpcap);
        g_b[i].st=ST_EMPTY; g_b[i].rl=g_b[i].cl=0; g_b[i].stored=0;
        if(!g_b[i].raw||!g_b[i].cmp){ fprintf(stderr,"out of memory\n"); return 1; }
    }
    Matcher*ms=(Matcher*)calloc((size_t)nt,sizeof(Matcher));
    HANDLE*hw=(HANDLE*)calloc((size_t)nt,sizeof(HANDLE));
    HANDLE*hr=(HANDLE*)calloc((size_t)rthr,sizeof(HANDLE));
    if(!ms||!hw||!hr){ fprintf(stderr,"out of memory\n"); return 1; }
    for(int k=0;k<nt;k++)
        if(!matcher_init(&ms[k])){ fprintf(stderr,"out of memory\n"); return 1; }

    /* 全部写到同目录临时文件；完整写完才改名提交，失败/中断不碰已有目标 */
    HANDLE hout=CreateFileW(troot.p,GENERIC_WRITE,0,NULL,CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(hout==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot create output\n"); return 1; }
    if(g_encrypt){
        DWORD w=0;
        if(!WriteFile(hout,g_pack_hdr,ZFUSE_CRYPTO_HDR,&w,NULL)||w!=ZFUSE_CRYPTO_HDR){
            CloseHandle(hout); DeleteFileW(troot.p);
            fprintf(stderr,"cannot write output\n");
            return 1;
        }
    }

    InitializeCriticalSection(&g_cs);
    InitializeConditionVariable(&g_cv_slot); InitializeConditionVariable(&g_cv_work);
    InitializeConditionVariable(&g_cw); InitializeConditionVariable(&g_cv_bwt);
    g_next=0; g_write_i=0; g_abort=0;

    int spawn_err=0;
    for(int k=0;k<rthr;k++){
        hr[k]=CreateThread(NULL,0,reader,NULL,0,NULL);
        if(!hr[k]){ spawn_err=1; break; }
    }
    if(!spawn_err){
        for(int k=0;k<nt;k++){
            hw[k]=CreateThread(NULL,0,worker,&ms[k],0,NULL);
            if(!hw[k]){ spawn_err=1; break; }
        }
    }
    if(spawn_err) pack_fail();

    uint64_t outb=g_encrypt?ZFUSE_CRYPTO_HDR:0,done_raw=0; long blocks=0,stored=0;
    double last_prog=qnow();
    for(;;){
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort) break;
            if(g_write_i<g_nblocks && g_b[g_write_i%g_nslots].st==ST_DONE) break;
            if(g_write_i>=g_nblocks) break;
            SleepConditionVariableCS(&g_cw,&g_cs,20);
        }
        if(g_abort||g_write_i>=g_nblocks){ LeaveCriticalSection(&g_cs); break; }
        Blk*b=&g_b[g_write_i%g_nslots];
        b->st=ST_WRITE;
        uint32_t rl=(uint32_t)b->rl,cl=(uint32_t)b->cl;
        uint8_t*cp=b->cmp; int st=b->stored,fl=b->filt,bw=b->bwt;
        LeaveCriticalSection(&g_cs);

        /* rl 的最高位借作"本块套过 BCJ"标志，bit30 借作"本块是 BWT 块"标志；
         * 块最大 16MB = 2^24，这两位都用不到 */
        uint8_t hd[8]; put32(hd,rl|(fl?0x80000000u:0u)|(bw?0x40000000u:0u)); put32(hd+4,cl);
        DWORD w=0;
#ifdef ZPROF
        int64_t pw0=ptk();
#endif
        if(!WriteFile(hout,hd,8,&w,NULL)||w!=8) g_abort=1;
        if(!g_abort && (!WriteFile(hout,cp,cl,&w,NULL)||w!=cl)) g_abort=1;
        if(!g_abort && g_encrypt && (!WriteFile(hout,b->tag,ZFUSE_CRYPTO_TAG,&w,NULL)||w!=ZFUSE_CRYPTO_TAG)) g_abort=1;
#ifdef ZPROF
        PADD(g_tk_write,ptk()-pw0);
#endif
        outb+=8+(uint64_t)cl+(g_encrypt?ZFUSE_CRYPTO_TAG:0); blocks++; done_raw+=rl; if(st) stored++;

        {
            double tnow=qnow();
            if((blocks&3)==0 || tnow-last_prog>=0.2){
                if(g_json)
                    printf("{\"v\":1,\"event\":\"progress\",\"op\":\"compress\",\"stage\":\"compress\",\"done_bytes\":%llu,\"total_bytes\":%llu}\n",
                           (unsigned long long)done_raw,(unsigned long long)g_total);
                else
                    printf("PROG %llu %llu\n",(unsigned long long)done_raw,(unsigned long long)g_total);
                fflush(stdout);
                last_prog=tnow;
            }
        }
        EnterCriticalSection(&g_cs);
        b->st=ST_EMPTY; g_write_i++;
        WakeConditionVariable(&g_cv_slot);
        LeaveCriticalSection(&g_cs);
    }

    for(int k=0;k<rthr;k++) if(hr[k]) WaitForSingleObject(hr[k],INFINITE);
    for(int k=0;k<nt;k++) if(hw[k]) WaitForSingleObject(hw[k],INFINITE);
    for(int k=0;k<rthr;k++) if(hr[k]) CloseHandle(hr[k]);
    for(int k=0;k<nt;k++) if(hw[k]){ CloseHandle(hw[k]); matcher_free(&ms[k]); }
    if(!CloseHandle(hout)) g_abort=1;
    DeleteCriticalSection(&g_cs);

    int rc=0;
    if(spawn_err){
        DeleteFileW(troot.p);
        fprintf(stderr,"cannot create worker threads; partial output removed\n");
        rc=1;
    } else if(g_abort){
        DeleteFileW(troot.p);
        fprintf(stderr,"aborted: read/write error, partial output removed\n");
        rc=1;
    } else if(!MoveFileExW(troot.p,oroot.p,force?MOVEFILE_REPLACE_EXISTING:0)){
        fprintf(stderr,"cannot commit output (error %lu); existing file left untouched\n",(unsigned long)GetLastError());
        DeleteFileW(troot.p);
        rc=1;
    }
    free(ms); free(hw); free(hr); free(g_fstart); free(g_hdr);
    for(int i=0;i<g_nslots;i++){ free(g_b[i].raw); free(g_b[i].cmp); }
    int nf=g_f.n,nd=g_d.n;
    wl_free(&g_f); wl_free(&g_d);

    double dt=qnow()-t0;
    if(g_json){
        if(rc==0)
            printf("{\"v\":1,\"event\":\"finish\",\"op\":\"compress\",\"status\":\"ok\",\"files\":%d,\"dirs\":%d,\"bytes_in\":%llu,\"bytes_out\":%llu,\"time_s\":%.3f,\"threads\":%d,\"slots\":%d}\n",
                   nf,nd,(unsigned long long)datatot,(unsigned long long)outb,dt,nt,g_nslots);
        else
            printf("{\"v\":1,\"event\":\"finish\",\"op\":\"compress\",\"status\":\"error\"}\n");
        fflush(stdout);
    } else if(rc==0){
        printf("files=%d dirs=%d threads=%d (requested %d) readers=%d slots=%d blocks=%ld stored=%ld\n",nf,nd,nt,req_nt,rthr,g_nslots,blocks,stored);
        printf("mem : estimated peak %zu MiB, bwt workers %d, budget %zu MiB\n",est_peak>>20,bwt_workers,budget>>20);
        if(getenv("ZFUSE_REP_LOG")) fprintf(stderr,"rep : state mismatches fixed %ld\n",(long)g_rep_mismatch);
        printf("in  : %llu bytes\n",(unsigned long long)datatot);
        printf("out : %llu bytes\n",(unsigned long long)outb);
        printf("ratio: %.4fx\n",outb?(double)datatot/outb:0);
        printf("time: %.2f s  (scan %.2f s)\n",dt,ts);
        /* 用 ASCII：regress.py 用默认编码（GBK）读 stderr，中文会把它炸掉 */
        if(g_use_bwt) fprintf(stderr,"bwt : tried %ld blocks, won %ld, saved %llu bytes\n",
                              g_bwt_tried,g_bwt_won,(unsigned long long)g_bwt_saved);
        if(g_encrypt) printf("encrypt: ZPK3 AES-256-CTR + HMAC-SHA256 (PBKDF2 %u rounds)\n",(unsigned)g_pack_crypto.iters);
        printf("speed: %.0f MB/s\n",dt>0?datatot/dt/1048576.0:0);
#ifdef ZPROF
        printf("prof: 读合计 %.2fs/%d线程；压缩合计 %.2fs/%d线程（解析 %.2fs 建表 %.2fs 写位流 %.2fs）；写合计 %.2fs；扫描 %.2fs\n",
               (double)g_tk_read/qpc_freq,rthr,(double)g_tk_comp/qpc_freq,nt,
               (double)g_tk_parse/qpc_freq,(double)g_tk_tab/qpc_freq,(double)g_tk_emit/qpc_freq,
               (double)g_tk_write/qpc_freq,ts);
#endif
    }
    if(g_encrypt) zfuse_crypto_wipe(&g_pack_crypto);
    return rc;
}

/* ================= 解压（并行块流水线） =================
 * 读线程：按帧读入载荷（加密归档连 32 字节标签一起读）→
 * 解码线程：验签、CTR 解密、解压、BCJ 还原，各块并行 →
 * 主线程：按帧号顺序解析头部 / 写盘。
 * 内存按帧计费（ublk_charge），在途总量超过预算时读线程等待，避免大块归档吃爆内存。
 */
typedef struct {
    HANDLE hf; int cur,nf; uint64_t left,total;
    wchar_t **names; uint64_t *sizes;
    const Root *root;
    int dry;                     /* test/list 模式：只校验边界与总量，不落盘 */
} Sink;

static int sink_write(Sink*s,const uint8_t*p,size_t n){
    if(s->dry){
        while(n>0){
            if(s->left==0){ s->cur++; if(s->cur>=s->nf) return -1; s->left=s->sizes[s->cur]; continue; }
            size_t take=(size_t)((s->left<n)?s->left:n);
            s->total+=take; s->left-=take; n-=take;
        }
        return 0;
    }
    while(n>0){
        if(s->left==0){
            if(s->hf!=INVALID_HANDLE_VALUE){ CloseHandle(s->hf); s->hf=INVALID_HANDLE_VALUE; }
            s->cur++;
            if(s->cur>=s->nf) return -1;
            s->left=s->sizes[s->cur];
            wchar_t fp[PATHSZ];
            if(!root_join(s->root,fp,PATHSZ,s->names[s->cur])) return -1;
            s->hf=CreateFileW(fp,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
            if(s->hf==INVALID_HANDLE_VALUE) return -1;
            continue;
        }
        size_t take=(size_t)((s->left<n)?s->left:n);
        DWORD w=0;
        if(!WriteFile(s->hf,p,(DWORD)take,&w,NULL)||w!=take) return -1;
        s->total+=w; s->left-=w; p+=take; n-=take;
    }
    return 0;
}

static int sink_finish(Sink*s){
    while(s->left==0 && s->cur+1<s->nf){
        s->cur++;
        s->left=s->sizes[s->cur];
        if(s->left) return -1;              /* 归档被截断 */
        if(!s->dry){
            wchar_t fp[PATHSZ];
            if(!root_join(s->root,fp,PATHSZ,s->names[s->cur])) return -1;
            HANDLE h=CreateFileW(fp,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
            if(h==INVALID_HANDLE_VALUE) return -1;
            CloseHandle(h);
        }
    }
    return (s->left==0 && s->cur==s->nf-1)?0:-1;
}

/* 归档里的相对路径必须是干净的：
 * 拒绝绝对路径、盘符/冒号（含 NTFS 数据流）、"." / ".." 组件、空组件、NUL、
 * Windows 非法字符 <>:"|?* 与控制字符、保留设备名（CON/PRN/AUX/NUL/COM1-9/LPT1-9）、
 * 以点或空格结尾的组件（歧义尾缀）。编码侧不会产出这些，这里只防恶意归档。 */
static int comp_is_reserved(const uint8_t *s, uint32_t n){
    static const char *dev[]={"con","prn","aux","nul","com1","com2","com3","com4","com5",
                              "com6","com7","com8","com9","lpt1","lpt2","lpt3","lpt4",
                              "lpt5","lpt6","lpt7","lpt8","lpt9",NULL};
    uint32_t bl=0;
    while(bl<n && s[bl]!='.') bl++;
    if(bl<3 || bl>4) return 0;
    for(int d=0;dev[d];d++){
        if(strlen(dev[d])!=bl) continue;
        uint32_t k;
        for(k=0;k<bl;k++){
            uint8_t c=s[k];
            if(c>='A'&&c<='Z') c=(uint8_t)(c+32);
            if(c!=(uint8_t)dev[d][k]) break;
        }
        if(k==bl) return 1;
    }
    return 0;
}
static int u8rel_ok(const uint8_t *s, uint32_t L){
    uint32_t i, compstart=0;
    if(L==0 || L>60000) return 0;
    if(s[0]=='\\' || s[0]=='/') return 0;
    for(i=0;i<=L;i++){
        uint8_t ch=(i<L)?s[i]:(uint8_t)'/';
        if(i<L){
            if(ch==0 || ch<0x20 || ch==':' || ch=='<' || ch=='>' || ch=='"' || ch=='|' || ch=='?' || ch=='*')
                return 0;
        }
        if(ch=='\\' || ch=='/'){
            uint32_t clen=i-compstart;
            if(clen==0) return 0;
            if(clen==1 && s[compstart]=='.') return 0;
            if(clen==2 && s[compstart]=='.' && s[compstart+1]=='.') return 0;
            if(s[i-1]=='.' || s[i-1]==' ') return 0;
            if(comp_is_reserved(s+compstart,clen)) return 0;
            compstart=i+1;
        }
    }
    return 1;
}

typedef struct { const wchar_t *w; int isdir; } PathEnt;
static int path_ent_cmp(const void*A,const void*B){
    const PathEnt*a=(const PathEnt*)A,*b=(const PathEnt*)B;
    int c=_wcsicmp(a->w,b->w);
    if(c) return c;
    return a->isdir-b->isdir;
}
static int ent_is_file(const PathEnt*ents,uint32_t total,const wchar_t*w){
    uint32_t lo=0,hi=total;
    while(lo<hi){
        uint32_t mid=lo+((hi-lo)>>1);
        int c=_wcsicmp(ents[mid].w,w);
        if(c<0) lo=mid+1; else hi=mid;
    }
    while(lo<total && _wcsicmp(ents[lo].w,w)==0){
        if(!ents[lo].isdir) return 1;
        lo++;
    }
    return 0;
}
/* 同一棵输出树里不允许：重复名（大小写不敏感）、文件与目录同名、文件挡住子路径 */
static int check_tree_conflicts(wchar_t **dnames,uint32_t nd,wchar_t **names,uint32_t nf){
    uint32_t total=nd+nf,i;
    if(total<2) return 0;
    PathEnt *ents=(PathEnt*)malloc(sizeof(PathEnt)*(size_t)total);
    if(!ents) return -1;
    for(i=0;i<nd;i++){ ents[i].w=dnames[i]; ents[i].isdir=1; }
    for(i=0;i<nf;i++){ ents[nd+i].w=names[i]; ents[nd+i].isdir=0; }
    qsort(ents,total,sizeof(PathEnt),path_ent_cmp);
    for(i=1;i<total;i++){
        if(_wcsicmp(ents[i-1].w,ents[i].w)==0){ free(ents); return -1; }
    }
    for(i=0;i<total;i++){
        if(ents[i].isdir) continue;
        wchar_t buf[PATHSZ];
        size_t L=wcslen(ents[i].w);
        if(L>=PATHSZ){ free(ents); return -1; }
        memcpy(buf,ents[i].w,(L+1)*sizeof(wchar_t));
        for(;;){
            wchar_t *sl=wcsrchr(buf,L'\\');
            if(!sl) break;
            *sl=0;
            if(ent_is_file(ents,total,buf)){ free(ents); return -1; }
        }
    }
    free(ents);
    return 0;
}

#define MAX_ENTRIES 4000000u
static int parse_header(const uint8_t*h,uint32_t H,const Root*root,
                        wchar_t***pdnames,wchar_t***pnames,uint64_t**psizes,int*pnf,int*pnd){
    uint32_t nf,nd,i;
    wchar_t **dnames=NULL,**names=NULL;
    uint64_t *sizes=NULL;
    memcpy(&nf,h+4,4); memcpy(&nd,h+8,4);
    if((uint64_t)nf+nd>(uint64_t)(H-20)/4 || (uint64_t)nf+nd>MAX_ENTRIES) return -1;
    dnames=(wchar_t**)calloc(nd?nd:1,sizeof(wchar_t*));
    names=(wchar_t**)calloc(nf?nf:1,sizeof(wchar_t*));
    sizes=(uint64_t*)calloc(nf?nf:1,sizeof(uint64_t));
    if(!dnames||!names||!sizes) goto bad;
    {
        size_t p=20;
        for(i=0;i<nd;i++){
            uint32_t L; wchar_t *w, fp[PATHSZ];
            if(H-p<4) goto bad;
            memcpy(&L,h+p,4); p+=4;
            if(L>H-p || !u8rel_ok(h+p,L)) goto bad;
            w=u8to_w(h+p,L);
            if(!w) goto bad;
            p+=L;
            if(!root_join(root,fp,PATHSZ,w)){ free(w); goto bad; }
            dnames[i]=w;
        }
        for(i=0;i<nf;i++){
            uint32_t L; wchar_t *w, fp[PATHSZ]; uint64_t sz;
            if(H-p<4) goto bad;
            memcpy(&L,h+p,4); p+=4;
            if(L>H-p || !u8rel_ok(h+p,L)) goto bad;
            w=u8to_w(h+p,L);
            if(!w) goto bad;
            p+=L;
            if(H-p<8){ free(w); goto bad; }
            memcpy(&sz,h+p,8); p+=8;
            if(sz>0x7FFFFFFFFFFFFFFFull){ free(w); goto bad; }
            if(!root_join(root,fp,PATHSZ,w)){ free(w); goto bad; }
            names[i]=w; sizes[i]=sz;
        }
        if(p!=H) goto bad;                       /* 头里不允许有未解释的尾巴 */
    }
    if(check_tree_conflicts(dnames,nd,names,nf)!=0) goto bad;
    /* 全部条目验证通过后才落地建目录：坏头部不会留下半截目录树 */
    for(i=0;i<nd;i++){
        wchar_t fp[PATHSZ];
        if(root_join(root,fp,PATHSZ,dnames[i])) mkdirs_w(fp);
    }
    *pdnames=dnames; *pnames=names; *psizes=sizes; *pnf=(int)nf; *pnd=(int)nd;
    return 0;
bad:
    if(dnames){ for(i=0;i<nd;i++) free(dnames[i]); free(dnames); }
    if(names){ for(i=0;i<nf;i++) free(names[i]); free(names); }
    free(sizes);
    return -1;
}

/* ---------- 解压流水线的共享状态 ---------- */
#define UST_EMPTY 0
#define UST_FILL  1
#define UST_READY 2
#define UST_CLAIM 3
#define UST_DONE  4

typedef struct {
    uint8_t *raw,*cmp;
    size_t   rawcap,cmpcap;
    size_t   rl,cl,charge;
    uint8_t  hdr[8],tag[ZFUSE_CRYPTO_TAG];
    int      filt,bwt,err;          /* err: 0 正常 / 1 解码失败 / 2 认证失败 */
    int      st;
} UBlk;

static UBlk   g_ub[NBLK];
static CRITICAL_SECTION g_ucs;
static CONDITION_VARIABLE g_ucv_work,g_ucv_done,g_ucv_slot;
static long   g_unext=0,g_uwidx=0;
static int    g_uread_done=0,g_ureader_err=0,g_uabort=0;
static size_t g_uinflight=0;
static size_t g_ubudget=((size_t)1024<<20);       /* 在途缓冲预算：1 GiB */
static int    g_uenc=0;
static ZfCrypto g_ucrypto;
static HANDLE g_uhin=INVALID_HANDLE_VALUE;

static size_t ublk_charge(size_t rl,size_t cl,int bwt){
    size_t c=rl+cl+64;
    if(bwt) c+=5*rl+(256u<<10);                   /* 逆 BWT：B(dn)+tt(4*(dn+1))+模型 */
    return c;
}

static void u_abort_all(void){
    EnterCriticalSection(&g_ucs);
    g_uabort=1;
    WakeAllConditionVariable(&g_ucv_slot);
    WakeAllConditionVariable(&g_ucv_work);
    WakeAllConditionVariable(&g_ucv_done);
    LeaveCriticalSection(&g_ucs);
}

/* 读线程中途失败：把已预占的槽位标成“完成但带错”，主线程顺序走到这里时报错退出 */
static void u_reader_fail_slot(UBlk *b,size_t rl,size_t cl,int filt,int bwt,size_t charge){
    EnterCriticalSection(&g_ucs);
    b->rl=rl; b->cl=cl; b->filt=filt; b->bwt=bwt; b->charge=charge;
    b->err=1; b->st=UST_DONE;
    WakeAllConditionVariable(&g_ucv_done);
    LeaveCriticalSection(&g_ucs);
}

static DWORD WINAPI u_reader(LPVOID p){
    (void)p;
    for(;;){
        uint8_t fh[8]; DWORD rd=0;
        if(!ReadFile(g_uhin,fh,8,&rd,NULL)){ g_ureader_err=1; break; }
        if(rd==0) break;                           /* 正常 EOF */
        if(rd!=8){ g_ureader_err=1; break; }
        {
            uint32_t rh,clh,rl;
            int filt,bwt;
            size_t charge;
            long idx;
            UBlk *b;
            memcpy(&rh,fh,4); memcpy(&clh,fh+4,4);
            filt=(rh&0x80000000u)?1:0; bwt=(rh&0x40000000u)?1:0; rl=rh&0x3FFFFFFFu;
            if(rl==0||rl>MAXBLK||clh==0||clh>rl){ g_ureader_err=1; break; }
            charge=ublk_charge(rl,clh,bwt);
            EnterCriticalSection(&g_ucs);
            for(;;){
                if(g_uabort){ LeaveCriticalSection(&g_ucs); return 0; }
                idx=g_unext;
                b=&g_ub[idx%NBLK];
                if(b->st==UST_EMPTY && (g_uinflight+charge<=g_ubudget || g_uinflight==0)) break;
                SleepConditionVariableCS(&g_ucv_slot,&g_ucs,20);
            }
            g_unext++;
            g_uinflight+=charge;
            b->st=UST_FILL;
            LeaveCriticalSection(&g_ucs);

            if(rl>b->rawcap){
                uint8_t *nr=(uint8_t*)realloc(b->raw,rl);
                if(!nr){ u_reader_fail_slot(b,rl,clh,filt,bwt,charge); return 0; }
                b->raw=nr; b->rawcap=rl;
            }
            if(clh>b->cmpcap){
                uint8_t *nc=(uint8_t*)realloc(b->cmp,clh);
                if(!nc){ u_reader_fail_slot(b,rl,clh,filt,bwt,charge); return 0; }
                b->cmp=nc; b->cmpcap=clh;
            }
            memcpy(b->hdr,fh,8);
            if(!ReadFile(g_uhin,b->cmp,clh,&rd,NULL)||rd!=clh){ u_reader_fail_slot(b,rl,clh,filt,bwt,charge); return 0; }
            if(g_uenc){
                if(!ReadFile(g_uhin,b->tag,ZFUSE_CRYPTO_TAG,&rd,NULL)||rd!=ZFUSE_CRYPTO_TAG){ u_reader_fail_slot(b,rl,clh,filt,bwt,charge); return 0; }
            }
            b->rl=rl; b->cl=clh; b->filt=filt; b->bwt=bwt; b->charge=charge; b->err=0;
            EnterCriticalSection(&g_ucs);
            b->st=UST_READY;
            WakeConditionVariable(&g_ucv_work);
            LeaveCriticalSection(&g_ucs);
        }
    }
    EnterCriticalSection(&g_ucs);
    g_uread_done=1;
    WakeAllConditionVariable(&g_ucv_done);
    WakeAllConditionVariable(&g_ucv_work);
    LeaveCriticalSection(&g_ucs);
    return 0;
}

static DWORD WINAPI u_worker(LPVOID p){
    (void)p;
    for(;;){
        long idx=-1;
        UBlk *b;
        EnterCriticalSection(&g_ucs);
        for(;;){
            if(g_uabort){ LeaveCriticalSection(&g_ucs); return 0; }
            for(long i=g_uwidx;i<g_unext;i++)
                if(g_ub[i%NBLK].st==UST_READY){ idx=i; break; }
            if(idx>=0) break;
            if(g_uread_done && g_uwidx>=g_unext){ LeaveCriticalSection(&g_ucs); return 0; }
            SleepConditionVariableCS(&g_ucv_work,&g_ucs,20);
        }
        b=&g_ub[idx%NBLK];
        b->st=UST_CLAIM;
        LeaveCriticalSection(&g_ucs);

        int err=0;
        if(g_uenc){
            if(zfuse_crypto_verify(&g_ucrypto,(uint32_t)idx,b->hdr,b->cmp,b->cl,b->tag)!=0) err=2;
            else zfuse_crypto_ctr(&g_ucrypto,(uint32_t)idx,b->cmp,b->cl);
        }
        if(!err){
            if(b->cl==b->rl) memcpy(b->raw,b->cmp,b->rl);
            else if(b->bwt){ if(zfuse_bwt_decode(b->cmp,b->cl,b->raw,b->rl)!=0) err=1; }
            else {
                int drc=(b->cmp[0]==2)?decode_block_rc(b->cmp,b->cl,b->raw,b->rl)
                                      :decode_block(b->cmp,b->cl,b->raw,b->rl);
                if(drc!=0) err=1;
            }
        }
        if(!err && b->filt) bcj_decode(b->raw,b->rl);

        EnterCriticalSection(&g_ucs);
        b->err=err; b->st=UST_DONE;
        WakeConditionVariable(&g_ucv_done);
        LeaveCriticalSection(&g_ucs);
    }
}

static int run_unpack(const wchar_t*win,const wchar_t*wout,int nt,int force,int mode){
    Root iroot,oroot,wroot;
    Sink sink;
    uint8_t *hdrbuf=NULL;
    uint8_t chdr[ZFUSE_CRYPTO_HDR];
    uint32_t bsz=0,hdrlen=0,hdrcopied=0;
    int first=1,err=0,readerr=0;
    wchar_t**dnames=NULL;
    wchar_t**names=NULL; uint64_t*sizes=NULL; int nf=0,nd=0;
    uint64_t expect=0;
    double t0=qnow();
    long pblocks=0;
    int wk,nthr,staging=0,existed_empty=0;
    wchar_t stagep[PATHSZ];
    double last_prog=qnow();

    memset(&sink,0,sizeof(sink));
    sink.hf=INVALID_HANDLE_VALUE; sink.cur=-1;
    memset(&g_ucrypto,0,sizeof(g_ucrypto));
    g_uenc=0;
    stagep[0]=0;

    if(!root_set(&iroot,win)){ fprintf(stderr,"bad input path\n"); return 0; }
    if(!root_set(&oroot,wout)){ fprintf(stderr,"bad output path\n"); return 0; }
    g_uhin=CreateFileW(iroot.p,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(g_uhin==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open archive\n"); return 0; }

    /* 容器识别：加密归档以 ZPK3 开头；其余一律按旧的 ZPK2 明文帧流处理 */
    {
        uint8_t pre[4]; DWORD rd=0;
        if(ReadFile(g_uhin,pre,4,&rd,NULL) && rd==4 && memcmp(pre,"ZPK3",4)==0){
            uint8_t pw[ZFUSE_CRYPTO_MAXPW+1];
            size_t got=4;
            int plen,r;
            memcpy(chdr,pre,4);
            while(got<ZFUSE_CRYPTO_HDR){
                DWORD r2=0;
                if(!ReadFile(g_uhin,chdr+got,(DWORD)(ZFUSE_CRYPTO_HDR-got),&r2,NULL)||r2==0){
                    fprintf(stderr,"bad encrypted archive\n"); CloseHandle(g_uhin); return 0;
                }
                got+=r2;
            }
            plen=zfuse_get_password(pw,sizeof(pw)-1,NULL);
            if(plen==0) plen=zfuse_get_password(pw,sizeof(pw)-1,"Password: ");
            if(plen<0){ zfuse_secure_wipe(pw,sizeof(pw)); fprintf(stderr,"password error\n"); CloseHandle(g_uhin); return 0; }
            if(plen==0){ zfuse_secure_wipe(pw,sizeof(pw)); fprintf(stderr,"password required: set ZFUSE_PASS or run in a console\n"); CloseHandle(g_uhin); return 0; }
            r=zfuse_crypto_open_header(chdr,(const uint8_t*)"ZPK3",pw,(size_t)plen,&g_ucrypto);
            zfuse_secure_wipe(pw,sizeof(pw));
            if(r==-2){ fprintf(stderr,"wrong password (or archive header corrupted)\n"); CloseHandle(g_uhin); return 0; }
            if(r!=0){ fprintf(stderr,"bad encrypted archive\n"); CloseHandle(g_uhin); return 0; }
            g_uenc=1;
        } else {
            LARGE_INTEGER z; z.QuadPart=0;
            if(!SetFilePointerEx(g_uhin,z,NULL,FILE_BEGIN)){ fprintf(stderr,"cannot read archive\n"); CloseHandle(g_uhin); return 0; }
        }
    }

    if(mode==0){
        /* 输出去向：新目录 / 空目录先写同父目录的暂存目录，全部成功后再改名；
         * 已存在的非空目录必须显式传 -y 才允许直接合并写入。 */
        if(prepare_outdir(&oroot,force,&wroot,&staging,&existed_empty,stagep)!=0){
            CloseHandle(g_uhin);
            if(g_uenc) zfuse_crypto_wipe(&g_ucrypto);
            return 0;
        }
        sink.root=&wroot;
    } else {
        sink.dry=1;
        sink.root=NULL;
        wroot=oroot;                       /* 仅用于 parse_header 的路径长度检查 */
    }

    memset(g_ub,0,sizeof(g_ub));
    InitializeCriticalSection(&g_ucs);
    InitializeConditionVariable(&g_ucv_work);
    InitializeConditionVariable(&g_ucv_done);
    InitializeConditionVariable(&g_ucv_slot);
    g_unext=0; g_uwidx=0; g_uread_done=0; g_ureader_err=0; g_uabort=0; g_uinflight=0;

    nthr=nt; if(nthr<1) nthr=1; if(nthr>MAXTHR) nthr=MAXTHR;
    {
        HANDLE hr=CreateThread(NULL,0,u_reader,NULL,0,NULL);
        HANDLE hw[MAXTHR];
        for(wk=0;wk<nthr;wk++) hw[wk]=CreateThread(NULL,0,u_worker,NULL,0,NULL);

        for(;;){
            UBlk *b=NULL;
            uint8_t *rawp;
            size_t rl,off=0;

            EnterCriticalSection(&g_ucs);
            for(;;){
                if(g_uabort) break;
                if(g_uwidx<g_unext){ if(g_ub[g_uwidx%NBLK].st==UST_DONE) break; }
                else if(g_uread_done) break;
                SleepConditionVariableCS(&g_ucv_done,&g_ucs,20);
            }
            if(g_uabort || g_uwidx>=g_unext){ LeaveCriticalSection(&g_ucs); break; }
            b=&g_ub[g_uwidx%NBLK];
            LeaveCriticalSection(&g_ucs);

            if(b->err){
                if(b->err==2) fprintf(stderr,"authentication failed: archive modified or corrupted\n");
                else if(first) fprintf(stderr,"bad or unsupported archive (this build reads ZPK2 only)\n");
                err=1;
                u_abort_all();
                break;
            }
            rawp=b->raw; rl=b->rl;
            if(first){
                if(rl<20||memcmp(rawp,"ZPK2",4)){ fprintf(stderr,"bad magic (need ZPK2 archive)\n"); err=1; u_abort_all(); break; }
                memcpy(&hdrlen,rawp+12,4); memcpy(&bsz,rawp+16,4);
                if(hdrlen<20||hdrlen>MAXHDR||bsz==0||bsz>MAXBLK){ fprintf(stderr,"bad header\n"); err=1; u_abort_all(); break; }
                hdrbuf=(uint8_t*)malloc(hdrlen);
                if(!hdrbuf){ err=1; u_abort_all(); break; }
                first=0;
            }
            if(rl>(size_t)bsz){ fprintf(stderr,"bad frame size\n"); err=1; u_abort_all(); break; }
            if(hdrcopied<hdrlen){
                size_t take=(size_t)((hdrlen-hdrcopied<rl)?(hdrlen-hdrcopied):rl);
                memcpy(hdrbuf+hdrcopied,rawp,take);
                hdrcopied+=(uint32_t)take; off=take;
                if(hdrcopied==hdrlen){
                    if(parse_header(hdrbuf,hdrlen,&wroot,&dnames,&names,&sizes,&nf,&nd)!=0){
                        fprintf(stderr,"bad header tables\n"); err=1; u_abort_all(); break;
                    }
                    sink.names=names; sink.sizes=sizes; sink.nf=nf;
                    for(int i=0;i<nf;i++){
                        if(expect>UINT64_MAX-sizes[i]){ err=1; break; }
                        expect+=sizes[i];
                    }
                    if(err){ fprintf(stderr,"bad header tables\n"); u_abort_all(); break; }
                    if(mode==0){
                        if(!free_space_ok(&wroot,expect)){ fprintf(stderr,"not enough disk space\n"); err=1; u_abort_all(); break; }
                        mkdirs_w(wroot.p);
                    }
                }
            }
            if(off<rl && sink_write(&sink,rawp+off,rl-off)!=0){ err=1; u_abort_all(); break; }
            if(mode==0){
                double tnow=qnow();
                if((++pblocks&3)==0 || tnow-last_prog>=0.2){
                    if(g_json)
                        printf("{\"v\":1,\"event\":\"progress\",\"op\":\"extract\",\"stage\":\"decode\",\"done_bytes\":%llu,\"total_bytes\":%llu}\n",
                               (unsigned long long)sink.total,(unsigned long long)expect);
                    else
                        printf("PROG %llu %llu\n",(unsigned long long)sink.total,(unsigned long long)expect);
                    fflush(stdout);
                    last_prog=tnow;
                }
            }

            EnterCriticalSection(&g_ucs);
            g_uinflight-=b->charge; b->charge=0;
            b->st=UST_EMPTY;
            g_uwidx++;
            WakeConditionVariable(&g_ucv_slot);
            WakeAllConditionVariable(&g_ucv_work);
            LeaveCriticalSection(&g_ucs);
        }

        if(hr) WaitForSingleObject(hr,INFINITE);
        for(wk=0;wk<nthr;wk++) if(hw[wk]) WaitForSingleObject(hw[wk],INFINITE);
        if(hr) CloseHandle(hr);
        for(wk=0;wk<nthr;wk++) if(hw[wk]) CloseHandle(hw[wk]);
    }
    readerr=g_ureader_err;
    if(sink.hf!=INVALID_HANDLE_VALUE){ CloseHandle(sink.hf); sink.hf=INVALID_HANDLE_VALUE; }
    CloseHandle(g_uhin);

    if(!err && first){ fprintf(stderr,"bad or unsupported archive (this build reads ZPK2 only)\n"); err=1; }
    if(!err && readerr) err=1;
    if(!err && hdrcopied<hdrlen){ fprintf(stderr,"truncated header\n"); err=1; }
    if(!err && sink_finish(&sink)!=0){
        fprintf(stderr,"truncated archive: wrote %llu of %llu bytes\n",
                (unsigned long long)sink.total,(unsigned long long)expect);
        err=1;
    }
    if(!err && sink.total!=expect){
        fprintf(stderr,"size mismatch: wrote %llu of %llu bytes\n",
                (unsigned long long)sink.total,(unsigned long long)expect);
        err=1;
    }
    if(mode==2 && !err && names){
        /* 列表：目录先、文件后；格式 D<TAB>path / F<TAB>size<TAB>path（UTF-8） */
        char u8b[PATHSZ*4];
        for(int i=0;i<nd;i++){ if(w2u8(dnames[i],u8b,sizeof(u8b))>0) printf("D\t%s\n",u8b); }
        for(int i=0;i<nf;i++){ if(w2u8(names[i],u8b,sizeof(u8b))>0) printf("F\t%llu\t%s\n",(unsigned long long)sizes[i],u8b); }
        printf("# files=%d dirs=%d bytes=%llu\n",nf,nd,(unsigned long long)expect);
    }
    if(dnames){ for(int i=0;i<nd;i++) free(dnames[i]); free(dnames); }
    if(names){ for(int i=0;i<nf;i++) free(names[i]); free(names); }
    free(sizes); free(hdrbuf);
    for(int i=0;i<NBLK;i++){ free(g_ub[i].raw); free(g_ub[i].cmp); }
    DeleteCriticalSection(&g_ucs);
    if(g_uenc) zfuse_crypto_wipe(&g_ucrypto);

    if(mode==0 && !err && staging){
        if(existed_empty && !RemoveDirectoryW(oroot.p)){
            fprintf(stderr,"cannot replace existing empty output directory\n");
            err=1;
        } else if(!MoveFileExW(stagep,oroot.p,0)){
            fprintf(stderr,"cannot commit output directory (error %lu)\n",(unsigned long)GetLastError());
            err=1;
        }
    }
    if(err){
        if(staging && stagep[0]) rmtree_w(stagep);
        fprintf(stderr,"ERROR: archive damaged or truncated\n");
        if(g_json){
            printf("{\"v\":1,\"event\":\"finish\",\"op\":\"%s\",\"status\":\"error\"}\n",
                   mode==0?"extract":(mode==1?"test":"list"));
            fflush(stdout);
        }
        return 0;
    }
    double dt=qnow()-t0;
    if(mode==0){
        printf("restored %d files, %llu bytes\n",sink.cur+1,(unsigned long long)sink.total);
        printf("time: %.2f s  speed %.0f MB/s\n",dt,dt>0?sink.total/dt/1048576.0:0);
        if(g_json)
            printf("{\"v\":1,\"event\":\"finish\",\"op\":\"extract\",\"status\":\"ok\",\"files\":%d,\"restored_bytes\":%llu,\"time_s\":%.3f}\n",
                   sink.cur+1,(unsigned long long)sink.total,dt);
    } else if(mode==1){
        if(!g_json)
            printf("OK: structure verified (%s): %d files, %d dirs, %llu bytes\n",
                   g_uenc? "encrypted frames authenticated by HMAC" : "plaintext: lengths and structure only, no content checksum",
                   nf,nd,(unsigned long long)sink.total);
        if(g_json)
            printf("{\"v\":1,\"event\":\"finish\",\"op\":\"test\",\"status\":\"ok\",\"files\":%d,\"dirs\":%d,\"bytes\":%llu,\"verification\":\"%s\"}\n",
                   nf,nd,(unsigned long long)sink.total,g_uenc?"structure+hmac":"structure");
    }
    fflush(stdout);
    return 1;
}

/* 只读探测：识别归档类型，不写任何文件、不要口令。
 * 成功时 stdout 打印 ZPK2（明文流）或 ZPK3（加密容器）并返回 0；否则返回 1。 */
static int run_probe(const wchar_t *wfile){
    Root iroot;
    uint8_t *cmp=NULL,*raw=NULL;
    if(!root_set(&iroot,wfile)){ fprintf(stderr,"bad path\n"); return 1; }
    HANDLE h=CreateFileW(iroot.p,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open file\n"); return 1; }
    {
        uint8_t pre[4]; DWORD rd=0;
        if(!ReadFile(h,pre,4,&rd,NULL)||rd<4){ CloseHandle(h); fprintf(stderr,"not a zfuse archive\n"); return 1; }
        if(memcmp(pre,"ZPK3",4)==0){
            uint8_t hdr[ZFUSE_CRYPTO_HDR];
            size_t got=4;
            memcpy(hdr,pre,4);
            while(got<ZFUSE_CRYPTO_HDR){
                DWORD r2=0;
                if(!ReadFile(h,hdr+got,(DWORD)(ZFUSE_CRYPTO_HDR-got),&r2,NULL)||r2==0){
                    CloseHandle(h); fprintf(stderr,"truncated encrypted header\n"); return 1;
                }
                got+=r2;
            }
            CloseHandle(h);
            if(zfuse_crypto_check_header(hdr,(const uint8_t*)"ZPK3")!=0){ fprintf(stderr,"bad encrypted header\n"); return 1; }
            printf("ZPK3\n");
            return 0;
        }
        { LARGE_INTEGER z; z.QuadPart=0; SetFilePointerEx(h,z,NULL,FILE_BEGIN); }
    }
    {
        uint8_t fh[8]; DWORD rd=0;
        uint32_t rh,cl,rl; int filt,bwt,err=0;
        if(!ReadFile(h,fh,8,&rd,NULL)||rd!=8){ CloseHandle(h); fprintf(stderr,"not a zfuse archive\n"); return 1; }
        memcpy(&rh,fh,4); memcpy(&cl,fh+4,4);
        filt=(rh&0x80000000u)?1:0; bwt=(rh&0x40000000u)?1:0; rl=rh&0x3FFFFFFFu;
        if(rl==0||rl>MAXBLK||cl==0||cl>rl){ CloseHandle(h); fprintf(stderr,"not a zfuse archive\n"); return 1; }
        cmp=(uint8_t*)malloc(cl); raw=(uint8_t*)malloc(rl);
        if(!cmp||!raw){ free(cmp); free(raw); CloseHandle(h); fprintf(stderr,"out of memory\n"); return 1; }
        if(!ReadFile(h,cmp,cl,&rd,NULL)||rd!=cl){ free(cmp); free(raw); CloseHandle(h); fprintf(stderr,"truncated archive\n"); return 1; }
        CloseHandle(h);
        if(cl==rl) memcpy(raw,cmp,rl);
        else if(bwt){ if(zfuse_bwt_decode(cmp,cl,raw,rl)!=0) err=1; }
        else {
            int drc=(cmp[0]==2)?decode_block_rc(cmp,cl,raw,rl):decode_block(cmp,cl,raw,rl);
            if(drc!=0) err=1;
        }
        if(!err && filt) bcj_decode(raw,rl);
        if(!err){
            if(rl<20||memcmp(raw,"ZPK2",4)) err=1;
            else {
                uint32_t hdrlen,bsz;
                memcpy(&hdrlen,raw+12,4); memcpy(&bsz,raw+16,4);
                if(hdrlen<20||hdrlen>MAXHDR||bsz==0||bsz>MAXBLK||rl>(size_t)bsz) err=1;
            }
        }
        free(cmp); free(raw);
        if(err){ fprintf(stderr,"not a zfuse archive\n"); return 1; }
        printf("ZPK2\n");
        return 0;
    }
}

static int parse_int_w(const wchar_t*s,int*out){
    wchar_t*end=NULL;
    errno=0;
    long v=wcstol(s,&end,10);
    if(end==s || *end!=0 || errno==ERANGE || v<(long)INT_MIN || v>(long)INT_MAX) return 0;
    *out=(int)v;
    return 1;
}

static void usage_core(void){
    fprintf(stderr,
        "usage: zfuse-core c <folder|file> <out.zp> [threads] [level] [-e] [-y] [--no-bwt] [--json]\n"
        "       zfuse-core d <archive.zp> <outdir> [threads] [-y] [--json]\n"
        "       zfuse-core probe <archive>\n"
        "       zfuse-core test <archive> [--threads N] [--json]\n"
        "       zfuse-core list <archive> [--threads N]\n"
        "       zfuse-core --version\n"
        "level: 1 极速(Huffman)  2 均衡(区间编码)  3 高压缩(4MB 窗口)\n"
        "       4 极限(16MB 窗口 + BWT)  5 最优解析(4MB 窗口 + BWT)\n"
        "options: -e, --encrypt   type a password (ZPK3); ZFUSE_PASS env also enables it\n"
        "         -y, --force     overwrite an existing file / merge into a non-empty folder\n"
        "         -t, --threads N worker threads (same as the positional thread count)\n"
        "         --no-bwt        experimental: disable the BWT block mode\n"
        "         --json          machine-readable progress/finish JSON lines on stdout\n"
        "probe prints ZPK2 or ZPK3; test verifies the whole archive without writing files.\n");
}

int main(void){
    /* 命令行按 Unicode 取：narrow argv 要过系统 ANSI 代码页，
     * 代码页里没有的字符（中文、特殊符号）会被换成 '?'，路径直接坏掉。 */
    int argc=0;
    wchar_t **argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if(!argv){ fprintf(stderr,"cannot read command line\n"); return 1; }

    if(argc>=2 && (wcscmp(argv[1],L"--version")==0 || wcscmp(argv[1],L"-V")==0)){
        printf("zfuse-core %s\n",ZFUSE_VERSION);
        LocalFree(argv);
        return 0;
    }
    if(argc>=2 && wcscmp(argv[1],L"probe")==0){
        int rc;
        if(argc!=3){ fprintf(stderr,"usage: zfuse-core probe <archive>\n"); LocalFree(argv); return 1; }
        rc=run_probe(argv[2]);
        LocalFree(argv);
        return rc;
    }
    if(argc>=2 && (wcscmp(argv[1],L"test")==0 || wcscmp(argv[1],L"list")==0)){
        int is_test=(wcscmp(argv[1],L"test")==0);
        int nt=(int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        const wchar_t *arch=NULL;
        for(int i=2;i<argc;i++){
            const wchar_t*t=argv[i];
            if(!wcscmp(t,L"--threads") || !wcscmp(t,L"-t")){
                if(i+1>=argc){ fprintf(stderr,"missing value for --threads\n"); LocalFree(argv); return 1; }
                int v;
                if(!parse_int_w(argv[++i],&v) || v<1) fprintf(stderr,"warning: bad thread count, using %d\n",nt);
                else nt=v;
                continue;
            }
            if(!wcscmp(t,L"--json") && is_test){ g_json=1; continue; }
            if(!arch){ arch=t; continue; }
            fprintf(stderr,"unknown option\n");
            LocalFree(argv);
            return 1;
        }
        if(!arch){ fprintf(stderr,"missing archive path\n"); LocalFree(argv); return 1; }
        if(nt>MAXTHR) nt=MAXTHR;
        if(nt<1) nt=1;
        int rc=run_unpack(arch,L".",nt,0,is_test?1:2)?0:1;
        LocalFree(argv);
        return rc;
    }
    if(argc<4 || (wcscmp(argv[1],L"c")!=0 && wcscmp(argv[1],L"d")!=0)){
        if(argc>=2 && wcscmp(argv[1],L"c")!=0 && wcscmp(argv[1],L"d")!=0) fprintf(stderr,"only c/d/probe/test/list\n");
        usage_core();
        LocalFree(argv);
        return 1;
    }

    const wchar_t *wa=argv[2], *wb=argv[3];
    int rc;
    if(wcscmp(argv[1],L"d")==0){
        int nt=(int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        int force=0,got_thr=0;
        for(int i=4;i<argc;i++){
            const wchar_t*t=argv[i];
            if(!wcscmp(t,L"-y") || !wcscmp(t,L"--force") || !wcscmp(t,L"--overwrite")){ force=1; continue; }
            if(!wcscmp(t,L"--json")){ g_json=1; continue; }
            if(!wcscmp(t,L"--threads") || !wcscmp(t,L"-t")){
                if(i+1>=argc){ fprintf(stderr,"missing value for --threads\n"); LocalFree(argv); return 1; }
                int v;
                if(!parse_int_w(argv[++i],&v) || v<1) fprintf(stderr,"warning: bad thread count, using %d\n",nt);
                else nt=v;
                got_thr=1; continue;
            }
            if(!got_thr){
                int v;
                if(parse_int_w(t,&v) && v>=1) nt=v;
                else fprintf(stderr,"warning: bad thread count, using %d\n",nt);
                got_thr=1; continue;
            }
            fprintf(stderr,"unknown option\n");
            LocalFree(argv);
            return 1;
        }
        if(nt>MAXTHR) nt=MAXTHR;
        if(nt<1) nt=1;
        rc=run_unpack(wa,wb,nt,force,0)?0:1;
    } else {
        int nt=(int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        int lv=1,want_enc=0,force=0,got_thr=0,got_lv=0;
        uint8_t pw[ZFUSE_CRYPTO_MAXPW+1];
        int plen;
        uint32_t iters;
        for(int i=4;i<argc;i++){
            const wchar_t*t=argv[i];
            if(!wcscmp(t,L"-e") || !wcscmp(t,L"--encrypt")){ want_enc=1; continue; }
            if(!wcscmp(t,L"-y") || !wcscmp(t,L"--force") || !wcscmp(t,L"--overwrite")){ force=1; continue; }
            if(!wcscmp(t,L"--no-bwt")){ g_no_bwt=1; continue; }
            if(!wcscmp(t,L"--json")){ g_json=1; continue; }
            if(!wcscmp(t,L"--threads") || !wcscmp(t,L"-t")){
                if(i+1>=argc){ fprintf(stderr,"missing value for --threads\n"); LocalFree(argv); return 1; }
                int v;
                if(parse_int_w(argv[++i],&v) && v>=1) nt=v;
                else fprintf(stderr,"warning: bad thread count, using %d\n",nt);
                got_thr=1; continue;
            }
            if(!got_thr){
                int v;
                if(parse_int_w(t,&v) && v>=1) nt=v;
                else fprintf(stderr,"warning: bad thread count, using %d\n",nt);
                got_thr=1; continue;
            }
            if(!got_lv){
                int v;
                if(!parse_int_w(t,&v) || v<1 || v>5){
                    fprintf(stderr,"level must be 1..5\n");
                    LocalFree(argv);
                    return 1;
                }
                lv=v; got_lv=1; continue;
            }
            fprintf(stderr,"unknown option\n");
            LocalFree(argv);
            return 1;
        }
        if(nt>MAXTHR) nt=MAXTHR;
        if(nt<1) nt=1;
        apply_level(lv);
        /* 口令：环境变量优先；传了 -e 且环境变量没设时才在控制台上无回显提问。
         * 口令永远不出现在命令行里（命令行对同机其他进程可见）。 */
        plen=zfuse_get_password(pw,sizeof(pw)-1,NULL);
        if(plen==0 && want_enc){
            plen=zfuse_get_password(pw,sizeof(pw)-1,"Password: ");
            if(plen>0){
                uint8_t pw2[ZFUSE_CRYPTO_MAXPW+1];
                int l2=zfuse_get_password(pw2,sizeof(pw2)-1,"Repeat password: ");
                if(l2!=plen || memcmp(pw,pw2,(size_t)plen)!=0){
                    zfuse_secure_wipe(pw,sizeof(pw)); zfuse_secure_wipe(pw2,sizeof(pw2));
                    fprintf(stderr,"passwords do not match\n");
                    LocalFree(argv);
                    return 1;
                }
                zfuse_secure_wipe(pw2,sizeof(pw2));
            } else if(plen==0){
                fprintf(stderr,"password required: set ZFUSE_PASS or run in a console\n");
                LocalFree(argv);
                return 1;
            }
        }
        if(plen<0){
            zfuse_secure_wipe(pw,sizeof(pw));
            fprintf(stderr,"password error\n");
            LocalFree(argv);
            return 1;
        }
        iters=zfuse_kdf_default_iters();
        rc=run_pack(wa,wb,nt,plen>0?pw:NULL,(size_t)(plen>0?plen:0),iters,force);
        zfuse_secure_wipe(pw,sizeof(pw));
    }
    LocalFree(argv);
    return rc;
}
