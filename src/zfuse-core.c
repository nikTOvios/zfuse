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
#include <windows.h>
#include <shellapi.h>
#include "zfuse-bwt.h"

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
static long     g_bwt_tried=0,g_bwt_won=0;
static uint64_t g_bwt_saved=0;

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
typedef struct { uint32_t range,code; const uint8_t *in; size_t ip,sn; } RCD;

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
    d->range=0xFFFFFFFFu; d->code=0; d->in=in; d->ip=0; d->sn=sn;
    for(int i=0;i<5;i++) d->code=(d->code<<8)|(d->ip<sn?in[d->ip++]:0);
}
static uint32_t rcd_bit(RCD*d,uint16_t*pr){
    uint32_t bound=(d->range>>RCBITS)*(uint32_t)*pr,bit;
    if(d->code<bound){ d->range=bound; *pr=(uint16_t)(*pr+((RCTOTAL-*pr)>>RCMOVE)); bit=0; }
    else { d->code-=bound; d->range-=bound; *pr=(uint16_t)(*pr-(*pr>>RCMOVE)); bit=1; }
    while(d->range < (1u<<24)){ d->range<<=8; d->code=(d->code<<8)|(d->ip<d->sn?d->in[d->ip++]:0); }
    return bit;
}
static uint32_t rcd_direct(RCD*d){
    d->range>>=1;
    uint32_t bit=(d->code>=d->range);
    if(bit) d->code-=d->range;
    while(d->range < (1u<<24)){ d->range<<=8; d->code=(d->code<<8)|(d->ip<d->sn?d->in[d->ip++]:0); }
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
            /* rep 状态更新规则必须与 encode_block_rc 完全一致，否则只是白丢效率 */
            if(repk<0){ rep[3]=rep[2]; rep[2]=rep[1]; rep[1]=rep[0]; rep[0]=(uint32_t)off-1; }
            else { uint32_t d=rep[repk]; for(int k=repk;k>0;k--) rep[k]=rep[k-1]; rep[0]=d; }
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
    uint32_t state=0,rep[4]={0,0,0,0};
    size_t pos=0;
    while(pos<dn){
        uint32_t ps=(uint32_t)(pos&POS_MASK);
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
static void scan_dir(PB*pb,size_t relbase,WList*f,WList*d,int depth){
    size_t base=pb->len;
    if(depth>256 || base+2>=pb->cap) return;
    pb->p[base]=L'\\'; pb->p[base+1]=L'*'; pb->p[base+2]=0;
    WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileExW(pb->p,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
    if(h==INVALID_HANDLE_VALUE){ pb->p[base]=0; pb->len=base; return; }
    do{
        if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L"..")) continue;
        size_t nl=wcslen(fd.cFileName);
        if(base+1+nl+2>pb->cap) continue;
        pb->p[base]=L'\\';
        memcpy(pb->p+base+1,fd.cFileName,(nl+1)*sizeof(wchar_t));
        pb->len=base+1+nl;
        const wchar_t*rel=pb->p+relbase;
        if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY){
            wl_add(d,rel,0);
            scan_dir(pb,relbase,f,d,depth+1);
        } else {
            wl_add(f,rel,((uint64_t)fd.nFileSizeHigh<<32)|fd.nFileSizeLow);
        }
    }while(FindNextFileW(h,&fd));
    FindClose(h);
    pb->p[base]=0; pb->len=base;
}

static int w2u8(const wchar_t*w,char*o,int cap){
    int n=WideCharToMultiByte(CP_UTF8,0,w,-1,o,cap,NULL,NULL);
    return n<=1?0:n-1;
}
static wchar_t*u8to_w(const uint8_t*s,uint32_t L){
    int n=MultiByteToWideChar(CP_UTF8,0,(const char*)s,(int)L,NULL,0);
    if(n<=0) return NULL;
    wchar_t*w=(wchar_t*)malloc(sizeof(wchar_t)*((size_t)n+1));
    if(!w) return NULL;
    MultiByteToWideChar(CP_UTF8,0,(const char*)s,(int)L,w,n);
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

typedef struct { uint8_t *raw,*cmp; size_t rl,cl; int st,stored,filt,bwt; } Blk;
static Blk g_b[NBLK];
static CRITICAL_SECTION g_cs;
static CONDITION_VARIABLE g_cv_slot,g_cv_work,g_cw;
static long g_next=0,g_write_i=0,g_nblocks=0;
static volatile int g_abort=0;
static Root g_root;
/* g_level 已在 LZ 解析段前定义 */
static uint8_t*g_hdr=NULL; static uint32_t g_hdrlen=0;
static uint64_t*g_fstart=NULL;
static uint64_t g_total=0;

static int read_range(int i,uint64_t inoff,uint8_t*dst,size_t want){
    wchar_t fp[PATHSZ];
    if(!root_join(&g_root,fp,PATHSZ,g_f.v[i])) return -1;
    HANDLE h=CreateFileW(fp,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open: %ls\n",fp); return -1; }
    if(inoff){
        LARGE_INTEGER li; li.QuadPart=(LONGLONG)inoff;
        if(!SetFilePointerEx(h,li,NULL,FILE_BEGIN)){ CloseHandle(h); return -1; }
    }
    size_t got=0;
    while(got<want){
        DWORD ask=(DWORD)((want-got>0x40000000u)?0x40000000u:(want-got)),r=0;
        if(!ReadFile(h,dst+got,ask,&r,NULL)||r==0){ CloseHandle(h); return -1; }
        got+=r;
    }
    CloseHandle(h);
    return 0;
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
static int read_block(long k,uint8_t*buf,size_t cap,size_t*outn){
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
        if(read_range(i,fo-g_fstart[i],buf+used,want)!=0) return -1;
        used+=want; fo+=want;
        if(fo>=g_fstart[i+1]) i++;
    }
    *outn=used;
    return 0;
}

static DWORD WINAPI reader(LPVOID p){
    (void)p;
    for(;;){
        long idx;
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort||g_next>=g_nblocks){ LeaveCriticalSection(&g_cs); return 0; }
            if(g_b[g_next%NBLK].st==ST_EMPTY){ idx=g_next++; g_b[idx%NBLK].st=ST_READ; break; }
            SleepConditionVariableCS(&g_cv_slot,&g_cs,20);
        }
        LeaveCriticalSection(&g_cs);
#ifdef ZPROF
        int64_t pr0=ptk();
#endif
        size_t n=0;
        int rc=read_block(idx,g_b[idx%NBLK].raw,g_bsz,&n);
#ifdef ZPROF
        PADD(g_tk_read,ptk()-pr0);
#endif
        EnterCriticalSection(&g_cs);
        Blk*b=&g_b[idx%NBLK];
        if(rc!=0||n==0){
            g_abort=1; b->rl=0; b->cl=0; b->stored=1; b->st=ST_DONE;
            WakeAllConditionVariable(&g_cv_work); WakeAllConditionVariable(&g_cv_slot);
            WakeAllConditionVariable(&g_cw);
        } else {
            b->rl=n; b->st=ST_FILL;
            WakeConditionVariable(&g_cv_work);   /* 一次只唤醒一个压缩线程 */
        }
        LeaveCriticalSection(&g_cs);
    }
}

static DWORD WINAPI worker(LPVOID p){
    Matcher*m=(Matcher*)p;
    OptCtx*oc=NULL;
    uint8_t*bwtbuf=NULL;                 /* BWT 试算用的独立缓冲，输了不用重编 LZ77 */
    if(g_use_opt){
        oc=(OptCtx*)malloc(sizeof(OptCtx));
        if(!oc){ fprintf(stderr,"out of memory (OptCtx)\n"); g_abort=1; }
    }
    for(;;){
        long idx=-1;
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort){ LeaveCriticalSection(&g_cs); free(oc); free(bwtbuf); return 0; }
            for(long i=g_write_i;i<g_next;i++)
                if(g_b[i%NBLK].st==ST_FILL){ idx=i; break; }
            if(idx>=0) break;
            if(g_write_i>=g_nblocks){ LeaveCriticalSection(&g_cs); free(oc); free(bwtbuf); return 0; }
            SleepConditionVariableCS(&g_cv_work,&g_cs,20);
        }
        Blk*b=&g_b[idx%NBLK];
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
        /* BWT 块模式：每块都试，赢了就换。实测过按 LZ77 比率设门槛 —— 12.3x 的块输、
         * 13.3x 的块赢，4.1x 连赢三块，没有干净分界，门槛只会白丢收益。
         * 它是块内变换，抓不到跨块/跨文件重复（那部分收益全靠 A 相似度排序），
         * 但在机器码这类高熵数据上，LZ77 找不到的长程统计冗余它能吃到。
         * 写进独立缓冲，输了不必重编 LZ77。 */
        if(g_use_bwt && cl>0 && cl<rl && rl>=65536 && rl<=(size_t)0x1000000){
            size_t bcap=g_bsz+g_bsz/8+4096;
            if(!bwtbuf){ bwtbuf=(uint8_t*)malloc(bcap); }
            if(bwtbuf){
                size_t bcl=zfuse_bwt_encode(b->raw,rl,bwtbuf,bcap);
                bwt_tried=1;
                if(getenv("ZBWTDBG")) fprintf(stderr,"BLK rl=%zu lz=%zu lzratio=%.3f bwt=%zu bwtratio=%.3f %s\n",
                    rl,cl,(double)rl/(double)cl,bcl,bcl?((double)rl/(double)bcl):0.0,
                    (bcl>0&&bcl<cl)?"WIN":"-");
                if(bcl>0 && bcl<cl){
                    memcpy(b->cmp,bwtbuf,bcl);
                    bwt_saved=(uint64_t)(cl-bcl);
                    cl=bcl; bwt=1;
                }
            }
        }
        if(cl==0||cl>=rl){ memcpy(b->cmp,b->raw,rl); cl=rl; stored=1; bwt=0; }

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

typedef struct { int lo,hi; uint64_t *hash; size_t n,cap,taken; int *cnt; } SigJob;

static DWORD WINAPI sig_worker(LPVOID p){
    SigJob*j=(SigJob*)p;
    wchar_t fp[PATHSZ];
    uint8_t rd[1<<16];
    uint8_t cbuf[SIM_MAXCHUNK];
    for(int i=j->lo;i<j->hi;i++){
        j->cnt[i-j->lo]=0;
        if(g_f.sz[i]<SIM_MINCHUNK) continue;
        if(!root_join(&g_root,fp,PATHSZ,g_f.v[i])) continue;
        HANDLE h=CreateFileW(fp,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
        if(h==INVALID_HANDLE_VALUE) continue;
        size_t start=j->n, clen=0; uint64_t hs=0;
        for(;;){
            DWORD got=0;
            if(!ReadFile(h,rd,sizeof rd,&got,NULL)||got==0) break;
            for(DWORD q=0;q<got;q++){
                cbuf[clen++]=rd[q]; hs=(hs<<1)+sim_gear[rd[q]];
                if((clen>=SIM_MINCHUNK && ((hs>>40)&0xFFF)==0) || clen>=SIM_MAXCHUNK){
                    uint64_t ch=1469598103934665603ull;
                    for(size_t k=0;k<clen;k++){ ch^=cbuf[k]; ch*=1099511628211ull; }
                    if(j->n==j->cap){ j->cap=j->cap?j->cap*2:4096;
                        j->hash=(uint64_t*)realloc(j->hash,sizeof(uint64_t)*j->cap); }
                    j->hash[j->n++]=ch; clen=0; hs=0;
                }
            }
            if(j->n-start>=(size_t)SIM_MAXCHUNK_PER_FILE) break;
        }
        CloseHandle(h);
        if(clen){
            uint64_t ch=1469598103934665603ull;
            for(size_t k=0;k<clen;k++){ ch^=cbuf[k]; ch*=1099511628211ull; }
            if(j->n==j->cap){ j->cap=j->cap?j->cap*2:4096;
                j->hash=(uint64_t*)realloc(j->hash,sizeof(uint64_t)*j->cap); }
            j->hash[j->n++]=ch;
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

static void order_files(void){
    sort_files_by_ext();
    int n=g_f.n;
    if(g_level<3||n<2) return;          /* 小窗口下相似度排序没有意义 */
    sim_gear_init();

    /* 1. 并行签名 */
    int nt=24; if(nt>n) nt=n;
    int per=(n+nt-1)/nt;
    SigJob*jobs=(SigJob*)calloc((size_t)nt,sizeof(SigJob));
    HANDLE*th=(HANDLE*)calloc((size_t)nt,sizeof(HANDLE));
    if(!jobs||!th) return;
    for(int k=0;k<nt;k++){
        jobs[k].lo=k*per; jobs[k].hi=(k+1)*per; if(jobs[k].hi>n) jobs[k].hi=n;
        if(jobs[k].lo>=n) jobs[k].hi=jobs[k].lo;
        jobs[k].cnt=(int*)calloc((size_t)(jobs[k].hi-jobs[k].lo+1),sizeof(int));
    }
    for(int k=0;k<nt;k++) th[k]=CreateThread(NULL,0,sig_worker,&jobs[k],0,NULL);
    WaitForMultipleObjects((DWORD)nt,th,TRUE,INFINITE);
    for(int k=0;k<nt;k++) CloseHandle(th[k]);

    /* 2. 合并成扁平数组 */
    int*off=(int*)malloc(sizeof(int)*(size_t)(n+1));
    size_t tot=0; for(int k=0;k<nt;k++) tot+=jobs[k].n;
    uint64_t*all=(uint64_t*)malloc(sizeof(uint64_t)*(tot?tot:1));
    if(!off||!all){ free(off); free(all); free(jobs); free(th); return; }
    off[0]=0; { size_t p=0;
        for(int i=0;i<n;i++){
            int k=i/per; if(k>=nt) k=nt-1;
            int c=jobs[k].cnt[i-jobs[k].lo];
            if(c>0){ memcpy(all+p,jobs[k].hash+jobs[k].taken,sizeof(uint64_t)*(size_t)c);
                     jobs[k].taken+=(size_t)c; p+=(size_t)c; }
            off[i+1]=(int)p;
        } }
    for(int k=0;k<nt;k++){ free(jobs[k].hash); free(jobs[k].cnt); }
    free(jobs); free(th);

    /* 3. 倒排索引（只保留出现 2~SIM_MAXMULT 次的块） */
    sim_tab=(SimSlot*)calloc(SIM_HSZ,sizeof(SimSlot));
    if(!sim_tab){ free(off); free(all); return; }
    for(size_t k=0;k<tot;k++){ SimSlot*s=sim_ins(all[k]); if(s) s->cnt++; }
    int nq=0; size_t nref=0;
    for(uint32_t i=0;i<SIM_HSZ;i++){
        SimSlot*s=&sim_tab[i]; if(!s->used) continue;
        if(s->cnt>=2&&s->cnt<=SIM_MAXMULT){ s->dense=nq++; nref+=(size_t)s->cnt; } else s->dense=-1;
    }
    int*rs=(int*)malloc(sizeof(int)*(size_t)(nq+1));
    int*rf=(int*)malloc(sizeof(int)*(nref?nref:1));
    int*fill=(int*)calloc((size_t)(nq?nq:1),sizeof(int));
    if(!rs||!rf||!fill){ free(off); free(all); free(sim_tab); sim_tab=NULL; free(rs); free(rf); free(fill); return; }
    { int p=0; for(uint32_t i=0;i<SIM_HSZ;i++){ SimSlot*s=&sim_tab[i]; if(!s->used||s->dense<0) continue;
        rs[s->dense]=p; p+=s->cnt; } rs[nq]=p; }
    for(int i=0;i<n;i++) for(int k=off[i];k<off[i+1];k++){
        SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
        rf[rs[s->dense]+fill[s->dense]++]=i;
    }
    free(fill);

    /* 4. 类别分桶（保持块内统计同质） */
    int*cls=(int*)malloc(sizeof(int)*(size_t)n);
    int*order=(int*)malloc(sizeof(int)*(size_t)n);
    int*score=(int*)calloc((size_t)n,sizeof(int));
    unsigned char*placed=(unsigned char*)calloc((size_t)n,1);
    int*act=(int*)malloc(sizeof(int)*(size_t)n);
    int*qf=(int*)malloc(sizeof(int)*(size_t)n);
    uint64_t*qo=(uint64_t*)malloc(sizeof(uint64_t)*(size_t)n);
    if(!cls||!order||!score||!placed||!act||!qf||!qo){
        free(cls);free(order);free(score);free(placed);free(act);free(qf);free(qo);
        free(rs);free(rf);free(off);free(all);free(sim_tab);sim_tab=NULL; return; }
    for(int i=0;i<n;i++) cls[i]=sim_class(g_f.v[i]);

    /* 5. 类别内贪心链：每次挑与最近窗口重叠最多的文件 */
    uint64_t win=g_winsz; if(win<(4u<<20)) win=(4u<<20);
    int norder=0;
    for(int c=0;c<4;c++){
        int nact=0;
        for(int i=0;i<n;i++) if(cls[i]==c&&!placed[i]) act[nact++]=i;
        int qh=0,qt=0; uint64_t stream=0;
        while(nact>0){
            int bi=0,bs=score[act[0]];
            for(int k=1;k<nact;k++){ int f=act[k]; if(score[f]>bs){ bs=score[f]; bi=k; } }
            int f=act[bi]; act[bi]=act[nact-1]; nact--;
            placed[f]=1; order[norder++]=f;
            while(qh<qt && stream-qo[qh]>win){          /* 滑出窗口 */
                int g=qf[qh++];
                for(int k=off[g];k<off[g+1];k++){
                    SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
                    if(--s->w==0){ int d=s->dense;
                        for(int r=rs[d];r<rs[d+1];r++){ int h2=rf[r]; if(!placed[h2]) score[h2]--; } }
                }
            }
            for(int k=off[f];k<off[f+1];k++){             /* 进入窗口 */
                SimSlot*s=sim_find(all[k]); if(!s||s->dense<0) continue;
                if(s->w++==0){ int d=s->dense;
                    for(int r=rs[d];r<rs[d+1];r++){ int h2=rf[r]; if(!placed[h2]) score[h2]++; } }
            }
            qf[qt]=f; qo[qt]=stream; qt++;
            stream+=g_f.sz[f];
        }
    }
    for(int i=0;i<n;i++) if(!placed[i]) order[norder++]=i;

    /* 6. 应用新顺序 */
    wchar_t**nv=(wchar_t**)malloc(sizeof(wchar_t*)*(size_t)n);
    uint64_t*nsz=(uint64_t*)malloc(sizeof(uint64_t)*(size_t)n);
    if(nv&&nsz){
        for(int i=0;i<n;i++){ nv[i]=g_f.v[order[i]]; nsz[i]=g_f.sz[order[i]]; }
        free(g_f.v); free(g_f.sz); g_f.v=nv; g_f.sz=nsz;
    } else { free(nv); free(nsz); }

    free(cls);free(order);free(score);free(placed);free(act);free(qf);free(qo);
    free(rs);free(rf);free(off);free(all);free(sim_tab);sim_tab=NULL;
}

static int run_pack(const wchar_t*wsrc,const wchar_t*wout,int nt){
    double t0=qnow();
    bp_init();   /* 位价格表必须在线程启动前建好 */
    DWORD at=GetFileAttributesW(wsrc);
    if(at==INVALID_FILE_ATTRIBUTES){ fprintf(stderr,"path not found\n"); return 1; }
    if(at & FILE_ATTRIBUTE_DIRECTORY){
        if(!root_set(&g_root,wsrc)){ fprintf(stderr,"bad path\n"); return 1; }
        PB pb; pb.p=(wchar_t*)malloc(PATHSZ*sizeof(wchar_t)); pb.cap=PATHSZ;
        if(!pb.p){ fprintf(stderr,"out of memory\n"); return 1; }
        memcpy(pb.p,g_root.p,(g_root.len+1)*sizeof(wchar_t));
        pb.len=g_root.len;
        scan_dir(&pb,g_root.len+1,&g_f,&g_d,0);
        free(pb.p);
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
        WIN32_FILE_ATTRIBUTE_DATA fa; uint64_t sz=0;
        if(GetFileAttributesExW(wsrc,GetFileExInfoStandard,&fa))
            sz=((uint64_t)fa.nFileSizeHigh<<32)|fa.nFileSizeLow;
        wl_add(&g_f,bn,sz);
    }
    order_files();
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

    g_fcode=(unsigned char*)malloc((size_t)(g_f.n?g_f.n:1));
    g_bfilt=(unsigned char*)malloc((size_t)(g_nblocks>0?g_nblocks:1));
    if(!g_fcode||!g_bfilt){ fprintf(stderr,"out of memory\n"); return 1; }
    for(int i=0;i<g_f.n;i++) g_fcode[i]=(unsigned char)(sim_class(g_f.v[i])==0);
    for(long k=0;k<g_nblocks;k++) g_bfilt[k]=(unsigned char)block_is_code(k);

    int rthr=(nt>=8)?RDTHR:((nt>=2)?2:1);
    if(rthr>16) rthr=16;
    if(rthr>g_nblocks) rthr=(int)g_nblocks;

    for(int i=0;i<NBLK;i++){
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

    Root oroot;
    if(!root_set(&oroot,wout)){ fprintf(stderr,"bad output path\n"); return 1; }
    HANDLE hout=CreateFileW(oroot.p,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(hout==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot write output\n"); return 1; }

    InitializeCriticalSection(&g_cs);
    InitializeConditionVariable(&g_cv_slot); InitializeConditionVariable(&g_cv_work);
    InitializeConditionVariable(&g_cw);
    g_next=0; g_write_i=0; g_abort=0;

    for(int k=0;k<rthr;k++) hr[k]=CreateThread(NULL,0,reader,NULL,0,NULL);
    for(int k=0;k<nt;k++) hw[k]=CreateThread(NULL,0,worker,&ms[k],0,NULL);

    uint64_t outb=0,done_raw=0; long blocks=0,stored=0;
    for(;;){
        EnterCriticalSection(&g_cs);
        for(;;){
            if(g_abort) break;
            if(g_write_i<g_nblocks && g_b[g_write_i%NBLK].st==ST_DONE) break;
            if(g_write_i>=g_nblocks) break;
            SleepConditionVariableCS(&g_cw,&g_cs,20);
        }
        if(g_abort||g_write_i>=g_nblocks){ LeaveCriticalSection(&g_cs); break; }
        Blk*b=&g_b[g_write_i%NBLK];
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
#ifdef ZPROF
        PADD(g_tk_write,ptk()-pw0);
#endif
        outb+=8+(uint64_t)cl; blocks++; done_raw+=rl; if(st) stored++;

        if((blocks&3)==0){
            printf("PROG %llu %llu\n",(unsigned long long)done_raw,(unsigned long long)g_total);
            fflush(stdout);
        }
        EnterCriticalSection(&g_cs);
        b->st=ST_EMPTY; g_write_i++;
        WakeConditionVariable(&g_cv_slot);
        LeaveCriticalSection(&g_cs);
    }

    WaitForMultipleObjects((DWORD)rthr,hr,TRUE,INFINITE);
    WaitForMultipleObjects((DWORD)nt,hw,TRUE,INFINITE);
    for(int k=0;k<rthr;k++) CloseHandle(hr[k]);
    for(int k=0;k<nt;k++){ CloseHandle(hw[k]); matcher_free(&ms[k]); }
    CloseHandle(hout);
    DeleteCriticalSection(&g_cs);

    int rc=0;
    if(g_abort){
        DeleteFileW(oroot.p);
        fprintf(stderr,"aborted: read/write error, partial output removed\n");
        rc=1;
    }
    free(ms); free(hw); free(hr); free(g_fstart); free(g_hdr);
    for(int i=0;i<NBLK;i++){ free(g_b[i].raw); free(g_b[i].cmp); }
    int nf=g_f.n,nd=g_d.n;
    wl_free(&g_f); wl_free(&g_d);

    double dt=qnow()-t0;
    printf("files=%d dirs=%d threads=%d readers=%d blocks=%ld stored=%ld\n",nf,nd,nt,rthr,blocks,stored);
    printf("in  : %llu bytes\n",(unsigned long long)datatot);
    printf("out : %llu bytes\n",(unsigned long long)outb);
    printf("ratio: %.4fx\n",outb?(double)datatot/outb:0);
    printf("time: %.2f s  (scan %.2f s)\n",dt,ts);
    /* 用 ASCII：regress.py 用默认编码（GBK）读 stderr，中文会把它炸掉 */
    if(g_use_bwt) fprintf(stderr,"bwt : tried %ld blocks, won %ld, saved %llu bytes\n",
                          g_bwt_tried,g_bwt_won,(unsigned long long)g_bwt_saved);
    printf("speed: %.0f MB/s\n",dt>0?datatot/dt/1048576.0:0);
#ifdef ZPROF
    printf("prof: 读合计 %.2fs/%d线程；压缩合计 %.2fs/%d线程（解析 %.2fs 建表 %.2fs 写位流 %.2fs）；写合计 %.2fs；扫描 %.2fs\n",
           (double)g_tk_read/qpc_freq,rthr,(double)g_tk_comp/qpc_freq,nt,
           (double)g_tk_parse/qpc_freq,(double)g_tk_tab/qpc_freq,(double)g_tk_emit/qpc_freq,
           (double)g_tk_write/qpc_freq,ts);
#endif
    return rc;
}

/* ================= 解压 ================= */
typedef struct {
    HANDLE hf; int cur,nf; uint64_t left,total;
    wchar_t **names; uint64_t *sizes;
    const Root *root;
} Sink;

static int sink_write(Sink*s,const uint8_t*p,size_t n){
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
        wchar_t fp[PATHSZ];
        if(!root_join(s->root,fp,PATHSZ,s->names[s->cur])) return -1;
        HANDLE h=CreateFileW(fp,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
        if(h==INVALID_HANDLE_VALUE) return -1;
        CloseHandle(h);
    }
    return (s->left==0 && s->cur==s->nf-1)?0:-1;
}

static int parse_header(const uint8_t*h,uint32_t H,const Root*root,
                        wchar_t***pnames,uint64_t**psizes,int*pnf,int*pnd){
    uint32_t nf,nd;
    memcpy(&nf,h+4,4); memcpy(&nd,h+8,4);
    if((uint64_t)nf+nd>(uint64_t)(H-20)/4) return -1;
    wchar_t**names=(wchar_t**)calloc(nf?nf:1,sizeof(wchar_t*));
    uint64_t*sizes=(uint64_t*)calloc(nf?nf:1,sizeof(uint64_t));
    if(!names||!sizes){ free(names); free(sizes); return -1; }
    size_t p=20;
    for(uint32_t i=0;i<nd;i++){
        if(H-p<4) goto bad;
        uint32_t L; memcpy(&L,h+p,4); p+=4;
        if(L>H-p) goto bad;
        wchar_t*w=u8to_w(h+p,L);
        if(!w) goto bad;
        p+=L;
        wchar_t fp[PATHSZ];
        if(root_join(root,fp,PATHSZ,w)) mkdirs_w(fp);
        free(w);
    }
    for(uint32_t i=0;i<nf;i++){
        if(H-p<4) goto bad;
        uint32_t L; memcpy(&L,h+p,4); p+=4;
        if(L>H-p) goto bad;
        wchar_t*w=u8to_w(h+p,L);
        if(!w) goto bad;
        p+=L;
        if(H-p<8){ free(w); goto bad; }
        uint64_t sz; memcpy(&sz,h+p,8); p+=8;
        names[i]=w; sizes[i]=sz;
    }
    *pnames=names; *psizes=sizes; *pnf=(int)nf; *pnd=(int)nd;
    return 0;
bad:
    for(uint32_t i=0;i<nf;i++) free(names[i]);
    free(names); free(sizes);
    return -1;
}

static int run_unpack(const wchar_t*win,const wchar_t*wout){
    Root iroot,oroot;
    if(!root_set(&iroot,win)){ fprintf(stderr,"bad input path\n"); return 0; }
    if(!root_set(&oroot,wout)){ fprintf(stderr,"bad output path\n"); return 0; }
    HANDLE hin=CreateFileW(iroot.p,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(hin==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open archive\n"); return 0; }

    uint8_t*raw=NULL,*craw=NULL,*hdrbuf=NULL;
    size_t rawcap=0,crawcap=0;
    uint32_t bsz=0,hdrlen=0,hdrcopied=0;
    int first=1,err=0;
    wchar_t**names=NULL; uint64_t*sizes=NULL; int nf=0,nd=0;
    Sink sink; memset(&sink,0,sizeof(sink));
    sink.hf=INVALID_HANDLE_VALUE; sink.cur=-1; sink.root=&oroot;
    uint64_t expect=0,total=0;
    double t0=qnow();
    long pblocks=0;

    for(;;){
        uint8_t fh[8]; DWORD rd=0;
        if(!ReadFile(hin,fh,8,&rd,NULL)||rd==0) break;
        if(rd!=8){ err=1; break; }
        uint32_t rl,cl;
        memcpy(&rl,fh,4); memcpy(&cl,fh+4,4);
        int filt=(rl&0x80000000u)?1:0,bwt=(rl&0x40000000u)?1:0; rl&=0x3FFFFFFFu;
        if(rl==0||rl>MAXBLK||cl>rl){ err=1; break; }
        if(bsz && rl>bsz){ err=1; break; }
        if(rl>rawcap){ free(raw); rawcap=rl; raw=(uint8_t*)malloc(rawcap); }
        if(cl>crawcap){ free(craw); crawcap=cl; craw=(uint8_t*)malloc(crawcap); }
        if(!raw||!craw){ err=1; break; }
        if(!ReadFile(hin,craw,cl,&rd,NULL)||rd!=cl){ err=1; break; }
        if(cl==rl) memcpy(raw,craw,rl);
        else if(bwt){
            if(zfuse_bwt_decode(craw,cl,raw,rl)!=0){ err=1; break; }
        }
        else {
            int drc=(craw[0]==2)?decode_block_rc(craw,cl,raw,rl):decode_block(craw,cl,raw,rl);
            if(drc!=0){
                if(first) fprintf(stderr,"bad or unsupported archive (this build reads ZPK2 only)\n");
                err=1; break;
            }
        }
        if(filt) bcj_decode(raw,rl);

        if(first){
            if(rl<20||memcmp(raw,"ZPK2",4)){ fprintf(stderr,"bad magic (need ZPK2 archive)\n"); err=1; break; }
            memcpy(&hdrlen,raw+12,4); memcpy(&bsz,raw+16,4);
            if(hdrlen<20||hdrlen>MAXHDR||bsz==0||bsz>MAXBLK){ fprintf(stderr,"bad header\n"); err=1; break; }
            hdrbuf=(uint8_t*)malloc(hdrlen);
            if(!hdrbuf){ err=1; break; }
            first=0;
        }
        size_t off=0;
        if(hdrcopied<hdrlen){
            size_t take=(size_t)((hdrlen-hdrcopied<rl)?(hdrlen-hdrcopied):rl);
            memcpy(hdrbuf+hdrcopied,raw,take);
            hdrcopied+=(uint32_t)take; off=take;
            if(hdrcopied==hdrlen){
                if(parse_header(hdrbuf,hdrlen,&oroot,&names,&sizes,&nf,&nd)!=0){
                    fprintf(stderr,"bad header tables\n"); err=1; break;
                }
                sink.names=names; sink.sizes=sizes; sink.nf=nf;
                for(int i=0;i<nf;i++) expect+=sizes[i];
                mkdirs_w(oroot.p);
            }
        }
        if(off<rl && sink_write(&sink,raw+off,rl-off)!=0){ err=1; break; }
        total=sink.total;
        if((++pblocks&3)==0){
            printf("PROG %llu %llu\n",(unsigned long long)total,(unsigned long long)expect);
            fflush(stdout);
        }
    }
    if(sink.hf!=INVALID_HANDLE_VALUE) CloseHandle(sink.hf);
    CloseHandle(hin);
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
    if(names){ for(int i=0;i<nf;i++) free(names[i]); free(names); }
    free(sizes); free(hdrbuf); free(raw); free(craw);

    double dt=qnow()-t0;
    printf("restored %d files, %llu bytes\n",sink.cur+1,(unsigned long long)total);
    printf("time: %.2f s  speed %.0f MB/s\n",dt,dt>0?total/dt/1048576.0:0);
    if(err) fprintf(stderr,"ERROR: archive damaged or truncated\n");
    return err?0:1;
}

int main(void){
    /* 命令行按 Unicode 取：narrow argv 要过系统 ANSI 代码页，
     * 代码页里没有的字符（中文、特殊符号）会被换成 '?'，路径直接坏掉。 */
    int argc=0;
    wchar_t **argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if(!argv){ fprintf(stderr,"cannot read command line\n"); return 1; }

    if(argc<4){
        fprintf(stderr,
            "usage: zfuse-core c <folder|file> <out.zp> [threads] [level]\n"
            "       zfuse-core d <archive.zp> <outdir>\n"
            "level: 1 极速(Huffman)  2 均衡(区间编码)  3 高压缩(4MB 窗口)\n"
            "       4 极限(16MB 窗口 + BWT)  5 最优解析(4MB 窗口 + BWT)\n");
        LocalFree(argv);
        return 1;
    }

    const wchar_t *wa=argv[2], *wb=argv[3];
    int rc;
    if(argv[1][0]==L'd'){
        rc=run_unpack(wa,wb)?0:1;
    }else if(argv[1][0]!=L'c'){
        fprintf(stderr,"only c/d\n");
        rc=1;
    }else{
        int nt=(int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        if(argc>=5){
            int v=_wtoi(argv[4]);
            if(v>=1) nt=v;
            else fprintf(stderr,"warning: bad thread count, using %d\n",nt);
        }
        if(nt>MAXTHR) nt=MAXTHR;
        int lv=1;
        if(argc>=6){
            lv=_wtoi(argv[5]);
            if(lv<1||lv>5){
                fprintf(stderr,"level must be 1..5\n");
                LocalFree(argv);
                return 1;
            }
        }
        apply_level(lv);
        /* run_pack 与 run_unpack 的返回约定相反：pack 用 0 表示成功，
         * unpack 用 1 表示成功（旧 main 就是直接 return run_pack 的值）。 */
        rc=run_pack(wa,wb,nt);
    }
    LocalFree(argv);
    return rc;
}
